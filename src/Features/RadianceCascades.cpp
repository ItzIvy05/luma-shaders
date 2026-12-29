#include "RadianceCascades.h"

#include <DDSTextureLoader.h>

#include "Deferred.h"
#include "Features/Effects11.h"
#include "Features/Effects11/SettingManager.h"
#include "Features/IBL.h"
#include "Features/InteriorSun.h"
#include "Features/PhysicalSky.h"
#include "Features/RadianceCascades/ComputePass.h"
#include "Features/Skylighting.h"
#include "Features/TerrainShadows.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Profiler.h"
#include "State.h"
#include "TerrainHeightMap.h"
#include "Utils/DebugSection.h"
#include "Utils/Game.h"
#include "Utils/Serialize.h"
#include "Utils/UI.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RadianceCascades::Settings,
	Enabled,
	ExteriorResolution,
	Quality,
	Thickness,
	Strength,
	AOPower,
	AOSource,
	AOQuality,
	AORadius,
	LightScene,
	Temporal,
	FarLayer,
	FarBounce,
	FarSky,
	FarMeasureAlbedo,
	TracedAmbient,
	ReplaceAmbient,
	InteriorAmbient,
	ExteriorAmbient,
	MultiBounce,
	InteriorLayer,
	InteriorStrength,
	InteriorHalfRate,
	InteriorScreenReach,
	InteriorAmbientBounce,
	E11AOScale,
	E11ILScale)

#define I18N_KEY_PREFIX "feature.radiance_cascades."

namespace
{
	eastl::unique_ptr<Texture2D> MakeTexture(uint w, uint h, DXGI_FORMAT fmt, const char* name, uint mips = 1)
	{
		D3D11_TEXTURE2D_DESC desc = {
			.Width = w,
			.Height = h,
			.MipLevels = mips,
			.ArraySize = 1,
			.Format = fmt,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
		};
		auto tex = eastl::make_unique<Texture2D>(desc, name);
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = fmt,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = mips }
		};
		tex->CreateSRV(srvDesc);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
			.Format = fmt,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};
		tex->CreateUAV(uavDesc);
		return tex;
	}

	/// One view per mip, for passes that write a level while reading another.
	void MakeMipViews(const Texture2D& tex, const char* name, winrt::com_ptr<ID3D11UnorderedAccessView>* uavs, winrt::com_ptr<ID3D11ShaderResourceView>* srvs = nullptr)
	{
		auto device = globals::d3d::device;
		for (uint mip = 0; mip < tex.desc.MipLevels; ++mip) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
				.Format = tex.desc.Format,
				.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MipSlice = mip }
			};
			uavs[mip] = nullptr;
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(tex.resource.get(), &uavDesc, uavs[mip].put()));
			Util::SetResourceName(uavs[mip].get(), "%s UAV mip%u", name, mip);
			if (!srvs)
				continue;
			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
				.Format = tex.desc.Format,
				.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MostDetailedMip = mip, .MipLevels = 1 }
			};
			srvs[mip] = nullptr;
			DX::ThrowIfFailed(device->CreateShaderResourceView(tex.resource.get(), &srvDesc, srvs[mip].put()));
			Util::SetResourceName(srvs[mip].get(), "%s SRV mip%u", name, mip);
		}
	}

	constexpr uint Groups(uint threads, uint groupSize = 8) { return ThreadGroups(threads, groupSize); }

	/// A render target of the engine, or one Deferred put in its place.
	ID3D11ShaderResourceView* TargetSRV(uint target)
	{
		return REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[target].SRV);
	}

	constexpr uint kEnvSkylighting = 1;  // Mirrors kEnv* in Common.hlsli.
	constexpr uint kEnvIBL = 2;

	constexpr const char* kAOSampleCounts[RadianceCascades::kAOQualityCount] = { "8", "12", "16", "24" };
	constexpr float kAOMaxScreenRadius = 0.2f;
	constexpr float kAOMipBias = -4.0f;
	constexpr float kAOMaxSlopeCompensation = 4.0f;
	constexpr float kAOBackfaceThreshold = 0.5f;
	constexpr float kAOFilterDepthSensitivity = 512.0f;
	constexpr float kAOFilterNormalSensitivity = 128.0f;

	uint AOMipCount(uint width, uint height, uint maxMips)
	{
		uint mips = 1;
		while (mips < maxMips && (std::min(width, height) >> mips) >= 32)
			++mips;
		return mips;
	}

	constexpr const char* kPassPrep = "RadianceCascades::Prep";
	constexpr const char* kPassFar = "RadianceCascades::FarLayer";
	constexpr const char* kPassInterior = "RadianceCascades::InteriorLayer";
	constexpr const char* kPassCascades = "RadianceCascades::Cascades";
	constexpr const char* kPassResolve = "RadianceCascades::Resolve";
	constexpr const char* kPassTracedAO = "RadianceCascades::TracedAO";
	constexpr const char* kPassPack = "RadianceCascades::Pack";
	constexpr const char* kPasses[] = { kPassPrep, kPassFar, kPassInterior, kPassCascades, kPassResolve, kPassTracedAO, kPassPack };

	uint HashFrame(uint frame)
	{
		uint seed = frame * 0x9E3779B9u;
		seed ^= seed >> 16;
		seed *= 0x85EBCA6Bu;
		seed ^= seed >> 13;
		seed *= 0xC2B2AE35u;
		return seed ^ (seed >> 16);
	}

	const char* VoxelLightKind(const InteriorVoxels::LightStat& a_light)
	{
		if (a_light.spot) {
			return T(TKEY("voxel_kind_spot"), "spot");
		}
		if (a_light.shadow) {
			return T(TKEY("voxel_kind_shadow"), "shadow");
		}
		return T(TKEY("voxel_kind_point"), "point");
	}
}

void RadianceCascades::RestoreDefaultSettings()
{
	settings = {};
	userSettings = settings;
	ApplyE11Overlay();
}

void RadianceCascades::LoadSettings(json& o_json)
{
	settings = o_json;
	ValidateSettings();
	userSettings = settings;
	ApplyE11Overlay();
}

void RadianceCascades::SaveSettings(json& o_json)
{
	o_json = userSettings;
}

void RadianceCascades::ApplyE11Overlay()
{
	appliedE11Overlay = GetE11Overlay();
	if (appliedE11Overlay.active) {
		settings.Enabled = appliedE11Overlay.enabled;
		settings.AOPower = appliedE11Overlay.aoPower;
		settings.Strength = appliedE11Overlay.strength;
	}
}

bool RadianceCascades::IsManagedByE11() const
{
	const auto& effects11 = globals::features::effects11;
	return effects11.IsActive() && effects11.OwnsFeature(E11Handoff::Feature::RadianceCascades);
}

RadianceCascades::E11Overlay RadianceCascades::GetE11Overlay() const
{
	E11Overlay overlay;
	if (!IsManagedByE11())
		return overlay;
	auto& settingManager = SettingManager::GetSingleton();
	const bool interior = Util::IsInterior();
	overlay.active = true;
	overlay.enabled = settingManager.GetValue<bool>("EnableAmbientOcclusion", "EFFECT");
	const float aoAmount = settingManager.GetValue<float>(interior ? "AOAmountInterior" : "AOAmount", "SSAO_SSIL");
	const float ilAmount = settingManager.GetValue<bool>("UseIndirectLighting", "SSAO_SSIL") ?
	                           settingManager.GetValue<float>(interior ? "ILAmountInterior" : "ILAmount", "SSAO_SSIL") :
	                           0.0f;
	overlay.aoPower = Util::ClampFinite(aoAmount * userSettings.E11AOScale, 1.0f, 0.0f, 6.0f);
	overlay.strength = Util::ClampFinite(ilAmount * userSettings.E11ILScale, 0.0f, 0.0f, 10.0f);
	return overlay;
}

void RadianceCascades::RefreshE11Overlay()
{
	if (GetE11Overlay() == appliedE11Overlay)
		return;
	json document = userSettings;
	LoadSettings(document);
}

void RadianceCascades::ValidateSettings()
{
	settings.ExteriorResolution = std::clamp(settings.ExteriorResolution, (int)kExteriorHalf, (int)kExteriorResolutionCount - 1);
	settings.Quality = std::clamp(settings.Quality, (int)kQualityLow, (int)kQualityCount - 1);
	settings.Thickness = std::clamp(settings.Thickness, 1.0f, 500.0f);
	settings.Strength = std::clamp(settings.Strength, 0.0f, 10.0f);
	settings.AOPower = Util::ClampFinite(settings.AOPower, 1.0f, 0.0f, 6.0f);
	settings.AOSource = std::clamp(settings.AOSource, (int)kAOCascades, (int)kAOSourceCount - 1);
	settings.AOQuality = std::clamp(settings.AOQuality, (int)kAOQualityLow, (int)kAOQualityCount - 1);
	settings.AORadius = Util::ClampFinite(settings.AORadius, 150.0f, 16.0f, 1000.0f);
	settings.E11AOScale = Util::ClampFinite(settings.E11AOScale, 0.25f, 0.0f, 4.0f);
	settings.E11ILScale = Util::ClampFinite(settings.E11ILScale, 0.25f, 0.0f, 4.0f);
	settings.Temporal = std::clamp(settings.Temporal, 0.0f, 0.95f);
	settings.FarBounce = std::clamp(settings.FarBounce, 0.0f, 1.0f);
	settings.FarSky = std::clamp(settings.FarSky, 0.0f, 1.0f);
	settings.TracedAmbient = Util::ClampFinite(settings.TracedAmbient, 1.0f, 0.0f, 1.0f);
	settings.InteriorAmbient = Util::ClampFinite(settings.InteriorAmbient, 0.25f, 0.0f, 1.0f);
	settings.ExteriorAmbient = Util::ClampFinite(settings.ExteriorAmbient, 1.0f, 0.0f, 1.0f);
	settings.MultiBounce = Util::ClampFinite(settings.MultiBounce, 0.5f, 0.0f, 1.0f);
	settings.InteriorStrength = std::clamp(settings.InteriorStrength, 0.0f, 10.0f);
	settings.InteriorScreenReach = Util::ClampFinite(settings.InteriorScreenReach, 256.0f, 0.0f, 2048.0f);
	settings.InteriorAmbientBounce = Util::ClampFinite(settings.InteriorAmbientBounce, 0.0f, 0.0f, 1.0f);
}

void RadianceCascades::DrawSettings()
{
	const auto syncUserSettings = SKSE::stl::scope_exit([this]() noexcept {
		Settings edited = settings;
		if (appliedE11Overlay.active) {
			edited.Enabled = userSettings.Enabled;
			edited.AOPower = userSettings.AOPower;
			edited.Strength = userSettings.Strength;
		}
		userSettings = edited;
	});
	const bool e11Managed = appliedE11Overlay.active;
	if (e11Managed)
		Util::Text::WrappedInfo("%s", T(TKEY("e11_managed"), "The active Effects 11 preset drives Enabled, Indirect Lighting and AO Strength from its [EFFECT] EnableAmbientOcclusion and [SSAO_SSIL] settings. Hand Radiance Cascades GI back on its scene page to use your own values."));

	{
		auto enabledGuard = Util::DisableGuard(e11Managed);
		ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Indirect lighting and ambient occlusion."));

	ImGui::Checkbox(T(TKEY("light_scene"), "Light the Scene"), &settings.LightScene);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("light_scene_tooltip"), "Applies this indirect light and AO to the scene. Off, it still runs so the debug views can be inspected."));

	ImGui::SeparatorText(T(TKEY("ambient"), "Ambient"));
	{
		auto strengthGuard = Util::DisableGuard(e11Managed);
		ImGui::SliderFloat(T(TKEY("indirect_lighting"), "Indirect Lighting"), &settings.Strength, 0.0f, 10.0f, "%.2f");
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("indirect_lighting_tooltip"), "Brightness of all bounced light: from surfaces on screen, from off screen outdoors and from the interior voxels. 1 is one physical bounce. Does not change the AO."));
	ImGui::Checkbox(T(TKEY("replace_ambient"), "Replace Ambient"), &settings.ReplaceAmbient);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("replace_ambient_tooltip"), "The game's flat ambient gives way to light bounced from lamps, fires and lit surfaces, down to the kept shares below. Outdoors the ambient is the sky's light, so it stays whole until Exterior Ambient Kept is lowered."));
	{
		auto replaceGuard = Util::DisableGuard(!settings.ReplaceAmbient);
		ImGui::SliderFloat(T(TKEY("interior_ambient"), "Interior Ambient Kept"), &settings.InteriorAmbient, 0.0f, 1.0f, "%.2f");
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_ambient_tooltip"), "How much of the game's ambient stays indoors while Replace Ambient is on. 0 leaves rooms lit by bounced light alone."));
	{
		auto replaceGuard = Util::DisableGuard(!settings.ReplaceAmbient);
		ImGui::SliderFloat(T(TKEY("exterior_ambient"), "Exterior Ambient Kept"), &settings.ExteriorAmbient, 0.0f, 1.0f, "%.2f");
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("exterior_ambient_tooltip"), "How much of the game's ambient stays outdoors while Replace Ambient is on. Lower it and shade is lit by bounced sunlight instead. Raise Sky Light in the Far Layer to bring the sky back through the traced light."));
	ImGui::SliderFloat(T(TKEY("multi_bounce"), "Extra Bounces"), &settings.MultiBounce, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("multi_bounce_tooltip"), "How much of the indirect light bounces again. Higher carries light further around corners and deeper into rooms."));

	ImGui::SeparatorText(T(TKEY("near_layer"), "Near Layer"));
	{
		const char* qualityNames[kQualityCount] = {
			T(TKEY("quality_low"), "Low"),
			T(TKEY("quality_medium"), "Medium"),
			T(TKEY("quality_high"), "High"),
		};
		ImGui::SliderInt(T(TKEY("quality"), "Quality"), &settings.Quality, 0, kQualityCount - 1, qualityNames[settings.Quality], ImGuiSliderFlags_NoInput);
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("quality_tooltip"), "Rays and depth samples used to gather light from what is on screen. Higher places distant light more precisely."));
	ImGui::SliderFloat(T(TKEY("thickness"), "Thickness"), &settings.Thickness, 1.0f, 500.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("thickness_tooltip"), "How deep surfaces on screen are assumed to be, in game units. Higher blocks more light behind thin objects."));
	ImGui::RadioButton(T(TKEY("ao_source_traced"), "Ray-Traced AO"), &settings.AOSource, kAOTraced);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_source_traced_tooltip"), "CORTAO by Daniel Isheden: traces rays against the depth buffer for every pixel at full resolution. Sharper contact shadows and cleaner AO on curved surfaces such as skin."));
	ImGui::SameLine();
	ImGui::RadioButton(T(TKEY("ao_source_cascades"), "Cascade AO"), &settings.AOSource, kAOCascades);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_source_cascades_tooltip"), "Reuses the indirect light trace at half resolution. Costs nothing extra but is coarser."));
	if (settings.AOSource == kAOTraced && !TracedAOAvailable())
		ImGui::TextColored(ImGui::GetStyle().Colors[ImGuiCol_PlotHistogram], "%s", T(TKEY("ao_traced_unavailable"), "Ray-traced AO inactive: its shaders or occluder table failed to load. Cascade AO is used instead."));
	{
		auto qualityGuard = Util::DisableGuard(settings.AOSource != kAOTraced);
		const char* qualityNames[kAOQualityCount] = {
			T(TKEY("ao_quality_low"), "Low (8 samples)"),
			T(TKEY("ao_quality_medium"), "Medium (12 samples)"),
			T(TKEY("ao_quality_high"), "High (16 samples)"),
			T(TKEY("ao_quality_ultra"), "Ultra (24 samples)"),
		};
		ImGui::SliderInt(T(TKEY("ao_quality"), "AO Quality"), &settings.AOQuality, 0, kAOQualityCount - 1, qualityNames[settings.AOQuality], ImGuiSliderFlags_NoInput);
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_quality_tooltip"), "Depth samples per pixel for ray-traced AO. The main cost of the AO; higher is smoother."));
	{
		auto aoGuard = Util::DisableGuard(e11Managed);
		ImGui::SliderFloat(T(TKEY("ao_power"), "AO Strength"), &settings.AOPower, 0.0f, 6.0f, "%.2f");
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_power_tooltip"), "How dark the AO is. 1 leaves it as traced, higher deepens it, 0 removes it."));
	ImGui::SliderFloat(T(TKEY("ao_radius"), "AO Radius"), &settings.AORadius, 16.0f, 1000.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_radius_tooltip"), "How far away a surface can be and still darken the AO, in game units."));
	ImGui::SliderFloat(T(TKEY("temporal"), "Temporal Smoothing"), &settings.Temporal, 0.0f, 0.95f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("temporal_tooltip"), "How much of the previous frame is kept. Higher hides the probe grid but trails more in motion."));
	ImGui::SliderFloat(T(TKEY("traced_ambient"), "Traced Ambient"), &settings.TracedAmbient, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("traced_ambient_tooltip"), "Dims the game's ambient by how much of the sky and surroundings each surface can see, in place of plain AO. Follows IBL or the directional ambient, and Skylighting. 0 turns it off."));

	ImGui::SeparatorText(T(TKEY("far_layer"), "Far Layer"));
	ImGui::Checkbox(T(TKEY("far_enabled"), "Outdoor Far Layer"), &settings.FarLayer);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("far_enabled_tooltip"), "Light from beyond the screen-space reach, from probes on Skylighting's grid. Needs Skylighting; outdoors only."));
	if (settings.Enabled && settings.FarLayer && !globals::features::skylighting.loaded)
		ImGui::TextColored(ImGui::GetStyle().Colors[ImGuiCol_PlotHistogram], "%s", T(TKEY("far_needs_skylighting"), "Far layer inactive: Skylighting is not loaded."));
	ImGui::Checkbox(T(TKEY("far_measure_albedo"), "Measure Albedo From Screen"), &settings.FarMeasureAlbedo);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("far_measure_albedo_tooltip"), "Light bounced in from off screen takes the average colour of the surfaces on screen, so snow bounces more of it than dark rock. Bounce Albedo is used when this is off."));
	ImGui::SliderFloat(T(TKEY("far_bounce"), "Bounce Albedo"), &settings.FarBounce, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("far_bounce_tooltip"), "How bright the sunlit surroundings are assumed to be. Sets the strength of sunlight bounced in from off screen, such as sunlit ground lighting the underside of a cliff."));
	ImGui::SliderFloat(T(TKEY("far_sky"), "Sky Light"), &settings.FarSky, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("far_sky_tooltip"), "Adds the sky's light to the far layer. Keep at 0 while the game's ambient is still applied, or the sky is counted twice."));
	ImGui::RadioButton(T(TKEY("exterior_half"), "Half Resolution"), &settings.ExteriorResolution, kExteriorHalf);
	ImGui::SameLine();
	ImGui::RadioButton(T(TKEY("exterior_quarter"), "Quarter Resolution"), &settings.ExteriorResolution, kExteriorQuarter);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("exterior_resolution_tooltip"), "Outdoor radiance probes relative to Skylighting's grid. Quarter uses far less memory but blurs light across walls more."));

	ImGui::SeparatorText(T(TKEY("interior_layer"), "Interior Layer"));
	ImGui::Checkbox(T(TKEY("interior_enabled"), "Interior Layer"), &settings.InteriorLayer);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_enabled_tooltip"), "Indoors, lights the scene from the cell's own geometry, so light from lamps, fires and windows reaches what is off screen."));
	ImGui::Checkbox(T(TKEY("interior_half_rate"), "Half-Rate Interior Update"), &settings.InteriorHalfRate);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_half_rate_tooltip"), "Relights the interior voxels on one frame and spreads the bounced light on the next, which about halves their cost. Flickering and moving lights bounce up to two frames later."));
	ImGui::SliderFloat(T(TKEY("interior_strength"), "Interior Strength"), &settings.InteriorStrength, 0.0f, 10.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_strength_tooltip"), "Brightness of light arriving from off screen indoors."));
	ImGui::SliderFloat(T(TKEY("interior_screen_reach"), "Interior Screen Reach"), &settings.InteriorScreenReach, 0.0f, 2048.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_screen_reach_tooltip"), "Indoors, how far in game units light is gathered from what is on screen. Past it, light comes from the interior voxels, so it no longer changes with where the camera looks. 0 gathers from the whole screen."));
	{
		auto bounceGuard = Util::DisableGuard(settings.ReplaceAmbient && settings.LightScene);
		ImGui::SliderFloat(T(TKEY("interior_ambient_bounce"), "Ambient Bounce"), &settings.InteriorAmbientBounce, 0.0f, 1.0f, "%.2f");
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_ambient_bounce_tooltip"), "How much of the game's ambient light bounces indoors. At 0 only light from lamps and fires does; higher brightens rooms evenly. While Replace Ambient is on, the share it keeps bounces instead."));

	if (globals::features::effects11.loaded) {
		ImGui::SeparatorText(T(TKEY("e11_calibration"), "Effects 11 Presets"));
		ImGui::SliderFloat(T(TKEY("e11_ao_scale"), "Preset AO Scale"), &settings.E11AOScale, 0.0f, 4.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("e11_ao_scale_tooltip"), "AO Strength is the preset's AOAmount times this. ENB's occlusion is weaker, so presets set it high."));
		ImGui::SliderFloat(T(TKEY("e11_il_scale"), "Preset IL Scale"), &settings.E11ILScale, 0.0f, 4.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("e11_il_scale_tooltip"), "Indirect Lighting is the preset's ILAmount times this. ENB's indirect light is faint, so presets often set ILAmount to 3 or 5."));
	}

	ValidateSettings();
}

void RadianceCascades::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	ImGui::Text(T(TKEY("output_size"), "Near output: %u x %u"), outputSize[0], outputSize[1]);
	ImGui::Text(T(TKEY("cascade_size"), "Cascade texture: %u x %u"), cascadeTexSize[0], cascadeTexSize[1]);
	ImGui::Text(T(TKEY("far_size"), "Far layer: %u x %u x %u (%s)"), farDims[0], farDims[1], farDims[2],
		FarLayerActive() ? T(TKEY("far_active"), "active") : T(TKEY("far_inactive"), "inactive"));
	ImGui::Text(T(TKEY("interior_status"), "Interior layer: %s"),
		InteriorLayerActive() ? T(TKEY("far_active"), "active") : T(TKEY("far_inactive"), "inactive"));
	if (InteriorLayerActive()) {
		DrawVoxelStats();
	}
	ImGui::Text("%s", ShadersReady() ? T(TKEY("shader_ok"), "Shaders: compiled") : T(TKEY("shader_missing"), "Shaders: failed to compile"));

	static float debugRescale = .3f;
	ImGui::SliderFloat(T(TKEY("view_resize"), "View Resize"), &debugRescale, 0.f, 1.f);
	BUFFER_VIEWER_NODE(texIrradianceAO[current ^ 1], debugRescale)
	BUFFER_VIEWER_NODE(texPacked, debugRescale)
	BUFFER_VIEWER_NODE(texAO[current ^ 1], debugRescale)
	BUFFER_VIEWER_NODE(texAORaw, debugRescale)
	BUFFER_VIEWER_NODE(texRadiance, debugRescale)
	BUFFER_VIEWER_NODE(texCascade[0], debugRescale)
	BUFFER_VIEWER_NODE(texCascade[1], debugRescale)
}

// counted only while this is drawn; the numbers are one or two frames old
void RadianceCascades::DrawVoxelStats()
{
	interiorVoxels.RequestStats();
	const auto& voxels = interiorVoxels.GetStats();
	ImGui::Text(T(TKEY("voxel_grid"), "Voxel grid: %u x %u x %u bricks from %.0f %.0f %.0f"), voxels.grid[0], voxels.grid[1], voxels.grid[2], voxels.origin[0], voxels.origin[1], voxels.origin[2]);
	if (voxels.reach > 0.0f)
		ImGui::Text(T(TKEY("voxel_window"), "The grid follows the camera in a cell of %u x %u x %u bricks and lights %.0f units round it"), voxels.cell[0], voxels.cell[1], voxels.cell[2], voxels.reach);
	ImGui::Text(T(TKEY("voxel_cells"), "Surface bricks: %u of %u, surface cells: %u, default colour: %u, no direct light: %u"), voxels.bricks, voxels.brickCap, voxels.surfaceCells, voxels.defaultAlbedo, voxels.unlitCells);
	ImGui::Text(T(TKEY("voxel_meshes"), "Meshes: %u, triangles: %u, textures waiting: %u"), voxels.meshes, voxels.triangles, voxels.pendingTextures);
	ImGui::Text(T(TKEY("voxel_lights"), "Lights: %u taken, %u hidden, %u outside the grid, %u dropped, brick light slots full: %u"), voxels.taken, voxels.hidden, voxels.outside, voxels.dropped, voxels.claimFails);
	if (!ImGui::BeginTable("##voxelLights", 9, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
		return;
	}
	ImGui::TableSetupColumn(T(TKEY("voxel_col_slot"), "Slot"));
	ImGui::TableSetupColumn(T(TKEY("voxel_col_kind"), "Kind"));
	ImGui::TableSetupColumn(T(TKEY("voxel_col_radius"), "Radius"));
	ImGui::TableSetupColumn(T(TKEY("voxel_col_distance"), "Distance"));
	ImGui::TableSetupColumn(T(TKEY("voxel_col_height"), "Height"));
	ImGui::TableSetupColumn(T(TKEY("voxel_col_fade"), "Fade"));
	ImGui::TableSetupColumn(T(TKEY("voxel_col_reach"), "Cells in reach"));
	ImGui::TableSetupColumn(T(TKEY("voxel_col_visible"), "Visible"));
	ImGui::TableSetupColumn(T(TKEY("voxel_col_lit"), "Lit"));
	ImGui::TableHeadersRow();
	for (const auto& light : voxels.lights) {
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text("%u", light.slot);
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(VoxelLightKind(light));
		ImGui::TableNextColumn();
		ImGui::Text("%.0f", light.radius);
		ImGui::TableNextColumn();
		ImGui::Text("%.0f", light.distance);
		ImGui::TableNextColumn();
		ImGui::Text("%.0f", light.height);
		ImGui::TableNextColumn();
		ImGui::Text("%.2f", light.fade);
		ImGui::TableNextColumn();
		ImGui::Text("%u", light.reach);
		ImGui::TableNextColumn();
		ImGui::Text("%u", light.visible);
		ImGui::TableNextColumn();
		ImGui::Text("%u", light.lit);
	}
	ImGui::EndTable();
}

void RadianceCascades::SetupResources()
{
	ReleaseTextures();  // the render targets may have changed size
	auto device = globals::d3d::device;
	passCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<PassCB>(), "RadianceCascades::PassCB");

	D3D11_SAMPLER_DESC samplerDesc = {
		.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT,
		.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
		.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
		.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
		.MaxAnisotropy = 1,
		.MinLOD = 0,
		.MaxLOD = D3D11_FLOAT32_MAX
	};
	pointSampler = nullptr;
	DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, pointSampler.put()));
	Util::SetResourceName(pointSampler.get(), "RadianceCascades::PointSampler");
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	linearSampler = nullptr;
	DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearSampler.put()));
	Util::SetResourceName(linearSampler.get(), "RadianceCascades::LinearSampler");

	interiorVoxels.SetupResources();
	CompileShaders();
}

void RadianceCascades::SetupTextures()
{
	if (texPacked)
		return;

	D3D11_TEXTURE2D_DESC mainDesc{};
	REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].texture)->GetDesc(&mainDesc);
	const uint width = std::max(1u, mainDesc.Width / 2);
	const uint height = std::max(1u, mainDesc.Height / 2);
	outputSize[0] = width;
	outputSize[1] = height;

	texDepthNormal[0] = MakeTexture(width, height, DXGI_FORMAT_R32G32B32A32_FLOAT, "RadianceCascades::DepthNormalA");
	texDepthNormal[1] = MakeTexture(width, height, DXGI_FORMAT_R32G32B32A32_FLOAT, "RadianceCascades::DepthNormalB");
	texIrradianceAO[0] = MakeTexture(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascades::IrradianceAOA");
	texIrradianceAO[1] = MakeTexture(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascades::IrradianceAOB");
	texHistoryStats[0] = MakeTexture(width, height, DXGI_FORMAT_R11G11B10_FLOAT, "RadianceCascades::HistoryStatsA");
	texHistoryStats[1] = MakeTexture(width, height, DXGI_FORMAT_R11G11B10_FLOAT, "RadianceCascades::HistoryStatsB");
	texMoment[0] = MakeTexture(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascades::MomentA");
	texMoment[1] = MakeTexture(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascades::MomentB");

	const uint mips = Util::MipChainLength(width, height, kSurfaceMips);
	texRadiance = MakeTexture(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascades::Radiance", mips);
	MakeMipViews(*texRadiance, "RadianceCascades::Radiance", uavRadianceMips, srvRadianceMips);
	texSurface = MakeTexture(width, height, DXGI_FORMAT_R32G32_UINT, "RadianceCascades::Surface", mips);
	MakeMipViews(*texSurface, "RadianceCascades::Surface", uavSurfaceMips, srvSurfaceMips);
	// whole tiles of the sparsest probes, so that no cascade's grid is rounded down
	constexpr uint align = kProbeSpacing0 << kProbeMips;
	texProbes = MakeTexture(Groups(width, align) * align / 4, Groups(height, align) * align / 4, DXGI_FORMAT_R32G32B32A32_FLOAT, "RadianceCascades::Probes", kProbeMips);
	MakeMipViews(*texProbes, "RadianceCascades::Probes", uavProbeMips);

	cascadeTexSize[0] = cascadeTexSize[1] = 0;
	for (const auto& layout : kLayouts) {
		for (uint c = 0; c < kMaxCascades; ++c) {
			for (uint axis = 0; axis < 2; ++axis)
				cascadeTexSize[axis] = std::max(cascadeTexSize[axis], ProbeCount(outputSize[axis], c) << TileBits(layout[c].directionBits, axis));
		}
	}
	auto makePair = [this](eastl::unique_ptr<Texture2D>(&pair)[2], const char* nameA, const char* nameB) {
		pair[0] = MakeTexture(cascadeTexSize[0], cascadeTexSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, nameA);
		pair[1] = MakeTexture(cascadeTexSize[0], cascadeTexSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, nameB);
	};
	makePair(texCascade, "RadianceCascades::CascadeA", "RadianceCascades::CascadeB");
	makePair(texCascadeMoment, "RadianceCascades::CascadeMomentA", "RadianceCascades::CascadeMomentB");
	makePair(texCascadeOpen, "RadianceCascades::CascadeOpenA", "RadianceCascades::CascadeOpenB");

	albedoAverage = eastl::make_unique<StructuredBuffer>(StructuredBufferDesc<float4>((uint64_t)1, true, false), 1u, "RadianceCascades::AlbedoAverage");
	albedoAverage->CreateSRV();
	albedoAverage->CreateUAV();
	albedoOwner = nullptr;

	hasHistory = false;
	// last, as it marks the textures as made
	texPacked = MakeTexture(mainDesc.Width, mainDesc.Height, DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascades::Packed");
}

void RadianceCascades::ReleaseTextures()
{
	interiorVoxels.Reset();
	if (!texPacked)
		return;
	for (auto* pair : { texDepthNormal, texIrradianceAO, texHistoryStats, texMoment, texCascade, texCascadeMoment, texCascadeOpen, texCascadeEnv, texAmbient, texAO }) {
		pair[0] = nullptr;
		pair[1] = nullptr;
	}
	texPacked = nullptr;
	texPackedAmbient = nullptr;
	texRadiance = nullptr;
	texSurface = nullptr;
	texProbes = nullptr;
	texAOPacked = nullptr;
	texAORaw = nullptr;
	texAOFiltered = nullptr;
	texFar = nullptr;
	std::ranges::fill(uavRadianceMips, nullptr);
	std::ranges::fill(srvRadianceMips, nullptr);
	std::ranges::fill(uavSurfaceMips, nullptr);
	std::ranges::fill(srvSurfaceMips, nullptr);
	std::ranges::fill(uavProbeMips, nullptr);
	std::ranges::fill(uavAOPackedMips, nullptr);
	albedoAverage = nullptr;
	aoCB = nullptr;
	aoOccluderTable = nullptr;
	aoSetupDone = false;
	hasHistory = false;
	ambientHasHistory = false;
}

void RadianceCascades::DataLoaded()
{
	interiorVoxels.RegisterEvents();
}

void RadianceCascades::SetupAmbientResources()
{
	if (texPackedAmbient)
		return;
	texCascadeEnv[0] = MakeTexture(cascadeTexSize[0], cascadeTexSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascades::CascadeEnvA");
	texCascadeEnv[1] = MakeTexture(cascadeTexSize[0], cascadeTexSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascades::CascadeEnvB");
	texAmbient[0] = MakeTexture(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascades::AmbientA");
	texAmbient[1] = MakeTexture(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascades::AmbientB");
	texPackedAmbient = MakeTexture(texPacked->desc.Width, texPacked->desc.Height, DXGI_FORMAT_R10G10B10A2_UNORM, "RadianceCascades::PackedAmbient");
}

void RadianceCascades::SetupAOResources()
{
	if (aoSetupDone)
		return;
	aoSetupDone = true;

	auto device = globals::d3d::device;
	const uint width = texPacked->desc.Width;
	const uint height = texPacked->desc.Height;
	aoMips = AOMipCount(width, height, kAOMaxMips);
	texAOPacked = MakeTexture(width, height, DXGI_FORMAT_R32_UINT, "RadianceCascades::AOPacked", aoMips);
	MakeMipViews(*texAOPacked, "RadianceCascades::AOPacked", uavAOPackedMips);
	texAORaw = MakeTexture(width, height, DXGI_FORMAT_R8_UNORM, "RadianceCascades::AORaw");
	texAOFiltered = MakeTexture(width, height, DXGI_FORMAT_R8_UNORM, "RadianceCascades::AOFiltered");
	texAO[0] = MakeTexture(width, height, DXGI_FORMAT_R16G16_FLOAT, "RadianceCascades::AOA");
	texAO[1] = MakeTexture(width, height, DXGI_FORMAT_R16G16_FLOAT, "RadianceCascades::AOB");
	aoCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<AOCB>(), "RadianceCascades::AOCB");

	winrt::com_ptr<ID3D11Resource> table;
	aoOccluderTable = nullptr;
	if (FAILED(DirectX::CreateDDSTextureFromFile(device, L"Data\\Shaders\\RadianceCascades\\CORTAO\\OccluderLUT16.dds", table.put(), aoOccluderTable.put()))) {
		aoOccluderTable = nullptr;
		logger::warn("[RadianceCascades] The traced AO's occluder table failed to load; AO falls back to the cascades.");
		return;
	}
	Util::SetResourceName(table.get(), "RadianceCascades::AOOccluderTable");
	Util::SetResourceName(aoOccluderTable.get(), "RadianceCascades::AOOccluderTable SRV");
}

void RadianceCascades::SetupFarResources()
{
	if (!settings.FarLayer || Util::IsInterior()) {
		texFar = nullptr;
		return;
	}
	const uint div = settings.ExteriorResolution == kExteriorQuarter ? 4u : 2u;
	const uint dims[3] = { 256u / div, 256u / div, 128u / div };  // Skylighting's probe grid per axis, divided.
	if (texFar && dims[0] == farDims[0])
		return;

	std::copy(std::begin(dims), std::end(dims), farDims);
	D3D11_TEXTURE3D_DESC desc = {
		.Width = farDims[0],
		.Height = farDims[1],
		.Depth = farDims[2] * 6,
		.MipLevels = 1,
		.Format = DXGI_FORMAT_R11G11B10_FLOAT,
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
	};
	texFar = eastl::make_unique<Texture3D>(desc, "RadianceCascades::FarLayer");
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
		.Format = desc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D,
		.Texture3D = { .MostDetailedMip = 0, .MipLevels = 1 }
	};
	texFar->CreateSRV(srvDesc);
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
		.Format = desc.Format,
		.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D,
		.Texture3D = { .MipSlice = 0, .FirstWSlice = 0, .WSize = desc.Depth }
	};
	texFar->CreateUAV(uavDesc);
}

void RadianceCascades::ClearShaderCache()
{
	CompileShaders();
}

void RadianceCascades::CompileShaders()
{
	std::vector<std::pair<const char*, const char*>> environmentDefines;
	if (globals::features::skylighting.loaded)
		environmentDefines.push_back({ "SKYLIGHTING", "" });
	if (globals::features::ibl.loaded)
		environmentDefines.push_back({ "IBL", "" });
	if (globals::features::physicalSky.loaded)
		environmentDefines.push_back({ "PHYSICAL_SKY", "" });
	auto firstDefines = environmentDefines;
	firstDefines.push_back({ "CASCADE0", "" });
	auto topDefines = environmentDefines;
	topDefines.push_back({ "CASCADE_TOP", "" });

	prepCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\PrepCS.hlsl", environmentDefines);
	downsampleCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\DownsampleCS.hlsl");
	cascadeCS[kStageFirst] = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\CascadeCS.hlsl", firstDefines);
	cascadeCS[kStageMiddle] = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\CascadeCS.hlsl");
	cascadeCS[kStageTop] = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\CascadeCS.hlsl", topDefines);
	resolveCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\ResolveCS.hlsl");
	packCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\PackCS.hlsl");
	farCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\FarUpdateCS.hlsl", environmentDefines);
	albedoCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\AlbedoCS.hlsl");
	aoPrepassCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\CORTAO\\PrepassCS.hlsl");
	for (int quality = 0; quality < kAOQualityCount; ++quality)
		aoMainCS[quality] = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\CORTAO\\MainCS.hlsl", { { "CORTAO_SAMPLE_COUNT", kAOSampleCounts[quality] } });
	aoFilterCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\CORTAO\\FilterCS.hlsl");
	aoTemporalCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\CORTAO\\TemporalCS.hlsl");
	interiorVoxels.CompileShaders();

	if (!ShadersReady())
		logger::warn("[RadianceCascades] A near layer shader failed to compile; the feature stays inactive.");
	if (!TracedAOAvailable())
		logger::warn("[RadianceCascades] The traced AO cannot run (shader compile or occluder table); AO falls back to the cascades.");
	if (!interiorVoxels.ShadersReady())
		logger::warn("[RadianceCascades] An interior voxel shader failed to compile; the near layer runs without the interior layer.");
	if (!farCS)
		logger::warn("[RadianceCascades] The far layer shader failed to compile; the near layer runs without it.");
	if (!albedoCS)
		logger::warn("[RadianceCascades] The albedo shader failed to compile; off-screen bounce uses the Bounce Albedo setting.");
}

bool RadianceCascades::ShadersReady() const
{
	return prepCS && downsampleCS && resolveCS && packCS && std::ranges::all_of(cascadeCS, [](const auto& shader) { return shader != nullptr; });
}

bool RadianceCascades::TracedAOAvailable() const
{
	if (!aoPrepassCS || !aoFilterCS || !aoTemporalCS || (aoSetupDone && !aoOccluderTable))
		return false;
	return std::ranges::all_of(aoMainCS, [](const auto& shader) { return shader != nullptr; });
}

bool RadianceCascades::FarLayerActive() const
{
	const auto& skylighting = globals::features::skylighting;
	return settings.FarLayer && farCS && texFar && !Util::IsInterior() &&
	       skylighting.loaded && skylighting.texProbeArray && skylighting.texShadowVisibility;
}

bool RadianceCascades::TerrainHeightmapReady() const
{
	return !Util::IsInterior() && globals::features::terrainShadows.loaded && globals::terrainHeightMap && globals::terrainHeightMap->IsReady() && globals::terrainHeightMap->GetSRV();
}

bool RadianceCascades::InteriorLayerActive() const
{
	const auto* tes = RE::TES::GetSingleton();
	return settings.InteriorLayer && tes && tes->interiorCell && interiorVoxels.ShadersReady() && globals::features::lightLimitFix.loaded;
}

float RadianceCascades::AmbientKept() const
{
	if (!settings.ReplaceAmbient || !LightsScene())
		return 1.0f;
	if (!Util::IsInterior())
		return settings.ExteriorAmbient;
	return InteriorLayerLights() ? settings.InteriorAmbient : 1.0f;
}

bool RadianceCascades::LightsScene() const
{
	return loaded && settings.Enabled && settings.LightScene && ShadersReady();
}

ID3D11ShaderResourceView* RadianceCascades::GetCompositeSRV() const
{
	return packedReady ? texPacked->srv.get() : nullptr;
}

ID3D11ShaderResourceView* RadianceCascades::GetCompositeAmbientSRV() const
{
	return packedReady && ambientReady ? texPackedAmbient->srv.get() : nullptr;
}

RadianceCascades::CommonBufferData RadianceCascades::GetCommonBufferData() const
{
	const bool replace = settings.ReplaceAmbient && LightsScene() && !globals::state->isMapMenuOpen;
	const auto cover = AmbientCover();
	return { replace ? 1u : 0u, replace ? AmbientKept() : 1.0f, cover.centre, cover.fade };
}

RadianceCascades::PassCB RadianceCascades::FillConstants(bool traceAmbient)
{
	// Dynamic resolution: the engine draws into the top-left of its targets.
	const float2 fullSize{ (float)globals::game::graphicsState->screenWidth, (float)globals::game::graphicsState->screenHeight };
	const float2 fullDyn = Util::ConvertToDynamic(fullSize, true);
	const float2 halfDyn = Util::ConvertToDynamic(float2{ (float)outputSize[0], (float)outputSize[1] }, true);
	const auto& projMat = globals::game::frameBufferCached.GetCameraProj();

	PassCB cb{};
	cb.NDCToViewMul[0] = 2.0f / projMat(0, 0);
	cb.NDCToViewMul[1] = -2.0f / projMat(1, 1);
	cb.NDCToViewAdd[0] = -1.0f / projMat(0, 0);
	cb.NDCToViewAdd[1] = 1.0f / projMat(1, 1);
	cb.WorkSize[0] = std::max(1u, (uint)halfDyn.x);
	cb.WorkSize[1] = std::max(1u, (uint)halfDyn.y);
	cb.RcpWorkSize[0] = 1.0f / cb.WorkSize[0];
	cb.RcpWorkSize[1] = 1.0f / cb.WorkSize[1];
	cb.FullUVScale[0] = fullDyn.x / fullSize.x;
	cb.FullUVScale[1] = fullDyn.y / fullSize.y;
	cb.RcpTextureSize[0] = 1.0f / outputSize[0];
	cb.RcpTextureSize[1] = 1.0f / outputSize[1];
	cb.FullSize[0] = std::min((uint)std::ceil(fullDyn.x), texPacked->desc.Width);
	cb.FullSize[1] = std::min((uint)std::ceil(fullDyn.y), texPacked->desc.Height);

	cb.Thickness = settings.Thickness;
	cb.Strength = settings.Strength;
	cb.AOPower = settings.AOPower;
	cb.AORadius = settings.AORadius;
	cb.FrameIndex = globals::state->frameCount;
	cb.HistoryWeight = hasHistory ? settings.Temporal : 0.0f;
	// Every work pixel of a cascade-0 cell holds the probe once in four frames; a longer cycle crawls across surfaces.
	static constexpr float kProbeJitter[4][2] = { { -0.5f, -0.5f }, { 0.5f, 0.5f }, { 0.5f, -0.5f }, { -0.5f, 0.5f } };
	const auto& probeJitter = kProbeJitter[globals::state->frameCount % 4];
	cb.ProbeJitter[0] = probeJitter[0];
	cb.ProbeJitter[1] = probeJitter[1];
	const float2 jitter = { globals::features::upscaling.jitter.x / fullDyn.x, globals::features::upscaling.jitter.y / fullDyn.y };
	cb.JitterShift[0] = (jitter.x - previousJitter.x) * cb.WorkSize[0];
	cb.JitterShift[1] = (jitter.y - previousJitter.y) * cb.WorkSize[1];
	previousJitter = jitter;

	cb.FarEnabled = FarLayerActive() ? 1u : 0u;
	std::copy(std::begin(farDims), std::end(farDims), cb.FarDims);
	cb.FarBounce = settings.FarBounce;
	cb.FarSky = settings.FarSky;
	cb.TerrainBound = cb.FarEnabled && TerrainHeightmapReady() ? 1u : 0u;
	if (cb.TerrainBound) {
		const float2 posRange = globals::terrainHeightMap->GetPosRange();
		cb.TerrainHeightRange[0] = posRange.x;
		cb.TerrainHeightRange[1] = posRange.y;
	}
	cb.MeasureAlbedo = cb.FarEnabled && settings.FarMeasureAlbedo && albedoCS ? 1u : 0u;
	const void* world = nullptr;
	if (cb.MeasureAlbedo) {
		if (auto tes = RE::TES::GetSingleton())
			world = tes->GetRuntimeData2().worldSpace;
	}
	cb.AlbedoReset = !world || world != albedoOwner ? 1u : 0u;
	albedoOwner = world;

	cb.InteriorStrength = settings.InteriorStrength;
	if (settings.ReplaceAmbient && LightsScene())
		cb.AmbientBounce = AmbientKept();
	else
		cb.AmbientBounce = InteriorLayerLights() ? settings.InteriorAmbientBounce : 1.0f;
	cb.MultiBounce = hasHistory ? settings.MultiBounce / std::max(settings.Strength, 1.0f) : 0.0f;

	const auto& skylighting = globals::features::skylighting;
	const auto& ibl = globals::features::ibl;
	cb.AmbientAmount = traceAmbient ? settings.TracedAmbient : 0.0f;
	if (traceAmbient && skylighting.loaded && skylighting.texProbeArray && !Util::IsInterior())
		cb.EnvFlags |= kEnvSkylighting;
	if (ibl.loaded && ibl.envIBLTexture && ibl.skyIBLTexture)
		cb.EnvFlags |= kEnvIBL;
	return cb;
}

void RadianceCascades::Draw()
{
	packedReady = false;
	ambientReady = false;
	probeSources = {};

	auto& saoBlur = globals::game::imageSpaceManager->GetRuntimeData().BSImagespaceShaderISSAOBlurH;
	if (saoBlur) {
		if (!gameSAO)
			gameSAO = saoBlur->enableSAO;
		saoBlur->enableSAO = LightsScene() && !globals::state->isMapMenuOpen ? false : *gameSAO;
	}

	if (!settings.Enabled || !ShadersReady() || globals::state->isMapMenuOpen) {
		hasHistory = false;
		ambientHasHistory = false;
		if (!settings.Enabled)
			ReleaseTextures();
		for (const char* pass : kPasses)
			globals::profiler->MarkPassSkipped(pass);
		return;
	}

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascades");

	SetupTextures();
	SetupFarResources();
	const bool traceAmbient = settings.TracedAmbient > 0.0f && LightsScene();
	if (traceAmbient)
		SetupAmbientResources();
	if (globals::state->ShouldResetHistory() || (traceAmbient && !ambientHasHistory))
		hasHistory = false;
	ambientHasHistory = traceAmbient;
	PassCB cb = FillConstants(traceAmbient);

	auto context = globals::d3d::context;
	const auto& ibl = globals::features::ibl;
	const auto& physicalSky = globals::features::physicalSky;
	const bool envIBL = (cb.EnvFlags & kEnvIBL) != 0;
	ID3D11Buffer* passBuffer = passCB->CB();
	ID3D11Buffer* sharedBuffers[] = { globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
	ID3D11SamplerState* samplers[] = { pointSampler.get(), linearSampler.get() };
	ID3D11ShaderResourceView* sunTransmittance = physicalSky.loaded && physicalSky.texTrLut ? physicalSky.texTrLut->srv.get() : nullptr;
	ID3D11ShaderResourceView* iblSRVs[] = { envIBL ? ibl.envIBLTexture->srv.get() : nullptr, envIBL ? ibl.skyIBLTexture->srv.get() : nullptr };
	context->CSSetConstantBuffers(1, 1, &passBuffer);
	context->CSSetConstantBuffers(5, 2, sharedBuffers);
	context->CSSetSamplers(0, 2, samplers);
	context->CSSetShaderResources(61, 1, &sunTransmittance);
	context->CSSetShaderResources(76, 2, iblSRVs);

	DrawPrep(cb);
	if (cb.FarEnabled)
		DrawFarLayer(cb);
	else
		globals::profiler->MarkPassSkipped(kPassFar);
	if (InteriorLayerActive()) {
		DrawInterior(cb);
	} else {
		globals::profiler->MarkPassSkipped(kPassInterior);
		interiorVoxels.Reset();
	}
	const int newest = DrawCascades(cb, traceAmbient);
	DrawResolve(cb, newest, traceAmbient);
	if (LightsScene()) {
		cb.DetailAO = DrawTracedAO(cb) ? 1u : 0u;
		DrawPack(cb, traceAmbient);
	} else {
		globals::profiler->MarkPassSkipped(kPassTracedAO);
		globals::profiler->MarkPassSkipped(kPassPack);
	}

	hasHistory = true;
	current ^= 1;

	ID3D11Buffer* nullBuffer = nullptr;
	ID3D11SamplerState* nullSamplers[2] = {};
	ID3D11ShaderResourceView* nullSRVs[2] = {};
	context->CSSetConstantBuffers(1, 1, &nullBuffer);
	context->CSSetSamplers(0, 2, nullSamplers);
	context->CSSetShaderResources(61, 1, nullSRVs);
	context->CSSetShaderResources(76, 2, nullSRVs);
	context->CSSetShader(nullptr, nullptr, 0);
}

void RadianceCascades::DrawPrep(const PassCB& cb)
{
	TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascades - Prep");
	const Profiler::ScopedPass timing(*globals::profiler, kPassPrep);
	auto context = globals::d3d::context;
	const auto& skylighting = globals::features::skylighting;
	ID3D11ShaderResourceView* skyProbes = skylighting.loaded && skylighting.texProbeArray ? skylighting.texProbeArray->srv.get() : nullptr;
	const uint width = cb.WorkSize[0];
	const uint height = cb.WorkSize[1];
	auto* depthNormal = texDepthNormal[current].get();

	// the ambient taken out of the lit scene has Skylighting's occlusion whether or not the cascades trace it
	PassCB prep = cb;
	prep.EnvFlags |= skyProbes ? kEnvSkylighting : 0u;
	const auto cover = AmbientCover();
	prep.InteriorCover = cover.centre;
	prep.InteriorFade = cover.fade;
	passCB->Update(prep);
	// under dynamic resolution only the top-left is written, and the rest must not reach the mips
	if (width < outputSize[0] || height < outputSize[1]) {
		const float zero[4] = {};
		context->ClearUnorderedAccessViewFloat(uavRadianceMips[0].get(), zero);
	}
	ComputePass(prepCS.get(),
		{ Util::GetCurrentSceneDepthSRV(), TargetSRV(NORMALROUGHNESS), TargetSRV(globals::deferred->forwardRenderTargets[0]), TargetSRV(ALBEDO), TargetSRV(MASKS), texIrradianceAO[current ^ 1]->srv.get(),
			TargetSRV(RE::RENDER_TARGETS::kMOTION_VECTOR), skyProbes, texDepthNormal[current ^ 1]->srv.get(), TargetSRV(MASKS2) },
		{ depthNormal->uav.get(), uavRadianceMips[0].get(), uavSurfaceMips[0].get() })
		.Dispatch(Groups(width), Groups(height));

	for (uint mip = 1; mip < texSurface->desc.MipLevels; ++mip) {
		// two texels past the region in use: rounding, and the neighbour a filtered read takes in
		ComputePass(downsampleCS.get(), { srvRadianceMips[mip - 1].get(), srvSurfaceMips[mip - 1].get(), depthNormal->srv.get(), srvSurfaceMips[0].get() },
			{ uavRadianceMips[mip].get(), uavSurfaceMips[mip].get(), mip >= 2 ? uavProbeMips[mip - 2].get() : nullptr })
			.Dispatch(Groups((width >> mip) + 2), Groups((height >> mip) + 2));
	}

	if (cb.MeasureAlbedo)
		ComputePass(albedoCS.get(), { depthNormal->srv.get(), TargetSRV(ALBEDO) }, { albedoAverage->UAV() }).Dispatch(1, 1);
}

void RadianceCascades::DrawFarLayer(const PassCB& cb)
{
	TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascades - Far Layer");
	const Profiler::ScopedPass timing(*globals::profiler, kPassFar);
	const auto& skylighting = globals::features::skylighting;
	passCB->Update(cb);
	ComputePass(farCS.get(), { skylighting.texProbeArray->srv.get(), skylighting.texShadowVisibility->srv.get(), albedoAverage->SRV(), cb.TerrainBound ? globals::terrainHeightMap->GetSRV() : nullptr }, { texFar->uav.get() }).Dispatch(Groups(farDims[0], 4), Groups(farDims[1], 4), Groups(farDims[2], 4));

	probeSources.farLayer = texFar->srv.get();
	std::copy(std::begin(farDims), std::end(farDims), probeSources.farDims);
	probeSources.farSky = settings.FarSky;
}

void RadianceCascades::DrawInterior(PassCB& cb)
{
	TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascades - Interior Layer");
	const Profiler::ScopedPass timing(*globals::profiler, kPassInterior);
	// at half rate, lit on even frames and gathered on odd ones
	const bool lit = !settings.InteriorHalfRate || (globals::state->frameCount & 1u) == 0;
	if (!interiorVoxels.Update(RE::TES::GetSingleton()->interiorCell, lit))
		return;
	const bool both = !settings.InteriorHalfRate || interiorVoxels.NeedsFullUpdate();
	if (both || lit)
		interiorVoxels.Relight(settings.MultiBounce, globals::features::interiorSun.IsActiveInteriorSun());
	if (both || !lit)
		interiorVoxels.Gather();
	const auto cover = interiorVoxels.GetCover();
	cb.InteriorCover = cover.centre;
	cb.InteriorFade = cover.fade;
	cb.InteriorReach = settings.InteriorScreenReach;
}

int RadianceCascades::DrawCascades(PassCB& cb, bool traceAmbient)
{
	TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascades - Cascades");
	const Profiler::ScopedPass timing(*globals::profiler, kPassCascades);
	auto context = globals::d3d::context;
	const auto& skylighting = globals::features::skylighting;

	ID3D11ShaderResourceView* skyProbes = (cb.EnvFlags & kEnvSkylighting) != 0 ? skylighting.texProbeArray->srv.get() : nullptr;
	ID3D11ShaderResourceView* farLayer = cb.FarEnabled ? texFar->srv.get() : nullptr;
	ID3D11ShaderResourceView* zenith = cb.FarEnabled && skylighting.texZenithOcclusion ? skylighting.texZenithOcclusion->srv.get() : nullptr;
	std::array<ID3D11ShaderResourceView*, 4> voxelSRVs{};
	ID3D11Buffer* voxelCB = nullptr;
	if (cb.InteriorCover > 0.0f) {
		voxelSRVs = interiorVoxels.CascadeSRVs();
		voxelCB = interiorVoxels.CB();
	}
	context->CSSetShaderResources(13, 1, &skyProbes);
	context->CSSetShaderResources(14, 1, &farLayer);
	context->CSSetShaderResources(19, 1, &zenith);
	context->CSSetShaderResources(21, (UINT)voxelSRVs.size(), voxelSRVs.data());
	context->CSSetConstantBuffers(2, 1, &voxelCB);

	const float diagonal = std::hypot((float)cb.WorkSize[0], (float)cb.WorkSize[1]);
	int count = 2;
	while (count < (int)kMaxCascades && IntervalStart(count) < diagonal)
		++count;

	const auto& layout = kLayouts[settings.Quality];
	int write = 0;
	for (int c = count - 1; c >= 0; --c) {
		const bool top = c + 1 == count;
		const uint bits = layout[c].directionBits;
		const uint sharedBits = c > 0 ? bits - layout[c - 1].directionBits : bits;
		uint groups[2];
		for (uint axis = 0; axis < 2; ++axis) {
			cb.TileBits[axis] = TileBits(bits, axis);
			cb.ParentTileBits[axis] = top ? 0 : TileBits(layout[c + 1].directionBits, axis);
			cb.SiblingBits[axis] = TileBits(sharedBits, axis);
			cb.ParentProbes[axis] = ProbeCount(cb.WorkSize[axis], c + 1);
			groups[axis] = Groups(ProbeCount(cb.WorkSize[axis], c) << cb.TileBits[axis]);
		}
		cb.CascadeIndex = (uint)c;
		cb.StepCount = layout[c].steps;
		// the first cascade's steps are even, the others' grow with the distance
		const float start = IntervalStart(c);
		const float end = IntervalStart(c + 1);
		cb.IntervalStart = start;
		cb.StepGrowth = c == 0 ? 1.0f : std::pow(end / start, 1.0f / cb.StepCount);
		cb.StepLength = c == 0 ? end / cb.StepCount : 0.0f;
		passCB->Update(cb);

		const int parent = write ^ 1;
		ComputePass(cascadeCS[c == 0 ? kStageFirst : (top ? kStageTop : kStageMiddle)].get(),
			{ texDepthNormal[current]->srv.get(), texRadiance->srv.get(), texSurface->srv.get(), top ? nullptr : texCascade[parent]->srv.get(), top ? nullptr : texCascadeMoment[parent]->srv.get(),
				top ? nullptr : texCascadeOpen[parent]->srv.get(), traceAmbient && !top ? texCascadeEnv[parent]->srv.get() : nullptr, texProbes->srv.get() },
			{ texCascade[write]->uav.get(), texCascadeMoment[write]->uav.get(), traceAmbient ? texCascadeEnv[write]->uav.get() : nullptr, c > 0 ? texCascadeOpen[write]->uav.get() : nullptr })
			.Dispatch(groups[0], groups[1]);
		write ^= 1;
	}
	probeSources.cascade1 = texCascade[write]->srv.get();
	probeSources.cascade1Open = texCascadeOpen[write]->srv.get();
	probeSources.cascade1Moment = texCascadeMoment[write]->srv.get();

	ID3D11ShaderResourceView* nullSRVs[12] = {};
	ID3D11Buffer* nullBuffer = nullptr;
	context->CSSetShaderResources(13, ARRAYSIZE(nullSRVs), nullSRVs);
	context->CSSetConstantBuffers(2, 1, &nullBuffer);
	return write ^ 1;
}

void RadianceCascades::DrawResolve(const PassCB& cb, int newest, bool traceAmbient)
{
	TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascades - Resolve");
	const Profiler::ScopedPass timing(*globals::profiler, kPassResolve);
	const int previous = current ^ 1;
	// each group writes 6x6 pixels and shares the ring round them
	ComputePass(resolveCS.get(),
		{ texDepthNormal[current]->srv.get(), texCascade[newest]->srv.get(), texIrradianceAO[previous]->srv.get(), TargetSRV(RE::RENDER_TARGETS::kMOTION_VECTOR), texDepthNormal[previous]->srv.get(), srvSurfaceMips[0].get(),
			texHistoryStats[previous]->srv.get(), texCascadeMoment[newest]->srv.get(), texMoment[previous]->srv.get(), traceAmbient ? texCascadeEnv[newest]->srv.get() : nullptr, traceAmbient ? texAmbient[previous]->srv.get() : nullptr, TargetSRV(MASKS) },
		{ texIrradianceAO[current]->uav.get(), texHistoryStats[current]->uav.get(), texMoment[current]->uav.get(), traceAmbient ? texAmbient[current]->uav.get() : nullptr })
		.Dispatch(Groups(cb.WorkSize[0], 6), Groups(cb.WorkSize[1], 6));
}

bool RadianceCascades::DrawTracedAO(PassCB& cb)
{
	if (settings.AOSource == kAOTraced && TracedAOAvailable())
		SetupAOResources();
	if (settings.AOSource != kAOTraced || !TracedAOAvailable()) {
		globals::profiler->MarkPassSkipped(kPassTracedAO);
		return false;
	}

	TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascades - Traced AO");
	const Profiler::ScopedPass timing(*globals::profiler, kPassTracedAO);
	auto context = globals::d3d::context;
	const uint width = cb.FullSize[0];
	const uint height = cb.FullSize[1];
	const uint packedResolution = width | (height << 16);
	const auto& projMat = globals::game::frameBufferCached.GetCameraProj();
	const float projX = projMat(0, 0);
	const float projY = projMat(1, 1);
	const uint seed = HashFrame(globals::state->frameCount);
	const float apparentRadius = 2.0f * kAOMaxScreenRadius / projY;

	AOCB ao{};
	ao.PrepassPackedResolution = packedResolution;
	ao.DepthScale = 1.0f;
	ao.DepthOffset = 0.0f;
	ao.PrepassSeed = seed;
	ao.MipCount = AOMipCount(width, height, aoMips);
	ao.PackedResolution = packedResolution;
	ao.RandomSeed = seed;
	ao.NormalBias = std::sqrt(2.0f) / (projX * (float)width);
	ao.Radius = settings.AORadius;
	ao.UnprojectParams[0] = cb.NDCToViewMul[0];
	ao.UnprojectParams[1] = cb.NDCToViewMul[1];
	ao.UnprojectParams[2] = cb.NDCToViewAdd[0];
	ao.UnprojectParams[3] = cb.NDCToViewAdd[1];
	ao.ProjectionParams[0] = 0.5f * projX;
	ao.ProjectionParams[1] = -0.5f * projY;
	ao.ProjectionParams[2] = -0.5f;
	ao.ProjectionParams[3] = -0.5f;
	ao.MaxApparentCircleRadiusCoefficient = apparentRadius / std::sqrt(apparentRadius * apparentRadius + 1.0f);
	ao.MipBias = std::log2(projY * (float)height * 0.5f) + kAOMipBias;
	ao.InverseMaxSlopeCompensation = 1.0f / kAOMaxSlopeCompensation;
	ao.BackfaceThreshold = kAOBackfaceThreshold;
	ao.FilterPackedResolution = packedResolution;
	ao.DepthSensitivity = kAOFilterDepthSensitivity;
	ao.NormalSensitivity = kAOFilterNormalSensitivity;
	aoCB->Update(ao);

	ID3D11Buffer* aoBuffer = aoCB->CB();
	context->CSSetConstantBuffers(1, 1, &aoBuffer);
	ID3D11UnorderedAccessView* packedUAVs[kAOMaxMips] = {};
	for (uint mip = 0; mip < ao.MipCount; ++mip)
		packedUAVs[mip] = uavAOPackedMips[mip].get();
	ComputePass(aoPrepassCS.get(), { Util::GetCurrentSceneDepthSRV(), TargetSRV(NORMALROUGHNESS) }, packedUAVs).Dispatch(Groups(width), Groups(height));
	ComputePass(aoMainCS[settings.AOQuality].get(), { texAOPacked->srv.get(), TargetSRV(NORMALROUGHNESS), aoOccluderTable.get() }, { texAORaw->uav.get() }).Dispatch(Groups(width, 16), Groups(height, 16));
	ComputePass(aoFilterCS.get(), { texAOPacked->srv.get(), texAORaw->srv.get() }, { texAOFiltered->uav.get() }).Dispatch(Groups(width, 16), Groups(height, 16));

	const uint frame = globals::state->frameCount;
	cb.DetailAOHistory = hasHistory && frame - aoHistoryFrame <= 1u ? settings.Temporal : 0.0f;
	aoHistoryFrame = frame;
	passCB->Update(cb);
	ID3D11Buffer* passBuffer = passCB->CB();
	context->CSSetConstantBuffers(1, 1, &passBuffer);
	ComputePass(aoTemporalCS.get(), { texAOPacked->srv.get(), texAOFiltered->srv.get(), texAO[current ^ 1]->srv.get(), TargetSRV(RE::RENDER_TARGETS::kMOTION_VECTOR) }, { texAO[current]->uav.get() }).Dispatch(Groups(width), Groups(height));
	return true;
}

void RadianceCascades::DrawPack(const PassCB& cb, bool traceAmbient)
{
	TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascades - Pack");
	const Profiler::ScopedPass timing(*globals::profiler, kPassPack);
	const bool detailAO = cb.DetailAO != 0;
	passCB->Update(cb);
	ComputePass(packCS.get(),
		{ Util::GetCurrentSceneDepthSRV(), texDepthNormal[current]->srv.get(), texIrradianceAO[current]->srv.get(), TargetSRV(NORMALROUGHNESS), texMoment[current]->srv.get(), traceAmbient ? texAmbient[current]->srv.get() : nullptr,
			detailAO ? texAO[current]->srv.get() : nullptr, TargetSRV(MASKS) },
		{ texPacked->uav.get(), traceAmbient ? texPackedAmbient->uav.get() : nullptr })
		.Dispatch(Groups(cb.FullSize[0]), Groups(cb.FullSize[1]));
	packedReady = true;
	ambientReady = traceAmbient;
}

#undef I18N_KEY_PREFIX
