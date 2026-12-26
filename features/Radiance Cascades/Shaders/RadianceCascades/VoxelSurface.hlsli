// The light the voxel interior gathered, read at a point on a surface; include where VoxelGrid.hlsli can be, with CellRadiance and CellBounce declared.

#ifndef RC_VOXEL_SURFACE_HLSLI
#define RC_VOXEL_SURFACE_HLSLI

#include "RadianceCascades/VoxelGrid.hlsli"

static const uint kWalkCorners = 4;
static const uint kBlendCells = 8;
static const float kFaceFull = 0.25;     // walk weight from which the point's own faces carry all its light; below it the cell blend fills in (actors, clutter)
static const float kSurfaceFull = 0.25;  // cell weight below which the blend fades; a point on a wall or floor has about 0.5
static const uint kOpenSteps = 4;        // samples between a point and the air over a cell, under a voxel apart
static const float kTopSlack = 0.5;      // voxels a point may sit under a top's solid centre; the surface lies anywhere in its voxel

// The light a voxel's cell gathered for the side facing n; w 0 when the cell has none that way.
float4 FaceLight(int3 v, float3 n)
{
	float4 light = 0;
	uint cell;
	[branch] if (FindCell(v >> 1, cell))
	{
		const uint front = CellFront(CellInfo[cell]);
		if (front != 0) {
			const uint side = SideFacing(front, n);
			if (dot(SideNormal(front, side), n) > 0.0)
				light = float4(UnpackRadiance(CellBounce[cell * kCellSides + side]), 1.0);
		}
	}
	return light;
}

// The solid voxel whose face along e meets air, in the column through c, nearest depth d along e's axis; w 0 when the column has none within a voxel.
int4 ExposedVoxel(int3 c, int3 e, float d)
{
	const bool b0 = SolidVoxel(c - e);
	const bool b1 = SolidVoxel(c);
	const bool b2 = SolidVoxel(c + e);
	const bool b3 = SolidVoxel(c + 2 * e);
	const int axisValue = dot(c, abs(e));
	const int sign = dot(e, int3(1, 1, 1));
	const float faceShift = sign > 0 ? 1.0 : 0.0;
	int4 result = 0;
	float best = 1e9;
	if (b1 && !b2) {
		best = abs(axisValue + faceShift - d);
		result = int4(c, 1);
	}
	if (b2 && !b3 && abs(axisValue + sign + faceShift - d) < best) {
		best = abs(axisValue + sign + faceShift - d);
		result = int4(c + e, 1);
	}
	if (b0 && !b1 && abs(axisValue - sign + faceShift - d) < best)
		result = int4(c - e, 1);
	return result;
}

bool OpenBetween(float3 a, float3 b)
{
	bool open = true;
	[loop] for (uint i = 1; i <= kOpenSteps && open; ++i)
		open = !SolidVoxel((int3)floor(lerp(a, b, i / (float)kOpenSteps)));
	return open;
}

// One of the four exposed voxel faces round the point in its own plane, weighted.
float4 WalkSurface(float3 surfaceAbs, float3 nWS, uint corner)
{
	const float3 an = abs(nWS);
	const uint axis = an.x >= an.y && an.x >= an.z ? 0 : (an.y >= an.z ? 1 : 2);
	const int3 ea = int3(axis == 0, axis == 1, axis == 2);
	const int3 eu = int3(axis == 2, axis == 0, axis == 1);
	const int3 ew = int3(axis == 1, axis == 2, axis == 0);
	const int3 facing = dot(nWS, (float3)ea) >= 0.0 ? ea : -ea;
	const float3 pv = (surfaceAbs - GridOrigin) / kVoxelSize;
	const float depth = dot(pv, (float3)ea);
	const float2 grid = float2(dot(pv, (float3)eu), dot(pv, (float3)ew)) - 0.5;
	const int2 base = (int2)floor(grid);
	const int2 o = int2(corner & 1, corner >> 1);
	const float2 weight = lerp(1.0 - (grid - base), grid - base, (float2)o);
	float4 light = 0;
	const int4 exposed = ExposedVoxel(ea * (int)floor(depth) + eu * (base.x + o.x) + ew * (base.y + o.y), facing, depth);
	[branch] if (exposed.w != 0)
	{
		light = FaceLight(exposed.xyz, (float3)facing);
		light = float4(light.rgb * light.a, light.a) * (weight.x * weight.y);
	}
	return light;
}

// Some of the eight cells round the point, each as much as its side faces like the surface; where few do, the tops the point stands on fill in.
float4 BlendSurface(float3 surfaceAbs, float3 nWS, uint first, uint count)
{
	const float3 grid = (surfaceAbs - GridOrigin) / kCellSize - 0.5;
	const int3 base = (int3)floor(grid);
	const float3 f = grid - base;
	const float3 pv = (surfaceAbs - GridOrigin) / kVoxelSize;
	const int3 v = (int3)floor(pv);
	const int3 up = int3(0, 0, 1);
	// the voxels' own surfaces (posts, beams, walls) carry on above or below the point and keep to the sides they face
	const bool inside = SolidVoxel(v);
	const bool loose = !inside || (!SolidVoxel(v - up) && !SolidVoxel(v + up));
	const float3 start = inside ? pv + up : pv;
	float4 sum = 0;
	[loop] for (uint corner = first; corner < first + count; ++corner)
	{
		const int3 o = int3(corner & 1, (corner >> 1) & 1, corner >> 2);
		const int3 ci = base + o;
		uint cell;
		if (!FindCell(ci, cell))
			continue;
		const uint info = CellInfo[cell];
		const uint front = CellFront(info);
		if (front == 0)
			continue;
		const uint side = SideFacing(front, nWS);
		const float facing = saturate(dot(SideNormal(front, side), nWS));
		const float3 tri = lerp(1.0 - f, f, (float3)o);
		const float w = tri.x * tri.y * tri.z * facing * facing;
		[branch] if (w > 0.0)
			sum += w * float4(UnpackRadiance(CellBounce[cell * kCellSides + side]), 1.0);
		const float rest = tri.x * tri.y * tri.z - w;
		const uint top = SideFacing(front, (float3)up);
		[branch] if (loose && rest > 1e-4 && SideNormal(front, top).z > 0.9)
		{
			const float3 centre = (float3)(ci * 2) + VoxelCentre(CellSolid(info));
			const float slack = ThinAxis(front) < 3 ? 0.0 : kTopSlack;
			[branch] if (pv.z - centre.z > -slack && OpenBetween(start, centre + up))
			{
				// a surface tilted from a top sees (1 + cos) / 2 of the light arriving at it and the top itself over the rest
				const float3 arriving = UnpackRadiance(CellBounce[cell * kCellSides + top]);
				const float3 leaving = UnpackRadiance(CellRadiance[cell * kCellFaces + 4]);
				sum += rest * float4(lerp(leaving, arriving, 0.5 + 0.5 * nWS.z), 1.0);
			}
		}
	}
	return sum;
}

// The point's light from the sums over WalkSurface and BlendSurface; the blend is only read under kFaceFull of walk weight.
float3 SurfaceLight(float4 walk, float4 blend)
{
	const float3 own = walk.rgb / max(walk.w, 1e-6);
	return walk.w < kFaceFull ? lerp(blend.rgb / max(blend.w, kSurfaceFull), own, walk.w / kFaceFull) : own;
}

#endif
