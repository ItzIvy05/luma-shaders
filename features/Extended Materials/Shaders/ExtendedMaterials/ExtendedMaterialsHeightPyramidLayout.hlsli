#ifndef EXTENDED_MATERIALS_HEIGHT_PYRAMID_LAYOUT_HLSLI
#define EXTENDED_MATERIALS_HEIGHT_PYRAMID_LAYOUT_HLSLI

namespace ExtendedMaterials
{
	static const uint PyramidBaseCells = 128;
	static const uint PyramidLevels = 8;
	static const uint PyramidWidth = 192;
	static const uint PyramidHeight = 128;
	static const uint2 PyramidInfoTexel = uint2(129, 127);

	inline uint2 PyramidLevelOrigin(uint level)
	{
		return level == 0 ? uint2(0, 0) : uint2(PyramidBaseCells, PyramidBaseCells - (2 * PyramidBaseCells >> level));
	}
}

#endif
