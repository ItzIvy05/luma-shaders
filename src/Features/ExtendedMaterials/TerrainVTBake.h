#pragma once

#include <atomic>
#include <d3d11_1.h>
#include <functional>
#include <future>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "LodTerrain.h"
#include "TerrainVT.h"

class TerrainVTBake
{
public:
	struct TerrainPass
	{
		uint64_t key;
		float minX;
		float minY;
		float maxX;
		float maxY;
	};

	static constexpr uint32_t kStrictMips = 7;
	static constexpr double kQuadUnits = 2048.0;
	static constexpr double kCellUnits = 4096.0;

	void SetupResources();

	void ClearShaderCache();

	bool IsBaking() const { return baking; }

	bool Failed() const { return lodFailed; }

	void ShaderHacks();

	void Bake(TerrainVT& terrainVT, LodTerrain& lodTerrain, const std::vector<TerrainPass>& passes, uint64_t contentKey, const std::function<void(size_t index)>& draw);

private:
	using ShaderFuture = std::shared_future<ID3D11DeviceChild*>;

	ID3D11DeviceChild* GetBakeShader(std::unordered_map<uint32_t, ShaderFuture>& shaders, uint32_t descriptor, const char* profile, const char* entry);

	bool LodShadersReady();

	void TrackLoadedCells(TerrainVT& terrainVT);

	bool PassesCoverPage(const TerrainVT::Page& page, const LodTerrain& lodTerrain, const std::unordered_set<uint32_t>& drawnQuads) const;

	void BeginBake();

	void EndBake();

	void DrawLodBackground(LodTerrain& lodTerrain, const TerrainVT::WorldRect& rect);

	static uint32_t CellKey(int32_t x, int32_t y) { return (static_cast<uint32_t>(x) & 0xFFFF) | (static_cast<uint32_t>(y) << 16); }

	winrt::com_ptr<ID3D11DepthStencilState> depthState;
	winrt::com_ptr<ID3D11RasterizerState> rasterState;
	winrt::com_ptr<ID3D11SamplerState> lodSampler;

	ShaderFuture lodVS;
	ShaderFuture lodPS;
	std::atomic<bool> lodFailed = false;
	std::unordered_map<uint32_t, ShaderFuture> vertexShaders;
	std::unordered_map<uint32_t, ShaderFuture> pixelShaders;

	std::unordered_map<uint32_t, uint8_t> loadedCells;
	uint64_t bakedContentKey = 0;

	TerrainVT* vt = nullptr;
	LodTerrain* lod = nullptr;
	TerrainVT::Page currentPage{};
	bool baking = false;
	bool bakeIncomplete = false;

	winrt::com_ptr<ID3D11DepthStencilState> savedDepthState;
	UINT savedStencilRef = 0;
	winrt::com_ptr<ID3D11Buffer> savedVSConstants;
	winrt::com_ptr<ID3D11Buffer> savedPSConstants;
	winrt::com_ptr<ID3D11ShaderResourceView> savedPSViews[2];
};
