#pragma once

namespace Util::Sun
{
	// largest radiance the main target holds, procedural sky light is alpha encoded below it
	inline float GetMainTargetRadianceLimit()
	{
		const auto renderer = globals::game::renderer;
		const auto rtv = renderer ? REX::W32::AsReal(renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].RTV) : nullptr;
		if (!rtv)
			return 1.0f;

		D3D11_RENDER_TARGET_VIEW_DESC desc{};
		rtv->GetDesc(&desc);
		switch (desc.Format) {
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
		case DXGI_FORMAT_R11G11B10_FLOAT:
			return 4096.0f;
		default:
			return 1.0f;
		}
	}
}
