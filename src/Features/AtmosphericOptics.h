#pragma once

#include "Buffer.h"

#include <chrono>

struct AtmosphericOptics : Feature
{
public:
	virtual inline std::string GetName() override { return "Atmospheric Optics"; }
	virtual std::string GetDisplayName() override { return T("feature.atmospheric_optics.name", "Atmospheric Optics"); }
	virtual inline std::string GetShortName() override { return "AtmosphericOptics"; }
	virtual inline std::string_view GetShaderDefineName() override { return "ATMOSPHERIC_OPTICS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kSky; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.atmospheric_optics.description", "Ice crystal halos around the sun and moons, driven by the weather."),
			{ T("feature.atmospheric_optics.key_feature_1", "22° halo, sun dogs, light pillars and tangent arcs from real ice optics"),
				T("feature.atmospheric_optics.key_feature_2", "Most common on clear days in cold regions, never in rain"),
				T("feature.atmospheric_optics.key_feature_3", "A different display each day, with rare full displays"),
				T("feature.atmospheric_optics.key_feature_4", "Moon halos and coronas that follow the phases of Masser and Secunda") } };
	}

	virtual bool HasShaderDefine(RE::BSShader::Type shaderType) override
	{
		return shaderType == RE::BSShader::Type::Sky;
	}

	struct Settings
	{
		bool Enabled = true;
		bool FollowWeather = true;
		float SunBrightness = 1.0f;
		float MoonBrightness = 1.0f;
		float CoronaBrightness = 1.0f;
		float PillarBrightness = 1.0f;
		float HaloDayChance = 0.4f;
		float RareDisplayChance = 0.07f;
		int ForcedDisplay = 0;
	} settings;

	struct Display
	{
		float ring = 0.0f;
		float plates = 0.0f;
		float columns = 0.0f;
		float parhelic = 0.0f;
		float washout = 0.0f;
		float wobble = 0.0f;
	};

	enum class DayType : uint8_t
	{
		None,
		SunDogs,
		Ring,
		Hazy,
		Full
	};

	struct alignas(16) CommonBufferData
	{
		float4 Crystals;
		float4 Look;
		float Time;
		uint Enabled;
		float2 MoonLight;
		float4 Moons;
	};
	STATIC_ASSERT_ALIGNAS_16(CommonBufferData);
	static_assert(sizeof(CommonBufferData) == 64, "AtmosphericOptics::CommonBufferData must match AtmosphericOpticsSettings in SharedData.hlsli");

	CommonBufferData GetCommonBufferData();

	virtual void DrawSettings() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

private:
	static float GetWeatherStrength(const RE::TESWeather* a_weather, float a_coldness);

	float GetSkyStrength();

	DayType GetDay(Display& o_display, float& o_spell) const;

	static uint32_t GetDayIndex(float a_offset = 0.0f);

	void SetMoons(CommonBufferData& o_data) const;

	static float GetCoronaWeather(const RE::TESWeather* a_weather);

	static constexpr float kMinStrength = 1.0f / 255.0f;

	float strength = 0.0f;
	Display shown{};
	std::chrono::steady_clock::time_point lastUpdate{};
	const RE::TESObjectCELL* coldnessCell = nullptr;
	float coldness = 0.0f;
	float lastDays = 0.0f;
	const RE::TESWorldSpace* realmWorldspace = nullptr;
	bool inOtherRealm = false;
};
