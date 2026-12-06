#include "Common/ColorManagement.hlsli"
#include "Common/SharedData.hlsli"
#include "ScreenSpaceGI/output.hlsli"

Texture2D<unorm float3> AlbedoTexture : register(t0);
// 24/32-bit depth: TerrainBlending ON -> R32_FLOAT (no unorm),
// OFF -> R24_UNORM_X8_TYPELESS game depth (unorm).
#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t2);
#else
Texture2D<unorm float> DepthTexture : register(t2);
#endif

Texture2D<float4> SsgiTexture : register(t3);
Texture2D<float3> MasksTexture : register(t5);

RWTexture2D<float4> MainRW : register(u0);

float3 SampleSSGIIL(uint2 pixCoord)
{
	const float3 radiance = YCoCgToLinear(SsgiTexture[pixCoord].xyz);
	return max(0, radiance);
}

bool IsSkinMask(float2 mask)
{
	return mask.x > 0.0 && mask.y < 1.5;
}

float3 SampleSSGIILSkin(uint2 pixCoord)
{
	const int2 maxCoord = int2(SharedData::BufferDim.xy) - 1;
	const float centerDepth = SharedData::GetScreenDepth(DepthTexture[pixCoord]);
	float3 il = 0.0;
	float totalWeight = 0.0;
	[unroll] for (int y = -6; y <= 6; y += 3)
	{
		[unroll] for (int x = -6; x <= 6; x += 3)
		{
			const int2 tap = clamp(int2(pixCoord) + int2(x, y), 0, maxCoord);
			if (!IsSkinMask(MasksTexture[tap].xy))
				continue;
			const float difference = abs(SharedData::GetScreenDepth(DepthTexture[tap]) - centerDepth) / max(centerDepth * 0.01, 1.0);
			const float weight = exp2(-difference * difference);
			il += SampleSSGIIL(tap) * weight;
			totalWeight += weight;
		}
	}
	return il / max(totalWeight, EPSILON_DIVISION);
}

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	if (any(dispatchID.xy >= uint2(SharedData::BufferDim.xy)) || SharedData::ssgiSettings.EnableIL == 0)
		return;

	float depth = DepthTexture[dispatchID.xy];
	if (depth == 1.0)
		return;

	float3 linAlbedo = ColorManagement::SceneToLinear(AlbedoTexture[dispatchID.xy] / Color::PBRLightingScale);
	float3 ssgiIl = IsSkinMask(MasksTexture[dispatchID.xy].xy) ? SampleSSGIILSkin(dispatchID.xy) : SampleSSGIIL(dispatchID.xy);
	ssgiIl = max(lerp(Color::RGBToLuminance(ssgiIl), ssgiIl, SharedData::ssgiSettings.ILSaturation), 0.0);
	// Masks.z is an IL gain here: Lighting's character light fill, or grass transmission albedo relative to reflection albedo.
	if (SharedData::ssgiSettings.ReplaceAmbient != 0)
		ssgiIl *= 1.0 + clamp(MasksTexture[dispatchID.xy].z, 0.0, 8.0);

	float4 mainColor = MainRW[dispatchID.xy];
	float3 linDiffuseColor = ColorManagement::SceneToLinear(PreExposure::Decode(mainColor.xyz));
	linDiffuseColor += ssgiIl * linAlbedo;
	MainRW[dispatchID.xy] = float4(PreExposure::Encode(ColorManagement::LinearToScene(linDiffuseColor)), mainColor.a);
}
