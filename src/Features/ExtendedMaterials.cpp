#include "ExtendedMaterials.h"
#include "../I18n/I18n.h"

#include "EngineFixes/LandscapeSeamsFix.h"
#include "Features/LODBlending.h"
#include "Features/LinearLighting.h"
#include "Features/TerrainBlending.h"
#include "Features/TerrainHelper.h"
#include "ShaderCache.h"
#include "State.h"
#include "TruePBR.h"
#include "Utils/DebugSection.h"
#include "Utils/Hash.h"

#define I18N_KEY_PREFIX "feature.extended_materials."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(ExtendedMaterials::Settings, EnableComplexMaterial, EnableParallax, EnableTerrain, EnableHeightBlending, EnableShadows, EnableParallaxWarpingFix, ExtendTerrainIntoLod, EnableExtendedTerrainLodNoise)

namespace
{
	using LightingFlags = SIE::ShaderCache::LightingShaderFlags;
	constexpr auto projectedUV = static_cast<uint32_t>(LightingFlags::ProjectedUV);
	constexpr auto multilayer = SIE::ShaderCache::LightingShaderTechniques::MultilayerParallax;

	bool IsProjectedMultilayer(uint32_t descriptor)
	{
		return (descriptor & projectedUV) && SIE::ShaderCache::GetLightingTechnique(descriptor) == multilayer;
	}

	struct SetupTechnique
	{
		static bool thunk(RE::BSLightingShader* shader, uint32_t technique)
		{
			if (func(shader, technique))
				return true;

			const auto raw = technique - SIE::ShaderCache::LightingTechniqueStart;
			return IsProjectedMultilayer(raw) && func(shader, (raw & ~projectedUV) + SIE::ShaderCache::LightingTechniqueStart);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct SetupMaterial
	{
		static void thunk(RE::BSLightingShader* shader, const RE::BSLightingShaderMaterialBase* material)
		{
			if (!material)
				return;

			func(shader, material);
			if (!IsProjectedMultilayer(shader->currentRawTechnique) || !globals::state->customPixelShader || material->GetFeature() != RE::BSShaderMaterial::Feature::kMultilayerParallax)
				return;

			constexpr uint32_t layerSlot = 7;
			const auto& layer = static_cast<const RE::BSLightingShaderMaterialMultiLayerParallax*>(material)->layerTexture;
			globals::game::shadowState->SetPSTexture(layerSlot, layer ? layer->rendererTexture : nullptr);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void ExtendedMaterials::GenerateShaderPermutations(RE::BSShader* shader)
{
	if (shader->shaderType != RE::BSShader::Type::Lighting)
		return;

	constexpr auto projectedMLP = (static_cast<uint32_t>(multilayer) << 24) | projectedUV;
	constexpr auto vc = static_cast<uint32_t>(LightingFlags::VC);
	for (auto vertex : { projectedMLP, projectedMLP | vc })
		globals::shaderCache->GetVertexShader(*shader, vertex, true);

	for (auto pixel : { projectedMLP | vc, projectedMLP | vc | static_cast<uint32_t>(LightingFlags::DoAlphaTest) }) {
		auto vertex = projectedMLP;
		globals::state->ModifyShaderLookup(*shader, vertex, pixel);
		globals::shaderCache->GetPixelShader(*shader, pixel, true);
		globals::state->ModifyShaderLookup(*shader, vertex, pixel, true);
		globals::shaderCache->GetPixelShader(*shader, pixel, true);
	}
}

void ExtendedMaterials::DataLoaded()
{
	if (settings.EnableTerrain) {
		if (auto bLandSpecular = globals::game::iniSettingCollection->GetSetting("bLandSpecular:Landscape"); bLandSpecular) {
			if (!bLandSpecular->data.b) {
				logger::info("[CPM] Changing bLandSpecular from {} to {} to support Terrain Parallax", bLandSpecular->data.b, true);
				bLandSpecular->data.b = true;
			}
		}
	}
}

void ExtendedMaterials::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enable_complex_material"), "Enable Complex Material"), (bool*)&settings.EnableComplexMaterial);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_complex_material_tooltip"),
							  "Enables support for the Complex Material specification which makes use of the environment mask. "
							  "This includes parallax, as well as more realistic metals and specular reflections. "
							  "May lead to some warped textures on modded content which have an invalid alpha channel in their environment mask. "));
	}

	ImGui::SeparatorText(T(TKEY("parallax"), "Parallax"));
	ImGui::Checkbox(T(TKEY("enable_parallax"), "Enable Parallax"), (bool*)&settings.EnableParallax);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_parallax_tooltip"), "Enables parallax on standard meshes made for parallax."));
	}

	if (ImGui::Checkbox(T(TKEY("enable_legacy_terrain"), "Enable Legacy Terrain"), (bool*)&settings.EnableTerrain)) {
		if (settings.EnableTerrain) {
			DataLoaded();
		}
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_legacy_terrain_tooltip"),
							  "Enables terrain parallax using the alpha channel of each landscape texture. "
							  "Therefore, all landscape textures must support parallax for this effect to work properly. "));
	}
	ImGui::Checkbox(T(TKEY("enable_height_blending"), "Enable Terrain Height Blending"), (bool*)&settings.EnableHeightBlending);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_height_blending_tooltip"), "Enables landscape texture blending based on parallax. "));
	}
	ImGui::Checkbox(T(TKEY("extend_terrain_into_lod"), "Extend Terrain Into LOD"), (bool*)&settings.ExtendTerrainIntoLod);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("extend_terrain_into_lod_tooltip"), "Draws distant terrain with the same landscape textures as nearby terrain, so the two match. When disabled, distant terrain uses its LOD textures and nearby terrain fades to them. "));
	}
	{
		auto _ = Util::DisableGuard(!settings.ExtendTerrainIntoLod);
		ImGui::Checkbox(T(TKEY("enable_extended_terrain_lod_noise"), "Enable Extended Terrain LOD Noise"), (bool*)&settings.EnableExtendedTerrainLodNoise);
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_extended_terrain_lod_noise_tooltip"), "Adds the LOD noise texture to the extended terrain, fading in with distance. Gives grain to distant ground that would otherwise look flat, such as snow. "));
	}
	ImGui::Checkbox(T(TKEY("enable_parallax_warping_fix"), "Enable Parallax Warping Fix"), (bool*)&settings.EnableParallaxWarpingFix);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_parallax_warping_fix_tooltip"), "Enables a fix reducing parallax scale on curved and smooth normal triangles."));
	}

	ImGui::Checkbox(T(TKEY("enable_shadows"), "Enable Soft Shadows"), (bool*)&settings.EnableShadows);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_shadows_tooltip"),
							  "Enables cheap soft shadows when using parallax. "
							  "This applies to all directional and point lights. "));
	}
}

void ExtendedMaterials::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	const auto& k = terrainVT.shown;
	ImGui::SeparatorText(T(TKEY("terrain_vt"), "Terrain Virtual Texture"));
	ImGui::Text(T(TKEY("vt_tiles"), "Tiles: %u used, %u ready of %u"), k.tilesUsed, k.tilesReady, TerrainVT::kTilesX * TerrainVT::kTilesY);
	ImGui::Text(T(TKEY("vt_window"), "Last window: %u frames, %u readbacks, %u pages requested, %u pending"), k.frames, k.readbacks, k.requested, k.pending);
	ImGui::Text(T(TKEY("vt_bakes"), "Bakes: %u taken, %u finished, %u incomplete, %u skipped, %u allocation failures"), k.taken, k.finished, k.incomplete, k.skipped, k.allocFailed);
	ImGui::Text(T(TKEY("vt_evictions"), "Evictions: %u LRU, %u stale by rectangle, %u by reset, %u live entries cleared"), k.lruEvicted, k.rectEvicted, k.allEvicted, k.entriesCleared);
	ImGui::Text(T(TKEY("vt_cells"), "Loaded-cell changes: %u, LOD cell uploads: %u"), k.cellChanges, k.lodUploads);
	std::string perMip;
	for (const uint32_t n : k.requestedPerMip)
		perMip += std::to_string(n) + " ";
	ImGui::Text(T(TKEY("vt_per_mip"), "Requests per mip: %s"), perMip.c_str());
}

#undef I18N_KEY_PREFIX

void ExtendedMaterials::LoadSettings(json& o_json)
{
	settings = o_json;
}

void ExtendedMaterials::SaveSettings(json& o_json)
{
	o_json = settings;
}

void ExtendedMaterials::RestoreDefaultSettings()
{
	settings = {};
}

void ExtendedMaterials::PostPostLoad()
{
	stl::write_vfunc<0x2, SetupTechnique>(RE::VTABLE_BSLightingShader[0]);
	stl::write_vfunc<0x4, SetupMaterial>(RE::VTABLE_BSLightingShader[0]);

	TerrainBlending::Hooks::Install();
}

void ExtendedMaterials::SetupResources()
{
	heightPyramids.SetupResources();
	lodTerrain.SetupResources();
	terrainVT.SetupResources();
	terrainVTBake.SetupResources();
}

void ExtendedMaterials::GameLoaded()
{
	if (Util::IsSeasonsOfSkyrimLoaded())
		terrainResetPending = true;
}

void ExtendedMaterials::EarlyPrepass()
{
	if (terrainResetPending.exchange(false)) {
		lodTerrain.RequestReset();
		terrainVT.InvalidateAll();
	}
	lodTerrain.Update();
	terrainVT.Update();
	for (const auto& [x, y] : lodTerrain.TakeUploadedCells()) {
		constexpr float kCell = 4096.0f;
		constexpr float kSeam = 3.0f * 128.0f;
		++terrainVT.counters.lodUploads;
		terrainVT.InvalidateWorldRect(x * kCell - kSeam, y * kCell - kSeam, (x + 1) * kCell + kSeam, (y + 1) * kCell + kSeam);
	}
	for (const auto& quad : LandscapeSeamsFix::GetInstance().TakeChangedQuads()) {
		constexpr float kQuad = 2048.0f;
		terrainVT.InvalidateWorldRect(quad.x * kQuad, quad.y * kQuad, (quad.x + 1) * kQuad, (quad.y + 1) * kQuad);
	}
	const bool vtActive = TerrainVTActive();
	if (terrainVTWasActive && *terrainVTWasActive != vtActive) {
		globals::shaderCache->Clear(RE::BSShader::Type::Lighting);
		globals::shaderCache->Clear(RE::BSShader::Type::Utility);
	}
	terrainVTWasActive = vtActive;
}

void ExtendedMaterials::ClearShaderCache()
{
	heightPyramids.ClearShaderCache();
	terrainVT.ClearShaderCache();
	terrainVTBake.ClearShaderCache();
}

std::vector<std::pair<std::string_view, std::string_view>> ExtendedMaterials::GetShaderDefineOptions()
{
	std::vector<std::pair<std::string_view, std::string_view>> options;
	if (TerrainVTActive())
		options.emplace_back("EM_TERRAIN_VT", "");
	return options;
}

bool ExtendedMaterials::TerrainVTActive() const
{
	return terrainVT.Enabled() && !lodTerrain.Failed() && !terrainVTBake.Failed() && TerrainBlending::Hooks::installed;
}

void ExtendedMaterials::BakeTerrainVT(const std::vector<TerrainVTBake::TerrainPass>& passes, const std::function<void(size_t index)>& draw)
{
	size_t contentKey = (settings.EnableHeightBlending ? 1ull : 0ull) | (settings.EnableParallax ? 2ull : 0ull) | (settings.EnableTerrain ? 4ull : 0ull) | (globals::features::lodBlending.settings.DisableTerrainVertexColors ? 8ull : 0ull);
	const auto& linearLighting = globals::features::linearLighting.settings;
	for (const float value : { linearLighting.diffuseGamma, linearLighting.diffuseMidReflectance, linearLighting.diffuseWhiteReflectance })
		Util::CombineHash(contentKey, std::hash<float>{}(value));
	terrainVTBake.Bake(terrainVT, lodTerrain, passes, contentKey, draw);
}

void ExtendedMaterials::PrepareHeightPyramids(ID3D11DeviceContext* context)
{
	auto* state = globals::state;
	auto* shader = state->currentShader;
	if (shader && shader->shaderType.get() == RE::BSShader::Type::Utility) {
		if (state->currentVertexDescriptor & static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::LodLandscape))
			lodTerrain.BindForLodLand(context);
		return;
	}
	if (!shader || shader->shaderType.get() != RE::BSShader::Type::Lighting)
		return;

	using Technique = SIE::ShaderCache::LightingShaderTechniques;
	using Flag = SIE::ShaderCache::LightingShaderFlags;

	const uint32_t descriptor = state->currentPixelDescriptor;
	const Technique technique = SIE::ShaderCache::GetLightingTechnique(descriptor);
	const bool truePbr = (descriptor & static_cast<uint32_t>(Flag::TruePbr)) != 0;
	auto& permutation = state->permutationData;
	auto& stateData = globals::game::shadowState->GetRuntimeData();
	auto boundSRV = [&](uint32_t slot) { return REX::W32::AsReal(stateData.PSTexture[slot]); };

	uint16_t slices[8]{};
	if (technique != Technique::MTLand && technique != Technique::MTLandLODBlend) {
		if (settings.EnableParallax) {
			if (truePbr) {
				slices[0] = heightPyramids.Acquire(boundSRV(4), 0);
			} else if (technique == Technique::Parallax || technique == Technique::ParallaxOcc) {
				slices[0] = heightPyramids.Acquire(boundSRV(3), 0);
			}
		}
		if (settings.EnableComplexMaterial && !truePbr && (technique == Technique::Envmap || technique == Technique::MultilayerParallax || technique == Technique::Eye)) {
			slices[1] = heightPyramids.Acquire(boundSRV(5), 3);
		}
	}

	for (uint32_t i = 0; i < 4; ++i)
		permutation.HeightPyramidSlices[i] = static_cast<uint32_t>(slices[i * 2]) | (static_cast<uint32_t>(slices[i * 2 + 1]) << 16);

	heightPyramids.Bind(context);
	if (technique == Technique::MTLand || technique == Technique::MTLandLODBlend) {
		terrainVT.Bind(context);
	} else if (technique == Technique::LODLand || technique == Technique::LODLandNoise) {
		terrainVT.Bind(context);
		lodTerrain.BindForLodLand(context);
	} else if (globals::features::terrainBlending.useTerrainVT) {
		terrainVT.Bind(context);
		lodTerrain.Bind(context, false);
	}
}

bool ExtendedMaterials::HasShaderDefine(RE::BSShader::Type shaderType)
{
	switch (shaderType) {
	case RE::BSShader::Type::Lighting:
	case RE::BSShader::Type::Grass:
		return true;
	default:
		return false;
	}
}
