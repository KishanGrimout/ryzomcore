#include <gtest/gtest.h>

#include <cmath>
#include <string>
#include <vector>
#include <limits>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>

#include "game_share/dynworld/mapgen/mapgen.h"
#include "game_share/dynworld/mapgen/mapgen_params.h"
#include "game_share/dynworld/marching_controller.h"
#include "game_share/dynworld/map.h"
#include "game_share/dynworld/material_library.h"
#include "game_share/dynworld/dyn_global_retriever.h"
#include "game_share/dynworld/dyn_water_defs.h"

#include "nel/misc/config_file.h"

// Tests for the dyn world water system:
// - getWaterFillRange, the pure per-column flood rule (open air above the soil
//   surface up to the water level, never below it);
// - CMapGen::generateWater over a synthetic chunk (water only in open Air
//   cells, never in soil/Object cells, sector state untouched);
// - CMapGen::generateTrees over a synthetic chunk (unified flora lists
//   filtered by onwater mode: flooded columns plant onwater=surface|bed
//   entries, dry columns plant onwater=no entries);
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

	static void generateTrees(CMapGen &gen, CBlockMakeData &data)
	{
		gen.generateTrees(data);
	}

	static bool isFloraFootprintValid(CMapGen &gen, const CBlockMakeData &data, uint mapWidth, sint posX, sint posY, float footprintRadius, bool onWaterSurface = false)
	{
		return gen.isFloraFootprintValid(data, mapWidth, posX, posY, footprintRadius, onWaterSurface);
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

		void setBiome(sint32 x, sint32 y, Voxel::BiomeType biome)
		{
			data.m_biomeMap[index2D(x, y)] = biome;
		}

		// chunk-local z of a global voxel z (the chunk starts at z -32)
		sint32 localZ(sint32 globalZ) const
		{
			return globalZ - region.getLowerZ();
		}
	};

	// Synthetic material library for the unified flora rule: environment id 0
	// carries both land and water species in BigFlora/SmallFlora, id 1 carries
	// only land species. The generated cfg uses absolute paths so the
	// environment files resolve without CPath being initialized. Built once
	// per test run.
	struct CFloraEnvironmentLibrary
	{
		std::filesystem::path Dir;

		std::string writeCfg(const char* fileName, const std::string& content) const
		{
			const std::filesystem::path path = Dir / fileName;
			std::ofstream file(path);
			file << content;
			file.close();
			return path.generic_string();
		}

		CFloraEnvironmentLibrary()
		{
			Dir = std::filesystem::temp_directory_path()
				/ ("ryzom_underwater_flora_"
					+ std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
			std::filesystem::create_directories(Dir);

			const std::string withWaterFlora = writeCfg("env_with_water_flora.cfg",
				"Name = \"Flora Test Water\";\n"
				"Id = 0;\n"
				"DefaultSoil = \"SawDust\";\n"
				"Seed = 1;\n"
				"WaterLevel = 0;\n"
				"BigFlora = { \"9001\", \"9002\", \"7001 onwater=bed\", \"7002 onwater=bed\" };\n"
				"SmallFlora = { \"8001\", \"8101 onwater=surface\" };\n");

			const std::string withoutWaterFlora = writeCfg("env_without_water_flora.cfg",
				"Name = \"Flora Test Land\";\n"
				"Id = 1;\n"
				"DefaultSoil = \"SawDust\";\n"
				"Seed = 1;\n"
				"WaterLevel = 0;\n"
				"BigFlora = { 9101 };\n"
				"SmallFlora = { 8102 };\n");

			// Third environment: weighted species pick + water depth gate
			// (docs/DYNWORLD_FLORA_PARAMS_PLAN.md D3/D8).
			const std::string weighted = writeCfg("env_weighted_flora.cfg",
				"Name = \"Flora Test Weighted\";\n"
				"Id = 2;\n"
				"DefaultSoil = \"SawDust\";\n"
				"Seed = 1;\n"
				"WaterLevel = 0;\n"
				"BigFlora = { \"9001 w=0.01\", \"9002\", \"7001 onwater=surface\", \"7002 onwater=bed\" };\n"
				"SmallFlora = { };\n"
				"WaterFloraDepth = { 3, 10 };\n");

			// Fourth environment: weights large enough that the scaled total
			// exceeds PseudoRandom::next()'s 0..32767 range (the forest cfg
			// pattern). The pick must still span the whole list instead of
			// capping at the first entry.
			const std::string heavyWeighted = writeCfg("env_heavy_weighted_flora.cfg",
				"Name = \"Flora Test Heavy Weighted\";\n"
				"Id = 3;\n"
				"DefaultSoil = \"SawDust\";\n"
				"Seed = 1;\n"
				"WaterLevel = 0;\n"
				"BigFlora = { \"9001 w=102\", \"9002 w=461\" };\n"
				"SmallFlora = { };\n");

			// Fifth environment: per-species footprint/slope check (D7/P6).
			// BigFlora has a radius that stays inside the synthetic work-map
			// border (5 voxels) for every candidate in the chunk.
			const std::string footprint = writeCfg("env_footprint_flora.cfg",
				"Name = \"Flora Test Footprint\";\n"
				"Id = 4;\n"
				"DefaultSoil = \"SawDust\";\n"
				"Seed = 1;\n"
				"WaterLevel = 0;\n"
				"BigFlora = { \"9001 footprint=2\" };\n"
				"SmallFlora = { \"8001 footprint=2\" };\n");

			// Sixth environment: surface water plant whose footprint check
			// runs against the water level, ignoring submerged bed slope.
			const std::string surfaceFootprint = writeCfg("env_surface_footprint_flora.cfg",
				"Name = \"Flora Test Surface Footprint\";\n"
				"Id = 5;\n"
				"DefaultSoil = \"SawDust\";\n"
				"Seed = 1;\n"
				"WaterLevel = 0;\n"
				"BigFlora = { \"9001\", \"7001 onwater=surface footprint=2\" };\n"
				"SmallFlora = { };\n");

			const std::string library = writeCfg("material_library.cfg",
				"Environments = { \"" + withWaterFlora + "\", \"" + withoutWaterFlora + "\", \"" + weighted + "\", \"" + heavyWeighted + "\", \"" + footprint + "\", \"" + surfaceFootprint + "\" };\n");

			CMaterialLibrary::instance().initialize(library.c_str());
		}

		~CFloraEnvironmentLibrary()
		{
			std::error_code ec;
			std::filesystem::remove_all(Dir, ec);
		}
	};

	CMaterialLibrary& floraEnvironmentLibrary()
	{
		static CFloraEnvironmentLibrary library;
		return CMaterialLibrary::instance();
	}

	// Scoped override of an environment's density ranges (the cfg-parsed
	// defaults), so a test can request an exact candidate count instead of a
	// noise-driven one (docs/DYNWORLD_FLORA_PARAMS_PLAN.md D2).
	struct CFloraDensityOverride
	{
		float OldBigMin, OldBigMax, OldSmallMin, OldSmallMax;

		CFloraDensityOverride(const CEnvironmentDefinition* envDef, float bigDensity, float smallDensity)
			: OldBigMin(0.f), OldBigMax(0.f), OldSmallMin(0.f), OldSmallMax(0.f)
			, envDef(const_cast<CEnvironmentDefinition*>(envDef))
		{
			this->envDef->getBigFloraDensityRange(OldBigMin, OldBigMax);
			this->envDef->getSmallFloraDensityRange(OldSmallMin, OldSmallMax);
			this->envDef->setFloraDensityRanges(bigDensity, bigDensity, smallDensity, smallDensity);
		}

		~CFloraDensityOverride()
		{
			envDef->setFloraDensityRanges(OldBigMin, OldBigMax, OldSmallMin, OldSmallMax);
		}

		CEnvironmentDefinition* envDef;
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

	// isFloodedColumn is the same rule, wrapped for the flora placement pass.
	EXPECT_FALSE(isFloodedColumn(5, 0));
	EXPECT_FALSE(isFloodedColumn(0, 0));
	EXPECT_TRUE(isFloodedColumn(-5, 0));
	EXPECT_TRUE(isFloodedColumn(-5, 3));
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

// Flooded placement rule (docs/DynWater.md): a flooded column plants the
// onwater=surface|bed species of the unified BigFlora list, dry columns keep
// the onwater=no land species.
TEST(DynworldWater, GenerateTreesPlantsWaterFloraOnFloodedColumns)
{
	CMaterialLibrary& library = floraEnvironmentLibrary();
	const CEnvironmentDefinition* envDef = library.getEnvironmentDef(0u);
	ASSERT_NE(envDef, nullptr);
	std::vector<uint32> waterIds, landIds;
	for (const CFloraEntry& entry : envDef->getBigFlora())
		(entry.isWater() ? waterIds : landIds).push_back(entry.SheetId);
	ASSERT_EQ(waterIds.size(), 2u);
	ASSERT_EQ(landIds.size(), 2u);

	CWaterChunk wc;
	wc.data.m_isEmpty = false;
	wc.data.m_isFull = false;

	// Left half is a lakebed (5 voxels under the plane), right half dry land.
	const sint32 floodedCount = (sint32)Side / 2;
	for (sint32 x = 0; x < (sint32)Side; ++x)
		for (sint32 y = 0; y < (sint32)Side; ++y)
		{
			wc.setSoilSurface(x, y, x < floodedCount ? -5.f : 5.f);
			wc.setBiome(x, y, 0);
		}

	{
		// 200 candidates: both halves are hit, small flora off so only the
		// big-flora rule is exercised.
		CFloraDensityOverride density(envDef, 200.f, 0.f);
		CMapGen gen;
		CMapGenTestAccess::generateTrees(gen, wc.data);
	}

	uint waterPlanted = 0, landPlanted = 0;
	for (sint32 x = 0; x < (sint32)Side; ++x)
		for (sint32 y = 0; y < (sint32)Side; ++y)
		{
			const bool flooded = x < floodedCount;
			const sint32 posZ = (flooded ? -5 : 5) + 1;
			const Voxel voxel = wc.chunk.getVoxel(x, y, wc.localZ(posZ));
			if (voxel.getType() != Voxel::Object)
				continue;

			const uint32 sheetId = voxel.getSheetId();
			const std::vector<uint32>& expected = flooded ? waterIds : landIds;
			EXPECT_NE(std::find(expected.begin(), expected.end(), sheetId), expected.end())
				<< (flooded ? "flooded" : "dry") << " column (" << x << "," << y
				<< ") carries sheet id " << sheetId;
			if (flooded)
				++waterPlanted;
			else
				++landPlanted;
		}

	EXPECT_GT(waterPlanted, 0u);
	EXPECT_GT(landPlanted, 0u);
	EXPECT_TRUE(wc.data.m_hasObjects);
}

// An environment without water species plants nothing on flooded columns
// (big or small); its dry columns keep the land lists.
TEST(DynworldWater, GenerateTreesSkipsFloodedColumnsWithoutWaterFlora)
{
	CMaterialLibrary& library = floraEnvironmentLibrary();
	const CEnvironmentDefinition* envDef = library.getEnvironmentDef(1u);
	ASSERT_NE(envDef, nullptr);
	for (const CFloraEntry& entry : envDef->getBigFlora())
		EXPECT_EQ(entry.WaterMode, EFloraWaterMode::None);
	for (const CFloraEntry& entry : envDef->getSmallFlora())
		EXPECT_EQ(entry.WaterMode, EFloraWaterMode::None);
	ASSERT_EQ(envDef->getBigFloraSheetIds().size(), 1u);
	ASSERT_EQ(envDef->getSmallFloraSheetIds().size(), 1u);
	const uint32 bigLandSheetId = envDef->getBigFloraSheetIds()[0];
	const uint32 smallLandSheetId = envDef->getSmallFloraSheetIds()[0];

	CWaterChunk wc;
	wc.data.m_isEmpty = false;
	wc.data.m_isFull = false;

	const sint32 floodedCount = (sint32)Side / 2;
	for (sint32 x = 0; x < (sint32)Side; ++x)
		for (sint32 y = 0; y < (sint32)Side; ++y)
		{
			wc.setSoilSurface(x, y, x < floodedCount ? -5.f : 5.f);
			wc.setBiome(x, y, 1);
		}

	{
		CFloraDensityOverride density(envDef, 200.f, 200.f);
		CMapGen gen;
		CMapGenTestAccess::generateTrees(gen, wc.data);
	}

	uint bigPlanted = 0, smallPlanted = 0;
	for (sint32 x = 0; x < (sint32)Side; ++x)
		for (sint32 y = 0; y < (sint32)Side; ++y)
		{
			const bool flooded = x < floodedCount;
			const sint32 posZ = (flooded ? -5 : 5) + 1;
			const Voxel voxel = wc.chunk.getVoxel(x, y, wc.localZ(posZ));
			if (flooded)
			{
				EXPECT_NE(voxel.getType(), Voxel::Object)
					<< "flooded column (" << x << "," << y << ") planted land flora";
			}
			else if (voxel.getType() == Voxel::Object)
			{
				ASSERT_TRUE(voxel.getSheetId() == bigLandSheetId || voxel.getSheetId() == smallLandSheetId);
				if (voxel.getSheetId() == bigLandSheetId)
					++bigPlanted;
				else
					++smallPlanted;
			}
		}

	EXPECT_GT(bigPlanted, 0u);
	EXPECT_GT(smallPlanted, 0u);
}

// Small flora follows the same unified-list rule: flooded columns plant the
// onwater=surface small entry, dry columns plant the onwater=no small entry.
TEST(DynworldWater, GenerateTreesFiltersSmallFloraByWaterMode)
{
	CMaterialLibrary& library = floraEnvironmentLibrary();
	const CEnvironmentDefinition* envDef = library.getEnvironmentDef(0u);
	ASSERT_NE(envDef, nullptr);
	std::vector<uint32> waterSmallIds, landSmallIds;
	for (const CFloraEntry& entry : envDef->getSmallFlora())
		(entry.isWater() ? waterSmallIds : landSmallIds).push_back(entry.SheetId);
	ASSERT_EQ(waterSmallIds.size(), 1u);
	ASSERT_EQ(landSmallIds.size(), 1u);
	const uint32 smallWaterId = waterSmallIds[0];
	const uint32 smallLandId = landSmallIds[0];

	CWaterChunk wc;
	wc.data.m_isEmpty = false;
	wc.data.m_isFull = false;

	const sint32 floodedCount = (sint32)Side / 2;
	for (sint32 x = 0; x < (sint32)Side; ++x)
		for (sint32 y = 0; y < (sint32)Side; ++y)
		{
			wc.setSoilSurface(x, y, x < floodedCount ? -5.f : 5.f);
			wc.setBiome(x, y, 0);
		}

	{
		// Big flora off, small flora only: isolates the small-flora rule.
		CFloraDensityOverride density(envDef, 0.f, 200.f);
		CMapGen gen;
		CMapGenTestAccess::generateTrees(gen, wc.data);
	}

	uint floodedPlanted = 0, dryPlanted = 0;
	for (sint32 x = 0; x < (sint32)Side; ++x)
		for (sint32 y = 0; y < (sint32)Side; ++y)
		{
			const bool flooded = x < floodedCount;
			const sint32 posZ = (flooded ? -5 : 5) + 1;
			const Voxel voxel = wc.chunk.getVoxel(x, y, wc.localZ(posZ));
			if (voxel.getType() != Voxel::Object)
				continue;
			if (flooded)
			{
				EXPECT_EQ(voxel.getSheetId(), smallWaterId)
					<< "flooded column (" << x << "," << y << ") wrong small species";
				++floodedPlanted;
			}
			else
			{
				EXPECT_EQ(voxel.getSheetId(), smallLandId)
					<< "dry column (" << x << "," << y << ") wrong small species";
				++dryPlanted;
			}
		}

	EXPECT_GT(floodedPlanted, 0u);
	EXPECT_GT(dryPlanted, 0u);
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

	// Shallow query z (below the plane) does not change the per-column answer.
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

	// A flooded column IS water for a body within the water-entry drop above
	// the plane (stepping/jumping off a bank into the water).
	pos.LocalPosition.Estimation = NLMISC::CVector(2.6f, 2.6f, DynWater::planeWorldZ());
	EXPECT_TRUE(retriever.isWaterPosition(pos, waterHeight));
	pos.LocalPosition.Estimation = NLMISC::CVector(2.6f, 2.6f,
		DynWater::planeWorldZ() + DynWater::surfaceEntryDropWorldZ());
	EXPECT_TRUE(retriever.isWaterPosition(pos, waterHeight));

	// ... but NOT for a body standing well above it (the rim of a cliff, an
	// overhang, a bridge): answering "water" there snapped the body down onto
	// the surface and trapped it in the hole.
	pos.LocalPosition.Estimation = NLMISC::CVector(2.6f, 2.6f,
		DynWater::planeWorldZ() + DynWater::surfaceEntryDropWorldZ() + 0.01f);
	EXPECT_FALSE(retriever.isWaterPosition(pos, waterHeight));
	pos.LocalPosition.Estimation = NLMISC::CVector(2.6f, 2.6f, 5.f);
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

// Weighted species pick (docs/DYNWORLD_FLORA_PARAMS_PLAN.md D3): an entry
// with w=0.01 is picked far less often than a default-weight sibling; both
// stay within the list.
TEST(DynworldWater, GenerateTreesRespectsWeightedSpeciesPick)
{
	CMaterialLibrary& library = floraEnvironmentLibrary();
	const CEnvironmentDefinition* envDef = library.getEnvironmentDef(2u);
	ASSERT_NE(envDef, nullptr);
	ASSERT_EQ(envDef->getBigFlora().size(), 4u); // 2 land + 2 water entries

	CWaterChunk wc;
	wc.data.m_isEmpty = false;
	wc.data.m_isFull = false;

	for (sint32 x = 0; x < (sint32)Side; ++x)
		for (sint32 y = 0; y < (sint32)Side; ++y)
		{
			wc.setSoilSurface(x, y, 5.f);
			wc.setBiome(x, y, 2);
		}

	{
		CFloraDensityOverride density(envDef, 200.f, 0.f);
		CMapGen gen;
		CMapGenTestAccess::generateTrees(gen, wc.data);
	}

	uint rareCount = 0, commonCount = 0;
	for (sint32 x = 0; x < (sint32)Side; ++x)
		for (sint32 y = 0; y < (sint32)Side; ++y)
		{
			const Voxel voxel = wc.chunk.getVoxel(x, y, wc.localZ(6));
			if (voxel.getType() != Voxel::Object)
				continue;
			const uint32 sheetId = voxel.getSheetId();
			ASSERT_TRUE(sheetId == 9001u || sheetId == 9002u) << "unexpected sheet id " << sheetId;
			if (sheetId == 9001u)
				++rareCount;
			else
				++commonCount;
		}

	EXPECT_GT(commonCount, 100u);
	EXPECT_LT(rareCount, commonCount);
}

// Regression for the weighted-pick roll cap: with cfg weights scaled by 1024
// (the shipped forest style, e.g. w=102 and w=461), totalWeight exceeds the
// 0..32767 range of PseudoRandom::next(). A modulo roll over that range could
// only land in the first entry's weight, so every plant was entry 0. The pick
// must spread across the whole list proportionally to the weights.
TEST(DynworldWater, GenerateTreesWeightedPickSpansLargeWeights)
{
	CMaterialLibrary& library = floraEnvironmentLibrary();
	const CEnvironmentDefinition* envDef = library.getEnvironmentDef(3u);
	ASSERT_NE(envDef, nullptr);
	ASSERT_EQ(envDef->getBigFloraSheetIds().size(), 2u);

	CWaterChunk wc;
	wc.data.m_isEmpty = false;
	wc.data.m_isFull = false;

	for (sint32 x = 0; x < (sint32)Side; ++x)
		for (sint32 y = 0; y < (sint32)Side; ++y)
		{
			wc.setSoilSurface(x, y, 5.f);
			wc.setBiome(x, y, 3);
		}

	{
		CFloraDensityOverride density(envDef, 400.f, 0.f);
		CMapGen gen;
		CMapGenTestAccess::generateTrees(gen, wc.data);
	}

	uint32 firstCount = 0, secondCount = 0;
	for (sint32 x = 0; x < (sint32)Side; ++x)
		for (sint32 y = 0; y < (sint32)Side; ++y)
		{
			const Voxel voxel = wc.chunk.getVoxel(x, y, wc.localZ(6));
			if (voxel.getType() != Voxel::Object)
				continue;
			const uint32 sheetId = voxel.getSheetId();
			ASSERT_TRUE(sheetId == 9001u || sheetId == 9002u) << "unexpected sheet id " << sheetId;
			if (sheetId == 9001u)
				++firstCount;
			else
				++secondCount;
		}

	EXPECT_GT(firstCount, 0u);
	EXPECT_GT(secondCount, firstCount); // w=461 vs w=102
}

// Water flora depth gate (D8): only columns whose water depth
// (waterLevelVoxel - soilSurfaceZ) is inside [Min, Max] plant; the level is
// always the shared DynWater definition.
TEST(DynworldWater, GenerateTreesRespectsWaterFloraDepthGate)
{
	CMaterialLibrary& library = floraEnvironmentLibrary();
	const CEnvironmentDefinition* envDef = library.getEnvironmentDef(2u);
	ASSERT_NE(envDef, nullptr);
	ASSERT_EQ(envDef->getWaterFloraDepthMin(), 3);
	ASSERT_EQ(envDef->getWaterFloraDepthMax(), 10);
	std::vector<uint32> waterIds;
	for (const CFloraEntry& entry : envDef->getBigFlora())
		if (entry.matchesColumn(true))
			waterIds.push_back(entry.SheetId);
	ASSERT_EQ(waterIds.size(), 2u);

	CWaterChunk wc;
	wc.data.m_isEmpty = false;
	wc.data.m_isFull = false;

	const sint32 shallowEnd = (sint32)Side / 3;   // soil -5: depth 5, planted
	const sint32 deepEnd = 2 * (sint32)Side / 3;  // soil -1: depth 1, gate skips
	                                              // soil -20: depth 20, gate skips
	for (sint32 x = 0; x < (sint32)Side; ++x)
		for (sint32 y = 0; y < (sint32)Side; ++y)
		{
			const float soil = x < shallowEnd ? -5.f : (x < deepEnd ? -1.f : -20.f);
			wc.setSoilSurface(x, y, soil);
			wc.setBiome(x, y, 2);
		}

	{
		CFloraDensityOverride density(envDef, 300.f, 0.f);
		CMapGen gen;
		CMapGenTestAccess::generateTrees(gen, wc.data);
	}

	uint planted = 0;
	for (sint32 x = 0; x < (sint32)Side; ++x)
		for (sint32 y = 0; y < (sint32)Side; ++y)
		{
			const sint32 soil = x < shallowEnd ? -5 : (x < deepEnd ? -1 : -20);
			const Voxel voxel = wc.chunk.getVoxel(x, y, wc.localZ(soil + 1));
			if (voxel.getType() != Voxel::Object)
				continue;
			// Only the in-range band may carry water flora.
			ASSERT_LT(x, shallowEnd) << "out-of-range depth column (" << x << "," << y << ") planted";
			EXPECT_NE(std::find(waterIds.begin(), waterIds.end(), voxel.getSheetId()), waterIds.end())
				<< "unexpected sheet id " << voxel.getSheetId();
			++planted;
		}

	EXPECT_GT(planted, 0u);
}

// Footprint / slope-aware placement (D7/P6): the helper samples 4 ground
// points on the species' footprint ring against the candidate column's
// soft-floor height, rejecting when a sample differs by more than the legacy
// 0.8 m = 1.6 voxel tolerance or has no ground. A radius of 0 disables it,
// and radii below 1 voxel skip the ring check entirely (P6 follow-up: tiny
// footprints have no meaningful circle and would only waste map samples).
TEST(DynworldWater, FloraFootprintCheckHonorsSlopeToleranceAndMissingGround)
{
	CMapGen gen;
	CWaterChunk wc;

	const uint mapWidth = ExtendedSide;
	// Flat terrain: any footprint passes, and radius 0 always passes.
	EXPECT_TRUE(CMapGenTestAccess::isFloraFootprintValid(gen, wc.data, mapWidth, 20, 20, 0.f));
	EXPECT_TRUE(CMapGenTestAccess::isFloraFootprintValid(gen, wc.data, mapWidth, 20, 20, 2.5f));

	// A single raised column on the east ring sample (angle 0 at x+2):
	// 1 voxel difference is within tolerance, 3 voxels exceed the 1.6 voxel
	// legacy 0.8 m threshold.
	wc.setSoilSurface(22, 20, 6.f);
	EXPECT_TRUE(CMapGenTestAccess::isFloraFootprintValid(gen, wc.data, mapWidth, 20, 20, 2.f));

	// 1.5 voxels is still inside the 1.6 voxel tolerance; 2.5 exceeds it.
	wc.setSoilSurface(22, 20, 6.5f);
	EXPECT_TRUE(CMapGenTestAccess::isFloraFootprintValid(gen, wc.data, mapWidth, 20, 20, 2.f));
	wc.setSoilSurface(22, 20, 7.5f);
	EXPECT_FALSE(CMapGenTestAccess::isFloraFootprintValid(gen, wc.data, mapWidth, 20, 20, 2.f));

	wc.setSoilSurface(22, 20, 8.f);
	EXPECT_FALSE(CMapGenTestAccess::isFloraFootprintValid(gen, wc.data, mapWidth, 20, 20, 2.f));
	// Radius 0 remains disabled even next to a cliff.
	EXPECT_TRUE(CMapGenTestAccess::isFloraFootprintValid(gen, wc.data, mapWidth, 20, 20, 0.f));

	// Missing ground (non-finite soft-floor sample) or a missing candidate
	// column rejects the placement.
	wc.setSoilSurface(22, 20, 5.f);
	wc.setSoilSurface(22, 20, std::numeric_limits<float>::quiet_NaN());
	EXPECT_FALSE(CMapGenTestAccess::isFloraFootprintValid(gen, wc.data, mapWidth, 20, 20, 2.f));
	wc.setSoilSurface(22, 20, 5.f);
	wc.setSoilSurface(20, 20, std::numeric_limits<float>::quiet_NaN());
	EXPECT_FALSE(CMapGenTestAccess::isFloraFootprintValid(gen, wc.data, mapWidth, 20, 20, 2.f));
	EXPECT_TRUE(CMapGenTestAccess::isFloraFootprintValid(gen, wc.data, mapWidth, 20, 20, 0.f));

	// Sub-voxel radii (< 1) skip the ring/candidate check entirely: even a
	// non-finite candidate column passes, while radius 1 (the threshold)
	// runs the check again and rejects.
	EXPECT_TRUE(CMapGenTestAccess::isFloraFootprintValid(gen, wc.data, mapWidth, 20, 20, 0.5f));
	EXPECT_TRUE(CMapGenTestAccess::isFloraFootprintValid(gen, wc.data, mapWidth, 20, 20, 0.99f));
	EXPECT_FALSE(CMapGenTestAccess::isFloraFootprintValid(gen, wc.data, mapWidth, 20, 20, 1.f));

	// Surface water plants: footprint is checked at the water level (0),
	// ignoring bed height/slope below 0. A steep submerged bed passes in
	// surface mode while the same bed still fails the land/bed check.
	CWaterChunk wcSurface;
	wcSurface.data.m_softFloorZMap.assign(ExtendedSide * ExtendedSide, -5.f);
	wcSurface.setSoilSurface(20, 20, -5.f);
	wcSurface.setSoilSurface(22, 20, -12.f);
	EXPECT_FALSE(CMapGenTestAccess::isFloraFootprintValid(gen, wcSurface.data, mapWidth, 20, 20, 2.f, false));
	EXPECT_TRUE(CMapGenTestAccess::isFloraFootprintValid(gen, wcSurface.data, mapWidth, 20, 20, 2.f, true));

	// Terrain rising above the plane is still compared to the 1.6 voxel
	// tolerance: 1.5 voxels passes, 2.5 rejects.
	wcSurface.setSoilSurface(22, 20, 1.5f);
	EXPECT_TRUE(CMapGenTestAccess::isFloraFootprintValid(gen, wcSurface.data, mapWidth, 20, 20, 2.f, true));
	wcSurface.setSoilSurface(22, 20, 2.5f);
	EXPECT_FALSE(CMapGenTestAccess::isFloraFootprintValid(gen, wcSurface.data, mapWidth, 20, 20, 2.f, true));

	// Missing ground still rejects a surface hypothesis.
	wcSurface.setSoilSurface(22, 20, std::numeric_limits<float>::quiet_NaN());
	EXPECT_FALSE(CMapGenTestAccess::isFloraFootprintValid(gen, wcSurface.data, mapWidth, 20, 20, 2.f, true));
}

// The check is wired into generateTrees for both big and small flora: flat
// terrain plants the footprint attr species, checkerboard cliffs reject every
// candidate without changing the RNG draw count.
TEST(DynworldWater, GenerateTreesRejectsSlopedFootprints)
{
	CMaterialLibrary& library = floraEnvironmentLibrary();
	const CEnvironmentDefinition* envDef = library.getEnvironmentDef(4u);
	ASSERT_NE(envDef, nullptr);
	ASSERT_EQ(envDef->getBigFlora().size(), 1u);
	ASSERT_FLOAT_EQ(envDef->getBigFlora()[0].FootprintRadius, 2.f);

	// Flat ground: the footprint check passes and the species is planted.
	{
		CWaterChunk wc;
		wc.data.m_isEmpty = false;
		wc.data.m_isFull = false;
		for (sint32 x = 0; x < (sint32)Side; ++x)
			for (sint32 y = 0; y < (sint32)Side; ++y)
			{
				wc.setSoilSurface(x, y, 5.f);
				wc.setBiome(x, y, 4);
			}
		CFloraDensityOverride density(envDef, 200.f, 0.f);
		CMapGen gen;
		CMapGenTestAccess::generateTrees(gen, wc.data);

		uint planted = 0;
		for (sint32 x = 0; x < (sint32)Side; ++x)
			for (sint32 y = 0; y < (sint32)Side; ++y)
				if (wc.chunk.getVoxel(x, y, wc.localZ(6)).getType() == Voxel::Object)
					++planted;
		EXPECT_GT(planted, 0u);
	}

	// Cliffs repeating every 3 columns (0 / 10 voxels): the cardinal ring
	// samples (offset +-2) of every candidate always hit the other height, a
	// step far above the 1.6 voxel tolerance, so every candidate is rejected.
	// (A 2-column checkerboard would align with the radius-2 cardinal offsets
	// and hide the step from the 4-sample ring.)
	{
		CWaterChunk wc;
		wc.data.m_isEmpty = false;
		wc.data.m_isFull = false;
		for (sint32 x = 0; x < (sint32)Side; ++x)
			for (sint32 y = 0; y < (sint32)Side; ++y)
			{
				wc.setSoilSurface(x, y, (x % 3 == 0) ? 0.f : 10.f);
				wc.setBiome(x, y, 4);
			}
		CFloraDensityOverride density(envDef, 200.f, 0.f);
		CMapGen gen;
		CMapGenTestAccess::generateTrees(gen, wc.data);

		uint planted = 0;
		for (sint32 x = 0; x < (sint32)Side; ++x)
			for (sint32 y = 0; y < (sint32)Side; ++y)
			{
				if (wc.chunk.getVoxel(x, y, wc.localZ(1)).getType() == Voxel::Object ||
					wc.chunk.getVoxel(x, y, wc.localZ(11)).getType() == Voxel::Object)
					++planted;
			}
		EXPECT_EQ(planted, 0u);
		EXPECT_FALSE(wc.data.m_hasObjects);
	}
}

// Surface water plants stand on the shared water plane: generateTrees must
// evaluate their footprint against level 0, so a steep submerged bed does not
// reject them while shoreline terrain rising above the plane still does.
TEST(DynworldWater, GenerateTreesSurfaceWaterFootprintIgnoresBedSlope)
{
	CMaterialLibrary& library = floraEnvironmentLibrary();
	const CEnvironmentDefinition* envDef = library.getEnvironmentDef(5u);
	ASSERT_NE(envDef, nullptr);
	ASSERT_EQ(envDef->getBigFlora().size(), 2u);
	const CFloraEntry* surfacePlant = envDef->findFloraEntry(7001u);
	ASSERT_NE(surfacePlant, nullptr);
	EXPECT_EQ(surfacePlant->WaterMode, EFloraWaterMode::Surface);
	EXPECT_FLOAT_EQ(surfacePlant->FootprintRadius, 2.f);

	auto countWaterPlants = [](const CWaterChunk& wc) {
		uint count = 0;
		for (sint32 x = 0; x < (sint32)Side; ++x)
			for (sint32 y = 0; y < (sint32)Side; ++y)
				for (sint32 z = 0; z < (sint32)Side; ++z)
				{
					const Voxel voxel = wc.chunk.getVoxel(x, y, z);
					if (voxel.getType() == Voxel::Object && voxel.getSheetId() == 7001u)
						++count;
				}
		return count;
	};

	// Steep lake bed (-5 / -12 voxels repeating every 3 columns): the
	// cardinal ring samples of every candidate cross a 7-voxel bed step,
	// which is clamped to the water plane and ignored in surface mode.
	{
		CWaterChunk wc;
		wc.data.m_isEmpty = false;
		wc.data.m_isFull = false;
		for (sint32 x = 0; x < (sint32)Side; ++x)
			for (sint32 y = 0; y < (sint32)Side; ++y)
			{
				wc.setSoilSurface(x, y, (x % 3 == 0) ? -5.f : -12.f);
				wc.setBiome(x, y, 5);
			}
		CFloraDensityOverride density(envDef, 200.f, 0.f);
		CMapGen gen;
		CMapGenTestAccess::generateTrees(gen, wc.data);
		EXPECT_GT(countWaterPlants(wc), 0u);
	}

	// Dry land (+10) / flooded (-5) repeating every 3 columns: a surface
	// plant's cardinal ring crosses terrain far above the water plane, so
	// every candidate rejects.
	{
		CWaterChunk wc;
		wc.data.m_isEmpty = false;
		wc.data.m_isFull = false;
		for (sint32 x = 0; x < (sint32)Side; ++x)
			for (sint32 y = 0; y < (sint32)Side; ++y)
			{
				wc.setSoilSurface(x, y, (x % 3 == 0) ? -5.f : 10.f);
				wc.setBiome(x, y, 5);
			}
		CFloraDensityOverride density(envDef, 200.f, 0.f);
		CMapGen gen;
		CMapGenTestAccess::generateTrees(gen, wc.data);
		EXPECT_EQ(countWaterPlants(wc), 0u);
	}
}

// Footprint radius also acts as a per-species spacing/overlap constraint
// (P6 follow-up): a candidate whose footprint overlaps an already planted
// plant in the same chunk is rejected. Env 4 plants radius-2 entries for both
// big and small flora, so every pair of planted objects (across both lists)
// must be at least 2 + 2 = 4 voxels apart.
TEST(DynworldWater, GenerateTreesSpacingRejectsOverlappingFootprints)
{
	CMaterialLibrary& library = floraEnvironmentLibrary();
	const CEnvironmentDefinition* envDef = library.getEnvironmentDef(4u);
	ASSERT_NE(envDef, nullptr);
	ASSERT_FLOAT_EQ(envDef->getBigFlora()[0].FootprintRadius, 2.f);
	ASSERT_FLOAT_EQ(envDef->getSmallFlora()[0].FootprintRadius, 2.f);

	CWaterChunk wc;
	wc.data.m_isEmpty = false;
	wc.data.m_isFull = false;
	for (sint32 x = 0; x < (sint32)Side; ++x)
		for (sint32 y = 0; y < (sint32)Side; ++y)
		{
			wc.setSoilSurface(x, y, 5.f);
			wc.setBiome(x, y, 4);
		}

	{
		CFloraDensityOverride density(envDef, 120.f, 120.f);
		CMapGen gen;
		CMapGenTestAccess::generateTrees(gen, wc.data);
	}

	struct CPlanted
	{
		sint32 X, Y;
	};
	std::vector<CPlanted> planted;
	for (sint32 x = 0; x < (sint32)Side; ++x)
		for (sint32 y = 0; y < (sint32)Side; ++y)
			if (wc.chunk.getVoxel(x, y, wc.localZ(6)).getType() == Voxel::Object)
				planted.push_back({ x, y });

	ASSERT_GT(planted.size(), 1u);
	const float combinedRadius = 2.f + 2.f;
	for (size_t i = 0; i < planted.size(); ++i)
		for (size_t j = i + 1; j < planted.size(); ++j)
		{
			const float dx = float(planted[i].X - planted[j].X);
			const float dy = float(planted[i].Y - planted[j].Y);
			EXPECT_GE(dx * dx + dy * dy, combinedRadius * combinedRadius)
				<< "plants (" << planted[i].X << "," << planted[i].Y << ") and ("
				<< planted[j].X << "," << planted[j].Y << ") overlap";
		}
}
