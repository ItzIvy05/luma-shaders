#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <vector>

/// The part of a cell the voxel grid holds: all of it, or a window round the camera where its bricks are too many. In blocks of 4^3 bricks.
class BrickWindow
{
public:
	using Blocks = std::array<int, 3>;
	using Point = std::array<float, 3>;  // in blocks from the cell's corner

	static constexpr int kBlockBricks = 4;
	static constexpr int kMaxBlocks = 63;        // of a window along an axis: a brick's coordinate has eight bits
	static constexpr int kMaxCellBlocks = 128;   // of a cell along an axis
	static constexpr int kMaxMapBlocks = 65536;  // of a window in all, 16 MB of brick map
	static constexpr int kMinBlocks = 6;         // 24^3 bricks, fewer than the grid has room for
	static constexpr int kJumpBlocks = 3;

	/// A move by one block along an axis.
	struct Step
	{
		int axis = -1;  // -1 for none
		bool up = false;
	};

	/** @brief Takes the whole cell if it has at most a_whole bricks, else the largest window with at most a_most wherever it stands; a_bits has a bit a brick. */
	void Fit(const Blocks& a_cell, const uint32_t* a_bits, uint32_t a_whole, uint32_t a_most)
	{
		cell = a_cell;
		const int total = Sum(a_bits);
		const bool narrow = std::ranges::all_of(cell, [](int a_blocks) { return a_blocks <= kMaxBlocks; });
		if (narrow && total <= static_cast<int>(a_whole) && cell[0] * cell[1] * cell[2] <= kMaxMapBlocks) {
			size = cell;
			most = total;
		} else {
			int lo = kMinBlocks;
			int hi = std::min(kMaxBlocks, std::ranges::max(cell));
			while (lo < hi) {
				const int mid = (lo + hi + 1) / 2;
				const Blocks tried = Clamped(mid);
				const bool fits = tried[0] * tried[1] * tried[2] <= kMaxMapBlocks && Most(tried) <= static_cast<int>(a_most);
				(fits ? lo : hi) = fits ? mid : mid - 1;
			}
			size = Clamped(lo);
			most = Most(size);
		}
		sums = {};
	}

	/** @brief Puts the window round the camera, inside the cell. */
	void Place(const Point& a_camera)
	{
		for (int a = 0; a < 3; ++a)
			first[a] = Wanted(a, a_camera);
	}

	/** @brief The next move that keeps the camera within a block of the middle. */
	Step Follow(const Point& a_camera) const
	{
		Step step;
		float furthest = 1.0f;
		for (int a = 0; a < 3; ++a) {
			const float off = a_camera[a] - (first[a] + size[a] * 0.5f);
			if (std::abs(off) > furthest && (off > 0.0f ? first[a] + size[a] < cell[a] : first[a] > 0)) {
				furthest = std::abs(off);
				step = { a, off > 0.0f };
			}
		}
		return step;
	}

	void Move(const Step& a_step) { first[a_step.axis] += a_step.up ? 1 : -1; }

	/** @brief Whether the camera jumped too far for the window to follow a block at a time. */
	bool Left(const Point& a_camera) const
	{
		bool left = false;
		for (int a = 0; a < 3; ++a)
			left |= std::abs(Wanted(a, a_camera) - first[a]) >= kJumpBlocks;
		return left;
	}

	/** @brief How far from the camera the window reaches on every side it is cut at, in blocks; the same while the camera moves within a block of the middle. */
	float Reach(const Point& a_camera) const
	{
		float reach = FLT_MAX;
		for (int a = 0; a < 3; ++a) {
			if (size[a] == cell[a])
				continue;
			reach = std::min(reach, size[a] * 0.5f - 1.0f);
			if (CutBelow(a))
				reach = std::min(reach, a_camera[a] - first[a]);
			if (CutAbove(a))
				reach = std::min(reach, first[a] + size[a] - a_camera[a]);
		}
		return std::max(reach, 0.0f);
	}

	bool Whole() const { return size == cell; }
	bool CutBelow(int a_axis) const { return first[a_axis] > 0; }
	bool CutAbove(int a_axis) const { return first[a_axis] + size[a_axis] < cell[a_axis]; }
	const Blocks& First() const { return first; }
	const Blocks& Size() const { return size; }
	/** @brief The most bricks the window can hold anywhere in the cell. */
	uint32_t Most() const { return static_cast<uint32_t>(most); }

private:
	Blocks Clamped(int a_size) const { return { std::min(a_size, cell[0]), std::min(a_size, cell[1]), std::min(a_size, cell[2]) }; }

	int Wanted(int a_axis, const Point& a_camera) const
	{
		const float corner = std::clamp(a_camera[a_axis] - size[a_axis] * 0.5f + 0.5f, 0.0f, static_cast<float>(cell[a_axis]));
		return std::min(static_cast<int>(corner), cell[a_axis] - size[a_axis]);
	}

	size_t At(int a_x, int a_y, int a_z) const { return a_x + static_cast<size_t>(cell[0] + 1) * (a_y + static_cast<size_t>(cell[1] + 1) * a_z); }

	// the bricks below and before each block corner, so that any box is eight lookups; returns those of the whole cell
	int Sum(const uint32_t* a_bits)
	{
		sums.assign(static_cast<size_t>(cell[0] + 1) * (cell[1] + 1) * (cell[2] + 1), 0);
		for (int z = 0; z < cell[2]; ++z) {
			for (int y = 0; y < cell[1]; ++y) {
				int row = 0;
				for (int x = 0; x < cell[0]; ++x, a_bits += 2) {
					row += std::popcount(a_bits[0]) + std::popcount(a_bits[1]);
					sums[At(x + 1, y + 1, z + 1)] = row + sums[At(x + 1, y, z + 1)] + sums[At(x + 1, y + 1, z)] - sums[At(x + 1, y, z)];
				}
			}
		}
		return sums.back();
	}

	int Most(const Blocks& a_size) const
	{
		int result = 0;
		for (int z = 0; z + a_size[2] <= cell[2]; ++z) {
			for (int y = 0; y + a_size[1] <= cell[1]; ++y) {
				const auto column = [&](int a_x) {
					return sums[At(a_x, y + a_size[1], z + a_size[2])] - sums[At(a_x, y, z + a_size[2])] - sums[At(a_x, y + a_size[1], z)] + sums[At(a_x, y, z)];
				};
				for (int x = 0; x + a_size[0] <= cell[0]; ++x)
					result = std::max(result, column(x + a_size[0]) - column(x));
			}
		}
		return result;
	}

	Blocks cell{};
	Blocks size{};
	Blocks first{};
	int most = 0;
	std::vector<int> sums;
};
