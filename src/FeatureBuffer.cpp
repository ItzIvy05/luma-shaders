#include "FeatureBuffer.h"

#include <array>

#include "Features/AtmosphericOptics.h"
#include "Features/CloudShadows.h"
#include "Features/DynamicCubemaps.h"
#include "Features/Effects11.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/ExtendedHorizon.h"
#include "Features/ExtendedMaterials.h"
#include "Features/ExtendedTranslucency.h"
#include "Features/GrassLighting.h"
#include "Features/HairSpecular.h"
#include "Features/IBL.h"
#include "Features/LODBlending.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Features/PhysicalSky.h"
#include "Features/ProceduralNightSky.h"
#include "Features/ProceduralSun.h"
#include "Features/RadianceCascades.h"
#include "Features/RealRain.h"
#include "Features/Skin.h"
#include "Features/Skylighting.h"
#include "Features/SnowCover.h"
#include "Features/TerrainBlending.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainVariation.h"
#include "Features/ViewAtmosphere.h"
#include "Features/WetnessEffects.h"
#include "TruePBR.h"

template <class... Ts>
std::pair<unsigned char*, size_t> _GetFeatureBufferData(Ts... feat_datas)
{
	// The packed size is a compile-time constant, so reuse one aligned, thread-local buffer
	// instead of allocating/freeing every UpdateSharedData call. The returned pointer is
	// non-owning and must NOT be deleted by the caller.
	static_assert(((sizeof(Ts) % 16 == 0) && ...));
	constexpr size_t totalSize = (... + sizeof(Ts));
	alignas(16) static thread_local std::array<unsigned char, totalSize> storage;
	size_t offset = 0;

	([&] {
		*reinterpret_cast<decltype(feat_datas)*>(storage.data() + offset) = feat_datas;
		offset += sizeof(decltype(feat_datas));
	}(),
		...);

	return std::make_pair(storage.data(), storage.size());
}

std::pair<unsigned char*, size_t> GetFeatureBufferData(bool a_inWorld)
{
	const bool flatMap = globals::state->IsFlatWorldMapOpen();
	auto wetness = globals::features::wetnessEffects.GetCommonBufferData();
	auto cloudShadows = globals::features::cloudShadows.GetCommonBufferData();
	auto snowCover = globals::features::snowCover.GetCommonBufferData(a_inWorld);
	auto iceCover = globals::features::snowCover.ice.GetCommonBufferData();
	auto terrainShadows = globals::features::terrainShadows.GetCommonBufferData();
	auto terrainVariation = globals::features::terrainVariation.settings;
	if (flatMap) {
		terrainShadows.EnableTerrainShadow = 0;
		wetness.Raining = 0.0f;
		wetness.Wetness = 0.0f;
		wetness.PuddleWetness = 0.0f;
		cloudShadows.Opacity = 0.0f;
		snowCover = {};
		iceCover = {};
	}

	return _GetFeatureBufferData(
		globals::features::grassLighting.settings,
		globals::features::extendedMaterials.settings,
		globals::features::dynamicCubemaps.GetCommonBufferData(),
		terrainShadows,
		globals::features::lightLimitFix.GetCommonBufferData(),
		wetness,
		globals::features::skylighting.GetCommonBufferData(a_inWorld),
		cloudShadows,
		flatMap ? LODBlending::Settings{} : globals::features::lodBlending.settings,
		globals::features::hairSpecular.settings,
		terrainVariation,
		globals::features::ibl.GetCommonBufferData(),
		globals::features::extendedTranslucency.GetCommonBufferData(),
		globals::features::linearLighting.GetCommonBufferData(),
		globals::features::effects11.GetCommonBufferData(),
		globals::features::terrainBlending.settings,
		globals::features::exponentialHeightFog.GetCommonBufferData(),
		globals::features::truePBR.settings,
		globals::features::skin.GetCommonBufferData(),
		globals::features::extendedHorizon.GetCommonBufferData(),
		globals::features::physicalSky.cbData,
		globals::features::realRain.GetCommonBufferData(),
		globals::features::viewAtmosphere.settings,
		globals::features::proceduralSun.GetCommonBufferData(),
		globals::features::proceduralNightSky.GetCommonBufferData(),
		globals::features::radianceCascades.GetCommonBufferData(),
		globals::features::atmosphericOptics.GetCommonBufferData(),
		snowCover,
		iceCover);
}
