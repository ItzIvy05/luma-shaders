// Turns cascade 0 into per-pixel irradiance and AO on the work grid, then blends in last frame's reprojected result so the probe jitter averages out.

#include "RadianceCascades/Common.hlsli"

Texture2D<float4> DepthNormal : register(t0);
Texture2D<float4> Cascade0 : register(t1);
Texture2D<float4> History : register(t2);
Texture2D<float2> MotionVectors : register(t3);  // full resolution, uv units
Texture2D<float4> PrevDepthNormal : register(t4);
Texture2D<uint2> Surface : register(t5);        // as in CascadeCS
Texture2D<float3> HistoryStats : register(t6);  // frames accumulated, temporal sigma of luminance and of AO
Texture2D<float4> Cascade0Moment : register(t7);
Texture2D<float4> HistoryMoment : register(t8);
Texture2D<float4> Cascade0Env : register(t9);
Texture2D<float4> HistoryAmbient : register(t10);
Texture2D<float4> SrcMasks : register(t11);

RWTexture2D<float4> OutIrradianceAO : register(u0);
RWTexture2D<float3> OutStats : register(u1);
RWTexture2D<float4> OutMoment : register(u2);   // luminance arriving at the pixel: xyz summed by world direction, w total
RWTexture2D<float4> OutAmbient : register(u3);  // rgb: share of the environment's light that reaches the pixel

groupshared float4 gCurrent[8][8];
groupshared uint gKnown[8][8];
groupshared float3 gAmbient[8][8];
groupshared float4 gPlane[8][8];

static const float kClampSigma = 2.0;
static const float kHistorySearch = 2.0;   // work pixels around the reprojected position searched for an uncovered pixel's history
static const float kWideConfidence = 0.5;  // trust in history found that way; also the bilinear confidence below which it is searched
static const float kFullTrust = 0.6;
static const float kProbeRingThreshold = 0.25;
static const float kProbeRingWeight = 0.5;

// How well last frame's work pixel tap matches this pixel, 0 to 1: at its depth, or where its world position was last frame, and facing the same way unless it is grass.
float HistoryMatch(int2 tap, float viewZ, float stillZ, float3 N, bool grass, float tolerance)
{
	float match = 0;
	[branch] if (all(tap >= 0) && all(tap < (int2)WorkSize))
	{
		const float4 prevDN = PrevDepthNormal[tap];
		const float change = min(abs(prevDN.x - viewZ), abs(prevDN.x - stillZ));
		match = saturate(1.0 - change / tolerance) * (grass ? 1.0 : saturate((dot(prevDN.yzw, N) - 0.5) / 0.3));
	}
	return match;
}

struct Probe
{
	float4 light;
	float4 moment;
	float4 env;
	float weight;
};

// The mean of a probe's four directions.
Probe ReadProbe(int2 p, float2 rcpCascadeSize)
{
	const float2 uv = (p * 2 + 1) * rcpCascadeSize;
	Probe probe;
	probe.light = Cascade0.SampleLevel(samplerLinearClamp, uv, 0);
	probe.moment = Cascade0Moment.SampleLevel(samplerLinearClamp, uv, 0);
	probe.env = 0;
	[branch] if (AmbientAmount > 0)
		probe.env = Cascade0Env.SampleLevel(samplerLinearClamp, uv, 0);
	probe.weight = 1;
	return probe;
}

void Accumulate(inout Probe sum, Probe probe, float w)
{
	sum.light += w * probe.light;
	sum.moment += w * probe.moment;
	sum.env += w * probe.env;
	sum.weight += w;
}

// How much probe p lies on the plane of, and faces like, the surface at P with normal N; -1 where it has no surface.
float ProbeAffinity(int2 p, float3 P, float3 N)
{
	const uint2 q = (uint2)clamp(ProbeCentre((uint2)p, 0), 0.5, (float2)WorkSize - 0.5);
	const float4 dn = DepthNormal[q];
	const float facing = saturate(dot(dn.yzw, N));
	return dn.x > 1e6 ? -1.0 : PlaneWeight(WorkToViewPosition(q + 0.5, dn.x), P, N, 0.05) * (facing * facing + 0.02);
}

[numthreads(8, 8, 1)] void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
	// Every thread reaches the group barrier below, so out-of-range and sky pixels only skip work.
	const int2 pixel = (int2)(gid.xy * 6 + gtid.xy) - 1;
	const bool inside = all(pixel >= 0) && all(pixel < (int2)WorkSize);
	const float4 dn = inside ? DepthNormal[pixel] : 0;
	const float viewZ = dn.x;
	const float3 N = dn.yzw;
	const bool valid = inside && viewZ > SharedData::CameraData.y && viewZ <= 1e6;
	const float3 P = WorkToViewPosition(pixel + 0.5, viewZ);

	const bool traceAmbient = AmbientAmount > 0;
	bool known = false;
	float4 current = float4(0, 0, 0, 1);
	float4 moment = 0;
	float3 ambient = 1;
	[branch] if (valid)
	{
		uint2 cascadeSize;
		Cascade0.GetDimensions(cascadeSize.x, cascadeSize.y);
		const float2 rcpCascadeSize = 1.0 / cascadeSize;
		const float2 grid = (pixel + 0.5 - ProbeJitter) / kProbeSpacing0 - 0.5;
		const int2 base = (int2)floor(grid);
		const float2 f = grid - base;
		const int2 probes = (int2)((WorkSize + kProbeSpacing0 - 1) / kProbeSpacing0);

		Probe same = (Probe)0;
		Probe plain = (Probe)0;
		[unroll] for (uint k = 0; k < 4; ++k)
		{
			const int2 p = clamp(base + int2(k & 1, k >> 1), 0, probes - 1);
			const float w = ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y);
			const float affinity = ProbeAffinity(p, P, N);
			[branch] if (affinity >= 0)
			{
				const Probe probe = ReadProbe(p, rcpCascadeSize);
				Accumulate(plain, probe, w);
				Accumulate(same, probe, w * affinity);
			}
		}
		[branch] if (same.weight < kProbeRingThreshold)
		{
			[loop] for (uint k = 0; k < 16; ++k)
			{
				const int2 offset = (int2)uint2(k & 3u, k >> 2) - 1;
				const int2 p = base + offset;
				if (all(offset >= 0 && offset <= 1) || any(p < 0) || any(p >= probes))
					continue;
				const float2 d = (float2)p - grid;
				const float w = kProbeRingWeight * rcp(1.0 + dot(d, d)) * ProbeAffinity(p, P, N);
				[branch] if (w > 1e-4)
					Accumulate(same, ReadProbe(p, rcpCascadeSize), w);
			}
		}
		// Thin objects can have no probe on their own surface, and against the sky none at all: then only their neighbours and history know the light.
		if (same.weight <= 1e-3)
			same = plain;
		known = same.weight > 1e-3;
		if (known) {
			current = float4(same.light.rgb * (Strength / same.weight), saturate(same.light.a / same.weight));
			moment = float4(FrameBuffer::ViewToWorld(same.moment.xyz, false), same.moment.w) / same.weight;
			if (traceAmbient && same.env.a > 1e-4 * same.weight)
				ambient = saturate(same.env.rgb / same.env.a);
		}
	}
	gCurrent[gtid.y][gtid.x] = current;
	gKnown[gtid.y][gtid.x] = known ? 1u : 0u;
	gAmbient[gtid.y][gtid.x] = ambient;
	gPlane[gtid.y][gtid.x] = float4(N, dot(N, P));
	GroupMemoryBarrierWithGroupSync();
	if (!inside || any(gtid.xy < 1) || any(gtid.xy > 6))
		return;
	if (!valid) {
		OutIrradianceAO[pixel] = current;
		OutStats[pixel] = 0;
		OutMoment[pixel] = 0;
		OutAmbient[pixel] = 1;
		return;
	}

	float4 sum = 0;
	float4 sumSq = 0;
	float3 ambientSum = 0;
	float3 ambientSumSq = 0;
	float count = 0;
	const float planeTolerance = max(viewZ * 0.05, 1.0);
	[unroll] for (int dy = -1; dy <= 1; ++dy)
		[unroll] for (int dx = -1; dx <= 1; ++dx)
	{
		int2 g = (int2)gtid.xy + int2(dx, dy);
		if (gKnown[g.y][g.x] != 0u) {
			const float4 plane = gPlane[g.y][g.x];
			const float w = exp(-abs(plane.w - dot(plane.xyz, P)) / planeTolerance) * saturate(dot(plane.xyz, N));
			float4 n = gCurrent[g.y][g.x];
			sum += w * n;
			sumSq += w * n * n;
			const float3 a = gAmbient[g.y][g.x];
			ambientSum += w * a;
			ambientSumSq += w * a * a;
			count += w;
		}
	}
	const float4 mean = sum / max(count, 1e-6);
	const float4 spatialVariance = max(sumSq / max(count, 1e-6) - mean * mean, 0.0);
	const float3 ambientMean = ambientSum / max(count, 1e-6);
	if (count > 1e-6) {
		current = float4(mean.rgb, known ? current.a : mean.a);
		ambient = known ? ambient : ambientMean;
	}

	// Reproject with the engine's motion vectors; each bilinear tap must match in depth and normal.
	float2 uv = (pixel + 0.5) * RcpWorkSize;
	float2 prevUV = uv + MotionVectors[WorkToFullPixel((uint2)pixel)];
	const float2 prevPos = prevUV * WorkSize - 0.5 + JitterShift;
	float4 history = 0;
	float4 historyMoment = 0;
	float3 historyAmbient = 0;
	float3 stats = 0;
	float confidence = 0;
	float trust = 0;
	[branch] if (HistoryWeight > 0 && all(prevPos > -kHistorySearch) && all(prevPos < WorkSize + kHistorySearch - 1.0))
	{
		float3 prevWS = FrameBuffer::ViewToWorld(P) + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz;
		float stillZ = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(prevWS, 1)).w;
		const float tolerance = max(viewZ * 0.05, 1.0);
		const float2 slope = UnpackSlope(Surface[pixel].y);
		const bool grass = abs(SrcMasks[WorkToFullPixel((uint2)pixel)].y - 2.0) < 0.5;
		const int2 base = (int2)floor(prevPos);
		const float2 f = prevPos - base;
		[unroll] for (uint k = 0; k < 4; ++k)
		{
			const int2 tap = base + int2(k & 1, k >> 1);
			float w = ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y);
			w *= HistoryMatch(tap, viewZ, stillZ, N, grass, tolerance + viewZ * abs(dot(slope, tap - prevPos)));
			history += w * History[tap];
			historyMoment += w * HistoryMoment[tap];
			[branch] if (traceAmbient)
				historyAmbient += w * HistoryAmbient[tap].rgb;
			stats += w * HistoryStats[tap];
			confidence += w;
		}
		trust = saturate(confidence / kFullTrust);

		// Uncovered this frame, from behind a post or a pillar: last frame usually saw the same surface a pixel or two beside it.
		[branch] if (confidence < kWideConfidence)
		{
			const int2 centre = (int2)floor(prevPos + 0.5);
			float4 wideHistory = 0;
			float4 wideMoment = 0;
			float3 wideAmbient = 0;
			float3 wideStats = 0;
			float wideWeight = 0;
			[loop] for (uint k = 0; k < 25; ++k)
			{
				const int2 offset = (int2)uint2(k % 5u, k / 5u) - 2;
				const int2 tap = centre + offset;
				const float w = HistoryMatch(tap, viewZ, stillZ, N, grass, tolerance + viewZ * abs(dot(slope, tap - prevPos))) * rcp(1.0 + dot(offset, offset));
				[branch] if (w > 0)
				{
					wideHistory += w * History[tap];
					wideMoment += w * HistoryMoment[tap];
					[branch] if (traceAmbient)
						wideAmbient += w * HistoryAmbient[tap].rgb;
					wideStats += w * HistoryStats[tap];
					wideWeight += w;
				}
			}
			if (wideWeight > 1e-3) {
				const float scale = kWideConfidence / wideWeight;
				history = wideHistory * scale;
				historyMoment = wideMoment * scale;
				historyAmbient = wideAmbient * scale;
				stats = wideStats * scale;
				confidence = kWideConfidence;
				trust = kWideConfidence;
			}
		}
	}

	float3 newStats = float3(known ? 1 : 0, 0, 0);
	[branch] if (confidence > 1e-3)
	{
		history /= confidence;
		historyMoment /= confidence;
		historyAmbient /= confidence;
		stats /= confidence;
		if (known) {
			// History may stray from this frame's 3x3 mean by its spread in space and over time, no further.
			const float3 temporalSigma = stats.y * mean.rgb / max(dot(mean.rgb, kLuminance), 1e-6);
			const float4 sigma = sqrt(spatialVariance + float4(temporalSigma * temporalSigma, stats.z * stats.z));
			history = clamp(history, mean - kClampSigma * sigma, mean + kClampSigma * sigma);
			const float3 ambientSigma = sqrt(max(ambientSumSq / max(count, 1e-6) - ambientMean * ambientMean, 0.0) + stats.z * stats.z);
			historyAmbient = clamp(historyAmbient, ambientMean - kClampSigma * ambientSigma, ambientMean + kClampSigma * ambientSigma);

			const float frames = min(stats.x * trust + 1.0, 1.0 / (1.0 - HistoryWeight));
			const float alpha = 1.0 / frames;
			const float2 delta = float2(dot(current.rgb - history.rgb, kLuminance), current.a - history.a);
			newStats = float3(frames, sqrt((1.0 - alpha) * (stats.yz * stats.yz + alpha * delta * delta)));
			current = lerp(history, current, alpha);
			moment = lerp(historyMoment, moment, alpha);
			ambient = lerp(historyAmbient, ambient, alpha);
		} else {
			current = history;
			moment = historyMoment;
			ambient = historyAmbient;
			newStats = float3(stats.x * trust, stats.yz);
		}
	}
	OutIrradianceAO[pixel] = current;
	OutStats[pixel] = newStats;
	OutMoment[pixel] = moment;
	OutAmbient[pixel] = float4(ambient, 1);
}
