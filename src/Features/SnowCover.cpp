#include "SnowCover.h"

#include "Globals.h"
#include "SnowCoverMath.h"
#include "TruePBR.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/Serialize.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.snow_cover."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	SnowCover::UserSettings,
	Enable,
	EnableExpensiveFoliage,
	AffectHavok,
	AffectFloraTint,
	SnowHeightOffset,
	RooftopSnow,
	RooftopHeight,
	RooftopExposure)

namespace
{
	constexpr uint32_t LandscapeMaterialSlot = 46;
	constexpr uint32_t MaxLandscapeUploadAttempts = 3;
	constexpr float MaxFrameSeconds = 0.1f;
	constexpr float MinAngleRange = 0.001f;
	constexpr float MaxHeightOffset = 20000.0f;
	constexpr float SnowBoundsPadding = 512.0f;
	constexpr float MapFilterPadding = 2.0f / 255.0f;
	constexpr float DisplacementInfluence = 5.0f;
	constexpr float FoliageTransitionWidth = 5000.0f;
	constexpr float SurvivalSnowOn = 0.5f;
	constexpr float SurvivalSnowOff = 0.4f;
	constexpr std::string_view SurvivalPlugin = "ccqdrsse001-survivalmode.esl";
	constexpr RE::FormID SurvivalRegionSpell = 0x87F;
	constexpr RE::FormID SurvivalWarmArea = 0x83C;
	constexpr RE::FormID SurvivalCoolArea = 0x83D;
	constexpr RE::FormID SurvivalFreezingArea = 0x83E;
	constexpr std::string_view UserFiresFile = "Luma_SnowCoverUser.json";
	constexpr uint32_t SnowPassMask = static_cast<uint32_t>(State::ExtraShaderDescriptors::NoSnow) | static_cast<uint32_t>(State::ExtraShaderDescriptors::NoFoliageTint) | static_cast<uint32_t>(State::ExtraShaderDescriptors::SnowRooftop) | static_cast<uint32_t>(State::ExtraShaderDescriptors::SnowLODTree) | static_cast<uint32_t>(State::ExtraShaderDescriptors::SnowInactive);

	std::filesystem::path GetConfigPath(std::string_view name)
	{
		if (!Util::IsSinglePathComponent(name)) {
			throw std::invalid_argument("Invalid worldspace editor ID");
		}
		return (Util::PathHelpers::GetShadersPath() / "SnowCover") / (std::string(name) + ".json");
	}

	winrt::com_ptr<ID3D11ShaderResourceView> LoadSnowTexture(const std::filesystem::path& a_path, const std::filesystem::path& a_dataPath, std::string_view a_name)
	{
		winrt::com_ptr<ID3D11ShaderResourceView> view;
		ImVec2 size;
		const auto resourcePath = a_path.lexically_relative(a_dataPath).make_preferred().string();
		if (!Util::LoadDDSTextureFromFile(globals::d3d::device, resourcePath.c_str(), view.put(), size)) {
			logger::warn("Snow Cover: could not load {}", a_path.generic_string());
			return view;
		}
		const auto resourceName = std::format("SnowCover::{}", a_name);
		Util::SetResourceName(view.get(), "%s", resourceName.c_str());
		return view;
	}

	std::filesystem::path GetFiresPath()
	{
		return (Util::PathHelpers::GetShadersPath() / "SnowCover") / "Fires";
	}

	bool IsCloserCluster(const SnowCover::FireCluster& a, const SnowCover::FireCluster& b)
	{
		return a.distanceSq < b.distanceSq;
	}

	SnowCover::TrackedFire* FindTrackedFire(std::vector<SnowCover::TrackedFire>& a_fires, RE::FormID a_refID)
	{
		for (auto& fire : a_fires) {
			if (fire.refID == a_refID) {
				return &fire;
			}
		}
		return nullptr;
	}

	bool IsFadedFire(const SnowCover::TrackedFire& a_fire)
	{
		return !a_fire.seen && a_fire.strength <= 0.0f;
	}

	void PrependSurvivalCondition(RE::Effect* a_effect, RE::TESGlobal* a_global, RE::CONDITION_ITEM_DATA::OpCode a_opCode, bool a_isOR)
	{
		auto* condition = new RE::TESConditionItem();
		condition->data.comparisonValue.f = 1.0f;
		condition->data.functionData.function = RE::FUNCTION_DATA::FunctionID::kGetGlobalValue;
		condition->data.functionData.params[0] = a_global;
		condition->data.flags.isOR = a_isOR;
		condition->data.flags.opCode = a_opCode;
		condition->next = a_effect->conditions.head;
		a_effect->conditions.head = condition;
	}
}

struct SnowCover::Hooks
{
	struct BSLightingShader_SetupGeometry
	{
		static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
		{
			globals::features::snowCover.UpdatePassFlags(Pass);
			func(This, Pass, RenderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct TESObjectREFR_SetLoaded3D
	{
		static std::uint64_t thunk(RE::TESObjectREFR* a_ref, RE::NiAVObject* a_3D)
		{
			const auto result = func(a_ref, a_3D);
			if (a_3D) {
				globals::features::snowCover.QueueFireSource(a_ref);
			}
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	static void Install()
	{
		stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
		stl::detour_thunk<TESObjectREFR_SetLoaded3D>(REL::RelocationID(19304, 19731));
		logger::info("[SnowCover] Installed hooks - BSLightingShader_SetupGeometry, TESObjectREFR_SetLoaded3D");
	}
};

void SnowCover::PostPostLoad()
{
	Hooks::Install();
	ice.PostPostLoad();
}

SnowCover::PerFrame SnowCover::GetCommonBufferData(bool inWorld)
{
	if (!loaded || !active.load(std::memory_order_relaxed) || (!inWorld && !globals::state->activeReflections) || globals::state->isLoadingMenuOpen) {
		return {};
	}
	if (frame.IsNewFrame()) {
		UpdateFrame();
	}
	return perFrame;
}

void SnowCover::UpdateFrame()
{
	if (!active.load(std::memory_order_relaxed)) {
		return;
	}
	ZoneScopedN("SnowCover::UpdateFrame");
	Reload();
	bool snowing = false;
	bool raining = false;
	snowingDensity = 0.0f;
	if (wsettings.EnableSnowCover && texturesLoaded && !Util::IsInterior()) {
		if (auto* sky = globals::game::sky) {
			if (auto* weather = sky->currentWeather) {
				snowing = weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kSnow);
				raining = !snowing && weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy);
				snowingDensity = Util::GetPrecipitationIntensity(weather);
			}
		}
	}
	if (auto* calendar = globals::game::calendar) {
		const float hours = calendar->GetHoursPassed();
		const float elapsed = lastGameHours >= 0.0f ? std::max(0.0f, hours - lastGameHours) : 0.0f;
		lastGameHours = hours;
		// indoors the snow outside holds until the player is back out, as the ice does
		if (!Util::IsInterior()) {
			timeSnowing = SnowCoverMath::Accumulate(timeSnowing, elapsed, snowing, raining, snowingSpeed, meltingSpeed, snowingDensity);
		}
		perFrame.Month = Util::GetFractionalGameMonth(*calendar);
	}
	perFrame.SeasonalAltitude = SnowCoverMath::SeasonalAltitude(perFrame.Month, MaxSummerMonth, MaxWinterMonth, SummerHeightOffset, WinterHeightOffset);
	perFrame.TimeSnowing = timeSnowing;
	perFrame.SnowingDensity = snowingDensity;
	perFrame.settings = settings;
	perFrame.wsettings = wsettings;
	perFrame.wsettings.EnableSnowCover = wsettings.EnableSnowCover && texturesLoaded;
	UpdateFireMelt();
	UpdateSurvival();
	if (wsettings.EnableSnowCover && texturesLoaded) {
		UpdateLandscapeGrid();
	}
}

RE::BSEventNotifyControl SnowCover::ProcessEvent(const RE::TESCellFullyLoadedEvent*, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*)
{
	landscapeGridDirty.store(true, std::memory_order_relaxed);
	ice.landDirty.store(true, std::memory_order_relaxed);
	return RE::BSEventNotifyControl::kContinue;
}

void SnowCover::UpdateLandscapeGrid()
{
	auto& grid = perFrame.landscapeGrid;
	const auto exterior = globals::features::truePBR.loaded ? Util::GetExteriorGrid() : std::nullopt;
	if (!exterior) {
		grid = {};
		return;
	}

	const uint32_t width = exterior->width;
	const int32_t originX = exterior->originX;
	const int32_t originY = exterior->originY;
	if (!landscapeGridDirty.exchange(false, std::memory_order_relaxed) && grid.originX == originX && grid.originY == originY && grid.width == width) {
		return;
	}

	grid = { originX, originY, width, LandscapeMaterialMode::Unavailable };
	struct LandSample
	{
		int32_t x;
		int32_t y;
		uint32_t pbr;
	};
	std::vector<LandSample> samples;
	std::vector<uint32_t> materials(size_t(width) * width);
	for (uint32_t y = 0; y < width; ++y) {
		for (uint32_t x = 0; x < width; ++x) {
			if (const auto* land = Util::GetLoadedLand(*exterior, x, y)) {
				const uint32_t pbr = globals::features::truePBR.IsPBRLand(land);
				samples.push_back({ static_cast<int32_t>(x), static_cast<int32_t>(y), pbr });
				materials[y * width + x] = pbr;
			} else {
				materials[y * width + x] = UINT32_MAX;
			}
		}
	}

	if (samples.empty()) {
		return;
	}
	if (std::ranges::all_of(samples, [&](const LandSample& sample) { return sample.pbr == samples.front().pbr; })) {
		grid.mode = samples.front().pbr ? LandscapeMaterialMode::PBR : LandscapeMaterialMode::Legacy;
		return;
	}

	for (uint32_t index = 0; index < materials.size(); ++index) {
		if (materials[index] != UINT32_MAX) {
			continue;
		}
		const int32_t cellX = static_cast<int32_t>(index % width);
		const int32_t cellY = static_cast<int32_t>(index / width);
		int32_t nearest = INT32_MAX;
		for (const auto& sample : samples) {
			const int32_t dx = cellX - sample.x;
			const int32_t dy = cellY - sample.y;
			const int32_t distanceSquared = dx * dx + dy * dy;
			if (distanceSquared < nearest) {
				nearest = distanceSquared;
				materials[index] = sample.pbr;
			}
		}
	}

	try {
		const auto count = static_cast<uint32_t>(materials.size());
		if (!landscapeMaterials || landscapeMaterialCount != count) {
			auto buffer = std::make_unique<StructuredBuffer>(StructuredBufferDesc<uint32_t>(count), count, "SnowCover::LandscapeMaterials");
			buffer->CreateSRV();
			landscapeMaterials = std::move(buffer);
			landscapeMaterialCount = count;
		}
		landscapeMaterials->Update(materials.data(), materials.size() * sizeof(uint32_t));
		grid.mode = LandscapeMaterialMode::Mixed;
		landscapeUploadFailures = 0;
	} catch (const std::exception& e) {
		logger::warn("Snow Cover: failed to upload landscape materials: {}", e.what());
		if (++landscapeUploadFailures < MaxLandscapeUploadAttempts) {
			landscapeGridDirty.store(true, std::memory_order_relaxed);
		}
	}
}

void SnowCover::SetupResources()
{
	ice.SetupResources();
	resourcesReady = true;
	if (!active.load(std::memory_order_relaxed)) {
		return;
	}
	lastWorldspace.clear();
	LoadGeometryLists();
	LoadFireModels();
	UpdateFrame();
}

void SnowCover::Reset()
{
	const bool requested = settings.Enable != 0;
	if (active.load(std::memory_order_relaxed) == requested) {
		return;
	}
	active.store(requested, std::memory_order_relaxed);
	ResetRuntimeState();
	if (requested) {
		LoadGeometryLists();
		LoadFireModels();
		if (!lastWorldspace.empty() && Util::GetCurrentWorldspaceEditorID() == lastWorldspace) {
			TryLoadTextures();
		}
	}
}

void SnowCover::GameReset()
{
	lastWorldspace.clear();
	timeSnowing = 0.0f;
	ResetRuntimeState();
}

// the weather snow depth is kept, so switching Winter Cover off and on holds the snow that has fallen
void SnowCover::ResetRuntimeState()
{
	lastGameHours = -1.0f;
	perFrame = {};
	frame = {};
	trackedFires.clear();
	fireBaseCache.clear();
	buildingBaseCache.clear();
	fireSources.clear();
	fireTracking.store(false, std::memory_order_relaxed);
	survivalSnowy = false;
	survivalSnowAmount = 0.0f;
	if (survivalGlobal) {
		survivalGlobal->value = 0.0f;
	}
	ReleaseTextures();
	fireMeltSnap = true;
}

void SnowCover::LoadGeometryLists()
{
	whitelist.clear();
	blacklist.clear();
	geometryNames.clear();
	std::vector<std::string> lines;
	std::ifstream whitelistFile((Util::PathHelpers::GetShadersPath() / "SnowCover") / "whitelist.txt");
	Util::ReadConfigLines(whitelistFile, lines);
	const size_t whiteCount = lines.size();
	std::ifstream blacklistFile((Util::PathHelpers::GetShadersPath() / "SnowCover") / "blacklist.txt");
	Util::ReadConfigLines(blacklistFile, lines);
	geometryNames.reserve(lines.size());
	for (size_t i = 0; i < lines.size(); ++i) {
		const auto& name = geometryNames.emplace_back(lines[i]);
		if (i < whiteCount) {
			whitelist.insert(name.data());
		} else {
			blacklist.insert(name.data());
		}
	}
}

std::string SnowCover::GetFireModelKey(std::string_view a_model)
{
	auto key = Util::ToLower(std::string(a_model));
	std::ranges::replace(key, '/', '\\');
	constexpr std::string_view prefix = "meshes\\";
	if (key.starts_with(prefix)) {
		key.erase(0, prefix.size());
	}
	return key;
}

void SnowCover::LoadFireModels()
{
	fireModels.clear();
	userFireModels.clear();
	fireBaseCache.clear();
	fireSources.clear();
	fireTracking.store(false, std::memory_order_relaxed);
	const auto folder = GetFiresPath();
	std::vector<std::filesystem::path> files;
	std::error_code ec;
	for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
		if (std::error_code fileEc; it->is_regular_file(fileEc) && Util::IEquals(Util::PathHelpers::ToUtf8(it->path().extension()), ".json") && it->path().filename() != UserFiresFile) {
			files.push_back(it->path());
		}
	}
	std::ranges::sort(files);
	files.push_back(folder / UserFiresFile);
	for (const auto& file : files) {
		std::string error;
		const auto document = Util::FileHelpers::ReadJsonFile<json>(file, "Snow Cover fires", 0, &error);
		if (!document) {
			if (!error.empty()) {
				logger::warn("[Snow Cover] Skipping {}: {}", Util::PathHelpers::ToUtf8(file), error);
			}
			continue;
		}
		if (!document->is_array()) {
			logger::warn("[Snow Cover] Skipping {}: root is not an array", Util::PathHelpers::ToUtf8(file));
			continue;
		}
		const bool user = file.filename() == UserFiresFile;
		for (const auto& item : *document) {
			if (!item.is_object() || !item.contains("model") || !item["model"].is_string() || !item.contains("radius") || !item["radius"].is_number()) {
				logger::warn("[Snow Cover] Skipping a malformed fire entry in {}", Util::PathHelpers::ToUtf8(file));
				continue;
			}
			const auto key = GetFireModelKey(item["model"].get<std::string>());
			const float radius = item["radius"].get<float>();
			if (key.empty() || !std::isfinite(radius)) {
				logger::warn("[Snow Cover] Skipping a malformed fire entry in {}", Util::PathHelpers::ToUtf8(file));
				continue;
			}
			fireModels[key] = std::clamp(radius, FIRE_MELT_MIN_RADIUS, FIRE_MELT_MAX_RADIUS);
			if (user) {
				userFireModels.insert(key);
			}
		}
	}
}

void SnowCover::SaveUserFire(const std::string& a_model, std::optional<float> a_radius)
{
	const auto path = GetFiresPath() / UserFiresFile;
	std::string error;
	auto document = Util::FileHelpers::ReadJsonFile<json>(path, "Snow Cover fires", 0, &error);
	if (!error.empty() || (document && !document->is_array())) {
		status = std::string(T(TKEY("fire_save_failed"), "Could not update the user fire list. See the log for details."));
		logger::error("[Snow Cover] Not writing {}: the existing file could not be read", path.generic_string());
		return;
	}
	json entries = json::array();
	if (document) {
		for (auto& item : *document) {
			const bool same = item.is_object() && item.contains("model") && item["model"].is_string() && GetFireModelKey(item["model"].get<std::string>()) == a_model;
			if (!same) {
				entries.push_back(std::move(item));
			}
		}
	}
	if (a_radius) {
		entries.push_back({ { "model", a_model }, { "radius", *a_radius } });
	}
	try {
		std::filesystem::create_directories(path.parent_path());
		if (!Util::FileHelpers::WriteJsonAtomically(path, entries, 4, "Snow Cover fires")) {
			status = std::string(T(TKEY("fire_save_failed"), "Could not update the user fire list. See the log for details."));
			logger::error("[Snow Cover] Failed to write {}", path.generic_string());
			return;
		}
	} catch (const std::exception& e) {
		status = std::string(T(TKEY("fire_save_failed"), "Could not update the user fire list. See the log for details."));
		logger::error("[Snow Cover] Error saving {}: {}", path.generic_string(), e.what());
		return;
	}
	LoadFireModels();
}

void SnowCover::ResetWorldConfig()
{
	wsettings = WorldSettings{};
	MaxSummerMonth = DEFAULT_PEAK_SUMMER_MONTH;
	MaxWinterMonth = DEFAULT_PEAK_WINTER_MONTH;
	SummerHeightOffset = DEFAULT_SUMMER_SNOW_ALTITUDE;
	WinterHeightOffset = DEFAULT_WINTER_SNOW_ALTITUDE;
	snowingSpeed = 1.0f;
	meltingSpeed = 1.0f;
	mapMin = DEFAULT_MAP_MIN;
	mapMax = DEFAULT_MAP_MAX;
	UpdateMapTransform();
	mapTexture.clear();
	mainTexture.clear();
	alternateTexture.clear();
	mapTextureInput[0] = '\0';
	mainTextureInput[0] = '\0';
	alternateTextureInput[0] = '\0';
}

void SnowCover::UpdateMapTransform()
{
	if (!std::isfinite(mapMin.x) || !std::isfinite(mapMin.y)) {
		mapMin = DEFAULT_MAP_MIN;
	}
	if (!std::isfinite(mapMax.x) || !std::isfinite(mapMax.y)) {
		mapMax = DEFAULT_MAP_MAX;
	}
	float2 extent = mapMax - mapMin;
	if (extent.x == 0.0f) {
		extent.x = DEFAULT_MAP_MAX.x - DEFAULT_MAP_MIN.x;
	}
	if (extent.y == 0.0f) {
		extent.y = DEFAULT_MAP_MAX.y - DEFAULT_MAP_MIN.y;
	}
	wsettings.mapScale = float2(1.0) / extent;
	wsettings.mapOffset = -mapMin * wsettings.mapScale;
}

void SnowCover::SaveConfig()
{
	ValidateSettings();
	if (lastWorldspace.empty()) {
		status = T(TKEY("no_worldspace"), "No named worldspace is active.");
		return;
	}
	mapTexture = std::filesystem::path(mapTextureInput);
	mainTexture = std::filesystem::path(mainTextureInput);
	alternateTexture = std::filesystem::path(alternateTextureInput);
	json config = {
		{ "EnableSnowCover", wsettings.EnableSnowCover != 0 },
		{ "AffectGrassTint", wsettings.AffectGrassTint },
		{ "AffectTreeTint", wsettings.AffectTreeTint },
		{ "FoliageHeightOffset", wsettings.FoliageHeightOffset },
		{ "UVScale", wsettings.UVScale },
		{ "MaxSummerMonth", MaxSummerMonth },
		{ "MaxWinterMonth", MaxWinterMonth },
		{ "SummerHeightOffset", SummerHeightOffset },
		{ "WinterHeightOffset", WinterHeightOffset },
		{ "MapTexture", mapTexture.generic_string() },
		{ "MapZscale", wsettings.mapZscale },
		{ "BlendSmoothness", wsettings.BlendSmoothness },
		{ "WeatherFadeStart", wsettings.WeatherFadeStart },
		{ "WeatherFadeEnd", wsettings.WeatherFadeEnd },
		{ "ObjectFadeStart", wsettings.ObjectFadeStart },
		{ "ObjectFadeEnd", wsettings.ObjectFadeEnd },
		{ "ObjectFadeAmount", wsettings.ObjectFadeAmount },
		{ "ScreenSpaceScale", wsettings.ScreenSpaceScale },
		{ "LogMicrofacetDensity", wsettings.LogMicrofacetDensity },
		{ "MicrofacetRoughness", wsettings.MicrofacetRoughness },
		{ "DensityRandomization", wsettings.DensityRandomization },
		{ "MapMin", mapMin },
		{ "MapMax", mapMax },
		{ "MainTexture", mainTexture.generic_string() },
		{ "AltTexture", alternateTexture.generic_string() },
		{ "MainTint", wsettings.MainTint },
		{ "AltTint", wsettings.AltTint },
		{ "SnowingSpeed", snowingSpeed },
		{ "MeltingSpeed", meltingSpeed },
		{ "PeakMainAngle", wsettings.PeakMainAngle },
		{ "PeakAltAngle", wsettings.PeakAltAngle },
		{ "MinAngle", wsettings.MinAngle },
		{ "MaxAngle", wsettings.MaxAngle },
		{ "MainSpec", wsettings.MainSpec },
		{ "AltSpec", wsettings.AltSpec },
	};

	std::filesystem::path path;
	try {
		path = GetConfigPath(lastWorldspace);
		std::filesystem::create_directories(path.parent_path());
		if (!Util::FileHelpers::WriteJsonAtomically(path, config, 4, "Snow Cover")) {
			status = std::string(T(TKEY("save_failed"), "Could not save the worldspace config. See the log for details."));
			logger::error("[Snow Cover] Failed to write {}", path.generic_string());
			return;
		}
	} catch (const std::exception& e) {
		status = std::string(T(TKEY("save_failed"), "Could not save the worldspace config. See the log for details."));
		logger::error("[Snow Cover] Error saving {}: {}", path.generic_string(), e.what());
		return;
	}
	status = std::string(T(TKEY("saved"), "Worldspace config saved."));
}

void SnowCover::LoadWorldConfig(const json& config)
{
	wsettings.EnableSnowCover = config.value("EnableSnowCover", true);
	wsettings.AffectGrassTint = config.at("AffectGrassTint");
	wsettings.AffectTreeTint = config.at("AffectTreeTint");
	wsettings.FoliageHeightOffset = config.at("FoliageHeightOffset");
	wsettings.UVScale = config.at("UVScale");
	MaxSummerMonth = config.at("MaxSummerMonth");
	MaxWinterMonth = config.at("MaxWinterMonth");
	SummerHeightOffset = config.at("SummerHeightOffset");
	WinterHeightOffset = config.at("WinterHeightOffset");
	config.at("MapMin").get_to(mapMin);
	config.at("MapMax").get_to(mapMax);
	UpdateMapTransform();
	wsettings.mapZscale = config.at("MapZscale");
	wsettings.BlendSmoothness = config.at("BlendSmoothness");
	wsettings.WeatherFadeStart = config.value("WeatherFadeStart", DEFAULT_WEATHER_FADE_START);
	wsettings.WeatherFadeEnd = config.value("WeatherFadeEnd", DEFAULT_WEATHER_FADE_END);
	wsettings.ObjectFadeStart = config.value("ObjectFadeStart", DEFAULT_OBJECT_FADE_START);
	wsettings.ObjectFadeEnd = config.value("ObjectFadeEnd", DEFAULT_OBJECT_FADE_END);
	wsettings.ObjectFadeAmount = config.value("ObjectFadeAmount", DEFAULT_OBJECT_FADE_AMOUNT);
	wsettings.ScreenSpaceScale = config.at("ScreenSpaceScale");
	wsettings.LogMicrofacetDensity = config.at("LogMicrofacetDensity");
	wsettings.MicrofacetRoughness = config.at("MicrofacetRoughness");
	wsettings.DensityRandomization = config.at("DensityRandomization");
	config.at("MainTint").get_to(wsettings.MainTint);
	config.at("AltTint").get_to(wsettings.AltTint);
	snowingSpeed = config.at("SnowingSpeed");
	meltingSpeed = config.at("MeltingSpeed");
	wsettings.PeakMainAngle = config.at("PeakMainAngle");
	wsettings.PeakAltAngle = config.at("PeakAltAngle");
	wsettings.MinAngle = config.at("MinAngle");
	wsettings.MaxAngle = config.at("MaxAngle");
	wsettings.MainSpec = config.at("MainSpec");
	wsettings.AltSpec = config.at("AltSpec");
	mainTexture = config.value("MainTexture", std::string{});
	alternateTexture = config.value("AltTexture", std::string{});
	mapTexture = config.value("MapTexture", std::string{});
	strncpy_s(mainTextureInput, mainTexture.generic_string().c_str(), _TRUNCATE);
	strncpy_s(alternateTextureInput, alternateTexture.generic_string().c_str(), _TRUNCATE);
	strncpy_s(mapTextureInput, mapTexture.generic_string().c_str(), _TRUNCATE);
	ValidateSettings();
}

bool SnowCover::LoadTextures()
{
	const auto basePath = Util::PathHelpers::GetShadersPath() / "SnowCover";
	const auto dataPath = Util::PathHelpers::GetDataPath();
	constexpr std::array suffixes{ ".dds", "_n.dds", "_rmaos.dds" };
	constexpr std::array names{ "SnowAlbedo", "SnowNormal", "SnowRmaos", "IceAlbedo", "IceNormal", "IceRmaos" };
	for (size_t i = 0; i < suffixes.size(); ++i) {
		if (!mainTexture.empty()) {
			views[i] = LoadSnowTexture(Util::JoinRelativePath(dataPath, mainTexture).concat(suffixes[i]), dataPath, names[i]);
		}
		if (!views[i]) {
			views[i] = LoadSnowTexture(basePath / "default" / (std::string("main") + suffixes[i]), dataPath, names[i]);
		}
		if (!alternateTexture.empty()) {
			views[i + suffixes.size()] = LoadSnowTexture(Util::JoinRelativePath(dataPath, alternateTexture).concat(suffixes[i]), dataPath, names[i + suffixes.size()]);
		}
		if (!views[i + suffixes.size()]) {
			views[i + suffixes.size()] = views[i];
		}
	}
	if (!mapTexture.empty()) {
		const auto path = Util::JoinRelativePath(dataPath, mapTexture).concat(".dds");
		views.back() = LoadSnowTexture(path, dataPath, "SnowMap");
		if (views.back()) {
			Util::LoadR8HeightMapFromDDS(path, snowMap);
		}
	}
	if (!views.back()) {
		constexpr float neutralHeight = 0.5f;
		views.back() = Util::CreateConstantFloatTexture(globals::d3d::device, neutralHeight, "SnowCover::SnowMap");
	}
	return std::ranges::all_of(views, [](const auto& view) { return view != nullptr; });
}

void SnowCover::ReleaseTextures()
{
	texturesLoaded = false;
	landscapeGridDirty.store(true, std::memory_order_relaxed);
	perFrame.landscapeGrid = {};
	ID3D11ShaderResourceView* empty[std::tuple_size_v<decltype(views)>]{};
	if (globals::d3d::context) {
		globals::d3d::context->PSSetShaderResources(FIRST_SRV_SLOT, static_cast<uint32_t>(views.size()), empty);
		if (landscapeMaterials) {
			globals::d3d::context->PSSetShaderResources(LandscapeMaterialSlot, 1, empty);
		}
	}
	landscapeMaterials.reset();
	landscapeMaterialCount = 0;
	for (auto& view : views) {
		view = nullptr;
	}
	snowMap = {};
}

bool SnowCover::TryLoadTextures()
{
	try {
		texturesLoaded = LoadTextures();
	} catch (const std::exception& e) {
		logger::error("Snow Cover: {}: {}", lastWorldspace, e.what());
	}
	if (!texturesLoaded) {
		ReleaseTextures();
		status = T(TKEY("texture_failed"), "Required snow textures could not be loaded. See the log for details.");
	}
	return texturesLoaded;
}

void SnowCover::Reload()
{
	const std::string_view current = Util::GetCurrentWorldspaceEditorID();
	if (current == lastWorldspace) {
		return;
	}
	lastWorldspace = current;
	ResetWorldConfig();
	ReleaseTextures();
	trackedFires.clear();
	fireBaseCache.clear();
	buildingBaseCache.clear();
	fireSources.clear();
	fireTracking.store(false, std::memory_order_relaxed);
	fireMeltSnap = true;
	if (current.empty()) {
		status = T(TKEY("no_worldspace"), "No named worldspace is active.");
		return;
	}
	try {
		const auto path = GetConfigPath(current);
		std::ifstream file(path);
		if (!file) {
			status = T(TKEY("no_config"), "No snow config exists for this worldspace.");
			return;
		}
		LoadWorldConfig(json::parse(file));
		if (!TryLoadTextures()) {
			return;
		}
		status = T(TKEY("loaded"), "Worldspace config loaded.");
	} catch (const std::exception& e) {
		wsettings.EnableSnowCover = false;
		status = T(TKEY("config_failed"), "Could not load the snow config. See the log for details.");
		logger::error("Snow Cover: {}: {}", current, e.what());
	}
}

void SnowCover::ValidateSettings()
{
	settings.Enable = settings.Enable != 0;
	settings.EnableExpensiveFoliage = settings.EnableExpensiveFoliage != 0;
	settings.AffectHavok = settings.AffectHavok != 0;
	settings.AffectFloraTint = settings.AffectFloraTint != 0;
	settings.SnowHeightOffset = Util::ClampFinite(settings.SnowHeightOffset, 0.0f, -MaxHeightOffset, MaxHeightOffset);
	settings.RooftopSnow = Util::ClampFinite(settings.RooftopSnow, DEFAULT_ROOFTOP_SNOW, 0.0f, MaxHeightOffset);
	settings.RooftopHeight = Util::ClampFinite(settings.RooftopHeight, DEFAULT_ROOFTOP_HEIGHT, 32.0f, 1024.0f);
	settings.RooftopExposure = Util::ClampFinite(settings.RooftopExposure, DEFAULT_ROOFTOP_EXPOSURE, 0.0f, 0.95f);
	fireMeltSettings.RadiusScale = Util::ClampFinite(fireMeltSettings.RadiusScale, 4.0f, 1.0f, 16.0f);
	fireMeltSettings.Strength = Util::ClampFinite(fireMeltSettings.Strength, 1.0f, 0.0f, 1.0f);
	MaxSummerMonth = std::min(MaxSummerMonth, 11u);
	MaxWinterMonth = std::min(MaxWinterMonth, 11u);
	SummerHeightOffset = Util::ClampFinite(SummerHeightOffset, DEFAULT_SUMMER_SNOW_ALTITUDE, -MaxHeightOffset, MaxHeightOffset);
	WinterHeightOffset = Util::ClampFinite(WinterHeightOffset, DEFAULT_WINTER_SNOW_ALTITUDE, -MaxHeightOffset, MaxHeightOffset);
	snowingSpeed = Util::ClampFinite(snowingSpeed, 1.0f, 0.01f, 10.0f);
	meltingSpeed = Util::ClampFinite(meltingSpeed, 1.0f, 0.01f, 10.0f);
	wsettings.BlendSmoothness = Util::ClampFinite(wsettings.BlendSmoothness, DEFAULT_BLEND_SMOOTHNESS, 1.0f, 10000.0f);
	wsettings.MinAngle = Util::ClampFinite(wsettings.MinAngle, DEFAULT_MIN_ANGLE, 0.0f, 1.0f - MinAngleRange);
	wsettings.MaxAngle = Util::ClampFinite(wsettings.MaxAngle, std::clamp(DEFAULT_MAX_ANGLE, wsettings.MinAngle + MinAngleRange, 1.0f), wsettings.MinAngle + MinAngleRange, 1.0f);
	wsettings.PeakMainAngle = Util::ClampFinite(wsettings.PeakMainAngle, DEFAULT_PEAK_MAIN_ANGLE, 0.0f, 1.0f);
	wsettings.PeakAltAngle = Util::ClampFinite(wsettings.PeakAltAngle, DEFAULT_PEAK_ALT_ANGLE, 0.0f, 1.0f);
	wsettings.UVScale = Util::ClampFinite(wsettings.UVScale, DEFAULT_UV_SCALE, 0.01f, 10.0f);
	wsettings.WeatherFadeStart = Util::ClampFinite(wsettings.WeatherFadeStart, DEFAULT_WEATHER_FADE_START, 0.0f, 200000.0f);
	wsettings.WeatherFadeEnd = Util::ClampFinite(wsettings.WeatherFadeEnd, std::clamp(DEFAULT_WEATHER_FADE_END, wsettings.WeatherFadeStart + 1.0f, 300000.0f), wsettings.WeatherFadeStart + 1.0f, 300000.0f);
	wsettings.ObjectFadeStart = Util::ClampFinite(wsettings.ObjectFadeStart, DEFAULT_OBJECT_FADE_START, 0.0f, 40000.0f);
	wsettings.ObjectFadeEnd = Util::ClampFinite(wsettings.ObjectFadeEnd, std::clamp(DEFAULT_OBJECT_FADE_END, wsettings.ObjectFadeStart + 1.0f, 40001.0f), wsettings.ObjectFadeStart + 1.0f, 40001.0f);
	wsettings.ObjectFadeAmount = Util::ClampFinite(wsettings.ObjectFadeAmount, DEFAULT_OBJECT_FADE_AMOUNT, 0.0f, 1.0f);
	wsettings.MainSpec = Util::ClampFinite(wsettings.MainSpec, DEFAULT_MAIN_SPEC, 0.0f, 1.0f);
	wsettings.AltSpec = Util::ClampFinite(wsettings.AltSpec, DEFAULT_ALT_SPEC, 0.0f, 1.0f);
	wsettings.FoliageHeightOffset = Util::ClampFinite(wsettings.FoliageHeightOffset, DEFAULT_FOLIAGE_EFFECT_OFFSET, -MaxHeightOffset, MaxHeightOffset);
	wsettings.mapZscale = Util::ClampFinite(wsettings.mapZscale, DEFAULT_MAP_ZSCALE, 0.1f, 1000000.0f);
	wsettings.ScreenSpaceScale = Util::ClampFinite(wsettings.ScreenSpaceScale, DEFAULT_GLINT_1, 1.0f, 3.0f);
	wsettings.LogMicrofacetDensity = Util::ClampFinite(wsettings.LogMicrofacetDensity, DEFAULT_GLINT_2, 0.0f, 40.0f);
	wsettings.MicrofacetRoughness = Util::ClampFinite(wsettings.MicrofacetRoughness, DEFAULT_GLINT_3, 0.001f, 1.0f);
	wsettings.DensityRandomization = Util::ClampFinite(wsettings.DensityRandomization, DEFAULT_GLINT_4, 0.001f, 5.0f);
	for (auto* tint : { &wsettings.MainTint, &wsettings.AltTint }) {
		tint->x = Util::ClampFinite(tint->x, 1.0f, 0.0f, 1.0f);
		tint->y = Util::ClampFinite(tint->y, 1.0f, 0.0f, 1.0f);
		tint->z = Util::ClampFinite(tint->z, 1.0f, 0.0f, 1.0f);
		tint->w = Util::ClampFinite(tint->w, 1.0f, 0.0f, 1.0f);
	}
}

void SnowCover::Prepass()
{
	BindSnow();
	ice.Prepass();
}

void SnowCover::BindSnow()
{
	if (loaded && active.load(std::memory_order_relaxed) && wsettings.EnableSnowCover && texturesLoaded) {
		ID3D11ShaderResourceView* srvs[std::tuple_size_v<decltype(views)>]{};
		for (size_t i = 0; i < views.size(); ++i) {
			srvs[i] = views[i].get();
		}
		globals::d3d::context->PSSetShaderResources(FIRST_SRV_SLOT, (uint)views.size(), srvs);
		if (perFrame.landscapeGrid.mode == LandscapeMaterialMode::Mixed) {
			auto* materials = landscapeMaterials->SRV();
			globals::d3d::context->PSSetShaderResources(LandscapeMaterialSlot, 1, &materials);
		}
	}
}

void SnowCover::LoadSettings(json& o_json)
{
	settings = o_json;
	const FireMeltSettings defaults{};
	fireMeltSettings.Enabled = o_json.value("FireMeltEnabled", defaults.Enabled);
	fireMeltSettings.RadiusScale = o_json.value("FireMeltRadiusScale", defaults.RadiusScale);
	fireMeltSettings.Strength = o_json.value("FireMeltStrength", defaults.Strength);
	survivalEnabled = o_json.value("SurvivalEnabled", true);
	ice.LoadSettings(o_json.value("Ice", json::object()));
	ValidateSettings();
	if (!resourcesReady) {
		active.store(settings.Enable != 0, std::memory_order_relaxed);
	}
}

void SnowCover::SaveSettings(json& o_json)
{
	o_json = settings;
	o_json["FireMeltEnabled"] = fireMeltSettings.Enabled;
	o_json["FireMeltRadiusScale"] = fireMeltSettings.RadiusScale;
	o_json["FireMeltStrength"] = fireMeltSettings.Strength;
	o_json["SurvivalEnabled"] = survivalEnabled;
	ice.SaveSettings(o_json["Ice"]);
}

void SnowCover::RestoreDefaultSettings()
{
	settings = {};
	fireMeltSettings = {};
	survivalEnabled = true;
	SummerHeightOffset = DEFAULT_SUMMER_SNOW_ALTITUDE;
	WinterHeightOffset = DEFAULT_WINTER_SNOW_ALTITUDE;
	ice.RestoreDefaultSettings();
	if (!resourcesReady) {
		active.store(false, std::memory_order_relaxed);
	}
}

void SnowCover::QueueFireSource(RE::TESObjectREFR* a_ref)
{
	if (!fireTracking.load(std::memory_order_relaxed) || !Util::IsPlacedFireCandidate(a_ref->GetBaseObject())) {
		return;
	}
	RE::BSSpinLockGuard locker(fireQueueLock);
	fireQueue.push_back(a_ref->GetFormID());
}

void SnowCover::SeedFireSources()
{
	if (auto* tes = globals::game::tes) {
		tes->ForEachReference(std::bind_front(&SnowCover::SeedFireSource, this));
	}
}

RE::BSContainer::ForEachResult SnowCover::SeedFireSource(RE::TESObjectREFR* a_ref)
{
	if (a_ref && Util::IsPlacedFireCandidate(a_ref->GetBaseObject())) {
		AddFireSource(a_ref);
	}
	return RE::BSContainer::ForEachResult::kContinue;
}

void SnowCover::DrainFireQueue()
{
	{
		RE::BSSpinLockGuard locker(fireQueueLock);
		fireDrain.swap(fireQueue);
	}
	for (const auto id : fireDrain) {
		if (auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(id)) {
			AddFireSource(ref);
		}
	}
	fireDrain.clear();
}

void SnowCover::AddFireSource(RE::TESObjectREFR* a_ref)
{
	auto* base = a_ref->GetBaseObject();
	auto* root = a_ref->Get3D();
	if (a_ref->IsDeleted() || !base || !root) {
		return;
	}
	auto cached = fireBaseCache.find(base->GetFormID());
	if (cached == fireBaseCache.end()) {
		const float* radius = nullptr;
		const auto* model = base->As<RE::TESModel>();
		if (model && model->GetModel()) {
			const auto found = fireModels.find(GetFireModelKey(model->GetModel()));
			if (found != fireModels.end()) {
				radius = &found->second;
			}
		}
		cached = fireBaseCache.emplace(base->GetFormID(), radius).first;
	}
	if (!cached->second) {
		return;
	}
	const auto& bounds = base->boundData;
	const RE::NiPoint3 center{ (bounds.boundMin.x + bounds.boundMax.x) * 0.5f, (bounds.boundMin.y + bounds.boundMax.y) * 0.5f, (bounds.boundMin.z + bounds.boundMax.z) * 0.5f };
	FireSource source{ a_ref->GetHandle(), a_ref->GetFormID(), root, center, cached->second };
	for (auto& existing : fireSources) {
		if (existing.refID == source.refID) {
			existing = std::move(source);
			return;
		}
	}
	fireSources.push_back(std::move(source));
}

void SnowCover::UpdateFireSources()
{
	ZoneScopedN("SnowCover::UpdateFireSources");
	for (auto& fire : trackedFires) {
		fire.seen = false;
	}
	fireClusters.clear();
	auto* player = globals::game::player;
	if (!player) {
		return;
	}
	const auto eye = player->GetPosition();
	size_t kept = 0;
	for (size_t i = 0; i < fireSources.size(); ++i) {
		const auto ref = fireSources[i].handle.get();
		if (!ref || ref->IsDeleted() || ref->Get3D() != fireSources[i].root) {
			continue;
		}
		if (kept != i) {
			fireSources[kept] = std::move(fireSources[i]);
		}
		const auto& source = fireSources[kept];
		++kept;
		if (ref->IsDisabled()) {
			continue;
		}
		const auto& world = source.root->world;
		const auto center = world * source.center;
		const float distanceSq = center.GetSquaredDistance(eye);
		if (distanceSq > FIRE_MELT_MAX_DISTANCE * FIRE_MELT_MAX_DISTANCE) {
			continue;
		}
		fireClusters.push_back({ source.refID, RE::NiBound{ center, *source.radius * world.scale }, distanceSq });
	}
	fireSources.erase(fireSources.begin() + kept, fireSources.end());

	const size_t keep = std::min<size_t>(fireClusters.size(), MAX_TRACKED_FIRES);
	std::partial_sort(fireClusters.begin(), fireClusters.begin() + keep, fireClusters.end(), IsCloserCluster);

	for (size_t i = 0; i < keep; ++i) {
		const auto& cluster = fireClusters[i];
		const float radius = std::clamp(cluster.bound.radius, FIRE_MELT_MIN_RADIUS, FIRE_MELT_MAX_RADIUS);
		auto* fire = FindTrackedFire(trackedFires, cluster.refID);
		if (!fire) {
			trackedFires.push_back({ cluster.refID, cluster.bound.center, radius, fireMeltSnap ? 1.0f : 0.0f, true });
			continue;
		}
		fire->seen = true;
		fire->center = cluster.bound.center;
		fire->radius = radius;
	}
}

void SnowCover::UpdateFireMelt()
{
	if (!perFrame.wsettings.EnableSnowCover || !fireMeltSettings.Enabled || fireMeltSettings.Strength <= 0.0f || globals::state->isLoadingMenuOpen) {
		fireTracking.store(false, std::memory_order_relaxed);
		fireSources.clear();
		trackedFires.clear();
		fireMeltSnap = true;
		UploadFireMelt();
		return;
	}
	if (!fireTracking.exchange(true, std::memory_order_relaxed)) {
		SeedFireSources();
	}
	DrainFireQueue();

	UpdateFireSources();

	const float dt = std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, MaxFrameSeconds);
	const float fadeStep = dt / FIRE_MELT_FADE_TIME;
	for (auto& fire : trackedFires) {
		if (fire.seen) {
			fire.strength = std::min(fire.strength + fadeStep, 1.0f);
		} else {
			fire.strength = std::max(fire.strength - fadeStep, 0.0f);
		}
	}
	std::erase_if(trackedFires, IsFadedFire);
	fireMeltSnap = false;
	UploadFireMelt();
}

void SnowCover::UploadFireMelt()
{
	auto& fireMelt = perFrame.fireMelt;
	fireMelt.Count = 0;
	fireMelt.Strength = fireMeltSettings.Strength;
	fireMelt.RadiusScale = fireMeltSettings.RadiusScale;
	auto* player = globals::game::player;
	if (trackedFires.empty() || !player) {
		return;
	}

	const auto eye = player->GetPosition();
	fireOrder.clear();
	for (uint32_t i = 0; i < trackedFires.size(); ++i) {
		if (trackedFires[i].strength > 0.0f) {
			fireOrder.emplace_back(eye.GetDistance(trackedFires[i].center), i);
		}
	}
	const size_t ranked = std::min<size_t>(fireOrder.size(), MAX_FIRE_MELT_SOURCES + 1);
	std::partial_sort(fireOrder.begin(), fireOrder.begin() + ranked, fireOrder.end());

	const float slotCutoff = fireOrder.size() > MAX_FIRE_MELT_SOURCES ? fireOrder[MAX_FIRE_MELT_SOURCES].first : std::numeric_limits<float>::max();
	for (size_t i = 0; i < std::min<size_t>(ranked, MAX_FIRE_MELT_SOURCES); ++i) {
		const auto [distance, index] = fireOrder[i];
		const auto& fire = trackedFires[index];
		const float weight = fire.strength * std::clamp((FIRE_MELT_MAX_DISTANCE - distance) / FIRE_MELT_DISTANCE_FADE, 0.0f, 1.0f) * std::clamp((slotCutoff - distance) / FIRE_MELT_SLOT_FADE, 0.0f, 1.0f);
		const float radius = fire.radius * weight;
		if (radius >= 1.0f) {
			fireMelt.Spheres[fireMelt.Count++] = float4{ fire.center.x, fire.center.y, fire.center.z, radius };
		}
	}
}

void SnowCover::UpdatePassFlags(const RE::BSRenderPass* pass)
{
	auto& descriptor = globals::state->permutationData.ExtraShaderDescriptor;
	descriptor &= ~SnowPassMask;
	if (!active.load(std::memory_order_relaxed) || !wsettings.EnableSnowCover || !texturesLoaded || !pass || !pass->geometry) {
		return;
	}
	uint32_t flags = 0;
	auto* reference = pass->geometry->GetUserData();
	const char* name = pass->geometry->name.data();
	const bool actor = reference && reference->IsActor();
	const bool movable = reference && reference->CanBeMoved();
	const bool animated = pass->geometry->HasAnimation() || (reference && reference->GetBaseObject() && reference->GetBaseObject()->IsBoundAnimObject());
	if (actor || blacklist.contains(name) || ((animated || movable) && !whitelist.contains(name) && !(settings.AffectHavok && movable))) {
		flags |= static_cast<uint32_t>(State::ExtraShaderDescriptors::NoSnow);
	}
	if (!settings.AffectFloraTint && Util::IsHarvestableFlora(reference)) {
		flags |= static_cast<uint32_t>(State::ExtraShaderDescriptors::NoFoliageTint);
	}
	if (settings.RooftopSnow > 0.0f && IsBuilding(reference)) {
		flags |= static_cast<uint32_t>(State::ExtraShaderDescriptors::SnowRooftop);
	}
	if (!reference && Util::IsObjectLODTree(name, pass->shaderProperty)) {
		flags |= static_cast<uint32_t>(State::ExtraShaderDescriptors::SnowLODTree);
	}
	if (IsSnowFree(pass, flags)) {
		flags |= static_cast<uint32_t>(State::ExtraShaderDescriptors::SnowInactive);
	}
	descriptor |= flags;
}

bool SnowCover::IsBuilding(RE::TESObjectREFR* reference)
{
	auto* base = reference ? reference->GetBaseObject() : nullptr;
	if (!base || (base->GetFormType() != RE::FormType::Static && base->GetFormType() != RE::FormType::MovableStatic)) {
		return false;
	}
	if (const auto found = buildingBaseCache.find(base->GetFormID()); found != buildingBaseCache.end()) {
		return found->second;
	}
	const bool building = Util::IsArchitecturalModel(base->As<RE::TESModel>());
	buildingBaseCache.emplace(base->GetFormID(), building);
	return building;
}

bool SnowCover::IsSkipped() const
{
	return !active.load(std::memory_order_relaxed) || !perFrame.wsettings.EnableSnowCover || (globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::SnowInactive)) != 0;
}

bool SnowCover::IsSnowFree(const RE::BSRenderPass* pass, uint32_t flags) const
{
	using Material = RE::BSShaderMaterial::Feature;
	const auto* property = pass->shaderProperty;
	const auto* material = property ? property->material : nullptr;
	if (!material || perFrame.TimeSnowing > 0.0f) {
		return false;
	}
	const auto feature = material->GetFeature();
	if (feature == Material::kMultiTexLand || feature == Material::kMultiTexLandLODBlend || feature == Material::kLODLand || feature == Material::kLODLandNoise) {
		return false;
	}
	const bool tree = feature == Material::kTreeAnim || (flags & static_cast<uint32_t>(State::ExtraShaderDescriptors::SnowLODTree)) != 0;
	if (!tree && (flags & static_cast<uint32_t>(State::ExtraShaderDescriptors::NoSnow)) != 0) {
		return true;
	}
	float displacement = 0.5f;
	if (property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexLighting) && IsMaterialOfType<BSLightingShaderMaterialPBR>(material)) {
		displacement = 0.5f * std::max(0.0f, static_cast<const BSLightingShaderMaterialPBR*>(material)->GetDisplacementScale());
	}
	const auto& bound = pass->geometry->worldBound;
	const float radius = std::max(bound.radius, 0.0f);
	const float rooftop = (flags & static_cast<uint32_t>(State::ExtraShaderDescriptors::SnowRooftop)) != 0 ? settings.RooftopSnow : 0.0f;
	const auto environment = GetSnowEnvironment(bound.center.x - radius, bound.center.y - radius, bound.center.x + radius, bound.center.y + radius, bound.center.z + radius + rooftop);
	if (!environment || !(*environment + DisplacementInfluence * displacement < 0.0f)) {
		return false;
	}
	return !tree || !wsettings.AffectTreeTint || *environment < wsettings.FoliageHeightOffset / FoliageTransitionWidth;
}

std::optional<float> SnowCover::GetSnowEnvironment(float a_minX, float a_minY, float a_maxX, float a_maxY, float a_top) const
{
	const auto mapMaximum = snowMap.Maximum(a_minX * wsettings.mapScale.x + wsettings.mapOffset.x, a_minY * wsettings.mapScale.y + wsettings.mapOffset.y, a_maxX * wsettings.mapScale.x + wsettings.mapOffset.x, a_maxY * wsettings.mapScale.y + wsettings.mapOffset.y);
	if (!mapMaximum) {
		return std::nullopt;
	}
	return (a_top + SnowBoundsPadding - settings.SnowHeightOffset + (*mapMaximum + MapFilterPadding - 0.5f) * wsettings.mapZscale + perFrame.SeasonalAltitude) / wsettings.BlendSmoothness;
}

void SnowCover::UpdateGrassPassFlags(const float* a_lo, const float* a_hi, float a_padding)
{
	auto& descriptor = globals::state->permutationData.ExtraShaderDescriptor;
	descriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::SnowInactive);
	if (!active.load(std::memory_order_relaxed) || !wsettings.EnableSnowCover || !texturesLoaded || perFrame.TimeSnowing > 0.0f || a_lo[0] > a_hi[0]) {
		return;
	}
	const auto environment = GetSnowEnvironment(a_lo[0] - a_padding, a_lo[1] - a_padding, a_hi[0] + a_padding, a_hi[1] + a_padding, a_hi[2] + a_padding);
	if (!environment || !(*environment < 0.0f)) {
		return;
	}
	if (wsettings.AffectGrassTint && !(*environment < wsettings.FoliageHeightOffset / FoliageTransitionWidth)) {
		return;
	}
	descriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::SnowInactive);
}

void SnowCover::DataLoaded()
{
	ice.DataLoaded();
	if (auto* events = RE::ScriptEventSourceHolder::GetSingleton()) {
		events->AddEventSink<RE::TESCellFullyLoadedEvent>(this);
	}
	if (survivalGlobal) {
		return;
	}
	auto* handler = RE::TESDataHandler::GetSingleton();
	if (!handler) {
		return;
	}
	auto* spell = handler->LookupForm<RE::SpellItem>(SurvivalRegionSpell, SurvivalPlugin);
	auto* warm = handler->LookupForm<RE::EffectSetting>(SurvivalWarmArea, SurvivalPlugin);
	auto* cool = handler->LookupForm<RE::EffectSetting>(SurvivalCoolArea, SurvivalPlugin);
	auto* freezing = handler->LookupForm<RE::EffectSetting>(SurvivalFreezingArea, SurvivalPlugin);
	if (!spell || !warm || !cool || !freezing) {
		return;
	}
	RE::Effect* warmEffect = nullptr;
	RE::Effect* coolEffect = nullptr;
	RE::Effect* freezingEffect = nullptr;
	for (auto* effect : spell->effects) {
		if (!effect || !effect->conditions.head) {
			continue;
		}
		if (effect->baseEffect == warm) {
			warmEffect = effect;
		} else if (effect->baseEffect == cool) {
			coolEffect = effect;
		} else if (effect->baseEffect == freezing) {
			freezingEffect = effect;
		}
	}
	if (!warmEffect || !coolEffect || !freezingEffect) {
		return;
	}
	survivalGlobal = RE::IFormFactory::Create<RE::TESGlobal>();
	if (!survivalGlobal) {
		return;
	}
	survivalGlobal->type = RE::TESGlobal::Type::kFloat;
	survivalGlobal->value = 0.0f;
	PrependSurvivalCondition(warmEffect, survivalGlobal, RE::CONDITION_ITEM_DATA::OpCode::kLessThan, false);
	PrependSurvivalCondition(coolEffect, survivalGlobal, RE::CONDITION_ITEM_DATA::OpCode::kLessThan, false);
	PrependSurvivalCondition(freezingEffect, survivalGlobal, RE::CONDITION_ITEM_DATA::OpCode::kGreaterThanOrEqualTo, true);
}

float SnowCover::SnowAmountAt(const RE::NiPoint3& a_position) const
{
	if (!perFrame.wsettings.EnableSnowCover) {
		return 0.0f;
	}
	const float map = snowMap.Sample(a_position.x * wsettings.mapScale.x + wsettings.mapOffset.x, a_position.y * wsettings.mapScale.y + wsettings.mapOffset.y);
	const float environment = (a_position.z - settings.SnowHeightOffset + (map - 0.5f) * wsettings.mapZscale + perFrame.SeasonalAltitude) / wsettings.BlendSmoothness;
	const float weather = timeSnowing;
	return std::clamp(std::max(environment, weather), 0.0f, 1.0f);
}

std::optional<float> SnowCover::SeasonalSnowAt(const RE::NiPoint3& a_position) const
{
	if (!loaded || !active.load(std::memory_order_relaxed) || !perFrame.wsettings.EnableSnowCover) {
		return std::nullopt;
	}
	const float map = snowMap.Sample(a_position.x * wsettings.mapScale.x + wsettings.mapOffset.x, a_position.y * wsettings.mapScale.y + wsettings.mapOffset.y);
	return std::clamp((a_position.z - settings.SnowHeightOffset + (map - 0.5f) * wsettings.mapZscale + perFrame.SeasonalAltitude) / wsettings.BlendSmoothness, 0.0f, 1.0f);
}

std::optional<float> SnowCover::SummerSnowAt(const RE::NiPoint3& a_position) const
{
	if (!loaded || !active.load(std::memory_order_relaxed) || !perFrame.wsettings.EnableSnowCover) {
		return std::nullopt;
	}
	const float map = snowMap.Sample(a_position.x * wsettings.mapScale.x + wsettings.mapOffset.x, a_position.y * wsettings.mapScale.y + wsettings.mapOffset.y);
	const float altitude = SnowCoverMath::SeasonalAltitude(static_cast<float>(MaxSummerMonth), MaxSummerMonth, MaxWinterMonth, SummerHeightOffset, WinterHeightOffset);
	return std::clamp((a_position.z - settings.SnowHeightOffset + (map - 0.5f) * wsettings.mapZscale + altitude) / wsettings.BlendSmoothness, 0.0f, 1.0f);
}

std::optional<float> SnowCover::SeasonalSnowMaximum(float a_minX, float a_minY, float a_maxX, float a_maxY, float a_z) const
{
	if (!loaded || !active.load(std::memory_order_relaxed) || !perFrame.wsettings.EnableSnowCover) {
		return std::nullopt;
	}
	return GetSnowEnvironment(a_minX, a_minY, a_maxX, a_maxY, a_z);
}

bool SnowCover::IsPeakWinter() const
{
	const auto month = static_cast<uint>(perFrame.Month) % 12u;
	return month == MaxWinterMonth || month == (MaxWinterMonth + 11u) % 12u;
}

float SnowCover::IceAltitude() const
{
	const float winter = SnowCoverMath::IsIceSeason(perFrame.Month, MaxWinterMonth) ? 1.0f : 0.0f;
	return -std::lerp(SummerHeightOffset, WinterHeightOffset, winter);
}

std::optional<float> SnowCover::IceSnowAt(const RE::NiPoint3& a_position) const
{
	if (!loaded || !active.load(std::memory_order_relaxed) || !perFrame.wsettings.EnableSnowCover) {
		return std::nullopt;
	}
	const float map = snowMap.Sample(a_position.x * wsettings.mapScale.x + wsettings.mapOffset.x, a_position.y * wsettings.mapScale.y + wsettings.mapOffset.y);
	return std::clamp((a_position.z - settings.SnowHeightOffset + (map - 0.5f) * wsettings.mapZscale + IceAltitude()) / wsettings.BlendSmoothness, 0.0f, 1.0f);
}

std::optional<float> SnowCover::IceSnowMaximum(float a_minX, float a_minY, float a_maxX, float a_maxY, float a_z) const
{
	const auto maximum = SeasonalSnowMaximum(a_minX, a_minY, a_maxX, a_maxY, a_z);
	if (!maximum) {
		return std::nullopt;
	}
	return *maximum + (IceAltitude() - perFrame.SeasonalAltitude) / wsettings.BlendSmoothness;
}

void SnowCover::UpdateSurvival()
{
	float amount = 0.0f;
	const auto* player = globals::game::player;
	if (survivalEnabled && survivalGlobal && player && !Util::IsInterior()) {
		amount = SnowAmountAt(player->GetPosition());
	}
	survivalSnowAmount = amount;
	if (amount <= SurvivalSnowOff) {
		survivalSnowy = false;
	} else if (amount >= SurvivalSnowOn) {
		survivalSnowy = true;
	}
	if (survivalGlobal) {
		survivalGlobal->value = survivalSnowy ? 1.0f : 0.0f;
	}
}
