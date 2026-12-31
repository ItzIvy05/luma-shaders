#pragma once

namespace Util
{
	struct VertexView
	{
		const uint8_t* raw = nullptr;
		uint32_t stride = 0;
		uint32_t count = 0;
		const void* vertexBuffer = nullptr;

		RE::NiPoint3 operator()(uint32_t a_index) const
		{
			const auto* f = reinterpret_cast<const float*>(raw + static_cast<size_t>(a_index) * stride);
			return { f[0], f[1], f[2] };
		}
	};

	inline bool GetVertices(RE::BSGeometry* a_geometry, VertexView& a_out)
	{
		auto rendererData = a_geometry->GetGeometryRuntimeData().rendererData;
		auto triShape = a_geometry->AsTriShape();
		if (!rendererData || !rendererData->rawVertexData || !rendererData->vertexBuffer || !triShape)
			return false;

		auto& desc = rendererData->vertexDesc;
		const uint32_t stride = desc.GetSize();
		if (stride < 16 || desc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_TEXCOORD0) != 16)
			return false;

		a_out = { rendererData->rawVertexData, stride, triShape->GetTrishapeRuntimeData().vertexCount, rendererData->vertexBuffer };
		return a_out.count > 0;
	}
}
