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

#ifndef MATERIAL_DEFINITION_HEADER
#define MATERIAL_DEFINITION_HEADER

#include "nel/misc/config_file.h"
#include "nel/3d/texture.h"

namespace NL3D
{
	class CTileBank;
	class CTile;
}

class CMaterialTextureDef
{
public:
	CMaterialTextureDef(const std::string& baseName)
		: m_baseName(baseName), m_tileSetIndex(-1), m_alphaMaskId(13) {}
	std::string m_baseName;
	std::vector<uint16> m_variations; // TileBank tile indices (all resolutions)
	std::vector<uint16> m_variations256; // Subset of m_variations using 256x256 tiles

	/// Bank-owned transition metadata resolved by CMaterialTextureSet::bindSet.
	/// m_alphaSetName is "A", "B", "C", or "D"; it is empty when no bank
	/// transition alpha could be identified.
	sint m_tileSetIndex;
	std::string m_tileSetName;
	std::string m_alphaSetName;
	uint32 m_alphaMaskId;
	std::string transitionMaskRelativeName(const std::string& ecoName, const std::string& seasonPostfix) const;
	std::vector<uint32> m_displacementMapIndices;
	std::vector<std::string> m_displacementMapNames;

	/// Raw deduplicated bank pool. In normal mode a mixed-resolution family
	/// treats all its 128px variants as one composed-atlas candidate, alongside
	/// each individual 256px tile; see variationCount()/pickVariationIndex().
	/// The diagnostic switch restores the legacy 256px-only pool when present.
	const std::vector<uint16>& pickPool() const
	{
		if (!s_use128Variations && !m_variations256.empty())
			return m_variations256;
		return m_variations;
	}

	/// Number of distinct spatial variation candidates. A mixed family gets
	/// one candidate for its 2x2 128px atlas plus one per 256px tile. A family
	/// containing only 128px tiles retains one candidate per tile so its atlas
	/// quadrant order can vary between slots. This is the count used by the
	/// mesh slot fold and must match pickVariationIndex().
	uint variationCount() const;

	/// Candidate index selected for a spatial variation seed (modulo
	/// variationCount()). This index is the variation identity used by debug
	/// coloring and pickPatchAtlasTiles().
	uint pickVariationIndex(uint32 seed) const;

	/// Global diagnostic switch for 128px diffuse variations (default true).
	/// true : one atlas candidate in a mixed family; 128px-only families retain
	///        their per-tile atlas rotations.
	/// false: legacy behavior — 256px-only pool when available, no patch atlas
	///        (128px tiles only render as a single-tile fallback for families
	///        without any 256px variant). Applies to newly generated meshes.
	static bool use128Variations() { return s_use128Variations; }
	static void setUse128Variations(bool enable) { s_use128Variations = enable; }

	/// Pixel width/height of a bank tile's diffuse bitmap: 256 when the bank
	/// XRef classifies it as _256x256 or its diffuse name carries the -256-
	/// token (legacy bed banks leave the XRef untyped), else 128.
	static uint tilePixelSize(const NL3D::CTileBank& tileBank, uint16 tileIndex);

	/// Side length of the composed 2x2 patch atlas (in pixels and in tiles).
	static const uint PatchAtlasSize = 2;
	static const uint PatchAtlasPixels = 256;

	/// Resolve an effective candidate index to its atlas tiles. Mixed families
	/// have one fixed 128px atlas candidate after their 256px candidates;
	/// 128px-only families rotate the quadrant order by candidate index.
	/// Returns false for direct 256px candidates or when atlas use is disabled.
	bool pickPatchAtlasTiles(const NL3D::CTileBank& tileBank, uint32 variationIndex, uint16 outTiles[4]) const;

	/// Pick the representative tile for a texture-variation slot. Mixed
	/// families return a 256px tile or the first 128px tile representing their
	/// composed atlas. Returns 0xFFFF when nothing is bound.
	uint16 pickVariation(uint32 seed) const;

private:
	static bool s_use128Variations;
};

class CMaterialTextureSet
{
	void bindSet(std::vector<CMaterialTextureDef>& matSet, const NL3D::CTileBank& tileBank);

public:	
	std::vector<CMaterialTextureDef> m_textures;
	std::vector<CMaterialTextureDef> m_texturesSides;
	std::vector<CMaterialTextureDef> m_texturesTop;

	uint m_biomeId;

	void bindMaterials(const NL3D::CTileBank& tileBank);
};

class CMaterialDefinition
{
public:
	void initialize(const char* defFilename);
	void bindMaterials(const NL3D::CTileBank& tileBank);

	const char* getName() const { return m_name.c_str(); }
	uint getId() const { return m_id; }
	CMaterialTextureSet* getTextureSet(uint biomeId);
	const CMaterialTextureSet* getTextureSet(uint biomeId) const;

private:
	NLMISC::CConfigFile m_config;

	std::string m_name;
	uint m_id;

	uint8 m_densityMin;
	uint8 m_densityMax;

	std::vector<CMaterialTextureSet> m_textures;
};

// Forward declaration to break circular dependency
class CMaterialLibrary;

#endif
