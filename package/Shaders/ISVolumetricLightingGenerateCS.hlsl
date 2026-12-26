#include "Common/Math.hlsli"
#include "Common/Random.hlsli"

#if defined(CSHADER)
SamplerState ShadowmapSampler : register(s0);
SamplerState ShadowmapVLSampler : register(s1);
SamplerState InverseRepartitionSampler : register(s2);
SamplerState NoiseSampler : register(s3);

Texture2DArray<float> ShadowmapTex : register(t0);
Texture2DArray<float> ShadowmapVLTex : register(t1);
Texture1D<float> InverseRepartitionTex : register(t2);
Texture3D<float> NoiseTex : register(t3);

RWTexture3D<float> DensityRW : register(u0);

#	define LinearSampler ShadowmapSampler

#	include "Common/Framebuffer.hlsli"
#	include "Common/SharedData.hlsli"

#	include "Common/ShadowSampling.hlsli"

#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif

#	if defined(EXP_HEIGHT_FOG)
#		define SampColorSampler ShadowmapSampler
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

cbuffer PerTechnique : register(b0)
{
	row_major float4x4 CameraViewProj : packoffset(c0);
	row_major float4x4 CameraViewProjInverse : packoffset(c4);
	float4x3 ShadowMapProj[3] : packoffset(c8);
	float3 EndSplitDistances : packoffset(c17.x);
	float ShadowMapCount : packoffset(c17.w);
	float EnableShadowCasting : packoffset(c18);
	float3 DirLightDirection : packoffset(c19);
	float3 TextureDimensions : packoffset(c20);
	float3 WindInput : packoffset(c21);
	float InverseDensityScale : packoffset(c21.w);
	float3 PosAdjust : packoffset(c22);
	float IterationIndex : packoffset(c22.w);
	float PhaseContribution : packoffset(c23.x);
	float PhaseScattering : packoffset(c23.y);
	float DensityContribution : packoffset(c23.z);
}

static const float3 CascadeRasterDepthBias = float3(160, 100, 100) / 65535.0;

float SunVisibility(float3 positionWS, float shadowMapDepth)
{
	bool lit = !SharedData::InInterior;
	if (EndSplitDistances.z >= shadowMapDepth) {
		uint cascadeIndex = ShadowMapCount >= 3.0f && shadowMapDepth > EndSplitDistances.y ? 2 : shadowMapDepth > EndSplitDistances.x ? 1 :
		                                                                                                                                0;
		float shadowMapThreshold = cascadeIndex == 0 ? 0.01f : 0.0f;
		if (SharedData::InInterior) {
			shadowMapThreshold = -CascadeRasterDepthBias[cascadeIndex];
		}
		float4x3 lightProjectionMatrix = ShadowMapProj[cascadeIndex];

		float3 positionLS = mul(transpose(lightProjectionMatrix), float4(positionWS, 1)).xyz;
		float shadowMapValue = ShadowmapTex.SampleLevel(ShadowmapSampler, float3(positionLS.xy, cascadeIndex), 0);
		lit = shadowMapValue >= positionLS.z - shadowMapThreshold;

		if (EnableShadowCasting < 0.5) {
			float shadowMapVLValue = ShadowmapVLTex.SampleLevel(ShadowmapVLSampler, float3(positionLS.xy, cascadeIndex), 0);
			lit = lit && shadowMapVLValue >= positionLS.z - shadowMapThreshold;
		}
	}
	return lit;
}

groupshared uint MinSliceThickness;

float ViewDepth(float ndcDepth)
{
	return rcp(CameraViewProjInverse[3].z * ndcDepth + CameraViewProjInverse[3].w);
}

float NdcDepth(float viewDepth)
{
	return (rcp(viewDepth) - CameraViewProjInverse[3].w) / CameraViewProjInverse[3].z;
}

float SliceViewDepth(float sliceUv)
{
	return ViewDepth(InverseRepartitionTex.SampleLevel(InverseRepartitionSampler, sliceUv, 0));
}

float ShadowTexelSize(uint cascadeIndex)
{
	uint3 dimensions;
	ShadowmapTex.GetDimensions(dimensions.x, dimensions.y, dimensions.z);
	float4x3 lightProjectionMatrix = ShadowMapProj[cascadeIndex];
	return rcp(length(float3(lightProjectionMatrix[0][0], lightProjectionMatrix[1][0], lightProjectionMatrix[2][0])) * dimensions.x);
}

float InteriorSliceVisibility(float3 positionEnd, float3 depthUv, float depthEnd, uint2 pixel)
{
	if (EndSplitDistances.z < depthEnd) {
		return 0;
	}

	float depthStart = InverseRepartitionTex.SampleLevel(InverseRepartitionSampler, max(depthUv.z - rcp(TextureDimensions.z), 0), 0);
	float viewDepthStart = ViewDepth(depthStart);
	float viewDepthEnd = ViewDepth(depthEnd);
	float thickness = viewDepthEnd - viewDepthStart;
	if (thickness <= 0) {
		return 0;
	}

	float4 positionStart = mul(CameraViewProjInverse, float4(2 * depthUv.x - 1, 1 - 2 * depthUv.y, depthStart, 1));
	positionStart *= rcp(positionStart.w);

	uint cascadeIndex = 0;
	if (depthEnd > EndSplitDistances.x) {
		cascadeIndex = 1;
	}
	if (ShadowMapCount >= 3.0f && depthEnd > EndSplitDistances.y) {
		cascadeIndex = 2;
	}

	uint sampleCount = (uint)clamp(ceil(thickness / (2 * ShadowTexelSize(cascadeIndex))), 1, 16);
	float jitter = Random::InterleavedGradientNoise(pixel, SharedData::FrameCount);

	float visibility = 0;
	for (uint i = 0; i < sampleCount; i++) {
		float t = (i + jitter) / sampleCount;
		visibility += SunVisibility(lerp(positionStart.xyz, positionEnd, t), NdcDepth(lerp(viewDepthStart, viewDepthEnd, t)));
	}

	return visibility / sampleCount * thickness / asfloat(MinSliceThickness);
}

[numthreads(32, 32, 1)] void main(uint3 dispatchID : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	const float3 StepCoefficients[] = {
		{ 0, 0, 0 },
		{ 0, 0, 0.001 },
		{ 0, 0.001, 0 },
		{ 0, 0.001, 0.001 },
		{ 0.001, 0, 0 },
		{ 0.001, 0, 0.001 },
		{ 0.001, 0.001, 0 },
		{ 0.001, 0.001, 0.001 }
	};

	float3 normalizedCoordinates = float3(dispatchID.xy + 0.5, dispatchID.z - 1.0) * rcp(TextureDimensions.xyz);
	float3 depthUv = normalizedCoordinates + StepCoefficients[IterationIndex];
	float depth = InverseRepartitionTex.SampleLevel(InverseRepartitionSampler, depthUv.z, 0);
	float4 positionCS = float4(2 * depthUv.x - 1, 1 - 2 * depthUv.y, depth, 1);

	float4 positionWS = mul(CameraViewProjInverse, positionCS);
	positionWS *= rcp(positionWS.w);

	float4 positionCSShifted = mul(CameraViewProj, positionWS);
	positionCSShifted *= rcp(positionCSShifted.w);

	float shadowMapDepth = positionCSShifted.z;

	float shadowContribution;
	if (SharedData::InInterior) {
		if (groupIndex == 0) {
			MinSliceThickness = 0x7F7FFFFFu;
		}
		GroupMemoryBarrierWithGroupSync();
		if (groupIndex + 2u < (uint)TextureDimensions.z) {
			float sliceThickness = SliceViewDepth((groupIndex + 2) * rcp(TextureDimensions.z)) - SliceViewDepth((groupIndex + 1) * rcp(TextureDimensions.z));
			if (sliceThickness > 0) {
				InterlockedMin(MinSliceThickness, asuint(sliceThickness));
			}
		}
		GroupMemoryBarrierWithGroupSync();
		shadowContribution = InteriorSliceVisibility(positionWS.xyz, depthUv, depth, dispatchID.xy);
	} else {
		shadowContribution = SunVisibility(positionWS.xyz, shadowMapDepth);
	}

	float3 noiseUv = 0.0125 * (InverseDensityScale * (positionWS.xyz + WindInput));
	float noise = NoiseTex.SampleLevel(NoiseSampler, noiseUv, 0);
	float densityFactor = noise * (1 - 0.75 * smoothstep(0, 1, saturate(2 * positionWS.z / 300)));
	float densityContribution = lerp(1, densityFactor, DensityContribution);

	float LdotN = dot(normalize(-positionWS.xyz), DirLightDirection);
	float phaseFactor = (1 - PhaseScattering * PhaseScattering) * rcp(4 * Math::PI * (1 - LdotN * PhaseScattering));
	float phaseContribution = lerp(1, phaseFactor, PhaseContribution);

#	if defined(TERRAIN_SHADOWS) || defined(CLOUD_SHADOWS)
	shadowContribution *= sqrt(ShadowSampling::GetWorldShadow(positionWS.xyz, PosAdjust));
#	endif

#	if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled)
		shadowContribution *= ExponentialHeightFog::GetSunlightFogAttenuation(positionWS.xyz, PosAdjust);
#	endif

#	if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled)
		shadowContribution *= PhysSky::GetDirlightTransmittance(positionWS.xyz + PosAdjust, ShadowmapSampler, true).x;
#	endif

	float vl = shadowContribution * densityContribution * phaseContribution;

	DensityRW[dispatchID.xyz] = vl;
}
#endif
