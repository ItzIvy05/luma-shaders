#include "InteriorVoxels.h"

#include "Features/Effects11.h"
#include "Features/GrassOptimizations/GrassMeshLibrary.h"
#include "Features/InteriorSun.h"
#include "Features/LinearLighting.h"
#include "Features/RadianceCascades/ComputePass.h"
#include "Globals.h"
#include "TruePBR.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "Utils/D3D.h"

namespace
{
	using PropertyFlag = RE::BSShaderProperty::EShaderPropertyFlag;

	constexpr uint kStageCount = 0;  // InteriorVoxelizeCS.hlsl
	constexpr uint kStageMark = 1;
	constexpr uint kStageNumber = 2;
	constexpr uint kStageArgs = 3;
	constexpr uint kStageFill = 4;
	constexpr uint kStageTint = 5;
	constexpr uint kStageRegionClear = 6;
	constexpr uint kHitsCount = 1;  // InteriorGatherCS.hlsl
	constexpr uint kHitsWrite = 2;
	constexpr uint kUntintedGlow = 0x80000000u;  // InteriorLightCS.hlsl

	constexpr uint kKeepFrames = 4;                                        // a light missing from the engine's list for fewer frames keeps its slot and its traced light
	constexpr uint kDoorStillFrames = 2;                                   // a door is built again once it has not moved for this many
	constexpr uint kSpreadRounds = 4;                                      // even, so the last one ends in the buffer the gather wrote
	constexpr uint kMostBricks = InteriorVoxels::kMaxBricks / 32 * 31;     // of a grid that moves, the rest is for the bricks doors move into
	constexpr uint kFrameGroups = 32768;                                   // a frame's light traces, past which the next light waits
	constexpr float kShareSeconds = 0.5f;                                  // until a new grid carries all its light
	constexpr float kCoverSlope = 4.0f;                                    // a grid smaller than the cell fades out over the last quarter of its reach
	constexpr float kRetraceDistance = InteriorVoxels::kVoxelSize * 0.5f;  // a light that moved or grew less reaches the same voxels; flicker stays under it
	constexpr float kSunRetraceCos = 0.99985f;                             // a degree
	constexpr UINT kSunWindowSlots[3] = { 56, 57, 58 };                    // WindowShadow.hlsli
	constexpr float kAlbedo = 0.2f;                                        // of a mesh whose texture cannot be read

	constexpr UINT kBindRead = D3D11_BIND_SHADER_RESOURCE;
	constexpr UINT kBindWrite = D3D11_BIND_UNORDERED_ACCESS;

	/// A gpu buffer with the views its binds ask for: structured, or raw words for a stride of 0.
	eastl::unique_ptr<Buffer> MakeBuffer(const char* a_name, uint a_stride, uint64_t a_count, UINT a_binds, UINT a_misc = 0, const void* a_data = nullptr)
	{
		const bool raw = a_stride == 0;
		const uint64_t bytes = a_count * (raw ? sizeof(uint) : a_stride);
		if (bytes > UINT_MAX)
			DX::ThrowIfFailed(E_OUTOFMEMORY);
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = (UINT)bytes;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = a_binds;
		desc.MiscFlags = a_misc | (raw ? D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS : D3D11_RESOURCE_MISC_BUFFER_STRUCTURED);
		desc.StructureByteStride = a_stride;
		D3D11_SUBRESOURCE_DATA init{ a_data, 0, 0 };
		auto buffer = eastl::make_unique<Buffer>(desc, a_data ? &init : nullptr, a_name);
		const DXGI_FORMAT format = raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_UNKNOWN;
		if (a_binds & kBindRead) {
			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{ .Format = format, .ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX };
			srvDesc.BufferEx = { 0, (UINT)a_count, raw ? (UINT)D3D11_BUFFEREX_SRV_FLAG_RAW : 0u };
			buffer->CreateSRV(srvDesc);
		}
		if (a_binds & kBindWrite) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{ .Format = format, .ViewDimension = D3D11_UAV_DIMENSION_BUFFER };
			uavDesc.Buffer = { 0, (UINT)a_count, raw ? (UINT)D3D11_BUFFER_UAV_FLAG_RAW : 0u };
			buffer->CreateUAV(uavDesc);
		}
		return buffer;
	}

	template <class T>
	eastl::unique_ptr<Buffer> MakeTable(const std::vector<T>& a_rows, const char* a_name)
	{
		return MakeBuffer(a_name, sizeof(T), a_rows.size(), kBindRead, 0, a_rows.data());
	}

	/// A structured buffer the cpu writes from the start whenever its rows change.
	template <class T>
	eastl::unique_ptr<StructuredBuffer> MakeUpload(uint a_count, const char* a_name)
	{
		auto buffer = eastl::make_unique<StructuredBuffer>(StructuredBufferDesc<T>((uint64_t)a_count, false, true), a_count, a_name);
		buffer->CreateSRV();
		return buffer;
	}

	/// The cpu's copy of a gpu buffer of the same size and stride.
	void MakeStaging(winrt::com_ptr<ID3D11Buffer>& a_buffer, const D3D11_BUFFER_DESC& a_source, const char* a_name)
	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = a_source.ByteWidth;
		desc.Usage = D3D11_USAGE_STAGING;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		desc.MiscFlags = a_source.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		desc.StructureByteStride = a_source.StructureByteStride;
		a_buffer = nullptr;
		DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&desc, nullptr, a_buffer.put()));
		Util::SetResourceName(a_buffer.get(), "%s", a_name);
	}

	/// The words of a staging copy, none while the gpu has yet to write it.
	std::vector<uint> ReadStaging(ID3D11Buffer* a_staging)
	{
		auto context = globals::d3d::context;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(context->Map(a_staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)))
			return {};
		D3D11_BUFFER_DESC desc{};
		a_staging->GetDesc(&desc);
		const auto* words = static_cast<const uint*>(mapped.pData);
		std::vector<uint> result(words, words + desc.ByteWidth / sizeof(uint));
		context->Unmap(a_staging, 0);
		return result;
	}

	template <class T>
	void Clear(const T& a_resource)
	{
		constexpr uint zero[4] = {};
		globals::d3d::context->ClearUnorderedAccessViewUint(a_resource.uav.get(), zero);
	}

	/// The squared distance from a point to a box, 0 inside it.
	float DistanceSquared(const RE::NiPoint3& a_point, const RE::NiPoint3& a_min, const RE::NiPoint3& a_max)
	{
		float sum = 0.0f;
		for (int a = 0; a < 3; ++a) {
			const float beyond = std::max({ a_min[a] - a_point[a], 0.0f, a_point[a] - a_max[a] });
			sum += beyond * beyond;
		}
		return sum;
	}
}

void InteriorVoxels::SetupResources()
{
	voxelCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<VoxelCB>(), "RadianceCascades::VoxelCB");
	lights = MakeUpload<LightLimitFix::LightData>(kMaxLights, "RadianceCascades::VoxelLights");
	slotKeys = MakeUpload<uint>(kMaxLights, "RadianceCascades::VoxelSlotKeys");
	cones = MakeUpload<Cone>(kMaxLights, "RadianceCascades::VoxelLightCones");
	jobs = MakeUpload<Job>(kMaxLights, "RadianceCascades::VoxelVisibilityJobs");
	textureAlbedo = MakeBuffer("RadianceCascades::VoxelTextureAlbedo", sizeof(float4), kMaxTextures, kBindRead | kBindWrite);
	brickCoords = MakeBuffer("RadianceCascades::VoxelBrickCoords", sizeof(uint), kMaxBricks, kBindRead | kBindWrite);
	brickFree = MakeBuffer("RadianceCascades::VoxelFreeBricks", sizeof(uint), kMaxBricks + 1, kBindWrite);
	brickArgs = MakeBuffer("RadianceCascades::VoxelBrickArgs", 0, 4, kBindWrite, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS);
	sideArgs = MakeBuffer("RadianceCascades::VoxelSideArgs", 0, 4, kBindRead | kBindWrite, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS);
	hitWords = MakeBuffer("RadianceCascades::VoxelHitWords", sizeof(uint), 1, kBindWrite);
	statsFrame = MakeBuffer("RadianceCascades::VoxelStats", sizeof(uint), kStatCount, kBindWrite);
	statsTotal = MakeBuffer("RadianceCascades::VoxelStatTotals", sizeof(uint), kStatTotals, kBindWrite);
	MakeStaging(hitStaging, hitWords->desc, "RadianceCascades::VoxelHitWords Staging");
	D3D11_BUFFER_DESC statsDesc = statsFrame->desc;
	statsDesc.ByteWidth += statsTotal->desc.ByteWidth;
	for (auto& staging : statsStaging)
		MakeStaging(staging, statsDesc, "RadianceCascades::VoxelStats Staging");
	statsPending = {};
	Reset();
}

void InteriorVoxels::CompileShaders()
{
	voxelizeCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\InteriorVoxelizeCS.hlsl");
	slideCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\InteriorSlideCS.hlsl");
	textureCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\InteriorAlbedoCS.hlsl", {}, "averageTexture");
	albedoCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\InteriorAlbedoCS.hlsl", {}, "cells");
	visibilityCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\InteriorVisibilityCS.hlsl");
	sunCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\InteriorVisibilityCS.hlsl", {}, "sun");
	lightCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\InteriorLightCS.hlsl");
	mipCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\InteriorMipCS.hlsl");
	collectCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\InteriorSidesCS.hlsl", {}, "collect");
	sideArgsCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\InteriorSidesCS.hlsl", {}, "args");
	linksCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\InteriorSidesCS.hlsl", {}, "links");
	conesCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\InteriorGatherCS.hlsl", {}, "cones");
	hitsCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\InteriorGatherCS.hlsl", {}, "hits");
	spreadCS = CompileComputePass(L"Data\\Shaders\\RadianceCascades\\InteriorSpreadCS.hlsl");
	Reset();
}

bool InteriorVoxels::ShadersReady() const
{
	return voxelizeCS && slideCS && textureCS && albedoCS && visibilityCS && sunCS && lightCS && mipCS && collectCS && sideArgsCS && linksCS && conesCS && hitsCS && spreadCS;
}

std::array<ID3D11ShaderResourceView*, 4> InteriorVoxels::CascadeSRVs() const
{
	return { grid.brickMap->srv.get(), grid.cellInfo->srv.get(), grid.radiance->srv.get(), grid.cellBounce->srv.get() };
}

void InteriorVoxels::Reset()
{
	if (!gridCell)
		return;
	gridCell = nullptr;
	gridStage = GridStage::kEmpty;
	failed = false;
	collected = {};
	bitsStaging = nullptr;
	grid = {};
	placed.clear();
	share = 0.0f;
	cover = {};
	for (uint i = 0; i < slotCount; ++i)
		slots[i] = Slot{ .generation = slots[i].generation };
	slotCount = 0;
	slotOf.clear();
	textureIndex.clear();
	surfaceRows.clear();
	instanceTextures.clear();
	emits.clear();
	pending.clear();
	emitters.clear();
	watchingDoors = false;
	watched.clear();
	doorBounds.clear();
}

bool InteriorVoxels::Update(RE::TESObjectCELL* a_cell, bool a_follow)
{
	// the same cell loaded once more, as from a save, has its references placed anew
	if (loadedCell.exchange(nullptr) == a_cell || gridCell != a_cell) {
		Reset();
		gridCell = a_cell;
	}
	if (!a_cell || failed)
		return false;

	ID3D11Buffer* cbs[] = { voxelCB->CB() };
	globals::d3d::context->CSSetConstantBuffers(2, 1, cbs);
	try {
		if (gridStage == GridStage::kEmpty) {
			// the engine sends TESCellFullyLoadedEvent as it sets this, once every reference's 3D is in
			const auto* loaded = a_cell->GetRuntimeData().loadedData;
			if (loaded && loaded->refsFullyLoaded)
				StartGrid(a_cell);
		} else if (gridStage == GridStage::kCounting) {
			if (const auto bits = ReadStaging(bitsStaging.get()); !bits.empty())
				FinishGrid(bits.data());
		} else {
			CheckPendingTextures();
			WatchDoors(a_cell);
			if (a_follow)
				FollowCamera(a_cell);
		}
	} catch (const std::exception& e) {
		logger::warn("[RadianceCascades] The interior voxel grid could not be built ({}); the interior layer stays off for this cell.", e.what());
		Reset();
		gridCell = a_cell;
		failed = true;
	}
	if (gridStage != GridStage::kBuilt)
		return false;
	share = std::min(share + *globals::game::deltaTime / kShareSeconds, 1.0f);
	cover = window.Whole() ? Cover{ share, 0.0f } : Cover{ kCoverSlope * share, kCoverSlope / std::max(Reach(), 1.0f) };
	return true;
}

bool InteriorVoxels::IsVoxelSource(RE::TESObjectREFR* a_ref)
{
	if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted())
		return false;
	const auto* base = a_ref->GetBaseObject();
	if (!base)
		return false;
	switch (base->GetFormType()) {
	case RE::FormType::Static:
	case RE::FormType::MovableStatic:
	case RE::FormType::Furniture:
	case RE::FormType::Door:
	case RE::FormType::Container:
	case RE::FormType::Activator:
	case RE::FormType::TalkingActivator:
	case RE::FormType::Light:
	case RE::FormType::Tree:
	case RE::FormType::Flora:
		return true;
	default:
		return false;
	}
}

// markers and switched-off parts are culled somewhere between the shape and the reference's root
bool InteriorVoxels::IsHidden(RE::NiAVObject* a_object, RE::NiAVObject* a_root)
{
	for (auto* object = a_object; object; object = object->parent) {
		if (object->GetAppCulled())
			return true;
		if (object == a_root)
			break;
	}
	return false;
}

// lit, opaque, unskinned static triangles only; the engine's own rule for its static index lists (se 0x12de880 / ae 0x14c7fb0 / 1.7.104 0x15343e0) plus skinning
RE::BSVisit::BSVisitControl InteriorVoxels::CollectGeometry(RE::BSGeometry* a_geometry, RE::NiAVObject* a_root, Collection& a_collection)
{
	constexpr auto next = RE::BSVisit::BSVisitControl::kContinue;
	const auto type = a_geometry->GetType().get();
	if (type != RE::BSGeometry::Type::kTriShape && type != RE::BSGeometry::Type::kMultiIndexTriShape)
		return next;
	const auto& data = a_geometry->GetGeometryRuntimeData();
	if (data.skinInstance || !data.rendererData || !data.rendererData->vertexBuffer || !data.rendererData->indexBuffer)
		return next;
	auto* property = netimmerse_cast<RE::BSLightingShaderProperty*>(data.shaderProperty.get());
	if (!property || !property->material)
		return next;
	// alpha tested counts as solid, as in the engine's own shadow maps; only blended is skipped
	const auto* alpha = data.alphaProperty.get();
	if (alpha && alpha->GetAlphaBlending())
		return next;
	if (IsHidden(a_geometry, a_root) || (a_collection.region && !InRegion(a_geometry->worldBound, a_collection)))
		return next;

	auto [entry, added] = a_collection.meshIndex.try_emplace(data.rendererData, static_cast<uint>(a_collection.meshes.size()));
	if (added) {
		auto* vertexBuffer = reinterpret_cast<ID3D11Buffer*>(data.rendererData->vertexBuffer);
		auto* indexBuffer = reinterpret_cast<ID3D11Buffer*>(data.rendererData->indexBuffer);
		D3D11_BUFFER_DESC vertexDesc{};
		vertexBuffer->GetDesc(&vertexDesc);
		D3D11_BUFFER_DESC indexDesc{};
		indexBuffer->GetDesc(&indexDesc);
		// the engine reads the stride from the desc's low nibble; clib's GetSize counts every position as full precision
		const auto desc = data.rendererData->vertexDesc;
		const uint stride = VertexStrideFromDesc(std::bit_cast<uint64_t>(desc));
		const auto& counts = a_geometry->AsTriShape()->GetTrishapeRuntimeData();
		const uint vertexCount = stride ? std::min<uint>(counts.vertexCount, vertexDesc.ByteWidth / stride) : 0;
		const uint triangleCount = std::min<uint>(counts.triangleCount, indexDesc.ByteWidth / (3 * sizeof(uint16_t)));
		if (vertexCount == 0 || triangleCount == 0) {
			a_collection.meshIndex.erase(entry);
			return next;
		}
		Mesh mesh{};
		mesh.vertexOffset = a_collection.vertexBytes;
		mesh.indexOffset = a_collection.indexBytes;
		mesh.stride = stride;
		if (desc.HasFlag(RE::BSGraphics::Vertex::VF_NORMAL))
			mesh.flags |= 2u | (desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_NORMAL) << 8);
		if (desc.HasFlag(RE::BSGraphics::Vertex::VF_COLORS))
			mesh.flags |= 4u | (desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_COLOR) << 16);
		const uint vertexBytes = vertexCount * stride;
		const uint indexBytes = triangleCount * 3 * static_cast<uint>(sizeof(uint16_t));
		a_collection.sources.push_back({ vertexBuffer, indexBuffer, vertexBytes, indexBytes, triangleCount });
		a_collection.meshes.push_back(mesh);
		a_collection.vertexBytes += (vertexBytes + 15) & ~15u;
		a_collection.indexBytes += (indexBytes + 15) & ~15u;
	}

	Surface surface;
	surface.property.reset(property);
	// an alpha tested mesh lets light through where its texture is cut away
	surface.alphaRef = alpha && alpha->GetAlphaTesting() ? alpha->alphaThreshold : 0u;
	surface.pbr = IsMaterialOfType<BSLightingShaderMaterialPBR>(property->material);
	surface.window = globals::features::interiorSun.IsGlowingWindow(*property, a_geometry);

	const auto& world = a_geometry->world;
	Instance instance{};
	for (int r = 0; r < 3; ++r) {
		for (int c = 0; c < 3; ++c)
			instance.rows[r][c] = world.rotate.entry[r][c] * world.scale;
		instance.rows[r][3] = world.translate[r];
	}
	instance.mesh = entry->second;
	instance.triangleStart = a_collection.triangleCount;
	instance.flags = property->flags.any(PropertyFlag::kTwoSided) ? 1u : 0u;
	// true pbr keeps its base colour in the diffuse slot and ignores vertex colour (Lighting.hlsl, vertexColor)
	if (!surface.pbr && property->flags.any(PropertyFlag::kVertexColors))
		instance.flags |= 2u;
	a_collection.triangleCount += a_collection.sources[instance.mesh].triangleCount;
	a_collection.instances.push_back(instance);
	a_collection.surfaces.push_back(std::move(surface));

	const auto& bound = a_geometry->worldBound;
	for (int a = 0; a < 3; ++a) {
		a_collection.boundsMin[a] = std::min(a_collection.boundsMin[a], bound.center[a] - bound.radius);
		a_collection.boundsMax[a] = std::max(a_collection.boundsMax[a], bound.center[a] + bound.radius);
	}
	return next;
}

bool InteriorVoxels::InRegion(const RE::NiBound& a_bound, const Collection& a_collection)
{
	const auto lo = a_bound.center - a_bound.radius;
	const auto hi = a_bound.center + a_bound.radius;
	return lo.x <= a_collection.regionMax.x && lo.y <= a_collection.regionMax.y && lo.z <= a_collection.regionMax.z && hi.x >= a_collection.regionMin.x && hi.y >= a_collection.regionMin.y && hi.z >= a_collection.regionMin.z;
}

RE::BSContainer::ForEachResult InteriorVoxels::CollectReference(RE::TESObjectREFR* a_ref, Collection& a_collection)
{
	constexpr auto next = RE::BSContainer::ForEachResult::kContinue;
	auto* root = IsVoxelSource(a_ref) ? a_ref->Get3D() : nullptr;
	if (!root || (a_collection.region && !InRegion(root->worldBound, a_collection)))
		return next;
	RE::BSVisit::TraverseScenegraphGeometries(root, [&a_collection, root](RE::BSGeometry* a_geometry) { return CollectGeometry(a_geometry, root, a_collection); });
	const auto& bound = root->worldBound;
	const auto type = a_ref->GetBaseObject()->GetFormType();
	const bool opens = type == RE::FormType::Door || type == RE::FormType::Container;
	// a leaf swings to within twice its bound
	if (!a_collection.region)
		a_collection.placed.push_back({ a_ref->GetFormID(), { bound.center, opens ? 2.0f * bound.radius : bound.radius } });
	// the forms that send open and close events: where each is now, so a rebuild clears where it was
	if (opens)
		a_collection.doors.emplace_back(a_ref->GetHandle(), bound);
	return next;
}

// each distinct mesh once; kit pieces share their renderer data
void InteriorVoxels::Upload(Collection& a_collection)
{
	a_collection.vertexData = MakeBuffer("RadianceCascades::VoxelVertices", 0, a_collection.vertexBytes / 4, kBindRead);
	a_collection.indexData = MakeBuffer("RadianceCascades::VoxelIndices", 0, a_collection.indexBytes / 4, kBindRead);
	auto context = globals::d3d::context;
	for (size_t i = 0; i < a_collection.sources.size(); ++i) {
		const auto& source = a_collection.sources[i];
		const auto& mesh = a_collection.meshes[i];
		const D3D11_BOX vertexBox{ 0, 0, 0, source.vertexBytes, 1, 1 };
		context->CopySubresourceRegion(a_collection.vertexData->resource.get(), 0, mesh.vertexOffset, 0, 0, source.vertexBuffer, 0, &vertexBox);
		const D3D11_BOX indexBox{ 0, 0, 0, source.indexBytes, 1, 1 };
		context->CopySubresourceRegion(a_collection.indexData->resource.get(), 0, mesh.indexOffset, 0, 0, source.indexBuffer, 0, &indexBox);
	}
	a_collection.meshTable = MakeTable(a_collection.meshes, "RadianceCascades::VoxelMeshes");
	a_collection.instanceTable = MakeTable(a_collection.instances, "RadianceCascades::VoxelInstances");
}

// one pass of the bound shader, in rows where the groups are too many for one
void InteriorVoxels::Dispatch(uint a_stage, uint a_groups)
{
	constexpr uint maxGroups = D3D11_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
	cb.Stage = a_stage;
	cb.GroupsX = std::min(a_groups, maxGroups);
	voxelCB->Update(cb);
	globals::d3d::context->Dispatch(cb.GroupsX, ThreadGroups(a_groups, maxGroups), 1);
}

// the radiance buffer holds the vertex colour sums until the first relight overwrites every lit face
void InteriorVoxels::Voxelize(const Collection& a_collection, std::initializer_list<uint> a_stages)
{
	auto srv = [](const auto& a_buffer) { return a_buffer ? a_buffer->srv.get() : nullptr; };
	auto uav = [](const auto& a_buffer) { return a_buffer ? a_buffer->uav.get() : nullptr; };
	const uint regionBricks = (cb.RegionMax[0] - cb.RegionMin[0]) * (cb.RegionMax[1] - cb.RegionMin[1]) * (cb.RegionMax[2] - cb.RegionMin[2]);
	cb.InstanceCount = static_cast<uint>(a_collection.instances.size());
	cb.TriangleCount = a_collection.triangleCount;
	ComputePass pass(voxelizeCS.get(), { srv(a_collection.vertexData), srv(a_collection.indexData), srv(a_collection.meshTable), srv(a_collection.instanceTable) },
		{ uav(grid.brickMap), brickCoords->uav.get(), brickArgs->uav.get(), uav(grid.cellInfo), uav(grid.radiance), uav(grid.cellInstance), uav(grid.cellTint), brickFree->uav.get() });
	for (const uint stage : a_stages) {
		uint threads = cb.RegionBuild ? regionBricks * kBrickCells : cb.CellCount;
		if (stage == kStageCount || stage == kStageMark || stage == kStageFill)
			threads = a_collection.triangleCount;
		else if (stage == kStageNumber)
			threads = regionBricks;
		else if (stage == kStageArgs)
			threads = 1;
		Dispatch(stage, ThreadGroups(threads, 64));
	}
}

void InteriorVoxels::StartGrid(RE::TESObjectCELL* a_cell)
{
	{
		std::scoped_lock lock(doorLock);
		doorEvents.clear();
	}
	watchingDoors = true;
	a_cell->ForEachReference([this](RE::TESObjectREFR* a_ref) { return CollectReference(a_ref, collected); });
	for (const auto& [handle, bound] : collected.doors)
		doorBounds[handle.native_handle()] = bound;
	if (collected.instances.empty()) {
		failed = true;
		return;
	}
	meshTotal = static_cast<uint>(collected.instances.size());
	triangleTotal = collected.triangleCount;
	TakeSurfaces(collected);
	Upload(collected);
	CountBricks();
	gridStage = GridStage::kCounting;
}

// a bit for every brick of the cell with a surface; the cpu picks the grid's place by them
void InteriorVoxels::CountBricks()
{
	constexpr int longest = BrickWindow::kMaxCellBlocks * BrickWindow::kBlockBricks;
	countedFrom = Camera();
	countedAll = true;
	uint words = 2;
	for (int a = 0; a < 3; ++a) {
		const int first = static_cast<int>(std::floor(collected.boundsMin[a] / kBrickSize));
		const int count = std::max(static_cast<int>(std::floor(collected.boundsMax[a] / kBrickSize)) - first + 1, 1);
		const int span = std::min(count, longest);
		const int around = static_cast<int>(std::floor(countedFrom[a] / kBrickSize)) - span / 2;
		countedAll &= span == count;
		cellCorner[a] = std::clamp(around, first, first + count - span) * kBrickSize;
		cellBlocks[a] = (span + BrickWindow::kBlockBricks - 1) / BrickWindow::kBlockBricks;
		words *= cellBlocks[a];
		cb.GridOrigin[a] = cellCorner[a];
		cb.GridDims[a] = cellBlocks[a] * BrickWindow::kBlockBricks;
		cb.RegionMin[a] = 0;
		cb.RegionMax[a] = cb.GridDims[a];
	}
	cb.RegionBuild = 0;
	grid.cellInfo = MakeBuffer("RadianceCascades::VoxelBrickBits", sizeof(uint), words, kBindWrite);
	MakeStaging(bitsStaging, grid.cellInfo->desc, "RadianceCascades::VoxelBrickBits Staging");
	Clear(*grid.cellInfo);
	Voxelize(collected, { kStageCount });
	globals::d3d::context->CopyResource(bitsStaging.get(), grid.cellInfo->resource.get());
}

void InteriorVoxels::FinishGrid(const uint* a_bits)
{
	window.Fit(cellBlocks, a_bits, kMaxBricks, kMostBricks);
	window.Place(CameraBlocks());
	PlaceGrid();
	if (!window.Whole()) {
		placed = std::move(collected.placed);
		logger::info("[RadianceCascades] This interior is too large for one voxel grid; a grid of {} x {} x {} bricks follows the camera.", cb.GridDims[0], cb.GridDims[1], cb.GridDims[2]);
	}
	const uint bricks = window.Most();
	cb.BrickCap = std::min(bricks + bricks / 4 + 64, kMaxBricks);  // room for the bricks doors move into
	cb.CellCount = cb.BrickCap * kBrickCells;
	auto make = [this](const char* a_name, uint a_wordsPerCell) { return MakeBuffer(a_name, sizeof(uint), (uint64_t)cb.CellCount * a_wordsPerCell, kBindRead | kBindWrite); };
	grid.brickMap = MakeBrickMap();
	grid.cellInfo = make("RadianceCascades::VoxelCellInfo", 1);
	grid.cellInstance = make("RadianceCascades::VoxelCellInstance", 1);
	grid.cellTint = make("RadianceCascades::VoxelCellTint", 1);
	grid.cellAlbedo = make("RadianceCascades::VoxelCellAlbedo", 1);
	grid.cellVisibility = make("RadianceCascades::VoxelCellVisibility", kVisibilityWords);
	grid.cellSun = make("RadianceCascades::VoxelCellSun", 1);
	grid.cellBounce = make("RadianceCascades::VoxelCellBounce", kCellSides);
	grid.cellSpread = make("RadianceCascades::VoxelCellSpread", kCellSides);
	grid.radiance = make("RadianceCascades::VoxelRadiance", kCellFaces);
	grid.sides = make("RadianceCascades::VoxelSides", 1);
	grid.links = make("RadianceCascades::VoxelSideLinks", 1);
	grid.brickLights = MakeBuffer("RadianceCascades::VoxelBrickLights", sizeof(uint), cb.BrickCap * kBrickLights, kBindRead | kBindWrite);
	grid.brickMip = MakeBuffer("RadianceCascades::VoxelBrickMip", sizeof(uint), cb.BrickCap * kMipWords, kBindRead | kBindWrite);
	grid.hitSpans = MakeBuffer("RadianceCascades::VoxelHitSpans", 2 * sizeof(uint), cb.CellCount, kBindRead | kBindWrite);
	for (const auto* buffer : { &grid.cellInfo, &grid.cellInstance, &grid.radiance, &grid.brickLights, &grid.cellVisibility, &grid.cellSun, &grid.cellBounce })
		Clear(**buffer);
	Clear(*brickArgs);
	Clear(*brickFree);
	Clear(*statsTotal);

	Voxelize(collected, { kStageMark, kStageNumber, kStageArgs, kStageFill, kStageTint });
	ResolveAlbedo();
	collected = {};
	bitsStaging = nullptr;
	sidesDirty = true;
	bothDue = true;
	sunDirty = true;
	gridStage = GridStage::kBuilt;
}

// the grid's corner and size from the window's, all of it to be built
void InteriorVoxels::PlaceGrid()
{
	cb.CutSides = 0;
	for (int a = 0; a < 3; ++a) {
		cb.GridOrigin[a] = cellCorner[a] + window.First()[a] * kBlockSize;
		cb.GridDims[a] = window.Size()[a] * BrickWindow::kBlockBricks;
		cb.RegionMin[a] = 0;
		cb.RegionMax[a] = cb.GridDims[a];
		cb.CutSides |= ((window.CutBelow(a) ? 1u : 0u) | (window.CutAbove(a) ? 2u : 0u)) << (2 * a);
	}
}

eastl::unique_ptr<Texture3D> InteriorVoxels::MakeBrickMap() const
{
	D3D11_TEXTURE3D_DESC desc = {
		.Width = cb.GridDims[0],
		.Height = cb.GridDims[1],
		.Depth = cb.GridDims[2],
		.MipLevels = 1,
		.Format = DXGI_FORMAT_R32_UINT,
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
	};
	auto map = eastl::make_unique<Texture3D>(desc, "RadianceCascades::VoxelBrickMap");
	map->CreateSRV({ .Format = desc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D, .Texture3D = { .MostDetailedMip = 0, .MipLevels = 1 } });
	map->CreateUAV({ .Format = desc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D, .Texture3D = { .MipSlice = 0, .FirstWSlice = 0, .WSize = desc.Depth } });
	Clear(*map);
	return map;
}

RE::NiPoint3 InteriorVoxels::Camera()
{
	const auto& camera = globals::game::frameBufferCached.GetCameraPosAdjust();
	return { camera.x, camera.y, camera.z };
}

BrickWindow::Point InteriorVoxels::CameraBlocks() const
{
	const auto offset = Camera() - cellCorner;
	return { offset.x / kBlockSize, offset.y / kBlockSize, offset.z / kBlockSize };
}

bool InteriorVoxels::CameraLeft() const
{
	constexpr float countedReach = kBlockSize * BrickWindow::kMaxCellBlocks / 4;
	return window.Left(CameraBlocks()) || (!countedAll && Camera().GetDistance(countedFrom) > countedReach);
}

// a block at a time, each once the hits of the last are recorded; a jump to somewhere else in the cell begins again there
void InteriorVoxels::FollowCamera(RE::TESObjectCELL* a_cell)
{
	if (CameraLeft()) {
		Reset();
		gridCell = a_cell;
		return;
	}
	const bool settled = !sidesDirty && (hitStage == HitStage::kReady || hitStage == HitStage::kOff);
	if (const auto step = window.Follow(CameraBlocks()); settled && step.axis >= 0)
		Slide(a_cell, step);
}

// the bricks the grid leaves give their room to those it moves onto; the light of the others carries on
void InteriorVoxels::Slide(RE::TESObjectCELL* a_cell, const BrickWindow::Step& a_step)
{
	constexpr uint block = BrickWindow::kBlockBricks;
	const int axis = a_step.axis;
	// the corner of the bricks that stay, before the move and after it
	uint before[3] = {};
	uint after[3] = {};
	(a_step.up ? before : after)[axis] = block;
	for (int a = 0; a < 3; ++a) {
		cb.RegionMin[a] = before[a];
		cb.RegionMax[a] = cb.GridDims[a] - after[a];
	}
	voxelCB->Update(cb);
	ComputePass(slideCS.get(), { grid.brickMap->srv.get() },
		{ brickCoords->uav.get(), brickFree->uav.get(), grid.cellInfo->uav.get(), grid.cellInstance->uav.get(), grid.radiance->uav.get(), grid.cellBounce->uav.get(), grid.brickLights->uav.get() })
		.DispatchIndirect(*brickArgs);
	if (grid.nextMap)
		Clear(*grid.nextMap);
	else
		grid.nextMap = MakeBrickMap();
	const D3D11_BOX staying{ cb.RegionMin[0], cb.RegionMin[1], cb.RegionMin[2], cb.RegionMax[0], cb.RegionMax[1], cb.RegionMax[2] };
	globals::d3d::context->CopySubresourceRegion(grid.nextMap->resource.get(), 0, after[0], after[1], after[2], grid.brickMap->resource.get(), 0, &staying);
	std::swap(grid.brickMap, grid.nextMap);

	window.Move(a_step);
	PlaceGrid();
	(a_step.up ? cb.RegionMin[axis] : cb.RegionMax[axis]) = a_step.up ? cb.GridDims[axis] - block : block;
	std::ranges::copy(cb.RegionMin, slabMin);
	std::ranges::copy(cb.RegionMax, slabMax);
	Collection collection = RegionCollection();
	for (const auto& [id, bound] : placed) {
		auto* ref = InRegion(bound, collection) ? RE::TESForm::LookupByID<RE::TESObjectREFR>(id) : nullptr;
		if (ref && ref->GetParentCell() == a_cell)
			CollectReference(ref, collection);
	}
	BuildRegion(collection, true);
}

// the bricks a moved door covers, built again from what overlaps them now
void InteriorVoxels::RebuildDoor(RE::TESObjectCELL* a_cell, const RE::NiPoint3& a_min, const RE::NiPoint3& a_max)
{
	for (int a = 0; a < 3; ++a) {
		const int highest = static_cast<int>(cb.GridDims[a]) - 1;
		const int lo = static_cast<int>(std::floor((a_min[a] - cb.GridOrigin[a]) / kBrickSize));
		const int hi = static_cast<int>(std::floor((a_max[a] - cb.GridOrigin[a]) / kBrickSize));
		if (hi < 0 || lo > highest)
			return;
		cb.RegionMin[a] = static_cast<uint>(std::max(lo, 0));
		cb.RegionMax[a] = static_cast<uint>(std::min(hi, highest)) + 1;
	}
	Collection collection = RegionCollection();
	a_cell->ForEachReference([&collection](RE::TESObjectREFR* a_ref) { return CollectReference(a_ref, collection); });
	BuildRegion(collection, false);
	bothDue = true;
}

InteriorVoxels::Collection InteriorVoxels::RegionCollection() const
{
	Collection collection;
	collection.region = true;
	collection.regionMin = CornerOf(cb.RegionMin);
	collection.regionMax = CornerOf(cb.RegionMax);
	return collection;
}

RE::NiPoint3 InteriorVoxels::CornerOf(const uint (&a_brick)[3]) const
{
	return { cb.GridOrigin[0] + a_brick[0] * kBrickSize, cb.GridOrigin[1] + a_brick[1] * kBrickSize, cb.GridOrigin[2] + a_brick[2] * kBrickSize };
}

float InteriorVoxels::DistanceSquaredToGrid(const RE::NiPoint3& a_point) const { return DistanceSquared(a_point, CornerOf({ 0, 0, 0 }), CornerOf(cb.GridDims)); }

// fills the region's bricks, new ones or as they were; the lights reaching them and the sun trace again
void InteriorVoxels::BuildRegion(Collection& a_collection, bool a_new)
{
	for (const auto& [handle, bound] : a_collection.doors)
		doorBounds[handle.native_handle()] = bound;
	cb.RegionBuild = 1;
	if (!a_new)
		Voxelize(a_collection, { kStageRegionClear });
	if (!a_collection.instances.empty()) {
		TakeSurfaces(a_collection);
		Upload(a_collection);
		Voxelize(a_collection, { kStageMark, kStageNumber, kStageArgs, kStageFill, kStageTint });
		ResolveAlbedo();
	}
	cb.RegionBuild = 0;

	for (uint i = 0; i < slotCount; ++i) {
		auto& slot = slots[i];
		// a light hidden since the last move lacks the bricks of that one too
		slot.retracePending |= std::exchange(slot.slabPending, false);
		const float away = DistanceSquared(slot.traced, a_collection.regionMin, a_collection.regionMax);
		if (slot.key == 0 || away >= slot.tracedRadius * slot.tracedRadius)
			continue;
		// nothing new stands between the bricks that stayed and a light among them, and a light's own map sees past the grid
		const bool among = away > 0.0f && DistanceSquaredToGrid(slot.traced) == 0.0f;
		(a_new && (slot.mapTraced || among) ? slot.slabPending : slot.retracePending) = true;
	}
	sidesDirty = true;
	sunDirty = true;
}

// gives each mesh its row in the tables the cells name it by; one still on the placeholder is watched until its texture lands
void InteriorVoxels::TakeSurfaces(Collection& a_collection)
{
	const size_t known = instanceTextures.size();
	for (size_t i = 0; i < a_collection.surfaces.size(); ++i) {
		const auto& surface = a_collection.surfaces[i];
		const auto* diffuse = DiffuseOf(surface);
		const uint texture = TextureIndex(diffuse, surface.pbr, false, surface.alphaRef);
		const uint next = static_cast<uint>(instanceTextures.size());
		uint& row = surfaceRows.try_emplace(surface.property.get(), next).first->second;
		// another texture: a new mesh where the engine freed the last one's property
		if (row != next && instanceTextures[row] != texture)
			row = next;
		a_collection.instances[i].surface = row;
		if (row != next)
			continue;
		instanceTextures.push_back(texture);
		if (!TextureReady(diffuse))
			pending.push_back({ surface, diffuse, row });

		emits.push_back(EmissionOf(surface));
		const auto* property = static_cast<const RE::BSLightingShaderProperty*>(surface.property.get());
		const auto* color = property->emissiveColor;
		const bool glows = color && property->emissiveMult > 0.0f && std::max({ color->red, color->green, color->blue }) > 0.0f;
		if (glows || property->flags.any(PropertyFlag::kExternalEmittance) || property->GetControllers())
			emitters.push_back({ surface, row });
	}
	if (instanceTextures.size() == known)
		return;
	grid.instanceTexture = MakeTable(instanceTextures, "RadianceCascades::VoxelInstanceTexture");
	grid.instanceEmit = MakeTable(emits, "RadianceCascades::VoxelInstanceEmit");
}

const RE::NiSourceTexture* InteriorVoxels::DiffuseOf(const Surface& a_surface)
{
	const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(a_surface.property->material);
	return material ? material->diffuseTexture.get() : nullptr;
}

// the engine gives a material its placeholder until the queued texture loads, then swaps the pointer in (BSLightingShaderMaterialBase::OnLoadTextureSet se 0x12cf480 / ae 0x14b7920 / 1.7.104 0x1523d20)
bool InteriorVoxels::TextureReady(const RE::NiSourceTexture* a_texture)
{
	static REL::Relocation<RE::NiTexture**> placeholder{ RELOCATION_ID(525021, 411503) };  // diffuse placeholder
	return a_texture && a_texture != *placeholder && a_texture->rendererTexture && a_texture->rendererTexture->resourceView;
}

// a texture's colour, averaged once from its smallest mip; the placeholder counts too, it is what the game draws
uint InteriorVoxels::TextureIndex(const RE::NiSourceTexture* a_texture, bool a_pbr, bool a_glow, uint a_alphaRef)
{
	if (!a_texture || !a_texture->rendererTexture || !a_texture->rendererTexture->resourceView)
		return kNoTexture;
	const uint flags = (a_pbr ? 1u : 0u) | (a_glow ? 2u : 0u);
	const auto key = reinterpret_cast<std::uintptr_t>(a_texture) | flags | (static_cast<std::uintptr_t>(a_alphaRef) << 56);
	if (const auto it = textureIndex.find(key); it != textureIndex.end())
		return it->second;
	auto* view = REX::W32::AsReal(a_texture->rendererTexture->resourceView);
	D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
	view->GetDesc(&viewDesc);
	if (textureIndex.size() >= kMaxTextures || viewDesc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
		return kNoTexture;
	const uint index = static_cast<uint>(textureIndex.size());
	textureIndex.emplace(key, index);

	cb.TextureIndex = index;
	cb.TextureFlags = flags | (a_alphaRef << 8);
	ComputePass pass(textureCS.get(), { view }, { textureAlbedo->uav.get() });
	Dispatch(0, 1);
	return index;
}

// a mesh's emission as Lighting.hlsl has it now (emitColor); nothing while its glow map is not there
InteriorVoxels::Emit InteriorVoxels::EmissionOf(const Surface& a_surface)
{
	const auto& property = *static_cast<const RE::BSLightingShaderProperty*>(a_surface.property.get());
	const auto* material = property.material;
	Emit emit{};
	if (!property.emissiveColor || !material)
		return emit;
	if (a_surface.pbr || material->GetFeature() == RE::BSShaderMaterial::Feature::kGlowMap) {
		const RE::NiSourceTexture* map = a_surface.pbr ? static_cast<const BSLightingShaderMaterialPBR*>(material)->emissiveTexture.get() : static_cast<const RE::BSLightingShaderMaterialGlowmap*>(material)->glowTexture.get();
		if (a_surface.pbr && map == globals::game::graphicsState->GetRuntimeData().defaultTextureBlack.get())
			return emit;
		emit.glow = TextureIndex(map, a_surface.pbr, true);
		if (emit.glow == kNoTexture)
			return emit;
		emit.glow |= a_surface.pbr ? kUntintedGlow : 0u;
	}
	const auto& linearLighting = globals::features::linearLighting;
	auto color = linearLighting.IsLinearLightingActive() ? linearLighting.EmissiveToWorking(property) : *property.emissiveColor * property.emissiveMult;
	color *= a_surface.window ? globals::features::interiorSun.settings.WindowGlowMultiplier : 1.0f;
	emit.color[0] = color.red;
	emit.color[1] = color.green;
	emit.color[2] = color.blue;
	return emit;
}

// windows follow the weather and the hour, animated glows their controllers
void InteriorVoxels::RefreshEmission()
{
	uint first = UINT_MAX;
	uint end = 0;
	for (const auto& emitter : emitters) {
		const Emit now = EmissionOf(emitter.surface);
		if (now == emits[emitter.instance])
			continue;
		emits[emitter.instance] = now;
		first = std::min(first, emitter.instance);
		end = std::max(end, emitter.instance + 1);
	}
	if (first < end) {
		const D3D11_BOX box{ first * (UINT)sizeof(Emit), 0, 0, end * (UINT)sizeof(Emit), 1, 1 };
		globals::d3d::context->UpdateSubresource(grid.instanceEmit->resource.get(), 0, &box, &emits[first], 0, 0);
	}
}

void InteriorVoxels::ResolveAlbedo()
{
	ComputePass pass(albedoCS.get(), { nullptr, grid.cellInstance->srv.get(), grid.cellTint->srv.get(), grid.instanceTexture->srv.get(), textureAlbedo->srv.get() }, { nullptr, grid.cellAlbedo->uav.get(), grid.cellInfo->uav.get() });
	Dispatch(0, ThreadGroups(cb.CellCount, 64));
}

void InteriorVoxels::CheckPendingTextures()
{
	bool changed = false;
	bool opened = false;
	for (auto it = pending.begin(); it != pending.end();) {
		const auto& surface = it->surface;
		const auto* diffuse = DiffuseOf(surface);
		const bool ready = TextureReady(diffuse);
		if (ready || diffuse != it->current) {
			it->current = diffuse;
			instanceTextures[it->instance] = TextureIndex(diffuse, surface.pbr, false, surface.alphaRef);
			changed = true;
			opened |= surface.alphaRef != 0;
		}
		it = ready ? pending.erase(it) : it + 1;
	}
	if (!changed)
		return;
	globals::d3d::context->UpdateSubresource(grid.instanceTexture->resource.get(), 0, nullptr, instanceTextures.data(), 0, 0);
	ResolveAlbedo();
	// a cutout's texture says how much of it is open to the lights, the sun and the cones
	for (uint i = 0; opened && i < slotCount; ++i)
		slots[i].retracePending = true;
	sunDirty |= opened;
	sidesDirty |= opened;
	bothDue |= opened;
}

void InteriorVoxels::RegisterEvents()
{
	if (auto* events = RE::ScriptEventSourceHolder::GetSingleton()) {
		events->AddEventSink<RE::TESOpenCloseEvent>(this);
		events->AddEventSink<RE::TESCellFullyLoadedEvent>(this);
	}
}

RE::BSEventNotifyControl InteriorVoxels::ProcessEvent(const RE::TESOpenCloseEvent* a_event, RE::BSTEventSource<RE::TESOpenCloseEvent>*)
{
	auto* ref = a_event ? a_event->ref.get() : nullptr;
	if (ref && watchingDoors) {
		std::scoped_lock lock(doorLock);
		doorEvents.push_back(ref->GetHandle());
	}
	return RE::BSEventNotifyControl::kContinue;
}

RE::BSEventNotifyControl InteriorVoxels::ProcessEvent(const RE::TESCellFullyLoadedEvent* a_event, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*)
{
	if (a_event)
		loadedCell = a_event->cell;
	return RE::BSEventNotifyControl::kContinue;
}

// nothing to do while no door has sent an event; a watched door costs a bound compare a frame until it settles
void InteriorVoxels::WatchDoors(RE::TESObjectCELL* a_cell)
{
	{
		std::scoped_lock lock(doorLock);
		for (const auto& handle : doorEvents) {
			if (std::ranges::none_of(watched, [&handle](const DoorWatch& a_watch) { return a_watch.handle == handle; }))
				watched.push_back({ handle });
		}
		doorEvents.clear();
	}
	for (auto it = watched.begin(); it != watched.end();)
		it = SettleDoor(a_cell, *it) ? watched.erase(it) : it + 1;
}

// true once the door is gone or built again: its bound unchanged for kDoorStillFrames and the engine no longer opening or closing it (BGSOpenCloseForm::GetOpenState se 14180 / ae 14288)
bool InteriorVoxels::SettleDoor(RE::TESObjectCELL* a_cell, DoorWatch& a_watch)
{
	const auto ref = a_watch.handle.get();
	auto* root = ref ? ref->Get3D() : nullptr;
	if (!root)
		return true;
	const auto& bound = root->worldBound;
	const bool moved = !(bound.center == a_watch.last.center) || bound.radius != a_watch.last.radius;
	a_watch.last = bound;
	a_watch.still = moved ? 0 : a_watch.still + 1;
	const auto state = RE::BGSOpenCloseForm::GetOpenState(ref.get());
	if (a_watch.still < kDoorStillFrames || state == RE::BGSOpenCloseForm::OPEN_STATE::kOpening || state == RE::BGSOpenCloseForm::OPEN_STATE::kClosing)
		return false;
	auto lo = bound.center - bound.radius;
	auto hi = bound.center + bound.radius;
	if (const auto it = doorBounds.find(a_watch.handle.native_handle()); it != doorBounds.end()) {
		const auto oldLo = it->second.center - it->second.radius;
		const auto oldHi = it->second.center + it->second.radius;
		lo = { std::min(lo.x, oldLo.x), std::min(lo.y, oldLo.y), std::min(lo.z, oldLo.z) };
		hi = { std::max(hi.x, oldHi.x), std::max(hi.y, oldHi.y), std::max(hi.z, oldHi.z) };
	}
	RebuildDoor(a_cell, lo, hi);
	return true;
}

// a light gone from the scene for kKeepFrames frees its slot; the brick entries it leaves behind stop matching the slot's key
void InteriorVoxels::TakeLights()
{
	takenCount = hiddenCount = outsideCount = droppedCount = 0;
	for (uint i = 0; i < slotCount; ++i)
		slots[i].seen = false;
	const auto& scene = globals::game::smState->shadowSceneNode[0]->GetRuntimeData();
	for (const auto& light : scene.activeLights)
		TakeLight(light.get(), false);
	for (const auto& light : scene.activeShadowLights)
		TakeLight(light.get(), true);

	uint used = 0;
	for (uint i = 0; i < slotCount; ++i) {
		auto& slot = slots[i];
		slot.missed = slot.seen ? 0 : slot.missed + 1;
		if (slot.key != 0 && slot.missed > kKeepFrames) {
			slotOf.erase(slot.light);
			slot = Slot{ .generation = slot.generation };
		}
		if (slot.key != 0)
			used = i + 1;
	}
	slotCount = used;
}

// every light in the cell, unlike llf's list: no distance dimming and no shadow-mask drop, so light off screen stays; llf's own hidden test
void InteriorVoxels::TakeLight(RE::BSLight* a_light, bool a_shadow)
{
	auto* niLight = a_light ? a_light->light.get() : nullptr;
	if (!niLight || niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden)) {
		++hiddenCount;
		return;
	}
	auto light = globals::features::lightLimitFix.ProcessLight(a_light, niLight);
	const auto& p = niLight->world.translate;
	if (DistanceSquaredToGrid(p) >= light.radius * light.radius) {
		++outsideCount;
		return;
	}
	auto& effects11 = globals::features::effects11;
	if (effects11.enableEffect)
		effects11.OverridePointLightColor(light.color);
	light.positionWS.data = { p.x, p.y, p.z };

	const auto [entry, added] = slotOf.try_emplace(a_light, kMaxLights);
	if (added) {
		uint index = 0;
		while (index < slotCount && slots[index].key != 0)
			++index;
		if (index == kMaxLights) {
			slotOf.erase(entry);
			++droppedCount;
			return;
		}
		// the generation carries on, so a key from before never matches again
		const uint generation = (slots[index].generation + 1) & ((1u << (32 - kSlotBits)) - 1);
		slots[index] = Slot{ .light = a_light, .generation = generation, .key = (generation << kSlotBits) | (index + 1), .retracePending = true };
		slotCount = std::max(slotCount, index + 1);
		entry->second = index;
	}
	auto& slot = slots[entry->second];
	if (slot.seen)
		return;
	slot.seen = true;
	slot.shadow = a_shadow;
	slot.data = light;
	slot.mapSlice = kNoMap;
	if (a_shadow)
		TakeShadowMap(static_cast<RE::BSShadowLight*>(a_light), slot);
	++takenCount;
	// visibility is traced once per light and again only once it moves or reaches further; shadow lights count as dynamic in the engine even when placed (se 0x21efb0 / ae 0x26ec50 / 1.7.104 0x274390)
	// a shadow light traces again once its map is first there, so the engine's own shadow test replaces the voxel walk
	slot.retracePending |= p.GetDistance(slot.traced) > kRetraceDistance || light.radius - slot.tracedRadius > kRetraceDistance || (slot.mapSlice != kNoMap && !slot.mapTraced);
}

// past a frame's share of traces the rest wait, and the first of them begins the next frame's
std::vector<InteriorVoxels::Job> InteriorVoxels::QueueTraces(uint& a_groups)
{
	std::vector<Job> queued;
	const uint from = traceFrom;
	bool room = true;
	for (uint i = 0; i < slotCount; ++i) {
		const uint index = (from + i) % slotCount;
		if (slots[index].seen && !TraceLight(index, queued, a_groups) && std::exchange(room, false))
			traceFrom = index;
	}
	return queued;
}

// queues the trace a light is due; false where there is no room left for it
bool InteriorVoxels::TraceLight(uint a_slot, std::vector<Job>& a_jobs, uint& a_groups)
{
	auto& slot = slots[a_slot];
	// a light traced with its map never falls back to the voxel walk: it keeps its light until the map is drawn again
	const bool mapped = slot.mapSlice != kNoMap;
	const bool waits = slot.mapTraced && !mapped;
	const bool due = slot.retracePending && !waits;
	const bool now = due && a_groups < kFrameGroups;
	// the bricks new to the grid wait for neither
	if (std::exchange(slot.slabPending, false) && !now) {
		QueueJob(a_slot, true, a_jobs, a_groups);
		slot.retracePending |= waits;
	}
	if (!now)
		return !due;
	const auto& light = *slot.light->light;
	slot.retracePending = false;
	slot.traced = light.world.translate;
	slot.tracedRadius = slot.data.radius;
	slot.mapTraced = mapped;
	slot.cone = {};
	// spot shadow lights only; the camera takes the light's world rotation (BSShadowFrustumLight::UpdateCamera se 0x132d1d0 / ae 0x151ac50 / 1.7.104 0x1587bc0)
	if (slot.shadow && static_cast<RE::BSShadowLight*>(slot.light)->GetIsFrustumLight()) {
		const auto& frustum = static_cast<RE::BSShadowFrustumLight*>(slot.light)->GetShadowFrustumLightRuntimeData();
		const auto& r = light.world.rotate;
		slot.cone = { { r.entry[0][0], r.entry[1][0], r.entry[2][0], frustum.falloff }, { r.entry[0][2], r.entry[1][2], r.entry[2][2], 1.0f / frustum.semiWidth }, { r.entry[0][1], r.entry[1][1], r.entry[2][1], 1.0f / frustum.semiHeight } };
	}
	conesDirty = true;
	QueueJob(a_slot, false, a_jobs, a_groups);
	return true;
}

// a spot shadow light whose map the engine drew this frame: its slice and transform (BSShadowFrustumLight::Render se 0x132d040 / ae 0x151aac0 / 1.7.104 0x1587a30)
void InteriorVoxels::TakeShadowMap(RE::BSShadowLight* a_light, Slot& a_slot) const
{
	auto* shadowSceneNode = globals::game::smState->shadowSceneNode[0];
	if (!a_light->GetIsFrustumLight() || !LightLimitFix::IsShadowMapRendered(shadowSceneNode, a_light))
		return;
	auto& runtimeData = a_light->GetRuntimeData();
	if (runtimeData.shadowmapDescriptors.empty())
		return;
	const auto& descriptor = runtimeData.shadowmapDescriptors[0];
	if (static_cast<uint>(descriptor.renderTarget) != static_cast<uint>(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS) || descriptor.shadowmapIndex >= shadowSlices)
		return;
	a_slot.mapSlice = descriptor.shadowmapIndex;
	a_slot.mapBias = runtimeData.shadowBiasScale * LightLimitFix::LOCAL_SHADOW_DEPTH_BIAS;
	a_slot.mapTransform = descriptor.lightTransform;
}

bool InteriorVoxels::NeedsFullUpdate() const
{
	if (bothDue)
		return true;
	const auto& scene = globals::game::smState->shadowSceneNode[0]->GetRuntimeData();
	return std::ranges::any_of(scene.activeShadowLights, [this](const auto& a_light) {
		const auto entry = slotOf.find(a_light.get());
		if (entry == slotOf.end() || (slots[entry->second].mapTraced && !slots[entry->second].retracePending))
			return false;
		Slot drawn{};
		TakeShadowMap(a_light.get(), drawn);
		return drawn.mapSlice != kNoMap;
	});
}

// one group per brick in the box around the light's reach, or in the part of it the grid last moved onto
void InteriorVoxels::QueueJob(uint a_slot, bool a_slab, std::vector<Job>& a_jobs, uint& a_groups) const
{
	const auto& slot = slots[a_slot];
	uint first[3];
	uint span[3];
	for (int a = 0; a < 3; ++a) {
		const int lowest = static_cast<int>(a_slab ? slabMin[a] : 0);
		const int highest = static_cast<int>(a_slab ? slabMax[a] : cb.GridDims[a]) - 1;
		const float centre = slot.traced[a] - cb.GridOrigin[a];
		const int lo = std::clamp(static_cast<int>(std::floor((centre - slot.tracedRadius) / kBrickSize)), lowest, highest);
		const int hi = std::clamp(static_cast<int>(std::floor((centre + slot.tracedRadius) / kBrickSize)), lowest, highest);
		first[a] = static_cast<uint>(lo);
		span[a] = static_cast<uint>(hi - lo + 1);
	}
	a_jobs.push_back({
		.slot = a_slot,
		.key = slot.key,
		.groupStart = a_groups,
		.brickMin = first[0] | (first[1] << 8) | (first[2] << 16),
		.brickDims = span[0] | (span[1] << 8) | (span[2] << 16),
		.mapSlice = slot.mapSlice,
		.mapBias = slot.mapBias,
		.radius = slot.tracedRadius,
		.mapTransform = slot.mapTransform,
	});
	a_groups += span[0] * span[1] * span[2];
}

void InteriorVoxels::UploadLights()
{
	cb.LightCount = slotCount;
	if (slotCount == 0)
		return;
	std::vector<LightLimitFix::LightData> data(slotCount);
	std::vector<uint> keys(slotCount);
	for (uint i = 0; i < slotCount; ++i) {
		data[i] = slots[i].data;
		keys[i] = slots[i].key;
	}
	lights->UpdatePartial(data.data(), data.size() * sizeof(LightLimitFix::LightData));
	slotKeys->UpdatePartial(keys.data(), keys.size() * sizeof(uint));
	// cones only change when a light is new or moves
	if (conesDirty) {
		std::vector<Cone> coneData(slotCount);
		for (uint i = 0; i < slotCount; ++i)
			coneData[i] = slots[i].cone;
		cones->UpdatePartial(coneData.data(), coneData.size() * sizeof(Cone));
		conesDirty = false;
	}
}

// Interior Sun's light at every surface side, traced again when it turns on, the grid changes or it has moved a degree
void InteriorVoxels::TraceSun(bool a_on)
{
	const bool wasOn = cb.SunOn != 0;
	cb.SunOn = a_on ? 1u : 0u;
	if (!a_on)
		return;
	RE::NiPoint3 direction{};
	auto* sunLight = globals::game::smState->shadowSceneNode[0]->GetRuntimeData().sunLight;
	if (auto* dirLight = sunLight ? skyrim_cast<RE::NiDirectionalLight*>(sunLight->light.get()) : nullptr) {
		direction = -dirLight->GetWorldDirection();
		direction.Unitize();
	}
	if (wasOn && !sunDirty && direction.Dot(sunTraced) >= kSunRetraceCos)
		return;
	sunTraced = direction;
	sunDirty = false;
	for (int a = 0; a < 3; ++a)
		cb.SunDirection[a] = direction[a];
	voxelCB->Update(cb);
	ComputePass(sunCS.get(), { grid.brickMap->srv.get(), grid.cellInfo->srv.get(), grid.cellInstance->srv.get(), brickCoords->srv.get() }, { grid.cellSun->uav.get() }).DispatchIndirect(*brickArgs);
}

// Interior Sun's window maps with their cascades' transforms; a cascade without one maps every point to (-1, -1), outside the test
void InteriorVoxels::FindSunWindows(ID3D11ShaderResourceView* (&a_maps)[3])
{
	cb.SunWindows = 0;
	std::memset(cb.SunWindowRows, 0, sizeof(cb.SunWindowRows));
	for (uint i = 0; i < 3; ++i) {
		cb.SunWindowRows[i * 4 + 3][0] = -1.0f;
		cb.SunWindowRows[i * 4 + 3][1] = -1.0f;
	}
	if (!cb.SunOn)
		return;
	globals::features::interiorSun.GetWindowEntries(a_maps);
	auto* sunShadow = globals::game::smState->shadowSceneNode[0]->GetRuntimeData().sunShadowDirLight;
	if (!sunShadow || !a_maps[0])
		return;
	const auto& descriptors = sunShadow->GetRuntimeData().shadowmapDescriptors;
	const uint count = std::min({ static_cast<uint>(sunShadow->shadowMapCount), static_cast<uint>(descriptors.size()), 3u });
	for (uint i = 0; i < count; ++i) {
		static_assert(sizeof(descriptors[i].lightTransform) == sizeof(float) * 16);
		std::memcpy(cb.SunWindowRows[i * 4], &descriptors[i].lightTransform, sizeof(float) * 16);
		cb.SunWindows |= a_maps[i] ? 1u << i : 0u;
	}
}

void InteriorVoxels::Relight(float a_multiBounce, bool a_sunOn)
{
	ReadStats();
	RefreshEmission();

	// the engine's shadow maps are all drawn before the deferred passes this runs in
	const auto& shadowMaps = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS];
	shadowSlices = 0;
	if (shadowMaps.texture && shadowMaps.depthSRV) {
		D3D11_TEXTURE2D_DESC shadowDesc{};
		REX::W32::AsReal(shadowMaps.texture)->GetDesc(&shadowDesc);
		shadowSlices = shadowDesc.ArraySize;
	}
	uint groups = 0;
	TakeLights();
	const auto queued = QueueTraces(groups);
	UploadLights();
	TraceSun(a_sunOn);

	if (!queued.empty()) {
		jobs->UpdatePartial(queued.data(), queued.size() * sizeof(Job));
		cb.JobCount = static_cast<uint>(queued.size());
		ComputePass pass(visibilityCS.get(),
			{ grid.brickMap->srv.get(), grid.cellInfo->srv.get(), grid.cellInstance->srv.get(), nullptr, lights->SRV(), slotKeys->SRV(), jobs->SRV(), shadowSlices ? REX::W32::AsReal(shadowMaps.depthSRV) : nullptr },
			{ grid.brickLights->uav.get(), grid.cellVisibility->uav.get(), statsTotal->uav.get() });
		Dispatch(0, groups);
	}

	cb.BounceScale = a_multiBounce;
	cb.Stats = std::exchange(statsWanted, false) ? 1u : 0u;
	ID3D11ShaderResourceView* windowMaps[3] = {};
	FindSunWindows(windowMaps);
	voxelCB->Update(cb);
	if (cb.Stats)
		Clear(*statsFrame);
	auto context = globals::d3d::context;
	if (cb.SunWindows != 0)
		context->CSSetShaderResources(kSunWindowSlots[0], ARRAYSIZE(windowMaps), windowMaps);
	ComputePass(lightCS.get(),
		{ brickCoords->srv.get(), grid.cellInfo->srv.get(), lights->SRV(), slotKeys->SRV(), grid.brickLights->srv.get(), grid.cellVisibility->srv.get(), grid.cellAlbedo->srv.get(), cones->SRV(), grid.cellBounce->srv.get(),
			grid.cellInstance->srv.get(), grid.instanceEmit->srv.get(), textureAlbedo->srv.get(), grid.cellSun->srv.get() },
		{ grid.radiance->uav.get(), cb.Stats ? statsFrame->uav.get() : nullptr })
		.DispatchIndirect(*brickArgs);
	if (cb.SunWindows != 0) {
		static constexpr ID3D11ShaderResourceView* nullMaps[3] = {};
		context->CSSetShaderResources(kSunWindowSlots[0], ARRAYSIZE(nullMaps), nullMaps);
	}
	if (cb.Stats)
		CopyStats();
}

void InteriorVoxels::Gather()
{
	bothDue = false;
	if (hitStage == HitStage::kCounted && !sidesDirty) {
		MakeHits();
		// what was gathered stands until there is room for the hits
		if (hitStage == HitStage::kCounted)
			return;
	}
	auto* coords = brickCoords->srv.get();
	auto* info = grid.cellInfo->srv.get();
	auto* map = grid.brickMap->srv.get();
	auto* count = sideArgs->srv.get();
	ComputePass(mipCS.get(), { info, grid.radiance->srv.get() }, { grid.brickMip->uav.get() }).DispatchIndirect(*brickArgs);
	if (sidesDirty)
		ListSides();

	if (hitStage == HitStage::kReady) {
		ComputePass(hitsCS.get(), { nullptr, nullptr, nullptr, count, grid.sides->srv.get(), grid.radiance->srv.get(), grid.brickMip->srv.get(), grid.hitSpans->srv.get(), grid.hits->srv.get() }, { grid.cellBounce->uav.get() }).DispatchIndirect(*sideArgs);
	} else {
		cb.HitPass = hitStage == HitStage::kCount ? kHitsCount : (hitStage == HitStage::kWrite ? kHitsWrite : 0u);
		voxelCB->Update(cb);
		ComputePass(conesCS.get(), { coords, info, map, count, grid.sides->srv.get(), grid.radiance->srv.get(), grid.brickMip->srv.get() },
			{ grid.cellBounce->uav.get(), grid.hitSpans->uav.get(), hitWords->uav.get(), grid.hits ? grid.hits->uav.get() : nullptr })
			.DispatchIndirect(*sideArgs);
		if (hitStage == HitStage::kCount) {
			globals::d3d::context->CopyResource(hitStaging.get(), hitWords->resource.get());
			hitStage = HitStage::kCounted;
		} else if (hitStage == HitStage::kWrite) {
			hitStage = HitStage::kReady;
		}
	}

	static_assert(kSpreadRounds % 2 == 0);
	for (uint round = 0; round < kSpreadRounds; ++round) {
		const auto& from = round % 2 == 0 ? *grid.cellBounce : *grid.cellSpread;
		const auto& to = round % 2 == 0 ? *grid.cellSpread : *grid.cellBounce;
		ComputePass(spreadCS.get(), { coords, info, map, count, grid.sides->srv.get(), grid.links->srv.get(), from.srv.get() }, { to.uav.get() }).DispatchIndirect(*sideArgs);
	}
}

// the surface sides and the neighbours each spreads to; their hits are recorded again after
void InteriorVoxels::ListSides()
{
	Clear(*sideArgs);
	Clear(*hitWords);
	ComputePass(collectCS.get(), { nullptr, grid.cellInfo->srv.get() }, { sideArgs->uav.get(), grid.sides->uav.get() }).DispatchIndirect(*brickArgs);
	ComputePass(sideArgsCS.get(), { nullptr }, { sideArgs->uav.get() }).Dispatch(1);
	ComputePass(linksCS.get(), { brickCoords->srv.get(), grid.cellInfo->srv.get(), grid.brickMap->srv.get(), sideArgs->srv.get(), grid.sides->srv.get() }, { nullptr, nullptr, grid.links->uav.get() }).DispatchIndirect(*sideArgs);
	sidesDirty = false;
	hitStage = HitStage::kCount;
}

// room for the hits once their number is back from the gpu
void InteriorVoxels::MakeHits()
{
	const auto counted = ReadStaging(hitStaging.get());
	if (counted.empty())
		return;
	const uint64_t words = std::max(counted[0], 4u);
	try {
		if (!grid.hits || grid.hits->desc.ByteWidth < words * sizeof(uint)) {
			grid.hits = nullptr;
			// a grid that moves needs a little more or less each time
			grid.hits = MakeBuffer("RadianceCascades::VoxelHits", 0, window.Whole() ? words : words + words / 8, kBindRead | kBindWrite);
		}
		Clear(*grid.hits);
		hitStage = HitStage::kWrite;
	} catch (const std::exception& e) {
		logger::warn("[RadianceCascades] No room for the interior layer's {} hit words ({}); its cones are walked every time.", words, e.what());
		hitStage = HitStage::kOff;
	}
}

// this frame's counters into a free staging buffer, with the cpu side as it stood
void InteriorVoxels::CopyStats()
{
	const uint index = statsNext;
	if (statsPending[index])
		return;
	auto context = globals::d3d::context;
	context->CopySubresourceRegion(statsStaging[index].get(), 0, 0, 0, 0, statsFrame->resource.get(), 0, nullptr);
	context->CopySubresourceRegion(statsStaging[index].get(), 0, static_cast<UINT>(kStatCount * sizeof(uint)), 0, 0, statsTotal->resource.get(), 0, nullptr);

	auto& snapshot = statsSnapshot[index];
	std::ranges::copy(cb.GridDims, snapshot.grid);
	std::ranges::copy(cb.GridOrigin, snapshot.origin);
	for (int a = 0; a < 3; ++a)
		snapshot.cell[a] = cellBlocks[a] * BrickWindow::kBlockBricks;
	snapshot.reach = window.Whole() ? 0.0f : Reach();
	snapshot.brickCap = cb.BrickCap;
	snapshot.meshes = meshTotal;
	snapshot.triangles = triangleTotal;
	snapshot.pendingTextures = static_cast<uint>(pending.size());
	snapshot.taken = takenCount;
	snapshot.hidden = hiddenCount;
	snapshot.outside = outsideCount;
	snapshot.dropped = droppedCount;
	snapshot.lights.clear();
	const auto eye = Camera();
	for (uint i = 0; i < slotCount; ++i) {
		const auto& slot = slots[i];
		if (slot.key == 0)
			continue;
		snapshot.lights.push_back({
			.slot = i,
			.radius = slot.data.radius,
			.fade = slot.data.fade,
			.distance = eye.GetDistance(slot.traced),
			.height = slot.traced.z,
			.shadow = slot.shadow,
			.spot = slot.cone.right[3] != 0.0f,
		});
	}
	std::ranges::sort(snapshot.lights, std::greater{}, &LightStat::radius);
	statsCopyIndex[index] = ++statsCopies;
	statsPending[index] = true;
	statsNext = (index + 1) % kStatStaging;
}

// the newest copy the gpu has finished, without waiting on it
void InteriorVoxels::ReadStats()
{
	auto context = globals::d3d::context;
	for (uint i = 0; i < kStatStaging; ++i) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (!statsPending[i] || FAILED(context->Map(statsStaging[i].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)))
			continue;
		statsPending[i] = false;
		if (statsCopyIndex[i] > statsShown) {
			statsShown = statsCopyIndex[i];
			const auto* counts = static_cast<const uint*>(mapped.pData);
			stats = statsSnapshot[i];
			stats.bricks = counts[0];
			stats.surfaceCells = counts[1];
			stats.defaultAlbedo = counts[2];
			stats.unlitCells = counts[3];
			stats.claimFails = counts[kStatCount];
			for (auto& light : stats.lights) {
				light.reach = counts[kStatSlots + light.slot * 3];
				light.visible = counts[kStatSlots + light.slot * 3 + 1];
				light.lit = counts[kStatSlots + light.slot * 3 + 2];
			}
		}
		context->Unmap(statsStaging[i].get(), 0);
	}
}
