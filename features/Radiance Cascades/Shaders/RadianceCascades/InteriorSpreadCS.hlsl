// Averages the light each side of the voxel interior gathered with the neighbours its surface carries on into (InteriorSidesCS), one round per dispatch.

#include "RadianceCascades/Interior.hlsli"
#include "RadianceCascades/Voxels.hlsli"

StructuredBuffer<uint> BrickCoords : register(t0);
StructuredBuffer<uint> CellInfo : register(t1);
Texture3D<uint> BrickMap : register(t2);
ByteAddressBuffer SideArgs : register(t3);
StructuredBuffer<uint> Sides : register(t4);
StructuredBuffer<uint> Links : register(t5);
StructuredBuffer<uint> Source : register(t6);  // RGB9E5, kCellSides per cell

RWStructuredBuffer<uint> Output : register(u0);

#include "RadianceCascades/VoxelGrid.hlsli"

[numthreads(kSideThreads, 1, 1)] void main(uint entry : SV_DispatchThreadID) {
	if (entry >= SideArgs.Load(kSideCount))
		return;
	const uint side = Sides[entry];
	const uint links = Links[entry];
	uint packed = Source[side];
	[branch] if ((links & 15u) != 0)
	{
		const uint cell = side / kCellSides;
		const int3 at = CellCoord(BrickCoords[cell / kBrickCells], cell);
		float3 sum = UnpackRadiance(packed);
		[unroll] for (uint k = 0; k < 4; ++k)
		{
			[branch] if (links & (1u << k))
			{
				const int3 along = AxisStep(((links >> 8) + 1 + (k >> 1)) % 3);
				uint next;
				FindCell(at + ((k & 1u) == 0 ? along : -along), next);
				sum += UnpackRadiance(Source[next * kCellSides + ((links >> (4 + k)) & 1u)]);
			}
		}
		packed = PackRadiance(sum / (1.0 + countbits(links & 15u)));
	}
	Output[side] = packed;
}
