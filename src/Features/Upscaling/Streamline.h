#pragma once

#include "../../Buffer.h"
#include "../../State.h"

#include <cstdint>
#include <d3d11_4.h>
#include <d3d12.h>

#define NV_WINDOWS

#pragma warning(push)
#pragma warning(disable: 4471)
#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#include <sl_matrix_helpers.h>
#include <sl_reflex.h>
#include <sl_version.h>
#pragma warning(pop)

/** @brief Manages NVIDIA Streamline integration for DLSS upscaling and Reflex latency reduction. */
class Streamline
{
public:
	static constexpr const wchar_t* PluginDir = L"Data\\Shaders\\Upscaling\\Streamline";
	static constexpr const wchar_t* DLSSGPluginDir = L"Data\\Shaders\\Upscaling\\Streamline-DLSSG";

	Streamline() = default;

	/** @brief Returns the short identifier used for logging. */
	inline std::string GetShortName() { return "Streamline"; }

	bool enabledAtBoot = false;
	bool initialized = false;
	bool triedInitialization = false;
	bool d3d12Mode = false;

	bool featureDLSS = false;
	bool featureDLSSG = false;
	bool featureReflex = false;
	bool featurePCL = false;
	bool reflexSupportedOnCurrentAdapter = false;

	sl::ViewportHandle viewport{ 0 };
	static constexpr uint32_t MAX_RESOLUTION = 8192;
	HMODULE interposer = NULL;

	// SL Interposer Functions
	PFun_slInit* slInit{};
	PFun_slShutdown* slShutdown{};
	PFun_slIsFeatureSupported* slIsFeatureSupported{};
	PFun_slIsFeatureLoaded* slIsFeatureLoaded{};
	PFun_slSetFeatureLoaded* slSetFeatureLoaded{};
	PFun_slEvaluateFeature* slEvaluateFeature{};
	PFun_slAllocateResources* slAllocateResources{};
	PFun_slFreeResources* slFreeResources{};
	PFun_slSetTag* slSetTag{};
	PFun_slSetTagForFrame* slSetTagForFrame{};
	PFun_slGetFeatureRequirements* slGetFeatureRequirements{};
	PFun_slGetFeatureVersion* slGetFeatureVersion{};
	PFun_slUpgradeInterface* slUpgradeInterface{};
	PFun_slSetConstants* slSetConstants{};
	PFun_slGetNativeInterface* slGetNativeInterface{};
	PFun_slGetFeatureFunction* slGetFeatureFunction{};
	PFun_slGetNewFrameToken* slGetNewFrameToken{};
	PFun_slSetD3DDevice* slSetD3DDevice{};

	// DLSS specific functions
	PFun_slDLSSGetOptimalSettings* slDLSSGetOptimalSettings{};
	PFun_slDLSSGetState* slDLSSGetState{};
	PFun_slDLSSSetOptions* slDLSSSetOptions{};

	PFun_slDLSSGGetState* slDLSSGGetState{};
	PFun_slDLSSGSetOptions* slDLSSGSetOptions{};

	bool dlssgEnabled = false;
	bool dlssgResourcesHeld = false;
	sl::Result dlssgSupport = sl::Result::eOk;
	sl::DLSSGStatus dlssgStatus = sl::DLSSGStatus::eOk;
	uint32_t dlssgMinimumSize = 0;

	// Reflex specific functions
	PFun_slReflexGetState* slReflexGetState{};
	PFun_slReflexSleep* slReflexSleep{};
	PFun_slReflexSetOptions* slReflexSetOptions{};
	PFun_slPCLSetMarker* slPCLSetMarker{};

	Util::FrameChecker frameChecker;
	sl::FrameToken* frameToken = nullptr;

	bool isRTXBelow40series = false;

	struct ReflexOptionsCache
	{
		bool valid = false;
		sl::ReflexMode mode = sl::ReflexMode::eOff;
		uint32_t frameLimitUs = 0;
		bool useMarkersToOptimize = false;
	};
	ReflexOptionsCache reflexOptionsCache{};
	uint32_t lastReflexSleepFrame = UINT32_MAX;
	uint32_t constantsFrame = UINT32_MAX;

	/**
	 * @brief Executes DLSS evaluation for a single viewport with the given resources.
	 * @param vp The viewport handle identifying the DLSS instance.
	 * @param colorIn Input color texture to upscale.
	 * @param colorOut Output texture receiving the upscaled result.
	 * @param depth Depth buffer for temporal reprojection.
	 * @param mvec Per-pixel motion vectors.
	 * @param extentIn Input resolution extent.
	 * @param extentOut Output resolution extent.
	 * @param outputWidth Target output width for DLSS options.
	 * @param commandBuffer D3D11 context, or the open D3D12 command list in D3D12 mode.
	 * @return True if DLSS wrote colorOut.
	 */
	bool EvaluateDLSS(sl::ViewportHandle vp, sl::Resource& colorIn, sl::Resource& colorOut, sl::Resource& depth, sl::Resource& mvec, const sl::Extent& extentIn, const sl::Extent& extentOut, uint32_t outputWidth, sl::CommandBuffer* commandBuffer);

	// Cached DLL version info for Streamline plugin directory
	static std::vector<std::pair<std::string, std::string>> dllVersions;

	/**
	 * @brief Loads the Streamline interposer DLL and initializes the SDK with feature preferences.
	 * @param a_d3d12Mode Load the DLSS Frame Generation set for D3D12 instead of the D3D11 set.
	 */
	void LoadInterposer(bool a_d3d12Mode);

	/** @brief Shuts Streamline down and unloads its interposer, so the other set can be loaded. */
	void Unload();

	/** @brief Returns whether the adapter, driver and Windows settings allow DLSS Frame Generation. */
	bool SupportsDLSSG(IDXGIAdapter* a_adapter);

	/** @brief Switches DLSS Frame Generation on or off. */
	void SetDLSSGEnabled(bool a_enabled);

	/**
	 * @brief Sets the constants and tags the inputs of DLSS Frame Generation for the frame about to be presented.
	 * @param a_commandList Open command list that executes before Present.
	 * @param a_useFrameGeneration Whether this frame gets a generated frame.
	 */
	void PrepareDLSSGPresent(ID3D12GraphicsCommandList* a_commandList, bool a_useFrameGeneration);

	/** @brief Sends a latency marker for the current frame. */
	void SetPCLMarker(sl::PCLMarker a_marker);

	/**
	 * @brief Queries available Streamline features (DLSS, Reflex, PCL) on the given adapter.
	 * @param a_adapter The DXGI adapter to check feature support against.
	 */
	void CheckFeatures(IDXGIAdapter* a_adapter);

	/** @brief Binds DLSS and Reflex feature functions after the D3D device is created. */
	void PostDevice();

	/** @brief Acquires a new frame token from Streamline for the current frame. */
	bool EnsureFrameToken();
	/**
	 * @brief Sets camera and jitter constants on the Streamline viewport for the current frame.
	 * @param p_viewport The viewport handle to configure.
	 * @return True if constants were set successfully.
	 */
	bool CheckFrameConstants(sl::ViewportHandle p_viewport);

	/**
	 * @brief Detects whether the GPU is an NVIDIA RTX card below the 40-series generation.
	 * @param a_adapter The DXGI adapter to inspect.
	 * @return True if the adapter is RTX 20xx or 30xx series.
	 */
	bool IsRTXAndBelow40Series(IDXGIAdapter* a_adapter);

	/**
	 * @brief Configures DLSS quality mode and resolution options for a viewport.
	 * @param p_viewport The viewport handle to configure.
	 * @param width The target output width.
	 */
	void SetDLSSOptions(sl::ViewportHandle p_viewport, uint32_t width);

	/**
	 * @brief Dispatches DLSS upscaling for the current frame.
	 * @param a_upscalingTexture The input color texture to upscale.
	 * @param a_motionVectors Per-pixel motion vectors for temporal reprojection.
	 */
	void Upscale(ID3D11Resource* a_upscalingTexture, ID3D11Resource* a_motionVectors);

	/**
	 * @brief Runs DLSS on the D3D12 device, writing DX12SwapChain::dlssOutputShared12.
	 * @param a_upscalingTexture The input color texture to upscale.
	 * @param a_extentIn Render resolution.
	 * @param a_extentOut Output resolution.
	 */
	void UpscaleD3D12(ID3D11Resource* a_upscalingTexture, const sl::Extent& a_extentIn, const sl::Extent& a_extentOut);

	/** @brief Updates Reflex latency reduction state and performs the Reflex sleep call. */
	void UpdateReflex();

	/** @brief Frees DLSS viewport resources through the Streamline SDK. */
	void DestroyDLSSResources();
};
