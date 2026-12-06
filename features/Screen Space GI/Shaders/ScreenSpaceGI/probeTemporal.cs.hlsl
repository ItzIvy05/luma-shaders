#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "ScreenSpaceGI/common.hlsli"
#include "ScreenSpaceGI/probeCommon.hlsli"

StructuredBuffer<ProbeInfo> srcProbeInfo : register(t0);
StructuredBuffer<ProbeInfo> srcPrevProbeInfo : register(t1);
StructuredBuffer<ProbeData> srcProbeRaw : register(t2);
StructuredBuffer<ProbeData> srcPrevProbeHistory : register(t3);
Texture2D<float2> srcMotion : register(t4);
Buffer<uint> srcProbeArgs : register(t5);
Texture2D<uint> srcAdaptiveIndex : register(t6);
Texture2D<uint> srcPrevAdaptiveIndex : register(t7);

RWStructuredBuffer<ProbeData> outProbeHistory : register(u0);

static const float PROBE_CLAMP_SIGMA = 2.0;
static const float PROBE_HISTORY_MIN_WEIGHT = 0.01;

void AccumulateMoments(inout ProbeSH mean, inout ProbeSH meanSq, ProbeSH sh, float weight)
{
	[unroll] for (uint i = 0; i < 3; i++)
	{
		mean.traced[i] += sh.traced[i] * weight;
		mean.fallback[i] += sh.fallback[i] * weight;
		meanSq.traced[i] += sh.traced[i] * sh.traced[i] * weight;
		meanSq.fallback[i] += sh.fallback[i] * sh.fallback[i] * weight;
	}
	mean.visibility += sh.visibility * weight;
	meanSq.visibility += sh.visibility * sh.visibility * weight;
}

// history is clipped to the raw neighbourhood so moving light never ghosts
void ClampToMoments(inout ProbeSH history, ProbeSH mean, ProbeSH meanSq)
{
	[unroll] for (uint i = 0; i < 3; i++)
	{
		const sh2 tracedSigma = sqrt(max(meanSq.traced[i] - mean.traced[i] * mean.traced[i], 0.0));
		const sh2 fallbackSigma = sqrt(max(meanSq.fallback[i] - mean.fallback[i] * mean.fallback[i], 0.0));
		history.traced[i] = clamp(history.traced[i], mean.traced[i] - PROBE_CLAMP_SIGMA * tracedSigma, mean.traced[i] + PROBE_CLAMP_SIGMA * tracedSigma);
		history.fallback[i] = clamp(history.fallback[i], mean.fallback[i] - PROBE_CLAMP_SIGMA * fallbackSigma, mean.fallback[i] + PROBE_CLAMP_SIGMA * fallbackSigma);
	}
	const float visibilitySigma = sqrt(max(meanSq.visibility - mean.visibility * mean.visibility, 0.0));
	history.visibility = clamp(history.visibility, mean.visibility - PROBE_CLAMP_SIGMA * visibilitySigma, mean.visibility + PROBE_CLAMP_SIGMA * visibilitySigma);
}

[numthreads(64, 1, 1)] void main(const uint probeIndex : SV_DispatchThreadID) {
	const uint probeEnd = ProbeCount + min(srcProbeArgs[3], AdaptiveMax);
	[branch] if (probeIndex >= probeEnd)
	{
		return;
	}

	const ProbeInfo info = srcProbeInfo[probeIndex];
	[branch] if (info.viewZ <= 0.0)
	{
		outProbeHistory[probeIndex] = (ProbeData)0;
		return;
	}

	const ProbeSH raw = UnpackProbe(srcProbeRaw[probeIndex]);
	const uint2 pxCoord = ProbePixel(info);

	// raw moments of the uniform probes around this one
	ProbeSH mean = (ProbeSH)0;
	ProbeSH meanSq = (ProbeSH)0;
	AccumulateMoments(mean, meanSq, raw, 1.0);
	float momentWeight = 1.0;
	const int2 centerCell = int2(pxCoord / PROBE_TILE);
	[unroll] for (int dy = -1; dy <= 1; dy++)
	{
		[unroll] for (int dx = -1; dx <= 1; dx++)
		{
			const int2 cell = centerCell + int2(dx, dy);
			[branch] if (any(cell < 0) || any(cell >= int2(ProbeGridDim)))
			{
				continue;
			}
			const uint index = uint(cell.y) * ProbeGridDim.x + uint(cell.x);
			[branch] if (index == probeIndex)
			{
				continue;
			}
			const float weight = ProbeReceiverWeight(srcProbeInfo[index], info.worldPos, info.worldNormal, info.viewZ, false);
			[branch] if (weight <= 0.0)
			{
				continue;
			}
			AccumulateMoments(mean, meanSq, UnpackProbe(srcProbeRaw[index]), weight);
			momentWeight += weight;
		}
	}
	// adaptive probes light what the grid misses, so they are neighbours too
	const int2 centerSubtile = int2(pxCoord / PROBE_SUBTILE);
	const int2 subtileDim = int2((uint2(OUT_FRAME_DIM) + PROBE_SUBTILE - 1) / PROBE_SUBTILE);
	[unroll] for (int sy = -1; sy <= 1; sy++)
	{
		[unroll] for (int sx = -1; sx <= 1; sx++)
		{
			const int2 subtile = centerSubtile + int2(sx, sy);
			[branch] if (any(subtile < 0) || any(subtile >= subtileDim))
			{
				continue;
			}
			const uint adaptive = srcAdaptiveIndex[subtile];
			const uint index = ProbeCount + adaptive;
			[branch] if (adaptive == PROBE_INVALID || index == probeIndex)
			{
				continue;
			}
			const float weight = ProbeReceiverWeight(srcProbeInfo[index], info.worldPos, info.worldNormal, info.viewZ, false);
			[branch] if (weight <= 0.0)
			{
				continue;
			}
			AccumulateMoments(mean, meanSq, UnpackProbe(srcProbeRaw[index]), weight);
			momentWeight += weight;
		}
	}
	ProbeSHScale(mean, rcp(momentWeight));
	ProbeSHScale(meanSq, rcp(momentWeight));

	// motion vector reprojection onto last frame's uniform grid
	ProbeSH history = (ProbeSH)0;
	float historyWeight = 0;
	float historyFrames = 0;
	const float2 prevUV = (pxCoord + 0.5) * RCP_OUT_FRAME_DIM + srcMotion[pxCoord];
	[branch] if (ResetHistory == 0 && all(prevUV > 0.0) && all(prevUV < 1.0))
	{
		const uint prevFrameIndex = NoiseFrameIndex - min(NoiseFrameIndex, 1u);
		int2 baseCell;
		float2 fraction;
		ProbeBilinear(prevUV * PrevFrameDim, ProbeJitter(prevFrameIndex), baseCell, fraction);

		[unroll] for (uint corner = 0; corner < 4; corner++)
		{
			const int2 cell = baseCell + int2(corner & 1u, corner >> 1);
			[branch] if (any(cell < 0) || any(cell >= int2(PrevProbeGridDim)))
			{
				continue;
			}
			const uint index = uint(cell.y) * PrevProbeGridDim.x + uint(cell.x);
			ProbeInfo prevInfo = srcPrevProbeInfo[index];
			// last frame's camera relative position into this frame's
			prevInfo.worldPos += FrameBuffer::CameraPreviousPosAdjust.xyz - FrameBuffer::CameraPosAdjust.xyz;
			const float weight = ProbeBilinearWeight(corner, fraction) * ProbeReceiverWeight(prevInfo, info.worldPos, info.worldNormal, info.viewZ, false);
			[branch] if (weight <= 0.0)
			{
				continue;
			}
			const ProbeData prevData = srcPrevProbeHistory[index];
			ProbeSHAdd(history, UnpackProbe(prevData), weight);
			historyFrames += float(prevData.meta.x) * weight;
			historyWeight += weight;
		}

		// last frame's adaptive probes on their jittered 4 px grid, the uniform grid rarely fits where they were needed
		const float2 subtilePos = (prevUV * PrevFrameDim - (float2(ProbeJitter(prevFrameIndex) % PROBE_SUBTILE) + 0.5)) / PROBE_SUBTILE;
		const int2 baseSubtile = int2(floor(subtilePos));
		const float2 subtileFraction = subtilePos - baseSubtile;
		const int2 prevSubtileDim = int2((uint2(PrevFrameDim) + PROBE_SUBTILE - 1) / PROBE_SUBTILE);
		const uint prevProbeCount = PrevProbeGridDim.x * PrevProbeGridDim.y;
		[unroll] for (uint subCorner = 0; subCorner < 4; subCorner++)
		{
			const int2 subtile = baseSubtile + int2(subCorner & 1u, subCorner >> 1);
			[branch] if (any(subtile < 0) || any(subtile >= prevSubtileDim))
			{
				continue;
			}
			const uint adaptive = srcPrevAdaptiveIndex[subtile];
			[branch] if (adaptive == PROBE_INVALID)
			{
				continue;
			}
			const uint index = prevProbeCount + adaptive;
			ProbeInfo prevInfo = srcPrevProbeInfo[index];
			prevInfo.worldPos += FrameBuffer::CameraPreviousPosAdjust.xyz - FrameBuffer::CameraPosAdjust.xyz;
			const float weight = ProbeBilinearWeight(subCorner, subtileFraction) * ProbeReceiverWeight(prevInfo, info.worldPos, info.worldNormal, info.viewZ, false);
			[branch] if (weight <= 0.0)
			{
				continue;
			}
			const ProbeData prevData = srcPrevProbeHistory[index];
			ProbeSHAdd(history, UnpackProbe(prevData), weight);
			historyFrames += float(prevData.meta.x) * weight;
			historyWeight += weight;
		}
	}

	ProbeSH result = raw;
	uint frames = 1;
	[branch] if (historyWeight > PROBE_HISTORY_MIN_WEIGHT)
	{
		ProbeSHScale(history, rcp(historyWeight));
		ClampToMoments(history, mean, meanSq);
		frames = min(uint(historyFrames / historyWeight + 0.5) + 1u, max(uint(MaxHistoryFrames), 1u));
		const float alpha = rcp(float(frames));
		ProbeSHScale(result, alpha);
		ProbeSHAdd(result, history, 1.0 - alpha);
	}

	outProbeHistory[probeIndex] = PackProbe(result, frames);
}
