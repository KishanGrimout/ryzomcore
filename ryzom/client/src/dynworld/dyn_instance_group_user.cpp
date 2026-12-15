// DynWorld - based on 'Ryzom - MMORPG Framework <http://dev.ryzom.com/projects/ryzom/>'
// Copyright (C) 2016 Kishan Grimout <kishan.grimout@gmail.com>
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

#include "dyn_instance_group_user.h"

#include "nel/misc/debug.h"
#include "nel/3d/instance_group_user.h"
#include "nel/3d/scene_user.h"
#include "nel/3d/mesh_multi_lod_instance.h"
#include "nel/3d/text_context_user.h"
#include "nel/3d/particle_system_model.h"
#include "nel/misc/path.h"
#include "nel/misc/file.h"
#include "nel/3d/u_instance.h"

#include "dynworld/dyn_landscapeig_manager.h"
#include "dynworld/dyn_continent.h"
#include "dynworld/map_client.h"

#include "game_share/dynworld/environment_definition.h"
#include "game_share/dynworld/material_library.h"
#include "game_share/dynworld/dyn_water_defs.h"
#include "game_share/dynworld/mapgen/mapgen.h"

#include "sheet_manager.h"


using namespace NLMISC;
using namespace NL3D;
using namespace std;

// ***************************************************************************

namespace
{

/**
 * Deterministic per-instance flora hash (docs/DYNWORLD_FLORA_PARAMS_PLAN.md
 * D4, GitHub issue #9): every client derives the same scale and yaw for the
 * same voxel + sheet id, without storing anything in the chunk data.
 */
uint64 floraInstanceHash(sint32 x, sint32 y, sint32 z, uint32 sheetId, uint64 salt)
{
	uint64 h = salt
		^ (uint64(uint32(x)) * 0x9E3779B97F4A7C15ull)
		^ (uint64(uint32(y)) * 0xC2B2AE3D27D4EB4Full)
		^ (uint64(uint32(z)) * 0x165667B19E3779F9ull)
		^ (uint64(sheetId) * 0x27D4EB2F165667C5ull);
	h ^= h >> 33;
	h *= 0xFF51AFD7ED558CCDull;
	h ^= h >> 33;
	h *= 0xC4CEB9FE1A85EC53ull;
	h ^= h >> 33;
	return h;
}

const uint64 FloraHashSalt1 = 0x9E3779B97F4A7C15ull;
const uint64 FloraHashSalt2 = 0xBF58476D1CE4E5B9ull;

/// 24-bit fraction of a hash, as [0, 1).
float floraHashFraction(uint64 h)
{
	return float(h >> 40) * (1.f / 16777216.f);
}

/**
 * Recovers the environment of an object voxel by scanning down its column for
 * the first soil (Raw) voxel and reading its biome. The plant is rooted on
 * that column (mapgen generateTrees writes the object just above the soil
 * surface), so the first Raw below the object cell is its ground. Returns
 * nullptr when the column holds no soil inside the region (unpaged or floating
 * object): the caller then falls back to the neutral defaults.
 */
const CEnvironmentDefinition* lookupObjectEnvironment(TVoxelPos pos, const TRegion& region)
{
	if (CDynContinent::MAP == nullptr)
		return nullptr;
	for (pos.z = std::max(pos.z - 1, (sint32)region.getLowerZ()); pos.z >= (sint32)region.getLowerZ(); --pos.z)
	{
		Voxel v = CDynContinent::MAP->getVoxelAt(pos);
		if (v.getType() == Voxel::Raw)
			return CMaterialLibrary::instance().getEnvironmentDef(v.getBiome());
	}
	return nullptr;
}

}

// ***************************************************************************

UInstanceGroup	*CDynInstanceGroupUser::createInstanceGroup(TGenericSectorId id)
{
	// Create the instance group
	CDynInstanceGroupUser *user = new CDynInstanceGroupUser;

	// Init the class
	if (!user->init (id))
	{
		// Prb, erase it
		delete user;

		// Return error code
		return NULL;
	}

	// return the good value
	return user;
}

// ***************************************************************************

void CDynInstanceGroupUser::createInstanceGroupAsync(TGenericSectorId id, UInstanceGroup	**pIG)
{
	//CAsyncFileManager3D::getInstance().loadIGUser (instanceGroup, pIG);
}

// ***************************************************************************

void CDynInstanceGroupUser::stopCreateInstanceGroupAsync(UInstanceGroup **ppIG)
{
	// Theorically should stop the async file manager but the async file manager can only be stopped
	// between tasks (a file reading) so that is no sense to do anything here
	while (*ppIG == NULL)
	{
		nlSleep (2);
	}
	if (*ppIG != (UInstanceGroup*)-1)
	{
		delete *ppIG;
	}
}

// ***************************************************************************
CDynInstanceGroupUser::CDynInstanceGroupUser()
{
	/* ***********************************************
	 *	WARNING: This Class/Method must be thread-safe (ctor/dtor/serial): no static access for instance
	 *	It can be loaded/called through CAsyncFileManager for instance
	 * ***********************************************/

	_AddToSceneState = StateNotAdded;

	// set user info for possible get
	_InstanceGroup.setUserInterface(this);
}

// ***************************************************************************
CDynInstanceGroupUser::~CDynInstanceGroupUser()
{
	/* ***********************************************
	 *	WARNING: This Class/Method must be thread-safe (ctor/dtor/serial): no static access for instance
	 *	It can be loaded/called through CAsyncFileManager for instance
	 * ***********************************************/

	// ensure all instances proxys are deleted
	removeInstancesUser();
}

// ***************************************************************************
bool CDynInstanceGroupUser::init(TGenericSectorId id, bool async)
{
	TRegion region;
	CDynLandscapeIGManager::TIGSector::getRegion(id, region);

	// prefetch and return if this will generate no vertices
	if (!CDynContinent::MAP->prepareExtraction(region))
		return true;

	NLMISC::CVectorI igPos;
	CDynLandscapeIGManager::TIGSector::s_idToWorldPos(id, igPos.x, igPos.y, igPos.z);

	TVoxelPos pos;
	CInstanceGroup::TInstanceArray instances;
	// Region bounds are INCLUSIVE (PolyVox convention, see
	// CSector::getRegion: upper = lower + SideSizeInVoxels - 1), so the last
	// voxel plane of each sector belongs to this region. A strict '<' scan
	// dropped every object voxel sitting on that plane (x, y or z == upper):
	// such a voxel was never instantiated by this sector, nor by the next one
	// (whose region starts at upper + 1), so the plant existed in the voxel
	// data but was never drawn - the "invisible flora voxel" defect
	// (docs/DynFlora.md 6).
	for (pos.x = region.getLowerX(); pos.x <= region.getUpperX(); ++pos.x)
	{
		for (pos.y = region.getLowerY(); pos.y <= region.getUpperY(); ++pos.y)
		{
			for (pos.z = region.getLowerZ(); pos.z <= region.getUpperZ(); ++pos.z)
			{
				Voxel v = CDynContinent::MAP->getVoxelAt(pos);
				if (v.getType() == Voxel::Object)
				{
					CSheetId sheetId(v.getSheetId());
					CEntitySheet* sheet = SheetMngr.get(sheetId);
					if (sheet != nullptr && sheet->type() == CEntitySheet::PLANT)
					{
						CPlantSheet* plantSheet = static_cast<CPlantSheet*>(sheet);
						CInstanceGroup::CInstance instance;
						instance.Name = plantSheet->getShapeName();

						// Root the plant on the drawn surface instead of the
						// voxel grid: the object cell is the air cell just
						// above the soil cell (mapgen generateTrees) and the
						// marching-cubes iso surface crosses that soil cell
						// anywhere in [floor - 0.5, floor + 0.5] voxels, so the
						// old (pos.z - 1) * VoxelSize base is off by up to half
						// a voxel, and more on a slope where the surface is
						// interpolated across columns. getGroundHeight() with an
						// invalid sector id takes world coordinates and returns
						// the very iso crossing the collision code walks on, so
						// the plant base matches the drawn terrain
						// (docs/DynFlora.md 6).
						const float voxelSize = CDynLandscapeIGManager::TIGSector::VoxelSize;
						const CVector cellCenter((float(pos.x) + 0.5f) * voxelSize,
							(float(pos.y) + 0.5f) * voxelSize,
							(float(pos.z) + 0.5f) * voxelSize);
						float groundZ;
						if (CDynContinent::MAP->getGroundHeight(TLoadingSector::InvalidId, cellCenter, groundZ))
						{
							instance.Pos = CVector(cellCenter.x, cellCenter.y, groundZ);
						}
						else
						{
							// no iso crossing below the object cell (unpaged or
							// floating object): keep the old cell-floor rule
							instance.Pos = CVector(pos) * voxelSize;
							instance.Pos.z -= voxelSize;
						}

						// Per-instance authored parameters (docs/
						// DYNWORLD_FLORA_PARAMS_PLAN.md D4/D8): the environment of
						// the plant's own column carries the scale range and the
						// per-species water rooting mode; the transform itself is
						// derived deterministically from the voxel position so
						// every client computes identical values from the same
						// voxel data. Exact voxel x/y is kept - no jitter.
						const CEnvironmentDefinition* envDef = lookupObjectEnvironment(pos, region);
						float scaleMin = 1.f, scaleMax = 1.f;
						bool onWaterSurface = false;
						if (envDef != nullptr)
						{
							scaleMin = envDef->getFloraScaleMin();
							scaleMax = envDef->getFloraScaleMax();
							const CFloraEntry* entry = envDef->findFloraEntry(v.getSheetId());
							if (entry != nullptr)
							{
								// Per-species legacy scale range (envelope of
								// the .flora forms that reference the plant)
								// overrides the biome-wide envelope: legacy
								// Scale_Min/Max is per-form, and only a few
								// big-tree forms exceed 1.5 (birch 2.5,
								// sailtree 3.6...), so applying the biome
								// envelope to every plant over-scaled the
								// others (docs/DynFlora.md 7).
								if (entry->ScaleMin > 0.f && entry->ScaleMax > 0.f)
								{
									scaleMin = entry->ScaleMin;
									scaleMax = entry->ScaleMax;
								}
								if (entry->rootsOnWaterSurface()
									// The generation convention (object cell = soil
									// surface + 1) makes the flood test pure: the
									// depth gate ran generation-side, the rooting
									// mode is all that is left here.
									&& isFloodedColumn(pos.z - 1, DynWater::WaterLevelVoxel))
								{
									// Legacy Put_On_Water clamp (export.cpp): lift
									// the base up to the shared water plane.
									onWaterSurface = true;
								}
							}
						}
						if (onWaterSurface)
							instance.Pos.z = DynWater::planeWorldZ();

						if (scaleMax < scaleMin)
							std::swap(scaleMin, scaleMax);
						const float t = floraHashFraction(floraInstanceHash(pos.x, pos.y, pos.z, v.getSheetId(), FloraHashSalt1));
						const float s = scaleMin + (scaleMax - scaleMin) * t;
						instance.Scale = CVector(s, s, s);

						// Yaw variation (GitHub issue #9): uniform angle around
						// the world Z axis, independent of the scale range.
						const float yaw = floraHashFraction(floraInstanceHash(pos.x, pos.y, pos.z, v.getSheetId(), FloraHashSalt2)) * 2.f * float(NLMISC::Pi);
						instance.Rot = CQuat(CVector::K, yaw);

						instances.push_back(instance);
					}
					else
					{
						nlwarning("Sheet Id %d is unknown or not a plant sheet", v.getSheetId());
					}
				}
			}
		}
	}

	std::vector<CCluster> dummyClusters;
	std::vector<CPortal> dummyPortals;
	_InstanceGroup.build(CVector(igPos), instances, dummyClusters, dummyPortals);
	
	return true;
}

// ***************************************************************************
void CDynInstanceGroupUser::setTransformNameCallback(ITransformName *pTN)
{
	_InstanceGroup.setTransformNameCallback (pTN);
}


// ***************************************************************************
void CDynInstanceGroupUser::setAddRemoveInstanceCallback(IAddRemoveInstance *callback)
{
	_InstanceGroup.setAddRemoveInstanceCallback(callback);
}


// ***************************************************************************
void CDynInstanceGroupUser::setIGAddBeginCallback(IIGAddBegin *callback)
{
	_InstanceGroup.setIGAddBeginCallback(callback);
}



// ***************************************************************************
void CDynInstanceGroupUser::addToScene(class UScene& scene, UDriver *driver, uint selectedTexture)
{
	// Get driver pointer
	IDriver *cDriver= driver ? NLMISC::safe_cast<CDriverUser*>(driver)->getDriver() : NULL;

	// Add to the scene
	addToScene (((CSceneUser*)&scene)->getScene(), cDriver, selectedTexture);
}

// ***************************************************************************
void CDynInstanceGroupUser::getInstanceMatrix(uint instanceNb, NLMISC::CMatrix &dest) const
{
	_InstanceGroup.getInstanceMatrix(instanceNb, dest);
}


// ***************************************************************************
void CDynInstanceGroupUser::addToScene(class CScene& scene, IDriver *driver, uint selectedTexture)
{
	if (!_InstanceGroup.addToScene (scene, driver, selectedTexture))
		return;
	// Fill in the vector and the map accelerating search of instance by names
	for( uint32 i = 0; i < _InstanceGroup._Instances.size(); ++i)
	{
		string stmp;
		if (_InstanceGroup._Instances[i] != NULL)
		{
			// insert in map (may fail if double name)
			stmp = _InstanceGroup.getInstanceName (i);
			_InstanceMap.insert (map<string,CTransformShape*>::value_type(stmp, _InstanceGroup._Instances[i]));
		}
	}
}

// ***************************************************************************
void CDynInstanceGroupUser::addToSceneAsync(class UScene& scene, UDriver *driver, uint selectedTexture)
{
	IDriver *cDriver= driver ? NLMISC::safe_cast<CDriverUser*>(driver)->getDriver() : NULL;
	// Add to the scene
	_InstanceGroup.addToSceneAsync (((CSceneUser*)&scene)->getScene(), cDriver, selectedTexture);
	_AddToSceneState = StateAdding;
	_AddToSceneTempScene = &scene;
	_AddToSceneTempDriver = driver;
}

// ***************************************************************************
void CDynInstanceGroupUser::stopAddToSceneAsync()
{
	_InstanceGroup.stopAddToSceneAsync ();
}

// ***************************************************************************
UInstanceGroup::TState CDynInstanceGroupUser::getAddToSceneState()
{
	UInstanceGroup::TState newState = (UInstanceGroup::TState)_InstanceGroup.getAddToSceneState ();
	if ((_AddToSceneState == StateAdding) && (newState == StateAdded))
	{
		// Fill in the vector and the map accelerating search of instance by names
		for( uint32 i = 0; i < _InstanceGroup._Instances.size(); ++i)
		{
			string stmp;
			if (_InstanceGroup._Instances[i] != NULL)
			{
				// create but don't want to delete from scene, since added/removed with _InstanceGroup
				// insert in map (may fail if double name)
				stmp = _InstanceGroup.getInstanceName (i);
				_InstanceMap.insert (map<string,CTransformShape*>::value_type(stmp, _InstanceGroup._Instances[i]));
			}
		}
		_AddToSceneState = StateAdded;
	}
	return newState;
}

// ***************************************************************************
void CDynInstanceGroupUser::removeFromScene(class UScene& scene)
{
	_InstanceGroup.removeFromScene (((CSceneUser*)&scene)->getScene());
	// Remove all instance user object in the array/map
	removeInstancesUser();
}

// ***************************************************************************
uint CDynInstanceGroupUser::getNumInstance() const
{
	return _InstanceGroup.getNumInstance ();
}

// ***************************************************************************

const std::string& CDynInstanceGroupUser::getShapeName(uint instanceNb) const
{
	// Check args
	if (instanceNb>=_InstanceGroup.getNumInstance ())
		nlerror("getShapeName*(): bad instance Id");

	return _InstanceGroup.getShapeName (instanceNb);
}

// ***************************************************************************
const std::string& CDynInstanceGroupUser::getInstanceName(uint instanceNb) const
{
	// Check args
	if (instanceNb>=_InstanceGroup.getNumInstance ())
		nlerror("getInstanceName*(): bad instance Id");

	return _InstanceGroup.getInstanceName (instanceNb);
}

// ***************************************************************************
const NLMISC::CVector& CDynInstanceGroupUser::getInstancePos(uint instanceNb) const
{
	// Check args
	if (instanceNb>=_InstanceGroup.getNumInstance ())
		nlerror("getInstancePos*(): bad instance Id");

	return _InstanceGroup.getInstancePos (instanceNb);
}

// ***************************************************************************
const NLMISC::CQuat& CDynInstanceGroupUser::getInstanceRot(uint instanceNb) const
{
	// Check args
	if (instanceNb>=_InstanceGroup.getNumInstance ())
		nlerror("getInstanceRot*(): bad instance Id");

	return _InstanceGroup.getInstanceRot (instanceNb);
}

// ***************************************************************************
const NLMISC::CVector& CDynInstanceGroupUser::getInstanceScale(uint instanceNb) const
{
	// Check args
	if (instanceNb>=_InstanceGroup.getNumInstance ())
		nlerror("getInstanceScale*(): bad instance Id");

	return _InstanceGroup.getInstanceScale (instanceNb);
}

// ***************************************************************************

UInstance CDynInstanceGroupUser::getByName(const std::string &name) const
{
	map<string,CTransformShape*>::const_iterator it = _InstanceMap.find (name);
	if (it != _InstanceMap.end())
		return UInstance (it->second);
	else
		return UInstance ();
}

// ***************************************************************************
sint CDynInstanceGroupUser::getIndexByName(const std::string &name) const
{
	map<string,CTransformShape*>::const_iterator it = _InstanceMap.find (name);
	if (it == _InstanceMap.end()) return -1;
	for(uint k = 0; k < _InstanceGroup._Instances.size(); ++k)
	{
		if (_InstanceGroup._Instances[k] == it->second) return (sint) k;
	}
	return -1;
}


// ***************************************************************************
void CDynInstanceGroupUser::setBlendShapeFactor(const std::string &bsName, float rFactor)
{
	_InstanceGroup.setBlendShapeFactor (bsName, rFactor);
}

// ***************************************************************************

void CDynInstanceGroupUser::createRoot(UScene &scene)
{
	_InstanceGroup.createRoot (((CSceneUser*)&scene)->getScene());
}

// ***************************************************************************
void CDynInstanceGroupUser::setClusterSystemForInstances(UInstanceGroup *pClusterSystem)
{
	_InstanceGroup.setClusterSystemForInstances(&((CDynInstanceGroupUser*)pClusterSystem)->_InstanceGroup);
}

// ***************************************************************************
bool CDynInstanceGroupUser::linkToParentCluster(UInstanceGroup *father)
{
	if (father)
		return _InstanceGroup.linkToParent(&(NLMISC::safe_cast<CDynInstanceGroupUser *>(father)->_InstanceGroup));
	else
	{
		nlwarning("Trying to link a cluster system to a NULL parent cluster");
		return false;
	}
}

// ***************************************************************************
void CDynInstanceGroupUser::getDynamicPortals(std::vector<std::string> &names)
{
	_InstanceGroup.getDynamicPortals (names);
}

// ***************************************************************************
void CDynInstanceGroupUser::setDynamicPortal(std::string& name, bool opened)
{
	_InstanceGroup.setDynamicPortal (name, opened);
}

// ***************************************************************************
bool CDynInstanceGroupUser::getDynamicPortal(std::string& name)
{
	return _InstanceGroup.getDynamicPortal (name);
}

// ***************************************************************************
void CDynInstanceGroupUser::setPos(const NLMISC::CVector &pos)
{
	_InstanceGroup.setPos (pos);
}

// ***************************************************************************
void CDynInstanceGroupUser::setRotQuat(const NLMISC::CQuat &q)
{
	_InstanceGroup.setRotQuat (q);
}

// ***************************************************************************
CVector CDynInstanceGroupUser::getPos()
{
	return _InstanceGroup.getPos ();
}

// ***************************************************************************
CQuat CDynInstanceGroupUser::getRotQuat()
{
	return _InstanceGroup.getRotQuat();
}


// ***************************************************************************
void			CDynInstanceGroupUser::freezeHRC()
{
	_InstanceGroup.freezeHRC();
}

// ***************************************************************************
void			CDynInstanceGroupUser::unfreezeHRC()
{
	_InstanceGroup.unfreezeHRC();
}


// ***************************************************************************
bool			CDynInstanceGroupUser::getStaticLightSetup(NLMISC::CRGBA sunAmbient,
		uint retrieverIdentifier, sint surfaceId, const NLMISC::CVector &localPos,
		std::vector<CPointLightInfluence> &pointLightList, uint8 &sunContribution, NLMISC::CRGBA &localAmbient)
{
	return _InstanceGroup.getStaticLightSetup(sunAmbient, retrieverIdentifier, surfaceId, localPos, pointLightList,
		sunContribution, localAmbient);
}

// ***************************************************************************
/*virtual*/ void CDynInstanceGroupUser::setDistMax(uint instance, float dist)
{
	if (instance > _InstanceGroup.getNumInstance())
	{
		nlwarning("CDynInstanceGroupUser::setDistMax : instance index %d is invalid", instance);
		return;
	}
	if (_InstanceGroup._Instances[instance]) _InstanceGroup._Instances[instance]->setDistMax(dist);
}

// ***************************************************************************
/*virtual*/ float CDynInstanceGroupUser::getDistMax(uint instance) const
{
	if (instance > _InstanceGroup.getNumInstance())
	{
		nlwarning("CDynInstanceGroupUser::getDistMax : instance index %d is invalid", instance);
		return -1.f;
	}
	if (_InstanceGroup._Instances[instance]) return _InstanceGroup._Instances[instance]->getDistMax();
	else return -1.f;
}

// ***************************************************************************
/*virtual*/ void CDynInstanceGroupUser::setCoarseMeshDist(uint instance, float dist)
{
	if (instance > _InstanceGroup.getNumInstance())
	{
		nlwarning("CDynInstanceGroupUser::setCoarseMeshDist : instance index %d is invalid", instance);
		return;
	}
	if (_InstanceGroup._Instances[instance])
	{
		CMeshMultiLodInstance *mmli = dynamic_cast<CMeshMultiLodInstance *>(_InstanceGroup._Instances[instance]);
		if (mmli) mmli->setCoarseMeshDist(dist);
	}
}

// ***************************************************************************
/*virtual*/ float CDynInstanceGroupUser::getCoarseMeshDist(uint instance) const
{
	if (instance > _InstanceGroup.getNumInstance())
	{
		nlwarning("getCoarseMeshDist::getDistMax : instance index %d is invalid", instance);
		return -1.f;
	}
	if (_InstanceGroup._Instances[instance])
	{
		CMeshMultiLodInstance *mmli = dynamic_cast<CMeshMultiLodInstance *>(_InstanceGroup._Instances[instance]);
		if (mmli) return mmli->getCoarseMeshDist();
		else return -1.f;
	}
	else return -1.f;
}

// ***************************************************************************
UInstance	CDynInstanceGroupUser::getInstance(uint instanceNb) const
{
	if(instanceNb<_InstanceGroup._Instances.size())
		return UInstance (_InstanceGroup._Instances[instanceNb]);
	else
		return UInstance ();
}

// ***************************************************************************
void		CDynInstanceGroupUser::removeInstancesUser()
{
	/* ***********************************************
	 *	WARNING: This Class/Method must be thread-safe (ctor/dtor/serial): no static access for instance
	 *	It can be loaded/called through CAsyncFileManager for instance
	 * ***********************************************/

	// clear the array and the map
	_InstanceMap.clear();
}

// ***************************************************************************
UInstanceGroup *CDynInstanceGroupUser::getParentCluster() const
{
	CInstanceGroup	*parent= _InstanceGroup.getParentClusterSystem();
	if(parent)
		// NB: return NULL if this is the GlobalInstanceGroup.
		return parent->getUserInterface();
	else
		return NULL;
}

// ***************************************************************************
void			CDynInstanceGroupUser::displayDebugClusters(UDriver *drv, UTextContext *txtCtx)
{
	if(!drv)
		return;
	CTextContext	*pTxtCtx= NULL;
	if(txtCtx)
		pTxtCtx= &((CTextContextUser*)txtCtx)->getTextContext();
	_InstanceGroup.displayDebugClusters(((CDriverUser*)drv)->getDriver(), pTxtCtx);

	// restore the matrix context cause of font rendering
	((CDriverUser*)drv)->restoreMatrixContext();
}

// ***************************************************************************
bool			CDynInstanceGroupUser::dontCastShadowForInterior(uint instance) const
{
	if (instance>=_InstanceGroup.getNumInstance ())
		return false;
	return _InstanceGroup.getInstance(instance).DontCastShadowForInterior;
}

// ***************************************************************************
bool			CDynInstanceGroupUser::dontCastShadowForExterior(uint instance) const
{
	if (instance>=_InstanceGroup.getNumInstance ())
		return false;
	return _InstanceGroup.getInstance(instance).DontCastShadowForExterior;
}
