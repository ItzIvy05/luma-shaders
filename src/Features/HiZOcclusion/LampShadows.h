#pragma once

// port of faster shadows by asciimov (mit)

namespace LampShadows
{
	using Descriptor = RE::BSShadowLight::ShadowmapDescriptor;
	using RenderFn = void (*)(RE::BSShadowLight*, Descriptor*, std::uint32_t*, std::uint32_t);
	using PassFn = void (*)(RE::BSRenderPass*, std::uint32_t, bool, std::uint32_t);

	void Install();
	void Render(RE::BSShadowLight* a_light, Descriptor* a_descriptor, std::uint32_t* a_count, std::uint32_t a_flags, RenderFn a_original);
	bool DrawPass(RE::BSRenderPass* a_pass, std::uint32_t a_technique, bool a_alphaTest, std::uint32_t a_renderFlags, PassFn a_original);
	void Reset();
	bool Installed();
}
