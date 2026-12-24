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
#include "nel/misc/common.h"
#include "nel/3d/instance_group_user.h"
#include "nel/3d/scene_user.h"
#include "nel/3d/scene.h"
#include "nel/3d/shape.h"
#include "nel/3d/transform_shape.h"
#include "nel/3d/mesh_multi_lod_instance.h"
#include "nel/3d/text_context_user.h"
#include "nel/3d/particle_system_model.h"
#include "nel/misc/path.h"
#include "nel/misc/file.h"
#include "nel/3d/u_instance.h"

#include "nel/pacs/u_move_container.h"
#include "nel/pacs/u_move_primitive.h"

#include "pacs_client.h"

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

extern bool IsInDynWorldSession;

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

// Mirrors RZ_PRIM_ZEXT_BLOCK_AVOIDANCE in ig_callback.cpp for the dyn-owned
// flora primitive creation (obstacle non-trigger primitives get a small
// vertical extension to avoid ground-blocking artifacts).
const float FloraPrimZExtBlockAvoidance = 2.0f;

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

/**
 * Builds the CInstanceGroup instance (shape, rooted position, deterministic
 * scale/yaw) for one Object voxel. Shared by the sector scan (init) and the
 * targeted single-voxel creation path. Returns false for non-plant sheets.
 */
bool makePlantInstance(const TVoxelPos &pos, const Voxel &v, const TRegion &region, CInstanceGroup::CInstance &instance)
{
	CSheetId sheetId(v.getSheetId());
	CEntitySheet* sheet = SheetMngr.get(sheetId);
	if (sheet == nullptr || sheet->type() != CEntitySheet::PLANT)
	{
		nlwarning("Sheet Id %d is unknown or not a plant sheet", v.getSheetId());
		return false;
	}
	CPlantSheet* plantSheet = static_cast<CPlantSheet*>(sheet);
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
	return true;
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
	_AddToSceneTempScene = NULL;
	_AddToSceneTempDriver = NULL;
	_Scene = NULL;
	_Driver = NULL;
	_SelectedTexture = 0;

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
	_InstanceVoxels.clear();
	_VoxelToInstance.clear();
	_InstancePrims.clear();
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
	_InstanceVoxels.clear();
	_VoxelToInstance.clear();
	_InstancePrims.clear();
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
					CInstanceGroup::CInstance instance;
					if (makePlantInstance(pos, v, region, instance))
					{
						uint32 index = (uint32)instances.size();
						instances.push_back(instance);
						_InstanceVoxels.push_back(pos);
						_VoxelToInstance[pos] = index;
						_InstancePrims.push_back(std::vector<NLPACS::UMovePrimitive *>());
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
	_Scene = &scene;
	_Driver = driver;
	_SelectedTexture = selectedTexture;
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
	_Scene = NULL;
	_Driver = NULL;
	_SelectedTexture = 0;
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
sint CDynInstanceGroupUser::getInstanceIndexAtVoxel(const TVoxelPos &voxelPos) const
{
	std::map<TVoxelPos, uint32>::const_iterator it = _VoxelToInstance.find(voxelPos);
	if (it == _VoxelToInstance.end())
		return -1;
	uint32 index = it->second;
	if (index >= _InstanceVoxels.size() || index >= _InstanceGroup._InstancesInfos.size())
		return -1;
	if (_InstanceVoxels[index] != voxelPos)
		return -1;
	if (_InstanceGroup._InstancesInfos[index].Name.empty())
		return -1;
	return (sint)index;
}

// ***************************************************************************
CTransformShape *CDynInstanceGroupUser::getInstanceShapeAtVoxel(const TVoxelPos &voxelPos) const
{
	sint index = getInstanceIndexAtVoxel(voxelPos);
	if (index < 0)
		return NULL;
	if ((uint32)index >= _InstanceGroup._Instances.size())
		return NULL;
	return _InstanceGroup._Instances[(uint32)index];
}

// ***************************************************************************
void CDynInstanceGroupUser::createPrimsForInstance(uint index, NLPACS::UMoveContainer *pacs)
{
	if (pacs == NULL)
		return;
	if (index >= _InstanceGroup._InstancesInfos.size())
		return;
	if (_InstancePrims.size() < _InstanceGroup._InstancesInfos.size())
		_InstancePrims.resize(_InstanceGroup._InstancesInfos.size());
	if (!_InstancePrims[index].empty())
		return;
	const std::string &shapeName = _InstanceGroup.getShapeName(index);
	if (shapeName.empty())
		return;

	// A plant without a matching .pacs_prim entry gets no collision (D7).
	TPacsPrimMap::iterator pbIt = PacsPrims.find(NLMISC::toLowerAscii(NLMISC::CFile::getFilenameWithoutExtension(shapeName)));
	if (pbIt == PacsPrims.end())
		return;

	NLMISC::CMatrix instanceMatrix;
	_InstanceGroup.getInstanceMatrix(index, instanceMatrix);
	NLMISC::CVector pos;
	float angle;
	NLMISC::CVector scale = _InstanceGroup.getInstanceScale(index);
	NLPACS::UMoveContainer::getPACSCoordsFromMatrix(pos, angle, instanceMatrix);

	std::vector<NLPACS::UMovePrimitive *> addedPrims;
	pacs->addCollisionnablePrimitiveBlock(pbIt->second, 0, 1, &addedPrims, angle, pos, !IsInDynWorldSession, scale);

	// DYN-PACS (issue #27): the shipped .pacs_prim blocks carry
	// COLLISION_MASK 0, so NPC entity prims (occlusion MaskColNpc, collision
	// MaskColNone) never pair with flora prims. OR the character collision
	// bits into the flora prims' CollisionMask so NPC sweeps pair with flora
	// too (the player prim pairs through its own mask 0x7 either way).
	const NLPACS::UMovePrimitive::TCollisionMask floraCollisionMask =
		MaskColPlayer | MaskColNpc | MaskColDoor;
	for (uint i = 0; i < addedPrims.size(); ++i)
	{
		if (addedPrims[i])
			addedPrims[i]->setCollisionMask(addedPrims[i]->getCollisionMask() | floraCollisionMask);
	}

	// Mirrors CIGCallback::CIGInstance::instanceGroupAdded (ig_callback.cpp):
	// warn on primitives larger than a collision cell and extend obstacle
	// non-trigger primitives vertically to avoid ground blocking artifacts.
	for (uint i = 0; i < addedPrims.size(); ++i)
	{
		if (addedPrims[i])
		{
			float sizeX, sizeY;
			if (addedPrims[i]->getPrimitiveType() == NLPACS::UMovePrimitive::_2DOrientedBox)
			{
				float width, depth;
				addedPrims[i]->getSize(width, depth);
				double orientation = addedPrims[i]->getOrientation(addedPrims[i]->getFirstWorldImageV());
				float cosa = (float)fabs(cos(orientation));
				float sina = (float)fabs(sin(orientation));
				sizeX = width * cosa + depth * sina;
				sizeY = width * sina + depth * cosa;
			}
			else
			{
				sizeX = sizeY = 2.f * addedPrims[i]->getRadius();
			}
			if (sizeX > (float)RYZOM_PACS_PRIMITIVE_SIZE_MAX || sizeY > (float)RYZOM_PACS_PRIMITIVE_SIZE_MAX)
			{
				nlwarning("ASSET ERROR: the collision %u of '%s' at (%.1f, %.1f) is %.2f x %.2f m with the scale %.3f of its instance, the largest that collides over its whole size is %d m; reduce the scale of the instance or the collision of the shape",
					i, shapeName.c_str(), pos.x, pos.y, sizeX, sizeY, scale.x, (int)RYZOM_PACS_PRIMITIVE_SIZE_MAX);
			}
		}
		if (addedPrims[i] && addedPrims[i]->getObstacle() && addedPrims[i]->getTriggerType() == NLPACS::UMovePrimitive::NotATrigger)
			addedPrims[i]->setHeight(addedPrims[i]->getHeight() + FloraPrimZExtBlockAvoidance);
	}
	_InstancePrims[index].insert(_InstancePrims[index].end(), addedPrims.begin(), addedPrims.end());
}

// ***************************************************************************
void CDynInstanceGroupUser::removePrimsForInstance(uint index, NLPACS::UMoveContainer *pacs)
{
	if (index >= _InstancePrims.size())
		return;
	std::vector<NLPACS::UMovePrimitive *> &prims = _InstancePrims[index];
	if (pacs != NULL)
	{
		for (uint i = 0; i < prims.size(); ++i)
		{
			if (prims[i] != NULL)
				pacs->removePrimitive(prims[i]);
		}
	}
	// If PACS is null the container was already released: forget the handles.
	prims.clear();
}

// ***************************************************************************
void CDynInstanceGroupUser::createPrimsForAllInstances(NLPACS::UMoveContainer *pacs)
{
	if (pacs == NULL)
		return;
	if (_InstancePrims.size() < _InstanceGroup._InstancesInfos.size())
		_InstancePrims.resize(_InstanceGroup._InstancesInfos.size());
	for (uint index = 0; index < _InstanceGroup._InstancesInfos.size(); ++index)
	{
		if (_InstanceGroup._InstancesInfos[index].Name.empty())
			continue;
		createPrimsForInstance(index, pacs);
	}
}

// ***************************************************************************
void CDynInstanceGroupUser::removeAllPrims(NLPACS::UMoveContainer *pacs)
{
	for (uint index = 0; index < _InstancePrims.size(); ++index)
		removePrimsForInstance(index, pacs);
}

// ***************************************************************************
bool CDynInstanceGroupUser::attachInstanceToScene(uint index)
{
	if (_Scene == NULL)
		return false;
	if (index >= _InstanceGroup._InstancesInfos.size())
		return false;
	if (_InstanceGroup._Instances.size() < _InstanceGroup._InstancesInfos.size())
		_InstanceGroup._Instances.resize(_InstanceGroup._InstancesInfos.size(), NULL);
	CInstanceGroup::CInstance &info = _InstanceGroup._InstancesInfos[index];
	if (info.Name.empty())
		return false;
	if (_InstanceGroup._Instances[index] != NULL)
		return true;
	if (info.DontAddToScene)
		return false;

	std::string shapeName;
	_InstanceGroup.getShapeName(index, shapeName);
	if (shapeName.empty())
		return false;
	if (nlstricmp(NLMISC::CFile::getExtension(shapeName), "pacs_prim") == 0)
	{
		nlwarning("Can't read %s (not a shape)", shapeName.c_str());
		return false;
	}
	CTransformShape *shape = _Scene->createInstance(shapeName);
	if (shape == NULL)
	{
		nlwarning("Not found '%s' file", shapeName.c_str());
		return false;
	}
	_InstanceGroup._Instances[index] = shape;
	_InstanceMap.insert(std::map<std::string, CTransformShape *>::value_type(
		_InstanceGroup.getInstanceName(index), shape));

	shape->setPos(info.Pos);
	shape->setRotQuat(info.Rot);
	shape->setScale(info.Scale);
	shape->setPivot(CVector::Null);
	if (info.Visible)
		shape->show();
	else
		shape->hide();
	// Dyn flora instances have no precomputed static light setup (the
	// CInstance default StaticLightEnabled is false). loadZoneIG passes a
	// null driver to addToScene, so fall back to the scene driver.
	IDriver *driver = _Driver != NULL ? _Driver : (_Scene != NULL ? _Scene->getDriver() : NULL);
	if (driver != NULL && shape->Shape != NULL)
		shape->Shape->flushTextures(*driver, _SelectedTexture);

	// The IG root (and each instance) was freezeHRC()'d at the end of the
	// sector load (CInstanceGroup::addToSceneWhenAllShapesLoaded ->
	// freezeHRC() -> _Root->freezeHRC(), nel/src/3d/scene_group.cpp:817-818/
	// 1207-1210). The HRC traversal is cached, so a child linked without
	// unfreezing the parent first would never be rendered. _Root has
	// DontUnfreezeChildren=true (createRoot, scene_group.cpp:517), so
	// unfreezing it does not touch the already-frozen instances. The correct
	// order is: unfreeze parent -> link -> freeze the new shape -> re-freeze
	// the parent, so the parent's traversal includes the frozen new child.
	bool linked = false;
	CTransform *newParent = NULL;
	if (info.nParent != -1 && info.nParent >= 0
		&& (uint32)info.nParent < _InstanceGroup._Instances.size()
		&& _InstanceGroup._Instances[info.nParent] != NULL)
	{
		newParent = _InstanceGroup._Instances[info.nParent];
	}
	else if (_InstanceGroup._Root != NULL)
	{
		newParent = _InstanceGroup._Root;
	}
	if (newParent != NULL)
	{
		newParent->unfreezeHRC();
		newParent->hrcLinkSon(shape);
		shape->freezeHRC();
		newParent->freezeHRC();
		linked = true;
	}
	if (!linked)
	{
		// No root to attach to: delete the instance rather than leaving it
		// unlinked and leaking in the scene.
		for (std::map<std::string, CTransformShape *>::iterator mapIt = _InstanceMap.begin(); mapIt != _InstanceMap.end();)
		{
			if (mapIt->second == shape)
				mapIt = _InstanceMap.erase(mapIt);
			else
				++mapIt;
		}
		_Scene->deleteInstance(shape);
		_InstanceGroup._Instances[index] = NULL;
		return false;
	}
	// Dyn flora instances have no clusters: they are tested against the IG's
	// cluster system, like the stock cluster-less instances.
	shape->setClusterSystem(_InstanceGroup._ClusterSystemForInstances);
	return true;
}

// ***************************************************************************
bool CDynInstanceGroupUser::addPlantInstanceAtVoxel(const TVoxelPos &voxelPos, NLPACS::UMoveContainer *pacs)
{
	if (CDynContinent::MAP == NULL)
		return false;
	if (_VoxelToInstance.find(voxelPos) != _VoxelToInstance.end())
		return false;
	Voxel v = CDynContinent::MAP->getVoxelAt(voxelPos);
	if (v.getType() != Voxel::Object)
		return false;

	TRegion oneVoxel(voxelPos.x, voxelPos.y, voxelPos.z, voxelPos.x, voxelPos.y, voxelPos.z);
	TVoxelPos pos = voxelPos;
	TGenericSectorId sectorId = CDynLandscapeIGManager::TIGSector::getRegionId(oneVoxel);
	TRegion region;
	CDynLandscapeIGManager::TIGSector::getRegion(sectorId, region);
	CInstanceGroup::CInstance instance;
	if (!makePlantInstance(pos, v, region, instance))
		return false;

	sint reuseIndex = -1;
	for (uint i = 0; i < _InstanceVoxels.size() && i < _InstanceGroup._InstancesInfos.size(); ++i)
	{
		if (_InstanceVoxels[i] == voxelPos && _InstanceGroup._InstancesInfos[i].Name.empty())
		{
			reuseIndex = (sint)i;
			break;
		}
	}

	uint32 index;
	if (reuseIndex >= 0)
	{
		index = (uint32)reuseIndex;
		_InstanceGroup._InstancesInfos[index] = instance;
		if (_InstancePrims.size() <= index)
			_InstancePrims.resize(index + 1);
		_InstancePrims[index].clear();
		if (index < _InstanceGroup._Instances.size())
			_InstanceGroup._Instances[index] = NULL;
	}
	else
	{
		index = (uint32)_InstanceGroup._InstancesInfos.size();
		_InstanceGroup._InstancesInfos.push_back(instance);
		_InstanceVoxels.push_back(voxelPos);
		if (_InstancePrims.size() < _InstanceVoxels.size())
			_InstancePrims.push_back(std::vector<NLPACS::UMovePrimitive *>());
	}
	_VoxelToInstance[voxelPos] = index;

	if (_Scene != NULL)
	{
		if (_InstanceGroup._Instances.size() < _InstanceGroup._InstancesInfos.size())
			_InstanceGroup._Instances.resize(_InstanceGroup._InstancesInfos.size(), NULL);
		attachInstanceToScene(index);
		createPrimsForInstance(index, pacs);
	}
	return true;
}

// ***************************************************************************
bool CDynInstanceGroupUser::removePlantInstanceAtVoxel(const TVoxelPos &voxelPos, NLPACS::UMoveContainer *pacs)
{
	std::map<TVoxelPos, uint32>::iterator it = _VoxelToInstance.find(voxelPos);
	if (it == _VoxelToInstance.end())
		return false;
	uint32 index = it->second;
	if (index >= _InstanceGroup._InstancesInfos.size())
	{
		_VoxelToInstance.erase(it);
		return false;
	}
	CTransformShape *shape = index < _InstanceGroup._Instances.size() ? _InstanceGroup._Instances[index] : NULL;

	removePrimsForInstance(index, pacs);

	if (shape != NULL)
	{
		if (_Scene != NULL)
			_Scene->deleteInstance(shape);
		for (std::map<std::string, CTransformShape *>::iterator mapIt = _InstanceMap.begin(); mapIt != _InstanceMap.end();)
		{
			if (mapIt->second == shape)
				mapIt = _InstanceMap.erase(mapIt);
			else
				++mapIt;
		}
	}
	if (index < _InstanceGroup._Instances.size())
		_InstanceGroup._Instances[index] = NULL;
	// Tombstone: empty Name makes later addToScene skip this slot.
	_InstanceGroup._InstancesInfos[index].Name.clear();
	_InstanceGroup._InstancesInfos[index].InstanceName.clear();
	_VoxelToInstance.erase(it);
	return true;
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
