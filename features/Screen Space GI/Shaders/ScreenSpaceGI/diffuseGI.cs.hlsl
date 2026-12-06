///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Copyright (C) 2016-2021, Intel Corporation
//
// SPDX-License-Identifier: MIT
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// XeGTAO is based on GTAO/GTSO "Jimenez et al. / Practical Real-Time Strategies for Accurate Indirect Occlusion",
// https://www.activision.com/cdn/research/Practical_Real_Time_Strategies_for_Accurate_Indirect_Occlusion_NEW%20VERSION_COLOR.pdf
//
// Implementation:  Filip Strugar (filip.strugar@intel.com), Steve Mccalla <stephen.mccalla@intel.com>         (\_/)
// Version:         (see XeGTAO.h)                                                                            (='.'=)
// Details:         https://github.com/GameTechDev/XeGTAO                                                     (")_(")
//
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// with additional edits by FiveLimbedCat/ProfJack
//
// More references:
//
// Screen Space Indirect Lighting with Visibility Bitmask
//  https://arxiv.org/abs/2301.11376
//
// Exploring Raytraced Future in Metro Exodus
//  https://developer.download.nvidia.com/video/gputechconf/gtc/2019/presentation/s9985-exploring-ray-traced-future-in-metro-exodus.pdf
//
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// New version is based on SSRT 3
// https://github.com/cdrinmatane/SSRT3
//
// MIT License
//
// Copyright (c) 2024 CDRIN
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#include "Common/ColorManagement.hlsli"
#include "Common/FastMath.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Game.hlsli"
#include "Common/Math.hlsli"
#include "ScreenSpaceGI/common.hlsli"
#include "ScreenSpaceGI/output.hlsli"
#include "ScreenSpaceGI/probeCommon.hlsli"
#if defined(IBL)
#	include "IBL/IBL.hlsli"
#endif

Texture2D<float> srcWorkingDepth : register(t0);
Texture2D<float4> srcMasks : register(t1);
Texture2D<float3> srcRadiance : register(t2);
Texture2D<unorm float2> srcNoise : register(t3);
#if defined(DYNAMIC_CUBEMAPS)
TextureCube<float3> EnvTexture : register(t4);
TextureCube<float3> ReflectionCubemap : register(t5);
#	if defined(SKYLIGHTING)
#		define SKYLIGHTING_PROBE_REGISTER t6
#		include "Skylighting/Skylighting.hlsli"
#	endif
#endif
Texture2D<float2> srcNormal : register(t8);

#ifdef SSGI_PROBE
StructuredBuffer<ProbeInfo> srcProbeInfo : register(t9);
#	ifdef SSGI_PROBE_ADAPTIVE
Buffer<uint> srcProbeArgs : register(t10);
#	endif
RWStructuredBuffer<ProbeData> outProbeRaw : register(u0);
#else
RWTexture2D<float4> outNearField : register(u0);
#endif

static const float SSGI_NORMAL_BIAS = 0.01;
static const uint SSGI_MAX_RAY = 32;
#ifndef SSGI_SLICES
#	define SSGI_SLICES 1
#endif
#ifndef PROBE_SLICES
#	define PROBE_SLICES 16
#endif
// steps inside NearRadius, the probes own everything past it
static const uint SSGI_NEAR_STEPS = 4;
static const uint SSGI_ROTATION_COUNT = SSGI_SLICES;
static const float SSGI_EXP_FACTOR = 2.0;
static const float SSGI_FALLBACK_MIP = 5.0;
static const float SSGI_MAX_RADIANCE_MIP = 4.0;

// sin/cos of the positive bit-center offsets from the projected receiver normal.
// The negative half is mirrored, reducing the table and avoiding per-bit sincos.
static const float2 SSGI_BIT_SIN_COS[SSGI_MAX_RAY / 2] = {
	float2(0.9987954562, 0.0490676743),
	float2(0.9891765100, 0.1467304745),
	float2(0.9700312532, 0.2429801799),
	float2(0.9415440652, 0.3368898534),
	float2(0.9039892931, 0.4275550934),
	float2(0.8577286100, 0.5141027442),
	float2(0.8032075315, 0.5956993045),
	float2(0.7409511254, 0.6715589548),
	float2(0.6715589548, 0.7409511254),
	float2(0.5956993045, 0.8032075315),
	float2(0.5141027442, 0.8577286100),
	float2(0.4275550934, 0.9039892931),
	float2(0.3368898534, 0.9415440652),
	float2(0.2429801799, 0.9700312532),
	float2(0.1467304745, 0.9891765100),
	float2(0.0490676743, 0.9987954562)
};

// Engine-specific screen & temporal noise loader
float2 SpatioTemporalNoise(uint2 pixCoord, uint temporalIndex)  // without TAA, temporalIndex is always 0
{
	// noise texture from https://github.com/electronicarts/fastnoise
	// 128x128x64
	uint2 noiseCoord = (pixCoord % 128) + uint2(0, (temporalIndex % 64) * 128);
	return srcNoise.Load(uint3(noiseCoord, 0));
}

uint ComputeOccludedBitfield(float minHorizon, float maxHorizon, inout uint globalOccludedBitfield)
{
	uint startHorizonInt = min((uint)(saturate(minHorizon) * SSGI_MAX_RAY), SSGI_MAX_RAY);
	uint angleHorizonInt = min((uint)ceil(saturate(maxHorizon - minHorizon) * SSGI_MAX_RAY), SSGI_MAX_RAY - startHorizonInt);

	if (angleHorizonInt == 0)
		return 0;

	uint angleHorizonBitfield = 0xFFFFFFFFu;
	if (angleHorizonInt < SSGI_MAX_RAY)
		angleHorizonBitfield = (1u << angleHorizonInt) - 1u;
	uint currentOccludedBitfield = angleHorizonBitfield << startHorizonInt;
	currentOccludedBitfield &= ~globalOccludedBitfield;
	globalOccludedBitfield |= currentOccludedBitfield;
	return currentOccludedBitfield;
}

#if defined(GI) && !defined(SSGI_PROBE)
// running sums of sin(pi / 32) * (sin^2, sin cos) over the bit centers, the bit weight is linear in them
static const float2 SSGI_BIT_PREFIX[SSGI_MAX_RAY + 1] = {
	float2(0.0, 0.0),
	float2(0.0002359897, 0.0048036799),
	float2(0.0023462822, 0.0190301169),
	float2(0.0081331522, 0.0421325969),
	float2(0.0192575854, 0.0732233047),
	float2(0.0371754477, 0.1111074417),
	float2(0.0630815379, 0.1543291419),
	float2(0.0978636711, 0.2012274195),
	float2(0.1420685613, 0.2500000000),
	float2(0.1958808114, 0.2987725805),
	float2(0.2591158185, 0.3456708581),
	float2(0.3312268687, 0.3888925583),
	float2(0.4113261467, 0.4267766953),
	float2(0.4982188539, 0.4578674031),
	float2(0.5904491242, 0.4809698831),
	float2(0.6863559720, 0.4951963201),
	float2(0.7841371226, 0.5000000000),
	float2(0.8819182733, 0.4951963201),
	float2(0.9778251211, 0.4809698831),
	float2(1.0700553914, 0.4578674031),
	float2(1.1569480986, 0.4267766953),
	float2(1.2370473765, 0.3888925583),
	float2(1.3091584268, 0.3456708581),
	float2(1.3723934339, 0.2987725805),
	float2(1.4262056840, 0.2500000000),
	float2(1.4704105742, 0.2012274195),
	float2(1.5051927074, 0.1543291419),
	float2(1.5310987975, 0.1111074417),
	float2(1.5490166599, 0.0732233047),
	float2(1.5601410930, 0.0421325969),
	float2(1.5659279630, 0.0190301169),
	float2(1.5680382556, 0.0048036799),
	float2(1.5682742453, 0.0000000000)};

float2 BitSinCos(uint bit)
{
	const uint mirroredBit = bit < SSGI_MAX_RAY / 2 ? bit : SSGI_MAX_RAY - 1 - bit;
	const float2 bitSinCos = SSGI_BIT_SIN_COS[mirroredBit];
	return float2(bit < SSGI_MAX_RAY / 2 ? bitSinCos.x : -bitSinCos.x, bitSinCos.y);
}

float BitSineFromView(uint bit, float projectedNormalSin, float projectedNormalCos)
{
	const float2 bitSinCos = BitSinCos(bit);
	return bitSinCos.x * projectedNormalCos + bitSinCos.y * projectedNormalSin;
}

// lambertian sources light only their front hemisphere, no second source cosine
bool BitSeesFront(uint bit, float facingN, float facingT)
{
	const float2 bitSinCos = BitSinCos(bit);
	return facingN * bitSinCos.y + facingT * bitSinCos.x < 0.0;
}

// sum of |weight| over the bits below k, the sine from view flips sign once at absSplit
float AbsPrefix(uint k, float2 prefixWeights, float absSign, uint absSplit, float absSplitPrefix)
{
	const float prefix = dot(SSGI_BIT_PREFIX[k], prefixWeights);
	return absSign * (k <= absSplit ? prefix : 2.0 * absSplitPrefix - prefix);
}

// diffuse illumination / pi of the newly covered bits, summed per run in closed form
// sin(pi / 32) is the finite bin measure, so a constant radiance white furnace returns 1
float IntegrateBitfield(uint bitfield, float3 projectedNormal, float3 projectedNormalTangent, float projectedNormalLength, float2 prefixWeights, float absSign, uint absSplit, float absSplitPrefix, float3 sourceNormal)
{
	const float facingN = dot(sourceNormal, projectedNormal);
	const float facingT = dot(sourceNormal, projectedNormalTangent);
	float weight = 0;
	[loop] while (bitfield != 0)
	{
		const uint runStart = (uint)firstbitlow(bitfield);
		const uint carried = bitfield + (1u << runStart);
		const uint runEnd = runStart + countbits(bitfield & ~carried);
		bitfield &= carried;

		// the facing test flips sign once across the bit centers, so a run keeps one side of it
		const bool startFront = BitSeesFront(runStart, facingN, facingT);
		const bool endFront = BitSeesFront(runEnd - 1, facingN, facingT);
		[branch] if (!startFront && !endFront)
		{
			continue;
		}
		uint frontStart = runStart;
		uint frontEnd = runEnd;
		[branch] if (startFront != endFront)
		{
			uint lo = runStart;
			uint hi = runEnd - 1;
			[loop] while (hi - lo > 1)
			{
				const uint mid = (lo + hi) >> 1;
				[flatten] if (BitSeesFront(mid, facingN, facingT) == startFront)
				{
					lo = mid;
				}
				else
				{
					hi = mid;
				}
			}
			[flatten] if (startFront)
			{
				frontEnd = hi;
			}
			else
			{
				frontStart = hi;
			}
		}
		weight += AbsPrefix(frontEnd, prefixWeights, absSign, absSplit, absSplitPrefix) - AbsPrefix(frontStart, prefixWeights, absSign, absSplit, absSplitPrefix);
	}
	return projectedNormalLength * weight;
}
#endif

#ifdef SSGI_PROBE
// solid angle moment of the newly covered bits, xyz view direction * d omega, w d omega
// d omega = pi * |sin from view| * sin(pi / 32), the cosine is left to the receiver
float4 BitfieldMoment(uint bitfield, float3 projectedNormal, float3 projectedNormalTangent, float projectedNormalSin, float projectedNormalCos, float3 sourceNormal, bool requireSourceFacing, out float3 o_cosineDirection)
{
	float4 moment = 0;
	o_cosineDirection = 0;

	const float bitMeasure = Math::PI * sin(Math::PI / float(SSGI_MAX_RAY));
	const float facingN = dot(sourceNormal, projectedNormal);
	const float facingT = dot(sourceNormal, projectedNormalTangent);
	[loop] while (bitfield != 0)
	{
		uint bit = (uint)firstbitlow(bitfield);
		bitfield &= bitfield - 1u;

		uint mirroredBit = bit < SSGI_MAX_RAY / 2 ? bit : SSGI_MAX_RAY - 1 - bit;
		float2 bitSinCos = SSGI_BIT_SIN_COS[mirroredBit];
		float bitSin = bit < SSGI_MAX_RAY / 2 ? bitSinCos.x : -bitSinCos.x;
		float bitCos = bitSinCos.y;

		float3 direction = projectedNormal * bitCos + projectedNormalTangent * bitSin;
		if (requireSourceFacing && facingN * bitCos + facingT * bitSin >= 0.0) {
			continue;
		}

		float sineFromView = bitSin * projectedNormalCos + bitCos * projectedNormalSin;
		float bitSolidAngle = abs(sineFromView) * bitMeasure;

		moment += float4(direction, 1.0) * bitSolidAngle;
		o_cosineDirection += direction * (bitCos * bitSolidAngle);
	}
	return moment;
}

// l1 sh is linear in the direction, so a summed moment projects once
sh2 MomentToSH(float4 moment)
{
	const float3 directionWS = ViewToWorldVector(moment.xyz, FrameBuffer::CameraViewInverse);
	return float4(0.28209479177 * moment.w, -0.48860251190 * directionWS.y, 0.48860251190 * directionWS.z, -0.48860251190 * directionWS.x);
}
#endif

#if defined(DYNAMIC_CUBEMAPS)
float3 SampleDiffuseFallbackCubemap(float3 worldPos, float3 worldNormal, float3 worldDir, float3 iblRatio)
{
	// interior misses take the cell's directional ambient
	[branch] if (SharedData::InInterior)
		return ColorManagement::SceneToLinear(Color::Ambient(max(0, SharedData::GetAmbient(worldDir))));

	float3 envColor = 0;

#	if defined(SKYLIGHTING)
	float fadeOutFactor = Skylighting::GetFadeOutFactor(worldPos);
	float3 skylightingNormal = normalize(float3(worldNormal.xy, max(0, worldNormal.z)));
	float skylightingBoost = 1.0 + saturate(worldNormal.z) * (1.0 - SharedData::skylightingSettings.MinDiffuseVisibility);
	sh2 skylightingSH = Skylighting::Sample(worldPos, worldDir);
	float skylightingDiffuse = Skylighting::EvaluateDiffuse(skylightingSH, skylightingNormal, fadeOutFactor) * skylightingBoost;
#	endif

#	if defined(IBL)
	[branch] if (SharedData::iblSettings.EnableIBL)
	{
		float3 envSampleRaw = EnvTexture.SampleLevel(samplerLinearClamp, worldDir, SSGI_FALLBACK_MIP);
		uint dalcMode = SharedData::iblSettings.DALCMode;

		if (dalcMode >= 2) {
			float envLum = Color::RGBToLuminance(EnvTexture.SampleLevel(samplerLinearClamp, worldDir, 15));
			float3 dalc = Color::Ambient(max(0, SharedData::GetAmbient(worldDir)));
			envColor = (Color::RGBToLuminance(envSampleRaw) / max(envLum, 0.001)) * dalc * SharedData::iblSettings.DALCAmount;
		} else {
			float3 saturatedEnv = Color::Saturation(envSampleRaw, SharedData::iblSettings.EnvIBLSaturation);
			envColor = saturatedEnv * iblRatio * SharedData::iblSettings.EnvIBLScale;
		}

		float3 skySample = ReflectionCubemap.SampleLevel(samplerLinearClamp, worldDir, SSGI_FALLBACK_MIP);
		float3 reflectionColor = Color::Saturation(skySample, SharedData::iblSettings.SkyIBLSaturation) * SharedData::iblSettings.SkyIBLScale;
#		if defined(SKYLIGHTING)
		reflectionColor *= skylightingDiffuse;
		if (dalcMode == 3)
			envColor *= skylightingDiffuse;
#		endif
		envColor = ColorManagement::SceneToLinear(envColor + reflectionColor);
		envColor = ImageBasedLighting::ApplyIBLReflectionFallback(envColor, ColorManagement::SceneToLinear(reflectionColor), worldPos);
	} else
#	endif
	{
		float3 directionalAmbient = Color::Ambient(max(0, SharedData::GetAmbient(worldDir)));
		envColor = ColorManagement::SceneToLinear(directionalAmbient);
#	if defined(SKYLIGHTING)
		envColor *= skylightingDiffuse;
#	endif
	}

	return envColor;
}
#endif

struct SliceResult
{
	uint occluded;
	float3 projectedNormal;
	float3 projectedNormalTangent;
	float projectedNormalLength;
	float sinN;
	float cosN;
	float3 radiance;
#ifdef SSGI_PROBE
	float4 momentR;
	float4 momentG;
	float4 momentB;
#endif
};

// one view aligned slice of the visibility bitmask march
SliceResult TraceSlice(float2 pixPos, float3 pixCenterPos, float3 viewVec, float3 viewspaceNormal, float viewspaceZ, float phi, float noiseStep)
{
	const float2 frameScale = FrameDim * RcpTexDim;
#ifdef SSGI_PROBE
	const uint stepCount = NumSteps;
#else
	const uint stepCount = SSGI_NEAR_STEPS;
#endif
	const float rcpNumSteps = rcp((float)stepCount);

	SliceResult result = (SliceResult)0;

	float3 directionVec = 0;
	sincos(phi, directionVec.y, directionVec.x);

	float2 omega_dir = float2(directionVec.x, -directionVec.y);
	float2 absDir = max(abs(omega_dir), 1e-6);

	float3 planeNormal = normalize(cross(directionVec, viewVec));
	float3 tangent = cross(viewVec, planeNormal);
	float3 projectedNormalVec = viewspaceNormal - planeNormal * dot(viewspaceNormal, planeNormal);
	float projectedNormalLengthSq = dot(projectedNormalVec, projectedNormalVec);
	result.projectedNormalLength = sqrt(max(projectedNormalLengthSq, 0.0));
	result.projectedNormal = projectedNormalVec * rsqrt(max(projectedNormalLengthSq, EPSILON_LENGTH_SQ));
	result.projectedNormalTangent = cross(result.projectedNormal, planeNormal);
	result.cosN = clamp(dot(result.projectedNormal, viewVec), -1.0, 1.0);
	result.sinN = clamp(dot(result.projectedNormal, tangent), -1.0, 1.0);
	float n = -sign(dot(projectedNormalVec, tangent)) * FastMath::ACos(result.cosN);

#if defined(GI) && !defined(SSGI_PROBE)
	// where the sine from view flips sign across the bit centers
	const float2 prefixWeights = float2(result.sinN, result.cosN);
	const bool firstPositive = BitSineFromView(0, result.sinN, result.cosN) >= 0.0;
	const float absSign = firstPositive ? 1.0 : -1.0;
	uint absSplit = SSGI_MAX_RAY;
	[branch] if ((BitSineFromView(SSGI_MAX_RAY - 1, result.sinN, result.cosN) >= 0.0) != firstPositive)
	{
		uint lo = 0;
		uint hi = SSGI_MAX_RAY - 1;
		[loop] while (hi - lo > 1)
		{
			const uint mid = (lo + hi) >> 1;
			[flatten] if ((BitSineFromView(mid, result.sinN, result.cosN) >= 0.0) == firstPositive)
			{
				lo = mid;
			}
			else
			{
				hi = mid;
			}
		}
		absSplit = hi;
	}
	const float absSplitPrefix = dot(SSGI_BIT_PREFIX[absSplit], prefixWeights);
#endif

	uint globalOccludedBitfield = 0;

	[unroll] for (int sideSign = -1; sideSign <= 1; sideSign += 2)
	{
		float2 sideDir = omega_dir * sideSign;
		float2 edgeDist;
		edgeDist.x = sideDir.x >= 0 ? (OUT_FRAME_DIM.x - pixPos.x) : pixPos.x;
		edgeDist.y = sideDir.y >= 0 ? (OUT_FRAME_DIM.y - pixPos.y) : pixPos.y;
		float screenspaceRadius = min(edgeDist.x / absDir.x, edgeDist.y / absDir.y);
#ifndef SSGI_PROBE
		screenspaceRadius = min(screenspaceRadius, NearRadius);
#endif

		[loop] for (uint step = 0; step < stepCount; step++)
		{
			float s = (step + noiseStep) * rcpNumSteps;
			float sampleOffset = pow(abs(s), SSGI_EXP_FACTOR) * screenspaceRadius;
			sampleOffset = max(sampleOffset, 1.0 + step);

			float2 samplePxCoord = pixPos + omega_dir * sampleOffset * sideSign;
			float2 sampleUV = samplePxCoord * RCP_OUT_FRAME_DIM;

			float2 sampleScreenPos = sampleUV;
			[branch] if (any(sampleScreenPos > 1.0) || any(sampleScreenPos < 0.0)) break;

#ifdef SSGI_PROBE
			// the per pixel pass owns the near field
			[branch] if (sampleOffset < NearRadius)
			{
				continue;
			}
#endif

			float mipLevel = min((step + 1) / 2, 4);

			float SZ = srcWorkingDepth.SampleLevel(samplerPointClamp, sampleUV * frameScale, mipLevel);
			if (SZ <= FP_Z)
				continue;

			float3 samplePos = ScreenToViewPosition(sampleScreenPos, SZ);
			float3 sampleDelta = samplePos - pixCenterPos;
			float3 sampleHorizonVec = normalize(sampleDelta);

			float3 sampleBackHorizonVec = normalize(sampleDelta - viewVec * Thickness * viewspaceZ);

			float2 frontBackHorizon = float2(dot(sampleHorizonVec, viewVec), dot(sampleBackHorizonVec, viewVec));
			frontBackHorizon = clamp(frontBackHorizon, -1.0, 1.0);
			frontBackHorizon = float2(FastMath::ACos(frontBackHorizon.x), FastMath::ACos(frontBackHorizon.y));
			frontBackHorizon = saturate(((sideSign * -frontBackHorizon) - n + Math::HALF_PI) * Math::INV_PI);
			frontBackHorizon = sideSign > 0 ? frontBackHorizon.yx : frontBackHorizon.xy;

			uint currentOccludedBitfield = ComputeOccludedBitfield(
				frontBackHorizon.x, frontBackHorizon.y, globalOccludedBitfield);

			bool fetchRadiance = currentOccludedBitfield != 0;

#ifdef GI
			if (fetchRadiance) {
				float3 normalSample = GBuffer::DecodeNormal(
					srcNormal.SampleLevel(samplerPointClamp, sampleUV * OUT_FRAME_SCALE, mipLevel));
				if (dot(samplePos, normalSample) > 0.0)
					normalSample = -normalSample;

#	ifdef SSGI_PROBE
				float3 hitCosineDirection;
				const float4 moment = BitfieldMoment(currentOccludedBitfield, result.projectedNormal, result.projectedNormalTangent, result.sinN, result.cosN, normalSample, true, hitCosineDirection);

				// back facing hits add nothing, so skip their radiance fetch
				[branch] if (moment.w > 0.0) {
					float radianceMip = clamp(log2(max(2.0 * s * screenspaceRadius * rcpNumSteps, 1.0)), 0.0, SSGI_MAX_RADIANCE_MIP);
					float3 sampleRadiance = max(srcRadiance.SampleLevel(samplerLinearClamp, sampleUV * OUT_FRAME_SCALE, radianceMip).rgb, 0) * GIStrength;
					result.momentR += moment * sampleRadiance.r;
					result.momentG += moment * sampleRadiance.g;
					result.momentB += moment * sampleRadiance.b;
				}
#	else
				const float scalarWeight = IntegrateBitfield(currentOccludedBitfield, result.projectedNormal, result.projectedNormalTangent, result.projectedNormalLength, prefixWeights, absSign, absSplit, absSplitPrefix, normalSample);

				// back facing hits add nothing, so skip their radiance fetch
				[branch] if (scalarWeight > 0.0) {
					float radianceMip = clamp(log2(max(2.0 * s * screenspaceRadius * rcpNumSteps, 1.0)), 0.0, SSGI_MAX_RADIANCE_MIP);
					float3 sampleRadiance = max(srcRadiance.SampleLevel(samplerLinearClamp, sampleUV * OUT_FRAME_SCALE, radianceMip).rgb, 0);
					float3 diffuseRadiance = sampleRadiance * scalarWeight * GIStrength;
					result.radiance += diffuseRadiance;
				}
#	endif
			}
#endif  // GI
		}
	}

	result.occluded = globalOccludedBitfield;
	return result;
}

void CalculateGI(uint2 dtid, float2 uv, float viewspaceZ, float3 viewspaceNormal, out float o_ao, out float3 o_radiance)
{
	float2 normalizedScreenPos = uv;
	uint2 noiseCoord = uint2(normalizedScreenPos * OUT_FRAME_DIM);
	const float2 localNoise = SpatioTemporalNoise(noiseCoord, NoiseFrameIndex);
	const float noiseStep = localNoise.y;
	const float noiseDirection = localNoise.x;

	const float3 pixCenterPos = ScreenToViewPosition(normalizedScreenPos, viewspaceZ) + viewspaceNormal * SSGI_NORMAL_BIAS * viewspaceZ;
	const float3 viewVec = normalize(-pixCenterPos);

	float normHitDist = 0;
	float3 totalRadiance = 0;

	[loop] for (uint rotation = 0; rotation < SSGI_ROTATION_COUNT; rotation++)
	{
		float phi = (rotation + noiseDirection) * (Math::PI / SSGI_ROTATION_COUNT);
		SliceResult slice = TraceSlice(dtid + 0.5, pixCenterPos, viewVec, viewspaceNormal, viewspaceZ, phi, noiseStep);
		totalRadiance += slice.radiance;
		normHitDist += float(countbits(slice.occluded)) / float(SSGI_MAX_RAY);
	}

	normHitDist /= SSGI_ROTATION_COUNT;
	totalRadiance /= SSGI_ROTATION_COUNT;

	normHitDist = saturate(normHitDist);
	// visibility: nearby occlusion tends to 0, open or distant geometry to 1, exact 0 marks a skipped pixel
	normHitDist = max(saturate(1 - normHitDist), SSGI_EPS);

	o_ao = normHitDist;
	o_radiance = totalRadiance;
}

#ifdef SSGI_PROBE
static const uint PROBE_THREADS = 64;
static const uint PROBES_PER_GROUP = PROBE_THREADS / PROBE_SLICES;

// rgb moments of far hits then of the cubemap fallback, far visibility
groupshared float4 g_probeMoment[6][PROBE_THREADS];
groupshared float g_probeVisibility[PROBE_THREADS];

void TraceProbeSlice(ProbeInfo info, uint sliceIndex, out float4 o_moment[6], out float o_visibility)
{
	[unroll] for (uint i = 0; i < 6; i++)
	{
		o_moment[i] = 0;
	}

	const uint2 pxCoord = ProbePixel(info);
	const float2 uv = (pxCoord + 0.5) * RCP_OUT_FRAME_DIM;
	const float viewspaceZ = info.viewZ;
	const float3 viewspaceNormal = GBuffer::DecodeNormal(srcNormal[pxCoord]);

	// one rotation per probe keeps its slices stratified, golden ratio spreads the step jitter
	const float2 localNoise = SpatioTemporalNoise(pxCoord, NoiseFrameIndex);
	const float phi = (sliceIndex + localNoise.x) * (Math::PI / PROBE_SLICES);
	const float noiseStep = frac(localNoise.y + sliceIndex * 0.6180339887);

	const float3 pixCenterPos = ScreenToViewPosition(uv, viewspaceZ) + viewspaceNormal * SSGI_NORMAL_BIAS * viewspaceZ;
	const float3 viewVec = normalize(-pixCenterPos);

	SliceResult slice = TraceSlice(pxCoord + 0.5, pixCenterPos, viewVec, viewspaceNormal, viewspaceZ, phi, noiseStep);
	// near bits were skipped, so this is the far visibility only
	o_visibility = 1.0 - float(countbits(slice.occluded)) / float(SSGI_MAX_RAY);

#	ifdef GI
	o_moment[0] = slice.momentR;
	o_moment[1] = slice.momentG;
	o_moment[2] = slice.momentB;

#		if defined(DYNAMIC_CUBEMAPS) && defined(SSGI_CUBEMAP_FALLBACK)
	[branch] if (UseDynamicCubemap != 0)
	{
		// one pass gives the open moment and the cosine weighted cubemap direction
		float3 openCosineDirection;
		const float4 openMoment = BitfieldMoment(~slice.occluded, slice.projectedNormal, slice.projectedNormalTangent, slice.sinN, slice.cosN, float3(0, 0, 0), false, openCosineDirection);

		[branch] if (slice.projectedNormalLength > 0.0 && openMoment.w > 0.0)
		{
			float3 iblRatio = 1.0;
#			if defined(IBL)
			[branch] if (SharedData::iblSettings.EnableIBL && SharedData::iblSettings.DALCMode < 2)
			{
				iblRatio = ImageBasedLighting::GetIBLRatio();
			}
#			endif
			const float3 worldPos = ViewToWorldPosition(pixCenterPos, FrameBuffer::CameraViewInverse);
			const float3 worldDir = ViewToWorldVector(normalize(openCosineDirection), FrameBuffer::CameraViewInverse);
			const float3 fallbackSample = SampleDiffuseFallbackCubemap(worldPos, info.worldNormal, worldDir, iblRatio) * DiffuseCubemapMult;
			o_moment[3] = openMoment * fallbackSample.r;
			o_moment[4] = openMoment * fallbackSample.g;
			o_moment[5] = openMoment * fallbackSample.b;
		}
	}
#		endif
#	endif
}

[numthreads(PROBE_THREADS, 1, 1)] void main(const uint2 groupID : SV_GroupID, const uint groupThreadID : SV_GroupThreadID) {
	const uint group = groupID.y * PROBE_DISPATCH_WIDTH + groupID.x;
	const uint localProbe = groupThreadID / PROBE_SLICES;
	const uint sliceIndex = groupThreadID % PROBE_SLICES;
#	ifdef SSGI_PROBE_ADAPTIVE
	const uint probeIndex = ProbeCount + group * PROBES_PER_GROUP + localProbe;
	const uint probeEnd = ProbeCount + min(srcProbeArgs[3], AdaptiveMax);
#	else
	const uint probeIndex = group * PROBES_PER_GROUP + localProbe;
	const uint probeEnd = ProbeCount;
#	endif

	float4 moment[6];
	[unroll] for (uint i = 0; i < 6; i++)
	{
		moment[i] = 0;
	}
	float visibility = 0;

	[branch] if (probeIndex < probeEnd)
	{
		const ProbeInfo info = srcProbeInfo[probeIndex];
		[branch] if (info.viewZ > 0.0)
		{
			TraceProbeSlice(info, sliceIndex, moment, visibility);
		}
	}

	[unroll] for (uint j = 0; j < 6; j++)
	{
		g_probeMoment[j][groupThreadID] = moment[j];
	}
	g_probeVisibility[groupThreadID] = visibility;
	GroupMemoryBarrierWithGroupSync();

	// sum the probe's slices
	[unroll] for (uint stride = PROBE_SLICES / 2; stride > 0; stride >>= 1)
	{
		[branch] if (sliceIndex < stride)
		{
			[unroll] for (uint k = 0; k < 6; k++)
			{
				g_probeMoment[k][groupThreadID] += g_probeMoment[k][groupThreadID + stride];
			}
			g_probeVisibility[groupThreadID] += g_probeVisibility[groupThreadID + stride];
		}
		GroupMemoryBarrierWithGroupSync();
	}

	[branch] if (sliceIndex == 0 && probeIndex < probeEnd)
	{
		ProbeSH result;
		[unroll] for (uint c = 0; c < 3; c++)
		{
			result.traced[c] = MomentToSH(g_probeMoment[c][groupThreadID]) / PROBE_SLICES;
			result.fallback[c] = MomentToSH(g_probeMoment[c + 3][groupThreadID]) / PROBE_SLICES;
		}
		result.visibility = g_probeVisibility[groupThreadID] / PROBE_SLICES;
		outProbeRaw[probeIndex] = PackProbe(result, 0);
	}
}
#else
[numthreads(8, 8, 1)] void main(const uint2 dtid : SV_DispatchThreadID) {
	const float2 frameScale = FrameDim * RcpTexDim;

#if defined(SSGI_QUARTER)
	// one pixel per 2x2 block, all four phases in turn so the resolve keeps every pixel fresh
	uint2 phaseOffset = uint2(FrameIndex & 1u, (FrameIndex >> 1u) & 1u);
	uint2 pxCoord = dtid * 2u + phaseOffset;
	if (any(pxCoord >= uint2(FrameDim)))
		return;
	uint2 outCoord = pxCoord;
#elif defined(SSGI_HALF)
	uint colOffset = (dtid.y + FrameIndex) & 1;
	uint2 pxCoord = uint2(dtid.x * 2 + colOffset, dtid.y);
	uint2 outCoord = dtid.xy;
#else
	uint2 pxCoord = dtid;
	uint2 outCoord = dtid;
#endif

	float2 uv = (pxCoord + .5) * RCP_OUT_FRAME_DIM;

	float viewspaceZ = READ_DEPTH(srcWorkingDepth, pxCoord);
	if (viewspaceZ <= FP_Z) {
		outNearField[outCoord] = 0;
		return;
	}

	float2 normalSample = FULLRES_LOAD(srcNormal, pxCoord, uv * OUT_FRAME_SCALE, samplerLinearClamp);
	float3 viewspaceNormal = GBuffer::DecodeNormal(normalSample);

	float normHitDist = 0;
	float3 radiance = 0;

	CalculateGI(pxCoord, uv, viewspaceZ, viewspaceNormal, normHitDist, radiance);

	radiance = ClampExposedRadiance(radiance);

	// near visibility in w, probe resolve rebuilds the untraced pixels so no density compensation
	outNearField[outCoord] = float4(radiance, normHitDist);
}
#endif
