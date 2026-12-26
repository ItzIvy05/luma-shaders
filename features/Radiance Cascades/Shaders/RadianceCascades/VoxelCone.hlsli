// A 60 degree cone through the voxel interior, by voxel, then cell, then brick; include where VoxelGrid.hlsli can be, with BrickMip, MeetFace and MeetBrick defined.

#ifndef RC_VOXEL_CONE_HLSLI
#define RC_VOXEL_CONE_HLSLI

#include "RadianceCascades/VoxelGrid.hlsli"

static const float kConeTan = 0.57735027;
static const float kConeReach = 2048.0;
static const float kConeOpaque = 0.95;
static const uint kConeSteps = 40;
static const float kNearReach = kVoxelSize * 1.5 + kCellSize * 3.0;  // past here a cone is wider than a brick
static const uint kNearSteps = 24;

// The voxels up to kNearReach: samples a cell apart would skip a one voxel wall. False once the cone is stopped or out of the grid.
bool WalkVoxels(float3 origin, float3 dir, uint ownCell, float weight, inout float alpha)
{
	const float3 p = (origin - GridOrigin) / kVoxelSize;
	int3 voxel = (int3)floor(p);
	const int3 stepDir = dir > 0.0 ? 1 : -1;
	const float3 tDelta = kVoxelSize / max(abs(dir), 1e-6);
	float3 tMax = (dir > 0.0 ? floor(p) + 1.0 - p : p - floor(p)) * tDelta;
	bool open = true;
	[loop] for (uint i = 0; open && i < kNearSteps; ++i)
	{
		const uint axis = tMax.x < tMax.y && tMax.x < tMax.z ? 0 : (tMax.y < tMax.z ? 1 : 2);
		const int3 along = AxisStep(axis);
		if (dot(tMax, along) >= kNearReach)
			break;
		voxel += stepDir * along;
		tMax += tDelta * along;
		if (any(voxel < 0) || any(voxel >= (int3)(GridDims * kBrickVoxels))) {
			open = false;
			break;
		}
		uint cell;
		[branch] if (FindCell(voxel >> 1, cell) && cell != ownCell)
		{
			const uint info = CellInfo[cell];
			[branch] if ((info >> VoxelInCell((uint3)voxel)) & 1u)
			{
				const uint seen = 2 * axis + (dot(dir, along) > 0.0 ? 1u : 0u);
				const float opacity = 1.0 - CellOpen(info);
				[branch] if (CellFront(info) & (1u << seen))
					MeetFace(cell * kCellFaces + seen, weight * (1.0 - alpha) * opacity);
				alpha += (1.0 - alpha) * opacity;
				open = alpha < kConeOpaque;
			}
		}
	}
	return open;
}

float BrickOpacity(uint brick, uint s)
{
	const uint packed = BrickMip[brick * kMipWords + 6 + (s >> 1)];
	return f16tof32((s & 1u) ? packed >> 16 : packed & 0xFFFFu);
}

// A cell's opacity to a cone travelling along s. A cone that starts within the cell's span is only stopped by the voxel layer ahead of it.
float CellOpacity(uint info, uint s, float start)
{
	const uint axis = s >> 1;
	const bool up = (s & 1u) == 0;
	uint solid = CellSolid(info);
	if (up ? start >= 0.0 : start <= 2.0) {
		const bool ahead = up ? start < 1.0 : start > 1.0;
		const uint low = LowLayer(axis);
		solid = ahead && start >= 0.0 && start <= 2.0 ? solid & (up ? low << (1u << axis) : low) : 0;
	}
	return countbits(Columns(solid, axis)) * 0.25 * (1.0 - CellOpen(info));
}

// A brick's prefiltered light holds everything from its far side, so a cone that starts within its span would see what lies behind it.
bool StartsInside(float3 brickMin, float3 dir, float3 origin)
{
	const bool3 inside = dir > 0.0 ? origin > brickMin : origin < brickMin + kBrickSize;
	return any(inside && abs(dir) > 1e-3);
}

// Everything a cone meets, front to back until it is stopped.
void WalkCone(float3 origin, float3 dir, uint ownCell, float weight)
{
	float alpha = 0;
	const bool open = WalkVoxels(origin, dir, ownCell, weight, alpha);
	const uint3 s = uint3(0, 2, 4) + (dir < 0.0 ? 1u : 0u);
	// a ray crossing a slab is stopped by it at any angle, so opacity is the strongest axis the ray crosses
	const float3 crossing = saturate(abs(dir) * 2.0);
	float t = kNearReach;
	[loop] for (uint i = 0; open && i < kConeSteps && t < kConeReach && alpha < kConeOpaque; ++i)
	{
		const float3 pos = origin + dir * t;
		const float3 grid = (pos - GridOrigin) / kBrickSize;
		if (any(grid < 0.0) || any(grid >= (float3)GridDims))
			break;
		const float3 brickMin = GridOrigin + floor(grid) * kBrickSize;
		const bool coarse = !StartsInside(brickMin, dir, origin);
		t += coarse ? kBrickSize : kCellSize;
		const int3 at = (int3)floor(grid * 4.0);
		uint cell;
		if (!FindCell(at, cell))
			continue;
		const uint brick = cell / kBrickCells;
		const uint info = CellInfo[cell];
		const float3 start = (origin - GridOrigin) / kVoxelSize - (float3)(at * 2);
		float3 opacity = 0;
		[unroll] for (uint x = 0; x < 3; ++x)
		{
			if (dir[x] != 0.0)
				opacity[x] = coarse ? BrickOpacity(brick, s[x]) : CellOpacity(info, s[x], start[x]);
		}
		const float stopped = max(max(opacity.x * crossing.x, opacity.y * crossing.y), opacity.z * crossing.z);
		const float share = weight * (1.0 - alpha) * stopped / max(dot(crossing, opacity), 1e-4);
		[unroll] for (uint y = 0; y < 3; ++y)
		{
			const uint seen = s[y] ^ 1u;
			[branch] if (opacity[y] > 0.0)
			{
				[branch] if (coarse)
					MeetBrick(brick, s[y], share * crossing[y]);
				else if (CellFront(info) & (1u << seen))
					MeetFace(cell * kCellFaces + seen, share * crossing[y] * opacity[y]);
			}
		}
		alpha += (1.0 - alpha) * stopped;
	}
}

#endif
