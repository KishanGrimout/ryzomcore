// DynWorld
// Copyright (C) 2014 Kishan Grimout <kishan.grimout@gmail.com>
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU Affero General Public License as
// published by the Free Software Foundation, either version 3 of the
// License, or (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU Affero General Public License for more details.
//
// You should have received a copy of the GNU Affero General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.

#ifndef DYN_WATER_DEFS_HEADER
#define DYN_WATER_DEFS_HEADER

#include "game_share/dynworld/map_sector.h"

/**
 * Single dyn-world water plane.
 *
 * The whole dyn world shares one horizontal water level, normalized to voxel
 * z 0 in every environment (the mapgen params still carry a WaterLevel for the
 * Flat terrain flag, but all environment configs set it to this value). The
 * mapgen fill pass, the client water surface renderer and
 * CDynGlobalRetriever::isWaterPosition all read these definitions so the
 * filled voxels, the rendered plane and the swim query cannot drift apart.
 */
namespace DynWater
{
	/// Global z of the top water sample, in voxel units.
	static const sint32 WaterLevelVoxel = 0;

	/**
	 * World Z (metres) of the rendered water plane.
	 *
	 * Marching cubes places a full sample at its integer voxel coordinate and
	 * crosses the iso surface half a voxel above it (the terrain convention in
	 * docs/VoxelTerrainCollision.md §8.4), so the top face of the highest
	 * water sample (WaterLevelVoxel) sits half a voxel above that sample.
	 * A terrain column whose last full sample is WaterLevelVoxel has its
	 * rendered surface exactly on this plane, which is the shoreline.
	 */
	inline float planeWorldZ()
	{
		return (float(WaterLevelVoxel) + 0.5f) * TLoadingSector::VoxelSize;
	}

	/**
	 * How far above the plane a body may sit over a flooded column and still
	 * count as "in the water": the water-entry drop.
	 *
	 * isWaterPosition answers per column, so a flooded column alone cannot
	 * tell a swimmer from a body standing ON something above the water (a
	 * cliff rim, an overhang, a bridge): without a height gate the query
	 * declared those wet and the z snap (doMove/getMeanHeight) plus the swim
	 * anchor pulled the body down onto the surface — approaching a water-filled
	 * hole teleported the body into it, and testCylinderMove kept it there
	 * (water columns offer no climbable ground). The gate keeps the validated
	 * bank entries working (a one-metre step/jump off a bank into the water,
	 * see the move-collision test) while any higher body stays dry land and
	 * its move into the column measures as the cliff it is. Four voxels: well
	 * above the validated bank case, far below real cliff drops.
	 */
	inline float surfaceEntryDropWorldZ()
	{
		return 4.f * TLoadingSector::VoxelSize;
	}
}

#endif
