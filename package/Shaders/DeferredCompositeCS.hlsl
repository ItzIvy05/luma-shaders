
#include "Common/BRDF.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Shading.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
Texture2D<float3> SpecularTexture : register(t0);
Texture2D<unorm float3> AlbedoTexture : register(t1);
Texture2D<unorm float3> NormalRoughnessTexture : register(t2);
Texture2D<float3> MasksTexture : register(t3);
Texture2D<unorm float> Masks2Texture : register(t9);

RWTexture2D<float4> MainRW : register(u0);
RWTexture2D<float4> NormalTAAMaskSpecularMaskRW : register(u1);
RWTexture2D<float2> MotionVectorsRW : register(u2);

// 24/32-bit depth: TerrainBlending ON -> R32_FLOAT (no unorm),
// OFF -> R24_UNORM_X8_TYPELESS game depth (unorm).
#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t4);
#else
Texture2D<unorm float> DepthTexture : register(t4);
#endif

#if defined(DYNAMIC_CUBEMAPS)
Texture2D<float3> ReflectanceTexture : register(t5);
TextureCube<float3> EnvTexture : register(t6);
TextureCube<float3> EnvReflectionsTexture : register(t7);

SamplerState LinearSampler : register(s0);
#endif

#if defined(SKYLIGHTING)
#	define SKYLIGHTING_PROBE_REGISTER t8
#	define SKYLIGHTING_COVERAGE_REGISTER t21
#	define SKYLIGHTING_ZENITH_REGISTER t22
#	include "Skylighting/Skylighting.hlsli"
#endif

#if defined(RADIANCE_CASCADES)
float GetSpecularOcclusionFromAmbientOcclusion(float NdotV, float ao, float roughness)
{
	return saturate(pow(abs(NdotV + ao), exp2(-16.0 * roughness - 1.0)) - 1.0 + ao);
}

// Radiance Cascades GI at full resolution: rgb irradiance / pi (linear), AO in w. Bound only while
// it lights the scene; an unbound slot reports zero size, which turns the whole path off.
Texture2D<float4> RcTexture : register(t10);

bool RcActive()
{
	uint w, h;
	RcTexture.GetDimensions(w, h);
	return w > 0;
}

// Visibility of the game's ambient traced by Radiance Cascades; bound only while it stands in for the AO there.
Texture2D<unorm float3> RcAmbientTexture : register(t11);

bool RcAmbientActive()
{
	uint w, h;
	RcAmbientTexture.GetDimensions(w, h);
	return w > 0;
}

bool IsSkinMask(float2 mask)
{
	return mask.x > 0.0 && mask.y < 1.5;
}

float4 SampleRcSkin(uint2 pixCoord, out float3 ambient)
{
	const int2 maxCoord = int2(SharedData::BufferDim.xy) - 1;
	const float centerDepth = SharedData::GetScreenDepth(DepthTexture[pixCoord]);
	float3 light = 0.0;
	float occlusion = 0.0;
	ambient = 0.0;
	float lightWeight = 0.0;
	float totalWeight = 0.0;
	[unroll] for (int y = -6; y <= 6; y += 3)
	{
		[unroll] for (int x = -6; x <= 6; x += 3)
		{
			const int2 tap = clamp(int2(pixCoord) + int2(x, y), 0, maxCoord);
			const float difference = abs(SharedData::GetScreenDepth(DepthTexture[tap]) - centerDepth) / max(centerDepth * 0.01, 1.0);
			const float weight = exp2(-difference * difference) * (IsSkinMask(MasksTexture[tap].xy) ? 1.0 : 0.05);
			const float4 rc = RcTexture[tap];
			light += rc.rgb * weight;
			lightWeight += weight;
			if (abs(x) <= 3 && abs(y) <= 3) {
				occlusion += rc.a * weight;
				ambient += RcAmbientTexture[tap] * weight;
				totalWeight += weight;
			}
		}
	}
	ambient /= max(totalWeight, EPSILON_DIVISION);
	return float4(light / max(lightWeight, EPSILON_DIVISION), occlusion / max(totalWeight, EPSILON_DIVISION));
}
#endif

#if defined(IBL)
#	if !defined(DYNAMIC_CUBEMAPS)
#		undef IBL
#	else
#		define IBL_DEFERRED
#		include "IBL/IBL.hlsli"
#	endif
#endif

#if defined(PHYSICAL_SKY)
#	define PS_DEFERRED_RSRCS
#	define PS_DEFERRED_SAMPLERS
// t16 TexApLut, t17 TexApShadow, t18 TexVolTr, t19 TexVolLum, t20 TexShadowVolume, s1 SampSv
#	include "PhysicalSky/Common.hlsli"
#endif

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	// Early exit if dispatch thread is outside screen bounds
	if (any(dispatchID.xy >= uint2(SharedData::BufferDim.xy)))
		return;

	float2 uv = float2(dispatchID.xy + 0.5) * SharedData::BufferDim.zw;
	uv *= FrameBuffer::DynamicResolutionParams2.xy;  // adjust for dynamic res

	float3 normalGlossiness = NormalRoughnessTexture[dispatchID.xy];
	float3 normalVS = GBuffer::DecodeNormal(normalGlossiness.xy);

	float3 diffuseColor = PreExposure::Decode(MainRW[dispatchID.xy].xyz);
	float3 specularColor = PreExposure::Decode(SpecularTexture[dispatchID.xy]);
	float3 albedo = AlbedoTexture[dispatchID.xy];
#if defined(RADIANCE_CASCADES) || defined(DEBUG)
	const bool subsurfaceSkin = MasksTexture[dispatchID.xy].x > 0.0;
	const float masks2AO = 1.0 - Masks2Texture[dispatchID.xy].x;
	if (subsurfaceSkin)
		albedo *= masks2AO;
#endif

	float depth = DepthTexture[dispatchID.xy];
	float4 positionWS = float4(2 * float2(uv.x, -uv.y + 1) - 1, depth, 1);
	positionWS = mul(FrameBuffer::CameraViewProjInverse, positionWS);
	positionWS.xyz = positionWS.xyz / positionWS.w;

	if (depth == 1.0)
		MotionVectorsRW[dispatchID.xy] = MotionBlur::GetSSMotionVector(positionWS, positionWS);  // Apply sky motion vectors

	float glossiness = normalGlossiness.z;

#if defined(DEBUG_VIEW)
	float3 debugV = -normalize(positionWS.xyz);
	float3 debugCubemapIrradiance = 0;
#endif

	float3 linDiffuseColor = ColorManagement::SceneToLinear(diffuseColor);
	float3 normalWS = normalize(mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0)).xyz);

#if defined(DYNAMIC_CUBEMAPS)
	float3 reflectance = ReflectanceTexture[dispatchID.xy];
	const bool hasReflectance = any(reflectance > 0.0);
#endif

#if defined(RADIANCE_CASCADES)
	const bool rcActive = depth != 1.0 && RcActive();
#endif

#if defined(SKYLIGHTING)
	float3 positionMS = positionWS.xyz;
	bool needsSkylighting = false;
#	if defined(DYNAMIC_CUBEMAPS)
	needsSkylighting = hasReflectance;
#	endif
	sh2 skylightingSH = 0;
	// Normal-biased, like forward Lighting.hlsl: a reflection-vector bias slides along grazing surfaces and shows the probe grid.
	[branch] if (needsSkylighting)
		skylightingSH = Skylighting::Sample(positionMS, normalWS);
#endif

	float ao = 1.0;

#if defined(RADIANCE_CASCADES)
	float4 rc = float4(0.0, 0.0, 0.0, 1.0);
	if (rcActive) {
		float3 tracedAmbient = RcAmbientTexture[dispatchID.xy];
		[branch] if (IsSkinMask(MasksTexture[dispatchID.xy].xy))
			rc = SampleRcSkin(dispatchID.xy, tracedAmbient);
		else
			rc = RcTexture[dispatchID.xy];
		float3 linAlbedo = ColorManagement::SceneToLinear(albedo / Color::PBRLightingScale);
		// Masks2 is cleared to 0 for pixels with no vertex AO contribution, so vertexAO defaults to 1.
		float vertexAO = subsurfaceSkin ? 1.0 : masks2AO;
		ao = saturate(rc.a / max(vertexAO, EPSILON_DIVISION));
		float3 multiBounceAo = MultiBounceAO(linAlbedo, ao);
		// Replace Ambient: the cascades supply the bounced light themselves, so the ambient gets the plain
		// traced visibility and only the kept share of the game's term.
		const bool replaceAmbient = SharedData::radianceCascadesSettings.ReplaceAmbient != 0;
		float3 ambientVisibility = replaceAmbient ? ao : multiBounceAo;
		[branch] if (RcAmbientActive())
		{
			float tracedLuminance = max(Color::RGBToLuminance(tracedAmbient), EPSILON_DIVISION);
			float tracedVisibility = saturate(tracedLuminance / max(vertexAO, EPSILON_DIVISION));
			ambientVisibility = min(1.0, (replaceAmbient ? tracedVisibility : MultiBounceAO(linAlbedo, tracedVisibility)) * (tracedAmbient / tracedLuminance));
		}
		if (replaceAmbient)
			ambientVisibility *= SharedData::GetAmbientKept(positionWS.xyz);

		// The ambient's share of the diffuse target is its luminance (Masks.z) over the target's, split off with the target's own colour so no chroma is left behind as direct light.
		const float diffuseLuma = Color::RGBToYCoCg(diffuseColor).x;
		const float ambientShare = diffuseLuma > 0.0 ? saturate(MasksTexture[dispatchID.xy].z / diffuseLuma) : 0.0;
		float3 directionalAmbientColor = diffuseColor * ambientShare;
		diffuseColor -= directionalAmbientColor;
		directionalAmbientColor = ColorManagement::SceneColor::ScaleByLinear(directionalAmbientColor, ambientVisibility);
		diffuseColor += directionalAmbientColor;
		linDiffuseColor = ColorManagement::SceneToLinear(diffuseColor);

		// Radiance Cascades' indirect light, after the AO above: its trace already accounts for occlusion.
		linDiffuseColor += rc.rgb * linAlbedo;
	}
#endif

	float3 color = linDiffuseColor + specularColor;

#if defined(DYNAMIC_CUBEMAPS)

	if (hasReflectance) {
		float3 V = -normalize(positionWS.xyz);
		float3 R = reflect(-V, normalWS);

		float roughness = 1.0 - glossiness;
		float level = roughness * 8.0;

		sh2 specularLobe = SphericalHarmonics::FauxSpecularLobe(normalWS, V, roughness);

		float3 finalIrradiance = 0;

#	if defined(IBL)
		// eyes (mask profile 4) skip ibl
		const bool iblLit = SharedData::iblSettings.EnableIBL && MasksTexture[dispatchID.xy].y < 3.5;
#	endif

		float directionalAmbientColorSpecular = Color::RGBToLuminance(Color::Ambient(max(0, SharedData::GetAmbient(R)))) * Color::ReflectionNormalisationScale;

#	if defined(SKYLIGHTING)
		sh2 skylightingSpecularSH = Skylighting::SampleSpecular(skylightingSH, positionMS);
		float skylightingFadeOut = Skylighting::GetHorizontalFadeOutFactor(positionMS);
		float skylightingSpecular = Skylighting::EvaluateSpecular(skylightingSpecularSH, specularLobe, skylightingFadeOut);
		float skylightingVisibility = Skylighting::EvaluateVisibility(skylightingSpecularSH, skylightingFadeOut);
#	endif

#	if defined(IBL)
		if (iblLit) {
			float3 envSample = EnvTexture.SampleLevel(LinearSampler, R, level);
			float3 fullSample = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);
			float3 envSpecular, skySpecular;

			if (SharedData::iblSettings.DALCMode >= 2) {
				// Mode 2/3: DALC-normalized env scaled by DALCAmount + sky overlay
				float envLum = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, R, 15));
				float3 envRadiance = (envSample / max(envLum, 0.001)) * directionalAmbientColorSpecular;
				if (SharedData::InInterior)
					envRadiance = max(envRadiance, envSample);
				envSpecular = ColorManagement::SceneToLinear(envRadiance) * SharedData::iblSettings.DALCAmount;
				skySpecular = ColorManagement::SceneToLinear(max(0, fullSample - envSample)) * SharedData::iblSettings.SkyIBLScale;
#		if defined(SKYLIGHTING)
				envSpecular *= (SharedData::iblSettings.DALCMode == 3) ? skylightingVisibility : 1.0;
				skySpecular *= skylightingSpecular;
#		endif
			} else {
				// Mode 0/1: IBL ratio-based
				float3 ratio = ImageBasedLighting::GetCachedIBLRatio();
				envSpecular = ColorManagement::SceneToLinear(envSample * ratio) * SharedData::iblSettings.EnvIBLScale;
				skySpecular = ColorManagement::SceneToLinear(max(0, fullSample - envSample)) * SharedData::iblSettings.SkyIBLScale;
#		if defined(SKYLIGHTING)
				skySpecular *= skylightingSpecular;
#		endif
			}
			if (SharedData::InInterior) {
				skySpecular = 0;
			}

			float3 reflectionsSpecular = ColorManagement::SceneToLinear(fullSample) * SharedData::iblSettings.SkyIBLScale;
#		if defined(SKYLIGHTING)
			reflectionsSpecular *= skylightingSpecular;
#		endif
			finalIrradiance = ImageBasedLighting::ApplyAmbientReflectionFallback(envSpecular, skySpecular, reflectionsSpecular, positionWS.xyz);
		} else
#	endif
		{
			// Fallback without IBL: normalize-by-luminance with DALC
#	if defined(INTERIOR)
			float3 envSample = EnvTexture.SampleLevel(LinearSampler, R, level);
			float specularIrradianceLuminance = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, R, 15));
			float3 specularIrradiance = max((envSample / max(specularIrradianceLuminance, 0.001)) * directionalAmbientColorSpecular, envSample);
			finalIrradiance = ColorManagement::SceneToLinear(specularIrradiance);
#	elif defined(SKYLIGHTING)
			float3 specularIrradianceReflections = 0.0;
			if (skylightingSpecular > 0.0) {
				specularIrradianceReflections = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);
				float lum = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, R, 15));
				specularIrradianceReflections = (specularIrradianceReflections / max(lum, 0.001)) * directionalAmbientColorSpecular;
				specularIrradianceReflections = ColorManagement::SceneToLinear(specularIrradianceReflections);
			}
			float3 specularIrradiance = 0.0;
			if (skylightingSpecular < 1.0) {
				specularIrradiance = EnvTexture.SampleLevel(LinearSampler, R, level);
				float lum = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, R, 15));
				float dalcScaled = ColorManagement::SceneColor::ScaleByLinear(directionalAmbientColorSpecular, skylightingSpecular);
				specularIrradiance = (specularIrradiance / max(lum, 0.001)) * dalcScaled;
				specularIrradiance = ColorManagement::SceneToLinear(specularIrradiance);
			}
			finalIrradiance = lerp(specularIrradiance, specularIrradianceReflections, skylightingSpecular);
#	else
			float3 envSample = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);
			float specularIrradianceLuminance = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, R, 15));
			float3 specularIrradiance = (envSample / max(specularIrradianceLuminance, 0.001)) * directionalAmbientColorSpecular;
			if (SharedData::InInterior)
				specularIrradiance = max(specularIrradiance, envSample);
			finalIrradiance = ColorManagement::SceneToLinear(specularIrradiance);
#	endif
		}

#	if defined(RADIANCE_CASCADES)
		if (rcActive)
			finalIrradiance *= GetSpecularOcclusionFromAmbientOcclusion(saturate(dot(normalWS, V)), ao, roughness);
#		if defined(INTERIOR)
		// metals have no diffuse albedo: the gathered light reaches them through their reflectance, in place of the same share of the ambient
		finalIrradiance = max(finalIrradiance, finalIrradiance * SharedData::GetAmbientKept(positionWS.xyz) + rc.rgb);
#		endif
#	endif

		color += reflectance * finalIrradiance;
	}

#endif

	color = ColorManagement::LinearToScene(color);

#if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled && depth < 1 - 1e-6) {
		color.xyz = PhysSky::CompositeAerialPerspective(color.xyz, normalize(positionWS.xyz), dispatchID.xy, length(positionWS.xyz), PhysSky::SampSv);
	}
#endif

#if defined(DEBUG)

	if (uv.x < 0.5 && uv.y < 0.5) {
		color = color;
	} else if (uv.x < 0.5) {
		color = albedo;
	} else if (uv.y < 0.5) {
		color = normalVS;
	} else {
		color = glossiness;
	}

#endif

	MainRW[dispatchID.xy] = float4(PreExposure::Encode(color), 1.0);
	NormalTAAMaskSpecularMaskRW[dispatchID.xy] = float4(GBuffer::EncodeNormalVanilla(normalVS), 0.0, 0.0);
}
