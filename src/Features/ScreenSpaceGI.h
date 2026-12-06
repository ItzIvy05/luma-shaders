#pragma once

#include "Buffer.h"

/**
 * ScreenSpaceGI: indirect lighting and ambient occlusion from screen probes.
 * A per pixel visibility bitmask march covers the near field, 8x8 probes
 * traced the same way carry the far field and its temporal history.
 *
 * Diffuse-only. Specular reflections live in the standalone
 * ScreenSpaceReflections feature.
 */
struct ScreenSpaceGI : Feature
{
private:
	static constexpr std::string_view MOD_ID = "130375";

public:
	virtual inline std::string GetName() override { return "Screen Space GI"; }
	virtual std::string GetDisplayName() override { return T("feature.screen_space_gi.name", "Screen Space GI"); }
	virtual inline std::string GetShortName() override { return "ScreenSpaceGI"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	/** @brief Returns a localized description and list of key features for the UI summary panel. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		std::string desc = T("feature.screen_space_gi.description", "Screen Space Global Illumination adds realistic indirect lighting and ambient occlusion to the game. This technique simulates how light bounces off surfaces to illuminate other objects naturally.");
		return std::make_pair(
			desc,
			std::vector<std::string>{
				T("feature.screen_space_gi.key_feature_1", "Realistic indirect lighting"),
				T("feature.screen_space_gi.key_feature_2", "Enhanced ambient occlusion"),
				T("feature.screen_space_gi.key_feature_3", "Improved visual depth and atmosphere"),
				T("feature.screen_space_gi.key_feature_5", "Configurable quality and performance settings") });
	}

	/** @brief Resets all settings to their default values and flags shaders for recompilation. */
	virtual void RestoreDefaultSettings() override;
	/** @brief Draws the ImGui settings UI with quality presets, visual parameters, and probe options. */
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	/** @brief Registers the loading screen listener that resets the temporal history. */
	virtual void PostPostLoad() override;
	/** @brief Creates GPU textures, samplers, constant buffers, and compiles compute shaders. */
	virtual void SetupResources() override;
	/** @brief Releases and recompiles all SSGI compute shaders. */
	virtual void ClearShaderCache() override;
	/** @brief Compiles all SSGI compute shaders with current resolution and feature defines. */
	void CompileComputeShaders();
	/** @brief Checks whether all required compute shaders and the noise texture loaded successfully. */
	bool ShadersOK();

	/** @brief Executes the full SSGI pipeline: depth prefilter, radiance fetch, near field, and the probe passes. */
	void DrawSSGI();
	/** @brief Composites this frame's SSGI indirect diffuse lighting into the main render target before downstream screen-space passes. */
	void Composite();
	/** @brief Updates the SSGI constant buffer with current camera, resolution, and settings data. */
	void UpdateSB();
	/** @brief Creates the near field texture at the radiance texture's size. */
	void SetupNearFieldResources();

	//////////////////////////////////////////////////////////////////////////////////

	bool recompileFlag = false;
	bool tracedHalfRes = false;
	bool tracedQuarterRes = false;

	// Loading screen radiance decays at only 1/MaxHistoryFrames per frame, bleeding the old scene
	// into the new one for some frames.
	std::atomic<bool> queuedResetHistory{ true };

	class MenuOpenCloseEventHandler : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		virtual RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override;

		static bool Register();
	};

	struct Settings
	{
		bool Enabled = true;
		bool EnableGI = true;
		bool EnableVanillaSSAO = false;
		// performance/quality
		uint NumSteps = 8u;
		uint SliceCount = 1u;
		bool HalfRes = true;
		bool QuarterRes = false;
		// visual
		float Thickness = 0.1f;
		// mix
		float AOPower = 1.0f;
		float GIStrength = 1.0f;
		float ILSaturation = 1.0f;
		bool EnableMultiBounce = false;
		bool UseDynamicCubemapsAsFallback = true;
		float DiffuseCubemapMult = 1.0f;
		// screen probes
		bool ProbeGI = true;
		uint ProbeSlices = 16u;
		uint ProbeHistoryFrames = 30u;
		float E11AOScale = 0.5f;
		float E11ILScale = 0.2f;
		float E11ILSaturation = 0.8f;
	} settings;

	/** @brief The settings as the user and the scene layers left them, before an Effects 11 preset overlays its own. */
	Settings userSettings;

	/** @brief The values an active Effects 11 preset drives: [EFFECT] EnableAmbientOcclusion and [SSAO_SSIL]. */
	struct E11Overlay
	{
		bool active = false;
		bool enabled = false;
		bool indirectLighting = false;
		float aoPower = 1.0f;
		float giStrength = 1.0f;
		bool operator==(const E11Overlay&) const = default;
	};
	E11Overlay appliedE11Overlay;

	/** @brief Whether an active Effects 11 preset drives SSGI, i.e. it is not handed back to Luma Shaders. */
	bool IsManagedByE11() const;
	/** @brief The overlay the active preset wants this frame, inactive when Effects 11 does not own SSGI. */
	E11Overlay GetE11Overlay() const;
	/** @brief Re-applies the settings when the preset's overlay changed since the last apply. Render thread. */
	void RefreshE11Overlay();

	struct alignas(16) SSGICB
	{
		float2 NDCToViewMul;
		float2 NDCToViewAdd;

		float2 TexDim;
		float2 RcpTexDim;
		float2 FrameDim;
		float2 RcpFrameDim;
		uint FrameIndex;

		uint NumSteps;

		float Thickness;
		float AOPower;

		float GIStrength;
		float DiffuseCubemapMult;
		uint UseDynamicCubemap;
		uint MultiBounceMode;

		uint NoiseFrameIndex;
		uint ResetHistory;
		float NearRadius;
		float MaxHistoryFrames;

		float2 PrevFrameDim;
		uint ProbeGridDim[2];

		uint PrevProbeGridDim[2];
		uint AdaptiveMax;
		uint ProbeCount;
	};
	STATIC_ASSERT_ALIGNAS_16(SSGICB);
	eastl::unique_ptr<ConstantBuffer> ssgiCB;

	struct alignas(16) SharedData
	{
		uint Enabled;
		uint EnableIL;
		uint ReplaceAmbient;
		float AOPower;
		float ILSaturation;
		float pad0[3];
	};

	SharedData GetCommonBufferData();

	/** @brief Whether missed IL rays fall back to dynamic cubemaps; off while Effects 11 owns IBL or the multiplier is zero. */
	bool UsesCubemapFallback() const;
	bool lastUsedCubemapFallback = false;
	// fallback state the gi and probe trace shaders were compiled with
	bool compiledCubemapFallback = false;

	eastl::unique_ptr<Texture2D> texNoise = nullptr;
	eastl::unique_ptr<Texture2D> texWorkingDepth = nullptr;
	winrt::com_ptr<ID3D11UnorderedAccessView> uavWorkingDepth[5] = { nullptr };
	// Full-resolution geometry history is ping-ponged so radiance prefiltering can
	// read the previous frame while the normal pass writes the current frame.
	eastl::unique_ptr<Texture2D> texHistoryGeo[2] = { nullptr, nullptr };
	uint historyGeoWriteIndex = 0;
	bool hasMultiBounceHistory = false;
	uint32_t lastMultiBounceHistoryFrame = 0;
	eastl::unique_ptr<Texture2D> texRadiance = nullptr;
	winrt::com_ptr<ID3D11UnorderedAccessView> uavRadiance[5] = { nullptr };
	eastl::unique_ptr<Texture2D> texNormal = nullptr;
	winrt::com_ptr<ID3D11UnorderedAccessView> uavNormal[5] = { nullptr };

	// near field radiance and visibility (RGBA16F, full-res)
	eastl::unique_ptr<Texture2D> texNearField = nullptr;

	ID3D11ShaderResourceView* GetDiffuseOutputTexture();

	winrt::com_ptr<ID3D11SamplerState> linearClampSampler = nullptr;
	winrt::com_ptr<ID3D11SamplerState> pointClampSampler = nullptr;

	winrt::com_ptr<ID3D11ComputeShader> prefilterDepthsCompute = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> prefilterRadianceCompute = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> prefilterNormalCompute = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> giCompute = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> compositeCompute = nullptr;

	// screen probe gi: per pixel near field, 8x8 probes for the far field
	struct ProbeInfo
	{
		float3 worldPos;
		uint pixel;
		float3 worldNormal;
		float viewZ;
	};
	static_assert(sizeof(ProbeInfo) == 32);

	struct ProbeData
	{
		uint sh[12];
		uint meta[4];
	};
	static_assert(sizeof(ProbeData) == 64);

	static constexpr float kProbeNearRadius = 12.0f;
	static constexpr uint kProbeTile = 8u;
	static constexpr uint kProbeSubtile = 4u;

	/** @brief Creates the probe buffers and textures at the current render size, once probe mode needs them. */
	void SetupProbeResources();
	void ReleaseProbeResources();
	bool ProbeResourcesReady() const;
	/** @brief Places, traces, filters and resolves the screen probes into the probe output. */
	void DrawProbePasses(uint a_width, uint a_height);

	eastl::unique_ptr<Texture2D> texAdaptiveIndex[2] = { nullptr, nullptr };
	eastl::unique_ptr<Texture2D> texProbeOutput[2] = { nullptr, nullptr };
	eastl::unique_ptr<Texture2D> texProbeFrames[2] = { nullptr, nullptr };
	eastl::unique_ptr<StructuredBuffer> probeInfo[2] = { nullptr, nullptr };
	eastl::unique_ptr<StructuredBuffer> probeRaw = nullptr;
	eastl::unique_ptr<StructuredBuffer> probeHistory[2] = { nullptr, nullptr };
	eastl::unique_ptr<StructuredBuffer> probeFiltered = nullptr;
	eastl::unique_ptr<Buffer> probeArgs = nullptr;
	uint probeIndex = 0;
	uint probeOutputIndex = 0;
	uint probeCapacity = 0;
	float2 prevFrameDim = { 0.0f, 0.0f };
	uint prevProbeGridDim[2] = { 0u, 0u };
	float probeFps = 60.0f;

	winrt::com_ptr<ID3D11ComputeShader> probePlaceCompute = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> probePlaceAdaptiveCompute = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> probeTraceCompute = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> probeTraceAdaptiveCompute = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> probeTemporalCompute = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> probeSpatialCompute = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> probeResolveCompute = nullptr;

	bool resetHistory = true;
	// Prevent downstream passes from sampling stale GI when this frame could not
	// produce a complete SSGI output (disabled feature, shader failure, etc.).
	bool outputReady = false;
};
