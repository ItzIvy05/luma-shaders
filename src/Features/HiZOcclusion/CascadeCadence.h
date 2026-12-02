// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>

namespace fss
{
	struct Vec3
	{
		float x{};
		float y{};
		float z{};
	};

	inline bool Finite(Vec3 v) noexcept
	{
		return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
	}

	inline bool Exact(Vec3 a, Vec3 b) noexcept
	{
		return std::bit_cast<std::uint32_t>(a.x) == std::bit_cast<std::uint32_t>(b.x) && std::bit_cast<std::uint32_t>(a.y) == std::bit_cast<std::uint32_t>(b.y) && std::bit_cast<std::uint32_t>(a.z) == std::bit_cast<std::uint32_t>(b.z);
	}

	inline double DistanceSquared(Vec3 a, Vec3 b) noexcept
	{
		const double x = static_cast<double>(a.x) - b.x;
		const double y = static_cast<double>(a.y) - b.y;
		const double z = static_cast<double>(a.z) - b.z;
		return x * x + y * y + z * z;
	}

	struct CadenceSettings
	{
		std::uint32_t midInterval{ 2 };
		std::uint32_t farInterval{ 4 };
		std::uint32_t nearInterval{ 1 };
		std::uint32_t maxWaiting{ 2 };  // cascades kept per frame
		float midMaxAgeMs{ 25 };
		float farMaxAgeMs{ 50 };
		float nearMaxAgeMs{ 0 };   // 0 every frame
		float innerMaxAgeMs{ 0 };  // 0 every frame
		std::uint32_t maxAgeFrames{ 32 };
		float maxMove{ 64.0f };
		float minTurnCosine{ 0.99939f };
		float minSunCosine{ 0.99999962f };  // 1 exact
	};

	// far takes the middle interval, one cascade waits per frame
	inline CadenceSettings SmoothPacing(CadenceSettings s) noexcept
	{
		if (s.midInterval >= 2) {
			s.farInterval = s.midInterval;
		}
		s.maxWaiting = 1;
		return s;
	}

	inline constexpr std::uint32_t maxCascades = 4;

	struct CascadeView
	{
		Vec3 eye{};
		std::array<float, 9> rotation{};  // row major
		std::array<float, 6> frustum{};   // left right top bottom near far
		bool orthographic{};
		std::uintptr_t light{};
		std::array<std::uintptr_t, maxCascades> cameras{};
		std::array<std::uintptr_t, maxCascades> accumulators{};
		std::array<Vec3, maxCascades> sun{};
		std::uintptr_t cell{};
		std::array<std::uint64_t, maxCascades> slots{};  // target << 32 | slice
		std::uint32_t count{};
		std::array<float, maxCascades> splitEnds{};  // 0 unknown
		float shadowDistance{};                      // 0 unknown
		float frameMs{};                             // 0 unknown
	};

	inline std::uint32_t AgedInterval(std::uint32_t frames, float maxAgeMs, float frameMs, std::uint32_t cap) noexcept
	{
		if (!(maxAgeMs > 0.0f) || !(frameMs > 0.0f) || frames <= 1) {
			return frames;
		}
		const float fit = maxAgeMs / frameMs;
		const auto aged = fit >= static_cast<float>(cap) ? cap : static_cast<std::uint32_t>(fit);
		return aged > frames ? aged : frames;
	}

	// a raised shadow distance leaves the new band unshadowed
	inline bool SplitEndGrew(float drawn, float now) noexcept
	{
		return std::isfinite(drawn) && std::isfinite(now) && drawn > 0.0f && now > drawn * 1.02f;
	}

	// near plane counts for the nearest cascade only
	inline bool FrustumDiffers(const std::array<float, 6>& drawn, const std::array<float, 6>& now, bool nearCounts) noexcept
	{
		for (std::size_t k = 0; k < drawn.size(); ++k) {
			if ((k != 4 || nearCounts) && drawn[k] != now[k]) {
				return true;
			}
		}
		return false;
	}

	inline float TurnCosine(const std::array<float, 9>& a, const std::array<float, 9>& b) noexcept
	{
		float trace = 0;  // 1 + 2 cos
		for (std::size_t i = 0; i < 9; ++i) {
			trace += a[i] * b[i];
		}
		return std::isfinite(trace) ? (trace - 1.0f) * 0.5f : -1.0f;
	}

	// end not past the previous end
	inline std::uint32_t EmptyCascades(const std::array<float, maxCascades>& splitEnds, std::uint32_t count) noexcept
	{
		std::uint32_t empty = 0;
		if (!(splitEnds[0] > 0.0f) || !std::isfinite(splitEnds[0])) {
			return 0;
		}
		float reached = splitEnds[0];
		for (std::uint32_t i = 1; i < count && i < splitEnds.size(); ++i) {
			if (!std::isfinite(splitEnds[i]) || !(splitEnds[i] > 0.0f)) {
				return 0;
			}
			if (!(splitEnds[i] > reached)) {
				empty |= 1u << i;
			}
			reached = std::max(reached, splitEnds[i]);
		}
		return empty;
	}

	inline bool SunWithin(float minSunCosine, Vec3 kept, Vec3 now) noexcept
	{
		if (minSunCosine >= 1.0f) {
			return Exact(kept, now);
		}
		const double dot = static_cast<double>(kept.x) * now.x + static_cast<double>(kept.y) * now.y + static_cast<double>(kept.z) * now.z;
		const double lengths = std::sqrt((static_cast<double>(kept.x) * kept.x + static_cast<double>(kept.y) * kept.y + static_cast<double>(kept.z) * kept.z) * (static_cast<double>(now.x) * now.x + static_cast<double>(now.y) * now.y + static_cast<double>(now.z) * now.z));
		return lengths > 0 && dot >= minSunCosine * lengths;
	}

	enum class CadenceRefusal : std::uint8_t
	{
		Owner,
		Slot,
		Cell,
		Sun,
		View,
		Move,
		Turn,
		Count
	};

	class CascadeCadence
	{
		struct History
		{
			std::uint64_t frame{};
			Vec3 eye{};
			Vec3 sun{};
			std::array<float, 9> rotation{};
			std::array<float, 6> frustum{};
			bool orthographic{};
			std::uintptr_t light{};
			std::uintptr_t camera{};
			std::uintptr_t accumulator{};
			std::uintptr_t cell{};
			std::uint64_t slot{};
			float splitEnd{};
			float shadowDistance{};
			bool valid{};
		};

		std::array<History, maxCascades> history{};
		std::uint32_t count{};
		std::uint64_t frame{};
		std::array<std::uint32_t, static_cast<std::size_t>(CadenceRefusal::Count)> refusals{};

		std::uint32_t Interval(const CadenceSettings& s, const CascadeView& view, std::uint32_t cascade) const noexcept
		{
			if (cascade == 0) {
				return NearInterval(s, view);
			}
			if (cascade + 1 == count) {
				return AgedInterval(s.farInterval, s.farMaxAgeMs, view.frameMs, s.maxAgeFrames);
			}
			if (cascade + 2 == count) {
				return AgedInterval(s.midInterval, s.midMaxAgeMs, view.frameMs, s.maxAgeFrames);
			}
			return CappedInterval(s.innerMaxAgeMs, view);
		}

		static std::uint32_t CappedInterval(float maxAgeMs, const CascadeView& view) noexcept
		{
			if (!(maxAgeMs > 0.0f) || !(view.frameMs > 0.0f)) {
				return 1;
			}
			return 2.0f * view.frameMs <= maxAgeMs ? 2 : 1;
		}

		static std::uint32_t NearInterval(const CadenceSettings& s, const CascadeView& view) noexcept
		{
			return s.nearInterval >= 2 ? s.nearInterval : CappedInterval(s.nearMaxAgeMs, view);
		}

		// age capped waits, not counted under maxWaiting
		std::uint32_t CappedMask(const CadenceSettings& s) const noexcept
		{
			std::uint32_t mask = s.nearInterval < 2 ? 1u : 0u;
			for (std::uint32_t i = 1; i + 2 < count; ++i) {
				mask |= 1u << i;
			}
			return mask;
		}

		static bool Usable(const CascadeView& view) noexcept
		{
			for (const float plane : view.frustum) {
				if (!std::isfinite(plane)) {
					return false;
				}
			}
			for (std::uint32_t i = 0; i < view.count && i < maxCascades; ++i) {
				if (!Finite(view.sun[i])) {
					return false;
				}
			}
			return Finite(view.eye);
		}

		CadenceRefusal Refused(const CadenceSettings& s, const CascadeView& view, std::uint32_t i) const noexcept
		{
			const auto& h = history[i];
			if (!h.valid || h.light != view.light || h.camera != view.cameras[i] || h.accumulator != view.accumulators[i]) {
				return CadenceRefusal::Owner;
			}
			if (h.slot != view.slots[i]) {
				return CadenceRefusal::Slot;
			}
			if (h.cell != view.cell) {
				return CadenceRefusal::Cell;
			}
			if (!SunWithin(s.minSunCosine, h.sun, view.sun[i])) {
				return CadenceRefusal::Sun;
			}
			if (FrustumDiffers(h.frustum, view.frustum, i == 0) || h.orthographic != view.orthographic || SplitEndGrew(h.splitEnd, view.splitEnds[i]) || (i + 1 == count && SplitEndGrew(h.shadowDistance, view.shadowDistance))) {
				return CadenceRefusal::View;
			}
			const double moveSquared = static_cast<double>(s.maxMove) * s.maxMove;
			if (!(DistanceSquared(h.eye, view.eye) <= moveSquared)) {
				return CadenceRefusal::Move;
			}
			if (!(TurnCosine(h.rotation, view.rotation) >= s.minTurnCosine)) {
				return CadenceRefusal::Turn;
			}
			return CadenceRefusal::Count;
		}

	public:
		void Reset() noexcept
		{
			history = {};
			count = 0;
		}

		// once per sun update, the cascades to keep this frame
		std::uint32_t Plan(const CadenceSettings& s, const CascadeView& view) noexcept
		{
			++frame;
			if (view.count != count || view.count > maxCascades) {
				Reset();
				count = view.count <= maxCascades ? view.count : 0;
				return 0;
			}
			if (!Usable(view)) {
				return 0;
			}
			// cascades due together draw on different frames
			const bool spread = s.maxWaiting > 1;
			std::uint32_t waiting = 0;
			std::uint32_t due = 0;
			for (std::uint32_t i = 0; i < count; ++i) {
				const auto interval = Interval(s, view, i);
				const auto& h = history[i];
				if (interval <= 1 || !h.valid) {
					continue;
				}
				const auto age = frame - h.frame;
				if (age > interval || (age == interval && !spread)) {
					continue;
				}
				if (const auto why = Refused(s, view, i); why != CadenceRefusal::Count) {
					++refusals[static_cast<std::size_t>(why)];
					continue;
				}
				if (age == interval) {
					due |= 1u << i;
				} else {
					waiting |= 1u << i;
				}
			}
			waiting |= due & (due - 1);  // nearest due draws
			const std::uint32_t nearFree = waiting & CappedMask(s);
			while (static_cast<std::uint32_t>(std::popcount(waiting & ~nearFree)) > s.maxWaiting) {
				std::uint32_t oldest = count;  // tie keeps the farther
				for (std::uint32_t i = 0; i < count; ++i) {
					if (((waiting & ~nearFree) >> i & 1) && (oldest == count || history[i].frame < history[oldest].frame)) {
						oldest = i;
					}
				}
				waiting &= ~(1u << oldest);
			}
			return waiting;
		}

		// empty cascades whose last draw still stands, after Plan
		std::uint32_t StillValid(const CadenceSettings& s, const CascadeView& view, std::uint32_t candidates) const noexcept
		{
			if (view.count != count || !Usable(view)) {
				return 0;
			}
			std::uint32_t kept = 0;
			for (std::uint32_t i = 1; i < count; ++i) {
				if ((candidates >> i & 1) && Refused(s, view, i) == CadenceRefusal::Count) {
					kept |= 1u << i;
				}
			}
			return kept;
		}

		std::array<std::uint32_t, static_cast<std::size_t>(CadenceRefusal::Count)> TakeRefusals() noexcept
		{
			const auto taken = refusals;
			refusals = {};
			return taken;
		}

		void Rendered(std::uint32_t mask, const CascadeView& view) noexcept
		{
			for (std::uint32_t i = 0; i < count && i < maxCascades; ++i) {
				if (!(mask >> i & 1)) {
					continue;
				}
				history[i] = { frame, view.eye, view.sun[i], view.rotation, view.frustum, view.orthographic, view.light, view.cameras[i], view.accumulators[i], view.cell, view.slots[i], view.splitEnds[i], view.shadowDistance, true };
			}
		}

		void Forget(std::uint32_t mask) noexcept
		{
			for (std::uint32_t i = 0; i < maxCascades; ++i) {
				if (mask >> i & 1) {
					history[i].valid = false;
				}
			}
		}
	};
}
