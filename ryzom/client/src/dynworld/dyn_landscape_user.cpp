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

#include "stdpch.h"

#include "user_entity.h"
#include "dynworld/dyn_landscape_user.h"
#include "dynworld/dyn_landscape_model.h"
#include "dynworld/dyn_landscape.h"
#include "dynworld/dyn_continent.h"
#include "dynworld/region_mesh.h"
#include "dynworld/map_client.h"
#include "game_share/dynworld/marching_controller.h"
#include "game_share/dynworld/material_library.h"
#include "game_share/dynworld/map_deferred_command_manager.h"
#include "game_share/dynworld/map_sector.h"
#include "game_share/dynworld/vegetation_placement.h"

#include "nel/misc/common.h"
#include "nel/misc/file.h"
#include "nel/misc/path.h"
#include "nel/misc/hierarchical_timer.h"
#include "nel/misc/progress_callback.h"

#include "nel/3d/scene_user.h"
#include "nel/3d/vegetable_manager.h"

using namespace NLMISC;
using namespace NL3D;

H_AUTO_DECL( NL3D_UI_Landscape )
H_AUTO_DECL( NL3D_Render_Landscape_updateLightingAll )
H_AUTO_DECL( NL3D_Load_Landscape )

#define	NL3D_HAUTO_UI_LANDSCAPE						H_AUTO_USE( NL3D_UI_Landscape )
#define	NL3D_HAUTO_LANDSCAPE_UPDATE_LIGHTING_ALL	H_AUTO_USE( NL3D_Render_Landscape_updateLightingAll )
#define	NL3D_HAUTO_LOAD_LANDSCAPE					H_AUTO_USE( NL3D_Load_Landscape )

extern UCamera MainCam;
extern bool g_renderVegetables; // dyn_landscape.cpp — probe render toggle

uint g_baselod = 0;
uint g_maxlod = CDynLandscapeUser::LODCOUNT - 1;
float g_farTransition[CDynLandscapeUser::LODCOUNT] = { 50.f, 150.f, 350.f }; // in meters
float g_igFar = 300.f;
MarchingCubesController::DensityType g_densityThreshold = (Voxel::MaxDensity / 2.f);
float g_defaultTransitionSpeed = 1.f;
float g_updateTransitionSpeed = .1f;
bool g_forUsePlayerPosPriority = false;

float g_camPosOffset = 16.f;

// Microvegetation placement hook: compute the placement
// geometry of an extracted mesh into regMesh->m_vegetPlacements. Only
// LOD0/LOD1 meshes host vegetables; LOD2 (far 350 m box) never plants.
// surfaceTable is the per-biome plantable-surface table (see
// buildVegetSurfaceTable, main-thread only — capture it there when calling
// from a worker command).
static void vegetPlacementsFromMesh(TGenericSectorId sectorId, uint lod,
	const CVegetSurfaceTable& surfaceTable, const TDecodedMesh& decodedMesh, CRegionMesh* regMesh)
{
	if (regMesh == nullptr || lod >= CDynLandscapeUser::LODCOUNT)
		return;
	regMesh->m_vegetPlacements.clear();
	if (lod >= 2)
		return;

	// same transform as CDynLandscape::renderRegions: world =
	// sectorOrigin + scale * meshLocal, with sectorOrigin = idPos * sideSize
	// and scale = voxelSize(lod) * 2^lod (the extracted mesh carries
	// sector-local resampled-voxel units)
	NLMISC::CVectorI sectorPosI;
	CSectorLod::idToPos(lod, sectorId, sectorPosI);
	const float sideSize = CSectorLod::getSideSize(lod);
	NLMISC::CVector worldOrigin(float(sectorPosI.x) * sideSize, float(sectorPosI.y) * sideSize, float(sectorPosI.z) * sideSize);
	const float scale = CSectorLod::getVoxelSize(lod) * pow(2.f, float(lod));

	computeVegetPlacements(decodedMesh, surfaceTable, worldOrigin, scale, regMesh->m_vegetPlacements);
}

float getPriorityToPlayer(const CVectorI& sectorPosI)
{
	if (MainCam.getObjectPtr() == nullptr)
		return 0.f;

	CVector camFront;
	CVector camPos(MainCam.getPos());
	if (camPos == CVector::Null || g_forUsePlayerPosPriority) // not yet initialized, use player info
	{
		camPos = UserEntity->pos();
		camFront = UserEntity->front();
	}
	else
	{
		// Get rotation matrix
		CMatrix camMatrix;
		camMatrix.identity();
		if (MainCam.getTransformMode() == NL3D::ITransformable::RotEuler)
			camMatrix.rotate(MainCam.getRotEuler(), MainCam.getRotOrder());
		else
			camMatrix.rotate(MainCam.getRotQuat());

		camFront = camMatrix.getJ();
	}

	// Offset a bit the camera position to include sectors behind but still visible
	camPos -= (camFront * g_camPosOffset);

	CVector camToSector(CVector(sectorPosI) - camPos);
	float sectorDist = camToSector.norm();
	float frontFactor = (camFront * (camToSector / sectorDist)) * -1.f;
	float distFactor = 1.f - std::min(sectorDist / g_farTransition[g_maxlod], 1.f);

	return frontFactor * distFactor;
}

class CGenerateMeshCommand : public IMapDeferredCommand
{
public:
	CGenerateMeshCommand(CMapClient* map, TGenericSectorId sectorId, uint lod, const IMapDeferredCommand* parent = nullptr)
		: IMapDeferredCommand(parent)
		, m_map(map)
		, m_sectorId(sectorId)
		, m_lod(lod)
		, m_outMesh(nullptr)
		, m_prefetchDone(false)
	{
		// MAIN THREAD (ctor): capture the per-biome plantable-surface table
		// (soil + mud + cliff materials) before the worker runs
		// (CMaterialLibrary is main-thread-owned).
		buildVegetSurfaceTable(m_surfaceTable);

		TRegion regionToEmerge;
		CSectorLod::getRegion(m_lod, m_sectorId, regionToEmerge);

		CAABBox worldBox;
		worldBox.setCenter(ToNeLVectorI(regionToEmerge.getCentre()) * TLoadingSector::VoxelSize);
		CVectorI regionSize = ToNeLVectorI(regionToEmerge.getDimensionsInVoxels());

		worldBox.setHalfSize(CVector(float(regionSize.x + 1) * TLoadingSector::VoxelSize * 0.5f,
			float(regionSize.y + 1) * TLoadingSector::VoxelSize * 0.5f,
			float(regionSize.z + 1) * TLoadingSector::VoxelSize * 0.5f));
		m_map->selectSectorsNoOrder<TLoadingSector>(worldBox, m_loadingSectors);
	}

	virtual bool execute() override
	{
		//NLMISC-PIX-STRIPPED NL_PROF("CGenerateMeshCommand_execute");
		if (m_prefetchDone)
		{
			generateMesh();
			return true;
		}
		else
		{
			pushPrefetchSectorsCommands();
			return false;
		}
	}

	CMapClient* m_map;
	TGenericSectorId m_sectorId;
	uint m_lod;

	CRegionMesh* m_outMesh;

private:
	virtual void getName(std::string& name) const override
	{
		name = "Generate Mesh";
	}

	virtual float getPriority() const override
	{
		CVectorI sectorPosI;
		CSectorLod::idToWorldPos(m_lod, m_sectorId, sectorPosI);
		return getPriorityToPlayer(sectorPosI);
	}

	bool validatePrefetch()
	{

	}

	void generateMesh()
	{
		//NLMISC-PIX-STRIPPED NL_PROF_F("GenerateMesh%d(%p)", m_lod, m_sectorId);
		MarchingCubesController controller(g_densityThreshold);
		CRegionMesh* regMesh = new CRegionMesh;
		TDecodedMesh decodedMesh;
		m_map->extractMesh(m_sectorId, *regMesh, controller, m_lod, m_lod, &decodedMesh);

		// microvegetation placement: worker-side pure-data
		// clustering of the plantable surface, stored on the mesh
		// result; committed by the landscape when the mesh becomes visible.
		vegetPlacementsFromMesh(m_sectorId, m_lod, m_surfaceTable, decodedMesh, regMesh);

		m_outMesh = regMesh;
	}

	void pushPrefetchSectorsCommands()
	{
		//NLMISC-PIX-STRIPPED NL_PROF_F("PrefetchSectors %d(%p)", m_loadingSectors.size(), m_sectorId);
		m_prefetchDone = true;

		// first, need to prefetch everything that will be needed
		for (TLoadingSector::TId sectorId : m_loadingSectors)
		{
			SectorStatus status = m_map->isSectorLoaded(sectorId);
			switch (status)
			{
			case SectorStatus::NotAvailable:
			{
				CPrefetchSectorCommand* command = new CPrefetchSectorCommand(m_map, sectorId, this);
				TMapDeferredCommandHandle handle = CMapDeferredCommandManager::instance().addCommand(command);
				m_prefetchDone = false;
			}
			break;

			case SectorStatus::Locked:
				m_prefetchDone = false;
				break;
			}
		}
	}

	TSectorsList m_loadingSectors;
	bool m_prefetchDone;
	CVegetSurfaceTable m_surfaceTable;
};

// ***************************************************************************
CDynLandscapeUser::CDynLandscapeUser(NL3D::UScene *scene)
	: NL3D::CLandscapeUser(&((CSceneUser*)scene)->getScene(), DynLandscapeModelId)
	, m_map(nullptr)
	, m_igScene(scene)
{
	m_igManager.init(scene);
}

// ***************************************************************************
CDynLandscapeUser::~CDynLandscapeUser()
{
	m_igManager.reset();
	if (m_map != nullptr)
		m_map->unregisterVoxelListener(this);
}


// ****************************************************************************
void	CDynLandscapeUser::setZonePath(const std::string &zonePath)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_ZoneManager.setZonePath(zonePath);
}

// ****************************************************************************
void CDynLandscapeUser::invalidateAllTiles()
{
	_Landscape->getLandscape().invalidateAllTiles();
}

// ****************************************************************************
void	CDynLandscapeUser::loadBankFiles(const std::string &tileBankFile, const std::string &farBankFile)
{
	NL3D_HAUTO_LOAD_LANDSCAPE;

	CLandscape& landscape = _Landscape->getLandscape();

	// Release all OLD tiles
	landscape.releaseAllTiles();

	// Clear the bank
	landscape.TileBank.clear();
	static_cast<CDynLandscape&>(landscape).clearDiffusePatchAtlasTextures();

	// First, load the banks.
	//=======================
	CIFile bankFile(CPath::lookup(tileBankFile));
	landscape.TileBank.serial(bankFile);
	// All textures path are relative!
	landscape.TileBank.makeAllPathRelative();
	// Use DDS!!!
	landscape.TileBank.makeAllExtensionDDS();
	// No absolute path
	landscape.TileBank.setAbsPath("");

	CIFile farbankFile(CPath::lookup(farBankFile));
	landscape.TileFarBank.serial(farbankFile);
	bankFile.close();
	farbankFile.close();
}

// ****************************************************************************

void	CDynLandscapeUser::flushTiles (NLMISC::IProgressCallback &progress)
{
	// After loading the TileBank, and before initTileBanks(), must load the vegetables descritpor
	_Landscape->getLandscape().TileBank.loadTileVegetableDescs();

	// init the TileBanks descriptors
	if (!_Landscape->getLandscape().initTileBanks())
	{
		nlwarning( "You need to recompute bank.farbank for the far textures" );
	}

	CMaterialLibrary::getInstance().bindMaterials(_Landscape->getLandscape().TileBank);

	// Per-biome vegetable banks: every biome (jungle included) resolves its
	// vegetable descs from the tile bank declared by its environment cfg
	// (VegetBank); the main TileBank loaded above stays the texture source
	// only.
	static_cast<CDynLandscape&>(_Landscape->getLandscape()).loadVegetSideBanks();
}

// ****************************************************************************

void	CDynLandscapeUser::loadAllZonesAround(const CVector &pos, float radius, std::vector<std::string> &zonesAdded)
{
	NL3D_HAUTO_LOAD_LANDSCAPE;

	{
		refreshLodSectors(pos, radius);
	}

	zonesAdded.clear();
}

// ****************************************************************************
void	CDynLandscapeUser::refreshAllZonesAround(const CVector &pos, float radius, std::vector<std::string> &zonesAdded, std::vector<std::string> &zonesRemoved,
											  NLMISC::IProgressCallback &progress, const std::vector<uint16> *validZoneIds)
{
	NL3D_HAUTO_LOAD_LANDSCAPE;

	{
		if (m_map == nullptr)
		{
			m_map = CDynContinent::MAP;
			if (m_map != nullptr)
			{
				m_map->registerVoxelListener(this);
			}
		}

		refreshLodSectors(pos, radius);
	}

	zonesAdded.clear();
	zonesRemoved.clear();
}

// ***************************************************************************
void	CDynLandscapeUser::getAllZoneLoaded(std::vector<std::string>	&zoneLoaded) const
{
	// Build the list of zoneId.
	std::vector<uint16>	zoneIds;
	_Landscape->getLandscape().getZoneList(zoneIds);

	// transcript
	zoneLoaded.clear();
	zoneLoaded.resize(zoneIds.size());
	for(uint i=0;i<zoneLoaded.size();i++)
	{
		CLandscape::buildZoneName(zoneIds[i], zoneLoaded[i]);
	}
}

// ****************************************************************************
void	CDynLandscapeUser::loadAllZonesAround(const CVector &pos, float radius)
{
	std::vector<std::string>	dummy;
	loadAllZonesAround(pos, radius, dummy);
}


// ****************************************************************************
void	CDynLandscapeUser::refreshZonesAround(const CVector &pos, float radius)
{
	NL3D_HAUTO_LOAD_LANDSCAPE;

	std::string	dummy1, dummy2;
	refreshZonesAround(pos, radius, dummy1, dummy2);
}

// ****************************************************************************
bool g_forceRegenerateMesh = false;
bool g_reloadEnvConfig = false;
uint CDynLandscapeUser::generateMeshes(const TSectorsList& sectorsToGenerate, uint lod, uint maxExtract /*=0xFFFFFFFF*/)
{
	CDynLandscape& landscape = static_cast<CDynLandscape&>(_Landscape->getLandscape());

	if (g_reloadEnvConfig)
	{
		CMaterialLibrary::getInstance().initialize("material_library.cfg");
		CMaterialLibrary::getInstance().bindMaterials(_Landscape->getLandscape().TileBank);
		g_reloadEnvConfig = false;
	}

	if (g_forceRegenerateMesh)
	{
		landscape.clearGeneratedMeshes();
		for (uint i = 0; i < LOD_COUNT; ++i)
			m_generatedRegions[i].clear();
		g_forceRegenerateMesh = false;
	}

	uint sectorsCount = sectorsToGenerate.size();
	uint sectorsGenerated = 0;

	for (uint i = 0; i < sectorsCount; ++i)
	{
		TGenericSectorId sectorId = sectorsToGenerate[i];

		// already generated, should not happen (or need to figure in which situation it does)
		nlassert(landscape.m_regionsList[lod].end() == landscape.m_regionsList[lod].find(sectorId));
		if (landscape.m_regionsList[lod].end() != landscape.m_regionsList[lod].find(sectorId))
			continue;

		nlassert(m_generatedRegions[lod].end() == m_generatedRegions[lod].find(sectorId)); // both containers much match content

		IRegionMesh* regMesh = generateMesh(sectorId, lod);

		// Check if the new mesh in part of a transition
		auto inTransitionIt = m_pendingAddRegions[lod].find(sectorId);
		if (inTransitionIt != m_pendingAddRegions[lod].end())
		{
			inTransitionIt->second->addNextMesh(sectorId, regMesh, lod);
		}
		
		m_generatedRegions[lod].insert(sectorId);
		landscape.m_regionsList[lod][sectorId] = regMesh;

		// Mesh content changed (voxel edit or freshly paged sector): the map
		// tiles it covers are stale. Coalesced by the capture debounce.
		landscape.markMinimapDirtyForSector(lod, sectorId);

		++sectorsGenerated;
		if (sectorsGenerated == maxExtract)
			break;
	}

	return sectorsGenerated;
}

IRegionMesh* CDynLandscapeUser::generateMesh(TGenericSectorId sectorId, uint lod)
{
	MarchingCubesController controller(g_densityThreshold);
	CRegionMesh* regMesh = new CRegionMesh;
	TDecodedMesh decodedMesh;
	m_map->extractMesh(sectorId, *regMesh, controller, lod, lod, &decodedMesh);

	// microvegetation placement: main-thread path, the surface
	// table can be built directly here.
	CVegetSurfaceTable surfaceTable;
	buildVegetSurfaceTable(surfaceTable);
	vegetPlacementsFromMesh(sectorId, lod, surfaceTable, decodedMesh, regMesh);

	bindRegionMeshTexture(regMesh, sectorId, lod);

	return regMesh;
}

void CDynLandscapeUser::bindRegionMeshTexture(CRegionMesh* mesh, TGenericSectorId sectorId, uint lod)
{
	(void)sectorId;
	// slot == submesh array slot within the (biome, material) family (see
	// CRegionMesh texture variation grouping): submeshIndex = family*K + slot,
	// with the slot computed directly at the family's effective count
	// W = min(groupCount, variantCount) at carve time. Adjacent cells carry
	// distinct slots (region_mesh.cpp's steepness-gated torus tables: flat
	// surfaces are z-free, walls keep the vertical dimension; the guarantee
	// holds up to the neighborhood actually solved), and pickVariation maps
	// distinct slots below the candidate count to distinct candidates, so
	// neighboring patches never repeat a candidate when enough are available.
	const uint groupCount = CRegionMesh::s_variationGroupCount(lod);
	for (uint subIdx = 0; subIdx < mesh->m_submeshes.size(); ++subIdx)
	{
		CRegionSubMesh* submesh = mesh->m_submeshes[subIdx];
		if (submesh != nullptr)
		{
			const CMaterialDefinition* matDef = CMaterialLibrary::instance().getMaterialDef(submesh->m_materialType);
			const CMaterialTextureSet* textSet = matDef->getTextureSet(submesh->m_materialBiome);
			CTileBank& tileBank = _Landscape->getLandscape().TileBank;
			CDynLandscape& dynLandscape = static_cast<CDynLandscape&>(_Landscape->getLandscape());
			const uint variationSlot = subIdx % groupCount;

			// Diffuse texture density in pixels per metre
			// (docs/DYNWORLD_LANDSCAPE_DIFFUSE_PLAN.md D1): live debug
			// override wins, else the environment cfg TextureDensity. Shared
			// with the variation-cell alignment so cell borders stay on the
			// texture repeat grid.
			const float textureDensity = CRegionMesh::textureDensityForBiome(submesh->m_materialBiome);

			// Per-submesh repeat factor = TextureDensity / boundTilePixels, so
			// every bound texture renders at equal pixel density. 128px tiles
			// bind a composed 2x2 atlas (256px = four 128px variants in one
			// patch; see pickPatchAtlasTiles), whose repeat domain is 256px.
			// Q2: the factor is uniform across the submesh's bound textures
			// (top, side, top-fallback lists); top wins when both resolve.
			bool repeatFactorSet = false;
			float repeatFactor = 1.f;

			auto bindDiffuse = [&](const CMaterialTextureDef& textDef, uint16 tileID,
				NLMISC::CSmartPtr<ITexture>& outTexture, float& outTilePixels, sint& outVariantIdx) -> bool
			{
				outVariantIdx = -1;
				CTile* tile = tileBank.getTile(tileID);
				if (tile == nullptr)
					return false;

				// Key debug coloring and atlas lookup to the effective
				// candidate, not the representative 128px bank tile.
				outVariantIdx = (sint)textDef.pickVariationIndex(variationSlot);

				uint16 atlasTiles[4];
				if (outVariantIdx >= 0
					&& textDef.pickPatchAtlasTiles(tileBank, (uint32)outVariantIdx, atlasTiles))
				{
					std::vector<std::string> atlasSources;
					atlasSources.reserve(4);
					bool atlasValid = true;
					for (uint q = 0; q < 4; ++q)
					{
						CTile* atlasTile = tileBank.getTile(atlasTiles[q]);
						if (atlasTile == nullptr)
						{
							atlasValid = false;
							break;
						}
						atlasSources.push_back(tileBank.getAbsPath() + atlasTile->getRelativeFileName(CTile::diffuse));
					}
					if (atlasValid)
					{
						outTexture = dynLandscape.findDiffusePatchAtlasTexture(atlasSources);
						outTilePixels = (float)CMaterialTextureDef::PatchAtlasPixels;
						return outTexture != nullptr;
					}
				}

				const std::string& textName = tile->getRelativeFileName(CTile::diffuse);
				outTexture = _Landscape->getLandscape().findTileTexture(tileBank.getAbsPath() + textName, false);
				outTilePixels = (float)CMaterialTextureDef::tilePixelSize(tileBank, tileID);
				return true;
			};

			if (!textSet->m_textures.empty())
			{
				const CMaterialTextureDef& textDef = textSet->m_textures[0];
				uint16 tileID = textDef.pickVariation(variationSlot);
				if (tileID != 0xFFFFu)
				{
					float tilePixels = 256.f;
					sint variantIdx = -1;
					if (bindDiffuse(textDef, tileID, submesh->DiffuseTop, tilePixels, variantIdx))
					{
						submesh->m_variationIndex = (float)variantIdx;
						repeatFactor = textureDensity / tilePixels;
						repeatFactorSet = true;
					}
				}
			}

			if (!textSet->m_texturesSides.empty())
			{
				const CMaterialTextureDef& textDef = textSet->m_texturesSides[0];
				uint16 tileID = textDef.pickVariation(variationSlot);
				if (tileID != 0xFFFFu)
				{
					float tilePixels = 256.f;
					sint sideVariantIdx = -1;
					if (bindDiffuse(textDef, tileID, submesh->DiffuseSide, tilePixels, sideVariantIdx))
					{
						if (!repeatFactorSet)
						{
							repeatFactor = textureDensity / tilePixels;
							repeatFactorSet = true;
						}
					}
				}
			}
			submesh->m_repeatFactor = repeatFactor;

			// P1: resolve one bank-authored alpha mask per submesh family. The
			// mask is kept as a texture resource now; P2 samples it in the
			// production fragment pass. Missing/unknown masks leave it NULL.
			submesh->AlphaMask = nullptr;
			submesh->m_alphaMaskEnabled = 0.f;
			submesh->m_alphaMaskPath.clear();
			const CMaterialTextureDef* maskDef = nullptr;
			uint16 maskTileId = 0xFFFFu;
			if (!textSet->m_textures.empty())
			{
				maskDef = &textSet->m_textures[0];
				maskTileId = maskDef->pickVariation(variationSlot);
			}
			if ((maskDef == nullptr || maskTileId == 0xFFFFu) && !textSet->m_texturesSides.empty())
			{
				maskDef = &textSet->m_texturesSides[0];
				maskTileId = maskDef->pickVariation(variationSlot);
			}
			if (maskDef != nullptr && maskTileId != 0xFFFFu)
			{
				const std::string maskPath = dynLandscape.resolveTransitionMaskPath(*maskDef, tileBank, maskTileId);
				if (!maskPath.empty())
				{
					submesh->m_alphaMaskPath = maskPath;
					submesh->AlphaMask = _Landscape->getLandscape().findTileTexture(maskPath, true);
					if (submesh->AlphaMask != nullptr)
						submesh->m_alphaMaskEnabled = 1.f;
				}
			}

			// Stage the variation index and repeat factor: write the Empty
			// channel .y/.z of every vertex (x = alpha untouched —
			// read-modify-write per vertex, once per generated mesh).
			NL3D::CVertexBufferReadWrite vba;
			submesh->m_vb.lock(vba);
			const uint vertexCount = submesh->m_vb.getNumVertices();
			for (uint i = 0; i < vertexCount; ++i)
			{
				float* values = (float*)vba.getValueEx(NL3D::CVertexBuffer::Empty, i);
				values[1] = submesh->m_variationIndex;
				values[2] = submesh->m_repeatFactor;
				values[3] = submesh->m_alphaMaskEnabled;
			}
		}
	}
}

// ****************************************************************************
void CDynLandscapeUser::dumpVegetableData() const
{
	// The model's landscape is a CDynLandscape in dyn sessions, which owns the
	// vegetable-manager access needed by the dump.
	CDynLandscape* dynLandscape = static_cast<CDynLandscape*>(&_Landscape->getLandscape());
	dynLandscape->dumpVegetableData();
}

// ****************************************************************************
void CDynLandscapeUser::logVegetStats() const
{
	CDynLandscape* dynLandscape = static_cast<CDynLandscape*>(&_Landscape->getLandscape());
	dynLandscape->logVegetStats();
}

// ****************************************************************************
void CDynLandscapeUser::logShadowStats() const
{
	CDynLandscape* dynLandscape = static_cast<CDynLandscape*>(&_Landscape->getLandscape());
	dynLandscape->logShadowStats();
}

// probe commands — registered from here to avoid pulling
// the dynworld headers into commands.cpp (they drag nel/3d/animation.h, which
// collides with the client's own CAnimation there).
NLMISC_COMMAND(dyn_vegetdump, "Dump dyn landscape vegetable data", "")
{
	extern ULandscape *Landscape;
	CDynLandscapeUser* dynLandscape = dynamic_cast<CDynLandscapeUser*>(Landscape);
	if (dynLandscape == nullptr)
	{
		nlinfo("DYNVEGET: no dyn landscape (not in a dyn world session)");
		return true;
	}
	dynLandscape->dumpVegetableData();
	return true;
}

// ****************************************************************************
// flora placement parameters per environment (docs/DYNWORLD_FLORA_PARAMS_PLAN.md)
NLMISC_COMMAND(dyn_floraparams, "Dump the flora placement parameters and lists of every environment", "")
{
	CMaterialLibrary& library = CMaterialLibrary::instance();
	const uint maxEnvId = library.getMaxEnvironmentId();
	uint dumped = 0;
	for (uint envId = 0; envId <= maxEnvId; ++envId)
	{
		if (!library.isValidEnvironment(envId))
			continue;
		const CEnvironmentDefinition* envDef = library.getEnvironmentDef(envId);
		if (envDef == nullptr)
			continue;
		++dumped;
		float bigMin, bigMax, smallMin, smallMax;
		envDef->getBigFloraDensityRange(bigMin, bigMax);
		envDef->getSmallFloraDensityRange(smallMin, smallMax);
		nlinfo("ENV %u '%s': soil='%s' bigDensity=[%g,%g] smallDensity=[%g,%g] scale=[%g,%g] waterDepth=[%d,%d]",
			envId, envDef->getName(), envDef->getDefaultSoilName(),
			bigMin, bigMax, smallMin, smallMax,
			envDef->getFloraScaleMin(), envDef->getFloraScaleMax(),
			envDef->getWaterFloraDepthMin(), envDef->getWaterFloraDepthMax());
		const char* listNames[2] = { "BigFlora", "SmallFlora" };
		const std::vector<CFloraEntry>* lists[2] = { &envDef->getBigFlora(), &envDef->getSmallFlora() };
		for (uint l = 0; l < 2; ++l)
		{
			if (lists[l]->empty())
			{
				nlinfo("  %s: (empty)", listNames[l]);
				continue;
			}
			std::string line = "  " + std::string(listNames[l]) + ":";
			for (const CFloraEntry& entry : *lists[l])
			{
				line += " " + std::to_string(entry.SheetId);
				if (entry.Weight != 1.f)
					line += "(w=" + std::to_string(entry.Weight) + ")";
				if (entry.WaterMode == EFloraWaterMode::Surface)
					line += "[surface]";
				else if (entry.WaterMode == EFloraWaterMode::Bed)
					line += "[bed]";
			}
			nlinfo("%s", line.c_str());
		}
	}
	if (dumped == 0)
		nlinfo("FLORAPARAMS: no environment loaded (material library empty?)");
	return true;
}

// ****************************************************************************
// micro-life ambient FX per environment (docs/DYNWORLD_FLORA_PARAMS_PLAN.md D6)
NLMISC_COMMAND(dyn_microlife, "Dump the micro-life ambient FX data of every environment and the active sector groups", "")
{
	CMaterialLibrary& library = CMaterialLibrary::instance();
	const uint maxEnvId = library.getMaxEnvironmentId();
	uint dumped = 0;
	for (uint envId = 0; envId <= maxEnvId; ++envId)
	{
		if (!library.isValidEnvironment(envId))
			continue;
		const CEnvironmentDefinition* envDef = library.getEnvironmentDef(envId);
		if (envDef == nullptr)
			continue;
		++dumped;
		nlinfo("ENV %u '%s': microLifeThreshold=%g", envId, envDef->getName(), envDef->getMicroLifeThreshold());
		const std::vector<CFloraEntry>& list = envDef->getMicroLife();
		if (list.empty())
		{
			nlinfo("  MicroLife: (empty)");
		}
		else
		{
			std::string line = "  MicroLife:";
			for (const CFloraEntry& entry : list)
			{
				line += " " + std::to_string(entry.SheetId);
				if (entry.Weight != 1.f)
					line += "(w=" + std::to_string(entry.Weight) + ")";
				if (entry.WaterMode == EFloraWaterMode::Surface)
					line += "[surface]";
				else if (entry.WaterMode == EFloraWaterMode::Bed)
					line += "[bed]";
			}
			nlinfo("%s", line.c_str());
		}
	}
	if (dumped == 0)
		nlinfo("MICROLIFE: no environment loaded (material library empty?)");
	return true;
}

// ****************************************************************************
void CDynLandscapeUser::vegetTest(const NLMISC::CVector& pos, const NLMISC::CVector& normal, const std::string& shapeName, uint count,
	Voxel::BiomeType biome)
{
	CDynLandscape* dynLandscape = static_cast<CDynLandscape*>(&_Landscape->getLandscape());
	dynLandscape->vegetTest(pos, normal, shapeName, count, biome);
}

// ****************************************************************************
bool CDynLandscapeUser::loadDynVegetableAtlas(uint8 season)
{
	CDynLandscape* dynLandscape = static_cast<CDynLandscape*>(&_Landscape->getLandscape());
	return dynLandscape->loadDynVegetableAtlas(season);
}

NLMISC_COMMAND(dyn_vegettest, "Plant test vegetable instances at the player position", "<shapeName> [count=20]")
{
	extern ULandscape *Landscape;
	CDynLandscapeUser* dynLandscape = dynamic_cast<CDynLandscapeUser*>(Landscape);
	if (dynLandscape == nullptr)
	{
		nlinfo("DYNVEGET: no dyn landscape (not in a dyn world session)");
		return true;
	}
	if (args.empty())
		return false;

	uint count = 20;
	if (args.size() > 1)
		fromString(args[1], count);

	// Shape names are registered with their extension (e.g. "Ju_FleurA.veget");
	// accept a bare name.
	const std::string &arg = args[0];
	std::string shapeName = (arg.find('.') == std::string::npos) ? arg + ".veget" : arg;

	if (UserEntity == nullptr)
	{
		nlinfo("DYNVEGET: no user entity");
		return true;
	}

	dynLandscape->vegetTest(UserEntity->pos(), CVector(0.f, 0.f, 1.f), shapeName, count);
	return true;
}

NLMISC_COMMAND(dyn_renderveget, "Toggle render of stock microvegetation in dyn landscape", "")
{
	g_renderVegetables = !g_renderVegetables;
	nlinfo("DYNVEGET: dyn_renderveget = %d", g_renderVegetables);
	return true;
}

NLMISC_COMMAND(dyn_vegetseason, "Force the merged microveget atlas season variant: 0=spring 1=summer 2=autumn 3=winter, 255=base. Only swaps the veget atlas (tile colors etc. follow the session season)", "<season>")
{
	extern ULandscape *Landscape;
	CDynLandscapeUser* dynLandscape = dynamic_cast<CDynLandscapeUser*>(Landscape);
	if (dynLandscape == nullptr)
	{
		nlinfo("DYNVEGET: no dyn landscape (not in a dyn world session)");
		return true;
	}
	if (args.empty())
		return false;

	uint season = 0;
	fromString(args[0], season);
	if (season > 3 && season != 0xFF)
		return false;

	if (dynLandscape->loadDynVegetableAtlas((uint8)season))
		nlinfo("DYNVEGET: merged veget atlas switched to season %u", season);
	else
		nlwarning("DYNVEGET: merged veget atlas not available (stock fallback stays)");
	return true;
}

// per-frame cap of vegetable IG
// commits (initial plantings + ring band changes), declared in dyn_landscape.cpp.
extern uint g_maxVegetCommit;
NLMISC_COMMAND(dyn_vegetbudget, "Set the per-frame vegetable IG commit budget", "<maxIgCommitsPerFrame>")
{
	if (args.empty())
		return false;
	uint budget = 0;
	fromString(args[0], budget);
	g_maxVegetCommit = budget;
	nlinfo("DYNVEGET: g_maxVegetCommit = %u", g_maxVegetCommit);
	return true;
}

NLMISC_COMMAND(dyn_vegetstats, "Log microvegetation render state + last-frame face count", "")
{
	extern ULandscape *Landscape;
	CDynLandscapeUser* dynLandscape = dynamic_cast<CDynLandscapeUser*>(Landscape);
	if (dynLandscape == nullptr)
	{
		nlinfo("DYNVEGET: no dyn landscape (not in a dyn world session)");
		return true;
	}
	dynLandscape->logVegetStats();
	return true;
}

// ****************************************************************************
// Bounded flora shadow caster selector probe/control.
NLMISC_COMMAND(dyn_shadowflora, "Inspect/configure bounded flora shadow casting", "[state|on|off|max <n>|dist <m>]")
{
	extern ULandscape *Landscape;
	CDynLandscapeUser* dynLandscape = dynamic_cast<CDynLandscapeUser*>(Landscape);
	if (dynLandscape == nullptr)
	{
		nlinfo("DYNSHADOWFLORA: no dyn landscape (not in a dyn world session)");
		return true;
	}
	CDynFloraShadowSelector &selector = dynLandscape->getFloraShadowSelector();

	if (args.empty() || args[0] == "state")
	{
		selector.logState();
		return true;
	}
	if (args[0] == "on" || args[0] == "off")
	{
		selector.setEnabled(args[0] == "on");
		return true;
	}
	if (args[0] == "max" && args.size() >= 2)
	{
		uint maxCasters = 0;
		if (!fromString(args[1], maxCasters) || maxCasters > 32)
		{
			nlinfo("DYNSHADOWFLORA: usage: dyn_shadowflora max <0..32> (current: %u)", selector.getMaxCasters());
			return false;
		}
		selector.setMaxCasters(maxCasters);
		return true;
	}
	if (args[0] == "dist" && args.size() >= 2)
	{
		float radius = 0.f;
		if (!fromString(args[1], radius) || radius < 1.f)
		{
			nlinfo("DYNSHADOWFLORA: usage: dyn_shadowflora dist <m>=1 (current: %.1f)", selector.getRadius());
			return false;
		}
		selector.setRadius(radius);
		return true;
	}

	nlinfo("DYNSHADOWFLORA: usage: dyn_shadowflora [state|on|off|max <n>|dist <m>]");
	return false;
}

// ****************************************************************************
// Shadow receiver probe (docs/DynShadows.md): reports the receiver
// registration state and the counters accumulated by the last main pass. The
// stock shadow manager runs its projection step after the landscape pass, so
// the numbers describe the shadows that were just drawn on the dyn terrain.
NLMISC_COMMAND(dyn_shadow, "Log dyn landscape shadow receiver state and last-frame counters", "[state]")
{
	if (!args.empty() && args[0] != "state")
	{
		nlinfo("DYNSHADOW: usage: dyn_shadow [state]");
		return false;
	}
	extern ULandscape *Landscape;
	CDynLandscapeUser* dynLandscape = dynamic_cast<CDynLandscapeUser*>(Landscape);
	if (dynLandscape == nullptr)
	{
		nlinfo("DYNSHADOW: no dyn landscape (not in a dyn world session)");
		return true;
	}
	nlinfo("DYNSHADOW: receive=%d cfgShadows=%d",
		(int)dynLandscape->canReceiveShadowMap(), (int)ClientCfg.Shadows);
	dynLandscape->logShadowStats();
	return true;
}

// Texture variation tuning: each (biome, material) surface of a newly
// generated mesh is carved into world-space cells whose side follows the
// effective TextureDensity (smallest integer multiple of the 256px-domain
// texture repeat >= 1 m; s_variationCellVoxelsOverride can force a size in
// lod0 voxels); cells land in s_variationGroups texture-variant slots
// through the steepness-gated torus slot tables (see region_mesh.cpp +
// docs/DynLandscapeTextureVariations.md): no two adjacent cells share a
// slot, hence no texture, while the family has enough variants. Tight slot
// counts or solver failure degrade to the structureless cell hash. 0 or 1
// group disables the split (one variant per surface). Applies to newly
// generated meshes only.
NLMISC_COMMAND(dyn_texturevariations, "Set/inspect the mesh texture variation split", "[<groups> [<cellSizeInLod0Voxels|0=auto>]]")
{
	const uint groups = CRegionMesh::s_variationGroups;
	const uint cellOverride = CRegionMesh::s_variationCellVoxelsOverride;
	if (args.empty())
	{
		nlinfo("DYNTEXTURE: groups=%u cellVoxels=%s (manual override in lod0 voxels; auto follows TextureDensity; lod1 groups=%u, lod2 groups=%u)",
			groups,
			cellOverride > 0 ? (std::to_string(cellOverride) + " manual").c_str() : "auto (repeat-aligned)",
			CRegionMesh::s_variationGroupCount(1), CRegionMesh::s_variationGroupCount(2));
		return true;
	}
	uint newGroups = 0;
	fromString(args[0], newGroups);
	if (newGroups > 32)
	{
		nlinfo("DYNTEXTURE: invalid group count %u (max 32)", newGroups);
		return false;
	}
	CRegionMesh::s_variationGroups = newGroups;
	if (args.size() > 1)
	{
		uint newCellVoxels = 0;
		fromString(args[1], newCellVoxels);
		if (newCellVoxels > 64)
		{
			nlinfo("DYNTEXTURE: invalid cell size %u (0 = auto, or 1..64 lod0 voxels)", newCellVoxels);
			return false;
		}
		CRegionMesh::s_variationCellVoxelsOverride = newCellVoxels;
	}
	nlinfo("DYNTEXTURE: groups=%u cellVoxels=%s (applies to newly generated meshes)",
		CRegionMesh::s_variationGroups,
		CRegionMesh::s_variationCellVoxelsOverride > 0
			? (std::to_string(CRegionMesh::s_variationCellVoxelsOverride) + " manual").c_str()
			: "auto (repeat-aligned)");
	return true;
}

// Diffuse texture density tuning (docs/DYNWORLD_LANDSCAPE_DIFFUSE_PLAN.md
// D1/D5): world-space repeat of a bound texture = boundTilePixels / density
// metres, so 128px and 256px tiles render at the same pixel density. 128px
// picks bind a composed 2x2 atlas of the four 128px variants (256px repeat
// domain, each quadrant 128px/density metres). Density comes from each
// environment cfg's TextureDensity (default 256 px/m); this command overrides
// it live for newly bound meshes (0 restores the cfg values).
NLMISC_COMMAND(dyn_texturedensity, "Set/inspect the diffuse texture density in pixels per metre", "[<px/m>]")
{
	if (args.empty())
	{
		nlinfo("DYNTEXTURE: density override=%s",
			CRegionMesh::s_textureDensityOverride > 0.f
				? (std::to_string(CRegionMesh::s_textureDensityOverride) + " px/m (live)").c_str()
				: "none (per-environment cfg)");
		const CMaterialLibrary& lib = CMaterialLibrary::instance();
		for (uint envId = 0; envId <= lib.getMaxEnvironmentId(); ++envId)
		{
			const CEnvironmentDefinition* envDef = lib.getEnvironmentDef(envId);
			if (envDef == nullptr)
				continue;
			const float density = CRegionMesh::textureDensityForBiome((Voxel::BiomeType)envId);
			const float cellMeters = CRegionMesh::variationCellMetersForBiome((Voxel::BiomeType)envId);
			nlinfo("DYNTEXTURE: env %u '%s': cfg=%g px/m effective=%g px/m (128px patch atlas=%g m with %g m quadrants, 256px tile=%g m, variation cell=%g m)",
				envId, envDef->getName(), envDef->getTextureDensity(), density,
				256.f / density, 128.f / density, 256.f / density, cellMeters);
		}
		return true;
	}
	float newDensity = 0.f;
	fromString(args[0], newDensity);
	if (newDensity < 0.f || newDensity > 4096.f)
	{
		nlinfo("DYNTEXTURE: invalid density %g (0 = clear override, max 4096 px/m)", newDensity);
		return false;
	}
	CRegionMesh::s_textureDensityOverride = newDensity;
	if (newDensity > 0.f)
		nlinfo("DYNTEXTURE: density=%g px/m (live override; 128px patch atlas=%g m with %g m quadrants, 256px tile=%g m; variation cells follow density; applies to newly generated meshes, run dyn_regenmesh)",
			newDensity, 256.f / newDensity, 128.f / newDensity, 256.f / newDensity);
	else
		nlinfo("DYNTEXTURE: density override cleared (per-environment cfg; variation cells follow density; applies to newly generated meshes, run dyn_regenmesh)");
	return true;
}

// Texture-variation-index debug view. Equivalent to fragment debug mode 9
// (fragment selector lives in dyn_landscape.cpp g_shaderDebugMode, staged
// through the NlDynLandscape UBO's w component) — dyn_shaderdebug's range
// guard lives in the shared commands.cpp, so the variation view gets its own
// dynworld command instead of widening that guarded range. Every patch is
// painted with the color of its bound tile's index inside the material's
// variation pool: adjacent patches showing the SAME color render the SAME
// texture (fold collision, region-seam repeat); dark gray = unbound/no tile.
NLMISC_COMMAND(dyn_variationdebug, "Toggle the texture-variation-index debug view", "")
{
	extern float g_shaderDebugMode; // dyn_landscape.cpp
	g_shaderDebugMode = (g_shaderDebugMode == 9.f) ? 0.f : 9.f;
	nlinfo("DYNSHADER: variation-index debug view %s (fragment mode %.0f)",
		g_shaderDebugMode == 9.f ? "ON" : "OFF", g_shaderDebugMode);
	return true;
}

// Ground truth for the variation-index debug view: per (material, biome)
// family, every bound texture def with its base name, raw deduped pool size,
// 256px subset size, active effective-candidate count, and raw tile listing.
// A mixed family counts all 128px tiles as one atlas candidate. NEL truncates
// a log line at ~1.1 KB — read the head of long picks=[...] lists.
NLMISC_COMMAND(dyn_variationpools, "Dump the bound texture-variation pools per (material, biome) family", "")
{
	extern ULandscape *Landscape;
	CDynLandscapeUser* dynLandscape = dynamic_cast<CDynLandscapeUser*>(Landscape);
	if (dynLandscape == nullptr)
	{
		nlinfo("DYNSHADER: no dyn landscape (not in a dyn world session)");
		return true;
	}
	const NL3D::CTileBank& tileBank = dynLandscape->getLandscape()->getLandscape().TileBank;
	const CMaterialLibrary& lib = CMaterialLibrary::instance();
	for (uint matId = 0; matId <= lib.getMaxMaterialId(); ++matId)
	{
		const CMaterialDefinition* matDef = lib.getMaterialDef(matId);
		if (matDef == nullptr)
			continue;
		for (uint biomeId = 0; biomeId <= lib.getMaxEnvironmentId(); ++biomeId)
		{
			const CMaterialTextureSet* textSet = matDef->getTextureSet(biomeId);
			if (textSet == nullptr)
				continue;
			for (uint pass = 0; pass < 2; ++pass)
			{
				const std::vector<CMaterialTextureDef>& defs = (pass == 0) ? textSet->m_textures : textSet->m_texturesSides;
				const char* passName = (pass == 0) ? "top" : "side";
				for (uint t = 0; t < defs.size(); ++t)
				{
					const CMaterialTextureDef& def = defs[t];
					if (def.m_variations.empty())
						continue;
					std::string picks;
					const std::vector<uint16>& pickPool = def.pickPool();
					for (uint s = 0; s < pickPool.size(); ++s)
					{
						const NL3D::CTile* tile = tileBank.getTile(pickPool[s]);
						if (tile == nullptr)
							continue;
						if (!picks.empty())
							picks += ", ";
						picks += tile->getRelativeFileName(NL3D::CTile::diffuse);
					}
					nlinfo("DYNSHADER: mat=%s(%u) biome=%u %s[%u] base='%s' pool=%u pool256=%u candidates=%u 128px=%s picks=[%s]",
						matDef->getName(), matId, biomeId, passName, t, def.m_baseName.c_str(),
						(uint)def.m_variations.size(), (uint)def.m_variations256.size(), def.variationCount(),
						CMaterialTextureDef::use128Variations() ? "on" : "off", picks.c_str());
				}
			}
		}
	}
	return true;
}

NLMISC_COMMAND(dyn_transitionpools, "Dump the bank-resolved transition metadata per (material, biome) family", "")
{
	extern ULandscape *Landscape;
	CDynLandscapeUser* dynLandscape = dynamic_cast<CDynLandscapeUser*>(Landscape);
	if (dynLandscape == nullptr)
	{
		nlinfo("DYNSHADER: no dyn landscape (not in a dyn world session)");
		return true;
	}
	const NL3D::CTileBank& tileBank = dynLandscape->getLandscape()->getLandscape().TileBank;
	CDynLandscape& dynLand = static_cast<CDynLandscape&>(dynLandscape->getLandscape()->getLandscape());
	const CMaterialLibrary& lib = CMaterialLibrary::instance();
	for (uint matId = 0; matId <= lib.getMaxMaterialId(); ++matId)
	{
		const CMaterialDefinition* matDef = lib.getMaterialDef(matId);
		if (matDef == nullptr)
			continue;
		for (uint biomeId = 0; biomeId <= lib.getMaxEnvironmentId(); ++biomeId)
		{
			const CMaterialTextureSet* textSet = matDef->getTextureSet(biomeId);
			if (textSet == nullptr)
				continue;
			for (uint pass = 0; pass < 2; ++pass)
			{
				const std::vector<CMaterialTextureDef>& defs = (pass == 0) ? textSet->m_textures : textSet->m_texturesSides;
				const char* passName = (pass == 0) ? "top" : "side";
				for (uint t = 0; t < defs.size(); ++t)
				{
					const CMaterialTextureDef& def = defs[t];
					if (def.m_variations.empty())
						continue;
					std::string displacements;
					for (uint d = 0; d < def.m_displacementMapNames.size(); ++d)
					{
						if (!displacements.empty())
							displacements += ", ";
						displacements += def.m_displacementMapNames[d];
					}
					uint16 maskTileId = def.pickVariation(0);
					std::string maskPath;
					if (maskTileId != 0xFFFFu)
						maskPath = dynLand.resolveTransitionMaskPath(def, tileBank, maskTileId);
					nlinfo("DYNTRANSITION: mat=%s(%u) biome=%u %s[%u] base='%s' tileset=%d/'%s' alpha=%s maskId=%u mask='%s' displace=%u [%s]",
						matDef->getName(), matId, biomeId, passName, t, def.m_baseName.c_str(),
						def.m_tileSetIndex, def.m_tileSetName.c_str(),
						def.m_alphaSetName.empty() ? "?" : def.m_alphaSetName.c_str(),
						def.m_alphaMaskId, maskPath.empty() ? "<missing>" : maskPath.c_str(),
						(uint)def.m_displacementMapIndices.size(), displacements.c_str());
				}
			}
		}
	}
	return true;
}

// Diagnostic A/B switch for the 128px diffuse work: OFF restores the legacy
// 256px-only pools (when available) and disables the patch atlas; ON uses one
// 128px atlas candidate alongside the 256px candidates in mixed families.
// Applies to newly generated meshes — run dyn_regenmesh after toggling.
// Toggling also drops the cached patch atlases
// (meshes still referencing them keep their own CSmartPtr until regenerated).
NLMISC_COMMAND(dyn_diffuse128, "Enable/disable 128px diffuse variations (OFF = legacy 256px-only pools, no patch atlas)", "[0|1]")
{
	bool enable = !CMaterialTextureDef::use128Variations();
	if (!args.empty())
		enable = (args[0] != "0" && args[0] != "off" && args[0] != "false");
	CMaterialTextureDef::setUse128Variations(enable);

	extern ULandscape *Landscape;
	CDynLandscapeUser* dynLandscape = dynamic_cast<CDynLandscapeUser*>(Landscape);
	if (dynLandscape != nullptr)
	{
		static_cast<CDynLandscape&>(dynLandscape->getLandscape()->getLandscape()).clearDiffusePatchAtlasTextures();
	}

	nlinfo("DYNTEXTURE: 128px diffuse variations %s (pool=%s; applies to newly generated meshes, run dyn_regenmesh)",
		enable ? "ON" : "OFF",
		enable ? "256px candidates plus one 128px atlas in mixed families" : "legacy 256px-only when available, no patch atlas");
	return true;
}

// Vegetation on/off toggle. ULandscape has no
// isVegetableActive() getter, so query the concrete model like the other
// dyn_veget* commands. Disabling releases all vegetable blocks (frees the
// vegetable VB space); re-enabling recreates them through the next structural
// sync in updateVegetableBlocks.
NLMISC_COMMAND(dyn_veget, "Toggle dynworld microvegetation on/off", "[0|1]")
{
	extern ULandscape *Landscape;
	CDynLandscapeUser* dynLandscape = dynamic_cast<CDynLandscapeUser*>(Landscape);
	if (dynLandscape == nullptr)
	{
		nlinfo("DYNVEGET: no dyn landscape (not in a dyn world session)");
		return true;
	}
	bool enable = !dynLandscape->isVegetableActive();
	if (!args.empty())
		fromString(args[0], enable);
	dynLandscape->setVegetableActive(enable);
	nlinfo("DYNVEGET: microvegetation %s", enable ? "enabled" : "disabled");
	return true;
}

// Vegetable density knob: percentage of the
// tile-bank density, same semantic as ClientCfg.MicroVegetDensity.
NLMISC_COMMAND(dyn_vegetdensity, "Set microvegetation density (percentage, default from ClientCfg)", "<pct>")
{
	extern ULandscape *Landscape;
	CDynLandscapeUser* dynLandscape = dynamic_cast<CDynLandscapeUser*>(Landscape);
	if (dynLandscape == nullptr)
	{
		nlinfo("DYNVEGET: no dyn landscape (not in a dyn world session)");
		return true;
	}
	float pct = 0.f;
	if (args.empty() || !fromString(args[0], pct))
	{
		nlinfo("DYNVEGET: usage: dyn_vegetdensity <pct> (current: %.0f%%)", dynLandscape->getVegetableDensity() * 100.f);
		return true;
	}
	dynLandscape->setVegetableDensity(pct / 100.f);
	nlinfo("DYNVEGET: vegetable density = %.0f%%", pct);
	return true;
}

// Wireframe toggle: REMOVED — driver-level
// polygon-mode switching corrupts GL3 render state after the first frame
// (terrain back to filled, big flora rendered without fog). Use the
// "dyn_vegetdump" block list for LOD coverage questions instead.

// ****************************************************************************
void CDynLandscapeUser::removeMeshes(const TSectorsList& sectorsToRemove, uint lod)
{
	for (uint i = 0; i < sectorsToRemove.size(); ++i)
	{
		TGenericSectorId sectorId = sectorsToRemove[i];

		if (!isInTransition(sectorId, lod))
		{
			// If sector is not in a transition, remove it
			removeMesh(sectorId, lod);
		}
	}
}

// ****************************************************************************
void CDynLandscapeUser::removeMesh(TGenericSectorId sectorId, uint lod)
{
	CDynLandscape& landscape = static_cast<CDynLandscape&>(_Landscape->getLandscape());
	auto itMesh = landscape.m_regionsList[lod].find(sectorId);

	auto itSector = m_generatedRegions[lod].find(sectorId);
	if (itSector != m_generatedRegions[lod].end())
	{
		m_generatedRegions[lod].erase(itSector);
		nlassert(itMesh != landscape.m_regionsList[lod].end()); // must match content
	}
	else
		nlassert(itMesh == landscape.m_regionsList[lod].end()); // must match content
	
	if (itMesh != landscape.m_regionsList[lod].end())
	{
		landscape.m_regionsList[lod].erase(itMesh);
		// Paging out does NOT invalidate the map: the store is a record of
		// what was explored, not a live view of the resident neighbourhood.
	}
}

// ****************************************************************************
bool CDynLandscapeUser::updateMesh(TGenericSectorId sectorId, uint lod)
{
	CDynLandscape& landscape = static_cast<CDynLandscape&>(_Landscape->getLandscape());
	auto regionMeshIt = landscape.m_regionsList[lod].find(sectorId);
	if (landscape.m_regionsList[lod].end() != regionMeshIt)
	{
		bool transitionInProgress = isInTransition(sectorId, lod);

		CSectorTransition* newTransition = nullptr;
		if (transitionInProgress)
		{
			return false; // wait until previous transition is completed
		}
		else
		{
			// If none exists, create a new one
			newTransition = new CSectorTransition();
			newTransition->m_transitionSpeed = g_updateTransitionSpeed;
			landscape.m_transitionsList.push_back(newTransition);
		}

		if (newTransition != nullptr)
		{
			{
				newTransition->addPreviousMesh(sectorId, regionMeshIt->second, lod);
				TTransitionRegionsContainer& pendingRemoveRegionsLod = m_pendingRemoveRegions[lod];
				auto transIt = pendingRemoveRegionsLod.find(sectorId);
				if (transIt != pendingRemoveRegionsLod.end())
				{ // debug helper, to break in this condition
					pendingRemoveRegionsLod[sectorId] = newTransition;
				}
				else
				{
					pendingRemoveRegionsLod[sectorId] = newTransition;
				}
			}
			//nlassert(m_pendingRemoveRegions[regionMeshIt->first] == nullptr); // just to remember there is an issue here

			// Register the transition
			{
				newTransition->m_nextLod = lod;
				TTransitionRegionsContainer& pendingAddRegionsLod = m_pendingAddRegions[lod];
				auto transIt = pendingAddRegionsLod.find(sectorId);
				if (transIt != pendingAddRegionsLod.end())
				{ // debug helper, to break in this condition
					pendingAddRegionsLod[sectorId] = newTransition;
				}
				else
				{
					pendingAddRegionsLod[sectorId] = newTransition;
				}
			}

			// Post the deferred command for generation
			CGenerateMeshCommand* command = new CGenerateMeshCommand(m_map, sectorId, lod);
			TMapDeferredCommandHandle handle = CMapDeferredCommandManager::instance().addCommand(command);
			m_deferredCommands.push_back(handle);
			m_deferredGenerations[lod].insert(sectorId);
		}
	}

	return true;
}

// ****************************************************************************
float g_OffsetFactor = 8.f;
void CDynLandscapeUser::refreshLodSectors(const CVector& pos, float radius, uint maxExtract /*=0xFFFFFFFF*/)
{
	// Check transient containers are clean
	for (auto& val : m_sectorsToGenerate) { nlassert(val.empty()); }
	for (auto& val : m_sectorsToRemove) { nlassert(val.empty()); }
	nlassert(m_additionalSectors.empty());

	CVector front(MainCam.getMatrix().getJ());

	CVector offsetedPosition = pos + g_OffsetFactor * front;

	// Choose the sectors that are needed
	// Larger LOD, full size
	CAABBox box;
	box.setCenter(offsetedPosition);
	box.setHalfSize(CVector(g_farTransition[g_maxlod], g_farTransition[g_maxlod], g_farTransition[g_maxlod]));
	m_map->selectSectors(box, m_sectorsToGenerate[g_maxlod], g_maxlod);
	CDynLandscape& landscape = static_cast<CDynLandscape&>(_Landscape->getLandscape());

	// Lower LODs
	for (sint lod = sint(g_maxlod) - 1; lod >= sint(g_baselod); --lod)
	{
		// Select the sectors for this LOD
		float factor = std::pow(2, float(lod));
		TSectorsList& currentLodList = m_sectorsToGenerate[lod];
		float transitionDistance = g_farTransition[lod];
		box.setHalfSize(CVector(transitionDistance, transitionDistance, transitionDistance / factor));
		m_map->selectSectors(box, currentLodList, lod);

		size_t sectorsCount = currentLodList.size(); // local size to avoid iterating on additional sectors
		for (uint i = 0; i < sectorsCount; ++i)
		{
			TGenericSectorId id = currentLodList[i];
			TGenericSectorId parentId = CSectorLod::getParentSector(lod, id);
			TSectorsList& parentList = m_sectorsToGenerate[lod + 1];

			// Remove from the upper LOD the sectors with lower LOD
			auto largerLod = std::find(parentList.begin(), parentList.end(), parentId);
			if (largerLod != parentList.end())
			{
				CSectorLod::getSubSectors(lod + 1, *largerLod, m_additionalSectors);

				// And eventually, from this removed sectors, add the missing ones in the current LOD
				for (uint j = 0; j < m_additionalSectors.size(); ++j)
				{
					TGenericSectorId additionalId = m_additionalSectors[j];
					if (std::find(currentLodList.begin(), currentLodList.end(), additionalId) == currentLodList.end())
					{
						currentLodList.push_back(additionalId);
					}
				}

				parentList.erase(largerLod);
				m_additionalSectors.clear();
			}
		}
	}

	// Ask to load transition meshes in priority to end them as quickly as possible
	for (uint lod = 0; lod < LODCOUNT; ++lod)
	{
		for (auto pendingAddIt : m_pendingAddRegions[lod])
		{
			CSectorTransition* transition = pendingAddIt.second;
			TSectorsList& sectorList = m_sectorsToGenerate[transition->m_nextLod];
			if (std::find(sectorList.begin(), sectorList.end(), pendingAddIt.first) == sectorList.end())
			{
				sectorList.push_back(pendingAddIt.first);
				std::swap(sectorList.front(), sectorList.back());
			}
		}
	}

	// Sort out which sector needs to be added and which one needs to be removed
	nlassert(m_added.empty());
	for (uint lod = 0; lod < LODCOUNT; ++lod)
	{
		m_map->diffSectors(m_generatedRegions[lod], m_sectorsToGenerate[lod], m_added, m_sectorsToRemove[lod], lod);
		m_sectorsToGenerate[lod] = m_added;
		m_added.clear();
	}

	// Some debug stuff
	if (g_reloadEnvConfig)
	{
		CMaterialLibrary::getInstance().initialize("material_library.cfg");
		CMaterialLibrary::getInstance().bindMaterials(_Landscape->getLandscape().TileBank);
		g_reloadEnvConfig = false;
	}

	if (g_forceRegenerateMesh)
	{
		landscape.clearGeneratedMeshes();
		for (uint i = 0; i < LOD_COUNT; ++i)
			m_generatedRegions[i].clear();
		g_forceRegenerateMesh = false;
	}

	// Create the transitions according to adds and removes
	buildTransitionMeshes(m_sectorsToGenerate, m_sectorsToRemove, LODCOUNT, maxExtract);

	// Remove all unnecessary sectors from "regular" meshes list
	for (uint lod = 0; lod < LODCOUNT; ++lod)
	{
		removeMeshes(m_sectorsToRemove[lod], lod);
	}

	// Request load all new sectors
	postGenerateMeshesCommands(m_sectorsToGenerate, LODCOUNT);

	// Clean transient containers
	for (auto& val : m_sectorsToGenerate) val.clear();
	for (auto& val : m_sectorsToRemove) val.clear();
	m_additionalSectors.clear();

	// Check for finished generation deferred commands
	updateGenerateMeshesCommands();

	// sync the vegetable blocks against m_regionsList and run
	// the ring-band commits (create/release IGs) under the per-frame budget,
	// inside the vegetable-manager lock window. NB: the viewCenter MUST be the
	// same point the vegetable VP alpha uses, i.e. the landscape refine center
	// (View.refinePos(), = the player in 3rd person), NOT the camera: stock
	// CLandscape::refine()/render() use refineCenter for both the band walk
	// and the alpha, and a camera-vs-player offset makes every ring-edge
	// create land at alpha = camOffset/10 (pop-in while moving forward,
	// disappear-while-visible when moving backward).
	landscape.updateVegetableBlocks(pos);

	// .
	updateTransitionMeshes();

	updateTouchedMeshes();

	// Update IG manager
	m_igManager.refreshZonesAround(pos, g_igFar);
	// Bounded flora shadows follow the view position on a throttled schedule.
	m_igManager.updateFloraShadow(pos);
}

// ****************************************************************************
static bool findTransition(uint lod, TGenericSectorId parentSector, const TSectorsList& candidates, TSectorsList& children)
{
	uint childrenFound = 0;
	CSectorLod::getSubSectors(lod, parentSector, children);
	for (TGenericSectorId childId : children)
	{
		for (TGenericSectorId candidateId : candidates)
		{
			if (childId == candidateId)
			{
				++childrenFound;
			}
		}
	}
	return childrenFound == children.size();
}

static CSectorTransition* findExistingTransition(const TTransitionContainer& transitionsList, TGenericSectorId addedSector, bool& outIsNext)
{
	for (const CSmartPtr<CSectorTransition>& transition : transitionsList)
	{
		const std::vector<TGenericSectorId>& previousContainer = transition->m_previousSectorIds;
		const std::vector<TGenericSectorId>& nextContainer = transition->m_nextSectorIds;

		// First, look inside "previous" sectors
		{
			uint previousSectorsCount = previousContainer.size();
			for (uint i = 0; i < previousSectorsCount; ++i)
			{
				if (previousContainer[i] == addedSector)
				{
					outIsNext = false;
					return transition;
				}
			}
		}

		// Then, check in "next" sectors
		{
			uint nextSectorsCount = nextContainer.size();
			for (uint i = 0; i < nextSectorsCount; ++i)
			{
				if (nextContainer[i] == addedSector)
				{
					outIsNext = true;
					return transition;
				}
			}
		}
	}

	return nullptr;
}

// ****************************************************************************
void CDynLandscapeUser::buildTransitionMeshes(const TSectorsList* sectorsToGenerate, const TSectorsList* sectorsToRemove, uint lodCount, uint maxExtract)
{
	// TODO: the function supports only transitions between 1 level of LOD, while CTransitionRegionMesh supports any LOD difference.
	// Could be worthwhile to support this in here.
	CDynLandscape& landscape = static_cast<CDynLandscape&>(_Landscape->getLandscape());

	nlassert(m_added.empty());
	TSectorsList& childrenSectors = m_added;
	for (uint lod = 1; lod < lodCount; ++lod)
	{
		uint childLod = lod - 1;

		// Transitions from low rez LOD to higher rez LOD
		{
			const TSectorsList& added = sectorsToGenerate[lod];
			const TSectorsList& removed = sectorsToRemove[childLod];
			for (uint i = 0; i < added.size(); ++i)
			{
				TGenericSectorId addedSector = added[i];

				childrenSectors.clear();
				bool transitionOk = findTransition(lod, addedSector, removed, childrenSectors);
				if (transitionOk)
				{
					nlassert(childrenSectors.size() == 8);

					// Find possible existing transition
					bool transitionInProgress = false;
					for (TGenericSectorId childId : childrenSectors)
					{
						if (isInTransition(childId, childLod))
						{
							transitionInProgress = true;
							break;
						}
					}

					if (isInTransition(addedSector, lod))
					{
						transitionInProgress = true;
					}

					CSectorTransition* newTransition = nullptr;
					if (transitionInProgress)
					{
						continue; // wait until previous transition is completed
					}
					else
					{
						// If none exists, create a new one
						newTransition = new CSectorTransition();
						newTransition->m_transitionSpeed = g_defaultTransitionSpeed;
						landscape.m_transitionsList.push_back(newTransition);
					}

					if (newTransition != nullptr)
					{
						// Register the children meshes that need to disappear
						for (TGenericSectorId childId : childrenSectors)
						{
							auto regionMeshIt = landscape.m_regionsList[childLod].find(childId);
							nlassert(landscape.m_regionsList[childLod].end() != regionMeshIt);
							if (landscape.m_regionsList[childLod].end() != regionMeshIt)
							{
								newTransition->addPreviousMesh(childId, regionMeshIt->second, childLod);
								TTransitionRegionsContainer& pendingRemoveRegionsLod = m_pendingRemoveRegions[childLod];
								auto transIt = pendingRemoveRegionsLod.find(childId);
								if (transIt != pendingRemoveRegionsLod.end())
								{ // debug helper, to break in this condition
									pendingRemoveRegionsLod[childId] = newTransition;
								}
								else
								{
									pendingRemoveRegionsLod[childId] = newTransition;
								}
								//nlassert(m_pendingRemoveRegions[regionMeshIt->first] == nullptr); // just to remember there is an issue here
							}
						}

						// Maybe added sector already exist?
						auto regionMeshIt = landscape.m_regionsList[lod].find(addedSector);
						if (landscape.m_regionsList[lod].end() != regionMeshIt)
						{ // debug helper, to break in this condition
							// Should not happen, keep a breakpoint here
							newTransition->addNextMesh(addedSector, regionMeshIt->second, lod);
						}

						// Register the transition
						newTransition->m_nextLod = lod;
						TTransitionRegionsContainer& pendingAddRegionsLod = m_pendingAddRegions[lod];
						auto transIt = pendingAddRegionsLod.find(addedSector);
						if (transIt != pendingAddRegionsLod.end())
						{ // debug helper, to break in this condition
							pendingAddRegionsLod[addedSector] = newTransition;
						}
						else
						{
							pendingAddRegionsLod[addedSector] = newTransition;
						}
					}
				}
			}
		}

		// Transitions from high rez LOD to lower rez LOD
		{
			const TSectorsList& removed = sectorsToRemove[lod];
			const TSectorsList& added = sectorsToGenerate[childLod];
			for (uint i = 0; i < removed.size(); ++i)
			{
				TGenericSectorId removedSector = removed[i];

				childrenSectors.clear();
				bool transitionOk = findTransition(lod, removedSector, added, childrenSectors);
				if (transitionOk)
				{
					nlassert(childrenSectors.size() == 8);

					// Find possible existing transition
					bool transitionInProgress = false;
					if (isInTransition(removedSector, lod))
					{
						transitionInProgress = true;
					}

					for (TGenericSectorId childId : childrenSectors)
					{
						if (isInTransition(childId, childLod))
						{
							transitionInProgress = true;
							break;
						}
					}

					CSectorTransition* newTransition = nullptr;
					if (transitionInProgress)
					{
						continue;
					}
					else
					{
						// If none exists, create a new one
						newTransition = new CSectorTransition();
						newTransition->m_transitionSpeed = g_defaultTransitionSpeed;
						landscape.m_transitionsList.push_back(newTransition);
					}

					if (newTransition != nullptr)
					{
						// Register the mesh that needs to disappear
						auto regionMeshIt = landscape.m_regionsList[lod].find(removedSector);
						nlassert(landscape.m_regionsList[lod].end() != regionMeshIt);
						if (landscape.m_regionsList[lod].end() != regionMeshIt)
						{
							newTransition->addPreviousMesh(removedSector, regionMeshIt->second, lod);
							TTransitionRegionsContainer& pendingRemoveRegionsLod = m_pendingRemoveRegions[lod];
							auto transIt = pendingRemoveRegionsLod.find(removedSector);
							if (transIt != pendingRemoveRegionsLod.end())
							{ // debug helper, to break in this condition
								pendingRemoveRegionsLod[removedSector] = newTransition;
							}
							else
							{
								pendingRemoveRegionsLod[removedSector] = newTransition;
							}
							//nlassert(m_pendingRemoveRegions[regionMeshIt->first] == nullptr); // just to remember there is an issue here
						}

						// Register the transition
						newTransition->m_nextLod = childLod;
						for (TGenericSectorId childSector : childrenSectors)
						{
							// Maybe added sector already exist?
							auto regionMeshIt = landscape.m_regionsList[childLod].find(childSector);
							if (landscape.m_regionsList[childLod].end() != regionMeshIt)
							{ // debug helper, to break in this condition
								// Should not happen, keep a breakpoint here
								newTransition->addNextMesh(childSector, regionMeshIt->second, childLod);
							}

							TTransitionRegionsContainer& pendingAddRegionsLod = m_pendingAddRegions[childLod];
							auto transIt = pendingAddRegionsLod.find(childSector);
							if (transIt != pendingAddRegionsLod.end())
							{ // debug helper, to break in this condition
								pendingAddRegionsLod[childSector] = newTransition;
							}
							else
							{
								pendingAddRegionsLod[childSector] = newTransition;
							}
						}
					}
				}
			}
		}
	}
	m_added.clear();
}

// ****************************************************************************
void CDynLandscapeUser::updateTransitionMeshes()
{
	CDynLandscape& landscape = static_cast<CDynLandscape&>(_Landscape->getLandscape());
	auto transitionIt = landscape.m_transitionsList.begin();
	while (transitionIt != landscape.m_transitionsList.end())
	{
		CSectorTransition* transition = *transitionIt;
		if (transition->isReady())
		{
			if (transition->isComplete())
			{
				extractCompletedTransition(transition);
				transitionIt = landscape.m_transitionsList.erase(transitionIt);
			}
			else
			{
				transition->updateFactors(DT);
				if (transition->m_previousLod == transition->m_nextLod && transition->m_nextFactor >= 1.f)
				{
					for (uint i = 0; i < transition->m_nextMeshes.size(); ++i)
					{
						m_generatedRegions[transition->m_nextLod].insert(transition->m_nextSectorIds[i]);
						landscape.m_regionsList[transition->m_nextLod][transition->m_nextSectorIds[i]] = transition->m_nextMeshes[i];
					}
				}
				++transitionIt;
			}
		}
		else
		{
			++transitionIt;
		}
	}
}

// ****************************************************************************
void CDynLandscapeUser::extractCompletedTransition(CSectorTransition* transition)
{
	CDynLandscape& landscape = static_cast<CDynLandscape&>(_Landscape->getLandscape());

	// Remove "previous" meshes from pending removes
	uint prevMeshesCount = transition->m_previousMeshes.size();
	nlassert(transition->m_previousMeshes.size() == transition->m_previousSectorIds.size()); // sanity check
	for (uint i = 0; i < prevMeshesCount; ++i)
	{
		nlassert(transition->m_previousLod < LODCOUNT);
		TTransitionRegionsContainer& pendingRemoveRegionsLod = m_pendingRemoveRegions[transition->m_previousLod];
		auto pendingMeshIt = pendingRemoveRegionsLod.find(transition->m_previousSectorIds[i]);
		nlassert(pendingMeshIt != pendingRemoveRegionsLod.end());
		if (pendingMeshIt != pendingRemoveRegionsLod.end())
		{
			pendingRemoveRegionsLod.erase(pendingMeshIt);
		}

		if (transition->m_nextLod != transition->m_previousLod)
		{
			removeMesh(transition->m_previousSectorIds[i], transition->m_previousLod);
		}
	}

	// Remove "next" meshes from pending adds
	uint nextMeshesCount = transition->m_nextMeshes.size();
	nlassert(transition->m_nextMeshes.size() == transition->m_nextSectorIds.size()); // sanity check
	for (uint i = 0; i < nextMeshesCount; ++i)
	{
		nlassert(transition->m_nextLod < LODCOUNT);
		TTransitionRegionsContainer& pendingAddRegionsLod = m_pendingAddRegions[transition->m_nextLod];
		auto pendingMeshIt = pendingAddRegionsLod.find(transition->m_nextSectorIds[i]);
		nlassert(pendingMeshIt != pendingAddRegionsLod.end());
		if (pendingMeshIt != pendingAddRegionsLod.end())
		{
			pendingAddRegionsLod.erase(pendingMeshIt);
		}

		// sanity check
		if (transition->m_nextLod != transition->m_previousLod)
		{
			auto meshIt = landscape.m_regionsList[transition->m_nextLod].find(transition->m_nextSectorIds[i]);
			nlassert(meshIt != landscape.m_regionsList[transition->m_nextLod].end());
			nlassert(meshIt->second == transition->m_nextMeshes[i]);
		}

		// The next mesh is fully displayed now: a capture made while the
		// transition was running could have skipped it (displayFactor < 1), so
		// refresh the tiles it covers.
		landscape.markMinimapDirtyForSector(transition->m_nextLod, transition->m_nextSectorIds[i]);
	}
}

// ****************************************************************************
void CDynLandscapeUser::abortTransition(CSectorTransition* transition)
{
	// Remove "previous" meshes from pending removes
	uint prevMeshesCount = transition->m_previousMeshes.size();
	nlassert(transition->m_previousMeshes.size() == transition->m_previousSectorIds.size()); // sanity check
	for (uint i = 0; i < prevMeshesCount; ++i)
	{
		nlassert(transition->m_previousLod < LODCOUNT);
		TTransitionRegionsContainer& pendingRemoveRegionsLod = m_pendingRemoveRegions[transition->m_previousLod];
		auto pendingMeshIt = pendingRemoveRegionsLod.find(transition->m_previousSectorIds[i]);
		nlassert(pendingMeshIt != pendingRemoveRegionsLod.end());
		if (pendingMeshIt != pendingRemoveRegionsLod.end())
		{
			pendingRemoveRegionsLod.erase(pendingMeshIt);
		}
	}

	// Remove "next" meshes from pending adds
	uint nextMeshesCount = transition->m_nextMeshes.size();
	nlassert(transition->m_nextMeshes.size() == transition->m_nextSectorIds.size()); // sanity check
	for (uint i = 0; i < nextMeshesCount; ++i)
	{
		nlassert(transition->m_nextLod < LODCOUNT);
		TTransitionRegionsContainer& pendingAddRegionsLod = m_pendingAddRegions[transition->m_nextLod];
		auto pendingMeshIt = pendingAddRegionsLod.find(transition->m_nextSectorIds[i]);
		nlassert(pendingMeshIt != pendingAddRegionsLod.end());
		if (pendingMeshIt != pendingAddRegionsLod.end())
		{
			pendingAddRegionsLod.erase(pendingMeshIt);
		}
	}

	transition->abort();
}

// ****************************************************************************
bool CDynLandscapeUser::isInTransition(TGenericSectorId sectorId, uint lod) const
{
	const TTransitionRegionsContainer& pendingRemoveRegionsLod = m_pendingRemoveRegions[lod];
	const TTransitionRegionsContainer& pendingAddRegionsLod = m_pendingAddRegions[lod];
	return pendingRemoveRegionsLod.find(sectorId) != pendingRemoveRegionsLod.end()
		|| pendingAddRegionsLod.find(sectorId) != pendingAddRegionsLod.end();
}

// ****************************************************************************
void CDynLandscapeUser::postGenerateMeshesCommands(const TSectorsList* sectorsToGenerate, uint lodCount)
{
	CDynLandscape& landscape = static_cast<CDynLandscape&>(_Landscape->getLandscape());

	for (uint lod = 0; lod < lodCount; ++lod)
	{
		for (TGenericSectorId sectorId : sectorsToGenerate[lod])
		{
			// already generated, should not happen (or need to figure in which situation it does)
			nlassert(landscape.m_regionsList[lod].end() == landscape.m_regionsList[lod].find(sectorId));
			if (landscape.m_regionsList[lod].end() != landscape.m_regionsList[lod].find(sectorId))
				continue;

			nlassert(m_generatedRegions[lod].end() == m_generatedRegions[lod].find(sectorId)); // both containers much match content

			if (m_deferredGenerations[lod].find(sectorId) == m_deferredGenerations[lod].end())
			{
				CGenerateMeshCommand* command = new CGenerateMeshCommand(m_map, sectorId, lod);
				TMapDeferredCommandHandle handle = CMapDeferredCommandManager::instance().addCommand(command);
				m_deferredCommands.push_back(handle);
				m_deferredGenerations[lod].insert(sectorId);
			}
		}
	}
}

// ****************************************************************************
void CDynLandscapeUser::updateGenerateMeshesCommands()
{
	CDynLandscape& landscape = static_cast<CDynLandscape&>(_Landscape->getLandscape());

	for (uint i = 0; i < m_deferredCommands.size(); ++i)
	{
		TMapDeferredCommandHandle handle = m_deferredCommands[i];
		const CMapDeferredCommandResult& commandRes = CMapDeferredCommandManager::instance().getCommand(handle);
		if (commandRes.isReady())
		{
			CGenerateMeshCommand* command = static_cast<CGenerateMeshCommand*>(commandRes.getCommand());
			CMapDeferredCommandManager::instance().removeCommand(handle);

			bindRegionMeshTexture(command->m_outMesh, command->m_sectorId, command->m_lod);

			// Check if the new mesh in part of a transition
			auto inTransitionIt = m_pendingAddRegions[command->m_lod].find(command->m_sectorId);
			if (inTransitionIt != m_pendingAddRegions[command->m_lod].end())
			{
				inTransitionIt->second->addNextMesh(command->m_sectorId, command->m_outMesh, command->m_lod);
			}

			// Check if a mesh already exists for this sector (happens when a transition updates a mesh, with same LOD)
			// It will be updated by the transition later otherwise
			if (landscape.m_regionsList[command->m_lod].find(command->m_sectorId) == landscape.m_regionsList[command->m_lod].end())
			{
				landscape.m_regionsList[command->m_lod][command->m_sectorId] = command->m_outMesh;
				m_generatedRegions[command->m_lod].insert(command->m_sectorId);

				// Freshly visible mesh outside any transition (e.g. spawn in
				// an ungenerated area): refresh the map tiles it covers. The
				// synchronous generateMeshes() path does the same; without
				// this mark a spawn-captured tile keeps its first, partial
				// image until an unrelated transition re-marks it.
				landscape.markMinimapDirtyForSector(command->m_lod, command->m_sectorId);
			}

			// Delete and remove command
			auto deferredRegionGenIt = m_deferredGenerations[command->m_lod].find(command->m_sectorId);
			nlassert(deferredRegionGenIt != m_deferredGenerations[command->m_lod].end());
			m_deferredGenerations[command->m_lod].erase(deferredRegionGenIt);

			std::swap(m_deferredCommands[i--], m_deferredCommands[m_deferredCommands.size() - 1]);
			m_deferredCommands.pop_back();

			delete command;
		}
	}
}

// ****************************************************************************
void CDynLandscapeUser::updateTouchedMeshes()
{
	for (uint lod = 0; lod < LOD_COUNT; ++lod)
	{
		auto sectorIt = m_meshUpdatesNeeded[lod].begin();
		auto sectorsEnd = m_meshUpdatesNeeded[lod].end();
		while (sectorIt != sectorsEnd)
		{
			if (updateMesh(*sectorIt, lod))
			{
				sectorIt = m_meshUpdatesNeeded[lod].erase(sectorIt);
			}
			else
			{
				// The sector is in a transition, will do it later
				++sectorIt;
			}
		}
	}
}

// ****************************************************************************
extern bool g_refresh;
uint g_maxToGeneratePerFrame = 12;
void	CDynLandscapeUser::refreshZonesAround(const CVector &pos, float radius, std::string &zoneAdded, std::string &zoneRemoved, const std::vector<uint16> *validZoneIds)
{
	NL3D_HAUTO_LOAD_LANDSCAPE;

	if (g_refresh)
	{
		refreshLodSectors(pos, radius, g_maxToGeneratePerFrame);
	}

	zoneRemoved= "";
	zoneAdded= "";
	/*CZoneManager::SZoneManagerWork Work;
	// Check if new zone must be added to landscape
	if (_ZoneManager.isWorkComplete(Work))
	{
		if (Work.ZoneAdded)
		{
			if (Work.Zone == (CZone*)-1)
			{
				//nlwarning ("Can't load zone %s", Work.NameZoneAdded.c_str ());
			}
			else
			{
				_Landscape->getLandscape().addZone(*Work.Zone);

				// Yoyo: must check the binds of the new inserted zone.
				try
				{
					_Landscape->getLandscape().checkBinds(Work.Zone->getZoneId());
				}
				catch (const EBadBind &e)
				{
					nlwarning ("Bind error : %s", e.what());
					nlstopex(("Zone Data Bind Error. Please send a report. You may continue but it should crash!"));
				}

				delete Work.Zone;
				zoneAdded = Work.NameZoneAdded;
				zoneAdded = zoneAdded.substr(0, zoneAdded.find('.'));
			}
		}

		// Check if a zone must be removed from landscape
		if (Work.ZoneRemoved)
		{
			_Landscape->getLandscape().removeZone(Work.IdZoneToRemove);
			zoneRemoved = Work.NameZoneRemoved;
			zoneRemoved = zoneRemoved.substr(0, zoneRemoved.find('.'));
		}
	}

	_ZoneManager.checkZonesAround((uint)pos.x, (uint)(-pos.y), (uint)radius, validZoneIds);*/
}

// ****************************************************************************
void CDynLandscapeUser::removeAllZones()
{
	NL3D_HAUTO_LOAD_LANDSCAPE;

	// Ensure Async Loading is ended
	CZoneManager::SZoneManagerWork Work;
	while (_ZoneManager.isLoading())
	{
		if (_ZoneManager.isWorkComplete(Work))
		{
			// Zone to add?
			if (Work.ZoneAdded)
			{
				if (Work.Zone == (CZone*)-1)
				{
					nlwarning ("Can't load zone %s", Work.NameZoneAdded.c_str ());
				}
				else
				{
					// just discard it! cause will be all cleared below
					delete Work.Zone;
				}
			}

			// Zone to remove?
			if (Work.ZoneRemoved)
			{
				_Landscape->getLandscape().removeZone(Work.IdZoneToRemove);
			}
		}
		else
		{
			nlSleep(1);
		}
	}

	// Then do a full clear
	m_igManager.reset();
	m_igManager.init(m_igScene);
	_Landscape->getLandscape().clear();
	_ZoneManager.clear();
}

// ****************************************************************************
void	CDynLandscapeUser::setupStaticLight (const CRGBA &diffuse, const CRGBA &ambiant, float multiply)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->getLandscape().setupStaticLight(diffuse, ambiant, multiply);
}



// ****************************************************************************
void	CDynLandscapeUser::setThreshold (float thre)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->getLandscape().setThreshold(thre);
}
// ****************************************************************************
float	CDynLandscapeUser::getThreshold () const
{
	NL3D_HAUTO_UI_LANDSCAPE;
	return _Landscape->getLandscape().getThreshold();
}
// ****************************************************************************
void	CDynLandscapeUser::setTileNear (float tileNear)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->getLandscape().setTileNear(tileNear);
}
// ****************************************************************************
float	CDynLandscapeUser::getTileNear () const
{
	NL3D_HAUTO_UI_LANDSCAPE;
	return _Landscape->getLandscape().getTileNear();
}
// ****************************************************************************
void	CDynLandscapeUser::setTileMaxSubdivision (uint tileDiv)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->getLandscape().setTileMaxSubdivision(tileDiv);
}
// ****************************************************************************
uint	CDynLandscapeUser::getTileMaxSubdivision ()
{
	NL3D_HAUTO_UI_LANDSCAPE;
	return _Landscape->getLandscape().getTileMaxSubdivision();
}


// ****************************************************************************
std::string	CDynLandscapeUser::getZoneName(const CVector &pos)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	return _ZoneManager.getZoneName((uint)pos.x, (uint)(-pos.y), 0, 0).first;
}


// ****************************************************************************
CVector		CDynLandscapeUser::getHeightFieldDeltaZ(float x, float y) const
{
	NL3D_HAUTO_UI_LANDSCAPE;
	return _Landscape->getLandscape().getHeightFieldDeltaZ(x, y);
}

// ****************************************************************************
void		CDynLandscapeUser::setHeightField(const CHeightMap &hf)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->getLandscape().setHeightField(hf);
}


// ****************************************************************************
void	CDynLandscapeUser::enableVegetable(bool enable)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->getLandscape().enableVegetable(enable);
}

// ****************************************************************************
void	CDynLandscapeUser::setVegetableActive(bool enable)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	CDynLandscape* dynLandscape = static_cast<CDynLandscape*>(&_Landscape->getLandscape());
	dynLandscape->setVegetableActive(enable);
}

// ****************************************************************************
bool	CDynLandscapeUser::isVegetableActive() const
{
	NL3D_HAUTO_UI_LANDSCAPE;
	return _Landscape->getLandscape().isVegetableActive();
}

// ****************************************************************************
void		CDynLandscapeUser::loadVegetableTexture(const std::string &textureFileName)
{
	NL3D_HAUTO_LOAD_LANDSCAPE;
	_Landscape->getLandscape().loadVegetableTexture(textureFileName);
}

// ****************************************************************************
void		CDynLandscapeUser::setupVegetableLighting(const CRGBA &ambient, const CRGBA &diffuse, const CVector &directionalLight)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->getLandscape().setupVegetableLighting(ambient, diffuse, directionalLight);
}

// ****************************************************************************
void		CDynLandscapeUser::setVegetableWind(const CVector &windDir, float windFreq, float windPower, float windBendMin)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->getLandscape().setVegetableWind(windDir, windFreq, windPower, windBendMin);
}

// ****************************************************************************
void		CDynLandscapeUser::setVegetableUpdateLightingFrequency(float freq)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->getLandscape().setVegetableUpdateLightingFrequency(freq);
}


// ****************************************************************************
void		CDynLandscapeUser::setUpdateLightingFrequency(float freq)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->getLandscape().setUpdateLightingFrequency(freq);
}


// ****************************************************************************
void		CDynLandscapeUser::enableAdditive (bool enable)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->enableAdditive(enable);
}
// ****************************************************************************
bool		CDynLandscapeUser::isAdditiveEnabled () const
{
	NL3D_HAUTO_UI_LANDSCAPE;
	return _Landscape->isAdditive ();
}

// ****************************************************************************
void		CDynLandscapeUser::setPointLightDiffuseMaterial(CRGBA diffuse)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->getLandscape().setPointLightDiffuseMaterial(diffuse);
}
// ****************************************************************************
CRGBA		CDynLandscapeUser::getPointLightDiffuseMaterial () const
{
	NL3D_HAUTO_UI_LANDSCAPE;
	return _Landscape->getLandscape().getPointLightDiffuseMaterial();
}

// ****************************************************************************
void		CDynLandscapeUser::setDLMGlobalVegetableColor(CRGBA gvc)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->getLandscape().setDLMGlobalVegetableColor(gvc);
}
// ****************************************************************************
CRGBA		CDynLandscapeUser::getDLMGlobalVegetableColor() const
{
	NL3D_HAUTO_UI_LANDSCAPE;
	return _Landscape->getLandscape().getDLMGlobalVegetableColor();
}
// ****************************************************************************
void		CDynLandscapeUser::updateLightingAll()
{
	NL3D_HAUTO_LANDSCAPE_UPDATE_LIGHTING_ALL;
	_Landscape->getLandscape().updateLightingAll();
}
// ****************************************************************************
void		CDynLandscapeUser::postfixTileFilename (const char *postfix)
{
	NL3D_HAUTO_LANDSCAPE_UPDATE_LIGHTING_ALL;
	_Landscape->getLandscape().TileBank.postfixTileFilename(postfix);
	static_cast<CDynLandscape&>(_Landscape->getLandscape()).setTransitionSeasonPostfix(postfix);
}
// ****************************************************************************
void		CDynLandscapeUser::postfixTileVegetableDesc (const char *postfix)
{
	NL3D_HAUTO_LANDSCAPE_UPDATE_LIGHTING_ALL;
	_Landscape->getLandscape().TileBank.postfixTileVegetableDesc(postfix);
	// The vegetable banks loaded by flushTiles apply the same postfix to
	// their tilesets' desc file names (base name kept when the postfixed
	// .vegetset does not exist — see CDynLandscape::applyVegetSeasonPostfix).
	static_cast<CDynLandscape&>(_Landscape->getLandscape()).setVegetSeasonPostfix(postfix);
}

// ***************************************************************************
void		CDynLandscapeUser::enableReceiveShadowMap(bool state)
{
	_Landscape->enableReceiveShadowMap(state);
	m_igManager.getFloraShadowSelector().setReceiveAllowed(state && canReceiveShadowMap());
}

// ***************************************************************************
bool		CDynLandscapeUser::canReceiveShadowMap() const
{
	return _Landscape->canReceiveShadowMap();
}

// ***************************************************************************
void		CDynLandscapeUser::setRefineCenterAuto(bool mode)
{
	_Landscape->setRefineCenterAuto(mode);
}

// ***************************************************************************
void		CDynLandscapeUser::setRefineCenterUser(const CVector &refineCenter)
{
	_Landscape->setRefineCenterUser(refineCenter);
}

// ***************************************************************************
bool		CDynLandscapeUser::getRefineCenterAuto() const
{
	return _Landscape->getRefineCenterAuto();
}

// ***************************************************************************
const CVector	&CDynLandscapeUser::getRefineCenterUser() const
{
	return _Landscape->getRefineCenterUser();
}


// ***************************************************************************
void CDynLandscapeUser::addTileCallback(ULandscapeTileCallback *cb)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->getLandscape().addTileCallback(cb);
}

// ***************************************************************************
void CDynLandscapeUser::removeTileCallback(ULandscapeTileCallback *cb)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->getLandscape().removeTileCallback(cb);
}

// ***************************************************************************
bool CDynLandscapeUser::isTileCallback(ULandscapeTileCallback *cb)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	return _Landscape->getLandscape().isTileCallback(cb);
}

// ***************************************************************************
void CDynLandscapeUser::setZFunc(UMaterial::ZFunc val)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->getLandscape().setZFunc((CMaterial::ZFunc)val);
}

// ***************************************************************************
const CZone*	CDynLandscapeUser::getZone (sint zoneId) const
{
	NL3D_HAUTO_UI_LANDSCAPE;
	return _Landscape->getLandscape().getZone(zoneId);
}

// ***************************************************************************
void		CDynLandscapeUser::setVegetableDensity(float density)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	_Landscape->getLandscape().setVegetableDensity(density);
}

// ***************************************************************************
float		CDynLandscapeUser::getVegetableDensity() const
{
	NL3D_HAUTO_UI_LANDSCAPE;
	return _Landscape->getLandscape().getVegetableDensity();
}

// ***************************************************************************
float CDynLandscapeUser::getRayCollision(const NLMISC::CVector &start, const NLMISC::CVector &end)
{
	NL3D_HAUTO_UI_LANDSCAPE;
	return _Landscape->getLandscape().getRayCollision(start, end);
}

// ***************************************************************************
void CDynLandscapeUser::voxelTouched(const TVoxelPos& voxelPos, Voxel voxelBefore, Voxel voxelAfter)
{
	if (voxelBefore != voxelAfter)
	{
		const bool beforeObject = voxelBefore.getType() == Voxel::Object;
		const bool afterObject = voxelAfter.getType() == Voxel::Object;
		if (beforeObject && !afterObject)
		{
			m_igManager.removePlantAtVoxel(voxelPos);
		}
		else if (!beforeObject && afterObject)
		{
			m_igManager.addPlantAtVoxel(voxelPos);
		}
		else if (beforeObject && afterObject && voxelBefore.getSheetId() != voxelAfter.getSheetId())
		{
			// Same voxel slot switched to another plant sheet.
			m_igManager.removePlantAtVoxel(voxelPos);
			m_igManager.addPlantAtVoxel(voxelPos);
		}
	}
	if (	voxelBefore != voxelAfter
		&& (voxelBefore.getType() == Voxel::Raw || voxelAfter.getType() == Voxel::Raw))
	{
		TSectorsList sectors;
		sectors.reserve(8);
		for (uint lod = 0; lod < LODCOUNT; ++lod)
		{
			sectors.clear();
			float factor = std::pow(2.f, float(lod));

			float voxelSize = TLoadingSector::VoxelSize * factor;
			CVector voxelsExtent(voxelSize * 2.f, voxelSize * 2.f, voxelSize * 2.f);
			CVector voxelWorldPos(voxelPos);
			voxelWorldPos *= TLoadingSector::VoxelSize;

			CAABBox voxelsAffected;
			voxelsAffected.setCenter(voxelWorldPos);
			voxelsAffected.setHalfSize(voxelsExtent);
			m_map->selectSectors(voxelsAffected, sectors, lod);

			// register the mesh update
			m_meshUpdatesNeeded[lod].insert(sectors.begin(), sectors.end());
		}
	}
}

CSectorTransition::CSectorTransition()
	: m_previousFactor(1.f)
	, m_nextFactor(0.f)
	, m_previousLod(InvalidLod)
	, m_nextLod(InvalidLod)
	, m_transitionSpeed(1.f)
{

}

bool CSectorTransition::isReady() const
{
	uint deltaLod = std::abs(sint(m_previousLod) - sint(m_nextLod));
	uint minMeshCount = std::min(m_previousMeshes.size(), m_nextMeshes.size());
	uint maxMeshCount = std::max(m_previousMeshes.size(), m_nextMeshes.size());
	return minMeshCount > 0 && (maxMeshCount / minMeshCount) == std::powf(8.f, float(deltaLod));
}

bool CSectorTransition::isComplete() const
{
	return m_nextFactor >= 1.f && m_previousFactor <= 0.f;
}

void CSectorTransition::updateFactors(float dt)
{
	const float transitionFactor = dt / m_transitionSpeed;
	if (m_nextFactor < 1.f)
	{
		m_nextFactor = std::min(m_nextFactor + transitionFactor, 1.f);

		for (CSmartPtr<IRegionMesh>& meshPtr : m_nextMeshes)
		{
			CRegionMesh* mesh = static_cast<CRegionMesh*>(meshPtr.getPtr());
			mesh->m_displayFactor = m_nextFactor;
		}
	}

	if (m_nextFactor >= 1.f)
	{
		m_previousFactor = std::max(m_previousFactor - transitionFactor, 0.f);

		for (CSmartPtr<IRegionMesh>& meshPtr : m_previousMeshes)
		{
			CRegionMesh* mesh = static_cast<CRegionMesh*>(meshPtr.getPtr());
			mesh->m_displayFactor = m_previousFactor;
		}
	}
}

void CSectorTransition::abort()
{
	m_previousFactor = 1.f;
	m_nextFactor = 0.f;

	for (CSmartPtr<IRegionMesh>& meshPtr : m_previousMeshes)
	{
		CRegionMesh* mesh = static_cast<CRegionMesh*>(meshPtr.getPtr());
		mesh->m_displayFactor = m_previousFactor;
	}

	for (CSmartPtr<IRegionMesh>& meshPtr : m_nextMeshes)
	{
		CRegionMesh* mesh = static_cast<CRegionMesh*>(meshPtr.getPtr());
		mesh->m_displayFactor = m_nextFactor;
	}
}

void CSectorTransition::swap()
{

}

void CSectorTransition::addPreviousMesh(TGenericSectorId sectorId, NLMISC::CSmartPtr<IRegionMesh> mesh, uint lod)
{
	nlassert(m_previousLod == InvalidLod || m_previousLod == lod);
	nlassert(std::find(m_previousSectorIds.begin(), m_previousSectorIds.end(), sectorId) == m_previousSectorIds.end());
	m_previousLod = lod;
	m_previousMeshes.push_back(mesh);
	m_previousSectorIds.push_back(sectorId);
	static_cast<CRegionMesh*>(mesh.getPtr())->m_displayFactor = m_previousFactor;
}

void CSectorTransition::addNextMesh(TGenericSectorId sectorId, NLMISC::CSmartPtr<IRegionMesh> mesh, uint lod)
{
	nlassert(m_nextLod == InvalidLod || m_nextLod == lod);
	nlassert(std::find(m_nextSectorIds.begin(), m_nextSectorIds.end(), sectorId) == m_nextSectorIds.end());
	m_nextLod = lod;
	m_nextMeshes.push_back(mesh);
	m_nextSectorIds.push_back(sectorId);
	static_cast<CRegionMesh*>(mesh.getPtr())->m_displayFactor = m_nextFactor;
}
