#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "Utils/Game.h"

// C4324: the 16-byte-aligned PerFrame member requires padding in IceCover.
#pragma warning(push)
#pragma warning(disable: 4324)

// frozen lakes and river banks, owned and driven by Snow Cover
struct IceCover
{
private:
	static constexpr uint32_t MAX_LAKES = 16;
	static constexpr uint32_t MAX_STAMPS = 32;
	static constexpr uint32_t MAX_FIRES = 64;
	static constexpr int32_t BREAK_MAP_SIZE = 512;
	static constexpr float BREAK_TEXEL_SIZE = 16.0f;
	static constexpr uint32_t BREAK_MAP_SLOT = 75;
	static constexpr uint32_t DETAIL_SIZE = 1024;
	static constexpr uint32_t CRACKS_SLOT = 104;
	static constexpr uint32_t DETAIL_SLOT = 107;
	static constexpr uint32_t LAND_SLOT = 108;
	static constexpr uint32_t LAND_CELL_VERTICES = 32;

public:
	struct Settings
	{
		bool Enabled = true;
		bool Rivers = true;
		float RefreezeHours = 6.0f;
		float Opacity = 0.6f;
	};

	struct alignas(16) PerFrame
	{
		uint LakeCount = 0;
		float Hours = 0.0f;
		float RefreezeHours = 1.0f;
		float Opacity = 0.0f;

		int32_t Origin[2]{};
		int32_t LandOrigin[2]{};

		uint LandSize = 0;
		float pad[3]{};

		float4 LakeBounds[MAX_LAKES]{};
		float4 LakeHeights[MAX_LAKES / 4]{};
		// river shelf depth, below zero a still lake that freezes over
		float4 LakeShelves[MAX_LAKES / 4]{};
	};
	static_assert(sizeof(PerFrame) == 48 + 16 * MAX_LAKES + 8 * MAX_LAKES);

	struct alignas(16) BreakParams
	{
		int32_t Origin[2]{};
		int32_t PreviousOrigin[2]{};

		float Hours = 0.0f;
		float RefreezeHours = 1.0f;
		uint StampCount = 0;
		uint Clear = 0;

		float4 Stamps[MAX_STAMPS]{};
	};
	static_assert(sizeof(BreakParams) == 32 + 16 * MAX_STAMPS);

	struct alignas(16) BakeParams
	{
		uint Step = 0;
		uint pad[3]{};
	};
	static_assert(sizeof(BakeParams) == 16);

	Settings settings;

	/** @brief Frozen lakes and break map origin for the water shader, or zeros when nothing is frozen. */
	PerFrame GetCommonBufferData();

	/** @brief Queues a fire hit; it breaks the ice when it lands on a frozen lake. */
	void QueueFire(const RE::NiPoint3& a_position, float a_radius);

	void SetupResources();
	/** @brief Updates the break map and binds the ice textures for the water pass. */
	void Prepass();
	void PostPostLoad();
	/** @brief Holes are not saved, so a load starts with whole ice. */
	void GameLoaded();
	void ClearShaderCache();

	void DrawSettings();
	void LoadSettings(const json& a_json);
	void SaveSettings(json& o_json);
	void RestoreDefaultSettings();

	std::atomic<bool> gathering{ false };
	std::atomic<bool> landDirty{ true };

private:
	struct Hooks;

	struct Lake
	{
		float4 bounds;
		float height = 0.0f;
		float distanceSq = 0.0f;
		float shelf = -1.0f;
	};

	void UpdateFrame();
	void PruneCells(const RE::Calendar& a_calendar);
	void GatherLakes(RE::TESWaterSystem& a_waterSystem, const RE::NiPoint3& a_eye);
	void AddLake(float a_minX, float a_minY, float a_maxX, float a_maxY, float a_height, const RE::NiPoint3& a_eye, bool a_river);
	bool IsOnIce(const Lake& a_lake, float a_x, float a_y, float a_shelfScale) const;
	void UpdateLand();
	void UploadLand();
	void GatherActors(const RE::NiPoint3& a_eye);
	void AddActor(RE::Actor* a_actor, const RE::NiPoint3& a_eye);
	void DrainFires();
	const Lake* FindLake(float a_x, float a_y) const;
	void AddStamp(float a_x, float a_y, float a_radius);
	void Crack(const RE::NiPoint3& a_position);
	void UpdateBreakMap();
	void BindTextures();
	bool LoadTextures();
	bool Bake();
	ID3D11ComputeShader* GetBreakCS();

	PerFrame perFrame{};
	Util::FrameChecker frame;
	float lastHour = -1.0f;
	bool clearBreakMap = true;
	bool texturesLoaded = false;
	bool texturesFailed = false;
	bool baked = false;
	bool bakeFailed = false;
	RE::TESWorldSpace* lastWorldSpace = nullptr;
	int32_t previousOrigin[2]{};
	std::vector<Lake> lakes;
	std::vector<float4> stamps;
	std::unordered_map<uint64_t, float> brokenCells;
	uint32_t cracksThisFrame = 0;
	uint32_t lastLakeCrack = 0;
	std::vector<float4> fires;
	std::mutex fireLock;
	std::unique_ptr<Texture2D> breakMap;
	std::unique_ptr<Texture2D> detailMap;
	std::unique_ptr<Texture2D> landMap;
	std::vector<float> landHeights;
	Util::ExteriorGrid landGrid{};
	bool landUpload = false;
	std::unique_ptr<ConstantBuffer> breakParams;
	winrt::com_ptr<ID3D11ComputeShader> breakCS;
	std::array<RE::NiPointer<RE::NiSourceTexture>, 3> textures;
};

#pragma warning(pop)
