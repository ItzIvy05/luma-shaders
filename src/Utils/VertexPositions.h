#pragma once

#include <DirectXPackedVector.h>

namespace Util
{
	/** @brief Reads model-space positions from the CPU copy of a mesh's vertex buffer. */
	struct VertexPositions
	{
		const uint8_t* data = nullptr;
		size_t stride = 0;
		bool fullPrecision = false;

		explicit VertexPositions(const RE::BSGraphics::TriShape& a_shape)
		{
			using Vertex = RE::BSGraphics::Vertex;
			const auto& desc = a_shape.vertexDesc;
			stride = (std::bit_cast<uint64_t>(desc) & 0xF) * sizeof(uint32_t);
			// SSE meshes store float3 positions without VF_FULLPREC, so the next attribute's offset decides
			const uint32_t uvOffset = desc.HasFlag(Vertex::VF_UV) ? desc.GetAttributeOffset(Vertex::VA_TEXCOORD0) : 0;
			fullPrecision = uvOffset ? uvOffset >= 4 * sizeof(float) : desc.HasFlag(Vertex::VF_FULLPREC) || stride >= 4 * sizeof(float);
			if (stride >= (fullPrecision ? 3 * sizeof(float) : 3 * sizeof(uint16_t)))
				data = a_shape.rawVertexData;
		}

		explicit operator bool() const { return data != nullptr; }

		RE::NiPoint3 operator[](size_t a_index) const
		{
			const auto* vertex = data + a_index * stride;
			if (fullPrecision) {
				RE::NiPoint3 p;
				std::memcpy(&p.x, vertex, 3 * sizeof(float));
				return p;
			}
			uint16_t halves[3];
			std::memcpy(halves, vertex, sizeof(halves));
			using DirectX::PackedVector::XMConvertHalfToFloat;
			return { XMConvertHalfToFloat(halves[0]), XMConvertHalfToFloat(halves[1]), XMConvertHalfToFloat(halves[2]) };
		}
	};
}
