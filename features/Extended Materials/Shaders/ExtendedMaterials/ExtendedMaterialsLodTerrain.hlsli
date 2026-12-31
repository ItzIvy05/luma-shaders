#ifndef EM_LOD_TERRAIN_HLSLI
#define EM_LOD_TERRAIN_HLSLI

#define EM_LOD_TERRAIN_CELLS 32
#define EM_LOD_TERRAIN_CELL_UNITS 4096.0
#define EM_LOD_TERRAIN_QUAD_UNITS 2048.0
#define EM_LOD_TERRAIN_VERTEX_UNITS 128.0

Texture2D<uint4> LodTerrainData : register(t27);

cbuffer LodTerrain : register(b13)
{
	float4 LodTerrainWindow;
	int4 LodTerrainCell;
	float4 LodBakeRect;
	float4 VTBakeRect;
	float4 LodTerrainEye;
	float4 LodTerrainSpecPower[32];
	float4 LodTerrainPbr[128];
	uint4 LodTerrainHiddenQuads[EM_LOD_TERRAIN_CELLS];
};

bool LodTerrainHidden(float2 world)
{
	const int2 quad = (int2)floor(world / EM_LOD_TERRAIN_QUAD_UNITS);
	const uint2 slot = (uint2)((quad >> 1) & (EM_LOD_TERRAIN_CELLS - 1));
	const uint2 q = (uint2)(quad & 1);
	return (LodTerrainHiddenQuads[slot.y][slot.x >> 3] >> ((slot.x & 7) * 4 + q.y * 2 + q.x)) & 1;
}

bool LodTerrainQuad(int2 quad, uint2 v, out int2 vertexTexel, out uint2 slices)
{
	const int2 cell = (int2)floor(quad * 0.5);
	const int2 rel = cell - LodTerrainCell.xy;
	const uint2 slot = (uint2)(cell & (EM_LOD_TERRAIN_CELLS - 1));
	const uint2 q = (uint2)(quad - cell * 2);
	const int2 quadTexel = int2((slot.x * 2 + q.x) * 2, EM_LOD_TERRAIN_CELLS * 34 + slot.y * 2 + q.y);
	vertexTexel = int2(slot * 34 + q * 17 + v);
	slices = LodTerrainData.Load(int3(quadTexel, 0)).xy;
	const uint key = (uint(cell.x) & 0xFFFF) | (uint(cell.y) << 16);
	return LodTerrainWindow.z != 0.0 && all(rel >= 0) && all(rel < EM_LOD_TERRAIN_CELLS) && LodTerrainData.Load(int3(quadTexel + int2(1, 0), 0)).x == key;
}

bool LodTerrainElevation(float2 world, out float z, out float3 normal)
{
	z = 0.0;
	normal = float3(0, 0, 1);
	const float2 p = world / EM_LOD_TERRAIN_VERTEX_UNITS;
	const int2 g = (int2)floor(p);
	const float2 f = p - g;
	const int2 quad = (int2)floor(g / 16.0);
	int2 texel;
	uint2 unusedSlices;
	bool found = LodTerrainQuad(quad, uint2(g - quad * 16), texel, unusedSlices);
	[branch] if (found)
	{
		const float h00 = asfloat(LodTerrainData.Load(int3(texel, 0)).z);
		const float h10 = asfloat(LodTerrainData.Load(int3(texel + int2(1, 0), 0)).z);
		const float h01 = asfloat(LodTerrainData.Load(int3(texel + int2(0, 1), 0)).z);
		const float h11 = asfloat(LodTerrainData.Load(int3(texel + int2(1, 1), 0)).z);
		z = lerp(lerp(h00, h10, f.x), lerp(h01, h11, f.x), f.y);
		const float2 slope = float2(lerp(h10 - h00, h11 - h01, f.y), lerp(h01 - h00, h11 - h10, f.x)) / EM_LOD_TERRAIN_VERTEX_UNITS;
		normal = normalize(float3(-slope, 1.0));
		found = min(min(h00, h10), min(h01, h11)) > -1e30;
	}
	return found;
}

#define EM_LOD_TERRAIN_SNAP_CELLS 8.0
#define EM_LOD_TERRAIN_SNAP_FADE_CELLS 2.0
#define EM_LOD_TERRAIN_SKIRT_DEPTH 128.0

float LodTerrainSnap(float3 world)
{
	const float cells = max(abs(world.x), abs(world.y)) / EM_LOD_TERRAIN_CELL_UNITS;
	const float weight = LodTerrainEye.w * saturate((EM_LOD_TERRAIN_SNAP_CELLS + EM_LOD_TERRAIN_SNAP_FADE_CELLS - cells) / EM_LOD_TERRAIN_SNAP_FADE_CELLS);
	float offset = 0.0;
	[branch] if (weight > 0.0)
	{
		float landZ;
		float3 unusedNormal;
		if (LodTerrainElevation(world.xy + LodTerrainEye.xy, landZ, unusedNormal)) {
			const float height = landZ - LodTerrainEye.z - world.z;
			offset = height < EM_LOD_TERRAIN_SKIRT_DEPTH ? height * weight : 0.0;
		}
	}
	return offset;
}

#endif
