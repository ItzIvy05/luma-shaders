// The voxel interior's bricks as a cone sees them travelling along each axis direction; one group per brick, one thread per direction and column of cells.

#include "RadianceCascades/Interior.hlsli"
#include "RadianceCascades/Voxels.hlsli"

StructuredBuffer<uint> CellInfo : register(t0);
StructuredBuffer<uint> CellRadiance : register(t1);

RWStructuredBuffer<uint> BrickMip : register(u0);

static const uint kColumns = 16;

groupshared float4 gColumn[kCellFaces * kColumns];
groupshared float gOpacity[kCellFaces];

// A cell's light and opacity to a cone travelling along s: it meets the face looking back at it, and a cell without one blocks unlit.
float4 CellSample(uint cell, uint s)
{
	const uint info = CellInfo[cell];
	const float opacity = countbits(Columns(CellSolid(info), s >> 1)) * 0.25 * (1.0 - CellOpen(info));
	const uint seen = s ^ 1u;
	float3 light = 0;
	[branch] if (CellFront(info) & (1u << seen))
		light = UnpackRadiance(CellRadiance[cell * kCellFaces + seen]);
	return float4(light * opacity, opacity);
}

[numthreads(kCellFaces * kColumns, 1, 1)] void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	const uint brick = gid.x;
	const uint s = gi / kColumns;
	const uint u = gi & 3u;
	const uint v = (gi >> 2) & 3u;
	const uint axis = s >> 1;
	float4 column = 0;
	[unroll] for (uint k = 0; k < 4; ++k)
	{
		const uint depth = (s & 1u) ? 3 - k : k;
		const uint3 at = axis == 0 ? uint3(depth, u, v) : (axis == 1 ? uint3(v, depth, u) : uint3(u, v, depth));
		column += (1.0 - column.a) * CellSample(brick * kBrickCells + CellInBrick(at), s);
	}
	gColumn[gi] = column;
	GroupMemoryBarrierWithGroupSync();

	if (gi < kCellFaces) {
		float4 sum = 0;
		[unroll] for (uint c = 0; c < kColumns; ++c)
			sum += gColumn[gi * kColumns + c];
		sum /= kColumns;
		gOpacity[gi] = sum.a;
		BrickMip[brick * kMipWords + gi] = PackRadiance(sum.rgb);
	}
	GroupMemoryBarrierWithGroupSync();

	if (gi < 3)
		BrickMip[brick * kMipWords + 6 + gi] = f32tof16(gOpacity[gi * 2]) | (f32tof16(gOpacity[gi * 2 + 1]) << 16);
}
