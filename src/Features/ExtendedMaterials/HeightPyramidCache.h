#pragma once

#include <atomic>

#include "Buffer.h"

class HeightPyramidCache
{
public:
	static constexpr uint32_t kSliceCount = 512;
	static constexpr uint16_t kFullRangeSlice = 0;
	static constexpr uint32_t kTextureSlot = 24;

	void SetupResources();

	void ClearShaderCache();

	uint16_t Acquire(ID3D11ShaderResourceView* source, uint32_t channel);

	void Bind(ID3D11DeviceContext* context) const;

	bool CanBuild() const;

	struct Registry;

private:
	struct alignas(16) BuildCB
	{
		uint32_t Channel;
		uint32_t Level;
		uint32_t Slice;
		uint32_t Pad;
	};
	STATIC_ASSERT_ALIGNAS_16(BuildCB);

	bool EnsureShaders();
	bool WatchRelease(ID3D11ShaderResourceView* source);
	void Build(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, uint32_t channel, uint16_t slice);

	std::shared_ptr<Registry> registry;
	std::unique_ptr<Texture2D> pyramids;
	std::unique_ptr<Texture2D> scratch;
	std::unique_ptr<ConstantBuffer> buildCB;
	winrt::com_ptr<ID3D11ComputeShader> passCS[3];
	bool shadersFailed = false;
	std::atomic<bool> clearRequested = false;
};
