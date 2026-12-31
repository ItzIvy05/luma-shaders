#ifndef REAL_RAIN_NEAR_DROP_HLSLI
#define REAL_RAIN_NEAR_DROP_HLSLI

#include "RealRain/Raindrop.hlsli"

#if defined(VSHADER)
namespace Raindrop
{
	static const float MinimumRadiusPixels = 1.0;
	static const float CameraStreakShare = 0.33;

	struct Variant
	{
		float radius;
		float speedScale;
	};

	Variant GetVariant(float3 seed)
	{
		const float diameter = SampleVisibleDiameter(asuint(seed), MinimumDiameter, MaximumDiameter);
		Variant variant;
		variant.radius = 0.5e-3 * diameter / GAME_UNIT_TO_M;
		variant.speedScale = SpeedScale(diameter);
		return variant;
	}

	float3 GetVolumeOffset(Variant variant, float3 engineOffset, float3 volumeCenter)
	{
		const float fall = variant.speedScale * SharedData::realRainSettings.FallPhase;
		return float3(engineOffset.xy + SharedData::realRainSettings.GustPush.xy, fall - FrameBuffer::CameraPosAdjust.z - volumeCenter.z);
	}

	float4 PlaceDrop(Variant variant, float4 position, float2 corner, float4x4 worldViewProj, float3 engineMotion, out float coverage)
	{
		const float4 dropVelocity = SharedData::realRainSettings.DropVelocity;
		const float2 relativeDrift = dropVelocity.xy + SharedData::realRainSettings.GustPush.zw - CameraStreakShare * SharedData::realRainSettings.CameraVelocity.xy;
		const float3 velocity = float3(relativeDrift, dropVelocity.z * variant.speedScale);
		float3 motion = dropVelocity.w > 0.0 ? velocity * ShutterTime * SharedData::realRainSettings.MotionStretch : engineMotion * SharedData::realRainSettings.MotionStretch;
		float4 center = position - float4(motion * 0.5, 0);
		float4 leading = mul(worldViewProj, center + float4(motion * 0.5, 0));
		float4 trailing = mul(worldViewProj, center - float4(motion * 0.5, 0));
		float4 dropPosition = lerp(trailing, leading, corner.y * 0.5 + 0.5);

		float2 renderSize = SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy;
		const float dropRadius = variant.radius;
		float2 radiusClip = dropRadius * SharedData::realRainSettings.TextureRadiusScale * abs(float2(FrameBuffer::CameraProj[0][0], FrameBuffer::CameraProj[1][1]));
		float2 radiusPixels = radiusClip * renderSize * 0.5 / max(abs(dropPosition.w), EPSILON_DIVISION);
		float rasterScale = max(1.0, MinimumRadiusPixels / max(min(radiusPixels.x, radiusPixels.y), EPSILON_DIVISION));
		float2 motionPixels = (leading.xy / max(abs(leading.w), EPSILON_DIVISION) - trailing.xy / max(abs(trailing.w), EPSILON_DIVISION)) * renderSize * 0.5;

		float radius = sqrt(radiusPixels.x * radiusPixels.y);
		float eyeRadius = max(radius, 0.25 * EyeAcuity * abs(FrameBuffer::CameraProj[1][1]) * renderSize.y);
		float motionLength = length(motionPixels);
		float eyeArea = Math::PI * eyeRadius * eyeRadius + 2.0 * eyeRadius * motionLength;
		coverage = saturate(SharedData::realRainSettings.RainVisibility * Math::PI * radius * radius / max(eyeArea, EPSILON_DIVISION));

		dropPosition.xy += corner * radiusClip * rasterScale;
		return dropPosition;
	}
}
#endif

#if defined(PSHADER)
#	include "Common/BRDF.hlsli"
#	include "Common/LightDisk.hlsli"
#	include "RealRain/DropLight.hlsli"

namespace Raindrop
{
	static const float WaterF0 = 0.02;
	static const float Roughness = 0.3;
	static const float TransmissionExponent = 32.0;
	static const float IOR = 1.333;

	float3 BallLensDirection(float3 V, float3 N, out float transmittance)
	{
		const float3 lateral = N - dot(N, V) * V;
		const float b = saturate(length(lateral));
		const float deviation = 2.0 * (asin(b) - asin(b / IOR));
		const float fresnel = 0.02 + 0.98 * pow(1.0 - sqrt(1.0 - b * b), 5.0);
		transmittance = (1.0 - fresnel) * (1.0 - fresnel);
		const float3 axis = b > 1e-4 ? lateral / b : 0.0;
		return cos(deviation) * -V - sin(deviation) * axis;
	}

	struct NearDrop
	{
		float alpha;
		float3 normal;
		float3 view;
		float3 reflectDir;
		float3 refractDir;
		float transmittance;
		float fresnel;
	};

	NearDrop GetNearDrop(float4 texel, float3 raindropData, float3 positionWS, bool frontFace)
	{
		NearDrop drop;
		drop.alpha = saturate(texel.w * raindropData.z * (1.0 - SharedData::realRainSettings.MotionTransparency));
		texel.y = 1.0 - texel.y;

		float3 N = normalize(-positionWS);
		float3 acrossScreen = ddx(positionWS);
		float3 T = normalize(acrossScreen - dot(acrossScreen, N) * N);
		float3 B = cross(N, T);
		float3x3 TBN = float3x3(T, B, N);

		float3 normalTS = normalize(texel.xyz * 2.0 - 1.0);
		float3 normalWS = normalize(mul(normalTS, TBN));

		float2 dropUV = (raindropData.xy - SharedData::realRainSettings.TextureBounds.xy) / (SharedData::realRainSettings.TextureBounds.zw - SharedData::realRainSettings.TextureBounds.xy);
		float2 edgeCoverage = saturate(min(dropUV, 1.0 - dropUV) / max(fwidth(dropUV), EPSILON_DIVISION));
		drop.alpha *= edgeCoverage.x * edgeCoverage.y;
		drop.alpha = saturate(drop.alpha * clamp(Gust(positionWS), 0.0, DropBurst));
		if (drop.alpha <= 0.0)
			discard;

		if (frontFace)
			normalWS = -normalWS;

		drop.normal = normalWS;
		drop.view = N;
		float NdotV = saturate(dot(normalWS, drop.view));
		drop.fresnel = 0.02 + 0.98 * pow(1.0 - NdotV, 5.0);

		drop.reflectDir = reflect(-drop.view, normalWS);
		drop.refractDir = BallLensDirection(drop.view, normalWS, drop.transmittance);
		return drop;
	}

	float3 ShadeDrop(NearDrop drop, float3 lightColor, float3 L, float2 disk = float2(0.0, 1.0), float transmissionScale = 1.0)
	{
		const float3 specularLight = LightDisk::SpecularDirection(drop.normal, drop.view, L, disk);
		float3 H = normalize(drop.view + specularLight);
		float NdotL = saturate(dot(drop.normal, specularLight));
		float NdotV = saturate(dot(drop.normal, drop.view));
		float NdotH = saturate(dot(drop.normal, H));
		float VdotH = saturate(dot(drop.view, H));
		float3 specular = BRDF::D_GGX(Roughness, NdotH) * BRDF::Vis_SmithJointApprox(Roughness, NdotV, NdotL) * BRDF::F_Schlick(WaterF0, VdotH) * NdotL * LightDisk::GGXNormalization(Roughness, disk);

		float transmissionLobe = LightDisk::PhongCosine(drop.refractDir, L, TransmissionExponent, disk) * (TransmissionExponent + 2.0) / Math::TAU;
		float3 transmission = transmissionLobe * (1.0 - BRDF::F_Schlick(WaterF0, NdotV)) * transmissionScale;

		return lightColor * (specular + transmission);
	}

	float3 ListedLighting(NearDrop drop, float3 positionWS)
	{
		float3 lighting = 0.0;
		const uint lightCount = min(SharedData::realRainSettings.LightCount, MaxLights);
		[loop] for (uint lightIndex = 0; lightIndex < lightCount; ++lightIndex)
		{
			const DropLightSource light = GetLight(lightIndex);
			const float3 toLight = light.position - positionWS;
			const float distanceSq = dot(toLight, toLight);
			lighting += ShadeDrop(drop, light.color * DropAttenuation(light, distanceSq), toLight * rsqrt(max(distanceSq, 1e-6)));
		}
		return lighting;
	}
}
#endif

#endif
