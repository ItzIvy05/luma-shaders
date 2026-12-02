#pragma once

// port of faster shadows by asciimov (mit)

namespace LampShadows
{
	using Descriptor = RE::BSShadowLight::ShadowmapDescriptor;
	using RenderFn = void (*)(RE::BSShadowLight*, Descriptor*, std::uint32_t*, std::uint32_t);

	void Install();
	bool Render(RE::BSShadowLight* a_light, Descriptor* a_descriptor, std::uint32_t* a_count, std::uint32_t a_flags, RenderFn a_original);
	bool RenderSun(RE::BSShadowLight* a_light, Descriptor* a_descriptor, int a_cascade, std::uint32_t* a_count, std::uint32_t a_flags, RenderFn a_original);
	void Written(Descriptor* a_descriptor);
	bool SkipPass(RE::BSRenderPass* a_pass);
	void OnFrame();
	void Reset();
	bool Installed();
}
