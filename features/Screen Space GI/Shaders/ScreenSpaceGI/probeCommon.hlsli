#ifndef SSGI_PROBE_COMMON
#define SSGI_PROBE_COMMON

#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"

static const uint PROBE_TILE = 8;
static const uint PROBE_SUBTILE = 4;
static const uint PROBE_INVALID = 0xFFFFFFFFu;
// trace groups are dispatched in rows of this many, kDispatchWidth on the cpu side
static const uint PROBE_DISPATCH_WIDTH = 64;
static const float PROBE_PLANE_TOLERANCE = 0.04;
static const float PROBE_HALF_MAX = 65504.0;
static const float MaxExposedLuminance = 16.0;

// one probe per 8x8 tile, packed pixel is x | y << 16, viewZ 0 marks an empty probe
struct ProbeInfo
{
	float3 worldPos;
	uint pixel;
	float3 worldNormal;
	float viewZ;
};

// rgb radiance sh of far hits and of the cubemap fallback as halves, frames and far visibility in meta
struct ProbeData
{
	uint4 c0;
	uint4 c1;
	uint4 c2;
	uint4 meta;
};

struct ProbeSH
{
	sh2 traced[3];
	sh2 fallback[3];
	float visibility;
};

float3 ClampExposedRadiance(float3 radiance)
{
	radiance = min(max(radiance, 0.0), 65504.0);
	const float maxLuminance = MaxExposedLuminance * PreExposure::InverseScale;
	const float luminance = Color::RGBToLuminance(radiance);
	return luminance > maxLuminance ? radiance * (maxLuminance / luminance) : radiance;
}

bool IsSkinMask(float2 mask)
{
	return mask.x > 0.0 && mask.y < 1.5;
}

bool IsGrassMask(float2 mask)
{
	return mask.x == 0.0 && mask.y > 1.5;
}

uint2 PackHalf4(float4 v)
{
	v = clamp(v, -PROBE_HALF_MAX, PROBE_HALF_MAX);
	return uint2(f32tof16(v.x) | (f32tof16(v.y) << 16), f32tof16(v.z) | (f32tof16(v.w) << 16));
}

float4 UnpackHalf4(uint2 p)
{
	return float4(f16tof32(p.x), f16tof32(p.x >> 16), f16tof32(p.y), f16tof32(p.y >> 16));
}

ProbeData PackProbe(ProbeSH sh, uint historyFrames)
{
	ProbeData data;
	data.c0 = uint4(PackHalf4(sh.traced[0]), PackHalf4(sh.traced[1]));
	data.c1 = uint4(PackHalf4(sh.traced[2]), PackHalf4(sh.fallback[0]));
	data.c2 = uint4(PackHalf4(sh.fallback[1]), PackHalf4(sh.fallback[2]));
	data.meta = uint4(historyFrames, asuint(sh.visibility), 0, 0);
	return data;
}

ProbeSH UnpackProbe(ProbeData data)
{
	ProbeSH sh;
	sh.traced[0] = UnpackHalf4(data.c0.xy);
	sh.traced[1] = UnpackHalf4(data.c0.zw);
	sh.traced[2] = UnpackHalf4(data.c1.xy);
	sh.fallback[0] = UnpackHalf4(data.c1.zw);
	sh.fallback[1] = UnpackHalf4(data.c2.xy);
	sh.fallback[2] = UnpackHalf4(data.c2.zw);
	sh.visibility = asfloat(data.meta.y);
	return sh;
}

void ProbeSHAdd(inout ProbeSH a, ProbeSH b, float weight)
{
	[unroll] for (uint i = 0; i < 3; i++)
	{
		a.traced[i] += b.traced[i] * weight;
		a.fallback[i] += b.fallback[i] * weight;
	}
	a.visibility += b.visibility * weight;
}

void ProbeSHScale(inout ProbeSH a, float scale)
{
	[unroll] for (uint i = 0; i < 3; i++)
	{
		a.traced[i] *= scale;
		a.fallback[i] *= scale;
	}
	a.visibility *= scale;
}

uint2 ProbePixel(ProbeInfo info)
{
	return uint2(info.pixel & 0xFFFFu, info.pixel >> 16);
}

// r2 sequence, the whole grid shifts each frame
uint2 ProbeJitter(uint frameIndex)
{
	return uint2(frac(0.5 + float(frameIndex & 255u) * float2(0.7548776662, 0.5698402910)) * PROBE_TILE);
}

// nominal probe of a cell sits at cell * 8 + jitter
void ProbeBilinear(float2 pixel, uint2 jitter, out int2 o_baseCell, out float2 o_fraction)
{
	const float2 cellPos = (pixel - (float2(jitter) + 0.5)) / PROBE_TILE;
	o_baseCell = int2(floor(cellPos));
	o_fraction = cellPos - o_baseCell;
}

float ProbeBilinearWeight(uint corner, float2 fraction)
{
	const float wx = (corner & 1u) ? fraction.x : 1.0 - fraction.x;
	const float wy = (corner >> 1) ? fraction.y : 1.0 - fraction.y;
	return wx * wy;
}

uint ProbeCellIndex(int2 cell, uint2 gridDim)
{
	const int2 clamped = clamp(cell, 0, int2(gridDim) - 1);
	return uint(clamped.y) * gridDim.x + uint(clamped.x);
}

// rcpTolerance is 1 / (tolerance * viewZ)
float ProbePlaneWeight(float3 position, float3 normal, float3 otherPosition, float rcpTolerance)
{
	return saturate(1.0 - abs(dot(otherPosition - position, normal)) * rcpTolerance);
}

float ProbeDepthWeight(float viewZ, float otherViewZ, float rcpTolerance)
{
	return saturate(1.0 - abs(otherViewZ - viewZ) * rcpTolerance);
}

// cos^8
float ProbeNormalWeight(float3 normal, float3 otherNormal)
{
	const float cosine = saturate(dot(normal, otherNormal));
	const float cosine2 = cosine * cosine;
	const float cosine4 = cosine2 * cosine2;
	return cosine4 * cosine4;
}

// how well a probe stands in for a receiver, grass normals are noise so depth only
float ProbeReceiverWeight(ProbeInfo probe, float3 worldPos, float3 worldNormal, float viewZ, bool depthOnly)
{
	float weight = 0.0;
	[branch] if (probe.viewZ > 0.0)
	{
		const float rcpTolerance = rcp(PROBE_PLANE_TOLERANCE * viewZ);
		[branch] if (depthOnly)
		{
			weight = ProbeDepthWeight(viewZ, probe.viewZ, rcpTolerance);
		}
		else
		{
			weight = ProbePlaneWeight(worldPos, worldNormal, probe.worldPos, rcpTolerance) * ProbeNormalWeight(worldNormal, probe.worldNormal);
		}
	}
	return weight;
}

// clamped cosine convolution of l1 radiance, over pi like the bitmask integral
float3 ProbeIrradiance(sh2 shR, sh2 shG, sh2 shB, float3 normal)
{
	const sh2 lobe = SphericalHarmonics::EvaluateCosineLobe(normal) * Math::INV_PI;
	return max(0.0, float3(dot(shR, lobe), dot(shG, lobe), dot(shB, lobe)));
}

#endif
