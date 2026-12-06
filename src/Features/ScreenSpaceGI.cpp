#include "ScreenSpaceGI.h"

#include <DirectXTex.h>

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Deferred.h"
#include "DynamicCubemaps.h"
#include "Effects11.h"
#include "Effects11/SettingManager.h"
#include "I18n/I18n.h"
#include "IBL.h"
#include "Skylighting.h"
#include "State.h"
#include "TerrainBlending.h"
#include "Upscaling.h"
#include "Util.h"
#include "Utils/DebugSection.h"
#include "Utils/Serialize.h"

#define I18N_KEY_PREFIX "feature.screen_space_gi."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ScreenSpaceGI::Settings,
	Enabled,
	EnableGI,
	EnableVanillaSSAO,
	NumSteps,
	SliceCount,
	HalfRes,
	QuarterRes,
	Thickness,
	AOPower,
	GIStrength,
	ILSaturation,
	EnableMultiBounce,
	UseDynamicCubemapsAsFallback,
	DiffuseCubemapMult,
	ProbeGI,
	ProbeSlices,
	ProbeHistoryFrames,
	E11AOScale,
	E11ILScale,
	E11ILSaturation)

////////////////////////////////////////////////////////////////////////////////////

void ScreenSpaceGI::RestoreDefaultSettings()
{
	settings = {};
	userSettings = settings;
	appliedE11Overlay = GetE11Overlay();
	if (appliedE11Overlay.active) {
		settings.Enabled = appliedE11Overlay.enabled;
		settings.EnableGI = appliedE11Overlay.indirectLighting;
		settings.AOPower = appliedE11Overlay.aoPower;
		settings.GIStrength = appliedE11Overlay.giStrength;
	}
	recompileFlag = true;
	resetHistory = true;
	outputReady = false;
	hasMultiBounceHistory = false;
}

void ScreenSpaceGI::DrawSettings()
{
	static bool showAdvanced;
	const auto syncUserSettings = SKSE::stl::scope_exit([this]() noexcept {
		Settings edited = settings;
		if (appliedE11Overlay.active) {
			edited.Enabled = userSettings.Enabled;
			edited.EnableGI = userSettings.EnableGI;
			edited.AOPower = userSettings.AOPower;
			edited.GIStrength = userSettings.GIStrength;
		}
		userSettings = edited;
	});

	if (!ShadersOK())
		Util::Text::Error("%s", T(TKEY("compute_shaders_failed_to_compile"), "Compute shaders failed to compile!"));

	///////////////////////////////
	ImGui::SeparatorText(T(TKEY("toggles"), "Toggles"));

	ImGui::Checkbox(T(TKEY("show_advanced_options"), "Show Advanced Options"), &showAdvanced);

	const bool e11Managed = appliedE11Overlay.active;
	if (e11Managed)
		Util::Text::WrappedInfo("%s", T(TKEY("e11_managed"), "The active Effects 11 preset drives SSGI: its Ambient Occlusion and Indirect Lighting settings set Enabled, Indirect Lighting, AO Power and IL Brightness. Hand SSGI back on its scene page to use your own values."));

	if (ImGui::BeginTable("Toggles", 3)) {
		ImGui::TableNextColumn();
		{
			auto enabledGuard = Util::DisableGuard(e11Managed);
			if (ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled)) {
				resetHistory = true;
				hasMultiBounceHistory = false;
			}
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Enable Screen Space Global Illumination. When disabled, all other settings are ignored."));
		}

		ImGui::TableNextColumn();
		{
			auto ilToggleGuard = Util::DisableGuard(!settings.Enabled || e11Managed);
			if (ImGui::Checkbox(T(TKEY("indirect_lighting"), "Indirect Lighting (IL)"), &settings.EnableGI)) {
				recompileFlag = true;
				resetHistory = true;
				hasMultiBounceHistory = false;
			}
		}
		ImGui::TableNextColumn();
		{
			ImGui::Checkbox(T(TKEY("vanilla_ssao"), "Vanilla SSAO"), &settings.EnableVanillaSSAO);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("vanilla_ssao_tooltip"), "Enable Skyrim's built-in SSAO. Usually disabled when using SSGI to avoid double-darkening."));
			}
		}

		ImGui::EndTable();
	}

	///////////////////////////////
	ImGui::SeparatorText(T(TKEY("quality_performance"), "Quality/Performance"));

	{
		auto qualityGuard = Util::DisableGuard(!settings.Enabled);

		int resolutionMode = settings.QuarterRes ? 2 : (settings.HalfRes ? 1 : 0);
		bool resolutionChanged = false;
		if (!SceneWidgetInterceptor::IsArmed() && ImGui::BeginTable("SSGI Resolution", 3)) {
			ImGui::TableNextColumn();
			resolutionChanged |= ImGui::RadioButton(T(TKEY("full_resolution"), "Full Resolution"), &resolutionMode, 0);

			ImGui::TableNextColumn();
			{
				resolutionChanged |= ImGui::RadioButton(T(TKEY("half_resolution"), "1/2 Resolution"), &resolutionMode, 1);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("half_resolution_probe_tooltip"), "Trace the near field in half the columns in a checkerboard pattern. The probe resolve rebuilds the missing pixels."));
				}
			}

			ImGui::TableNextColumn();
			{
				resolutionChanged |= ImGui::RadioButton(T(TKEY("quarter_resolution"), "1/4 Resolution"), &resolutionMode, 2);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("quarter_resolution_probe_tooltip"), "Trace the near field in one pixel per 2x2 block with a rotating pattern. The probe resolve rebuilds the missing pixels."));
				}
			}

			ImGui::EndTable();
		}
		if (resolutionChanged) {
			settings.HalfRes = resolutionMode == 1;
			settings.QuarterRes = resolutionMode == 2;
			recompileFlag = true;
			resetHistory = true;
			hasMultiBounceHistory = false;
		}

		if (ImGui::SliderInt(T(TKEY("slices_per_pixel"), "Slices Per Pixel"), (int*)&settings.SliceCount, 1, 4, "%d", ImGuiSliderFlags_AlwaysClamp)) {
			recompileFlag = true;
			resetHistory = true;
			hasMultiBounceHistory = false;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("slices_per_pixel_tooltip"), "Directions traced per pixel each frame. 2 roughly halves the noise in indirect light and ambient occlusion at about twice the trace cost."));
		}

		if (showAdvanced) {
			if (ImGui::SliderInt(T(TKEY("steps_per_slice"), "Steps Per Slice"), (int*)&settings.NumSteps, 1, 32, "%d", ImGuiSliderFlags_AlwaysClamp)) {
				resetHistory = true;
				hasMultiBounceHistory = false;
			}
		}
	}

	///////////////////////////////
	ImGui::SeparatorText(T(TKEY("visual"), "Visual"));

	{
		auto visualGuard = Util::DisableGuard(!settings.Enabled);

		{
			auto aoGuard = Util::DisableGuard(e11Managed);
			if (ImGui::SliderFloat(T(TKEY("ao_power"), "AO Power"), &settings.AOPower, 0.f, 6.f, "%.2f"))
				resetHistory = true;
		}

		{
			auto ilGuard = Util::DisableGuard(!settings.EnableGI);
			{
				auto strengthGuard = Util::DisableGuard(e11Managed);
				if (ImGui::SliderFloat(T(TKEY("il_source_brightness"), "IL Source Brightness"), &settings.GIStrength, 0.f, 6.f, "%.2f")) {
					resetHistory = true;
					hasMultiBounceHistory = false;
				}
				ImGui::SliderFloat(T(TKEY("il_saturation"), "IL Saturation"), &settings.ILSaturation, 0.f, 2.f, "%.2f");
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("%s", T(TKEY("il_saturation_tooltip"), "Colour of the bounce light. Below 1 keeps sunlit grass and ground from tinting shade, so it keeps the sky's cool fill; 1 is unchanged."));
			}
			if (ImGui::Checkbox(T(TKEY("multi_bounce"), "Multi-Bounce"), &settings.EnableMultiBounce)) {
				resetHistory = true;
				hasMultiBounceHistory = false;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("multi_bounce_tooltip"), "Feed the previous frame's reprojected, post-albedo indirect radiance back into the source radiance pyramid."));
			}

			{
				const auto& effects11 = globals::features::effects11;
				const Util::LockedSection enbLock(effects11.IsActive() && !effects11.IsHandedOff(E11Handoff::Feature::IBL),
					T("common.settings_managed_by_enb", "This setting is managed by Effects 11."));
				if (ImGui::Checkbox(T(TKEY("use_dynamic_cubemaps_as_fallback"), "Use Dynamic Cubemaps as Fallback"), &settings.UseDynamicCubemapsAsFallback)) {
					resetHistory = true;
					hasMultiBounceHistory = false;
				}
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("use_dynamic_cubemaps_as_fallback_tooltip"), "Where indirect rays miss the screen, sample dynamic cubemaps for diffuse fallback."));
				}
				{
					auto cubemapGuard = Util::DisableGuard(!settings.UseDynamicCubemapsAsFallback);
					if (ImGui::SliderFloat(T(TKEY("diffuse_cubemap_multiplier"), "Diffuse Cubemap Multiplier"), &settings.DiffuseCubemapMult, 0.0f, 5.0f, "%.2f")) {
						resetHistory = true;
						hasMultiBounceHistory = false;
					}
				}
			}
		}

		if (showAdvanced) {
			ImGui::Separator();
			if (ImGui::SliderFloat(T(TKEY("thickness"), "Thickness"), &settings.Thickness, 0.f, 0.2f, "%.3f")) {
				resetHistory = true;
				hasMultiBounceHistory = false;
			}
		}
	}

	///////////////////////////////
	ImGui::SeparatorText(T(TKEY("screen_probes"), "Screen Probes"));

	{
		auto probeGuard = Util::DisableGuard(!settings.Enabled);

		if (ImGui::Checkbox(T(TKEY("probe_gi"), "Screen Probe GI"), &settings.ProbeGI)) {
			resetHistory = true;
			hasMultiBounceHistory = false;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("probe_gi_lights_tooltip"), "Lights the scene from screen probes placed every 8 pixels and keeps contact shading per pixel."));
		}

		if (settings.ProbeGI) {
			auto ilGuard = Util::DisableGuard(!settings.EnableGI);

			ImGui::TextUnformatted(T(TKEY("probe_directions"), "Probe Directions"));
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("probe_directions_tooltip"), "Directions each probe traces per frame. More directions give smoother indirect light at a higher trace cost."));
			}
			int probeSlices = static_cast<int>(settings.ProbeSlices);
			bool probeSlicesChanged = false;
			if (ImGui::BeginTable("SSGI Probe Directions", 3)) {
				ImGui::TableNextColumn();
				probeSlicesChanged |= ImGui::RadioButton("8", &probeSlices, 8);
				ImGui::TableNextColumn();
				probeSlicesChanged |= ImGui::RadioButton("16", &probeSlices, 16);
				ImGui::TableNextColumn();
				probeSlicesChanged |= ImGui::RadioButton("32", &probeSlices, 32);
				ImGui::EndTable();
			}
			if (probeSlicesChanged) {
				settings.ProbeSlices = static_cast<uint>(probeSlices);
				recompileFlag = true;
				resetHistory = true;
				hasMultiBounceHistory = false;
			}

			ImGui::SliderInt(T(TKEY("probe_history_frames"), "Probe History"), (int*)&settings.ProbeHistoryFrames, 8, 60, "%d", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("probe_history_frames_tooltip"), "Frames of history kept at 60 fps. Longer history is smoother and follows light changes more slowly."));
			}
		}
	}

	if (globals::features::effects11.loaded) {
		ImGui::SeparatorText(T(TKEY("e11_calibration"), "Effects 11 Presets"));
		ImGui::SliderFloat(T(TKEY("e11_ao_scale"), "Preset AO Scale"), &settings.E11AOScale, 0.0f, 4.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("e11_ao_scale_tooltip"), "AO Power is the preset's AOAmount times this. ENB's occlusion is weaker than SSGI's, so presets set it high."));
		ImGui::SliderFloat(T(TKEY("e11_il_scale"), "Preset IL Scale"), &settings.E11ILScale, 0.0f, 4.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("e11_il_scale_tooltip"), "IL Brightness is the preset's ILAmount times this. ENB's indirect light is faint, so presets often set ILAmount to 3 or 5."));
		ImGui::SliderFloat(T(TKEY("e11_il_saturation"), "Preset IL Saturation"), &settings.E11ILSaturation, 0.0f, 2.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("e11_il_saturation_tooltip"), "Colour of the bounce light while a preset drives SSGI. Below 1 keeps strongly coloured surfaces from tinting the preset's grade."));
	}
}

void ScreenSpaceGI::DrawDebugSection()
{
	// The buffer viewer has no scene-context meaning, so hide it while a Scene Manager replica
	// is borrowing this panel to author overrides.
	if (SceneWidgetInterceptor::IsArmed())
		return;

	Util::DebugSection section;
	if (!section)
		return;

	static float debugRescale = .3f;
	ImGui::SliderFloat(T(TKEY("view_resize"), "View Resize"), &debugRescale, 0.f, 1.f);

	BUFFER_VIEWER_NODE(texNoise, debugRescale)
	BUFFER_VIEWER_NODE(texWorkingDepth, debugRescale)
	BUFFER_VIEWER_NODE(texHistoryGeo[0], debugRescale)
	BUFFER_VIEWER_NODE(texHistoryGeo[1], debugRescale)
	BUFFER_VIEWER_NODE(texRadiance, debugRescale)
	BUFFER_VIEWER_NODE(texNearField, debugRescale)
	if (texProbeOutput[probeOutputIndex]) {
		BUFFER_VIEWER_NODE(texProbeOutput[probeOutputIndex], debugRescale)
	}
}

namespace
{
	void ResetIfOutOfRange(float& a_value, float a_min, float a_max, float a_default)
	{
		if (!std::isfinite(a_value) || a_value < a_min || a_value > a_max)
			a_value = a_default;
	}

	template <std::size_t SRVCount, std::size_t UAVCount>
	void BindComputeViews(ID3D11DeviceContext* a_context, const std::array<ID3D11ShaderResourceView*, SRVCount>& a_srvs, const std::array<ID3D11UnorderedAccessView*, UAVCount>& a_uavs)
	{
		a_context->CSSetShaderResources(0, static_cast<UINT>(SRVCount), a_srvs.data());
		a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(UAVCount), a_uavs.data(), nullptr);
	}

	template <std::size_t SRVCount, std::size_t UAVCount>
	void UnbindComputeViews(ID3D11DeviceContext* a_context, std::array<ID3D11ShaderResourceView*, SRVCount>& a_srvs, std::array<ID3D11UnorderedAccessView*, UAVCount>& a_uavs)
	{
		a_srvs.fill(nullptr);
		a_uavs.fill(nullptr);
		BindComputeViews(a_context, a_srvs, a_uavs);
	}

	bool IsLegacySSGISchema(const json& a_json)
	{
		constexpr std::array kLegacyOnlyKeys{
			"ResolutionMode", "EnableExperimentalSpecularGI", "NumSlices", "MinScreenRadius", "AORadius", "GIRadius",
			"DepthFadeRange", "GISaturation", "GIDistanceCompensation", "SpecularStrength", "EnableTemporalDenoiser",
			"EnableBlur", "DepthDisocclusion", "NormalDisocclusion", "MaxAccumFrames", "BlurRadius", "DistanceNormalisation"
		};
		return a_json.is_object() && std::ranges::any_of(kLegacyOnlyKeys, [&](const char* key) { return a_json.contains(key); });
	}
}

void ScreenSpaceGI::LoadSettings(json& o_json)
{
	const auto previous = settings;
	const Settings defaults{};

	settings = o_json;

	if (IsLegacySSGISchema(o_json)) {
		Settings migrated{};
		migrated.Enabled = settings.Enabled;
		migrated.EnableGI = settings.EnableGI;
		migrated.EnableVanillaSSAO = settings.EnableVanillaSSAO;
		if (const auto resolutionMode = o_json.find("ResolutionMode"); resolutionMode != o_json.end() && resolutionMode->is_number_integer()) {
			migrated.HalfRes = resolutionMode->get<int>() == 1;
			migrated.QuarterRes = resolutionMode->get<int>() == 2;
		}
		settings = migrated;
		logger::info("[SSGI] Migrated settings from the previous Screen Space GI schema; tuning values use the new defaults");
	}

	settings.NumSteps = std::clamp(settings.NumSteps, 1u, 32u);
	settings.SliceCount = std::clamp(settings.SliceCount, 1u, 4u);
	ResetIfOutOfRange(settings.Thickness, 0.0f, 0.2f, defaults.Thickness);
	ResetIfOutOfRange(settings.AOPower, 0.0f, 6.0f, defaults.AOPower);
	ResetIfOutOfRange(settings.GIStrength, 0.0f, 6.0f, defaults.GIStrength);
	ResetIfOutOfRange(settings.ILSaturation, 0.0f, 2.0f, defaults.ILSaturation);
	ResetIfOutOfRange(settings.DiffuseCubemapMult, 0.0f, 5.0f, defaults.DiffuseCubemapMult);
	if (settings.ProbeSlices != 8u && settings.ProbeSlices != 16u && settings.ProbeSlices != 32u) {
		settings.ProbeSlices = defaults.ProbeSlices;
	}
	settings.ProbeHistoryFrames = std::clamp(settings.ProbeHistoryFrames, 8u, 60u);
	if (settings.QuarterRes)
		settings.HalfRes = false;
	settings.E11AOScale = Util::ClampFinite(settings.E11AOScale, defaults.E11AOScale, 0.0f, 4.0f);
	settings.E11ILScale = Util::ClampFinite(settings.E11ILScale, defaults.E11ILScale, 0.0f, 4.0f);
	settings.E11ILSaturation = Util::ClampFinite(settings.E11ILSaturation, defaults.E11ILSaturation, 0.0f, 2.0f);
	userSettings = settings;
	appliedE11Overlay = GetE11Overlay();
	if (appliedE11Overlay.active) {
		settings.Enabled = appliedE11Overlay.enabled;
		settings.EnableGI = appliedE11Overlay.indirectLighting;
		settings.AOPower = appliedE11Overlay.aoPower;
		settings.GIStrength = appliedE11Overlay.giStrength;
	}

	recompileFlag = recompileFlag ||
	                settings.HalfRes != previous.HalfRes ||
	                settings.QuarterRes != previous.QuarterRes ||
	                settings.SliceCount != previous.SliceCount ||
	                settings.EnableGI != previous.EnableGI ||
	                settings.ProbeSlices != previous.ProbeSlices;
	const bool historyInvalidated = recompileFlag ||
	                                settings.Enabled != previous.Enabled ||
	                                settings.NumSteps != previous.NumSteps ||
	                                settings.EnableMultiBounce != previous.EnableMultiBounce ||
	                                settings.UseDynamicCubemapsAsFallback != previous.UseDynamicCubemapsAsFallback ||
	                                settings.ProbeGI != previous.ProbeGI;
	outputReady = false;
	if (historyInvalidated) {
		resetHistory = true;
		hasMultiBounceHistory = false;
	}
}

void ScreenSpaceGI::SaveSettings(json& o_json)
{
	o_json = userSettings;
}

bool ScreenSpaceGI::IsManagedByE11() const
{
	const auto& effects11 = globals::features::effects11;
	return effects11.IsActive() && effects11.OwnsFeature(E11Handoff::Feature::SSGI);
}

ScreenSpaceGI::E11Overlay ScreenSpaceGI::GetE11Overlay() const
{
	E11Overlay overlay;
	if (!IsManagedByE11())
		return overlay;
	auto& settingManager = SettingManager::GetSingleton();
	const bool interior = Util::IsInterior();
	overlay.active = true;
	overlay.enabled = settingManager.GetValue<bool>("EnableAmbientOcclusion", "EFFECT");
	overlay.indirectLighting = settingManager.GetValue<bool>("UseIndirectLighting", "SSAO_SSIL");
	const float aoAmount = settingManager.GetValue<float>(interior ? "AOAmountInterior" : "AOAmount", "SSAO_SSIL");
	const float ilAmount = settingManager.GetValue<float>(interior ? "ILAmountInterior" : "ILAmount", "SSAO_SSIL");
	overlay.aoPower = Util::ClampFinite(aoAmount * userSettings.E11AOScale, 1.0f, 0.0f, 6.0f);
	overlay.giStrength = Util::ClampFinite(ilAmount * userSettings.E11ILScale, 1.0f, 0.0f, 6.0f);
	return overlay;
}

void ScreenSpaceGI::RefreshE11Overlay()
{
	if (GetE11Overlay() == appliedE11Overlay)
		return;
	json document = userSettings;
	LoadSettings(document);
}

RE::BSEventNotifyControl ScreenSpaceGI::MenuOpenCloseEventHandler::ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*)
{
	if (a_event->menuName == RE::LoadingMenu::MENU_NAME && !a_event->opening)
		globals::features::screenSpaceGI.queuedResetHistory = true;

	return RE::BSEventNotifyControl::kContinue;
}

bool ScreenSpaceGI::MenuOpenCloseEventHandler::Register()
{
	static MenuOpenCloseEventHandler singleton;
	auto ui = globals::game::ui;

	if (!ui) {
		logger::error("UI event source not found");
		return false;
	}

	ui->GetEventSource<RE::MenuOpenCloseEvent>()->AddEventSink(&singleton);
	return true;
}

void ScreenSpaceGI::PostPostLoad()
{
	MenuOpenCloseEventHandler::Register();
}

void ScreenSpaceGI::SetupResources()
{
	auto renderer = globals::game::renderer;
	auto device = globals::d3d::device;
	resetHistory = true;
	outputReady = false;
	hasMultiBounceHistory = false;
	historyGeoWriteIndex = 0;
	// sized from the radiance texture, rebuilt on first use
	ReleaseProbeResources();

	logger::debug("Creating buffers...");
	{
		ssgiCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<SSGICB>(), "SSGI::CB");
	}

	logger::debug("Creating textures...");
	{
		D3D11_TEXTURE2D_DESC texDesc{
			.Width = 64,
			.Height = 64,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R32_UINT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = {
				.MostDetailedMip = 0,
				.MipLevels = texDesc.MipLevels }
		};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};

		auto mainTex = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
		mainTex.texture->GetDesc(&texDesc);
		srvDesc.Format = uavDesc.Format = texDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		const uint mipCount = std::clamp<uint>(static_cast<uint>(std::bit_width(std::min(texDesc.Width, texDesc.Height))), 1u, 5u);
		texDesc.MipLevels = srvDesc.Texture2D.MipLevels = mipCount;
		for (uint i = 0; i < 5; ++i)
			uavRadiance[i] = uavWorkingDepth[i] = uavNormal[i] = nullptr;

		{
			texRadiance = eastl::make_unique<Texture2D>(texDesc, "SSGI::Radiance");
			texRadiance->CreateSRV(srvDesc);

			for (uint i = 0; i < mipCount; ++i) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC mipUavDesc = {
					.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
					.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
					.Texture2D = { .MipSlice = i }
				};
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(texRadiance->resource.get(), &mipUavDesc, uavRadiance[i].put()));
				Util::SetResourceName(uavRadiance[i].get(), "SSGI::Radiance UAV mip%u", i);
			}
		}

		texDesc.BindFlags &= ~D3D11_BIND_RENDER_TARGET;
		texDesc.MiscFlags &= ~D3D11_RESOURCE_MISC_GENERATE_MIPS;
		texDesc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R32_FLOAT;

		{
			texWorkingDepth = eastl::make_unique<Texture2D>(texDesc, "SSGI::WorkingDepth");
			texWorkingDepth->CreateSRV(srvDesc);
			for (uint i = 0; i < mipCount; ++i) {
				uavDesc.Texture2D.MipSlice = i;
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(texWorkingDepth->resource.get(), &uavDesc, uavWorkingDepth[i].put()));
				Util::SetResourceName(uavWorkingDepth[i].get(), "SSGI::WorkingDepth UAV mip%u", i);
			}
		}

		srvDesc.Format = uavDesc.Format = texDesc.Format = DXGI_FORMAT_R8G8_UNORM;
		{
			texNormal = eastl::make_unique<Texture2D>(texDesc, "SSGI::Normal");
			texNormal->CreateSRV(srvDesc);
			for (uint i = 0; i < mipCount; ++i) {
				uavDesc.Texture2D.MipSlice = i;
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(texNormal->resource.get(), &uavDesc, uavNormal[i].put()));
				Util::SetResourceName(uavNormal[i].get(), "SSGI::Normal UAV mip%u", i);
			}
		}

		uavDesc.Texture2D.MipSlice = 0;
		texDesc.MipLevels = srvDesc.Texture2D.MipLevels = 1;

		srvDesc.Format = uavDesc.Format = texDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
		for (uint i = 0; i < 2; ++i) {
			texHistoryGeo[i] = eastl::make_unique<Texture2D>(texDesc, i == 0 ? "SSGI::HistoryGeo0" : "SSGI::HistoryGeo1");
			texHistoryGeo[i]->CreateSRV(srvDesc);
			texHistoryGeo[i]->CreateUAV(uavDesc);
		}

		SetupNearFieldResources();
	}

	logger::debug("Loading noise texture...");
	{
		DirectX::ScratchImage image;
		try {
			std::filesystem::path path{ "Data\\Shaders\\ScreenSpaceGI\\fast_2uges.dds" };
			DX::ThrowIfFailed(LoadFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, image));
		} catch (const DX::com_exception& e) {
			logger::error("{}", e.what());
			return;
		}

		ID3D11Resource* pResource = nullptr;
		try {
			DX::ThrowIfFailed(CreateTexture(device,
				image.GetImages(), image.GetImageCount(),
				image.GetMetadata(), &pResource));
		} catch (const DX::com_exception& e) {
			logger::error("{}", e.what());
			return;
		}

		texNoise = eastl::make_unique<Texture2D>(reinterpret_cast<ID3D11Texture2D*>(pResource), "SSGI::Noise");

		D3D11_SHADER_RESOURCE_VIEW_DESC noiseSrvDesc = {
			.Format = texNoise->desc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = {
				.MostDetailedMip = 0,
				.MipLevels = 1 }
		};
		texNoise->CreateSRV(noiseSrvDesc);
	}

	logger::debug("Creating samplers...");
	{
		D3D11_SAMPLER_DESC samplerDesc = {
			.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
			.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
			.MaxAnisotropy = 1,
			.MinLOD = 0,
			.MaxLOD = D3D11_FLOAT32_MAX
		};
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearClampSampler.put()));
		Util::SetResourceName(linearClampSampler.get(), "SSGI::LinearClampSampler");

		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, pointClampSampler.put()));
		Util::SetResourceName(pointClampSampler.get(), "SSGI::PointClampSampler");
	}

	CompileComputeShaders();
}

void ScreenSpaceGI::SetupNearFieldResources()
{
	outputReady = false;
	resetHistory = true;
	hasMultiBounceHistory = false;

	D3D11_TEXTURE2D_DESC texDesc{ .Width = texRadiance->desc.Width, .Height = texRadiance->desc.Height, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R16G16B16A16_FLOAT, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, .CPUAccessFlags = 0, .MiscFlags = 0 };
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{ .Format = texDesc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 } };
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{ .Format = texDesc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = 0 } };

	texNearField = eastl::make_unique<Texture2D>(texDesc, "SSGI::NearField");
	texNearField->CreateSRV(srvDesc);
	texNearField->CreateUAV(uavDesc);
}

void ScreenSpaceGI::ClearShaderCache()
{
	queuedResetHistory = true;
	outputReady = false;
	static const std::vector<winrt::com_ptr<ID3D11ComputeShader>*> shaderPtrs = {
		&prefilterDepthsCompute, &prefilterRadianceCompute, &prefilterNormalCompute, &giCompute, &compositeCompute,
		&probePlaceCompute, &probePlaceAdaptiveCompute, &probeTraceCompute, &probeTraceAdaptiveCompute, &probeTemporalCompute, &probeSpatialCompute, &probeResolveCompute
	};

	for (auto shader : shaderPtrs)
		*shader = nullptr;

	CompileComputeShaders();
}

void ScreenSpaceGI::CompileComputeShaders()
{
	struct ShaderCompileInfo
	{
		winrt::com_ptr<ID3D11ComputeShader>* programPtr;
		std::string_view filename;
		std::vector<std::pair<const char*, const char*>> defines;
	};

	std::vector<ShaderCompileInfo>
		shaderInfos = {
			{ &prefilterDepthsCompute, "prefilterDepths.cs.hlsl", { { "LINEAR_FILTER", "" } } },
			{ &prefilterRadianceCompute, "prefilterRadiance.cs.hlsl", {} },
			{ &prefilterNormalCompute, "prefilterNormal.cs.hlsl", {} },
			{ &giCompute, "diffuseGI.cs.hlsl", {} },
			// the probes carry far occlusion too, so they run without GI
			{ &probeResolveCompute, "probeResolve.cs.hlsl", {} },
			{ &probePlaceCompute, "probePlace.cs.hlsl", {} },
			{ &probePlaceAdaptiveCompute, "probePlace.cs.hlsl", { { "PROBE_ADAPTIVE", "" } } },
			{ &probeTraceCompute, "diffuseGI.cs.hlsl", { { "SSGI_PROBE", "" } } },
			{ &probeTraceAdaptiveCompute, "diffuseGI.cs.hlsl", { { "SSGI_PROBE", "" }, { "SSGI_PROBE_ADAPTIVE", "" } } },
			{ &probeTemporalCompute, "probeTemporal.cs.hlsl", {} },
			{ &probeSpatialCompute, "probeSpatial.cs.hlsl", {} },
		};
	if (settings.EnableGI)
		shaderInfos.push_back({ &compositeCompute, "composite.cs.hlsl", {} });

	tracedHalfRes = settings.HalfRes;
	tracedQuarterRes = settings.QuarterRes;
	const std::string sliceDefine = std::to_string(std::clamp(settings.SliceCount, 1u, 4u));
	const std::string probeSliceDefine = std::to_string(settings.ProbeSlices);
	compiledCubemapFallback = UsesCubemapFallback();

	for (auto& info : shaderInfos) {
		if (info.programPtr == &compositeCompute) {
			if (globals::features::terrainBlending.loaded)
				info.defines.push_back({ "TERRAIN_BLENDING", "" });
			continue;
		}

		if (settings.EnableGI)
			info.defines.push_back({ "GI", "" });
		if (info.programPtr == &giCompute)
			info.defines.push_back({ "SSGI_SLICES", sliceDefine.c_str() });
		info.defines.push_back({ "PROBE_SLICES", probeSliceDefine.c_str() });
		if (tracedQuarterRes)
			info.defines.push_back({ "SSGI_QUARTER", "" });
		else if (tracedHalfRes)
			info.defines.push_back({ "SSGI_HALF", "" });
		if (globals::features::dynamicCubemaps.loaded)
			info.defines.push_back({ "DYNAMIC_CUBEMAPS", "" });
		if (globals::features::skylighting.loaded)
			info.defines.push_back({ "SKYLIGHTING", "" });
		if (globals::features::ibl.loaded)
			info.defines.push_back({ "IBL", "" });
		// unused fallback code still costs the trace registers, so it is compiled in only when used
		if (compiledCubemapFallback && (info.programPtr == &probeTraceCompute || info.programPtr == &probeTraceAdaptiveCompute))
			info.defines.push_back({ "SSGI_CUBEMAP_FALLBACK", "" });
	}

	for (auto& info : shaderInfos) {
		auto path = std::filesystem::path("Data\\Shaders\\ScreenSpaceGI") / info.filename;
		if (auto rawPtr = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(path.c_str(), info.defines, "cs_5_0")))
			info.programPtr->attach(rawPtr);
	}

	recompileFlag = false;
}

bool ScreenSpaceGI::ShadersOK()
{
	const bool probesOK = probeResolveCompute && ProbeResourcesReady() && probePlaceCompute && probePlaceAdaptiveCompute && probeTraceCompute && probeTraceAdaptiveCompute && probeTemporalCompute && probeSpatialCompute;
	return texNoise && texWorkingDepth && texRadiance && texNormal && texNearField && prefilterDepthsCompute && prefilterRadianceCompute && prefilterNormalCompute && giCompute && (!settings.EnableGI || compositeCompute) && probesOK;
}

bool ScreenSpaceGI::ProbeResourcesReady() const
{
	return texRadiance && probeArgs && texProbeOutput[0] && texProbeOutput[0]->desc.Width == texRadiance->desc.Width && texProbeOutput[0]->desc.Height == texRadiance->desc.Height;
}

void ScreenSpaceGI::ReleaseProbeResources()
{
	probeRaw.reset();
	probeFiltered.reset();
	probeArgs.reset();
	for (uint i = 0; i < 2; ++i) {
		texProbeOutput[i].reset();
		texProbeFrames[i].reset();
		texAdaptiveIndex[i].reset();
		probeInfo[i].reset();
		probeHistory[i].reset();
	}
	probeCapacity = 0;
	probeIndex = 0;
	probeOutputIndex = 0;
}

void ScreenSpaceGI::SetupProbeResources()
{
	ReleaseProbeResources();
	resetHistory = true;
	hasMultiBounceHistory = false;

	const uint width = texRadiance->desc.Width;
	const uint height = texRadiance->desc.Height;
	probeCapacity = ((width + kProbeTile - 1u) / kProbeTile) * ((height + kProbeTile - 1u) / kProbeTile);

	D3D11_TEXTURE2D_DESC texDesc{ .Width = width, .Height = height, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R16G16B16A16_FLOAT, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, .CPUAccessFlags = 0, .MiscFlags = 0 };
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{ .Format = texDesc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 } };
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{ .Format = texDesc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = 0 } };

	for (uint i = 0; i < 2; ++i) {
		texProbeOutput[i] = eastl::make_unique<Texture2D>(texDesc, i == 0 ? "SSGI::ProbeOutput0" : "SSGI::ProbeOutput1");
		texProbeOutput[i]->CreateSRV(srvDesc);
		texProbeOutput[i]->CreateUAV(uavDesc);
	}

	// frames and the rms of the lighting luma
	srvDesc.Format = uavDesc.Format = texDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
	for (uint i = 0; i < 2; ++i) {
		texProbeFrames[i] = eastl::make_unique<Texture2D>(texDesc, i == 0 ? "SSGI::ProbeFrames0" : "SSGI::ProbeFrames1");
		texProbeFrames[i]->CreateSRV(srvDesc);
		texProbeFrames[i]->CreateUAV(uavDesc);
	}

	texDesc.Width = (width + kProbeSubtile - 1u) / kProbeSubtile;
	texDesc.Height = (height + kProbeSubtile - 1u) / kProbeSubtile;
	srvDesc.Format = uavDesc.Format = texDesc.Format = DXGI_FORMAT_R32_UINT;
	// ping-ponged with the probe info so the temporal pass can find last frame's adaptive probes
	for (uint i = 0; i < 2; ++i) {
		texAdaptiveIndex[i] = eastl::make_unique<Texture2D>(texDesc, i == 0 ? "SSGI::ProbeAdaptiveIndex0" : "SSGI::ProbeAdaptiveIndex1");
		texAdaptiveIndex[i]->CreateSRV(srvDesc);
		texAdaptiveIndex[i]->CreateUAV(uavDesc);
	}

	// uniform probes first, adaptive probes after them
	const uint probeSlots = probeCapacity * 2u;
	for (uint i = 0; i < 2; ++i) {
		probeInfo[i] = eastl::make_unique<StructuredBuffer>(StructuredBufferDesc<ProbeInfo>(static_cast<uint64_t>(probeSlots)), probeSlots, i == 0 ? "SSGI::ProbeInfo0" : "SSGI::ProbeInfo1");
		probeInfo[i]->CreateSRV();
		probeInfo[i]->CreateUAV();
		probeHistory[i] = eastl::make_unique<StructuredBuffer>(StructuredBufferDesc<ProbeData>(static_cast<uint64_t>(probeSlots)), probeSlots, i == 0 ? "SSGI::ProbeHistory0" : "SSGI::ProbeHistory1");
		probeHistory[i]->CreateSRV();
		probeHistory[i]->CreateUAV();
	}
	probeRaw = eastl::make_unique<StructuredBuffer>(StructuredBufferDesc<ProbeData>(static_cast<uint64_t>(probeSlots)), probeSlots, "SSGI::ProbeRaw");
	probeRaw->CreateSRV();
	probeRaw->CreateUAV();
	probeFiltered = eastl::make_unique<StructuredBuffer>(StructuredBufferDesc<ProbeData>(static_cast<uint64_t>(probeSlots)), probeSlots, "SSGI::ProbeFiltered");
	probeFiltered->CreateSRV();
	probeFiltered->CreateUAV();

	// adaptive trace dispatch args, x y z then the adaptive probe count
	D3D11_BUFFER_DESC argsDesc{ .ByteWidth = 4 * sizeof(uint), .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, .CPUAccessFlags = 0, .MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, .StructureByteStride = 0 };
	probeArgs = eastl::make_unique<Buffer>(argsDesc, nullptr, "SSGI::ProbeArgs");
	D3D11_SHADER_RESOURCE_VIEW_DESC argsSrvDesc{};
	argsSrvDesc.Format = DXGI_FORMAT_R32_UINT;
	argsSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	argsSrvDesc.Buffer.FirstElement = 0;
	argsSrvDesc.Buffer.NumElements = 4;
	probeArgs->CreateSRV(argsSrvDesc);
	D3D11_UNORDERED_ACCESS_VIEW_DESC argsUavDesc{};
	argsUavDesc.Format = DXGI_FORMAT_R32_UINT;
	argsUavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	argsUavDesc.Buffer.FirstElement = 0;
	argsUavDesc.Buffer.NumElements = 4;
	argsUavDesc.Buffer.Flags = 0;
	probeArgs->CreateUAV(argsUavDesc);
}

void ScreenSpaceGI::UpdateSB()
{
	float2 res = { (float)texRadiance->desc.Width, (float)texRadiance->desc.Height };
	float2 dynres = Util::ConvertToDynamic(res);
	dynres = { floor(dynres.x), floor(dynres.y) };

	SSGICB data;
	{
		const auto& projMat = globals::game::frameBufferCached.GetCameraProj();

		data.NDCToViewMul = { 2.0f / projMat(0, 0), -2.0f / projMat(1, 1) };
		data.NDCToViewAdd = { -1.0f / projMat(0, 0), 1.0f / projMat(1, 1) };

		data.TexDim = res;
		data.RcpTexDim = float2(1.0f) / res;
		data.FrameDim = dynres;
		data.RcpFrameDim = float2(1.0f) / dynres;
		data.FrameIndex = globals::state->frameCount;
		data.NoiseFrameIndex = globals::state->frameCount;

		data.NumSteps = settings.NumSteps;

		data.Thickness = settings.Thickness;
		data.AOPower = settings.AOPower;
		data.GIStrength = settings.GIStrength;
		data.DiffuseCubemapMult = settings.DiffuseCubemapMult;
		data.UseDynamicCubemap = UsesCubemapFallback() ? 1u : 0u;
		const bool hasContinuousHistory = hasMultiBounceHistory &&
		                                  globals::state->frameCount == lastMultiBounceHistoryFrame + 1;
		const bool trackMultiBounce = settings.EnableGI && settings.EnableMultiBounce;
		const bool injectMultiBounce = trackMultiBounce && hasContinuousHistory;
		// 0: disabled, 1: populate history, 2: populate and inject valid history.
		data.MultiBounceMode = injectMultiBounce ? 2u : (trackMultiBounce ? 1u : 0u);

		// history is kept in seconds, so the frame count follows the frame rate
		const float frameSeconds = RE::GetSecondsSinceLastFrame();
		if (frameSeconds > 0.0f && frameSeconds < 0.25f) {
			probeFps += (1.0f / frameSeconds - probeFps) * 0.1f;
		}
		const uint probeGridX = (static_cast<uint>(dynres.x) + kProbeTile - 1u) / kProbeTile;
		const uint probeGridY = (static_cast<uint>(dynres.y) + kProbeTile - 1u) / kProbeTile;
		data.ResetHistory = resetHistory ? 1u : 0u;
		data.NearRadius = kProbeNearRadius;
		data.MaxHistoryFrames = static_cast<float>(std::clamp(static_cast<uint>(static_cast<float>(settings.ProbeHistoryFrames) / 60.0f * std::clamp(probeFps, 30.0f, 240.0f) + 0.5f), 1u, 255u));
		data.PrevFrameDim = prevFrameDim.x > 0.0f ? prevFrameDim : dynres;
		data.ProbeGridDim[0] = probeGridX;
		data.ProbeGridDim[1] = probeGridY;
		data.PrevProbeGridDim[0] = prevProbeGridDim[0] > 0u ? prevProbeGridDim[0] : probeGridX;
		data.PrevProbeGridDim[1] = prevProbeGridDim[1] > 0u ? prevProbeGridDim[1] : probeGridY;
		data.ProbeCount = probeGridX * probeGridY;
		data.AdaptiveMax = std::min(data.ProbeCount, probeCapacity);
		prevFrameDim = dynres;
		prevProbeGridDim[0] = probeGridX;
		prevProbeGridDim[1] = probeGridY;
	}

	ssgiCB->Update(data);
}

void ScreenSpaceGI::DrawSSGI()
{
	outputReady = false;

	auto context = globals::d3d::context;

	auto imageSpaceManager = globals::game::imageSpaceManager;
	auto& BSImagespaceShaderISSAOBlurH = imageSpaceManager->GetRuntimeData().BSImagespaceShaderISSAOBlurH;

	if (BSImagespaceShaderISSAOBlurH)
		BSImagespaceShaderISSAOBlurH->enableSAO = settings.EnableVanillaSSAO;

	const bool trackMultiBounce = settings.EnableGI && settings.EnableMultiBounce;

	if (settings.HalfRes != tracedHalfRes || settings.QuarterRes != tracedQuarterRes) {
		recompileFlag = true;
		queuedResetHistory = true;
	}

	if (UsesCubemapFallback() != compiledCubemapFallback)
		recompileFlag = true;

	// Compile first: enabling GI may require creating the composite shader, so
	// checking the old shader set before recompilation can otherwise deadlock the
	// feature in an unavailable state.
	if (recompileFlag)
		ClearShaderCache();

	if (settings.Enabled && settings.ProbeGI && !ProbeResourcesReady()) {
		SetupProbeResources();
	} else if (!settings.ProbeGI && probeArgs) {
		ReleaseProbeResources();
	}

	if (!(settings.Enabled && settings.ProbeGI && ShadersOK())) {
		return;
	}

	if (globals::state->isMapMenuOpen) {
		queuedResetHistory = true;
		return;
	}

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "SSGI");

	// a reset drops stale probe history in one frame instead of fading it out
	if (globals::state->ShouldResetHistory())
		queuedResetHistory = true;
	if (const bool usesFallback = UsesCubemapFallback(); usesFallback != lastUsedCubemapFallback) {
		lastUsedCubemapFallback = usesFallback;
		queuedResetHistory = true;
	}
	if (queuedResetHistory.exchange(false)) {
		resetHistory = true;
		hasMultiBounceHistory = false;
	}

	//////////////////////////////////////////////////////

	UpdateSB();

	//////////////////////////////////////////////////////

	auto renderer = globals::game::renderer;
	auto rts = renderer->GetRuntimeData().renderTargets;
	auto deferred = globals::deferred;

	float2 size{ (float)globals::game::graphicsState->screenWidth, (float)globals::game::graphicsState->screenHeight };
	size = Util::ConvertToDynamic(size);
	auto resolution = std::array{ (uint)size.x, (uint)size.y };

	std::array<ID3D11ShaderResourceView*, 11> srvs = { nullptr };
	std::array<ID3D11UnorderedAccessView*, 6> uavs = { nullptr };
	std::array<ID3D11SamplerState*, 2> samplers = { pointClampSampler.get(), linearClampSampler.get() };
	auto cb = ssgiCB->CB();

	auto resetViews = [&]() {
		srvs.fill(nullptr);
		uavs.fill(nullptr);

		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
	};

	//////////////////////////////////////////////////////

	context->CSSetConstantBuffers(1, 1, &cb);
	auto* sharedDataBuf = globals::state->sharedDataCB->CB();
	context->CSSetConstantBuffers(5, 1, &sharedDataBuf);
	context->CSSetSamplers(0, (uint)samplers.size(), samplers.data());

	// prefilter depths
	{
		TracyD3D11Zone(globals::state->tracyCtx, "SSGI - Prefilter Depths");

		srvs.at(0) = Util::GetCurrentSceneDepthSRV();
		for (int i = 0; i < 5; ++i)
			uavs.at(i) = uavWorkingDepth[i].get();

		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
		context->CSSetShader(prefilterDepthsCompute.get(), nullptr, 0);
		globals::profiler->BeginPass("ScreenSpaceGI::PrefilterDepths");
		context->Dispatch((resolution[0] + 15) >> 4, (resolution[1] + 15) >> 4, 1);
		globals::profiler->EndPass();
	}

	// Prefilter normals and write the current full-resolution geometry history.
	{
		TracyD3D11Zone(globals::state->tracyCtx, "SSGI - Prefilter Normals");

		resetViews();
		srvs.at(0) = rts[NORMALROUGHNESS].SRV;
		uavs.at(0) = uavNormal[0].get();
		uavs.at(1) = uavNormal[1].get();
		uavs.at(2) = uavNormal[2].get();
		uavs.at(3) = uavNormal[3].get();
		uavs.at(4) = uavNormal[4].get();
		srvs.at(1) = texWorkingDepth->srv.get();
		uavs.at(5) = texHistoryGeo[historyGeoWriteIndex]->uav.get();

		context->CSSetShaderResources(0, 2u, srvs.data());
		context->CSSetUnorderedAccessViews(0, 6u, uavs.data(), nullptr);
		context->CSSetShader(prefilterNormalCompute.get(), nullptr, 0);
		globals::profiler->BeginPass("ScreenSpaceGI::PrefilterNormals");
		context->Dispatch((resolution[0] + 15u) >> 4, (resolution[1] + 15u) >> 4, 1);
		globals::profiler->EndPass();
	}

	// Prefilter source radiance. Multi-bounce history is reprojected, converted
	// from illumination to post-albedo outgoing radiance, and injected here once.
	if (settings.EnableGI) {
		TracyD3D11Zone(globals::state->tracyCtx, "SSGI - Prefilter Radiance");

		resetViews();
		srvs.at(0) = rts[deferred->forwardRenderTargets[0]].SRV;
		if (trackMultiBounce) {
			srvs.at(1) = texProbeOutput[probeOutputIndex]->srv.get();
			srvs.at(2) = texHistoryGeo[historyGeoWriteIndex]->srv.get();
			srvs.at(3) = rts[RE::RENDER_TARGETS::kMOTION_VECTOR].SRV;
			srvs.at(4) = texHistoryGeo[historyGeoWriteIndex ^ 1]->srv.get();
			srvs.at(5) = rts[ALBEDO].SRV;
		}
		uavs.at(0) = uavRadiance[0].get();
		uavs.at(1) = uavRadiance[1].get();
		uavs.at(2) = uavRadiance[2].get();
		uavs.at(3) = uavRadiance[3].get();
		uavs.at(4) = uavRadiance[4].get();

		context->CSSetShaderResources(0, trackMultiBounce ? 6u : 1u, srvs.data());
		context->CSSetUnorderedAccessViews(0, 5, uavs.data(), nullptr);
		context->CSSetShader(prefilterRadianceCompute.get(), nullptr, 0);
		globals::profiler->BeginPass("ScreenSpaceGI::PrefilterRadiance");
		context->Dispatch((resolution[0] + 15u) >> 4, (resolution[1] + 15u) >> 4, 1);
		globals::profiler->EndPass();
	}

	// per pixel near field
	{
		TracyD3D11Zone(globals::state->tracyCtx, "SSGI - Near Field");

		auto& dynamicCubemaps = globals::features::dynamicCubemaps;
		auto& ibl = globals::features::ibl;
		auto& skylighting = globals::features::skylighting;

		resetViews();
		srvs.at(0) = texWorkingDepth->srv.get();
		srvs.at(1) = renderer->GetRuntimeData().renderTargets[MASKS].SRV;
		srvs.at(2) = texRadiance->srv.get();
		srvs.at(3) = texNoise->srv.get();
		if (dynamicCubemaps.loaded) {
			auto& reflections = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
			srvs.at(4) = dynamicCubemaps.envTexture->srv.get();
			srvs.at(5) = reflections.SRV;
		}
		if (dynamicCubemaps.loaded && skylighting.loaded && skylighting.texProbeArray)
			srvs.at(6) = skylighting.texProbeArray->srv.get();
		srvs.at(8) = texNormal->srv.get();
		ID3D11ShaderResourceView* envIBLSrv = ibl.loaded && ibl.envIBLTexture ? ibl.envIBLTexture->srv.get() : nullptr;

		uavs.at(0) = texNearField->uav.get();

		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetShaderResources(76, 1, &envIBLSrv);
		// probe resolve reads only this frame's traced pixels, so nothing to clear
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
		context->CSSetShader(giCompute.get(), nullptr, 0);

		uint dispatchX = (tracedHalfRes || tracedQuarterRes) ? (resolution[0] + 1) / 2 : resolution[0];
		uint dispatchY = tracedQuarterRes ? (resolution[1] + 1) / 2 : resolution[1];
		globals::profiler->BeginPass("ScreenSpaceGI::NearField");
		context->Dispatch((dispatchX + 7u) >> 3, (dispatchY + 7u) >> 3, 1);
		globals::profiler->EndPass();

		envIBLSrv = nullptr;
		context->CSSetShaderResources(76, 1, &envIBLSrv);
		resetViews();
	}

	{
		TracyD3D11Zone(globals::state->tracyCtx, "SSGI - Probes");
		DrawProbePasses(resolution[0], resolution[1]);
		context->CSSetConstantBuffers(1, 1, &cb);
		context->CSSetSamplers(0, (uint)samplers.size(), samplers.data());
		resetHistory = false;
	}

	hasMultiBounceHistory = trackMultiBounce;
	if (trackMultiBounce) {
		lastMultiBounceHistoryFrame = globals::state->frameCount;
	}
	historyGeoWriteIndex ^= 1;

	// cleanup
	resetViews();

	samplers.fill(nullptr);
	cb = nullptr;

	context->CSSetConstantBuffers(1, 1, &cb);
	context->CSSetSamplers(0, (uint)samplers.size(), samplers.data());
	context->CSSetShader(nullptr, nullptr, 0);

	outputReady = true;
}

void ScreenSpaceGI::Composite()
{
	if (!(outputReady && settings.Enabled && settings.EnableGI && compositeCompute))
		return;

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "SSGI - Composite");

	auto context = globals::d3d::context;
	auto renderer = globals::game::renderer;
	auto& rts = renderer->GetRuntimeData().renderTargets;
	auto& main = rts[globals::deferred->forwardRenderTargets[0]];

	std::array<ID3D11ShaderResourceView*, 6> srvs = {
		rts[ALBEDO].SRV,
		rts[NORMALROUGHNESS].SRV,
		Util::GetCurrentSceneDepthSRV(false),
		GetDiffuseOutputTexture(),
		nullptr,
		rts[MASKS].SRV
	};

	context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());

	ID3D11UnorderedAccessView* mainUAV = main.UAV;
	context->CSSetUnorderedAccessViews(0, 1, &mainUAV, nullptr);

	auto* sharedDataBuf = globals::state->sharedDataCB->CB();
	context->CSSetConstantBuffers(5, 1, &sharedDataBuf);
	context->CSSetShader(compositeCompute.get(), nullptr, 0);

	auto dispatchCount = Util::GetScreenDispatchCount(true);
	globals::profiler->BeginPass("ScreenSpaceGI::Composite");
	context->Dispatch(dispatchCount.x, dispatchCount.y, 1);
	globals::profiler->EndPass();

	srvs.fill(nullptr);
	context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());

	mainUAV = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &mainUAV, nullptr);
	context->CSSetShader(nullptr, nullptr, 0);
}

void ScreenSpaceGI::DrawProbePasses(uint a_width, uint a_height)
{
	auto context = globals::d3d::context;
	auto& rts = globals::game::renderer->GetRuntimeData().renderTargets;

	// matches PROBE_DISPATCH_WIDTH, groups are laid out in rows so large grids stay under the group limit
	constexpr uint kDispatchWidth = 64u;
	const uint probeGridX = (a_width + kProbeTile - 1u) / kProbeTile;
	const uint probeGridY = (a_height + kProbeTile - 1u) / kProbeTile;
	const uint probeCount = probeGridX * probeGridY;
	const uint probesPerGroup = 64u / settings.ProbeSlices;
	const uint traceGroups = (probeCount + probesPerGroup - 1u) / probesPerGroup;
	const uint current = probeIndex;
	const uint previous = probeIndex ^ 1u;
	const uint outputWrite = probeOutputIndex ^ 1u;

	std::array<ID3D11ShaderResourceView*, 12> srvs{};
	std::array<ID3D11UnorderedAccessView*, 3> uavs{};

	{
		auto& dynamicCubemaps = globals::features::dynamicCubemaps;
		auto& ibl = globals::features::ibl;
		auto& skylighting = globals::features::skylighting;

		// uniform probes, then adaptive ones where the grid misses the surface
		srvs[0] = texWorkingDepth->srv.get();
		srvs[1] = texNormal->srv.get();
		uavs[0] = probeInfo[current]->UAV();
		BindComputeViews(context, srvs, uavs);
		context->CSSetShader(probePlaceCompute.get(), nullptr, 0);
		globals::profiler->BeginPass("ScreenSpaceGI::ProbePlace");
		context->Dispatch((probeGridX + 7u) >> 3, (probeGridY + 7u) >> 3, 1);

		const uint resetArgs[4] = { kDispatchWidth, 0u, 1u, 0u };
		context->UpdateSubresource(probeArgs->resource.get(), 0, nullptr, resetArgs, 0, 0);
		srvs[2] = rts[MASKS].SRV;
		uavs[1] = texAdaptiveIndex[current]->uav.get();
		uavs[2] = probeArgs->uav.get();
		BindComputeViews(context, srvs, uavs);
		context->CSSetShader(probePlaceAdaptiveCompute.get(), nullptr, 0);
		const uint subtileX = (a_width + kProbeSubtile - 1u) / kProbeSubtile;
		const uint subtileY = (a_height + kProbeSubtile - 1u) / kProbeSubtile;
		context->Dispatch((subtileX + 7u) >> 3, (subtileY + 7u) >> 3, 1);
		globals::profiler->EndPass();
		UnbindComputeViews(context, srvs, uavs);

		// trace, same inputs as the per pixel pass
		srvs[0] = texWorkingDepth->srv.get();
		srvs[1] = rts[MASKS].SRV;
		srvs[2] = texRadiance->srv.get();
		srvs[3] = texNoise->srv.get();
		if (dynamicCubemaps.loaded) {
			auto& reflections = globals::game::renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
			srvs[4] = dynamicCubemaps.envTexture->srv.get();
			srvs[5] = reflections.SRV;
		}
		if (dynamicCubemaps.loaded && skylighting.loaded && skylighting.texProbeArray) {
			srvs[6] = skylighting.texProbeArray->srv.get();
		}
		srvs[8] = texNormal->srv.get();
		srvs[9] = probeInfo[current]->SRV();
		uavs[0] = probeRaw->UAV();
		ID3D11ShaderResourceView* envIBLSrv = ibl.loaded && ibl.envIBLTexture ? ibl.envIBLTexture->srv.get() : nullptr;
		context->CSSetShaderResources(76, 1, &envIBLSrv);
		BindComputeViews(context, srvs, uavs);
		context->CSSetShader(probeTraceCompute.get(), nullptr, 0);
		globals::profiler->BeginPass("ScreenSpaceGI::ProbeTrace");
		context->Dispatch(std::min(traceGroups, kDispatchWidth), (traceGroups + kDispatchWidth - 1u) / kDispatchWidth, 1);
		globals::profiler->EndPass();

		srvs[10] = probeArgs->srv.get();
		BindComputeViews(context, srvs, uavs);
		context->CSSetShader(probeTraceAdaptiveCompute.get(), nullptr, 0);
		globals::profiler->BeginPass("ScreenSpaceGI::ProbeAdaptive");
		context->DispatchIndirect(probeArgs->resource.get(), 0);
		globals::profiler->EndPass();
		envIBLSrv = nullptr;
		context->CSSetShaderResources(76, 1, &envIBLSrv);
		UnbindComputeViews(context, srvs, uavs);

		const uint probeThreadGroups = (probeCount * 2u + 63u) / 64u;

		srvs[0] = probeInfo[current]->SRV();
		srvs[1] = probeInfo[previous]->SRV();
		srvs[2] = probeRaw->SRV();
		srvs[3] = probeHistory[previous]->SRV();
		srvs[4] = rts[RE::RENDER_TARGETS::kMOTION_VECTOR].SRV;
		srvs[5] = probeArgs->srv.get();
		srvs[6] = texAdaptiveIndex[current]->srv.get();
		srvs[7] = texAdaptiveIndex[previous]->srv.get();
		uavs[0] = probeHistory[current]->UAV();
		BindComputeViews(context, srvs, uavs);
		context->CSSetShader(probeTemporalCompute.get(), nullptr, 0);
		globals::profiler->BeginPass("ScreenSpaceGI::ProbeTemporal");
		context->Dispatch(probeThreadGroups, 1, 1);
		globals::profiler->EndPass();
		UnbindComputeViews(context, srvs, uavs);

		srvs[0] = probeInfo[current]->SRV();
		srvs[1] = probeHistory[current]->SRV();
		srvs[2] = probeArgs->srv.get();
		uavs[0] = probeFiltered->UAV();
		BindComputeViews(context, srvs, uavs);
		context->CSSetShader(probeSpatialCompute.get(), nullptr, 0);
		globals::profiler->BeginPass("ScreenSpaceGI::ProbeSpatial");
		context->Dispatch(probeThreadGroups, 1, 1);
		globals::profiler->EndPass();
		UnbindComputeViews(context, srvs, uavs);
	}

	// per pixel near field plus interpolated probes, then history
	srvs[0] = texWorkingDepth->srv.get();
	srvs[1] = texNormal->srv.get();
	srvs[2] = texNearField->srv.get();
	srvs[3] = rts[MASKS].SRV;
	srvs[4] = rts[RE::RENDER_TARGETS::kMOTION_VECTOR].SRV;
	srvs[5] = texHistoryGeo[historyGeoWriteIndex ^ 1]->srv.get();
	srvs[6] = texProbeOutput[probeOutputIndex]->srv.get();
	srvs[7] = texProbeFrames[probeOutputIndex]->srv.get();
	srvs[8] = probeInfo[current]->SRV();
	srvs[9] = probeFiltered->SRV();
	srvs[10] = texAdaptiveIndex[current]->srv.get();
	uavs[0] = texProbeOutput[outputWrite]->uav.get();
	uavs[1] = texProbeFrames[outputWrite]->uav.get();
	BindComputeViews(context, srvs, uavs);
	context->CSSetShader(probeResolveCompute.get(), nullptr, 0);
	globals::profiler->BeginPass("ScreenSpaceGI::ProbeResolve");
	context->Dispatch((a_width + 7u) >> 3, (a_height + 7u) >> 3, 1);
	globals::profiler->EndPass();
	UnbindComputeViews(context, srvs, uavs);

	probeIndex = previous;
	probeOutputIndex = outputWrite;
}

ID3D11ShaderResourceView* ScreenSpaceGI::GetDiffuseOutputTexture()
{
	if (!outputReady || !loaded || !settings.Enabled || !settings.ProbeGI || !texProbeOutput[probeOutputIndex])
		return nullptr;
	return texProbeOutput[probeOutputIndex]->srv.get();
}

bool ScreenSpaceGI::UsesCubemapFallback() const
{
	if (!settings.EnableGI || !settings.UseDynamicCubemapsAsFallback || settings.DiffuseCubemapMult <= 0.0f || !globals::features::dynamicCubemaps.loaded)
		return false;
	const auto& effects11 = globals::features::effects11;
	return !(effects11.IsActive() && !effects11.IsHandedOff(E11Handoff::Feature::IBL));
}

ScreenSpaceGI::SharedData ScreenSpaceGI::GetCommonBufferData()
{
	SharedData data{};
	const bool enabled = loaded && settings.Enabled && settings.ProbeGI && !recompileFlag && ShadersOK() && !globals::state->isMapMenuOpen;
	data.Enabled = enabled ? 1u : 0u;
	data.EnableIL = (enabled && settings.EnableGI) ? 1u : 0u;
	data.ReplaceAmbient = (data.EnableIL && UsesCubemapFallback()) ? 1u : 0u;
	data.AOPower = settings.AOPower;
	data.ILSaturation = appliedE11Overlay.active ? userSettings.E11ILSaturation : settings.ILSaturation;
	return data;
}

#undef I18N_KEY_PREFIX
