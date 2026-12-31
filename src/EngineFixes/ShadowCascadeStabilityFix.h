#pragma once

#include "EngineFix.h"

struct ShadowCascadeStabilityFix : EngineFix
{
	std::string GetName() override { return "Shadow Cascade Stability Fix"; }

	void Install() override;

	static constexpr uint32_t kMaxCascades = 3;

private:
	struct Fit
	{
		float u = 0, v = 0, w = 0;
		float radius = 0;
	};

	static void OnCamerasUpdated(RE::BSShadowDirectionalLight* light, const RE::NiCamera* viewCamera);
	static Fit FitSlice(const RE::NiCamera* viewCamera, const RE::NiCamera* lightCamera, float a_near, float a_far);
	static void PlaceCascade(RE::BSShadowLight::ShadowmapDescriptor& desc, const Fit& fit);
	static uint32_t GetShadowMapSize();

	static inline uint32_t shadowMapSize = 0;

	struct BSShadowDirectionalLight_UpdateCamera
	{
		static bool thunk(RE::BSShadowDirectionalLight* light, const RE::NiCamera* viewCamera);
		static inline REL::Relocation<decltype(thunk)> func;
	};
};
