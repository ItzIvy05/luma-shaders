#include "LampShadows.h"

#include "Features/HiZOcclusion.h"
#include "Features/TreeWind.h"
#include "Features/TreeWind/TreeShapes.h"
#include "Globals.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/VersionedRelocation.h"

namespace LampShadows
{
	namespace
	{
		enum class Mode : std::uint8_t
		{
			Full,
			Build,
			Cached
		};

		constexpr std::size_t kMaxLamps = 12;
		constexpr std::size_t kMaxCasters = 4096;
		constexpr std::uint32_t kMaxDescriptors = 2;
		constexpr std::size_t kMaxCacheBytes = 384ull << 20;
		constexpr std::uint32_t kStableFrames = 3;
		constexpr std::uint32_t kRefreshFrames = 16;
		constexpr std::uint32_t kMaxRefreshFrames = 64;
		constexpr auto kRefreshTime = std::chrono::microseconds(16667ull * kRefreshFrames);
		constexpr auto kUnseenTime = std::chrono::seconds(5);
		constexpr std::size_t kCameraBytes = sizeof(RE::NiTransform) * 2 + sizeof(float) * 16 + sizeof(RE::NiCamera::RUNTIME_DATA2);

		using CameraState = std::array<std::uint8_t, kCameraBytes>;

		struct MapState
		{
			CameraState camera{};
			std::array<std::int32_t, 4> port{};
			std::uint32_t cullingMode = 0;

			bool operator==(const MapState&) const = default;
		};

		struct LightState
		{
			RE::NiPoint3 radius{};
			float biasScale = 0.0f;
			std::array<MapState, kMaxDescriptors> maps{};

			bool operator==(const LightState&) const = default;
		};

		struct Caster
		{
			RE::NiPointer<RE::NiAVObject> object;
			const void* parent = nullptr;
			RE::NiTransform world{};
			bool hidden = false;
		};

		struct Lamp
		{
			const void* light = nullptr;
			const RE::NiLight* niLight = nullptr;
			std::uint32_t count = 0;
			std::array<RE::NiCamera*, kMaxDescriptors> cameras{};
			LightState state{};
			Mode mode = Mode::Full;
			bool started = false;
			bool failed = false;
			bool staticValid = false;
			bool unusable = false;
			std::uint32_t drawn = 0;
			std::uint32_t stable = 0;
			std::uint32_t framesSince = 0;
			std::array<std::uint32_t, kMaxDescriptors> builtPasses{};
			std::array<std::uint32_t, kMaxDescriptors> passes{};
			std::vector<Caster> statics;
			std::unordered_set<const void*> staticSet;
			std::unordered_set<const void*> movers;
			std::chrono::steady_clock::time_point builtAt{};
			std::chrono::steady_clock::time_point seen{};
			winrt::com_ptr<ID3D11Texture2D> cache;
			winrt::com_ptr<ID3D11DepthStencilView> cacheView;
			D3D11_TEXTURE2D_DESC cacheDesc{};
			DXGI_FORMAT cacheViewFormat = DXGI_FORMAT_UNKNOWN;
			ID3D11Texture2D* frameTexture = nullptr;
			std::uint32_t frameSubresource = 0;
		};

		struct DrawContext
		{
			Lamp* lamp = nullptr;
			std::uint32_t index = 0;
			Descriptor* descriptor = nullptr;
			bool split = false;
			winrt::com_ptr<ID3D11DepthStencilView> target;
		};

		std::mutex lock;
		auto& lamps = *new std::array<Lamp, kMaxLamps>();
		thread_local DrawContext drawing{};
		std::size_t cacheBytes = 0;
		std::uint32_t buildFrame = ~0u;
		bool installed = false;
		bool foreignOwner = false;
		bool ownerChecked = false;
		std::atomic<bool> resetRequested{ false };

		bool Active()
		{
			return installed && !foreignOwner && globals::features::hiZOcclusion.loaded && globals::features::hiZOcclusion.settings.shadowReuse;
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
			if (module == ModuleOf(reinterpret_cast<std::uintptr_t>(&CheckOwner))) {
				return;
			}
			if (module != ModuleOf(REL::Module::get().base())) {
				foreignOwner = true;
				logger::info("[LampShadows] {} draws the lamps' shadow maps itself, shadow reuse off", module);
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

		LightState CaptureLight(RE::BSShadowLight* a_light, std::uint32_t a_count)
		{
			LightState state{};
			state.radius = a_light->light->GetLightRuntimeData().radius;
			state.biasScale = a_light->GetRuntimeData().shadowBiasScale;
			for (std::uint32_t i = 0; i < a_count; ++i) {
				const auto& descriptor = DescriptorOf(a_light, i);
				CaptureCamera(descriptor.camera.get(), state.maps[i].camera);
				state.maps[i].port = std::bit_cast<std::array<std::int32_t, 4>>(descriptor.port);
				state.maps[i].cullingMode = descriptor.cullingMode;
			}
			return state;
		}

		std::size_t BytesOf(const D3D11_TEXTURE2D_DESC& a_desc)
		{
			const auto format = static_cast<int>(a_desc.Format);
			const auto texels = static_cast<std::size_t>(a_desc.Width) * a_desc.Height;
			if (format >= 53 && format <= 59) {
				return texels * 2;
			}
			if (format >= 19 && format <= 22) {
				return texels * 8;
			}
			return texels * 4;
		}

		void DropCache(Lamp& a_lamp)
		{
			if (a_lamp.cache) {
				cacheBytes -= BytesOf(a_lamp.cacheDesc);
			}
			a_lamp.cacheView = nullptr;
			a_lamp.cache = nullptr;
			a_lamp.staticValid = false;
		}

		void Forget(Lamp& a_lamp)
		{
			DropCache(a_lamp);
			a_lamp = {};
		}

		Lamp* Find(const void* a_light)
		{
			const auto found = std::ranges::find(lamps, a_light, &Lamp::light);
			return found != lamps.end() ? &*found : nullptr;
		}

		Lamp* FindOrCreate(const void* a_light, std::chrono::steady_clock::time_point a_now)
		{
			for (auto& lamp : lamps) {
				if (lamp.light && lamp.light != a_light && a_now - lamp.seen > kUnseenTime) {
					Forget(lamp);
				}
			}
			if (auto* lamp = Find(a_light)) {
				return lamp;
			}
			auto* lamp = Find(nullptr);
			if (lamp) {
				lamp->light = a_light;
			}
			return lamp;
		}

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
				if (object->parent != caster.parent || std::memcmp(&object->world, &caster.world, sizeof(RE::NiTransform)) != 0 || Hidden(object) != caster.hidden) {
					a_lamp.movers.insert(object);
					moved = true;
				}
			}
			return moved;
		}

		Mode Decide(Lamp& a_lamp, RE::BSShadowLight* a_light, std::chrono::steady_clock::time_point a_now)
		{
			const auto count = DescriptorCount(a_light);
			const auto* niLight = a_light->light.get();
			bool same = niLight && a_lamp.niLight == niLight && a_lamp.count == count && count > 0;
			for (std::uint32_t i = 0; same && i < count; ++i) {
				same = a_lamp.cameras[i] && a_lamp.cameras[i] == DescriptorOf(a_light, i).camera.get();
			}
			if (!same) {
				Forget(a_lamp);
				a_lamp.light = a_light;
				a_lamp.niLight = niLight;
				a_lamp.count = count;
				a_lamp.seen = a_now;
				for (std::uint32_t i = 0; i < count; ++i) {
					a_lamp.cameras[i] = DescriptorOf(a_light, i).camera.get();
				}
				return Mode::Full;
			}
			a_lamp.seen = a_now;
			if (a_lamp.started && a_lamp.mode == Mode::Build) {
				a_lamp.unusable = true;
				DropCache(a_lamp);
			}
			const auto state = CaptureLight(a_light, count);
			if (state != a_lamp.state) {
				a_lamp.state = state;
				a_lamp.stable = 0;
				a_lamp.staticValid = false;
				return Mode::Full;
			}
			++a_lamp.stable;
			++a_lamp.framesSince;
			if (a_lamp.unusable) {
				return Mode::Full;
			}
			if (a_lamp.staticValid) {
				const bool aged = a_lamp.framesSince >= kMaxRefreshFrames || (a_lamp.framesSince >= kRefreshFrames && a_now - a_lamp.builtAt >= kRefreshTime);
				if (!StaticsMoved(a_lamp) && !aged) {
					return Mode::Cached;
				}
				a_lamp.staticValid = false;
			}
			const auto frame = globals::state->frameCount;
			if (a_lamp.stable < kStableFrames || buildFrame == frame) {
				return Mode::Full;
			}
			buildFrame = frame;
			return Mode::Build;
		}

		bool Ensure(Lamp& a_lamp, ID3D11Texture2D* a_source, DXGI_FORMAT a_viewFormat)
		{
			D3D11_TEXTURE2D_DESC desc{};
			a_source->GetDesc(&desc);
			desc.ArraySize = 1;
			desc.MipLevels = 1;
			desc.MiscFlags = 0;
			if (a_lamp.cacheView && a_lamp.cacheViewFormat == a_viewFormat && std::memcmp(&a_lamp.cacheDesc, &desc, sizeof(desc)) == 0) {
				return true;
			}
			DropCache(a_lamp);
			if (cacheBytes + BytesOf(desc) > kMaxCacheBytes) {
				return false;
			}
			winrt::com_ptr<ID3D11Texture2D> texture;
			if (FAILED(globals::d3d::device->CreateTexture2D(&desc, nullptr, texture.put()))) {
				return false;
			}
			D3D11_DEPTH_STENCIL_VIEW_DESC viewDesc{};
			viewDesc.Format = a_viewFormat;
			viewDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
			winrt::com_ptr<ID3D11DepthStencilView> view;
			if (FAILED(globals::d3d::device->CreateDepthStencilView(texture.get(), &viewDesc, view.put()))) {
				return false;
			}
			Util::SetResourceName(texture.get(), "LampShadows::Statics");
			Util::SetResourceName(view.get(), "LampShadows::Statics DSV");
			a_lamp.cache = std::move(texture);
			a_lamp.cacheView = std::move(view);
			a_lamp.cacheDesc = desc;
			a_lamp.cacheViewFormat = a_viewFormat;
			cacheBytes += BytesOf(desc);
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

		bool Moving(const Lamp& a_lamp, const RE::BSRenderPass* a_pass)
		{
			auto& geometry = *a_pass->geometry;
			const auto& data = geometry.GetGeometryRuntimeData();
			if (data.skinInstance || geometry.GetType() == RE::BSGeometry::Type::kDynamicTriShape) {
				return true;
			}
			if (auto* property = data.shaderProperty.get()) {
				if (property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTreeAnim) || netimmerse_cast<RE::BSEffectShaderProperty*>(property)) {
					return true;
				}
			}
			const auto& treeWind = globals::features::treeWind;
			if (treeWind.loaded && treeWind.settings.Enabled && TreeShapes::Classify(a_pass, treeWind.settings.TreeModSupport) != TreeShapes::Kind::None) {
				return true;
			}
			return a_lamp.movers.contains(&geometry);
		}

		void Remember(Lamp& a_lamp, RE::BSGeometry* a_geometry)
		{
			if (!a_lamp.staticSet.insert(a_geometry).second) {
				return;
			}
			if (a_lamp.statics.size() >= kMaxCasters) {
				a_lamp.failed = true;
				return;
			}
			Caster caster;
			caster.object.reset(a_geometry);
			caster.parent = a_geometry->parent;
			caster.world = a_geometry->world;
			caster.hidden = Hidden(a_geometry);
			a_lamp.statics.push_back(std::move(caster));
		}

		bool BeginSplit(Lamp& a_lamp)
		{
			const auto& descriptor = *drawing.descriptor;
			const bool first = drawing.index == 0;
			if (a_lamp.failed || descriptor.renderTarget != RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS || descriptor.clearRenderTarget != first) {
				return false;
			}
			std::uint32_t subresource = 0;
			auto* texture = CurrentDepthTarget(subresource);
			if (!texture) {
				return false;
			}
			winrt::com_ptr<ID3D11RenderTargetView> color;
			globals::d3d::context->OMGetRenderTargets(1, color.put(), drawing.target.put());
			if (color || !drawing.target) {
				return false;
			}
			if (!first) {
				return texture == a_lamp.frameTexture && subresource == a_lamp.frameSubresource;
			}
			a_lamp.frameTexture = texture;
			a_lamp.frameSubresource = subresource;
			if (a_lamp.mode == Mode::Cached) {
				D3D11_TEXTURE2D_DESC desc{};
				texture->GetDesc(&desc);
				if (desc.Width != a_lamp.cacheDesc.Width || desc.Height != a_lamp.cacheDesc.Height || desc.Format != a_lamp.cacheDesc.Format) {
					return false;
				}
				CopyWhileUnbound(texture, subresource, a_lamp.cache.get(), 0);
				return true;
			}
			D3D11_DEPTH_STENCIL_VIEW_DESC viewDesc{};
			drawing.target->GetDesc(&viewDesc);
			if (!Ensure(a_lamp, texture, viewDesc.Format)) {
				return false;
			}
			CopyWhileUnbound(a_lamp.cache.get(), 0, texture, subresource);
			return true;
		}

		void FinishFrame(Lamp& a_lamp)
		{
			a_lamp.started = false;
			a_lamp.frameTexture = nullptr;
			if (a_lamp.mode == Mode::Build) {
				if (a_lamp.failed || a_lamp.statics.empty()) {
					a_lamp.unusable = true;
					a_lamp.statics.clear();
					a_lamp.staticSet.clear();
					DropCache(a_lamp);
					return;
				}
				a_lamp.builtPasses = a_lamp.passes;
				a_lamp.builtAt = std::chrono::steady_clock::now();
				a_lamp.framesSince = 0;
				a_lamp.staticValid = true;
			} else if (a_lamp.mode == Mode::Cached && (a_lamp.failed || a_lamp.passes != a_lamp.builtPasses)) {
				a_lamp.staticValid = false;
				a_lamp.stable = 0;
			}
		}

		struct BSShadowLight_RenderMap_Draw
		{
			static void thunk(RE::NiCamera* a_camera, void* a_accumulator, std::uint32_t a_flags)
			{
				if (auto* lamp = drawing.lamp; lamp && lamp->mode != Mode::Full) {
					std::scoped_lock guard(lock);
					drawing.split = BeginSplit(*lamp);
					if (!drawing.split) {
						lamp->failed = true;
					}
				}
				func(a_camera, a_accumulator, a_flags);
				drawing.split = false;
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
			logger::info("[LampShadows] Lamplighter caches the lamps' shadows itself, shadow reuse off");
			return;
		}
		if (SpsLampCache()) {
			logger::info("[LampShadows] SPS's shadow cache for static lights owns the lamps, shadow reuse off");
			return;
		}

		const auto drawCall = REL::RelocationID(100820, 107604).address() + 0x167;
		if (!Util::VersionedRelocation::IsCallTo(drawCall, REL::RelocationID(99789, 106436).address())) {
			logger::warn("[LampShadows] unexpected code in the shadow map render, shadow reuse off");
			return;
		}
		stl::write_thunk_call<BSShadowLight_RenderMap_Draw>(drawCall);
		installed = true;
		logger::info("[LampShadows] installed");
	}

	void Render(RE::BSShadowLight* a_light, Descriptor* a_descriptor, std::uint32_t* a_count, std::uint32_t a_flags, RenderFn a_original)
	{
		if (Active()) {
			CheckOwner();
		}
		const int index = Active() && IsLamp(a_light) ? IndexOf(a_light, a_descriptor) : -1;
		if (index < 0) {
			a_original(a_light, a_descriptor, a_count, a_flags);
			return;
		}

		Lamp* lamp = nullptr;
		{
			std::scoped_lock guard(lock);
			if (resetRequested.exchange(false)) {
				std::ranges::for_each(lamps, Forget);
			}
			if (index == 0) {
				const auto now = std::chrono::steady_clock::now();
				lamp = FindOrCreate(a_light, now);
				if (lamp) {
					lamp->mode = Decide(*lamp, a_light, now);
					lamp->started = true;
					lamp->failed = false;
					lamp->drawn = 0;
					lamp->passes = {};
					lamp->frameTexture = nullptr;
					if (lamp->mode == Mode::Build) {
						lamp->statics.clear();
						lamp->staticSet.clear();
					}
				}
			} else {
				lamp = Find(a_light);
				if (lamp && !lamp->started) {
					lamp = nullptr;
				}
			}
		}

		drawing = { lamp, static_cast<std::uint32_t>(index), a_descriptor };
		a_original(a_light, a_descriptor, a_count, a_flags);
		drawing = {};
		if (!lamp) {
			return;
		}

		std::scoped_lock guard(lock);
		lamp->drawn |= 1u << index;
		if (lamp->drawn == (1u << lamp->count) - 1) {
			FinishFrame(*lamp);
		}
	}

	bool DrawPass(RE::BSRenderPass* a_pass, std::uint32_t a_technique, bool a_alphaTest, std::uint32_t a_renderFlags, PassFn a_original)
	{
		if (!drawing.split || !a_pass || !a_pass->geometry) {
			return false;
		}
		auto& lamp = *drawing.lamp;
		if (lamp.mode == Mode::Cached) {
			if (!lamp.staticSet.contains(a_pass->geometry)) {
				return false;
			}
			++lamp.passes[drawing.index];
			return true;
		}
		if (Moving(lamp, a_pass)) {
			return false;
		}
		Remember(lamp, a_pass->geometry);
		++lamp.passes[drawing.index];
		a_original(a_pass, a_technique, a_alphaTest, a_renderFlags);
		globals::d3d::context->OMSetRenderTargets(0, nullptr, lamp.cacheView.get());
		a_original(a_pass, a_technique, a_alphaTest, a_renderFlags);
		globals::d3d::context->OMSetRenderTargets(0, nullptr, drawing.target.get());
		return true;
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
