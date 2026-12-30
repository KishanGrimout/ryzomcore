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

#include <gtest/gtest.h>

#include <algorithm>

#include "game_share/dynworld/material_definition.h"
#include "nel/3d/tile_bank.h"
#include "nel/misc/app_context.h"

using namespace NL3D;

static NLMISC::CApplicationContext materialDefinitionApplicationContext;

namespace
{
	void addTile128(CTileBank& bank, CTileSet& tileSet, const std::string& name)
	{
		int indexInTileSet = 0;
		tileSet.addTile128(indexInTileSet, bank);
		tileSet.setTile128(indexInTileSet, name, CTile::diffuse, bank);
	}

	void addTile256(CTileBank& bank, CTileSet& tileSet, const std::string& name)
	{
		int indexInTileSet = 0;
		tileSet.addTile256(indexInTileSet, bank);
		tileSet.setTile256(indexInTileSet, name, CTile::diffuse, bank);
	}

	// Restores the global 128px-variation switch (default true) even when an
	// assertion exits the test early.
	struct CScoped128Variations
	{
		bool Previous;
		explicit CScoped128Variations(bool enable)
			: Previous(CMaterialTextureDef::use128Variations())
		{
			CMaterialTextureDef::setUse128Variations(enable);
		}
		~CScoped128Variations()
		{
			CMaterialTextureDef::setUse128Variations(Previous);
		}
	};
}

TEST(DynworldMaterialDefinition, BindSplitsVariationsByResolution)
{
	CTileBank bank;
	const sint tileSetIndex = bank.addTileSet("test");
	CTileSet* tileSet = bank.getTileSet(tileSetIndex);
	ASSERT_NE(tileSet, nullptr);

	addTile128(bank, *tileSet, "j-falaisejungle-128-a-01.dds");
	addTile256(bank, *tileSet, "j-falaisejungle-256-a-01.dds");
	addTile256(bank, *tileSet, "j-falaisejungle-256-a-02.dds");
	addTile128(bank, *tileSet, "other-128.dds");
	bank.computeXRef();

	CMaterialTextureSet set;
	set.m_biomeId = 0;
	set.m_textures.push_back(CMaterialTextureDef("j-falaisejungle"));
	set.bindMaterials(bank);

	ASSERT_EQ(set.m_textures.size(), 1u);
	const CMaterialTextureDef& def = set.m_textures[0];
	EXPECT_EQ(def.m_variations.size(), 3u);
	EXPECT_EQ(def.m_variations256.size(), 2u);

	// The mixed family has one candidate per 256px tile plus one 128px atlas.
	EXPECT_TRUE(def.pickPool() == def.m_variations);
	EXPECT_EQ(def.variationCount(), 3u);
	EXPECT_EQ(def.pickVariation(0), def.m_variations[1]);
	EXPECT_EQ(def.pickVariation(1), def.m_variations[2]);
	EXPECT_EQ(def.pickVariation(2), def.m_variations[0]);
	EXPECT_EQ(def.pickVariation(3), def.m_variations[1]); // wraps per effective candidates
	EXPECT_NE(def.pickVariation(0), def.pickVariation(1));
	EXPECT_NE(def.pickVariation(1), def.pickVariation(2));
	EXPECT_EQ(CMaterialTextureDef::tilePixelSize(bank, def.m_variations[0]), 128u);
	EXPECT_EQ(CMaterialTextureDef::tilePixelSize(bank, def.m_variations[1]), 256u);
	EXPECT_EQ(CMaterialTextureDef::tilePixelSize(bank, def.m_variations[2]), 256u);
}

TEST(DynworldMaterialDefinition, RebindDoesNotAccumulateVariations)
{
	CTileBank bank;
	const sint tileSetIndex = bank.addTileSet("test");
	CTileSet* tileSet = bank.getTileSet(tileSetIndex);
	ASSERT_NE(tileSet, nullptr);

	addTile256(bank, *tileSet, "j-falaisejungle-256-a-01.dds");
	bank.computeXRef();

	CMaterialTextureSet set;
	set.m_biomeId = 0;
	set.m_textures.push_back(CMaterialTextureDef("j-falaisejungle"));
	set.bindMaterials(bank);
	set.bindMaterials(bank);
	set.bindMaterials(bank);

	ASSERT_EQ(set.m_textures.size(), 1u);
	EXPECT_EQ(set.m_textures[0].m_variations.size(), 1u);
	EXPECT_EQ(set.m_textures[0].m_variations256.size(), 1u);
}

TEST(DynworldMaterialDefinition, FallsBackTo128WhenNo256Variant)
{
	CTileBank bank;
	const sint tileSetIndex = bank.addTileSet("test");
	CTileSet* tileSet = bank.getTileSet(tileSetIndex);
	ASSERT_NE(tileSet, nullptr);

	addTile128(bank, *tileSet, "other-128.dds");
	bank.computeXRef();

	CMaterialTextureSet set;
	set.m_biomeId = 0;
	set.m_textures.push_back(CMaterialTextureDef("other"));
	set.bindMaterials(bank);

	ASSERT_EQ(set.m_textures.size(), 1u);
	const CMaterialTextureDef& def = set.m_textures[0];
	EXPECT_EQ(def.m_variations.size(), 1u);
	EXPECT_TRUE(def.m_variations256.empty());
	EXPECT_EQ(def.pickVariation(1234u), def.m_variations[0]);
}

TEST(DynworldMaterialDefinition, MixedFamilyPatchAtlasUsesAllFour128Variants)
{
	CTileBank bank;
	const sint tileSetIndex = bank.addTileSet("test");
	CTileSet* tileSet = bank.getTileSet(tileSetIndex);
	ASSERT_NE(tileSet, nullptr);

	addTile128(bank, *tileSet, "j-test-128-a-01.dds");
	addTile128(bank, *tileSet, "j-test-128-a-02.dds");
	addTile128(bank, *tileSet, "j-test-128-a-03.dds");
	addTile128(bank, *tileSet, "j-test-128-a-04.dds");
	addTile256(bank, *tileSet, "j-test-256-a-01.dds");
	addTile256(bank, *tileSet, "j-test-256-a-02.dds");
	bank.computeXRef();

	CMaterialTextureSet set;
	set.m_biomeId = 0;
	set.m_textures.push_back(CMaterialTextureDef("j-test"));
	set.bindMaterials(bank);

	const CMaterialTextureDef& def = set.m_textures[0];
	const std::vector<uint16>& pool = def.pickPool();
	ASSERT_EQ(pool.size(), 6u);
	ASSERT_EQ(def.variationCount(), 3u);

	uint16 tiles[4];
	EXPECT_FALSE(def.pickPatchAtlasTiles(bank, 0, tiles));
	EXPECT_FALSE(def.pickPatchAtlasTiles(bank, 1, tiles));
	ASSERT_TRUE(def.pickPatchAtlasTiles(bank, 2, tiles));
	EXPECT_EQ(tiles[0], pool[0]);
	EXPECT_EQ(tiles[1], pool[1]);
	EXPECT_EQ(tiles[2], pool[2]);
	EXPECT_EQ(tiles[3], pool[3]);

	// The mixed-family atlas is one fixed effective candidate; invalid indices reject.
	EXPECT_FALSE(def.pickPatchAtlasTiles(bank, 3, tiles));
	EXPECT_FALSE(def.pickPatchAtlasTiles(bank, 99, tiles));
}

TEST(DynworldMaterialDefinition, MixedFour128AndTen256UseOneAtlasCandidate)
{
	CTileBank bank;
	const sint tileSetIndex = bank.addTileSet("test");
	CTileSet* tileSet = bank.getTileSet(tileSetIndex);
	ASSERT_NE(tileSet, nullptr);

	for (uint i = 0; i < 4; ++i)
		addTile128(bank, *tileSet, "j-frequency-128-a-" + std::to_string(i) + ".dds");
	for (uint i = 0; i < 10; ++i)
		addTile256(bank, *tileSet, "j-frequency-256-a-" + std::to_string(i) + ".dds");
	bank.computeXRef();

	CMaterialTextureSet set;
	set.m_biomeId = 0;
	set.m_textures.push_back(CMaterialTextureDef("j-frequency"));
	set.bindMaterials(bank);

	const CMaterialTextureDef& def = set.m_textures[0];
	ASSERT_EQ(def.m_variations.size(), 14u);
	ASSERT_EQ(def.m_variations256.size(), 10u);
	ASSERT_EQ(def.variationCount(), 11u);

	uint atlasCandidates = 0;
	uint16 atlasTiles[4];
	for (uint i = 0; i < def.variationCount(); ++i)
	{
		EXPECT_EQ(def.pickVariationIndex(i), i);
		const bool isAtlas = def.pickPatchAtlasTiles(bank, i, atlasTiles);
		if (isAtlas)
		{
			++atlasCandidates;
			EXPECT_EQ(i, 10u);
			EXPECT_EQ(def.pickVariation(i), def.m_variations[0]);
			for (uint q = 0; q < 4; ++q)
				EXPECT_EQ(atlasTiles[q], def.m_variations[q]);
		}
		else
		{
			EXPECT_EQ(def.pickVariation(i), def.m_variations256[i]);
		}
	}
	EXPECT_EQ(atlasCandidates, 1u);
}

TEST(DynworldMaterialDefinition, PatchAtlasCyclesWhenFewerThanFour128Variants)
{
	CTileBank bank;
	const sint tileSetIndex = bank.addTileSet("test");
	CTileSet* tileSet = bank.getTileSet(tileSetIndex);
	ASSERT_NE(tileSet, nullptr);

	addTile128(bank, *tileSet, "j-sparse-128-a-01.dds");
	addTile128(bank, *tileSet, "j-sparse-128-a-02.dds");
	addTile256(bank, *tileSet, "j-sparse-256-a-01.dds");
	bank.computeXRef();

	CMaterialTextureSet set;
	set.m_biomeId = 0;
	set.m_textures.push_back(CMaterialTextureDef("j-sparse"));
	set.bindMaterials(bank);

	const CMaterialTextureDef& def = set.m_textures[0];
	const std::vector<uint16>& pool = def.pickPool();
	ASSERT_EQ(pool.size(), 3u);
	ASSERT_EQ(def.variationCount(), 2u);

	uint16 tiles[4];
	EXPECT_FALSE(def.pickPatchAtlasTiles(bank, 0, tiles));
	ASSERT_TRUE(def.pickPatchAtlasTiles(bank, 1, tiles));
	EXPECT_EQ(tiles[0], pool[0]);
	EXPECT_EQ(tiles[1], pool[1]);
	EXPECT_EQ(tiles[2], pool[0]);
	EXPECT_EQ(tiles[3], pool[1]);
	EXPECT_FALSE(def.pickPatchAtlasTiles(bank, 2, tiles));
}

TEST(DynworldMaterialDefinition, Disable128RestoresLegacy256PoolAndNoAtlas)
{
	CTileBank bank;
	const sint tileSetIndex = bank.addTileSet("test");
	CTileSet* tileSet = bank.getTileSet(tileSetIndex);
	ASSERT_NE(tileSet, nullptr);

	addTile128(bank, *tileSet, "j-legacy-128-a-01.dds");
	addTile128(bank, *tileSet, "j-legacy-128-a-02.dds");
	addTile256(bank, *tileSet, "j-legacy-256-a-01.dds");
	addTile256(bank, *tileSet, "j-legacy-256-a-02.dds");
	bank.computeXRef();

	CMaterialTextureSet set;
	set.m_biomeId = 0;
	set.m_textures.push_back(CMaterialTextureDef("j-legacy"));
	set.bindMaterials(bank);

	const CMaterialTextureDef& def = set.m_textures[0];
	ASSERT_EQ(def.m_variations.size(), 4u);
	ASSERT_EQ(def.m_variations256.size(), 2u);

	// Default: one atlas candidate follows the two direct 256px candidates.
	EXPECT_TRUE(CMaterialTextureDef::use128Variations());
	EXPECT_TRUE(def.pickPool() == def.m_variations);
	uint16 tiles[4];
	EXPECT_FALSE(def.pickPatchAtlasTiles(bank, 0, tiles));
	EXPECT_FALSE(def.pickPatchAtlasTiles(bank, 1, tiles));
	EXPECT_TRUE(def.pickPatchAtlasTiles(bank, 2, tiles));

	// Disabled: legacy 256px-only pool, no atlas composition.
	{
		CScoped128Variations disable128(false);
		EXPECT_FALSE(CMaterialTextureDef::use128Variations());
		EXPECT_TRUE(def.pickPool() == def.m_variations256);
		EXPECT_EQ(def.pickVariation(0), def.m_variations256[0]);
		EXPECT_EQ(def.pickVariation(1), def.m_variations256[1]);
		EXPECT_EQ(def.pickVariation(2), def.m_variations256[0]);
		EXPECT_FALSE(def.pickPatchAtlasTiles(bank, 0, tiles));
	}

	// A family without any 256px tile still falls back to its 128px pool, but
	// the legacy toggle also suppresses the 128px patch atlas.
	CMaterialTextureDef only128("j-only128");
	{
		CTileBank bank128;
		const sint ts = bank128.addTileSet("test");
		CTileSet* set128 = bank128.getTileSet(ts);
		ASSERT_NE(set128, nullptr);
		addTile128(bank128, *set128, "j-only128-128-a-01.dds");
		bank128.computeXRef();
		CMaterialTextureSet onlySet;
		onlySet.m_biomeId = 0;
		onlySet.m_textures.push_back(only128);
		onlySet.bindMaterials(bank128);
		const CMaterialTextureDef& bound = onlySet.m_textures[0];
		EXPECT_TRUE(bound.m_variations256.empty());

		CScoped128Variations disable128(false);
		EXPECT_TRUE(bound.pickPool() == bound.m_variations);
		EXPECT_EQ(bound.pickVariation(0), bound.m_variations[0]);
		uint16 onlyTiles[4];
		EXPECT_FALSE(bound.pickPatchAtlasTiles(bank128, 0, onlyTiles));
	}
}

TEST(DynworldMaterialDefinition, UnboundVariationIsInvalid)
{
	const CMaterialTextureDef def("never-bound");
	EXPECT_EQ(def.pickVariation(0), 0xFFFFu);
}

// Real smallbanks re-declare the same diffuse bitmap once per alpha-noise
// transition variant (each a distinct CTile with the same diffuse file), and
// those duplicates come first in bank order. The variation lattice only reads
// the first slots of the pool, so duplicates must not enter it: the pool holds
// one entry per distinct image.
TEST(DynworldMaterialDefinition, BindDeduplicatesSharedDiffuseBitmaps)
{
	CTileBank bank;
	const sint tileSetIndex = bank.addTileSet("test");
	CTileSet* tileSet = bank.getTileSet(tileSetIndex);
	ASSERT_NE(tileSet, nullptr);

	// Simulates the real bank layout: a run of duplicate 128 entries first
	// (alpha-noise re-declarations), then the distinct 256 tiles.
	addTile128(bank, *tileSet, "j-terrejungle-128-a-01.dds");
	addTile128(bank, *tileSet, "j-terrejungle-128-a-01.dds");
	addTile128(bank, *tileSet, "j-terrejungle-128-a-02.dds");
	addTile128(bank, *tileSet, "j-terrejungle-128-a-01.dds");
	addTile256(bank, *tileSet, "j-terrejungle-256-a-01.dds");
	addTile256(bank, *tileSet, "j-terrejungle-256-a-02.dds");
	addTile256(bank, *tileSet, "j-terrejungle-256-a-01.dds");
	bank.computeXRef();

	CMaterialTextureSet set;
	set.m_biomeId = 0;
	set.m_textures.push_back(CMaterialTextureDef("j-terrejungle"));
	set.bindMaterials(bank);

	const CMaterialTextureDef& def = set.m_textures[0];
	ASSERT_EQ(def.m_variations.size(), 4u); // 2x 128 + 2x 256 distinct images
	EXPECT_EQ(def.m_variations256.size(), 2u);
	// The duplicate 128 diffuse collapsed to its first bank entry; the two
	// 128 variants together occupy one candidate beside the two 256 variants.
	EXPECT_TRUE(def.pickPool() == def.m_variations);
	EXPECT_EQ(def.variationCount(), 3u);
	EXPECT_EQ(def.pickVariation(0), def.m_variations[2]);
	EXPECT_EQ(def.pickVariation(1), def.m_variations[3]);
	EXPECT_EQ(def.pickVariation(2), def.m_variations[0]);
	EXPECT_NE(def.pickVariation(1), def.pickVariation(0));
	EXPECT_EQ(def.m_variations256.size(), 2u);
}

// The legacy bed banks carry 256 tiles the XRef type doesn't classify as
// _256x256 (undefined or mis-typed), which emptied the 256 pool for entire
// biomes at runtime. The -256- filename token classifies them as a fallback.
TEST(DynworldMaterialDefinition, BindClassifies256ByNameTokenWithoutXRef)
{
	CTileBank bank;
	const sint tileSetIndex = bank.addTileSet("test");
	CTileSet* tileSet = bank.getTileSet(tileSetIndex);
	ASSERT_NE(tileSet, nullptr);

	// Declared as a 128 tile: its XRef type is _128x256... actually
	// _128x128 — NOT _256x256 — but the name carries the -256- token.
	addTile128(bank, *tileSet, "f-desert-256-a-01.tga");
	bank.computeXRef();

	int tSet = -1, number = -1;
	CTileBank::TTileType type = CTileBank::undefined;
	bank.getTileXRef(0, tSet, number, type);
	EXPECT_NE(type, CTileBank::_256x256);

	CMaterialTextureSet set;
	set.m_biomeId = 0;
	set.m_textures.push_back(CMaterialTextureDef("f-desert"));
	set.bindMaterials(bank);

	const CMaterialTextureDef& def = set.m_textures[0];
	ASSERT_EQ(def.m_variations.size(), 1u);
	ASSERT_EQ(def.m_variations256.size(), 1u); // classified by name token
	EXPECT_TRUE(def.pickPool() == def.m_variations);
	EXPECT_EQ(def.pickVariation(0), def.m_variations[0]);
	EXPECT_EQ(CMaterialTextureDef::tilePixelSize(bank, def.m_variations[0]), 256u);
}

TEST(DynworldMaterialDefinition, BindExtractsTilesetAlphaSetAndDisplacements)
{
	CTileBank bank;
	const sint tileSetIndex = bank.addTileSet("falaisejungle");
	CTileSet* tileSet = bank.getTileSet(tileSetIndex);
	ASSERT_NE(tileSet, nullptr);

	addTile256(bank, *tileSet, "j-falaisejungle-256-a-01.dds");
	CTileBorder border;
	tileSet->setTileTransition(CTileSet::first, "j-transition-test.dds", CTile::diffuse, bank, border);
	tileSet->setTileTransitionAlpha(CTileSet::first,
		"jungle/transitions/alphanoise_c/alpha_noise_07.png", bank, border, 2);

	const uint displacementIndex = bank.getDisplacementMap("displace/j-falaisejungle-noise01.png");
	tileSet->setDisplacement(CTileSet::FirstDisplace,
		"displace/j-falaisejungle-noise01.png", bank);
	bank.computeXRef();

	CMaterialTextureSet set;
	set.m_biomeId = 0;
	set.m_textures.push_back(CMaterialTextureDef("j-falaisejungle"));
	set.bindMaterials(bank);

	const CMaterialTextureDef& def = set.m_textures[0];
	ASSERT_EQ(def.m_variations.size(), 1u);
	EXPECT_EQ(def.m_tileSetIndex, tileSetIndex);
	EXPECT_EQ(def.m_tileSetName, "falaisejungle");
	EXPECT_EQ(def.m_alphaSetName, "C");
	ASSERT_FALSE(def.m_displacementMapIndices.empty());
	EXPECT_NE(std::find(def.m_displacementMapIndices.begin(), def.m_displacementMapIndices.end(), displacementIndex),
		def.m_displacementMapIndices.end());
	ASSERT_FALSE(def.m_displacementMapNames.empty());
	EXPECT_NE(std::find(def.m_displacementMapNames.begin(), def.m_displacementMapNames.end(),
		"displace/j-falaisejungle-noise01.png"), def.m_displacementMapNames.end());
}

TEST(DynworldMaterialDefinition, TransitionMaskRelativeNameIsSeasonAware)
{
	CMaterialTextureDef def("j-falaisejungle");
	def.m_alphaSetName = "C";
	def.m_alphaMaskId = 13;

	EXPECT_EQ(def.transitionMaskRelativeName("jungle", ""),
		"jungle/transitions/alphanoisec/alpha_noisec_13.png");
	EXPECT_EQ(def.transitionMaskRelativeName("jungle", "_Su"),
		"jungle_su/transitions/alphanoisec/alpha_noisec_13_su.png");
	EXPECT_EQ(def.transitionMaskRelativeName("jungle_su", "_Au"),
		"jungle_au/transitions/alphanoisec/alpha_noisec_13_au.png");
}
