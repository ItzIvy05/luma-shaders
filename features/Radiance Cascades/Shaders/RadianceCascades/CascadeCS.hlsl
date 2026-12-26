// One radiance cascade per dispatch, top down; a texel holds one half-slice of its probe's hemisphere, weighted so that a plain average is exact.

#include "Common/FrameBuffer.hlsli"
#include "RadianceCascades/Common.hlsli"
#include "RadianceCascades/Slice.hlsli"

Texture2D<float4> DepthNormal : register(t0);
Texture2D<float4> Radiance : register(t1);
Texture2D<uint2> Surface : register(t2);  // x: 1 / view z as a float, 0 for sky, y: PackSlope
Texture2D<float4> Parent : register(t3);  // the outputs of cascade CascadeIndex + 1
Texture2D<float4> ParentMoment : register(t4);
Texture2D<float4> ParentOpen : register(t5);
Texture2D<float4> ParentEnv : register(t6);
Texture2D<float4> Probes : register(t7);  // mip c - 1: the probes of cascade c, x: view z, yzw: view normal

RWTexture2D<float4> OutCascade : register(u0);  // rgb: light, a: visibility for the AO
RWTexture2D<float4> OutMoment : register(u1);   // luminance arriving, not cosine-weighted: xyz summed by view direction, w total
RWTexture2D<float4> OutEnv : register(u2);      // a: weight in the unoccluded environment light, rgb: a times the share left unblocked
RWTexture2D<float4> OutOpen : register(u3);     // w: share that nothing on screen hides, xyz: w times its mean view direction

#if defined(CASCADE0)
Texture3D<float3> FarRadiance : register(t14);
Texture2D<float> FarZenithDepth : register(t19);
#	if defined(SKYLIGHTING)
#		define SKYLIGHTING_PROBE_REGISTER t13
#		include "Skylighting/Skylighting.hlsli"
#	endif
#	include "RadianceCascades/FarLayer.hlsli"

#	include "RadianceCascades/Interior.hlsli"
#	include "RadianceCascades/Voxels.hlsli"
Texture3D<uint> BrickMap : register(t21);
StructuredBuffer<uint> CellInfo : register(t22);
StructuredBuffer<uint> CellRadiance : register(t23);
StructuredBuffer<uint> CellBounce : register(t24);
#	include "RadianceCascades/VoxelSurface.hlsli"

groupshared float4 gFirstPart[64];
groupshared float4 gSecondPart[64];
#elif defined(CASCADE_TOP)
#	include "RadianceCascades/Environment.hlsli"
#endif

groupshared float gArea[64];
#if !defined(CASCADE_TOP)
groupshared float gParentAffinity[256];
#endif

static const float kMaxSampleLuminance = 8.0;  // brighter samples are compressed, against fireflies
static const float kPatchDepthRatio = 2.0;     // a surface patch is followed until its depth halves or doubles
static const float kNearRise = 2.0;            // a patch's near end rises at most to this many times its sample's height, so a convex surface never hides itself
static const float kParentPlane = 0.01;        // share of the view depth a parent's surface may lie off this probe's plane
static const float kParentFacingFloor = 1e-3;
static const float kParentFloor = 1e-4;          // where no parent fits, the nearest four still blend
static const float kParentRingThreshold = 0.25;  // same-surface parent weight below which the outer ring is read
static const float kParentRingWeight = 0.5;
static const uint kMaxMip = 5;  // Mirrors RadianceCascades::kSurfaceMips.

struct Gathered
{
	float4 radiance;
	float4 moment;
	float4 env;
	float4 open;
};

#if !defined(CASCADE_TOP)
// Adds share w of a parent's light through the open part of the slice; env.a stays unoccluded.
void Accumulate(inout Gathered sum, Gathered parent, float w, float through)
{
	sum.radiance += (w * through) * parent.radiance;
	sum.moment += (w * through) * parent.moment;
	sum.env += w * float4(through * parent.env.rgb, parent.env.a);
	sum.open += (w * through) * parent.open;
}

Gathered ReadParent(uint2 pp, float2 at, float2 rcpParentSize)
{
	const float2 uv = ((pp << ParentTileBits) + at) * rcpParentSize;
	Gathered g;
	g.radiance = Parent.SampleLevel(samplerLinearClamp, uv, 0);
	g.moment = ParentMoment.SampleLevel(samplerLinearClamp, uv, 0);
	g.open = ParentOpen.SampleLevel(samplerLinearClamp, uv, 0);
	g.env = 0;
	[branch] if (AmbientAmount > 0)
		g.env = ParentEnv.SampleLevel(samplerLinearClamp, uv, 0);
	return g;
}

// How well parent probe pp matches the surface at P with normal N; 0 where it has no surface.
float ParentAffinity(uint2 pp, float3 P, float3 N)
{
	const float4 parent = Probes.Load(int3(pp, CascadeIndex));
	const float2 pos = min(ProbeCentre(pp, CascadeIndex + 1), WorkSize - 0.5);
	float facing = saturate(dot(parent.yzw, N));
	facing *= facing;
	facing *= facing;
	return parent.x > 1e6 ? 0.0 : PlaneWeight(WorkToViewPosition(pos, parent.x), P, N, kParentPlane) * (facing * facing + kParentFacingFloor) + kParentFloor;
}

// Weight of parent k of the 4x4 round the probe, 0 for the nearest four and off the grid.
float RingWeight(uint k, int2 base, float2 parentGrid, float affinity)
{
	const int2 offset = int2(k & 3, k >> 2) - 1;
	const int2 pp = base + offset;
	const float2 d = (float2)pp - parentGrid;
	const bool counts = affinity > kParentFacingFloor && any(offset < 0 || offset > 1) && all(pp >= 0) && all(pp < (int2)ParentProbes);
	return counts ? kParentRingWeight * affinity * rcp(1.0 + dot(d, d)) : 0.0;
}
#endif

#if defined(CASCADE_TOP)
float4 TopEnvironment(float3 P, float3 N, float3 mean, float4 open)
{
	const float3 nWS = normalize(FrameBuffer::ViewToWorld(N, false));
	const Environment environment = LoadEnvironment(FrameBuffer::ViewToWorld(P), nWS);
	const float3 openMean = open.xyz / max(open.w, 1.0 / kSliceBits);
	const float3 seen = open.w * EnvironmentRadiance(environment, FrameBuffer::ViewToWorld(openMean * min(1.0, rsqrt(max(dot(openMean, openMean), 1e-6))), false));
	const float3 full = EnvironmentRadiance(environment, FrameBuffer::ViewToWorld(mean, false));
	const float fullLuminance = dot(full, kLuminance);
	const float3 share = (seen + 0.02 * dot(seen, kLuminance)) / max(full + 0.02 * fullLuminance, 1e-12);
	const float weight = fullLuminance / max(dot(EnvironmentRadiance(environment, nWS * (2.0 / 3.0)), kLuminance), 1e-6);
	return float4(share * weight, weight);
}
#endif

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint gi : SV_GroupIndex) {
#if defined(CASCADE0)
	const uint2 tileBits = 1;
#else
	const uint2 tileBits = TileBits;
#endif
	const uint2 probe = dtid.xy >> tileBits;
	const uint2 local = dtid.xy & ((1u << tileBits) - 1u);
	const uint dirCount = 1u << (tileBits.x + tileBits.y);
	const uint j = DirectionIndex(local);

	const float2 probePos = clamp(ProbeCentre(probe, CascadeIndex), 0.5, WorkSize - 0.5);
#if defined(CASCADE0)
	const float4 dn = DepthNormal[(uint2)probePos];
#else
	const float4 dn = Probes.Load(int3(probe, CascadeIndex - 1));
#endif
	const bool gather = all(probe * ProbeSpacing(CascadeIndex) < WorkSize) && dn.x > SharedData::CameraData.y && dn.x <= 1e6;
	const float viewZ = dn.x;
	const float3 N = dn.yzw;
	const float3 P = WorkToViewPosition(probePos, viewZ);
	const float interior = InteriorShare(P);
	const float2 dir = DirectionFromIndex(j, dirCount);
	const Slice slice = MakeSlice(P, N, float3(NDCToViewMul * dir * RcpWorkSize, 0));
	gArea[gi] = gather ? SliceArea(slice) : 0.0;

#if !defined(CASCADE_TOP)
	const uint2 spanBits = min(tileBits, 3u);
	const uint2 slotXY = gtid.xy >> spanBits;
	const uint slot = slotXY.x + (slotXY.y << (3u - spanBits.x));
	const uint2 inProbe = gtid.xy & ((1u << spanBits) - 1u);
	const uint lane = inProbe.x + (inProbe.y << spanBits.x);
	const uint lanes = 1u << (spanBits.x + spanBits.y);

	const float2 parentGrid = probePos / ProbeSpacing(CascadeIndex + 1) - 0.5;
	const int2 base = (int2)floor(parentGrid);
	[branch] if (gather)
	{
		[loop] for (uint i = lane; i < 16; i += lanes)
			gParentAffinity[slot * 16 + i] = ParentAffinity((uint2)clamp(base + int2(i & 3, i >> 2) - 1, 0, (int2)ParentProbes - 1), P, N);
	}
#endif

	const float ign = frac(frac(52.9829189 * frac(dot((float2)probe, float2(0.06711056, 0.00583715)))) + (reversebits(FrameIndex & 3u) >> 30) * 0.25);
	const float jitter = frac(ign + j * 0.61803399);

#if defined(CASCADE0)
	const float3 surfaceMS = FrameBuffer::ViewToWorld(P);
	const float3 nWS = normalize(FrameBuffer::ViewToWorld(N, false));
	const float3 surfaceAbs = surfaceMS + FrameBuffer::CameraPosAdjust.xyz;
	float4 part = 0;
	[branch] if (gather && interior > 0)
		part = WalkSurface(surfaceAbs, nWS, lane);
	else if (gather && FarEnabled)
		part = float4(FarCover(surfaceMS, nWS, ign, lane * (kFarCoverTaps / 4), kFarCoverTaps / 4), 0);
	gFirstPart[gi] = part;
#endif
	GroupMemoryBarrierWithGroupSync();

#if defined(CASCADE0)
	const uint first = gi - inProbe.x - 8 * inProbe.y;
	const float4 firstPart = gFirstPart[first] + gFirstPart[first + 1] + gFirstPart[first + 8] + gFirstPart[first + 9];
	const FarPoint farPoint = LoadFarPoint(surfaceMS, nWS);
	part = 0;
	[branch] if (gather && interior > 0)
	{
		[branch] if (firstPart.w < kFaceFull)
			part = BlendSurface(surfaceAbs, nWS, lane * (kBlendCells / 4), kBlendCells / 4);
	}
	else if (gather && FarEnabled && farPoint.fade > 0)
	{
		part = FarCells(farPoint, nWS, firstPart.xyz, lane * (kFarCells / 4), kFarCells / 4);
	}
	gSecondPart[gi] = part;
	GroupMemoryBarrierWithGroupSync();
#endif

	if (!gather) {
		OutCascade[dtid.xy] = float4(0, 0, 0, 1);
		OutMoment[dtid.xy] = 0;
		OutEnv[dtid.xy] = 0.5;
#if !defined(CASCADE0)
		OutOpen[dtid.xy] = 0;
#endif
		return;
	}

	float siblingArea = 0;
	const uint2 siblings = gtid.xy >> SiblingBits << SiblingBits;
	const uint siblingCount = 1u << (SiblingBits.x + SiblingBits.y);
	[loop] for (uint i = 0; i < siblingCount; ++i)
		siblingArea += gArea[siblings.x + (i & ((1u << SiblingBits.x) - 1u)) + 8 * (siblings.y + (i >> SiblingBits.x))];
	const float relative = gArea[gi] * siblingCount / max(siblingArea, 1e-9);

	const float range = viewZ * slice.rayLength;
	const float2 toBorder = (dir > 0 ? (float2)WorkSize - probePos : probePos) / max(abs(dir), 1e-6);
	float tEnd = min(toBorder.x, toBorder.y);
	float reach2 = 1e30;
	[branch] if (interior > 0 && InteriorReach > 0)
	{
		const float traced = InteriorReach / interior;
		reach2 = traced * traced;
		const float spread = traced * rsqrt(max(range * range - reach2, 1e-6));
		const float fall = slice.step.x + spread * slice.step.y;
		if (range > traced && fall > 0)
			tEnd = min(tEnd, spread * slice.rayLength / fall);
	}

	const bool firstPerson = viewZ < kFirstPersonDepth;
	const float dither = frac(ign * 7.0 + j * 0.75487767);
	const float arc = Math::TAU / dirCount;
	uint mask = 0;
	float3 light = 0;
	float3 arriving = 0;
#if defined(CASCADE_TOP)
	float2 hidden = 0;
#endif
	float occlusion = 0;
	float tHi = IntervalStart;
	[loop] for (uint s = 0; s < StepCount; ++s)
	{
		const float tLo = tHi;
		tHi = tLo * StepGrowth + StepLength;
		const float t = max(lerp(tLo, tHi, jitter), 1.0);
		if (t >= tEnd)
			break;

		const float2 samplePos = probePos + dir * t;
		const uint level = (uint)clamp(log2(t * arc) - 1.0, 0.0, (float)kMaxMip);
		const uint2 texel = min((uint2)samplePos >> level, (WorkSize >> level) - 1);
		const uint2 surface = Surface.Load(int3(texel, level));
		const float inverseZ = asfloat(surface.x);
		// sky and the first-person body neither block nor light a world probe
		if (inverseZ <= 0 || (inverseZ > 1.0 / kFirstPersonDepth && !firstPerson))
			continue;

		const float2 slope2 = UnpackSlope(surface.y);
		const float inverse = inverseZ * clamp(1.0 + dot(slope2, samplePos - (texel + 0.5) * (1u << level)), 0.5, 2.0);
		const float slope = dot(slope2, dir) * inverseZ / inverse;
		const float2 limit = float2(1.0 / kPatchDepthRatio - 1.0, kPatchDepthRatio - 1.0) / (abs(slope) < 1e-6 ? 1e-6 : slope);
		const float2 reach = clamp(float2(max(tLo - t, -0.5 * t), tHi - t), min(limit.x, limit.y), max(limit.x, limit.y));

		// from the probe, x along side, y toward the eye
		const float3 at = t + float3(0, reach);
		const float3 depth = rcp(inverse * (1.0 + slope * float3(0, reach)));
		float3 x = at * slice.step.x * depth;
		float3 y = (at * slice.step.y - slice.rayLength) * depth + range;
		const float distance2 = x.x * x.x + y.x * y.x;
		if (distance2 > reach2)
			continue;

		const float2 height = slice.normal.x * x.xy + slice.normal.y * y.xy;
		const float top = kNearRise * max(height.x, 0.0);
		if (height.y > top) {
			const float keep = saturate((top - height.x) / (height.y - height.x));
			x.y = lerp(x.x, x.y, keep);
			y.y = lerp(y.x, y.y, keep);
		}

		const float2 back = 1.0 + Thickness * rsqrt(x.yz * x.yz + (y.yz - range) * (y.yz - range));
		const float4 cornerX = float4(x.yz, x.yz * back);
		const float4 cornerY = float4(y.yz, (y.yz - range) * back + range);
		const float4 cosine = cornerY * rsqrt(max(cornerX * cornerX + cornerY * cornerY, 1e-12));
		const float lo = SliceShare(slice, max(max(cosine.x, cosine.y), max(cosine.z, cosine.w)));
		const float hi = SliceShare(slice, min(min(cosine.x, cosine.y), min(cosine.z, cosine.w)));
		const uint bits = SliceMask(lo, hi, dither) & ~mask;
		if (bits == 0)
			continue;
		mask |= bits;

		const float share = MaskShare(bits);
		const float2 toSample = float2(x.x, y.x) * rsqrt(max(distance2, 1e-12));
#if defined(CASCADE_TOP)
		hidden += share * toSample;
#endif
		occlusion += share * saturate(1.0 - distance2 / (AORadius * AORadius));

		// only the side of the patch that faces the eye is lit as seen
		const float2 along = normalize(slice.step - slope * float2(t * slice.step.x, t * slice.step.y - slice.rayLength));
		const float faces = saturate(0.5 - 10.0 * (along.x * toSample.y - along.y * toSample.x));
		// half the step's width on screen; a wider footprint carries light across outlines
		const float mip = 0.5 * log2(max(0.5 * t * arc * (tHi - tLo), 1.0));
		const float4 filtered = Radiance.SampleLevel(samplerLinearClamp, samplePos * RcpTextureSize, mip);
		const float3 L = filtered.rgb / max(filtered.a, 1e-3);
		const float luminance = dot(L, kLuminance);
		light += L * (share * faces * kMaxSampleLuminance / max(luminance, kMaxSampleLuminance));
		arriving += float3(toSample, 1.0) * (min(luminance, kMaxSampleLuminance) * share * faces / max(dot(toSample, slice.normal), 0.1));
	}

	const float through = 1.0 - MaskShare(mask);
	const float2 mean = SliceMean(slice);
	Gathered result;
	result.radiance = float4(light, 1.0 - occlusion);
	result.moment = float4(SliceToView(slice, arriving.xy), arriving.z);
#if defined(CASCADE_TOP)
	result.open = float4(SliceToView(slice, mean - hidden), through);
	result.env = 0.5;
	[branch] if (AmbientAmount > 0)
		result.env = TopEnvironment(P, N, SliceToView(slice, mean), result.open);
#else
	result.radiance.a -= through;
	result.open = 0;
	result.env = 0;
	uint2 parentSize;
	Parent.GetDimensions(parentSize.x, parentSize.y);
	const float2 rcpParentSize = 1.0 / parentSize;
	const uint ratio = ParentTileBits.x + ParentTileBits.y - tileBits.x - tileBits.y;
	const float2 at = ratio == 2 ? 2.0 * local + 1.0 : (ratio == 1 ? float2(2 * local.y + 1, local.x + 0.5) : local + 0.5);

	const float2 f = parentGrid - base;
	const float4 tent = float4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y);
	const uint affinities = slot * 16;
	const float4 nearest = tent * float4(gParentAffinity[affinities + 5], gParentAffinity[affinities + 6], gParentAffinity[affinities + 9], gParentAffinity[affinities + 10]);
	float total = dot(nearest, 1.0);
	// the nearest parents sit on another surface, such as a post before a wall
	const bool ring = total < kParentRingThreshold;
	[branch] if (ring)
	{
		[loop] for (uint k = 0; k < 16; ++k)
			total += RingWeight(k, base, parentGrid, gParentAffinity[affinities + k]);
	}
	[branch] if (total > 0)
	{
		[unroll] for (uint n = 0; n < 4; ++n)
		{
			[branch] if (nearest[n] > 0)
				Accumulate(result, ReadParent((uint2)clamp(base + int2(n & 1, n >> 1), 0, (int2)ParentProbes - 1), at, rcpParentSize), nearest[n] / total, through);
		}
		[branch] if (ring)
		{
			[loop] for (uint k = 0; k < 16; ++k)
			{
				const float w = RingWeight(k, base, parentGrid, gParentAffinity[affinities + k]);
				[branch] if (w > 0)
					Accumulate(result, ReadParent((uint2)(base + int2(k & 3, k >> 2) - 1), at, rcpParentSize), w / total, through);
			}
		}
	}
	else
	{
		result.radiance.a += through;
		result.open = through * float4(SliceToView(slice, mean), 1.0);
		result.env = 0.5 * float4(through.xxx, 1.0);
	}
#endif

#if defined(CASCADE0)
	[branch] if (result.open.w > 1e-3 && (interior > 0 || FarEnabled))
	{
		const float3 direction = normalize(result.open.xyz + 1e-3 * SliceToView(slice, mean));
		const float4 secondPart = gSecondPart[first] + gSecondPart[first + 1] + gSecondPart[first + 8] + gSecondPart[first + 9];
		float3 L;
		[branch] if (interior > 0)
		{
			L = SurfaceLight(firstPart, secondPart) * (InteriorStrength * interior);
		}
		else
		{
			L = FarLight(farPoint, secondPart, normalize(FrameBuffer::ViewToWorld(direction, false)));
		}
		result.radiance.rgb += result.open.w * L;
		result.moment += float4(direction, 1.0) * (result.open.w * dot(L, kLuminance) / max(dot(direction, N), 0.1));
	}
#else
	OutOpen[dtid.xy] = result.open * relative;
#endif
	OutCascade[dtid.xy] = result.radiance * relative;
	OutMoment[dtid.xy] = result.moment * relative;
	[branch] if (AmbientAmount > 0)
		OutEnv[dtid.xy] = result.env * relative;
}
