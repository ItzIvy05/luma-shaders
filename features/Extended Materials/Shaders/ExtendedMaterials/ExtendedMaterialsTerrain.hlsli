// Landscape height sampling and blending (namespace ExtendedMaterials, LANDSCAPE).

#ifndef EXTENDED_MATERIALS_TERRAIN_HLSLI
#define EXTENDED_MATERIALS_TERRAIN_HLSLI

#if defined(EM_VT_BAKE)
#	define EM_TERRAIN_LAYERS 8
#	define EM_TERRAIN_WEIGHTS2 float4
#	define EM_TERRAIN_WEIGHTS2_SWIZZLE xyzw

static float2 terrainUvDdx = 0.0;
static float2 terrainUvDdy = 0.0;
#else
#	define EM_TERRAIN_LAYERS 6
#	define EM_TERRAIN_WEIGHTS2 float2
#	define EM_TERRAIN_WEIGHTS2_SWIZZLE xy
#endif

// maxTexDim is for POM step sizing (one GetDimensions).
void InitializeTerrainMipLevels(float2 coords, out float mipLevels[EM_TERRAIN_LAYERS], out float maxTexDim)
{
	float2 textureDims;
	TexColorSampler.GetDimensions(textureDims.x, textureDims.y);
	maxTexDim = max(textureDims.x, textureDims.y);
	float mip = GetMipLevelFromDims(coords, textureDims);
	[unroll] for (uint i = 0; i < EM_TERRAIN_LAYERS; i++)
		mipLevels[i] = mip;
#if defined(EM_VT_BAKE)
	terrainUvDdx = ddx(coords);
	terrainUvDdy = ddy(coords);
#endif
}

inline float4 TerrainParallaxTexSample(Texture2D tex, float2 uv, float mipLevel, StochasticOffsets sharedOffset, uint layerIndex)
{
#if defined(EM_VT_BAKE)
	float2 dims;
	tex.GetDimensions(dims.x, dims.y);
#	if !defined(TRUE_PBR)
	dims /= 2.0;
#	endif
	mipLevel = GetMipLevelFromTexelGradients(terrainUvDdx * dims, terrainUvDdy * dims);
#endif
#if defined(TERRAIN_VARIATION)
	return StochasticEffectParallax(tex, SampTerrainParallaxSampler, uv, mipLevel, sharedOffset);
#else
	return tex.SampleLevel(SampTerrainParallaxSampler, uv, mipLevel);
#endif
}

#include "ExtendedMaterials/ExtendedMaterialsTerrainBlend.hlsli"

#if !defined(TRUE_PBR)
#	define EM_TERRAIN_OPAQUE_ALPHA (254.5 / 255.0)
#	define EM_TERRAIN_LAST_MIP 15.0

float TerrainColorHeight(Texture2D tex, float2 uv, float mipLevel, StochasticOffsets sharedOffset, uint layerIndex)
{
	float height = TerrainParallaxTexSample(tex, uv, mipLevel, sharedOffset, layerIndex).w;
	[branch] if (height >= EM_TERRAIN_OPAQUE_ALPHA)
	{
		if (tex.SampleLevel(SampTerrainParallaxSampler, uv, EM_TERRAIN_LAST_MIP).w >= EM_TERRAIN_OPAQUE_ALPHA)
			height = EM_TERRAIN_NEUTRAL_HEIGHT;
	}
	return height;
}
#endif

// Skip layers whose weight × HeightScale is below this fraction of the dominant layer.
// Only used for linear height blends; vertex weights fade smoothly before the gate trips.
static const float TERRAIN_LAYER_GATE_EPS = 0.02;

inline float TerrainMaxWeightedHeightScaleW(float4 w1, EM_TERRAIN_WEIGHTS2 w2, DisplacementParams params[EM_TERRAIN_LAYERS])
{
	float scale = max(params[0].HeightScale * w1.x, max(params[1].HeightScale * w1.y, max(params[2].HeightScale * w1.z, max(params[3].HeightScale * w1.w, max(params[4].HeightScale * w2.x, params[5].HeightScale * w2.y)))));
#if defined(EM_VT_BAKE)
	scale = max(scale, max(params[6].HeightScale * w2.z, params[7].HeightScale * w2.w));
#endif
	return scale;
}

// Gate for march / secant / shadows (heightBlend ≤ 1). Height-sharpened passes keep every
// layer so small weights can still rise.
inline float TerrainLayerGateThreshold(float heightBlend, float4 w1, EM_TERRAIN_WEIGHTS2 w2, DisplacementParams params[EM_TERRAIN_LAYERS])
{
	return heightBlend <= 1.0 ? TERRAIN_LAYER_GATE_EPS * TerrainMaxWeightedHeightScaleW(w1, w2, params) : 0.0;
}

float TerrainWeightedHeightSum(float heights[EM_TERRAIN_LAYERS], float weights[EM_TERRAIN_LAYERS])
{
	float totalHeight = 0;
	[unroll] for (int i = 0; i < EM_TERRAIN_LAYERS; i++)
	{
		totalHeight += heights[i] * weights[i];
	}
	return totalHeight;
}

void NormalizeTerrainWeights(inout float weights[EM_TERRAIN_LAYERS])
{
	float wsum = 0;
	[unroll] for (int i = 0; i < EM_TERRAIN_LAYERS; i++)
	{
		wsum += weights[i];
	}
	float invwsum = rcp(max(wsum, 1e-6));
	[unroll] for (int j = 0; j < EM_TERRAIN_LAYERS; j++)
	{
		weights[j] *= invwsum;
	}
}

void GetNormalizedTerrainWeights(float4 w1, EM_TERRAIN_WEIGHTS2 w2, out float weights[EM_TERRAIN_LAYERS])
{
	weights[0] = w1.x;
	weights[1] = w1.y;
	weights[2] = w1.z;
	weights[3] = w1.w;
	weights[4] = w2.x;
	weights[5] = w2.y;
#if defined(EM_VT_BAKE)
	weights[6] = w2.z;
	weights[7] = w2.w;
#endif
	NormalizeTerrainWeights(weights);
}

void CopyTerrainWeights(float src[EM_TERRAIN_LAYERS], out float dst[EM_TERRAIN_LAYERS])
{
	[unroll] for (int i = 0; i < EM_TERRAIN_LAYERS; i++)
	{
		dst[i] = src[i];
	}
}

struct TerrainHeightBlend
{
	float heightBlend;
	float logHeightBlend;
	float layerGateThreshold;
	float baseWeights[EM_TERRAIN_LAYERS];
	float logBaseWeights[EM_TERRAIN_LAYERS];
};

TerrainHeightBlend PrepareTerrainHeightBlend(float blendFactor, float4 w1, EM_TERRAIN_WEIGHTS2 w2, DisplacementParams params[EM_TERRAIN_LAYERS])
{
	TerrainHeightBlend blend;
	blend.heightBlend = 1 + blendFactor * HEIGHT_POWER;
	blend.logHeightBlend = log2(blend.heightBlend);
	blend.layerGateThreshold = TerrainLayerGateThreshold(blend.heightBlend, w1, w2, params);
	GetNormalizedTerrainWeights(w1, w2, blend.baseWeights);
	[unroll] for (int i = 0; i < EM_TERRAIN_LAYERS; i++)
	{
		blend.logBaseWeights[i] = log2(abs(blend.baseWeights[i]));
	}
	return blend;
}

// pow(w * heightBlend^(HEIGHT_MULT * h), heightBlend), renormalized.
void SharpenTerrainWeights(TerrainHeightBlend blend, float heights[EM_TERRAIN_LAYERS], out float weights[EM_TERRAIN_LAYERS])
{
	float hMin = heights[0];
	float hMax = heights[0];
	[unroll] for (int i = 1; i < EM_TERRAIN_LAYERS; i++)
	{
		hMin = min(hMin, heights[i]);
		hMax = max(hMax, heights[i]);
	}

	[branch] if ((hMax - hMin) > 1e-3)
	{
		// pow(w * heightBlend^(HEIGHT_MULT * h), heightBlend)
		// = exp2(heightBlend * (log2(w) + HEIGHT_MULT * h * log2(heightBlend)))
		[unroll] for (int j = 0; j < EM_TERRAIN_LAYERS; j++)
		{
			float logWeight = blend.logBaseWeights[j] + (HEIGHT_MULT * heights[j]) * blend.logHeightBlend;
			weights[j] = min(100, exp2(blend.heightBlend * logWeight));
		}
		NormalizeTerrainWeights(weights);
	}
	else
	{
		CopyTerrainWeights(blend.baseWeights, weights);
	}
}

void ProcessTerrainHeightWeights(TerrainHeightBlend blend, float heights[EM_TERRAIN_LAYERS], out float weights[EM_TERRAIN_LAYERS], out float totalHeight)
{
	[branch] if (blend.heightBlend > 1.0)
	{
		SharpenTerrainWeights(blend, heights, weights);
		const float c = HEIGHT_MULT * blend.logHeightBlend;
		float logits[EM_TERRAIN_LAYERS];
		float m = -1e30;
		[unroll] for (int i = 0; i < EM_TERRAIN_LAYERS; i++)
		{
			logits[i] = max(blend.logBaseWeights[i], -64.0) + c * heights[i];
			m = max(m, logits[i]);
		}
		float sum = 0.0;
		float norm = 0.0;
		[unroll] for (int j = 0; j < EM_TERRAIN_LAYERS; j++)
		{
			sum += exp2(blend.heightBlend * (logits[j] - m));
			norm += exp2(blend.heightBlend * max(blend.logBaseWeights[j], -64.0));
		}
		totalHeight = (m + (log2(sum) - log2(max(norm, 1e-30))) * rcp(blend.heightBlend)) * rcp(max(c, 1e-6));
	}
	else
	{
		CopyTerrainWeights(blend.baseWeights, weights);
		totalHeight = TerrainWeightedHeightSum(heights, weights);
	}
}

#if defined(TRUE_PBR)

// Pass fully scoped PBR::TerrainFlags; FXC does not expand macros inside `::`.
#	define EM_TERRAIN_LAYER_SCALAR(N, TILEFLAG, TEX, WGT)                                                                     \
		[branch] if ((PBRFlags & (TILEFLAG)) != 0 && (WGT) > 0.01 && (WGT) * params[N].HeightScale >= layerGateThreshold)      \
		{                                                                                                                      \
			heights[N] = ScaleDisplacement(TerrainParallaxTexSample(TEX, coords, mipLevels[N], sharedOffset, N).x, params[N]); \
		}

#	define EM_TERRAIN_FOREACH_LAYER(M)                                                      \
		M(0, PBR::TerrainFlags::LandTile0HasDisplacement, TexLandDisplacement0Sampler, w1.x) \
		M(1, PBR::TerrainFlags::LandTile1HasDisplacement, TexLandDisplacement1Sampler, w1.y) \
		M(2, PBR::TerrainFlags::LandTile2HasDisplacement, TexLandDisplacement2Sampler, w1.z) \
		M(3, PBR::TerrainFlags::LandTile3HasDisplacement, TexLandDisplacement3Sampler, w1.w) \
		M(4, PBR::TerrainFlags::LandTile4HasDisplacement, TexLandDisplacement4Sampler, w2.x) \
		M(5, PBR::TerrainFlags::LandTile5HasDisplacement, TexLandDisplacement5Sampler, w2.y)

#else

#	define EM_TERRAIN_LAYER_SCALAR(N, THFLAG, THSAMPLER, COLSAMPLER, WGT)                                                               \
		if ((WGT) > 0.01 && (WGT) * params[N].HeightScale >= layerGateThreshold) {                                                       \
			[branch] if ((Permutation::ExtraFeatureDescriptor & (THFLAG)) != 0)                                                          \
			{                                                                                                                            \
				heights[N] = ScaleDisplacement(TerrainParallaxTexSample(THSAMPLER, coords, mipLevels[N], sharedOffset, N).x, params[N]); \
			}                                                                                                                            \
			else                                                                                                                         \
			{                                                                                                                            \
				heights[N] = ScaleDisplacement(TerrainColorHeight(COLSAMPLER, coords, mipLevels[N], sharedOffset, N), params[N]);        \
			}                                                                                                                            \
		}

#	define EM_TERRAIN_FOREACH_LAYER(M)                                                                                 \
		M(0, Permutation::ExtraFeatureFlags::THLand0HasDisplacement, TexLandTHDisp0Sampler, TexColorSampler, w1.x)      \
		M(1, Permutation::ExtraFeatureFlags::THLand1HasDisplacement, TexLandTHDisp1Sampler, TexLandColor2Sampler, w1.y) \
		M(2, Permutation::ExtraFeatureFlags::THLand2HasDisplacement, TexLandTHDisp2Sampler, TexLandColor3Sampler, w1.z) \
		M(3, Permutation::ExtraFeatureFlags::THLand3HasDisplacement, TexLandTHDisp3Sampler, TexLandColor4Sampler, w1.w) \
		M(4, Permutation::ExtraFeatureFlags::THLand4HasDisplacement, TexLandTHDisp4Sampler, TexLandColor5Sampler, w2.x) \
		M(5, Permutation::ExtraFeatureFlags::THLand5HasDisplacement, TexLandTHDisp5Sampler, TexLandColor6Sampler, w2.y)

#endif

#if defined(EM_VT_BAKE)
#	if defined(TRUE_PBR)
#		define EM_TERRAIN_BORROWED_COLOR_HEIGHT(N, INDEX)
#	else
#		define EM_TERRAIN_BORROWED_COLOR_HEIGHT(N, INDEX)                                                                                          \
			else                                                                                                                                    \
			{                                                                                                                                       \
				heights[N] = ScaleDisplacement(TerrainColorHeight(LandscapeSeams::Color##INDEX, coords, mipLevels[N], sharedOffset, N), params[N]); \
			}
#	endif
#	define EM_TERRAIN_BORROWED_LAYER(N, INDEX, WGT)                                                                                                               \
		[branch] if ((WGT) > 0.01 && (WGT) * params[N].HeightScale >= layerGateThreshold)                                                                          \
		{                                                                                                                                                          \
			[branch] if (LandscapeSeams::HasFlag(LandscapeSeams::FlagDisplacement, INDEX))                                                                         \
			{                                                                                                                                                      \
				heights[N] = ScaleDisplacement(TerrainParallaxTexSample(LandscapeSeams::Displacement##INDEX, coords, mipLevels[N], sharedOffset, N).x, params[N]); \
			}                                                                                                                                                      \
			EM_TERRAIN_BORROWED_COLOR_HEIGHT(N, INDEX)                                                                                                             \
		}
#endif

float GetTerrainHeightPrepared(float screenNoise, PS_INPUT input, float2 coords, float mipLevels[EM_TERRAIN_LAYERS], DisplacementParams params[EM_TERRAIN_LAYERS], TerrainHeightBlend blend, float4 w1, EM_TERRAIN_WEIGHTS2 w2, StochasticOffsets sharedOffset, out float weights[EM_TERRAIN_LAYERS])
{
	float layerGateThreshold = blend.layerGateThreshold;
	float heights[EM_TERRAIN_LAYERS];
	[unroll] for (uint i = 0; i < EM_TERRAIN_LAYERS; i++)
		heights[i] = 0.0;

	EM_TERRAIN_FOREACH_LAYER(EM_TERRAIN_LAYER_SCALAR)
#if defined(EM_VT_BAKE)
	EM_TERRAIN_BORROWED_LAYER(6, 0, w2.z)
	EM_TERRAIN_BORROWED_LAYER(7, 1, w2.w)
#endif

	float total = 0.0;
	ProcessTerrainHeightWeights(blend, heights, weights, total);
	return total;
}

float GetTerrainHeight(float screenNoise, PS_INPUT input, float2 coords, float mipLevels[EM_TERRAIN_LAYERS], DisplacementParams params[EM_TERRAIN_LAYERS], float blendFactor, float4 w1, EM_TERRAIN_WEIGHTS2 w2, StochasticOffsets sharedOffset, out float weights[EM_TERRAIN_LAYERS])
{
	return GetTerrainHeightPrepared(screenNoise, input, coords, mipLevels, params, PrepareTerrainHeightBlend(blendFactor, w1, w2, params), w1, w2, sharedOffset, weights);
}

#undef EM_TERRAIN_LAYER_SCALAR
#undef EM_TERRAIN_FOREACH_LAYER

struct TerrainHeightUnits
{
	float scale;
	float heightNorm;
	float maxHeight;
};

TerrainHeightUnits GetTerrainHeightUnits(float4 w1, EM_TERRAIN_WEIGHTS2 w2, DisplacementParams params[EM_TERRAIN_LAYERS])
{
	TerrainHeightUnits units;
#if defined(TRUE_PBR)
	units.scale = TerrainMaxWeightedHeightScaleW(w1, w2, params);
	units.heightNorm = rcp(max(units.scale, 1e-4));
#else
	units.scale = 1.0;
	units.heightNorm = 1.0;
#endif
	units.maxHeight = 0.1 * units.scale;
	return units;
}

struct TerrainParallaxView
{
	float2x2 uvToWorld;
	float2 uv0;
	float2 world0;
	float heightScale;
	float level;
	uint heightMip;
	bool valid;
	float viewHitRaw;
	bool viewHit;
};

static TerrainParallaxView terrainParallax = (TerrainParallaxView)0;
#if defined(EM_TERRAIN_VT_LAND)
static TerrainVT::HeightPage terrainHeightPage = TerrainVT::NoHeightPage();
#endif

void InitTerrainParallax(PS_INPUT input, float2 uv0, float heightScale)
{
	TerrainParallaxView view = (TerrainParallaxView)0;
	const float2 duvx = ddx(uv0);
	const float2 duvy = ddy(uv0);
	const float2 dwx = ddx(input.WorldPosition.xy);
	const float2 dwy = ddy(input.WorldPosition.xy);
	const float det = duvx.x * duvy.y - duvy.x * duvx.y;
	const bool invertible = abs(det) > 1e-20;
	view.uvToWorld = mul(float2x2(dwx.x, dwy.x, dwx.y, dwy.y), float2x2(duvy.y, -duvy.x, -duvx.y, duvx.x) * rcp(invertible ? det : 1.0));
	view.uv0 = uv0;
	view.world0 = input.WorldPosition.xy + FrameBuffer::CameraPosAdjust.xy;
	view.heightScale = heightScale;
#if defined(EM_TERRAIN_VT_LAND)
	view.level = TerrainVT::MipLevel(dwx, dwy);
	const float footprint = sqrt(length(dwx) * length(dwy));
	view.heightMip = (uint)clamp(round(log2(max(footprint, 1e-6) / EM_VT_TEXEL0)), 0.0, EM_VT_MIPS - 1.0);
	view.valid = invertible;
#endif
	terrainParallax = view;
}

float2 TerrainParallaxWorld(float2 uv)
{
	return terrainParallax.world0 + mul(terrainParallax.uvToWorld, uv - terrainParallax.uv0);
}

float TerrainParallaxRaw(float2 world)
{
#if defined(EM_TERRAIN_VT_LAND)
	return TerrainVT::SampleHeightAt(world, terrainParallax.heightMip, terrainHeightPage) * terrainParallax.heightScale;
#else
	return 0.0;
#endif
}

float TerrainParallaxTexel()
{
#if defined(EM_TERRAIN_VT_LAND)
	return EM_VT_TEXEL0 * exp2((float)terrainParallax.heightMip);
#else
	return 1.0;
#endif
}

static const float TerrainTraceSamples = 12.0;
static const float TerrainTraceStride = 4.0;

float TraceTerrainParallax(float2 start, float2 delta, float heightNorm, float noise)
{
#if defined(EM_TERRAIN_VT_LAND)
	const float rayTexels = length(delta) * rcp(TerrainParallaxTexel());
	[flatten] if (rayTexels > TerrainTraceStride * TerrainTraceSamples)
		terrainParallax.heightMip = min(terrainParallax.heightMip + (uint)ceil(log2(rayTexels / (TerrainTraceStride * TerrainTraceSamples))), EM_VT_MIPS - 1);
#endif
	const float texels = length(delta) * rcp(TerrainParallaxTexel());
	float s;
	[branch] if (texels < 1.0)
	{
		s = saturate(0.5 - TerrainParallaxRaw(start + delta * 0.5) * heightNorm);
	}
	else
	{
		const uint samples = (uint)clamp(ceil(texels * rcp(TerrainTraceStride)), 2.0, TerrainTraceSamples);
		const uint bisections = (uint)clamp(ceil(log2(texels * rcp((float)samples) * 2.0)), 0.0, (float)ParallaxTraceBisections);
		const float step = rcp((float)samples);
		float sLo = 0.0;
		float fLo = -1.0;
		float sHi = 1.0;
		float fHi = 0.0;
		[loop] for (uint k = 1; k <= samples; k += 2)
		{
			const float sa = (k - noise) * step;
			const float sb = (min(k + 1, samples) - noise) * step;
			const float fa = TerrainParallaxRaw(start + delta * sa) * heightNorm + 0.5 - (1.0 - sa);
			const float fb = TerrainParallaxRaw(start + delta * sb) * heightNorm + 0.5 - (1.0 - sb);
			[branch] if (fa >= 0.0)
			{
				sHi = sa;
				fHi = fa;
				break;
			}
			sLo = sa;
			fLo = fa;
			[branch] if (fb >= 0.0)
			{
				sHi = sb;
				fHi = fb;
				break;
			}
			sLo = sb;
			fLo = fb;
		}
		[loop] for (uint j = 0; j < bisections; j++)
		{
			const float sMid = 0.5 * (sLo + sHi);
			const float fMid = TerrainParallaxRaw(start + delta * sMid) * heightNorm + 0.5 - (1.0 - sMid);
			[flatten] if (fMid >= 0.0)
			{
				sHi = sMid;
				fHi = fMid;
			}
			else
			{
				sLo = sMid;
				fLo = fMid;
			}
		}
		s = lerp(sLo, sHi, saturate(-fLo * rcp(max(fHi - fLo, 1e-6))));
	}
	return s;
}

#if defined(TRUE_PBR)
static const uint TERRAIN_DISPLACEMENT_MASK = (1u << 6u) | (1u << 7u) | (1u << 8u) | (1u << 9u) | (1u << 10u) | (1u << 11u);
#endif

inline bool TerrainHasAnyDisplacement()
{
#if defined(TRUE_PBR)
	return (PBRFlags & TERRAIN_DISPLACEMENT_MASK) != 0;
#else
	return SharedData::extendedMaterialSettings.EnableTerrainParallax || (Permutation::ExtraFeatureDescriptor & Permutation::ExtraFeatureFlags::THLandHasDisplacement) != 0;
#endif
}

inline float TerrainMaxWeightedHeightScale(PS_INPUT input, DisplacementParams params[EM_TERRAIN_LAYERS])
{
	return TerrainMaxWeightedHeightScaleW(input.LandBlendWeights1, input.LandBlendWeights2.EM_TERRAIN_WEIGHTS2_SWIZZLE, params);
}

bool ComputeTerrainParallaxShadowBaseHeight(PS_INPUT input, float2 coords, float mipLevels[EM_TERRAIN_LAYERS], float quality, float noise, DisplacementParams params[EM_TERRAIN_LAYERS], StochasticOffsets sharedOffset, out float sh0)
{
	sh0 = TerrainParallaxRaw(TerrainParallaxWorld(coords));
	[flatten] if (terrainParallax.viewHit)
		sh0 = max(sh0, terrainParallax.viewHitRaw);
	return terrainParallax.valid && TerrainHasAnyDisplacement();
}

float TerrainParallaxSoftShadow(PS_INPUT input, float2 coords, float mipLevels[EM_TERRAIN_LAYERS], float3 L, float sh0, uint iterations, float noise, DisplacementParams params[EM_TERRAIN_LAYERS], StochasticOffsets sharedOffset)
{
	const TerrainHeightUnits units = GetTerrainHeightUnits(input.LandBlendWeights1, input.LandBlendWeights2.EM_TERRAIN_WEIGHTS2_SWIZZLE, params);
	const float h0 = sh0 * units.heightNorm + 0.5;
	ParallaxShadowRay ray = MakeParallaxShadowRay(L, units.maxHeight, h0, 1.0, 0.0);
	const float2 w0 = TerrainParallaxWorld(coords);
	const float2 wRise = mul(terrainParallax.uvToWorld, ray.uvPerRise);
	ray.footprint = min(TerrainParallaxTexel() * rcp(max(length(wRise), 1e-6)), ParallaxShadowMaxFootprint);
	const uint taps = min(iterations, (uint)max(2.0, ceil(ray.riseMax * length(wRise) * rcp(TerrainParallaxTexel() * TerrainTraceStride))));
	float visibility = 1.0;
#if defined(EM_TERRAIN_VT_LAND)
	[loop] for (uint k = 0; terrainParallax.valid && ray.riseMax > 1e-4 && k < taps; k += 2)
	{
		[unroll] for (uint i = 0; i < 2; i++)
		{
			const float t = (k + i + noise) * rcp((float)taps) * ray.riseMax;
			const float tap = ParallaxShadowTapVisibility(ray, h0, t, TerrainParallaxRaw(w0 + wRise * t) * units.heightNorm + 0.5);
			visibility = min(visibility, k + i < taps ? tap : 1.0);
		}
		[branch] if (visibility <= 0.0) break;
	}
#endif
	return ParallaxShadowFinish(visibility);
}

float GetParallaxSoftShadowMultiplierTerrain(PS_INPUT input, float2 coords, float mipLevels[EM_TERRAIN_LAYERS], float3 L, float sh0, float quality, float noise, DisplacementParams params[EM_TERRAIN_LAYERS], StochasticOffsets sharedOffset)
{
	float shadow = 1.0;
	if (quality > 0.0)
		shadow = TerrainParallaxSoftShadow(input, coords, mipLevels, L, sh0, ParallaxShadowIterations(quality * ParallaxPointShadowQualityScale), noise, params, sharedOffset);
	return shadow;
}

static const uint TerrainShadowTaps = 6;

float EvaluateTerrainDirectionalParallaxShadowMultiplier(PS_INPUT input, float2 coords, float mipLevels[EM_TERRAIN_LAYERS], float3 lightDirection, float quality, float noise, DisplacementParams params[EM_TERRAIN_LAYERS], StochasticOffsets sharedOffset, float sh0)
{
	float shadow = 1.0;
	if (quality > 0.0)
		shadow = TerrainParallaxSoftShadow(input, coords, mipLevels, lightDirection, sh0, min(ParallaxShadowIterations(quality), TerrainShadowTaps), noise, params, sharedOffset);
	return shadow;
}

#endif  // EXTENDED_MATERIALS_TERRAIN_HLSLI
