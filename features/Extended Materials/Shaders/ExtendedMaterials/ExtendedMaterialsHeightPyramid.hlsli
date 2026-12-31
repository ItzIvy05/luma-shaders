#ifndef EXTENDED_MATERIALS_HEIGHT_PYRAMID_HLSLI
#define EXTENDED_MATERIALS_HEIGHT_PYRAMID_HLSLI

#include "ExtendedMaterials/ExtendedMaterialsHeightPyramidLayout.hlsli"

Texture2DArray<float2> TexHeightPyramids : register(t24);

namespace ExtendedMaterials
{
	static const uint HeightSourceMeshParallax = 0;
	static const uint HeightSourceMeshEnvMask = 1;

	inline uint HeightPyramidSlice(uint source)
	{
		const uint packed = Permutation::HeightPyramidSlices[source >> 1];
		return (source & 1) ? (packed >> 16) : (packed & 0xFFFF);
	}

	inline float2 PyramidBounds(uint slice, uint level, float2 uv)
	{
		const uint n = PyramidBaseCells >> level;
		const uint2 cell = min((uint2)(frac(uv) * n), n - 1);
		return TexHeightPyramids.Load(int4(PyramidLevelOrigin(level) + cell, slice, 0));
	}

	inline float2 PyramidBoundsStochastic(uint slice, uint level, float2 uv, StochasticOffsets offsets)
	{
		const uint coarse = min(level + 1, PyramidLevels - 1);
		const float2 a = PyramidBounds(slice, coarse, uv + offsets.offset1);
		const float2 b = PyramidBounds(slice, coarse, uv + offsets.offset2);
		return float2(min(a.x, b.x), max(a.y, b.y));
	}

	inline float2 PyramidSourceLog2Dims(uint slice)
	{
		return round(TexHeightPyramids.Load(int4(PyramidInfoTexel, slice, 0)) * 255.0);
	}

	inline uint PyramidMinLevel(uint slice, float mip)
	{
		const float2 log2Dims = PyramidSourceLog2Dims(slice);
		const float log2TexelsPerCell = min(log2Dims.x, log2Dims.y) - log2((float)PyramidBaseCells);
		const float level = ceil(0.585 + max(mip, 0.0) - log2TexelsPerCell);
		return (uint)clamp(level, 0.0, (float)(PyramidLevels - 1));
	}

	inline float PyramidTexelsPerUV(uint slice, float mip)
	{
		const float2 log2Dims = PyramidSourceLog2Dims(slice);
		return exp2(max(log2Dims.x, log2Dims.y) - max(mip, 0.0));
	}

	inline uint PyramidStartLevelOf(float2 rayUV, uint minLevel, uint baseCells, uint levels)
	{
		const float cells = max(abs(rayUV.x), abs(rayUV.y)) * baseCells;
		return (uint)clamp(ceil(log2(max(cells, 1.0))), (float)minLevel, (float)(levels - 1));
	}

	static const float ParallaxShadowPenumbra = 0.35;
	static const float ParallaxShadowMaxFootprint = 0.1;

	struct ParallaxShadowRay
	{
		float2 uvPerRise;
		float riseMax;
		float footprint;
	};

	inline ParallaxShadowRay MakeParallaxShadowRay(float3 L, float uvPerHeight, float h0, float hMax, float texelUV)
	{
		ParallaxShadowRay ray;
		ray.uvPerRise = L.xy * rcp(saturate(L.z) * 0.7 + 0.3) * uvPerHeight;
		ray.riseMax = max(hMax - h0, 0.0);
		ray.footprint = min(texelUV * rcp(max(length(ray.uvPerRise), 1e-6)), ParallaxShadowMaxFootprint);
		return ray;
	}

	inline float ParallaxShadowTapVisibility(ParallaxShadowRay ray, float h0, float t, float h)
	{
		const float clearance = h0 + t - h;
		return saturate((clearance + ray.footprint) * rcp(t * ParallaxShadowPenumbra + ray.footprint + 1e-5));
	}

	inline float ParallaxShadowFinish(float visibility)
	{
		return visibility * visibility * (3.0 - 2.0 * visibility);
	}

	inline float PyramidCellExit(float2 uv, float n, float2 cellsPerParam)
	{
		const float2 p = frac(uv) * n;
		const float2 cell = floor(p);
		const float2 dist = float2(cellsPerParam.x > 0.0 ? cell.x + 1.0 - p.x : p.x - cell.x, cellsPerParam.y > 0.0 ? cell.y + 1.0 - p.y : p.y - cell.y);
		const float2 param = abs(cellsPerParam) > 1e-7 ? dist * rcp(abs(cellsPerParam)) : 1e30;
		return min(param.x, param.y);
	}

	inline float PyramidCellNudge(float2 cellsPerParam)
	{
		return 0.01 * rcp(max(max(abs(cellsPerParam.x), abs(cellsPerParam.y)), 0.01));
	}
}

#endif
