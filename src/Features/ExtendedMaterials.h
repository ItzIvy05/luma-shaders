#pragma once

#include "Buffer.h"
#include "ExtendedMaterials/HeightPyramidCache.h"
#include "ExtendedMaterials/LodTerrain.h"
#include "ExtendedMaterials/TerrainVT.h"
#include "ExtendedMaterials/TerrainVTBake.h"

struct ExtendedMaterials : Feature
{
	virtual inline std::string GetName() override { return "Extended Materials"; }
	virtual std::string GetDisplayName() override { return T("feature.extended_materials.name", "Extended Materials"); }
	virtual inline std::string GetShortName() override { return "ExtendedMaterials"; }
	virtual inline std::string_view GetShaderDefineName() override { return "EXTENDED_MATERIALS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kMaterials; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.extended_materials.description", "Extended Materials adds advanced material effects including parallax occlusion mapping and complex material blending.\nThis feature enhances surface detail and depth perception for more realistic textures."),
			{ T("feature.extended_materials.key_feature_1", "Parallax occlusion mapping for depth"),
				T("feature.extended_materials.key_feature_2", "Complex material blending"),
				T("feature.extended_materials.key_feature_3", "Terrain heightmap support"),
				T("feature.extended_materials.key_feature_4", "Parallax shadows"),
				T("feature.extended_materials.key_feature_5", "Height-based texture blending") } };
	};

	/** @brief Returns true for Lighting and Grass shader types. */
	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	void GenerateShaderPermutations(RE::BSShader* shader) override;

	struct alignas(16) Settings
	{
		uint EnableComplexMaterial = 1;

		uint EnableParallax = 1;
		uint EnableTerrain = 0;
		uint EnableHeightBlending = 1;

		uint EnableShadows = 1;
		uint EnableParallaxWarpingFix = 1;
		uint ExtendTerrainIntoLod = 1;
		uint EnableExtendedTerrainLodNoise = 0;
	};
	STATIC_ASSERT_ALIGNAS_16(Settings);

	Settings settings;

	/** @brief Enables bLandSpecular INI setting when terrain parallax is active. */
	virtual void DataLoaded() override;

	/** @brief Draws the ImGui settings UI for complex material, parallax, and shadow options. */
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	virtual void PostPostLoad() override;

	virtual void SetupResources() override;

	virtual void GameLoaded() override;

	virtual void EarlyPrepass() override;

	virtual void ClearShaderCache() override;

	virtual std::vector<std::pair<std::string_view, std::string_view>> GetShaderDefineOptions() override;

	bool TerrainVTActive() const;

	bool ExtendsTerrainIntoLod() const { return loaded && settings.ExtendTerrainIntoLod && TerrainVTActive(); }

	void PrepareHeightPyramids(ID3D11DeviceContext* context);

	HeightPyramidCache heightPyramids;

	void BakeTerrainVT(const std::vector<TerrainVTBake::TerrainPass>& passes, const std::function<void(size_t index)>& draw);

	LodTerrain lodTerrain;
	std::atomic_bool terrainResetPending = false;
	std::optional<bool> terrainVTWasActive;

	TerrainVT terrainVT;

	TerrainVTBake terrainVTBake;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual bool IsCore() const override { return true; };
};
