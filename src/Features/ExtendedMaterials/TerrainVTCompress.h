#pragma once

#include <atomic>
#include <d3d11.h>
#include <future>
#include <memory>

#include "Buffer.h"

class TerrainVTCompress
{
public:
	static constexpr uint32_t kTileTexels = 144;
	static constexpr uint32_t kBlocks = kTileTexels / 4;
	static constexpr uint32_t kSlices = 4;

	void SetupResources();

	void ClearShaderCache();

	bool Failed() const { return failed; }

	bool Poll();

	bool Compress(ID3D11ShaderResourceView* scratch, ID3D11Texture2D* pool, uint32_t tileX, uint32_t tileY);

private:
	void StartCompile();

	std::unique_ptr<Texture2D> blocks;
	std::shared_future<ID3D11DeviceChild*> shader;
	std::atomic<bool> failed = false;
};
