#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <d3d11_1.h>
#include <functional>
#include <future>
#include <memory>
#include <unordered_map>
#include <vector>

#include "Buffer.h"
#include "TerrainVTCompress.h"

class TerrainVT
{
public:
	static constexpr uint32_t kMips = 12;
	static constexpr uint32_t kPageTexels = 128;
	static constexpr uint32_t kBorder = 8;
	static constexpr uint32_t kTileTexels = kPageTexels + 2 * kBorder;
	static_assert(kTileTexels == TerrainVTCompress::kTileTexels);
	static constexpr uint32_t kTilesX = 64;
	static constexpr uint32_t kTilesY = 64;
	static constexpr uint32_t kTableSize = 64;
	static constexpr uint32_t kSlices = TerrainVTCompress::kSlices;
	static constexpr double kTexel0 = 0.125;
	static constexpr uint32_t kBakesPerFrame = 16;
	static constexpr uint32_t kBacklogPerBake = 16;
	static constexpr uint32_t kMaxBakesPerFrame = 24;
	static constexpr uint32_t kEvictAge = 16;
	static constexpr uint32_t kPageTableSlot = 23;
	static constexpr uint32_t kPoolSlot = 105;
	static constexpr uint32_t kSamplerSlot = 7;
	static constexpr uint32_t kFeedbackDownscale = 8;

	static constexpr uint32_t kHeaderUints = 4;
	static constexpr uint32_t kBitmapUints = kTableSize * kTableSize / 32;
	static constexpr uint32_t kOriginsOffset = kHeaderUints + kMips * kBitmapUints;
	static constexpr uint32_t kRequestUints = kOriginsOffset + kMips * 2;

	struct WorldRect
	{
		double minX;
		double minY;
		double maxX;
		double maxY;
	};

	struct Page
	{
		uint32_t mip;
		int32_t x;
		int32_t y;
		uint32_t tileX;
		uint32_t tileY;

		double Side() const { return static_cast<double>(kPageTexels) * kTexel0 * static_cast<double>(1u << mip); }
		double Texel() const { return kTexel0 * static_cast<double>(1u << mip); }
		WorldRect Rect() const
		{
			const double side = Side();
			return { x * side, y * side, (x + 1) * side, (y + 1) * side };
		}
		WorldRect RectWithBorder() const
		{
			const double side = Side(), border = kBorder * Texel();
			return { x * side - border, y * side - border, (x + 1) * side + border, (y + 1) * side + border };
		}
	};

	void SetupResources();

	void ClearShaderCache();

	bool Enabled() const { return enabled && !shaderFailed && !compress.Failed(); }

	void Update();

	void DispatchFeedback(ID3D11ShaderResourceView* depth);

	std::vector<Page> TakeBakes(const std::function<bool(const Page&)>& bakeable);

	WorldRect BeginPage(const Page& page);

	void FinishPage(const Page& page, bool complete = true);

	bool Published(const Page& page);

	void EndBakes();

	void InvalidateWorldRect(float minX, float minY, float maxX, float maxY);

	void InvalidateAll();

	void Bind(ID3D11DeviceContext* context);

	struct Counters
	{
		uint32_t frames = 0, readbacks = 0, requested = 0, taken = 0, allocFailed = 0, lruEvicted = 0, rectEvicted = 0, allEvicted = 0, entriesCleared = 0, finished = 0, incomplete = 0, skipped = 0, cellChanges = 0, lodUploads = 0;
		uint32_t pending = 0, tilesUsed = 0, tilesReady = 0;
		std::array<uint32_t, 12> requestedPerMip{};
	} counters, shown;

private:
	struct Tile
	{
		Page page{};
		bool used = false;
		bool ready = false;
		uint32_t lastRequested = 0;
	};

	using ShaderFuture = std::shared_future<ID3D11DeviceChild*>;

	static uint64_t Key(uint32_t mip, int32_t x, int32_t y);
	static uint32_t Entry(const Page& page);
	uint32_t* TableEntry(const Page& page);

	bool FeedbackShaderReady();

	void ReadbackFeedback();

	void Evict(uint32_t tileIndex);

	int32_t AllocateTile();

	void UploadPageTable();

	std::unique_ptr<Texture2D> pageTable;
	std::unique_ptr<Texture2D> pool;
	std::unique_ptr<Texture2D> scratch;
	winrt::com_ptr<ID3D11RenderTargetView> scratchRTV[kSlices];
	TerrainVTCompress compress;
	std::unique_ptr<Buffer> requestBuffer;
	std::unique_ptr<Buffer> readback[3];
	winrt::com_ptr<ID3D11SamplerState> sampler;
	winrt::com_ptr<ID3D11DeviceContext1> context1;
	ShaderFuture feedbackCS;
	bool enabled = false;
	std::atomic<bool> shaderFailed = false;

	std::array<uint32_t, kTableSize * kTableSize * kMips> cpuTable{};
	uint32_t dirtyMips = 0;

	std::vector<Tile> tiles;
	std::unordered_map<uint64_t, uint32_t> resident;
	std::vector<Page> pending;
	uint32_t readbackSerial = 0;

	struct ReadbackSlot
	{
		bool submitted = false;
		uint32_t frame = 0;
	};
	ReadbackSlot slots[3];

	RE::TESWorldSpace* lastWorldSpace = nullptr;
	std::chrono::steady_clock::time_point lastCountersLog{};
};
