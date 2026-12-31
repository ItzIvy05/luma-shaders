#pragma once

#include <DirectXMath.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace RainModel
{
	constexpr int kFallSpeedSteps = 8;
	constexpr float kReferenceRainRate = 25.0f;

	struct Wind
	{
		DirectX::XMFLOAT2 direction{ 1.0f, 0.0f };
		float speed = 0.0f;
		DirectX::XMFLOAT2 mean{ 1.0f, 0.0f };
		float veer = 0.0f;
	};

	float StormSwing(float a_time);
	Wind MakeWind(float a_angle, float a_speed, float a_gustiness, float a_gustTime);

	struct Gusts
	{
		struct Input
		{
			float gustiness = 0.0f;
			float seconds = 0.0f;
			DirectX::XMFLOAT2 eye{};
			float engineDrift = 0.0f;
			float windSensitivity = 1.0f;
			float volumeSize = 0.0f;
		};

		void Update(const Wind& a_wind, const Input& a_input);

		double drift[2]{};
		double time = 0.0;
		float atCamera = 1.0f;
		DirectX::XMFLOAT2 pushVelocity{};
		double push[2]{};

	private:
		float pushedSheets = 0.0f;
	};

	float ReferenceFallSpeed();
	double AdvanceFall(double a_fall, float a_seconds, float a_volumeSize);
	float VolumeCopies(float a_dropDensity, float a_rainRate);

	struct SizeClasses
	{
		std::array<DirectX::XMFLOAT4, 3> classes{};
		float slope = 0.0f;
		float crossSection = 0.0f;
	};
	SizeClasses GetSizeClasses(float a_rainRate, float a_storminess);

	class CameraMotion
	{
	public:
		void Reset() { measured = false; }
		bool Update(DirectX::XMFLOAT2 a_position, float a_realSeconds);

		DirectX::XMFLOAT2 velocity{};
		DirectX::XMFLOAT2 step{};

	private:
		DirectX::XMFLOAT2 last{};
		bool measured = false;
	};

	class MotionHistory
	{
	public:
		static constexpr float kRate = 30.0f;
		static constexpr std::uint32_t kSize = 1024;
		static constexpr float kSlopeWindow = 0.25f;
		static constexpr std::uint32_t kStepsPerWindow = 15;
		static_assert(kSlopeWindow * 2.0f * kRate == static_cast<float>(kStepsPerWindow));
		static constexpr std::uint32_t kTableSize = 2 * kSize + 2 * kStepsPerWindow + 2;

		void Reset() { reset = true; }
		void Advance(DirectX::XMFLOAT2 a_travel, float a_realSeconds);
		float Age() const { return age; }
		std::uint32_t Count() const { return count; }
		void FillDriftTable(DirectX::XMFLOAT2 a_velocity, std::span<DirectX::XMFLOAT4, kTableSize> a_table) const;

	private:
		std::array<DirectX::XMFLOAT2, kSize + 1> since{};
		std::array<std::array<double, 2>, kSize> samples{};
		double travel[2]{};
		std::uint32_t head = 0;
		std::uint32_t count = 0;
		float age = 0.0f;
		bool reset = true;
	};

	class LightList
	{
	public:
		static constexpr std::uint32_t kMaxLights = 8;

		struct Candidate
		{
			const void* key = nullptr;
			float rank = 0.0f;
			DirectX::XMFLOAT4 position{};
			DirectX::XMFLOAT4 color{};
			std::uint32_t slot = kMaxLights;
		};

		void Update(std::vector<Candidate>& a_candidates, float a_realSeconds);
		void Clear() { count = 0; }
		std::uint32_t Write(std::span<DirectX::XMFLOAT4, kMaxLights> a_positions, std::span<DirectX::XMFLOAT4, kMaxLights> a_colors) const;

	private:
		struct Slot
		{
			const void* key = nullptr;
			float weight = 0.0f;
			DirectX::XMFLOAT4 position{};
			DirectX::XMFLOAT4 color{};
		};
		std::array<Slot, kMaxLights> slots{};
		std::uint32_t count = 0;
	};
}
