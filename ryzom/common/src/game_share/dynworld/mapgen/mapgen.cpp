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

/* Inspired by Minetest:
Minetest
Copyright (C) 2010-2013 celeron55, Perttu Ahola <celeron55@gmail.com>
Copyright (C) 2010-2013 kwolekr, Ryan Kwolek <kwolekr@minetest.net>

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU Lesser General Public License as published by
the Free Software Foundation; either version 2.1 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU Lesser General Public License for more details.

You should have received a copy of the GNU Lesser General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#include "mapgen.h"

#include "nel/misc/hierarchical_timer.h"

#include "game_share/utils.h"
#include "game_share/dynworld/map_sector.h"
#include "game_share/dynworld/material_library.h"
#include "game_share/dynworld/biome_manager.h"
#include "game_share/dynworld/mapgen/mapgen_params.h"
#include "game_share/dynworld/mapgen/cavegen.h"
#include "game_share/dynworld/dyn_water_defs.h"

#include <ANL/Noise/anl_noise.h>

#include <cmath>
#include <limits>

#define rangelim(d, min, max) ((d) < (min) ? (min) : ((d)>(max)?(max):(d)))

using namespace NLMISC;

namespace
{
	/// Legacy world-editor slope tolerance (export.cpp isWellPlaced Z_THRESHOLD
	/// 0.8 m, generate_primitive.cpp Z_THRESHOLD), converted to dynworld voxel
	/// Z units: 2 voxels per metre => 1.6 voxels.
	const float kFloraFootprintZThreshold = 0.8f * 2.f;
	/// Ring sample count (P6 follow-up: 4 cardinal samples are enough and
	/// halve the map-sampling cost of tree generation).
	const uint kFloraFootprintSampleCount = 4;
	/// Footprints smaller than one voxel (0.5 m) skip the ring check: the
	/// circle is sub-voxel and samples only the candidate column's own
	/// neighbourhood, so the check is meaningless and just wastes map samples.
	const float kFloraFootprintMinRadius = 1.f;

	/// Shared by cacheTerrainLevel and computeSoftFloorZFromNoise so the
	/// cached and on-demand soft-floor formulas cannot drift apart.
	float adjustSoilAmount(float soil_amount, float surface_z)
	{
		if (soil_amount <= 0.f)
			soil_amount = 1.f - soil_amount;

		soil_amount *= 2.f;

		if (surface_z < 20.f)
		{
			// put more soil as it becomes deeper
			soil_amount += (20.f - surface_z) / 5.f;
		}
		return soil_amount;
	}
}

float g_floorHeight = 1.f;
uint32 g_groundDensity = Voxel::MaxDensity;
uint g_AdditionnalBorder = 5;

CBlockMakeData::CBlockMakeData(const TRegion& region, TVolume::Chunk& pChunk, uint lodScale) :
	m_region(region),
	m_chunk(pChunk),
	m_lodScale(lodScale),
	m_invLodScale(1.f / lodScale),
	m_isFull(true),
	m_isEmpty(true),
	m_hasObjects(false)
{}

CMapGen::CMapGen()
	: flags(CMapgenParams::Caves)
	, csize(64, 64, 64)
{

}


CMapGen::~CMapGen()
{
	
}


uint32 CMapGen::getBlockSeed(uint64 seed, const CVectorI& p)
{
	sint32 x = p.x, y = p.y, z = p.z;
	return (uint32)(seed % 0x100000000ULL) + z * 38134234 + y * 42123 + x * 23;
}

Voxel::BiomeType CMapGen::getBiome(sint x, sint y)
{
	return CBiomeManager::instance().getBiome(x, y);
}

bool g_generateCaves = false;
void CMapGen::makeChunk(CBlockMakeData& data)
{
	H_AUTO(MapGen_MakeChunk);

	// Maximum height of the stone surface and obstacles.
	// This is used to guide the cave generation
	sint32 stone_surface_max_z;

	// Generate general ground level to full area
	stone_surface_max_z = generateGround(data);

	generateTrees(data);

	const sint max_spread_amount = 16;


	// Loop this part, it will make stuff look older and newer nicely
	const uint age_loops = 2;
	for (uint i_age = 0; i_age < age_loops; i_age++) // Aging loop
	{
		// Make caves (this code is relatively horrible)
		if (g_generateCaves && flags & CMapgenParams::Caves)
			generateCaves(data, stone_surface_max_z);
	}

	// Water is generated after the caves: "large cave" carving writes Air
	// unconditionally and would punch an air pocket into an already-filled
	// water column. The column rule keeps the cave interiors below the soil
	// surface dry.
	generateWater(data);
}

float g_maxSurfaceDensity = Voxel::MaxDensity;
bool g_hasSurfaceDensity = true;
float g_surfaceDensityOffset = 0.f;
uint g_underSurfaceDensity = Voxel::MaxDensity;
uint g_averageFactor = 26;
// F1 (VoxelVolumePaging §6.2): these were plain floats updated per-voxel from
// concurrent worker threads (data race). They are write-only stats, so they
// are now thread-local: each generation worker tracks its own soil range.
thread_local float g_logMinSoil = 100.f;
thread_local float g_logMaxSoil = -100.f;
float g_invXYdisplacementSpread = 1.f / 25.f;
float g_invSurfaceAttenuationHeight = 1.f / 10.f;

float CMapGen::cacheTerrainLevel(CBlockMakeData& data, const NLMISC::CVectorI& position, sint& stone_surface_max_z)
{
	uint width = data.m_region.getWidthInVoxels() + 2 * g_AdditionnalBorder;
	sint minX = data.m_region.getLowerX() - g_AdditionnalBorder, maxX = data.m_region.getUpperX() + g_AdditionnalBorder;
	sint minY = data.m_region.getLowerY() - g_AdditionnalBorder, maxY = data.m_region.getUpperY() + g_AdditionnalBorder;
	uint index = (position.x - minX) / data.m_lodScale + (position.y - minY) * width / data.m_lodScale;

	Voxel::BiomeType bt = getBiome(position.x, position.y);
	data.m_biomeMap[index] = bt;
	const CEnvironmentDefinition* envDef = CMaterialLibrary::instance().getEnvironmentDef(bt);
	const CMapgenParams* envParams = &envDef->getMapgenParams();

	// Surface height
	float surface_z = baseTerrainLevelFromNoise(position, envParams);

	float surface_z_floor = std::floor(surface_z);
	sint surface_z_int = static_cast<sint>(surface_z_floor);

	// check we don't need a larger integer type
	nlassert(surface_z_int > std::numeric_limits<sint8>::min() && surface_z_int < std::numeric_limits<sint8>::max());
	nlassert(data.m_hardFloorZMap[index] == std::numeric_limits<sint8>::min()); // check it is not already initialized
	data.m_hardFloorZMap[index] = static_cast<sint8>(surface_z_int);

	// Log it
	if (surface_z_int > stone_surface_max_z)
		stone_surface_max_z = surface_z_int;

	// Randomize mud amount.
	float soil_add_amount = adjustSoilAmount(getSoilAmount(position, envParams) * 0.5f + 0.5f, surface_z);

	if (soil_add_amount > g_logMaxSoil)
		g_logMaxSoil = soil_add_amount;
	if (soil_add_amount < g_logMinSoil)
		g_logMinSoil = soil_add_amount;

	float soil_surface_z = surface_z + soil_add_amount;

	data.m_softFloorZMap[index] = soil_surface_z;

	return surface_z_floor;
}

float CMapGen::baseTerrainLevelFromNoiseAndCache(CBlockMakeData& data, const NLMISC::CVectorI& position, sint& stone_surface_max_z)
{
	const sint minX = data.m_region.getLowerX() - g_AdditionnalBorder, maxX = data.m_region.getUpperX() + g_AdditionnalBorder;
	const sint minY = data.m_region.getLowerY() - g_AdditionnalBorder, maxY = data.m_region.getUpperY() + g_AdditionnalBorder;

	// Check if we can use a cached value
	if (position.x < minX ||
		position.x > maxX ||
		position.y < minY ||
		position.y > maxY)
	{
		// We are out of bounds of the chunk: always compute
		Voxel::BiomeType bt = getBiome(position.x, position.y);
		const CEnvironmentDefinition* envDef = CMaterialLibrary::instance().getEnvironmentDef(bt);
		const CMapgenParams* envParams = &envDef->getMapgenParams();

		// Surface height
		float surface_z = baseTerrainLevelFromNoise(position, envParams);

		float surface_z_floor = std::floor(surface_z);

		return surface_z_floor;
	}
	else
	{
		const uint width = data.m_region.getWidthInVoxels() + 2 * g_AdditionnalBorder;
		const uint index = (position.x - minX) + (position.y - minY) * width;
		return float(data.m_softFloorZMap[index]);
	}
}

sint CMapGen::generateNoiseMaps(CBlockMakeData& data)
{
	//NL_PROF("GenerateNoiseMaps");

	// Return value
	sint hardGroundMaxZ = std::numeric_limits<sint>::min();

	// Some utility values
	const uint regionWidth = data.m_region.getWidthInVoxels();
	const uint chunkWidth = regionWidth * data.m_invLodScale;
	const uint extraBorder = g_AdditionnalBorder * data.m_invLodScale;
	const uint mapWidth = chunkWidth + 2 * extraBorder;
	const uint sqMapWidth = mapWidth * mapWidth;

	const sint regionMinX = data.m_region.getLowerX(), regionMaxX = data.m_region.getUpperX();
	const sint regionMinY = data.m_region.getLowerY(), regionMaxY = data.m_region.getUpperY();
	const sint regionMinZ = data.m_region.getLowerZ(), regionMaxZ = data.m_region.getUpperZ();

	const sint mapMinX = regionMinX * data.m_invLodScale - extraBorder, mapMaxX = regionMaxX * data.m_invLodScale + extraBorder;
	const sint mapMinY = regionMinY * data.m_invLodScale - extraBorder, mapMaxY = regionMaxY * data.m_invLodScale + extraBorder;

	// Here we try to figure if the current chunk contains or not the surface level,
	// in order to optimize generation and skip the noise computation
	bool chunkAtSurface = true;
	float initHeight = 0.f;
	if (regionMaxZ < CMaterialLibrary::instance().getMinGroundHeight())
	{
		nlassert(CMaterialLibrary::instance().getMinGroundHeight() + 1 >= std::numeric_limits<sint8>::min());
		initHeight = CMaterialLibrary::instance().getMinGroundHeight() + 1;
		chunkAtSurface = false;
	}
	else if (regionMinZ > CMaterialLibrary::instance().getMaxGroundHeight())
	{
		nlassert(CMaterialLibrary::instance().getMinGroundHeight() + 1 <= std::numeric_limits<sint8>::max());
		initHeight = CMaterialLibrary::instance().getMaxGroundHeight() - 1;
		chunkAtSurface = false;
	}

	// Initialize the noise maps
	data.m_biomeMap.resize(sqMapWidth);
	data.m_hardFloorZMap.resize(sqMapWidth, initHeight);
	data.m_softFloorZMap.resize(sqMapWidth, initHeight);

	// Fill the noise maps using noise functions
	if (chunkAtSurface)
	{
		NLMISC::CVectorI position(0, 0, 0);
		for (sint y = mapMinY; y <= mapMaxY; ++y)
		{
			for (sint x = mapMinX; x <= mapMaxX; ++x)
			{
				// Set the position at global scale
				position.x = x * data.m_lodScale;
				position.y = y * data.m_lodScale;

				cacheTerrainLevel(data, position, hardGroundMaxZ);
			}
		}
	}
	else
	{
		// If the chunk is not at the surface level, the hard and soft floor maps are
		// already initialized with the dummy 'initHeight'
		uint32 index = 0;
		for (sint y = mapMinY; y <= mapMaxY; ++y)
		{
			for (sint x = mapMinX; x <= mapMaxX; ++x, ++index)
			{
				data.m_biomeMap[index] = getBiome(x * data.m_lodScale, y * data.m_lodScale);
			}
		}
	}

	return hardGroundMaxZ;
}

float g_maxXyDisplacement = 5.f;
void CMapGen::generateDensityCubeMap(CBlockMakeData& data)
{
	//NL_PROF("GenerateDensityCubeMap");

	// Some utility values
	const uint regionWidth = data.m_region.getWidthInVoxels();
	const uint chunkWidth = regionWidth * data.m_invLodScale;
	const uint extraBorder = g_AdditionnalBorder * data.m_invLodScale;
	const uint xyWidth = chunkWidth + 2 * extraBorder;
	const uint zWidth = chunkWidth;

	const CVectorI extraBorderV(extraBorder, extraBorder, extraBorder);
	const CVectorI regionMin(data.m_region.getLowerX(), data.m_region.getLowerY(), data.m_region.getLowerZ());
	const CVectorI regionMax(data.m_region.getUpperX(), data.m_region.getUpperY(), data.m_region.getUpperZ());
	const CVectorI cubeMin(regionMin * data.m_invLodScale - extraBorderV);
	const CVectorI cubeMax(regionMax * data.m_invLodScale + extraBorderV);

	// The noise functions for the X and Y displacement
	anl::CImplicitBasisFunction displacementX(anl::VALUE, anl::LINEAR);
	displacementX.setSeed(0);
	anl::CImplicitBasisFunction displacementY(anl::VALUE, anl::LINEAR);
	displacementY.setSeed(1);

	// Initialize the density cube map
	data.m_chunkDensities.resize(xyWidth * xyWidth * zWidth, 0.f);

	const float xyMaxDisplacement = std::min(float(extraBorder), g_maxXyDisplacement);
	for (sint y = 0; y < xyWidth; ++y)
	{
		const sint noiseInputY = (y + cubeMin.y) * data.m_lodScale;

		for (sint x = 0; x < xyWidth; ++x)
		{
			const uint index2d = x + y * xyWidth;

			// Compute the final x, y position
			const sint noiseInputX = (x + cubeMin.x) * data.m_lodScale;

			// Surface height
			const sint surface_z_int = data.m_hardFloorZMap[index2d];

			// Soil height
			const float soil_surface_z = data.m_softFloorZMap[index2d];
			const float soil_surface_z_floor = std::floor(soil_surface_z);
			const sint soil_surface_z_int = static_cast<sint>(soil_surface_z_floor);

			for (sint z = 0; z < zWidth; ++z)
			{
				const sint noiseInputZ = (z + cubeMin.z) * data.m_lodScale;

				if (noiseInputZ <= soil_surface_z_int + 1)
				{
					const float invSpread = g_invXYdisplacementSpread;
					const float fX = displacementX.get(noiseInputX * invSpread, noiseInputY * invSpread, noiseInputZ * invSpread) * xyMaxDisplacement;
					const float fY = displacementY.get(noiseInputX * invSpread, noiseInputY * invSpread, noiseInputZ * invSpread) * xyMaxDisplacement;

					const float floorX = std::floor(fX);
					const float floorY = std::floor(fY);
					const float ceilX = std::ceil(fX);
					const float ceilY = std::ceil(fY);

					const float remainingX = fX - floorX;
					const float remainingY = fY - floorY;

					const sint out1X = sint(floorX) + x;
					const sint out1Y = sint(floorY) + y;
					const float dx1 = 1.f - remainingX;
					const float dy1 = 1.f - remainingY;

					const sint out2X = sint(ceilX) + x;
					const sint out2Y = sint(ceilY) + y;
					const float dx2 = remainingX;
					const float dy2 = remainingY;

					const sint offsetX[2] = { out1X, out2X };
					const sint offsetY[2] = { out1Y, out2Y };
					const float coefX[2] = { dx1, dx2 };
					const float coefY[2] = { dy1, dy2 };

					for (sint i = 0; i <= out2X - out1X; ++i)
					{
						for (sint j = 0; j <= out2Y - out1Y; ++j)
						{
							const sint mx = (offsetX[i] - extraBorder) * data.m_invLodScale;
							const sint my = (offsetY[j] - extraBorder) * data.m_invLodScale;
							const sint mz = z * data.m_invLodScale;

							const float densityCoef = coefX[i] * coefY[j] * data.m_lodScale;

							//const uint index3D = PolyVox::morton256_x[mx] | PolyVox::morton256_y[my] | PolyVox::morton256_z[mz];
							const uint index3D = mz + my * xyWidth + mx * xyWidth * xyWidth;
							nlassert(index3D >= 0 && index3D < data.m_chunkDensities.size());
							const float initDensity = data.m_chunkDensities[index3D];

							if (noiseInputZ == soil_surface_z_int)
							{
								const float soil_surface_density = (soil_surface_z - soil_surface_z_floor) * g_maxSurfaceDensity;
								data.m_chunkDensities[index3D] = std::min(soil_surface_density * densityCoef + initDensity, float(Voxel::MaxDensity));
							}
							else if (noiseInputZ < surface_z_int)
							{
								data.m_chunkDensities[index3D] = std::min(float(g_groundDensity) * densityCoef + initDensity, float(Voxel::MaxDensity));
							}
							else if (noiseInputZ < soil_surface_z_int)
							{
								data.m_chunkDensities[index3D] = std::min(float(g_groundDensity) * densityCoef + initDensity, float(Voxel::MaxDensity));
							}
						}
					}
				}
			}
		}
	}
}

sint CMapGen::generateGround_v2(CBlockMakeData& data)
{
	sint hardGroundMaxZ = generateNoiseMaps(data);
	generateDensityCubeMap(data);

	return hardGroundMaxZ;
}

sint CMapGen::generateGround(CBlockMakeData& data)
{
	Voxel airVoxel;
	airVoxel.setType(Voxel::Air);

	Voxel groundVoxel;
	groundVoxel.setType(Voxel::Raw);
	groundVoxel.setMaterial(CMaterialLibrary::instance().getMaterialId("Wood"));

	Voxel soilVoxel;
	soilVoxel.setType(Voxel::Raw);
	soilVoxel.setMaterial(CMaterialLibrary::instance().getMaterialId("Humus"));

	sint stone_surface_max_z = std::numeric_limits<sint>::min();

	const sint minX = data.m_region.getLowerX(), maxX = data.m_region.getUpperX();
	const sint minY = data.m_region.getLowerY(), maxY = data.m_region.getUpperY();
	const sint minZ = data.m_region.getLowerZ(), maxZ = data.m_region.getUpperZ();

	const sint extendedMinX = minX - g_AdditionnalBorder, extendedMaxX = maxX + g_AdditionnalBorder;
	const sint extendedMinY = minY - g_AdditionnalBorder, extendedMaxY = maxY + g_AdditionnalBorder;
	const sint extendedMinZ = minZ - g_AdditionnalBorder, extendedMaxZ = maxZ + g_AdditionnalBorder;

	bool skipGroundGen = false;
	sint8 initHeight = std::numeric_limits<sint8>::min();
	if (maxZ < CMaterialLibrary::instance().getMinGroundHeight())
	{
		nlassert(CMaterialLibrary::instance().getMinGroundHeight() + 1 >= std::numeric_limits<sint8>::min());
		initHeight = CMaterialLibrary::instance().getMinGroundHeight() + 1;
		skipGroundGen = true;
	}
	else if (minZ > CMaterialLibrary::instance().getMaxGroundHeight())
	{
		nlassert(CMaterialLibrary::instance().getMinGroundHeight() + 1 <= std::numeric_limits<sint8>::max());
		initHeight = CMaterialLibrary::instance().getMaxGroundHeight() - 1;
		skipGroundGen = true;
	}

	const uint effectiveWidth = data.m_region.getWidthInVoxels();
	const float invLodScale = 1.f / data.m_lodScale;
	const uint chunkWidth = effectiveWidth * invLodScale;
	const uint extendedWidth = data.m_region.getWidthInVoxels() + 2 * g_AdditionnalBorder;
	const uint extendedChunkWidth = extendedWidth * invLodScale;

	data.m_biomeMap.resize(extendedWidth * extendedWidth);
	data.m_hardFloorZMap.resize(extendedWidth * extendedWidth, initHeight);
	data.m_softFloorZMap.resize(extendedWidth * extendedWidth, initHeight);
	data.m_chunkDensities.resize(extendedWidth * extendedWidth * extendedWidth, 0.f);
	std::vector<Voxel::BiomeType> biome3D(extendedWidth * extendedWidth * extendedWidth);

	const uint lodStep = data.m_lodScale;
	const float invLodStep = 1.f / lodStep;

	{
		//NL_PROF("ComputeNoiseMaps");
		NLMISC::CVectorI position(0, 0, 0);
		uint32 index = 0;
		for (sint y = extendedMinY; y <= extendedMaxY; y += lodStep)
		{
			for (sint x = extendedMinX; x <= extendedMaxX; x += lodStep, index++)
			{
				position.x = x; position.y = y;

				if (!skipGroundGen)
				{
					cacheTerrainLevel(data, position, stone_surface_max_z);
				}
				else
				{
					// if chunk is way below or above ground level, only initialize the biome map
					data.m_biomeMap[index] = getBiome(position.x, position.y);
				}
			}
		}
	}

	{
		//NL_PROF("ComputeXYDisplacement");
		anl::CImplicitBasisFunction displacementNoiseX(anl::VALUE, anl::LINEAR);
		displacementNoiseX.setSeed(0);
		anl::CImplicitBasisFunction displacementNoiseY(anl::VALUE, anl::LINEAR);
		displacementNoiseY.setSeed(1);

		const float invSpread = g_invXYdisplacementSpread;
		const float invSurfaceAttenuationHeight = g_invSurfaceAttenuationHeight;
		const float xyMaxDisplacement = std::min(g_AdditionnalBorder, 5U);
		const float surfaceAttenuationOffset = 2.f;

		for (sint y = 0; y < extendedWidth; y += lodStep)
		{
			const sint coordY = (y + extendedMinY);

			for (sint x = 0; x < extendedWidth; x += lodStep)
			{
				const uint index2D = x * invLodStep + y * extendedWidth * invLodStep;
				Voxel::BiomeType biomeType = data.m_biomeMap[index2D];

				// Compute the final x, y position
				const sint coordX = (x + extendedMinX);

				const sint surfaceZint = data.m_hardFloorZMap[index2D];

				// Soil height
				const float soil_surface_z = data.m_softFloorZMap[index2D];
				const float soil_surface_z_floor = std::floor(soil_surface_z);
				const float soil_surface_density = (soil_surface_z - soil_surface_z_floor) * g_maxSurfaceDensity;
				const sint soil_surface_z_int = static_cast<sint>(soil_surface_z_floor);

				for (sint z = 0; z < effectiveWidth; z += lodStep)
				{
					const sint coordZ = (z + minZ);
					if (coordZ <= soil_surface_z_int)
					{
						const float surfaceAttenuation = std::min(1.f, std::max(0.f, (float(soil_surface_z_int - coordZ) - surfaceAttenuationOffset) * invSurfaceAttenuationHeight));
						const float displacementX = surfaceAttenuation > 0.f ? displacementNoiseX.get(coordX * invSpread, coordY * invSpread, coordZ * invSpread) * xyMaxDisplacement * surfaceAttenuation : 0.f;
						const float displacementY = surfaceAttenuation > 0.f ? displacementNoiseY.get(coordX * invSpread, coordY * invSpread, coordZ * invSpread) * xyMaxDisplacement * surfaceAttenuation : 0.f;

						const float floorX = std::floor(displacementX);
						const float floorY = std::floor(displacementY);
						const float ceilX = std::ceil(displacementX);
						const float ceilY = std::ceil(displacementY);
						
						const float remainingX = displacementX - floorX;
						const float remainingY = displacementY - floorY;
						
						const sint lowOffsetX = static_cast<sint>(floorX) + x;
						const sint lowOffsetY = static_cast<sint>(floorY) + y;
						const float dx1 = 1.f - remainingX;
						const float dy1 = 1.f - remainingY;
						
						const sint highOffsetX = static_cast<sint>(ceilX) + x;
						const sint highOffsetY = static_cast<sint>(ceilY) + y;
						const float dx2 = remainingX;
						const float dy2 = remainingY;
						
						const sint offsetXRange[2] = { lowOffsetX, highOffsetX };
						const sint offsetYRange[2] = { lowOffsetY, highOffsetY };
						const float coefX[2] = { dx1, dx2 };
						const float coefY[2] = { dy1, dy2 };

						for (sint i = 0; i <= highOffsetX - lowOffsetX; ++i)
						{
							for (sint j = 0; j <= highOffsetY - lowOffsetY; ++j)
							{
								const sint mx = (offsetXRange[i]) * invLodScale;
								const sint my = (offsetYRange[j]) * invLodScale;
								const sint mz = z * invLodScale;

								if (mx < 0 ||
									mx >= extendedWidth ||
									my < 0 ||
									my >= extendedWidth)
									continue;

								const float densityCoef = (coefX[i] + coefY[j]) * 0.5f * data.m_lodScale;

								//const uint index3D = PolyVox::morton256_x[mx] | PolyVox::morton256_y[my] | PolyVox::morton256_z[mz];
								const uint index3D = mx * extendedWidth * extendedWidth + my * extendedWidth + mz;
								const float initDensity = data.m_chunkDensities[index3D];

								if (coordZ == soil_surface_z_int)
								{
									data.m_chunkDensities[index3D] = std::min(soil_surface_density * densityCoef + initDensity, float(Voxel::MaxDensity));
								}
								else if (coordZ < surfaceZint)
								{
									data.m_chunkDensities[index3D] = std::min(float(g_groundDensity) * densityCoef + initDensity, float(Voxel::MaxDensity));
								}
								else if (coordZ < soil_surface_z_int)
								{
									data.m_chunkDensities[index3D] = std::min(float(g_groundDensity) * densityCoef + initDensity, float(Voxel::MaxDensity));
								}
								biome3D[index3D] = biomeType;
							}
						}
					}
				}
			}
		}
	}

	{
		//NL_PROF("CopyDensitiesToChunk");
		for (sint y = 0; y < effectiveWidth; y += lodStep)
		{
			for (sint x = 0; x < effectiveWidth; x += lodStep)
			{
				const uint index2D = (x + g_AdditionnalBorder) * invLodStep + (y + g_AdditionnalBorder) * extendedWidth * invLodStep;

				nlassert(groundVoxel.getType() == Voxel::Raw);
				nlassert(soilVoxel.getType() == Voxel::Raw);

				// Surface height
				const sint surface_z_int = data.m_hardFloorZMap[index2D];

				// Soil height
				const float soil_surface_z = data.m_softFloorZMap[index2D];
				const float soil_surface_z_floor = std::floor(soil_surface_z);
				const float soil_surface_density = (soil_surface_z - soil_surface_z_floor) * g_maxSurfaceDensity;
				const sint soil_surface_z_int = static_cast<sint>(soil_surface_z_floor);

				for (sint z = 0; z < effectiveWidth; z += lodStep)
				{
					TVoxel* currentVoxel = &airVoxel;

					const sint mx = x * invLodScale;
					const sint my = y * invLodScale;
					const sint mz = z * invLodScale;

					if (mx < 0 || mx >= chunkWidth ||
						my < 0 || my >= chunkWidth)
						continue;

					const sint coordZ = (z + minZ);
					//const uint index3D = PolyVox::morton256_x[mx] | PolyVox::morton256_y[my] | PolyVox::morton256_z[mz];
					const uint index3D = (mx + g_AdditionnalBorder) * extendedWidth * extendedWidth + (my + g_AdditionnalBorder) * extendedWidth + (mz);

					const Voxel::DensityType density = static_cast<Voxel::DensityType>(data.m_chunkDensities[index3D]);
					if (density > 0)
					{
						Voxel::BiomeType bt = biome3D[index3D];
						const CEnvironmentDefinition *envDef = CMaterialLibrary::instance().getEnvironmentDef(bt);
						groundVoxel.setBiome(bt);
						soilVoxel.setBiome(bt);
						if (coordZ <= DynWater::WaterLevelVoxel+1)
						{
							uint defaultMudId = envDef->getDefaultMudId();
							soilVoxel.setMaterial(defaultMudId);
						}
						else
						{
							uint defaultSoildId = envDef->getDefaultSoilId();
							soilVoxel.setMaterial(defaultSoildId);
						}

						if (coordZ > surface_z_int && coordZ <= soil_surface_z_int)
						{
							soilVoxel.setDensity(density);
							currentVoxel = &soilVoxel;
						}
						else
						{
							groundVoxel.setDensity(density);
							currentVoxel = &groundVoxel;
						}
					}
					else
					{
						currentVoxel = &airVoxel;
					}

					if (currentVoxel == &airVoxel)
					{
						data.m_isFull = false;
					}
					else if (currentVoxel == &groundVoxel)
					{
						data.m_isEmpty = false;

						if (currentVoxel->getDensity() != Voxel::MaxDensity)
						{
							data.m_isFull = false;
						}
					}

					data.m_chunk.setVoxel(mx, my, mz, *currentVoxel);
				}
			}
		}
	}

	return stone_surface_max_z;
}

void CMapGen::generateWater(CBlockMakeData& data)
{
	// Flood the open air column of every chunk cell up to the global water
	// plane. Only Air becomes water: Raw/Object cells already generated
	// (terrain, trees) are kept untouched, and a column whose soil surface is
	// above the plane gets no water at all. The water is Liquid/Water with
	// density 0, so the marching-cubes terrain level set, the ground field
	// and the blocking field all ignore it (invisible, non-blocking, swim by
	// isWaterPosition). m_isEmpty/m_isFull are intentionally left unchanged:
	// water is transparent for terrain extraction and sector paging state.
	const sint32 waterLevel = DynWater::WaterLevelVoxel;
	const sint32 chunkMinZ = data.m_region.getLowerZ();

	const uint effectiveWidth = data.m_region.getWidthInVoxels();
	const float invLodScale = 1.f / data.m_lodScale;
	const uint chunkWidth = effectiveWidth * invLodScale;
	const uint extendedWidth = effectiveWidth + 2 * g_AdditionnalBorder;
	const uint lodStep = data.m_lodScale;
	const float invLodStep = 1.f / lodStep;

	Voxel waterVoxel;
	waterVoxel.setType(Voxel::Liquid);
	waterVoxel.setLiquidType(Voxel::Water);
	waterVoxel.setDensity(0);

	for (sint y = 0; y < (sint)effectiveWidth; y += lodStep)
	{
		for (sint x = 0; x < (sint)effectiveWidth; x += lodStep)
		{
			// Same extended-map indexing as the terrain copy loop
			// (generateGround): the column's soil surface is the open-air
			// boundary.
			const uint index2D = (x + g_AdditionnalBorder) * invLodStep
				+ (y + g_AdditionnalBorder) * extendedWidth * invLodStep;

			const sint soilSurfaceZ = static_cast<sint>(std::floor(data.m_softFloorZMap[index2D]));

			sint firstZ = 0, topZ = 0;
			if (!getWaterFillRange(soilSurfaceZ, waterLevel, firstZ, topZ))
				continue;

			const sint mx = static_cast<sint>(x * invLodScale);
			const sint my = static_cast<sint>(y * invLodScale);
			if (mx < 0 || mx >= (sint)chunkWidth ||
				my < 0 || my >= (sint)chunkWidth)
				continue;

			// Clamp the global fill range to this chunk.
			sint firstLocal = firstZ - chunkMinZ;
			sint topLocal = topZ - chunkMinZ;
			if (firstLocal < 0)
				firstLocal = 0;
			if (topLocal >= (sint)chunkWidth)
				topLocal = (sint)chunkWidth - 1;

			for (sint mz = firstLocal; mz <= topLocal; ++mz)
			{
				if (data.m_chunk.getVoxel(mx, my, mz).getType() != Voxel::Air)
					continue;
				data.m_chunk.setVoxel(mx, my, mz, waterVoxel);
			}
		}
	}
}

float g_minFloraDensityMax = 0.f;
float g_maxFloraDensityMax = 5.f;
float g_minSmallFloraDensityMax = 5.f;
float g_maxSmallFloraDensityMax = 20.f;
uint g_bigFloraSafeRadius = 10; // in voxels
uint g_smallFloraSafeRadius = 3; // in voxels
float g_densityDomainInvScale = 2.f;

float CMapGen::computeSoftFloorZFromNoise(sint globalX, sint globalY)
{
	const Voxel::BiomeType bt = getBiome(globalX, globalY);
	const CEnvironmentDefinition* envDef = CMaterialLibrary::instance().getEnvironmentDef(bt);
	if (envDef == nullptr)
		return std::numeric_limits<float>::quiet_NaN();
	const CMapgenParams* envParams = &envDef->getMapgenParams();
	const CVectorI position(globalX, globalY, 0);
	const float surface_z = baseTerrainLevelFromNoise(position, envParams);
	const float soil_add_amount = adjustSoilAmount(getSoilAmount(position, envParams) * 0.5f + 0.5f, surface_z);
	return surface_z + soil_add_amount;
}

// Size-aware placement (docs/DYNWORLD_FLORA_PARAMS_PLAN.md D7/P6), modeled on
// the legacy world-editor export check (CExport::isWellPlaced): 4 ground
// samples on a circle of the species' footprint radius around the candidate
// column. A candidate is refused if any sample drops/rises more than the legacy
// 0.8 m slope tolerance from the candidate column or if a sample has no ground.
// Footprints below kFloraFootprintMinRadius skip the ring check entirely.
// Surface water plants stand on the shared water plane, not on the submerged
// bed, so their footprint is evaluated against DynWater::WaterLevelVoxel with
// all bed heights below that level clamped to it (bed slope is ignored).
bool CMapGen::isFloraFootprintValid(const CBlockMakeData& data, uint mapWidth, sint posX, sint posY, float footprintRadius, bool onWaterSurface)
{
	if (footprintRadius < kFloraFootprintMinRadius)
		return true;

	const sint border = (sint)g_AdditionnalBorder;
	const sint width = (sint)data.m_region.getWidthInVoxels();
	const float bedCentreZ = data.m_softFloorZMap[(posX + border) + (posY + border) * (sint)mapWidth];
	if (!std::isfinite(bedCentreZ))
		return false;
	const float waterLevelZ = float(DynWater::WaterLevelVoxel);
	const float centreZ = onWaterSurface ? waterLevelZ : bedCentreZ;

	const float twoPi = 2.f * float(NLMISC::Pi);
	for (uint i = 0; i < kFloraFootprintSampleCount; ++i)
	{
		const float angle = twoPi * float(i) / float(kFloraFootprintSampleCount);
		const float sampleX = float(posX) + footprintRadius * std::cos(angle);
		const float sampleY = float(posY) + footprintRadius * std::sin(angle);

		// Bilinear sample of the column soft-floor map. Corners outside the
		// cached extended work map (border is only 5 voxels, smaller than
		// the largest plant footprints) are computed with the same terrain
		// noise formula as cacheTerrainLevel instead of rejecting or clamping,
		// so chunk borders do not exclude big trees.
		const sint x0 = static_cast<sint>(std::floor(sampleX));
		const sint y0 = static_cast<sint>(std::floor(sampleY));
		const float fx = sampleX - float(x0);
		const float fy = sampleY - float(y0);

		float corner[2][2];
		for (uint cy = 0; cy < 2; ++cy)
		{
			for (uint cx = 0; cx < 2; ++cx)
			{
				const sint lx = x0 + (sint)cx;
				const sint ly = y0 + (sint)cy;
				float height;
				if (lx >= -border && lx < width + border &&
					ly >= -border && ly < width + border)
				{
					height = data.m_softFloorZMap[(lx + border) + (ly + border) * (sint)mapWidth];
				}
				else
				{
					height = computeSoftFloorZFromNoise(data.m_region.getLowerX() + lx,
						data.m_region.getLowerY() + ly);
				}
				if (!std::isfinite(height))
					return false; // missing ground
				if (onWaterSurface)
					height = std::max(height, waterLevelZ); // ignore submerged bed slope
				corner[cy][cx] = height;
			}
		}

		const float row0 = corner[0][0] + (corner[0][1] - corner[0][0]) * fx;
		const float row1 = corner[1][0] + (corner[1][1] - corner[1][0]) * fx;
		const float sampleZ = row0 + (row1 - row0) * fy;

		if (std::fabs(sampleZ - centreZ) > kFloraFootprintZThreshold)
			return false;
	}

	return true;
}

/**
 * Picks one flora entry from a cfg list, honoring the per-entry weights
 * (docs/DYNWORLD_FLORA_PARAMS_PLAN.md D2/D3).
 *
 * When every weight equals the default (unmodified legacy lists) the pick is
 * the exact legacy uniform roll `rand.range(0, n - 1)`, so unmodified cfgs
 * generate byte-identical chunks. The weighted path also consumes exactly one
 * PseudoRandom draw (next(), like range() does), so the RNG sequence per
 * plant attempt is unchanged either way. PseudoRandom::range asserts above
 * ~3276, and next() only returns 0..32767: the single draw is therefore
 * mapped across the whole weight range as `next() * totalWeight / 32768`
 * instead of `next() % totalWeight`. The modulo capped the roll at 32767, so
 * any list whose scaled total exceeded that always picked its first entry
 * (e.g. the forest weights w=102..461 scale to 1.4M). Weights are scaled by
 * 1024 with a floor of 1 so rare species (0.0001) still get picked.
 */
static const CFloraEntry* pickFloraEntry(const std::vector<CFloraEntry>& entries, PseudoRandom& rand, bool flooded)
{
	// Unified lists (P6 follow-up): entries are eligible for dry columns when
	// their onwater mode is `no`, and for flooded columns when it is
	// `surface` or `bed`. The weighted/uniform roll still consumes exactly one
	// RNG draw when at least one entry is eligible, matching the old separate
	// list behavior; a column with no eligible species consumes no draw.
	uint32 eligibleCount = 0;
	bool uniform = true;
	uint64 totalWeight = 0;
	uint64 firstWeight = 0;
	for (const CFloraEntry& entry : entries)
	{
		if (!entry.matchesColumn(flooded))
			continue;
		const uint64 weight = std::max<uint64>(1, uint64(entry.Weight * 1024.f + 0.5f));
		totalWeight += weight;
		if (eligibleCount == 0)
			firstWeight = weight;
		else if (weight != firstWeight)
			uniform = false;
		++eligibleCount;
	}
	if (eligibleCount == 0)
		return nullptr;

	constexpr uint64 kRollBuckets = 32768; // PseudoRandom::next() range size

	if (uniform)
	{
		uint32 target = rand.range(0, eligibleCount - 1);
		for (const CFloraEntry& entry : entries)
		{
			if (!entry.matchesColumn(flooded))
				continue;
			if (target == 0)
				return &entry;
			--target;
		}
		return nullptr;
	}

	const uint64 roll = (uint64(rand.next()) * totalWeight) / kRollBuckets;
	uint64 remaining = roll;
	for (const CFloraEntry& entry : entries)
	{
		if (!entry.matchesColumn(flooded))
			continue;
		const uint64 weight = std::max<uint64>(1, uint64(entry.Weight * 1024.f + 0.5f));
		if (remaining < weight)
			return &entry;
		remaining -= weight;
	}
	for (size_t i = entries.size(); i > 0; --i)
		if (entries[i - 1].matchesColumn(flooded))
			return &entries[i - 1];
	return nullptr;
}

void CMapGen::generateTrees(CBlockMakeData& data)
{
	if (data.m_isEmpty || data.m_isFull)
		return; // no trees to generate

	Voxel treeVoxel;
	treeVoxel.setType(Voxel::Object);

	uint seed = data.m_region.getCentreX() + data.m_region.getCentreY(); // look for another seed

	anl::CImplicitBasisFunction densityNoise(anl::SIMPLEX, anl::CUBIC);
	densityNoise.setSeed(seed);

	PseudoRandom rand(seed);

	const uint width = data.m_region.getWidthInVoxels();
	const uint mapWidth = width + g_AdditionnalBorder * 2;
	float noiseX = data.m_region.getCentreX() / (g_densityDomainInvScale * width);
	float noiseY = data.m_region.getCentreY() / (g_densityDomainInvScale * width);

	// Density range: the biome at the chunk centre owns the whole chunk's
	// density (D2) - one noise sample per chunk as before, scaled by the
	// environment's range instead of the hardcoded globals. Unmodified cfgs
	// declare the same (0,5)/(5,20) ranges, so the output is identical.
	const uint centreIndex = (width / 2 + g_AdditionnalBorder)
		+ (width / 2 + g_AdditionnalBorder) * mapWidth;
	const CEnvironmentDefinition* centreEnvDef = CMaterialLibrary::instance().getEnvironmentDef(data.m_biomeMap[centreIndex]);
	float bigDensityMin = g_minFloraDensityMax, bigDensityMax = g_maxFloraDensityMax;
	float smallDensityMin = g_minSmallFloraDensityMax, smallDensityMax = g_maxSmallFloraDensityMax;
	if (centreEnvDef)
	{
		centreEnvDef->getBigFloraDensityRange(bigDensityMin, bigDensityMax);
		centreEnvDef->getSmallFloraDensityRange(smallDensityMin, smallDensityMax);
	}

	// Per-species spacing/overlap check (P6 follow-up): remember the radius
	// of every plant already written in this chunk so a later candidate whose
	// footprint overlaps an earlier one is rejected. Chunk-local by design
	// (cross-chunk candidates are not visited here).
	struct CPlacedFlora
	{
		uint X;
		uint Y;
		float Radius;
	};
	std::vector<CPlacedFlora> placedFlora;
	const auto isFloraSpacingValid = [&placedFlora](uint posX, uint posY, float radius)
	{
		for (const CPlacedFlora& other : placedFlora)
		{
			const float combined = radius + other.Radius;
			if (combined <= 0.f)
				continue;
			const float dx = float(posX) - float(other.X);
			const float dy = float(posY) - float(other.Y);
			if (dx * dx + dy * dy < combined * combined)
				return false;
		}
		return true;
	};

	float density = densityNoise.get(noiseX, noiseY) * (bigDensityMax - bigDensityMin) + bigDensityMin;
	for (float i = 0; i < density; i += 1.f)
	{
		// Big flora
		uint posX = rand.range(0, width - 1);
		uint posY = rand.range(0, width - 1);

		const uint index = posX + g_AdditionnalBorder + (posY + g_AdditionnalBorder) * mapWidth;

		const sint soilSurfaceZ = static_cast<sint>(std::floor(data.m_softFloorZMap[index]));
		sint posZ = soilSurfaceZ + 1;
		if (posZ < data.m_region.getLowerZ() || posZ > data.m_region.getUpperZ())
			continue;

		Voxel::BiomeType bt = data.m_biomeMap[index];
		const CEnvironmentDefinition* envDef = CMaterialLibrary::instance().getEnvironmentDef(bt);

		// Flooded columns select the species whose onwater mode is surface or
		// bed; dry columns select the default (`no`) land species. An
		// environment without water species simply plants nothing on flooded
		// columns (docs/DynWater.md).
		const bool flooded = isFloodedColumn(soilSurfaceZ, DynWater::WaterLevelVoxel);

		// Water flora depth gate (D8): only columns with enough water above
		// the bed plant; the level is always the shared DynWater definition.
		if (flooded)
		{
			const sint32 waterDepth = DynWater::WaterLevelVoxel - soilSurfaceZ;
			if (envDef->getWaterFloraDepthMin() > waterDepth || waterDepth > envDef->getWaterFloraDepthMax())
				continue;
		}

		const CFloraEntry* floraEntry = pickFloraEntry(envDef->getBigFlora(), rand, flooded);
		if (floraEntry == nullptr)
			continue;

		if (floraEntry->FootprintRadius >= kFloraFootprintMinRadius &&
			!isFloraFootprintValid(data, mapWidth, posX, posY, floraEntry->FootprintRadius,
				flooded && floraEntry->rootsOnWaterSurface()))
			continue;
		if (!isFloraSpacingValid(posX, posY, floraEntry->FootprintRadius))
			continue;

		treeVoxel.setSheetId(floraEntry->SheetId);

		data.m_chunk.setVoxel(posX, posY, posZ - data.m_region.getLowerZ(), treeVoxel);

		data.m_hasObjects = true;
		placedFlora.push_back({ posX, posY, floraEntry->FootprintRadius });
	}

	densityNoise.setSeed(seed * 2);
	density = densityNoise.get(data.m_region.getCentreX(), data.m_region.getCentreY()) * (smallDensityMax - smallDensityMin) + smallDensityMin;
	for (float i = 0; i < density; i += 1.f)
	{
		// Small flora
		uint posX = rand.range(0, width - 1);
		uint posY = rand.range(0, width - 1);

		const uint index = posX + g_AdditionnalBorder + (posY + g_AdditionnalBorder) * mapWidth;

		const sint soilSurfaceZ = static_cast<sint>(std::floor(data.m_softFloorZMap[index]));
		sint posZ = soilSurfaceZ + 1;
		if (posZ < data.m_region.getLowerZ() || posZ > data.m_region.getUpperZ())
			continue;

		// Small flora follows the same per-column water-mode filter as big
		// flora: land species (onwater=no) on dry columns, water species
		// (onwater=surface|bed) on flooded columns.
		const bool flooded = isFloodedColumn(soilSurfaceZ, DynWater::WaterLevelVoxel);
		Voxel::BiomeType bt = data.m_biomeMap[index];
		const CEnvironmentDefinition* envDef = CMaterialLibrary::instance().getEnvironmentDef(bt);
		if (flooded)
		{
			const sint32 waterDepth = DynWater::WaterLevelVoxel - soilSurfaceZ;
			if (envDef->getWaterFloraDepthMin() > waterDepth || waterDepth > envDef->getWaterFloraDepthMax())
				continue;
		}
		const std::vector<CFloraEntry>& floraEntries = envDef->getSmallFlora();
		if (floraEntries.empty())
			continue;

		const CFloraEntry* floraEntry = pickFloraEntry(floraEntries, rand, flooded);
		if (floraEntry == nullptr)
			continue;

		if (floraEntry->FootprintRadius >= kFloraFootprintMinRadius &&
			!isFloraFootprintValid(data, mapWidth, posX, posY, floraEntry->FootprintRadius,
				flooded && floraEntry->rootsOnWaterSurface()))
			continue;
		if (!isFloraSpacingValid(posX, posY, floraEntry->FootprintRadius))
			continue;

		treeVoxel.setSheetId(floraEntry->SheetId);

		data.m_chunk.setVoxel(posX, posY, posZ - data.m_region.getLowerZ(), treeVoxel);

		data.m_hasObjects = true;
		placedFlora.push_back({ posX, posY, floraEntry->FootprintRadius });
	}
}

//////////////////////// Base terrain height functions

float CMapGen::baseTerrainLevel(float terrain_base, float terrain_higher, float steepness, float height_select)
{
	float base = 1 + terrain_base;
	float higher = 1 + terrain_higher;

	// Limit higher ground level to at least base
	if (higher < base)
		higher = base;

	// Steepness factor of cliffs
	float b = steepness;
	b = rangelim(b, 0.0, 1000.0);
	b = 5 * b * b * b * b * b * b * b;
	b = rangelim(b, 0.5, 1000.0);

	// Values 1.5...100 give quite horrible looking slopes
	if (b > 1.5 && b < 100.0)
		b = (b < 10.0) ? 1.5 : 100.0;

	float a_off = -0.20; // Offset to more low
	float a = 0.5 + b * (a_off + height_select);
	a = rangelim(a, 0.0, 1.0); // Limit

	return base * (1.0 - a) + higher * a;
}

NoiseSample CMapGen::baseTerrainLevel_derivatives(const NoiseSample& terrain_base, const NoiseSample& terrain_higher, const NoiseSample& steepness, float height_select)
{
	float base = 1 + terrain_base.value;
	float higher = 1 + terrain_higher.value;

	// Limit higher ground level to at least base
	if (higher < base)
		higher = base;

	// Steepness factor of cliffs
	float b = steepness.value;
	b = rangelim(b, 0.0, 1000.0);
	b = 5 * b * b * b * b * b * b * b;
	b = rangelim(b, 0.5, 1000.0);

	// Values 1.5...100 give quite horrible looking slopes
	if (b > 1.5 && b < 100.0)
		b = (b < 10.0) ? 1.5 : 100.0;

	float a_off = -0.20; // Offset to more low
	float a = 0.5 + b * (a_off + height_select);
	a = rangelim(a, 0.0, 1.0); // Limit

	NoiseSample res;
	res.value = base * (1.0 - a) + higher * a;
	res.derivative.x = 0.f;//???
	res.derivative.y = 0.f;//???
	res.derivative.z = 0.f;//???
	return res;
}

float CMapGen::baseTerrainLevelFromNoise(const CVectorI& p, const CMapgenParams* params)
{
	if (flags & CMapgenParams::Flat)
		return params->water_level;

	float terrain_base = NoisePerlin2DPosOffset(&params->np_terrain_base,
		p.x, 0.5, p.y, 0.5, params->seed);
	float terrain_higher = NoisePerlin2DPosOffset(&params->np_terrain_higher,
		p.x, 0.5, p.y, 0.5, params->seed);
	float steepness = NoisePerlin2DPosOffset(&params->np_steepness,
		p.x, 0.5, p.y, 0.5, params->seed);
	float height_select = NoisePerlin2DNoTxfmPosOffset(&params->np_height_select,
		p.x, 0.5, p.y, 0.5, params->seed);

	return baseTerrainLevel(terrain_base, terrain_higher,
		steepness, height_select);
}

NoiseSample CMapGen::baseTerrainLevelFromNoise_derivatives(const CVectorI& p, const CMapgenParams* params)
{
	if (flags & CMapgenParams::Flat)
	{
		NoiseSample res;
		res.value = params->water_level;
		res.derivative.x = 0.f;
		res.derivative.y = 0.f;
		res.derivative.z = 0.f;
		return res;
	}

	NoiseSample terrain_base = NoisePerlin2DPosOffset_derivatives(&params->np_terrain_base,
		p.x, 0.5, p.y, 0.5, params->seed);
	NoiseSample terrain_higher = NoisePerlin2DPosOffset_derivatives(&params->np_terrain_higher,
		p.x, 0.5, p.y, 0.5, params->seed);
	NoiseSample steepness = NoisePerlin2DPosOffset_derivatives(&params->np_steepness,
		p.x, 0.5, p.y, 0.5, params->seed);
	float height_select = NoisePerlin2DNoTxfmPosOffset(&params->np_height_select,
		p.x, 0.5, p.y, 0.5, params->seed);

	return baseTerrainLevel_derivatives(terrain_base, terrain_higher,
		steepness, height_select);
}

float CMapGen::getSoilAmount(const CVectorI& p, const CMapgenParams* params)
{
	if (flags & CMapgenParams::Flat)
		return 4.f;

	return NoisePerlin2DPosOffset(&params->np_soil,
		p.x, 0.5, p.y, 0.5, params->seed);
}

float g_caveAmountFactor = 100000.f;
void CMapGen::generateCaves(CBlockMakeData& data, sint max_stone_z)
{
	/*float cave_amount = NoisePerlin2D(np_cave, data.m_region.getLowerX(), data.m_region.getLowerZ(), seed);
	sint volume_nodes =
		(data.m_region.getUpperX() - data.m_region.getLowerX() + 1) *
		(data.m_region.getUpperY() - data.m_region.getLowerY() + 1) * 
		(data.m_region.getUpperZ() - data.m_region.getLowerZ() + 1);
	cave_amount = std::max(0.f, cave_amount);
	uint caves_count = cave_amount * volume_nodes / g_caveAmountFactor;
	uint bruises_count = 1;
	PseudoRandom ps(data.seed + 21343);
	PseudoRandom ps2(data.seed + 1032);

	if (ps.range(1, 6) == 1)
		bruises_count = ps.range(0, ps.range(0, 2));

// 	if (getBiome(v2s16(node_min.X, node_min.Z)) == BT_DESERT) {
// 		caves_count /= 3;
// 		bruises_count /= 3;
// 	}

	for (uint i = 0; i < caves_count + bruises_count; i++)
	{
		bool large_cave = (i >= caves_count);
		CCave cave(this, &ps, &ps2, large_cave);

		cave.makeCave(data, max_stone_z);
	}*/
}
