#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "ScreenSpaceGI/common.hlsli"
#include "ScreenSpaceGI/probeCommon.hlsli"

#ifndef PROBE_SLICES
#	define PROBE_SLICES 16
#endif

Texture2D<float> srcWorkingDepth : register(t0);
Texture2D<float2> srcNormal : register(t1);
#ifdef PROBE_ADAPTIVE
Texture2D<float4> srcMasks : register(t2);
#endif

RWStructuredBuffer<ProbeInfo> outProbeInfo : register(u0);
#ifdef PROBE_ADAPTIVE
RWTexture2D<uint> outAdaptiveIndex : register(u1);
RWBuffer<uint> outProbeArgs : register(u2);
#endif

bool LoadProbeCandidate(uint2 pxCoord, out ProbeInfo info)
{
	info = (ProbeInfo)0;
	const bool inFrame = all(pxCoord < uint2(OUT_FRAME_DIM));
	const float viewZ = inFrame ? READ_DEPTH(srcWorkingDepth, min(pxCoord, uint2(OUT_FRAME_DIM) - 1)) : 0.0;
	const bool valid = inFrame && viewZ > FP_Z;
	[branch] if (valid)
	{
		const float2 uv = (pxCoord + 0.5) * RCP_OUT_FRAME_DIM;
		const float3 viewNormal = GBuffer::DecodeNormal(srcNormal[pxCoord]);
		info.worldPos = ViewToWorldPosition(ScreenToViewPosition(uv, viewZ), FrameBuffer::CameraViewInverse);
		info.pixel = pxCoord.x | (pxCoord.y << 16);
		info.worldNormal = normalize(ViewToWorldVector(viewNormal, FrameBuffer::CameraViewInverse));
		info.viewZ = viewZ;
	}
	return valid;
}

#ifndef PROBE_ADAPTIVE
[numthreads(8, 8, 1)] void main(const uint2 dtid : SV_DispatchThreadID) {
	[branch] if (any(dtid >= ProbeGridDim))
	{
		return;
	}

	const uint2 jitter = ProbeJitter(NoiseFrameIndex);
	const uint2 tileOrigin = dtid * PROBE_TILE;

	// sky under the jittered pixel moves the probe to another quadrant of its tile
	ProbeInfo info = (ProbeInfo)0;
	[loop] for (uint candidate = 0; candidate < 4; candidate++)
	{
		const uint2 offset = (jitter + uint2(candidate & 1u, candidate >> 1) * (PROBE_TILE / 2)) % PROBE_TILE;
		[branch] if (LoadProbeCandidate(tileOrigin + offset, info))
		{
			break;
		}
	}

	outProbeInfo[dtid.y * ProbeGridDim.x + dtid.x] = info;
}
#else
static const uint PROBES_PER_GROUP = 64 / PROBE_SLICES;
static const float PROBE_ADAPTIVE_COVERAGE = 0.1;

// a 4x4 sub-tile the uniform grid cannot light gets its own probe
[numthreads(8, 8, 1)] void main(const uint2 dtid : SV_DispatchThreadID) {
	const uint2 subtileDim = (uint2(OUT_FRAME_DIM) + PROBE_SUBTILE - 1) / PROBE_SUBTILE;
	[branch] if (any(dtid >= subtileDim))
	{
		return;
	}

	const uint2 jitter = ProbeJitter(NoiseFrameIndex);
	const uint2 pxCoord = min(dtid * PROBE_SUBTILE + jitter % PROBE_SUBTILE, uint2(OUT_FRAME_DIM) - 1);

	ProbeInfo info;
	[branch] if (!LoadProbeCandidate(pxCoord, info))
	{
		outAdaptiveIndex[dtid] = PROBE_INVALID;
		return;
	}

	const bool depthOnly = IsGrassMask(srcMasks[pxCoord].xy);

	int2 baseCell;
	float2 fraction;
	ProbeBilinear(pxCoord + 0.5, jitter, baseCell, fraction);

	float coverage = 0;
	[unroll] for (uint corner = 0; corner < 4; corner++)
	{
		const uint index = ProbeCellIndex(baseCell + int2(corner & 1u, corner >> 1), ProbeGridDim);
		coverage += ProbeBilinearWeight(corner, fraction) * ProbeReceiverWeight(outProbeInfo[index], info.worldPos, info.worldNormal, info.viewZ, depthOnly);
	}

	[branch] if (coverage >= PROBE_ADAPTIVE_COVERAGE)
	{
		outAdaptiveIndex[dtid] = PROBE_INVALID;
		return;
	}

	uint slot;
	InterlockedAdd(outProbeArgs[3], 1u, slot);
	[branch] if (slot >= AdaptiveMax)
	{
		outAdaptiveIndex[dtid] = PROBE_INVALID;
		return;
	}

	outProbeInfo[ProbeCount + slot] = info;
	outAdaptiveIndex[dtid] = slot;

	// indirect dispatch rows for the adaptive trace, x stays PROBE_DISPATCH_WIDTH
	[branch] if (slot % (PROBES_PER_GROUP * PROBE_DISPATCH_WIDTH) == 0)
	{
		InterlockedAdd(outProbeArgs[1], 1u);
	}
}
#endif
