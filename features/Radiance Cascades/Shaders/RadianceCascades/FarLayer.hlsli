// Lookup of the exterior far layer (FarUpdateCS); include after Common.hlsli and Skylighting.hlsli, with FarRadiance and FarZenithDepth declared.

#ifndef RC_FAR_LAYER_HLSLI
#define RC_FAR_LAYER_HLSLI

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"

static const float kFarFadeMargin = 0.05;  // Mirrors Skylighting::FADE_MARGIN.
static const float kFarMinCellWeight = 1e-3;
static const float kFarCoverLift = 16.0;    // game units off the surface before the roof test, so a roof's own top stays open
static const float kFarCoverFade = 16.0;    // game units under a roof over which a point counts as covered
static const float kFarCoverRadius = 96.0;  // game units the roof test spreads over
static const uint kFarCoverTaps = 16;
static const uint kFarCells = 8;

// Where a surface reads the far layer: half a far cell off it.
struct FarPoint
{
	float3 positionMS;
	float3 uvw;
	float fade;
};

FarPoint LoadFarPoint(float3 surfaceMS, float3 nWS)
{
	FarPoint p;
	p.positionMS = surfaceMS + nWS * (kSkyVolumeSize / FarDims) * 0.5;
	p.uvw = (p.positionMS - SharedData::skylightingSettings.PosOffset.xyz) / kSkyVolumeSize + 0.5;
	const float3 edge = min(p.uvw, 1 - p.uvw);
	p.fade = saturate(min(edge.x, min(edge.y, edge.z)) / kFarFadeMargin);
	return p;
}

#if defined(SKYLIGHTING)
// 1 under a roof in Skylighting's zenith capture, 0 in the open, -1 outside the capture.
int FarCoverage(float3 positionMS, out float positionDepth)
{
	float gap;
	uint2 dims;
	const bool captured = Skylighting::SampleZenith(FarZenithDepth, positionMS, gap, dims);
	positionDepth = Skylighting::ZenithProject(positionMS).z;
	return captured ? (gap > 0 ? 1 : 0) : -1;
}

// Covered share at zenith-space position zenith, the four nearest texels blended so a roof's outline gives no hard step; roof gathers covered-weighted occluder depth.
float FarCoveredAt(float3 zenith, float fade, inout float2 roof)
{
	const float2 uv = float2(zenith.x, -zenith.y) * 0.5 + 0.5;
	if (!SharedData::skylightingSettings.ZenithValid || any(uv <= 0) || any(uv >= 1) || zenith.z <= 0 || zenith.z >= 1)
		return 0;
	uint2 dims;
	FarZenithDepth.GetDimensions(dims.x, dims.y);
	const float2 t = uv * dims - 0.5;
	const int2 i = (int2)floor(t);
	const float2 f = t - i;
	const int2 hi = (int2)dims - 1;
	const float4 occluder = float4(
		FarZenithDepth.Load(int3(clamp(i, 0, hi), 0)), FarZenithDepth.Load(int3(clamp(i + int2(1, 0), 0, hi), 0)),
		FarZenithDepth.Load(int3(clamp(i + int2(0, 1), 0, hi), 0)), FarZenithDepth.Load(int3(clamp(i + int2(1, 1), 0, hi), 0)));
	const float4 covered = saturate((zenith.z - occluder) / fade) * float4((1 - f.x) * (1 - f.y), f.x * (1 - f.y), (1 - f.x) * f.y, f.x * f.y);
	roof += float2(dot(covered, occluder), dot(covered, 1));
	return dot(covered, 1);
}
#endif

// Step 1, over kFarCoverTaps: x the share of the ground round the surface under a roof, yz that roof's weighted zenith depth.
float3 FarCover(float3 surfaceMS, float3 nWS, float jitter, uint first, uint count)
{
	float3 cover = 0;
#if defined(SKYLIGHTING)
	const float4x4 m = SharedData::skylightingSettings.ZenithViewProj;
	const float3 centre = Skylighting::ZenithProject(surfaceMS + nWS * kFarCoverLift);
	const float3 axisX = mul(m, float4(1, 0, 0, 0)).xyz;
	const float3 axisY = mul(m, float4(0, 1, 0, 0)).xyz;
	const float fade = max(abs(mul(m, float4(0, 0, 1, 0)).z) * kFarCoverFade, 1e-8);
	[loop] for (uint k = first; k < first + count; ++k)
	{
		float2 turn;
		sincos(k * 2.39996323 + jitter * Math::TAU, turn.y, turn.x);
		turn *= kFarCoverRadius * sqrt((k + 0.5) / kFarCoverTaps);
		cover.x += FarCoveredAt(centre + turn.x * axisX + turn.y * axisY, fade, cover.yz) / kFarCoverTaps;
	}
#endif
	return cover;
}

// Step 2, over kFarCells: a cell's weight (w) times its corner (xyz), less behind the surface or across a roof.
float4 FarCells(FarPoint p, float3 nWS, float3 cover, uint first, uint count)
{
	const float3 phase = (float3)FarPhase() / (float3)kSkyDims;
	const float3 grid = (p.uvw + phase) * (float3)FarDims - 0.5;
	const int3 base = (int3)floor(grid);
	const float3 f = grid - base;
#if defined(SKYLIGHTING)
	float receiverDepth;
	const bool captured = FarCoverage(p.positionMS, receiverDepth) >= 0;
	const float roofDepth = cover.z > 1e-6 ? cover.y / cover.z : 0.0;
	const float roofBand = max(abs(mul(SharedData::skylightingSettings.ZenithViewProj, float4(0, 0, 1, 0)).z) * kSkyVolumeSize.z / FarDims.z * 0.5, 1e-8);
#endif
	float4 sum = 0;
	[loop] for (uint k = first; k < first + count; ++k)
	{
		const int3 o = int3(k & 1, (k >> 1) & 1, k >> 2);
		const int3 c = clamp(base + o, 0, (int3)FarDims - 1);
		const float3 tri = lerp(1.0 - f, f, (float3)o);
		const float3 cellMS = (((float3)c + 0.5) / (float3)FarDims - phase - 0.5) * kSkyVolumeSize + SharedData::skylightingSettings.PosOffset.xyz;
		const float3 offset = cellMS - p.positionMS;
		const float facing = 0.5 * (1.0 + dot(offset, nWS) * rsqrt(max(dot(offset, offset), 1e-4)));
		float w = tri.x * tri.y * tri.z * (facing * facing + kFarMinCellWeight);
#if defined(SKYLIGHTING)
		[branch] if (captured)
		{
			float cellDepth;
			const int cellCoverage = FarCoverage(cellMS, cellDepth);
			const float aboveRoof = saturate((roofDepth - cellDepth) / roofBand + 0.5);
			const float skip = cellCoverage == 1 ? 1.0 - cover.x : (cellCoverage == 0 ? cover.x * aboveRoof : 0.0);
			w *= lerp(1.0, kFarMinCellWeight, skip);
		}
#endif
		sum += w * float4(o, 1.0);
	}
	return sum;
}

// One face of the far layer at uvw, clamped inside the face so filtering never reads its neighbour.
float3 SampleFarFace(float3 uvw, uint face)
{
	const float z = clamp(uvw.z * FarDims.z, 0.5, FarDims.z - 0.5) + face * FarDims.z;
	return FarRadiance.SampleLevel(samplerLinearClamp, float3(uvw.xy, z / (6.0 * FarDims.z)), 0);
}

// Step 3: the light arriving along dWS; side faces above ~15 degrees are bounded by the up face, as they hold the ground's bounce too.
float3 FarLight(FarPoint p, float4 cells, float3 dWS)
{
	float3 L = 0;
	[branch] if (p.fade > 0)
	{
		const float3 base = floor((p.uvw + (float3)FarPhase() / (float3)kSkyDims) * (float3)FarDims - 0.5);
		const float3 at = (base + cells.xyz / max(cells.w, 1e-8) + 0.5) / (float3)FarDims;
		const float3 vertical = SampleFarFace(at, dWS.z >= 0 ? 4 : 5);
		const float3 sideX = SampleFarFace(at, dWS.x >= 0 ? 0 : 1);
		const float3 sideY = SampleFarFace(at, dWS.y >= 0 ? 2 : 3);
		// Ambient cube: each axis contributes the face it points toward, weighted by the direction squared.
		const float3 w = dWS * dWS;
		const float aboveHorizon = saturate(dWS.z * 4.0);
		L = w.x * lerp(sideX, min(sideX, vertical), aboveHorizon);
		L += w.y * lerp(sideY, min(sideY, vertical), aboveHorizon);
		L += w.z * vertical;
		L *= p.fade;
	}
	[branch] if (FarSky > 0 && p.fade < 1)
		L += (1 - p.fade) * FarSky * ColorManagement::SceneToLinear(Color::Ambient(max(0, SharedData::GetAmbient(dWS))));
	return L;
}

#endif
