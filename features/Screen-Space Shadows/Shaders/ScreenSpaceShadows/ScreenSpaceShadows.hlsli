
namespace ScreenSpaceShadows
{
	Texture2D<unorm float2> ScreenSpaceShadowsTexture : register(t45);
	Texture2D<float2> LocalContactShadowTexture : register(t47);

	float LocalContactDepthWeight(float sampleZ, float centerZ)
	{
		return saturate(1.0 - abs(sampleZ - centerZ) / (0.05 * centerZ + 1.0));
	}

	float GetLocalContactShadow(float2 screenPosition, float viewZ)
	{
		uint width, height;
		LocalContactShadowTexture.GetDimensions(width, height);
		float visibility = 1.0;
		[branch] if (width > 0)
		{
			float2 p = screenPosition * 0.5 - 0.5;
			int2 base = int2(floor(p));
			float2 f = p - float2(base);
			float sum = 0.0;
			float weight = 0.0;
			[unroll] for (int i = 0; i < 4; i++)
			{
				int2 o = int2(i & 1, i >> 1);
				float2 t = LocalContactShadowTexture.Load(int3(clamp(base + o, 0, int2(width, height) - 1), 0));
				float w = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y) * LocalContactDepthWeight(t.y, viewZ) * (t.x >= 0.0);
				sum += t.x * w;
				weight += w;
			}
			visibility = weight > 1e-3 ? 1.0 - sum / weight : 1.0;
		}
		return visibility;
	}

	float GetLocalContactFaceShadow(float3 faceNormal, float3 lightDirection)
	{
		uint width, height;
		LocalContactShadowTexture.GetDimensions(width, height);
		return width > 0 ? saturate(1.0 + 3.0 * dot(faceNormal, lightDirection)) : 1.0;
	}

	float2 GetScreenSpaceShadows(float3 screenPosition, float2 uv, float noise)
	{
		return ScreenSpaceShadowsTexture.Load(int3(int2(screenPosition.xy), 0)).xy;
	}

	float GetScreenSpaceShadow(float3 screenPosition, float2 uv, float noise)
	{
		return GetScreenSpaceShadows(screenPosition, uv, noise).x;
	}

	// Depth only represents the visible face. Back-side rays would shadow the receiver itself.
	float GetThinSurfaceScreenSpaceShadow(float3 screenPosition, float2 uv, float noise, float faceNdotL)
	{
		float weight = saturate(4.0 * faceNdotL);
		float shadow = 1.0;
		[branch] if (weight > 0.0)
			shadow = lerp(1.0, GetScreenSpaceShadow(screenPosition, uv, noise), weight);
		return shadow;
	}
}
