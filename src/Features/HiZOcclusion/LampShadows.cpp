#include "LampShadows.h"

#include "Features/HiZOcclusion.h"
#include "Features/LightLimitFix.h"
#include "Globals.h"
#include "Utils/VersionedRelocation.h"

namespace LampShadows
{
	namespace
	{
		// wait copies the full map aside, build draws statics and puts it back, cached and hidden copy statics in
		enum class Mode : std::uint8_t
		{
			Full,
			Wait,
			Build,
			Cached,
			Hidden
		};

		constexpr std::size_t kMaxLamps = 12;
		constexpr std::size_t kMaxCasters = 4096;
		constexpr std::size_t kMaxSunCasters = 32768;
		constexpr std::uint32_t kVolumetricPass = 0x100;
		constexpr std::uint32_t kMaxDescriptors = 2;
		constexpr std::size_t kMaxCacheBytes = 384ull << 20;
		constexpr std::uint32_t kStableFrames = 3;
		constexpr std::uint32_t kStillRefreshFrames = 16;
		constexpr std::uint32_t kMaxSlices = 32;
		constexpr std::size_t kCameraBytes = sizeof(RE::NiTransform) * 2 + sizeof(float) * 16 + sizeof(RE::NiCamera::RUNTIME_DATA2);

		using CameraState = std::array<std::uint8_t, kCameraBytes>;

		struct Caster
		{
			RE::NiPointer<RE::NiAVObject> object;
			const void* parent = nullptr;
			RE::NiTransform world{};
			bool hidden = false;
		};

		struct Lamp
		{
			const void* light = nullptr;  // a lamp, or a sun cascade's descriptor
			RE::BSShadowLight* sunLight = nullptr;
			bool sun = false;
			RE::NiLight* niLight = nullptr;
			std::uint32_t count = 0;
			std::array<RE::NiCamera*, kMaxDescriptors> cameras{};
			std::array<CameraState, kMaxDescriptors> cameraState{};
			Mode mode = Mode::Full;
			bool started = false;
			bool splittable = false;
			bool staticValid = false;
			bool waited = false;
			bool noRoom = false;
			bool intact = false;
			bool staticsOnly = false;
			std::uint32_t lastSlice = ~0u;
			std::uint64_t lastSerial = 0;
			std::uint32_t passesDrawn = 0;
			std::vector<Caster> statics;
			std::vector<Caster> recording;
			std::unordered_set<const void*> staticSet;
			std::unordered_set<const void*> recordingSet;
			std::unordered_set<const void*> movers;
			std::uint32_t drawn = 0;
			std::uint32_t stable = 0;
			std::uint32_t framesSince = 0;
			std::chrono::steady_clock::time_point builtAt{};
			std::chrono::steady_clock::time_point seen{};
			winrt::com_ptr<ID3D11Texture2D> cache;
			D3D11_TEXTURE2D_DESC cacheDesc{};
			ID3D11Texture2D* frameTexture = nullptr;
			std::uint32_t frameSubresource = 0;
		};

		struct DrawContext
		{
			Lamp* lamp = nullptr;
			int descriptor = -1;
			Descriptor* data = nullptr;
			bool allocating = false;
		};

		// automatic choice: frames alternate in blocks between copies and full drawing, copies stay if no slower
		struct Choice
		{
			std::uint32_t tagFull = 0;
			std::uint32_t tagReuse = 0;
			double margin = 0.0;  // copies must be this much faster to stay
			bool testing = false;
			bool reuse = true;
			bool blockReuse = true;
			std::uint32_t block = 0;
			std::array<double, 2> sum{};
			std::array<std::uint32_t, 2> counted{};
			std::chrono::steady_clock::time_point until{};
			std::chrono::steady_clock::time_point started{};
		};

		constexpr std::uint32_t kBlockFrames = 24;
		constexpr std::uint32_t kSettleFrames = 6;
		constexpr std::uint32_t kTestFrames = 400;
		constexpr auto kHoldTime = std::chrono::seconds(30);
		constexpr auto kTestLimit = std::chrono::seconds(20);

		std::mutex lock;
		// leaked on purpose, casters hold game geometry
		auto& lamps = *new std::array<Lamp, kMaxLamps>();
		thread_local DrawContext drawing{};
		std::array<std::pair<const void*, std::uint64_t>, kMaxSlices> sliceWriter{};
		std::uint64_t sliceSerial = 0;
		std::uint32_t* freeSlices = nullptr;
		winrt::com_ptr<ID3D11Texture2D> waitCopy;
		D3D11_TEXTURE2D_DESC waitDesc{};
		Lamp* waitOwner = nullptr;
		std::size_t cacheBytes = 0;
		bool installed = false;
		bool foreignOwner = false;
		bool ownerChecked = false;
		std::atomic<bool> resetRequested{ false };
		Choice lampChoice{ 1, 2, 0.0 };
		Choice sunChoice{ 4, 8, 0.005 };
		std::atomic<std::uint32_t> frameTag{ 0 };
		std::int64_t lastFrameTicks = 0;

		bool Active()
		{
			return installed && !foreignOwner && globals::features::hiZOcclusion.loaded && globals::features::hiZOcclusion.settings.lampShadowReuse;
		}

		std::int64_t Ticks()
		{
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			return now.QuadPart;
		}

		double TicksPerMs()
		{
			static const double perMs = []() {
				LARGE_INTEGER frequency;
				QueryPerformanceFrequency(&frequency);
				return static_cast<double>(frequency.QuadPart) / 1000.0;
			}();
			return perMs;
		}

		bool ReuseNow(const Choice& a_choice)
		{
			return a_choice.testing ? a_choice.blockReuse : a_choice.reuse;
		}

		const Choice& ChoiceOf(const Lamp& a_lamp)
		{
			return a_lamp.sun ? sunChoice : lampChoice;
		}

		void StartTest(Choice& a_choice, std::chrono::steady_clock::time_point a_now)
		{
			a_choice.testing = true;
			a_choice.started = a_now;
			a_choice.block = 0;
			a_choice.blockReuse = !a_choice.blockReuse;
			a_choice.sum = {};
			a_choice.counted = {};
		}

		std::size_t MaxCasters(const Lamp& a_lamp)
		{
			return a_lamp.sun ? kMaxSunCasters : kMaxCasters;
		}

		// one finished frame for one test, one test at a time
		void Feed(Choice& a_choice, const Choice& a_other, std::uint32_t a_tag, double a_ms, std::chrono::steady_clock::time_point a_now)
		{
			if (!a_choice.testing) {
				if (a_now < a_choice.until) {
					return;
				}
				if (a_other.testing) {
					a_choice.until = a_now + std::chrono::seconds(2);
					return;
				}
				StartTest(a_choice, a_now);
				return;
			}
			// it stopped drawing, keep the last choice
			if (a_now - a_choice.started > kTestLimit) {
				a_choice.testing = false;
				a_choice.until = a_now + kHoldTime;
				return;
			}
			const bool full = (a_tag & a_choice.tagFull) != 0;
			const bool reuse = (a_tag & a_choice.tagReuse) != 0;
			if (full == reuse) {
				return;
			}
			const std::size_t way = reuse ? 1 : 0;
			// skip the first frames of a block, the gpu runs behind, and hitches
			if (a_choice.block >= kSettleFrames && a_ms > 0.0 && a_ms < 100.0) {
				const double mean = a_choice.counted[way] ? a_choice.sum[way] / a_choice.counted[way] : a_ms;
				if (a_choice.counted[way] < 16 || a_ms <= 2.0 * mean) {
					a_choice.sum[way] += a_ms;
					++a_choice.counted[way];
				}
			}
			if (++a_choice.block >= kBlockFrames) {
				a_choice.block = 0;
				a_choice.blockReuse = !a_choice.blockReuse;
			}
			if (a_choice.counted[0] < kTestFrames || a_choice.counted[1] < kTestFrames) {
				return;
			}
			a_choice.reuse = a_choice.sum[1] / a_choice.counted[1] <= a_choice.sum[0] / a_choice.counted[0] * (1.0 - a_choice.margin);
			a_choice.testing = false;
			a_choice.until = a_now + kHoldTime;
		}

		std::string ModuleOf(std::uintptr_t a_address)
		{
			HMODULE module = nullptr;
			if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a_address), &module) || !module) {
				return {};
			}
			wchar_t path[MAX_PATH]{};
			if (!GetModuleFileNameW(module, path, MAX_PATH)) {
				return {};
			}
			return std::filesystem::path(path).filename().string();
		}

		// another lamp shadow manager replacing the omni lamps' render owns the lamps, sps only times it
		void CheckOwner()
		{
			if (ownerChecked) {
				return;
			}
			ownerChecked = true;
			const auto render = *reinterpret_cast<const std::uintptr_t*>(RE::VTABLE_BSShadowParabolicLight[0].address() + 0xA * sizeof(std::uintptr_t));
			const auto module = ModuleOf(render);
			if (_stricmp(module.c_str(), "SPS.dll") == 0) {
				return;
			}
			// frame annotations wraps it too
			if (module == ModuleOf(reinterpret_cast<std::uintptr_t>(&CheckOwner))) {
				return;
			}
			if (module != ModuleOf(REL::Module::get().base())) {
				foreignOwner = true;
				logger::info("[LampShadows] {} draws the lamps' shadow maps itself, lamp shadow reuse off", module);
			}
		}

		std::optional<bool> IniBool(const std::filesystem::path& a_path, const wchar_t* a_section, const wchar_t* a_key)
		{
			wchar_t buffer[32]{};
			GetPrivateProfileStringW(a_section, a_key, L"", buffer, static_cast<DWORD>(std::size(buffer)), a_path.wstring().c_str());
			std::wstring value(buffer);
			std::erase_if(value, [](wchar_t a_char) { return a_char == L' ' || a_char == L'\t'; });
			std::ranges::transform(value, value.begin(), [](wchar_t a_char) { return static_cast<wchar_t>(std::towlower(a_char)); });
			if (value == L"true" || value == L"yes" || value == L"on" || value == L"1") {
				return true;
			}
			if (value == L"false" || value == L"no" || value == L"off" || value == L"0") {
				return false;
			}
			return std::nullopt;
		}

		// sps (ae) caches static lights itself unless it stands down beside hiz
		bool SpsLampCache()
		{
			if (!GetModuleHandleW(L"SPS.dll") || !REL::Module::IsAE()) {
				return false;
			}
			bool cache = true;
			bool allowWithBottled = false;
			const auto dir = std::filesystem::current_path() / L"Data" / L"SKSE" / L"Plugins";
			for (const auto& file : { dir / L"SPS.ini", dir / L"SPS_User.ini" }) {
				if (!std::filesystem::exists(file)) {
					continue;
				}
				if (const auto value = IniBool(file, L"LightShadowCache", L"bEnabled")) {
					cache = *value;
				}
				if (const auto value = IniBool(file, L"LightShadowCache", L"bAllowWithBottledShaders")) {
					allowWithBottled = *value;
				}
			}
			return cache && allowWithBottled;
		}

		bool IsLamp(RE::BSShadowLight* a_light)
		{
			if (!a_light) {
				return false;
			}
			const auto vtable = *reinterpret_cast<std::uintptr_t*>(a_light);
			return vtable == RE::VTABLE_BSShadowFrustumLight[0].address() || vtable == RE::VTABLE_BSShadowParabolicLight[0].address();
		}

		std::uint32_t DescriptorCount(RE::BSShadowLight* a_light)
		{
			const auto& descriptors = a_light->GetRuntimeData().shadowmapDescriptors;
			return std::min({ a_light->shadowMapCount, descriptors.size(), kMaxDescriptors });
		}

		Descriptor& DescriptorOf(RE::BSShadowLight* a_light, std::uint32_t a_index)
		{
			return a_light->GetRuntimeData().shadowmapDescriptors[a_index];
		}

		int IndexOf(RE::BSShadowLight* a_light, const Descriptor* a_descriptor)
		{
			auto& descriptors = a_light->GetRuntimeData().shadowmapDescriptors;
			if (descriptors.empty() || a_descriptor < descriptors.data()) {
				return -1;
			}
			const auto index = static_cast<std::size_t>(a_descriptor - descriptors.data());
			return index < DescriptorCount(a_light) ? static_cast<int>(index) : -1;
		}

		void CaptureCamera(RE::NiCamera* a_camera, CameraState& a_state)
		{
			auto* out = a_state.data();
			std::memcpy(out, &a_camera->local, sizeof(RE::NiTransform));
			out += sizeof(RE::NiTransform);
			std::memcpy(out, &a_camera->world, sizeof(RE::NiTransform));
			out += sizeof(RE::NiTransform);
			std::memcpy(out, a_camera->GetRuntimeData().worldToCam, sizeof(float) * 16);
			out += sizeof(float) * 16;
			std::memcpy(out, &a_camera->GetRuntimeData2(), sizeof(RE::NiCamera::RUNTIME_DATA2));
		}

		std::size_t BytesOf(const D3D11_TEXTURE2D_DESC& a_desc)
		{
			const auto format = static_cast<int>(a_desc.Format);
			const auto texels = static_cast<std::size_t>(a_desc.Width) * a_desc.Height;
			// r16 family
			if (format >= 53 && format <= 59) {
				return texels * 2;
			}
			// r32g8x24 family
			if (format >= 19 && format <= 22) {
				return texels * 8;
			}
			return texels * 4;
		}

		void DropCache(Lamp& a_lamp)
		{
			if (a_lamp.cache) {
				cacheBytes -= std::min(cacheBytes, BytesOf(a_lamp.cacheDesc));
			}
			a_lamp.cache = nullptr;
			a_lamp.staticValid = false;
		}

		void Forget(Lamp& a_lamp)
		{
			DropCache(a_lamp);
			if (waitOwner == &a_lamp) {
				waitOwner = nullptr;
			}
			a_lamp = {};
		}

		Lamp* Find(const void* a_light, bool a_create)
		{
			Lamp* free = nullptr;
			Lamp* oldest = nullptr;
			for (auto& lamp : lamps) {
				if (lamp.light == a_light) {
					return &lamp;
				}
				if (!lamp.light && !free) {
					free = &lamp;
				}
				if (!oldest || lamp.seen < oldest->seen) {
					oldest = &lamp;
				}
			}
			if (!a_create) {
				return nullptr;
			}
			Lamp* slot = free ? free : oldest;
			// a lamp seen this frame may be between its maps
			if (!free && std::chrono::steady_clock::now() - slot->seen < std::chrono::milliseconds(100)) {
				return nullptr;
			}
			Forget(*slot);
			slot->light = a_light;
			return slot;
		}

		// harvested or picked up objects are often app culled in place
		bool Hidden(const RE::NiAVObject* a_object)
		{
			for (int depth = 0; a_object && depth < 8; ++depth) {
				if (a_object->GetAppCulled()) {
					return true;
				}
				a_object = a_object->parent;
			}
			return false;
		}

		bool StaticsMoved(Lamp& a_lamp)
		{
			bool moved = false;
			for (const auto& caster : a_lamp.statics) {
				auto* object = caster.object.get();
				if (!object || object->parent != caster.parent || std::memcmp(&object->world, &caster.world, sizeof(RE::NiTransform)) != 0 || Hidden(object) != caster.hidden) {
					a_lamp.movers.insert(object);
					moved = true;
				}
			}
			return moved;
		}

		// light wholly off screen, never beside llf local shadows: its cache would keep a map without the movers
		bool Offscreen(RE::BSShadowLight* a_light)
		{
			if (globals::features::lightLimitFix.IsLocalShadowCacheActive()) {
				return false;
			}
			auto* camera = RE::Main::WorldRootCamera();
			auto* niLight = a_light->light.get();
			if (!camera || !niLight) {
				return false;
			}
			const RE::NiBound bound{ a_light->worldTranslate, niLight->GetLightRuntimeData().radius.x };
			return !RE::NiCamera::BoundInFrustum(bound, camera);
		}

		// a_light null for a sun cascade
		Mode DecideStill(Lamp& a_lamp, bool a_still, RE::BSShadowLight* a_light)
		{
			const auto now = a_lamp.seen;
			const auto& choice = ChoiceOf(a_lamp);
			if (!a_lamp.splittable || a_lamp.noRoom) {
				return Mode::Full;
			}
			frameTag.fetch_or(ReuseNow(choice) ? choice.tagReuse : choice.tagFull, std::memory_order_relaxed);
			if (!a_still) {
				a_lamp.stable = 0;
				a_lamp.staticValid = false;
				a_lamp.waited = false;
				// the view moves on, drop the scenery it leaves behind
				if (a_lamp.sun) {
					a_lamp.statics.clear();
					a_lamp.staticSet.clear();
					a_lamp.movers.clear();
				}
				return Mode::Full;
			}
			++a_lamp.stable;
			if (!ReuseNow(choice)) {
				return Mode::Full;
			}
			if (a_lamp.staticValid) {
				const bool aged = now - a_lamp.builtAt >= std::chrono::microseconds(16667ull * kStillRefreshFrames);
				if (a_light && Offscreen(a_light)) {
					return Mode::Hidden;
				}
				if (StaticsMoved(a_lamp)) {
					a_lamp.staticValid = false;
				} else if (a_lamp.framesSince >= 64 || (a_lamp.framesSince >= kStillRefreshFrames && aged)) {
					a_lamp.staticValid = false;
				} else {
					return Mode::Cached;
				}
			}
			if (a_lamp.stable < kStableFrames) {
				return Mode::Full;
			}
			// it left the shadow lights between wait and build
			if (waitOwner && waitOwner != &a_lamp && now - waitOwner->seen > std::chrono::milliseconds(250)) {
				waitOwner->waited = false;
				waitOwner = nullptr;
			}
			if (waitOwner && waitOwner != &a_lamp) {
				return Mode::Full;
			}
			if (a_lamp.waited && waitOwner == &a_lamp) {
				return Mode::Build;
			}
			return Mode::Wait;
		}

		// at the lamp's first map
		Mode Decide(Lamp& a_lamp, RE::BSShadowLight* a_light)
		{
			const auto now = std::chrono::steady_clock::now();
			a_lamp.seen = now;
			if (ReuseNow(lampChoice)) {
				++a_lamp.framesSince;
			}
			const auto count = DescriptorCount(a_light);
			auto* niLight = a_light->light.get();
			bool same = a_lamp.niLight == niLight && a_lamp.count == count && count > 0;
			for (std::uint32_t i = 0; same && i < count; ++i) {
				same = a_lamp.cameras[i] == DescriptorOf(a_light, i).camera.get();
			}
			if (!same) {
				Forget(a_lamp);
				a_lamp.light = a_light;
				a_lamp.seen = now;
				a_lamp.niLight = niLight;
				a_lamp.count = count;
				for (std::uint32_t i = 0; i < count; ++i) {
					a_lamp.cameras[i] = DescriptorOf(a_light, i).camera.get();
				}
				return Mode::Full;
			}
			bool still = true;
			for (std::uint32_t i = 0; still && i < count; ++i) {
				CameraState state{};
				CaptureCamera(a_lamp.cameras[i], state);
				still = state == a_lamp.cameraState[i];
			}
			return DecideStill(a_lamp, still, a_light);
		}

		// a redrawn cascade, its camera follows the view so it stands still only with the view and the sun
		Mode DecideSun(Lamp& a_lamp, RE::BSShadowLight* a_light, Descriptor* a_descriptor)
		{
			const auto now = std::chrono::steady_clock::now();
			a_lamp.seen = now;
			if (ReuseNow(sunChoice)) {
				++a_lamp.framesSince;
			}
			auto* camera = a_descriptor->camera.get();
			if (!a_lamp.sun || a_lamp.sunLight != a_light || a_lamp.count != 1 || a_lamp.cameras[0] != camera) {
				const auto* key = a_lamp.light;
				Forget(a_lamp);
				a_lamp.light = key;
				a_lamp.seen = now;
				a_lamp.sun = true;
				a_lamp.sunLight = a_light;
				a_lamp.count = 1;
				a_lamp.cameras[0] = camera;
				return Mode::Full;
			}
			CameraState state{};
			CaptureCamera(camera, state);
			return DecideStill(a_lamp, state == a_lamp.cameraState[0], nullptr);
		}

		void CheckReset()
		{
			if (!resetRequested.exchange(false)) {
				return;
			}
			for (auto& lamp : lamps) {
				Forget(lamp);
			}
			waitOwner = nullptr;
			// a new place: test again once the first seconds after loading have passed
			const auto now = std::chrono::steady_clock::now();
			lampChoice.testing = false;
			lampChoice.reuse = true;
			lampChoice.until = now + std::chrono::seconds(5);
			sunChoice.testing = false;
			sunChoice.reuse = true;
			sunChoice.until = now + std::chrono::seconds(8);
		}

		bool Ensure(winrt::com_ptr<ID3D11Texture2D>& a_texture, D3D11_TEXTURE2D_DESC& a_have, ID3D11Texture2D* a_source, bool a_budgeted)
		{
			D3D11_TEXTURE2D_DESC desc{};
			a_source->GetDesc(&desc);
			desc.ArraySize = 1;
			desc.MipLevels = 1;
			desc.MiscFlags = 0;
			if (a_texture && std::memcmp(&a_have, &desc, sizeof(desc)) == 0) {
				return true;
			}
			if (a_texture) {
				a_texture = nullptr;
				if (a_budgeted) {
					cacheBytes -= std::min(cacheBytes, BytesOf(a_have));
				}
			}
			if (a_budgeted && cacheBytes + BytesOf(desc) > kMaxCacheBytes) {
				return false;
			}
			if (FAILED(globals::d3d::device->CreateTexture2D(&desc, nullptr, a_texture.put()))) {
				a_texture = nullptr;
				return false;
			}
			a_have = desc;
			if (a_budgeted) {
				cacheBytes += BytesOf(desc);
			}
			return true;
		}

		ID3D11Texture2D* CurrentDepthTarget(std::uint32_t& a_subresource)
		{
			winrt::com_ptr<ID3D11DepthStencilView> view;
			globals::d3d::context->OMGetRenderTargets(0, nullptr, view.put());
			if (!view) {
				return nullptr;
			}
			D3D11_DEPTH_STENCIL_VIEW_DESC viewDesc{};
			view->GetDesc(&viewDesc);
			if (viewDesc.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D && viewDesc.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2DARRAY) {
				return nullptr;
			}
			winrt::com_ptr<ID3D11Resource> resource;
			view->GetResource(resource.put());
			auto texture = resource.try_as<ID3D11Texture2D>();
			if (!texture) {
				return nullptr;
			}
			D3D11_TEXTURE2D_DESC textureDesc{};
			texture->GetDesc(&textureDesc);
			if (textureDesc.SampleDesc.Count != 1) {
				return nullptr;
			}
			if (viewDesc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D) {
				a_subresource = viewDesc.Texture2D.MipSlice;
			} else {
				const auto& slices = viewDesc.Texture2DArray;
				if (slices.ArraySize != 1 || slices.FirstArraySlice >= textureDesc.ArraySize) {
					return nullptr;
				}
				a_subresource = slices.MipSlice + slices.FirstArraySlice * textureDesc.MipLevels;
			}
			// the engine keeps the texture alive
			return texture.get();
		}

		void CopyWhileUnbound(ID3D11Resource* a_destination, std::uint32_t a_destinationSubresource, ID3D11Resource* a_source, std::uint32_t a_sourceSubresource)
		{
			auto* context = globals::d3d::context;
			if (!a_destination || !a_source) {
				return;
			}
			std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
			ID3D11DepthStencilView* depth = nullptr;
			context->OMGetRenderTargets(static_cast<UINT>(targets.size()), targets.data(), &depth);
			UINT boundCount = 0;
			for (UINT i = 0; i < targets.size(); ++i) {
				if (targets[i]) {
					boundCount = i + 1;
				}
			}
			context->OMSetRenderTargets(0, nullptr, nullptr);
			context->CopySubresourceRegion(a_destination, a_destinationSubresource, 0, 0, 0, a_source, a_sourceSubresource, nullptr);
			context->OMSetRenderTargets(boundCount, targets.data(), depth);
			for (auto* target : targets) {
				if (target) {
					target->Release();
				}
			}
			if (depth) {
				depth->Release();
			}
		}

		bool Moving(Lamp& a_lamp, RE::BSGeometry& a_geometry)
		{
			const auto& data = a_geometry.GetGeometryRuntimeData();
			if (data.skinInstance || a_geometry.GetType() == RE::BSGeometry::Type::kDynamicTriShape) {
				return true;
			}
			if (auto* property = data.shaderProperty.get()) {
				if (property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTreeAnim) || netimmerse_cast<RE::BSEffectShaderProperty*>(property)) {
					return true;
				}
			}
			return a_lamp.movers.contains(&a_geometry);
		}

		// true: the draw is in the static copy, or this frame draws only statics
		bool SkipFor(Lamp& a_lamp, RE::BSGeometry* a_geometry)
		{
			switch (a_lamp.mode) {
			case Mode::Build:
				if (!a_geometry || Moving(a_lamp, *a_geometry)) {
					return true;
				}
				if (a_lamp.recording.size() < MaxCasters(a_lamp) && a_lamp.recordingSet.insert(a_geometry).second) {
					Caster caster;
					caster.object.reset(a_geometry);
					caster.parent = a_geometry->parent;
					caster.world = a_geometry->world;
					caster.hidden = Hidden(a_geometry);
					a_lamp.recording.push_back(std::move(caster));
				}
				return false;
			case Mode::Cached:
				return a_geometry && a_lamp.staticSet.contains(a_geometry);
			case Mode::Hidden:
				return true;
			default:
				return false;
			}
		}

		void FinishFrame(Lamp& a_lamp)
		{
			a_lamp.started = false;
			a_lamp.staticsOnly = (a_lamp.mode == Mode::Cached || a_lamp.mode == Mode::Hidden) && a_lamp.passesDrawn == 0 && a_lamp.staticValid && (a_lamp.intact || a_lamp.frameTexture);
			const auto subresource = a_lamp.frameSubresource;
			auto* texture = a_lamp.splittable ? a_lamp.frameTexture : nullptr;
			switch (a_lamp.mode) {
			case Mode::Wait:
				if (texture && Ensure(waitCopy, waitDesc, texture, false)) {
					CopyWhileUnbound(waitCopy.get(), 0, texture, subresource);
					waitOwner = &a_lamp;
					a_lamp.waited = true;
				}
				break;
			case Mode::Build:
				a_lamp.statics.swap(a_lamp.recording);
				a_lamp.staticSet.swap(a_lamp.recordingSet);
				a_lamp.recording.clear();
				a_lamp.recordingSet.clear();
				// nothing static worth a copy
				if (a_lamp.statics.empty() || a_lamp.statics.size() >= MaxCasters(a_lamp)) {
					a_lamp.noRoom = true;
				}
				// this frame drew only statics, it shows the wait frame's full map
				if (texture && waitOwner == &a_lamp) {
					if (!a_lamp.noRoom && Ensure(a_lamp.cache, a_lamp.cacheDesc, texture, true)) {
						CopyWhileUnbound(a_lamp.cache.get(), 0, texture, subresource);
						a_lamp.staticValid = true;
						a_lamp.framesSince = 0;
						a_lamp.builtAt = std::chrono::steady_clock::now();
					} else {
						a_lamp.noRoom = true;
					}
					CopyWhileUnbound(texture, subresource, waitCopy.get(), 0);
				} else {
					a_lamp.noRoom = true;
				}
				waitOwner = nullptr;
				a_lamp.waited = false;
				break;
			default:
				if (waitOwner == &a_lamp) {
					waitOwner = nullptr;
				}
				a_lamp.waited = false;
				break;
			}
		}

		// RenderMap's draw of the accumulator, after the bind and clear: a cached or hidden lamp's statics go in first
		struct BSShadowLight_RenderMap_Draw
		{
			static void thunk(RE::NiCamera* a_camera, void* a_accumulator, std::uint32_t a_flags)
			{
				if (auto* lamp = drawing.lamp; lamp && drawing.descriptor == 0) {
					std::scoped_lock guard(lock);
					std::uint32_t subresource = 0;
					lamp->frameTexture = CurrentDepthTarget(subresource);
					lamp->frameSubresource = subresource;
					if ((lamp->mode == Mode::Cached || lamp->mode == Mode::Hidden) && !lamp->intact) {
						if (lamp->frameTexture && lamp->cache && lamp->staticValid) {
							CopyWhileUnbound(lamp->frameTexture, subresource, lamp->cache.get(), 0);
						} else {
							lamp->mode = Mode::Full;
							lamp->noRoom = true;
						}
					}
				}
				func(a_camera, a_accumulator, a_flags);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// RenderMap binding its slice: take back last frame's slice if free, keep it uncleared while it holds the statics
		struct BSShadowLight_RenderMap_SetDepth
		{
			static void thunk(void* a_manager, std::int32_t a_target, std::int32_t a_mode, std::uint32_t a_slice, bool a_readOnly)
			{
				if (auto* lamp = drawing.lamp; lamp && drawing.descriptor == 0 && drawing.data && a_target == RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS) {
					std::scoped_lock guard(lock);
					const auto want = lamp->lastSlice;
					if (drawing.allocating && want < kMaxSlices && want != a_slice && a_slice < kMaxSlices && (*freeSlices >> want & 1)) {
						*freeSlices = (*freeSlices | 1u << a_slice) & ~(1u << want);
						a_slice = want;
						drawing.data->shadowmapIndex = a_slice;
					}
					const bool cachedMode = lamp->mode == Mode::Cached || lamp->mode == Mode::Hidden;
					if (cachedMode && lamp->staticsOnly && a_slice == lamp->lastSlice && a_slice < kMaxSlices && sliceWriter[a_slice].first == lamp->light && sliceWriter[a_slice].second == lamp->lastSerial) {
						a_mode = RE::BSGraphics::SetRenderTargetMode::SRTM_RESTORE;
						lamp->intact = true;
					}
				}
				func(a_manager, a_target, a_mode, a_slice, a_readOnly);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install()
	{
		if (REL::Module::IsVR()) {
			return;
		}
		if (GetModuleHandleW(L"Lamplighter.dll")) {
			logger::info("[LampShadows] Lamplighter caches the lamps' shadows itself, lamp shadow reuse off");
			return;
		}
		if (SpsLampCache()) {
			logger::info("[LampShadows] SPS's shadow cache for static lights owns the lamps, lamp shadow reuse off");
			return;
		}

		const auto renderMap = REL::RelocationID(100820, 107604).address();
		const auto drawCall = renderMap + 0x167;
		const auto setDepthCall = renderMap + REL::Relocate(0x12B, 0x12D);
		if (!Util::VersionedRelocation::IsCallTo(drawCall, REL::RelocationID(99789, 106436).address()) || !Util::VersionedRelocation::IsCallTo(setDepthCall, REL::RelocationID(75647, 77454).address())) {
			logger::warn("[LampShadows] unexpected code in the shadow map render, lamp shadow reuse off");
			return;
		}
		freeSlices = reinterpret_cast<std::uint32_t*>(REL::RelocationID(513748, 391715).address());
		stl::write_thunk_call<BSShadowLight_RenderMap_Draw>(drawCall);
		stl::write_thunk_call<BSShadowLight_RenderMap_SetDepth>(setDepthCall);
		installed = true;
		logger::info("[LampShadows] installed");
	}

	bool Render(RE::BSShadowLight* a_light, Descriptor* a_descriptor, std::uint32_t* a_count, std::uint32_t a_flags, RenderFn a_original)
	{
		if (!Active() || !a_light) {
			return false;
		}
		CheckOwner();
		if (foreignOwner) {
			return false;
		}
		const int index = IsLamp(a_light) ? IndexOf(a_light, a_descriptor) : -1;
		if (index < 0) {
			a_original(a_light, a_descriptor, a_count, a_flags);
			Written(a_descriptor);
			return true;
		}

		Lamp* lamp = nullptr;
		{
			std::scoped_lock guard(lock);
			CheckReset();
			if (index == 0) {
				lamp = Find(a_light, true);
				if (lamp) {
					lamp->mode = Decide(*lamp, a_light);
					lamp->started = true;
					lamp->drawn = 0;
					lamp->frameTexture = nullptr;
					lamp->intact = false;
					lamp->passesDrawn = 0;
					if (lamp->mode == Mode::Build) {
						lamp->recording.clear();
						lamp->recordingSet.clear();
					}
				}
			} else {
				lamp = Find(a_light, false);
				// no first map this frame, drawn as the game does
				if (lamp && !lamp->started) {
					lamp = nullptr;
				}
			}
		}

		drawing = { lamp, index, a_descriptor, a_descriptor->renderTarget == RE::RENDER_TARGET_DEPTHSTENCIL::kNONE };
		a_original(a_light, a_descriptor, a_count, a_flags);
		drawing = {};
		if (!lamp) {
			Written(a_descriptor);
		}

		std::scoped_lock guard(lock);
		if (!lamp || lamp->light != a_light) {
			return true;
		}
		lamp->drawn |= 1u << index;
		CaptureCamera(a_descriptor->camera.get(), lamp->cameraState[index]);
		const bool boundLampSlice = a_descriptor->clearRenderTarget && a_descriptor->renderTarget == RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS;
		if (index == 0 && boundLampSlice && a_descriptor->shadowmapIndex < kMaxSlices) {
			sliceWriter[a_descriptor->shadowmapIndex] = { a_light, ++sliceSerial };
			lamp->lastSlice = a_descriptor->shadowmapIndex;
			lamp->lastSerial = sliceSerial;
		}
		// an omni lamp's second hemisphere draws into the slice the first bound
		if (index == 0) {
			lamp->splittable = boundLampSlice;
		} else if (a_descriptor->clearRenderTarget) {
			lamp->splittable = false;
		}
		if (lamp->drawn != (1u << lamp->count) - 1) {
			return true;
		}
		FinishFrame(*lamp);
		return true;
	}

	bool RenderSun(RE::BSShadowLight* a_light, Descriptor* a_descriptor, int a_cascade, std::uint32_t* a_count, std::uint32_t a_flags, RenderFn a_original)
	{
		if (!Active() || !a_light || !a_descriptor || a_cascade < 0 || (a_flags & kVolumetricPass)) {
			return false;
		}
		Lamp* lamp = nullptr;
		{
			std::scoped_lock guard(lock);
			CheckReset();
			lamp = Find(a_descriptor, true);
			if (!lamp) {
				return false;
			}
			lamp->mode = DecideSun(*lamp, a_light, a_descriptor);
			lamp->started = true;
			lamp->drawn = 0;
			lamp->frameTexture = nullptr;
			lamp->intact = false;
			lamp->passesDrawn = 0;
			if (lamp->mode == Mode::Build) {
				lamp->recording.clear();
				lamp->recordingSet.clear();
			}
		}

		drawing = { lamp, 0, a_descriptor, false };
		a_original(a_light, a_descriptor, a_count, a_flags);
		drawing = {};

		std::scoped_lock guard(lock);
		if (lamp->light != a_descriptor || !lamp->sun) {
			return true;
		}
		CaptureCamera(a_descriptor->camera.get(), lamp->cameraState[0]);
		// renderMap bound and cleared its slice
		lamp->splittable = a_descriptor->clearRenderTarget;
		lamp->drawn = 1;
		FinishFrame(*lamp);
		return true;
	}

	void Written(Descriptor* a_descriptor)
	{
		if (!installed || !a_descriptor || a_descriptor->renderTarget != RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS || !a_descriptor->clearRenderTarget || a_descriptor->shadowmapIndex >= kMaxSlices) {
			return;
		}
		std::scoped_lock guard(lock);
		sliceWriter[a_descriptor->shadowmapIndex] = { nullptr, ++sliceSerial };
	}

	bool SkipPass(RE::BSRenderPass* a_pass)
	{
		auto* lamp = drawing.lamp;
		if (!lamp || !a_pass) {
			return false;
		}
		if (SkipFor(*lamp, a_pass->geometry)) {
			return true;
		}
		++lamp->passesDrawn;
		return false;
	}

	// once per frame at present
	void OnFrame()
	{
		const auto ticks = Ticks();
		const double ms = lastFrameTicks ? static_cast<double>(ticks - lastFrameTicks) / TicksPerMs() : 0.0;
		lastFrameTicks = ticks;
		const auto tag = frameTag.exchange(0, std::memory_order_relaxed);
		if (!installed) {
			return;
		}
		std::scoped_lock guard(lock);
		const auto now = std::chrono::steady_clock::now();
		Feed(lampChoice, sunChoice, tag, ms, now);
		Feed(sunChoice, lampChoice, tag, ms, now);
	}

	void Reset()
	{
		resetRequested.store(true);
	}

	bool Installed()
	{
		return installed;
	}
}
