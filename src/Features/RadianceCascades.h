#pragma once

#include "Buffer.h"
#include "Features/RadianceCascades/InteriorVoxels.h"

#include <optional>

/// Hybrid GI: screen-space radiance cascades, with Skylighting's probe grid (outdoors) or the cell's voxels (indoors) for light from off screen.
struct RadianceCascades : public Feature
{
	virtual inline std::string GetName() override { return "Radiance Cascades GI"; }
	virtual inline std::string GetShortName() override { return "RadianceCascades"; }
	virtual inline std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	virtual inline std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Indirect lighting and ambient occlusion from radiance cascades.",
			{
				"Screen-space cascades for nearby light and contact shadowing",
				"Per-pixel ray-traced ambient occlusion (CORTAO)",
				"Distant light from Skylighting's probes outdoors",
				"Voxelised cell geometry indoors",
			}
		};
	}

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	void DrawVoxelStats();

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	virtual void DataLoaded() override;

	/** @brief Runs the GI layers for this frame. Called from the deferred pass before Radiance Reflections. */
	void Draw();

	/** @brief True when this frame's result lights the scene: enabled with Light the Scene on. */
	bool LightsScene() const;

	/** @brief Full-resolution irradiance (rgb) and AO (a) for the deferred composite, or null when not lighting the scene this frame. */
	ID3D11ShaderResourceView* GetCompositeSRV() const;

	/** @brief Full-resolution visibility of the game's ambient for the deferred composite, or null while Traced Ambient is off. */
	ID3D11ShaderResourceView* GetCompositeAmbientSRV() const;

	/// World probe layers lit this frame; a layer that did not run has null views.
	struct ProbeSources
	{
		ID3D11ShaderResourceView* farLayer = nullptr;  ///< Exterior far layer, six faces stacked along z.
		uint farDims[3] = { 0, 0, 0 };
		float farSky = 0.0f;
		ID3D11ShaderResourceView* cascade1 = nullptr;        ///< Merged cascade 1, for Radiance Reflections' rough lobes.
		ID3D11ShaderResourceView* cascade1Open = nullptr;    ///< Cascade 1's open share per direction (w), which cascade 0 fills with off-screen light.
		ID3D11ShaderResourceView* cascade1Moment = nullptr;  ///< Where the light of each of its directions arrives from.
	};

	/** @brief The world probes this frame's Draw lit, for features that read them after it (Radiance Reflections). */
	const ProbeSources& GetProbeSources() const { return probeSources; }

	/// Mirrors SharedData::RadianceCascadesSettings.
	struct CommonBufferData
	{
		uint ReplaceAmbient;  ///< 1 while the composite replaces the game's ambient this frame.
		float AmbientKept;    ///< Share of the game's ambient the composite leaves in place.
		float Cover;          ///< How far from the camera it is replaced, as InteriorVoxels::Cover.
		float Fade;
	};

	/** @brief Settings the deferred composite reads from the shared feature buffer. */
	CommonBufferData GetCommonBufferData() const;

	/// Resolution of the exterior radiance cache, relative to Skylighting's grid.
	enum ExteriorResolution : int
	{
		kExteriorHalf = 0,
		kExteriorQuarter = 1,
		kExteriorResolutionCount = 2,
	};

	/// Where the ambient occlusion comes from.
	enum AOSource : int
	{
		kAOCascades = 0,  ///< By-product of the cascade trace, half resolution.
		kAOTraced = 1,    ///< CORTAO: circular occluders ray traced per pixel at full resolution.
		kAOSourceCount = 2,
	};

	/// Depth samples per pixel of the traced AO; one shader permutation each.
	enum AOQuality : int
	{
		kAOQualityLow = 0,
		kAOQualityMedium = 1,
		kAOQualityHigh = 2,
		kAOQualityUltra = 3,
		kAOQualityCount = 4,
	};

	/// Rays and depth samples of the screen-space cascades (kLayouts).
	enum CascadeQuality : int
	{
		kQualityLow = 0,
		kQualityMedium = 1,
		kQualityHigh = 2,
		kQualityCount = 3,
	};

	struct Settings
	{
		bool Enabled = true;
		int ExteriorResolution = kExteriorHalf;  ///< ExteriorResolution: half or quarter of Skylighting's grid per axis.
		int Quality = kQualityMedium;            ///< CascadeQuality.
		float Thickness = 1.0f;                  ///< Assumed depth of surfaces seen on screen, game units.
		float Strength = 1.0f;                   ///< Indirect Lighting: multiplier on all gathered light; 1 is one physical bounce.
		float AOPower = 1.0f;
		int AOSource = kAOTraced;            ///< AOSource; falls back to the cascades when the traced AO cannot run.
		int AOQuality = kAOQualityMedium;    ///< AOQuality of the traced AO.
		float AORadius = 150.0f;             ///< Distance past which a surface no longer darkens the AO, game units.
		bool LightScene = true;              ///< Apply this result's light and AO in the deferred composite.
		float Temporal = 0.9f;               ///< Share of last frame kept each frame; averages out the probe jitter.
		bool FarLayer = true;                ///< Outdoor far layer on Skylighting's grid; needs Skylighting.
		float FarBounce = 0.2f;              ///< Albedo assumed for the surfaces the far layer bounces sunlight from.
		bool InteriorLayer = true;           ///< Interior layer: the cell's geometry voxelised and lit.
		float InteriorStrength = 1.0f;       ///< Multiplier on interior-layer light.
		bool InteriorHalfRate = false;       ///< Relights the interior voxels on even frames and gathers them on odd ones.
		float InteriorScreenReach = 256.0f;  ///< Indoors, distance in game units past which screen rays leave light to the voxels; 0 = whole screen.
		float InteriorAmbientBounce = 0.0f;  ///< Share of the game's ambient term that bounces indoors.
		float FarSky = 0.01f;                ///< Sky light in the far layer; leave at 0 while the game's ambient is kept.
		bool FarMeasureAlbedo = true;        ///< Off-screen bounce takes the average albedo on screen; FarBounce is the fallback.
		float TracedAmbient = 1.0f;          ///< Share of the ambient's occlusion taken from the environment traced through the cascades; 0 keeps plain AO.
		bool ReplaceAmbient = true;          ///< The game's flat ambient gives way to the traced light, down to the kept shares below.
		float InteriorAmbient = 0.25f;       ///< Share of the game's ambient left indoors under ReplaceAmbient.
		float ExteriorAmbient = 1.0f;        ///< Share of the game's ambient left outdoors under ReplaceAmbient; FarSky returns the sky through the far layer.
		float MultiBounce = 0.5f;            ///< Share of last frame's indirect light that bounces again.
		float E11AOScale = 0.25f;
		float E11ILScale = 0.25f;
	} settings;
	Settings userSettings;

	struct E11Overlay
	{
		bool active = false;
		bool enabled = false;
		float aoPower = 1.0f;
		float strength = 0.0f;
		bool operator==(const E11Overlay&) const = default;
	};
	E11Overlay appliedE11Overlay;

	bool IsManagedByE11() const;
	E11Overlay GetE11Overlay() const;
	void RefreshE11Overlay();

private:
	static constexpr uint kProbeSpacing0 = 2;     ///< Work pixels between cascade-0 probes; doubles with every cascade.
	static constexpr float kBaseInterval = 8.0f;  ///< Ray length of cascade 0 in work pixels; four times that with every cascade.
	static constexpr uint kMaxCascades = 5;
	static constexpr uint kSurfaceMips = 6;               ///< Levels of the radiance and surface pyramids; mirrors kMaxMip + 1 in CascadeCS.hlsl.
	static constexpr uint kProbeMips = kSurfaceMips - 2;  ///< One per cascade from the second up.
	static_assert(kProbeMips + 1 >= kMaxCascades);

	/// One cascade at one quality.
	struct CascadeLayout
	{
		uint directionBits;  ///< log2 of the directions per probe
		uint steps;          ///< depth samples per ray
	};
	/// Cascades 0 and 1 trace 4 and 16 directions at every quality: the resolve and Radiance Reflections rely on it.
	static constexpr CascadeLayout kLayouts[kQualityCount][kMaxCascades] = {
		{ { 2, 4 }, { 4, 4 }, { 5, 4 }, { 6, 6 }, { 7, 6 } },
		{ { 2, 4 }, { 4, 4 }, { 6, 4 }, { 7, 6 }, { 8, 6 } },
		{ { 2, 6 }, { 4, 6 }, { 6, 8 }, { 8, 8 }, { 8, 8 } },
	};
	/// log2 of a probe's tile along x (axis 0) or y.
	static constexpr uint TileBits(uint directionBits, uint axis) { return (directionBits + 1 - axis) / 2; }
	/// Work pixels from a probe at which a cascade's rays start.
	static constexpr float IntervalStart(uint cascade) { return kBaseInterval * (float)((1u << (2 * cascade)) - 1) / 3.0f; }
	static constexpr uint ProbeCount(uint workPixels, uint cascade) { return (workPixels + (kProbeSpacing0 << cascade) - 1) / (kProbeSpacing0 << cascade); }

	/// Mirrors RCPerPass in Common.hlsli.
	struct alignas(16) PassCB
	{
		float NDCToViewMul[2];
		float NDCToViewAdd[2];
		uint WorkSize[2];
		float RcpWorkSize[2];
		float FullUVScale[2];
		float RcpTextureSize[2];
		uint FullSize[2];
		uint ParentProbes[2];
		uint TileBits[2];
		uint ParentTileBits[2];
		uint SiblingBits[2];
		uint CascadeIndex;
		float InteriorFade;
		uint StepCount;
		float IntervalStart;
		float StepGrowth;
		float StepLength;
		float Thickness;
		float Strength;
		float AOPower;
		float AORadius;
		float ProbeJitter[2];
		float HistoryWeight;
		uint FrameIndex;
		uint FarDims[3];
		uint FarEnabled;
		float FarBounce;
		float FarSky;
		float AmbientAmount;
		float AmbientBounce;
		float InteriorCover;
		float InteriorStrength;
		float InteriorReach;
		float MultiBounce;
		uint EnvFlags;
		uint DetailAO;
		float DetailAOHistory;
		uint MeasureAlbedo;
		float TerrainHeightRange[2];
		uint TerrainBound;
		uint AlbedoReset;
		float JitterShift[2];
		uint pad0[2];
	};
	static_assert(sizeof(PassCB) == 240, "PassCB must match RCPerPass");

	/// Which of the cascades' three shaders; mirrors the permutations of CascadeCS.hlsl.
	enum CascadeStage : int
	{
		kStageFirst = 0,  ///< Cascade 0: also takes in the light from off screen.
		kStageMiddle = 1,
		kStageTop = 2,  ///< The one that starts the merge: also takes in the environment.
		kStageCount = 3,
	};

	void CompileShaders();
	/// Clamps settings read from disk or the menu into their valid ranges.
	void ValidateSettings();
	void ApplyE11Overlay();
	bool ShadersReady() const;
	/// Creates the near layer's textures on the first frame the feature runs.
	void SetupTextures();
	/// Frees every texture and the interior voxel buffers while the feature is switched off.
	void ReleaseTextures();
	/// (Re)creates the far-layer texture for the chosen resolution, and frees it indoors or with the far layer off.
	void SetupFarResources();
	/// Whether the far layer can be built this frame: enabled, outdoors, with Skylighting's probes.
	bool FarLayerActive() const;
	/// Whether Terrain Shadows' heightmap for this worldspace is ready for the far layer: outdoors, Terrain Shadows loaded.
	bool TerrainHeightmapReady() const;
	/// Whether the interior layer runs this frame: enabled, in an interior cell, its shaders compiled, Light Limit Fix loaded.
	bool InteriorLayerActive() const;
	/// Whether the voxels light this interior, or will once its references are loaded.
	bool InteriorLayerLights() const { return InteriorLayerActive() && !interiorVoxels.Failed(); }
	/// Share of the game's ambient the composite leaves in place; whole where nothing stands in for it.
	float AmbientKept() const;
	/// Where it is replaced: everywhere outdoors, as far as the voxels carry the light indoors.
	InteriorVoxels::Cover AmbientCover() const { return InteriorLayerActive() ? interiorVoxels.GetCover() : InteriorVoxels::Cover{ 1.0f, 0.0f }; }
	/// Creates the traced-ambient textures on first use.
	void SetupAmbientResources();
	/// Creates the traced AO's textures and loads its occluder table on first use.
	void SetupAOResources();
	/// Whether the traced AO can run: shaders compiled and its occluder table not known to be missing.
	bool TracedAOAvailable() const;

	/// The constants every pass of this frame shares.
	PassCB FillConstants(bool traceAmbient);
	/// Half-resolution depth, normal and radiance, their pyramids, and the average albedo.
	void DrawPrep(const PassCB& cb);
	void DrawFarLayer(const PassCB& cb);
	/// Builds, lights and gathers the interior voxels.
	void DrawInterior(PassCB& cb);
	/// Traces and merges the cascades from the top down; returns which texture of each pair holds cascade 0.
	int DrawCascades(PassCB& cb, bool traceAmbient);
	/// Cascade 0 into per-pixel irradiance and AO, blended with last frame's.
	void DrawResolve(const PassCB& cb, int newest, bool traceAmbient);
	/// Runs the traced AO at full resolution and leaves its flags in cb; false when the cascade AO has to stand in.
	bool DrawTracedAO(PassCB& cb);
	/// Upsamples to full resolution for the deferred composite.
	void DrawPack(const PassCB& cb, bool traceAmbient);

	/// Mirrors CORTAOPrepassParameters, CORTAOMainPassParameters and CORTAOFilterPassParameters, in that order.
	struct alignas(16) AOCB
	{
		uint PrepassPackedResolution;
		float DepthScale;
		float DepthOffset;
		uint PrepassSeed;
		uint MipCount;
		uint _pad0[3];

		uint PackedResolution;
		uint RandomSeed;
		float NormalBias;
		float Radius;
		float UnprojectParams[4];
		float ProjectionParams[4];
		float MaxApparentCircleRadiusCoefficient;
		float MipBias;
		float InverseMaxSlopeCompensation;
		float BackfaceThreshold;
		float BackfaceBoost;
		uint _pad1[3];

		uint FilterPackedResolution;
		float DepthSensitivity;
		float NormalSensitivity;
		uint _pad2;
	};
	static_assert(sizeof(AOCB) == 128, "AOCB must match the three CORTAO parameter structs");
	static constexpr uint kAOMaxMips = 8;

	eastl::unique_ptr<ConstantBuffer> passCB = nullptr;
	eastl::unique_ptr<Texture2D> texDepthNormal[2] = { nullptr, nullptr };  ///< Half res view z and normal; this frame and last.
	eastl::unique_ptr<Texture2D> texRadiance = nullptr;                     ///< Half res lit radiance with a mip chain.
	eastl::unique_ptr<Texture2D> texSurface = nullptr;                      ///< Half res inverse view depth and its slope, with a chain of the nearest surfaces.
	eastl::unique_ptr<Texture2D> texProbes = nullptr;                       ///< The surface each probe stands on, a mip per cascade from the second up.
	winrt::com_ptr<ID3D11UnorderedAccessView> uavRadianceMips[kSurfaceMips];
	winrt::com_ptr<ID3D11ShaderResourceView> srvRadianceMips[kSurfaceMips];
	winrt::com_ptr<ID3D11UnorderedAccessView> uavSurfaceMips[kSurfaceMips];
	winrt::com_ptr<ID3D11ShaderResourceView> srvSurfaceMips[kSurfaceMips];
	winrt::com_ptr<ID3D11UnorderedAccessView> uavProbeMips[kProbeMips];
	eastl::unique_ptr<Texture2D> texCascade[2] = { nullptr, nullptr };        ///< Ping-pong merged cascades.
	eastl::unique_ptr<Texture2D> texCascadeMoment[2] = { nullptr, nullptr };  ///< Ping-pong direction of the merged light, alongside texCascade.
	eastl::unique_ptr<Texture2D> texCascadeOpen[2] = { nullptr, nullptr };    ///< Ping-pong share and direction of what nothing on screen hides, alongside texCascade.
	eastl::unique_ptr<Texture2D> texCascadeEnv[2] = { nullptr, nullptr };     ///< Ping-pong environment light surviving the trace, alongside texCascade.
	eastl::unique_ptr<Texture2D> texIrradianceAO[2] = { nullptr, nullptr };   ///< Half res near-layer output; this frame and last.
	eastl::unique_ptr<Texture2D> texHistoryStats[2] = { nullptr, nullptr };   ///< Half res frames accumulated and temporal spread; this frame and last.
	eastl::unique_ptr<Texture2D> texMoment[2] = { nullptr, nullptr };         ///< Half res direction of the near-layer light; this frame and last.
	eastl::unique_ptr<Texture2D> texAmbient[2] = { nullptr, nullptr };        ///< Half res share of the environment reaching each pixel; this frame and last.
	eastl::unique_ptr<Texture2D> texPacked = nullptr;                         ///< Full res irradiance + AO for the deferred composite.
	eastl::unique_ptr<Texture2D> texPackedAmbient = nullptr;                  ///< Full res ambient visibility for the deferred composite.
	eastl::unique_ptr<ConstantBuffer> aoCB = nullptr;
	eastl::unique_ptr<Texture2D> texAOPacked = nullptr;  ///< Full res linear depth with a coarse normal in its low bits, with mips.
	winrt::com_ptr<ID3D11UnorderedAccessView> uavAOPackedMips[kAOMaxMips];
	eastl::unique_ptr<Texture2D> texAORaw = nullptr;                     ///< Full res traced AO before its spatial filter.
	eastl::unique_ptr<Texture2D> texAOFiltered = nullptr;                ///< Full res traced AO before temporal accumulation.
	eastl::unique_ptr<Texture2D> texAO[2] = { nullptr, nullptr };        ///< Full res traced AO (x) and the view depth it was made at (y); this frame and last.
	winrt::com_ptr<ID3D11ShaderResourceView> aoOccluderTable = nullptr;  ///< Rays blocked by an occluder of a given direction and size.
	winrt::com_ptr<ID3D11ComputeShader> aoPrepassCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> aoMainCS[kAOQualityCount];
	winrt::com_ptr<ID3D11ComputeShader> aoFilterCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> aoTemporalCS = nullptr;
	uint aoMips = 0;
	uint aoHistoryFrame = 0;  ///< Frame the traced AO last ran; its history is usable on the next one only.
	bool aoSetupDone = false;
	bool ambientReady = false;
	bool ambientHasHistory = false;
	int current = 0;  ///< Which of the history pairs is written this frame.
	bool hasHistory = false;
	float2 previousJitter = { 0, 0 };
	bool packedReady = false;
	std::optional<bool> gameSAO;  ///< The game's own SSAO switch as first seen; restored while this does not light the scene.
	winrt::com_ptr<ID3D11SamplerState> pointSampler = nullptr;
	winrt::com_ptr<ID3D11SamplerState> linearSampler = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> prepCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> downsampleCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> cascadeCS[kStageCount];
	winrt::com_ptr<ID3D11ComputeShader> resolveCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> packCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> farCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> albedoCS = nullptr;
	eastl::unique_ptr<StructuredBuffer> albedoAverage = nullptr;  ///< Average albedo on screen, which off-screen light bounces from.
	const void* albedoOwner = nullptr;                            ///< Worldspace the average was measured in, or null to start it over.
	eastl::unique_ptr<Texture3D> texFar = nullptr;                ///< Far layer ambient cubes, six faces stacked along z.
	uint farDims[3] = { 0, 0, 0 };
	ProbeSources probeSources;

	InteriorVoxels interiorVoxels;
	uint outputSize[2] = { 0, 0 };
	uint cascadeTexSize[2] = { 0, 0 };
};
