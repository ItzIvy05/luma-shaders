#pragma once

#include <algorithm>
#include <array>
#include <cmath>

namespace SoftGlowKernel
{
	constexpr int kMips = 8;

	constexpr float kMaxAmount = 0.6f;
	constexpr float kMaxLift = 2.0f;

	inline std::array<float, kMips> MipWeights(float spread, int mipCount)
	{
		constexpr float kReach = 3.5f;
		const int count = std::clamp(mipCount, 1, kMips);
		const float center = std::clamp(spread, 0.0f, 1.0f) * static_cast<float>(count - 1);
		std::array<float, kMips> weights{};
		float sum = 0.0f;
		for (int i = 0; i < count; ++i) {
			const float offset = (static_cast<float>(i) - center) / kReach;
			const float falloff = std::max(0.0f, 1.0f - offset * offset);
			weights[i] = falloff * falloff;
			sum += weights[i];
		}
		for (auto& weight : weights)
			weight /= sum;
		return weights;
	}

	inline std::array<float, 3> TintColor(float tint)
	{
		constexpr std::array<float, 3> kCool = { 0.70f, 0.95f, 1.50f };
		constexpr std::array<float, 3> kWarm = { 1.35f, 0.95f, 0.50f };
		const float amount = std::clamp(std::abs(tint), 0.0f, 1.0f);
		const auto& target = tint < 0.0f ? kCool : kWarm;
		std::array<float, 3> color{};
		for (size_t i = 0; i < color.size(); ++i)
			color[i] = 1.0f + (target[i] - 1.0f) * amount;
		return color;
	}

	inline float Amount(float strength) { return std::clamp(strength, 0.0f, 1.0f) * kMaxAmount; }
	inline float Lift(float strength, float shadowLift) { return std::clamp(strength, 0.0f, 1.0f) * std::clamp(shadowLift, 0.0f, 1.0f) * kMaxLift; }
}
