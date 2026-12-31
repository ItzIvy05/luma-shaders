#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include "Buffer.h"

class LodTerrain
{
public:
	static constexpr int32_t kCells = 32;
	static constexpr uint32_t kQuadVertices = 17;
	static constexpr uint32_t kSlotTexels = 2 * kQuadVertices;
	static constexpr uint32_t kLayers = 6;
	static constexpr uint32_t kPaletteSize = 128;
	static constexpr uint32_t kPaletteResolution = 512;
	static constexpr uint32_t kPaletteMips = 10;
	static constexpr uint32_t kPaletteLayers = 2;
	static constexpr uint32_t kDataSlot = 27;
	static constexpr uint32_t kPaletteSlot = 28;
	static constexpr uint32_t kConstantSlot = 13;
	static constexpr uint32_t kCellUploadsPerFrame = 16;
	static constexpr uint32_t kPaletteUploadsPerFrame = 1;
	static constexpr int32_t kRecentreCells = 4;

	~LodTerrain();

	void SetupResources();

	void Update();

	void RequestReset() { resetRequested = true; }

	static RE::TESWorldSpace* CurrentLandWorldSpace();

	void Bind(ID3D11DeviceContext* context, bool vertex = true);

	void BindForBake(ID3D11DeviceContext* context, float2 minimum, float2 minimumFromEye, float side);

	void BindForLodLand(ID3D11DeviceContext* context);

	bool Failed() const { return !cb; }

	bool QuadHidden(int32_t quadX, int32_t quadY) const;

	std::vector<std::pair<int32_t, int32_t>> TakeUploadedCells();

private:
	struct alignas(16) WindowCB
	{
		float4 Window;
		int32_t Cell[4];
		float4 VTBakeRect;
		float4 VTBakeEyeRect;
		float4 CameraPosAdjust;
		float4 SpecPower[kPaletteSize / 4];
		float4 Pbr[kPaletteSize];
		uint32_t HiddenQuads[kCells][4];
	};
	static constexpr uint32_t kHiddenCellsPerWord = 8;
	static_assert(kCells == 4 * kHiddenCellsPerWord, "HiddenQuads packs a row of cells into one uint4");
	STATIC_ASSERT_ALIGNAS_16(WindowCB);

	struct LoadRequest
	{
		uint64_t id;
		int32_t x, y;
	};
	struct ReleaseRequest
	{
		uint64_t id;
	};
	struct ResetRequest
	{
		RE::TESWorldSpace* worldSpace;
	};
	using Request = std::variant<LoadRequest, ReleaseRequest, ResetRequest>;

	struct PaletteJob
	{
		uint32_t slice;
		uint8_t specularExponent;
		float4 pbr;
		std::vector<uint8_t> pixels;
	};
	struct CellJob
	{
		uint64_t id;
		int32_t x, y;
		bool hasLand = false;
		std::vector<uint32_t> vertices;
		std::array<uint32_t, 32> quads{};
	};
	using Job = std::variant<PaletteJob, CellJob>;
	using LayerKey = uint64_t;

	struct LandRecord
	{
		struct Layer
		{
			RE::FormID texture = 0;
			uint16_t order = 0;
			std::array<uint8_t, kQuadVertices * kQuadVertices> weight{};
		};
		struct Quad
		{
			RE::FormID base = 0;
			std::vector<Layer> layers;
		};
		std::array<Quad, 4> quads;
		std::array<uint8_t, 33 * 33 * 3> colors{};
		bool hasColors = false;
		std::array<float, 33 * 33> heights{};
	};

	static constexpr float kNoHeight = -1e38f;

	enum class CellState
	{
		Requested,
		Loaded,
	};
	struct CellEntry
	{
		uint64_t id;
		CellState state;
	};

	void WorkerLoop(std::stop_token stop);
	bool ReadLand(RE::TESWorldSpace* worldSpace, int32_t x, int32_t y, LandRecord& out);
	uint8_t AcquireLayer(RE::FormID landTextureID, std::vector<uint8_t>& acquired);
	void Release(uint64_t id);
	CellJob BuildCell(const LoadRequest& request, const LandRecord& land, std::vector<uint8_t>& acquired);

	void Post(Request request);
	void Upload(PaletteJob& job);
	void Upload(CellJob& job);
	void ClearData();
	void UpdateHiddenQuads();
	void ClearSlot(int32_t x, int32_t y);
	static uint32_t Key(int32_t x, int32_t y) { return (static_cast<uint32_t>(x) & 0xFFFF) | (static_cast<uint32_t>(y) << 16); }

	std::unique_ptr<Texture2D> data;
	std::unique_ptr<Texture2D> palette;
	std::unique_ptr<ConstantBuffer> cb;

	RE::TESWorldSpace* worldSpace = nullptr;
	int32_t corner[2]{};
	bool placed = false;
	bool resetRequested = false;
	uint64_t nextId = 1;
	std::unordered_map<uint32_t, CellEntry> cells;
	std::vector<std::pair<int32_t, int32_t>> uploadedCells;
	WindowCB cbData{};

	std::mutex mutex;
	std::condition_variable_any wake;
	std::deque<Request> requests;
	std::deque<Job> jobs;

	RE::TESWorldSpace* workerWorldSpace = nullptr;
	std::unordered_map<RE::TESFile*, RE::TESFile*> duplicates;
	std::array<uint32_t, kPaletteSize> paletteRefs{};
	std::array<LayerKey, kPaletteSize> paletteOwner{};
	std::unordered_map<LayerKey, uint8_t> paletteSlots;
	std::unordered_set<LayerKey> failedTextures;

	std::unordered_map<uint64_t, std::vector<uint8_t>> cellRefs;

	std::jthread worker;
};
