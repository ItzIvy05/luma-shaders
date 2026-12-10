#pragma once

#include <algorithm>
#include <cmath>

namespace SnowCoverMath
{
	constexpr float MonthsPerYear = 12.0f;
	constexpr float MaxWeatherAccumulation = 2.0f;

	// light snow and thin ice the month either side of the two peak winter months
	constexpr float LightWinter = 0.5f;
	// one game day of a month
	constexpr float WinterStepBlend = 1.0f / 30.0f;

	/** @brief Winter share of a month counted from two months before the peak winter month. */
	inline float WinterLevel(int index)
	{
		switch (index) {
		case 0:
		case 3:
			return LightWinter;
		case 1:
		case 2:
			return 1.0f;
		default:
			return 0.0f;
		}
	}

	/** @brief Steps the snow line by month: light, full for the peak winter month and the one before, light, then summer the rest of the year. */
	inline float SeasonalAltitude(float month, unsigned summerMonth, unsigned winterMonth, float summerHeight, float winterHeight)
	{
		if (summerMonth == winterMonth) {
			return -0.5f * (summerHeight + winterHeight);
		}
		const float phase = std::fmod(month - static_cast<float>(winterMonth) + 2.0f + MonthsPerYear, MonthsPerYear);
		const int index = std::min(static_cast<int>(phase), 11);
		// the last day of a month blends into the next so the line never jumps
		const float fade = std::clamp((phase - static_cast<float>(index) - 1.0f + WinterStepBlend) / WinterStepBlend, 0.0f, 1.0f);
		const float winter = std::lerp(WinterLevel(index), WinterLevel((index + 1) % 12), fade);
		return -std::lerp(summerHeight, winterHeight, winter);
	}

	/** @brief Lakes freeze from two months before the peak winter month through the month after it. */
	inline bool IsIceSeason(float month, unsigned winterMonth)
	{
		const float phase = std::fmod(month - static_cast<float>(winterMonth) + 2.0f + MonthsPerYear, MonthsPerYear);
		return phase < 4.0f;
	}

	/** @brief Advances weather snow by elapsed game hours, with rain melting twice as quickly. */
	inline float Accumulate(float snow, float hours, bool snowing, bool raining, float snowSpeed, float meltSpeed)
	{
		if (snowing) {
			snow += hours * snowSpeed;
		} else if (raining) {
			snow -= 2.0f * hours * meltSpeed;
		} else if (snow > 0.0f) {
			snow = std::max(snow - hours * meltSpeed, 0.0f);
		} else {
			snow = std::min(snow + hours * meltSpeed, 0.0f);
		}
		return std::clamp(snow, -MaxWeatherAccumulation, MaxWeatherAccumulation);
	}
}
