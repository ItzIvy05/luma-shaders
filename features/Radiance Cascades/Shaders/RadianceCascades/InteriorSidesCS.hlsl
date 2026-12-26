// Lists the voxel interior's surface sides (collect), their dispatch size (args) and the neighbours each one's surface carries on into (links).

#include "RadianceCascades/Voxels.hlsli"

StructuredBuffer<uint> BrickCoords : register(t0);
StructuredBuffer<uint> CellInfo : register(t1);
Texture3D<uint> BrickMap : register(t2);
ByteAddressBuffer SideArgs : register(t3);
StructuredBuffer<uint> Sides : register(t4);

RWByteAddressBuffer OutSideArgs : register(u0);    // dispatch arguments, then at kSideCount the sides listed
RWStructuredBuffer<uint> OutSides : register(u1);  // cell * kCellSides + side
RWStructuredBuffer<uint> OutLinks : register(u2);  // per listed side: bits 0-3 its neighbours, 4-7 the side read of each, 8-9 the axis it faces along

#include "RadianceCascades/VoxelGrid.hlsli"

[numthreads(kBrickCells, 1, 1)] void collect(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	const uint cell = gid.x * kBrickCells + gi;
	const uint front = CellFront(CellInfo[cell]);
	if (front == 0)
		return;
	const uint sides = TwoSided(front) ? 2 : 1;
	uint at;
	OutSideArgs.InterlockedAdd(kSideCount, sides, at);
	[unroll] for (uint side = 0; side < kCellSides; ++side)
	{
		if (side < sides && at + side < BrickCap * kBrickCells)
			OutSides[at + side] = cell * kCellSides + side;
	}
}

	[numthreads(1, 1, 1)] void args()
{
	const uint count = min(OutSideArgs.Load(kSideCount), BrickCap * kBrickCells);
	OutSideArgs.Store4(0, uint4((count + kSideThreads - 1) / kSideThreads, 1, 1, count));
}

// Whether an exposed voxel at one cell's border along an axis meets one of the next cell's, at most a layer apart along the axis they face.
bool Carries(uint exposed, uint next, uint facing, uint along, bool up)
{
	const uint a = Columns(exposed, facing);
	const uint b = Columns(next, facing);
	const uint shift = 1u << along;
	return ((up ? (a >> shift) & b : a & (b >> shift)) & LowLayer(along)) != 0;
}

[numthreads(kSideThreads, 1, 1)] void links(uint entry : SV_DispatchThreadID) {
	if (entry >= SideArgs.Load(kSideCount))
		return;
	const uint side = Sides[entry];
	const uint cell = side / kCellSides;
	const uint info = CellInfo[cell];
	const float3 n = SideNormal(CellFront(info), side % kCellSides);
	const uint axis = AlongAxis(n);
	uint links = 0;
	[branch] if (axis < 3)
	{
		links = axis << 8;
		const int3 at = CellCoord(BrickCoords[cell / kBrickCells], cell);
		const bool up = dot(n, AxisStep(axis)) > 0.0;
		const int3 ahead = up ? AxisStep(axis) : -AxisStep(axis);
		const uint exposed = Exposed(CellSolid(info), CellSolid(CellInfoAt(at + ahead)), axis, up);
		[unroll] for (uint k = 0; k < 4; ++k)
		{
			const uint along = (axis + 1 + (k >> 1)) % 3;
			const bool forward = (k & 1u) == 0;
			const int3 next = at + (forward ? AxisStep(along) : -AxisStep(along));
			const uint nextInfo = CellInfoAt(next);
			const uint nextFront = CellFront(nextInfo);
			const uint nextSide = SideFacing(nextFront, n);
			if (dot(SideNormal(nextFront, nextSide), n) > 0.9 && Carries(exposed, Exposed(CellSolid(nextInfo), CellSolid(CellInfoAt(next + ahead)), axis, up), axis, along, forward))
				links |= (1u << k) | (nextSide << (4 + k));
		}
	}
	OutLinks[entry] = links;
}
