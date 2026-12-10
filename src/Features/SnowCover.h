#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "IceCover.h"
#include "State.h"
#include "Utils/Game.h"
#include "Utils/HeightMap.h"

// C4324: the 16-byte-aligned PerFrame member requires padding in SnowCover.
#pragma warning(push)
#pragma warning(disable: 4324)

struct SnowCover : Feature, RE::BSTEventSink<RE::TESCellFullyLoadedEvent>
{
private:
	static constexpr float DEFAULT_FOLIAGE_EFFECT_OFFSET = -2048.0f;
	static constexpr float DEFAULT_UV_SCALE = 0.5f;
	static constexpr float DEFAULT_PEAK_MAIN_ANGLE = 0.45f;
	static constexpr float DEFAULT_PEAK_ALT_ANGLE = 0.9f;
	static constexpr float DEFAULT_MIN_ANGLE = 0.3f;
	static constexpr float DEFAULT_MAX_ANGLE = 0.9f;
	static constexpr float DEFAULT_MAIN_SPEC = 0.02f;
	static constexpr float DEFAULT_ALT_SPEC = 0.02f;
	static constexpr float DEFAULT_MAP_ZSCALE = 75000.0f;
	static constexpr float DEFAULT_GLINT_1 = 1.2f;
	static constexpr float DEFAULT_GLINT_2 = 33.f;
	static constexpr float DEFAULT_GLINT_3 = .15f;
	static constexpr float DEFAULT_GLINT_4 = 2.f;
	static constexpr float DEFAULT_BLEND_SMOOTHNESS = 5000.0f;
	static constexpr float DEFAULT_WEATHER_FADE_START = 60000.0f;
	static constexpr float DEFAULT_WEATHER_FADE_END = 150000.0f;
	static constexpr float DEFAULT_OBJECT_FADE_START = 6144.0f;
	static constexpr float DEFAULT_OBJECT_FADE_END = 9192.0f;
	static constexpr float DEFAULT_OBJECT_FADE_AMOUNT = 0.0f;
	static constexpr float2 DEFAULT_MAP_MIN = float2(-233472.0, 208896.0);
	static constexpr float2 DEFAULT_MAP_MAX = float2(253952.0, -176128.0);
	static constexpr float DEFAULT_SUMMER_HEIGHT_OFFSET = 20000.0f;
	static constexpr float DEFAULT_WINTER_HEIGHT_OFFSET = -20000.0f;
	static constexpr float DEFAULT_SUMMER_SNOW_ALTITUDE = 1000.0f;
	static constexpr float DEFAULT_WINTER_SNOW_ALTITUDE = -19500.0f;
	static constexpr uint DEFAULT_PEAK_SUMMER_MONTH = 6;
	static constexpr uint DEFAULT_PEAK_WINTER_MONTH = 0;
	static constexpr uint32_t FIRST_SRV_SLOT = 38;
	static constexpr uint32_t MAX_FIRE_MELT_SOURCES = 8;
	static constexpr uint32_t MAX_TRACKED_FIRES = 64;
	static constexpr float FIRE_MELT_MAX_DISTANCE = 16384.0f;
	static constexpr float FIRE_MELT_DISTANCE_FADE = 2048.0f;
	static constexpr float FIRE_MELT_SLOT_FADE = 512.0f;
	static constexpr float FIRE_MELT_MIN_RADIUS = 16.0f;
	static constexpr float FIRE_MELT_MAX_RADIUS = 512.0f;
	static constexpr float FIRE_MELT_FADE_TIME = 1.0f;
	static constexpr float DEFAULT_ROOFTOP_SNOW = 3000.0f;
	static constexpr float DEFAULT_ROOFTOP_HEIGHT = 192.0f;
	static constexpr float DEFAULT_ROOFTOP_EXPOSURE = 0.7f;

public:
	std::string GetName() override { return "Snow Cover"; }
	std::string GetShortName() override { return "SnowCover"; }
	std::string_view GetCategory() const override { return FeatureCategories::kSky; }
	std::string_view GetShaderDefineName() override { return "SNOW_COVER"; }

	bool HasShaderDefine(RE::BSShader::Type type) override
	{
		return type == RE::BSShader::Type::Lighting || type == RE::BSShader::Type::Grass || type == RE::BSShader::Type::DistantTree || type == RE::BSShader::Type::Water || type == RE::BSShader::Type::Effect;
	}

	/** @brief Snow coverage from 0 (bare) to 1 (fully covered) at a world position, from altitude, season and current snowfall. */
	float SnowAmountAt(const RE::NiPoint3& a_position) const;
	/** @brief Seasonal snow from 0 to 1 at a world position, without the snowfall term, or nothing when Snow Cover is off for this worldspace. */
	std::optional<float> SeasonalSnowAt(const RE::NiPoint3& a_position) const;
	/** @brief Seasonal snow at a world position at the height of summer, so snow that never melts. */
	std::optional<float> SummerSnowAt(const RE::NiPoint3& a_position) const;
	/** @brief Upper bound of the seasonal snow over a world rectangle at a height, or nothing when Snow Cover is off or the rectangle leaves the map. */
	std::optional<float> SeasonalSnowMaximum(float a_minX, float a_minY, float a_maxX, float a_maxY, float a_z) const;
	/** @brief The peak winter month or the one before it. */
	bool IsPeakWinter() const;
	/** @brief Snow line lakes freeze by: the winter line through the ice season, the summer line the rest of the year. */
	float IceAltitude() const;
	/** @brief Seasonal snow from 0 to 1 at a world position on the ice snow line, or nothing when Snow Cover is off for this worldspace. */
	std::optional<float> IceSnowAt(const RE::NiPoint3& a_position) const;
	/** @brief Upper bound of the ice snow line over a world rectangle at a height, or nothing when Snow Cover is off or the rectangle leaves the map. */
	std::optional<float> IceSnowMaximum(float a_minX, float a_minY, float a_maxX, float a_maxY, float a_z) const;
	std::string GetDisplayName() override { return T("feature.snow_cover.name", "Winter Cover"); }
	std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.snow_cover.summary", "Seasonal snow cover, frozen lakes that actors and fire break, weather accumulation, foliage tint and melting near placed fires."), {} };
	}

	struct UserSettings
	{
		uint EnableExpensiveFoliage = 1;
		float SnowHeightOffset = 0.0f;
		uint AffectHavok = 0;
		uint AffectFloraTint = 0;

		float RooftopSnow = DEFAULT_ROOFTOP_SNOW;
		float RooftopHeight = DEFAULT_ROOFTOP_HEIGHT;
		float RooftopExposure = DEFAULT_ROOFTOP_EXPOSURE;
		uint Enable = 0;
	};
	static_assert(sizeof(UserSettings) % 16 == 0);

	struct WorldSettings
	{
		uint EnableSnowCover = false;
		uint AffectGrassTint = true;
		uint AffectTreeTint = true;
		float FoliageHeightOffset = DEFAULT_FOLIAGE_EFFECT_OFFSET;

		float UVScale = DEFAULT_UV_SCALE;
		float PeakMainAngle = DEFAULT_PEAK_MAIN_ANGLE;
		float PeakAltAngle = DEFAULT_PEAK_ALT_ANGLE;
		float MinAngle = DEFAULT_MIN_ANGLE;

		float MaxAngle = DEFAULT_MAX_ANGLE;
		float MainSpec = DEFAULT_MAIN_SPEC;
		float AltSpec = DEFAULT_ALT_SPEC;
		float mapZscale = DEFAULT_MAP_ZSCALE;

		float2 mapScale;
		float2 mapOffset;
		float ScreenSpaceScale = DEFAULT_GLINT_1;
		float LogMicrofacetDensity = DEFAULT_GLINT_2;
		float MicrofacetRoughness = DEFAULT_GLINT_3;
		float DensityRandomization = DEFAULT_GLINT_4;

		float4 MainTint = float4(1.0f, 1.0f, 1.0f, 1.0f);
		float4 AltTint = float4(1.0f, 1.0f, 1.0f, 1.0f);

		float BlendSmoothness = DEFAULT_BLEND_SMOOTHNESS;
		float WeatherFadeStart = DEFAULT_WEATHER_FADE_START;
		float WeatherFadeEnd = DEFAULT_WEATHER_FADE_END;
		float ObjectFadeStart = DEFAULT_OBJECT_FADE_START;

		float ObjectFadeEnd = DEFAULT_OBJECT_FADE_END;
		float ObjectFadeAmount = DEFAULT_OBJECT_FADE_AMOUNT;
		uint pad[2]{};
	};
	static_assert(sizeof(WorldSettings) % 16 == 0);
	static_assert(sizeof(WorldSettings) == 144);

	struct FireMeltData
	{
		uint Count = 0;
		float Strength = 0.0f;
		float RadiusScale = 1.0f;
		uint pad = 0;
		float4 Spheres[MAX_FIRE_MELT_SOURCES]{};
	};
	static_assert(sizeof(FireMeltData) == 16 + 16 * MAX_FIRE_MELT_SOURCES);

	enum class LandscapeMaterialMode : uint32_t
	{
		Unavailable,
		Legacy,
		PBR,
		Mixed
	};

	struct LandscapeGrid
	{
		int32_t originX = 0;
		int32_t originY = 0;
		uint32_t width = 0;
		LandscapeMaterialMode mode = LandscapeMaterialMode::Unavailable;
	};
	static_assert(sizeof(LandscapeGrid) == 16);

	struct alignas(16) PerFrame
	{
		float Month;
		float TimeSnowing;
		float SnowingDensity;
		float SeasonalAltitude;

		UserSettings settings;
		WorldSettings wsettings;
		FireMeltData fireMelt;
		LandscapeGrid landscapeGrid;
	};
	static_assert(sizeof(PerFrame) % 16 == 0);
	static_assert(sizeof(PerFrame) == 192 + sizeof(FireMeltData) + sizeof(LandscapeGrid));

	struct FireMeltSettings
	{
		bool Enabled = true;
		float RadiusScale = 4.0f;
		float Strength = 1.0f;
	};

	UserSettings settings;
	WorldSettings wsettings;
	FireMeltSettings fireMeltSettings;
	bool survivalEnabled = true;
	PerFrame perFrame{};
	IceCover ice;

	struct TrackedFire
	{
		RE::FormID refID = 0;
		RE::NiPoint3 center;
		float radius = 0.0f;
		float strength = 0.0f;
		bool seen = false;
	};

	struct FireSource
	{
		RE::ObjectRefHandle handle;
		RE::FormID refID = 0;
		const RE::NiAVObject* root = nullptr;
		RE::NiPoint3 center;
		const float* radius = nullptr;
	};

	struct FireCluster
	{
		RE::FormID refID = 0;
		RE::NiBound bound;
		float distanceSq = 0.0f;
	};

	std::vector<TrackedFire> trackedFires;
	std::vector<FireSource> fireSources;
	std::vector<FireCluster> fireClusters;
	std::vector<std::pair<float, uint32_t>> fireOrder;
	std::unordered_map<std::string, float> fireModels;
	std::unordered_set<std::string> userFireModels;
	std::unordered_map<RE::FormID, const float*> fireBaseCache;
	bool fireMeltSnap = true;

	void UpdateFireMelt();
	void UpdateFireSources();
	void UploadFireMelt();
	/** @brief Fire list key for a model path: lowercase, backslashes, no meshes prefix. */
	static std::string GetFireModelKey(std::string_view a_model);
	void LoadFireModels();
	void SaveUserFire(const std::string& a_model, std::optional<float> a_radius);
	void DrawFireModels();
	void UpdateGrassPassFlags(const float* a_lo, const float* a_hi, float a_padding);

	PerFrame GetCommonBufferData(bool inWorld);

	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 7> views;

	std::string status;
	std::string lastWorldspace;
	std::filesystem::path mapTexture;
	std::filesystem::path mainTexture;
	std::filesystem::path alternateTexture;
	char mapTextureInput[256] = "";
	char mainTextureInput[256] = "";
	char alternateTextureInput[256] = "";

	float snowingSpeed = 1.0f;
	float meltingSpeed = 1.0f;
	float2 mapMin = DEFAULT_MAP_MIN;
	float2 mapMax = DEFAULT_MAP_MAX;
	uint MaxSummerMonth = DEFAULT_PEAK_SUMMER_MONTH;
	uint MaxWinterMonth = DEFAULT_PEAK_WINTER_MONTH;
	float SummerHeightOffset = DEFAULT_SUMMER_SNOW_ALTITUDE;
	float WinterHeightOffset = DEFAULT_WINTER_SNOW_ALTITUDE;

	float lastGameHours = -1.0f;
	Util::FrameChecker frame;
	float timeSnowing = 0.0f;
	float snowingDensity = 0.0f;
	std::vector<RE::BSFixedString> geometryNames;
	std::unordered_set<const char*> whitelist;
	std::unordered_set<const char*> blacklist;

	void SetupResources() override;
	/** @brief Applies the master switch without recompiling shaders. */
	void Reset() override;
	void Prepass() override;
	/** @brief Binds snow textures for cubemap materials. */
	void ReflectionsPrepass() override { BindSnow(); }
	/** @brief Adds an optional snow condition to Survival Mode's region spell. */
	void DataLoaded() override;
	void PostPostLoad() override;
	void GameReset() override;
	void GameLoaded() override { ice.GameLoaded(); }
	void ClearShaderCache() override { ice.ClearShaderCache(); }

	void DrawSettings() override;

	void LoadSettings(json& o_json) override;
	void SaveSettings(json& o_json) override;

	void RestoreDefaultSettings() override;
	void Reload();
	void SaveConfig();
	void ResetWorldConfig();
	void UpdateMapTransform();

	/** @brief Returns the largest altitude-map value in a UV rectangle, or nothing when the map is not loaded or the rectangle leaves it. */
	std::optional<float> GetSnowMapMaximum(float u0, float v0, float u1, float v1) const { return snowMap.Maximum(u0, v0, u1, v1); }

private:
	struct Hooks;
	std::atomic<bool> active{ false };
	bool resourcesReady = false;
	bool texturesLoaded = false;
	void ResetRuntimeState();
	void BindSnow();
	void UpdateFrame();
	void UpdateLandscapeGrid();
	void UpdatePassFlags(const RE::BSRenderPass* pass);
	RE::BSEventNotifyControl ProcessEvent(const RE::TESCellFullyLoadedEvent*, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*) override;
	std::atomic<bool> landscapeGridDirty{ true };
	std::unique_ptr<StructuredBuffer> landscapeMaterials;
	uint32_t landscapeMaterialCount = 0;
	uint32_t landscapeUploadFailures = 0;
	std::vector<RE::FormID> fireQueue;
	std::vector<RE::FormID> fireDrain;
	RE::BSSpinLock fireQueueLock;
	std::atomic<bool> fireTracking{ false };
	void QueueFireSource(RE::TESObjectREFR* a_ref);
	void SeedFireSources();
	RE::BSContainer::ForEachResult SeedFireSource(RE::TESObjectREFR* a_ref);
	void DrainFireQueue();
	void AddFireSource(RE::TESObjectREFR* a_ref);
	std::optional<float> GetSnowEnvironment(float a_minX, float a_minY, float a_maxX, float a_maxY, float a_top) const;
	void LoadGeometryLists();
	void LoadWorldConfig(const json& config);
	bool LoadTextures();
	bool TryLoadTextures();
	void ValidateSettings();
	void DrawWorldSettings();
	void DrawMaterialSettings();
	bool IsBuilding(RE::TESObjectREFR* ref);
	bool IsSnowFree(const RE::BSRenderPass* pass, uint32_t flags) const;
	void UpdateSurvival();
	void ReleaseTextures();
	Util::HeightMap snowMap;
	std::unordered_map<RE::FormID, bool> buildingBaseCache;
	bool survivalSnowy = false;
	float survivalSnowAmount = 0.0f;
	RE::TESGlobal* survivalGlobal = nullptr;
};

#pragma warning(pop)
