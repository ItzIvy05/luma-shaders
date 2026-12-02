#include "SunCascades.h"

#include "CascadeCadence.h"
#include "Features/HiZOcclusion.h"
#include "Globals.h"
#include "LampShadows.h"
#include "Utils/VersionedRelocation.h"

namespace SunCascades
{
	namespace
	{
		using Descriptor = RE::BSShadowLight::ShadowmapDescriptor;

		struct Snapshot
		{
			bool valid = false;
			RE::NiCamera* camera = nullptr;
			REX::W32::XMFLOAT4X4 lightTransform{};
			RE::NiFrustumPlanes clipPlanes{};
			std::uint32_t unitsPerTexel = 0;
			RE::NiRect<std::int32_t> port{};
			RE::NiTransform local{};
			RE::NiTransform world{};
			float worldToCam[4][4]{};
			RE::NiCamera::RUNTIME_DATA2 view{};
		};

		std::mutex lock;
		fss::CascadeCadence cadence;
		fss::CascadeView view{};
		std::array<Snapshot, fss::maxCascades> snapshots{};
		std::uintptr_t planLight = 0;
		bool planned = false;
		std::uint32_t kept = 0;
		std::uint32_t pending = 0;
		std::uint32_t culled = 0;
		std::uint32_t drainMask = 0;
		std::chrono::steady_clock::time_point lastPlan{};
		float frameMs = 0.0f;
		std::uint32_t planThread = 0;
		bool threadsDiffer = false;
		bool installed = false;
		bool passHooked = false;
		bool marksHooked = false;
		thread_local bool draining = false;
		thread_local std::vector<RE::NiPointer<RE::NiAVObject>>* capture = nullptr;
		// leaked on purpose, released after teardown crashes
		auto& receivers = *new std::array<std::vector<RE::NiPointer<RE::NiAVObject>>, fss::maxCascades>();
		std::uint32_t receiversValid = 0;

		// no clib name
		constexpr std::uintptr_t kAccumulatorLightMaskMode = 0x160;
		constexpr std::uintptr_t kAccumulatorLightMask = 0x164;

		bool Active()
		{
			return installed && globals::features::hiZOcclusion.loaded && globals::features::hiZOcclusion.settings.staggeredSunShadows;
		}

		// every pass draw goes through the entry hook
		bool DrainAvailable()
		{
			return passHooked;
		}

		bool IsSun(RE::BSShadowLight* a_light)
		{
			return a_light && *reinterpret_cast<std::uintptr_t*>(a_light) == RE::VTABLE_BSShadowDirectionalLight[0].address();
		}

		std::uint32_t CascadeCount(RE::BSShadowLight* a_light)
		{
			const auto& descriptors = a_light->GetRuntimeData().shadowmapDescriptors;
			return std::min({ a_light->shadowMapCount, descriptors.size(), fss::maxCascades });
		}

		Descriptor& DescriptorOf(RE::BSShadowLight* a_light, std::uint32_t a_index)
		{
			return a_light->GetRuntimeData().shadowmapDescriptors[a_index];
		}

		int CascadeOf(RE::BSShadowLight* a_light, const Descriptor* a_descriptor)
		{
			auto& descriptors = a_light->GetRuntimeData().shadowmapDescriptors;
			if (descriptors.empty() || a_descriptor < descriptors.data()) {
				return -1;
			}
			const auto index = static_cast<std::size_t>(a_descriptor - descriptors.data());
			return index < CascadeCount(a_light) ? static_cast<int>(index) : -1;
		}

		fss::Vec3 ToVec3(const RE::NiPoint3& a_point)
		{
			return { a_point.x, a_point.y, a_point.z };
		}

		fss::Vec3 ViewAxis(const RE::NiCamera* a_camera)
		{
			const auto& rotate = a_camera->world.rotate;
			return { rotate.entry[0][0], rotate.entry[1][0], rotate.entry[2][0] };
		}

		// faster shadows defaults, the rest are the planner's own
		fss::CadenceSettings Rules()
		{
			fss::CadenceSettings rules;
			rules.midInterval = 4;
			rules.innerMaxAgeMs = 34.0f;
			return rules;
		}

		void ResetLocked()
		{
			cadence.Reset();
			for (auto& recorded : receivers) {
				recorded.clear();
			}
			receiversValid = 0;
			for (auto& snapshot : snapshots) {
				snapshot.valid = false;
			}
			planned = false;
			kept = 0;
			culled = 0;
		}

		void Save(RE::BSShadowLight* a_light, std::uint32_t a_index)
		{
			auto& descriptor = DescriptorOf(a_light, a_index);
			auto* camera = descriptor.camera.get();
			auto& snapshot = snapshots[a_index];
			snapshot.valid = camera != nullptr;
			snapshot.camera = camera;
			if (!camera) {
				return;
			}
			snapshot.lightTransform = descriptor.lightTransform;
			snapshot.clipPlanes = descriptor.clipPlanes;
			snapshot.unitsPerTexel = descriptor.unitsPerTexel;
			snapshot.port = descriptor.port;
			snapshot.local = camera->local;
			snapshot.world = camera->world;
			std::memcpy(snapshot.worldToCam, camera->GetRuntimeData().worldToCam, sizeof(snapshot.worldToCam));
			snapshot.view = camera->GetRuntimeData2();
		}

		void RestoreDescriptor(RE::BSShadowLight* a_light, std::uint32_t a_index)
		{
			auto& descriptor = DescriptorOf(a_light, a_index);
			const auto& snapshot = snapshots[a_index];
			descriptor.lightTransform = snapshot.lightTransform;
			descriptor.clipPlanes = snapshot.clipPlanes;
			descriptor.unitsPerTexel = snapshot.unitsPerTexel;
			descriptor.port = snapshot.port;
		}

		void Restore(RE::BSShadowLight* a_light, std::uint32_t a_index)
		{
			RestoreDescriptor(a_light, a_index);
			auto* camera = DescriptorOf(a_light, a_index).camera.get();
			const auto& snapshot = snapshots[a_index];
			camera->local = snapshot.local;
			camera->world = snapshot.world;
			std::memcpy(camera->GetRuntimeData().worldToCam, snapshot.worldToCam, sizeof(snapshot.worldToCam));
			camera->GetRuntimeData2() = snapshot.view;
		}

		void BuildView(RE::BSShadowLight* a_light, std::uint32_t a_count)
		{
			view = {};
			view.light = reinterpret_cast<std::uintptr_t>(a_light);
			view.count = a_count;
			view.frameMs = frameMs;
			if (const auto* camera = RE::Main::WorldRootCamera()) {
				const auto& rotate = camera->world.rotate;
				for (std::uint32_t row = 0; row < 3; ++row) {
					for (std::uint32_t column = 0; column < 3; ++column) {
						view.rotation[row * 3 + column] = rotate.entry[row][column];
					}
				}
				view.eye = ToVec3(camera->world.translate);
				const auto& frustum = camera->GetRuntimeData2().viewFrustum;
				view.frustum = { frustum.fLeft, frustum.fRight, frustum.fTop, frustum.fBottom, frustum.fNear, frustum.fFar };
				view.orthographic = frustum.bOrtho;
			} else {
				view.eye = { std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f };
			}
			if (const auto* player = RE::PlayerCharacter::GetSingleton()) {
				const auto* cell = player->GetParentCell();
				view.cell = cell && cell->IsInteriorCell() ? reinterpret_cast<std::uintptr_t>(cell) : reinterpret_cast<std::uintptr_t>(player->GetWorldspace());
			}
			const auto& splits = static_cast<RE::BSShadowDirectionalLight*>(a_light)->GetShadowDirectionalLightRuntimeData();
			for (std::uint32_t i = 0; i < a_count; ++i) {
				auto& descriptor = DescriptorOf(a_light, i);
				auto* camera = descriptor.camera.get();
				view.cameras[i] = reinterpret_cast<std::uintptr_t>(camera);
				view.accumulators[i] = reinterpret_cast<std::uintptr_t>(descriptor.shaderAccumulator.get());
				view.slots[i] = static_cast<std::uint64_t>(static_cast<std::uint32_t>(descriptor.renderTarget)) << 32 | descriptor.shadowmapIndex;
				view.sun[i] = camera ? ViewAxis(camera) : fss::Vec3{ std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f };
				view.splitEnds[i] = i < 3 ? splits.endSplitDistances[i] : 0.0f;
			}
			static RE::Setting* const shadowDistance = RE::GetINISetting("fShadowDistance:Display");
			view.shadowDistance = shadowDistance ? shadowDistance->GetFloat() : 0.0f;
		}

		// first cascade cull
		void PlanLocked(RE::BSShadowLight* a_light)
		{
			const auto now = std::chrono::steady_clock::now();
			const bool gap = lastPlan.time_since_epoch().count() == 0 || now - lastPlan > std::chrono::milliseconds(250);
			if (!gap) {
				const float ms = std::chrono::duration<float, std::milli>(now - lastPlan).count();
				frameMs = frameMs > 0.0f ? frameMs + (ms - frameMs) * 0.1f : ms;
			}
			lastPlan = now;
			planThread = GetCurrentThreadId();
			if (gap || reinterpret_cast<std::uintptr_t>(a_light) != planLight) {
				ResetLocked();
			}
			planLight = reinterpret_cast<std::uintptr_t>(a_light);
			planned = true;
			kept = 0;
			culled = 0;
			drainMask = 0;

			const auto count = CascadeCount(a_light);
			BuildView(a_light, count);
			const auto rules = Rules();
			// no pass hooks, nothing waits
			if (!Active() || threadsDiffer || !DrainAvailable()) {
				cadence.Plan(rules, view);
				cadence.TakeRefusals();
				cadence.Forget(~0u);
				for (auto& recorded : receivers) {
					recorded.clear();
				}
				receiversValid = 0;
				return;
			}

			drainMask = ~0u;
			auto keep = cadence.Plan(rules, view);
			cadence.TakeRefusals();
			keep |= cadence.StillValid(rules, view, fss::EmptyCascades(view.splitEnds, count)) & ~keep;
			for (std::uint32_t i = 0; i < count; ++i) {
				if (!(keep >> i & 1)) {
					continue;
				}
				if (!snapshots[i].valid || reinterpret_cast<std::uintptr_t>(snapshots[i].camera) != view.cameras[i]) {
					keep &= ~(1u << i);
					continue;
				}
				Restore(a_light, i);
			}
			// mid and far skip the cull
			if (marksHooked) {
				for (std::uint32_t i = count >= 3 ? count - 2 : 1; i < count; ++i) {
					if (receiversValid >> i & 1) {
						drainMask &= ~(1u << i);
					}
				}
			}
			kept = keep;
		}

		// under lock
		void MarkReceivers(std::uint32_t a_index, Descriptor& a_descriptor)
		{
			if (!(receiversValid >> a_index & 1)) {
				return;
			}
			auto* accumulator = reinterpret_cast<const std::uint8_t*>(a_descriptor.shaderAccumulator.get());
			if (!accumulator) {
				return;
			}
			const auto mode = *reinterpret_cast<const std::uint32_t*>(accumulator + kAccumulatorLightMaskMode);
			if (mode == 0 || mode == 0xFFFF) {
				return;
			}
			const auto bit = *reinterpret_cast<const std::uint32_t*>(accumulator + kAccumulatorLightMask);
			for (const auto& object : receivers[a_index]) {
				auto* geometry = object ? object->AsGeometry() : nullptr;
				auto* property = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
				if (property && property->lightData) {
					std::atomic_ref(property->lightData->activeLightMask).fetch_or(bit);
				}
			}
		}

		struct BSShadowDirectionalLight_Accumulate_Cull
		{
			static void thunk(RE::BSShadowLight* a_light, Descriptor* a_descriptor, std::uint32_t* a_count, void* a_fullFrustum, std::uint32_t a_index)
			{
				if (!IsSun(a_light)) {
					return func(a_light, a_descriptor, a_count, a_fullFrustum, a_index);
				}
				const int i = CascadeOf(a_light, a_descriptor);
				if (i < 0) {
					return func(a_light, a_descriptor, a_count, a_fullFrustum, a_index);
				}

				bool skip = false;
				{
					std::scoped_lock guard(lock);
					if (i == 0) {
						PlanLocked(a_light);
					}
					const bool current = planned && reinterpret_cast<std::uintptr_t>(a_light) == planLight;
					skip = current && (kept >> i & 1) && !(drainMask >> i & 1);
					if (skip) {
						pending |= 1u << i;
						culled &= ~(1u << i);
						MarkReceivers(static_cast<std::uint32_t>(i), *a_descriptor);
					} else {
						pending &= ~(1u << i);
						if (current) {
							culled |= 1u << i;
						}
					}
				}
				if (skip) {
					if (a_count) {
						++*a_count;
					}
					return;
				}

				std::vector<RE::NiPointer<RE::NiAVObject>> recorded;
				const bool record = marksHooked && Active() && view.count >= 2 && static_cast<std::uint32_t>(i) >= (view.count >= 3 ? view.count - 2 : 1u) && reinterpret_cast<std::uintptr_t>(a_light) == planLight;
				if (record) {
					recorded.reserve(receivers[i].size() + 64);
					capture = &recorded;
				}
				func(a_light, a_descriptor, a_count, a_fullFrustum, a_index);
				if (record) {
					capture = nullptr;
					std::scoped_lock guard(lock);
					receivers[i] = std::move(recorded);
					receiversValid |= 1u << i;
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSShadowLight_RenderMap
		{
			static void thunk(RE::BSShadowLight* a_light, Descriptor* a_descriptor, std::uint32_t* a_count, std::uint32_t a_flags)
			{
				if (!IsSun(a_light)) {
					// another light in the sun maps
					if (a_descriptor && (a_descriptor->renderTarget == RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS_ESRAM || a_descriptor->renderTarget == RE::RENDER_TARGET_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM)) {
						std::scoped_lock guard(lock);
						cadence.Forget(~0u);
					}
					if (LampShadows::Render(a_light, a_descriptor, a_count, a_flags, reinterpret_cast<LampShadows::RenderFn>(func.address()))) {
						return;
					}
					func(a_light, a_descriptor, a_count, a_flags);
					LampShadows::Written(a_descriptor);
					return;
				}
				const int i = CascadeOf(a_light, a_descriptor);
				if (i < 0) {
					func(a_light, a_descriptor, a_count, a_flags);
					LampShadows::Written(a_descriptor);
					return;
				}

				bool skip = false;
				bool drain = false;
				{
					std::scoped_lock guard(lock);
					const bool current = reinterpret_cast<std::uintptr_t>(a_light) == planLight;
					if (!current) {
						cadence.Forget(~0u);
						pending = 0;
					}
					if (planThread && GetCurrentThreadId() != planThread && !threadsDiffer) {
						threadsDiffer = true;
						kept = 0;
						logger::warn("[SunCascades] cascades drew on another thread than they culled on, staggering off for this session");
					}
					skip = current && (pending >> i & 1);
					drain = current && !skip && (drainMask >> i & 1) && (kept >> i & 1) && snapshots[i].valid;
					if (drain) {
						culled &= ~(1u << i);
					}
				}

				if (drain) {
					const bool wasClear = a_descriptor->clearRenderTarget;
					a_descriptor->clearRenderTarget = false;
					draining = true;
					func(a_light, a_descriptor, a_count, a_flags);
					draining = false;
					a_descriptor->clearRenderTarget = wasClear;
					std::scoped_lock guard(lock);
					RestoreDescriptor(a_light, static_cast<std::uint32_t>(i));
					return;
				}
				if (skip) {
					a_light->GetRuntimeData().sceneAccumArray.clear();
					if (a_count) {
						++*a_count;
					}
					return;
				}

				if (!LampShadows::RenderSun(a_light, a_descriptor, i, a_count, a_flags, reinterpret_cast<LampShadows::RenderFn>(func.address()))) {
					func(a_light, a_descriptor, a_count, a_flags);
				}
				// volumetric pass
				if (a_flags & kVolumetricPass) {
					return;
				}

				std::scoped_lock guard(lock);
				const auto bit = 1u << i;
				// only this plan's cull counts
				const bool current = (culled & bit) && reinterpret_cast<std::uintptr_t>(a_light) == planLight && a_descriptor->renderTarget == RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS_ESRAM && a_descriptor->shadowmapIndex == static_cast<std::uint32_t>(i);
				culled &= ~bit;
				if (!current) {
					cadence.Forget(bit);
					snapshots[i].valid = false;
					return;
				}
				Save(a_light, static_cast<std::uint32_t>(i));
				cadence.Rendered(bit, view);
			}
			static inline REL::Relocation<decltype(thunk)> func;
			static constexpr std::uint32_t kVolumetricPass = 0x100;
		};

		struct BSAccumProcess_RegisterObject_Second
		{
			static std::uint64_t thunk(RE::BSGraphics::BSShaderAccumulator* a_accum, RE::NiAVObject* a_object, std::uint64_t a_flags)
			{
				const auto result = func(a_accum, a_object, a_flags);
				Record(a_object);
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSBatchRenderer_RenderPassImmediately
		{
			static void thunk(RE::BSRenderPass* a_pass, std::uint32_t a_technique, bool a_alphaTest, std::uint32_t a_renderFlags)
			{
				if (draining || LampShadows::SkipPass(a_pass)) {
					return;
				}
				func(a_pass, a_technique, a_alphaTest, a_renderFlags);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install(bool a_firstRegistrationHooked)
	{
		if (REL::Module::IsVR()) {
			return;
		}

		const auto cullCall = REL::RelocationID(101494, 108488).address() + REL::Relocate(0xB2, 0xA8);  // BSShadowDirectionalLight::Accumulate
		if (!Util::VersionedRelocation::IsCallTo(cullCall, REL::RelocationID(100818, 107602).address())) {
			logger::warn("[SunCascades] unexpected code at the cascade cull call, staggered sun shadows disabled");
			return;
		}
		stl::write_thunk_call<BSShadowDirectionalLight_Accumulate_Cull>(cullCall);
		stl::detour_thunk<BSShadowLight_RenderMap>(REL::RelocationID(100820, 107604));
		if (!BSShadowLight_RenderMap::func.address()) {
			logger::warn("[SunCascades] shadow map render hook failed, cascades are culled as the game does");
			return;
		}
		installed = true;

		stl::detour_thunk<BSBatchRenderer_RenderPassImmediately>(REL::RelocationID(100854, 107644));
		passHooked = BSBatchRenderer_RenderPassImmediately::func.address() != 0;
		if (passHooked) {
			LampShadows::Install();
		}

		// first registration is hiz's hook
		const auto secondRegistration = REL::RelocationID(74809, 76558).address() + REL::Relocate(0x159, 0x199);  // BSCullingProcess::sub
		if (a_firstRegistrationHooked && Util::VersionedRelocation::IsCallTo(secondRegistration, REL::RelocationID(99923, 106567).address())) {
			stl::write_thunk_call<BSAccumProcess_RegisterObject_Second>(secondRegistration);
			marksHooked = true;
		}
		logger::info("[SunCascades] installed, pass hook {}, receiver marks {}", passHooked ? "on" : "off", marksHooked ? "on" : "off");
	}

	void Reset()
	{
		std::scoped_lock guard(lock);
		ResetLocked();
	}

	void Record(RE::NiAVObject* a_object)
	{
		if (capture && a_object) {
			capture->emplace_back(a_object);
		}
	}

	bool Installed()
	{
		return installed;
	}
}
