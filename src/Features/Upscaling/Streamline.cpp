#include "Streamline.h"

#include <algorithm>
#include <cmath>
#include <dxgi.h>
#include <dxgi1_3.h>

#include "../../Deferred.h"
#include "../../Hooks.h"
#include "../../State.h"
#include "../../Util.h"
#include "../../Utils/WorldCamera.h"
#include "../Upscaling.h"
#include "DX12SwapChain.h"
#include "Utils/Logging.h"

namespace
{
	constexpr UINT NVIDIA_VENDOR_ID = 0x10DE;

	void SetCameraMatrices(sl::Constants& a_constants, const Matrix& a_projection)
	{
		const Matrix clipToView = a_projection.Invert();
		Matrix clipToPrevClip;
		if (globals::game::worldFrameBufferFrame == globals::state->frameCount) {
			const auto& frameBuffer = globals::game::worldFrameBufferCached;
			const auto& eye = frameBuffer.GetCameraPosAdjust();
			const auto& previousEye = frameBuffer.GetCameraPreviousPosAdjust();
			const Matrix eyeMotion = Matrix::CreateTranslation(eye.x - previousEye.x, eye.y - previousEye.y, eye.z - previousEye.z);
			clipToPrevClip = clipToView * frameBuffer.GetCameraViewInverse().Transpose() * eyeMotion * frameBuffer.GetCameraPreviousViewProjUnjittered().Transpose();
		}
		const Matrix prevClipToClip = clipToPrevClip.Invert();

		a_constants.clipToCameraView = *(sl::float4x4*)&clipToView;
		a_constants.clipToPrevClip = *(sl::float4x4*)&clipToPrevClip;
		a_constants.prevClipToClip = *(sl::float4x4*)&prevClipToClip;
	}
}

void LoggingCallback(sl::LogType type, const char* msg)
{
	// Remove trailing newlines from the raw message
	std::string rawMsg(msg);
	while (!rawMsg.empty() && (rawMsg.back() == '\n' || rawMsg.back() == '\r'))
		rawMsg.pop_back();

	// Remove leading bracketed metadata
	const char* p = msg;
	while (*p == '[') {
		const char* close = strchr(p, ']');
		if (!close)
			break;
		p = close + 1;
		// Skip whitespace after each bracketed section
		while (*p == ' ' || *p == '\t') ++p;
	}
	// Now p points to the first non-bracketed section (file/line info or message)
	std::string cleanMsg(p);
	// Trim leading/trailing whitespace and newlines
	size_t start = cleanMsg.find_first_not_of(" \t\r\n");
	size_t end = cleanMsg.find_last_not_of(" \t\r\n");
	if (start != std::string::npos && end != std::string::npos)
		cleanMsg = cleanMsg.substr(start, end - start + 1);
	else
		cleanMsg.clear();

	// If the cleaned message is empty or only bracketed tokens, log the raw message
	bool onlyBrackets = true;
	for (char c : cleanMsg) {
		if (c != '[' && c != ']' && c != ' ' && c != '\t') {
			onlyBrackets = false;
			break;
		}
	}
	if (cleanMsg.empty() || onlyBrackets) {
		logger::info("[StreamlineSDK:RAW] {}", rawMsg);
		return;
	}

	// Use a clear prefix
	const char* prefix = "[StreamlineSDK]";
	switch (type) {
	case sl::LogType::eInfo:
		logger::info("{} {}", prefix, cleanMsg);
		break;
	case sl::LogType::eWarn:
		logger::warn("{} {}", prefix, cleanMsg);
		break;
	case sl::LogType::eError:
		logger::error("{} {}", prefix, cleanMsg);
		break;
	}
}

std::vector<std::pair<std::string, std::string>> Streamline::dllVersions = {};

void Streamline::LoadInterposer(bool a_d3d12Mode)
{
	triedInitialization = true;
	d3d12Mode = a_d3d12Mode;

	const wchar_t* activePluginDir = d3d12Mode ? DLSSGPluginDir : PluginDir;
	std::wstring interposerPath = std::wstring(activePluginDir) + L"\\sl.interposer.dll";
	interposer = LoadLibraryW(interposerPath.c_str());
	if (interposer == nullptr) {
		DWORD errorCode = GetLastError();
		logger::info("[Streamline] Failed to load interposer: Error Code {0:x}", errorCode);
		return;
	} else {
		logger::info("[Streamline] Interposer loaded at address: {0:p}", static_cast<void*>(interposer));
	}

	// Dynamically log all DLL versions in the Streamline plugin directory
	std::filesystem::path pluginDir = std::filesystem::path(activePluginDir);
	Streamline::dllVersions = Util::EnumerateDllVersions(pluginDir);
	for (const auto& [name, versionStr] : Streamline::dllVersions)
		logger::info("[Streamline] {} version: {}", name, versionStr);

	logger::info("[Streamline] Initializing Streamline");

	sl::Preferences pref;

	sl::Feature featuresToLoad[] = { sl::kFeatureDLSS, sl::kFeatureReflex, sl::kFeaturePCL, sl::kFeatureDLSS_G };

	pref.featuresToLoad = featuresToLoad;
	pref.numFeaturesToLoad = d3d12Mode ? _countof(featuresToLoad) : _countof(featuresToLoad) - 1;

	// Set log level from settings
	switch (globals::features::upscaling.settings.streamlineLogLevel) {
	case 2:
		pref.logLevel = sl::LogLevel::eVerbose;
		break;
	case 1:
		pref.logLevel = sl::LogLevel::eDefault;
		break;
	case 0:
	default:
		pref.logLevel = sl::LogLevel::eOff;
		break;
	}
	pref.logMessageCallback = LoggingCallback;
	pref.showConsole = false;
	std::error_code pluginPathError;
	auto pluginDirAbsolute = std::filesystem::absolute(std::filesystem::path(activePluginDir), pluginPathError);
	if (pluginPathError)
		pluginDirAbsolute = std::filesystem::path(activePluginDir);
	static std::wstring pluginDirAbsoluteW;
	pluginDirAbsoluteW = pluginDirAbsolute.wstring();
	static const wchar_t* pluginPaths[1]{};
	pluginPaths[0] = pluginDirAbsoluteW.c_str();
	pref.pathsToPlugins = pluginPaths;
	pref.numPathsToPlugins = 1;
	logger::info("[Streamline] Plugin search path: {}", pluginDirAbsolute.string());

	pref.engine = sl::EngineType::eCustom;
	pref.engineVersion = "1.0.0";
	pref.projectId = "f8776929-c969-43bd-ac2b-294b4de58aac";

	pref.renderAPI = sl::RenderAPI::eD3D11;
	pref.flags = sl::PreferenceFlags::eUseManualHooking;
	if (d3d12Mode) {
		pref.renderAPI = sl::RenderAPI::eD3D12;
		pref.flags |= sl::PreferenceFlags::eUseFrameBasedResourceTagging;
	}

	// Hook up all of the functions exported by the SL Interposer Library
	slInit = (PFun_slInit*)GetProcAddress(interposer, "slInit");
	slShutdown = (PFun_slShutdown*)GetProcAddress(interposer, "slShutdown");
	slIsFeatureSupported = (PFun_slIsFeatureSupported*)GetProcAddress(interposer, "slIsFeatureSupported");
	slIsFeatureLoaded = (PFun_slIsFeatureLoaded*)GetProcAddress(interposer, "slIsFeatureLoaded");
	slSetFeatureLoaded = (PFun_slSetFeatureLoaded*)GetProcAddress(interposer, "slSetFeatureLoaded");
	slEvaluateFeature = (PFun_slEvaluateFeature*)GetProcAddress(interposer, "slEvaluateFeature");
	slAllocateResources = (PFun_slAllocateResources*)GetProcAddress(interposer, "slAllocateResources");
	slFreeResources = (PFun_slFreeResources*)GetProcAddress(interposer, "slFreeResources");
	slSetTag = (PFun_slSetTag*)GetProcAddress(interposer, "slSetTag");
	slSetTagForFrame = (PFun_slSetTagForFrame*)GetProcAddress(interposer, "slSetTagForFrame");
	slGetFeatureRequirements = (PFun_slGetFeatureRequirements*)GetProcAddress(interposer, "slGetFeatureRequirements");
	slGetFeatureVersion = (PFun_slGetFeatureVersion*)GetProcAddress(interposer, "slGetFeatureVersion");
	slUpgradeInterface = (PFun_slUpgradeInterface*)GetProcAddress(interposer, "slUpgradeInterface");
	slSetConstants = (PFun_slSetConstants*)GetProcAddress(interposer, "slSetConstants");
	slGetNativeInterface = (PFun_slGetNativeInterface*)GetProcAddress(interposer, "slGetNativeInterface");
	slGetFeatureFunction = (PFun_slGetFeatureFunction*)GetProcAddress(interposer, "slGetFeatureFunction");
	slGetNewFrameToken = (PFun_slGetNewFrameToken*)GetProcAddress(interposer, "slGetNewFrameToken");
	slSetD3DDevice = (PFun_slSetD3DDevice*)GetProcAddress(interposer, "slSetD3DDevice");

	if (SL_FAILED(res, slInit(pref, sl::kSDKVersion))) {
		logger::critical("[Streamline] Failed to initialize Streamline: slInit returned {} ({})", magic_enum::enum_name(res), std::to_underlying(res));
	} else {
		initialized = true;
		featureDLSS = false;
		featureDLSSG = false;
		dlssgEnabled = false;
		featureReflex = false;
		featurePCL = false;
		reflexSupportedOnCurrentAdapter = false;
		reflexOptionsCache = {};
		lastReflexSleepFrame = UINT32_MAX;
		logger::info("[Streamline] Successfully initialized Streamline");
	}
}

void Streamline::Unload()
{
	if (initialized) {
		if (SL_FAILED(result, slShutdown())) {
			logger::warn("[Streamline] Shutdown failed: {}", magic_enum::enum_name(result));
		}
	}
	if (interposer) {
		FreeLibrary(interposer);
	}
	interposer = nullptr;
	initialized = false;
	d3d12Mode = false;
	featureDLSS = false;
	featureDLSSG = false;
	featureReflex = false;
	featurePCL = false;
	slDLSSGGetState = nullptr;
	slDLSSGSetOptions = nullptr;
	frameToken = nullptr;
}

bool Streamline::SupportsDLSSG(IDXGIAdapter* a_adapter)
{
	if (!initialized) {
		dlssgSupport = sl::Result::eErrorNotInitialized;
		return false;
	}

	DXGI_ADAPTER_DESC adapterDesc;
	a_adapter->GetDesc(&adapterDesc);

	sl::AdapterInfo adapterInfo;
	adapterInfo.deviceLUID = (uint8_t*)&adapterDesc.AdapterLuid;
	adapterInfo.deviceLUIDSizeInBytes = sizeof(LUID);

	dlssgSupport = slIsFeatureSupported(sl::kFeatureDLSS_G, adapterInfo);
	logger::info("[Streamline] DLSS Frame Generation support: {}", magic_enum::enum_name(dlssgSupport));
	return dlssgSupport == sl::Result::eOk;
}

void Streamline::CheckFeatures(IDXGIAdapter* a_adapter)
{
	logger::info("[Streamline] Checking features");
	DXGI_ADAPTER_DESC adapterDesc;
	a_adapter->GetDesc(&adapterDesc);
	reflexSupportedOnCurrentAdapter = adapterDesc.VendorId == NVIDIA_VENDOR_ID;

	sl::AdapterInfo adapterInfo;
	adapterInfo.deviceLUID = (uint8_t*)&adapterDesc.AdapterLuid;
	adapterInfo.deviceLUIDSizeInBytes = sizeof(LUID);

	auto checkFeatureAvailability = [&](sl::Feature feature, const char* featureName, bool& outAvailable) {
		outAvailable = false;
		bool loaded = false;
		if (SL_FAILED(result, slIsFeatureLoaded(feature, loaded))) {
			logger::warn("[Streamline] {} load-state query failed: {}", featureName, magic_enum::enum_name(result));
			return;
		}
		if (!loaded) {
			logger::info("[Streamline] {} feature is not loaded", featureName);
			sl::FeatureRequirements featureRequirements;
			sl::Result requirementsResult = slGetFeatureRequirements(feature, featureRequirements);
			if (requirementsResult != sl::Result::eOk) {
				logger::info("[Streamline] {} feature failed to load due to: {}", featureName, magic_enum::enum_name(requirementsResult));
			}
			return;
		}

		logger::info("[Streamline] {} feature is loaded", featureName);
		outAvailable = slIsFeatureSupported(feature, adapterInfo) == sl::Result::eOk;
	};

	checkFeatureAvailability(sl::kFeatureDLSS, "DLSS", featureDLSS);
	if (d3d12Mode) {
		checkFeatureAvailability(sl::kFeatureDLSS_G, "DLSS Frame Generation", featureDLSSG);
	}
	if (reflexSupportedOnCurrentAdapter) {
		checkFeatureAvailability(sl::kFeatureReflex, "Reflex", featureReflex);
		checkFeatureAvailability(sl::kFeaturePCL, "PCL", featurePCL);
	} else {
		featureReflex = false;
		featurePCL = false;
	}

	if (featureDLSS) {
		isRTXBelow40series = IsRTXAndBelow40Series(a_adapter);

		if (isRTXBelow40series)
			logger::info("[Streamline] Older RTX GPU detected, DLSS 4.0 will be used instead of DLSS 4.5");
		else
			logger::info("[Streamline] Newer RTX GPU detected, DLSS 4.5 will be used instead of DLSS 4.0");
	}

	logger::info("[Streamline] DLSS {} available", featureDLSS ? "is" : "is not");
	if (reflexSupportedOnCurrentAdapter) {
		logger::info("[Streamline] Reflex {} available", featureReflex ? "is" : "is not");
		logger::info("[Streamline] PCL {} available", featurePCL ? "is" : "is not");
	} else {
		logger::info("[Streamline] Reflex/PCL disabled on non-NVIDIA adapter");
	}
	reflexOptionsCache = {};
	lastReflexSleepFrame = UINT32_MAX;
}

void Streamline::PostDevice()
{
	// Hook up all of the feature functions using the sl function slGetFeatureFunction

	if (featureDLSS) {
		slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", (void*&)slDLSSGetOptimalSettings);
		slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSGetState", (void*&)slDLSSGetState);
		slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSSetOptions", (void*&)slDLSSSetOptions);
	}

	if (featureDLSSG) {
		slGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGGetState", (void*&)slDLSSGGetState);
		slGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGSetOptions", (void*&)slDLSSGSetOptions);
		featureDLSSG = slDLSSGGetState && slDLSSGSetOptions;
	}

	slReflexGetState = nullptr;
	slReflexSleep = nullptr;
	slReflexSetOptions = nullptr;
	slPCLSetMarker = nullptr;
	featureReflex = false;
	featurePCL = false;

	if (slGetFeatureFunction && reflexSupportedOnCurrentAdapter) {
		if (slSetFeatureLoaded) {
			// Reflex/PCL availability can change after device bind; request explicit load here.
			const auto requestFeatureLoad = [&](sl::Feature feature, const char* featureName) {
				const sl::Result loadResult = slSetFeatureLoaded(feature, true);
				if (loadResult != sl::Result::eOk)
					logger::warn("[Streamline] Failed to request {} load: {}", featureName, magic_enum::enum_name(loadResult));
			};

			requestFeatureLoad(sl::kFeatureReflex, "Reflex");
			requestFeatureLoad(sl::kFeaturePCL, "PCL");
		}

		const auto bindFeatureFn = [&](sl::Feature feature, const char* functionName, void*& fn) {
			fn = nullptr;
			const sl::Result bindResult = slGetFeatureFunction(feature, functionName, fn);
			if (bindResult != sl::Result::eOk)
				logger::warn("[Streamline] {} bind failed with {}", functionName, magic_enum::enum_name(bindResult));
			return bindResult == sl::Result::eOk && fn != nullptr;
		};

		// Keep runtime controls strict: only advertise Reflex/PCL as available when required entry points bind.
		bool reflexFnsBound = true;
		reflexFnsBound &= bindFeatureFn(sl::kFeatureReflex, "slReflexGetState", (void*&)slReflexGetState);
		reflexFnsBound &= bindFeatureFn(sl::kFeatureReflex, "slReflexSleep", (void*&)slReflexSleep);
		reflexFnsBound &= bindFeatureFn(sl::kFeatureReflex, "slReflexSetOptions", (void*&)slReflexSetOptions);
		featureReflex = reflexFnsBound && slReflexSetOptions && slReflexSleep;

		if (!featureReflex) {
			logger::warn("[Streamline] Reflex functions are missing; Reflex runtime controls will be disabled");
		} else {
			logger::info("[Streamline] Reflex runtime controls are available");
		}

		bool pclFnBound = bindFeatureFn(sl::kFeaturePCL, "slPCLSetMarker", (void*&)slPCLSetMarker);
		featurePCL = pclFnBound && slPCLSetMarker;
		if (!featurePCL) {
			logger::warn("[Streamline] PCL marker function is unavailable; marker optimization requests will be ignored");
		} else {
			logger::info("[Streamline] PCL marker interface is available");
		}
	} else if (!reflexSupportedOnCurrentAdapter) {
		logger::info("[Streamline] Skipping Reflex/PCL binding on non-NVIDIA adapter");
	}

	reflexOptionsCache = {};
	lastReflexSleepFrame = UINT32_MAX;
}

/**
 * @brief Updates and sets camera and frame constants for the current Streamline frame.
 *
 * Populates and submits camera parameters, projection matrices, motion vector settings, and other per-frame constants to the Streamline SDK for the current frame. Uses cached framebuffer data and global state to ensure correct configuration for upscaling and frame generation features.
 */
bool Streamline::EnsureFrameToken()
{
	if (!initialized || !slGetNewFrameToken || !globals::state)
		return false;

	if (!frameChecker.IsNewFrame())
		return frameToken != nullptr;

	static Util::OnceFlag tokenErrorLogged;
	if (SL_FAILED(result, slGetNewFrameToken(frameToken, &globals::state->frameCount))) {
		if (tokenErrorLogged.First())
			logger::error("[Streamline] Could not get frame token: {}", magic_enum::enum_name(result));
		frameToken = nullptr;
		return false;
	}
	tokenErrorLogged.Reset();

	return frameToken != nullptr;
}

bool Streamline::CheckFrameConstants(sl::ViewportHandle p_viewport)
{
	if (!globals::features::upscaling.streamline.initialized)
		return false;

	if (!EnsureFrameToken())
		return false;

	if (d3d12Mode && constantsFrame == globals::state->frameCount)
		return true;

	sl::Constants slConstants = {};

	slConstants.cameraAspectRatio = (float)globals::game::graphicsState->screenWidth / (float)globals::game::graphicsState->screenHeight;

	slConstants.cameraFOV = Util::GetVerticalFOVRad();
	slConstants.cameraNear = *globals::game::cameraNear;
	slConstants.cameraFar = *globals::game::cameraFar;

	const auto worldCamera = Util::GetWorldCameraTransforms();
	const auto& viewMatrix = worldCamera.viewInverse;
	auto cameraViewToClip = worldCamera.projectionUnjittered;

	slConstants.cameraMotionIncluded = sl::Boolean::eTrue;
	slConstants.cameraPinholeOffset = { 0.f, 0.f };
	slConstants.cameraRight = { viewMatrix._11, viewMatrix._12, viewMatrix._13 };
	slConstants.cameraUp = { viewMatrix._21, viewMatrix._22, viewMatrix._23 };
	slConstants.cameraFwd = { viewMatrix._31, viewMatrix._32, viewMatrix._33 };
	slConstants.cameraPos = { worldCamera.posAdjust.x, worldCamera.posAdjust.y, worldCamera.posAdjust.z };
	slConstants.cameraViewToClip = *(sl::float4x4*)&cameraViewToClip;
	slConstants.depthInverted = sl::Boolean::eFalse;

	if (d3d12Mode) {
		SetCameraMatrices(slConstants, cameraViewToClip);
	} else {
		recalculateCameraMatrices(slConstants);
	}

	auto& upscaling = globals::features::upscaling;
	const bool resetHistory = upscaling.lastUpscaleFrame == globals::state->frameCount ? upscaling.resetHistory : globals::state->ShouldResetHistory();
	auto jitter = upscaling.jitter;
	slConstants.jitterOffset = { -jitter.x, -jitter.y };
	slConstants.reset = resetHistory ? sl::Boolean::eTrue : sl::Boolean::eFalse;

	slConstants.mvecScale = { 1.0f, 1.0f };
	slConstants.motionVectors3D = sl::Boolean::eFalse;
	slConstants.motionVectorsInvalidValue = FLT_MIN;
	slConstants.orthographicProjection = sl::Boolean::eFalse;
	// The motion vectors are the game's own at render resolution, and DLSS dilates those itself.
	slConstants.motionVectorsDilated = sl::Boolean::eFalse;
	slConstants.motionVectorsJittered = sl::Boolean::eFalse;

	if (SL_FAILED(res, slSetConstants(slConstants, *frameToken, p_viewport))) {
		logger::error("[Streamline] Could not set constants");
		return false;
	}

	constantsFrame = globals::state->frameCount;
	return true;
}

bool Streamline::IsRTXAndBelow40Series(IDXGIAdapter* a_adapter)
{
	DXGI_ADAPTER_DESC adapterDesc = {};

	a_adapter->GetDesc(&adapterDesc);

	UINT vendorId = adapterDesc.VendorId;
	UINT deviceId = adapterDesc.DeviceId;

	// Check if NVIDIA
	if (vendorId != 0x10DE)
		return false;

	// RTX 30 series (Ampere) - 0x2200-0x25FF
	if (deviceId >= 0x2200 && deviceId <= 0x2600)
		return true;

	// RTX 20 series (Turing with RT cores) - 0x1E00-0x1FFF
	if (deviceId >= 0x1E00 && deviceId <= 0x1FFF)
		return true;

	return false;
}

void Streamline::SetDLSSOptions(sl::ViewportHandle p_viewport, uint32_t width)
{
	sl::DLSSOptions dlssOptions{};

	// Map quality mode to DLSS mode
	uint32_t qualityMode = globals::features::upscaling.settings.qualityMode;
	switch (qualityMode) {
	case 1:
		dlssOptions.mode = sl::DLSSMode::eMaxQuality;
		break;
	case 2:
		dlssOptions.mode = sl::DLSSMode::eBalanced;
		break;
	case 3:
		dlssOptions.mode = sl::DLSSMode::eMaxPerformance;
		break;
	case 4:
		dlssOptions.mode = sl::DLSSMode::eUltraPerformance;
		break;
	default:
		dlssOptions.mode = sl::DLSSMode::eDLAA;
		break;
	}

	dlssOptions.outputWidth = width;
	dlssOptions.outputHeight = (uint)globals::game::graphicsState->screenHeight;

	// Detect HDR from kMAIN format at runtime
	{
		auto renderer = globals::game::renderer;
		auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
		D3D11_TEXTURE2D_DESC mainDesc;
		static_cast<ID3D11Texture2D*>(REX::W32::AsReal(main.texture))->GetDesc(&mainDesc);
		bool isHDR = mainDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM;
		dlssOptions.colorBuffersHDR = isHDR ? sl::Boolean::eTrue : sl::Boolean::eFalse;
	}
	dlssOptions.useAutoExposure = sl::Boolean::eTrue;

	std::optional<sl::DLSSPreset> customPreset;
	switch (globals::features::upscaling.settings.presetDLSS) {
	case 1:
		customPreset = sl::DLSSPreset::ePresetJ;
		break;
	case 2:
		customPreset = sl::DLSSPreset::ePresetK;
		break;
	case 3:
		customPreset = sl::DLSSPreset::ePresetL;
		break;
	case 4:
		customPreset = sl::DLSSPreset::ePresetM;
		break;
	}

	if (customPreset.has_value()) {
		dlssOptions.dlaaPreset = customPreset.value();
		dlssOptions.ultraQualityPreset = customPreset.value();
		dlssOptions.qualityPreset = customPreset.value();
		dlssOptions.balancedPreset = customPreset.value();
		dlssOptions.performancePreset = customPreset.value();
		dlssOptions.ultraPerformancePreset = customPreset.value();
	} else if (isRTXBelow40series) {
		dlssOptions.dlaaPreset = sl::DLSSPreset::ePresetJ;
		dlssOptions.ultraQualityPreset = sl::DLSSPreset::ePresetJ;
		dlssOptions.qualityPreset = sl::DLSSPreset::ePresetJ;
		dlssOptions.balancedPreset = sl::DLSSPreset::ePresetJ;
		dlssOptions.performancePreset = sl::DLSSPreset::ePresetJ;
		dlssOptions.ultraPerformancePreset = sl::DLSSPreset::ePresetM;
	} else {
		dlssOptions.dlaaPreset = sl::DLSSPreset::ePresetJ;
		dlssOptions.ultraQualityPreset = sl::DLSSPreset::ePresetJ;
		dlssOptions.qualityPreset = sl::DLSSPreset::ePresetK;
		dlssOptions.balancedPreset = sl::DLSSPreset::ePresetK;
		dlssOptions.performancePreset = sl::DLSSPreset::ePresetM;
		dlssOptions.ultraPerformancePreset = sl::DLSSPreset::ePresetL;
	}

	dlssOptions.preExposure = globals::state->preExposure;
	dlssOptions.sharpness = 0.0f;

	if (SL_FAILED(result, slDLSSSetOptions(p_viewport, dlssOptions))) {
		logger::critical("[Streamline] Could not enable DLSS");
	}
}

bool Streamline::EvaluateDLSS(sl::ViewportHandle vp, sl::Resource& colorIn, sl::Resource& colorOut, sl::Resource& depth, sl::Resource& mvec, const sl::Extent& extentIn, const sl::Extent& extentOut, uint32_t outputWidth, sl::CommandBuffer* commandBuffer)
{
	// a minimized window shrinks the targets to 8x8, too small for dlss
	if (extentIn.width < 16 || extentIn.height < 16 || extentOut.width < 16 || extentOut.height < 16)
		return false;

	if (!CheckFrameConstants(vp))
		return false;

	const bool emitPCLMarkers =
		!d3d12Mode &&
		globals::features::upscaling.settings.reflexUseMarkersToOptimize &&
		reflexOptionsCache.useMarkersToOptimize &&
		featurePCL;
	const auto emitPCLMarker = [&](sl::PCLMarker marker, const char* stageName, uint32_t stageIndex) {
		if (!emitPCLMarkers || !slPCLSetMarker || !frameToken)
			return;
		const sl::Result markerResult = slPCLSetMarker(marker, *frameToken);
		if (markerResult != sl::Result::eOk) {
			static Util::OnceFlag markerErrorLogged[2];
			const uint32_t boundedStageIndex = std::min(stageIndex, 1u);
			if (!markerErrorLogged[boundedStageIndex].First())
				return;
			logger::warn(
				"[Streamline] slPCLSetMarker({}) failed: {}",
				stageName,
				magic_enum::enum_name(markerResult));
		}
	};

	SetDLSSOptions(vp, outputWidth);

	sl::ResourceTag tags[] = {
		{ &colorIn, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eOnlyValidNow, &extentIn },
		{ &colorOut, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eOnlyValidNow, &extentOut },
		{ &depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &extentIn },
		{ &mvec, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &extentIn }
	};

	if (d3d12Mode) {
		slSetTagForFrame(*frameToken, vp, tags, _countof(tags), commandBuffer);
	} else {
		slSetTag(vp, tags, _countof(tags), commandBuffer);
	}

	sl::ViewportHandle view(vp);
	const sl::BaseStructure* inputs[] = { &view };

	auto state = globals::state;
	if (state->frameAnnotations)
		state->BeginPerfEvent("DLSS Evaluate");

	emitPCLMarker(sl::PCLMarker::eRenderSubmitStart, "DLSS-EvaluateStart", 0);
	sl::Result evalResult = slEvaluateFeature(sl::kFeatureDLSS, *frameToken, inputs, _countof(inputs), commandBuffer);
	emitPCLMarker(sl::PCLMarker::eRenderSubmitEnd, "DLSS-EvaluateEnd", 1);

	if (state->frameAnnotations)
		state->EndPerfEvent();

	if (evalResult != sl::Result::eOk && evalResult != sl::Result::eWarnOutOfVRAM) {
		static Util::OnceFlag evalErrorLogged;
		if (evalErrorLogged.First())
			logger::error("[Streamline] slEvaluateFeature failed result={}", (int)evalResult);
		return false;
	}
	return true;
}

void Streamline::Upscale(ID3D11Resource* a_upscalingTexture, ID3D11Resource* a_motionVectors)
{
	auto renderer = globals::game::renderer;
	auto& depthTexture = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];

	float2 screenSize{ (float)globals::game::graphicsState->screenWidth, (float)globals::game::graphicsState->screenHeight };
	auto renderSize = Util::ConvertToDynamic(screenSize);

	// DLSS input and output must not alias. Always write to the intermediate texture,
	// then either sharpen or copy the result back to kMAIN.
	auto& upscaling = globals::features::upscaling;
	ID3D11Resource* colorOut =
		upscaling.sharpenerTexture ? upscaling.sharpenerTexture->resource.get() : a_upscalingTexture;

	sl::Extent extentIn{ 0, 0, (uint)renderSize.x, (uint)renderSize.y };
	sl::Extent extentOut{ 0, 0, (uint)screenSize.x, (uint)screenSize.y };

	if (d3d12Mode) {
		UpscaleD3D12(a_upscalingTexture, extentIn, extentOut);
		return;
	}

	sl::Resource colorInRes = { sl::ResourceType::eTex2d, a_upscalingTexture, 0 };
	sl::Resource colorOutRes = { sl::ResourceType::eTex2d, colorOut, 0 };
	sl::Resource depthRes = { sl::ResourceType::eTex2d, REX::W32::AsReal(depthTexture.texture), 0 };
	sl::Resource mvecRes = { sl::ResourceType::eTex2d, a_motionVectors, 0 };

	EvaluateDLSS(viewport, colorInRes, colorOutRes, depthRes, mvecRes, extentIn, extentOut, (uint)screenSize.x, globals::d3d::context);
}

void Streamline::UpscaleD3D12(ID3D11Resource* a_upscalingTexture, const sl::Extent& a_extentIn, const sl::Extent& a_extentOut)
{
	auto& upscaling = globals::features::upscaling;
	auto& swapChain = upscaling.dx12SwapChain;
	auto context = globals::d3d::context;

	bool upscaled = false;
	if (upscaling.sharedInputsCopied) {
		const D3D11_BOX renderBox{ 0, 0, 0, a_extentIn.width, a_extentIn.height, 1 };
		context->CopySubresourceRegion(swapChain.dlssInputShared12->resource11, 0, 0, 0, 0, a_upscalingTexture, 0, &renderBox);

		sl::Resource colorInRes = { sl::ResourceType::eTex2d, swapChain.dlssInputShared12->resource.get(), D3D12_RESOURCE_STATE_COMMON };
		sl::Resource colorOutRes = { sl::ResourceType::eTex2d, swapChain.dlssOutputShared12->resource.get(), D3D12_RESOURCE_STATE_COMMON };
		sl::Resource depthRes = { sl::ResourceType::eTex2d, swapChain.depthBufferShared12->resource.get(), D3D12_RESOURCE_STATE_COMMON };
		sl::Resource mvecRes = { sl::ResourceType::eTex2d, swapChain.motionVectorBufferShared12->resource.get(), D3D12_RESOURCE_STATE_COMMON };

		auto* commandList = swapChain.BeginUpscale();
		upscaled = EvaluateDLSS(viewport, colorInRes, colorOutRes, depthRes, mvecRes, a_extentIn, a_extentOut, a_extentOut.width, commandList);
		swapChain.EndUpscale();
	}

	if (!upscaled) {
		context->CopyResource(swapChain.dlssOutputShared12->resource11, a_upscalingTexture);
	}
}

void Streamline::SetDLSSGEnabled(bool a_enabled)
{
	if (dlssgEnabled == a_enabled) {
		return;
	}

	sl::DLSSGOptions options{};
	options.mode = a_enabled ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
	options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
	auto& enableUserInterfaceRecomposition = options.bReserved16;
	enableUserInterfaceRecomposition = sl::Boolean::eTrue;
	if (SL_FAILED(result, slDLSSGSetOptions(viewport, options))) {
		static Util::OnceFlag optionsErrorLogged;
		if (optionsErrorLogged.First()) {
			logger::error("[Streamline] Could not switch DLSS Frame Generation: {}", magic_enum::enum_name(result));
		}
		return;
	}
	dlssgEnabled = a_enabled;
	dlssgResourcesHeld = dlssgResourcesHeld || a_enabled;
}

void Streamline::PrepareDLSSGPresent(ID3D12GraphicsCommandList* a_commandList, bool a_useFrameGeneration)
{
	auto& upscaling = globals::features::upscaling;
	auto& swapChain = upscaling.dx12SwapChain;

	if (!a_useFrameGeneration) {
		dlssgStatus = sl::DLSSGStatus::eOk;
	}

	if (dlssgEnabled) {
		sl::DLSSGState state{};
		if (slDLSSGGetState(viewport, state, nullptr) == sl::Result::eOk) {
			dlssgMinimumSize = state.minWidthOrHeight;
			if (state.status != sl::DLSSGStatus::eOk && a_useFrameGeneration) {
				dlssgStatus = state.status;
				logger::error("[Streamline] DLSS Frame Generation paused, status: 0x{:x}", std::to_underlying(dlssgStatus));
			}
		}
	}

	if (dlssgResourcesHeld && !dlssgEnabled && !upscaling.settings.frameGenerationMode) {
		swapChain.WaitForIdle();
		if (SL_FAILED(result, slFreeResources(sl::kFeatureDLSS_G, viewport))) {
			logger::warn("[Streamline] Could not free DLSS Frame Generation memory: {}", magic_enum::enum_name(result));
		}
		dlssgResourcesHeld = false;
	}

	const float2 screenSize{ (float)globals::game::graphicsState->screenWidth, (float)globals::game::graphicsState->screenHeight };
	const float2 renderSize = screenSize * upscaling.resolutionScale;
	const sl::Extent renderExtent{ 0, 0, (uint)renderSize.x, (uint)renderSize.y };
	const sl::Extent displayExtent{ 0, 0, swapChain.swapChainDesc.Width, swapChain.swapChainDesc.Height };

	const bool largeEnough = std::min(displayExtent.width, displayExtent.height) >= dlssgMinimumSize;

	if (!CheckFrameConstants(viewport) || !a_useFrameGeneration || !largeEnough || dlssgStatus != sl::DLSSGStatus::eOk) {
		SetDLSSGEnabled(false);
		return;
	}

	sl::Resource depthRes = { sl::ResourceType::eTex2d, swapChain.depthBufferShared12->resource.get(), D3D12_RESOURCE_STATE_COMMON };
	sl::Resource mvecRes = { sl::ResourceType::eTex2d, swapChain.motionVectorBufferShared12->resource.get(), D3D12_RESOURCE_STATE_COMMON };
	sl::Resource hudlessRes = { sl::ResourceType::eTex2d, swapChain.swapChainBufferWrapped->resource.get(), D3D12_RESOURCE_STATE_COMMON };
	sl::Resource uiRes = { sl::ResourceType::eTex2d, swapChain.uiBufferWrapped->resource.get(), D3D12_RESOURCE_STATE_COMMON };

	sl::ResourceTag tags[] = {
		{ &depthRes, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &renderExtent },
		{ &mvecRes, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &renderExtent },
		{ &hudlessRes, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &displayExtent },
		{ &uiRes, sl::kBufferTypeUIColorAndAlpha, sl::ResourceLifecycle::eValidUntilPresent, &displayExtent }
	};

	const sl::Result tagResult = slSetTagForFrame(*frameToken, viewport, tags, _countof(tags), a_commandList);
	if (tagResult != sl::Result::eOk) {
		static Util::OnceFlag tagErrorLogged;
		if (tagErrorLogged.First()) {
			logger::error("[Streamline] Could not tag the DLSS Frame Generation inputs: {}", magic_enum::enum_name(tagResult));
		}
	}
	SetDLSSGEnabled(tagResult == sl::Result::eOk);
}

void Streamline::SetPCLMarker(sl::PCLMarker a_marker)
{
	if (!featurePCL || !EnsureFrameToken()) {
		return;
	}

	if (SL_FAILED(result, slPCLSetMarker(a_marker, *frameToken))) {
		static Util::OnceFlag markerErrorLogged;
		if (markerErrorLogged.First()) {
			logger::warn("[Streamline] Latency marker {} failed: {}", magic_enum::enum_name(a_marker), magic_enum::enum_name(result));
		}
	}
}

void Streamline::UpdateReflex()
{
	if (!initialized || !reflexSupportedOnCurrentAdapter || !featureReflex || !slReflexSetOptions)
		return;

	const auto applyReflexOptionsIfChanged = [&](const sl::ReflexOptions& options, const char* onFailMessage) {
		if (reflexOptionsCache.valid &&
			reflexOptionsCache.mode == options.mode &&
			reflexOptionsCache.frameLimitUs == options.frameLimitUs &&
			reflexOptionsCache.useMarkersToOptimize == options.useMarkersToOptimize) {
			return;
		}

		if (SL_FAILED(result, slReflexSetOptions(options))) {
			logger::error("[Streamline] {}: {}", onFailMessage, magic_enum::enum_name(result));
			return;
		}

		reflexOptionsCache.valid = true;
		reflexOptionsCache.mode = options.mode;
		reflexOptionsCache.frameLimitUs = options.frameLimitUs;
		reflexOptionsCache.useMarkersToOptimize = options.useMarkersToOptimize;
	};

	const auto& upscaling = globals::features::upscaling;
	const bool reflexBlockedByFrameGeneration = upscaling.IsFrameGenerationDx12PathActive() && !upscaling.dlssgSwapChainActive;
	if (reflexBlockedByFrameGeneration) {
		sl::ReflexOptions disabledOptions{};
		disabledOptions.mode = sl::ReflexMode::eOff;
		disabledOptions.frameLimitUs = 0u;
		disabledOptions.useMarkersToOptimize = false;
		applyReflexOptionsIfChanged(disabledOptions, "Failed to disable Reflex while frame-generation DX12 path is active");
		return;
	}

	auto& settings = globals::features::upscaling.settings;

	sl::ReflexOptions options{};
	if (!settings.reflexLowLatencyMode && !upscaling.dlssgSwapChainActive) {
		options.mode = sl::ReflexMode::eOff;
	} else {
		options.mode = settings.reflexLowLatencyBoost ? sl::ReflexMode::eLowLatencyWithBoost : sl::ReflexMode::eLowLatency;
	}

	const float originalReflexFPSLimit = settings.reflexFPSLimit;
	float reflexFPSLimit = originalReflexFPSLimit;
	if (!std::isfinite(reflexFPSLimit)) {
		reflexFPSLimit = 60.0f;
		settings.reflexFPSLimit = reflexFPSLimit;
		logger::warn("[Streamline] reflexFPSLimit is not finite ({}), using {}", originalReflexFPSLimit, reflexFPSLimit);
	}
	const float fpsLimit = std::clamp(reflexFPSLimit, 20.0f, 240.0f);
	options.frameLimitUs = settings.reflexUseFPSLimit ? static_cast<uint32_t>(std::lround(1000000.0 / static_cast<double>(fpsLimit))) : 0u;
	options.useMarkersToOptimize = settings.reflexUseMarkersToOptimize && featurePCL;

	applyReflexOptionsIfChanged(options, "Failed to apply Reflex options");

	if (!slReflexSleep)
		return;

	if (options.mode == sl::ReflexMode::eOff && options.frameLimitUs == 0)
		return;

	const uint32_t currentFrame = globals::state ? globals::state->frameCount : 0;
	// PollInputDevices can run more than once; sleep must happen once per frame token.
	if (lastReflexSleepFrame == currentFrame)
		return;

	if (!EnsureFrameToken())
		return;

	lastReflexSleepFrame = currentFrame;
	if (SL_FAILED(result, slReflexSleep(*frameToken))) {
		logger::warn("[Streamline] Reflex sleep call failed: {}", magic_enum::enum_name(result));
	}

	if (upscaling.dlssgSwapChainActive) {
		SetPCLMarker(sl::PCLMarker::eSimulationStart);
	}
}

/**
 * @brief Releases DLSS resources and disables DLSS for the current viewport.
 *
 * Sets the DLSS mode to off and frees all DLSS-related resources associated with the viewport.
 */
void Streamline::DestroyDLSSResources()
{
	if (d3d12Mode) {
		globals::features::upscaling.dx12SwapChain.WaitForIdle();
	}

	sl::DLSSOptions dlssOptions{};
	dlssOptions.mode = sl::DLSSMode::eOff;

	slDLSSSetOptions(viewport, dlssOptions);
	slFreeResources(sl::kFeatureDLSS, viewport);
}
