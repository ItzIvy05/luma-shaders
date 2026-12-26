#include "IceCover.h"

#include "Globals.h"
#include "GrassOptimizations/GrassMeshLibrary.h"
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
	ShoreDepth,
	RefreezeHours,
	Opacity)

namespace
{
	constexpr float FreezeSnowAmount = 0.5f;
	// border ice reaches out over water up to the shore depth by midwinter, fast reaches keep a thin rim (IceCover.hlsli)
	constexpr float MinShoreDepth = 16.0f;
	constexpr float MaxShoreDepth = 512.0f;
	constexpr float FastShelf = 0.35f;
	// placed water is traced four times finer than the land, matches WaterScale in IceCover.hlsli
	constexpr uint32_t WaterScale = 4;
	// a cell before the grid's first row or column, its block has no edge slope from it (IceCoverLandCS.hlsl)
	constexpr uint32_t NoSlot = 0xFFFF;
	constexpr float SeaHeightTolerance = 1.0f;
	constexpr float LakeLevelTolerance = 1.0f;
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
	// under MinShardThreshold in IceCover.hlsli, so a walker cracks the ice and never opens a hole
	constexpr float WalkerCrack = 0.7f;
	constexpr float FireBreak = 1.0f;
	constexpr float ThinIceBreak = 1.0f;
	// actors this far over the ice still get probed, so a jump lands back on it
	constexpr float FootingReach = 256.0f;
	// a probe stands for its actor until they move this far from it, past that the readback is too old
	constexpr float FootingDrift = 64.0f;
	// seconds of running the drift allows for, a few frames of read back at low frame rates
	constexpr float MaxFootingAge = 0.25f;
	// the floor top sits on the lip IceCover.hlsli draws above the waterline (Freeboard)
	constexpr float Freeboard = 0.6f;
	constexpr float FloorHalfDepth = 8.0f;
	// a walker this far under the sheet steps up onto it, deeper is wading under the ice
	constexpr float FloorStep = 16.0f;
	constexpr uint8_t KeyframedMotion = 4;  // hkpMotion::MotionType
	constexpr size_t BoxShapeSize = 0x28;   // bhkBoxShape
	constexpr RE::FormID LakeCrackSound = 0x011B9A;  // AMBrIceLakeCrackingSD, Dawnguard.esm
	constexpr RE::FormID CrumbleSound = 0x03DDBC;    // AMBrDungeonIceCrumbleSD
	constexpr const char* CrackPath = "textures\\dlc01\\landscape\\icelakesnowcracks.dds";
	constexpr std::array<std::array<const char*, 3>, 3> IceTextureSets{ {
		{ "textures\\pbr\\dlc01\\landscape\\icelakesurface.dds", "textures\\pbr\\dlc01\\landscape\\icelakesurface_n.dds", "textures\\pbr\\dlc01\\landscape\\icelakesurface_rmaos.dds" },
		{ "textures\\dlc01\\landscape\\icelakesurface.dds", "textures\\dlc01\\landscape\\icelakesurface_n.dds", "textures\\dlc01\\landscape\\icelakesurface_m.dds" },
		{ "textures\\dlc01\\landscape\\icelakesurface.dds", "textures\\dlc01\\landscape\\icelakesurface_n.dds", nullptr },
	} };
	constexpr std::array IceTextureSetNames{ "PBR", "Complex Material", "vanilla" };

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

	enum LandKernel : size_t
	{
		kClear,
		kTrace,
		kBox,
		kResolve,
		kLandKernelCount
	};
	constexpr std::array<const char*, kLandKernelCount> LandKernels{ "Clear", "Trace", "Box", "Resolve" };
	constexpr uint32_t BakeUavs = 5;
	constexpr uint32_t SpreadPasses = 64;
	constexpr uint32_t FillPasses = 8;
	constexpr uint32_t SumStride = 12;

	// one dispatch of the bake, the jump flood step it reads and whether u1 and u2 swap after it
	struct BakePass
	{
		BakeKernel kernel;
		uint32_t step;
		bool swap;
	};

	// jump flood ping pongs between u1 and u2 and leaves the result in u1
	void AddFlood(std::vector<BakePass>& a_passes, uint32_t a_size)
	{
		for (uint32_t step = a_size / 2; step > 0; step /= 2) {
			a_passes.push_back({ kFlood, step, true });
		}
	}

	// seed leaves the crack art texels in u2, so the swap after sum floods from them first
	std::vector<BakePass> MakeBakePasses(uint32_t a_size)
	{
		std::vector<BakePass> passes{ { kSeed, 0, false } };
		for (uint32_t i = 0; i < SpreadPasses; ++i) {
			passes.push_back({ kSpread, 0, false });
		}
		for (uint32_t i = 0; i < FillPasses; ++i) {
			passes.push_back({ kFill, 0, false });
		}
		passes.push_back({ kSum, 0, true });
		AddFlood(passes, a_size);
		passes.push_back({ kCrackDistance, 0, false });
		passes.push_back({ kFloodSeed, 0, false });
		AddFlood(passes, a_size);
		passes.push_back({ kFinish, 0, false });
		passes.push_back({ kSnow, 0, false });
		passes.push_back({ kIce, 0, false });
		return passes;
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

	// every vertex is stored above a base height, LoadedLandData::unk49C0, as TES::GetLandHeight (13198/13344) reads it
	float LandBase(const RE::TESObjectLAND& a_land)
	{
		return std::bit_cast<float>(static_cast<uint32_t>(a_land.loadedData->unk49C0));
	}

	// a grid cell's land by the rule TES::GetLandHeight (13198/13344) reads heights with, built through attached, so the cells kept loaded through an interior count before they attach again
	constexpr uint8_t BuiltCellState = 3;  // TESObjectCELL::CellState::kBuilding3D

	const RE::TESObjectLAND* GetGridLand(const Util::ExteriorGrid& a_grid, uint32_t a_x, uint32_t a_y)
	{
		const RE::NiPoint3 center{ (static_cast<float>(a_grid.originX + static_cast<int32_t>(a_x)) + 0.5f) * Util::ExteriorCellSize, (static_cast<float>(a_grid.originY + static_cast<int32_t>(a_y)) + 0.5f) * Util::ExteriorCellSize, 0.0f };
		const auto* cell = globals::game::tes->GetCell(center);
		if (!cell || cell->cellState.underlying() < BuiltCellState || !cell->IsExteriorCell() || !cell->GetRuntimeData().worldSpace) {
			return nullptr;
		}
		const auto* land = cell->GetRuntimeData().cellLand;
		if (!land || !land->loadedData) {
			return nullptr;
		}
		return land;
	}

	// a raw view of the first bytes of an engine buffer, copied on the gpu
	std::unique_ptr<Buffer> CopyBuffer(ID3D11Buffer& a_source, uint32_t a_bytes, const char* a_name)
	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = (a_bytes + 3) & ~3u;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		auto buffer = std::make_unique<Buffer>(desc, nullptr, a_name);

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
		srvDesc.BufferEx.NumElements = desc.ByteWidth / 4;
		srvDesc.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
		buffer->CreateSRV(srvDesc);

		const D3D11_BOX box{ 0, 0, 0, a_bytes, 1, 1 };
		globals::d3d::context->CopySubresourceRegion(buffer->resource.get(), 0, 0, 0, 0, &a_source, 0, &box);
		return buffer;
	}

	// bhkRigidBodyCinfo, its hkpRigidBodyCinfo starts at 0x30 and the body ctor copies the filter and shape into it
	struct alignas(16) RigidBodyCinfo
	{
		uint32_t collisionFilterInfo;     // 00
		uint32_t pad04;                   // 04
		RE::hkReferencedObject* shape;    // 08
		std::byte unk10[0x40];            // 10
		RE::hkVector4 position;           // 50
		std::byte unk60[0x9C];            // 60
		uint8_t motionType;               // FC
		std::byte unkFD[0x13];            // FD
	};
	static_assert(offsetof(RigidBodyCinfo, position) == 0x50);
	static_assert(offsetof(RigidBodyCinfo, motionType) == 0xFC);
	static_assert(sizeof(RigidBodyCinfo) == 0x110);

	RE::bhkShape* CreateBoxShape(const RE::hkVector4& a_halfExtents)
	{
		static REL::Relocation<RE::bhkShape*(RE::bhkShape*, const RE::hkVector4&)> ctor{ RELOCATION_ID(19455, 19879) };  // bhkBoxShape::bhkBoxShape
		auto* shape = static_cast<RE::bhkShape*>(RE::malloc(BoxShapeSize));
		if (!shape) {
			return nullptr;
		}
		return ctor(shape, a_halfExtents);
	}

	// keyframed, so moving it under a walker each frame stays cheap
	RE::bhkRigidBody* CreateFloorBody(RE::bhkShape& a_shape, const RE::hkVector4& a_position)
	{
		static REL::Relocation<RigidBodyCinfo*(RigidBodyCinfo*)> cinfoCtor{ RELOCATION_ID(76222, 78042) };  // bhkRigidBodyCinfo::bhkRigidBodyCinfo
		static REL::Relocation<RE::bhkRigidBody*(RE::bhkRigidBody*, RigidBodyCinfo*)> bodyCtor{ RELOCATION_ID(19457, 19880) };  // bhkRigidBody::bhkRigidBody
		RigidBodyCinfo cinfo;
		cinfoCtor(&cinfo);
		cinfo.collisionFilterInfo = static_cast<uint32_t>(RE::COL_LAYER::kStatic);
		cinfo.shape = a_shape.referencedObject.get();
		cinfo.position = a_position;
		cinfo.motionType = KeyframedMotion;
		auto* body = static_cast<RE::bhkRigidBody*>(RE::malloc(sizeof(RE::bhkRigidBody)));
		if (!body) {
			return nullptr;
		}
		return bodyCtor(body, &cinfo);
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
				// a blast also goes off where it lands, often the bed under deep water, so its flight is queued too
				if (IsFire(data.spell)) {
					singleton.QueueFire(a_position, a_velocity, data.explosion ? std::max(FireMinRadius, data.explosion->data.radius) : FireMinRadius);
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
			singleton.QueueFire(a_explosion->GetPosition(), RE::NiPoint3(), std::max(FireMinRadius, radius));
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

void IceCover::DataLoaded()
{
	texturesLoaded = LoadTextures();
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

	probeParams = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ProbeParams>(), "IceCover::ProbeParams");

	D3D11_BUFFER_DESC probeDesc{};
	probeDesc.ByteWidth = sizeof(float) * MAX_PROBES;
	probeDesc.Usage = D3D11_USAGE_DEFAULT;
	probeDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	probeBuffer = std::make_unique<Buffer>(probeDesc, nullptr, "IceCover::Probes");

	D3D11_UNORDERED_ACCESS_VIEW_DESC probeUavDesc{};
	probeUavDesc.Format = DXGI_FORMAT_R32_FLOAT;
	probeUavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	probeUavDesc.Buffer.NumElements = MAX_PROBES;
	probeBuffer->CreateUAV(probeUavDesc);

	probeDesc.Usage = D3D11_USAGE_STAGING;
	probeDesc.BindFlags = 0;
	probeDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	for (auto& staging : probeStaging) {
		DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&probeDesc, nullptr, staging.put()));
		Util::SetResourceName(staging.get(), "IceCover::ProbeReadback");
	}

	landParams = std::make_unique<ConstantBuffer>(ConstantBufferDesc<LandParams>(), "IceCover::LandParams");

	D3D11_BUFFER_DESC heightsDesc{};
	heightsDesc.ByteWidth = sizeof(float) * LAND_CELL_HEIGHTS * MAX_LAND_BLOCKS;
	heightsDesc.Usage = D3D11_USAGE_DEFAULT;
	heightsDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	landHeights = std::make_unique<Buffer>(heightsDesc, nullptr, "IceCover::LandHeights");

	D3D11_SHADER_RESOURCE_VIEW_DESC heightsSrvDesc{};
	heightsSrvDesc.Format = DXGI_FORMAT_R32_FLOAT;
	heightsSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	heightsSrvDesc.Buffer.NumElements = LAND_CELL_HEIGHTS * MAX_LAND_BLOCKS;
	landHeights->CreateSRV(heightsSrvDesc);
}

void IceCover::ClearShaderCache()
{
	shaders.Cancel();
	shadersQueued = false;
	baked = false;
	bakeFailed = false;
	bakePass = 0;
	bakeScratch = {};
	bakeSums.reset();
	bakeParams.reset();
	bakeUavs = {};
}

// queued once, the ice stays open until the pool hands them over
void IceCover::UpdateShaders()
{
	static_assert(BAKE_KERNELS == kKernelCount && BAKE_UAVS == BakeUavs && LAND_KERNELS == kLandKernelCount);
	if (!shadersQueued) {
		shadersQueued = true;
		for (size_t i = 0; i < kKernelCount; ++i) {
			shaders.Add(bakeKernels[i], L"Data\\Shaders\\IceCover\\IceCoverBakeCS.hlsl", {}, BakeKernels[i]);
		}
		shaders.Add(breakCS, L"Data\\Shaders\\IceCover\\IceCoverBreakCS.hlsl");
		shaders.Add(probeCS, L"Data\\Shaders\\IceCover\\IceCoverProbeCS.hlsl", { { "SNOW_COVER", "" } });
		for (size_t i = 0; i < kLandKernelCount; ++i) {
			shaders.Add(landKernels[i], L"Data\\Shaders\\IceCover\\IceCoverLandCS.hlsl", {}, LandKernels[i]);
		}
	}
	shaders.Publish();
}

ID3D11ComputeShader* IceCover::GetBreakCS()
{
	return breakCS.get();
}

ID3D11ComputeShader* IceCover::GetProbeCS()
{
	return probeCS.get();
}

bool IceCover::LoadTextures()
{
	const auto load = [](const char* a_path) -> RE::NiPointer<RE::NiSourceTexture> {
		RE::NiPointer<RE::NiTexture> texture;
		RE::BSShaderManager::GetTexture(a_path, true, texture, false);
		if (!texture || texture->GetRTTI() != globals::rtti::NiSourceTextureRTTI.get()) {
			logger::error("[IceCover] Could not load {}", a_path);
			return nullptr;
		}
		const auto source = static_cast<RE::NiSourceTexture*>(texture.get());
		if (!source->rendererTexture || !source->rendererTexture->resourceView) {
			logger::error("[IceCover] {} has no shader view", a_path);
			return nullptr;
		}
		return RE::NiPointer(source);
	};

	textures[0] = load(CrackPath);
	if (!textures[0]) {
		return false;
	}
	for (uint32_t set = 0; set < IceTextureSets.size(); ++set) {
		const auto& paths = IceTextureSets[set];
		if (!std::ranges::all_of(paths, [](const char* a_path) { return !a_path || RE::BSResourceNiBinaryStream(a_path).good(); })) {
			continue;
		}
		auto albedo = load(paths[0]);
		auto normal = load(paths[1]);
		auto material = paths[2] ? load(paths[2]) : albedo;
		if (!albedo || !normal || !material) {
			continue;
		}
		textures[1] = albedo;
		textures[2] = normal;
		textures[3] = material;
		materialSet = set;
		logger::info("[IceCover] Using {} ice textures", IceTextureSetNames[set]);
		return true;
	}
	return false;
}

void IceCover::StartBake()
{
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

	for (auto& texture : bakeScratch) {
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

	bakeSums = std::make_unique<Buffer>(sumsDesc, nullptr, "IceCover::BakeSums");
	bakeSums->CreateUAV(sumsUavDesc);

	bakeParams = std::make_unique<ConstantBuffer>(ConstantBufferDesc<BakeParams>(), "IceCover::BakeParams");
	bakeUavs = { bakeScratch[0]->uav.get(), bakeScratch[1]->uav.get(), bakeScratch[2]->uav.get(), bakeSums->uav.get(), detailMap->uav.get() };
}

// shards and snow drift are worked out once so the water shader only reads them, one dispatch a frame so no frame pays for the whole bake
void IceCover::Bake()
{
	if (shaders.Pending()) {
		return;
	}
	for (size_t i = 0; i < kKernelCount; ++i) {
		if (!bakeKernels[i]) {
			logger::error("[IceCover] Could not compile bake kernel {}", BakeKernels[i]);
			bakeFailed = true;
			return;
		}
	}
	if (!bakeSums) {
		StartBake();
	}
	static const auto passes = MakeBakePasses(DETAIL_SIZE);
	const auto& pass = passes[bakePass];

	auto context = globals::d3d::context;
	ID3D11ShaderResourceView* nullSrv = nullptr;
	context->PSSetShaderResources(DETAIL_SLOT, 1, &nullSrv);
	std::array<ID3D11ShaderResourceView*, 4> sources{ REX::W32::AsReal(textures[0]->rendererTexture->resourceView), REX::W32::AsReal(textures[1]->rendererTexture->resourceView), REX::W32::AsReal(textures[2]->rendererTexture->resourceView), REX::W32::AsReal(textures[3]->rendererTexture->resourceView) };
	context->CSSetShaderResources(0, static_cast<UINT>(sources.size()), sources.data());
	if (pass.kernel == kFlood || pass.kernel == kSnow || pass.kernel == kIce) {
		bakeParams->Update(BakeParams{ pass.step, materialSet });
	}
	ID3D11Buffer* buffer = bakeParams->CB();
	context->CSSetConstantBuffers(0, 1, &buffer);
	context->CSSetUnorderedAccessViews(0, BakeUavs, bakeUavs.data(), nullptr);
	context->CSSetShader(bakeKernels[pass.kernel].get(), nullptr, 0);
	globals::profiler->BeginPass("IceCover::Bake");
	context->Dispatch(DETAIL_SIZE / 8, DETAIL_SIZE / 8, 1);
	globals::profiler->EndPass();

	context->CSSetShader(nullptr, nullptr, 0);
	std::array<ID3D11UnorderedAccessView*, BakeUavs> nullUavs{};
	context->CSSetUnorderedAccessViews(0, BakeUavs, nullUavs.data(), nullptr);
	std::array<ID3D11ShaderResourceView*, 4> nullSources{};
	context->CSSetShaderResources(0, static_cast<UINT>(nullSources.size()), nullSources.data());
	ID3D11Buffer* nullBuffer = nullptr;
	context->CSSetConstantBuffers(0, 1, &nullBuffer);

	if (pass.swap) {
		std::swap(bakeUavs[1], bakeUavs[2]);
	}
	if (++bakePass < passes.size()) {
		return;
	}
	context->GenerateMips(detailMap->srv.get());
	bakePass = 0;
	bakeScratch = {};
	bakeSums.reset();
	bakeParams.reset();
	bakeUavs = {};
	baked = true;
}

void IceCover::GameLoaded()
{
	clearBreakMap = true;
	ClearFootings();
}

void IceCover::QueueFire(const RE::NiPoint3& a_position, const RE::NiPoint3& a_velocity, float a_radius)
{
	std::scoped_lock lock(fireLock);
	if (fires.size() < MAX_FIRES) {
		fires.push_back({ a_position, a_velocity, a_radius });
	}
}

// uploads first, so whichever prepass reads it first this frame matches the feature buffer
ID3D11ShaderResourceView* IceCover::GetLandView()
{
	UploadLand();
	if (!landMap || perFrame.LandSize == 0) {
		return nullptr;
	}
	return landMap->srv.get();
}

// uploaded with the water, so it is read after GetLandView
ID3D11ShaderResourceView* IceCover::GetLandVertexView() const
{
	if (!landVertexMap || perFrame.LandSize == 0) {
		return nullptr;
	}
	return landVertexMap->srv.get();
}

void IceCover::ClearFootings()
{
	{
		std::unique_lock lock(heldLock);
		held.clear();
	}
	QueueFloors();
}

void IceCover::QueueFloors()
{
	if (!hasFloors.load(std::memory_order_relaxed)) {
		std::shared_lock lock(heldLock);
		if (held.empty()) {
			return;
		}
	}
	if (floorQueued.exchange(true, std::memory_order_relaxed)) {
		return;
	}
	if (auto* tasks = SKSE::GetTaskInterface()) {
		tasks->AddTask(std::bind_front(&IceCover::UpdateFloors, this));
	}
}

// havok bodies only change on the main thread, outside the physics step
void IceCover::UpdateFloors()
{
	floorQueued.store(false, std::memory_order_relaxed);
	std::unordered_map<RE::FormID, Footing> standing;
	{
		std::shared_lock lock(heldLock);
		for (const auto& [id, footing] : held) {
			if (footing.solid) {
				standing.emplace(id, footing);
			}
		}
	}
	std::vector<RE::FormID> gone;
	for (const auto& [id, floor] : floors) {
		if (!standing.contains(id)) {
			gone.push_back(id);
		}
	}
	for (const auto id : gone) {
		RemoveFloor(id);
	}
	const float scale = RE::bhkWorld::GetWorldScale();
	for (const auto& [id, footing] : standing) {
		auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
		auto* cell = actor ? actor->GetParentCell() : nullptr;
		auto* world = cell ? cell->GetbhkWorld() : nullptr;
		// whoever broke through stays in the water
		if (!world || !actor->Is3DLoaded() || actor->AsActorState()->IsSwimming()) {
			RemoveFloor(id);
			continue;
		}
		const auto position = actor->GetPosition();
		const float dx = position.x - footing.x;
		const float dy = position.y - footing.y;
		// a runner gets the ground it covered while the read back was on its way
		RE::NiPoint3 velocity;
		actor->GetLinearVelocity(velocity);
		const float age = std::min(static_cast<float>(RE::GetDurationOfApplicationRunTime() - footing.time) / 1000.0f, MaxFootingAge);
		const float drift = FootingDrift + std::sqrt(velocity.x * velocity.x + velocity.y * velocity.y) * age;
		if (dx * dx + dy * dy > drift * drift || position.z < footing.height - FloorStep) {
			RemoveFloor(id);
			continue;
		}
		RE::hkVector4 center(position.x * scale, position.y * scale, (footing.height + Freeboard - FloorHalfDepth) * scale, 0.0f);
		auto& floor = floors[id];
		if (!floor.body) {
			const auto boundMin = actor->GetBoundMin();
			const auto boundMax = actor->GetBoundMax();
			const float halfWidth = std::max(ActorMinRadius, std::max(boundMax.x - boundMin.x, boundMax.y - boundMin.y));
			const RE::hkVector4 halfExtents(halfWidth * scale, halfWidth * scale, FloorHalfDepth * scale, 0.0f);
			floor.shape.reset(CreateBoxShape(halfExtents));
			if (!floor.shape) {
				floors.erase(id);
				continue;
			}
			floor.shape->materialID = RE::MATERIAL_ID::kIce;
			floor.body.reset(CreateFloorBody(*floor.shape, center));
			if (!floor.body) {
				floors.erase(id);
				continue;
			}
		}
		floor.body->SetPosition(center);
		const auto* current = floor.body->GetWorld1();
		if (current == world->GetWorld1()) {
			continue;
		}
		if (current) {
			floor.body->RemoveFromCurrentWorld();
		}
		floor.body->MoveToWorld(world);
	}
	hasFloors.store(!floors.empty(), std::memory_order_relaxed);
}

void IceCover::RemoveFloor(RE::FormID a_actor)
{
	const auto it = floors.find(a_actor);
	if (it == floors.end()) {
		return;
	}
	if (it->second.body && it->second.body->GetWorld1()) {
		it->second.body->RemoveFromCurrentWorld();
	}
	floors.erase(it);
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
	footings.clear();
	probePoints.clear();
	cracksThisFrame = 0;
	if (clearBreakMap) {
		brokenCells.clear();
	}
	// no ice indoors or with Winter Cover off, the land map is built again on the way back
	if (Util::IsInterior() || !globals::features::snowCover.IsActive()) {
		perFrame.FarIce = false;
		perFrame.SeaHeight = -RE::NI_INFINITY;
		perFrame.LandSize = 0;
		lastHour = -1.0f;
		landGrid = {};
		landMeshes.clear();
		DrainFires();
		gathering.store(false, std::memory_order_relaxed);
		ClearFootings();
		return;
	}
	const auto* calendar = globals::game::calendar;
	auto* waterSystem = RE::TESWaterSystem::GetSingleton();
	auto* player = globals::game::player;
	const bool outside = calendar && waterSystem && player && !Util::IsInterior();
	// the season comes from snow cover: a lake freezes once its ice snow line covers it
	const bool active = (settings.Enabled || settings.Rivers) && outside;
	peakWinter = globals::features::snowCover.IsPeakWinter();
	// water past the loaded cells is not in the water system, the shader freezes it from the same snow line (IceCover.hlsli)
	perFrame.FarIce = active && settings.Enabled && globals::features::snowCover.SeasonalSnowAt(player->GetPosition()).has_value();
	perFrame.IceAltitude = globals::features::snowCover.IceAltitude();
	perFrame.SeaHeight = active && waterSystem->worldSpace ? waterSystem->worldSpace->GetDefaultWaterHeight() : -RE::NI_INFINITY;
	perFrame.Opacity = settings.Opacity;
	if (active) {
		PruneCells(*calendar);
	} else {
		lastHour = -1.0f;
	}
	if (!outside) {
		perFrame.LandSize = 0;
		landGrid = {};
		landMeshes.clear();
	} else {
		// the map follows the player, the render camera jumps around while menus draw
		auto* worldSpace = player->GetWorldspace();
		if (active && worldSpace != lastWorldSpace) {
			lastWorldSpace = worldSpace;
			clearBreakMap = true;
			brokenCells.clear();
		}
		const auto anchor = player->GetPosition();
		// placed water is gathered even when nothing freezes, snow fades under it
		GatherLakes(*waterSystem, anchor, active);
		UpdateLand();
		if (!lakes.empty()) {
			perFrame.Origin[0] = static_cast<int32_t>(std::floor(anchor.x / BREAK_TEXEL_SIZE)) - BREAK_MAP_SIZE / 2;
			perFrame.Origin[1] = static_cast<int32_t>(std::floor(anchor.y / BREAK_TEXEL_SIZE)) - BREAK_MAP_SIZE / 2;
			GatherActors(anchor);
		}
	}
	DrainFires();
	gathering.store(!lakes.empty(), std::memory_order_relaxed);
	if (lakes.empty()) {
		ClearFootings();
		return;
	}
	perFrame.LakeCount = static_cast<uint>(lakes.size());
	perFrame.Hours = calendar->GetHoursPassed();
	perFrame.RefreezeHours = settings.RefreezeHours;
	for (uint32_t i = 0; i < lakes.size(); ++i) {
		perFrame.LakeBounds[i] = lakes[i].bounds;
		(&perFrame.LakeHeights[i / 4].x)[i % 4] = lakes[i].height;
		(&perFrame.LakeShelves[i / 4].x)[i % 4] = lakes[i].shelf;
		(&perFrame.LakeLevels[i / 4].x)[i % 4] = lakes[i].level;
	}
}

// terrain heights and placed water of the loaded cells, each cell's block is built on the land worker from copies read here, so a cell crossing never stalls the frame
void IceCover::UpdateLand()
{
	const auto grid = Util::GetExteriorGrid();
	if (!grid || grid->width * grid->width > MAX_LAND_BLOCKS) {
		perFrame.LandSize = 0;
		landGrid = {};
		landMeshes.clear();
		return;
	}
	auto* worldSpace = globals::game::tes->GetRuntimeData2().worldSpace;
	const bool reset = grid->width != landGrid.width || worldSpace != landWorldSpace;
	const bool moved = grid->originX != landGrid.originX || grid->originY != landGrid.originY;
	const bool dirty = landDirty.exchange(false, std::memory_order_relaxed);
	landGrid = *grid;
	if (reset) {
		ResetLand(worldSpace);
	}
	if (reset || moved) {
		AssignSlots();
	}
	perFrame.LandOrigin[0] = grid->originX * static_cast<int32_t>(LAND_CELL_VERTICES);
	perFrame.LandOrigin[1] = grid->originY * static_cast<int32_t>(LAND_CELL_VERTICES);
	perFrame.LandSize = grid->width * LAND_CELL_VERTICES;
	UpdateLandMeshes();
	if (reset || moved || dirty) {
		CheckLandCells();
	}
	QueueCells();
}

// a new worldspace or grid size, or the first frame back outside, every block is built again
void IceCover::ResetLand(RE::TESWorldSpace* a_worldSpace)
{
	landWorldSpace = a_worldSpace;
	landUploads.clear();
	landBuilds.clear();
	const size_t count = static_cast<size_t>(landGrid.width) * landGrid.width;
	slotCells.assign(count, { std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::min() });
	landCells.assign(count, nullptr);
	dirtyCells.assign(count, 0);
	landMeshes.clear();
	std::ranges::fill(perFrame.ValidBlocks, 0u);
}

// the map wraps around the world, a cell keeps its block while the grid moves and only the cells coming in need one
void IceCover::AssignSlots()
{
	for (uint32_t y = 0; y < landGrid.width; ++y) {
		for (uint32_t x = 0; x < landGrid.width; ++x) {
			const std::array cell{ landGrid.originX + static_cast<int32_t>(x), landGrid.originY + static_cast<int32_t>(y) };
			const uint32_t slot = LandSlot(cell[0], cell[1]);
			if (slotCells[slot] == cell) {
				continue;
			}
			slotCells[slot] = cell;
			landCells[slot] = nullptr;
			dirtyCells[slot] = 1;
			perFrame.ValidBlocks[slot / 32] &= ~(1u << (slot % 32));
			cellsDirty = true;
		}
	}
}

// placed water that came, went or moved marks the cells under it, the gpu traces it with the transform it had then
void IceCover::UpdateLandMeshes()
{
	std::vector<LandMesh> meshes;
	meshes.reserve(waterMeshes.size());
	for (const auto& mesh : waterMeshes) {
		if (!mesh.shape) {
			continue;
		}
		const auto& bound = mesh.shape->worldBound;
		const float4 bounds(bound.center.x - bound.radius, bound.center.y - bound.radius, bound.center.x + bound.radius, bound.center.y + bound.radius);
		const auto known = std::ranges::find(landMeshes, mesh.shape, &LandMesh::shape);
		if (known != landMeshes.end()) {
			if (known->world != mesh.shape->world) {
				MarkCellsUnder(known->bounds);
				MarkCellsUnder(bounds);
				known->bounds = bounds;
				known->world = mesh.shape->world;
			}
			meshes.push_back(std::move(*known));
			continue;
		}
		LandMesh added{ mesh.shape, bounds, mesh.shape->world };
		for (size_t i = mesh.firstBox; i < mesh.firstBox + mesh.boxCount; ++i) {
			added.boxes.push_back(waterBoxes[i]);
		}
		MarkCellsUnder(added.bounds);
		meshes.push_back(std::move(added));
	}
	for (const auto& mesh : landMeshes) {
		if (mesh.shape) {
			MarkCellsUnder(mesh.bounds);
		}
	}
	landMeshes = std::move(meshes);
}

// a cell whose land loaded, unloaded or changed since it was last read
void IceCover::CheckLandCells()
{
	for (uint32_t y = 0; y < landGrid.width; ++y) {
		for (uint32_t x = 0; x < landGrid.width; ++x) {
			const auto* land = GetGridLand(landGrid, x, y);
			const void* data = land ? land->loadedData : nullptr;
			const int32_t cellX = landGrid.originX + static_cast<int32_t>(x);
			const int32_t cellY = landGrid.originY + static_cast<int32_t>(y);
			auto& known = landCells[LandSlot(cellX, cellY)];
			if (known == data) {
				continue;
			}
			known = data;
			// the heights as the engine keeps them, the gpu builds the block from them
			if (land) {
				auto& upload = landUploads.emplace_back(LandUpload{ LandSlot(cellX, cellY) });
				std::memcpy(upload.heights.data(), land->loadedData->heights, sizeof(land->loadedData->heights));
				upload.heights.back() = LandBase(*land);
			}
			MarkCellsAround(cellX, cellY);
		}
	}
}

uint32_t IceCover::LandSlot(int32_t a_x, int32_t a_y) const
{
	const auto width = static_cast<int32_t>(landGrid.width);
	return static_cast<uint32_t>(((a_y % width + width) % width) * width + (a_x % width + width) % width);
}

void IceCover::MarkCell(int32_t a_x, int32_t a_y)
{
	const auto width = static_cast<int32_t>(landGrid.width);
	const int32_t x = a_x - landGrid.originX;
	const int32_t y = a_y - landGrid.originY;
	if (x < 0 || y < 0 || x >= width || y >= width) {
		return;
	}
	dirtyCells[LandSlot(a_x, a_y)] = 1;
	cellsDirty = true;
}

// the cell's own block and the three whose ring reads its last row or column
void IceCover::MarkCellsAround(int32_t a_x, int32_t a_y)
{
	MarkCell(a_x, a_y);
	MarkCell(a_x + 1, a_y);
	MarkCell(a_x, a_y + 1);
	MarkCell(a_x + 1, a_y + 1);
}

void IceCover::MarkCellsUnder(const float4& a_bounds)
{
	const auto width = static_cast<int32_t>(landGrid.width);
	const int32_t minX = std::max(static_cast<int32_t>(std::floor(a_bounds.x / Util::ExteriorCellSize)), landGrid.originX);
	const int32_t minY = std::max(static_cast<int32_t>(std::floor(a_bounds.y / Util::ExteriorCellSize)), landGrid.originY);
	const int32_t maxX = std::min(static_cast<int32_t>(std::floor(a_bounds.z / Util::ExteriorCellSize)), landGrid.originX + width - 1);
	const int32_t maxY = std::min(static_cast<int32_t>(std::floor(a_bounds.w / Util::ExteriorCellSize)), landGrid.originY + width - 1);
	for (int32_t y = minY; y <= maxY; ++y) {
		for (int32_t x = minX; x <= maxX; ++x) {
			MarkCell(x, y);
		}
	}
}

// every dirty cell with land is built on the gpu at the next prepass, one without loses its block
void IceCover::QueueCells()
{
	if (!cellsDirty) {
		return;
	}
	cellsDirty = false;
	for (uint32_t y = 0; y < landGrid.width; ++y) {
		for (uint32_t x = 0; x < landGrid.width; ++x) {
			const uint32_t slot = LandSlot(landGrid.originX + static_cast<int32_t>(x), landGrid.originY + static_cast<int32_t>(y));
			if (!dirtyCells[slot]) {
				continue;
			}
			dirtyCells[slot] = 0;
			if (!landCells[slot]) {
				perFrame.ValidBlocks[slot / 32] &= ~(1u << (slot % 32));
				continue;
			}
			landBuilds.push_back(MakeLandBuild(x, y));
		}
	}
}

// the slot of this cell's block and of the cells before it in x and in y, their last column and row give its edge slopes
std::array<uint32_t, 4> IceCover::MakeLandBuild(uint32_t a_x, uint32_t a_y) const
{
	const int32_t cellX = landGrid.originX + static_cast<int32_t>(a_x);
	const int32_t cellY = landGrid.originY + static_cast<int32_t>(a_y);
	const uint32_t left = a_x > 0 && landCells[LandSlot(cellX - 1, cellY)] ? LandSlot(cellX - 1, cellY) : NoSlot;
	const uint32_t below = a_y > 0 && landCells[LandSlot(cellX, cellY - 1)] ? LandSlot(cellX, cellY - 1) : NoSlot;
	return { LandSlot(cellX, cellY), std::bit_cast<uint32_t>(cellX), std::bit_cast<uint32_t>(cellY), left | (below << 16) };
}

// heights that came in go to their slots, then each queued block is built from them and the water meshes over it, a block whose cell left the grid meanwhile is dropped
void IceCover::UploadLand()
{
	static_assert(LAND_CELL_VERTICES * WaterScale == LAND_BLOCK_TEXELS);
	if (perFrame.LandSize == 0) {
		return;
	}
	const uint32_t size = perFrame.LandSize * WaterScale;
	if (!landMap || landMap->desc.Width != size) {
		D3D11_TEXTURE2D_DESC texDesc{};
		texDesc.Width = size;
		texDesc.Height = size;
		texDesc.MipLevels = 1;
		texDesc.ArraySize = 1;
		// traced as ordered uints, read as floats
		texDesc.Format = DXGI_FORMAT_R32_TYPELESS;
		texDesc.SampleDesc.Count = 1;
		texDesc.Usage = D3D11_USAGE_DEFAULT;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_R32_UINT;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;

		landMap = std::make_unique<Texture2D>(texDesc, "IceCover::LandMap");
		landMap->CreateSRV(srvDesc);
		landMap->CreateUAV(uavDesc);

		texDesc.Width = perFrame.LandSize;
		texDesc.Height = perFrame.LandSize;
		texDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		srvDesc.Format = texDesc.Format;
		uavDesc.Format = texDesc.Format;

		landVertexMap = std::make_unique<Texture2D>(texDesc, "IceCover::LandVertexMap");
		landVertexMap->CreateSRV(srvDesc);
		landVertexMap->CreateUAV(uavDesc);
	}
	auto context = globals::d3d::context;
	for (const auto& upload : landUploads) {
		const auto offset = static_cast<UINT>(upload.slot * sizeof(upload.heights));
		const D3D11_BOX box{ offset, 0, 0, offset + static_cast<UINT>(sizeof(upload.heights)), 1, 1 };
		context->UpdateSubresource(landHeights->resource.get(), 0, &box, upload.heights.data(), 0, 0);
	}
	landUploads.clear();
	if (landBuilds.empty()) {
		return;
	}
	// the kernels are still compiling, the blocks wait for them
	if (std::ranges::any_of(landKernels, std::logical_not{})) {
		if (!shadersQueued || shaders.Pending()) {
			return;
		}
		landBuilds.clear();
		return;
	}
	std::vector<std::array<uint32_t, 4>> builds;
	std::array<bool, MAX_LAND_BLOCKS> queued{};
	for (auto it = landBuilds.rbegin(); it != landBuilds.rend(); ++it) {
		const auto& build = *it;
		if (build[0] < queued.size() && !queued[build[0]] && slotCells[build[0]] == std::array{ std::bit_cast<int32_t>(build[1]), std::bit_cast<int32_t>(build[2]) }) {
			queued[build[0]] = true;
			builds.push_back(build);
		}
	}
	landBuilds.clear();
	if (builds.empty()) {
		return;
	}

	// a uav on the map takes it off the lighting slots, they are put back after
	std::array<ID3D11ShaderResourceView*, 1> waterView{};
	std::array<ID3D11ShaderResourceView*, 1> vertexView{};
	context->PSGetShaderResources(LAND_SLOT, 1, waterView.data());
	context->PSGetShaderResources(LAND_VERTEX_SLOT, 1, vertexView.data());

	LandParams params{};
	params.Width = landGrid.width;
	ID3D11ShaderResourceView* heightsView = landHeights->srv.get();
	context->CSSetShaderResources(0, 1, &heightsView);
	std::array<ID3D11UnorderedAccessView*, 2> uavs{ landMap->uav.get(), landVertexMap->uav.get() };
	context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
	ID3D11Buffer* buffer = landParams->CB();
	context->CSSetConstantBuffers(0, 1, &buffer);
	globals::profiler->BeginPass("IceCover::Land");

	params.CellCount = static_cast<uint>(builds.size());
	for (size_t i = 0; i < builds.size(); ++i) {
		std::ranges::copy(builds[i], params.Cells[i]);
	}
	landParams->Update(params);
	context->CSSetShader(landKernels[kClear].get(), nullptr, 0);
	context->Dispatch(LAND_CELL_VERTICES / 8, LAND_CELL_VERTICES / 8, params.CellCount);

	for (auto& mesh : landMeshes) {
		TraceMesh(mesh, params, builds);
	}

	params.CellCount = static_cast<uint>(builds.size());
	for (size_t i = 0; i < builds.size(); ++i) {
		std::ranges::copy(builds[i], params.Cells[i]);
	}
	landParams->Update(params);
	context->CSSetShader(landKernels[kResolve].get(), nullptr, 0);
	context->Dispatch(LAND_BLOCK_TEXELS / 8, LAND_BLOCK_TEXELS / 8, params.CellCount);

	globals::profiler->EndPass();
	context->CSSetShader(nullptr, nullptr, 0);
	std::array<ID3D11UnorderedAccessView*, 2> nullUavs{};
	context->CSSetUnorderedAccessViews(0, static_cast<UINT>(nullUavs.size()), nullUavs.data(), nullptr);
	std::array<ID3D11ShaderResourceView*, 3> nullSrvs{};
	context->CSSetShaderResources(0, static_cast<UINT>(nullSrvs.size()), nullSrvs.data());
	ID3D11Buffer* nullBuffer = nullptr;
	context->CSSetConstantBuffers(0, 1, &nullBuffer);
	context->PSSetShaderResources(LAND_SLOT, 1, waterView.data());
	context->PSSetShaderResources(LAND_VERTEX_SLOT, 1, vertexView.data());
	if (waterView[0]) {
		waterView[0]->Release();
	}
	if (vertexView[0]) {
		vertexView[0]->Release();
	}
	for (const auto& build : builds) {
		perFrame.ValidBlocks[build[0] / 32] |= 1u << (build[0] % 32);
	}
}

// the engine draws a BSTriShape with BSGraphics::Renderer::DrawTriShape: its index buffer as R16 from the start, its vertex buffer from the start at the stride in the low nibble of its vertex desc, three indices to a triangle
bool IceCover::CopyMesh(LandMesh& a_mesh)
{
	if (a_mesh.vertices) {
		return true;
	}
	auto& shape = *a_mesh.shape;
	const auto* data = shape.GetGeometryRuntimeData().rendererData;
	// a dynamic shape keeps its positions out of the vertex buffer
	if (shape.AsDynamicTriShape() || !data || !data->vertexBuffer || !data->indexBuffer) {
		return false;
	}
	auto* vertexBuffer = reinterpret_cast<ID3D11Buffer*>(data->vertexBuffer);
	auto* indexBuffer = reinterpret_cast<ID3D11Buffer*>(data->indexBuffer);
	D3D11_BUFFER_DESC vertexDesc{};
	vertexBuffer->GetDesc(&vertexDesc);
	D3D11_BUFFER_DESC indexDesc{};
	indexBuffer->GetDesc(&indexDesc);
	// clib's VertexDesc::GetSize counts every position as full precision, the engine reads the stride from the desc
	const uint32_t stride = VertexStrideFromDesc(std::bit_cast<uint64_t>(data->vertexDesc));
	if (stride == 0) {
		return false;
	}
	const auto& counts = shape.GetTrishapeRuntimeData();
	const uint32_t vertexCount = std::min<uint32_t>(counts.vertexCount, vertexDesc.ByteWidth / stride);
	const uint32_t triangleCount = std::min<uint32_t>(counts.triangleCount, indexDesc.ByteWidth / (3 * sizeof(uint16_t)));
	if (vertexCount == 0 || triangleCount == 0) {
		return false;
	}
	a_mesh.vertices = CopyBuffer(*vertexBuffer, vertexCount * stride, "IceCover::WaterVertices");
	a_mesh.indices = CopyBuffer(*indexBuffer, triangleCount * 3 * static_cast<uint32_t>(sizeof(uint16_t)), "IceCover::WaterIndices");
	a_mesh.vertexCount = vertexCount;
	a_mesh.triangleCount = triangleCount;
	a_mesh.vertexStride = stride;
	return true;
}

// the blocks built this frame that lie under the mesh, traced from its triangles with the transform its cells were marked with, or from its boxes where the engine holds no buffers for it
void IceCover::TraceMesh(LandMesh& a_mesh, LandParams& a_params, const std::vector<std::array<uint32_t, 4>>& a_builds)
{
	if (!a_mesh.shape) {
		return;
	}
	a_params.CellCount = 0;
	for (const auto& build : a_builds) {
		const float minX = static_cast<float>(std::bit_cast<int32_t>(build[1])) * Util::ExteriorCellSize;
		const float minY = static_cast<float>(std::bit_cast<int32_t>(build[2])) * Util::ExteriorCellSize;
		if (a_mesh.bounds.z < minX || a_mesh.bounds.x > minX + Util::ExteriorCellSize || a_mesh.bounds.w < minY || a_mesh.bounds.y > minY + Util::ExteriorCellSize) {
			continue;
		}
		std::ranges::copy(build, a_params.Cells[a_params.CellCount++]);
	}
	if (a_params.CellCount == 0) {
		return;
	}
	auto context = globals::d3d::context;
	if (CopyMesh(a_mesh)) {
		a_params.TriangleCount = a_mesh.triangleCount;
		a_params.VertexCount = a_mesh.vertexCount;
		a_params.VertexStride = a_mesh.vertexStride;
		a_params.Scale = a_mesh.world.scale;
		for (size_t i = 0; i < 3; ++i) {
			a_params.Rotate[i] = float4(a_mesh.world.rotate.entry[i][0], a_mesh.world.rotate.entry[i][1], a_mesh.world.rotate.entry[i][2], 0.0f);
		}
		a_params.Translate = float4(a_mesh.world.translate.x, a_mesh.world.translate.y, a_mesh.world.translate.z, 0.0f);
		landParams->Update(a_params);
		std::array<ID3D11ShaderResourceView*, 2> views{ a_mesh.vertices->srv.get(), a_mesh.indices->srv.get() };
		context->CSSetShaderResources(1, static_cast<UINT>(views.size()), views.data());
		context->CSSetShader(landKernels[kTrace].get(), nullptr, 0);
		context->Dispatch(a_mesh.triangleCount, 1, a_params.CellCount);
		return;
	}
	context->CSSetShader(landKernels[kBox].get(), nullptr, 0);
	for (const auto& box : a_mesh.boxes) {
		a_params.BoxBounds = box.bounds;
		a_params.BoxHeight = box.height;
		landParams->Update(a_params);
		context->Dispatch(LAND_BLOCK_TEXELS / 8, LAND_BLOCK_TEXELS / 8, a_params.CellCount);
	}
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

void IceCover::GatherLakes(RE::TESWaterSystem& a_waterSystem, const RE::NiPoint3& a_eye, bool a_freeze)
{
	waterBoxes.clear();
	waterMeshes.clear();
	const auto* worldSpace = a_waterSystem.worldSpace;
	const float seaHeight = worldSpace ? worldSpace->GetDefaultWaterHeight() : -RE::NI_INFINITY;
	std::vector<bool> rivers;
	{
		RE::BSSpinLockGuard guard(a_waterSystem.lock);
		for (const auto& object : a_waterSystem.waterObjects) {
			if (!object || !object->shape || !object->waterType) {
				continue;
			}
			// flowmap water is a river, it only freezes along the banks
			const bool river = object->waterType->flags.any(RE::TESWaterForm::Flag::kEnableFlowmap);
			const auto& bound = object->shape->worldBound;
			if (std::abs(bound.center.z - seaHeight) < SeaHeightTolerance) {
				continue;
			}
			waterMeshes.push_back({ object->shape, waterBoxes.size(), 0 });
			if (object->multiBounds.empty()) {
				waterBoxes.push_back({ float4(bound.center.x - bound.radius, bound.center.y - bound.radius, bound.center.x + bound.radius, bound.center.y + bound.radius), bound.center.z });
				rivers.push_back(river);
				continue;
			}
			for (const auto& multiBound : object->multiBounds) {
				if (multiBound && multiBound->size.z <= FlatBoundHeight) {
					waterBoxes.push_back({ float4(multiBound->center.x - multiBound->size.x, multiBound->center.y - multiBound->size.y, multiBound->center.x + multiBound->size.x, multiBound->center.y + multiBound->size.y), multiBound->center.z, multiBound->size.z });
					rivers.push_back(river);
					waterMeshes.back().boxCount++;
				}
			}
		}
	}
	if (a_freeze) {
		// water at one level that touches is one lake
		std::vector<size_t> lakeOf(waterBoxes.size());
		for (size_t i = 0; i < waterBoxes.size(); ++i) {
			lakeOf[i] = i;
		}
		for (size_t i = 0; i < waterBoxes.size(); ++i) {
			const auto& box = waterBoxes[i];
			for (size_t j = 0; j < i; ++j) {
				const auto& other = waterBoxes[j];
				if (std::abs(box.height - other.height) >= LakeLevelTolerance || box.bounds.x > other.bounds.z || other.bounds.x > box.bounds.z || box.bounds.y > other.bounds.w || other.bounds.y > box.bounds.w) {
					continue;
				}
				size_t root = i;
				while (lakeOf[root] != root) {
					root = lakeOf[root];
				}
				size_t otherRoot = j;
				while (lakeOf[otherRoot] != otherRoot) {
					otherRoot = lakeOf[otherRoot];
				}
				lakeOf[std::max(root, otherRoot)] = std::min(root, otherRoot);
			}
		}
		// a lake cell can carry a flowing water type, at the level of still water it touches it freezes with that lake
		std::vector<bool> river(waterBoxes.size(), true);
		for (size_t i = 0; i < waterBoxes.size(); ++i) {
			while (lakeOf[lakeOf[i]] != lakeOf[i]) {
				lakeOf[i] = lakeOf[lakeOf[i]];
			}
			if (!rivers[i]) {
				river[lakeOf[i]] = false;
			}
		}
		const auto& snowCover = globals::features::snowCover;
		for (size_t i = 0; i < waterBoxes.size(); ++i) {
			const auto& box = waterBoxes[i];
			const size_t lake = lakeOf[i];
			if (!(river[lake] ? settings.Rivers : settings.Enabled)) {
				continue;
			}
			const RE::NiPoint3 center((box.bounds.x + box.bounds.z) * 0.5f, (box.bounds.y + box.bounds.w) * 0.5f, box.height);
			const auto boxSnow = snowCover.IceSnowAt(center);
			const auto boxSummer = snowCover.SummerSnowAt(center);
			if (!boxSnow || !boxSummer) {
				break;
			}
			// the shader freezes each pixel by its own snow line, a box the line reaches nowhere stays out
			const auto boxMaximum = snowCover.IceSnowMaximum(box.bounds.x, box.bounds.y, box.bounds.z, box.bounds.w, box.height);
			if (boxMaximum && *boxMaximum < FreezeSnowAmount) {
				continue;
			}
			AddLake(box, a_eye, river[lake], *boxSnow, *boxSummer);
		}
	}
	if (lakes.size() > MAX_LAKES) {
		std::ranges::nth_element(lakes, lakes.begin() + MAX_LAKES, std::less{}, &Lake::distanceSq);
		lakes.resize(MAX_LAKES);
	}
}

void IceCover::AddLake(const WaterBox& a_box, const RE::NiPoint3& a_eye, bool a_river, float a_snow, float a_summer)
{
	// the shelf grows out from the banks as the winter deepens past the point where lakes freeze
	const float shelf = a_river ? settings.ShoreDepth * std::clamp((a_snow - FreezeSnowAmount) / (1.0f - FreezeSnowAmount), 0.0f, 1.0f) : -1.0f;
	if (a_river && shelf <= 0.0f) {
		return;
	}
	const bool permanent = a_summer >= FreezeSnowAmount;
	lakes.push_back({ a_box.bounds, a_box.height, BoundDistanceSq(a_box.bounds.x, a_box.bounds.y, a_box.bounds.z, a_box.bounds.w, a_eye), shelf, a_box.level, permanent });
}

// where water overlaps, the lake nearest in height, as IceCover.hlsli picks by level
const IceCover::Lake* IceCover::FindLake(float a_x, float a_y, float a_z) const
{
	const Lake* found = nullptr;
	for (const auto& lake : lakes) {
		if (a_x < lake.bounds.x || a_y < lake.bounds.y || a_x > lake.bounds.z || a_y > lake.bounds.w) {
			continue;
		}
		if (!found || std::abs(a_z - lake.height) < std::abs(a_z - found->height)) {
			found = &lake;
		}
	}
	// open past its snow line, as IceCover.hlsli tests each pixel
	if (found) {
		const auto snow = globals::features::snowCover.IceSnowAt(RE::NiPoint3(a_x, a_y, found->height));
		if (!snow || *snow < FreezeSnowAmount) {
			return nullptr;
		}
	}
	return found;
}

// a projectile goes on through the water to the bed, the ice it hit is where its flight crossed the lowest surface above it
RE::NiPoint3 IceCover::GetFireHit(const Fire& a_fire) const
{
	auto hit = a_fire.position;
	const Lake* crossed = nullptr;
	for (const auto& lake : lakes) {
		if (a_fire.velocity.z >= 0.0f || a_fire.position.z >= lake.height) {
			continue;
		}
		if (crossed && lake.height >= crossed->height) {
			continue;
		}
		const float back = (lake.height - a_fire.position.z) / a_fire.velocity.z;
		const float x = a_fire.position.x + a_fire.velocity.x * back;
		const float y = a_fire.position.y + a_fire.velocity.y * back;
		if (x < lake.bounds.x || y < lake.bounds.y || x > lake.bounds.z || y > lake.bounds.w) {
			continue;
		}
		crossed = &lake;
		hit = RE::NiPoint3(x, y, lake.height);
	}
	return hit;
}

void IceCover::GatherActors(const RE::NiPoint3& a_eye)
{
	// the player first, so a crowd never pushes them out of the probes
	AddActor(globals::game::player, a_eye);
	if (const auto processLists = RE::ProcessLists::GetSingleton()) {
		for (auto& handle : processLists->highActorHandles) {
			AddActor(handle.get().get(), a_eye);
		}
	}
}

void IceCover::AddActor(RE::Actor* a_actor, const RE::NiPoint3& a_eye)
{
	if (!a_actor || !a_actor->Is3DLoaded()) {
		return;
	}
	const auto position = a_actor->GetPosition();
	const auto lake = FindLake(position.x, position.y, position.z);
	if (!lake || position.z > lake->height + FootingReach || position.z + a_actor->GetHeight() < lake->height) {
		return;
	}
	// thin ice holds nobody up and breaks under whoever wades or swims through it
	const bool thin = !lake->permanent && !peakWinter;
	if (!thin) {
		// a swimmer is never held up and leaves the ice as it is
		if (a_actor->AsActorState()->IsSwimming()) {
			return;
		}
		AddFooting(*a_actor, *lake, position);
	}
	if (lake->permanent || position.z > lake->height + ActorSurfaceReach || position.GetSquaredDistance(a_eye) > BreakReach * BreakReach || !IsOnIce(*lake, position.x, position.y, 1.0f)) {
		return;
	}
	const auto boundMin = a_actor->GetBoundMin();
	const auto boundMax = a_actor->GetBoundMax();
	const float width = std::max(ActorMinRadius, std::max(boundMax.x - boundMin.x, boundMax.y - boundMin.y));
	AddStamp(position.x, position.y, width, thin ? ThinIceBreak : WalkerCrack);
	// past the thin rim of a fast reach the shader may show open water, so it stays quiet there
	if (IsOnIce(*lake, position.x, position.y, FastShelf)) {
		Crack(RE::NiPoint3(position.x, position.y, lake->height));
	}
}

void IceCover::DrainFires()
{
	std::vector<Fire> drained;
	{
		std::scoped_lock lock(fireLock);
		drained.swap(fires);
	}
	for (const auto& fire : drained) {
		const auto hit = GetFireHit(fire);
		const auto lake = FindLake(hit.x, hit.y, hit.z);
		if (lake && !lake->permanent && std::abs(hit.z - lake->height) <= fire.radius && IsOnIce(*lake, hit.x, hit.y, 1.0f)) {
			AddStamp(hit.x, hit.y, fire.radius, FireBreak);
			if (IsOnIce(*lake, hit.x, hit.y, FastShelf)) {
				Crack(RE::NiPoint3(hit.x, hit.y, lake->height));
			}
		}
	}
}

void IceCover::AddFooting(const RE::Actor& a_actor, const Lake& a_lake, const RE::NiPoint3& a_position)
{
	if (footings.size() >= MAX_FOOTINGS) {
		return;
	}
	footings.push_back({ a_actor.GetFormID(), a_position.x, a_position.y, a_lake.height, false, RE::GetDurationOfApplicationRunTime() });
	probePoints.emplace_back(a_position.x, a_position.y, a_lake.height, 0.0f);
}

void IceCover::AddStamp(float a_x, float a_y, float a_radius, float a_strength)
{
	if (stamps.size() < MAX_STAMPS) {
		// cracks run out past the hole, the water shader only opens the inner part
		stamps.emplace_back(a_x / BREAK_TEXEL_SIZE - static_cast<float>(perFrame.Origin[0]), a_y / BREAK_TEXEL_SIZE - static_cast<float>(perFrame.Origin[1]), a_radius * CrackSpread / BREAK_TEXEL_SIZE, a_strength);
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
	if (!globals::features::snowCover.loaded || !globals::features::snowCover.IsActive()) {
		return;
	}
	// lighting reads the placed water under its snow even when nothing is frozen
	ID3D11ShaderResourceView* landView = GetLandView();
	globals::d3d::context->PSSetShaderResources(LAND_SLOT, 1, &landView);
	ID3D11ShaderResourceView* vertexView = GetLandVertexView();
	globals::d3d::context->PSSetShaderResources(LAND_VERTEX_SLOT, 1, &vertexView);
	UpdateShaders();
	if (perFrame.LakeCount == 0 && !perFrame.FarIce) {
		return;
	}
	if (!texturesLoaded) {
		return;
	}
	if (!baked && !bakeFailed) {
		Bake();
	}
	if (!baked) {
		return;
	}
	ReadProbes();
	UpdateBreakMap();
	DispatchProbes();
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

void IceCover::DispatchProbes()
{
	auto shader = GetProbeCS();
	auto& staging = probeStaging[probeWrite];
	if (!shader || !staging) {
		return;
	}
	// nobody on the ice still takes a turn in the ring, so older readbacks cannot come back after it
	if (!footings.empty()) {
		RunProbes(shader, staging.get());
	}
	auto& probeFrame = probeFrames[probeWrite];
	probeFrame.footings = footings;
	probeFrame.pending = true;
	probeWrite = (probeWrite + 1) % PROBE_LATENCY;
}

void IceCover::RunProbes(ID3D11ComputeShader* a_shader, ID3D11Buffer* a_staging)
{
	ProbeParams params{};
	params.PointCount = static_cast<uint>(probePoints.size());
	std::ranges::copy(probePoints, params.Points);
	probeParams->Update(params);

	auto context = globals::d3d::context;
	ID3D11Buffer* buffer = probeParams->CB();
	context->CSSetConstantBuffers(0, 1, &buffer);
	ID3D11Buffer* featureData = globals::state->featureDataCB->CB();
	context->CSSetConstantBuffers(6, 1, &featureData);
	ID3D11ShaderResourceView* breakView = breakMap->srv.get();
	context->CSSetShaderResources(BREAK_MAP_SLOT, 1, &breakView);
	ID3D11ShaderResourceView* detailView = detailMap->srv.get();
	context->CSSetShaderResources(DETAIL_SLOT, 1, &detailView);
	ID3D11ShaderResourceView* landView = GetLandView();
	context->CSSetShaderResources(LAND_SLOT, 1, &landView);
	ID3D11ShaderResourceView* vertexView = GetLandVertexView();
	context->CSSetShaderResources(LAND_VERTEX_SLOT, 1, &vertexView);
	ID3D11UnorderedAccessView* uav = probeBuffer->uav.get();
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetShader(a_shader, nullptr, 0);
	globals::profiler->BeginPass("IceCover::Probe");
	context->Dispatch((params.PointCount + 63) / 64, 1, 1);
	globals::profiler->EndPass();
	context->CSSetShader(nullptr, nullptr, 0);
	ID3D11UnorderedAccessView* nullUav = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	ID3D11ShaderResourceView* nullSrv = nullptr;
	context->CSSetShaderResources(BREAK_MAP_SLOT, 1, &nullSrv);
	context->CSSetShaderResources(DETAIL_SLOT, 1, &nullSrv);
	context->CSSetShaderResources(LAND_SLOT, 1, &nullSrv);
	context->CSSetShaderResources(LAND_VERTEX_SLOT, 1, &nullSrv);
	ID3D11Buffer* nullBuffer = nullptr;
	context->CSSetConstantBuffers(0, 1, &nullBuffer);
	context->CSSetConstantBuffers(6, 1, &nullBuffer);
	context->CopyResource(a_staging, probeBuffer->resource.get());
}

// oldest first, so the newest frame the gpu has finished is the one left held
void IceCover::ReadProbes()
{
	auto context = globals::d3d::context;
	for (uint32_t n = 0; n < PROBE_LATENCY; ++n) {
		const uint32_t index = (probeWrite + n) % PROBE_LATENCY;
		auto& probeFrame = probeFrames[index];
		if (!probeFrame.pending || !probeStaging[index]) {
			continue;
		}
		// nothing was probed that frame, so it holds nobody up
		if (probeFrame.footings.empty()) {
			probeFrame.pending = false;
			ClearFootings();
			continue;
		}
		D3D11_MAPPED_SUBRESOURCE mapped{};
		const HRESULT result = context->Map(probeStaging[index].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
		if (result == DXGI_ERROR_WAS_STILL_DRAWING) {
			break;
		}
		probeFrame.pending = false;
		if (FAILED(result)) {
			continue;
		}
		const auto* ice = static_cast<const float*>(mapped.pData);
		std::unordered_map<RE::FormID, Footing> latest;
		for (size_t i = 0; i < probeFrame.footings.size(); ++i) {
			auto footing = probeFrame.footings[i];
			// whole ice only, a hole skinning over is still too thin to stand on
			footing.solid = ice[i] >= 1.0f;
			latest[footing.actor] = footing;
		}
		context->Unmap(probeStaging[index].get(), 0);
		std::unique_lock lock(heldLock);
		held.swap(latest);
	}
	// the floors follow their walkers every frame, not only when a read back lands
	QueueFloors();
}

void IceCover::BindTextures()
{
	auto context = globals::d3d::context;
	ID3D11ShaderResourceView* breakView = breakMap->srv.get();
	context->PSSetShaderResources(BREAK_MAP_SLOT, 1, &breakView);
	ID3D11ShaderResourceView* detailView = detailMap->srv.get();
	context->PSSetShaderResources(DETAIL_SLOT, 1, &detailView);
}

void IceCover::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Frozen lakes"), &settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Still lakes and ponds freeze while the seasonal snow line covers them. Fire breaks the ice. You can walk on it."));
	}

	ImGui::Checkbox(T(TKEY("rivers"), "Frozen river banks"), &settings.Rivers);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("rivers_tooltip"), "Ice grows out from river banks over shallow water and widens as winter deepens. Fast water keeps only a thin rim."));
	}

	{
		Util::DisableGuard disable(!settings.Rivers);
		ImGui::SliderFloat(T(TKEY("shore_depth"), "Shore ice depth"), &settings.ShoreDepth, MinShoreDepth, MaxShoreDepth, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("shore_depth_tooltip"), "How deep the river bed can get before shore ice stops. Fast water freezes over a third of that depth."));
		}
	}

	// holes and the sheet are the same on lakes and river banks
	Util::DisableGuard disable(!settings.Enabled && !settings.Rivers);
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
	settings.ShoreDepth = std::clamp(settings.ShoreDepth, MinShoreDepth, MaxShoreDepth);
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
