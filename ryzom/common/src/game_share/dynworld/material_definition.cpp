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

#include "material_definition.h"
#include "nel/3d/tile_bank.h"

#include <set>

using namespace NLMISC;
using namespace NL3D;

// Include material_library.h here to access CMaterialLibrary methods
#include "material_library.h"

void CMaterialDefinition::initialize(const char* defFilename)
{
	try
	{
		std::string temp;
		m_config.load(defFilename, true);

		{
			CConfigFile::CVar& var = m_config.getVar("Name");
			m_name = var.asString();
		}

		{
			CConfigFile::CVar& var = m_config.getVar("Id");
			m_id = var.asInt();
		}

		{
			CConfigFile::CVar& var = m_config.getVar("DensityMin");
			m_densityMin = var.asInt();
		}

		{
			CConfigFile::CVar& var = m_config.getVar("DensityMax");
			m_densityMax = var.asInt();
		}

		CMaterialTextureSet* currentTextureSet = nullptr;
		m_textures.clear();
		try
		{
			CConfigFile::CVar& var = m_config.getVar("Textures");
			for (uint i = 0; i < var.size(); ++i)
			{
				temp = var.asString(i);
				if (temp.find("Env:") == 0)
				{
					uint biomeId = CMaterialLibrary::getInstance().getEnvironmentId(temp.c_str() + sizeof("Env:") - 1);
					currentTextureSet = getTextureSet(biomeId);
					if (currentTextureSet == nullptr)
					{
						CMaterialTextureSet newTextureSet;
						newTextureSet.m_biomeId = biomeId;
						m_textures.push_back(newTextureSet);
						currentTextureSet = &m_textures.back();
					}
				}
				else
				{
					nlassert(currentTextureSet != nullptr);
					currentTextureSet->m_textures.push_back(CMaterialTextureDef(var.asString(i)));
				}
			}
		}
		catch (...)
		{

		}

		try
		{
			CConfigFile::CVar& var = m_config.getVar("TexturesSides");
			for (uint i = 0; i < var.size(); ++i)
			{
				temp = var.asString(i);
				if (temp.find("Env:") == 0)
				{
					uint biomeId = CMaterialLibrary::getInstance().getEnvironmentId(temp.c_str() + sizeof("Env:") - 1);
					currentTextureSet = getTextureSet(biomeId);
					if (currentTextureSet == nullptr)
					{
						CMaterialTextureSet newTextureSet;
						newTextureSet.m_biomeId = biomeId;
						m_textures.push_back(newTextureSet);
						currentTextureSet = &m_textures.back();
					}
				}
				else
				{
					nlassert(currentTextureSet != nullptr);
					currentTextureSet->m_texturesSides.push_back(CMaterialTextureDef(var.asString(i)));
				}
			}
		}
		catch (...)
		{

		}

		try
		{
			CConfigFile::CVar& var = m_config.getVar("TexturesTop");
			for (uint i = 0; i < var.size(); ++i)
			{
				temp = var.asString(i);
				if (temp.find("Env:") == 0)
				{
					uint biomeId = CMaterialLibrary::getInstance().getEnvironmentId(temp.c_str() + sizeof("Env:") - 1);
					currentTextureSet = getTextureSet(biomeId);
					if (currentTextureSet == nullptr)
					{
						CMaterialTextureSet newTextureSet;
						newTextureSet.m_biomeId = biomeId;
						m_textures.push_back(newTextureSet);
						currentTextureSet = &m_textures.back();
					}
				}
				else
				{
					nlassert(currentTextureSet != nullptr);
					currentTextureSet->m_texturesTop.push_back(CMaterialTextureDef(var.asString(i)));
				}
			}
		}
		catch (...)
		{

		}
	}
	catch (...)
	{
		nlassert(0);
	}
}

void CMaterialDefinition::bindMaterials(const CTileBank& tileBank)
{
	for (uint i = 0; i < m_textures.size(); ++i)
	{
		m_textures[i].bindMaterials(tileBank);
	}
}

CMaterialTextureSet* CMaterialDefinition::getTextureSet(uint biomeId)
{
	for (uint i = 0; i < m_textures.size(); ++i)
	{
		if (m_textures[i].m_biomeId == biomeId)
		{
			return &m_textures[i];
		}
	}
	return nullptr;
}

const CMaterialTextureSet* CMaterialDefinition::getTextureSet(uint biomeId) const
{
	for (uint i = 0; i < m_textures.size(); ++i)
	{
		if (m_textures[i].m_biomeId == biomeId)
		{
			return &m_textures[i];
		}
	}
	return nullptr;
}

uint16 CMaterialTextureDef::pickVariation(uint32 seed) const
{
	// Draw from pickPool(): the 256px tiles when the family has any, the
	// full pool otherwise (128px reuse suspended 2026-11-22 by user
	// decision — see docs/DynLandscapeTextureVariations.md).
	if (pickPool().empty())
		return 0xFFFFu;
	return pickPool()[seed % pickPool().size()];
}

void CMaterialTextureSet::bindSet(std::vector<CMaterialTextureDef>& matSet, const CTileBank& tileBank)
{
	for (uint i = 0; i < matSet.size(); ++i)
	{
		CMaterialTextureDef& matDef = matSet[i];

		// Re-binding happens on every flushTiles / continent re-select: start
		// from scratch or stale indices from a previous bank layout would
		// accumulate (and could point at the wrong tiles after a bank change).
		matDef.m_variations.clear();
		matDef.m_variations256.clear();

		// The bank re-declares the same diffuse bitmap many times: each
		// tileSet carries the base tile once per alpha-noise transition
		// variant (and orientation entry), all sharing one diffuse file. In
		// bank order those duplicates come first, so a pool kept as-is holds
		// e.g. 124 entries for j-terrejungle but only 14 distinct images
		// (four 128px + ten 256px). The variation lattice selects slots
		// 0..groupCount-1 (16 here), i.e. it only ever reads the head of the
		// pool: with the duplicates left in, every family rendered only its
		// first handful of 128px bitmaps no matter how large the pool was.
		// Keep one pool entry per distinct image, first (lowest) bank index
		// wins.
		std::set<std::string> seenDiffuse;
		for (uint ts = 0; ts < tileBank.getTileCount(); ts++)
		{
			const CTile* tile = tileBank.getTile(ts);
			const std::string& tileFilename = tile->getRelativeFileName(CTile::diffuse);
			if (tileFilename.compare(0, matDef.m_baseName.size(), matDef.m_baseName) == 0)
			{
				// Boundary check: the character after the base name must be a
				// name delimiter (or end of name), so a nested base name
				// does not swallow a longer one's tiles ("f-desert" vs
				// "f-desertalternatif" both occur in the desert bank).
				const char next = matDef.m_baseName.size() < tileFilename.size()
					? tileFilename[matDef.m_baseName.size()]
					: '\0';
				if (next != '\0' && next != '-' && next != '_' && next != '.')
					continue;
				if (!seenDiffuse.insert(tileFilename).second)
					continue;
				matDef.m_variations.push_back(ts);

				int tileSet = -1, number = -1;
				CTileBank::TTileType type = CTileBank::undefined;
				tileBank.getTileXRef((int)ts, tileSet, number, type);
				// 256 classification: XRef type when the bank declares it,
				// plus the -256- filename token as fallback — the legacy bed
				// banks (e.g. desert.smallbank with f-desert-256-*.tga) leave
				// their 256 tiles with an undefined XRef type, which emptied
				// the 256 pool for entire biomes at runtime.
				if (type == CTileBank::_256x256
					|| tileFilename.find("-256-") != std::string::npos)
					matDef.m_variations256.push_back(ts);
			}
		}
	}
}

namespace
{
	// Merged variation pick pool: concatenate the pick pool (256px preferred,
	// full pool as fallback) of every bound base name, in cfg order. The
	// terrain variation slots draw from this, so ALL cfg base names of a
	// biome participate in the surface variety instead of just the first
	// (cfg order decides which tiles participate when the total exceeds the
	// slot cap). Base names are distinct filename prefixes, so no cross-def
	// dedup is needed (bindSet already dedups within a def).
	void buildVariationPool(const std::vector<CMaterialTextureDef>& defs, std::vector<uint16>& out)
	{
		out.clear();
		for (uint i = 0; i < defs.size(); ++i)
		{
			const std::vector<uint16>& pool = defs[i].pickPool();
			out.insert(out.end(), pool.begin(), pool.end());
		}
	}
}

void CMaterialTextureSet::bindMaterials(const CTileBank& tileBank)
{
	bindSet(m_textures, tileBank);
	bindSet(m_texturesSides, tileBank);
	bindSet(m_texturesTop, tileBank);
	buildVariationPool(m_textures, m_variationPool);
	buildVariationPool(m_texturesSides, m_variationSidesPool);
}
