// One pyramid level from the one below: the lit radiance under a [1 3 3 1] / 8 tent, the nearest surface and, from level 2 up, the probes.

#include "RadianceCascades/Common.hlsli"

Texture2D<float4> RadianceIn : register(t0);  // rgb multiplied by the coverage in a
Texture2D<uint2> SurfaceIn : register(t1);    // as Surface in CascadeCS
Texture2D<float4> DepthNormal : register(t2);
Texture2D<uint2> Surface0 : register(t3);

RWTexture2D<float4> RadianceOut : register(u0);
RWTexture2D<uint2> SurfaceOut : register(u1);
RWTexture2D<float4> ProbesOut : register(u2);  // as Probes in CascadeCS

static const float kSurfaceFalloff = 20.0;   // per share of inverse depth a texel lies behind its block's nearest surface
static const float kFirstPersonRank = 1e-6;  // the first-person body only fills blocks that show nothing of the world

// View z at a probe's centre and the mean normal of the surface round it.
float4 ProbeSurface(float2 centre, float spacing)
{
	const float2 pos = min(centre, WorkSize - 0.5);
	const uint2 pixel = (uint2)pos;
	const float4 dn = DepthNormal[pixel];
	float4 result = dn;
	[branch] if (dn.x <= 1e6)
	{
		result.x = dn.x / max(1.0 + dot(UnpackSlope(Surface0[pixel].y), pos - (pixel + 0.5)), 0.5);
		const float3 P = WorkToViewPosition(pos, result.x);
		float3 normal = 0;
		[loop] for (uint i = 0; i < 16; ++i)
		{
			const uint2 q = (uint2)clamp(pos + (float2(i & 3, i >> 2) - 1.5) * (spacing * 0.25), 0.5, WorkSize - 0.5);
			const float4 tap = DepthNormal[q];
			normal += tap.yzw * ((tap.x <= 1e6) * PlaneWeight(WorkToViewPosition(q + 0.5, tap.x), P, dn.yzw, 0.05) * saturate(dot(tap.yzw, dn.yzw) + 0.5));
		}
		result.yzw = dot(normal, normal) > 1e-8 ? normalize(normal) : dn.yzw;
	}
	return result;
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	uint2 size, sourceSize;
	RadianceOut.GetDimensions(size.x, size.y);
	RadianceIn.GetDimensions(sourceSize.x, sourceSize.y);
	const uint texel = 1u << (uint)round(-log2(sourceSize.x * RcpTextureSize.x));  // work pixels across a source texel
	const uint spacing = 2 * texel;
	[branch] if (spacing > kProbeSpacing0 && all(dtid.xy * spacing < WorkSize))
		ProbesOut[dtid.xy] = ProbeSurface((dtid.xy + 0.5) * spacing, spacing);
	if (any(dtid.xy >= size))
		return;

	const float2 uv = (dtid.xy + 0.5) / size;
	const float2 offset = 0.75 / sourceSize;
	float4 radiance = 0;
	float3 surface[4];  // 1 / view z at the block's centre, and its change per work pixel
	float rank[4];
	float nearest = 0;
	[unroll] for (uint k = 0; k < 4; ++k)
	{
		const uint2 corner = uint2(k & 1, k >> 1);
		radiance += 0.25 * RadianceIn.SampleLevel(samplerLinearClamp, uv + (corner * 2.0 - 1.0) * offset, 0);
		const uint2 source = SurfaceIn[min(dtid.xy * 2 + corner, sourceSize - 1)];
		const float inverseZ = asfloat(source.x);
		const float2 slope = UnpackSlope(source.y);
		surface[k] = inverseZ * float3(max(1.0 + dot(slope, (0.5 - (float2)corner) * texel), 0.5), slope);
		rank[k] = surface[k].x * (inverseZ > 1.0 / kFirstPersonDepth ? kFirstPersonRank : 1.0);
		nearest = max(nearest, rank[k]);
	}
	RadianceOut[dtid.xy] = radiance;

	float3 sum = 0;
	float weight = 0;
	[unroll] for (uint i = 0; i < 4; ++i)
	{
		const float w = saturate(1.0 - (nearest - rank[i]) / max(nearest, 1e-16) * kSurfaceFalloff);
		sum += w * surface[i];
		weight += w;
	}
	SurfaceOut[dtid.xy] = nearest > 0 ? uint2(asuint(sum.x / weight), PackSlope(sum.yz / sum.x)) : 0;
}
