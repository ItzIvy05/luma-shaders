// Lookups in the voxel interior's grid; include after Voxels.hlsli, with BrickMap and CellInfo declared.

#ifndef RC_VOXEL_GRID_HLSLI
#define RC_VOXEL_GRID_HLSLI

// The cell at a grid cell coordinate; false where there is no brick.
bool FindCell(int3 at, out uint cell)
{
	const uint brick = BrickMap.Load(int4(at >> 2, 0));
	cell = (brick - 1) * kBrickCells + CellInBrick((uint3)at & 3u);
	return brick != 0;
}

uint CellInfoAt(int3 at)
{
	uint cell;
	uint info = 0;
	[branch] if (FindCell(at, cell))
		info = CellInfo[cell];
	return info;
}

bool SolidVoxel(int3 voxel)
{
	return ((CellInfoAt(voxel >> 1) >> VoxelInCell((uint3)voxel)) & 1u) != 0;
}

#endif
