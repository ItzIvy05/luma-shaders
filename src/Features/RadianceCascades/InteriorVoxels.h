#pragma once

#include "Buffer.h"
#include "Features/LightLimitFix.h"
#include "Features/RadianceCascades/BrickWindow.h"

// C4324: Slot holds the 16-byte-aligned LightData, which pads it.
#pragma warning(push)
#pragma warning(disable: 4324)

/// An interior cell's static meshes as sparse voxel bricks, lit and gathered every frame. Sizes mirror Voxels.hlsli.
class InteriorVoxels :
	public RE::BSTEventSink<RE::TESOpenCloseEvent>,
	public RE::BSTEventSink<RE::TESCellFullyLoadedEvent>
{
public:
	static constexpr float kVoxelSize = 16.0f;
	static constexpr float kBrickSize = kVoxelSize * 8;
	static constexpr float kBlockSize = kBrickSize * BrickWindow::kBlockBricks;
	static constexpr uint kBrickCells = 64;
	static constexpr uint kCellFaces = 6;
	static constexpr uint kCellSides = 2;
	static constexpr uint kMaxBricks = 16384;
	static constexpr uint kMaxLights = 1024;
	static constexpr uint kBrickLights = 32;
	static constexpr uint kVisibilityWords = 4;
	static constexpr uint kMipWords = 9;
	static constexpr uint kSlotBits = 11;
	static constexpr uint kMaxTextures = 4096;
	static constexpr uint kNoTexture = 0xFFFFFFFFu;

	void SetupResources();
	void CompileShaders();
	bool ShadersReady() const;
	void RegisterEvents();

	/// How much of a pixel's light the grid carries: saturate(centre - distance * fade). It grows once a grid is built, and ends where a grid smaller than the cell does.
	struct Cover
	{
		float centre = 0.0f;
		float fade = 0.0f;
	};

	/** @brief Builds the cell's grid once its references are loaded, then keeps it current; true while there is one. a_follow lets it move after the camera. */
	bool Update(RE::TESObjectCELL* a_cell, bool a_follow);
	/** @brief Traces the lights that are new or moved, then lights every surface cell, with last frame's gathered light. */
	void Relight(float a_multiBounce, bool a_sunOn);
	/** @brief Gathers the light arriving at every surface side from the cells as last lit. */
	void Gather();
	/** @brief Forgets the grid and frees its buffers. */
	void Reset();

	/** @brief Whether half rate should run both steps this frame: the grid changed, or the engine drew a shadow map a light waits for. */
	bool NeedsFullUpdate() const;
	/** @brief Whether this cell cannot have a grid. */
	bool Failed() const { return failed; }
	/** @brief None once the camera has left the grid, as the next update begins another. */
	Cover GetCover() const { return CameraLeft() ? Cover{} : cover; }
	ID3D11Buffer* CB() const { return voxelCB->CB(); }
	/** @brief The brick map, the cells, their light per face and what each side gathered, as CascadeCS reads them. */
	std::array<ID3D11ShaderResourceView*, 4> CascadeSRVs() const;

	RE::BSEventNotifyControl ProcessEvent(const RE::TESOpenCloseEvent* a_event, RE::BSTEventSource<RE::TESOpenCloseEvent>* a_source) override;
	RE::BSEventNotifyControl ProcessEvent(const RE::TESCellFullyLoadedEvent* a_event, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>* a_source) override;

	struct LightStat
	{
		uint slot = 0;
		float radius = 0.0f;
		float fade = 0.0f;
		float distance = 0.0f;
		float height = 0.0f;
		bool shadow = false;
		bool spot = false;
		uint reach = 0;
		uint visible = 0;
		uint lit = 0;
	};

	struct Stats
	{
		uint grid[3] = { 0, 0, 0 };
		float origin[3] = { 0.0f, 0.0f, 0.0f };
		uint cell[3] = { 0, 0, 0 };
		float reach = 0.0f;  // of the grid round the camera, 0 where it holds the whole cell
		uint bricks = 0;
		uint brickCap = 0;
		uint surfaceCells = 0;
		uint defaultAlbedo = 0;
		uint unlitCells = 0;
		uint claimFails = 0;
		uint meshes = 0;
		uint triangles = 0;
		uint pendingTextures = 0;
		uint taken = 0;
		uint hidden = 0;
		uint outside = 0;
		uint dropped = 0;
		std::vector<LightStat> lights;
	};

	/** @brief Has the next relight count its cells and lights; the debug section asks every frame it is open. */
	void RequestStats() { statsWanted = true; }
	const Stats& GetStats() const { return stats; }

private:
	static constexpr uint kStatSlots = 8;  // Voxels.hlsli kStat*: four totals, then reach, visible and lit cells per slot
	static constexpr uint kStatCount = kStatSlots + 3 * kMaxLights;
	static constexpr uint kStatTotals = 4;
	static constexpr uint kStatStaging = 3;

	struct alignas(16) VoxelCB
	{
		float GridOrigin[3];
		uint Stage;
		uint GridDims[3];
		uint BrickCap;
		uint InstanceCount;
		uint TriangleCount;
		uint GroupsX;
		uint LightCount;
		uint JobCount;
		uint CellCount;
		float Albedo;
		float BounceScale;
		uint TextureIndex;
		uint TextureFlags;
		uint HitPass;
		uint Stats;
		uint RegionMin[3];
		uint CutSides;
		uint RegionMax[3];
		uint RegionBuild;
		float SunDirection[3];
		uint SunOn;
		float SunWindowRows[12][4];
		uint SunWindows;
		uint pad[3];
	};
	static_assert(sizeof(VoxelCB) == 336, "VoxelCB must match RCVoxels");

	struct Mesh
	{
		uint vertexOffset;
		uint indexOffset;
		uint stride;
		uint flags;
	};
	static_assert(sizeof(Mesh) == 16);

	struct Instance
	{
		float rows[3][4];
		uint mesh;
		uint triangleStart;
		uint flags;
		uint surface;
	};
	static_assert(sizeof(Instance) == 64);

	/// A mesh's buffers in the engine, to copy from.
	struct Source
	{
		ID3D11Buffer* vertexBuffer;
		ID3D11Buffer* indexBuffer;
		uint vertexBytes;
		uint indexBytes;
		uint triangleCount;
	};

	/// What a collected mesh is drawn with.
	struct Surface
	{
		RE::NiPointer<RE::BSShaderProperty> property;
		uint alphaRef = 0;  // 0 without an alpha test
		bool pbr = false;
		bool window = false;  // its glow takes Interior Sun's multiplier
	};

	/// LightCone in InteriorLightCS.hlsl.
	struct Cone
	{
		float forward[4];
		float right[4];
		float up[4];
	};
	static_assert(sizeof(Cone) == 48);

	/// A mesh's emit colour, and its glow map's index into textureAlbedo.
	struct Emit
	{
		float color[3] = {};
		uint glow = kNoTexture;
		bool operator==(const Emit&) const = default;
	};
	static_assert(sizeof(Emit) == 16);

	static constexpr uint kNoMap = 0xFFFFFFFFu;

	/// A light's place in the gpu tables; the key changes whenever the slot passes to another light.
	struct Slot
	{
		RE::BSLight* light = nullptr;
		LightLimitFix::LightData data{};
		Cone cone{};
		RE::NiPoint3 traced{};
		float tracedRadius = 0.0f;
		uint generation = 0;
		uint key = 0;
		uint missed = 0;
		uint mapSlice = kNoMap;
		float mapBias = 0.0f;
		REX::W32::XMFLOAT4X4 mapTransform{};
		bool seen = false;
		bool shadow = false;
		bool mapTraced = false;
		bool retracePending = false;
		bool slabPending = false;  // the bricks the grid last moved onto only
	};

	/// A light whose visibility is traced, as InteriorVisibilityCS.hlsl reads it.
	struct Job
	{
		uint slot;
		uint key;
		uint groupStart;
		uint brickMin;
		uint brickDims;
		uint mapSlice;
		float mapBias;
		float radius;
		REX::W32::XMFLOAT4X4 mapTransform;
	};
	static_assert(sizeof(Job) == 96);

	/// Where a reference was when the cell was collected.
	struct Placed
	{
		RE::FormID id;
		RE::NiBound bound;
	};

	/// A mesh still drawn with the engine's placeholder texture.
	struct PendingTexture
	{
		Surface surface;
		const RE::NiSourceTexture* current;
		uint instance;
	};

	/// A mesh whose glow can change.
	struct Emitter
	{
		Surface surface;
		uint instance;
	};

	struct Collection
	{
		std::unordered_map<const void*, uint> meshIndex;
		std::vector<Source> sources;
		std::vector<Mesh> meshes;
		std::vector<Instance> instances;
		std::vector<Surface> surfaces;  // per instance
		uint vertexBytes = 0;
		uint indexBytes = 0;
		uint triangleCount = 0;
		RE::NiPoint3 boundsMin{ FLT_MAX, FLT_MAX, FLT_MAX };
		RE::NiPoint3 boundsMax{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
		std::vector<std::pair<RE::ObjectRefHandle, RE::NiBound>> doors;
		std::vector<Placed> placed;  // while collecting the whole cell
		bool region = false;         // only geometry overlapping regionMin to regionMax
		RE::NiPoint3 regionMin{};
		RE::NiPoint3 regionMax{};
		eastl::unique_ptr<Buffer> vertexData = nullptr;
		eastl::unique_ptr<Buffer> indexData = nullptr;
		eastl::unique_ptr<Buffer> meshTable = nullptr;
		eastl::unique_ptr<Buffer> instanceTable = nullptr;
	};

	/// A door or lid that sent an open or close event, until it stops.
	struct DoorWatch
	{
		RE::ObjectRefHandle handle;
		RE::NiBound last{};
		uint still = 0;
	};

	/// The build waits for the gpu to count the bricks, so that the grid's buffers fit them.
	enum class GridStage
	{
		kEmpty,
		kCounting,
		kBuilt
	};

	/// What the gather's cones hit stays the same until the grid changes: counted, written down, and from then on only summed.
	enum class HitStage
	{
		kCount,
		kCounted,
		kWrite,
		kReady,
		kOff  // no room for them: the cones are walked every time
	};

	/// Everything sized by the cell.
	struct Grid
	{
		eastl::unique_ptr<Texture3D> brickMap = nullptr;
		eastl::unique_ptr<Texture3D> nextMap = nullptr;  // where the grid moves the map to
		eastl::unique_ptr<Buffer> cellInfo = nullptr;
		eastl::unique_ptr<Buffer> cellInstance = nullptr;
		eastl::unique_ptr<Buffer> cellTint = nullptr;
		eastl::unique_ptr<Buffer> cellAlbedo = nullptr;
		eastl::unique_ptr<Buffer> cellVisibility = nullptr;
		eastl::unique_ptr<Buffer> cellSun = nullptr;
		eastl::unique_ptr<Buffer> cellBounce = nullptr;
		eastl::unique_ptr<Buffer> cellSpread = nullptr;
		eastl::unique_ptr<Buffer> radiance = nullptr;
		eastl::unique_ptr<Buffer> brickLights = nullptr;
		eastl::unique_ptr<Buffer> brickMip = nullptr;
		eastl::unique_ptr<Buffer> sides = nullptr;
		eastl::unique_ptr<Buffer> links = nullptr;
		eastl::unique_ptr<Buffer> hitSpans = nullptr;
		eastl::unique_ptr<Buffer> hits = nullptr;
		eastl::unique_ptr<Buffer> instanceTexture = nullptr;
		eastl::unique_ptr<Buffer> instanceEmit = nullptr;
	};

	static bool IsVoxelSource(RE::TESObjectREFR* a_ref);
	static bool InRegion(const RE::NiBound& a_bound, const Collection& a_collection);
	static bool IsHidden(RE::NiAVObject* a_object, RE::NiAVObject* a_root);
	static RE::BSVisit::BSVisitControl CollectGeometry(RE::BSGeometry* a_geometry, RE::NiAVObject* a_root, Collection& a_collection);
	static RE::BSContainer::ForEachResult CollectReference(RE::TESObjectREFR* a_ref, Collection& a_collection);
	static void Upload(Collection& a_collection);
	static const RE::NiSourceTexture* DiffuseOf(const Surface& a_surface);
	static bool TextureReady(const RE::NiSourceTexture* a_texture);

	void Dispatch(uint a_stage, uint a_groups);
	void Voxelize(const Collection& a_collection, std::initializer_list<uint> a_stages);
	void StartGrid(RE::TESObjectCELL* a_cell);
	void CountBricks();
	void FinishGrid(const uint* a_bits);
	void PlaceGrid();
	eastl::unique_ptr<Texture3D> MakeBrickMap() const;
	static RE::NiPoint3 Camera();
	BrickWindow::Point CameraBlocks() const;
	/// How far from the camera a grid smaller than the cell holds everything.
	float Reach() const { return window.Reach(CameraBlocks()) * kBlockSize; }
	/// Whether the camera went where the grid cannot follow it.
	bool CameraLeft() const;
	void FollowCamera(RE::TESObjectCELL* a_cell);
	void Slide(RE::TESObjectCELL* a_cell, const BrickWindow::Step& a_step);
	void RebuildDoor(RE::TESObjectCELL* a_cell, const RE::NiPoint3& a_min, const RE::NiPoint3& a_max);
	Collection RegionCollection() const;
	/// Where a brick starts in the world.
	RE::NiPoint3 CornerOf(const uint (&a_brick)[3]) const;
	/// 0 inside the grid.
	float DistanceSquaredToGrid(const RE::NiPoint3& a_point) const;
	void BuildRegion(Collection& a_collection, bool a_new);
	void TakeSurfaces(Collection& a_collection);
	uint TextureIndex(const RE::NiSourceTexture* a_texture, bool a_pbr, bool a_glow = false, uint a_alphaRef = 0);
	Emit EmissionOf(const Surface& a_surface);
	void RefreshEmission();
	void ResolveAlbedo();
	void CheckPendingTextures();
	void WatchDoors(RE::TESObjectCELL* a_cell);
	bool SettleDoor(RE::TESObjectCELL* a_cell, DoorWatch& a_watch);
	void TakeLights();
	void TakeLight(RE::BSLight* a_light, bool a_shadow);
	std::vector<Job> QueueTraces(uint& a_groups);
	bool TraceLight(uint a_slot, std::vector<Job>& a_jobs, uint& a_groups);
	void TakeShadowMap(RE::BSShadowLight* a_light, Slot& a_slot) const;
	void QueueJob(uint a_slot, bool a_slab, std::vector<Job>& a_jobs, uint& a_groups) const;
	void UploadLights();
	void TraceSun(bool a_on);
	void FindSunWindows(ID3D11ShaderResourceView* (&a_maps)[3]);
	void ListSides();
	void MakeHits();
	void CopyStats();
	void ReadStats();

	eastl::unique_ptr<ConstantBuffer> voxelCB = nullptr;
	eastl::unique_ptr<StructuredBuffer> lights = nullptr;
	eastl::unique_ptr<StructuredBuffer> slotKeys = nullptr;
	eastl::unique_ptr<StructuredBuffer> cones = nullptr;
	eastl::unique_ptr<StructuredBuffer> jobs = nullptr;
	eastl::unique_ptr<Buffer> textureAlbedo = nullptr;
	eastl::unique_ptr<Buffer> brickCoords = nullptr;
	eastl::unique_ptr<Buffer> brickFree = nullptr;
	eastl::unique_ptr<Buffer> brickArgs = nullptr;
	eastl::unique_ptr<Buffer> sideArgs = nullptr;
	eastl::unique_ptr<Buffer> hitWords = nullptr;
	eastl::unique_ptr<Buffer> statsFrame = nullptr;
	eastl::unique_ptr<Buffer> statsTotal = nullptr;
	winrt::com_ptr<ID3D11Buffer> bitsStaging;  // the cell's bricks while they are counted
	winrt::com_ptr<ID3D11Buffer> hitStaging;
	Grid grid;

	winrt::com_ptr<ID3D11ComputeShader> voxelizeCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> slideCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> textureCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> albedoCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> visibilityCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> sunCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> lightCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> mipCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> collectCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> sideArgsCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> linksCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> conesCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> hitsCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> spreadCS = nullptr;

	VoxelCB cb{};
	const RE::TESObjectCELL* gridCell = nullptr;
	GridStage gridStage = GridStage::kEmpty;
	HitStage hitStage = HitStage::kCount;
	bool failed = false;
	bool sidesDirty = true;  // the cones no longer hit what they did
	bool bothDue = true;     // and the next frame lights and gathers, instead of taking turns
	bool sunDirty = true;
	bool conesDirty = false;
	RE::NiPoint3 sunTraced{};
	Collection collected;  // kept from the count to the fill
	BrickWindow window;
	BrickWindow::Blocks cellBlocks{};
	RE::NiPoint3 cellCorner{};
	RE::NiPoint3 countedFrom{};  // the camera as the bricks were counted
	bool countedAll = true;      // or, in a cell too long for that, only those round it
	std::vector<Placed> placed;  // while the grid is smaller than the cell
	uint slabMin[3] = {};        // the bricks the grid last moved onto
	uint slabMax[3] = {};
	float share = 0.0f;  // of the grid's light, growing after the build
	Cover cover{};

	std::array<Slot, kMaxLights> slots{};
	uint slotCount = 0;  // slots past this one are free
	uint traceFrom = 0;  // the first light that had to wait
	uint shadowSlices = 0;
	std::unordered_map<const RE::BSLight*, uint> slotOf;

	std::unordered_map<std::uintptr_t, uint> textureIndex;
	std::unordered_map<const RE::BSShaderProperty*, uint> surfaceRows;  // a mesh's row in the tables the cells name it by
	std::vector<uint> instanceTextures;
	std::vector<Emit> emits;
	std::vector<PendingTexture> pending;
	std::vector<Emitter> emitters;

	std::vector<DoorWatch> watched;
	std::unordered_map<RE::ObjectRefHandle::native_handle_type, RE::NiBound> doorBounds;  // each door's bound as last voxelised
	std::mutex doorLock;
	std::vector<RE::ObjectRefHandle> doorEvents;
	std::atomic<bool> watchingDoors = false;
	std::atomic<const RE::TESObjectCELL*> loadedCell = nullptr;

	std::array<winrt::com_ptr<ID3D11Buffer>, kStatStaging> statsStaging;
	std::array<Stats, kStatStaging> statsSnapshot{};
	std::array<uint, kStatStaging> statsCopyIndex{};
	std::array<bool, kStatStaging> statsPending{};
	Stats stats{};
	uint statsNext = 0;
	uint statsCopies = 0;
	uint statsShown = 0;
	bool statsWanted = false;
	uint meshTotal = 0;
	uint triangleTotal = 0;
	uint takenCount = 0;
	uint hiddenCount = 0;
	uint outsideCount = 0;
	uint droppedCount = 0;
};

#pragma warning(pop)
