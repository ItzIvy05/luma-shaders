#ifndef SOFT_GLOW_HLSLI
#define SOFT_GLOW_HLSLI

#include "Common/Color.hlsli"

namespace SoftGlow
{
	static const float kBrightStart = 0.35;
	static const float kBrightStops = 2.0;
	static const float kMaxLuminance = 8.0;

	bool3 IsFinitePositive(float3 value)
	{
		return value > 0.0 && value <= 3.402823466e+38;
	}

	float ExposedLuminance(float3 color, float exposure)
	{
		return max(Color::RGBToLuminance(color) * exposure, 1e-6);
	}

	float3 Source(float3 sceneColor, float exposure, float brightsOnly)
	{
		float3 color = IsFinitePositive(sceneColor) ? sceneColor : 0.0;
		float luminance = ExposedLuminance(color, exposure);
		float bright = smoothstep(0.0, 1.0, log2(luminance / kBrightStart) / kBrightStops);
		return color * (lerp(1.0, bright, brightsOnly) * min(1.0, kMaxLuminance / luminance));
	}

	float3 SampleTent(Texture2D<float4> tex, SamplerState samp, float2 uv, float2 radius)
	{
		float3 result = 0.0;
		[unroll] for (int x = -1; x <= 1; ++x)
			[unroll] for (int y = -1; y <= 1; ++y)
				result += (1u << (!x + !y)) * 0.0625 * tex.SampleLevel(samp, uv + float2(x, y) * radius, 0).rgb;
		return result;
	}

	float3 Apply(float3 sceneColor, float3 glow, float exposure, float amount, float brightsOnly, float lift, float3 tint)
	{
		float3 tinted = glow * tint;
		tinted *= Color::RGBToLuminance(glow) / max(Color::RGBToLuminance(tinted), 1e-12);

		float3 source = Source(sceneColor, exposure, brightsOnly);

		float3 tone = sqrt(max(sceneColor, 0.0) * exposure);
		float3 veil = lift * sqrt(tinted * exposure) * saturate(1.0 - tone);
		return sceneColor - source * amount + tinted * amount + veil * (2.0 * tone + veil) / max(exposure, 1e-12);
	}
}

#endif
