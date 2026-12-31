#include "TerrainHelper.h"

#include "Globals.h"
#include "ShaderCache.h"
#include "State.h"

void TerrainHelper::DataLoaded()
{
	// Get the default landscape texture set for terrain helper
	const auto defaultLandTextureSet = RE::TESForm::LookupByEditorID<RE::BGSTextureSet>("LandscapeDefault");
	if (defaultLandTextureSet != nullptr) {
		logger::info("[Terrain Helper] LandscapeDefault EDID texture set found");
		defaultLandTexture = defaultLandTextureSet;
		// only enable if TerrainHelper.esp is loaded
		enabled = true;
	} else {
		logger::warn("[Terrain Helper] LandscapeDefault EDID texture set from TerrainHelper.esp not found. Terrain helper is disabled.");
		enabled = false;
	}
}

bool TerrainHelper::TESObjectLAND_SetupMaterial(RE::TESObjectLAND* land)
{
	if (!enabled) {
		// terrain helper is not enabled
		return false;
	}

	if (land == nullptr || land->loadedData == nullptr || land->loadedData->mesh[0] == nullptr) {
		// this is not terrain or vanilla material failed
		return false;
	}

	for (uint32_t quadI = 0; quadI < 4; ++quadI) {
		// Get hash key of vanilla material
		uint32_t hashKey = 0;

		if (land->loadedData->mesh[quadI] == nullptr) {
			// continue if cannot find mesh
			continue;
		}

		const auto& children = land->loadedData->mesh[quadI]->GetChildren();
		auto geometry = children.empty() ? nullptr : static_cast<RE::BSGeometry*>(children[0].get());
		if (geometry != nullptr) {
			const auto shaderProp = static_cast<RE::BSLightingShaderProperty*>(geometry->GetGeometryRuntimeData().shaderProperty.get());
			if (shaderProp != nullptr) {
				hashKey = shaderProp->GetBaseMaterial()->hashKey;
			}
		}

		if (hashKey == 0) {
			// continue if cannot find hash key
			continue;
		}

		// Create array of texture sets (6 tiles)
		std::array<RE::BGSTextureSet*, 6> textureSets;
		auto defTexture = land->loadedData->defQuadTextures[quadI];
		if (defTexture != nullptr && defTexture->formID != 0) {
			textureSets[0] = Util::GetSeasonalSwap(defTexture->textureSet);
		} else {
			// this is a default texture
			textureSets[0] = Util::GetSeasonalSwap(defaultLandTexture);
		}
		for (uint32_t textureI = 0; textureI < 5; ++textureI) {
			auto curTexture = land->loadedData->quadTextures[quadI][textureI];
			if (curTexture == nullptr) {
				textureSets[textureI + 1] = nullptr;
				continue;
			}

			if (curTexture->formID == 0) {
				// this is a default texture
				textureSets[textureI + 1] = Util::GetSeasonalSwap(defaultLandTexture);
			} else {
				textureSets[textureI + 1] = Util::GetSeasonalSwap(land->loadedData->quadTextures[quadI][textureI]->textureSet);
			}
		}

		// Assign textures to material
		ExtendedSlots slot;
		{
			const std::shared_lock lock(extendedSlotsMutex);
			if (const auto it = extendedSlots.find(hashKey); it != extendedSlots.end()) {
				slot = it->second;
			}
		}

		for (uint32_t textureI = 0; textureI < 6; ++textureI) {
			if (textureSets[textureI] == nullptr) {
				continue;
			}

			auto txSet = textureSets[textureI];
			if (txSet->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(3)) != nullptr) {
				txSet->SetTexture(static_cast<RE::BSTextureSet::Texture>(3), slot.parallax[textureI]);
			}
		}

		{
			const std::unique_lock lock(extendedSlotsMutex);
			std::swap(extendedSlots[hashKey], slot);
			retiredSlots.push_back(std::move(slot));

			const auto [registered, isNew] = extendedSlotGeometries.try_emplace(geometry, hashKey);
			if (isNew) {
				extendedSlotUsers[hashKey].emplace_back(geometry);
			} else if (registered->second != hashKey) {
				extendedSlotUsers[hashKey].emplace_back(geometry);
				std::erase(extendedSlotUsers[registered->second], RE::NiPointer<RE::BSGeometry>(geometry));
				registered->second = hashKey;
			}
		}
	}

	return true;
}

struct THExtendedRendererState
{
	static constexpr uint32_t NumPSTextures = 6;
	static constexpr uint32_t FirstPSTexture = 92;

	uint32_t PSResourceModifiedBits = 0;
	std::array<ID3D11ShaderResourceView*, NumPSTextures> PSTexture;

	void SetPSTexture(size_t textureIndex, RE::BSGraphics::Texture* newTexture)
	{
		auto* resourceView = newTexture ? REX::W32::AsReal(newTexture->resourceView) : nullptr;

		PSTexture[textureIndex] = resourceView;
		PSResourceModifiedBits |= (1 << textureIndex);
	}

	THExtendedRendererState()
	{
		std::fill(PSTexture.begin(), PSTexture.end(), nullptr);
	}

	void Clear()
	{
		std::fill(PSTexture.begin(), PSTexture.end(), nullptr);
		PSResourceModifiedBits = (1u << NumPSTextures) - 1u;
	}
} thExtendedRendererState;

void TerrainHelper::Reset()
{
	// Declared outside the lock so geometry and textures are destroyed after it is released.
	std::vector<RE::NiPointer<RE::BSGeometry>> releasedGeometries;
	std::vector<ExtendedSlots> releasedSlots;
	{
		// The loader holds the lock only while registering land, so a busy frame can wait for the next one.
		const std::unique_lock lock(extendedSlotsMutex, std::try_to_lock);
		if (!lock.owns_lock()) {
			return;
		}

		releasedSlots.swap(retiredSlots);

		for (auto it = extendedSlotUsers.begin(); it != extendedSlotUsers.end();) {
			auto& geometries = it->second;
			for (auto geometryIt = geometries.begin(); geometryIt != geometries.end();) {
				if ((*geometryIt)->GetRefCount() > 1) {
					++geometryIt;
					continue;
				}
				extendedSlotGeometries.erase(geometryIt->get());
				releasedGeometries.push_back(std::move(*geometryIt));
				geometryIt = geometries.erase(geometryIt);
			}

			if (!geometries.empty()) {
				++it;
				continue;
			}

			if (const auto slotIt = extendedSlots.find(it->first); slotIt != extendedSlots.end()) {
				releasedSlots.push_back(std::move(slotIt->second));
				extendedSlots.erase(slotIt);
			}
			it = extendedSlotUsers.erase(it);
		}
	}

	// The renderer state keeps raw views of slot textures, so drop them before the textures go.
	if (!releasedSlots.empty()) {
		thExtendedRendererState.Clear();
	}
}

ID3D11ShaderResourceView* TerrainHelper::GetDisplacementSRV(uint32_t layer) const
{
	return layer < THExtendedRendererState::NumPSTextures ? thExtendedRendererState.PSTexture[layer] : nullptr;
}

void TerrainHelper::SetShaderResources(ID3D11DeviceContext* a_context)
{
	uint32_t mask = thExtendedRendererState.PSResourceModifiedBits;

	if (mask == 0) [[likely]] {
		return;  // Nothing to update
	}

	constexpr uint32_t firstTexture = THExtendedRendererState::FirstPSTexture;
	auto& textures = thExtendedRendererState.PSTexture;

	while (mask) {
		// Find the position of the first set bit
		uint32_t batchStart = std::countr_zero(mask);

		// Count consecutive 1s starting from batchStart
		uint32_t shiftedMask = mask >> batchStart;
		uint32_t batchCount = std::countr_one(shiftedMask);

		a_context->PSSetShaderResources(
			firstTexture + batchStart,
			batchCount,
			&textures[batchStart]);

		// Clear the processed bits
		uint32_t clearMask = ((1u << batchCount) - 1u) << batchStart;
		mask &= ~clearMask;
	}

	thExtendedRendererState.PSResourceModifiedBits = 0;
}

void TerrainHelper::BSLightingShader_SetupMaterial(RE::BSLightingShaderMaterialBase const* material)
{
	if (!enabled) {
		// terrain helper is not enabled
		return;
	}

	if (material == nullptr) {
		return;
	}

	// Read the slots in place under the shared lock: copying them would add and release a reference per texture on every draw.
	const std::shared_lock lock(extendedSlotsMutex);

	const auto it = extendedSlots.find(material->hashKey);
	if (it == extendedSlots.end()) {
		// hash does not exists
		return;
	}
	const auto& materialBase = it->second;

	const auto state = globals::state;
	const auto& stateData = globals::game::graphicsState->GetRuntimeData();

	state->permutationData.ExtraFeatureDescriptor &= ~uint(State::ExtraFeatureDescriptors::THLandHasDisplacement);

	// Populate extended slots
	// Bits 0-5 track individual texture displacement; THLandHasDisplacement (bit 9) tracks if any texture has displacement
	for (uint32_t textureI = 0; textureI < 6; ++textureI) {
		if (materialBase.parallax[textureI] != nullptr && materialBase.parallax[textureI] != stateData.defaultTextureNormalMap) {
			thExtendedRendererState.SetPSTexture(textureI, materialBase.parallax[textureI]->rendererTexture);
			state->permutationData.ExtraFeatureDescriptor |= 1 << textureI;
			state->permutationData.ExtraFeatureDescriptor |= uint(State::ExtraFeatureDescriptors::THLandHasDisplacement);
		} else {
			thExtendedRendererState.SetPSTexture(textureI, nullptr);
			state->permutationData.ExtraFeatureDescriptor &= ~(1 << textureI);
		}
	}
}

struct TH_TESObjectLAND_SetupMaterial
{
	static bool thunk(RE::TESObjectLAND* land)
	{
		bool result = func(land);

		auto& terrainHelper = globals::features::terrainHelper;
		if (result && terrainHelper.loaded) {
			terrainHelper.TESObjectLAND_SetupMaterial(land);
		}

		return result;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct TH_BSLightingShader_SetupMaterial
{
	static void thunk(RE::BSLightingShader* shader, RE::BSLightingShaderMaterialBase const* material)
	{
		// A geometry with no resolvable material (e.g. a decal whose textures all
		// failed to load) can reach here with material == nullptr; the original
		// engine function dereferences it unconditionally.
		if (!material)
			return;

		func(shader, material);

		auto& terrainHelper = globals::features::terrainHelper;
		if (terrainHelper.loaded) {
			terrainHelper.BSLightingShader_SetupMaterial(material);
		}
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

void TerrainHelper::Load()
{
	// Install TESObjectLAND hook early so TH is inner relative to TruePBR's PostPostLoad hook.
	// This ensures TH reads the vanilla material hashKey before TruePBR replaces it with a PBR material.
	// This intentionally matches TruePBR's REL::RelocationID(18368, 18791).
	logger::info("[Terrain Helper] Hooking TESObjectLAND");
	stl::detour_thunk<TH_TESObjectLAND_SetupMaterial>(REL::RelocationID(18368, 18791));
}

void TerrainHelper::PostPostLoad()
{
	logger::info("[Terrain Helper] Hooking BSLightingShader::SetupMaterial");
	stl::write_vfunc<0x4, TH_BSLightingShader_SetupMaterial>(RE::VTABLE_BSLightingShader[0]);
}
