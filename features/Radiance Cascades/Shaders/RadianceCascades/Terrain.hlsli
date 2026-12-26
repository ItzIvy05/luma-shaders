// What the far layer bounces (FarUpdateCS); include after Common.hlsli, with TerrainHeight and AlbedoAverage declared and TERRAIN_SHADOW_REGISTER defined.

#ifndef RC_TERRAIN_HLSLI
#define RC_TERRAIN_HLSLI

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "TerrainShadows/TerrainShadows.hlsli"

#if defined(IBL)
#	include "IBL/IBL.hlsli"
#endif
#if defined(PHYSICAL_SKY)
#	include "PhysicalSky/Common.hlsli"
#endif

// Linear albedo off-screen light bounces from.
float3 BounceAlbedo()
{
	float4 average = 0;
	[branch] if (MeasureAlbedo != 0)
		average = AlbedoAverage[0];
	return average.a > 0 ? average.rgb : ColorManagement::SceneToLinear(FarBounce.xxx);
}

// Terrain height at absolute world xy; far below everything outside the heightmap.
float TerrainHeightAt(float2 xyWS)
{
	const float2 uv = TerrainShadows::GetTerrainShadowUV(xyWS);
	if (any(uv <= 0) || any(uv >= 1))
		return -1e9;
	return lerp(TerrainHeightRange.x, TerrainHeightRange.y, TerrainHeight.SampleLevel(samplerLinearClamp, uv, 0));
}

float3 SunLight()
{
	float3 sun = Color::DirectionalLight(SharedData::DirLightColor.rgb);
#if defined(PHYSICAL_SKY)
	[branch] if (SharedData::physSkyData.enabled)
		sun *= PhysSky::SampleDirLightTr(samplerLinearClamp);
#endif
	return sun;
}

float3 SceneAmbient(float3 n, float3 positionMS)
{
	float3 ambient = Color::Ambient(max(0, SharedData::GetAmbient(n)));
#if defined(IBL)
	[branch] if ((EnvFlags & kEnvIBL) != 0 && SharedData::iblSettings.EnableIBL)
		ambient = ImageBasedLighting::GetDiffuseIBL(ambient, -n, positionMS);
#endif
	return ambient;
}

#endif
