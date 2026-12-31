#include "ShadowCascadeStabilityFix.h"

#include "Globals.h"

namespace
{
	RE::NiFrustumPlanes& CullPlanes(RE::BSShadowLight::ShadowmapDescriptor& desc)
	{
		return desc.cullingProcess->customCullPlanes;
	}

	RE::NiPoint3 Column(const RE::NiMatrix3& m, int c)
	{
		return { m.entry[0][c], m.entry[1][c], m.entry[2][c] };
	}

	RE::NiPoint3 ViewAxis(const RE::NiAVObject* o) { return Column(o->world.rotate, 0); }
	RE::NiPoint3 UpAxis(const RE::NiAVObject* o) { return Column(o->world.rotate, 1); }
	RE::NiPoint3 RightAxis(const RE::NiAVObject* o) { return Column(o->world.rotate, 2); }

	float SignedDistance(const RE::NiPlane& plane, const RE::NiPoint3& p)
	{
		return plane.normal.Dot(p) - plane.constant;
	}

	RE::NiPlane InsidePlane(const RE::NiPoint3& axis, float offset, float insideSign)
	{
		RE::NiPlane plane;
		plane.normal = axis * insideSign;
		plane.constant = offset * insideSign;
		return plane;
	}
}

uint32_t ShadowCascadeStabilityFix::GetShadowMapSize()
{
	if (!shadowMapSize) {
		auto& depth = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM];
		if (auto* texture = REX::W32::AsReal(depth.texture)) {
			D3D11_TEXTURE2D_DESC desc;
			texture->GetDesc(&desc);
			shadowMapSize = desc.Width;
		}
	}
	return shadowMapSize;
}

ShadowCascadeStabilityFix::Fit ShadowCascadeStabilityFix::FitSlice(const RE::NiCamera* viewCamera, const RE::NiCamera* lightCamera, float a_near, float a_far)
{
	const auto& frustum = viewCamera->GetRuntimeData2().viewFrustum;
	const float tanX = std::max(std::abs(frustum.fLeft), std::abs(frustum.fRight));
	const float tanY = std::max(std::abs(frustum.fTop), std::abs(frustum.fBottom));
	const float k = tanX * tanX + tanY * tanY;
	const float n = std::max(a_near, 0.0f), f = std::max(a_far, n + 1.0f);

	float z = 0.5f * (n + f) * (1.0f + k);
	float radius;
	if (z >= f) {
		z = f;
		radius = f * std::sqrt(k);
	} else
		radius = std::sqrt((f - z) * (f - z) + f * f * k);

	const auto centre = viewCamera->world.translate + ViewAxis(viewCamera) * z;
	return { centre.Dot(RightAxis(lightCamera)), centre.Dot(UpAxis(lightCamera)), centre.Dot(ViewAxis(lightCamera)), radius };
}

void ShadowCascadeStabilityFix::PlaceCascade(RE::BSShadowLight::ShadowmapDescriptor& desc, const Fit& fit)
{
	auto* camera = desc.camera.get();
	const auto right = RightAxis(camera), up = UpAxis(camera), view = ViewAxis(camera);

	const float halfExtent = fit.radius * float(shadowMapSize) / float(shadowMapSize - 2);
	const float texel = 2.0f * halfExtent / float(shadowMapSize);
	const float u = std::floor(fit.u / texel + 0.5f) * texel;
	const float v = std::floor(fit.v / texel + 0.5f) * texel;
	const float depth = camera->world.translate.Dot(view);

	auto& frustum = camera->GetRuntimeData2().viewFrustum;
	const float sx = frustum.fRight >= frustum.fLeft ? 1.0f : -1.0f;
	const float sy = frustum.fTop >= frustum.fBottom ? 1.0f : -1.0f;
	frustum.fLeft = -sx * halfExtent;
	frustum.fRight = sx * halfExtent;
	frustum.fTop = sy * halfExtent;
	frustum.fBottom = -sy * halfExtent;

	desc.port = RE::NiRect<int32_t>(0, int32_t(shadowMapSize), int32_t(shadowMapSize), 0);
	camera->GetRuntimeData2().port = RE::NiRect<float>(0.0f, 1.0f, 1.0f, 0.0f);

	camera->local.translate = right * u + up * v + view * depth;
	RE::NiUpdateData updateData;
	camera->Update(updateData);

	auto& planes = CullPlanes(desc);
	const auto centre = right * fit.u + up * fit.v + view * fit.w;
	uint32_t inside = 0;
	for (const auto& plane : planes.cullingPlanes)
		inside += SignedDistance(plane, centre) >= 0.0f;
	const float sign = inside >= 3 ? 1.0f : -1.0f;

	using A = RE::NiFrustumPlanes::ActivePlane;
	const float depthMax = depth + frustum.fFar;
	using P = RE::NiFrustumPlanes::Planes;
	planes.cullingPlanes[P::kFar] = InsidePlane(view * -1.0f, -depthMax, sign);
	planes.cullingPlanes[P::kLeft] = InsidePlane(right, u - halfExtent, sign);
	planes.cullingPlanes[P::kRight] = InsidePlane(right * -1.0f, -(u + halfExtent), sign);
	planes.cullingPlanes[P::kTop] = InsidePlane(up * -1.0f, -(v + halfExtent), sign);
	planes.cullingPlanes[P::kBottom] = InsidePlane(up, v - halfExtent, sign);
	planes.activePlanes.set(A::kFar, A::kLeft, A::kRight, A::kTop, A::kBottom);
	desc.cullingProcess->doCustomCullPlanes = true;
}

void ShadowCascadeStabilityFix::OnCamerasUpdated(RE::BSShadowDirectionalLight* light, const RE::NiCamera* viewCamera)
{
	const auto* shadowSceneNode = globals::game::smState->shadowSceneNode[0];
	if (!viewCamera || !shadowSceneNode || shadowSceneNode->GetRuntimeData().sunShadowDirLight != light || !GetShadowMapSize())
		return;

	auto& descriptors = light->GetRuntimeData().shadowmapDescriptors;
	const auto& sun = light->GetShadowDirectionalLightRuntimeData();
	const uint32_t count = std::min<uint32_t>(descriptors.size(), kMaxCascades);

	for (uint32_t i = 0; i < count; ++i) {
		auto& desc = descriptors[i];
		auto* camera = desc.camera.get();
		if (!camera || !desc.cullingProcess || camera->parent)
			continue;
		PlaceCascade(desc, FitSlice(viewCamera, camera, sun.startSplitDistances[i], sun.endSplitDistances[i]));
	}
}

bool ShadowCascadeStabilityFix::BSShadowDirectionalLight_UpdateCamera::thunk(RE::BSShadowDirectionalLight* light, const RE::NiCamera* viewCamera)
{
	const bool result = func(light, viewCamera);
	OnCamerasUpdated(light, viewCamera);
	return result;
}

void ShadowCascadeStabilityFix::Install()
{
	stl::write_vfunc<0x10, BSShadowDirectionalLight_UpdateCamera>(RE::VTABLE_BSShadowDirectionalLight[0]);
}
