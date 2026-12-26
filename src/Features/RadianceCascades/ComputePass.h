#pragma once

#include "Utils/D3D.h"

/// A compute shader with its views at consecutive slots from 0; they are unbound again at the end of its scope.
template <size_t S, size_t U>
class ComputePass
{
public:
	ComputePass(ID3D11ComputeShader* a_shader, ID3D11ShaderResourceView* const (&a_srvs)[S], ID3D11UnorderedAccessView* const (&a_uavs)[U])
	{
		auto context = globals::d3d::context;
		context->CSSetShader(a_shader, nullptr, 0);
		context->CSSetShaderResources(0, (UINT)S, a_srvs);
		context->CSSetUnorderedAccessViews(0, (UINT)U, a_uavs, nullptr);
	}

	~ComputePass()
	{
		static constexpr ID3D11ShaderResourceView* nullSRVs[S] = {};
		static constexpr ID3D11UnorderedAccessView* nullUAVs[U] = {};
		auto context = globals::d3d::context;
		context->CSSetShaderResources(0, (UINT)S, nullSRVs);
		context->CSSetUnorderedAccessViews(0, (UINT)U, nullUAVs, nullptr);
	}

	ComputePass(const ComputePass&) = delete;
	ComputePass& operator=(const ComputePass&) = delete;

	/** @brief Runs the pass over a number of thread groups. */
	void Dispatch(uint a_x, uint a_y = 1, uint a_z = 1) const { globals::d3d::context->Dispatch(a_x, a_y, a_z); }

	/** @brief Runs the pass over the thread groups an earlier pass left at the start of a buffer. */
	void DispatchIndirect(const Buffer& a_args) const { globals::d3d::context->DispatchIndirect(a_args.resource.get(), 0); }
};

/** @brief Compiles a compute shader; null when that fails. */
inline winrt::com_ptr<ID3D11ComputeShader> CompileComputePass(const wchar_t* a_path, const std::vector<std::pair<const char*, const char*>>& a_defines = {}, const char* a_entry = "main")
{
	winrt::com_ptr<ID3D11ComputeShader> shader;
	shader.attach(reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(a_path, a_defines, "cs_5_0", a_entry)));
	return shader;
}

/** @brief Thread groups that cover a number of threads. */
constexpr uint ThreadGroups(uint a_threads, uint a_groupSize) { return (a_threads + a_groupSize - 1) / a_groupSize; }
