#pragma once

#include "OverlayFeature.h"

#include <array>
#include <atomic>
#include <unordered_map>

#include <RE/N/NiSmartPointer.h>

#include "Buffer.h"
#include "Features/HiZOcclusion/SunCascades.h"

#include <shared_mutex>

// Operational states for HiZ occlusion system
enum class HiZStatus : uint8_t
{
	Init,              // Initial state, not yet set up
	CompilingShaders,  // Shader compilation in progress
	ShadersReady,      // Shaders compiled successfully
	ResourcesReady,    // All resources initialized and valid
	Running,           // Actively processing occlusion tests
	ValidationFailed,  // Resource validation failed
	Unsupported,       // Culling hook not installed on this game version
	Error              // Error state - check statusMessage for details
};

// Convert HiZStatus to display string
inline const char* HiZStatusToString(HiZStatus status)
{
	switch (status) {
	case HiZStatus::Init:
		return T("feature.hiz_occlusion.status_init", "Initializing");
	case HiZStatus::CompilingShaders:
		return T("feature.hiz_occlusion.status_compiling_shaders", "Compiling Shaders");
	case HiZStatus::ShadersReady:
		return T("feature.hiz_occlusion.status_shaders_ready", "Shaders Ready");
	case HiZStatus::ResourcesReady:
		return T("feature.hiz_occlusion.status_resources_ready", "Resources Ready");
	case HiZStatus::Running:
		return T("feature.hiz_occlusion.status_running", "Running");
	case HiZStatus::ValidationFailed:
		return T("feature.hiz_occlusion.status_validation_failed", "Validation Failed");
	case HiZStatus::Unsupported:
		return T("feature.hiz_occlusion.status_unsupported", "Unsupported Game Version");
	case HiZStatus::Error:
		return T("feature.hiz_occlusion.status_error", "Error");
	default:
		return T("feature.hiz_occlusion.status_unknown", "Unknown");
	}
}

struct HiZOcclusion : OverlayFeature
{
	virtual ~HiZOcclusion();

	virtual inline std::string GetName() override { return "HiZ Occlusion Culling"; }
	virtual std::string GetDisplayName() override { return T("feature.hiz_occlusion.name", "HiZ Occlusion Culling"); }
	virtual inline std::string GetShortName() override { return "HiZOcclusion"; }
	virtual inline std::string_view GetShaderDefineName() override { return "HIZ_OCCLUSION"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kDisplay; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.hiz_occlusion.description", "Implements Hierarchical-Z (Hi-Z) occlusion culling to improve rendering performance by testing object visibility against a GPU-generated depth pyramid before expensive rendering operations."),
			{ T("feature.hiz_occlusion.key_feature_1", "GPU-accelerated occlusion testing using hierarchical depth buffer"),
				T("feature.hiz_occlusion.key_feature_2", "Reduces CPU overhead by culling invisible objects before draw calls"),
				T("feature.hiz_occlusion.key_feature_3", "Conservative depth testing with configurable bias for robustness"),
				T("feature.hiz_occlusion.key_feature_4", "Debug visualization tools for occlusion bounds and culling statistics"),
				T("feature.hiz_occlusion.key_feature_5", "Triple-buffered async readback for optimal CPU-GPU synchronization") }
		};
	}

	virtual bool IsCore() const override { return false; }

	// Preserve Feature base-class contract; implementation will call InitShaders()
	virtual void SetupResources() override;
	// Explicit shader initialization entry point
	void InitShaders();
	// Ensure/create Hi-Z texture + per-mip SRVs/UAVs sized to current depth
	bool InitHiZResources();
	// Unbind all compute stage resources used by Hi-Z passes
	void UnbindD3DResources();
	virtual void Prepass() override;
	virtual void Reset() override;

	bool wasEnabled = false;

	void CreateDebugBuffer();
	void ReleaseDebugBuffer();

	virtual void RestoreDefaultSettings() override;
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void ClearShaderCache() override;

	// OverlayFeature interface
	virtual void DrawOverlay() override;
	virtual bool IsOverlayVisible() const override;

	uint32_t currentFrame = 0;

	HiZStatus status = HiZStatus::Init;  // Current operational state
	std::string statusMessage;           // Detailed error/info message for debugging
	bool resourcesSetup = false;         // whether resources have been initialized
	bool resourcesValid = false;         // whether current resources are valid and safe to use
	bool cullingHookInstalled = false;   // set by Hooks; the registration hook is skipped on VR

	// Per-frame tracking to verify build/draw order and availability
	std::atomic<uint32_t> lastBuiltFrame{ 0 };  // frame index when the pyramid was last built
	bool builtThisFrame = false;                // true if EarlyPrepass() successfully built the pyramid this frame
	bool preserveResourcesForUI = true;         // prevent Reset() from destroying resources needed for debug viewer
	uint32_t resourceCreationFrame = 0;         // frame when resources were last created
	bool vectorsReserved = false;               // true after initial vector capacity reservation
	bool skipValidationThisFrame = false;       // skip resource validation to prevent crashes during compilation
	bool overlayUpdatedThisFrame = false;       // tracks whether bounds overlay was refreshed this frame
	bool unexpectedDepthFormatLogged = false;
	bool debugShaderCompileAttempted = false;

	struct Settings
	{
		bool enableHiZCulling = true;
		bool sunShadowCulling = false;  // sun cascade passes
		bool staggeredSunShadows = true;
		bool tightBounds = true;
		bool shadowReuse = false;

		// debug section, not saved
		bool enableHiZViewer = false;
		uint32_t hizViewerMip = 0;
		float hizViewerScale = 1.0f;
		bool debugMode = false;
		bool enableBoundsViewer = false;
		uint32_t boundsMaxObjects = 256;
		bool showVisTestPassed = true;
		bool showVisInsideBounds = true;
		bool showVisInvalidRadius = true;
		bool showCulledFrustum = true;
		bool showCulledNoEarlyOut = true;
		bool cullNoEarlyOut = true;
		bool recheck = true;
	};

	Settings settings;

	static constexpr float kConservativeBias = 0.025f;  // fraction of the occluder's view depth
	static constexpr float kShadowSweepDistance = 2048.0f;
	static constexpr float kGuardAngle = 10.0f;

	bool CullsRenderMode(uint32_t renderMode) const;

	// Hi-Z pyramid resources
	ID3D11Texture2D* hiZTexture = nullptr;                  // R32_FLOAT, full mip chain
	ID3D11ShaderResourceView* hiZSRV = nullptr;             // SRV over all mips
	std::vector<ID3D11ShaderResourceView*> hiZSRVsPerMip;   // SRV per mip slice (MostDetailedMip=i, MipLevels=1)
	std::vector<ID3D11UnorderedAccessView*> hiZUAVs;        // UAV per mip slice
	uint32_t hiZWidth = 0, hiZHeight = 0, hiZMipCount = 0;  // cached dims

	// Shaders for building the Hi-Z pyramid
	ID3D11ComputeShader* hiZBuildLevel0CS = nullptr;  // depth -> mip 0
	ID3D11ComputeShader* hiZBuildMip01CS = nullptr;
	ID3D11ComputeShader* hiZDownsampleCS = nullptr;  // mip n -> mip n+1 (farthest-depth reduction)
	ID3D11ComputeShader* hiZTestCS = nullptr;        // GPU-based occlusion testing (production, no debug overlay)
	ID3D11ComputeShader* hiZTestCSDebug = nullptr;   // GPU-based occlusion testing (with debug overlay)
	ID3D11ComputeShader* hiZTileDepthCS = nullptr;

	// GPU culling resources
	ID3D11Buffer* geometryBoundsBuffer = nullptr;  // Input: geometry bounding spheres
	ID3D11ShaderResourceView* geometryBoundsSRV = nullptr;
	ID3D11Buffer* visibilityResultsBuffer = nullptr;  // Output: visibility results
	ID3D11UnorderedAccessView* visibilityResultsUAV = nullptr;
	ID3D11Buffer* debugResultsBuffer = nullptr;  // Staging buffer for CPU readback
	ID3D11UnorderedAccessView* debugResultsUAV = nullptr;
	ID3D11Buffer* hiZTestParamsBuffer = nullptr;  // Constant buffer for test parameters

	ID3D11Buffer* visibilityReadbackBuffer = nullptr;
	uint32_t readbackFrameIndex = 0;

	ID3D11SamplerState* hiZSampler = nullptr;  // Sampler for Hi-Z sampling in CS
	uint32_t maxGeometryCount = 16384;         // Maximum geometry objects per frame

	// GPU timestamp queries for accurate timing (triple-buffered for async readback)
	static const uint32_t GPU_TIMING_BUFFER_COUNT = 3;
	struct GPUTimingQueries
	{
		ID3D11Query* disjointQuery = nullptr;
		ID3D11Query* beginTimestamp = nullptr;
		ID3D11Query* endTimestamp = nullptr;
		bool pending = false;
	};
	GPUTimingQueries gpuTimingQueries[GPU_TIMING_BUFFER_COUNT];
	uint32_t gpuTimingWriteIndex = 0;
	uint32_t gpuTimingReadIndex = 0;

	// Bounds debug overlay resources (RGBA8, size = HiZ base dimensions)
	ID3D11Texture2D* boundsOverlayTex = nullptr;
	ID3D11ShaderResourceView* boundsOverlaySRV = nullptr;
	ID3D11UnorderedAccessView* boundsOverlayUAV = nullptr;
	uint32_t boundsOverlayW = 0, boundsOverlayH = 0;

	// Overlay resource management
	bool SetupBoundsOverlayResources(uint32_t width, uint32_t height);
	void ReleaseBoundsOverlayResources();
	void ClearBoundsOverlay();

	// Hi-Z occlusion culling functionality
	bool SetupGPUCullingResources();
	void ReleaseGPUCullingResources();

	void DispatchComputeShader();
	void ProcessVisibilityResults(uint32_t bufferIndex);

	ID3D11ShaderResourceView* GetSourceDepthSRV() const;

	// Accessors for culling step
	inline ID3D11ShaderResourceView* GetHiZSRV() const { return hiZSRV; }
	inline uint32_t GetHiZMipCount() const { return hiZMipCount; }

	enum PassKind : uint8_t
	{
		kCameraPass = 1 << 0,
		kSunShadowPass = 1 << 1
	};

	static uint8_t GetPassKind(uint32_t renderMode);
	static bool IsMainViewRenderMode(uint32_t renderMode);
	static const char* GetRenderModeName(uint32_t renderMode);
	static bool IsMainViewRegistration(uint32_t renderMode, const RE::BSGraphics::BSShaderAccumulator* accum);
	void CaptureSunShadowDirection(const RE::NiCamera* camera);
	bool IsCollectingStats() const;

	std::atomic<uint32_t> statsDrawnFrame{ 0 };

	std::array<std::atomic<float>, 3> sunShadowDirection{};
	std::atomic<bool> sunShadowDirectionCaptured = false;

	// Check if a given geometry was determined to be occluded
	bool IsGeometryOccluded(RE::BSGeometry* geometry) const;
	bool IsShadowCasterOccluded(RE::BSGeometry* geometry) const;
	bool IsStillHidden(RE::BSGeometry* geometry, uint8_t pass);
	bool RecheckHidden(RE::BSGeometry* geometry, uint8_t pass);
	enum class BoxVisibility : uint8_t
	{
		kVisible,
		kHidden,
		kOutside
	};
	/** @brief Gets the main view that TestDistantBox tests against; false when there is no current depth to test with. */
	bool GetDistantView(RE::NiPoint3& a_eye, RE::NiPoint3& a_forward);
	/** @brief Tests the on-screen part of a world-space box, given as its center and three half axes, against the main view. Actors do not count as occluders. */
	BoxVisibility TestDistantBox(const RE::NiPoint3& a_center, const std::array<RE::NiPoint3, 3>& a_halfAxes);
	/** @brief Whether a static mesh's own oriented box is hidden; finds large or long meshes that the bounding sphere test keeps. */
	bool IsTightBoxHidden(RE::BSGeometry* a_geometry);
	static void MarkShadowReceiver(const RE::BSGraphics::BSShaderAccumulator* accum, RE::BSGeometry* geometry);

	bool IsPlayerAttachedGeometry(RE::BSGeometry* geometry, RE::TESObjectREFR* refr) const;

	RE::TESObjectREFR* grabbedReference = nullptr;

	// Debugging result struct (x = object depth, y = max scene depth)

	// -3 = Not culled: Test passed
	// -2 = Not culled: Inside bounds
	// -1 = Not culled: Invalid Radius
	//  0 = Default value
	//  1 = Culled: Frustum
	//  2 = Culled: No early out
	struct OcclusionResult
	{
		uint32_t result;
	};

	// Comprehensive debug data from GPU (matches shader DebugData struct)
	struct DebugData
	{
		DirectX::XMFLOAT4 centerWS_radius;     // xyz=centerWS, w=radius
		DirectX::XMFLOAT4 centerRel_objDepth;  // xyz=centerWSCameraRelative, w=objDepth
		float sceneDepth;
		uint32_t earlyOutReason;
		DirectX::XMFLOAT2 padding;  // Total: 48 bytes
	};

	// Culling statistics
	struct CullingStats
	{
		uint32_t totalTested = 0;
		uint32_t frameIndex = 0;
		uint32_t geometryListSize = 0;

		// Test result statistics
		uint32_t visTestPassed = 0;
		uint32_t visInsideBounds = 0;
		uint32_t visInvalidRadius = 0;
		uint32_t defaultValue = 0;
		uint32_t culledFrustum = 0;
		uint32_t culledNoEarlyOut = 0;

		// Early culling at scene traversal (prevents all downstream CPU work)
		std::atomic<uint32_t> earlyCulledCount = 0;  // geometry culled at AppendVirtual before batching
		std::atomic<uint32_t> tightBoxCulled = 0;
		std::atomic<uint32_t> recheckRevived = 0;
		std::atomic<uint32_t> recheckNoCoverage = 0;
		std::atomic<uint32_t> recheckViewChanged = 0;
		std::atomic<uint32_t> recheckUntested = 0;
		std::atomic<uint32_t> recheckMoved = 0;

		// Async readback tracking
		uint32_t lastResultFrame = 0;  // frame when results were last updated
		uint32_t staleFrameCount = 0;  // frames since last new result (0 = fresh data)

		// Timing statistics (in milliseconds)
		float resourceSetupDurationMS = 0.0f;
		float recreateDurationMS = 0.0f;
		float gpuCullingTimeMs = 0.0f;
		float hiZBuildTimeMs = 0.0f;
		float readbackTimeMs = 0.0f;
		float copyTimeMs = 0.0f;
		float mapTimeMs = 0.0f;
		float unmapTimeMs = 0.0f;
		float copyDataTimeMs = 0.0f;

		std::atomic<uint32_t> accumRegisterCalls{ 0 };
		std::array<std::atomic<uint32_t>, 30> renderModeCalls{};

		void Reset()
		{
			totalTested = 0;
			frameIndex = 0;
			geometryListSize = 0;
			visTestPassed = 0;
			visInsideBounds = 0;
			visInvalidRadius = 0;
			defaultValue = 0;
			culledFrustum = 0;
			culledNoEarlyOut = 0;

			earlyCulledCount.store(0, std::memory_order_relaxed);
			tightBoxCulled.store(0, std::memory_order_relaxed);
			recheckRevived.store(0, std::memory_order_relaxed);
			recheckNoCoverage.store(0, std::memory_order_relaxed);
			recheckViewChanged.store(0, std::memory_order_relaxed);
			recheckUntested.store(0, std::memory_order_relaxed);
			recheckMoved.store(0, std::memory_order_relaxed);

			resourceSetupDurationMS = 0.0f;
			recreateDurationMS = 0.0f;
			gpuCullingTimeMs = 0.0f;
			hiZBuildTimeMs = 0.0f;
			readbackTimeMs = 0.0f;
			copyTimeMs = 0.0f;
			mapTimeMs = 0.0f;
			unmapTimeMs = 0.0f;
			copyDataTimeMs = 0.0f;

			accumRegisterCalls.store(0, std::memory_order_relaxed);
			for (auto& callCount : renderModeCalls) {
				callCount.store(0, std::memory_order_relaxed);
			}
		}
	};
	CullingStats stats;

	struct PendingRecord
	{
		RE::BSGeometry* geometry;
		uint8_t passes;
	};

	struct TestEntry
	{
		DirectX::XMFLOAT4 bounds;
		DirectX::XMFLOAT4 sweep;
	};

	struct SnapshotEntry
	{
		RE::NiPointer<RE::BSGeometry> geometry;
		PassKind pass;
		DirectX::XMFLOAT4 bounds;
	};

	struct OccludedEntry
	{
		RE::NiPointer<RE::BSGeometry> geometry;
		DirectX::XMFLOAT4 bounds;  // as tested
		bool fresh;                // culled by the applied test, not carried over
	};

	struct OcclusionTracker
	{
		ankerl::unordered_dense::map<RE::BSGeometry*, OccludedEntry> occluded;
	};

	struct AsyncReadbackState
	{
		static const int BUFFER_COUNT = 3;  // Triple buffering to handle GPU latency
		ID3D11Buffer* stagingBuffers[BUFFER_COUNT] = {};
		ID3D11Query* completionQueries[BUFFER_COUNT] = {};  // Event queries to detect GPU completion
		D3D11_MAPPED_SUBRESOURCE mappedData[BUFFER_COUNT] = {};
		bool hasPendingRead[BUFFER_COUNT] = {};
		uint32_t pendingFrameIndex[BUFFER_COUNT] = {};
		std::vector<SnapshotEntry> geometrySnapshots[BUFFER_COUNT];  // Geometry tested in each buffer
		uint32_t geometryCount[BUFFER_COUNT] = {};                   // Number of geometry in each buffer
		uint32_t writeIndex = 0;                                     // Next buffer to write GPU results to
		uint32_t readIndex = 0;                                      // Next buffer to try reading from
		uint32_t numPendingReads = 0;                                // Track how many buffers have pending reads
		DirectX::XMFLOAT3 cameraForward[BUFFER_COUNT] = {};
		RE::NiTransform cameraWorld[BUFFER_COUNT] = {};
		bool hasCameraWorld[BUFFER_COUNT] = {};
	};
	AsyncReadbackState readbackState;

	// camera placement of the applied results, the projection changes within a frame
	RE::NiTransform appliedCameraWorld = {};
	bool appliedCameraWorldValid = false;
	std::atomic<uint32_t> testedViewFrame{ UINT32_MAX };
	std::atomic<bool> testedView{ false };

	// Thread-local vector to hold geometry collected by the current worker thread
	inline static thread_local std::vector<PendingRecord> localPendingGeometry;

	// Tracking active thread-local vectors
	std::vector<std::vector<PendingRecord>*> allThreadVectors;
	std::mutex threadVectorsMutex;

	// Shared state for async pipeline
	uint32_t numGeometry = 0;                            // Number of test entries in current batch
	std::vector<SnapshotEntry> pendingGeometrySnapshot;  // Snapshot for current dispatch

	// Geometry batch for GPU culling
	std::vector<RE::NiPointer<RE::BSGeometry>> pendingGeometry;
	std::vector<uint8_t> pendingPasses;
	ankerl::unordered_dense::map<RE::BSGeometry*, size_t> pendingGeometryIndex;
	std::vector<TestEntry> geometryBounds;

	DirectX::XMFLOAT3 lastEyePosition = {};
	DirectX::XMFLOAT3 lastCameraForward = { 0.0f, 1.0f, 0.0f };
	DirectX::XMFLOAT3 currentCameraForward = { 0.0f, 1.0f, 0.0f };
	DirectX::XMFLOAT3 appliedShadowForward = { 0.0f, 1.0f, 0.0f };
	bool hasCameraHistory = false;
	float frameRotation = 0.0f;

	// Occlusion flag bit - uses unused bit 30 in NiAVObject::flags for O(1) lookup
	// This avoids hash set lookups in hot paths (early culling hooks)
	static constexpr uint32_t kOccludedFlag = 1u << 30;
	static constexpr float kCameraCutDistance = 1000.0f;
	static constexpr float kCameraCutAngle = 30.0f;

	OcclusionTracker cameraOcclusion;
	OcclusionTracker shadowOcclusion;

	static void SetOccludedFlag(RE::BSGeometry* geometry, bool occluded);
	void ClearOcclusionState();
	void ClearShadowOcclusionState();
	void ReleaseGeometryReferences();
	void UpdateCameraMotion();
	bool IsReadbackReady(uint32_t bufferIndex);
	void ReleaseReadbackSlot(uint32_t bufferIndex);

	void ExecuteVisibilityTests();
	void ConsolidatePendingGeometry();

	// cpu recheck
	struct ViewBasis
	{
		float worldToCam[4][4]{};
		float unproject[3][3]{};  // inverse of rows 0, 1, 3
		float depthSign = 1.0f;
		RE::NiPoint3 eye;
		RE::NiPoint3 forward;
		RE::NiPoint3 up;
		RE::NiPoint3 right;
		float guardScaleX = 0.0f;
		float guardScaleY = 0.0f;
		float nearPlane = 0.0f;
		float farPlane = 0.0f;
		bool valid = false;
	};

	struct TileSlot
	{
		winrt::com_ptr<ID3D11Texture2D> staging;
		winrt::com_ptr<ID3D11Query> done;
		ViewBasis basis;
		uint32_t countX = 0;
		uint32_t countY = 0;
		uint32_t renderW = 0;
		uint32_t renderH = 0;
		uint32_t tileSize = 0;
		uint32_t frame = 0;
		std::vector<DirectX::XMFLOAT4> actors;
		bool pending = false;
	};

	static constexpr uint32_t kLargeRenderWidth = 2560;  // wider renders use 32 px tiles
	static constexpr uint32_t kCoverageSamples = 2;      // lattice points per cell side
	static constexpr uint32_t kTileSlots = 3;
	static constexpr float kTileSky = 1e29f;
	static constexpr float kMinDistantOccluder = 160.0f;  // nearer tiles may hold the first-person model
	static constexpr float kActorMargin = 32.0f;
	static constexpr float kMaxTileStretch = 1.5f;  // a wider tile spans a gap the camera opened since the readback
	static constexpr uint32_t kMaxTileAge = 8;

	winrt::com_ptr<ID3D11Texture2D> tileDepthTexture;
	winrt::com_ptr<ID3D11UnorderedAccessView> tileDepthUAV;
	std::unique_ptr<ConstantBuffer> tileParamsCB;
	std::array<TileSlot, kTileSlots> tileSlots;
	uint32_t tileWriteIndex = 0;
	uint32_t tileCountX = 0;
	uint32_t tileCountY = 0;
	uint32_t tileRenderW = 0;
	uint32_t tileRenderH = 0;
	uint32_t tileSize = 16;

	std::mutex tileLock;
	std::vector<DirectX::XMFLOAT4> latestTiles;  // near, far, corner, (count + 1) squared
	ViewBasis latestBasis;
	uint32_t latestTileCountX = 0;
	uint32_t latestTileCountY = 0;
	uint32_t latestRenderW = 0;
	uint32_t latestRenderH = 0;
	uint32_t latestTileSize = 16;
	uint32_t latestTileFrame = 0;
	std::vector<DirectX::XMFLOAT4> latestActors;

	std::shared_mutex coverageLock;
	std::atomic<uint32_t> coverageFrame{ UINT32_MAX };
	std::vector<std::vector<float>> coverageMips;
	std::vector<std::vector<float>> distantCoverageMips;  // without tiles on actors or the first-person model
	std::atomic<bool> distantCoverageRequested{ false };
	uint32_t coverageTileFrame = 0;
	std::vector<std::pair<uint32_t, uint32_t>> coverageMipSizes;
	ViewBasis coverageBasis;

	struct TightBox
	{
		const void* rendererData = nullptr;
		const void* rawVertexData = nullptr;
		uint32_t vertexCount = 0;
		RE::NiPoint3 boundCenter;
		float boundRadius = 0.0f;
		RE::NiPoint3 center;
		RE::NiPoint3 extent;
		uint32_t lastUsedFrame = 0;
		uint32_t testFrame = 0;
		uint8_t hiddenFrames = 0;
		bool usable = false;
		bool hidden = false;
	};

	static constexpr uint32_t kTightBoxVerticesPerFrame = 200000;
	static constexpr uint32_t kTightBoxPruneFrames = 600;
	static constexpr uint32_t kTightBoxTestInterval = 4;  // frames between tests of a visible mesh
	static constexpr uint8_t kTightBoxHiddenFrames = 4;   // consecutive hidden frames before a mesh is dropped

	std::mutex tightBoxLock;
	ankerl::unordered_dense::map<const RE::BSGeometry*, TightBox> tightBoxes;
	std::array<std::atomic<uint8_t>, 65536> tightBoxStamps{};  // low byte of the frame a mesh of this hash last tested hidden
	uint32_t tightBoxVertexBudget = 0;

	static bool BuildTightBox(TightBox& a_box, RE::BSTriShape* a_shape);
	void ResetTightBoxes();

	static ViewBasis CaptureBasis(const RE::NiCamera* camera);
	bool EnsureTileResources();
	void ReleaseTileResources();
	void DispatchTileDepth();
	void ReadTileDepth();
	void InvalidateTileDepth();
	void BuildCoverage();
	void MarkActorTiles(std::vector<uint8_t>& a_marks) const;
	bool IsDistantCoverageUsable() const;
	void BuildCoverageMips(const std::vector<float>& lattice, std::vector<std::vector<float>>& mips) const;
	void EnsureCoverage();
	float SampleCoverage(const std::vector<std::vector<float>>& mips, float uMin, float vMin, float uMax, float vMax) const;
	static constexpr int32_t kFineCoverageTexels = 4;
	float SampleCoverageFine(const std::vector<std::vector<float>>& mips, float uMin, float vMin, float uMax, float vMax) const;
	uint32_t RecheckSegment(const RE::NiPoint3& a, const RE::NiPoint3& b, float radius, bool swept) const;
	bool IsTestedView();
	bool HasExactResult(RE::BSGeometry* geometry, uint8_t pass);

	struct HiZSettings
	{
		DirectX::XMFLOAT4 hiZParams;            // 16 (mipCount, conservativeBias, geometryCount, debugMode)
		DirectX::XMFLOAT4 overlaySettings;      // 16 (overlayEnabled, maxObjectsToDraw, unused, unused)
		DirectX::XMFLOAT4 overlayColorToggles;  // 16 (8 bits per toggle: behind|invalid|centerOff|camInside|invalidDepth|nearestOff|visible|occluded)

		DirectX::XMFLOAT3 cameraWorldPos;  // 12
		float pad0 = 0.0f;                 //  4 -> 16

		DirectX::XMFLOAT2 bufferDim;  //  8
		DirectX::XMFLOAT2 guardBand;  //  8 -> 16
	};
	static_assert(sizeof(HiZSettings) % 16 == 0, "HiZSettings must be 16B-sized");
	static_assert(alignof(HiZSettings) <= 16, "HiZSettings alignment should not exceed 16");
};
