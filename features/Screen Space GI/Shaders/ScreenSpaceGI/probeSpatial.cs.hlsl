#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "ScreenSpaceGI/common.hlsli"
#include "ScreenSpaceGI/probeCommon.hlsli"

StructuredBuffer<ProbeInfo> srcProbeInfo : register(t0);
StructuredBuffer<ProbeData> srcProbeHistory : register(t1);
Buffer<uint> srcProbeArgs : register(t2);

RWStructuredBuffer<ProbeData> outProbeFiltered : register(u0);

// 3x3 uniform probes, geometry weighted
[numthreads(64, 1, 1)] void main(const uint probeIndex : SV_DispatchThreadID) {
	const uint probeEnd = ProbeCount + min(srcProbeArgs[3], AdaptiveMax);
	[branch] if (probeIndex >= probeEnd)
	{
		return;
	}

	const ProbeInfo info = srcProbeInfo[probeIndex];
	[branch] if (info.viewZ <= 0.0)
	{
		outProbeFiltered[probeIndex] = (ProbeData)0;
		return;
	}

	ProbeSH sum = UnpackProbe(srcProbeHistory[probeIndex]);
	float weightSum = 1.0;

	const int2 centerCell = int2(ProbePixel(info) / PROBE_TILE);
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
			const float kernel = rcp(float((1 + abs(dx)) * (1 + abs(dy))));
			const float weight = kernel * ProbeReceiverWeight(srcProbeInfo[index], info.worldPos, info.worldNormal, info.viewZ, false);
			[branch] if (weight <= 0.0)
			{
				continue;
			}
			ProbeSHAdd(sum, UnpackProbe(srcProbeHistory[index]), weight);
			weightSum += weight;
		}
	}

	ProbeSHScale(sum, rcp(weightSum));
	outProbeFiltered[probeIndex] = PackProbe(sum, 0);
}
