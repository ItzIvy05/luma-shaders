#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "Utils/AsyncShaderSet.h"
#include "Utils/Game.h"

// C4324: the 16-byte-aligned PerFrame member requires padding in IceCover.
#pragma warning(push)
#pragma warning(disable: 4324)

// frozen lakes and river banks, owned and driven by Snow Cover
struct IceCover
{
private:
	static constexpr uint32_t MAX_LAKES = 16;
	static constexpr uint32_t MAX_STAMPS = 32;
	static constexpr uint32_t MAX_FIRES = 64;
	static constexpr int32_t BREAK_MAP_SIZE = 512;
	static constexpr float BREAK_TEXEL_SIZE = 16.0f;
	static constexpr uint32_t BREAK_MAP_SLOT = 75;
	static constexpr uint32_t DETAIL_SIZE = 1024;
	static constexpr uint32_t DETAIL_SLOT = 107;
	static constexpr uint32_t LAND_CELL_VERTICES = 32;
	// a cell's share of the land map, its far edge is the next cell's first row
	static constexpr uint32_t LAND_BLOCK_TEXELS = 128;
	static constexpr uint32_t LAND_VERTEX_SLOT = 104;
	static constexpr uint32_t MAX_LAND_BLOCKS = 256;
	// four quads of 17 by 17 heights above a base, the base last (TESObjectLAND::LoadedLandData)
	static constexpr uint32_t LAND_CELL_HEIGHTS = 4 * 289 + 1;
	static constexpr uint32_t LAND_KERNELS = 4;
	static constexpr uint32_t MAX_FOOTINGS = 64;
	static constexpr uint32_t MAX_PROBES = MAX_FOOTINGS;
	static constexpr uint32_t PROBE_LATENCY = 3;
	static constexpr uint32_t BAKE_KERNELS = 10;
	static constexpr uint32_t BAKE_UAVS = 5;

public:
	static constexpr uint32_t LAND_SLOT = 108;

	struct Settings
	{
		bool Enabled = true;
		bool Rivers = true;
		float ShoreDepth = 128.0f;
		float RefreezeHours = 6.0f;
		float Opacity = 0.6f;
	};

	struct alignas(16) PerFrame
	{
		uint LakeCount = 0;
		float Hours = 0.0f;
		float RefreezeHours = 1.0f;
		float Opacity = 0.0f;

		int32_t Origin[2]{};
		int32_t LandOrigin[2]{};

		uint LandSize = 0;
		// distant water freezes from the seasonal snow line, the sea never does
		uint FarIce = 0;
		float SeaHeight = 0.0f;
		float IceAltitude = 0.0f;

		// one bit per land map block, set once the block holds the cell the grid has there
		uint ValidBlocks[MAX_LAND_BLOCKS / 32]{};

		float4 LakeBounds[MAX_LAKES]{};
		float4 LakeHeights[MAX_LAKES / 4]{};
		// river shelf depth, below zero a still lake that freezes over
		float4 LakeShelves[MAX_LAKES / 4]{};
		// how far the lake's water reaches above and below its height
		float4 LakeLevels[MAX_LAKES / 4]{};
	};
	static_assert(sizeof(PerFrame) == 48 + MAX_LAND_BLOCKS / 8 + 16 * MAX_LAKES + 12 * MAX_LAKES);

	struct alignas(16) BreakParams
	{
		int32_t Origin[2]{};
		int32_t PreviousOrigin[2]{};

		float Hours = 0.0f;
		float RefreezeHours = 1.0f;
		uint StampCount = 0;
		uint Clear = 0;

		float4 Stamps[MAX_STAMPS]{};
	};
	static_assert(sizeof(BreakParams) == 32 + 16 * MAX_STAMPS);

	struct alignas(16) BakeParams
	{
		uint Step = 0;
		uint Material = 0;
		uint pad[2]{};
	};
	static_assert(sizeof(BakeParams) == 16);

	struct alignas(16) LandParams
	{
		uint CellCount = 0;
		uint Width = 0;
		uint TriangleCount = 0;
		uint VertexCount = 0;

		uint VertexStride = 0;
		float Scale = 1.0f;
		float BoxHeight = 0.0f;
		uint pad = 0;

		// the water mesh's world transform, rows of its rotation
		float4 Rotate[3]{};
		float4 Translate{};
		float4 BoxBounds{};

		// x the slot, yz the cell, w the slots of the cells before it in x and in y
		uint32_t Cells[MAX_LAND_BLOCKS][4]{};
	};
	static_assert(sizeof(LandParams) == 112 + 16 * MAX_LAND_BLOCKS);

	struct alignas(16) ProbeParams
	{
		uint PointCount = 0;
		uint pad[3]{};

		float4 Points[MAX_PROBES]{};
	};
	static_assert(sizeof(ProbeParams) == 16 + 16 * MAX_PROBES);

	Settings settings;

	/** @brief Frozen lakes and break map origin for the water shader, or zeros when nothing is frozen. */
	PerFrame GetCommonBufferData();

	/** @brief Queues a fire hit; it breaks the ice when it lands on a frozen lake, or where its flight crossed one. */
	void QueueFire(const RE::NiPoint3& a_position, const RE::NiPoint3& a_velocity, float a_radius);

	/** @brief Placed water around the player, for snow fading under rivers and ponds. */
	ID3D11ShaderResourceView* GetLandView();

	void SetupResources();
	/** @brief Updates the break map and binds the ice textures for the water pass. */
	void Prepass();
	void PostPostLoad();
	/** @brief Loads the ice art at the main menu, so no frame in game waits on it. */
	void DataLoaded();
	/** @brief Holes are not saved, so a load starts with whole ice. */
	void GameLoaded();
	void ClearShaderCache();

	void DrawSettings();
	void LoadSettings(const json& a_json);
	void SaveSettings(json& o_json);
	void RestoreDefaultSettings();

	std::atomic<bool> gathering{ false };
	std::atomic<bool> landDirty{ true };

private:
	struct Hooks;

	struct Lake
	{
		float4 bounds;
		float height = 0.0f;
		float distanceSq = 0.0f;
		float shelf = -1.0f;
		float level = 0.0f;
		// still frozen at the height of summer, a snowy region whose ice never breaks
		bool permanent = false;
	};

	// flat placed water, cell water is already known to the shaders
	struct WaterBox
	{
		float4 bounds;
		float height = 0.0f;
		float level = 0.0f;

		bool operator==(const WaterBox&) const = default;
	};

	// a placed water object and the flat boxes its multibounds gave, its triangles trace the water the snow fades under
	struct WaterMesh
	{
		RE::NiPointer<RE::BSTriShape> shape;
		size_t firstBox = 0;
		size_t boxCount = 0;
	};

	// a placed water object as the land map traced it, with the transform its cells were built with
	struct LandMesh
	{
		RE::NiPointer<RE::BSTriShape> shape;
		float4 bounds;
		RE::NiTransform world;
		// gpu copies of the engine's vertex and index buffers, made the first time it is traced
		std::unique_ptr<Buffer> vertices;
		std::unique_ptr<Buffer> indices;
		uint32_t vertexCount = 0;
		uint32_t triangleCount = 0;
		uint32_t vertexStride = 0;
		// the boxes its multibounds gave, traced where the engine holds no buffers for it
		std::vector<WaterBox> boxes;
	};

	// a cell's heights as the engine stores them, copied when its land loads
	struct LandUpload
	{
		uint32_t slot = 0;
		std::array<float, LAND_CELL_HEIGHTS> heights{};
	};

	// where an actor was probed and what the ice there showed
	struct Footing
	{
		RE::FormID actor = 0;
		float x = 0.0f;
		float y = 0.0f;
		float height = 0.0f;
		bool solid = false;
		// run time in ms when it was probed
		uint32_t time = 0;
	};

	// zero velocity for a blast that starts where it is
	struct Fire
	{
		RE::NiPoint3 position;
		RE::NiPoint3 velocity;
		float radius = 0.0f;
	};

	struct ProbeFrame
	{
		std::vector<Footing> footings;
		bool pending = false;
	};

	// a box of ice under an actor standing on whole ice, the shape outlives the body that uses it
	struct Floor
	{
		RE::NiPointer<RE::bhkShape> shape;
		RE::NiPointer<RE::bhkRigidBody> body;
	};

	void UpdateFrame();
	void PruneCells(const RE::Calendar& a_calendar);
	void GatherLakes(RE::TESWaterSystem& a_waterSystem, const RE::NiPoint3& a_eye, bool a_freeze);
	void AddLake(const WaterBox& a_box, const RE::NiPoint3& a_eye, bool a_river, float a_snow, float a_summer);
	bool IsOnIce(const Lake& a_lake, float a_x, float a_y, float a_shelfScale) const;
	void UpdateLand();
	void ResetLand(RE::TESWorldSpace* a_worldSpace);
	void AssignSlots();
	void UpdateLandMeshes();
	void CheckLandCells();
	uint32_t LandSlot(int32_t a_x, int32_t a_y) const;
	void MarkCell(int32_t a_x, int32_t a_y);
	void MarkCellsAround(int32_t a_x, int32_t a_y);
	void MarkCellsUnder(const float4& a_bounds);
	void QueueCells();
	std::array<uint32_t, 4> MakeLandBuild(uint32_t a_x, uint32_t a_y) const;
	void UploadLand();
	bool CopyMesh(LandMesh& a_mesh);
	void TraceMesh(LandMesh& a_mesh, LandParams& a_params, const std::vector<std::array<uint32_t, 4>>& a_builds);
	ID3D11ShaderResourceView* GetLandVertexView() const;
	void GatherActors(const RE::NiPoint3& a_eye);
	void AddActor(RE::Actor* a_actor, const RE::NiPoint3& a_eye);
	void DrainFires();
	const Lake* FindLake(float a_x, float a_y, float a_z) const;
	RE::NiPoint3 GetFireHit(const Fire& a_fire) const;
	void AddFooting(const RE::Actor& a_actor, const Lake& a_lake, const RE::NiPoint3& a_position);
	void AddStamp(float a_x, float a_y, float a_radius, float a_strength);
	void Crack(const RE::NiPoint3& a_position);
	void UpdateBreakMap();
	void DispatchProbes();
	void RunProbes(ID3D11ComputeShader* a_shader, ID3D11Buffer* a_staging);
	void ReadProbes();
	void ClearFootings();
	void QueueFloors();
	void UpdateFloors();
	void RemoveFloor(RE::FormID a_actor);
	void BindTextures();
	bool LoadTextures();
	void UpdateShaders();
	void StartBake();
	void Bake();
	ID3D11ComputeShader* GetBreakCS();
	ID3D11ComputeShader* GetProbeCS();

	PerFrame perFrame{};
	Util::FrameChecker frame;
	float lastHour = -1.0f;
	// outside the peak winter months ice away from the snowy regions is too thin to stand on
	bool peakWinter = false;
	bool clearBreakMap = true;
	bool texturesLoaded = false;
	bool baked = false;
	bool bakeFailed = false;
	uint32_t materialSet = 0;
	RE::TESWorldSpace* lastWorldSpace = nullptr;
	int32_t previousOrigin[2]{};
	std::vector<Lake> lakes;
	std::vector<float4> stamps;
	std::unordered_map<uint64_t, float> brokenCells;
	uint32_t cracksThisFrame = 0;
	uint32_t lastLakeCrack = 0;
	std::vector<Fire> fires;
	std::mutex fireLock;
	std::unique_ptr<Texture2D> breakMap;
	std::unique_ptr<Texture2D> detailMap;
	// the placed water every 32 units, stored wrapped around the world so it never moves with the grid
	std::unique_ptr<Texture2D> landMap;
	// every land vertex with its height in x and slope in yz, wrapped the same way
	std::unique_ptr<Texture2D> landVertexMap;
	std::vector<WaterBox> waterBoxes;
	std::vector<WaterMesh> waterMeshes;
	std::vector<LandMesh> landMeshes;
	Util::ExteriorGrid landGrid{};
	RE::TESWorldSpace* landWorldSpace = nullptr;
	// per map block: the cell it holds, the land data last read there, whether it needs a new build
	std::vector<std::array<int32_t, 2>> slotCells;
	std::vector<const void*> landCells;
	std::vector<uint8_t> dirtyCells;
	bool cellsDirty = false;
	// heights that came in and blocks to build, both on the gpu at the next prepass
	std::vector<LandUpload> landUploads;
	std::vector<std::array<uint32_t, 4>> landBuilds;
	// every loaded cell's heights, one slot to a map block
	std::unique_ptr<Buffer> landHeights;
	std::unique_ptr<ConstantBuffer> landParams;
	std::array<winrt::com_ptr<ID3D11ComputeShader>, LAND_KERNELS> landKernels;
	std::unique_ptr<ConstantBuffer> breakParams;
	// compiled on the shader cache's pool, nothing waits on them in a frame
	Util::AsyncShaderSet shaders;
	bool shadersQueued = false;
	std::array<winrt::com_ptr<ID3D11ComputeShader>, BAKE_KERNELS> bakeKernels;
	// the bake runs one dispatch a frame, its scratch lives until the last one
	uint32_t bakePass = 0;
	std::array<std::unique_ptr<Texture2D>, 3> bakeScratch;
	std::unique_ptr<Buffer> bakeSums;
	std::unique_ptr<ConstantBuffer> bakeParams;
	std::array<ID3D11UnorderedAccessView*, BAKE_UAVS> bakeUavs{};
	winrt::com_ptr<ID3D11ComputeShader> breakCS;
	std::array<RE::NiPointer<RE::NiSourceTexture>, 4> textures;
	std::vector<Footing> footings;
	std::vector<float4> probePoints;
	std::unique_ptr<ConstantBuffer> probeParams;
	std::unique_ptr<Buffer> probeBuffer;
	std::array<winrt::com_ptr<ID3D11Buffer>, PROBE_LATENCY> probeStaging;
	std::array<ProbeFrame, PROBE_LATENCY> probeFrames;
	uint32_t probeWrite = 0;
	winrt::com_ptr<ID3D11ComputeShader> probeCS;
	// the newest read back, the floors follow it on the main thread
	std::unordered_map<RE::FormID, Footing> held;
	std::shared_mutex heldLock;
	// main thread only
	std::unordered_map<RE::FormID, Floor> floors;
	std::atomic<bool> floorQueued{ false };
	std::atomic<bool> hasFloors{ false };
};

#pragma warning(pop)
