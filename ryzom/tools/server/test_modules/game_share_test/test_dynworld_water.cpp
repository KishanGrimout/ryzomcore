#include <gtest/gtest.h>

#include <cmath>
#include <string>
#include <vector>
#include <limits>
#include <algorithm>

#include "game_share/dynworld/mapgen/mapgen.h"
#include "game_share/dynworld/mapgen/mapgen_params.h"
#include "game_share/dynworld/marching_controller.h"
#include "game_share/dynworld/map.h"
#include "game_share/dynworld/dyn_global_retriever.h"
#include "game_share/dynworld/dyn_water_defs.h"

#include "nel/misc/config_file.h"

// Tests for the dyn world water system:
// - getWaterFillRange, the pure per-column flood rule (open air above the soil
//   surface up to the water level, never below it);
// - CMapGen::generateWater over a synthetic chunk (water only in open Air
//   cells, never in soil/Object cells, sector state untouched);
// - MarchingCubesController keeps Liquid out of terrain materials;
// - CDynGlobalRetriever::isWaterPosition resolves the column at the water
//   plane (deep water where the body z is the lakebed still answers true).
//
// Geometry conventions: 2 voxels per metre (TLoadingSector::VoxelSize == 0.5),
// the water plane is voxel z 0, world Z (0 + 0.5) * 0.5 = 0.25 m.

namespace {

	class CDummyPager : public TVolume::Pager
	{
	public:
		void pageIn(const TRegion &region, TVolume::Chunk *pChunk) override {}
		void pageOut(const TRegion &region, TVolume::Chunk *pChunk) override {}
	};

	Voxel airVoxel()
	{
		Voxel voxel;
		voxel.setType(Voxel::Air);
		return voxel;
	}

	Voxel rawVoxel()
	{
		Voxel voxel;
		voxel.setType(Voxel::Raw);
		voxel.setMaterial(1);
		voxel.setDensity(Voxel::MaxDensity);
		return voxel;
	}

	Voxel waterVoxel()
	{
		Voxel voxel;
		voxel.setType(Voxel::Liquid);
		voxel.setLiquidType(Voxel::Water);
		voxel.setDensity(0);
		return voxel;
	}

	Voxel objectVoxel()
	{
		Voxel voxel;
		voxel.setType(Voxel::Object);
		voxel.setSheetId(42);
		return voxel;
	}

	const sint32 Side = TLoadingSector::SideSizeInVoxels; // 64
	const uint Border = 5; // g_AdditionnalBorder used by the mapgen work maps
	const uint ExtendedSide = Side + 2 * Border; // 74

	// Friend of CMapGen (mapgen.h) used to drive the private water pass on a
	// synthetic chunk without going through the full terrain generation.
} // namespace

struct CMapGenTestAccess
{
	static void generateWater(CMapGen &gen, CBlockMakeData &data)
	{
		gen.generateWater(data);
	}

	// Terrain surface used by the water fill (floored soft floor), without
	// building a chunk: this is the same private noise entry point mapgen uses.
	static float terrainLevel(CMapGen &gen, const NLMISC::CVectorI &p, const CMapgenParams *params)
	{
		return gen.baseTerrainLevelFromNoise(p, params);
	}

	static void setFlags(CMapGen &gen, uint32 flags)
	{
		gen.flags = flags;
	}
};

namespace {

	// A synthetic chunk whose work maps are owned by the test. generateWater
	// only reads m_region / m_softFloorZMap and writes m_chunk.
	struct CWaterChunk
	{
		CDummyPager pager;
		TRegion region;
		TVolume::Chunk chunk;
		CBlockMakeData data;

		static sint32 index2D(sint32 x, sint32 y)
		{
			return (x + (sint32)Border) + (y + (sint32)Border) * (sint32)ExtendedSide;
		}

		CWaterChunk()
			: pager()
			, region()
			, chunk(PolyVox::Vector3DInt32(0, 0, -32), (uint16_t)Side, &pager)
			, data(region, chunk)
		{
			region.setLowerCorner(PolyVox::Vector3DInt32(0, 0, -32));
			region.setUpperCorner(PolyVox::Vector3DInt32(Side - 1, Side - 1, -32 + Side - 1));

			for (sint32 x = 0; x < Side; ++x)
				for (sint32 y = 0; y < Side; ++y)
					for (sint32 z = 0; z < Side; ++z)
						chunk.setVoxel(x, y, z, airVoxel());

			// Default column: dry land whose soil surface is above the plane.
			data.m_softFloorZMap.assign(ExtendedSide * ExtendedSide, 5.f);
			data.m_biomeMap.assign(ExtendedSide * ExtendedSide, 0);
		}

		void setSoilSurface(sint32 x, sint32 y, float surfaceZ)
		{
			data.m_softFloorZMap[index2D(x, y)] = surfaceZ;
		}

		// chunk-local z of a global voxel z (the chunk starts at z -32)
		sint32 localZ(sint32 globalZ) const
		{
			return globalZ - region.getLowerZ();
		}
	};

} // namespace

TEST(DynworldWater, FillRangeRule)
{
	sint32 first = 0, top = 0;

	// Column whose soil surface is above the plane: no water.
	EXPECT_FALSE(getWaterFillRange(5, 0, first, top));
	// Soil surface exactly at the plane (shoreline): no water.
	EXPECT_FALSE(getWaterFillRange(0, 0, first, top));
	// Submerged column: the open air column starts one voxel above the soil
	// surface and stops at the water level.
	ASSERT_TRUE(getWaterFillRange(-5, 0, first, top));
	EXPECT_EQ(first, -4);
	EXPECT_EQ(top, 0);
	// Higher configured level (kept rule-testable even though the world uses 0).
	ASSERT_TRUE(getWaterFillRange(-5, 3, first, top));
	EXPECT_EQ(first, -4);
	EXPECT_EQ(top, 3);
}

TEST(DynworldWater, GenerateWaterFillsOnlyOpenAirCells)
{
	CWaterChunk wc;

	// Basin column: soil below the plane, a solid soil cell just under the
	// open range, open air above.
	wc.setSoilSurface(10, 10, -5.f);
	wc.chunk.setVoxel(10, 10, wc.localZ(-5), rawVoxel());

	// Tree column: submerged soil plus an Object sitting at the plane; the
	// tree must survive the flood.
	wc.setSoilSurface(15, 15, -5.f);
	wc.chunk.setVoxel(15, 15, wc.localZ(0), objectVoxel());

	// Land column (default soil surface 5): stays dry.
	wc.data.m_isEmpty = false;
	wc.data.m_isFull = false;

	CMapGen gen;
	CMapGenTestAccess::generateWater(gen, wc.data);

	// Basin: global z -4..0 flooded, soil cell and air above untouched.
	for (sint32 z = -4; z <= 0; ++z)
	{
		const Voxel voxel = wc.chunk.getVoxel(10, 10, wc.localZ(z));
		EXPECT_EQ(voxel.getType(), Voxel::Liquid) << "z=" << z;
		EXPECT_EQ(voxel.getLiquidType(), Voxel::Water) << "z=" << z;
		EXPECT_EQ(voxel.getDensity(), 0u) << "z=" << z;
	}
	EXPECT_EQ(wc.chunk.getVoxel(10, 10, wc.localZ(-5)).getType(), Voxel::Raw);
	EXPECT_EQ(wc.chunk.getVoxel(10, 10, wc.localZ(1)).getType(), Voxel::Air);

	// Tree column: water around it, the Object cell is preserved.
	EXPECT_EQ(wc.chunk.getVoxel(15, 15, wc.localZ(-1)).getType(), Voxel::Liquid);
	EXPECT_EQ(wc.chunk.getVoxel(15, 15, wc.localZ(0)).getType(), Voxel::Object);

	// Land column: no Liquid anywhere.
	for (sint32 z = 0; z < Side; ++z)
		EXPECT_NE(wc.chunk.getVoxel(40, 40, z).getType(), Voxel::Liquid) << "z=" << z;

	// Water is transparent for extraction/paging state.
	EXPECT_FALSE(wc.data.m_isEmpty);
	EXPECT_FALSE(wc.data.m_isFull);

	// Idempotent: a second pass changes nothing.
	CMapGenTestAccess::generateWater(gen, wc.data);
	for (sint32 z = -4; z <= 0; ++z)
		EXPECT_EQ(wc.chunk.getVoxel(10, 10, wc.localZ(z)), waterVoxel()) << "z=" << z;
	EXPECT_EQ(wc.chunk.getVoxel(15, 15, wc.localZ(0)).getType(), Voxel::Object);
}

TEST(DynworldWater, ExtractionNeverUsesLiquidAsTerrainMaterial)
{
	MarchingCubesController controller(Voxel::MaxDensity / 2.f);

	// Liquid density 0 is empty for the level set.
	EXPECT_FLOAT_EQ(controller.convertToDensity(waterVoxel()), 0.f);

	// Whatever side the interpolation picks, a Liquid corner must never become
	// the triangle material; the solid Raw neighbour takes over.
	for (float interp = 0.f; interp <= 1.f; interp += 0.1f)
	{
		EXPECT_EQ(controller.blendMaterials(rawVoxel(), waterVoxel(), interp).getType(), Voxel::Raw);
		EXPECT_EQ(controller.blendMaterials(waterVoxel(), rawVoxel(), interp).getType(), Voxel::Raw);
		EXPECT_EQ(controller.blendMaterials(objectVoxel(), waterVoxel(), interp).getType(), Voxel::Object);

		// Liquid vs Air: no terrain material at all, never Liquid.
		EXPECT_EQ(controller.blendMaterials(waterVoxel(), airVoxel(), interp).getType(), Voxel::Air);
		EXPECT_EQ(controller.blendMaterials(airVoxel(), waterVoxel(), interp).getType(), Voxel::Air);
	}

	// Raw/Object behaviour is unchanged: Object counts as "no density" and the
	// Raw corner wins.
	EXPECT_EQ(controller.blendMaterials(rawVoxel(), objectVoxel(), 0.9f).getType(), Voxel::Raw);
	EXPECT_EQ(controller.blendMaterials(rawVoxel(), objectVoxel(), 0.1f).getType(), Voxel::Raw);
}

// The LOD downsampler keeps the highest "terrain sample" of a cube and gives
// it the averaged density. Raw is the only terrain sample: Liquid ranks above
// LastNoDensity and owns a density field, so it used to be kept there and came
// out of the extractor as a dense Liquid vertex, asserting in
// Voxel::getMaterial(). Guard the predicate itself.
TEST(DynworldWater, LiquidIsNeverATerrainSample)
{
	EXPECT_TRUE(MarchingCubesController::isTerrainSample(rawVoxel()));
	EXPECT_FALSE(MarchingCubesController::isTerrainSample(waterVoxel()));
	EXPECT_FALSE(MarchingCubesController::isTerrainSample(objectVoxel()));
	EXPECT_FALSE(MarchingCubesController::isTerrainSample(airVoxel()));
}

TEST(DynworldWater, IsWaterPositionTestsTheColumnAtTheWaterPlane)
{
	CDummyPager pager;
	CMapBase map;
	map.initMap(&pager, 64ull * 1024 * 1024);

	for (sint32 x = 0; x < Side; ++x)
		for (sint32 y = 0; y < Side; ++y)
			for (sint32 z = -16; z < Side; ++z)
				map.setVoxelAt(TVoxelPos(x, y, z), airVoxel());

	// Water column at voxel (5,5): lakebed deep below, water sample at the
	// plane. Land column at voxel (6,5): solid Raw at the plane.
	map.setVoxelAt(TVoxelPos(5, 5, -10), rawVoxel());
	map.setVoxelAt(TVoxelPos(5, 5, DynWater::WaterLevelVoxel), waterVoxel());
	map.setVoxelAt(TVoxelPos(6, 5, DynWater::WaterLevelVoxel), rawVoxel());

	CDynGlobalRetriever retriever(nullptr, &map);

	NLPACS::UGlobalPosition pos;
	pos.InstanceId = TLoadingSector::InvalidId;
	pos.LocalPosition.Surface = -1;

	// World position of voxel (5,5): floor(2.6 * 2) = 5. The query z is the
	// lakebed, i.e. below the plane and outside the water cell.
	pos.LocalPosition.Estimation = NLMISC::CVector(2.6f, 2.6f, -5.f);
	float waterHeight = -123.f;
	EXPECT_TRUE(retriever.isWaterPosition(pos, waterHeight));
	EXPECT_FLOAT_EQ(waterHeight, DynWater::planeWorldZ());
	EXPECT_FLOAT_EQ(waterHeight, 0.25f);

	// Shallow query z does not change the per-column answer.
	pos.LocalPosition.Estimation = NLMISC::CVector(2.6f, 2.6f, 0.1f);
	EXPECT_TRUE(retriever.isWaterPosition(pos, waterHeight));

	// Land column: false, height untouched.
	pos.LocalPosition.Estimation = NLMISC::CVector(3.1f, 2.6f, -5.f);
	waterHeight = -123.f;
	EXPECT_FALSE(retriever.isWaterPosition(pos, waterHeight));
	EXPECT_FLOAT_EQ(waterHeight, -123.f);

	// Column with no water sample (dry air above a deep surface): false.
	pos.LocalPosition.Estimation = NLMISC::CVector(4.6f, 2.6f, -5.f);
	EXPECT_FALSE(retriever.isWaterPosition(pos, waterHeight));
}

// The rendered surface and the swim query are worth nothing if no shipped
// environment ever dips below the plane, so keep the actual terrain field
// honest: sample the same noise entry point the mapgen uses, with the real
// environment configs, around the dev shard spawn area. Guards both "water is
// unreachable" (plane too low) and "the ocean swallows the world" (plane too
// high). The recorded range is documented in docs/DynWater.md.
TEST(DynworldWater, ShippedEnvironmentsDipsBelowTheWaterPlane)
{
#ifdef RYZOM_ENVIRONMENTS_DIR
	const char *const envFiles[] =
	{
		"desert.cfg", "forest.cfg", "jungle.cfg", "lakes.cfg", "prime_roots.cfg"
	};

	// Spawn neighbourhood of the dev shard (global positions are ~20.7 km,
	// -34.1 km): 8 km square, 32 m steps => 8 noise cells per axis.
	const sint32 centerX = 20700;
	const sint32 centerY = -34100;
	const sint32 half = 4000;
	const sint32 step = 32;

	const sint32 waterLevel = DynWater::WaterLevelVoxel;

	for (const char *envFile : envFiles)
	{
		NLMISC::CConfigFile config;
		config.load(std::string(RYZOM_ENVIRONMENTS_DIR) + "/" + envFile);

		CMapgenParams params;
		params.load(config);

		CMapGen gen;
		CMapGenTestAccess::setFlags(gen, params.flags);

		float minZ = std::numeric_limits<float>::max();
		float maxZ = -std::numeric_limits<float>::max();
		sint32 total = 0;
		sint32 below = 0;

		for (sint32 x = centerX - half; x <= centerX + half; x += step)
		{
			for (sint32 y = centerY - half; y <= centerY + half; y += step)
			{
				const float z = CMapGenTestAccess::terrainLevel(
					gen, NLMISC::CVectorI(x, y, 0), &params);
				minZ = std::min(minZ, z);
				maxZ = std::max(maxZ, z);
				++total;
				if (z < (float)waterLevel)
					++below;
			}
		}

		const float belowFraction = total > 0 ? (float)below / (float)total : 0.f;
		const std::string label = std::string("DynworldWater.") + envFile;
		RecordProperty(label + ".min_z", (double)minZ);
		RecordProperty(label + ".max_z", (double)maxZ);
		RecordProperty(label + ".below_fraction", (double)belowFraction);

		// Water must exist near the spawn (the desert ponds are sparse: ~0.4%
		// of the sampled area) and be deep enough to swim somewhere (soil
		// surface at least 2 voxels under the plane).
		EXPECT_GT(belowFraction, 0.002f) << envFile << ": z range [" << minZ
			<< ", " << maxZ << "] voxels, " << (belowFraction * 100.f) << "% below";
		EXPECT_LE(minZ, (float)waterLevel - 2.f) << envFile
			<< ": shallowest submerged soil surface " << minZ << " voxels";
	}

#else
	GTEST_SKIP() << "RYZOM_ENVIRONMENTS_DIR is not defined";
#endif
}
