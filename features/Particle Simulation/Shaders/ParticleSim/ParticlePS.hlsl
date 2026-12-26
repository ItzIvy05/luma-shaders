#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "ParticleSim/Common.hlsli"

SamplerState LinearSampler : register(s0);

#if defined(TERRAIN_BLENDING)
Texture2D<float> SceneDepth : register(t0);
#else
Texture2D<SCENE_DEPTH_FORMAT> SceneDepth : register(t0);
#endif
Texture2D<float4> ShadowMaskTexture : register(t1);

#define SampColorSampler LinearSampler

#if defined(SKYLIGHTING)
#	include "Skylighting/Skylighting.hlsli"
#endif

#if defined(IBL)
#	include "IBL/IBL.hlsli"
#endif

#if defined(EXP_HEIGHT_FOG)
#	include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#endif

#if defined(PHYSICAL_SKY)
#	include "PhysicalSky/Common.hlsli"
#endif

#if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
#	include "Common/ViewMedium.hlsli"
#endif

#include "Common/ShadowSampling.hlsli"

#if defined(LIGHT_LIMIT_FIX)
#	include "LightLimitFix/LightLimitFix.hlsli"
#endif

float3 GetSunlight(float3 positionWS)
{
	float3 directional = ShadowSampling::GetDirectionalLighting() * Color::BRDFScale;
#if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		directional *= PhysSky::SampleDirLightTr(LinearSampler);
		directional *= PhysSky::GetDirlightTransmittance(positionWS + FrameBuffer::CameraPosAdjust.xyz, LinearSampler, true);
	}
#endif
	return directional;
}

float3 GetSkyAmbient(float3 positionWS, float3 normal)
{
	float3 ambient = ShadowSampling::GetRawAmbientLighting();
	float visibility = 1.0;
#if defined(SKYLIGHTING)
	if (!SharedData::InInterior) {
		sh2 skylightingSH = Skylighting::SampleNoBias(positionWS);
		visibility = Skylighting::EvaluateDiffuse(skylightingSH, normal, Skylighting::GetFadeOutFactor(positionWS));
	}
#endif
	float3 occluded = ColorManagement::SceneColor::ScaleByLinear(ambient, visibility);
#if defined(IBL)
	if (SharedData::iblSettings.EnableIBL)
		occluded = ImageBasedLighting::GetDiffuseIBLOccluded(ambient, ShadowSampling::ImageBasedLightingNormal, visibility, positionWS);
#endif
	return occluded;
}

float GetSunShadow(float3 positionWS, float2 screenUV)
{
	float shadow = 1.0;
	if (ShadowSampling::HasDirectionalShadows()) {
#if defined(VOLUMETRIC_SHADOWS)
		float detailedShadow;
		shadow = VolumetricShadows::GetVSMShadow2D(positionWS, detailedShadow);
#else
		shadow = ShadowMaskTexture.SampleLevel(LinearSampler, screenUV, 0).x;
#endif
	}
	return shadow * ShadowSampling::GetWorldShadow(positionWS, FrameBuffer::CameraPosAdjust.xyz);
}

struct PS_INPUT
{
	float4 Position : SV_POSITION;
	float2 TexCoord : TEXCOORD0;
	nointerpolation float4 Color : COLOR0;
	float3 WorldPosition : POSITION1;
	float4 FogParam : COLOR1;
	nointerpolation uint Type : TEXCOORD1;
	nointerpolation float Seed : TEXCOORD2;
	nointerpolation float Softness : TEXCOORD3;
	float ViewDepth : TEXCOORD4;
	float2 SphereCoord : TEXCOORD5;
	nointerpolation float3 Normal : NORMAL0;
};

float3 GetPointLighting(float3 positionWS, float2 screenPosition)
{
	float3 lighting = 0.0;
#if defined(LIGHT_LIMIT_FIX)
	float3 viewPosition = FrameBuffer::WorldToView(positionWS);
	float2 screenUV = FrameBuffer::ViewToUV(viewPosition);
	uint clusterIndex = 0;
	if (LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, clusterIndex)) {
		uint lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;
		float noise = Random::InterleavedGradientNoise(screenPosition, SharedData::FrameCount);
		[loop] for (uint i = 0; i < lightCount; i++)
		{
			LightLimitFix::Light light = LightLimitFix::lights[LightLimitFix::lightList[lightOffset + i]];
			const bool localShadow = light.lightFlags & LightLimitFix::LightFlags::LocalShadow;
			if (LightLimitFix::IsLightIgnored(light) || ((light.lightFlags & LightLimitFix::LightFlags::ShadowCaster) && !localShadow))
				continue;
			float3 toLight = light.positionWS.xyz - positionWS;
			float lightDistance = length(toLight);
			float3 lightDirection = toLight / max(lightDistance, 1e-5);
			float attenuation = LightLimitFix::GetAttenuation(lightDistance, light);
			[branch] if (attenuation > 1e-5 && localShadow)
				attenuation *= LightLimitFix::GetLocalShadowWithLightFade(LinearSampler, light.localShadowIndex, positionWS, FrameBuffer::CameraPosAdjust.xyz, lightDirection, false, noise);
			lighting += Color::PointLight(light.color.xyz) * attenuation * light.fade * 0.5 * Color::EffectLightingScale;
		}
	}
#endif
	return lighting;
}

float4 Compose(PS_INPUT input, float3 color, float3 highlight, float alpha, float coverage)
{
	return float4(PreExposure::Encode(max(color * alpha + highlight * coverage * saturate(input.Color.a * 2.0), 0.0)), alpha);
}

float4 Finish(PS_INPUT input, float3 color, float3 highlight, float alpha, float coverage)
{
	float3 positionWS = input.WorldPosition;

#if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
	// Mirrors Effect.hlsl: sprites drawn after the post-water composite take the shared view medium in place of fog.
	[branch] if (SharedData::PostWaterComposite)
	{
		const float2 screenUV = input.Position.xy * FrameBuffer::DynamicResolutionParams2.xy * SharedData::BufferDim.zw;
		const ViewAtmosphere::Medium medium = ViewMedium::SampleViewMedium(positionWS, screenUV, LinearSampler);
		color = ColorManagement::SceneColor::ScaleAndAddLinear(color, medium.transmittance, medium.luminance);
		highlight = ColorManagement::SceneColor::ScaleByLinear(highlight, medium.transmittance);
		return Compose(input, color, highlight, alpha, coverage);
	}
#endif

	float fogFactor = 0.0;
	float3 fogColor = 0.0;
	if (ParticleSim::FrameFlags & ParticleSim::FrameFlagFog) {
		fogFactor = input.FogParam.w;
		fogColor = input.FogParam.xyz;
#if defined(IBL)
		if (SharedData::iblSettings.EnableIBL)
			fogColor = ImageBasedLighting::GetFogIBLColor(fogColor);
#endif
	}

	float heightFogFactor = 0.0;
	float3 heightFogColor = 0.0;
#if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		float4 heightFog = ExponentialHeightFog::GetExponentialHeightFog(positionWS, FrameBuffer::CameraPosAdjust.xyz, fogColor, float4(input.Position.xy * FrameBuffer::DynamicResolutionParams2.xy, input.Position.z, 1.0));
		heightFogColor = heightFog.xyz;
		heightFogFactor = heightFog.w;
		if (ExponentialHeightFog::ShouldDisableVanillaFog())
			fogFactor = 0.0;
	}
#endif

	color = lerp(color, fogColor, fogFactor);
	color = lerp(color, heightFogColor, heightFogFactor);
	highlight *= (1.0 - fogFactor) * (1.0 - heightFogFactor);
	alpha *= 1.0 - heightFogFactor;
	coverage *= 1.0 - heightFogFactor;

	return Compose(input, color, highlight, alpha, coverage);
}

float SeedPuff(float2 uv, float seedValue, float axisView, float spin, float aaWidth, out float body, out float fibre)
{
	static const uint FibreCount = 28;
	static const float FibreWidth = 0.0075;
	static const float TipSize = 0.018;
	static const float StalkWidth = 0.011;

	uint id = asuint(seedValue);
	uint stride = 1u;
	if (aaWidth > 0.7) {
		stride = 4u;
	} else if (aaWidth > 0.3) {
		stride = 2u;
	}
	bool tuft = ParticleSim::Hash(id, 11u) < 0.3;
	float inPlane = sqrt(saturate(1.0 - axisView * axisView));
	float2 hub = float2(0.0, tuft ? 0.0 : 0.2 * inPlane);
	float2 achene = hub - float2(0.0, (tuft ? 0.2 : 0.8) * inPlane);
	float reach = tuft ? 0.78 : 0.7;
	float width = max(FibreWidth, aaWidth * 0.5);
	float gain = FibreWidth / width;
	float tipRadius = max(TipSize, aaWidth * 0.7);
	float tipGain = (TipSize * TipSize) / (tipRadius * tipRadius);
	float2 offset = uv - hub;

	float through = 1.0;
	float glint = 0.0;
	float2 spanSum = 0.0;
	[loop] for (uint i = 0; i < FibreCount; i += stride)
	{
		float r0 = ParticleSim::Hash(id, 20u + i);
		float r1 = frac(r0 * 7.31 + 0.17);
		float r2 = frac(r0 * 13.7 + 0.61);
		float phi = spin + (float(i) + (r0 - 0.5) * 0.7) * (Math::TAU / float(FibreCount));
		float cosCone = tuft ? lerp(-0.85, 0.9, frac(float(i) * 0.618034 + r1 * 0.2)) : lerp(0.05, 0.45, r1);
		float sinCone = sqrt(1.0 - cosCone * cosCone);
		float sinPhi, cosPhi;
		sincos(phi, sinPhi, cosPhi);
		float fibreLength = reach * lerp(0.78, 1.0, r2);
		float2 bend = float2(0.0, tuft ? 0.0 : 0.22 * inPlane * fibreLength);
		float2 span = float2(sinCone * cosPhi, cosCone * inPlane - sinCone * sinPhi * axisView) * fibreLength + bend;
		spanSum += span * float(stride);

		float along = saturate(dot(offset, span) / max(dot(span, span), 1e-6));
		float2 curve = span * along + bend * (along * along - along);
		float2 tangent = span + bend * (2.0 * along - 1.0);
		along = saturate(along + dot(offset - curve, tangent) / max(dot(tangent, tangent), 1e-6));
		curve = span * along + bend * (along * along - along);
		float strand = saturate(0.5 + (width - length(offset - curve)) / aaWidth) * gain * lerp(0.8, 0.48, along);
		float keep = 1.0 - strand;
		if (stride > 1u) {
			keep *= keep;
		}
		if (stride > 2u) {
			keep *= keep;
		}
		through *= keep;

		float2 toTip = offset - span;
		glint += exp(-dot(toTip, toTip) / (tipRadius * tipRadius)) * float(stride);
	}
	float strands = 1.0 - through;
	float tips = saturate(glint * tipGain * 0.35);
	float2 middle = offset - spanSum * (0.5 / float(FibreCount));
	float fuzz = saturate(1.0 - dot(middle, middle) / (0.55 * 0.55));
	fuzz = 0.07 * fuzz * fuzz;

	float stalkWidth = max(StalkWidth, aaWidth * 0.5);
	float2 stalk = achene - hub;
	float stalkAlong = saturate(dot(offset, stalk) / max(dot(stalk, stalk), 1e-6));
	float stem = inPlane > 0.02 ? saturate(0.5 + (stalkWidth - length(offset - stalk * stalkAlong)) / aaWidth) * (StalkWidth / stalkWidth) : 0.0;

	float2 halfSize = float2(0.042, max(0.11 * inPlane, 0.045));
	float2 local = (uv - (achene - float2(0.0, halfSize.y * 0.8))) / halfSize;
	float inside = (1.0 - length(local)) * min(halfSize.x, halfSize.y);
	float area = halfSize.x * halfSize.y * Math::PI;
	float kernel = aaWidth * 0.5;
	float achenes = saturate(0.5 + inside / (2.0 * kernel)) * min(1.0, area / max(kernel * kernel * 4.0, area));

	float soft = 1.0 - (1.0 - strands) * (1.0 - tips) * (1.0 - fuzz);
	soft = saturate(soft * (1.0 + 0.8 * smoothstep(0.12, 0.45, aaWidth)));
	float dark = saturate(max(achenes, stem * 0.85));
	float coverage = 1.0 - (1.0 - soft) * (1.0 - dark);
	body = coverage > 1e-4 ? saturate(dark / coverage) : 0.0;
	fibre = saturate(strands + tips);
	return coverage;
}

float4 main(PS_INPUT input) : SV_Target
{
	float2 uvWidth = fwidth(input.TexCoord);
	float aaWidth = max(max(uvWidth.x, uvWidth.y), 1e-3);
	bool bird = (input.Type & ParticleSim::FlagBird) != 0;
	bool firefly = (input.Type & ParticleSim::FlagFirefly) != 0;
	bool seedPuff = (input.Type & ParticleSim::FlagSeedPuff) != 0;
	float2 uv = input.TexCoord;

	float coverage;
	float fireflyCore = 0.0;
	float fireflySpill = 0.0;
	float seedBody = 0.0;
	float seedFibre = 0.0;
	if (firefly) {
		float streak = input.SphereCoord.x;
		float2 head = float2(uv.x * (1.0 + streak), uv.y);
		float radiusSquared = dot(head, head);
		float sharp = 500.0 / (1.0 + 750.0 * aaWidth * aaWidth);
		float tailLength = streak + rsqrt(sharp);
		float tail = 0.0;
		if (head.x < 0.0) {
			tail = exp(-uv.y * uv.y * sharp - head.x * head.x / (tailLength * tailLength)) * 0.7 * smoothstep(0.05, 0.5, input.SphereCoord.y) * saturate((1.0 - abs(uv.x)) * 4.0);
		}
		fireflyCore = max(exp(-radiusSquared * sharp), tail) * pow(sharp / 500.0, 0.4);
		float window = saturate(1.0 - radiusSquared);
		window *= window;
		coverage = fireflyCore + (exp(-radiusSquared * 40.0) * 0.3 + exp(-radiusSquared * 5.0) * 0.035) * window;
		fireflySpill = exp(-radiusSquared * 1.6) * 0.1 * window;
	} else if (bird) {
		float span = abs(uv.y) / max(input.SphereCoord.x, 0.3);
		float halfChord = 0.3 * sqrt(saturate(1.0 - span * span)) * (1.0 - 0.35 * span);
		float wing = span < 1.0 ? halfChord - abs(uv.x - (0.12 - 0.3 * span * sqrt(span))) : -1.0;
		float body = (1.0 - length(float2((uv.x - 0.05) / 0.6, uv.y / 0.1))) * 0.1;
		float tail = (uv.x > -0.8 && uv.x < -0.3) ? 0.05 + 0.11 * saturate((-0.3 - uv.x) / 0.45) - abs(uv.y) : -1.0;
		coverage = saturate(max(max(wing, body), tail) / aaWidth + 0.5);
	} else if (seedPuff) {
		coverage = SeedPuff(uv, input.Seed, input.SphereCoord.x, input.SphereCoord.y, aaWidth, seedBody, seedFibre);
	} else {
		float radius = length(uv);
		float fibres = Random::perlinNoise(float3(normalize(uv + 1e-4) * 3.0, input.Seed * 41.0)) * 0.25;
		float core = 1.0 - smoothstep(0.0, 0.25, radius);
		float halo = saturate(1.0 - radius / (0.85 + fibres));
		coverage = max(core, halo * halo * 0.55);
	}

	float sceneDepth = SharedData::GetScreenDepth(SceneDepth.Load(int3(input.Position.xy, 0)));
	float softness = saturate((sceneDepth - input.ViewDepth) / max(input.Softness, 0.1));
	[branch] if (firefly)
	{
		float nearSurface = saturate(1.0 - (sceneDepth - input.ViewDepth) / 30.0);
		float glow = (coverage + fireflySpill * nearSurface * nearSurface) * softness * input.Color.a;
		if (glow <= 0.002)
			discard;
		float peak = max(input.Color.r, max(input.Color.g, input.Color.b));
		float3 tint = lerp(input.Color.rgb, peak * float3(1.0, 1.0, 0.82), saturate(fireflyCore) * 0.75);
		return Finish(input, 0.0, tint, 0.0, glow);
	}
	coverage = saturate(coverage * softness);
	float alpha = saturate(coverage * input.Color.a);
	if (alpha <= 0.002)
		discard;

	float3 positionWS = input.WorldPosition;
	float3 viewDirection = normalize(positionWS);
	float3 lightDirection = SharedData::DirLightDirection.xyz;

	float3 ambient = GetSkyAmbient(positionWS, float3(0.0, 0.0, 1.0));
	float3 directional = GetSunlight(positionWS);

#if defined(EFFECTS11)
	if (SharedData::enbSettings.EnableParticle) {
		directional *= SharedData::enbSettings.ParticleLightingInfluence;
		ambient *= SharedData::enbSettings.ParticleAmbientInfluence;
	}
#endif

	float2 screenUV = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(input.Position.xy * FrameBuffer::DynamicResolutionParams2.xy * SharedData::BufferDim.zw);
	float shadow = GetSunShadow(positionWS, screenUV);

#if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled)
		directional *= ExponentialHeightFog::GetSunlightFogAttenuation(positionWS, FrameBuffer::CameraPosAdjust.xyz);
#endif

	float3 normal = normalize(input.Normal);
	if (dot(normal, viewDirection) > 0.0)
		normal = -normal;

	float3 albedo = input.Color.rgb * 0.85;
	float3 color;
	float3 highlight;
	[branch] if (input.Type & ParticleSim::FlagMote)
	{
		float forward = pow(saturate(dot(viewDirection, lightDirection)), 4.0);
		color = albedo * ambient * 0.15;
		highlight = directional * shadow * albedo * (0.25 + 1.5 * forward);
		alpha *= lerp(0.1, 1.0, shadow);
	}
	else if (input.Type & (ParticleSim::FlagPollen | ParticleSim::FlagSeedPuff))
	{
		albedo *= lerp(1.0, float3(0.12, 0.058, 0.018), seedBody);
		float lightFacing = dot(normal, lightDirection);
		float transmission = saturate(-lightFacing) * (1.0 - seedBody);
		float3 transmitted = albedo * saturate(albedo * 2.2);
		color = albedo * (ambient + directional * shadow * 0.75 + GetPointLighting(positionWS, input.Position.xy)) + transmitted * directional * shadow * transmission;
		float sheen = pow(saturate(dot(reflect(viewDirection, normal), lightDirection)), 24.0) * 0.05;
		float backGlow = pow(saturate(dot(viewDirection, lightDirection)), 6.0) * seedFibre * (1.0 - seedBody);
		highlight = directional * shadow * (sheen + backGlow);
	}
	else
	{
		float diffuse = saturate(dot(normal, lightDirection)) * 0.85 + 0.15;
		color = albedo * (ambient + directional * shadow * diffuse + GetPointLighting(positionWS, input.Position.xy));
		float sheen = pow(saturate(dot(reflect(viewDirection, normal), lightDirection)), 24.0) * 0.05;
		highlight = directional * shadow * sheen;
	}

	return Finish(input, color, highlight, alpha, coverage);
}
