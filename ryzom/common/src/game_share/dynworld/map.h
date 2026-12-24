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

#ifndef MAP_HEADER
#define MAP_HEADER

#include "nel/misc/vectord.h"
#include "nel/misc/aabbox.h"
#include "nel/misc/mutex.h"

#include <memory>

#include "game_share/dynworld/polyvox_defs.h"
#include "game_share/dynworld/map_sector.h"
#include "game_share/dynworld/map_deferred_command.h"

class IVoxelListener
{
public:
	virtual void voxelTouched(const TVoxelPos& voxelPos, Voxel voxelBefore, Voxel voxelAfter) {}
	virtual void regionPagedIn(const TRegion& region, TVolume::Chunk* pChunk, const SectorMetadata& infos) {}
	virtual void regionPagedOut(const TRegion& region, TVolume::Chunk* pChunk) {}
};

class ICastCollector;

using SectorStatus = PolyVox::RegionStatus;

class CMapBase
{
public:
	CMapBase();
	virtual ~CMapBase();

	void initMap(TPager* pager, uint64 memoryLimit);

	SectorStatus isSectorLoaded(TLoadingSector::TId sectorIndex) const;

	SectorMetadata* getSectorInfo(TLoadingSector::TId sectorIndex);

	// returns true if all selected sectors are loaded
	// if orderByDist is true, closer sectors will be placed first in sectorsOut
	template <typename SectorType>
	void selectSectors(const NLMISC::CAABBox &bbox, TSectorsList& sectorsOut, uint startRadius = 0) const;

	template <typename SectorType>
	void selectSectors(const NLMISC::CVector& center, uint radius, TSectorsList& sectorsOut, uint startRadius = 0) const;

	template <typename SectorType>
	void selectSectorsNoOrder(const NLMISC::CAABBox &bbox, TSectorsList& sectorsOut) const;

	// generic version
	template <typename SectorType, typename LoadedContainer, typename It2IdFunc, typename FindFunc>
	void diffSectors(const LoadedContainer& loaded, const TSectorsList& input, TSectorsList& added, TSectorsList& removed, It2IdFunc getIdFunc, FindFunc findFunc);

	// version upon loaded sectors (thus SectorType is TLoadingSector and 'loaded' list is m_loadedSectors)
	void diffSectors(const TSectorsList& input, TSectorsList& added, TSectorsList& removed);

	// returns true if it has been loaded, false if it was already loaded
	bool emergeSector(TLoadingSector::TId sectorIndex);

	// Movement prefetch (docs/VoxelVolumePaging.md § 6.7): page the
	// region in on a background worker, latest request wins. Best-effort only:
	// a query that outruns the prefetcher still blocks synchronously (collision
	// queries always block, never fall back to the last-known state).
	//
	// Two hot points are tracked in independent slots: the camera and the player
	// query the same volume (camera collisions vs entity collisions) and the
	// camera can sit behind and far from the player, so a single latest-wins
	// region would let one of them starve the other. The worker pages each
	// pending slot, and merges the two regions into one pass when they are close.
	enum EPrefetchSlot
	{
		PrefetchSlotCamera = 0,
		PrefetchSlotPlayer = 1,
		PrefetchSlotCount = 2
	};

	void prefetchRegionAsync(const TRegion& region, EPrefetchSlot slot = PrefetchSlotCamera);

	// synchronous counterpart (refreshLrAroundNow / initial loads): blocks
	// until every chunk of the region is paged in
	void prefetchRegion(const TRegion& region);

	void flushSectors(const TSectorsList &list);

	NLMISC::CVector getLocalPosition(TLoadingSector::TId, const NLMISC::CVectorD &estimated);
	NLMISC::CVector getGlobalPosition(TLoadingSector::TId, const NLMISC::CVector &estimated);
	NLMISC::CVectorD getDoubleGlobalPosition(TLoadingSector::TId, const NLMISC::CVector &estimated);

	bool isValidPosition(TLoadingSector::TId, const NLMISC::CVector &estimated);
	Voxel getVoxelAt(TLoadingSector::TId, const NLMISC::CVector &estimated);

	Voxel getVoxelAt(const TVoxelPos& voxelPos);
	void setVoxelAt(const TVoxelPos& voxelPos, Voxel voxel);

	// --- movement collision queries (GitHub issue #2, phase B1 of
	// docs/PLAYER_WALL_CLIFF_COLLISION_PLAN.md) -------------------------------

	// Voxels block movement when they are neither Air (empty) nor Liquid
	// (wading). Object voxels are flora identity markers, not collision:
	// their blocking comes from the plant's PACS primitive instead.
	static bool isBlockingVoxel(Voxel voxel)
	{
		Voxel::Type type = voxel.getType();
		return type != Voxel::Air && type != Voxel::Liquid && type != Voxel::Object;
	}

	// --- iso-level collision semantics (plan B7) ---------------------------
	// The rendered terrain is the marching-cubes level set of the voxel
	// densities at threshold MaxDensity/2 interpolated between voxel centers
	// (MarchingCubesController, client g_densityThreshold default). Ground
	// height and wall faces are derived from the same field so collision
	// matches the visual mesh instead of the raw cell solidity.
	// Pinned to the client's default; the B6 config layer will own it.
	static constexpr float IsoThreshold = Voxel::MaxDensity / 2.f;

	// A ground surface steeper than about 45 degrees is a cliff face, not
	// walkable ground. The iso surface is a 3D level set: a cliff edge is a
	// near-vertical plane, so the vertical column crossing alone still
	// reports the top edge while the field drops sideways (finding §6.12).
	// The height gradient of the 4 surrounding column crossings is the
	// unbounded local slope (a bounded density field would saturate at 45
	// degrees on a pure-axis slope, hiding steeper ramps). 0.65 is
	// cos(49.5 deg), slightly steeper than the 45 degrees of a one-voxel rise
	// per cell so the auto-step stays walkable even with the marching-cubes
	// residual (a one-voxel step topped by a partial sheet measures ~47
	// degrees, finding §6.12), while a two-voxel step (63 deg, 0.45) and any
	// real cliff face still refuse.
	static constexpr float MaxWalkableNormalZ = 0.65f;

	// density of a voxel in the ground field: exactly what the mesh
	// extraction samples (Air/Object carry no density, Liquid participates)
	static float getGroundFieldDensity(Voxel voxel)
	{
		return static_cast<float>(voxel.getDensity());
	}

	// density of a voxel in the blocking field: the natural ground density,
	// with Liquid never blocking (wading) and Object never blocking (its
	// collision comes from the plant's PACS primitive, not the voxel cell)
	static float getBlockingFieldDensity(Voxel voxel)
	{
		switch (voxel.getType())
		{
		case Voxel::Object:
		case Voxel::Liquid:
			return 0.f;
		default:
			return static_cast<float>(voxel.getDensity());
		}
	}

	// result of a segment sweep: the first blocking voxel, if any
	struct TSegmentHit
	{
		bool m_hit;
		float m_t;                    // param along the swept segment (0..1); 1.f when no hit
		TVoxelPos m_voxelPos;         // voxel position of the blocking voxel
		NLMISC::CVector m_faceNormal; // outward normal of the blocking face

		TSegmentHit() : m_hit(false), m_t(1.f), m_voxelPos(0, 0, 0), m_faceNormal(0.f, 0.f, 0.f) {}
	};

	// true when the position holds a blocking voxel
	bool isBlockingPosition(TLoadingSector::TId localSector, const NLMISC::CVector &estimated);

	// sweeps the segment (local-sector coordinates) from start to end and fills
	// outHit with the first blocking voxel; returns outHit.m_hit
	bool traceSegment(TLoadingSector::TId localSector, const NLMISC::CVector &start, const NLMISC::CVector &end, TSegmentHit& outHit);

	// locates the ground voxel at/below the estimated position (climbs out of
	// a non-Air voxel like CDynGlobalRetriever::getMeanHeight, else descends to
	// the first non-Air voxel) and returns its outward surface normal in
	// outNormal; returns false when no ground is found within searchMaxVoxels
	bool getGroundNormal(TLoadingSector::TId localSector, const NLMISC::CVector &estimated, NLMISC::CVector& outNormal, Voxel* voxelOut = nullptr, sint searchMaxVoxels = 4 * TLoadingSector::SideSizeInVoxels);

	// ground height at the column under `estimated` in sector-local meters:
	// the IsoThreshold crossing between the surface solid sample and the
	// non-solid sample above it, continuous (no floor quantization), blended
	// bilinearly between the 4 surrounding sample columns to match the
	// laterally interpolated marching-cubes surface (falls back to the exact
	// column when a corner has no ground). Climbs out of a solid start sample,
	// else descends to the first solid sample; bounded by searchMaxVoxels.
	// Returns false when no crossing is found (empty column).
	//
	// outWalkable (optional) reports whether that surface can be walked on:
	// the iso surface is 3D, so a cliff edge is a vertical plane, not just a
	// low column. The height gradient of the 4 surrounding column crossings
	// (the unbounded local slope) must stay above MaxWalkableNormalZ. A
	// missing 4-column patch reports walkable (slope unknown; the void
	// destination rule guards the edge instead).
	bool getGroundHeight(TLoadingSector::TId localSector, const NLMISC::CVector &estimated, float& outHeight, sint searchMaxVoxels = 4 * TLoadingSector::SideSizeInVoxels, bool* outWalkable = nullptr);

	// global voxel-space z of the top of the contiguous blocking-solid mass in
	// column (x,y) that contains fromCellZ (scanning upward), using the iso
	// crossing between the top solid sample and the sub-threshold sample above
	// it. The move test uses it to tell a terrain rise (auto-step) from a wall
	// above the auto-step zone (overhangs included). Returns false when the
	// mass has no top within searchMaxVoxels.
	bool getBlockingTopHeight(sint32 x, sint32 y, sint32 fromCellZ, float& outVoxelZ, sint searchMaxVoxels = 4 * TLoadingSector::SideSizeInVoxels);

	void getLoadedSectors(TSectorsList& outList) const;

	float castRay(const NLMISC::CVector& start, const NLMISC::CVector& end, ICastCollector* hitCollector = nullptr, ICastCollector* emptyVoxelsCollector = nullptr);

	void registerVoxelListener(IVoxelListener* listener);
	void unregisterVoxelListener(IVoxelListener* listener);

	virtual void regionPagedIn(const TRegion& region, TVolume::Chunk* pChunk, const SectorMetadata& infos);
	virtual void regionPagedOut(const TRegion& region, TVolume::Chunk* pChunk, SectorMetadata& outInfos);

protected:
	mutable NLMISC::CMutex m_volumeLock; // TODO: find a better way to avoid concurrent accesses to volume
	TVolume* m_volume;

private:
	// Async region prefetch worker (latest request wins); heap-held
	// so the worker joins before m_volume is deleted (~CMapBase resets it first)
	class CPrefetchWorker;
	std::unique_ptr<CPrefetchWorker> m_prefetchWorker;

	typedef std::map<TLoadingSector::TId, SectorMetadata> TSectorsContainer;
	TSectorsContainer m_loadedSectors;
	TSectorsContainer m_unloadedSectors; // keep cached metadata for unloaded sectors

	typedef std::vector<IVoxelListener*> TVoxelsListenersContainer;
	TVoxelsListenersContainer m_voxelsListerners;
	void voxelTouched(const TVoxelPos& voxelPos, Voxel voxelBefore, Voxel voxelAfter);
};

class CPagerBase : public TPager
{
protected:
	CMapBase& m_map;

public:
	CPagerBase(CMapBase& map) : m_map(map) {}
	virtual ~CPagerBase() {}
};

// Some basic commands
class CPrefetchSectorCommand : public IMapDeferredCommand
{
	void prefetchSector();

	virtual void getName(std::string& name) const override
	{
		name = "Prefetch Sector";
	}

	virtual float getPriority() const override
	{
		return -2.f;
	}
public:
	CPrefetchSectorCommand(CMapBase* map, TLoadingSector::TId sectorId, const IMapDeferredCommand* parent = nullptr);

	virtual bool execute() override;

	CMapBase* m_map;
	TLoadingSector::TId m_sectorId;
};

#include "map.hpp"

#endif
