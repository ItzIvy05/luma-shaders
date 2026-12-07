// the land map built from the engine's own data: each loaded cell's heights as TESObjectLAND keeps them and the placed water meshes it draws (IceCover::UploadLand)
cbuffer LandParams : register(b0)
{
	uint CellCount;
	uint Width;
	uint TriangleCount;
	uint VertexCount;
	uint VertexStride;
	float Scale;
	float BoxHeight;
	uint pad;
	// the water mesh's world transform, rows of its rotation
	float4 Rotate[3];
	float4 Translate;
	float4 BoxBounds;
	// x the slot, yz the cell, w the slots of the cells before it in x and in y
	uint4 Cells[256];
};

// four quads of 17 by 17 heights above a base, the base last, one cell to a slot
Buffer<float> LandHeights : register(t0);
ByteAddressBuffer MeshVertices : register(t1);
ByteAddressBuffer MeshIndices : register(t2);

// water heights as ordered uints while the meshes are traced, plain floats once resolved
RWTexture2D<uint> PlacedWater : register(u0);
RWTexture2D<float4> LandVertices : register(u1);

static const int CellVertices = 32;
static const int WaterScale = 4;
static const int BlockTexels = CellVertices * WaterScale;
static const float LandSpacing = 128.0;
static const float WaterSpacing = LandSpacing / WaterScale;
static const float NoLand = -1.0e6;
static const uint NoSlot = 0xFFFF;
static const uint QuadHeights = 289;
static const uint CellHeights = 4 * QuadHeights + 1;
static const uint QuadVertices = 16;
static const uint QuadRow = 17;
static const uint NoWater = 0xFFFFFFFF;
// falling sheets cover no ground
static const float MinWaterArea = 1.0;

// read the way TES::GetLandHeight does (13198/13344), every vertex is stored above the base height LoadedLandData::unk49C0
float LandHeight(uint slot, uint column, uint row)
{
	const uint quadX = min(column / QuadVertices, 1);
	const uint quadY = min(row / QuadVertices, 1);
	const uint first = slot * CellHeights;
	return LandHeights[first + CellHeights - 1] + LandHeights[first + (quadX + quadY * 2) * QuadHeights + (row - quadY * QuadVertices) * QuadRow + column - quadX * QuadVertices];
}

// from one vertex before the cell to its far edge, the cells before it give their last column and row, NoLand where one is not loaded
float RingHeight(uint4 cell, int x, int y)
{
	if (x < 0 && y < 0)
		return NoLand;
	uint slot = cell.x;
	if (x < 0)
		slot = cell.w & 0xFFFF;
	if (y < 0)
		slot = cell.w >> 16;
	if (slot == NoSlot)
		return NoLand;
	return LandHeight(slot, x < 0 ? CellVertices - 1 : x, y < 0 ? CellVertices - 1 : y);
}

// slope across a land vertex from its neighbours, one sided where the next cell is not loaded
float Gradient(float before, float here, float after)
{
	if (before != NoLand && after != NoLand)
		return (after - before) / (2.0 * LandSpacing);
	if (after != NoLand)
		return (after - here) / LandSpacing;
	if (before != NoLand)
		return (here - before) / LandSpacing;
	return 0.0;
}

uint2 SlotCorner(uint slot)
{
	return uint2(slot % Width, slot / Width);
}

// higher floats order as higher uints, so InterlockedMin keeps the lowest water
uint OrderWater(float height)
{
	const uint bits = asuint(height);
	return (bits & 0x80000000) ? ~bits : bits | 0x80000000;
}

float UnorderWater(uint order)
{
	return asfloat((order & 0x80000000) ? order & 0x7FFFFFFF : ~order);
}

// a water texel takes the lowest water above its bed, so a pool under a higher reach keeps its own level
void SetWater(uint4 cell, uint2 texel, float height)
{
	const uint2 vertex = texel / WaterScale;
	const float2 f = float2(texel - vertex * WaterScale) / WaterScale;
	const float h00 = LandHeight(cell.x, vertex.x, vertex.y);
	const float h10 = LandHeight(cell.x, vertex.x + 1, vertex.y);
	const float h01 = LandHeight(cell.x, vertex.x, vertex.y + 1);
	const float h11 = LandHeight(cell.x, vertex.x + 1, vertex.y + 1);
	const float land = lerp(lerp(h00, h10, f.x), lerp(h01, h11, f.x), f.y);
	if (height >= land)
		InterlockedMin(PlacedWater[SlotCorner(cell.x) * BlockTexels + texel], OrderWater(height));
}

int2 CellTexels(uint4 cell)
{
	return int2(asint(cell.y), asint(cell.z)) * BlockTexels;
}

// a smooth slope per vertex, so the shore fade does not jump at every land triangle, and no water in the block yet
[numthreads(8, 8, 1)] void Clear(uint3 id : SV_DispatchThreadID)
{
	const uint4 cell = Cells[id.z];
	const int x = int(id.x);
	const int y = int(id.y);
	const float height = RingHeight(cell, x, y);
	LandVertices[SlotCorner(cell.x) * CellVertices + id.xy] = float4(height, Gradient(RingHeight(cell, x - 1, y), height, RingHeight(cell, x + 1, y)), Gradient(RingHeight(cell, x, y - 1), height, RingHeight(cell, x, y + 1)), 0.0);
	const uint2 first = SlotCorner(cell.x) * BlockTexels + id.xy * WaterScale;
	for (uint row = 0; row < uint(WaterScale); row++) {
		for (uint column = 0; column < uint(WaterScale); column++) {
			PlacedWater[first + uint2(column, row)] = NoWater;
		}
	}
}

uint MeshIndex(uint i)
{
	const uint word = MeshIndices.Load((i * 2) & ~3u);
	return (i & 1) ? word >> 16 : word & 0xFFFF;
}

// the position starts every vertex as floats, the engine's input layout reads it as R32G32B32A32_FLOAT whatever the desc flags say, then NiTransform: rotate * (point * scale) + translate
float3 MeshVertex(uint index)
{
	const float3 local = asfloat(MeshVertices.Load3(index * VertexStride));
	const float3 scaled = local * Scale;
	return float3(dot(Rotate[0].xyz, scaled), dot(Rotate[1].xyz, scaled), dot(Rotate[2].xyz, scaled)) + Translate.xyz;
}

// one group to a triangle and block, every water texel inside the triangle seen from above takes its height there, a thread to every 64th row
[numthreads(64, 1, 1)] void Trace(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
	const uint ia = MeshIndex(group.x * 3);
	const uint ib = MeshIndex(group.x * 3 + 1);
	const uint ic = MeshIndex(group.x * 3 + 2);
	if (ia >= VertexCount || ib >= VertexCount || ic >= VertexCount)
		return;
	const float3 a = MeshVertex(ia);
	const float3 b = MeshVertex(ib);
	const float3 c = MeshVertex(ic);
	const float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
	if (abs(area) < MinWaterArea)
		return;
	const uint4 cell = Cells[group.z];
	const int2 origin = CellTexels(cell);
	const int minX = max(int(ceil(min(min(a.x, b.x), c.x) / WaterSpacing)) - origin.x, 0);
	const int minY = max(int(ceil(min(min(a.y, b.y), c.y) / WaterSpacing)) - origin.y, 0);
	const int maxX = min(int(floor(max(max(a.x, b.x), c.x) / WaterSpacing)) - origin.x, BlockTexels - 1);
	const int maxY = min(int(floor(max(max(a.y, b.y), c.y) / WaterSpacing)) - origin.y, BlockTexels - 1);
	for (int y = minY + int(lane); y <= maxY; y += 64) {
		const float py = float(origin.y + y) * WaterSpacing;
		for (int x = minX; x <= maxX; x++) {
			const float px = float(origin.x + x) * WaterSpacing;
			const float wa = ((c.x - b.x) * (py - b.y) - (c.y - b.y) * (px - b.x)) / area;
			const float wb = ((a.x - c.x) * (py - c.y) - (a.y - c.y) * (px - c.x)) / area;
			const float wc = 1.0 - wa - wb;
			if (wa < 0.0 || wb < 0.0 || wc < 0.0)
				continue;
			SetWater(cell, uint2(x, y), wa * a.z + wb * b.z + wc * c.z);
		}
	}
}

// a multibound box of a mesh the engine holds no buffers for, from the texel at or before its low edge to the one at or past its high edge
[numthreads(8, 8, 1)] void Box(uint3 id : SV_DispatchThreadID)
{
	const uint4 cell = Cells[id.z];
	const int2 origin = CellTexels(cell);
	const int2 texel = int2(id.xy);
	const int2 low = int2(floor(BoxBounds.xy / WaterSpacing)) - origin;
	const int2 high = int2(ceil(BoxBounds.zw / WaterSpacing)) - origin;
	if (any(texel < low) || any(texel > high))
		return;
	SetWater(cell, id.xy, BoxHeight);
}

// NoLand where no water lay above the bed
[numthreads(8, 8, 1)] void Resolve(uint3 id : SV_DispatchThreadID)
{
	const uint2 texel = SlotCorner(Cells[id.z].x) * BlockTexels + id.xy;
	const uint order = PlacedWater[texel];
	PlacedWater[texel] = order == NoWater ? asuint(NoLand) : asuint(UnorderWater(order));
}
