#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Math.hlsli"
#include "ScreenSpaceGI/common.hlsli"
#include "ScreenSpaceGI/output.hlsli"
#include "ScreenSpaceGI/probeCommon.hlsli"

Texture2D<float> srcWorkingDepth : register(t0);
Texture2D<float2> srcNormal : register(t1);
Texture2D<float4> srcNear : register(t2);
Texture2D<float4> srcMasks : register(t3);
Texture2D<float2> srcMotion : register(t4);
Texture2D<float3> srcPrevGeo : register(t5);
Texture2D<float4> srcPrevOutput : register(t6);
Texture2D<float2> srcPrevFrames : register(t7);  // frames, rms of the lighting luma
StructuredBuffer<ProbeInfo> srcProbeInfo : register(t8);
StructuredBuffer<ProbeData> srcProbeFiltered : register(t9);
Texture2D<uint> srcAdaptiveIndex : register(t10);

RWTexture2D<float4> outProbeOutput : register(u0);
RWTexture2D<float2> outFrames : register(u1);

static const int RESOLVE_RADIUS = 2;
static const uint RESOLVE_TILE = 8;
static const uint RESOLVE_LDS_DIM = RESOLVE_TILE + 2 * RESOLVE_RADIUS;
static const uint RESOLVE_LDS_SIZE = RESOLVE_LDS_DIM * RESOLVE_LDS_DIM;
static const float RESOLVE_PLANE_TOLERANCE = 0.02;
static const float RESOLVE_CLAMP_SIGMA = 2.0;
static const float RESOLVE_HISTORY_MIN_WEIGHT = 0.01;
static const float RESOLVE_HISTORY_NORMAL = 0.8;
static const float SSGI_SKIN_FALLBACK_AO_SCALE = 0.5;

// gaussian, sigma 1.5
static const float RESOLVE_KERNEL[25] = {
	0.1690133, 0.3291930, 0.4111123, 0.3291930, 0.1690133,
	0.3291930, 0.6411804, 0.8007374, 0.6411804, 0.3291930,
	0.4111123, 0.8007374, 1.0000000, 0.8007374, 0.4111123,
	0.3291930, 0.6411804, 0.8007374, 0.6411804, 0.3291930,
	0.1690133, 0.3291930, 0.4111123, 0.3291930, 0.1690133
};

// near radiance + near visibility as halves (w < 0 when unusable), view position, view normal
groupshared uint2 g_near[RESOLVE_LDS_SIZE];
groupshared float3 g_position[RESOLVE_LDS_SIZE];
groupshared float3 g_normal[RESOLVE_LDS_SIZE];

// the 3x3 uniform and 2x2 adaptive probes a tile can touch, sh kept as halves
static const uint RESOLVE_PROBES = 13;
groupshared uint4 g_probeSH[RESOLVE_PROBES][3];
groupshared float4 g_probePos[RESOLVE_PROBES];
groupshared float4 g_probeNormal[RESOLVE_PROBES];
groupshared uint g_adaptive[4];

bool WasTraced(uint2 pxCoord)
{
#if defined(SSGI_QUARTER)
	const uint2 phaseOffset = uint2(FrameIndex & 1u, (FrameIndex >> 1u) & 1u);
	return all((pxCoord & 1u) == phaseOffset);
#elif defined(SSGI_HALF)
	return (pxCoord.x & 1u) == ((pxCoord.y + FrameIndex) & 1u);
#else
	return true;
#endif
}

uint2 TraceCoord(uint2 pxCoord)
{
#if defined(SSGI_HALF)
	return uint2(pxCoord.x >> 1, pxCoord.y);
#else
	return pxCoord;
#endif
}

void LoadProbe(uint slot, uint index)
{
	const ProbeInfo info = srcProbeInfo[index];
	const ProbeData data = srcProbeFiltered[index];
	g_probeSH[slot][0] = data.c0;
	g_probeSH[slot][1] = data.c1;
	g_probeSH[slot][2] = data.c2;
	g_probePos[slot] = float4(info.worldPos, info.viewZ);
	g_probeNormal[slot] = float4(info.worldNormal, asfloat(data.meta.y));
}

ProbeInfo ProbeFromSlot(uint slot)
{
	ProbeInfo info;
	info.worldPos = g_probePos[slot].xyz;
	info.pixel = 0;
	info.worldNormal = g_probeNormal[slot].xyz;
	info.viewZ = g_probePos[slot].w;
	return info;
}

// far field from the 2x2 uniform probes plus this sub-tile's adaptive probe
void InterpolateProbes(uint2 pxCoord, int2 groupCell, uint2 groupSubtile, float3 worldPos, float3 worldNormal, float viewZ, bool depthOnly, out float3 o_far, out float3 o_fallback, out float o_visibility)
{
	o_far = 0;
	o_fallback = 0;
	o_visibility = 1.0;

	int2 baseCell;
	float2 fraction;
	ProbeBilinear(pxCoord + 0.5, ProbeJitter(NoiseFrameIndex), baseCell, fraction);

	// project each probe on the receiver lobe first, the sh sum is linear so the result is the same
	const sh2 lobe = SphericalHarmonics::EvaluateCosineLobe(worldNormal) * Math::INV_PI;
	float3 farSum = 0;
	float3 fallbackSum = 0;
	float visibilitySum = 0;
	float weightSum = 0;
	float3 farBilinear = 0;
	float3 fallbackBilinear = 0;
	float visibilityBilinear = 0;
	float bilinearWeightSum = 0;
	[unroll] for (uint corner = 0; corner < 4; corner++)
	{
		const int2 cellSlot = baseCell + int2(corner & 1u, corner >> 1) - groupCell;
		const uint slot = uint(cellSlot.y) * 3u + uint(cellSlot.x);
		const ProbeInfo probe = ProbeFromSlot(slot);
		[branch] if (probe.viewZ <= 0.0)
		{
			continue;
		}
		const float bilinear = ProbeBilinearWeight(corner, fraction);
		const uint4 c0 = g_probeSH[slot][0];
		const uint4 c1 = g_probeSH[slot][1];
		const uint4 c2 = g_probeSH[slot][2];
		const float3 farValue = float3(dot(UnpackHalf4(c0.xy), lobe), dot(UnpackHalf4(c0.zw), lobe), dot(UnpackHalf4(c1.xy), lobe));
		const float3 fallbackValue = float3(dot(UnpackHalf4(c1.zw), lobe), dot(UnpackHalf4(c2.xy), lobe), dot(UnpackHalf4(c2.zw), lobe));
		const float visibility = g_probeNormal[slot].w;
		const float weight = bilinear * ProbeReceiverWeight(probe, worldPos, worldNormal, viewZ, depthOnly);
		farSum += farValue * weight;
		fallbackSum += fallbackValue * weight;
		visibilitySum += visibility * weight;
		weightSum += weight;
		farBilinear += farValue * bilinear;
		fallbackBilinear += fallbackValue * bilinear;
		visibilityBilinear += visibility * bilinear;
		bilinearWeightSum += bilinear;
	}

	const uint2 subtile = pxCoord / PROBE_SUBTILE - groupSubtile;
	const uint adaptiveSlot = subtile.y * 2u + subtile.x;
	[branch] if (g_adaptive[adaptiveSlot] != PROBE_INVALID)
	{
		const uint slot = 9u + adaptiveSlot;
		const float weight = ProbeReceiverWeight(ProbeFromSlot(slot), worldPos, worldNormal, viewZ, depthOnly);
		const uint4 c0 = g_probeSH[slot][0];
		const uint4 c1 = g_probeSH[slot][1];
		const uint4 c2 = g_probeSH[slot][2];
		farSum += float3(dot(UnpackHalf4(c0.xy), lobe), dot(UnpackHalf4(c0.zw), lobe), dot(UnpackHalf4(c1.xy), lobe)) * weight;
		fallbackSum += float3(dot(UnpackHalf4(c1.zw), lobe), dot(UnpackHalf4(c2.xy), lobe), dot(UnpackHalf4(c2.zw), lobe)) * weight;
		visibilitySum += g_probeNormal[slot].w * weight;
		weightSum += weight;
	}

	// adaptive cap reached and no probe fits, keep the plain bilinear light
	[branch] if (weightSum < 1e-3)
	{
		farSum = farBilinear;
		fallbackSum = fallbackBilinear;
		visibilitySum = visibilityBilinear;
		weightSum = bilinearWeightSum;
	}

	[branch] if (weightSum <= 0.0)
	{
		return;
	}

	const float scale = rcp(weightSum);
	o_visibility = visibilitySum * scale;
#ifdef GI
	o_far = max(0.0, farSum * scale);
	o_fallback = max(0.0, fallbackSum * scale);
#endif
}

[numthreads(RESOLVE_TILE, RESOLVE_TILE, 1)] void main(const uint2 dtid : SV_DispatchThreadID, const uint2 groupID : SV_GroupID, const uint2 groupThreadID : SV_GroupThreadID, const uint groupIndex : SV_GroupIndex) {
	// this frame's traced pixels around the tile
	const int2 ldsOrigin = int2(groupID * RESOLVE_TILE) - RESOLVE_RADIUS;
	[loop] for (uint i = groupIndex; i < RESOLVE_LDS_SIZE; i += RESOLVE_TILE * RESOLVE_TILE)
	{
		const int2 tapCoord = ldsOrigin + int2(i % RESOLVE_LDS_DIM, i / RESOLVE_LDS_DIM);
		float4 nearValue = float4(0, 0, 0, -1);
		float3 position = 0;
		float3 normal = 0;
		[branch] if (all(tapCoord >= 0) && all(tapCoord < int2(OUT_FRAME_DIM)) && WasTraced(uint2(tapCoord)))
		{
			const float tapZ = READ_DEPTH(srcWorkingDepth, tapCoord);
			[branch] if (tapZ > FP_Z)
			{
				nearValue = srcNear[TraceCoord(uint2(tapCoord))];
				position = ScreenToViewPosition((tapCoord + 0.5) * RCP_OUT_FRAME_DIM, tapZ);
				normal = GBuffer::DecodeNormal(srcNormal[tapCoord]);
			}
		}
		g_near[i] = PackHalf4(nearValue);
		g_position[i] = position;
		g_normal[i] = normal;
	}

	// every pixel's bilinear cells sit within one cell of the tile's
	int2 groupCell;
	float2 groupFraction;
	ProbeBilinear(float2(groupID * RESOLVE_TILE) + 0.5, ProbeJitter(NoiseFrameIndex), groupCell, groupFraction);
	const uint2 groupSubtile = groupID * (RESOLVE_TILE / PROBE_SUBTILE);
	[branch] if (groupIndex < 9)
	{
		LoadProbe(groupIndex, ProbeCellIndex(groupCell + int2(groupIndex % 3u, groupIndex / 3u), ProbeGridDim));
	}
	else if (groupIndex < RESOLVE_PROBES)
	{
		const uint k = groupIndex - 9u;
		const uint adaptive = srcAdaptiveIndex[groupSubtile + uint2(k & 1u, k >> 1)];
		g_adaptive[k] = adaptive;
		[branch] if (adaptive != PROBE_INVALID)
		{
			LoadProbe(groupIndex, ProbeCount + adaptive);
		}
	}
	GroupMemoryBarrierWithGroupSync();

	const uint2 pxCoord = dtid;
	[branch] if (any(pxCoord >= uint2(OUT_FRAME_DIM)))
	{
		return;
	}

	const float viewZ = READ_DEPTH(srcWorkingDepth, pxCoord);
	[branch] if (viewZ <= FP_Z)
	{
		outProbeOutput[pxCoord] = 0;
		outFrames[pxCoord] = 0;
		return;
	}

	const float2 uv = (pxCoord + 0.5) * RCP_OUT_FRAME_DIM;
	const float3 viewPos = ScreenToViewPosition(uv, viewZ);
	const float3 viewNormal = GBuffer::DecodeNormal(srcNormal[pxCoord]);
	const float3 worldPos = ViewToWorldPosition(viewPos, FrameBuffer::CameraViewInverse);
	const float3 worldNormal = normalize(ViewToWorldVector(viewNormal, FrameBuffer::CameraViewInverse));
	const float2 mask = srcMasks[pxCoord].xy;
	const bool grass = IsGrassMask(mask);
	const float aoExponent = AOPower * (IsSkinMask(mask) ? SSGI_SKIN_FALLBACK_AO_SCALE : 1.0);
	const float rcpTolerance = rcp(RESOLVE_PLANE_TOLERANCE * viewZ);

	float3 farIrradiance;
	float3 fallbackIrradiance;
	float farVis;
	// grass normals are noise, its lobe is the footprint's mean normal, unnormalised so it equals the mean of the per pixel lobes
	float3 lobeNormal = worldNormal;
	[branch] if (grass)
	{
		float3 normalSum = 0;
		float normalWeight = 0;
		const int2 lobeCenter = int2(groupThreadID) + RESOLVE_RADIUS;
		[unroll] for (int ly = -RESOLVE_RADIUS; ly <= RESOLVE_RADIUS; ly++)
		{
			[unroll] for (int lx = -RESOLVE_RADIUS; lx <= RESOLVE_RADIUS; lx++)
			{
				const uint lt = uint(lobeCenter.y + ly) * RESOLVE_LDS_DIM + uint(lobeCenter.x + lx);
				[branch] if (UnpackHalf4(g_near[lt]).w < 0.0)
				{
					continue;
				}
				const float lw = RESOLVE_KERNEL[(ly + RESOLVE_RADIUS) * (2 * RESOLVE_RADIUS + 1) + lx + RESOLVE_RADIUS] * ProbeDepthWeight(viewZ, g_position[lt].z, rcpTolerance);
				normalSum += g_normal[lt] * lw;
				normalWeight += lw;
			}
		}
		lobeNormal = ViewToWorldVector(normalSum / max(normalWeight, 1e-4), FrameBuffer::CameraViewInverse);
	}
	InterpolateProbes(pxCoord, groupCell, groupSubtile, worldPos, lobeNormal, viewZ, grass, farIrradiance, fallbackIrradiance, farVis);

	// geometry aware reconstruction of the near field, with its moments for the history clamp
	float4 nearSum = 0;
	float4 nearSqSum = 0;
	float3 crossSum = 0;
	float weightSum = 0;
	float4 nearSpatial = 0;
	float spatialSum = 0;
	const int2 center = int2(groupThreadID) + RESOLVE_RADIUS;
	[unroll] for (int dy = -RESOLVE_RADIUS; dy <= RESOLVE_RADIUS; dy++)
	{
		[unroll] for (int dx = -RESOLVE_RADIUS; dx <= RESOLVE_RADIUS; dx++)
		{
			const uint tap = uint(center.y + dy) * RESOLVE_LDS_DIM + uint(center.x + dx);
			const float4 nearValue = UnpackHalf4(g_near[tap]);
			[branch] if (nearValue.w < 0.0)
			{
				continue;
			}
			const float spatial = RESOLVE_KERNEL[(dy + RESOLVE_RADIUS) * (2 * RESOLVE_RADIUS + 1) + dx + RESOLVE_RADIUS];
			nearSpatial += nearValue * spatial;
			spatialSum += spatial;

			float geometry;
			[flatten] if (grass)
			{
				geometry = ProbeDepthWeight(viewZ, g_position[tap].z, rcpTolerance);
			}
			else
			{
				const float cosine = saturate(dot(viewNormal, g_normal[tap]));
				const float cosine2 = cosine * cosine;
				geometry = ProbePlaneWeight(viewPos, viewNormal, g_position[tap], rcpTolerance) * cosine2 * cosine2;
			}
			const float weight = spatial * geometry;
			[branch] if (weight <= 0.0)
			{
				continue;
			}
			nearSum += nearValue * weight;
			nearSqSum += nearValue * nearValue * weight;
			crossSum += nearValue.rgb * (nearValue.w * weight);
			weightSum += weight;
		}
	}

	// no traced neighbour shares this surface, take the plain spatial result and drop history
	const bool hasNeighbours = weightSum > 1e-4;
	float4 nearMean = float4(0, 0, 0, 1);
	[branch] if (hasNeighbours)
	{
		nearMean = nearSum / weightSum;
	}
	else if (spatialSum > 0.0)
	{
		nearMean = nearSpatial / spatialSum;
	}
	// swaying grass trades blades and gaps under each pixel, so it takes the whole footprint
	[branch] if (grass && spatialSum > 0.0)
	{
		nearMean = nearSpatial / spatialSum;
	}

	// far occlusion comes from the probes, near occlusion from this pixel's short march
	const float ao = max(nearMean.w * farVis, SSGI_EPS);
	const float fallbackOcclusion = pow(ao, aoExponent);
	const float3 radiance = ClampExposedRadiance(nearMean.rgb + nearMean.w * (farIrradiance + fallbackIrradiance * fallbackOcclusion));

	// motion vector history, rejected where last frame saw other geometry
	float4 history = 0;
	float historyWeight = 0;
	float historyFrames = 0;
	float historyMoment = 0;
	const float2 prevUV = uv + srcMotion[pxCoord];
	[branch] if (ResetHistory == 0 && hasNeighbours && all(prevUV > 0.0) && all(prevUV < 1.0))
	{
		const float3 previousWorldPos = worldPos + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz;
		const float4 previousClip = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(previousWorldPos, 1.0));
		const float expectedZ = abs(previousClip.w);
		const float depthTolerance = max(1.0, viewZ * 0.03);

		const float2 prevPixel = prevUV * PrevFrameDim - 0.5;
		const int2 basePixel = int2(floor(prevPixel));
		const float2 fraction = prevPixel - basePixel;
		[unroll] for (uint corner = 0; corner < 4; corner++)
		{
			const int2 tap = basePixel + int2(corner & 1u, corner >> 1);
			[branch] if (any(tap < 0) || any(tap >= int2(PrevFrameDim)))
			{
				continue;
			}
			const float3 prevGeo = srcPrevGeo[tap];
			[branch] if (prevGeo.x <= FP_Z)
			{
				continue;
			}
			// moving objects keep their depth, static ones match the reprojected depth
			const bool depthMatches = abs(prevGeo.x - expectedZ) <= depthTolerance || abs(prevGeo.x - viewZ) <= depthTolerance;
			const bool normalMatches = grass || dot(GBuffer::DecodeNormal(prevGeo.yz), worldNormal) > RESOLVE_HISTORY_NORMAL;
			[branch] if (!(depthMatches && normalMatches))
			{
				continue;
			}
			const float weight = ProbeBilinearWeight(corner, fraction);
			const float2 prevFrames = srcPrevFrames[tap];
			history += srcPrevOutput[tap] * weight;
			historyFrames += prevFrames.x * weight;
			historyMoment += prevFrames.y * prevFrames.y * weight;
			historyWeight += weight;
		}

		// thin geometry moves under the bilinear footprint with jitter and wind, take any matching 3x3 neighbour before dropping history
		[branch] if (historyWeight <= RESOLVE_HISTORY_MIN_WEIGHT)
		{
			history = 0;
			historyFrames = 0;
			historyMoment = 0;
			historyWeight = 0;
			const int2 nearestPixel = int2(floor(prevPixel + 0.5));
			[unroll] for (int fy = -1; fy <= 1; fy++)
			{
				[unroll] for (int fx = -1; fx <= 1; fx++)
				{
					const int2 tap = nearestPixel + int2(fx, fy);
					[branch] if (any(tap < 0) || any(tap >= int2(PrevFrameDim)))
					{
						continue;
					}
					const float3 prevGeo = srcPrevGeo[tap];
					[branch] if (prevGeo.x <= FP_Z)
					{
						continue;
					}
					const bool depthMatches = abs(prevGeo.x - expectedZ) <= depthTolerance || abs(prevGeo.x - viewZ) <= depthTolerance;
					const bool normalMatches = grass || dot(GBuffer::DecodeNormal(prevGeo.yz), worldNormal) > RESOLVE_HISTORY_NORMAL;
					[branch] if (!(depthMatches && normalMatches))
					{
						continue;
					}
					const float2 prevFrames = srcPrevFrames[tap];
					history += srcPrevOutput[tap];
					historyFrames += prevFrames.x;
					historyMoment += prevFrames.y * prevFrames.y;
					historyWeight += 1.0;
				}
			}
		}
	}

	float4 result = float4(LinearToYCoCg(radiance), ao);
	uint frames = 1;
	float moment = result.x * result.x;
	[branch] if (historyWeight > RESOLVE_HISTORY_MIN_WEIGHT)
	{
		// lighting is near + v * (far + fallback * (v * farVis)^p), linearised around the mean v
		const float4 variance = max(nearSqSum / weightSum - nearMean * nearMean, 0.0);
		const float3 covariance = crossSum / weightSum - nearMean.rgb * nearMean.w;
		const float3 slope = farIrradiance + fallbackIrradiance * (fallbackOcclusion * (aoExponent + 1.0));
		const float3 lightingMean = nearMean.rgb + nearMean.w * (farIrradiance + fallbackIrradiance * fallbackOcclusion);
		const float3 lightingSigma = sqrt(max(variance.rgb + slope * slope * variance.w + 2.0 * slope * covariance, 0.0));
		const float aoSigma = farVis * sqrt(variance.w);

		history /= historyWeight;
		historyMoment /= historyWeight;

		// the jittered probe grid moves the far field every frame, the spatial box cannot see that so its spread over time widens it
		const float temporalVariance = max(historyMoment - history.x * history.x, 0.0);
		const float3 temporalSigma = sqrt(temporalVariance) * max(lightingMean, 0.0) / max(LinearToYCoCg(max(lightingMean, 0.0)).x, SSGI_EPS);
		const float3 clampSigma = sqrt(lightingSigma * lightingSigma + temporalSigma * temporalSigma);

		const float3 historyRadiance = clamp(YCoCgToLinear(history.rgb), lightingMean - RESOLVE_CLAMP_SIGMA * clampSigma, lightingMean + RESOLVE_CLAMP_SIGMA * clampSigma);
		const float historyAO = clamp(history.w, ao - RESOLVE_CLAMP_SIGMA * aoSigma, ao + RESOLVE_CLAMP_SIGMA * aoSigma);
		frames = min(uint(historyFrames / historyWeight + 0.5) + 1u, max(uint(MaxHistoryFrames), 1u));
		const float alpha = rcp(float(frames));
		result = float4(LinearToYCoCg(lerp(historyRadiance, radiance, alpha)), lerp(historyAO, ao, alpha));

		// the moment follows the clamped mean so the spread stays its own
		const float clampedLuma = LinearToYCoCg(historyRadiance).x;
		moment = lerp(historyMoment + clampedLuma * clampedLuma - history.x * history.x, moment, alpha);
	}
	result.w = max(result.w, SSGI_EPS);

	outProbeOutput[pxCoord] = result;
	outFrames[pxCoord] = float2(frames, sqrt(max(moment, 0.0)));
}
