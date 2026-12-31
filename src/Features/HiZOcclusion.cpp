#include "HiZOcclusion.h"

#include "Features/HiZOcclusion/LampShadows.h"
#include "Features/TerrainBlending.h"
#include "Menu.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/Game.h"
#include "Utils/UI.h"
#include "Utils/VertexPositions.h"

#include <RE/B/BSLightingShaderProperty.h>
#include <RE/B/BSShaderProperty.h>
#include <RE/N/NiBound.h>
#include <RE/P/PlayerCharacter.h>

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	HiZOcclusion::Settings,
	enableHiZCulling,
	sunShadowCulling,
	staggeredSunShadows,
	tightBounds,
	shadowReuse)

#define I18N_KEY_PREFIX "feature.hiz_occlusion."

namespace
{
	float Angle(const DirectX::XMFLOAT3& a, const DirectX::XMFLOAT3& b)
	{
		const float d = std::clamp(a.x * b.x + a.y * b.y + a.z * b.z, -1.0f, 1.0f);
		return DirectX::XMConvertToDegrees(std::acos(d));
	}

	float Distance(const DirectX::XMFLOAT3& a, const DirectX::XMFLOAT3& b)
	{
		const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
		return std::sqrt(dx * dx + dy * dy + dz * dz);
	}

	float GuardBandUV(float projScale, float guardDegrees)
	{
		if (projScale <= 0.0f)
			return 0.0f;
		const float halfFov = std::atan(1.0f / projScale);
		const float guarded = std::min(halfFov + DirectX::XMConvertToRadians(guardDegrees), DirectX::XMConvertToRadians(89.0f));
		return 0.5f * projScale * (std::tan(guarded) - 1.0f / projScale);
	}
}

HiZOcclusion::~HiZOcclusion()
{
	// Release Hi-Z pyramid resources
	if (hiZSRV) {
		hiZSRV->Release();
		hiZSRV = nullptr;
	}
	for (auto* v : hiZSRVsPerMip) {
		if (v)
			v->Release();
	}
	hiZSRVsPerMip.clear();
	for (auto* u : hiZUAVs) {
		if (u)
			u->Release();
	}
	hiZUAVs.clear();
	if (hiZTexture) {
		hiZTexture->Release();
		hiZTexture = nullptr;
	}

	// Release compute shaders
	if (hiZBuildLevel0CS) {
		hiZBuildLevel0CS->Release();
		hiZBuildLevel0CS = nullptr;
	}
	if (hiZBuildMip01CS) {
		hiZBuildMip01CS->Release();
		hiZBuildMip01CS = nullptr;
	}
	if (hiZDownsampleCS) {
		hiZDownsampleCS->Release();
		hiZDownsampleCS = nullptr;
	}
	if (hiZTestCS) {
		hiZTestCS->Release();
		hiZTestCS = nullptr;
	}
	if (hiZTestCSDebug) {
		hiZTestCSDebug->Release();
		hiZTestCSDebug = nullptr;
	}
	if (hiZTileDepthCS) {
		hiZTileDepthCS->Release();
		hiZTileDepthCS = nullptr;
	}

	ReleaseGPUCullingResources();

	// Release debug buffers
	ReleaseDebugBuffer();

	// Release bounds overlay resources
	ReleaseBoundsOverlayResources();

	// Release readback buffers
	if (visibilityReadbackBuffer) {
		visibilityReadbackBuffer->Release();
		visibilityReadbackBuffer = nullptr;
	}
}

void HiZOcclusion::ReleaseGPUCullingResources()
{
	auto release = [](auto*& a_object) {
		if (a_object) {
			a_object->Release();
			a_object = nullptr;
		}
	};

	release(geometryBoundsSRV);
	release(geometryBoundsBuffer);
	release(visibilityResultsUAV);
	release(visibilityResultsBuffer);
	release(hiZTestParamsBuffer);
	release(hiZSampler);

	for (int i = 0; i < AsyncReadbackState::BUFFER_COUNT; ++i) {
		release(readbackState.stagingBuffers[i]);
		release(readbackState.completionQueries[i]);
		readbackState.hasPendingRead[i] = false;
		readbackState.geometrySnapshots[i].clear();
		readbackState.geometryCount[i] = 0;
	}
	readbackState.numPendingReads = 0;

	for (uint32_t i = 0; i < GPU_TIMING_BUFFER_COUNT; ++i) {
		release(gpuTimingQueries[i].disjointQuery);
		release(gpuTimingQueries[i].beginTimestamp);
		release(gpuTimingQueries[i].endTimestamp);
		gpuTimingQueries[i].pending = false;
	}
}

bool HiZOcclusion::SetupBoundsOverlayResources(uint32_t width, uint32_t height)
{
	auto device = globals::d3d::device;
	if (!device || width == 0 || height == 0)
		return false;

	// Release old
	ReleaseBoundsOverlayResources();

	D3D11_TEXTURE2D_DESC td{};
	td.Width = width;
	td.Height = height;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

	if (FAILED(device->CreateTexture2D(&td, nullptr, &boundsOverlayTex)))
		return false;
	Util::SetResourceName(boundsOverlayTex, "HiZOcclusion::BoundsOverlay");

	D3D11_SHADER_RESOURCE_VIEW_DESC srd{};
	srd.Format = td.Format;
	srd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	srd.Texture2D.MostDetailedMip = 0;
	srd.Texture2D.MipLevels = 1;
	if (FAILED(device->CreateShaderResourceView(boundsOverlayTex, &srd, &boundsOverlaySRV)))
		return false;
	Util::SetResourceName(boundsOverlaySRV, "HiZOcclusion::BoundsOverlay SRV");

	D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
	uavd.Format = td.Format;
	uavd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
	uavd.Texture2D.MipSlice = 0;
	if (FAILED(device->CreateUnorderedAccessView(boundsOverlayTex, &uavd, &boundsOverlayUAV)))
		return false;
	Util::SetResourceName(boundsOverlayUAV, "HiZOcclusion::BoundsOverlay UAV");

	boundsOverlayW = width;
	boundsOverlayH = height;
	return true;
}

void HiZOcclusion::ReleaseBoundsOverlayResources()
{
	if (boundsOverlayUAV) {
		boundsOverlayUAV->Release();
		boundsOverlayUAV = nullptr;
	}
	if (boundsOverlaySRV) {
		boundsOverlaySRV->Release();
		boundsOverlaySRV = nullptr;
	}
	if (boundsOverlayTex) {
		boundsOverlayTex->Release();
		boundsOverlayTex = nullptr;
	}
	boundsOverlayW = boundsOverlayH = 0;
}

void HiZOcclusion::ClearBoundsOverlay()
{
	if (!boundsOverlayUAV)
		return;
	auto ctx = globals::d3d::context;
	static const float clearColor[4] = { 0.f, 0.f, 0.f, 0.f };
	ctx->ClearUnorderedAccessViewFloat(boundsOverlayUAV, clearColor);
}

void HiZOcclusion::DrawSettings()
{
	const auto& theme = Menu::GetSingleton()->GetTheme();

	ImGui::Checkbox(T(TKEY("enable_culling"), "Enable Occlusion Culling"), &settings.enableHiZCulling);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_culling_tooltip"), "Skip rendering objects hidden behind other geometry.\nImproves performance by reducing unnecessary draw calls."));
	}

	{
		auto _disabled = Util::DisableGuard(!settings.enableHiZCulling);
		ImGui::Checkbox(T(TKEY("tight_bounds"), "Tight Object Bounds"), &settings.tightBounds);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("tight_bounds_tooltip"), "Also tests each mesh with a box that fits it, which finds hidden walls, roofs and cliffs\nthat the round default bounds miss."));
		}
		ImGui::Checkbox(T(TKEY("sun_shadow_culling"), "Sun Shadow Culling (Experimental)"), &settings.sunShadowCulling);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("sun_shadow_culling_tooltip"), "Also skips sun shadow casters whose shadow is hidden from view.\nMay cause missing or popping shadows."));
		}
	}

	ImGui::Checkbox(T(TKEY("sun_cascades_enable"), "Staggered Sun Shadows"), &settings.staggeredSunShadows);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("sun_cascades_enable_tooltip"), "The far sun shadow cascades redraw every few frames and keep their last shadow map in between.\nThe nearest cascade still redraws every frame."));
	}
	if (!SunCascades::Installed()) {
		ImGui::TextDisabled("%s", T(TKEY("sun_cascades_unavailable"), "Not available on this game version."));
	}

	ImGui::Checkbox(T(TKEY("shadow_reuse"), "Shadow Reuse (Experimental)"), &settings.shadowReuse);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("shadow_reuse_tooltip"), "Lamps and fires that hold still keep a copy of the shadows cast by objects that never move.\nOnly moving objects are redrawn each frame. Costs video memory for each lamp."));
	}
	if (!LampShadows::Installed()) {
		ImGui::TextDisabled("%s", T(TKEY("shadow_reuse_unavailable"), "Not available while another mod caches lamp shadows."));
	}

	ImGui::Spacing();
	ImGui::Text("%s %s", T(TKEY("status"), "Status:"), HiZStatusToString(status));
	if (!statusMessage.empty()) {
		ImGui::TextColored(theme.StatusPalette.Warning, "  %s", statusMessage.c_str());
	}
}

void HiZOcclusion::DrawDebugSection()
{
	{
		Util::DebugSection section;
		if (section) {
			const auto& theme = Menu::GetSingleton()->GetTheme();

			ImGui::SeparatorText(T(TKEY("visualization"), "Visualization"));
			ImGui::Checkbox(T(TKEY("debug_mode"), "Debug mode"), &settings.debugMode);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("debug_mode_tooltip"), "Enables debug mode."));
			}

			ImGui::Checkbox(T(TKEY("show_pyramid_viewer"), "Show Depth Pyramid Viewer"), &settings.enableHiZViewer);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("show_pyramid_viewer_tooltip"), "Opens a window showing the hierarchical depth buffer."));
			}
			if (settings.enableHiZViewer) {
				ImGui::Indent();
				const uint32_t maxMip = hiZMipCount > 0 ? hiZMipCount - 1 : 0;
				settings.hizViewerMip = std::min(settings.hizViewerMip, maxMip);
				ImGui::SliderInt(T(TKEY("mip_level"), "Mip Level"), reinterpret_cast<int*>(&settings.hizViewerMip), 0, static_cast<int>(maxMip));
				ImGui::SliderFloat(T(TKEY("display_scale"), "Display Scale"), &settings.hizViewerScale, 0.1f, 4.0f, "%.1fx");
				ImGui::Unindent();
			}

			ImGui::Checkbox(T(TKEY("show_bounds_overlay"), "Show Bounds Overlay"), &settings.enableBoundsViewer);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("show_bounds_overlay_tooltip"), "Draw colored outlines around objects showing their culling status."));
			}
			if (settings.enableBoundsViewer) {
				ImGui::Indent();
				ImGui::SliderInt(T(TKEY("max_objects"), "Max Objects"), reinterpret_cast<int*>(&settings.boundsMaxObjects), 8, 2048);
				ImGui::Text("%s", T(TKEY("show"), "Show:"));
				ImGui::Checkbox(T(TKEY("visible_green"), "Visible (green)"), &settings.showVisTestPassed);
				ImGui::SameLine();
				ImGui::Text(": %u", stats.visTestPassed);
				ImGui::Checkbox(T(TKEY("undecided_teal"), "Undecided (teal)"), &settings.showVisInsideBounds);
				ImGui::SameLine();
				ImGui::Text(": %u", stats.visInsideBounds);
				ImGui::Checkbox(T(TKEY("invalid_bounds_cyan"), "Invalid bounds (cyan)"), &settings.showVisInvalidRadius);
				ImGui::SameLine();
				ImGui::Text(": %u", stats.visInvalidRadius);
				ImGui::Checkbox(T(TKEY("outside_magenta"), "Outside view (magenta)"), &settings.showCulledFrustum);
				ImGui::SameLine();
				ImGui::Text(": %u", stats.culledFrustum);
				ImGui::Text("%s", T(TKEY("cull"), "Cull:"));
				ImGui::Checkbox(T(TKEY("occluded_red"), "Occluded (red)"), &settings.cullNoEarlyOut);
				ImGui::SameLine();
				ImGui::Text(": %u", stats.culledNoEarlyOut);
				ImGui::Unindent();
			}

			ImGui::SeparatorText(T(TKEY("statistics"), "Statistics"));
			ImGui::Checkbox(T(TKEY("recheck"), "Current View Recheck"), &settings.recheck);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("recheck_tooltip"), "Checks hidden objects again with this frame's camera before skipping them."));
			}
			ImGui::Text("%s %u", T(TKEY("objects_culled_early"), "Objects culled early:"), stats.earlyCulledCount.load());
			ImGui::Text("%s %u", T(TKEY("tight_box_culled"), "Found by tight bounds:"), stats.tightBoxCulled.load());
			ImGui::Text("%s %u", T(TKEY("recheck_revived"), "Brought back by recheck:"), stats.recheckRevived.load());
			ImGui::Text("%s %u", T(TKEY("recheck_no_coverage"), "Recheck without coverage:"), stats.recheckNoCoverage.load());
			ImGui::Text("%s %u", T(TKEY("recheck_view_changed"), "Rechecked, view changed:"), stats.recheckViewChanged.load());
			ImGui::Text("%s %u", T(TKEY("recheck_untested"), "Rechecked, no fresh result:"), stats.recheckUntested.load());
			ImGui::Text("%s %u", T(TKEY("recheck_moved"), "Rechecked, object moved:"), stats.recheckMoved.load());
			ImGui::Text("%s %u", T(TKEY("main_pass"), "Main pass:"), stats.accumRegisterCalls.load());
			ImGui::Text("%s %u", T(TKEY("geometry_tested"), "Geometry tested:"), stats.geometryListSize);
			ImGui::Text("%s %u", T(TKEY("total_tests"), "Total tests:"), stats.totalTested);
			ImGui::Text("%s %zu", T(TKEY("occluded_set_size"), "Occluded set size:"), cameraOcclusion.occluded.size());
			ImGui::Text("%s %zu", T(TKEY("shadow_occluded_set_size"), "Shadow casters culled:"), shadowOcclusion.occluded.size());
			if (stats.staleFrameCount > 0) {
				ImGui::TextColored(theme.StatusPalette.Warning, "%s %u", T(TKEY("results_stale"), "Results stale (frames):"), stats.staleFrameCount);
			} else {
				ImGui::Text("%s", T(TKEY("results_fresh"), "Results: Fresh"));
			}

			ImGui::SeparatorText(T(TKEY("timing"), "Timing (microseconds)"));
			ImGui::Text("%s %.1f", T(TKEY("timing_gpu_culling"), "GPU culling:"), stats.gpuCullingTimeMs * 1000.0f);
			ImGui::Text("%s %.1f", T(TKEY("timing_copy_results"), "Copy results:"), stats.copyTimeMs * 1000.0f);
			ImGui::Text("%s %.1f", T(TKEY("timing_map_buffer"), "Map buffer:"), stats.mapTimeMs * 1000.0f);
			ImGui::Text("%s %.1f", T(TKEY("timing_copy_data"), "Copy data:"), stats.copyDataTimeMs * 1000.0f);
			ImGui::Text("%s %.1f", T(TKEY("timing_unmap"), "Unmap:"), stats.unmapTimeMs * 1000.0f);
			ImGui::Text("%s %.1f", T(TKEY("timing_total_readback"), "Total readback:"), stats.readbackTimeMs * 1000.0f);
		}
	}

	if (settings.enableHiZViewer) {
		if (ImGui::Begin(T(TKEY("pyramid_window"), "Hi-Z Depth Pyramid###HiZDepthPyramid"), &settings.enableHiZViewer)) {
			if (hiZTexture) {
				const uint32_t mip = settings.hizViewerMip;
				const uint32_t w = std::max(1u, hiZWidth >> mip);
				const uint32_t h = std::max(1u, hiZHeight >> mip);
				const ImVec2 size{ w * settings.hizViewerScale, h * settings.hizViewerScale };
				ImGui::Text("%s %u (%ux%u)", T(TKEY("mip"), "Mip"), mip, w, h);
				if (mip < hiZSRVsPerMip.size() && hiZSRVsPerMip[mip]) {
					ImGui::Image(reinterpret_cast<ImTextureID>(hiZSRVsPerMip[mip]), size);
				} else {
					ImGui::TextDisabled("%s", T(TKEY("mip_unavailable"), "Mip level not available"));
				}
			} else {
				ImGui::TextDisabled("%s", T(TKEY("pyramid_not_ready"), "Depth pyramid not ready"));
			}
		}
		ImGui::End();
	}

	stats.Reset();
	statsDrawnFrame.store(globals::state->frameCount, std::memory_order_relaxed);
}

bool HiZOcclusion::CullsRenderMode(uint32_t renderMode) const
{
	return IsMainViewRenderMode(renderMode) || (settings.sunShadowCulling && renderMode == 14);
}

bool HiZOcclusion::IsCollectingStats() const
{
	return globals::state->frameCount - statsDrawnFrame.load(std::memory_order_relaxed) <= 1;
}

void HiZOcclusion::DrawOverlay()
{
	// Draw bounds overlay full-screen when enabled
	// This is called every frame regardless of menu state
	if (settings.enableBoundsViewer && boundsOverlaySRV) {
		ImGuiViewport* vp = ImGui::GetMainViewport();
		ImVec2 p0 = vp->Pos;
		ImVec2 p1 = ImVec2(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y);

		// Draw overlay image full-screen
		// Tint alpha controls opacity (e.g., 0x80 = 50%)
		ImU32 tint = IM_COL32(255, 255, 255, 192);
		ImGui::GetBackgroundDrawList()->AddImage(
			reinterpret_cast<ImTextureID>(boundsOverlaySRV),
			p0, p1, ImVec2(0, 0), ImVec2(1, 1), tint);

		// Optional: red border around whole screen
		ImGui::GetBackgroundDrawList()->AddRect(p0, p1, IM_COL32(255, 0, 0, 255));
	}
}

bool HiZOcclusion::IsOverlayVisible() const
{
	// Overlay is visible when bounds viewer is enabled and resource exists
	return settings.enableBoundsViewer && boundsOverlaySRV != nullptr;
}

void HiZOcclusion::LoadSettings(json& o_json)
{
	settings = o_json;
}

void HiZOcclusion::SaveSettings(json& o_json)
{
	o_json = settings;
}

void HiZOcclusion::RestoreDefaultSettings()
{
	settings = {};
}

// Preserve Feature base-class contract
void HiZOcclusion::SetupResources()
{
	InitShaders();
}

void HiZOcclusion::InitShaders()
{
	// Ensure we have a valid device before attempting shader compilation
	auto device = globals::d3d::device;
	if (!device) {
		status = HiZStatus::Error;
		statusMessage = "No D3D device available";
		logger::error("{}", statusMessage);
		return;
	}

	status = HiZStatus::CompilingShaders;
	statusMessage.clear();

	std::vector<std::pair<const char*, const char*>> shaderDefines;

	// Compile Hi-Z build shaders with error handling
	if (!hiZBuildLevel0CS) {
		try {
			hiZBuildLevel0CS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\HiZOcclusion\\HiZBuildLevel0CS.hlsl", shaderDefines, "cs_5_0");
			if (!hiZBuildLevel0CS) {
				status = HiZStatus::Error;
				statusMessage = "Failed to compile HiZBuildLevel0CS";
				logger::error("{}", statusMessage);
				return;
			}
		} catch (const std::exception& e) {
			status = HiZStatus::Error;
			statusMessage = std::string("HiZBuildLevel0CS compilation exception: ") + e.what();
			logger::error("{}", statusMessage);
			return;
		}
	}

	if (!hiZBuildMip01CS) {
		auto fusedDefines = shaderDefines;
		fusedDefines.push_back({ "BUILD_MIP1", "" });
		try {
			hiZBuildMip01CS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\HiZOcclusion\\HiZBuildLevel0CS.hlsl", fusedDefines, "cs_5_0");
		} catch (const std::exception& e) {
			hiZBuildMip01CS = nullptr;
			logger::warn("HiZBuildLevel0CS BUILD_MIP1 compilation exception: {}", e.what());
		}
	}

	if (!hiZDownsampleCS) {
		try {
			hiZDownsampleCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\HiZOcclusion\\HiZDownsampleCS.hlsl", shaderDefines, "cs_5_0");
			if (!hiZDownsampleCS) {
				status = HiZStatus::Error;
				statusMessage = "Failed to compile HiZDownsampleCS";
				logger::error("{}", statusMessage);
				return;
			}
		} catch (const std::exception& e) {
			status = HiZStatus::Error;
			statusMessage = std::string("HiZDownsampleCS compilation exception: ") + e.what();
			logger::error("{}", statusMessage);
			return;
		}
	}

	// Compile production shader variant (no debug overlay code)
	if (!hiZTestCS) {
		try {
			hiZTestCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\HiZOcclusion\\HiZTestCS.hlsl", shaderDefines, "cs_5_0");
			if (!hiZTestCS) {
				status = HiZStatus::Error;
				statusMessage = "Failed to compile HiZTestCS";
				logger::error("{}", statusMessage);
				return;
			}
		} catch (const std::exception& e) {
			status = HiZStatus::Error;
			statusMessage = std::string("HiZTestCS compilation exception: ") + e.what();
			logger::error("{}", statusMessage);
			return;
		}
	}

	if (!hiZTileDepthCS) {
		hiZTileDepthCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\HiZOcclusion\\HiZTileDepthCS.hlsl", shaderDefines, "cs_5_0");
		if (!hiZTileDepthCS) {
			status = HiZStatus::Error;
			statusMessage = "Failed to compile HiZTileDepthCS";
			logger::error("{}", statusMessage);
			return;
		}
	}

	// Compile debug shader variant (includes overlay visualization)
	// Only compiled when needed to avoid unnecessary shader bloat in production
	if (!hiZTestCSDebug && (settings.debugMode || settings.enableBoundsViewer)) {
		auto debugDefines = shaderDefines;
		debugDefines.push_back({ "ENABLE_DEBUG_OVERLAY", "" });
		try {
			hiZTestCSDebug = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\HiZOcclusion\\HiZTestCS.hlsl", debugDefines, "cs_5_0");
			if (!hiZTestCSDebug) {
				logger::warn("Failed to compile HiZTestCSDebug (non-fatal, debug overlay unavailable)");
				// Non-fatal: production shader still works
			}
		} catch (const std::exception& e) {
			logger::warn("HiZTestCSDebug compilation exception (non-fatal): {}", e.what());
			// Non-fatal: production shader still works
		}
	}

	resourcesSetup = true;
	status = HiZStatus::ShadersReady;
	statusMessage.clear();

	// Skip resource validation for a few frames after shader compilation
	// to avoid crashes during device state transitions
	skipValidationThisFrame = true;
}

void HiZOcclusion::ClearShaderCache()
{
	if (hiZBuildLevel0CS) {
		hiZBuildLevel0CS->Release();
		hiZBuildLevel0CS = nullptr;
	}
	if (hiZBuildMip01CS) {
		hiZBuildMip01CS->Release();
		hiZBuildMip01CS = nullptr;
	}
	if (hiZDownsampleCS) {
		hiZDownsampleCS->Release();
		hiZDownsampleCS = nullptr;
	}
	if (hiZTestCS) {
		hiZTestCS->Release();
		hiZTestCS = nullptr;
	}
	if (hiZTestCSDebug) {
		hiZTestCSDebug->Release();
		hiZTestCSDebug = nullptr;
	}
	if (hiZTileDepthCS) {
		hiZTileDepthCS->Release();
		hiZTileDepthCS = nullptr;
	}
	resourcesSetup = false;
	debugShaderCompileAttempted = false;
}

void HiZOcclusion::Reset()
{
	ResetTightBoxes();

	// sun cascades reset on load
	if (globals::state->IsMainOrLoadingMenuOpen()) {
		SunCascades::Reset();
		LampShadows::Reset();
	}

	{
		std::lock_guard<std::mutex> lock(threadVectorsMutex);
		for (auto* threadVec : allThreadVectors) {
			if (threadVec)
				threadVec->clear();
		}
	}

	grabbedReference = nullptr;
	if (auto* player = RE::PlayerCharacter::GetSingleton()) {
		if (auto grabbed = player->GetPlayerRuntimeData().grabData.grabbedObject.get())
			grabbedReference = grabbed.get();
	}

	if (!settings.enableHiZCulling) {
		if (wasEnabled) {
			// Restore all app-culled geometry and clear occlusion tracking
			ReleaseGeometryReferences();

			// Release and clear all resources
			ReleaseBoundsOverlayResources();
			ReleaseDebugBuffer();
			ReleaseTileResources();
			UnbindD3DResources();
			// Reset stats
			stats.frameIndex = 0;
			stats.totalTested = 0;
			stats.geometryListSize = 0;
			stats.visTestPassed = 0;
			stats.visInsideBounds = 0;
			stats.visInvalidRadius = 0;
			stats.defaultValue = 0;
			stats.culledFrustum = 0;
			stats.culledNoEarlyOut = 0;
			stats.resourceSetupDurationMS = 0.0f;
			stats.recreateDurationMS = 0.0f;
			wasEnabled = false;
		}
	} else {
		if (!wasEnabled) {
			wasEnabled = true;
		}
		// Occlusion flags are only refreshed by Prepass. On a frame where it did not get through (shader compile
		// failure, resource creation failure, shaders toggled off) drop them, or the registration hook would keep
		// hiding whatever was occluded when the tests stopped. Feature resets run before frameCount advances.
		if (globals::state->IsMainOrLoadingMenuOpen() || lastBuiltFrame != globals::state->frameCount)
			ReleaseGeometryReferences();
	}
}

void HiZOcclusion::Prepass()
{
	if (!settings.enableHiZCulling) {
		return;
	}

	// Without the registration hook nothing is ever tested, so the pyramid would be wasted GPU work
	if (!cullingHookInstalled) {
		if (status != HiZStatus::Unsupported) {
			status = HiZStatus::Unsupported;
			statusMessage = "Culling hook not installed (unsupported runtime or call site already patched)";
		}
		return;
	}

	if (settings.debugMode) {
		logger::debug("HIZ Prepass - frame={}, pendingGeometry={}",
			globals::state->frameCount, pendingGeometry.size());
	}

	if (settings.enableBoundsViewer && boundsOverlayUAV) {
		overlayUpdatedThisFrame = false;
	}

	if (!resourcesSetup) {
		auto start = std::chrono::high_resolution_clock::now();
		InitShaders();
		auto end = std::chrono::high_resolution_clock::now();
		const double durationMs = std::chrono::duration<double, std::milli>(end - start).count();
		stats.resourceSetupDurationMS = static_cast<float>(durationMs);
	}

	if ((settings.debugMode || settings.enableBoundsViewer) && !hiZTestCSDebug && !debugShaderCompileAttempted) {
		debugShaderCompileAttempted = true;
		InitShaders();
	}

	// Early return if shader compilation failed
	if (!resourcesSetup) {
		status = HiZStatus::Error;
		statusMessage = "Shader compilation failed";
		return;
	}

	status = HiZStatus::ResourcesReady;
	statusMessage.clear();

	globals::profiler->BeginPass("HiZOcclusion::BuildPyramid");
	const bool hiZReady = InitHiZResources();
	globals::profiler->EndPass();
	if (!hiZReady) {
		// InitHiZResources sets appropriate status - don't spam logs
		return;
	}

	// Setup GPU culling resources if not already done
	if (!geometryBoundsBuffer || !hiZTestParamsBuffer || !hiZSampler || !visibilityResultsBuffer) {
		if (!SetupGPUCullingResources()) {
			// SetupGPUCullingResources sets appropriate status
			return;
		}
	}

	lastBuiltFrame = globals::state->frameCount;

	UpdateCameraMotion();

	// Prepare consolidated geometry list for testing
	ConsolidatePendingGeometry();

	// Update geometry list size stat
	stats.geometryListSize = static_cast<uint32_t>(pendingGeometry.size());

	// Reserve vector capacity
	if (pendingGeometry.capacity() < 16384) {
		pendingGeometry.reserve(16384);
		geometryBounds.reserve(16384);
	}

	if (readbackState.numPendingReads > 0 || !pendingGeometry.empty()) {
		globals::profiler->BeginPass("HiZOcclusion::Test");
		ExecuteVisibilityTests();
		globals::profiler->EndPass();
	}

	ReadTileDepth();
	globals::profiler->BeginPass("HiZOcclusion::TileDepth");
	DispatchTileDepth();
	globals::profiler->EndPass();

	if (!shadowOcclusion.occluded.empty() && Angle(appliedShadowForward, currentCameraForward) + frameRotation > kGuardAngle)
		ClearShadowOcclusionState();

	// Only process visibility tests if we have geometry from previous frame
	if (!pendingGeometry.empty()) {
		// Clean up resources that we are finished with
		pendingGeometry.clear();
		pendingPasses.clear();
		pendingGeometryIndex.clear();
		geometryBounds.clear();
	} else {
		logger::debug("Frame {} - No pending geometry to process in Prepass", globals::state->frameCount);
	}

	if (settings.enableBoundsViewer && boundsOverlayUAV && !overlayUpdatedThisFrame) {
		ClearBoundsOverlay();
	}

	UnbindD3DResources();

	status = HiZStatus::Running;
	statusMessage.clear();
}

void HiZOcclusion::ConsolidatePendingGeometry()
{
	// Clear global consolidated containers
	pendingGeometry.clear();
	pendingPasses.clear();
	pendingGeometryIndex.clear();

	// Consolidate thread-local lists
	{
		std::lock_guard<std::mutex> lock(threadVectorsMutex);

		// Count total size first to pre-allocate memory
		size_t totalCount = 0;
		for (auto* threadVec : allThreadVectors) {
			if (threadVec) {
				totalCount += threadVec->size();
			}
		}
		pendingGeometry.reserve(totalCount);
		pendingPasses.reserve(totalCount);
		pendingGeometryIndex.reserve(totalCount);

		// Merge vectors and deduplicate
		for (auto* threadVec : allThreadVectors) {
			if (threadVec) {
				for (const auto& record : *threadVec) {
					auto [it, inserted] = pendingGeometryIndex.try_emplace(record.geometry, pendingGeometry.size());
					if (inserted) {
						pendingGeometry.emplace_back(record.geometry);
						pendingPasses.push_back(record.passes);
					} else {
						pendingPasses[it->second] |= record.passes;
					}
				}
				// Clear the thread-local vector for the next frame
				threadVec->clear();
			}
		}
	}
}

ID3D11ShaderResourceView* HiZOcclusion::GetSourceDepthSRV() const
{
	auto& terrainBlending = globals::features::terrainBlending;
	if (terrainBlending.loaded && terrainBlending.settings.Enabled && terrainBlending.prepassSRVBackup)
		return terrainBlending.prepassSRVBackup;
	return REX::W32::AsReal(globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].depthSRV);
}

bool HiZOcclusion::InitHiZResources()
{
	auto renderer = globals::game::renderer;
	auto context = globals::d3d::context;

	// Ensure resources are ready
	if (!renderer) {
		logger::error("Renderer not ready");
		status = HiZStatus::Error;
		statusMessage = "Renderer not available";
		return false;
	}

	auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	auto* depthSRV = GetSourceDepthSRV();
	if (!depthSRV || !depth.texture) {
		logger::error("no depth texture SRV");
		status = HiZStatus::Error;
		statusMessage = "Depth texture SRV unavailable";
		return false;
	}

	D3D11_SHADER_RESOURCE_VIEW_DESC depthSRVDesc{};
	depthSRV->GetDesc(&depthSRVDesc);

	// Check if depth format is compatible
	if (depthSRVDesc.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS &&
		depthSRVDesc.Format != DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS &&
		depthSRVDesc.Format != DXGI_FORMAT_R32_FLOAT &&
		depthSRVDesc.Format != DXGI_FORMAT_R16_UNORM &&
		!unexpectedDepthFormatLogged) {
		logger::warn("Unexpected depth format: {}", static_cast<int>(depthSRVDesc.Format));
		unexpectedDepthFormatLogged = true;
	}

	D3D11_TEXTURE2D_DESC depthDesc{};
	REX::W32::AsReal(depth.texture)->GetDesc(&depthDesc);

	if (!depthDesc.Width || !depthDesc.Height) {
		logger::error("depth texture has invalid dimensions");
		status = HiZStatus::Error;
		statusMessage = "Invalid depth texture dimensions";
		return false;
	}

	float2 screenSize{ (float)globals::game::graphicsState->screenWidth, (float)globals::game::graphicsState->screenHeight };
	auto renderSize = Util::ConvertToDynamic(screenSize);
	uint32_t desiredW = std::clamp<uint32_t>(static_cast<uint32_t>(std::lround(renderSize.x)), 1u, depthDesc.Width);
	uint32_t desiredH = std::clamp<uint32_t>(static_cast<uint32_t>(std::lround(renderSize.y)), 1u, depthDesc.Height);

	// Build Hi-Z pyramid from the depth buffer
	// Ensure Hi-Z texture exists and matches current depth dimensions
	auto device = globals::d3d::device;
	if (!device) {
		logger::error("no D3D device");
		status = HiZStatus::Error;
		statusMessage = "D3D device unavailable";
		return false;
	}

	// Detailed diagnostics for resource recreation
	const bool textureNull = (hiZTexture == nullptr);
	const bool widthMismatch = (hiZWidth != desiredW);
	const bool heightMismatch = (hiZHeight != desiredH);
	const bool needRecreate = textureNull || widthMismatch || heightMismatch;

	if (needRecreate) {
		auto startRecreateTimer = std::chrono::high_resolution_clock::now();

		// Compute mip count for the new texture
		uint32_t w = desiredW;
		uint32_t h = desiredH;
		uint32_t newMipCount = 1;
		while (w > 1 || h > 1) {
			w = std::max(1u, w >> 1);
			h = std::max(1u, h >> 1);
			++newMipCount;
		}

		// Create new resources into temporaries
		ID3D11Texture2D* newTexture = nullptr;
		ID3D11ShaderResourceView* newSRV = nullptr;
		std::vector<ID3D11ShaderResourceView*> newSRVsPerMip;
		std::vector<ID3D11UnorderedAccessView*> newUAVs;
		newSRVsPerMip.reserve(newMipCount);
		newUAVs.reserve(newMipCount);

		D3D11_TEXTURE2D_DESC tdesc{};
		tdesc.Width = desiredW;
		tdesc.Height = desiredH;
		tdesc.MipLevels = newMipCount;
		tdesc.ArraySize = 1;
		tdesc.Format = DXGI_FORMAT_R32_FLOAT;
		tdesc.SampleDesc.Count = 1;
		tdesc.Usage = D3D11_USAGE_DEFAULT;
		tdesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		HRESULT hr = device->CreateTexture2D(&tdesc, nullptr, &newTexture);
		if (FAILED(hr) || !newTexture) {
			status = HiZStatus::Error;
			statusMessage = "Failed to create Hi-Z texture";
			logger::error("{}", statusMessage);
			if (newTexture)
				newTexture->Release();
			return false;
		}
		Util::SetResourceName(newTexture, "HiZOcclusion::HiZPyramid");

		D3D11_SHADER_RESOURCE_VIEW_DESC sdesc{};
		sdesc.Format = DXGI_FORMAT_R32_FLOAT;
		sdesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		sdesc.Texture2D.MostDetailedMip = 0;
		sdesc.Texture2D.MipLevels = newMipCount;
		HRESULT srvResult = device->CreateShaderResourceView(newTexture, &sdesc, &newSRV);
		if (FAILED(srvResult) || !newSRV) {
			status = HiZStatus::Error;
			statusMessage = "Failed to create Hi-Z SRV";
			logger::error("{}", statusMessage);
			if (newSRV)
				newSRV->Release();
			if (newTexture)
				newTexture->Release();
			return false;
		}
		Util::SetResourceName(newSRV, "HiZOcclusion::HiZPyramid SRV");

		bool perMipOk = true;
		for (uint32_t i = 0; i < newMipCount; ++i) {
			ID3D11ShaderResourceView* srvMip = nullptr;
			D3D11_SHADER_RESOURCE_VIEW_DESC sM{};
			sM.Format = DXGI_FORMAT_R32_FLOAT;
			sM.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			sM.Texture2D.MostDetailedMip = i;
			sM.Texture2D.MipLevels = 1;
			HRESULT srvMipResult = device->CreateShaderResourceView(newTexture, &sM, &srvMip);
			if (FAILED(srvMipResult) || !srvMip) {
				perMipOk = false;
			} else {
				Util::SetResourceName(srvMip, "HiZOcclusion::HiZPyramid Mip %u SRV", i);
				newSRVsPerMip.push_back(srvMip);
			}

			ID3D11UnorderedAccessView* uavMip = nullptr;
			D3D11_UNORDERED_ACCESS_VIEW_DESC uM{};
			uM.Format = DXGI_FORMAT_R32_FLOAT;
			uM.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			uM.Texture2D.MipSlice = i;
			HRESULT uavMipResult = device->CreateUnorderedAccessView(newTexture, &uM, &uavMip);
			if (FAILED(uavMipResult) || !uavMip) {
				perMipOk = false;
			} else {
				Util::SetResourceName(uavMip, "HiZOcclusion::HiZPyramid Mip %u UAV", i);
				newUAVs.push_back(uavMip);
			}

			if (!perMipOk)
				break;
		}

		if (!perMipOk || newSRVsPerMip.size() != newMipCount || newUAVs.size() != newMipCount) {
			status = HiZStatus::Error;
			statusMessage = "Failed to create per-mip views";
			logger::error("{}", statusMessage);
			for (auto* v : newSRVsPerMip) {
				if (v)
					v->Release();
			}
			for (auto* u : newUAVs) {
				if (u)
					u->Release();
			}
			if (newSRV)
				newSRV->Release();
			if (newTexture)
				newTexture->Release();
			return false;
		}

		// Success: release old and swap in new resources
		if (hiZSRV) {
			hiZSRV->Release();
			hiZSRV = nullptr;
		}
		for (auto* v : hiZSRVsPerMip) {
			if (v)
				v->Release();
		}
		hiZSRVsPerMip.clear();
		for (auto* u : hiZUAVs) {
			if (u)
				u->Release();
		}
		hiZUAVs.clear();
		if (hiZTexture) {
			hiZTexture->Release();
			hiZTexture = nullptr;
		}

		hiZTexture = newTexture;
		hiZSRV = newSRV;
		hiZSRVsPerMip = std::move(newSRVsPerMip);
		hiZUAVs = std::move(newUAVs);
		hiZWidth = desiredW;
		hiZHeight = desiredH;
		hiZMipCount = newMipCount;
		resourceCreationFrame = globals::state->frameCount;
		resourcesValid = true;

		// Validate all SRVs are non-null
		// Note: D3D11 COM calls return HRESULTs, they don't throw C++ exceptions,
		// so we rely on null checks rather than try-catch blocks.
		bool allSRVsValid = true;
		for (uint32_t i = 0; i < hiZMipCount; ++i) {
			if (!hiZSRVsPerMip[i]) {
				logger::error("SRV for mip {} is null!", i);
				allSRVsValid = false;
			}
		}

		// If validation failed, mark resources as needing recreation
		if (!allSRVsValid) {
			logger::warn("SRV validation failed - resources may need recreation on next frame");
			status = HiZStatus::ValidationFailed;
			statusMessage = "SRV validation failed, will retry";
			resourcesValid = false;
			// Skip validation on next few frames to prevent repeated crashes
			skipValidationThisFrame = true;
		}
		auto endRecreateTimer = std::chrono::high_resolution_clock::now();
		const double recreateDuration = std::chrono::duration<double, std::milli>(endRecreateTimer - startRecreateTimer).count();
		stats.recreateDurationMS = static_cast<float>(recreateDuration);
	}

	const bool fusedMip1 = hiZBuildMip01CS && hiZMipCount >= 2 && hiZUAVs.size() >= 2 && hiZUAVs[1];

	// Build level 0 from depth with safety checks
	{
		// Verify all required resources are valid before proceeding
		if (!hiZBuildLevel0CS) {
			logger::error("hiZBuildLevel0CS is null - cannot build Hi-Z pyramid");
			status = HiZStatus::Error;
			statusMessage = "Build shader unavailable";
			return false;
		}

		if (hiZUAVs.empty() || !hiZUAVs[0]) {
			logger::error("hiZUAVs[0] is null - cannot build Hi-Z pyramid");
			status = HiZStatus::Error;
			statusMessage = "UAV[0] unavailable";
			return false;
		}

		ID3D11ShaderResourceView* srvs[1] = { depthSRV };
		context->CSSetShaderResources(0, 1, srvs);

		const uint32_t tgX = 16, tgY = 16;
		if (fusedMip1) {
			ID3D11UnorderedAccessView* uavs[2] = { hiZUAVs[0], hiZUAVs[1] };
			context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
			context->CSSetShader(hiZBuildMip01CS, nullptr, 0);
			const uint32_t mip1W = std::max(1u, desiredW >> 1);
			const uint32_t mip1H = std::max(1u, desiredH >> 1);
			context->Dispatch((mip1W + tgX - 1) / tgX, (mip1H + tgY - 1) / tgY, 1);
		} else {
			ID3D11UnorderedAccessView* uavs[1] = { hiZUAVs[0] };
			context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
			context->CSSetShader(hiZBuildLevel0CS, nullptr, 0);
			uint32_t groupsX = (hiZWidth + tgX - 1) / tgX;
			uint32_t groupsY = (hiZHeight + tgY - 1) / tgY;
			context->Dispatch(groupsX, groupsY, 1);
		}

		// Unbind (must pass arrays, not raw nullptr, when Count > 0)
		ID3D11UnorderedAccessView* nullUAVs_lvl0[2] = { nullptr, nullptr };
		context->CSSetUnorderedAccessViews(0, 2, nullUAVs_lvl0, nullptr);
		ID3D11ShaderResourceView* nullSRVs_lvl0[1] = { nullptr };
		context->CSSetShaderResources(0, 1, nullSRVs_lvl0);
		context->CSSetShader(nullptr, nullptr, 0);
	}

	// Downsample pyramid with farthest-depth reduction
	uint32_t srcW = fusedMip1 ? std::max(1u, desiredW >> 1) : desiredW;
	uint32_t srcH = fusedMip1 ? std::max(1u, desiredH >> 1) : desiredH;
	for (uint32_t mip = fusedMip1 ? 1u : 0u; mip + 1 < hiZMipCount; ++mip) {
		uint32_t dstW = std::max(1u, srcW >> 1);
		uint32_t dstH = std::max(1u, srcH >> 1);

		// Safety checks for each mip level
		if (mip >= hiZSRVsPerMip.size() || !hiZSRVsPerMip[mip]) {
			logger::error("hiZSRVsPerMip[{}] is null - aborting pyramid build", mip);
			status = HiZStatus::Error;
			statusMessage = "Null SRV at mip " + std::to_string(mip);
			break;
		}

		if (mip + 1 >= hiZUAVs.size() || !hiZUAVs[mip + 1]) {
			logger::error("hiZUAVs[{}] is null - aborting pyramid build", mip + 1);
			status = HiZStatus::Error;
			statusMessage = "Null UAV at mip " + std::to_string(mip + 1);
			break;
		}

		if (!hiZDownsampleCS) {
			logger::error("hiZDownsampleCS is null - aborting pyramid build");
			status = HiZStatus::Error;
			statusMessage = "Downsample shader unavailable";
			break;
		}

		ID3D11ShaderResourceView* srvIn[1] = { hiZSRVsPerMip[mip] };
		context->CSSetShaderResources(0, 1, srvIn);
		ID3D11UnorderedAccessView* uavOut[1] = { hiZUAVs[mip + 1] };
		context->CSSetUnorderedAccessViews(0, 1, uavOut, nullptr);
		context->CSSetShader(hiZDownsampleCS, nullptr, 0);

		const uint32_t tgX = 16, tgY = 16;
		uint32_t groupsX = (dstW + tgX - 1) / tgX;
		uint32_t groupsY = (dstH + tgY - 1) / tgY;
		context->Dispatch(groupsX, groupsY, 1);

		// Unbind for next level (must pass arrays, not raw nullptr)
		ID3D11UnorderedAccessView* nullUAVs_ds[1] = { nullptr };
		context->CSSetUnorderedAccessViews(0, 1, nullUAVs_ds, nullptr);
		ID3D11ShaderResourceView* nullSRVs_ds[1] = { nullptr };
		context->CSSetShaderResources(0, 1, nullSRVs_ds);
		context->CSSetShader(nullptr, nullptr, 0);

		srcW = dstW;
		srcH = dstH;
	}

	return true;
}

bool HiZOcclusion::SetupGPUCullingResources()
{
	auto device = globals::d3d::device;
	if (!device)
		return false;

	ReleaseGPUCullingResources();

	// Create geometry bounds buffer (input)
	D3D11_BUFFER_DESC bufferDesc = {};
	bufferDesc.ByteWidth = maxGeometryCount * sizeof(TestEntry);
	bufferDesc.Usage = D3D11_USAGE_DEFAULT;
	bufferDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	bufferDesc.CPUAccessFlags = 0;
	bufferDesc.StructureByteStride = sizeof(TestEntry);
	bufferDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;

	HRESULT hr = device->CreateBuffer(&bufferDesc, nullptr, &geometryBoundsBuffer);
	if (FAILED(hr)) {
		logger::error("Failed to create geometry bounds buffer");
		return false;
	}
	Util::SetResourceName(geometryBoundsBuffer, "HiZOcclusion::GeometryBounds");

	// Create SRV for geometry bounds
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	srvDesc.Format = DXGI_FORMAT_UNKNOWN;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	srvDesc.Buffer.NumElements = maxGeometryCount;

	HRESULT srvCreateResult = device->CreateShaderResourceView(geometryBoundsBuffer, &srvDesc, &geometryBoundsSRV);
	if (FAILED(srvCreateResult)) {
		logger::error("Failed to create geometry bounds SRV");
		return false;
	}
	Util::SetResourceName(geometryBoundsSRV, "HiZOcclusion::GeometryBounds SRV");

	// Create visibility results buffer (output, batch), one result code per element
	bufferDesc.ByteWidth = maxGeometryCount * sizeof(OcclusionResult);
	bufferDesc.Usage = D3D11_USAGE_DEFAULT;
	bufferDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	bufferDesc.CPUAccessFlags = 0;  // No CPU access for UAV buffers
	bufferDesc.StructureByteStride = sizeof(OcclusionResult);
	bufferDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;

	HRESULT visibilityBufferResult = device->CreateBuffer(&bufferDesc, nullptr, &visibilityResultsBuffer);
	if (FAILED(visibilityBufferResult)) {
		logger::error("Failed to create visibility results buffer");
		return false;
	}
	Util::SetResourceName(visibilityResultsBuffer, "HiZOcclusion::VisibilityResults");

	// Create UAV for visibility results (batch)
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = DXGI_FORMAT_UNKNOWN;
	uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	uavDesc.Buffer.NumElements = maxGeometryCount;

	HRESULT visibilityUAVResult = device->CreateUnorderedAccessView(visibilityResultsBuffer, &uavDesc, &visibilityResultsUAV);
	if (FAILED(visibilityUAVResult)) {
		logger::error("Failed to create visibility results UAV");
		return false;
	}
	Util::SetResourceName(visibilityResultsUAV, "HiZOcclusion::VisibilityResults UAV");

	// Create constant buffer for Hi-Z test parameters
	bufferDesc.ByteWidth = sizeof(HiZSettings);
	bufferDesc.Usage = D3D11_USAGE_DYNAMIC;
	bufferDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	bufferDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	bufferDesc.StructureByteStride = 0;
	bufferDesc.MiscFlags = 0;

	HRESULT paramsBufferResult = device->CreateBuffer(&bufferDesc, nullptr, &hiZTestParamsBuffer);
	if (FAILED(paramsBufferResult)) {
		logger::error("Failed to create Hi-Z test params buffer");
		return false;
	}
	Util::SetResourceName(hiZTestParamsBuffer, "HiZOcclusion::TestParams");

	// Create triple-buffered staging buffers for async readback
	D3D11_BUFFER_DESC readbackDesc = {};
	readbackDesc.ByteWidth = maxGeometryCount * sizeof(OcclusionResult);
	readbackDesc.Usage = D3D11_USAGE_STAGING;
	readbackDesc.BindFlags = 0;
	readbackDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	readbackDesc.StructureByteStride = 0;
	readbackDesc.MiscFlags = 0;

	for (int i = 0; i < AsyncReadbackState::BUFFER_COUNT; ++i) {
		HRESULT rbhr = device->CreateBuffer(&readbackDesc, nullptr, &readbackState.stagingBuffers[i]);
		if (FAILED(rbhr)) {
			logger::error("Failed to create visibility readback buffer {}", i);
			// Clean up any buffers we created
			for (int j = 0; j < i; ++j) {
				if (readbackState.stagingBuffers[j]) {
					readbackState.stagingBuffers[j]->Release();
					readbackState.stagingBuffers[j] = nullptr;
				}
				if (readbackState.completionQueries[j]) {
					readbackState.completionQueries[j]->Release();
					readbackState.completionQueries[j] = nullptr;
				}
			}
			return false;
		}
		Util::SetResourceName(readbackState.stagingBuffers[i], "HiZOcclusion::VisibilityReadback %d", i);

		// Create event query for precise GPU completion detection
		D3D11_QUERY_DESC queryDesc = {};
		queryDesc.Query = D3D11_QUERY_EVENT;
		queryDesc.MiscFlags = 0;
		HRESULT queryHr = device->CreateQuery(&queryDesc, &readbackState.completionQueries[i]);
		if (FAILED(queryHr)) {
			logger::warn("Failed to create completion query {} - falling back to polling", i);
			readbackState.completionQueries[i] = nullptr;
			// Non-fatal: will fall back to DO_NOT_WAIT polling if query creation fails
		}

		readbackState.hasPendingRead[i] = false;
		readbackState.pendingFrameIndex[i] = 0;
	}
	readbackState.writeIndex = 0;
	readbackState.readIndex = 0;
	readbackState.numPendingReads = 0;

	// Create sampler for Hi-Z sampling
	D3D11_SAMPLER_DESC sampDesc = {};
	sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
	sampDesc.MinLOD = 0;
	sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
	HRESULT sr = device->CreateSamplerState(&sampDesc, &hiZSampler);
	if (FAILED(sr)) {
		logger::error("Failed to create Hi-Z sampler");
		return false;
	}
	Util::SetResourceName(hiZSampler, "HiZOcclusion::PointSampler");

	// Create GPU timestamp queries for accurate timing (triple-buffered)
	for (uint32_t i = 0; i < GPU_TIMING_BUFFER_COUNT; ++i) {
		D3D11_QUERY_DESC timestampDesc = {};
		timestampDesc.Query = D3D11_QUERY_TIMESTAMP;
		timestampDesc.MiscFlags = 0;

		D3D11_QUERY_DESC disjointDesc = {};
		disjointDesc.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
		disjointDesc.MiscFlags = 0;

		if (FAILED(device->CreateQuery(&disjointDesc, &gpuTimingQueries[i].disjointQuery)) ||
			FAILED(device->CreateQuery(&timestampDesc, &gpuTimingQueries[i].beginTimestamp)) ||
			FAILED(device->CreateQuery(&timestampDesc, &gpuTimingQueries[i].endTimestamp))) {
			logger::warn("Failed to create GPU timestamp queries for timing slot {}", i);
			// Non-fatal: fall back to CPU timing
		}
		gpuTimingQueries[i].pending = false;
	}
	gpuTimingWriteIndex = 0;
	gpuTimingReadIndex = 0;

	// Debug output buffers
	if (settings.debugMode || settings.enableBoundsViewer) {
		// Only create debug buffer when actually debugging
		if (!debugResultsBuffer) {
			CreateDebugBuffer();
		}
	} else {
		// Release debug buffer when not needed
		ReleaseDebugBuffer();
	}
	return true;
}

void HiZOcclusion::CreateDebugBuffer()
{
	auto device = globals::d3d::device;
	if (!device)
		return;

	const uint32_t debugElementCount = maxGeometryCount;
	D3D11_BUFFER_DESC dbgDesc = {};
	dbgDesc.ByteWidth = debugElementCount * sizeof(HiZOcclusion::DebugData);
	dbgDesc.Usage = D3D11_USAGE_DEFAULT;
	dbgDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	dbgDesc.CPUAccessFlags = 0;
	dbgDesc.StructureByteStride = sizeof(HiZOcclusion::DebugData);
	dbgDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;

	HRESULT dbr = device->CreateBuffer(&dbgDesc, nullptr, &debugResultsBuffer);
	if (FAILED(dbr)) {
		logger::warn("Failed to create debugResultsBuffer");
		return;
	}
	Util::SetResourceName(debugResultsBuffer, "HiZOcclusion::DebugResults");

	D3D11_UNORDERED_ACCESS_VIEW_DESC dbgUavDesc = {};
	dbgUavDesc.Format = DXGI_FORMAT_UNKNOWN;
	dbgUavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	dbgUavDesc.Buffer.NumElements = debugElementCount;
	if (SUCCEEDED(device->CreateUnorderedAccessView(debugResultsBuffer, &dbgUavDesc, &debugResultsUAV)))
		Util::SetResourceName(debugResultsUAV, "HiZOcclusion::DebugResults UAV");
}

void HiZOcclusion::ReleaseDebugBuffer()
{
	if (debugResultsBuffer) {
		debugResultsBuffer->Release();
		debugResultsBuffer = nullptr;
	}
	if (debugResultsUAV) {
		debugResultsUAV->Release();
		debugResultsUAV = nullptr;
	}
}

bool HiZOcclusion::IsReadbackReady(uint32_t bufferIndex)
{
	auto context = globals::d3d::context;
	if (auto* query = readbackState.completionQueries[bufferIndex]) {
		BOOL done = FALSE;
		return context->GetData(query, &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && done;
	}

	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(context->Map(readbackState.stagingBuffers[bufferIndex], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)))
		return false;
	context->Unmap(readbackState.stagingBuffers[bufferIndex], 0);
	return true;
}

void HiZOcclusion::ReleaseReadbackSlot(uint32_t bufferIndex)
{
	if (!readbackState.hasPendingRead[bufferIndex])
		return;
	readbackState.hasPendingRead[bufferIndex] = false;
	readbackState.geometrySnapshots[bufferIndex].clear();
	readbackState.geometryCount[bufferIndex] = 0;
	readbackState.numPendingReads--;
}

void HiZOcclusion::ExecuteVisibilityTests()
{
	auto context = globals::d3d::context;
	auto device = globals::d3d::device;
	if (!context || !device) {
		logger::warn("ExecuteVisibilityTests: D3D context or device not initialized");
		return;
	}

	// Track whether we got fresh results this frame
	bool gotNewResults = false;

	if (readbackState.numPendingReads > 0) {
		auto readStart = std::chrono::high_resolution_clock::now();

		uint32_t newestReady = UINT32_MAX;
		while (readbackState.numPendingReads > 0) {
			const uint32_t bufferIdx = readbackState.readIndex;
			if (!readbackState.hasPendingRead[bufferIdx] || !IsReadbackReady(bufferIdx))
				break;
			if (newestReady != UINT32_MAX)
				ReleaseReadbackSlot(newestReady);
			newestReady = bufferIdx;
			readbackState.readIndex = (bufferIdx + 1) % AsyncReadbackState::BUFFER_COUNT;
		}

		if (newestReady != UINT32_MAX) {
			auto mapStart = std::chrono::high_resolution_clock::now();
			HRESULT hr = context->Map(readbackState.stagingBuffers[newestReady], 0, D3D11_MAP_READ, 0, &readbackState.mappedData[newestReady]);
			auto mapEnd = std::chrono::high_resolution_clock::now();
			stats.mapTimeMs = static_cast<float>(std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(mapEnd - mapStart).count());

			if (SUCCEEDED(hr)) {
				auto copyStart = std::chrono::high_resolution_clock::now();
				ProcessVisibilityResults(newestReady);
				gotNewResults = true;
				auto copyEnd = std::chrono::high_resolution_clock::now();
				stats.copyDataTimeMs = static_cast<float>(std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(copyEnd - copyStart).count());

				auto unmapStart = std::chrono::high_resolution_clock::now();
				context->Unmap(readbackState.stagingBuffers[newestReady], 0);
				auto unmapEnd = std::chrono::high_resolution_clock::now();
				stats.unmapTimeMs = static_cast<float>(std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(unmapEnd - unmapStart).count());
			}
			ReleaseReadbackSlot(newestReady);
		}

		auto readEnd = std::chrono::high_resolution_clock::now();
		stats.readbackTimeMs = static_cast<float>(std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(readEnd - readStart).count());
	}

	// Track stale frame count when no new results were obtained
	// The occluded sets persist from the previous frame automatically
	if (!gotNewResults && stats.lastResultFrame > 0) {
		stats.staleFrameCount = globals::state->frameCount - stats.lastResultFrame;
		if (settings.debugMode && stats.staleFrameCount > 0) {
			logger::debug("Frame {} - Using cached occlusion results from frame {} ({} frames stale, {} geometry occluded)",
				globals::state->frameCount, stats.lastResultFrame, stats.staleFrameCount, cameraOcclusion.occluded.size());
		}
	}

	// Dispatch new test if we have geometry to process
	if (!pendingGeometry.empty()) {
		geometryBounds.clear();
		pendingGeometrySnapshot.clear();
		geometryBounds.reserve(pendingGeometry.size());
		pendingGeometrySnapshot.reserve(pendingGeometry.size());

		DirectX::XMFLOAT4 sunSweep{ 0.0f, 0.0f, 0.0f, 0.0f };
		bool hasSunSweep = false;
		if (sunShadowDirectionCaptured.exchange(false, std::memory_order_acquire) && kShadowSweepDistance > 0.0f) {
			const RE::NiPoint3 direction{ sunShadowDirection[0].load(std::memory_order_relaxed), sunShadowDirection[1].load(std::memory_order_relaxed), sunShadowDirection[2].load(std::memory_order_relaxed) };
			const float length = direction.Length();
			if (length > 0.0f) {
				const float scale = kShadowSweepDistance / length;
				sunSweep = { direction.x * scale, direction.y * scale, direction.z * scale, 0.0f };
				hasSunSweep = true;
			}
		}

		for (size_t i = 0; i < pendingGeometry.size() && geometryBounds.size() < maxGeometryCount; ++i) {
			const auto& geometry = pendingGeometry[i];
			if (!geometry || geometry->worldBound.radius <= 0.0f)
				continue;

			const auto& worldBound = geometry->worldBound;
			const DirectX::XMFLOAT4 bounds{ worldBound.center.x, worldBound.center.y, worldBound.center.z, worldBound.radius };
			const uint8_t passes = pendingPasses[i];

			if (passes & kCameraPass) {
				geometryBounds.push_back({ bounds, { 0.0f, 0.0f, 0.0f, 0.0f } });
				pendingGeometrySnapshot.push_back({ geometry, kCameraPass, bounds });
			}
			if ((passes & kSunShadowPass) && hasSunSweep && geometryBounds.size() < maxGeometryCount) {
				geometryBounds.push_back({ bounds, sunSweep });
				pendingGeometrySnapshot.push_back({ geometry, kSunShadowPass, bounds });
			}
		}

		numGeometry = static_cast<uint32_t>(geometryBounds.size());

		if (numGeometry == 0) {
			return;
		}

		logger::debug("ExecuteVisibilityTests: Frame {} - Processing {} test entries", globals::state->frameCount, numGeometry);

		// Execute HiZ Tests for this frame
		DispatchComputeShader();

		// Check if we have a free staging buffer
		if (readbackState.numPendingReads >= AsyncReadbackState::BUFFER_COUNT) {
			logger::warn("All {} staging buffers are full! GPU readback is severely delayed. Skipping oldest buffer.",
				AsyncReadbackState::BUFFER_COUNT);
			const uint32_t oldestIdx = readbackState.readIndex;
			ReleaseReadbackSlot(oldestIdx);
			readbackState.readIndex = (oldestIdx + 1) % AsyncReadbackState::BUFFER_COUNT;
		}

		// Copy current frame results to next available staging buffer
		uint32_t writeIdx = readbackState.writeIndex;

		auto copyStart = std::chrono::high_resolution_clock::now();
		context->CopyResource(readbackState.stagingBuffers[writeIdx], visibilityResultsBuffer);

		// Issue event query to detect when GPU copy completes
		if (readbackState.completionQueries[writeIdx]) {
			context->End(readbackState.completionQueries[writeIdx]);
		}

		auto copyEnd = std::chrono::high_resolution_clock::now();
		stats.copyTimeMs = static_cast<float>(std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(copyEnd - copyStart).count());

		// Store geometry snapshot WITH this buffer so results match when read back
		readbackState.geometrySnapshots[writeIdx].swap(pendingGeometrySnapshot);
		pendingGeometrySnapshot.clear();
		readbackState.geometryCount[writeIdx] = numGeometry;
		readbackState.cameraForward[writeIdx] = currentCameraForward;
		auto* testCamera = RE::Main::WorldRootCamera();
		readbackState.hasCameraWorld[writeIdx] = testCamera != nullptr;
		if (testCamera) {
			readbackState.cameraWorld[writeIdx] = testCamera->world;
		}

		// Mark buffer as pending
		readbackState.hasPendingRead[writeIdx] = true;
		readbackState.pendingFrameIndex[writeIdx] = globals::state->frameCount;
		readbackState.numPendingReads++;

		// Advance write index for next frame
		readbackState.writeIndex = (readbackState.writeIndex + 1) % AsyncReadbackState::BUFFER_COUNT;

		// Update statistics
		stats.frameIndex = globals::state->frameCount;
	}
}

void HiZOcclusion::UnbindD3DResources()
{
	auto context = globals::d3d::context;

	// Local null arrays for unbinding - avoids per-instance member overhead
	ID3D11Buffer* nullCBs[1] = { nullptr };
	ID3D11SamplerState* nullSamplers[1] = { nullptr };
	ID3D11ShaderResourceView* nullSRVs[2] = { nullptr, nullptr };
	ID3D11UnorderedAccessView* nullUAV[3] = { nullptr, nullptr, nullptr };

	context->CSSetShaderResources(0, 2, nullSRVs);               // t0 and t1
	context->CSSetUnorderedAccessViews(0, 3, nullUAV, nullptr);  // u0, u1, u2
	context->CSSetShader(nullptr, nullptr, 0);
	context->CSSetSamplers(0, 1, nullSamplers);
	context->CSSetConstantBuffers(0, 1, nullCBs);
}

void HiZOcclusion::DispatchComputeShader()
{
	auto* context = globals::d3d::context;
	auto* device = globals::d3d::device;
	auto* renderer = globals::game::renderer;
	if (!context || !device || !renderer) {
		logger::warn("DispatchComputeShader: missing D3D context/device/renderer");
		return;
	}

	if (!hiZTestCS || !geometryBoundsBuffer || !visibilityResultsBuffer || !hiZTestParamsBuffer || !hiZSRV || !hiZSampler) {
		logger::warn("DispatchComputeShader: required resources not ready");
		return;
	}

	// geometryBounds and pendingGeometrySnapshot are already populated by ExecuteVisibilityTests()
	if (numGeometry == 0 || geometryBounds.empty()) {
		return;
	}

	// Update the buffer for GPU
	const D3D11_BOX boundsBox{ 0, 0, 0, numGeometry * static_cast<UINT>(sizeof(TestEntry)), 1, 1 };
	context->UpdateSubresource(geometryBoundsBuffer, 0, &boundsBox, geometryBounds.data(), 0, 0);

	// Update constant buffer with camera parameters
	{
		D3D11_MAPPED_SUBRESOURCE mapped{};
		HiZSettings params{};
		params.hiZParams = DirectX::XMFLOAT4(
			static_cast<float>(hiZMipCount),
			kConservativeBias,
			static_cast<float>(numGeometry),
			settings.debugMode ? 1.0f : 0.0f);
		auto eyePos = Util::GetEyePosition();
		params.cameraWorldPos = DirectX::XMFLOAT3(eyePos.x, eyePos.y, eyePos.z);

		const auto& projection = globals::game::shadowState->GetRuntimeData().cameraData.getEye().projMat;
		params.guardBand = { GuardBandUV(std::abs(projection(0, 0)), kGuardAngle), GuardBandUV(std::abs(projection(1, 1)), kGuardAngle) };

		// Only pack overlay settings when debug/overlay is actually enabled
		// This avoids unnecessary CPU work per dispatch in production
		if (settings.enableBoundsViewer || settings.debugMode) {
			params.overlaySettings = DirectX::XMFLOAT4(
				settings.enableBoundsViewer ? 1.0f : 0.0f,
				static_cast<float>(settings.boundsMaxObjects),
				0.0f, 0.0f);

			// Pack color toggles into float4 (7 bits used)
			float toggleBits = 0.0f;
			if (settings.showVisTestPassed)
				toggleBits += 1.0f;  // bit 0
			if (settings.showVisInsideBounds)
				toggleBits += 2.0f;  // bit 1
			if (settings.showVisInvalidRadius)
				toggleBits += 4.0f;  // bit 2
			if (settings.showCulledFrustum)
				toggleBits += 8.0f;  // bit 3
			if (settings.showCulledNoEarlyOut)
				toggleBits += 16.0f;  // bit 4
			params.overlayColorToggles = DirectX::XMFLOAT4(toggleBits, 0.0f, 0.0f, 0.0f);
		}

		D3D11_TEXTURE2D_DESC texDesc{};
		REX::W32::AsReal(renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].texture)->GetDesc(&texDesc);

		params.bufferDim = { (float)texDesc.Width, (float)texDesc.Height };

		if (SUCCEEDED(context->Map(hiZTestParamsBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			memcpy(mapped.pData, &params, sizeof(HiZSettings));
			context->Unmap(hiZTestParamsBuffer, 0);
		} else {
			logger::warn("ExecuteVisibilityTests: failed to map hiZTestParamsBuffer");
			return;
		}

		if (settings.debugMode) {
			logger::debug(
				"HiZ Dispatch params: mipCount={}, bias={:.4f}, geomCount={}, "
				"camPos=({:.1f},{:.1f},{:.1f}), bufDim=({:.0f},{:.0f})",
				hiZMipCount, kConservativeBias, numGeometry,
				params.cameraWorldPos.x, params.cameraWorldPos.y, params.cameraWorldPos.z,
				params.bufferDim.x, params.bufferDim.y);

			// Log first 3 geometry bounds to verify world-space coords
			for (uint32_t i = 0; i < std::min<uint32_t>(3, numGeometry); ++i) {
				const auto& b = geometryBounds[i].bounds;
				const auto& sweep = geometryBounds[i].sweep;
				logger::debug("  bounds[{}]: center=({:.1f},{:.1f},{:.1f}) radius={:.1f} sweep=({:.1f},{:.1f},{:.1f})",
					i, b.x, b.y, b.z, b.w, sweep.x, sweep.y, sweep.z);
			}
		}
	}

	// Bind resources and dispatch Hi-Z test compute shader for batch processing
	{
		if (settings.enableBoundsViewer) {
			if (!boundsOverlayTex || boundsOverlayW != hiZWidth || boundsOverlayH != hiZHeight) {
				ReleaseBoundsOverlayResources();
				SetupBoundsOverlayResources(hiZWidth, hiZHeight);
			}
			ClearBoundsOverlay();
		}

		const bool overlayEnabled = settings.enableBoundsViewer && (boundsOverlayUAV != nullptr);

		UINT uavCount = overlayEnabled ? 3u : 2u;
		ID3D11UnorderedAccessView* uavs[3] = {
			visibilityResultsUAV,
			(settings.debugMode || settings.enableBoundsViewer) ? debugResultsUAV : nullptr,
			overlayEnabled ? boundsOverlayUAV : nullptr
		};
		context->CSSetUnorderedAccessViews(0, uavCount, uavs, nullptr);

		ID3D11ShaderResourceView* srvs[] = { hiZSRV, geometryBoundsSRV };
		context->CSSetShaderResources(0, 2, srvs);
		context->CSSetConstantBuffers(0, 1, &hiZTestParamsBuffer);

		ID3D11Buffer* frameBuffers[1]{ *globals::game::perFrame.get() };
		context->CSSetConstantBuffers(12, 1, frameBuffers);

		if (hiZSampler) {
			context->CSSetSamplers(0, 1, &hiZSampler);
		}

		// Bind the appropriate shader variant:
		// - hiZTestCS: production (lightweight, no debug overlay code compiled in)
		// - hiZTestCSDebug: debug variant with ENABLE_DEBUG_OVERLAY define
		// Fallback to production shader if debug variant isn't compiled yet
		ID3D11ComputeShader* activeCS = hiZTestCS;
		if ((settings.enableBoundsViewer || settings.debugMode) && hiZTestCSDebug) {
			activeCS = hiZTestCSDebug;
		}
		context->CSSetShader(activeCS, nullptr, 0);

		// Dispatch for batch processing with GPU timestamp profiling
		{
			const uint32_t threadGroupSize = 256;
			uint32_t numGroups = (numGeometry + threadGroupSize - 1) / threadGroupSize;

			// Try to read completed GPU timing from previous frames (async readback)
			auto& readQuery = gpuTimingQueries[gpuTimingReadIndex];
			if (readQuery.pending && readQuery.disjointQuery) {
				D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjointData = {};
				HRESULT disjointResult = context->GetData(readQuery.disjointQuery, &disjointData, sizeof(disjointData), D3D11_ASYNC_GETDATA_DONOTFLUSH);
				if (disjointResult == S_OK) {
					UINT64 beginTimestamp = 0, endTimestamp = 0;
					HRESULT beginResult = context->GetData(readQuery.beginTimestamp, &beginTimestamp, sizeof(beginTimestamp), D3D11_ASYNC_GETDATA_DONOTFLUSH);
					HRESULT endResult = context->GetData(readQuery.endTimestamp, &endTimestamp, sizeof(endTimestamp), D3D11_ASYNC_GETDATA_DONOTFLUSH);

					if (beginResult == S_OK && endResult == S_OK && !disjointData.Disjoint && disjointData.Frequency > 0) {
						// Calculate GPU time in milliseconds
						double gpuTimeMs = static_cast<double>(endTimestamp - beginTimestamp) / static_cast<double>(disjointData.Frequency) * 1000.0;
						stats.gpuCullingTimeMs = static_cast<float>(gpuTimeMs);
					}
					readQuery.pending = false;
					gpuTimingReadIndex = (gpuTimingReadIndex + 1) % GPU_TIMING_BUFFER_COUNT;
				}
			}

			// Start GPU timing for this frame's dispatch
			auto& writeQuery = gpuTimingQueries[gpuTimingWriteIndex];
			bool useGpuTiming = writeQuery.disjointQuery && writeQuery.beginTimestamp && writeQuery.endTimestamp && !writeQuery.pending;

			if (useGpuTiming) {
				context->Begin(writeQuery.disjointQuery);
				context->End(writeQuery.beginTimestamp);
			}

			context->Dispatch(numGroups, 1, 1);

			if (useGpuTiming) {
				context->End(writeQuery.endTimestamp);
				context->End(writeQuery.disjointQuery);
				writeQuery.pending = true;
				gpuTimingWriteIndex = (gpuTimingWriteIndex + 1) % GPU_TIMING_BUFFER_COUNT;
			}

			if (settings.enableBoundsViewer && boundsOverlayUAV) {
				overlayUpdatedThisFrame = true;
			}
		}

		// Unbind resources (must pass arrays of nulls)
		ID3D11ShaderResourceView* nullSRVs_tests[2] = { nullptr, nullptr };
		context->CSSetShaderResources(0, 2, nullSRVs_tests);
		ID3D11UnorderedAccessView* nullUAVs_tests[3] = { nullptr, nullptr, nullptr };
		context->CSSetUnorderedAccessViews(0, 3, nullUAVs_tests, nullptr);
		ID3D11SamplerState* nullSamplers_tests[1] = { nullptr };
		context->CSSetSamplers(0, 1, nullSamplers_tests);
		context->CSSetShader(nullptr, nullptr, 0);
	}
}

void HiZOcclusion::ProcessVisibilityResults(uint32_t bufferIndex)
{
	// Track when we received fresh results
	stats.lastResultFrame = globals::state->frameCount;
	stats.staleFrameCount = 0;

	// Read from the correct triple-buffered staging buffer
	const HiZOcclusion::OcclusionResult* visibilityData = static_cast<const HiZOcclusion::OcclusionResult*>(readbackState.mappedData[bufferIndex].pData);

	// Use the geometry snapshot that was stored with this buffer
	const auto& geometrySnapshot = readbackState.geometrySnapshots[bufferIndex];
	const uint32_t geometryCount = readbackState.geometryCount[bufferIndex];

	OcclusionTracker camera;
	OcclusionTracker shadow;
	camera.occluded.reserve(cameraOcclusion.occluded.size());
	shadow.occluded.reserve(shadowOcclusion.occluded.size());

	for (uint32_t i = 0; i < geometryCount && i < geometrySnapshot.size(); ++i) {
		const auto& entry = geometrySnapshot[i];
		if (!entry.geometry)
			continue;
		stats.totalTested++;

		auto* geometry = entry.geometry.get();
		const bool shadowPass = entry.pass == kSunShadowPass;
		const auto& previous = shadowPass ? shadowOcclusion : cameraOcclusion;
		auto& next = shadowPass ? shadow : camera;
		bool keepState = false;
		bool occluded = false;

		switch (visibilityData[i].result) {
		case static_cast<uint32_t>(-3):  // Not culled: Test passed
			stats.visTestPassed++;
			break;
		case static_cast<uint32_t>(-2):  // Not culled: Undecidable
			stats.visInsideBounds++;
			break;
		case static_cast<uint32_t>(-1):  // Not culled: Invalid Radius
			stats.visInvalidRadius++;
			break;
		case 0u:  // default value
			stats.defaultValue++;
			keepState = true;
			break;
		case 1u:  // Outside the view
			stats.culledFrustum++;
			occluded = shadowPass;
			break;
		case 2u:  // Culled: No early out
			stats.culledNoEarlyOut++;
			occluded = settings.cullNoEarlyOut;
			break;
		default:
			keepState = true;
			break;
		}

		// carried over, its bound is from an older test
		if (keepState) {
			if (auto it = previous.occluded.find(geometry); it != previous.occluded.end()) {
				next.occluded.emplace(geometry, OccludedEntry{ it->second.geometry, it->second.bounds, false });
			}
			continue;
		}

		if (!occluded)
			continue;

		next.occluded.emplace(geometry, OccludedEntry{ entry.geometry, entry.bounds, true });
	}

	for (auto& [geometry, geo] : cameraOcclusion.occluded) {
		if (!camera.occluded.contains(geometry))
			SetOccludedFlag(geometry, false);
	}
	for (uint32_t i = 0; i < geometryCount && i < geometrySnapshot.size(); ++i) {
		const auto& entry = geometrySnapshot[i];
		if (entry.geometry && entry.pass == kCameraPass && IsGeometryOccluded(entry.geometry.get()) && !camera.occluded.contains(entry.geometry.get()))
			SetOccludedFlag(entry.geometry.get(), false);
	}
	for (auto& [geometry, geo] : camera.occluded)
		SetOccludedFlag(geometry, true);

	cameraOcclusion = std::move(camera);
	shadowOcclusion = std::move(shadow);
	appliedShadowForward = readbackState.cameraForward[bufferIndex];
	appliedCameraWorld = readbackState.cameraWorld[bufferIndex];
	appliedCameraWorldValid = readbackState.hasCameraWorld[bufferIndex];

	if (settings.debugMode) {
		logger::debug(
			"Visibility results: passed={}, undecided={}, invalid={}, "
			"outside={}, occluded={}, default={}",
			stats.visTestPassed, stats.visInsideBounds, stats.visInvalidRadius,
			stats.culledFrustum, stats.culledNoEarlyOut, stats.defaultValue);
	}
}

void HiZOcclusion::SetOccludedFlag(RE::BSGeometry* geometry, bool occluded)
{
	static_assert(sizeof(geometry->GetFlags()) == sizeof(uint32_t));
	std::atomic_ref<uint32_t> bits(*reinterpret_cast<uint32_t*>(&geometry->GetFlags()));
	if (occluded)
		bits.fetch_or(kOccludedFlag, std::memory_order_relaxed);
	else
		bits.fetch_and(~kOccludedFlag, std::memory_order_relaxed);
}

void HiZOcclusion::ClearOcclusionState()
{
	for (auto& [geometry, geo] : cameraOcclusion.occluded)
		SetOccludedFlag(geometry, false);
	cameraOcclusion = {};
	shadowOcclusion = {};
	appliedCameraWorldValid = false;
}

void HiZOcclusion::ClearShadowOcclusionState()
{
	shadowOcclusion = {};
}

void HiZOcclusion::ReleaseGeometryReferences()
{
	ClearOcclusionState();
	for (uint32_t i = 0; i < AsyncReadbackState::BUFFER_COUNT; ++i)
		ReleaseReadbackSlot(i);
	readbackState.readIndex = readbackState.writeIndex;
	pendingGeometry.clear();
	pendingPasses.clear();
	pendingGeometryIndex.clear();
	pendingGeometrySnapshot.clear();
	geometryBounds.clear();
	InvalidateTileDepth();
}

void HiZOcclusion::InvalidateTileDepth()
{
	for (auto& slot : tileSlots)
		slot.pending = false;
	{
		std::lock_guard lock(tileLock);
		latestBasis.valid = false;
	}
	coverageFrame.store(UINT32_MAX, std::memory_order_release);
}

void HiZOcclusion::UpdateCameraMotion()
{
	auto* camera = RE::Main::WorldRootCamera();
	if (!camera)
		return;

	const auto& rotate = camera->world.rotate;
	const DirectX::XMFLOAT3 forward{ rotate.entry[0][0], rotate.entry[1][0], rotate.entry[2][0] };
	const auto eyePosition = Util::GetEyePosition();
	const DirectX::XMFLOAT3 position{ eyePosition.x, eyePosition.y, eyePosition.z };

	if (hasCameraHistory) {
		const float moved = Distance(position, lastEyePosition);
		frameRotation = Angle(forward, lastCameraForward);
		if (moved > kCameraCutDistance || frameRotation > kCameraCutAngle) {
			ClearOcclusionState();
			for (uint32_t i = 0; i < AsyncReadbackState::BUFFER_COUNT; ++i)
				ReleaseReadbackSlot(i);
			readbackState.readIndex = readbackState.writeIndex;
			InvalidateTileDepth();
		}
	}

	currentCameraForward = forward;
	lastCameraForward = forward;
	lastEyePosition = position;
	hasCameraHistory = true;
}

uint8_t HiZOcclusion::GetPassKind(uint32_t renderMode)
{
	switch (renderMode) {
	case 0:
	case 12:
		return kCameraPass;
	case 14:
		return kSunShadowPass;
	default:
		return 0;
	}
}

// mode 12 is the depth prepass, main draws with depth equal and needs both culled alike
bool HiZOcclusion::IsMainViewRenderMode(uint32_t renderMode)
{
	return renderMode == 0 || renderMode == 12;
}

const char* HiZOcclusion::GetRenderModeName(uint32_t renderMode)
{
	switch (renderMode) {
	case 0:
		return T(TKEY("render_mode_world"), "World");
	case 12:
		return T(TKEY("render_mode_depth_prepass"), "Depth Prepass");
	case 13:
		return T(TKEY("render_mode_spot_shadow_map"), "Spot Light Shadow Maps");
	case 14:
		return T(TKEY("render_mode_sun_shadow_cascades"), "Sun Shadow Cascades");
	case 15:
		return T(TKEY("render_mode_omni_shadow_map"), "Omni Light Shadow Maps");
	case 18:
		return T(TKEY("render_mode_local_map"), "Local Map");
	case 19:
		return T(TKEY("render_mode_local_map_second"), "Local Map (Second Pass)");
	case 22:
		return T(TKEY("render_mode_first_person"), "First Person");
	case 23:
		return T(TKEY("render_mode_screen_splatter"), "Screen Splatter");
	case 25:
		return T(TKEY("render_mode_cubemap_lod"), "Cubemap LOD");
	case 27:
		return T(TKEY("render_mode_decals"), "Decals");
	case 28:
		return T(TKEY("render_mode_precipitation_occlusion"), "Precipitation Occlusion");
	default:
		return T(TKEY("render_mode_unknown"), "Unknown");
	}
}

bool HiZOcclusion::IsMainViewRegistration(uint32_t renderMode, const RE::BSGraphics::BSShaderAccumulator* accum)
{
	if (renderMode == 12) {
		static REL::Relocation<RE::BSGraphics::BSShaderAccumulator**> worldShadowMaskAccumulator{ REL::RelocationID(528063, 415008) };
		return accum == *worldShadowMaskAccumulator;
	}
	return accum->camera == RE::Main::WorldRootCamera();
}

void HiZOcclusion::CaptureSunShadowDirection(const RE::NiCamera* camera)
{
	if (!camera)
		return;
	const auto& rotate = camera->world.rotate;
	sunShadowDirection[0].store(rotate.entry[0][0], std::memory_order_relaxed);
	sunShadowDirection[1].store(rotate.entry[1][0], std::memory_order_relaxed);
	sunShadowDirection[2].store(rotate.entry[2][0], std::memory_order_relaxed);
	sunShadowDirectionCaptured.store(true, std::memory_order_release);
}

bool HiZOcclusion::IsGeometryOccluded(RE::BSGeometry* geometry) const
{
	if (!geometry)
		return false;
	return (geometry->GetFlags().underlying() & kOccludedFlag) != 0;
}

bool HiZOcclusion::IsShadowCasterOccluded(RE::BSGeometry* geometry) const
{
	return geometry && shadowOcclusion.occluded.contains(geometry);
}

bool HiZOcclusion::IsPlayerAttachedGeometry(RE::BSGeometry* geometry, RE::TESObjectREFR* refr) const
{
	auto* player = RE::PlayerCharacter::GetSingleton();
	if (!player)
		return false;

	if (refr == player || (grabbedReference && refr == grabbedReference))
		return true;

	auto* thirdPerson = player->Get3D(false);
	auto* firstPerson = player->Get3D(true);
	for (auto* node = geometry->parent; node; node = node->parent) {
		if (node == thirdPerson || node == firstPerson)
			return true;
	}
	return false;
}

namespace
{
	enum RecheckSegmentResult : uint32_t
	{
		kSegmentHidden,
		kSegmentOutside,
		kSegmentVisible,
		kSegmentUndecided
	};

	struct TileParams
	{
		uint32_t renderW;
		uint32_t renderH;
		uint32_t countX;
		uint32_t countY;
		uint32_t tileSize;
		uint32_t pad[3];
	};

	constexpr std::array<float, 6> kSweepFractions{ 0.0f, 0.0625f, 0.125f, 0.25f, 0.5f, 1.0f };

	// no clib name, RegisterObject 99923 / 106567
	constexpr std::uintptr_t kAccumulatorLightMaskMode = 0x160;
	constexpr std::uintptr_t kAccumulatorLightMask = 0x164;

	struct Projected
	{
		float u;
		float v;
		float depth;
	};

	// NiCamera::WorldPtToScreenPt3 69270 / 70640, top left origin
	Projected Project(const HiZOcclusion::ViewBasis& a_basis, const RE::NiPoint3& a_point)
	{
		const auto& m = a_basis.worldToCam;
		const float x = m[0][0] * a_point.x + m[0][1] * a_point.y + m[0][2] * a_point.z + m[0][3];
		const float y = m[1][0] * a_point.x + m[1][1] * a_point.y + m[1][2] * a_point.z + m[1][3];
		const float w = std::abs(m[3][0] * a_point.x + m[3][1] * a_point.y + m[3][2] * a_point.z + m[3][3]);
		return { 0.5f * x / w + 0.5f, 0.5f - 0.5f * y / w, w };
	}

	RE::NiPoint3 Unproject(const HiZOcclusion::ViewBasis& a_basis, float a_u, float a_v, float a_depth)
	{
		const auto& m = a_basis.worldToCam;
		const auto& n = a_basis.unproject;
		const float x = (2.0f * a_u - 1.0f) * a_depth - m[0][3];
		const float y = (1.0f - 2.0f * a_v) * a_depth - m[1][3];
		const float w = a_basis.depthSign * a_depth - m[3][3];
		return { n[0][0] * x + n[0][1] * y + n[0][2] * w, n[1][0] * x + n[1][1] * y + n[1][2] * w, n[2][0] * x + n[2][1] * y + n[2][2] * w };
	}

	float ViewDepth(const HiZOcclusion::ViewBasis& a_basis, const RE::NiPoint3& a_point)
	{
		return (a_point - a_basis.eye).Dot(a_basis.forward);
	}

	float QuadArea(const std::array<RE::NiPoint2, 4>& a_quad)
	{
		float area = 0.0f;
		for (uint32_t i = 0; i < 4; ++i) {
			const auto& p = a_quad[i];
			const auto& q = a_quad[(i + 1) % 4];
			area += p.x * q.y - q.x * p.y;
		}
		return 0.5f * area;
	}

	bool InsideQuad(const std::array<RE::NiPoint2, 4>& a_quad, float a_sign, float a_x, float a_y)
	{
		for (uint32_t i = 0; i < 4; ++i) {
			const auto& p = a_quad[i];
			const auto& q = a_quad[(i + 1) % 4];
			if (a_sign * ((q.x - p.x) * (a_y - p.y) - (q.y - p.y) * (a_x - p.x)) < 0.0f) {
				return false;
			}
		}
		return true;
	}

	// view aligned box of the sphere, as the gpu test
	void ExtendRect(const HiZOcclusion::ViewBasis& a_basis, const RE::NiPoint3& a_center, float a_radius, float& a_uMin, float& a_vMin, float& a_uMax, float& a_vMax)
	{
		for (uint32_t i = 0; i < 8; ++i) {
			const auto corner = a_center + a_basis.right * ((i & 1) ? a_radius : -a_radius) + a_basis.up * ((i & 2) ? a_radius : -a_radius) + a_basis.forward * ((i & 4) ? a_radius : -a_radius);
			const auto projected = Project(a_basis, corner);
			a_uMin = std::min(a_uMin, projected.u);
			a_vMin = std::min(a_vMin, projected.v);
			a_uMax = std::max(a_uMax, projected.u);
			a_vMax = std::max(a_vMax, projected.v);
		}
	}
}

HiZOcclusion::ViewBasis HiZOcclusion::CaptureBasis(const RE::NiCamera* camera)
{
	ViewBasis basis;
	if (!camera) {
		return basis;
	}

	const auto& frustum = camera->GetRuntimeData2().viewFrustum;
	if (frustum.bOrtho || frustum.fRight <= frustum.fLeft || frustum.fTop <= frustum.fBottom || frustum.fNear <= 0.0f || frustum.fFar <= frustum.fNear) {
		return basis;
	}

	std::memcpy(basis.worldToCam, camera->GetRuntimeData().worldToCam, sizeof(basis.worldToCam));
	const auto& m = basis.worldToCam;
	const float a = m[0][0];
	const float b = m[0][1];
	const float c = m[0][2];
	const float d = m[1][0];
	const float e = m[1][1];
	const float f = m[1][2];
	const float g = m[3][0];
	const float h = m[3][1];
	const float k = m[3][2];
	const float determinant = a * (e * k - f * h) - b * (d * k - f * g) + c * (d * h - e * g);
	if (!(std::abs(determinant) > 1e-12f)) {
		return basis;
	}
	const float inverse = 1.0f / determinant;
	basis.unproject[0][0] = (e * k - f * h) * inverse;
	basis.unproject[0][1] = (c * h - b * k) * inverse;
	basis.unproject[0][2] = (b * f - c * e) * inverse;
	basis.unproject[1][0] = (f * g - d * k) * inverse;
	basis.unproject[1][1] = (a * k - c * g) * inverse;
	basis.unproject[1][2] = (c * d - a * f) * inverse;
	basis.unproject[2][0] = (d * h - e * g) * inverse;
	basis.unproject[2][1] = (b * g - a * h) * inverse;
	basis.unproject[2][2] = (a * e - b * d) * inverse;

	const auto& rotate = camera->world.rotate;
	basis.eye = camera->world.translate;
	basis.forward = { rotate.entry[0][0], rotate.entry[1][0], rotate.entry[2][0] };
	basis.up = { rotate.entry[0][1], rotate.entry[1][1], rotate.entry[2][1] };
	basis.right = { rotate.entry[0][2], rotate.entry[1][2], rotate.entry[2][2] };
	const auto ahead = basis.eye + basis.forward;
	basis.depthSign = m[3][0] * ahead.x + m[3][1] * ahead.y + m[3][2] * ahead.z + m[3][3] < 0.0f ? -1.0f : 1.0f;
	basis.guardScaleX = 2.0f / (frustum.fRight - frustum.fLeft);
	basis.guardScaleY = 2.0f / (frustum.fTop - frustum.fBottom);
	basis.nearPlane = frustum.fNear;
	basis.farPlane = frustum.fFar;
	basis.valid = true;
	return basis;
}

bool HiZOcclusion::EnsureTileResources()
{
	auto* device = globals::d3d::device;
	if (!device || !hiZWidth || !hiZHeight) {
		return false;
	}
	if (tileDepthTexture && tileRenderW == hiZWidth && tileRenderH == hiZHeight) {
		return true;
	}

	ReleaseTileResources();

	const uint32_t size = hiZWidth > kLargeRenderWidth ? 32u : 16u;
	const uint32_t countX = (hiZWidth + size - 1) / size;
	const uint32_t countY = (hiZHeight + size - 1) / size;

	// one extra row and column for the last corners
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = countX + 1;
	desc.Height = countY + 1;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	if (FAILED(device->CreateTexture2D(&desc, nullptr, tileDepthTexture.put())) || FAILED(device->CreateUnorderedAccessView(tileDepthTexture.get(), nullptr, tileDepthUAV.put()))) {
		ReleaseTileResources();
		return false;
	}
	Util::SetResourceName(tileDepthTexture.get(), "HiZOcclusion::TileDepth");

	D3D11_TEXTURE2D_DESC stagingDesc = desc;
	stagingDesc.Usage = D3D11_USAGE_STAGING;
	stagingDesc.BindFlags = 0;
	stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	D3D11_QUERY_DESC queryDesc{ D3D11_QUERY_EVENT, 0 };
	for (auto& slot : tileSlots) {
		if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, slot.staging.put())) || FAILED(device->CreateQuery(&queryDesc, slot.done.put()))) {
			ReleaseTileResources();
			return false;
		}
	}

	if (!tileParamsCB) {
		tileParamsCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<TileParams>(), "HiZOcclusion::TileParams");
	}

	tileCountX = countX;
	tileCountY = countY;
	tileRenderW = hiZWidth;
	tileRenderH = hiZHeight;
	tileSize = size;
	tileWriteIndex = 0;
	return true;
}

void HiZOcclusion::ReleaseTileResources()
{
	for (auto& slot : tileSlots) {
		slot.staging = nullptr;
		slot.done = nullptr;
		slot.pending = false;
	}
	tileDepthUAV = nullptr;
	tileDepthTexture = nullptr;
	tileCountX = 0;
	tileCountY = 0;
	tileRenderW = 0;
	tileRenderH = 0;
	tileWriteIndex = 0;
}

void HiZOcclusion::DispatchTileDepth()
{
	auto* context = globals::d3d::context;
	auto* depthSRV = GetSourceDepthSRV();
	if (!context || !hiZTileDepthCS || !depthSRV || !EnsureTileResources()) {
		return;
	}

	const TileParams params{ tileRenderW, tileRenderH, tileCountX, tileCountY, tileSize, { 0, 0, 0 } };
	tileParamsCB->Update(params);

	ID3D11ShaderResourceView* srvs[1]{ depthSRV };
	ID3D11UnorderedAccessView* uavs[1]{ tileDepthUAV.get() };
	ID3D11Buffer* constantBuffers[1]{ tileParamsCB->CB() };
	ID3D11Buffer* frameBuffers[1]{ *globals::game::perFrame.get() };
	context->CSSetShaderResources(0, 1, srvs);
	context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
	context->CSSetConstantBuffers(0, 1, constantBuffers);
	context->CSSetConstantBuffers(12, 1, frameBuffers);
	context->CSSetShader(hiZTileDepthCS, nullptr, 0);
	context->Dispatch(tileCountX + 1, tileCountY + 1, 1);

	ID3D11ShaderResourceView* nullSRVs[1]{ nullptr };
	ID3D11UnorderedAccessView* nullUAVs[1]{ nullptr };
	context->CSSetShaderResources(0, 1, nullSRVs);
	context->CSSetUnorderedAccessViews(0, 1, nullUAVs, nullptr);
	context->CSSetShader(nullptr, nullptr, 0);

	auto& slot = tileSlots[tileWriteIndex];
	context->CopyResource(slot.staging.get(), tileDepthTexture.get());
	context->End(slot.done.get());
	slot.basis = CaptureBasis(RE::Main::WorldRootCamera());
	slot.countX = tileCountX;
	slot.countY = tileCountY;
	slot.renderW = tileRenderW;
	slot.renderH = tileRenderH;
	slot.tileSize = tileSize;
	slot.frame = globals::state->frameCount;
	slot.actors.clear();
	const auto addActor = [&slot](RE::Actor* a_actor) {
		if (const auto* root = a_actor ? a_actor->Get3D(false) : nullptr; root && root->worldBound.radius > 0.0f) {
			const auto& bound = root->worldBound;
			slot.actors.emplace_back(bound.center.x, bound.center.y, bound.center.z, bound.radius + kActorMargin);
		}
	};
	addActor(RE::PlayerCharacter::GetSingleton());
	if (auto* lists = RE::ProcessLists::GetSingleton()) {
		for (auto& handle : lists->highActorHandles) {
			addActor(handle.get().get());
		}
	}
	slot.pending = true;
	tileWriteIndex = (tileWriteIndex + 1) % kTileSlots;
}

void HiZOcclusion::ReadTileDepth()
{
	auto* context = globals::d3d::context;
	if (!context || !tileDepthTexture) {
		return;
	}

	// newest finished copy
	int32_t newest = -1;
	for (uint32_t step = 0; step < kTileSlots; ++step) {
		const uint32_t index = (tileWriteIndex + step) % kTileSlots;
		auto& slot = tileSlots[index];
		if (!slot.pending) {
			continue;
		}
		BOOL done = FALSE;
		if (context->GetData(slot.done.get(), &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK || !done) {
			continue;
		}
		if (newest >= 0) {
			tileSlots[newest].pending = false;
		}
		newest = static_cast<int32_t>(index);
	}
	if (newest < 0) {
		return;
	}

	auto& slot = tileSlots[newest];
	slot.pending = false;
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(context->Map(slot.staging.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
		return;
	}
	{
		std::lock_guard lock(tileLock);
		const uint32_t rowLength = slot.countX + 1;
		latestTiles.resize(static_cast<size_t>(rowLength) * (slot.countY + 1));
		for (uint32_t y = 0; y <= slot.countY; ++y) {
			std::memcpy(latestTiles.data() + static_cast<size_t>(y) * rowLength, static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch, rowLength * sizeof(DirectX::XMFLOAT4));
		}
		latestBasis = slot.basis;
		latestTileCountX = slot.countX;
		latestTileCountY = slot.countY;
		latestRenderW = slot.renderW;
		latestRenderH = slot.renderH;
		latestTileSize = slot.tileSize;
		latestTileFrame = slot.frame;
		latestActors = slot.actors;
	}
	context->Unmap(slot.staging.get(), 0);
}

void HiZOcclusion::BuildCoverage()
{
	coverageMips.clear();
	distantCoverageMips.clear();
	coverageMipSizes.clear();
	coverageBasis = CaptureBasis(RE::Main::WorldRootCamera());

	std::lock_guard lock(tileLock);
	const auto& from = latestBasis;
	const auto& to = coverageBasis;
	const uint32_t countX = latestTileCountX;
	const uint32_t countY = latestTileCountY;
	const uint32_t rowLength = countX + 1;
	if (!to.valid || !from.valid || !countX || !countY || latestTiles.size() != static_cast<size_t>(rowLength) * (countY + 1)) {
		coverageBasis.valid = false;
		return;
	}
	coverageTileFrame = latestTileFrame;

	// tiles share their corners, so the projected quads leave no seams
	const uint32_t latticeW = countX * kCoverageSamples + 1;
	const uint32_t latticeH = countY * kCoverageSamples + 1;
	const float latticeScaleX = static_cast<float>(countX * kCoverageSamples);
	const float latticeScaleY = static_cast<float>(countY * kCoverageSamples);
	const float renderW = static_cast<float>(latestRenderW);
	const float renderH = static_cast<float>(latestRenderH);
	std::vector<Projected> corners(latestTiles.size(), Projected{ 0.0f, 0.0f, 0.0f });
	for (uint32_t y = 0; y <= countY; ++y) {
		for (uint32_t x = 0; x <= countX; ++x) {
			const size_t index = static_cast<size_t>(y) * rowLength + x;
			const float depth = latestTiles[index].z;
			if (!(depth > 0.0f)) {
				continue;
			}
			const float u = (static_cast<float>(std::min(x * latestTileSize, latestRenderW - 1)) + 0.5f) / renderW;
			const float v = (static_cast<float>(std::min(y * latestTileSize, latestRenderH - 1)) + 0.5f) / renderH;
			const auto point = Unproject(from, u, v, depth);
			if (ViewDepth(to, point) <= to.nearPlane) {
				continue;
			}
			const auto projected = Project(to, point);
			corners[index] = { projected.u * latticeScaleX, projected.v * latticeScaleY, projected.depth };
		}
	}

	// lattice points inside a tile quad take its far depth, a cell needs all its points
	std::vector<float> lattice(static_cast<size_t>(latticeW) * latticeH, std::numeric_limits<float>::infinity());
	std::vector<float> distantLattice;
	std::vector<uint8_t> actorTiles;
	if (distantCoverageRequested.exchange(false, std::memory_order_relaxed)) {
		distantLattice = lattice;
		actorTiles.assign(static_cast<size_t>(countX) * countY, 0);
		MarkActorTiles(actorTiles);
	}
	for (uint32_t y = 0; y < countY; ++y) {
		for (uint32_t x = 0; x < countX; ++x) {
			const auto& tile = latestTiles[static_cast<size_t>(y) * rowLength + x];
			if (!(tile.y < kTileSky) || !(tile.x > 0.0f)) {
				continue;
			}

			const std::array<size_t, 4> indices{ static_cast<size_t>(y) * rowLength + x, static_cast<size_t>(y) * rowLength + x + 1, static_cast<size_t>(y + 1) * rowLength + x + 1, static_cast<size_t>(y + 1) * rowLength + x };
			std::array<RE::NiPoint2, 4> quad{};
			float projectedFar = 0.0f;
			float cornerFar = 0.0f;
			bool usable = true;
			for (uint32_t corner = 0; corner < 4; ++corner) {
				const auto& projected = corners[indices[corner]];
				if (!(projected.depth > 0.0f)) {
					usable = false;
				}
				quad[corner] = { projected.u, projected.v };
				projectedFar = std::max(projectedFar, projected.depth);
				cornerFar = std::max(cornerFar, latestTiles[indices[corner]].z);
			}
			if (!usable) {
				continue;
			}

			const float area = QuadArea(quad);
			if (std::abs(area) < 1e-6f) {
				continue;
			}
			const float sign = area > 0.0f ? 1.0f : -1.0f;
			// the tile's farthest pixel may lie behind its corners
			const float claim = projectedFar * std::max(1.0f, tile.y / cornerFar);
			bool distant = !distantLattice.empty() && tile.x >= kMinDistantOccluder && !actorTiles[static_cast<size_t>(y) * countX + x];

			float minX = quad[0].x;
			float minY = quad[0].y;
			float maxX = quad[0].x;
			float maxY = quad[0].y;
			for (const auto& point : quad) {
				minX = std::min(minX, point.x);
				minY = std::min(minY, point.y);
				maxX = std::max(maxX, point.x);
				maxY = std::max(maxY, point.y);
			}
			distant = distant && std::max(maxX - minX, maxY - minY) <= kMaxTileStretch * kCoverageSamples;

			const int32_t pointX0 = static_cast<int32_t>(std::ceil(std::clamp(minX, 0.0f, latticeScaleX + 1.0f)));
			const int32_t pointY0 = static_cast<int32_t>(std::ceil(std::clamp(minY, 0.0f, latticeScaleY + 1.0f)));
			const int32_t pointX1 = static_cast<int32_t>(std::floor(std::clamp(maxX, -1.0f, latticeScaleX)));
			const int32_t pointY1 = static_cast<int32_t>(std::floor(std::clamp(maxY, -1.0f, latticeScaleY)));
			for (int32_t pointY = pointY0; pointY <= pointY1; ++pointY) {
				for (int32_t pointX = pointX0; pointX <= pointX1; ++pointX) {
					if (InsideQuad(quad, sign, static_cast<float>(pointX), static_cast<float>(pointY))) {
						const size_t index = static_cast<size_t>(pointY) * latticeW + pointX;
						lattice[index] = std::min(lattice[index], claim);
						if (distant) {
							distantLattice[index] = std::min(distantLattice[index], claim);
						}
					}
				}
			}
		}
	}

	coverageMipSizes.emplace_back(countX, countY);
	while (coverageMipSizes.back().first > 1 || coverageMipSizes.back().second > 1) {
		const auto [sourceW, sourceH] = coverageMipSizes.back();
		coverageMipSizes.emplace_back(std::max(1u, sourceW >> 1), std::max(1u, sourceH >> 1));
	}
	BuildCoverageMips(lattice, coverageMips);
	if (!distantLattice.empty()) {
		BuildCoverageMips(distantLattice, distantCoverageMips);
	}
}

void HiZOcclusion::BuildCoverageMips(const std::vector<float>& lattice, std::vector<std::vector<float>>& mips) const
{
	const auto [countX, countY] = coverageMipSizes.front();
	const uint32_t latticeW = countX * kCoverageSamples + 1;
	std::vector<float> cells(static_cast<size_t>(countX) * countY, 0.0f);
	for (uint32_t cellY = 0; cellY < countY; ++cellY) {
		for (uint32_t cellX = 0; cellX < countX; ++cellX) {
			float value = 0.0f;
			for (uint32_t sampleY = 0; sampleY <= kCoverageSamples; ++sampleY) {
				for (uint32_t sampleX = 0; sampleX <= kCoverageSamples; ++sampleX) {
					value = std::max(value, lattice[static_cast<size_t>(cellY * kCoverageSamples + sampleY) * latticeW + cellX * kCoverageSamples + sampleX]);
				}
			}
			cells[static_cast<size_t>(cellY) * countX + cellX] = value;
		}
	}

	// farthest depth chain
	mips.push_back(std::move(cells));
	for (size_t level = 1; level < coverageMipSizes.size(); ++level) {
		const auto [sourceW, sourceH] = coverageMipSizes[level - 1];
		const auto [targetW, targetH] = coverageMipSizes[level];
		const auto& source = mips.back();
		std::vector<float> target(static_cast<size_t>(targetW) * targetH, 0.0f);
		for (uint32_t ty = 0; ty < targetH; ++ty) {
			for (uint32_t tx = 0; tx < targetW; ++tx) {
				const uint32_t lastX = std::min((tx == targetW - 1 && (sourceW & 1)) ? tx * 2 + 2 : tx * 2 + 1, sourceW - 1);
				const uint32_t lastY = std::min((ty == targetH - 1 && (sourceH & 1)) ? ty * 2 + 2 : ty * 2 + 1, sourceH - 1);
				float value = 0.0f;
				for (uint32_t sy = ty * 2; sy <= lastY; ++sy) {
					for (uint32_t sx = tx * 2; sx <= lastX; ++sx) {
						value = std::max(value, source[static_cast<size_t>(sy) * sourceW + sx]);
					}
				}
				target[static_cast<size_t>(ty) * targetW + tx] = value;
			}
		}
		mips.push_back(std::move(target));
	}
}

float HiZOcclusion::SampleCoverage(const std::vector<std::vector<float>>& mips, float uMin, float vMin, float uMax, float vMax) const
{
	const auto [baseW, baseH] = coverageMipSizes.front();
	const float pxMinX = uMin * baseW;
	const float pxMinY = vMin * baseH;
	const float pxMaxX = uMax * baseW;
	const float pxMaxY = vMax * baseH;

	const float extent = std::max(std::max(pxMaxX - pxMinX, pxMaxY - pxMinY), 1.0f);
	const int32_t lastLevel = static_cast<int32_t>(mips.size()) - 1;
	int32_t level = std::min(static_cast<int32_t>(std::ceil(std::log2(extent))), lastLevel);
	if (level > 0) {
		const float finer = std::exp2(-static_cast<float>(level - 1));
		const bool spanX = std::floor(pxMaxX * finer) - std::floor(pxMinX * finer) <= 1.0f;
		const bool spanY = std::floor(pxMaxY * finer) - std::floor(pxMinY * finer) <= 1.0f;
		if (spanX && spanY) {
			level -= 1;
		}
	}

	const auto [mipW, mipH] = coverageMipSizes[level];
	const auto& mip = mips[level];
	const float scale = std::exp2(-static_cast<float>(level));
	const int32_t lastX = static_cast<int32_t>(mipW) - 1;
	const int32_t lastY = static_cast<int32_t>(mipH) - 1;
	const int32_t x0 = std::clamp(static_cast<int32_t>(std::floor(pxMinX * scale)), 0, lastX);
	const int32_t y0 = std::clamp(static_cast<int32_t>(std::floor(pxMinY * scale)), 0, lastY);
	const int32_t x1 = std::clamp(static_cast<int32_t>(std::floor(pxMaxX * scale)), 0, lastX);
	const int32_t y1 = std::clamp(static_cast<int32_t>(std::floor(pxMaxY * scale)), 0, lastY);

	float depth = mip[static_cast<size_t>(y0) * mipW + x0];
	depth = std::max(depth, mip[static_cast<size_t>(y0) * mipW + x1]);
	depth = std::max(depth, mip[static_cast<size_t>(y1) * mipW + x0]);
	depth = std::max(depth, mip[static_cast<size_t>(y1) * mipW + x1]);
	return depth;
}

uint32_t HiZOcclusion::RecheckSegment(const RE::NiPoint3& a, const RE::NiPoint3& b, float radius, bool swept) const
{
	const auto& basis = coverageBasis;
	const float aDepth = ViewDepth(basis, a);
	const float bDepth = ViewDepth(basis, b);

	const float zMin = std::min(aDepth, bDepth) - radius;
	const float zMax = std::max(aDepth, bDepth) + radius;
	if (zMax <= basis.nearPlane) {
		return kSegmentOutside;
	}
	if (zMin <= basis.nearPlane) {
		return kSegmentUndecided;
	}

	float uMin = std::numeric_limits<float>::max();
	float vMin = std::numeric_limits<float>::max();
	float uMax = std::numeric_limits<float>::lowest();
	float vMax = std::numeric_limits<float>::lowest();
	ExtendRect(basis, a, radius, uMin, vMin, uMax, vMax);
	if (swept) {
		ExtendRect(basis, b, radius, uMin, vMin, uMax, vMax);
	}
	if (!std::isfinite(uMin + vMin + uMax + vMax)) {
		return kSegmentUndecided;
	}

	const float bandU = swept ? GuardBandUV(basis.guardScaleX, kGuardAngle) : 0.0f;
	const float bandV = swept ? GuardBandUV(basis.guardScaleY, kGuardAngle) : 0.0f;
	if (uMax < -bandU || vMax < -bandV || uMin > 1.0f + bandU || vMin > 1.0f + bandV) {
		return kSegmentOutside;
	}
	if (uMin < 0.0f || vMin < 0.0f || uMax > 1.0f || vMax > 1.0f) {
		return kSegmentUndecided;
	}
	if (zMin >= basis.farPlane) {
		return kSegmentUndecided;
	}

	const float occluder = SampleCoverage(coverageMips, uMin, vMin, uMax, vMax);
	return zMin <= occluder * (1.0f + kConservativeBias) ? kSegmentVisible : kSegmentHidden;
}

bool HiZOcclusion::IsStillHidden(RE::BSGeometry* geometry, uint8_t pass)
{
	if (!settings.recheck) {
		return true;
	}
	// same view and bound as the gpu test, its result is exact
	if (HasExactResult(geometry, pass)) {
		return true;
	}
	const bool hidden = RecheckHidden(geometry, pass);
	if (!hidden) {
		stats.recheckRevived.fetch_add(1, std::memory_order_relaxed);
	}
	return hidden;
}

bool HiZOcclusion::IsTestedView()
{
	const uint32_t frame = globals::state->frameCountAtomic.load(std::memory_order_relaxed);
	if (testedViewFrame.load(std::memory_order_acquire) != frame) {
		std::unique_lock lock(coverageLock);
		if (testedViewFrame.load(std::memory_order_relaxed) != frame) {
			auto* camera = RE::Main::WorldRootCamera();
			const bool same = appliedCameraWorldValid && camera && std::memcmp(&camera->world, &appliedCameraWorld, sizeof(appliedCameraWorld)) == 0;
			testedView.store(same, std::memory_order_relaxed);
			testedViewFrame.store(frame, std::memory_order_release);
		}
	}
	return testedView.load(std::memory_order_relaxed);
}

// same view and bound as the gpu test
bool HiZOcclusion::HasExactResult(RE::BSGeometry* geometry, uint8_t pass)
{
	if (!IsTestedView()) {
		stats.recheckViewChanged.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	const auto& tracker = pass == kSunShadowPass ? shadowOcclusion : cameraOcclusion;
	const auto it = tracker.occluded.find(geometry);
	if (it == tracker.occluded.end() || !it->second.fresh) {
		stats.recheckUntested.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	const auto& tested = it->second.bounds;
	const auto& bound = geometry->worldBound;
	if (tested.x != bound.center.x || tested.y != bound.center.y || tested.z != bound.center.z || tested.w != bound.radius) {
		stats.recheckMoved.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	return true;
}

void HiZOcclusion::EnsureCoverage()
{
	const uint32_t frame = globals::state->frameCountAtomic.load(std::memory_order_relaxed);
	if (coverageFrame.load(std::memory_order_acquire) != frame) {
		std::unique_lock lock(coverageLock);
		if (coverageFrame.load(std::memory_order_relaxed) != frame) {
			BuildCoverage();
			coverageFrame.store(frame, std::memory_order_release);
		}
	}
}

bool HiZOcclusion::IsDistantCoverageUsable() const
{
	const uint32_t frame = globals::state->frameCountAtomic.load(std::memory_order_relaxed);
	return coverageBasis.valid && !distantCoverageMips.empty() && frame - coverageTileFrame <= kMaxTileAge;
}

bool HiZOcclusion::GetDistantView(RE::NiPoint3& a_eye, RE::NiPoint3& a_forward)
{
	// registration runs before this frame's prepass
	const uint32_t frame = globals::state->frameCountAtomic.load(std::memory_order_relaxed);
	if (!loaded || !settings.enableHiZCulling || !resourcesSetup || frame - lastBuiltFrame.load(std::memory_order_relaxed) > 1) {
		return false;
	}
	distantCoverageRequested.store(true, std::memory_order_relaxed);
	EnsureCoverage();

	std::shared_lock lock(coverageLock);
	if (!IsDistantCoverageUsable()) {
		return false;
	}
	a_eye = coverageBasis.eye;
	a_forward = coverageBasis.forward;
	return true;
}

// finest level where the rect spans at most kFineCoverageTexels texels per side
float HiZOcclusion::SampleCoverageFine(const std::vector<std::vector<float>>& mips, float uMin, float vMin, float uMax, float vMax) const
{
	const auto [baseW, baseH] = coverageMipSizes.front();
	for (size_t level = 0; level < mips.size(); ++level) {
		const auto [mipW, mipH] = coverageMipSizes[level];
		const float scale = std::exp2(-static_cast<float>(level));
		const auto texel = [scale](float a_value, uint32_t a_base, uint32_t a_size) {
			return std::clamp(static_cast<int32_t>(a_value * a_base * scale), 0, static_cast<int32_t>(a_size) - 1);
		};
		const int32_t x0 = texel(uMin, baseW, mipW);
		const int32_t x1 = texel(uMax, baseW, mipW);
		const int32_t y0 = texel(vMin, baseH, mipH);
		const int32_t y1 = texel(vMax, baseH, mipH);
		if (x1 - x0 >= kFineCoverageTexels || y1 - y0 >= kFineCoverageTexels) {
			continue;
		}
		float depth = 0.0f;
		for (int32_t y = y0; y <= y1; ++y) {
			for (int32_t x = x0; x <= x1; ++x) {
				depth = std::max(depth, mips[level][static_cast<size_t>(y) * mipW + x]);
			}
		}
		return depth;
	}
	return std::numeric_limits<float>::infinity();
}

HiZOcclusion::BoxVisibility HiZOcclusion::TestDistantBox(const RE::NiPoint3& a_center, const std::array<RE::NiPoint3, 3>& a_halfAxes)
{
	std::shared_lock lock(coverageLock);
	if (!IsDistantCoverageUsable()) {
		return BoxVisibility::kVisible;
	}

	const auto& basis = coverageBasis;
	const float center = ViewDepth(basis, a_center);
	const float reach = std::abs(a_halfAxes[0].Dot(basis.forward)) + std::abs(a_halfAxes[1].Dot(basis.forward)) + std::abs(a_halfAxes[2].Dot(basis.forward));
	if (center + reach <= basis.nearPlane) {
		return BoxVisibility::kOutside;
	}
	const float zMin = center - reach;
	if (zMin <= basis.nearPlane || zMin >= basis.farPlane) {
		return BoxVisibility::kVisible;
	}

	float uMin = std::numeric_limits<float>::max();
	float vMin = std::numeric_limits<float>::max();
	float uMax = std::numeric_limits<float>::lowest();
	float vMax = std::numeric_limits<float>::lowest();
	for (uint32_t i = 0; i < 8; ++i) {
		const auto corner = a_center + a_halfAxes[0] * ((i & 1) ? 1.0f : -1.0f) + a_halfAxes[1] * ((i & 2) ? 1.0f : -1.0f) + a_halfAxes[2] * ((i & 4) ? 1.0f : -1.0f);
		const auto projected = Project(basis, corner);
		uMin = std::min(uMin, projected.u);
		vMin = std::min(vMin, projected.v);
		uMax = std::max(uMax, projected.u);
		vMax = std::max(vMax, projected.v);
	}
	if (!std::isfinite(uMin + vMin + uMax + vMax)) {
		return BoxVisibility::kVisible;
	}
	if (uMax < 0.0f || vMax < 0.0f || uMin > 1.0f || vMin > 1.0f) {
		return BoxVisibility::kOutside;
	}
	const float occluder = SampleCoverageFine(distantCoverageMips, std::max(uMin, 0.0f), std::max(vMin, 0.0f), std::min(uMax, 1.0f), std::min(vMax, 1.0f));
	return zMin > occluder * (1.0f + kConservativeBias) ? BoxVisibility::kHidden : BoxVisibility::kVisible;
}

bool HiZOcclusion::BuildTightBox(TightBox& a_box, RE::BSTriShape* a_shape)
{
	const auto& geometryData = a_shape->GetGeometryRuntimeData();
	if (geometryData.skinInstance || !netimmerse_cast<RE::BSLightingShaderProperty*>(geometryData.shaderProperty.get())) {
		return false;
	}
	const Util::VertexPositions positions(*geometryData.rendererData);
	if (!positions || !a_box.vertexCount) {
		return false;
	}

	RE::NiPoint3 lo{ FLT_MAX, FLT_MAX, FLT_MAX };
	RE::NiPoint3 hi{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
	for (uint32_t i = 0; i < a_box.vertexCount; ++i) {
		const auto p = positions[i];
		if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) {
			return false;
		}
		lo = { std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z) };
		hi = { std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z) };
	}

	// a box that disagrees with the mesh's own bound was read wrong
	const float radius = a_box.boundRadius;
	const float limit = radius * 1.01f + 16.0f;
	const auto& bound = a_box.boundCenter;
	if (radius <= 0.0f || lo.x < bound.x - limit || lo.y < bound.y - limit || lo.z < bound.z - limit ||
		hi.x > bound.x + limit || hi.y > bound.y + limit || hi.z > bound.z + limit || 0.5f * (hi - lo).Length() < 0.25f * radius) {
		return false;
	}

	// tree sway moves vertices in the shader
	const bool sways = geometryData.shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTreeAnim);
	const float margin = 8.0f + radius * (sways ? 0.1f : 0.02f);
	a_box.center = (lo + hi) * 0.5f;
	a_box.extent = (hi - lo) * 0.5f + RE::NiPoint3{ margin, margin, margin };
	return true;
}

bool HiZOcclusion::IsTightBoxHidden(RE::BSGeometry* a_geometry)
{
	if (!settings.tightBounds) {
		return false;
	}

	// visible meshes take turns, so most registrations end here
	const uint32_t frame = globals::state->frameCountAtomic.load(std::memory_order_relaxed);
	const auto hash = static_cast<uint32_t>((static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(a_geometry) >> 4) * 0x9E3779B97F4A7C15ull) >> 48);
	auto& stamp = tightBoxStamps[hash];
	const auto age = static_cast<uint8_t>(static_cast<uint8_t>(frame) - stamp.load(std::memory_order_relaxed));
	if (age > 1 && (hash + frame) % kTightBoxTestInterval != 0) {
		return false;
	}

	using Type = RE::BSGeometry::Type;
	const auto type = a_geometry->GetType();
	if (type != Type::kTriShape && type != Type::kMeshLODTriShape && type != Type::kSubIndexTriShape) {
		return false;
	}
	const auto* data = a_geometry->GetGeometryRuntimeData().rendererData;
	if (!data) {
		return false;
	}
	auto* shape = static_cast<RE::BSTriShape*>(a_geometry);
	const uint32_t vertexCount = shape->GetTrishapeRuntimeData().vertexCount;
	const auto& bound = a_geometry->GetModelData().modelBound;

	std::lock_guard lock(tightBoxLock);
	auto& box = tightBoxes[a_geometry];
	box.lastUsedFrame = frame;
	if (box.rendererData != data || box.rawVertexData != data->rawVertexData || box.vertexCount != vertexCount || box.boundCenter != bound.center || box.boundRadius != bound.radius) {
		if (!tightBoxVertexBudget) {
			return false;
		}
		tightBoxVertexBudget -= std::min(tightBoxVertexBudget, vertexCount);
		box = { .rendererData = data, .rawVertexData = data->rawVertexData, .vertexCount = vertexCount, .boundCenter = bound.center, .boundRadius = bound.radius, .lastUsedFrame = frame };
		box.usable = BuildTightBox(box, shape);
	}
	if (!box.usable) {
		return false;
	}
	if (box.testFrame == frame) {
		return box.hidden;
	}

	const bool consecutive = box.testFrame + 1 == frame;
	box.testFrame = frame;
	box.hidden = false;
	if (!consecutive) {
		box.hiddenFrames = 0;
	}

	RE::NiPoint3 eye;
	RE::NiPoint3 forward;
	bool hidden = false;
	if (GetDistantView(eye, forward)) {
		const auto& world = a_geometry->world;
		const auto axis = [&world](const RE::NiPoint3& a_axis) { return world.rotate * (a_axis * world.scale); };
		hidden = TestDistantBox(axis(box.center) + world.translate, { axis({ box.extent.x, 0.0f, 0.0f }), axis({ 0.0f, box.extent.y, 0.0f }), axis({ 0.0f, 0.0f, box.extent.z }) }) != BoxVisibility::kVisible;
	}
	box.hiddenFrames = hidden ? static_cast<uint8_t>(std::min<int>(box.hiddenFrames + 1, kTightBoxHiddenFrames)) : uint8_t(0);
	if (hidden) {
		stamp.store(static_cast<uint8_t>(frame), std::memory_order_relaxed);
	}
	box.hidden = box.hiddenFrames >= kTightBoxHiddenFrames;
	if (box.hidden) {
		stats.tightBoxCulled.fetch_add(1, std::memory_order_relaxed);
	}
	return box.hidden;
}

void HiZOcclusion::ResetTightBoxes()
{
	std::lock_guard lock(tightBoxLock);
	tightBoxVertexBudget = kTightBoxVerticesPerFrame;
	if (!settings.enableHiZCulling || !settings.tightBounds) {
		tightBoxes.clear();
		return;
	}
	const uint32_t frame = globals::state->frameCount;
	if (frame % kTightBoxPruneFrames == 0) {
		std::erase_if(tightBoxes, [frame](const auto& a_entry) { return frame - a_entry.second.lastUsedFrame > kTightBoxPruneFrames; });
	}
}

// actors can move away faster than the readback shows what they uncover
void HiZOcclusion::MarkActorTiles(std::vector<uint8_t>& a_marks) const
{
	const auto& basis = latestBasis;
	const float tilesX = static_cast<float>(latestRenderW) / static_cast<float>(latestTileSize);
	const float tilesY = static_cast<float>(latestRenderH) / static_cast<float>(latestTileSize);
	const auto toTile = [](float a_value, float a_tiles, uint32_t a_count) {
		return static_cast<uint32_t>(std::clamp(a_value * a_tiles, 0.0f, static_cast<float>(a_count - 1)));
	};
	for (const auto& actor : latestActors) {
		const RE::NiPoint3 center{ actor.x, actor.y, actor.z };
		const float depth = ViewDepth(basis, center);
		const float nearDepth = depth - actor.w;
		const float farDepth = depth + actor.w;
		if (farDepth <= basis.nearPlane) {
			continue;
		}
		float uMin = 0.0f;
		float vMin = 0.0f;
		float uMax = 1.0f;
		float vMax = 1.0f;
		if (nearDepth > basis.nearPlane) {
			uMin = vMin = std::numeric_limits<float>::max();
			uMax = vMax = std::numeric_limits<float>::lowest();
			ExtendRect(basis, center, actor.w, uMin, vMin, uMax, vMax);
			if (!std::isfinite(uMin + vMin + uMax + vMax) || uMax < 0.0f || vMax < 0.0f || uMin > 1.0f || vMin > 1.0f) {
				continue;
			}
		}
		const uint32_t lastX = toTile(uMax, tilesX, latestTileCountX);
		const uint32_t lastY = toTile(vMax, tilesY, latestTileCountY);
		for (uint32_t y = toTile(vMin, tilesY, latestTileCountY); y <= lastY; ++y) {
			for (uint32_t x = toTile(uMin, tilesX, latestTileCountX); x <= lastX; ++x) {
				const auto& tile = latestTiles[static_cast<size_t>(y) * (latestTileCountX + 1) + x];
				if (tile.x <= farDepth && tile.y >= nearDepth) {
					a_marks[static_cast<size_t>(y) * latestTileCountX + x] = 1;
				}
			}
		}
	}
}

bool HiZOcclusion::RecheckHidden(RE::BSGeometry* geometry, uint8_t pass)
{
	EnsureCoverage();

	std::shared_lock lock(coverageLock);
	if (!coverageBasis.valid || coverageMips.empty()) {
		stats.recheckNoCoverage.fetch_add(1, std::memory_order_relaxed);
		return false;
	}

	const auto& bound = geometry->worldBound;
	const float radius = bound.radius;
	if ((bound.center - coverageBasis.eye).Length() <= radius) {
		return false;
	}

	if (pass != kSunShadowPass) {
		return RecheckSegment(bound.center, bound.center, radius, false) == kSegmentHidden;
	}

	const RE::NiPoint3 direction{ sunShadowDirection[0].load(std::memory_order_relaxed), sunShadowDirection[1].load(std::memory_order_relaxed), sunShadowDirection[2].load(std::memory_order_relaxed) };
	const float length = direction.Length();
	if (length <= 0.0f) {
		return false;
	}

	const auto sweep = direction * (kShadowSweepDistance / length);
	for (uint32_t i = 0; i + 1 < kSweepFractions.size(); ++i) {
		const uint32_t segment = RecheckSegment(bound.center + sweep * kSweepFractions[i], bound.center + sweep * kSweepFractions[i + 1], radius, true);
		if (segment == kSegmentVisible || segment == kSegmentUndecided) {
			return false;
		}
	}
	return true;
}

void HiZOcclusion::MarkShadowReceiver(const RE::BSGraphics::BSShaderAccumulator* accum, RE::BSGeometry* geometry)
{
	// RegisterObject tail
	const auto* bytes = reinterpret_cast<const uint8_t*>(accum);
	const uint32_t mode = *reinterpret_cast<const uint32_t*>(bytes + kAccumulatorLightMaskMode);
	if (!mode) {
		return;
	}

	auto* property = geometry->GetGeometryRuntimeData().shaderProperty.get();
	auto* lightData = property ? property->lightData : nullptr;
	if (!lightData) {
		return;
	}

	std::atomic_ref activeLightMask(lightData->activeLightMask);
	if (mode == 0xFFFF) {
		activeLightMask.store(0);
	} else {
		activeLightMask.fetch_or(*reinterpret_cast<const uint32_t*>(bytes + kAccumulatorLightMask));
	}
}

#undef I18N_KEY_PREFIX
