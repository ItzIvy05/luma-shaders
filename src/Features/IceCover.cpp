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
	constexpr float NoLand = -1.0e6f;
	constexpr float LandSpacing = 128.0f;
	// placed water is traced four times finer than the land, matches WaterScale in IceCover.hlsli
	constexpr uint32_t WaterScale = 4;
	constexpr float WaterSpacing = LandSpacing / WaterScale;
	// falling sheets cover no ground
	constexpr float MinWaterArea = 1.0f;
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

	// slope across a land vertex from its neighbours, one sided where the next cell is not loaded
	float Gradient(float a_before, float a_here, float a_after)
	{
		if (a_before != NoLand && a_after != NoLand) {
			return (a_after - a_before) / (2.0f * LandSpacing);
		}
		if (a_after != NoLand) {
			return (a_after - a_here) / LandSpacing;
		}
		if (a_before != NoLand) {
			return (a_here - a_before) / LandSpacing;
		}
		return 0.0f;
	}

	// a cell is 32 land vertices and its map block 128 water texels, a block's ring runs from one vertex before the cell to its far edge
	constexpr int32_t CellVertices = 32;
	constexpr int32_t BlockTexels = CellVertices * static_cast<int32_t>(WaterScale);
	constexpr int32_t LandRing = CellVertices + 2;

	float RingHeight(const std::vector<float>& a_heights, int32_t a_x, int32_t a_y)
	{
		return a_heights[static_cast<size_t>(a_y + 1) * LandRing + static_cast<size_t>(a_x + 1)];
	}

	// read the way TES::GetLandHeight does (13198/13344), every vertex is stored above a base height, LoadedLandData::unk49C0
	float LandHeight(const RE::TESObjectLAND& a_land, uint32_t a_column, uint32_t a_row)
	{
		const auto& data = *a_land.loadedData;
		const float base = std::bit_cast<float>(static_cast<uint32_t>(data.unk49C0));
		const uint32_t quadX = std::min(a_column / QuadVertices, 1u);
		const uint32_t quadY = std::min(a_row / QuadVertices, 1u);
		return base + data.heights[quadX + quadY * 2][(a_row - quadY * QuadVertices) * QuadRow + a_column - quadX * QuadVertices];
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

	// a water texel takes the lowest water above its bed, so a pool under a higher reach keeps its own level
	void SetBlockWater(std::vector<float>& a_texels, const std::vector<float>& a_heights, int32_t a_x, int32_t a_y, float a_height)
	{
		const int32_t vertexX = a_x / static_cast<int32_t>(WaterScale);
		const int32_t vertexY = a_y / static_cast<int32_t>(WaterScale);
		const float h00 = RingHeight(a_heights, vertexX, vertexY);
		const float h10 = RingHeight(a_heights, vertexX + 1, vertexY);
		const float h01 = RingHeight(a_heights, vertexX, vertexY + 1);
		const float h11 = RingHeight(a_heights, vertexX + 1, vertexY + 1);
		if (h00 == NoLand || h10 == NoLand || h01 == NoLand || h11 == NoLand) {
			return;
		}
		const float fx = static_cast<float>(a_x - vertexX * static_cast<int32_t>(WaterScale)) / WaterScale;
		const float fy = static_cast<float>(a_y - vertexY * static_cast<int32_t>(WaterScale)) / WaterScale;
		const float land = std::lerp(std::lerp(h00, h10, fx), std::lerp(h01, h11, fx), fy);
		auto& texel = a_texels[static_cast<size_t>(a_y) * BlockTexels + static_cast<size_t>(a_x)];
		if (a_height >= land && (texel == NoLand || a_height < texel)) {
			texel = a_height;
		}
	}

	// every water texel of the block inside the triangle seen from above takes its height there
	void TraceWaterTriangle(std::vector<float>& a_texels, const std::vector<float>& a_heights, int32_t a_originX, int32_t a_originY, const RE::NiPoint3& a_a, const RE::NiPoint3& a_b, const RE::NiPoint3& a_c)
	{
		const float area = (a_b.x - a_a.x) * (a_c.y - a_a.y) - (a_b.y - a_a.y) * (a_c.x - a_a.x);
		if (std::abs(area) < MinWaterArea) {
			return;
		}
		const int32_t minX = std::max(static_cast<int32_t>(std::ceil(std::min({ a_a.x, a_b.x, a_c.x }) / WaterSpacing)) - a_originX, 0);
		const int32_t minY = std::max(static_cast<int32_t>(std::ceil(std::min({ a_a.y, a_b.y, a_c.y }) / WaterSpacing)) - a_originY, 0);
		const int32_t maxX = std::min(static_cast<int32_t>(std::floor(std::max({ a_a.x, a_b.x, a_c.x }) / WaterSpacing)) - a_originX, BlockTexels - 1);
		const int32_t maxY = std::min(static_cast<int32_t>(std::floor(std::max({ a_a.y, a_b.y, a_c.y }) / WaterSpacing)) - a_originY, BlockTexels - 1);
		for (int32_t y = minY; y <= maxY; ++y) {
			const float py = static_cast<float>(a_originY + y) * WaterSpacing;
			for (int32_t x = minX; x <= maxX; ++x) {
				const float px = static_cast<float>(a_originX + x) * WaterSpacing;
				const float wa = ((a_c.x - a_b.x) * (py - a_b.y) - (a_c.y - a_b.y) * (px - a_b.x)) / area;
				const float wb = ((a_a.x - a_c.x) * (py - a_c.y) - (a_a.y - a_c.y) * (px - a_c.x)) / area;
				const float wc = 1.0f - wa - wb;
				if (wa < 0.0f || wb < 0.0f || wc < 0.0f) {
					continue;
				}
				SetBlockWater(a_texels, a_heights, x, y, wa * a_a.z + wb * a_b.z + wc * a_c.z);
			}
		}
	}

	void TraceWaterBox(std::vector<float>& a_texels, const std::vector<float>& a_heights, int32_t a_originX, int32_t a_originY, const float4& a_bounds, float a_height)
	{
		const int32_t minX = std::max(static_cast<int32_t>(std::floor(a_bounds.x / WaterSpacing)) - a_originX, 0);
		const int32_t minY = std::max(static_cast<int32_t>(std::floor(a_bounds.y / WaterSpacing)) - a_originY, 0);
		const int32_t maxX = std::min(static_cast<int32_t>(std::ceil(a_bounds.z / WaterSpacing)) - a_originX, BlockTexels - 1);
		const int32_t maxY = std::min(static_cast<int32_t>(std::ceil(a_bounds.w / WaterSpacing)) - a_originY, BlockTexels - 1);
		for (int32_t y = minY; y <= maxY; ++y) {
			for (int32_t x = minX; x <= maxX; ++x) {
				SetBlockWater(a_texels, a_heights, x, y, a_height);
			}
		}
	}

	// a placed water mesh in world space, three points to a triangle, null where the engine kept no copy of the mesh
	std::shared_ptr<const std::vector<RE::NiPoint3>> DecodeWaterMesh(RE::BSTriShape& a_shape)
	{
		const auto* data = a_shape.GetGeometryRuntimeData().rendererData;
		if (!data || !data->rawVertexData || !data->rawIndexData) {
			return nullptr;
		}
		auto desc = data->vertexDesc;
		const uint32_t stride = desc.GetSize();
		const bool fullPrecision = desc.HasFlag(RE::BSGraphics::Vertex::Flags::VF_FULLPREC);
		const auto& counts = a_shape.GetTrishapeRuntimeData();
		std::vector<RE::NiPoint3> points(counts.vertexCount);
		for (uint32_t i = 0; i < counts.vertexCount; ++i) {
			const auto* vertex = data->rawVertexData + static_cast<size_t>(i) * stride;
			RE::NiPoint3 local;
			if (fullPrecision) {
				const auto* position = reinterpret_cast<const float*>(vertex);
				local = RE::NiPoint3(position[0], position[1], position[2]);
			} else {
				const auto* position = reinterpret_cast<const uint16_t*>(vertex);
				local = RE::NiPoint3(DirectX::PackedVector::XMConvertHalfToFloat(position[0]), DirectX::PackedVector::XMConvertHalfToFloat(position[1]), DirectX::PackedVector::XMConvertHalfToFloat(position[2]));
			}
			points[i] = a_shape.world * local;
		}
		auto triangles = std::make_shared<std::vector<RE::NiPoint3>>();
		triangles->reserve(static_cast<size_t>(counts.triangleCount) * 3);
		for (uint32_t t = 0; t < counts.triangleCount; ++t) {
			const uint16_t* triangle = data->rawIndexData + static_cast<size_t>(t) * 3;
			if (triangle[0] >= counts.vertexCount || triangle[1] >= counts.vertexCount || triangle[2] >= counts.vertexCount) {
				continue;
			}
			triangles->push_back(points[triangle[0]]);
			triangles->push_back(points[triangle[1]]);
			triangles->push_back(points[triangle[2]]);
		}
		return triangles;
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
	texturesFailed = !texturesLoaded;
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
	static_assert(BAKE_KERNELS == kKernelCount && BAKE_UAVS == BakeUavs);
	if (!shadersQueued) {
		shadersQueued = true;
		for (size_t i = 0; i < kKernelCount; ++i) {
			shaders.Add(bakeKernels[i], L"Data\\Shaders\\IceCover\\IceCoverBakeCS.hlsl", {}, BakeKernels[i]);
		}
		shaders.Add(breakCS, L"Data\\Shaders\\IceCover\\IceCoverBreakCS.hlsl");
		shaders.Add(probeCS, L"Data\\Shaders\\IceCover\\IceCoverProbeCS.hlsl", { { "SNOW_COVER", "" } });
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
	std::array<ID3D11ShaderResourceView*, 3> sources{ textures[0]->rendererTexture->resourceView, textures[1]->rendererTexture->resourceView, textures[2]->rendererTexture->resourceView };
	context->CSSetShaderResources(0, static_cast<UINT>(sources.size()), sources.data());
	if (pass.kernel == kFlood) {
		bakeParams->Update(BakeParams{ pass.step });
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
	std::array<ID3D11ShaderResourceView*, 3> nullSources{};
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
	const auto* calendar = globals::game::calendar;
	auto* waterSystem = RE::TESWaterSystem::GetSingleton();
	auto* player = globals::game::player;
	const bool outside = calendar && waterSystem && player && !Util::IsInterior();
	// the season comes from snow cover: a lake freezes once its seasonal snow line covers it
	const bool active = (settings.Enabled || settings.Rivers) && outside;
	peakWinter = globals::features::snowCover.IsPeakWinter();
	// water past the loaded cells is not in the water system, the shader freezes it from the same snow line (IceCover.hlsli)
	perFrame.FarIce = active && settings.Enabled && globals::features::snowCover.SeasonalSnowAt(player->GetPosition()).has_value();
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
	++landGeneration;
	{
		std::scoped_lock lock(landLock);
		landJobs.clear();
		landBlocks.clear();
	}
	const size_t count = static_cast<size_t>(landGrid.width) * landGrid.width;
	slotCells.assign(count, { std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::min() });
	landCells.assign(count, nullptr);
	dirtyCells.assign(count, 0);
	queuedCells.assign(count, 0);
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
			queuedCells[slot] = 0;
			perFrame.ValidBlocks[slot / 32] &= ~(1u << (slot % 32));
			cellsDirty = true;
		}
	}
}

// placed water that came or went marks the cells under it, a mesh's triangles are read once when it comes
void IceCover::UpdateLandMeshes()
{
	std::vector<LandMesh> meshes;
	meshes.reserve(waterMeshes.size());
	for (const auto& mesh : waterMeshes) {
		if (!mesh.shape) {
			continue;
		}
		const auto known = std::ranges::find(landMeshes, mesh.shape, &LandMesh::shape);
		if (known != landMeshes.end()) {
			meshes.push_back(std::move(*known));
			continue;
		}
		const auto& bound = mesh.shape->worldBound;
		LandMesh added{ mesh.shape, float4(bound.center.x - bound.radius, bound.center.y - bound.radius, bound.center.x + bound.radius, bound.center.y + bound.radius), DecodeWaterMesh(*mesh.shape) };
		if (!added.triangles) {
			for (size_t i = mesh.firstBox; i < mesh.firstBox + mesh.boxCount; ++i) {
				added.boxes.push_back(waterBoxes[i]);
			}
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

// nearest cells first, a cell already on the worker waits for its block before it is copied again
void IceCover::QueueCells()
{
	if (!cellsDirty) {
		return;
	}
	cellsDirty = false;
	std::vector<LandJob> jobs;
	const auto width = static_cast<int32_t>(landGrid.width);
	const int32_t center = width / 2;
	for (int32_t ring = 0; ring <= center; ++ring) {
		for (int32_t y = 0; y < width; ++y) {
			for (int32_t x = 0; x < width; ++x) {
				if (std::max(std::abs(x - center), std::abs(y - center)) != ring) {
					continue;
				}
				const uint32_t slot = LandSlot(landGrid.originX + x, landGrid.originY + y);
				if (!dirtyCells[slot] || queuedCells[slot]) {
					continue;
				}
				dirtyCells[slot] = 0;
				if (!landCells[slot]) {
					perFrame.ValidBlocks[slot / 32] &= ~(1u << (slot % 32));
					continue;
				}
				queuedCells[slot] = 1;
				jobs.push_back(MakeLandJob(static_cast<uint32_t>(x), static_cast<uint32_t>(y)));
			}
		}
	}
	if (jobs.empty()) {
		return;
	}
	{
		std::scoped_lock lock(landLock);
		for (auto& job : jobs) {
			landJobs.push_back(std::move(job));
		}
	}
	if (!landWorker.joinable()) {
		landWorker = std::jthread(std::bind_front(&IceCover::RunLandWorker, this));
	}
	landWake.notify_one();
}

// this cell's heights with the last row and column of the cells before it, and the placed water over it
IceCover::LandJob IceCover::MakeLandJob(uint32_t a_x, uint32_t a_y) const
{
	LandJob job{ landGrid.originX + static_cast<int32_t>(a_x), landGrid.originY + static_cast<int32_t>(a_y), landGeneration };
	// this cell, the one before it in x, in y, and in both
	const std::array<const RE::TESObjectLAND*, 4> lands{ GetGridLand(landGrid, a_x, a_y), a_x > 0 ? GetGridLand(landGrid, a_x - 1, a_y) : nullptr, a_y > 0 ? GetGridLand(landGrid, a_x, a_y - 1) : nullptr, a_x > 0 && a_y > 0 ? GetGridLand(landGrid, a_x - 1, a_y - 1) : nullptr };
	job.heights.assign(static_cast<size_t>(LandRing) * LandRing, NoLand);
	for (int32_t row = -1; row <= CellVertices; ++row) {
		for (int32_t column = -1; column <= CellVertices; ++column) {
			const auto* land = lands[static_cast<size_t>(column < 0) + 2 * static_cast<size_t>(row < 0)];
			if (!land) {
				continue;
			}
			job.heights[static_cast<size_t>(row + 1) * LandRing + static_cast<size_t>(column + 1)] = LandHeight(*land, static_cast<uint32_t>(column < 0 ? CellVertices - 1 : column), static_cast<uint32_t>(row < 0 ? CellVertices - 1 : row));
		}
	}
	const float minX = static_cast<float>(job.cellX) * Util::ExteriorCellSize;
	const float minY = static_cast<float>(job.cellY) * Util::ExteriorCellSize;
	const float maxX = minX + Util::ExteriorCellSize;
	const float maxY = minY + Util::ExteriorCellSize;
	for (const auto& mesh : landMeshes) {
		if (mesh.bounds.z < minX || mesh.bounds.x > maxX || mesh.bounds.w < minY || mesh.bounds.y > maxY) {
			continue;
		}
		if (mesh.triangles) {
			job.meshes.push_back(mesh.triangles);
			continue;
		}
		job.boxes.insert(job.boxes.end(), mesh.boxes.begin(), mesh.boxes.end());
	}
	return job;
}

// runs on the land worker, from the job's copies only
IceCover::LandBlock IceCover::BuildLandBlock(const LandJob& a_job)
{
	static_assert(CellVertices == LAND_CELL_VERTICES && BlockTexels == LAND_BLOCK_TEXELS);
	LandBlock block{ a_job.cellX, a_job.cellY, a_job.generation };
	block.water.assign(static_cast<size_t>(BlockTexels) * BlockTexels, NoLand);
	block.vertices.assign(static_cast<size_t>(CellVertices) * CellVertices, float4(NoLand, 0.0f, 0.0f, 0.0f));
	// water below every vertex around the cell is under the land, no texel would take it
	float lowest = std::numeric_limits<float>::max();
	for (const float height : a_job.heights) {
		if (height != NoLand) {
			lowest = std::min(lowest, height);
		}
	}
	// a smooth slope per vertex, so the shore fade does not jump at every land triangle
	for (int32_t y = 0; y < CellVertices; ++y) {
		for (int32_t x = 0; x < CellVertices; ++x) {
			const float height = RingHeight(a_job.heights, x, y);
			if (height == NoLand) {
				continue;
			}
			auto& vertex = block.vertices[static_cast<size_t>(y * CellVertices + x)];
			vertex.x = height;
			vertex.y = Gradient(RingHeight(a_job.heights, x - 1, y), height, RingHeight(a_job.heights, x + 1, y));
			vertex.z = Gradient(RingHeight(a_job.heights, x, y - 1), height, RingHeight(a_job.heights, x, y + 1));
		}
	}
	const int32_t originX = a_job.cellX * BlockTexels;
	const int32_t originY = a_job.cellY * BlockTexels;
	for (const auto& mesh : a_job.meshes) {
		const auto& points = *mesh;
		for (size_t i = 0; i + 2 < points.size(); i += 3) {
			if (std::max({ points[i].z, points[i + 1].z, points[i + 2].z }) < lowest) {
				continue;
			}
			TraceWaterTriangle(block.water, a_job.heights, originX, originY, points[i], points[i + 1], points[i + 2]);
		}
	}
	for (const auto& box : a_job.boxes) {
		if (box.height < lowest) {
			continue;
		}
		TraceWaterBox(block.water, a_job.heights, originX, originY, box.bounds, box.height);
	}
	return block;
}

bool IceCover::HasLandJobs() const
{
	return !landJobs.empty();
}

// sleeps until a cell is queued
void IceCover::RunLandWorker(std::stop_token a_stop)
{
	while (!a_stop.stop_requested()) {
		LandJob job;
		{
			std::unique_lock lock(landLock);
			if (!landWake.wait(lock, a_stop, std::bind_front(&IceCover::HasLandJobs, this))) {
				return;
			}
			job = std::move(landJobs.front());
			landJobs.pop_front();
		}
		auto block = BuildLandBlock(job);
		{
			std::scoped_lock lock(landLock);
			landBlocks.push_back(std::move(block));
		}
		landReady.store(true, std::memory_order_release);
	}
}

// finished blocks go to their cell's place in the wrapped map, one whose cell left the grid meanwhile is dropped
void IceCover::UploadLand()
{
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

		texDesc.Width = perFrame.LandSize;
		texDesc.Height = perFrame.LandSize;
		texDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		srvDesc.Format = texDesc.Format;

		landVertexMap = std::make_unique<Texture2D>(texDesc, "IceCover::LandVertexMap");
		landVertexMap->CreateSRV(srvDesc);
	}
	if (!landReady.exchange(false, std::memory_order_acquire)) {
		return;
	}
	std::vector<LandBlock> blocks;
	{
		std::scoped_lock lock(landLock);
		blocks.swap(landBlocks);
	}
	for (const auto& block : blocks) {
		if (block.generation != landGeneration) {
			continue;
		}
		const uint32_t slot = LandSlot(block.cellX, block.cellY);
		if (slotCells[slot] != std::array{ block.cellX, block.cellY }) {
			continue;
		}
		queuedCells[slot] = 0;
		cellsDirty = true;
		const uint32_t left = slot % landGrid.width * LAND_BLOCK_TEXELS;
		const uint32_t top = slot / landGrid.width * LAND_BLOCK_TEXELS;
		const D3D11_BOX box{ left, top, 0, left + LAND_BLOCK_TEXELS, top + LAND_BLOCK_TEXELS, 1 };
		globals::d3d::context->UpdateSubresource(landMap->resource.get(), 0, &box, block.water.data(), LAND_BLOCK_TEXELS * sizeof(float), 0);
		const uint32_t vertexLeft = slot % landGrid.width * LAND_CELL_VERTICES;
		const uint32_t vertexTop = slot / landGrid.width * LAND_CELL_VERTICES;
		const D3D11_BOX vertexBox{ vertexLeft, vertexTop, 0, vertexLeft + LAND_CELL_VERTICES, vertexTop + LAND_CELL_VERTICES, 1 };
		globals::d3d::context->UpdateSubresource(landVertexMap->resource.get(), 0, &vertexBox, block.vertices.data(), LAND_CELL_VERTICES * sizeof(float4), 0);
		perFrame.ValidBlocks[slot / 32] |= 1u << (slot % 32);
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
	{
		RE::BSSpinLockGuard guard(a_waterSystem.lock);
		for (const auto& object : a_waterSystem.waterObjects) {
			if (!object || !object->shape || !object->waterType) {
				continue;
			}
			// flowmap water is a river, it only freezes along the banks
			const bool river = object->waterType->flags.any(RE::TESWaterForm::Flag::kEnableFlowmap);
			const bool freeze = a_freeze && (river ? settings.Rivers : settings.Enabled);
			const auto& bound = object->shape->worldBound;
			if (std::abs(bound.center.z - seaHeight) < SeaHeightTolerance) {
				continue;
			}
			waterMeshes.push_back({ object->shape, waterBoxes.size(), 0 });
			if (object->multiBounds.empty()) {
				waterBoxes.push_back({ float4(bound.center.x - bound.radius, bound.center.y - bound.radius, bound.center.x + bound.radius, bound.center.y + bound.radius), bound.center.z });
				waterMeshes.back().boxCount = 1;
				if (freeze) {
					AddLake(waterBoxes.back(), a_eye, river);
				}
				continue;
			}
			for (const auto& multiBound : object->multiBounds) {
				if (multiBound && multiBound->size.z <= FlatBoundHeight) {
					waterBoxes.push_back({ float4(multiBound->center.x - multiBound->size.x, multiBound->center.y - multiBound->size.y, multiBound->center.x + multiBound->size.x, multiBound->center.y + multiBound->size.y), multiBound->center.z, multiBound->size.z });
					waterMeshes.back().boxCount++;
					if (freeze) {
						AddLake(waterBoxes.back(), a_eye, river);
					}
				}
			}
		}
	}
	if (lakes.size() > MAX_LAKES) {
		std::ranges::nth_element(lakes, lakes.begin() + MAX_LAKES, std::less{}, &Lake::distanceSq);
		lakes.resize(MAX_LAKES);
	}
}

void IceCover::AddLake(const WaterBox& a_box, const RE::NiPoint3& a_eye, bool a_river)
{
	const auto snow = globals::features::snowCover.SeasonalSnowAt(RE::NiPoint3((a_box.bounds.x + a_box.bounds.z) * 0.5f, (a_box.bounds.y + a_box.bounds.w) * 0.5f, a_box.height));
	if (!snow || *snow < FreezeSnowAmount) {
		return;
	}
	// the shelf grows out from the banks as the winter deepens past the point where lakes freeze
	const float shelf = a_river ? settings.ShoreDepth * std::clamp((*snow - FreezeSnowAmount) / (1.0f - FreezeSnowAmount), 0.0f, 1.0f) : -1.0f;
	if (a_river && shelf <= 0.0f) {
		return;
	}
	const auto summer = globals::features::snowCover.SummerSnowAt(RE::NiPoint3((a_box.bounds.x + a_box.bounds.z) * 0.5f, (a_box.bounds.y + a_box.bounds.w) * 0.5f, a_box.height));
	const bool permanent = summer && *summer >= FreezeSnowAmount;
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
	return found;
}

// a projectile goes on through the water to the bed, the ice it hit is where its flight crossed the lowest surface above it
RE::NiPoint3 IceCover::GetFireHit(const Fire& a_fire) const
{
	auto hit = a_fire.position;
	const Lake* crossed = nullptr;
	for (const auto& lake : lakes) {
		if (a_fire.velocity.z == 0.0f || a_fire.position.z >= lake.height) {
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
	if (!globals::features::snowCover.loaded) {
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

	ImGui::SliderFloat(T(TKEY("shore_depth"), "Shore ice depth"), &settings.ShoreDepth, MinShoreDepth, MaxShoreDepth, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("shore_depth_tooltip"), "How deep the river bed can get before shore ice stops. Fast water freezes over a third of that depth."));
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
