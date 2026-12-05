// joint bilateral upsample of the half res reblur output, edges from ssgi's full res depth and normals
#include "Common/GBuffer.hlsli"
#include "ScreenSpaceGI/common.hlsli"

Texture2D<float4> srcSH0 : register(t0);
#ifdef SSGI_SH
Texture2D<float4> srcSH1 : register(t1);
#endif
Texture2D<float> srcWorkingDepth : register(t2);
Texture2D<unorm float2> srcNormal : register(t3);

RWTexture2D<float4> outSH0 : register(u0);
#ifdef SSGI_SH
RWTexture2D<float4> outSH1 : register(u1);
#endif

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	if (any(dtid >= uint2(FrameDim)))
		return;

	const float depth = srcWorkingDepth[dtid];
	if (depth <= FP_Z) {
		outSH0[dtid] = 0;
#ifdef SSGI_SH
		outSH1[dtid] = 0;
#endif
		return;
	}

	const float3 normal = GBuffer::DecodeNormal(srcNormal[dtid]);
	const int2 halfMax = int2((uint2(FrameDim) + 1u) >> 1) - 1;
	const int2 base = int2(dtid >> 1);
	// half texel t was traced at the nearest pixel of block t (LowResPixel)
	const float2 frac = float2(dtid & 1u) * 0.5;

	float4 sh0 = 0;
#ifdef SSGI_SH
	float4 sh1 = 0;
#endif
	float weightSum = 0;
	float bestDiff = 1e30;
	int2 bestTap = base;

	[unroll] for (int y = 0; y < 2; y++)
	{
		[unroll] for (int x = 0; x < 2; x++)
		{
			const int2 tap = min(base + int2(x, y), halfMax);
			const uint2 src = LowResPixel(srcWorkingDepth, uint2(tap));
			const float depthDiff = abs(srcWorkingDepth[src] - depth) / depth;
			const float bilinear = (x == 0 ? 1.0 - frac.x : frac.x) * (y == 0 ? 1.0 - frac.y : frac.y);
			const float normalWeight = pow(saturate(dot(GBuffer::DecodeNormal(srcNormal[src]), normal)), 8.0);
			const float weight = bilinear * exp2(-50.0 * depthDiff) * normalWeight;

			sh0 += srcSH0[tap] * weight;
#ifdef SSGI_SH
			sh1 += srcSH1[tap] * weight;
#endif
			weightSum += weight;

			if (bilinear > 0.0 && depthDiff < bestDiff) {
				bestDiff = depthDiff;
				bestTap = tap;
			}
		}
	}

	// every tap is across an edge, take the closest surface instead of blurring over it
	if (weightSum < 1e-6) {
		outSH0[dtid] = srcSH0[bestTap];
#ifdef SSGI_SH
		outSH1[dtid] = srcSH1[bestTap];
#endif
		return;
	}

	outSH0[dtid] = sh0 / weightSum;
#ifdef SSGI_SH
	outSH1[dtid] = sh1 / weightSum;
#endif
}
