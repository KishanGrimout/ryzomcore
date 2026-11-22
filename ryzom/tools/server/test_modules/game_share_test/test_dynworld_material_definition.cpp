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

	// pickPool prefers the 256px tiles (128px reuse suspended 2026-11-22):
	// distinct seeds below the 256-pool size map to distinct 256 tiles.
	EXPECT_EQ(def.pickVariation(0), def.m_variations256[0]);
	EXPECT_EQ(def.pickVariation(1), def.m_variations256[1]);
	EXPECT_EQ(def.pickVariation(2), def.m_variations256[0]); // wraps per 256-pool size
	EXPECT_NE(def.pickVariation(0), def.pickVariation(1));
	EXPECT_TRUE(def.pickPool() == def.m_variations256);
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
	// pickPool is the 256 subset (preferred); every slot below its size
	// reaches a distinct image: the duplicated 128 bitmap collapsed to its
	// first bank entry, and no slot returns a second re-declaration of
	// image 0.
	EXPECT_TRUE(def.pickPool() == def.m_variations256);
	EXPECT_EQ(def.pickVariation(0), def.m_variations256[0]);
	EXPECT_EQ(def.pickVariation(1), def.m_variations256[1]);
	EXPECT_NE(def.pickVariation(1), def.pickVariation(0));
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
	EXPECT_TRUE(def.pickPool() == def.m_variations256);
	EXPECT_EQ(def.pickVariation(0), def.m_variations256[0]);
}

// Every cfg base name of a biome must participate in the variation pool:
// the merged pool concatenates the pick pools (256-preferred per name) of
// ALL defs in cfg order. Regression for the "only m_textures[0] renders"
// legacy behavior (e.g. Desert SawDust: f-desert + f-desertalternatif).
TEST(DynworldMaterialDefinition, BindsMergedPoolAcrossBaseNames)
{
	CTileBank bank;
	const sint tileSetIndex = bank.addTileSet("test");
	CTileSet* tileSet = bank.getTileSet(tileSetIndex);
	ASSERT_NE(tileSet, nullptr);

	// f-desert simile: 256 tiles; f-desertalternatif simile: 256 tiles too.
	addTile256(bank, *tileSet, "f-desert-256-a-01.tga");
	addTile256(bank, *tileSet, "f-desert-256-a-02.tga");
	addTile256(bank, *tileSet, "f-desertalternatif-256-a-01.tga");
	addTile256(bank, *tileSet, "f-desertalternatif-256-a-02.tga");
	// 128 tiles of the second name must NOT enter a 256-capable merged pool.
	addTile128(bank, *tileSet, "f-desertalternatif-128-a-01.tga");
	bank.computeXRef();

	CMaterialTextureSet set;
	set.m_biomeId = 0;
	set.m_textures.push_back(CMaterialTextureDef("f-desert"));
	set.m_textures.push_back(CMaterialTextureDef("f-desertalternatif"));
	set.bindMaterials(bank);

	ASSERT_EQ(set.m_textures.size(), 2u);
	ASSERT_EQ(set.m_textures[0].m_variations256.size(), 2u);
	ASSERT_EQ(set.m_textures[1].m_variations256.size(), 2u);

	// Merged pool = [f-desert 256s..., f-desertalternatif 256s...] in cfg
	// order: every slot below its size reaches a distinct tile, spanning
	// both base names.
	ASSERT_EQ(set.m_variationPool.size(), 4u);
	EXPECT_EQ(set.m_variationPool[0], set.m_textures[0].m_variations256[0]);
	EXPECT_EQ(set.m_variationPool[1], set.m_textures[0].m_variations256[1]);
	EXPECT_EQ(set.m_variationPool[2], set.m_textures[1].m_variations256[0]);
	EXPECT_EQ(set.m_variationPool[3], set.m_textures[1].m_variations256[1]);

	// Second name 128-only family: its full pool joins the merge.
	CTileBank bank2;
	const sint ts2 = bank2.addTileSet("test2");
	CTileSet* tileSet2 = bank2.getTileSet(ts2);
	ASSERT_NE(tileSet2, nullptr);
	addTile128(bank2, *tileSet2, "f-desert-256-a-01.tga");
	addTile128(bank2, *tileSet2, "f-soldesert-128-a-01.tga");
	addTile128(bank2, *tileSet2, "f-soldesert-128-a-02.tga");
	bank2.computeXRef();

	CMaterialTextureSet set2;
	set2.m_biomeId = 0;
	set2.m_textures.push_back(CMaterialTextureDef("f-desert"));
	set2.m_textures.push_back(CMaterialTextureDef("f-soldesert"));
	set2.bindMaterials(bank2);

	// f-desert (128 only) contributes its full pool; f-soldesert too.
	ASSERT_EQ(set2.m_variationPool.size(), 3u);
	EXPECT_EQ(set2.m_variationPool[0], set2.m_textures[0].m_variations[0]);
	EXPECT_EQ(set2.m_variationPool[1], set2.m_textures[1].m_variations[0]);
	EXPECT_EQ(set2.m_variationPool[2], set2.m_textures[1].m_variations[1]);

	// Rebind rebuilds the merged pool without accumulation.
	set2.bindMaterials(bank2);
	EXPECT_EQ(set2.m_variationPool.size(), 3u);
}
