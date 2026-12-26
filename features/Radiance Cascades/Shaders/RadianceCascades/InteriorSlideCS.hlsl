// The grid moves on by a block: the bricks it leaves give back their slots, emptied, and the rest count from its new corner. One group per slot, one thread per cell.

#include "RadianceCascades/Voxels.hlsli"

Texture3D<uint> BrickMap : register(t0);  // as before the move

RWStructuredBuffer<uint> BrickCoords : register(u0);
RWStructuredBuffer<uint> FreeBricks : register(u1);  // as in InteriorVoxelizeCS
RWStructuredBuffer<uint> CellInfo : register(u2);
RWStructuredBuffer<uint> CellInstance : register(u3);
RWStructuredBuffer<uint> TintSums : register(u4);  // as in InteriorVoxelizeCS
RWStructuredBuffer<uint> CellBounce : register(u5);
RWStructuredBuffer<uint> BrickLights : register(u6);

groupshared uint gLeft;

[numthreads(kBrickCells, 1, 1)] void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	const uint slot = gid.x;
	if (gi == 0) {
		const uint3 b = UnpackBrick(BrickCoords[slot]);
		const bool held = BrickMap[b] == slot + 1;
		const bool stays = all(b >= RegionMin) && all(b < RegionMax);
		gLeft = held && !stays ? 1u : 0u;
		if (held && stays)
			BrickCoords[slot] = PackBrick(b + GridDims - RegionMax - RegionMin);
		if (gLeft) {
			uint before;
			InterlockedAdd(FreeBricks[0], 1u, before);
			FreeBricks[before + 1] = slot;
		}
	}
	GroupMemoryBarrierWithGroupSync();
	if (gLeft == 0)
		return;

	const uint cell = slot * kBrickCells + gi;
	CellInfo[cell] = 0;
	CellInstance[cell] = 0;
	[unroll] for (uint w = 0; w < 4; ++w)
		TintSums[cell * kCellFaces + w] = 0;
	[unroll] for (uint side = 0; side < kCellSides; ++side)
		CellBounce[cell * kCellSides + side] = 0;
	if (gi < kBrickLights)
		BrickLights[slot * kBrickLights + gi] = 0;
}
