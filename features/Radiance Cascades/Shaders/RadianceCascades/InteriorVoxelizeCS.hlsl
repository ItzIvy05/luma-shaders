// An interior cell's static triangles into the voxel grid, all of it or a region: the bricks round a door, or those the grid moves onto.

#include "Common/ColorManagement.hlsli"
#include "RadianceCascades/Interior.hlsli"
#include "RadianceCascades/Voxels.hlsli"

struct Mesh
{
	uint vertexOffset;  // bytes into Vertices
	uint indexOffset;   // bytes into Indices
	uint stride;
	uint flags;  // bit 1 normals, bit 2 colours, bits 8-15 normal offset, 16-23 colour offset
};

struct Instance
{
	float4 rows[3];  // world = rows * (local, 1), scale folded in
	uint mesh;
	uint triangleStart;
	uint flags;    // bit 0 two-sided, bit 1 vertex colours tint it
	uint surface;  // row in the instance tables
};

ByteAddressBuffer Vertices : register(t0);
ByteAddressBuffer Indices : register(t1);
StructuredBuffer<Mesh> Meshes : register(t2);
StructuredBuffer<Instance> Instances : register(t3);

RWTexture3D<uint> BrickMap : register(u0);  // brick index + 1, 0 empty
RWStructuredBuffer<uint> BrickCoords : register(u1);
RWByteAddressBuffer Args : register(u2);               // bricks numbered, 1, 1
RWStructuredBuffer<uint> CellInfo : register(u3);      // at kStageCount the bricks of the whole cell instead, 64 bits a block of 4^3
RWStructuredBuffer<uint> TintSums : register(u4);      // per cell r, g, b, count in its first four radiance words, until the next relight
RWStructuredBuffer<uint> CellInstance : register(u5);  // instance + 1 of a mesh covering the cell
RWStructuredBuffer<uint> CellTint : register(u6);      // RGB9E5
RWStructuredBuffer<uint> FreeBricks : register(u7);    // the slots InteriorSlideCS took back: their number, then each

static const uint kStageCount = 0;  // Stage, mirrors InteriorVoxels.cpp
static const uint kStageMark = 1;
static const uint kStageNumber = 2;
static const uint kStageArgs = 3;
static const uint kStageFill = 4;
static const uint kStageTint = 5;
static const uint kStageRegionClear = 6;
static const uint kBrickMarked = 0x80000000u;
static const float kTintScale = 1024.0;  // vertex colour sums are fixed point

static const float kFrontSlope = 0.3;  // normal share along an axis before that face counts
static const uint kGroupThreads = 64;

// A triangle in cells of the grid, bricks or voxels by the stage, and the box of them it can touch in the region.
struct Shape
{
	float3 q[3];
	float3 n;
	int3 lo;
	int3 hi;
	uint axis;  // the one its normal runs closest to
	uint front;
	uint3 tint;
	uint instanceKey;
};

// a triangle can span the grid while its neighbours touch one cell, so the group's threads share the columns of all its triangles
groupshared Shape gShapes[kGroupThreads];
groupshared uint gColumns[kGroupThreads];  // of the group's triangles up to and with this one

uint FindInstance(uint tri)
{
	uint lo = 0;
	uint hi = InstanceCount - 1;
	[loop] while (lo < hi)
	{
		const uint mid = (lo + hi + 1) >> 1;
		if (Instances[mid].triangleStart <= tri) {
			lo = mid;
		} else {
			hi = mid - 1;
		}
	}
	return lo;
}

uint ReadIndex(uint offset, uint k)
{
	const uint word = Indices.Load(offset + ((k * 2) & ~3u));
	return (k & 1u) ? word >> 16 : word & 0xFFFFu;
}

// skyrim se positions are always float3 + bitangent x; the full precision flag is fallout 4's
float3 ReadPosition(Mesh mesh, uint vertex)
{
	return asfloat(Vertices.Load3(mesh.vertexOffset + vertex * mesh.stride));
}

float3 ReadNormal(Mesh mesh, uint vertex)
{
	const uint w = Vertices.Load(mesh.vertexOffset + vertex * mesh.stride + ((mesh.flags >> 8) & 0xFFu));
	return float3(w & 255u, (w >> 8) & 255u, (w >> 16) & 255u) / 127.5 - 1.0;
}

float3 ToWorld(Instance instance, float3 p)
{
	return float3(dot(instance.rows[0], float4(p, 1)), dot(instance.rows[1], float4(p, 1)), dot(instance.rows[2], float4(p, 1)));
}

float3 ReadColour(Mesh mesh, uint vertex)
{
	const uint w = Vertices.Load(mesh.vertexOffset + vertex * mesh.stride + ((mesh.flags >> 16) & 0xFFu));
	return float3(w & 255u, (w >> 8) & 255u, (w >> 16) & 255u) / 255.0;
}

float3 RotateToWorld(Instance instance, float3 n)
{
	return float3(dot(instance.rows[0].xyz, n), dot(instance.rows[1].xyz, n), dot(instance.rows[2].xyz, n));
}

// triangle against a box of half size h at the origin, separating axis test (Akenine-Moller)
bool AxisSeparates(float3 axis, float3 v0, float3 v1, float3 v2, float h)
{
	const float p0 = dot(axis, v0);
	const float p1 = dot(axis, v1);
	const float p2 = dot(axis, v2);
	const float r = h * (abs(axis.x) + abs(axis.y) + abs(axis.z));
	return min(p0, min(p1, p2)) > r || max(p0, max(p1, p2)) < -r;
}

bool TriangleBoxOverlap(float3 v0, float3 v1, float3 v2, float h)
{
	const float3 lo = min(v0, min(v1, v2));
	const float3 hi = max(v0, max(v1, v2));
	if (any(lo > h) || any(hi < -h)) {
		return false;
	}
	const float3 e[3] = { v1 - v0, v2 - v1, v0 - v2 };
	[unroll] for (uint i = 0; i < 3; ++i)
	{
		[unroll] for (uint a = 0; a < 3; ++a)
		{
			if (AxisSeparates(cross(kFaceNormal[a * 2], e[i]), v0, v1, v2, h)) {
				return false;
			}
		}
	}
	return !AxisSeparates(cross(e[0], e[1]), v0, v1, v2, h);
}

// A cell the triangle overlaps: noted for its brick, or filled.
void Touch(uint3 cell, Shape shape)
{
	if (Stage == kStageCount) {
		const uint3 block = cell >> 2;
		const uint3 blocks = (GridDims + 3) >> 2;
		const uint bit = CellInBrick(cell & 3u);
		InterlockedOr(CellInfo[2 * (block.x + blocks.x * (block.y + blocks.y * block.z)) + (bit >> 5)], 1u << (bit & 31u));
		return;
	}
	if (Stage == kStageMark) {
		InterlockedOr(BrickMap[cell], kBrickMarked);
		return;
	}
	const uint brick = BrickMap[cell >> 3];
	if (brick == 0)
		return;
	const uint index = (brick - 1) * kBrickCells + CellInBrick((cell >> 1) & 3u);
	InterlockedOr(CellInfo[index], (1u << VoxelInCell(cell)) | (shape.front << 8));
	InterlockedAdd(TintSums[index * kCellFaces], shape.tint.x);
	InterlockedAdd(TintSums[index * kCellFaces + 1], shape.tint.y);
	InterlockedAdd(TintSums[index * kCellFaces + 2], shape.tint.z);
	InterlockedAdd(TintSums[index * kCellFaces + 3], 1u);
	InterlockedMax(CellInstance[index], shape.instanceKey);
}

// The cells the triangle overlaps in one column along its axis.
void DrawColumn(Shape shape, uint column)
{
	const uint ax = shape.axis;
	const uint au = (ax + 1) % 3;
	const uint aw = (ax + 2) % 3;
	const uint width = shape.hi[au] - shape.lo[au] + 1;
	const int iu = shape.lo[au] + (int)(column % width);
	const int iw = shape.lo[aw] + (int)(column / width);
	const float3 n = shape.n;
	const float4 corners = (dot(n, shape.q[0]) - n[au] * float4(iu, iu + 1, iu, iu + 1) - n[aw] * float4(iw, iw, iw + 1, iw + 1)) / n[ax];
	const int lo = max((int)floor(min(min(corners.x, corners.y), min(corners.z, corners.w))), shape.lo[ax]);
	const int hi = min((int)floor(max(max(corners.x, corners.y), max(corners.z, corners.w))), shape.hi[ax]);
	[loop] for (int ia = lo; ia <= hi; ++ia)
	{
		const int3 cell = ax == 0 ? int3(ia, iu, iw) : (ax == 1 ? int3(iw, ia, iu) : int3(iu, iw, ia));
		const float3 centre = cell + 0.5;
		if (TriangleBoxOverlap(shape.q[0] - centre, shape.q[1] - centre, shape.q[2] - centre, 0.5 + 1e-4))
			Touch((uint3)cell, shape);
	}
}

// Leaves the thread's triangle in gShapes; returns how many columns it may touch.
uint SetUpTriangle(uint tri, uint thread)
{
	const uint instanceIndex = FindInstance(tri);
	const Instance instance = Instances[instanceIndex];
	const Mesh mesh = Meshes[instance.mesh];
	const uint local = tri - instance.triangleStart;
	const uint i0 = ReadIndex(mesh.indexOffset, local * 3);
	const uint i1 = ReadIndex(mesh.indexOffset, local * 3 + 1);
	const uint i2 = ReadIndex(mesh.indexOffset, local * 3 + 2);
	const float3 p0 = ToWorld(instance, ReadPosition(mesh, i0));
	const float3 p1 = ToWorld(instance, ReadPosition(mesh, i1));
	const float3 p2 = ToWorld(instance, ReadPosition(mesh, i2));
	float3 n = cross(p1 - p0, p2 - p0);
	const float area = length(n);
	if (area < 1e-6)
		return 0;
	n /= area;

	const bool voxels = Stage == kStageFill;
	const float cellSize = voxels ? kVoxelSize : kBrickSize;
	const int scale = voxels ? (int)kBrickVoxels : 1;
	Shape shape;
	shape.q[0] = (p0 - GridOrigin) / cellSize;
	shape.q[1] = (p1 - GridOrigin) / cellSize;
	shape.q[2] = (p2 - GridOrigin) / cellSize;
	shape.lo = max((int3)floor(min(shape.q[0], min(shape.q[1], shape.q[2]))), (int3)RegionMin * scale);
	shape.hi = min((int3)floor(max(shape.q[0], max(shape.q[1], shape.q[2]))), (int3)RegionMax * scale - 1);
	if (any(shape.lo > shape.hi))
		return 0;

	// faces the surface looks out of; the vertex normals settle the winding, two-sided or unknown counts both ways
	const bool bothSides = (instance.flags & 1u) != 0 || (mesh.flags & 2u) == 0;
	if (!bothSides) {
		const float3 vn = RotateToWorld(instance, ReadNormal(mesh, i0) + ReadNormal(mesh, i1) + ReadNormal(mesh, i2));
		n = dot(n, vn) < 0.0 ? -n : n;
	}
	shape.n = n;
	shape.front = 0;
	[unroll] for (uint a = 0; a < 3; ++a)
	{
		shape.front |= (n[a] > kFrontSlope || (bothSides && n[a] < -kFrontSlope)) ? 1u << (a * 2) : 0u;
		shape.front |= (n[a] < -kFrontSlope || (bothSides && n[a] > kFrontSlope)) ? 1u << (a * 2 + 1) : 0u;
	}

	// the lighting shader tints the diffuse by the vertex colour (Lighting.hlsl, vertexColor)
	float3 tint = 1.0;
	if (voxels && (instance.flags & 2u) != 0 && (mesh.flags & 4u) != 0)
		tint = ColorManagement::SRGBToWorking((ReadColour(mesh, i0) + ReadColour(mesh, i1) + ReadColour(mesh, i2)) / 3.0);
	shape.tint = (uint3)(clamp(tint, 0.0, 4.0) * kTintScale + 0.5);
	shape.instanceKey = instance.surface + 1;

	const float3 an = abs(n);
	shape.axis = an.x >= an.y && an.x >= an.z ? 0 : (an.y >= an.z ? 1 : 2);
	gShapes[thread] = shape;
	const uint3 size = shape.hi - shape.lo + 1;
	return size[(shape.axis + 1) % 3] * size[(shape.axis + 2) % 3];
}

// The region's bricks in x, y, z order.
uint RegionVolume()
{
	const uint3 dims = RegionMax - RegionMin;
	return dims.x * dims.y * dims.z;
}

uint3 RegionBrick(uint index)
{
	const uint3 dims = RegionMax - RegionMin;
	return RegionMin + uint3(index % dims.x, (index / dims.x) % dims.y, index / (dims.x * dims.y));
}

// The thread's cell in the passes over all cells: on a region build only the region's; false for none.
bool ThreadCell(uint id, out uint cell)
{
	cell = id;
	if (RegionBuild == 0)
		return id < CellCount;
	const uint brick = id < RegionVolume() * kBrickCells ? BrickMap[RegionBrick(id / kBrickCells)] : 0;
	cell = (brick - 1) * kBrickCells + id % kBrickCells;
	return brick != 0;
}

void NumberBrick(uint id)
{
	if (id >= RegionVolume())
		return;
	const uint3 b = RegionBrick(id);
	const uint held = BrickMap[b];
	if ((held & kBrickMarked) == 0)
		return;
	// a brick a region build touches again keeps its slot
	uint slot = (held & ~kBrickMarked) - 1;
	if (held == kBrickMarked) {
		int free;
		InterlockedAdd(FreeBricks[0], -1, free);
		if (free > 0)
			slot = FreeBricks[free];
		else
			Args.InterlockedAdd(0, 1, slot);
		if (slot < BrickCap)
			BrickCoords[slot] = PackBrick(b);
	}
	BrickMap[b] = slot < BrickCap ? slot + 1 : 0;
}

void ClearCell(uint cell)
{
	CellInfo[cell] = 0;
	CellInstance[cell] = 0;
	[unroll] for (uint w = 0; w < 4; ++w)
		TintSums[cell * kCellFaces + w] = 0;
}

void ResolveTint(uint cell)
{
	const uint count = TintSums[cell * kCellFaces + 3];
	const float3 sum = float3(TintSums[cell * kCellFaces], TintSums[cell * kCellFaces + 1], TintSums[cell * kCellFaces + 2]);
	CellTint[cell] = PackRadiance(count != 0 ? sum / (count * kTintScale) : 1.0);
}

[numthreads(kGroupThreads, 1, 1)] void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	const uint id = (gid.y * GroupsX + gid.x) * kGroupThreads + gi;
	if (Stage == kStageCount || Stage == kStageMark || Stage == kStageFill) {
		gColumns[gi] = id < TriangleCount ? SetUpTriangle(id, gi) : 0;
		GroupMemoryBarrierWithGroupSync();
		if (gi == 0) {
			[loop] for (uint i = 1; i < kGroupThreads; ++i)
				gColumns[i] += gColumns[i - 1];
		}
		GroupMemoryBarrierWithGroupSync();
		uint shape = 0;
		[loop] for (uint column = gi; column < gColumns[kGroupThreads - 1]; column += kGroupThreads)
		{
			[loop] while (gColumns[shape] <= column)
			{
				++shape;
			}
			DrawColumn(gShapes[shape], column - (shape > 0 ? gColumns[shape - 1] : 0));
		}
	} else if (Stage == kStageNumber) {
		NumberBrick(id);
	} else if (Stage == kStageArgs) {
		if (id == 0) {
			Args.Store3(0, uint3(min(Args.Load(0), BrickCap), 1, 1));
			// taking a slot counts down past an empty list too
			FreeBricks[0] = max((int)FreeBricks[0], 0);
		}
	} else {
		uint cell;
		if (ThreadCell(id, cell)) {
			if (Stage == kStageRegionClear)
				ClearCell(cell);
			else
				ResolveTint(cell);
		}
	}
}
