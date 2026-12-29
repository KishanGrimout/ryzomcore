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
		: m_baseName(baseName) {}
	std::string m_baseName;
	std::vector<uint16> m_variations; // TileBank tile indices (all resolutions)
	std::vector<uint16> m_variations256; // Subset of m_variations using 256x256 tiles

	/// The pool the variation selection draws from: the full deduplicated
	/// pool, 128px and 256px tiles mixed (docs/DYNWORLD_LANDSCAPE_DIFFUSE_PLAN.md
	/// D3), unless the 128px variants are disabled for diagnostics (see
	/// use128Variations): then the legacy 256px-only pool is preferred when
	/// non-empty, falling back to the full pool for families with no 256px
	/// tile. The per-tile world repeat correction (tilePixels / TextureDensity,
	/// staged in the vertex repeat factor) makes both resolutions render at
	/// the same pixel density, so no 256px preference is needed in normal use.
	/// pickVariation, the carve-time fold count and the debug-view index must
	/// all read THIS same pool (same-pool invariant, see CRegionMesh::initMesh).
	const std::vector<uint16>& pickPool() const
	{
		if (!s_use128Variations && !m_variations256.empty())
			return m_variations256;
		return m_variations;
	}

	/// Global diagnostic switch for 128px diffuse variations (default true).
	/// true : merged 128+256 pool; 128px picks compose the 2x2 patch atlas.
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

	/// Ordered 128px tiles for the 2x2 patch atlas of pickPool()[pickPoolIndex].
	/// Returns false when the picked tile is not a 128px tile (256px tiles bind
	/// directly). Otherwise fills outTiles[0..3] with the family's 128px
	/// variants cyclically starting at the picked variant, so a 1 m patch at
	/// the default density shows four different 128px variants and adjacent
	/// variation slots rotate the quadrant arrangement. Families with fewer
	/// than four 128px variants cycle/repeat the available ones.
	bool pickPatchAtlasTiles(const NL3D::CTileBank& tileBank, uint32 pickPoolIndex, uint16 outTiles[4]) const;

	/// Pick the tile to render for a texture-variation slot. Draws from
	/// pickPool(). Distinct seeds below the candidate count map to distinct
	/// tiles, so callers use the spatial variation slot index as seed (see
	/// CRegionMesh texture variation grouping: neighbors differ by seed,
	/// hence never repeat the same tile). Returns 0xFFFF when nothing is
	/// bound.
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
