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

	/// The pool the variation selection draws from: the 256px tiles when the
	/// family has any (crisper at the shared 1 m repeat; 128px reuse suspended
	/// 2026-11-22 by user decision), falling back to the full pool for
	/// families/banks without 256px tiles. pickVariation, the carve-time fold
	/// count and the debug-view index must all read THIS same pool
	/// (same-pool invariant, see CRegionMesh::initMesh).
	const std::vector<uint16>& pickPool() const
	{
		return m_variations256.empty() ? m_variations : m_variations256;
	}

	/// Pick the tile to render for a texture-variation slot. Draws from
	/// pickPool(). Distinct seeds below the candidate count map to distinct
	/// tiles, so callers use the spatial variation slot index as seed (see
	/// CRegionMesh texture variation grouping: neighbors differ by seed,
	/// hence never repeat the same tile). Returns 0xFFFF when nothing is
	/// bound.
	uint16 pickVariation(uint32 seed) const;
};

class CMaterialTextureSet
{
	void bindSet(std::vector<CMaterialTextureDef>& matSet, const NL3D::CTileBank& tileBank);

public:
	std::vector<CMaterialTextureDef> m_textures;
	std::vector<CMaterialTextureDef> m_texturesSides;
	std::vector<CMaterialTextureDef> m_texturesTop;

	/// Merged variation pick pool: the pickPool() of EVERY bound base name of
	/// this set (m_textures, in cfg order) concatenated. This is the pool the
	/// terrain variation slots index into, so every cfg base name participates
	/// in the surface variety (the legacy renderer only ever rendered the
	/// first). Slot s < W <= size() maps to m_variationPool[s] directly.
	std::vector<uint16> m_variationPool;
	/// Same merge for the side-face list (the slot count comes from the top
	/// pool, so bind-time folding applies when the sides pool is smaller).
	std::vector<uint16> m_variationSidesPool;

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
