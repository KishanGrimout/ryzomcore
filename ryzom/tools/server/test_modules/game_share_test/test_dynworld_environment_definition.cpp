#include <gtest/gtest.h>

#include <game_share/dynworld/environment_definition.h>

#include <chrono>
#include <array>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <string>

TEST(DynworldEnvironmentDefinitionTest, LoadsEnvironmentConfig)
{
    const auto fileName = std::string("ryzom_environment_")
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
        + ".cfg";
    const auto filePath = std::filesystem::temp_directory_path() / fileName;
    std::ofstream configFile(filePath);
    ASSERT_TRUE(configFile.is_open());
    configFile << "Name = \"Test Environment\";\n"
        << "Id = 17;\n"
        << "DefaultSoil = \"Sand\";\n"
        << "Seed = 42;\n"
        << "WaterLevel = 3;\n"
        << "Flags = { \"Flat\" };\n"
        << "BigFlora = { 101, 202 };\n"
        << "SmallFlora = { 303 };\n";
    configFile.close();

    const std::string configPath = filePath.string();
    CEnvironmentDefinition environment;
    environment.initialize(configPath.c_str());
    std::filesystem::remove(filePath);

    EXPECT_STREQ(environment.getName(), "Test Environment");
    EXPECT_EQ(environment.getId(), 17u);
    EXPECT_STREQ(environment.getDefaultSoilName(), "Sand");
    EXPECT_EQ(environment.getDefaultSoilId(), std::numeric_limits<uint>::max());
    EXPECT_EQ(environment.getMapgenParams().seed, 42u);
    EXPECT_EQ(environment.getMapgenParams().water_level, 3);
    EXPECT_EQ(environment.getMapgenParams().flags, CMapgenParams::Flat);
    EXPECT_FLOAT_EQ(environment.getMinGroundHeight(), -42.0f);
    EXPECT_FLOAT_EQ(environment.getMaxGroundHeight(), 58.0f);
    ASSERT_EQ(environment.getBigFloraSheetIds().size(), 2u);
    EXPECT_EQ(environment.getBigFloraSheetIds()[0], 101u);
    EXPECT_EQ(environment.getBigFloraSheetIds()[1], 202u);
    ASSERT_EQ(environment.getSmallFloraSheetIds().size(), 1u);
    EXPECT_EQ(environment.getSmallFloraSheetIds()[0], 303u);

    environment.setDefaultSoilId(55);
    EXPECT_EQ(environment.getDefaultSoilId(), 55u);
}

// Unified flora lists (P6 follow-up): there is no separate WaterFlora var
// any more. Entries without `onwater` default to dry land (`no`), and an
// environment with no water species keeps working as before.
TEST(DynworldEnvironmentDefinitionTest, FloraEntriesDefaultToDryLand)
{
    const auto fileName = std::string("ryzom_environment_dry_flora_")
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
        + ".cfg";
    const auto filePath = std::filesystem::temp_directory_path() / fileName;
    std::ofstream configFile(filePath);
    ASSERT_TRUE(configFile.is_open());
    configFile << "Name = \"Dry Flora Environment\";\n"
        << "Id = 4;\n"
        << "DefaultSoil = \"Sand\";\n"
        << "Seed = 7;\n"
        << "WaterLevel = 0;\n"
        << "BigFlora = { 11, 22 };\n"
        << "SmallFlora = { 303 };\n";
    configFile.close();

    CEnvironmentDefinition environment;
    environment.initialize(filePath.string().c_str());
    std::filesystem::remove(filePath);

    ASSERT_EQ(environment.getBigFloraSheetIds().size(), 2u);
    EXPECT_EQ(environment.getBigFloraSheetIds()[0], 11u);
    EXPECT_EQ(environment.getBigFloraSheetIds()[1], 22u);
    for (const CFloraEntry& entry : environment.getBigFlora())
    {
        EXPECT_EQ(entry.WaterMode, EFloraWaterMode::None);
        EXPECT_FALSE(entry.isWater());
        EXPECT_FALSE(entry.rootsOnWaterSurface());
        EXPECT_TRUE(entry.matchesColumn(false));
        EXPECT_FALSE(entry.matchesColumn(true));
    }
    ASSERT_EQ(environment.getSmallFlora().size(), 1u);
    EXPECT_EQ(environment.getSmallFlora()[0].WaterMode, EFloraWaterMode::None);
}

// Flora list entries may carry key=value attributes (docs/
// DYNWORLD_FLORA_PARAMS_PLAN.md D2/D8): w= species pick weight, onwater=
// water placement mode (no|surface|bed, default no). Bare ids keep the
// defaults, a malformed entry is skipped (it would plant an empty spot), and
// the flat id accessors keep the cfg order.
TEST(DynworldEnvironmentDefinitionTest, FloraEntryAttributesAreParsed)
{
    const auto fileName = std::string("ryzom_environment_flora_attrs_")
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
        + ".cfg";
    const auto filePath = std::filesystem::temp_directory_path() / fileName;
    std::ofstream configFile(filePath);
    ASSERT_TRUE(configFile.is_open());
    // When any entry carries attributes, EVERY entry is quoted: a list that
    // starts with a bare integer id is typed T_INT by the NeL cfg parser and
    // the quoted strings are converted to ints, silently dropping the
    // attributes (cf_setVar type conversion).
    configFile << "Name = \"Flora Attributes Environment\";\n"
        << "Id = 5;\n"
        << "DefaultSoil = \"Sand\";\n"
        << "Seed = 1;\n"
        << "WaterLevel = 0;\n"
        << "BigFlora = { \"101\", \"202 w=0.5 onwater=no\", \"303 w=2 onwater=bed\" };\n"
        << "SmallFlora = { \"404 onwater=surface\" };\n"
        << "MicroLife = { \"505 onwater=bed\", \"506\" };\n";
    configFile.close();

    CEnvironmentDefinition environment;
    environment.initialize(filePath.string().c_str());
    std::filesystem::remove(filePath);

    // Big flora: bare id defaults, attributes parsed, order preserved.
    ASSERT_EQ(environment.getBigFlora().size(), 3u);
    EXPECT_EQ(environment.getBigFloraSheetIds()[0], 101u);
    EXPECT_EQ(environment.getBigFloraSheetIds()[1], 202u);
    EXPECT_EQ(environment.getBigFloraSheetIds()[2], 303u);
    EXPECT_FLOAT_EQ(environment.getBigFlora()[0].Weight, 1.f);
    EXPECT_FLOAT_EQ(environment.getBigFlora()[1].Weight, 0.5f);
    EXPECT_FLOAT_EQ(environment.getBigFlora()[2].Weight, 2.f);
    EXPECT_EQ(environment.getBigFlora()[0].WaterMode, EFloraWaterMode::None);
    EXPECT_EQ(environment.getBigFlora()[1].WaterMode, EFloraWaterMode::None);
    EXPECT_EQ(environment.getBigFlora()[2].WaterMode, EFloraWaterMode::Bed);
    EXPECT_TRUE(environment.getBigFlora()[2].isWater());
    EXPECT_TRUE(environment.getBigFlora()[2].matchesColumn(true));
    EXPECT_FALSE(environment.getBigFlora()[2].matchesColumn(false));
    EXPECT_FALSE(environment.getBigFlora()[2].rootsOnWaterSurface());

    // Small flora: surface water species live in the same unified list.
    ASSERT_EQ(environment.getSmallFlora().size(), 1u);
    EXPECT_EQ(environment.getSmallFlora()[0].WaterMode, EFloraWaterMode::Surface);
    EXPECT_TRUE(environment.getSmallFlora()[0].rootsOnWaterSurface());
    EXPECT_TRUE(environment.getSmallFlora()[0].matchesColumn(true));

    // MicroLife: same tri-state, bare id stays dry land.
    ASSERT_EQ(environment.getMicroLife().size(), 2u);
    EXPECT_EQ(environment.getMicroLife()[0].WaterMode, EFloraWaterMode::Bed);
    EXPECT_EQ(environment.getMicroLife()[1].WaterMode, EFloraWaterMode::None);

    // Lookup by sheet id across the unified lists.
    const CFloraEntry* surface = environment.findFloraEntry(404u);
    ASSERT_NE(surface, nullptr);
    EXPECT_TRUE(surface->rootsOnWaterSurface());
    const CFloraEntry* land = environment.findFloraEntry(101u);
    ASSERT_NE(land, nullptr);
    EXPECT_EQ(land->WaterMode, EFloraWaterMode::None);
    const CFloraEntry* waterBug = environment.findFloraEntry(505u);
    ASSERT_NE(waterBug, nullptr);
    EXPECT_EQ(waterBug->WaterMode, EFloraWaterMode::Bed);
    EXPECT_EQ(environment.findFloraEntry(999u), nullptr);

    // A malformed entry is refused, not planted as an empty spot.
    std::ofstream badFile(filePath);
    ASSERT_TRUE(badFile.is_open());
    badFile << "Name = \"Flora Attributes Environment\";\n"
        << "Id = 5;\n"
        << "DefaultSoil = \"Sand\";\n"
        << "Seed = 1;\n"
        << "WaterLevel = 0;\n"
        << "BigFlora = { \"101\", \"notanid w=1\", \"202\", \"303 onwater=oops\" };\n"
        << "SmallFlora = { };\n";
    badFile.close();
    CEnvironmentDefinition badEnvironment;
    badEnvironment.initialize(filePath.string().c_str());
    std::filesystem::remove(filePath);
    ASSERT_EQ(badEnvironment.getBigFloraSheetIds().size(), 2u);
    EXPECT_EQ(badEnvironment.getBigFloraSheetIds()[0], 101u);
    EXPECT_EQ(badEnvironment.getBigFloraSheetIds()[1], 202u);
}

// Without any optional var, the placement parameters reproduce the pre-plan
// hardcoded behavior exactly (docs/DYNWORLD_FLORA_PARAMS_PLAN.md acceptance 1).
TEST(DynworldEnvironmentDefinitionTest, FloraPlacementDefaultsReproduceLegacyBehavior)
{
    const auto fileName = std::string("ryzom_environment_flora_defaults_")
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
        + ".cfg";
    const auto filePath = std::filesystem::temp_directory_path() / fileName;
    std::ofstream configFile(filePath);
    ASSERT_TRUE(configFile.is_open());
    configFile << "Name = \"Flora Defaults Environment\";\n"
        << "Id = 6;\n"
        << "DefaultSoil = \"Sand\";\n"
        << "Seed = 1;\n"
        << "WaterLevel = 0;\n"
        << "BigFlora = { 101 };\n"
        << "SmallFlora = { 202 };\n";
    configFile.close();

    CEnvironmentDefinition environment;
    environment.initialize(filePath.string().c_str());
    std::filesystem::remove(filePath);

    float bigMin = 0.f, bigMax = 0.f, smallMin = 0.f, smallMax = 0.f;
    environment.getBigFloraDensityRange(bigMin, bigMax);
    environment.getSmallFloraDensityRange(smallMin, smallMax);
    EXPECT_FLOAT_EQ(bigMin, 0.f);
    EXPECT_FLOAT_EQ(bigMax, 5.f);
    EXPECT_FLOAT_EQ(smallMin, 5.f);
    EXPECT_FLOAT_EQ(smallMax, 20.f);
    EXPECT_FLOAT_EQ(environment.getFloraScaleMin(), 1.f);
    EXPECT_FLOAT_EQ(environment.getFloraScaleMax(), 1.f);
    EXPECT_EQ(environment.getWaterFloraDepthMin(), 1);
    EXPECT_EQ(environment.getWaterFloraDepthMax(), std::numeric_limits<sint32>::max());
    ASSERT_EQ(environment.getBigFlora().size(), 1u);
    EXPECT_EQ(environment.getBigFlora()[0].WaterMode, EFloraWaterMode::None);
    ASSERT_EQ(environment.getSmallFlora().size(), 1u);
    EXPECT_EQ(environment.getSmallFlora()[0].WaterMode, EFloraWaterMode::None);
}

// The optional placement vars are each parsed independently (a missing one
// keeps its default) and never abort the parse (D2/D8).
TEST(DynworldEnvironmentDefinitionTest, FloraPlacementVarsAreParsed)
{
    const auto fileName = std::string("ryzom_environment_flora_vars_")
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
        + ".cfg";
    const auto filePath = std::filesystem::temp_directory_path() / fileName;

    const auto writeConfig = [&filePath](bool withVars)
    {
        std::ofstream configFile(filePath);
        EXPECT_TRUE(configFile.is_open());
        configFile << "Name = \"Flora Vars Environment\";\n"
            << "Id = 7;\n"
            << "DefaultSoil = \"Sand\";\n"
            << "Seed = 1;\n"
            << "WaterLevel = 0;\n"
            << "BigFlora = { 101 };\n"
            << "SmallFlora = { 202 };\n";
        if (withVars)
            configFile << "BigFloraDensity = { 1, 7 };\n"
                << "SmallFloraDensity = { 2, 9 };\n"
                << "FloraScaleMin = 0.5;\n"
                << "FloraScaleMax = 1.5;\n"
                << "WaterFloraDepth = { 3, 10 };\n";
        configFile.close();
    };

    writeConfig(true);
    CEnvironmentDefinition withVars;
    withVars.initialize(filePath.string().c_str());
    float bigMin = 0.f, bigMax = 0.f, smallMin = 0.f, smallMax = 0.f;
    withVars.getBigFloraDensityRange(bigMin, bigMax);
    withVars.getSmallFloraDensityRange(smallMin, smallMax);
    EXPECT_FLOAT_EQ(bigMin, 1.f);
    EXPECT_FLOAT_EQ(bigMax, 7.f);
    EXPECT_FLOAT_EQ(smallMin, 2.f);
    EXPECT_FLOAT_EQ(smallMax, 9.f);
    EXPECT_FLOAT_EQ(withVars.getFloraScaleMin(), 0.5f);
    EXPECT_FLOAT_EQ(withVars.getFloraScaleMax(), 1.5f);
    EXPECT_EQ(withVars.getWaterFloraDepthMin(), 3);
    EXPECT_EQ(withVars.getWaterFloraDepthMax(), 10);

    writeConfig(false);
    CEnvironmentDefinition withoutVars;
    withoutVars.initialize(filePath.string().c_str());
    withoutVars.getBigFloraDensityRange(bigMin, bigMax);
    withoutVars.getSmallFloraDensityRange(smallMin, smallMax);
    EXPECT_FLOAT_EQ(bigMin, 0.f);
    EXPECT_FLOAT_EQ(bigMax, 5.f);
    EXPECT_FLOAT_EQ(smallMin, 5.f);
    EXPECT_FLOAT_EQ(smallMax, 20.f);
    EXPECT_EQ(withoutVars.getBigFlora().size(), 1u);
    EXPECT_EQ(withoutVars.getSmallFlora().size(), 1u);

    std::filesystem::remove(filePath);
}

// The shipped environments/*.cfg carry the P4/P7 flora data (legacy-density
// weights, per-biome scale ranges, onwater rooting, widened lists —
// docs/DYNWORLD_FLORA_PARAMS_PLAN.md). Parse each one and pin the invariants:
// every entry resolves to a non-zero id with a positive weight.
TEST(DynworldEnvironmentDefinitionTest, ShippedEnvironmentCfgsParseWithFloraData)
{
    // direct-exe convention (docs/TestEnvironmentNotes.md): cwd is
    // build/bin/Release, three levels under the repo root -- but accept any
    // cwd by probing the usual relative locations.
    std::string envDir;
    for (const std::string& candidate : {
             "../../../ryzom/common/data_leveldesign/dynworld/environments",
             "ryzom/common/data_leveldesign/dynworld/environments",
             "../ryzom/common/data_leveldesign/dynworld/environments",
             "../../../../../../ryzom/common/data_leveldesign/dynworld/environments", // ctest working directory (build/ryzom/tools/server/test_modules/game_share_test)
         })
    {
        if (std::filesystem::exists(candidate + "/desert.cfg"))
        {
            envDir = candidate;
            break;
        }
    }
    ASSERT_FALSE(envDir.empty()) << "shipped environments dir not found from cwd";

    const std::map<std::string, std::pair<size_t, size_t>> bigSmall = {
        { "desert.cfg", { 22, 0 } },
        { "forest.cfg", { 11, 7 } },
        { "jungle.cfg", { 9, 4 } },
        { "lakes.cfg", { 29, 3 } }, // 14 land + 15 water merged into BigFlora
        { "prime_roots.cfg", { 26, 0 } },
    };
    for (const auto& [cfg, counts] : bigSmall)
    {
        CEnvironmentDefinition env;
        env.initialize((envDir + "/" + cfg).c_str());
        EXPECT_NE(env.getName(), nullptr) << cfg;
        EXPECT_EQ(env.getBigFloraSheetIds().size(), counts.first) << cfg;
        EXPECT_EQ(env.getSmallFloraSheetIds().size(), counts.second) << cfg;
        for (const CFloraEntry& entry : env.getBigFlora())
        {
            EXPECT_NE(entry.SheetId, 0u) << cfg << ": unresolved BigFlora entry";
            EXPECT_GE(entry.Weight, 1.f) << cfg << ": weight below 1";
            EXPECT_GT(entry.FootprintRadius, 0.f) << cfg << ": BigFlora without footprint";
        }
        for (const CFloraEntry& entry : env.getSmallFlora())
        {
            EXPECT_NE(entry.SheetId, 0u) << cfg << ": unresolved SmallFlora entry";
            EXPECT_GE(entry.Weight, 1.f) << cfg << ": weight below 1";
            EXPECT_GT(entry.FootprintRadius, 0.f) << cfg << ": SmallFlora without footprint";
        }
    }

    // lakes: the former WaterFlora entries are merged into BigFlora with an
    // explicit onwater mode (surface = legacy Put_On_Water floaters, bed =
    // lake-bed rooted), while the land entries keep the default dry mode.
    CEnvironmentDefinition lakes;
    lakes.initialize((envDir + "/lakes.cfg").c_str());
    size_t lakeSurfaceCount = 0, lakeBedCount = 0, lakeLandCount = 0;
    for (const CFloraEntry& entry : lakes.getBigFlora())
    {
        EXPECT_NE(entry.SheetId, 0u);
        EXPECT_GT(entry.FootprintRadius, 0.f) << "merged lake flora without footprint";
        if (entry.WaterMode == EFloraWaterMode::Surface)
            ++lakeSurfaceCount;
        else if (entry.WaterMode == EFloraWaterMode::Bed)
            ++lakeBedCount;
        else
            ++lakeLandCount;
    }
    EXPECT_EQ(lakeSurfaceCount, 4u); // kelp a/b, champiflot, sailtree
    EXPECT_EQ(lakeBedCount, 11u);    // wigweed + aquabole/aquafeather/nenufly/trumpet...
    EXPECT_EQ(lakeLandCount, 14u);
    const CFloraEntry* kelp = lakes.findFloraEntry(28720u);
    ASSERT_NE(kelp, nullptr);
    EXPECT_EQ(kelp->WaterMode, EFloraWaterMode::Surface);
    const CFloraEntry* trumpet = lakes.findFloraEntry(46896u);
    ASSERT_NE(trumpet, nullptr);
    EXPECT_EQ(trumpet->WaterMode, EFloraWaterMode::Bed);
    const CFloraEntry* wigweed = lakes.findFloraEntry(33840u);
    ASSERT_NE(wigweed, nullptr);
    EXPECT_EQ(wigweed->WaterMode, EFloraWaterMode::Bed);

    // per-biome legacy scale ranges
    EXPECT_FLOAT_EQ(lakes.getFloraScaleMin(), 0.5f);
    EXPECT_FLOAT_EQ(lakes.getFloraScaleMax(), 3.6f);
    CEnvironmentDefinition forest;
    forest.initialize((envDir + "/forest.cfg").c_str());
    EXPECT_FLOAT_EQ(forest.getFloraScaleMin(), 0.25f);
    EXPECT_FLOAT_EQ(forest.getFloraScaleMax(), 2.5f);

    // per-species legacy form-scale overrides (envelope of the legacy
    // Scale_Min/Scale_Max of every form referencing the plant): the forest
    // birch keeps its full 0.5-2.5 envelope and the lakes sailtree floats
    // and spans 2-3.6, while an entry without smin/smax (the lakes
    // micro-life ids) stays at 0/0 for the per-biome fallback.
    const CFloraEntry* birch = forest.findFloraEntry(11312u);
    ASSERT_NE(birch, nullptr);
    EXPECT_FLOAT_EQ(birch->ScaleMin, 0.5f);
    EXPECT_FLOAT_EQ(birch->ScaleMax, 2.5f);
    const CFloraEntry* sailtree = lakes.findFloraEntry(33328u);
    ASSERT_NE(sailtree, nullptr);
    EXPECT_EQ(sailtree->WaterMode, EFloraWaterMode::Surface);
    EXPECT_FLOAT_EQ(sailtree->ScaleMin, 2.f);
    EXPECT_FLOAT_EQ(sailtree->ScaleMax, 3.6f);
    ASSERT_NE(kelp, nullptr);
    EXPECT_FLOAT_EQ(kelp->ScaleMin, 0.5f);
    EXPECT_FLOAT_EQ(kelp->ScaleMax, 1.2f);
    const CFloraEntry* bareEntry = lakes.findFloraEntry(16432u); // micro-life: no smin/smax
    ASSERT_NE(bareEntry, nullptr);
    EXPECT_FLOAT_EQ(bareEntry->ScaleMin, 0.f);
    EXPECT_FLOAT_EQ(bareEntry->ScaleMax, 0.f);

    // P6/D7: per-species footprint radius in voxels, calibrated from the
    // legacy .plant forms' 3D.Bounding Radius (2 voxels per metre), halved
    // because the legacy radius covers the whole plant volume/canopy rather
    // than just the ground footprint (P6 follow-up). Pin a few representative
    // values across biomes/lists: desert baobab 6.5 m -> 3.25 m -> 6.5 voxels,
    // forest birch 2 m -> 1 m -> 2, lakes sailtree 3.5 m -> 1.75 m -> 3.5,
    // kelp 1.7 m -> 0.85 m -> 1.7.
    const CFloraEntry* baobab = nullptr;
    {
        CEnvironmentDefinition desert;
        desert.initialize((envDir + "/desert.cfg").c_str());
        baobab = desert.findFloraEntry(48u);
        ASSERT_NE(baobab, nullptr);
        EXPECT_FLOAT_EQ(baobab->FootprintRadius, 6.5f);
    }
    EXPECT_FLOAT_EQ(birch->FootprintRadius, 2.f);
    EXPECT_FLOAT_EQ(sailtree->FootprintRadius, 3.5f);
    EXPECT_FLOAT_EQ(kelp->FootprintRadius, 1.7f);

    // P5/D6: per-biome micro-life ambient FX lists (legacy FX-density
    // plants, all with a verified non-empty season FX in
    // plant.packed_sheets; fx_ju-ghosta/ghostb dropped there). Weights are
    // the stock default 1 (no MicroLifeWeight in the legacy forms).
    struct CMicroLifePins
    {
        size_t Total;
        size_t Surface;
        size_t Bed;
    };
    const std::map<std::string, CMicroLifePins> microLifeCounts = {
        { "desert.cfg", { 20, 4, 1 } }, // serpents/water serpents surface, fishes bed
        { "forest.cfg", { 32, 2, 0 } }, // curated: geyser + goo sub-biome FX excluded (commented out)
        { "jungle.cfg", { 27, 1, 0 } },
        { "lakes.cfg", { 11, 2, 3 } },  // serpents surface (la_serpent_sub moved to bed in 9bf9be96e), fish shoals bed
        { "prime_roots.cfg", { 0, 0, 0 } },
    };
    for (const auto& [cfg, pins] : microLifeCounts)
    {
        CEnvironmentDefinition env;
        env.initialize((envDir + "/" + cfg).c_str());
        EXPECT_EQ(env.getMicroLifeSheetIds().size(), pins.Total) << cfg;
        EXPECT_FLOAT_EQ(env.getMicroLifeThreshold(), 0.5f) << cfg;
        size_t surfaceCount = 0, bedCount = 0;
        for (const CFloraEntry& entry : env.getMicroLife())
        {
            EXPECT_NE(entry.SheetId, 0u) << cfg << ": unresolved MicroLife entry";
            EXPECT_GE(entry.Weight, 1.f) << cfg << ": micro-life weight below 1";
            if (entry.WaterMode == EFloraWaterMode::Surface)
                ++surfaceCount;
            else if (entry.WaterMode == EFloraWaterMode::Bed)
                ++bedCount;
        }
        EXPECT_EQ(surfaceCount, pins.Surface) << cfg;
        EXPECT_EQ(bedCount, pins.Bed) << cfg;
    }
    {
        CEnvironmentDefinition desert;
        desert.initialize((envDir + "/desert.cfg").c_str());
        const CFloraEntry* fishes = desert.findFloraEntry(60976u);
        ASSERT_NE(fishes, nullptr);
        EXPECT_EQ(fishes->WaterMode, EFloraWaterMode::Bed);
        const CFloraEntry* serpent = desert.findFloraEntry(7984u);
        ASSERT_NE(serpent, nullptr);
        EXPECT_EQ(serpent->WaterMode, EFloraWaterMode::Surface);
        const CFloraEntry* waterSerpent = desert.findFloraEntry(52016u);
        ASSERT_NE(waterSerpent, nullptr);
        EXPECT_EQ(waterSerpent->WaterMode, EFloraWaterMode::Surface);
        const CFloraEntry* landBug = desert.findFloraEntry(51760u);
        ASSERT_NE(landBug, nullptr);
        EXPECT_EQ(landBug->WaterMode, EFloraWaterMode::None);
    }
    {
        CEnvironmentDefinition lakes;
        lakes.initialize((envDir + "/lakes.cfg").c_str());
        const CFloraEntry* fish = lakes.findFloraEntry(56368u);
        ASSERT_NE(fish, nullptr);
        EXPECT_EQ(fish->WaterMode, EFloraWaterMode::Bed);
        const CFloraEntry* cricket = lakes.findFloraEntry(61232u);
        ASSERT_NE(cricket, nullptr);
        EXPECT_EQ(cricket->WaterMode, EFloraWaterMode::None);
    }
}

// MicroLife is an optional var (D6): an environment without it keeps an empty
// list and the default noise threshold, and never aborts the parse.
TEST(DynworldEnvironmentDefinitionTest, MicroLifeIsOptional)
{
    const auto fileName = std::string("ryzom_environment_microlife_default_")
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
        + ".cfg";
    const auto filePath = std::filesystem::temp_directory_path() / fileName;
    std::ofstream configFile(filePath);
    ASSERT_TRUE(configFile.is_open());
    configFile << "Name = \"No MicroLife Environment\";\n"
        << "Id = 9;\n"
        << "DefaultSoil = \"Sand\";\n"
        << "Seed = 1;\n"
        << "WaterLevel = 0;\n"
        << "BigFlora = { 101 };\n"
        << "SmallFlora = { 202 };\n";
    configFile.close();

    CEnvironmentDefinition environment;
    environment.initialize(filePath.string().c_str());
    std::filesystem::remove(filePath);

    EXPECT_TRUE(environment.getMicroLife().empty());
    EXPECT_TRUE(environment.getMicroLifeSheetIds().empty());
    EXPECT_FLOAT_EQ(environment.getMicroLifeThreshold(), 0.5f);
    EXPECT_EQ(environment.findFloraEntry(707u), nullptr);
}

// A declared MicroLife list parses with weights and feeds findFloraEntry;
// MicroLifeThreshold overrides the default (D6).
TEST(DynworldEnvironmentDefinitionTest, MicroLifeVarsAreParsed)
{
    const auto fileName = std::string("ryzom_environment_microlife_")
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
        + ".cfg";
    const auto filePath = std::filesystem::temp_directory_path() / fileName;
    std::ofstream configFile(filePath);
    ASSERT_TRUE(configFile.is_open());
    configFile << "Name = \"MicroLife Environment\";\n"
        << "Id = 10;\n"
        << "DefaultSoil = \"Sand\";\n"
        << "Seed = 1;\n"
        << "WaterLevel = 0;\n"
        << "BigFlora = { 101 };\n"
        << "SmallFlora = { 202 };\n"
        << "MicroLife = { \"707 w=2 onwater=bed\", \"808 onwater=surface\", \"909\" };\n"
        << "MicroLifeThreshold = 0.75;\n";
    configFile.close();

    CEnvironmentDefinition environment;
    environment.initialize(filePath.string().c_str());
    std::filesystem::remove(filePath);

    ASSERT_EQ(environment.getMicroLifeSheetIds().size(), 3u);
    EXPECT_EQ(environment.getMicroLifeSheetIds()[0], 707u);
    EXPECT_EQ(environment.getMicroLifeSheetIds()[1], 808u);
    EXPECT_EQ(environment.getMicroLifeSheetIds()[2], 909u);
    ASSERT_EQ(environment.getMicroLife().size(), 3u);
    EXPECT_FLOAT_EQ(environment.getMicroLife()[0].Weight, 2.f);
    EXPECT_FLOAT_EQ(environment.getMicroLife()[1].Weight, 1.f);
    EXPECT_FLOAT_EQ(environment.getMicroLife()[2].Weight, 1.f);
    EXPECT_EQ(environment.getMicroLife()[0].WaterMode, EFloraWaterMode::Bed);
    EXPECT_EQ(environment.getMicroLife()[1].WaterMode, EFloraWaterMode::Surface);
    EXPECT_EQ(environment.getMicroLife()[2].WaterMode, EFloraWaterMode::None);
    EXPECT_FLOAT_EQ(environment.getMicroLifeThreshold(), 0.75f);

    // micro-life ids are reachable through the shared lookup
    const CFloraEntry* entry = environment.findFloraEntry(808u);
    ASSERT_NE(entry, nullptr);
    EXPECT_FLOAT_EQ(entry->Weight, 1.f);
    EXPECT_EQ(entry->WaterMode, EFloraWaterMode::Surface);
}

// smin/smax on a flora entry carries the per-species legacy form-scale
// envelope; a bare id keeps both at 0 and falls back to the per-biome
// FloraScaleMin/Max at placement time.
TEST(DynworldEnvironmentDefinitionTest, FloraScaleAttrsAreParsed)
{
    const auto fileName = std::string("ryzom_environment_scales_")
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
        + ".cfg";
    const auto filePath = std::filesystem::temp_directory_path() / fileName;
    std::ofstream configFile(filePath);
    ASSERT_TRUE(configFile.is_open());
    configFile << "Name = \"Scale Environment\";\n"
        << "Id = 11;\n"
        << "DefaultSoil = \"Sand\";\n"
        << "Seed = 1;\n"
        << "WaterLevel = 0;\n"
        << "BigFlora = { \"707 w=2 smin=0.5 smax=1.5\", 808 };\n"
        << "SmallFlora = { 202 };\n";
    configFile.close();

    CEnvironmentDefinition environment;
    environment.initialize(filePath.string().c_str());
    std::filesystem::remove(filePath);

    const CFloraEntry* scaled = environment.findFloraEntry(707u);
    ASSERT_NE(scaled, nullptr);
    EXPECT_FLOAT_EQ(scaled->Weight, 2.f);
    EXPECT_FLOAT_EQ(scaled->ScaleMin, 0.5f);
    EXPECT_FLOAT_EQ(scaled->ScaleMax, 1.5f);

    const CFloraEntry* bare = environment.findFloraEntry(808u);
    ASSERT_NE(bare, nullptr);
    EXPECT_FLOAT_EQ(bare->ScaleMin, 0.f);
    EXPECT_FLOAT_EQ(bare->ScaleMax, 0.f);
}

// footprint= on a flora entry carries the per-species slope/footprint check
// radius in voxels (D7/P6); a bare id keeps 0 = no footprint check, and an
// invalid value refuses the entry like any other malformed attribute.
TEST(DynworldEnvironmentDefinitionTest, FloraFootprintAttrsAreParsed)
{
    const auto fileName = std::string("ryzom_environment_footprint_")
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
        + ".cfg";
    const auto filePath = std::filesystem::temp_directory_path() / fileName;
    std::ofstream configFile(filePath);
    ASSERT_TRUE(configFile.is_open());
    configFile << "Name = \"Footprint Environment\";\n"
        << "Id = 12;\n"
        << "DefaultSoil = \"Sand\";\n"
        << "Seed = 1;\n"
        << "WaterLevel = 0;\n"
        << "BigFlora = { \"707 footprint=12.5\", \"808\", \"909 footprint=0\" };\n"
        << "SmallFlora = { 202 };\n";
    configFile.close();

    CEnvironmentDefinition environment;
    environment.initialize(filePath.string().c_str());
    std::filesystem::remove(filePath);

    const CFloraEntry* sized = environment.findFloraEntry(707u);
    ASSERT_NE(sized, nullptr);
    EXPECT_FLOAT_EQ(sized->FootprintRadius, 12.5f);
    const CFloraEntry* bare = environment.findFloraEntry(808u);
    ASSERT_NE(bare, nullptr);
    EXPECT_FLOAT_EQ(bare->FootprintRadius, 0.f);
    const CFloraEntry* zero = environment.findFloraEntry(909u);
    ASSERT_NE(zero, nullptr);
    EXPECT_FLOAT_EQ(zero->FootprintRadius, 0.f);

    // Negative / non-numeric footprint values are malformed: the whole entry
    // is skipped, not planted with the check silently disabled.
    std::ofstream badFile(filePath);
    ASSERT_TRUE(badFile.is_open());
    badFile << "Name = \"Footprint Environment\";\n"
        << "Id = 12;\n"
        << "DefaultSoil = \"Sand\";\n"
        << "Seed = 1;\n"
        << "WaterLevel = 0;\n"
        << "BigFlora = { \"707 footprint=-2\", \"808 footprint=abc\", \"909 footprint=3\" };\n"
        << "SmallFlora = { };\n";
    badFile.close();
    CEnvironmentDefinition badEnvironment;
    badEnvironment.initialize(filePath.string().c_str());
    std::filesystem::remove(filePath);
    ASSERT_EQ(badEnvironment.getBigFloraSheetIds().size(), 1u);
    EXPECT_EQ(badEnvironment.getBigFloraSheetIds()[0], 909u);
    ASSERT_NE(badEnvironment.findFloraEntry(909u), nullptr);
    EXPECT_FLOAT_EQ(badEnvironment.findFloraEntry(909u)->FootprintRadius, 3.f);
}

// Microvegetation species whitelists (VegetAboveWater/VegetUnderWater/
// VegetFalaise) are optional: with no Veget* var the environment keeps the
// legacy unfiltered behavior (every species allowed on every category).
TEST(DynworldEnvironmentDefinitionTest, VegetSpeciesFiltersAreOptional)
{
    const auto fileName = std::string("ryzom_environment_veget_optional_")
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
        + ".cfg";
    const auto filePath = std::filesystem::temp_directory_path() / fileName;
    std::ofstream configFile(filePath);
    ASSERT_TRUE(configFile.is_open());
    configFile << "Name = \"No Veget Filters Environment\";\n"
        << "Id = 13;\n"
        << "DefaultSoil = \"Sand\";\n"
        << "Seed = 1;\n"
        << "WaterLevel = 0;\n"
        << "BigFlora = { 101 };\n"
        << "SmallFlora = { 202 };\n";
    configFile.close();

    CEnvironmentDefinition environment;
    environment.initialize(filePath.string().c_str());
    std::filesystem::remove(filePath);

    EXPECT_FALSE(environment.hasVegetSpeciesFilters());
    for (EVegetSurfaceCategory category : { EVegetSurfaceCategory::AboveWater,
             EVegetSurfaceCategory::UnderWater, EVegetSurfaceCategory::Falaise })
    {
        EXPECT_TRUE(environment.getVegetSpeciesFilter(category).empty());
        // unfiltered: anything is allowed, with or without the .veget suffix
        EXPECT_TRUE(environment.allowsVegetSpecies(category, "Any_Shape.veget"));
        EXPECT_TRUE(environment.allowsVegetSpecies(category, "any_shape"));
    }
}

// A declared Veget* var enables whitelist mode for the whole environment:
// each category only plants its own list, an absent or empty list plants
// nothing for that category, and matching is case-insensitive with an
// optional .veget suffix.
TEST(DynworldEnvironmentDefinitionTest, VegetSpeciesFiltersAreParsed)
{
    const auto fileName = std::string("ryzom_environment_veget_filters_")
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
        + ".cfg";
    const auto filePath = std::filesystem::temp_directory_path() / fileName;
    std::ofstream configFile(filePath);
    ASSERT_TRUE(configFile.is_open());
    configFile << "Name = \"Veget Filters Environment\";\n"
        << "Id = 14;\n"
        << "DefaultSoil = \"Sand\";\n"
        << "Seed = 1;\n"
        << "WaterLevel = 0;\n"
        << "BigFlora = { 101 };\n"
        << "SmallFlora = { 202 };\n"
        << "VegetAboveWater = { \"Foo_A.veget\", \"BarB\" };\n"
        << "VegetUnderWater = { };\n"
        << "VegetFalaise = { \"Baz\" };\n";
    configFile.close();

    CEnvironmentDefinition environment;
    environment.initialize(filePath.string().c_str());
    std::filesystem::remove(filePath);

    ASSERT_TRUE(environment.hasVegetSpeciesFilters());
    ASSERT_EQ(environment.getVegetSpeciesFilter(EVegetSurfaceCategory::AboveWater).size(), 2u);
    EXPECT_TRUE(environment.getVegetSpeciesFilter(EVegetSurfaceCategory::UnderWater).empty());
    ASSERT_EQ(environment.getVegetSpeciesFilter(EVegetSurfaceCategory::Falaise).size(), 1u);

    // above-water: listed shapes allowed, case- and suffix-insensitive
    EXPECT_TRUE(environment.allowsVegetSpecies(EVegetSurfaceCategory::AboveWater, "Foo_A.veget"));
    EXPECT_TRUE(environment.allowsVegetSpecies(EVegetSurfaceCategory::AboveWater, "foo_a"));
    EXPECT_TRUE(environment.allowsVegetSpecies(EVegetSurfaceCategory::AboveWater, "BARB.VEGET"));
    EXPECT_FALSE(environment.allowsVegetSpecies(EVegetSurfaceCategory::AboveWater, "Other.veget"));
    // the lists are per-category: a above-water shape is not allowed underwater
    EXPECT_FALSE(environment.allowsVegetSpecies(EVegetSurfaceCategory::UnderWater, "Foo_A.veget"));
    // empty whitelist plants nothing for the category
    EXPECT_FALSE(environment.allowsVegetSpecies(EVegetSurfaceCategory::UnderWater, "Anything.veget"));
    // falaise has its own list
    EXPECT_TRUE(environment.allowsVegetSpecies(EVegetSurfaceCategory::Falaise, "baz.veget"));
    EXPECT_FALSE(environment.allowsVegetSpecies(EVegetSurfaceCategory::Falaise, "Foo_A.veget"));
}

// The shipped environments/*.cfg carry the per-category species whitelists
// (docs/DynMicroVegetation.md). Parse each one and pin the list sizes and the
// key above/underwater split of the shared lakes Tryker_Plage desc.
TEST(DynworldEnvironmentDefinitionTest, ShippedEnvironmentCfgsHaveVegetSpeciesFilters)
{
    // same cwd probing as ShippedEnvironmentCfgsParseWithFloraData
    std::string envDir;
    for (const std::string& candidate : {
             "../../../ryzom/common/data_leveldesign/dynworld/environments",
             "ryzom/common/data_leveldesign/dynworld/environments",
             "../ryzom/common/data_leveldesign/dynworld/environments",
             "../../../../../../ryzom/common/data_leveldesign/dynworld/environments", // ctest working directory (build/ryzom/tools/server/test_modules/game_share_test)
         })
    {
        if (std::filesystem::exists(candidate + "/desert.cfg"))
        {
            envDir = candidate;
            break;
        }
    }
    ASSERT_FALSE(envDir.empty()) << "shipped environments dir not found from cwd";

    // cfg -> { aboveWater, underWater, falaise } list sizes
    const std::map<std::string, std::array<size_t, 3>> pins = {
        { "forest.cfg", { 19, 8, 8 } },
        { "jungle.cfg", { 19, 8, 8 } },
        { "desert.cfg", { 6, 4, 6 } },
        { "lakes.cfg", { 6, 17, 6 } },
        { "prime_roots.cfg", { 14, 18, 13 } },
    };
    for (const auto& [cfg, counts] : pins)
    {
        CEnvironmentDefinition env;
        env.initialize((envDir + "/" + cfg).c_str());
        ASSERT_TRUE(env.hasVegetSpeciesFilters()) << cfg;
        EXPECT_EQ(env.getVegetSpeciesFilter(EVegetSurfaceCategory::AboveWater).size(), counts[0]) << cfg;
        EXPECT_EQ(env.getVegetSpeciesFilter(EVegetSurfaceCategory::UnderWater).size(), counts[1]) << cfg;
        EXPECT_EQ(env.getVegetSpeciesFilter(EVegetSurfaceCategory::Falaise).size(), counts[2]) << cfg;
    }

    // lakes: the shared Tryker_Plage desc splits by water state — the marine
    // shapes are underwater-only, the land shapes above-water-only.
    CEnvironmentDefinition lakes;
    lakes.initialize((envDir + "/lakes.cfg").c_str());
    EXPECT_TRUE(lakes.allowsVegetSpecies(EVegetSurfaceCategory::UnderWater, "TR_Alga_A.veget"));
    EXPECT_FALSE(lakes.allowsVegetSpecies(EVegetSurfaceCategory::AboveWater, "TR_Alga_A.veget"));
    EXPECT_TRUE(lakes.allowsVegetSpecies(EVegetSurfaceCategory::AboveWater, "TR_Palm.veget"));
    EXPECT_FALSE(lakes.allowsVegetSpecies(EVegetSurfaceCategory::UnderWater, "TR_Palm.veget"));

    // forest: the falaise list carries the cliff species of the jungle bank
    CEnvironmentDefinition forest;
    forest.initialize((envDir + "/forest.cfg").c_str());
    EXPECT_TRUE(forest.allowsVegetSpecies(EVegetSurfaceCategory::Falaise, "Ju_LianeSolA.veget"));
    EXPECT_FALSE(forest.allowsVegetSpecies(EVegetSurfaceCategory::Falaise, "Ju_FleurA.veget"));
}
