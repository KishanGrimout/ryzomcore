// DynWorld - based on 'Ryzom - MMORPG Framework <http://dev.ryzom.com/projects/ryzom/>'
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

#ifndef CL_DYN_LANDSCAPE_H
#define CL_DYN_LANDSCAPE_H

#include "nel/misc/smart_ptr.h"
#include "nel/3d/landscape.h"
#include "nel/3d/material.h"
#include "nel/3d/vegetable_def.h"

#include "game_share/dynworld/map_sector.h"
#include "game_share/dynworld/material_definition.h"
#include "game_share/dynworld/environment_definition.h"

#include <map>
#include <set>
#include <vector>

class IRegionMesh;

namespace NL3D
{
	class CPointLight;
	class CVertexProgram;
	class CPixelProgram;
	class CVegetableManager;
	class CVegetableClipBlock;
	class CVegetableSortBlock;
	class CVegetableInstanceGroup;
	class CTileVegetableDesc;
	class CTileBank;
	class CShadowMap;
}

struct CVegetBucket;

class CRegionMesh;
class CSectorTransition;
class CDynLandscape;

typedef std::map<TGenericSectorId, NLMISC::CSmartPtr<IRegionMesh>> TRegionModelContainer;
typedef std::vector<NLMISC::CSmartPtr<CSectorTransition>> TTransitionContainer;

// ***************************************************************************
/**
 * dynworld analogue of NL3D::CLandscapeVegetableBlock.
 *
 * One per (lod, sectorId) whose mesh hosts plantable surface. A stock
 * CVegetableClipBlock owns the sector vegetable geometry; one sort block and
 * per-DistType instance groups exist per plantable bucket (the 2 m clustering
 * cell of the placement engine — the analog of the stock 2x2 m tile). The
 * ring-band logic mirrors the stock CLandscapeVegetableBlock::update()
 * (camera distance band -> IG create/delete, sort block refresh), applied
 * per bucket entry so the per-frame commit budget can starve individual
 * entries without breaking their state.
 */
class	CDynVegetableBlock
{
public:
	struct TBucketEntry
	{
		NL3D::CVegetableSortBlock* SortBlock = nullptr;
		NL3D::CVegetableInstanceGroup* Igs[NL3D_VEGETABLE_BLOCK_NUMDIST] = { };
		/// Stock semantics: NL3D_VEGETABLE_BLOCK_NUMDIST means "no IG yet";
		/// band [0..NUMDIST) = IGs [0..CurDistType) exist.
		uint8 CurDistType = NL3D_VEGETABLE_BLOCK_NUMDIST;
		/// Planting data, owned by the sector mesh's placement set (the block
		/// is recreated whenever the mesh pointer changes).
		const CVegetBucket* Bucket = nullptr;
		const NL3D::CTileVegetableDesc* TileVegetDesc = nullptr;
		/// Biome of the surface group.
		Voxel::BiomeType Biome = 1;
		/// Environment definition of the biome (planting rule/whitelist source).
		const CEnvironmentDefinition* EnvDef = nullptr;
		/// Surface category of the group (selects the desc texture lists and,
		/// together with UnderWater, the legacy cfg species whitelist).
		EVegetSurfaceCategory Category = EVegetSurfaceCategory::AboveWater;
		/// Water state of the group: submerged facets plant with
		/// CVegetable::UnderWater and use the submerged facet placement data.
		bool UnderWater = false;
	};

	CDynVegetableBlock() { }
	/// Releases everything that is still allocated.
	~CDynVegetableBlock() { nlassert(_Entries.empty() && _ClipBlock == nullptr); }

	/// Resolve the placement set into bucket entries (tile vegetable desc per
	/// (biome, material) group) and create the clip + sort blocks. Must run
	/// inside the vegetable manager lock window.
	void init(CRegionMesh& mesh, NL3D::CVegetableManager& vegetManager, const NLMISC::CVector& sectorCenter,
		const CDynLandscape& landscape);

	/// Delete IGs, sort blocks and the clip block. Must run inside the
	/// vegetable manager lock window.
	void release(NL3D::CVegetableManager& vegetManager);

	/// Stock ring-band update per entry. \\param budget remaining per-frame IG
	/// commit budget (decremented); an entry whose band change does not fit is
	/// left untouched and retried next frame.
	void update(const NLMISC::CVector& viewCenter, NL3D::CVegetableManager& vegetManager, sint& budget);

	CRegionMesh* getMesh() const { return _Mesh; }
	const NLMISC::CVector& getCenter() const { return _Center; }
	uint getEntryCount() const { return (uint)_Entries.size(); }
	uint getIgCount() const;

private:
	void createIgForDistType(TBucketEntry& entry, uint distType, NL3D::CVegetableManager& vegetManager);
	void deleteIg(TBucketEntry& entry, uint distType, NL3D::CVegetableManager& vegetManager);

	NLMISC::CVector _Center;
	NL3D::CVegetableClipBlock* _ClipBlock = nullptr;
	CRegionMesh* _Mesh = nullptr;
	/// Landscape owner (merged-atlas shape remap). Set in init().
	const CDynLandscape* _Landscape = nullptr;
	std::vector<TBucketEntry> _Entries;
};

// ***************************************************************************
/**
 * Dynamic version of CLandscape
 * \see CLandscape.
 */
class	CDynLandscape : public NL3D::CLandscape
{
public:
	/// Constructor
	CDynLandscape();
	/// Destructor. clear().
	virtual ~CDynLandscape();

	virtual void clear() override;
	virtual void render(const NLMISC::CVector &refineCenter, const NLMISC::CVector &frontVector, const NLMISC::CPlane pyramid[NL3D_TESSBLOCK_NUM_CLIP_PLANE], bool doTileAddPass = false, bool doVegetables = true) override;
	virtual void setDriver(NL3D::IDriver *drv);
	/// Frame-scoped point-light handoff from the scene lighting traversal.
	/// Only lights whose attenuation range reaches resident terrain are packed.
	void setDynamicPointLights(const std::vector<NL3D::CPointLight*>& lights, const NLMISC::CVector& viewCenter);

	/// Minimap support: render the resident terrain meshes orthographically
	/// from above into the currently bound render target, covering a square of
	/// \a extent meters centered on \a center (world x/y). Coarse lods are
	/// drawn first and the depth buffer is cleared between lods, so the finest
	/// resident mesh always wins over a coarser one. Returns the number of
	/// region meshes drawn. \a finestLod receives the finest lod index that
	/// actually drew a mesh overlapping the captured square (0 = finest), or
	/// LOD_COUNT when nothing was drawn; the capture uses it to refuse
	/// replacing a fine stored image with a coarser pass (see
	/// docs/DynMinimap.md). The caller owns the render target and the driver
	/// camera state (save/restore); the pass leaves the shader/material state
	/// as it found it.
	uint renderTopDown(const NLMISC::CVector &center, float extent, sint32 &finestLod, float *outMinZ = nullptr);

	/// True while any resident mesh with displayFactor < 1 (a sector
	/// transition in flight) overlaps the square of \a extent meters centered
	/// on \a center (world x/y). A minimap capture must wait for it to finish:
	/// renderTopDown skips transitioning meshes, and the transition has
	/// already replaced the previous mesh in the region list, so a capture
	/// taken now would bake a hole into the image.
	bool hasTransitioningMesh(const NLMISC::CVector &center, float extent) const;

	/// Mark the minimap tiles covered by the world-space bounds of the resident
	/// mesh (lod, sectorId) stale. Called from the mesh lifecycle when a sector
	/// is generated or replaced (paging, voxel edit). No-op when the mesh is
	/// not resident.
	void markMinimapDirtyForSector(uint lod, TGenericSectorId sectorId);

	virtual float getCameraCollision(const NLMISC::CVector &start, const NLMISC::CVector &end, float radius, bool cone) override;
	virtual float getRayCollision(const NLMISC::CVector &start, const NLMISC::CVector &end) override;

	/// Dynworld-owned receiver for the stock projected shadow maps. Called by
	/// CDynLandscapeModel::receiveShadowMap() with the material the stock
	/// CShadowMapManager prepared for this caster (shadow texture, clamp
	/// texture, color/fade) and the caster position. Draws the resident region
	/// meshes with the stock material semantics, a per-mesh projection matrix
	/// and the shadow-volume clip planes (see docs/DynShadows.md).
	void receiveShadowMapDyn(NL3D::IDriver* drv, NL3D::CShadowMap* shadowMap,
		const NLMISC::CVector& casterPos, const NL3D::CMaterial& shadowMat);

	/// Debug probe: log the shadow receiver state and the counters of the last
	/// main pass (run via the "dyn_shadow" command).
	void logShadowStats() const;

	void clearGeneratedMeshes();

	/// per-frame vegetable block sync against
	/// m_regionsList (blocks keyed by (lod, sectorId), created on mesh
	/// insertion regardless of displayFactor, released on
	/// removal, recreated when the mesh pointer changed), then stock
	/// ring-band updates nearest-block-first under the per-frame
	/// g_maxVegetCommit IG budget. Main thread only; opens the vegetable
	/// manager lock window itself when there is any work to do.
	void updateVegetableBlocks(const NLMISC::CVector& viewCenter);

	/// Debug probe: dump the tile-bank vegetable
	/// descriptors (tileset name, desc file, per-DistType vegetable shapes)
	/// and the material->tile bindings, to check the microvegetation data
	/// pipeline end to end. Run via the "dyn_vegetdump" command.
	void dumpVegetableData() const;

	/// Debug probe: plant `count` instances of a .veget
	/// shape at a world position (surface-aligned on `normal`), in a
	/// dedicated probe IG. Pairs with the "dyn_renderveget" render toggle.
	/// Instances accumulate until the landscape is cleared (probe only).
	void vegetTest(const NLMISC::CVector& pos, const NLMISC::CVector& normal, const std::string& shapeName, uint count,
		Voxel::BiomeType biome = 1);

	/// Debug probe: log the microvegetation render state
	/// (toggle, active flag, face counter of the last manager render).
	/// Run via the "dyn_vegetstats" command.
	void logVegetStats() const;

	/// Debug command support: enable/disable
	/// microvegetation. Disabling also releases the vegetable blocks
	/// (frees the vegetable VB space); re-enabling recreates them through
	/// the structural sync in updateVegetableBlocks.
	void setVegetableActive(bool enable);

	/// Per-biome vegetable banks: load the ecosystem tile banks declared by
	/// the environment cfgs (VegetBank). Every biome goes through the same
	/// pipeline — jungle included (its bank is the same file the main
	/// TileBank was loaded from: the dyn continent reuses the newbieland
	/// sheet). Call once after flushTiles (the season postfix recorded by
	/// postfixTileVegetableDesc is applied first). Re-calling releases the
	/// vegetable blocks (they hold desc pointers into these banks) and
	/// rebuilds.
	void loadVegetSideBanks();

	/// Record the season postfix ("", "_Sp"/"_Su"/"_Au"/"_Wi") the vegetable
	/// banks must apply to their tilesets' desc file names when loaded.
	/// Called from CDynLandscapeUser::postfixTileVegetableDesc, which the
	/// continent selection drives with the session season right before
	/// flushTiles. The postfix is applied per tileset only when the
	/// postfixed .vegetset exists on the search paths; the base file is kept
	/// otherwise (loadTileVegetableDesc yields an empty desc on a missing
	/// file, which would silently unplant the tileset).
	void setVegetSeasonPostfix(const char* postfix) { m_vegetSeasonPostfix = postfix; }
	void setTransitionSeasonPostfix(const char* postfix) { m_transitionSeasonPostfix = postfix ? postfix : ""; }
	const std::string& getTransitionSeasonPostfix() const { return m_transitionSeasonPostfix; }
	void bindTransitionMetadata(NL3D::CTileBank& tileBank);
	std::string resolveTransitionMaskPath(const CMaterialTextureDef& textDef) const;

	/// Resolve the tile vegetable desc for a (biome, material, surface
	/// category) group: the biome's ecosystem bank (environment cfg VegetBank
	/// — every biome resolves the same way), by name-prefix tile match, same
	/// rule as CMaterialTextureSet::bindSet (case-insensitive prefix with the
	/// next-char '\\0'/'-' guard). The category picks the texture lists to
	/// scan, mirroring the renderer: steep (Falaise) facets draw the side
	/// textures (m_texturesSides first), flat facets the top ones
	/// (m_textures first); m_texturesTop is the last fallback. Returns
	/// nullptr when the group has no plantable data (the caller skips it).
	const NL3D::CTileVegetableDesc* resolveVegetDescForGroup(Voxel::BiomeType biome, Voxel::MaterialType material,
		EVegetSurfaceCategory category) const;

	/// Composed 2x2 128px variation atlas for diffuse submeshes, cached by
	/// ordered source filenames (already season-postfixed by the tile bank).
	/// Returns the cached texture when present, else creates a lazy
	/// CDynDiffusePatchAtlasTexture (loaded/composed at the driver's
	/// generate() call). At default density (256 px/m) the 256px atlas repeats
	/// once per 1 m variation cell, showing four 128px variants per patch.
	NL3D::ITexture* findDiffusePatchAtlasTexture(const std::vector<std::string>& sourceNames);
	/// Drop the diffuse patch atlas cache (bank reload / landscape clear).
	void clearDiffusePatchAtlasTextures();

	/// Merged microvegetation atlas: install the 2x2
	/// composition of the ecosystem atlases declared by the environment cfgs
	/// (VegetAtlas/VegetAtlasQuarter) as the manager's stage-1 texture, using
	/// the season-postfixed source variants for `season` (0..3 = Sp/Su/Au/Wi,
	/// 0xFF = base, season >= 4 falls back to base). Returns false when a
	/// source atlas is unavailable or none is declared (caller falls back to
	/// the stock single-ecosystem loadVegetableTexture path).
	bool loadDynVegetableAtlas(uint8 season);

	/// Remap a .veget shape's Tex0 UVs (its ecosystem atlas coordinates) into
	/// the merged atlas quarter of `biome`. Must run before the first IG of
	/// the shape compiles (Tex0 is copied into the vegetable VBs at compile
	/// time); idempotent per shape name, warns on cross-quarter reuse.
	/// (const: the remap record is a cache — the manager-owned shape data
	/// mutation is the actual effect.)
	bool ensureVegetShapeAtlasRemap(const std::string& shapeName, Voxel::BiomeType biome) const;

	/// Force the stock-cached .veget shape into the ZSort fade pass (the
	/// per-instance pass decision reads the cached shape's AlphaBlend flag at
	/// IG creation time). Legacy ecosystems authored that flag inconsistently
	/// (Fyros desert shapes all fade, most Tryker lakes shore shapes don't —
	/// the non-blending ones pop in/out at the 10 m band edges); the dyn
	/// landscape always fades its microvegetation. Idempotent per shape name;
	/// only shapes the stock pass model can fade at all (2Sided and unlit or
	/// precomputed-lighting) are forced. (const: same cache rule as the atlas
	/// remap.)
	void ensureVegetShapeDistanceFade(const std::string& shapeName) const;

	TRegionModelContainer m_regionsList[LOD_COUNT];
	TTransitionContainer m_transitionsList;

private:
	void beginRegionDraw();
	void endRegionDraw();
	void renderRegions(const NLMISC::CPlane* pyramid, sint nbPlanes);
	void renderRegion(const CRegionMesh* mesh, const NLMISC::CMatrix& matrix);
	void renderTransitions(const NLMISC::CPlane* pyramid, sint nbPlanes);
	void renderSelectedVoxel();
	bool setupPrograms();
	void addVPGLSLSources();
	void addPPGLSLSources();
	void reloadPrograms();
	void deletePrograms();
	void readShaderFiles();

	void clearVegetableBlocks();
	void createVegetableBlock(uint lod, TGenericSectorId sectorId, CRegionMesh& mesh);
	void clearVegetSideBanks();
	/// Insert the recorded season postfix into each tileset's desc file name
	/// (only where the postfixed .vegetset resolves; the base name is kept
	/// otherwise). No-op for an empty postfix.
	void applyVegetSeasonPostfix(NL3D::CTileBank* sideBank);

	/// Per-biome tile banks for vegetable descs, keyed by biome id. The banks
	/// are the ones the environment cfgs declare (VegetBank); owned; must
	/// outlive all vegetable blocks (they store desc pointers into them).
	std::map<uint8, NL3D::CTileBank*> m_vegetSideBanks;

	/// Season postfix ("", "_Sp"/"_Su"/"_Au"/"_Wi") recorded by
	/// setVegetSeasonPostfix, applied to the vegetable banks at load time.
	std::string m_vegetSeasonPostfix;
	std::string m_transitionSeasonPostfix;

	/// Cache of composed 2x2 128px variation atlases, keyed by ordered source
	/// filenames (season-postfixed). Owns the strong refs while cached;
	/// submeshes keep their own CSmartPtr.
	std::map<std::string, NLMISC::CSmartPtr<NL3D::ITexture>> m_diffusePatchAtlases;

	/// Merged-atlas remap record: shape name -> atlas quarter it was remapped
	/// to. Mutable: ensureVegetShapeAtlasRemap is const
	/// (the actual mutation is the manager-owned shape data). The manager
	/// caches shapes across reloads, so the record must survive
	/// CDynLandscape::clear() as well.
	mutable std::map<std::string, uint8> m_vegetShapeAtlasQuarter;

	/// Shape names whose AlphaBlend flag was already forced on the manager's
	/// cached CVegetableShape (see ensureVegetShapeDistanceFade). Mutable:
	/// ensureVegetShapeDistanceFade is const (the actual mutation is the
	/// manager-owned shape data).
	mutable std::set<std::string> m_vegetShapeFadeForced;

	/// True once loadDynVegetableAtlas() installed the merged 2x2 atlas.
	/// ensureVegetShapeAtlasRemap must not compress UVs into quarters while
	/// the bound texture is a single full-range ecosystem atlas (stock
	/// fallback): remapping against it would show a quarter-sized crop.
	bool m_vegetMergedAtlasInstalled;

	std::string m_VPSource;
	std::string m_PPSource;
	std::string m_VPGLSLBody;
	std::string m_PPGLSLBody;
	NL3D::CVertexProgram* m_VP;
	NL3D::CPixelProgram* m_PP;
	NL3D::CMaterial m_Mat;

	/// Material the stock shadow manager prepared for the current caster,
	/// copied and re-projected per region mesh (stock material semantics; the
	/// stock receiver z bias is applied for the dyn draws).
	NL3D::CMaterial m_ShadowMat;

	/// Per-frame shadow receiver diagnostics: reset at the start of each main
	/// render pass, accumulated by receiveShadowMapDyn().
	struct TShadowStats
	{
		uint32	ShadowCount;
		uint32	MeshCount;
		uint32	DrawCount;
		uint32	TriangleCount;
		uint32	ClipPlaneCount;
		TShadowStats()
			: ShadowCount(0), MeshCount(0), DrawCount(0), TriangleCount(0), ClipPlaneCount(0) { }
		void reset() { ShadowCount = 0; MeshCount = 0; DrawCount = 0; TriangleCount = 0; ClipPlaneCount = 0; }
	};
	TShadowStats m_ShadowStats;

	/// Set by beginRegionDraw(): the matching endRegionDraw() must unbind the
	/// shared params UBO from those stages.
	bool m_glslVPActive;
	bool m_glslPPActive;

	/// vegetable blocks, keyed by (lod, sectorId). Blocks are created only
	/// for meshes with a non-empty placement set (a block with zero plantable
	/// entries stays in the map but costs only its empty structures).
	std::map<std::pair<uint, TGenericSectorId>, CDynVegetableBlock*> m_vegetableBlocks;
};


#endif // CL_DYN_LANDSCAPE_H
