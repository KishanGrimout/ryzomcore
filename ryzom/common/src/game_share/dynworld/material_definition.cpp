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

#include <algorithm>
#include <cctype>
#include <cstring>
#include <cstdio>
#include <set>

using namespace NLMISC;
using namespace NL3D;

// Include material_library.h here to access CMaterialLibrary methods
#include "material_library.h"

bool CMaterialTextureDef::s_use128Variations = true;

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

uint CMaterialTextureDef::tilePixelSize(const CTileBank& tileBank, uint16 tileIndex)
{
	const CTile* tile = tileBank.getTile(tileIndex);
	if (tile == nullptr)
		return 128u;
	const std::string& tileFilename = tile->getRelativeFileName(CTile::diffuse);
	int tileSet = -1, number = -1;
	CTileBank::TTileType type = CTileBank::undefined;
	tileBank.getTileXRef((int)tileIndex, tileSet, number, type);
	if (type == CTileBank::_256x256
		|| tileFilename.find("-256-") != std::string::npos)
		return 256u;
	return 128u;
}

std::string CMaterialTextureDef::transitionMaskRelativeName(const std::string& ecoName, const std::string& seasonPostfix) const
{
	if (ecoName.empty() || m_alphaSetName.empty())
		return std::string();

	std::string eco = ecoName;
	for (const char* suffix : {"_sp", "_su", "_au", "_wi"})
	{
		const size_t length = eco.size();
		const size_t suffixLength = strlen(suffix);
		if (length >= suffixLength && eco.compare(length - suffixLength, suffixLength, suffix) == 0)
		{
			eco.resize(length - suffixLength);
			break;
		}
	}

	std::string season;
	if (!seasonPostfix.empty())
	{
		season = seasonPostfix;
		for (char& c : season)
			c = (char)std::tolower((unsigned char)c);
		if (!season.empty() && season[0] == '_')
			season.erase(0, 1);
	}

	char id[3];
	snprintf(id, sizeof(id), "%02u", (uint)m_alphaMaskId);
	const char setLetter = (char)std::tolower((unsigned char)m_alphaSetName[0]);
	std::string folder = "transitions/alphanoise" + std::string(1, setLetter);
	std::string file;
	if (setLetter == 'a')
		file = std::string("alpha_noise_") + id;
	else
		file = std::string("alpha_noise") + setLetter + std::string("_") + id;

	std::string seasonalEco = eco;
	if (!season.empty())
		seasonalEco += "_" + season;
	std::string path = seasonalEco + "/" + folder + "/" + file;
	if (!season.empty())
		path += "_" + season;
	path += ".png";
	return path;
}

uint CMaterialTextureDef::variationCount() const
{
	const std::vector<uint16>& pool = pickPool();
	if (pool.empty())
		return 0;
	if (!s_use128Variations || m_variations256.empty())
		return pool.size();

	// In a mixed-resolution family the full 128px set is represented by one
	// atlas candidate; every 256px diffuse remains an independent candidate.
	return m_variations256.size() + (m_variations.size() > m_variations256.size() ? 1u : 0u);
}

uint CMaterialTextureDef::pickVariationIndex(uint32 seed) const
{
	const uint count = variationCount();
	return count == 0 ? 0u : seed % count;
}

bool CMaterialTextureDef::pickPatchAtlasTiles(const CTileBank& tileBank, uint32 variationIndex, uint16 outTiles[4]) const
{
	if (outTiles == nullptr || !s_use128Variations)
		return false;

	std::vector<uint16> variants128;
	variants128.reserve(m_variations.size());
	for (uint16 tileIndex : m_variations)
	{
		if (std::find(m_variations256.begin(), m_variations256.end(), tileIndex) == m_variations256.end())
			variants128.push_back(tileIndex);
	}
	if (variants128.empty())
		return false;

	uint start = 0;
	if (!m_variations256.empty())
	{
		// Mixed families expose the atlas once, after all direct 256px picks.
		if (variationIndex != m_variations256.size())
			return false;
	}
	else
	{
		// With no 256px alternative, preserve the per-128-tile rotations.
		if (variationIndex >= variants128.size())
			return false;
		start = variationIndex;
	}

	(void)tileBank;
	// 2x2 quadrant order: TL, TR, BL, BR.
	for (uint q = 0; q < 4; ++q)
		outTiles[q] = variants128[(start + q) % variants128.size()];
	return true;
}

uint16 CMaterialTextureDef::pickVariation(uint32 seed) const
{
	const uint index = pickVariationIndex(seed);
	if (variationCount() == 0)
		return 0xFFFFu;

	if (!s_use128Variations && !m_variations256.empty())
		return m_variations256[index];

	if (s_use128Variations && !m_variations256.empty())
	{
		if (index < m_variations256.size())
			return m_variations256[index];
		// The atlas candidate is represented by the first distinct 128px tile.
		for (uint16 tileIndex : m_variations)
		{
			if (std::find(m_variations256.begin(), m_variations256.end(), tileIndex) == m_variations256.end())
				return tileIndex;
		}
	}

	return m_variations[index];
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
		matDef.m_tileSetIndex = -1;
		matDef.m_tileSetName.clear();
		matDef.m_alphaSetName.clear();
		matDef.m_displacementMapIndices.clear();
		matDef.m_displacementMapNames.clear();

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
				// Boundary check: the base name must extend to a '-' (or the
				// end of the filename), so "f-desert" does not match
				// "f-desertalternatif" (nested base names in one bank).
				const char next = matDef.m_baseName.size() < tileFilename.size()
					? tileFilename[matDef.m_baseName.size()]
					: '\0';
				if (next != '\0' && next != '-')
					continue;
				if (!seenDiffuse.insert(tileFilename).second)
					continue;
				matDef.m_variations.push_back(ts);

				// 256 subset bookkeeping (debug/dump only since pickPool
				// merges resolutions again): same classification as
				// tilePixelSize — XRef type when the bank declares it, plus
				// the -256- filename token as fallback (legacy bed banks such
				// as desert.smallbank with f-desert-256-*.tga leave their 256
				// tiles with an undefined XRef type).
				if (CMaterialTextureDef::tilePixelSize(tileBank, (uint16)ts) == 256u)
					matDef.m_variations256.push_back(ts);
			}
		}

		if (matDef.m_variations.empty())
			continue;

		int tileSetIndex = -1;
		int number = -1;
		CTileBank::TTileType type = CTileBank::undefined;
		tileBank.getTileXRef(matDef.m_variations[0], tileSetIndex, number, type);
		if (tileSetIndex < 0 || tileSetIndex >= tileBank.getTileSetCount())
			continue;

		matDef.m_tileSetIndex = (sint)tileSetIndex;
		const CTileSet* tileSet = tileBank.getTileSet(tileSetIndex);
		matDef.m_tileSetName = tileSet->getName();

		for (sint transition = 0; transition < CTileSet::count; ++transition)
		{
			const CTileSetTransition* transitionTile = tileSet->getTransition(transition);
			if (transitionTile == nullptr)
				continue;
			const sint32 transitionIndex = transitionTile->getTile();
			if (transitionIndex < 0 || transitionIndex >= tileBank.getTileCount())
				continue;
			const CTile* alphaTile = tileBank.getTile(transitionIndex);
			if (alphaTile == nullptr)
				continue;
			const std::string& alphaName = alphaTile->getRelativeFileName(CTile::alpha);
			std::string folded;
			folded.reserve(alphaName.size());
			for (char c : alphaName)
				folded.push_back((char)std::tolower((unsigned char)c));
			if (folded.find("alphanoisea") != std::string::npos || folded.find("alphanoise_a") != std::string::npos)
				matDef.m_alphaSetName = "A";
			else if (folded.find("alphanoiseb") != std::string::npos || folded.find("alphanoise_b") != std::string::npos)
				matDef.m_alphaSetName = "B";
			else if (folded.find("alphanoise_c") != std::string::npos || folded.find("alphanoisec") != std::string::npos)
				matDef.m_alphaSetName = "C";
			else if (folded.find("alphanoise_d") != std::string::npos || folded.find("alphanoised") != std::string::npos)
				matDef.m_alphaSetName = "D";
			if (!matDef.m_alphaSetName.empty())
				break;
		}

		for (uint displacement = CTileSet::FirstDisplace; displacement <= CTileSet::LastDisplace; ++displacement)
		{
			const uint32 mapIndex = tileSet->getDisplacementTile((CTileSet::TDisplacement)displacement);
			if (mapIndex >= tileBank.getDisplacementMapCount())
				continue;
			const char* mapName = const_cast<CTileBank&>(tileBank).getDisplacementMap(mapIndex);
			if (mapName == nullptr || mapName[0] == '\0')
				continue;
			if (std::find(matDef.m_displacementMapIndices.begin(), matDef.m_displacementMapIndices.end(), mapIndex)
				!= matDef.m_displacementMapIndices.end())
				continue;
			matDef.m_displacementMapIndices.push_back(mapIndex);
			matDef.m_displacementMapNames.push_back(mapName);
		}
	}
}

void CMaterialTextureSet::bindMaterials(const CTileBank& tileBank)
{
	bindSet(m_textures, tileBank);
	bindSet(m_texturesSides, tileBank);
	bindSet(m_texturesTop, tileBank);
}
