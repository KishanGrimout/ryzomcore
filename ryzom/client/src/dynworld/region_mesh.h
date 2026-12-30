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

#ifndef REGION_MESH_HEADER
#define REGION_MESH_HEADER

#include "game_share/dynworld/region_mesh_interface.h"
#include "game_share/dynworld/vegetation_placement.h"

#include "nel/misc/aabbox.h"
#include "nel/3d/vertex_buffer.h"
#include "nel/3d/index_buffer.h"
#include "nel/3d/texture.h"

class CMaterialDefinition;

class CRegionSubMesh
{
	void getMappedIndices(uint* sourceIndex, uint* destIndices) const;

public:
	static const uint InvalidIndex = 0xFFFFFFFF;

	CRegionSubMesh() {}

	void reserve(uint verticesCount, uint indicesCount, Voxel::BiomeType biome, Voxel::MaterialType materialType);
	void addTriangle(uint* sourceIndices, const TDecodedVertex** vertices);
	void bindBuffers();

	std::vector<const TDecodedVertex*> m_vertices;
	std::vector<uint> m_indices;
	std::vector<uint> m_indicesMapping;

	NL3D::CVertexBuffer m_vb;
	NL3D::CIndexBuffer m_ib;
	Voxel::BiomeType m_materialBiome;
	Voxel::MaterialType m_materialType;

	// Debug: 0-based effective candidate index bound to this submesh (a 128px
	// atlas is one candidate in mixed families). Fold collisions and
	// region-seam repeats show as touching patches with the same index. Set by
	// bindRegionMeshTexture; -1 = unbound/no tile. Staged to the shaders in the
	// Empty channel .y (read as texCoord0.w by the variation-index debug view).
	float m_variationIndex;

	// World-space repeat correction of the bound tile: TextureDensity /
	// tilePixels (docs/DYNWORLD_LANDSCAPE_DIFFUSE_PLAN.md D1/D2). Set by
	// bindRegionMeshTexture; 1.0 = unchanged world scale. Staged per vertex
	// in the Empty channel .z and multiplied into the VP texture coords.
	float m_repeatFactor;

	// P1/P2: 1 when the submesh has a bound alpha mask, 0 otherwise.
	// Staged in the Empty/Tangent .w component and forwarded by texCoord1.w.
	float m_alphaMaskEnabled;

	NLMISC::CSmartPtr<NL3D::ITexture> DiffuseTop;
	NLMISC::CSmartPtr<NL3D::ITexture> DiffuseSide;
	NLMISC::CSmartPtr<NL3D::ITexture> AlphaMask;
	std::string m_alphaMaskPath;
};

class CRegionMesh : public IRegionMesh
{
	CRegionMesh(const CRegionMesh&) {}
	CRegionMesh& operator=(const CRegionMesh&) { return *this; }

public:
	static uint s_getSubMeshIndex(Voxel voxel);

	// --- Texture variation grouping ---
	// Breaks up the visible tiling by carving each (biome, material) surface
	// into texture-variant slots, one submesh per slot. Triangles land in a
	// slot through a *sheared lattice* of the world-space quantized cell:
	// slot = (A*cx + B*cy + C*cz) mod groups. With the default groups = 16
	// the per-region shear is a signed assignment of {2, 3, 4} (4 kept on
	// z): any nonempty signed subset sum of {2, 3, 4} lies in [-9, 9] \ {0},
	// so it is never 0 mod 16: ALL 26 neighbors of a cell (axis,
	// face-diagonal and corner) always land in a different slot -- unlike
	// arbitrary coefficients, which admit vanishing directions that line
	// same-slot cells up into visible diagonal stripes. Two adjacent patches
	// can never show the same texture while the material has at least
	// 'groups' variants. Within a family the slot is folded to the
	// material's real variant count at carve time (submesh count = variant
	// count). Cell boundaries are displaced by a smooth value-noise (world
	// space), so patches are organic, not squares; everything is a pure
	// function of world position, hence identical at every lod and
	// re-extraction.
	//
	// The texture itself is bound per slot (bindRegionMeshTexture uses the
	// slot index to select an effective candidate: each 256px tile is distinct,
	// while all 128px tiles form one atlas candidate in mixed families), so
	// adjacent slots use distinct candidates without per-surface state.
	static uint s_variationGroups;
	// Manual override of the variation cell side in lod0 voxels (1 lod0 voxel
	// = 0.5 m). 0 = automatic: the cell side follows the effective
	// TextureDensity so cell borders stay on the texture repeat grid.
	static uint s_variationCellVoxelsOverride;
	// Live override of the diffuse texture density in pixels per metre
	// (dyn_texturedensity debug command). 0 = use each environment's cfg
	// TextureDensity; > 0 applies to newly generated meshes.
	static float s_textureDensityOverride;

	/// Effective diffuse density (px/m) for a biome: live override, else the
	/// environment cfg TextureDensity, else the default.
	static float textureDensityForBiome(Voxel::BiomeType biome);
	/// World-space variation cell side in metres for a biome. Auto mode
	/// aligns the cell to the 256px-domain texture repeat grid: the smallest
	/// integer multiple of 256 / density that is at least 1 m (so 2 m at
	/// density 128, 4 m at 64, 1 m at 256 and above); a manual
	/// s_variationCellVoxelsOverride wins.
	static float variationCellMetersForBiome(Voxel::BiomeType biome);
	// Far lods keep a single slot per family (variation disabled there).
	// Clamping to >= 1 also guards mesh generation against a zero-sized
	// submesh array when the split is tuned off entirely.
	static uint s_variationGroupCount(uint meshLod) { return meshLod < 2 ? (s_variationGroups < 1u ? 1u : s_variationGroups) : 1; }

	CRegionMesh();
	virtual ~CRegionMesh();
	virtual void initMesh(const TDecodedMesh& mesh, uint meshLod, const NLMISC::CVectorI& worldOrigin) override;

	std::vector<CRegionSubMesh*> m_submeshes;
	NLMISC::CAABBox m_bv;
	float m_displayFactor;

	// Microvegetation placement geometry: computed worker-side
	// right after extraction, consumed by the commit phase when the mesh
	// becomes visible (P2). Follows the mesh lifecycle automatically (rebuilt
	// on every re-extraction, freed with the mesh).
	CDynVegetPlacementSet m_vegetPlacements;
};

class CSkirtRegionMesh : public IRegionMesh
{

};

#endif
