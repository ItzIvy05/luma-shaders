#include "IceCover.h"

#include "Globals.h"
#include "I18n/I18n.h"
#include "SnowCover.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.ice_cover."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	IceCover::Settings,
	Enabled,
	Rivers,
	RefreezeHours,
	Opacity)

namespace
{
	constexpr float FreezeSnowAmount = 0.5f;
	// border ice reaches out over water up to ~70 cm deep by midwinter, fast reaches keep a thin rim (IceCover.hlsli)
	constexpr float MaxShelfDepth = 48.0f;
	constexpr float FastShelf = 0.35f;
	constexpr float NoLand = -1.0e6f;
	constexpr uint32_t QuadVertices = 16;
	constexpr uint32_t QuadRow = 17;
	constexpr float SeaHeightTolerance = 1.0f;
	constexpr float FlatBoundHeight = 10.0f;
	constexpr float ActorMinRadius = 48.0f;
	constexpr float ActorSurfaceReach = 8.0f;
	constexpr float FireMinRadius = 128.0f;
	constexpr float BreakReach = 4096.0f;
	constexpr float MinRefreezeHours = 1.0f;
	constexpr float MaxRefreezeHours = 48.0f;
	constexpr float MinOpacity = 0.1f;
	constexpr float CrackCellSize = 64.0f;
	constexpr float RecrackFraction = 0.5f;
	constexpr uint32_t MaxCracksPerFrame = 4;
	constexpr uint32_t LakeCrackCooldown = 3000;
	constexpr float CrackSpread = 3.0f;
	constexpr RE::FormID LakeCrackSound = 0x011B9A;  // AMBrIceLakeCrackingSD, Dawnguard.esm
	constexpr RE::FormID CrumbleSound = 0x03DDBC;    // AMBrDungeonIceCrumbleSD
	constexpr std::array TexturePaths{ "textures\\dlc01\\landscape\\icelakesnowcracks.dds", "textures\\dlc01\\landscape\\icelakesurface.dds", "textures\\dlc01\\landscape\\icelakesurface_n.dds" };

	enum BakeKernel : size_t
	{
		kSeed,
		kSpread,
		kFill,
		kSum,
		kFloodSeed,
		kFlood,
		kCrackDistance,
		kFinish,
		kSnow,
		kIce,
		kKernelCount
	};
	constexpr std::array<const char*, kKernelCount> BakeKernels{ "Seed", "Spread", "Fill", "Sum", "FloodSeed", "Flood", "CrackDistance", "Finish", "Snow", "Ice" };
	constexpr uint32_t BakeUavs = 5;
	constexpr uint32_t SpreadPasses = 64;
	constexpr uint32_t FillPasses = 8;
	constexpr uint32_t SumStride = 12;

	void RunKernel(ID3D11DeviceContext* a_context, ID3D11ComputeShader* a_shader, uint32_t a_size)
	{
		a_context->CSSetShader(a_shader, nullptr, 0);
		a_context->Dispatch(a_size / 8, a_size / 8, 1);
	}

	// jump flood ping pongs between u1 and u2 and leaves the result in u1
	void RunFlood(ID3D11DeviceContext* a_context, ID3D11ComputeShader* a_shader, ConstantBuffer& a_params, std::array<ID3D11UnorderedAccessView*, BakeUavs>& a_uavs, uint32_t a_size)
	{
		for (uint32_t step = a_size / 2; step > 0; step /= 2) {
			a_params.Update(IceCover::BakeParams{ step });
			RunKernel(a_context, a_shader, a_size);
			std::swap(a_uavs[1], a_uavs[2]);
			a_context->CSSetUnorderedAccessViews(0, BakeUavs, a_uavs.data(), nullptr);
		}
	}

	bool IsFire(RE::MagicItem* a_magic)
	{
		if (!a_magic) {
			return false;
		}
		for (const auto effect : a_magic->effects) {
			const auto base = effect ? effect->baseEffect : nullptr;
			if (base && base->IsHostile() && base->data.resistVariable == RE::ActorValue::kResistFire) {
				return true;
			}
		}
		return false;
	}

	float BoundDistanceSq(float a_minX, float a_minY, float a_maxX, float a_maxY, const RE::NiPoint3& a_eye)
	{
		const float dx = std::max({ a_minX - a_eye.x, 0.0f, a_eye.x - a_maxX });
		const float dy = std::max({ a_minY - a_eye.y, 0.0f, a_eye.y - a_maxY });
		return dx * dx + dy * dy;
	}

	void PlayAt(RE::BGSSoundDescriptorForm* a_descriptor, const RE::NiPoint3& a_position)
	{
		auto* audio = RE::BSAudioManager::GetSingleton();
		if (!a_descriptor || !audio) {
			return;
		}
		// clib passes NiPoint3 by pointer, the engine reads x y z from xmm1-3
		static REL::Relocation<bool(RE::BSSoundHandle*, float, float, float)> setPosition{ RELOCATION_ID(66370, 67631) };  // BSSoundHandle::SetPosition
		RE::BSSoundHandle handle;
		if (audio->GetSoundHandle(handle, a_descriptor, 0x10)) {
			setPosition(&handle, a_position.x, a_position.y, a_position.z);
			handle.Play();
		}
	}

	// the whole sheet booms on a fresh break, wading on through it only crumbles
	void PlayCrack(RE::NiPoint3 a_position, bool a_lakeCrack)
	{
		if (!a_lakeCrack) {
			PlayAt(RE::TESForm::LookupByID<RE::BGSSoundDescriptorForm>(CrumbleSound), a_position);
			return;
		}
		auto* dataHandler = RE::TESDataHandler::GetSingleton();
		if (!dataHandler) {
			return;
		}
		PlayAt(dataHandler->LookupForm<RE::BGSSoundDescriptorForm>(LakeCrackSound, "Dawnguard.esm"), a_position);
	}
}

struct IceCover::Hooks
{
	template <class T>
	struct Projectile_AddImpact
	{
		static RE::Projectile::ImpactData* thunk(RE::Projectile* a_projectile, RE::TESObjectREFR* a_ref, const RE::NiPoint3& a_position, const RE::NiPoint3& a_velocity, RE::hkpCollidable* a_collidable, int32_t a_arg6, uint32_t a_arg7)
		{
			auto& singleton = globals::features::snowCover.ice;
			if (a_projectile && singleton.gathering.load(std::memory_order_relaxed)) {
				const auto& data = a_projectile->GetProjectileRuntimeData();
				if (!data.explosion && IsFire(data.spell)) {
					singleton.QueueFire(a_position, FireMinRadius);
				}
			}
			return func(a_projectile, a_ref, a_position, a_velocity, a_collidable, a_arg6, a_arg7);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Explosion_Initialize
	{
		static void thunk(RE::Explosion* a_explosion)
		{
			func(a_explosion);
			auto& singleton = globals::features::snowCover.ice;
			if (!a_explosion || !singleton.gathering.load(std::memory_order_relaxed)) {
				return;
			}
			const auto object = a_explosion->GetBaseObject();
			const auto base = object ? object->As<RE::BGSExplosion>() : nullptr;
			if (!base) {
				return;
			}
			const auto& data = a_explosion->GetExplosionRuntimeData();
			RE::MagicItem* magic = data.magicCaster ? data.magicCaster->currentSpell : nullptr;
			if (!IsFire(magic) && !IsFire(base->formEnchanting)) {
				return;
			}
			const float radius = data.radius > 0.0f ? data.radius : base->data.radius;
			singleton.QueueFire(a_explosion->GetPosition(), std::max(FireMinRadius, radius));
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	static void Install()
	{
		stl::write_vfunc<0xBD, Projectile_AddImpact<RE::MissileProjectile>>(RE::VTABLE_MissileProjectile[0]);
		stl::write_vfunc<0xBD, Projectile_AddImpact<RE::BeamProjectile>>(RE::VTABLE_BeamProjectile[0]);
		stl::write_vfunc<0xBD, Projectile_AddImpact<RE::FlameProjectile>>(RE::VTABLE_FlameProjectile[0]);
		stl::write_vfunc<0xBD, Projectile_AddImpact<RE::ConeProjectile>>(RE::VTABLE_ConeProjectile[0]);
		stl::write_vfunc<0xBD, Projectile_AddImpact<RE::GrenadeProjectile>>(RE::VTABLE_GrenadeProjectile[0]);
		stl::write_vfunc<0xA2, Explosion_Initialize>(RE::VTABLE_Explosion[0]);
		logger::info("[IceCover] Installed hooks");
	}
};

void IceCover::PostPostLoad()
{
	Hooks::Install();
}

void IceCover::SetupResources()
{
	breakParams = std::make_unique<ConstantBuffer>(ConstantBufferDesc<BreakParams>(), "IceCover::BreakParams");

	D3D11_TEXTURE2D_DESC texDesc{};
	texDesc.Width = BREAK_MAP_SIZE;
	texDesc.Height = BREAK_MAP_SIZE;
	texDesc.MipLevels = 1;
	texDesc.ArraySize = 1;
	texDesc.Format = DXGI_FORMAT_R32_UINT;
	texDesc.SampleDesc.Count = 1;
	texDesc.Usage = D3D11_USAGE_DEFAULT;
	texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = texDesc.Format;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Texture2D.MipLevels = 1;

	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = texDesc.Format;
	uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;

	breakMap = std::make_unique<Texture2D>(texDesc, "IceCover::BreakMap");
	breakMap->CreateSRV(srvDesc);
	breakMap->CreateUAV(uavDesc);

	D3D11_TEXTURE2D_DESC detailDesc{};
	detailDesc.Width = DETAIL_SIZE;
	detailDesc.Height = DETAIL_SIZE;
	detailDesc.MipLevels = 0;
	detailDesc.ArraySize = 4;
	detailDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	detailDesc.SampleDesc.Count = 1;
	detailDesc.Usage = D3D11_USAGE_DEFAULT;
	detailDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
	detailDesc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;

	D3D11_SHADER_RESOURCE_VIEW_DESC detailSrvDesc{};
	detailSrvDesc.Format = detailDesc.Format;
	detailSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
	detailSrvDesc.Texture2DArray.MipLevels = static_cast<UINT>(-1);
	detailSrvDesc.Texture2DArray.ArraySize = detailDesc.ArraySize;

	D3D11_UNORDERED_ACCESS_VIEW_DESC detailUavDesc{};
	detailUavDesc.Format = detailDesc.Format;
	detailUavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
	detailUavDesc.Texture2DArray.ArraySize = detailDesc.ArraySize;

	detailMap = std::make_unique<Texture2D>(detailDesc, "IceCover::DetailMap");
	detailMap->CreateSRV(detailSrvDesc);
	detailMap->CreateUAV(detailUavDesc);
}

void IceCover::ClearShaderCache()
{
	breakCS = nullptr;
	baked = false;
	bakeFailed = false;
}

ID3D11ComputeShader* IceCover::GetBreakCS()
{
	if (!breakCS) {
		breakCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\IceCover\\IceCoverBreakCS.hlsl", {}, "cs_5_0")));
	}
	return breakCS.get();
}

bool IceCover::LoadTextures()
{
	for (size_t i = 0; i < TexturePaths.size(); ++i) {
		RE::NiPointer<RE::NiTexture> texture;
		RE::BSShaderManager::GetTexture(TexturePaths[i], true, texture, false);
		if (!texture || texture->GetRTTI() != globals::rtti::NiSourceTextureRTTI.get()) {
			logger::error("[IceCover] Could not load {}", TexturePaths[i]);
			return false;
		}
		const auto source = static_cast<RE::NiSourceTexture*>(texture.get());
		if (!source->rendererTexture || !source->rendererTexture->resourceView) {
			logger::error("[IceCover] {} has no shader view", TexturePaths[i]);
			return false;
		}
		textures[i] = RE::NiPointer(source);
	}
	return true;
}

// shards and snow drift are worked out once here so the water shader only reads them
bool IceCover::Bake()
{
	std::array<winrt::com_ptr<ID3D11ComputeShader>, kKernelCount> kernels;
	for (size_t i = 0; i < kKernelCount; ++i) {
		kernels[i].attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\IceCover\\IceCoverBakeCS.hlsl", {}, "cs_5_0", BakeKernels[i])));
		if (!kernels[i]) {
			logger::error("[IceCover] Could not compile bake kernel {}", BakeKernels[i]);
			return false;
		}
	}

	D3D11_TEXTURE2D_DESC texDesc{};
	texDesc.Width = DETAIL_SIZE;
	texDesc.Height = DETAIL_SIZE;
	texDesc.MipLevels = 1;
	texDesc.ArraySize = 1;
	texDesc.Format = DXGI_FORMAT_R32_UINT;
	texDesc.SampleDesc.Count = 1;
	texDesc.Usage = D3D11_USAGE_DEFAULT;
	texDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;

	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = texDesc.Format;
	uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;

	std::array<std::unique_ptr<Texture2D>, 3> scratch;
	for (auto& texture : scratch) {
		texture = std::make_unique<Texture2D>(texDesc, "IceCover::Bake");
		texture->CreateUAV(uavDesc);
	}

	D3D11_BUFFER_DESC sumsDesc{};
	sumsDesc.ByteWidth = DETAIL_SIZE * DETAIL_SIZE * SumStride;
	sumsDesc.Usage = D3D11_USAGE_DEFAULT;
	sumsDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	sumsDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;

	D3D11_UNORDERED_ACCESS_VIEW_DESC sumsUavDesc{};
	sumsUavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
	sumsUavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	sumsUavDesc.Buffer.NumElements = sumsDesc.ByteWidth / 4;
	sumsUavDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;

	Buffer sums(sumsDesc, nullptr, "IceCover::BakeSums");
	sums.CreateUAV(sumsUavDesc);

	ConstantBuffer params(ConstantBufferDesc<BakeParams>(), "IceCover::BakeParams");

	auto context = globals::d3d::context;
	ID3D11ShaderResourceView* nullSrv = nullptr;
	context->PSSetShaderResources(DETAIL_SLOT, 1, &nullSrv);
	std::array<ID3D11ShaderResourceView*, 3> sources{ textures[0]->rendererTexture->resourceView, textures[1]->rendererTexture->resourceView, textures[2]->rendererTexture->resourceView };
	context->CSSetShaderResources(0, static_cast<UINT>(sources.size()), sources.data());
	ID3D11Buffer* buffer = params.CB();
	context->CSSetConstantBuffers(0, 1, &buffer);
	std::array<ID3D11UnorderedAccessView*, BakeUavs> uavs{ scratch[0]->uav.get(), scratch[1]->uav.get(), scratch[2]->uav.get(), sums.uav.get(), detailMap->uav.get() };
	context->CSSetUnorderedAccessViews(0, BakeUavs, uavs.data(), nullptr);

	globals::profiler->BeginPass("IceCover::Bake");
	RunKernel(context, kernels[kSeed].get(), DETAIL_SIZE);
	for (uint32_t i = 0; i < SpreadPasses; ++i) {
		RunKernel(context, kernels[kSpread].get(), DETAIL_SIZE);
	}
	for (uint32_t i = 0; i < FillPasses; ++i) {
		RunKernel(context, kernels[kFill].get(), DETAIL_SIZE);
	}
	RunKernel(context, kernels[kSum].get(), DETAIL_SIZE);
	// seed left the crack art texels in u2, flood from them first
	std::swap(uavs[1], uavs[2]);
	context->CSSetUnorderedAccessViews(0, BakeUavs, uavs.data(), nullptr);
	RunFlood(context, kernels[kFlood].get(), params, uavs, DETAIL_SIZE);
	RunKernel(context, kernels[kCrackDistance].get(), DETAIL_SIZE);
	RunKernel(context, kernels[kFloodSeed].get(), DETAIL_SIZE);
	RunFlood(context, kernels[kFlood].get(), params, uavs, DETAIL_SIZE);
	RunKernel(context, kernels[kFinish].get(), DETAIL_SIZE);
	RunKernel(context, kernels[kSnow].get(), DETAIL_SIZE);
	RunKernel(context, kernels[kIce].get(), DETAIL_SIZE);
	globals::profiler->EndPass();

	context->CSSetShader(nullptr, nullptr, 0);
	std::array<ID3D11UnorderedAccessView*, BakeUavs> nullUavs{};
	context->CSSetUnorderedAccessViews(0, BakeUavs, nullUavs.data(), nullptr);
	std::array<ID3D11ShaderResourceView*, 3> nullSources{};
	context->CSSetShaderResources(0, static_cast<UINT>(nullSources.size()), nullSources.data());
	ID3D11Buffer* nullBuffer = nullptr;
	context->CSSetConstantBuffers(0, 1, &nullBuffer);
	context->GenerateMips(detailMap->srv.get());
	return true;
}

void IceCover::GameLoaded()
{
	clearBreakMap = true;
}

void IceCover::QueueFire(const RE::NiPoint3& a_position, float a_radius)
{
	std::scoped_lock lock(fireLock);
	if (fires.size() < MAX_FIRES) {
		fires.emplace_back(a_position.x, a_position.y, a_position.z, a_radius);
	}
}

IceCover::PerFrame IceCover::GetCommonBufferData()
{
	if (!globals::features::snowCover.loaded || globals::state->isLoadingMenuOpen) {
		return {};
	}
	if (frame.IsNewFrame()) {
		UpdateFrame();
	}
	return perFrame;
}

void IceCover::PruneCells(const RE::Calendar& a_calendar)
{
	const float hour = std::floor(a_calendar.GetHoursPassed());
	if (hour == lastHour) {
		return;
	}
	lastHour = hour;
	const float hours = a_calendar.GetHoursPassed();
	for (auto it = brokenCells.begin(); it != brokenCells.end();) {
		if (hours - it->second > settings.RefreezeHours) {
			it = brokenCells.erase(it);
		} else {
			++it;
		}
	}
}

void IceCover::UpdateFrame()
{
	perFrame.LakeCount = 0;
	lakes.clear();
	stamps.clear();
	cracksThisFrame = 0;
	if (clearBreakMap) {
		brokenCells.clear();
	}
	const auto* calendar = globals::game::calendar;
	auto* waterSystem = RE::TESWaterSystem::GetSingleton();
	auto* player = globals::game::player;
	// the season comes from snow cover: a lake freezes once its seasonal snow line covers it
	const bool active = (settings.Enabled || settings.Rivers) && calendar && waterSystem && player && !Util::IsInterior();
	if (active) {
		PruneCells(*calendar);
	} else {
		lastHour = -1.0f;
	}
	if (active) {
		// the map follows the player, the render camera jumps around while menus draw
		auto* worldSpace = player->GetWorldspace();
		if (worldSpace != lastWorldSpace) {
			lastWorldSpace = worldSpace;
			clearBreakMap = true;
		}
		const auto anchor = player->GetPosition();
		GatherLakes(*waterSystem, anchor);
		if (std::ranges::any_of(lakes, std::bind_front(std::less_equal<float>{}, 0.0f), &Lake::shelf)) {
			UpdateLand();
		}
		if (!lakes.empty()) {
			perFrame.Origin[0] = static_cast<int32_t>(std::floor(anchor.x / BREAK_TEXEL_SIZE)) - BREAK_MAP_SIZE / 2;
			perFrame.Origin[1] = static_cast<int32_t>(std::floor(anchor.y / BREAK_TEXEL_SIZE)) - BREAK_MAP_SIZE / 2;
			GatherActors(anchor);
		}
	}
	DrainFires();
	gathering.store(!lakes.empty(), std::memory_order_relaxed);
	if (lakes.empty()) {
		return;
	}
	perFrame.LakeCount = static_cast<uint>(lakes.size());
	perFrame.Hours = calendar->GetHoursPassed();
	perFrame.RefreezeHours = settings.RefreezeHours;
	perFrame.Opacity = settings.Opacity;
	for (uint32_t i = 0; i < lakes.size(); ++i) {
		perFrame.LakeBounds[i] = lakes[i].bounds;
		(&perFrame.LakeHeights[i / 4].x)[i % 4] = lakes[i].height;
		(&perFrame.LakeShelves[i / 4].x)[i % 4] = lakes[i].shelf;
	}
}

// terrain heights of the loaded cells, read the way TES::GetLandHeight does (13198/13344)
void IceCover::UpdateLand()
{
	const auto grid = Util::GetExteriorGrid();
	if (!grid) {
		perFrame.LandSize = 0;
		return;
	}
	const bool dirty = landDirty.exchange(false, std::memory_order_relaxed);
	const bool moved = grid->originX != landGrid.originX || grid->originY != landGrid.originY || grid->width != landGrid.width;
	if (!dirty && !moved) {
		return;
	}
	landGrid = *grid;
	const uint32_t size = grid->width * LAND_CELL_VERTICES + 1;
	landHeights.assign(static_cast<size_t>(size) * size, NoLand);
	for (uint32_t cellY = 0; cellY < grid->width; ++cellY) {
		for (uint32_t cellX = 0; cellX < grid->width; ++cellX) {
			const auto* land = Util::GetLoadedLand(*grid, cellX, cellY);
			if (!land) {
				continue;
			}
			const auto& data = *land->loadedData;
			// every vertex is stored above a base height, LoadedLandData::unk49C0
			const float base = std::bit_cast<float>(static_cast<uint32_t>(data.unk49C0));
			for (uint32_t row = 0; row <= LAND_CELL_VERTICES; ++row) {
				const uint32_t quadY = std::min(row / QuadVertices, 1u);
				for (uint32_t column = 0; column <= LAND_CELL_VERTICES; ++column) {
					const uint32_t quadX = std::min(column / QuadVertices, 1u);
					const uint32_t vertex = (row - quadY * QuadVertices) * QuadRow + column - quadX * QuadVertices;
					landHeights[static_cast<size_t>(cellY * LAND_CELL_VERTICES + row) * size + cellX * LAND_CELL_VERTICES + column] = base + data.heights[quadX + quadY * 2][vertex];
				}
			}
		}
	}
	perFrame.LandOrigin[0] = grid->originX * static_cast<int32_t>(LAND_CELL_VERTICES);
	perFrame.LandOrigin[1] = grid->originY * static_cast<int32_t>(LAND_CELL_VERTICES);
	perFrame.LandSize = size;
	landUpload = true;
}

void IceCover::UploadLand()
{
	if (!landUpload) {
		return;
	}
	landUpload = false;
	const uint32_t size = perFrame.LandSize;
	if (!landMap || landMap->desc.Width != size) {
		D3D11_TEXTURE2D_DESC texDesc{};
		texDesc.Width = size;
		texDesc.Height = size;
		texDesc.MipLevels = 1;
		texDesc.ArraySize = 1;
		texDesc.Format = DXGI_FORMAT_R32_FLOAT;
		texDesc.SampleDesc.Count = 1;
		texDesc.Usage = D3D11_USAGE_DEFAULT;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = texDesc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;

		landMap = std::make_unique<Texture2D>(texDesc, "IceCover::LandMap");
		landMap->CreateSRV(srvDesc);
	}
	globals::d3d::context->UpdateSubresource(landMap->resource.get(), 0, nullptr, landHeights.data(), size * sizeof(float), 0);
}

// a river only freezes along its banks, where the bed is shallower than the shelf
bool IceCover::IsOnIce(const Lake& a_lake, float a_x, float a_y, float a_shelfScale) const
{
	if (a_lake.shelf < 0.0f) {
		return true;
	}
	float land = 0.0f;
	if (!globals::game::tes || !globals::game::tes->GetLandHeight(RE::NiPoint3(a_x, a_y, a_lake.height), land)) {
		return false;
	}
	return a_lake.height - land <= a_lake.shelf * a_shelfScale;
}

void IceCover::GatherLakes(RE::TESWaterSystem& a_waterSystem, const RE::NiPoint3& a_eye)
{
	const auto* worldSpace = a_waterSystem.worldSpace;
	const float seaHeight = worldSpace ? worldSpace->GetDefaultWaterHeight() : -RE::NI_INFINITY;
	{
		RE::BSSpinLockGuard guard(a_waterSystem.lock);
		for (const auto& object : a_waterSystem.waterObjects) {
			if (!object || !object->shape || !object->waterType) {
				continue;
			}
			// flowmap water is a river, it only freezes along the banks
			const bool river = object->waterType->flags.any(RE::TESWaterForm::Flag::kEnableFlowmap);
			if (river ? !settings.Rivers : !settings.Enabled) {
				continue;
			}
			const auto& bound = object->shape->worldBound;
			if (std::abs(bound.center.z - seaHeight) < SeaHeightTolerance) {
				continue;
			}
			if (object->multiBounds.empty()) {
				AddLake(bound.center.x - bound.radius, bound.center.y - bound.radius, bound.center.x + bound.radius, bound.center.y + bound.radius, bound.center.z, a_eye, river);
				continue;
			}
			for (const auto& multiBound : object->multiBounds) {
				if (multiBound && multiBound->size.z <= FlatBoundHeight) {
					AddLake(multiBound->center.x - multiBound->size.x, multiBound->center.y - multiBound->size.y, multiBound->center.x + multiBound->size.x, multiBound->center.y + multiBound->size.y, multiBound->center.z, a_eye, river);
				}
			}
		}
	}
	if (lakes.size() > MAX_LAKES) {
		std::ranges::nth_element(lakes, lakes.begin() + MAX_LAKES, std::less{}, &Lake::distanceSq);
		lakes.resize(MAX_LAKES);
	}
}

void IceCover::AddLake(float a_minX, float a_minY, float a_maxX, float a_maxY, float a_height, const RE::NiPoint3& a_eye, bool a_river)
{
	const auto snow = globals::features::snowCover.SeasonalSnowAt(RE::NiPoint3((a_minX + a_maxX) * 0.5f, (a_minY + a_maxY) * 0.5f, a_height));
	if (!snow || *snow < FreezeSnowAmount) {
		return;
	}
	// the shelf grows out from the banks as the winter deepens past the point where lakes freeze
	const float shelf = a_river ? MaxShelfDepth * std::clamp((*snow - FreezeSnowAmount) / (1.0f - FreezeSnowAmount), 0.0f, 1.0f) : -1.0f;
	if (a_river && shelf <= 0.0f) {
		return;
	}
	lakes.push_back({ float4(a_minX, a_minY, a_maxX, a_maxY), a_height, BoundDistanceSq(a_minX, a_minY, a_maxX, a_maxY, a_eye), shelf });
}

const IceCover::Lake* IceCover::FindLake(float a_x, float a_y) const
{
	for (const auto& lake : lakes) {
		if (a_x >= lake.bounds.x && a_y >= lake.bounds.y && a_x <= lake.bounds.z && a_y <= lake.bounds.w) {
			return &lake;
		}
	}
	return nullptr;
}

void IceCover::GatherActors(const RE::NiPoint3& a_eye)
{
	if (const auto processLists = RE::ProcessLists::GetSingleton()) {
		for (auto& handle : processLists->highActorHandles) {
			AddActor(handle.get().get(), a_eye);
		}
	}
	AddActor(globals::game::player, a_eye);
}

void IceCover::AddActor(RE::Actor* a_actor, const RE::NiPoint3& a_eye)
{
	if (!a_actor || !a_actor->Is3DLoaded()) {
		return;
	}
	const auto position = a_actor->GetPosition();
	if (position.GetSquaredDistance(a_eye) > BreakReach * BreakReach) {
		return;
	}
	const auto lake = FindLake(position.x, position.y);
	if (!lake || position.z > lake->height + ActorSurfaceReach || position.z + a_actor->GetHeight() < lake->height || !IsOnIce(*lake, position.x, position.y, 1.0f)) {
		return;
	}
	const auto boundMin = a_actor->GetBoundMin();
	const auto boundMax = a_actor->GetBoundMax();
	AddStamp(position.x, position.y, std::max(ActorMinRadius, std::max(boundMax.x - boundMin.x, boundMax.y - boundMin.y)));
	// past the thin rim of a fast reach the shader may show open water, so it stays quiet there
	if (IsOnIce(*lake, position.x, position.y, FastShelf)) {
		Crack(RE::NiPoint3(position.x, position.y, lake->height));
	}
}

void IceCover::DrainFires()
{
	std::vector<float4> drained;
	{
		std::scoped_lock lock(fireLock);
		drained.swap(fires);
	}
	for (const auto& fire : drained) {
		const auto lake = FindLake(fire.x, fire.y);
		if (lake && std::abs(fire.z - lake->height) <= fire.w && IsOnIce(*lake, fire.x, fire.y, 1.0f)) {
			AddStamp(fire.x, fire.y, fire.w);
			if (IsOnIce(*lake, fire.x, fire.y, FastShelf)) {
				Crack(RE::NiPoint3(fire.x, fire.y, lake->height));
			}
		}
	}
}

void IceCover::AddStamp(float a_x, float a_y, float a_radius)
{
	if (stamps.size() < MAX_STAMPS) {
		// cracks run out past the hole, the water shader only opens the inner part
		stamps.emplace_back(a_x / BREAK_TEXEL_SIZE - static_cast<float>(perFrame.Origin[0]), a_y / BREAK_TEXEL_SIZE - static_cast<float>(perFrame.Origin[1]), a_radius * CrackSpread / BREAK_TEXEL_SIZE, 1.0f);
	}
}

// a sound only where the ice was still whole, so standing in a hole stays quiet
void IceCover::Crack(const RE::NiPoint3& a_position)
{
	const float hours = globals::game::calendar->GetHoursPassed();
	const auto key = (static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(std::floor(a_position.x / CrackCellSize)))) << 32) | static_cast<uint32_t>(static_cast<int32_t>(std::floor(a_position.y / CrackCellSize)));
	const auto [cell, inserted] = brokenCells.try_emplace(key, hours);
	const bool whole = inserted || hours - cell->second > settings.RefreezeHours * RecrackFraction;
	cell->second = hours;
	if (!whole || cracksThisFrame >= MaxCracksPerFrame) {
		return;
	}
	if (auto* tasks = SKSE::GetTaskInterface()) {
		const uint32_t now = RE::GetDurationOfApplicationRunTime();
		const bool lakeCrack = now - lastLakeCrack >= LakeCrackCooldown;
		if (lakeCrack) {
			lastLakeCrack = now;
		}
		tasks->AddTask(std::bind_front(PlayCrack, a_position, lakeCrack));
		++cracksThisFrame;
	}
}

void IceCover::Prepass()
{
	if (!globals::features::snowCover.loaded || perFrame.LakeCount == 0) {
		return;
	}
	if (!texturesLoaded && !texturesFailed) {
		texturesLoaded = LoadTextures();
		texturesFailed = !texturesLoaded;
	}
	if (!texturesLoaded) {
		return;
	}
	if (!baked && !bakeFailed) {
		baked = Bake();
		bakeFailed = !baked;
	}
	if (!baked) {
		return;
	}
	UploadLand();
	UpdateBreakMap();
	BindTextures();
}

void IceCover::UpdateBreakMap()
{
	const bool moved = perFrame.Origin[0] != previousOrigin[0] || perFrame.Origin[1] != previousOrigin[1];
	if (!moved && stamps.empty() && !clearBreakMap) {
		return;
	}
	auto shader = GetBreakCS();
	if (!shader) {
		return;
	}
	BreakParams params{};
	params.Origin[0] = perFrame.Origin[0];
	params.Origin[1] = perFrame.Origin[1];
	params.PreviousOrigin[0] = previousOrigin[0];
	params.PreviousOrigin[1] = previousOrigin[1];
	params.Hours = perFrame.Hours;
	params.RefreezeHours = perFrame.RefreezeHours;
	params.StampCount = static_cast<uint>(stamps.size());
	params.Clear = clearBreakMap;
	std::ranges::copy(stamps, params.Stamps);
	breakParams->Update(params);

	auto context = globals::d3d::context;
	ID3D11ShaderResourceView* nullSrv = nullptr;
	context->PSSetShaderResources(BREAK_MAP_SLOT, 1, &nullSrv);
	ID3D11Buffer* buffer = breakParams->CB();
	context->CSSetConstantBuffers(0, 1, &buffer);
	ID3D11UnorderedAccessView* uav = breakMap->uav.get();
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetShader(shader, nullptr, 0);
	globals::profiler->BeginPass("IceCover::Break");
	context->Dispatch(BREAK_MAP_SIZE / 8, BREAK_MAP_SIZE / 8, 1);
	globals::profiler->EndPass();
	context->CSSetShader(nullptr, nullptr, 0);
	ID3D11UnorderedAccessView* nullUav = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	ID3D11Buffer* nullBuffer = nullptr;
	context->CSSetConstantBuffers(0, 1, &nullBuffer);

	previousOrigin[0] = perFrame.Origin[0];
	previousOrigin[1] = perFrame.Origin[1];
	clearBreakMap = false;
	stamps.clear();
}

void IceCover::BindTextures()
{
	auto context = globals::d3d::context;
	ID3D11ShaderResourceView* breakView = breakMap->srv.get();
	context->PSSetShaderResources(BREAK_MAP_SLOT, 1, &breakView);
	ID3D11ShaderResourceView* detailView = detailMap->srv.get();
	context->PSSetShaderResources(DETAIL_SLOT, 1, &detailView);
	ID3D11ShaderResourceView* cracks = textures[0]->rendererTexture->resourceView;
	context->PSSetShaderResources(CRACKS_SLOT, 1, &cracks);
	ID3D11ShaderResourceView* landView = landMap ? landMap->srv.get() : nullptr;
	context->PSSetShaderResources(LAND_SLOT, 1, &landView);
}

void IceCover::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Frozen lakes"), &settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Still lakes and ponds freeze while the seasonal snow line covers them. Actors and fire spells break the ice."));
	}

	ImGui::Checkbox(T(TKEY("rivers"), "Frozen river banks"), &settings.Rivers);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("rivers_tooltip"), "Ice grows out from river banks over shallow water and widens as winter deepens. Fast water keeps only a thin rim."));
	}

	ImGui::SliderFloat(T(TKEY("refreeze"), "Refreeze time"), &settings.RefreezeHours, MinRefreezeHours, MaxRefreezeHours, "%.1f h", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("refreeze_tooltip"), "Game hours a hole needs to freeze over again."));
	}

	ImGui::SliderFloat(T(TKEY("opacity"), "Ice opacity"), &settings.Opacity, MinOpacity, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("opacity_tooltip"), "How much of the water the ice hides. Lower values show more of the water below."));
	}
}

void IceCover::LoadSettings(const json& a_json)
{
	settings = a_json;
	settings.RefreezeHours = std::clamp(settings.RefreezeHours, MinRefreezeHours, MaxRefreezeHours);
	settings.Opacity = std::clamp(settings.Opacity, MinOpacity, 1.0f);
	lastHour = -1.0f;
}

void IceCover::SaveSettings(json& o_json)
{
	o_json = settings;
}

void IceCover::RestoreDefaultSettings()
{
	settings = {};
	lastHour = -1.0f;
}

#undef I18N_KEY_PREFIX
