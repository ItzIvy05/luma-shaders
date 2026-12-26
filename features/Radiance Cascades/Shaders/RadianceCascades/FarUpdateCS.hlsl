// Exterior far layer: an ambient cube per coarse cell of Skylighting's volume, sky light plus the bounce of sunlit ground; faces stack along z, +X -X +Y -Y +Z -Z.

#include "Common/ColorManagement.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
#include "RadianceCascades/Common.hlsli"

Texture3D<float4> SkyProbes : register(t0);             // Skylighting probe array (sky visibility, sh2)
Texture3D<float> SunVisibilityProbes : register(t1);    // Skylighting shadow visibility, 1 = sunlit
StructuredBuffer<float4> AlbedoAverage : register(t2);  // AlbedoCS
Texture2D<float> TerrainHeight : register(t3);
#define TERRAIN_SHADOW_REGISTER t4
#include "RadianceCascades/Terrain.hlsli"

RWTexture3D<float3> OutFar : register(u0);

static const float3 kFaces[6] = { float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0), float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1) };

// The downward ones of 14 even directions; under a low sun, level rays between trees would count as sunlit walls.
static const uint kRayCount = 5;
static const float3 kRays[kRayCount] = {
	float3(0, 0, -1), float3(0.57735, 0.57735, -0.57735), float3(-0.57735, 0.57735, -0.57735), float3(0.57735, -0.57735, -0.57735), float3(-0.57735, -0.57735, -0.57735)
};
static const float kFaceWeight = 1.0 + 4.0 * 0.57735;  // what all 14 directions add up to around a face
static const uint kRaySteps = 5;
static const float kRayDistances[kRaySteps] = { 2, 4, 7, 11, 16 };  // Skylighting cells, about 40 game units each
static const float kReachBand = 3.0;                                // cells over which a ray's reach fades out

groupshared float3 gSky[6];
groupshared float3 gGroundAmbient[6];
groupshared float3 gSun;
groupshared float3 gAlbedo;

float SunVisibility(int3 cellID)
{
	cellID = clamp(cellID, 0, (int3)kSkyDims - 1);
	return SunVisibilityProbes[(uint3(cellID) + SharedData::skylightingSettings.ArrayOrigin.xyz) % kSkyDims];
}

float3 SkyCellToPosition(float3 cell)
{
	return cell / kSkyDims * kSkyVolumeSize - kSkyVolumeSize * 0.5 + SharedData::skylightingSettings.PosOffset.xyz;
}

[numthreads(4, 4, 4)] void main(uint3 dtid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	const uint div = kSkyDims.x / FarDims.x;
	if (gi < 12) {
		const float3 groupMS = SkyCellToPosition((float3)((gid * 4 + 2) * div) - (float3)FarPhase());
		const uint face = gi % 6;
		const float3 d = kFaces[face];
		if (gi < 6)
			gSky[face] = FarSky > 0 ? FarSky * ColorManagement::SceneToLinear(SceneAmbient(d, groupMS)) : 0.0;
		else
			gGroundAmbient[face] = AmbientBounce * SceneAmbient(normalize(float3(-d.xy, d.z > 0.5 ? -1.0 : 1.0 - d.z)), groupMS);
	}
	if (gi == 12) {
		gSun = SunLight();
		gAlbedo = BounceAlbedo();
	}
	GroupMemoryBarrierWithGroupSync();

	// the 2x2x2 Skylighting cells in the middle of this cell
	const int3 base = (int3)(dtid * div + div / 2) - 1 - (int3)FarPhase();

	[branch] if (TerrainBound != 0)
	{
		const float3 topWS = SkyCellToPosition(float3(base.xy + 1.0, base.z + 1.0 + div * 0.5)) + FrameBuffer::CameraPosAdjust.xyz;
		// nothing reads a cell this far under the ground
		if (topWS.z < TerrainHeightAt(topWS.xy) - kSkyVolumeSize.z / FarDims.z) {
			[unroll] for (uint f = 0; f < 6; ++f)
				OutFar[uint3(dtid.xy, dtid.z + f * FarDims.z)] = 0;
			return;
		}
	}

	sh2 sky = 0;
	float sun = 0;
	[unroll] for (uint k = 0; k < 8; ++k)
	{
		const int3 cellID = clamp(base + int3(k & 1, (k >> 1) & 1, k >> 2), 0, (int3)kSkyDims - 1);
		const uint3 texID = (cellID + SharedData::skylightingSettings.ArrayOrigin.xyz) % kSkyDims;
		sky += SkyProbes[texID];
		sun += SunVisibilityProbes[texID];
	}
	sky *= 0.125;
	sun *= 0.125;

	// ground tilted back along each ray, lit by the brightest sun the ray crosses
	float lit[kRayCount];
	[unroll] for (uint r = 0; r < kRayCount; ++r)
	{
		const float3 ray = kRays[r];
		const float cosine = saturate(dot(normalize(float3(-ray.xy, 1.0 - ray.z)), SharedData::DirLightDirection.xyz));
		// a ray reaches as far as the cell sees open sky above it
		const float3 tilt = normalize(ray + float3(0, 0, 1.001));
		const float open = saturate(SphericalHarmonics::FuncProductIntegral(sky, SphericalHarmonics::EvaluateCosineLobe(tilt)) * Math::INV_PI);
		const float reach = lerp(kRayDistances[0], kRayDistances[kRaySteps - 1], open);
		float brightest = sun;
		[loop] for (uint s = 0; s < kRaySteps && cosine > 0 && brightest < 0.99 && kRayDistances[s] < reach + kReachBand; ++s)
			brightest = max(brightest, SunVisibility((int3)floor(base + 1.0 + ray * kRayDistances[s])) * saturate(1.0 + (reach - kRayDistances[s]) / kReachBand));
		lit[r] = brightest * cosine;
	}

	[unroll] for (uint f = 0; f < 6; ++f)
	{
		const float3 d = kFaces[f];
		float ground = 0;
		[unroll] for (uint r = 0; r < kRayCount; ++r)
			ground += saturate(dot(kRays[r], d)) / kFaceWeight * lit[r];
		// the game's diffuse has no 1 / pi, and neither has the lit scene the cascades sample
		const float3 bounce = ColorManagement::SceneToLinear(gSun * ground + gGroundAmbient[f]) * gAlbedo;
		const float visibility = saturate(SphericalHarmonics::FuncProductIntegral(sky, SphericalHarmonics::EvaluateCosineLobe(d)) * Math::INV_PI);
		OutFar[uint3(dtid.xy, dtid.z + f * FarDims.z)] = visibility * gSky[f] + (1.0 - visibility) * bounce;
	}
}
