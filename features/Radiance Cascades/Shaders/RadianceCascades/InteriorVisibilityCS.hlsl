// How much of a new or moved light (main) or of Interior Sun's (sun) reaches the voxel interior's surface cells; one group per brick, one thread per cell.

#include "LightLimitFix/Attenuation.hlsli"
#include "RadianceCascades/Voxels.hlsli"

struct Job
{
	uint slot;
	uint key;         // as kept in a brick's light list
	uint groupStart;  // this light's first group
	uint brickMin;    // packed
	uint brickDims;   // packed
	uint mapSlice;    // the light's slice of the engine's shadow maps, kNoMap for the voxel walk
	float mapBias;
	float radius;       // as traced; a flickering light's own is at times shorter
	float4 mapRows[4];  // world to the light's clip space, row vectors (shadowmapDescriptors[0].lightTransform)
};

Texture3D<uint> BrickMap : register(t0);
StructuredBuffer<uint> CellInfo : register(t1);
StructuredBuffer<uint> CellInstance : register(t2);  // instance + 1 of the mesh covering the cell
StructuredBuffer<uint> BrickCoords : register(t3);
StructuredBuffer<LightLimitFix::Light> Lights : register(t4);  // by slot
StructuredBuffer<uint> SlotKeys : register(t5);                // the key each slot holds this frame, 0 when free
StructuredBuffer<Job> Jobs : register(t6);
Texture2DArray<float> ShadowMaps : register(t7);  // drawn earlier this frame

RWStructuredBuffer<uint> BrickLights : register(u0);     // per brick, kBrickLights keys
RWStructuredBuffer<uint> CellVisibility : register(u1);  // per cell, kVisibilityWords words: the share of each brick light arriving, four bits each
RWStructuredBuffer<uint> VoxelTotals : register(u2);     // debug counters since the build
RWStructuredBuffer<uint> OutCellSun : register(u0);      // per cell, the sun's share reaching each side, a byte each

#include "RadianceCascades/VoxelGrid.hlsli"

static const uint kMaxShadowSteps = 256;
static const uint kMaxSunSteps = 512;
static const uint kNoCut = 0xFFFFFFFFu;
static const int kFixtureReach = 2;  // voxels searched around a light sitting inside its lantern or sconce
static const uint kNoMap = 0xFFFFFFFFu;
static const uint kMapSamples = 4;     // per axis over the lit face
static const float kFacingMin = 0.05;  // a face this edge-on to a light takes no part in the cell's share

groupshared uint gEntry;
groupshared float3 gStart;

// A walk through the voxels: the one it is in, and how far along the ray it leaves it on each axis.
struct Walk
{
	int3 voxel;
	int3 stepDir;
	float3 tMax;
	float3 tDelta;
	float share;   // light still on its way
	uint lastCut;  // the last cutout crossed
};

Walk StartWalk(float3 from, float3 dir)
{
	dir = abs(dir) < 1e-4 ? 1e-4 : dir;
	const float3 inverse = 1.0 / dir;
	Walk walk;
	walk.voxel = (int3)floor(from);
	walk.stepDir = dir > 0 ? 1 : -1;
	walk.tDelta = abs(inverse);
	walk.tMax = (walk.voxel + (dir > 0 ? 1.0 : 0.0) - from) * inverse;
	walk.share = 1.0;
	walk.lastCut = kNoCut;
	return walk;
}

// The current voxel's cell when the voxel is solid, else false.
bool Meets(Walk walk, out uint cell, out uint info)
{
	info = 0;
	[branch] if (FindCell(walk.voxel >> 1, cell))
		info = CellInfo[cell];
	return ((info >> VoxelInCell((uint3)walk.voxel)) & 1u) != 0;
}

// Takes from the walk what its current voxel stops: all of it, or a cutout's closed share once for each mesh it crosses.
void Cross(inout Walk walk)
{
	uint cell;
	uint info;
	[branch] if (Meets(walk, cell, info))
	{
		const float open = CellOpen(info);
		const uint instance = CellInstance[cell];
		const uint cut = instance != 0 ? instance : (0x80000000u | cell);
		if (open <= 0 || cut != walk.lastCut)
			walk.share *= open;
		walk.lastCut = cut;
	}
}

// On to the next voxel; returns how far along the ray that is.
float Advance(inout Walk walk)
{
	const int3 along = walk.tMax.x <= walk.tMax.y && walk.tMax.x <= walk.tMax.z ? int3(1, 0, 0) : (walk.tMax.y <= walk.tMax.z ? int3(0, 1, 0) : int3(0, 0, 1));
	const float t = dot(walk.tMax, along);
	walk.voxel += walk.stepDir * along;
	walk.tMax += walk.tDelta * along;
	return t;
}

uint FindJob(uint group)
{
	uint lo = 0;
	uint hi = JobCount;
	[loop] while (hi - lo > 1)
	{
		const uint mid = (lo + hi) >> 1;
		if (Jobs[mid].groupStart <= group) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	return lo;
}

// A light inside solid starts from the nearest open voxel, so its own fixture doesn't block it and the wall behind still does.
float3 LightStart(float3 light)
{
	const int3 v = (int3)floor(light);
	if (!SolidVoxel(v)) {
		return light;
	}
	float best = 1e30;
	float3 start = light;
	[loop] for (int z = -kFixtureReach; z <= kFixtureReach; ++z)
	{
		[loop] for (int y = -kFixtureReach; y <= kFixtureReach; ++y)
		{
			[loop] for (int x = -kFixtureReach; x <= kFixtureReach; ++x)
			{
				const int3 n = v + int3(x, y, z);
				const float3 d = n + 0.5 - light;
				if (dot(d, d) < best && !SolidVoxel(n)) {
					best = dot(d, d);
					start = n + 0.5;
				}
			}
		}
	}
	return start;
}

// The share of the light arriving at an open voxel; reaching one beside it counts, like a shadow bias.
float Visible(float3 from, float3 to)
{
	const int3 target = (int3)floor(to);
	const float3 ray = to - from;
	const float reach = length(ray) + 2.0;
	Walk walk = StartWalk(from, ray / max(length(ray), 1e-4));
	[loop] for (uint i = 0; i < kMaxShadowSteps; ++i)
	{
		const bool arrived = all(abs(walk.voxel - target) <= 1);
		uint cell;
		uint info;
		// a wall beside the target still shadows it, a cutout there doesn't
		if (arrived)
			return Meets(walk, cell, info) && CellOpen(info) <= 0 ? 0.0 : walk.share;
		Cross(walk);
		if (walk.share <= 0 || Advance(walk) > reach)
			break;
	}
	return walk.share;
}

// A cell with no single open side takes its darkest face toward the light, so a wall's room side never borrows its outside's light.
float FacesVisible(float3 toLight, uint info, int3 c)
{
	const uint front = CellFront(info);
	const uint solid = CellSolid(info);
	float share = 1.0;
	bool facing = false;
	[loop] for (uint f = 0; f < kCellFaces; ++f)
	{
		if ((front & (1u << f)) == 0 || dot(kFaceNormal[f], toLight) <= kFacingMin) {
			continue;
		}
		float sum = 0.0;
		uint count = 0;
		[loop] for (uint v = 0; v < 8; ++v)
		{
			const int3 air = c + int3(v & 1u, (v >> 1) & 1u, v >> 2) + (int3)kFaceNormal[f];
			if (((solid >> v) & 1u) == 0 || SolidVoxel(air)) {
				continue;
			}
			sum += Visible(gStart, air + 0.5);
			++count;
		}
		if (count > 0) {
			share = min(share, sum / count);
			facing = true;
		}
	}
	return facing ? share : 0.0;
}

// The share of the cell's face the engine's own shadow map lights; as in LightLimitFix, outside the spot's frustum is dark.
float MapLit(Job job, float3 toLight, uint info, int3 c, float3 lit)
{
	const uint front = CellFront(info);
	uint face = kCellFaces;
	float best = 0.0;
	[unroll] for (uint f = 0; f < kCellFaces; ++f)
	{
		const float d = dot(kFaceNormal[f], toLight);
		if ((front & (1u << f)) != 0 && d > best) {
			best = d;
			face = f;
		}
	}
	if (face == kCellFaces) {
		return 0.0;
	}
	const float3 n = kFaceNormal[face];
	const uint axis = face >> 1;
	const float3 normalAxis = kFaceNormal[axis * 2];
	const float3 tangentU = kFaceNormal[((axis + 1) % 3) * 2];
	const float3 tangentV = kFaceNormal[((axis + 2) % 3) * 2];
	const float side = dot(n, normalAxis);
	// the surface is where the solid meets the open voxel along the face; samples sit just off it
	float plane = dot(lit, normalAxis) + side * 0.55;
	[unroll] for (uint k = 1; k <= 2; ++k)
	{
		const float3 air = lit + n * k;
		if (!SolidVoxel((int3)floor(air))) {
			plane = floor(dot(air, normalAxis)) + (side > 0.0 ? 0.05 : 0.95);
			break;
		}
	}
	uint width;
	uint height;
	uint slices;
	ShadowMaps.GetDimensions(width, height, slices);
	uint litCount = 0;
	[loop] for (uint s = 0; s < kMapSamples * kMapSamples; ++s)
	{
		const float3 p = (float3)c * (1.0 - normalAxis) + normalAxis * plane + tangentU * ((s % kMapSamples + 0.5) * (2.0 / kMapSamples)) + tangentV * ((s / kMapSamples + 0.5) * (2.0 / kMapSamples));
		const float3 w = GridOrigin + p * kVoxelSize;
		const float4 clip = w.x * job.mapRows[0] + w.y * job.mapRows[1] + w.z * job.mapRows[2] + job.mapRows[3];
		if (clip.w <= 1e-4) {
			continue;
		}
		const float3 ndc = clip.xyz / clip.w;
		if (any(abs(ndc.xy) >= 1.0) || ndc.z < 0.0) {
			continue;
		}
		const uint2 texel = min((uint2)((ndc.xy * 0.5 + 0.5) * float2(width, height)), uint2(width - 1, height - 1));
		litCount += ShadowMaps.Load(int4(texel, job.mapSlice, 0)) >= ndc.z - job.mapBias ? 1u : 0u;
	}
	return litCount / (float)(kMapSamples * kMapSamples);
}

// The brick's entry for this light: the one its slot already holds, else a free or dead one.
uint Claim(uint brick, Job job)
{
	const uint base = brick * kBrickLights;
	[loop] for (uint e = 0; e < kBrickLights; ++e)
	{
		const uint key = BrickLights[base + e];
		if (key != 0 && SlotOf(key) == job.slot) {
			uint was;
			InterlockedCompareExchange(BrickLights[base + e], key, job.key, was);
			if (was == key) {
				return e;
			}
		}
	}
	[loop] for (uint f = 0; f < kBrickLights; ++f)
	{
		const uint key = BrickLights[base + f];
		if (key == 0 || SlotOf(key) >= LightCount || SlotKeys[SlotOf(key)] != key) {
			uint was;
			InterlockedCompareExchange(BrickLights[base + f], key, job.key, was);
			if (was == key) {
				return f;
			}
		}
	}
	return kBrickLights;
}

// The open voxel in front of a cell's solid ones along n, at most two away.
bool FindAir(float3 lit, float3 n, out float3 air)
{
	air = lit + n;
	bool found = !SolidVoxel((int3)floor(air));
	if (!found) {
		air = lit + n * 2.0;
		found = !SolidVoxel((int3)floor(air));
	}
	return found;
}

[numthreads(kBrickCells, 1, 1)] void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	const uint group = gid.y * GroupsX + gid.x;
	const Job job = Jobs[FindJob(group)];
	const uint local = group - job.groupStart;
	const uint3 dims = UnpackBrick(job.brickDims);
	if (local >= dims.x * dims.y * dims.z) {
		return;
	}
	const uint3 b = UnpackBrick(job.brickMin) + uint3(local % dims.x, (local / dims.x) % dims.y, local / (dims.x * dims.y));
	const uint brickId = BrickMap.Load(int4(b, 0));
	if (brickId == 0) {
		return;
	}
	const LightLimitFix::Light light = Lights[job.slot];
	const float3 brickMin = GridOrigin + (float3)b * kBrickSize;
	const float3 d = light.positionWS.xyz - clamp(light.positionWS.xyz, brickMin, brickMin + kBrickSize);
	if (dot(d, d) >= job.radius * job.radius) {
		return;
	}
	const uint brick = brickId - 1;
	const float3 lightPos = (light.positionWS.xyz - GridOrigin) / kVoxelSize;
	if (gi == 0) {
		gEntry = Claim(brick, job);
		gStart = LightStart(lightPos);
	}
	GroupMemoryBarrierWithGroupSync();
	const uint entry = gEntry;
	if (entry >= kBrickLights) {
		if (gi == 0) {
			InterlockedAdd(VoxelTotals[kStatClaimFails], 1u);
		}
		return;
	}

	const uint cell = brick * kBrickCells + gi;
	const uint info = CellInfo[cell];
	const uint front = CellFront(info);
	float arriving = 0.0;
	[branch] if (front != 0)
	{
		const int3 c = CellCoord(PackBrick(b), gi) * 2;
		const float3 lit = c + VoxelCentre(CellSolid(info));
		const float3 open = FrontNormal(front);
		float3 air;
		[branch] if (job.mapSlice != kNoMap)
			arriving = MapLit(job, normalize(lightPos - lit), info, c, lit);
		else if (any(open != 0) && FindAir(lit, normalize(open), air))
			arriving = Visible(gStart, air);
		else arriving = FacesVisible(normalize(lightPos - (c + 1.0)), info, c);
	}
	// only this light's job writes its four bits of the cell
	const uint word = cell * kVisibilityWords + (entry >> 3);
	const uint shift = (entry & 7u) * 4;
	InterlockedAnd(CellVisibility[word], ~(15u << shift));
	InterlockedOr(CellVisibility[word], ((uint)round(saturate(arriving) * 15.0)) << shift);
}

// The share of the sun's light reaching a point: a walk toward it until it leaves the grid, none where the cell goes on beyond.
float SunShare(float3 from)
{
	const int3 gridMax = (int3)(GridDims * kBrickVoxels);
	Walk walk = StartWalk(from, SunDirection);
	[loop] for (uint i = 0; i < kMaxSunSteps && walk.share > 0 && all(walk.voxel >= 0) && all(walk.voxel < gridMax); ++i)
	{
		Cross(walk);
		Advance(walk);
	}
	const uint left = dot((uint3)(walk.voxel < 0), uint3(1, 4, 16)) | dot((uint3)(walk.voxel >= gridMax), uint3(2, 8, 32));
	return (left & CutSides) != 0 ? 0.0 : walk.share;
}

// Traced on the build and when the sun moves.
[numthreads(kBrickCells, 1, 1)] void sun(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	const uint cell = gid.x * kBrickCells + gi;
	const uint info = CellInfo[cell];
	const uint front = CellFront(info);
	uint result = 0;
	[branch] if (front != 0)
	{
		const float3 lit = CellCoord(BrickCoords[gid.x], gi) * 2 + VoxelCentre(CellSolid(info));
		[loop] for (uint side = 0; side < kCellSides; ++side)
		{
			const float3 n = SideNormal(front, side);
			float3 air;
			if (dot(n, SunDirection) > 0.0 && FindAir(lit, n, air))
				result |= (uint)round(SunShare(air) * 255.0) << (8 * side);
		}
	}
	OutCellSun[cell] = result;
}
