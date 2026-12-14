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

#include "dyn_global_retriever.h"

#include "game_share/dynworld/map.h"
#include "game_share/dynworld/map_sector.h"
#include "game_share/dynworld/dyn_water_defs.h"
#include "game_share/dynworld/prefetch_region.h"
#include "game_share/dynworld/voxel_paging_stats.h"

#include "nel/misc/async_file_manager.h"
#include "nel/misc/hierarchical_timer.h"

#include <limits>
#include <cmath>
using namespace std;
using namespace NLMISC;
using namespace NLPACS;

H_AUTO_DECL ( NLPACS_Refresh_LR_Around )
H_AUTO_DECL ( NLPACS_Retrieve_Position )

#define	NLPACS_HAUTO_REFRESH_LR_AROUND	H_AUTO_USE ( NLPACS_Refresh_LR_Around )
#define	NLPACS_HAUTO_RETRIEVE_POSITION	H_AUTO_USE ( NLPACS_Retrieve_Position )

CDynGlobalRetriever::CDynGlobalRetriever(const CDynRetrieverBank *bank, CMapBase* map)
	: NLPACS::CGlobalRetriever(bank)
	, m_map(map)
{
	_BBox.setCenter(CVector::Null);
	float maxFloat = std::numeric_limits<float>::max();
	_BBox.setHalfSize(CVector(maxFloat, maxFloat, maxFloat));
}

CVector g_prefetchBound(25.f, 25, 25); // to keep "hot" what is just around
bool g_forceRegenerate = false;
// Collision-path probes (MVDBG/MVDBG2/MVDBG3/MVDBG4 in testCylinderMove,
// docs/VoxelTerrainCollision.md § 5). Off by default: besides ~100 warnings/s
// while walking, MVDBG3 reads the point-mirrored voxel, which pages in (and can
// generate) a chunk at the mirrored world location on the movement thread.
// Toggled by the dyn_collisiondebug client command.
bool g_dynCollisionDebug = false;

// Movement prefetch (docs/VoxelVolumePaging.md § 6.7): the hot-neighborhood region for a
// position, in global voxel coords (the frame getDoubleGlobalPosition feeds to
// traceSegment). The radius is clamped to the hot box: callers pass the
// static-PACS streaming radius (400 m), far beyond what the voxel cache should
// ever hold.
//
// The box is dragged along the hot point's velocity so the prefetcher starts on
// the chunks it is heading towards: a chunk absent entirely is generated
// synchronously (~145 ms average, ~400 ms worst) by whichever query touches it
// first, and without a lead the prefetch trails the player by exactly the
// generation time. The lead is clamped inside the box by makePrefetchRegion, so
// a teleport can never fling the prefetch across the world.
static const float kPrefetchLeadSeconds = 0.5f;
// Velocity smoothing time constant (s): short enough to follow a turn, long
// enough that single-frame jitter does not swing the lead around.
static const float kPrefetchVelocityTauSeconds = 0.25f;
// Player requests are throttled: the collision service calls its entry points
// several times per tick, the prefetch only needs a fresh target now and then.
static const float kPlayerPrefetchIntervalSeconds = 0.1f;
// Above this speed the displacement is a teleport / sector change, not motion:
// drop the estimate instead of leading the prefetch somewhere unrelated.
static const float kPrefetchMaxSpeedMps = 50.f;

// Smoothed velocity of one hot point (camera or player). Positions are world
// meters; the clock is the caller's (the camera moves with the render loop, the
// player with the movement service).
struct SHotPointTracker
{
	NLMISC::CVector m_lastPosition;
	NLMISC::CVector m_velocity;
	NLMISC::TTicks m_lastTime;
	bool m_valid;

	SHotPointTracker()
		: m_lastPosition(NLMISC::CVector::Null)
		, m_velocity(NLMISC::CVector::Null)
		, m_lastTime(0)
		, m_valid(false)
	{}

	NLMISC::CVector update(const NLMISC::CVector &position, NLMISC::TTicks now)
	{
		if (m_valid && now > m_lastTime)
		{
			const float dt = (float)NLMISC::CTime::ticksToSecond(now - m_lastTime);
			if (dt > 0.f && dt < 1.f)
			{
				const NLMISC::CVector instantaneous = (position - m_lastPosition) * (1.f / dt);
				if (instantaneous.norm() > kPrefetchMaxSpeedMps)
					m_velocity = NLMISC::CVector::Null;
				else
				{
					// exponential smoothing, weight of the new sample follows dt
					const float alpha = std::exp(-dt / kPrefetchVelocityTauSeconds);
					m_velocity = m_velocity * alpha + instantaneous * (1.f - alpha);
				}
			}
			else
			{
				// first update after a long gap: no usable dt
				m_velocity = NLMISC::CVector::Null;
			}
		}
		m_lastPosition = position;
		m_lastTime = now;
		m_valid = true;
		return m_velocity;
	}
};

static TRegion s_hotRegionAround(const CVector &position, const CVector &velocity)
{
	return makePrefetchRegion(position, velocity, g_prefetchBound, kPrefetchLeadSeconds);
}

// Player hot point: movement/collision queries run at the *player* position,
// which can sit far from the camera (zoom-out, free look). Requested from the
// collision entry points themselves, which already receive the UGlobalPosition
// (no client-side edit needed). Skipped for an unknown sector frame (tests,
// teleporting entities), and throttled since these entry points run several
// times per tick.
static void s_prefetchPlayerHotPoint(CMapBase *map, const UGlobalPosition &startPos)
{
	if (map == NULL || startPos.InstanceId == TLoadingSector::InvalidId)
		return;

	static thread_local SHotPointTracker s_playerTracker;
	static thread_local NLMISC::TTicks s_lastRequest = 0;

	const NLMISC::TTicks now = NLMISC::CTime::getPerformanceTime();
	if (s_lastRequest != 0)
	{
		const float elapsed = (float)NLMISC::CTime::ticksToSecond(now - s_lastRequest);
		if (elapsed >= 0.f && elapsed < kPlayerPrefetchIntervalSeconds)
			return;
	}
	s_lastRequest = now;

	// the Estimation is SECTOR-LOCAL; convert to the world-meters frame the
	// camera position and the region math use
	const NLMISC::CVectorD world = map->getDoubleGlobalPosition(startPos.InstanceId, startPos.LocalPosition.Estimation);
	const NLMISC::CVector meters((float)world.x, (float)world.y, (float)world.z);
	if (!std::isfinite(meters.x) || !std::isfinite(meters.y) || !std::isfinite(meters.z))
		return;

	const NLMISC::CVector velocity = s_playerTracker.update(meters, now);
	map->prefetchRegionAsync(s_hotRegionAround(meters, velocity), CMapBase::PrefetchSlotPlayer);
}

void CDynGlobalRetriever::refreshLrAroundNow(const CVector &position, float radius)
{
	refreshLrAroundMax(position, radius);
}

void CDynGlobalRetriever::refreshLrAroundMax(const CVector &position, float radius, uint maxEmerge)
{
	// Select new to load
// 	CAABBox	box;
// 	box.setCenter(position);
// 	box.setHalfSize(g_prefetchBound);
//
// 	selectInstances(box, _InternalCST);

	if (g_forceRegenerate)
	{
		TSectorsList out;
		m_map->getLoadedSectors(out);
		// TODO: use map deferred command
		m_map->flushSectors(out);
		g_forceRegenerate = false;
	}

	// Movement prefetch (docs/VoxelVolumePaging.md § 6.7): keep the chunk neighborhood
	// of the position hot. The stock selectInstances+emergeSector loop above
	// was disabled, so movement/collision sweeps were the first to touch fresh
	// chunks and blocked on their generation (pageInWaitChunk hitches, up to
	// ~400 ms). This is the synchronous flavor (refreshLrAroundNow: load-time
	// calls under a progress bar); the per-frame refreshLrAround path uses the
	// async latest-wins prefetcher instead.
	(void)radius;
	(void)maxEmerge;
	m_map->prefetchRegion(s_hotRegionAround(position, CVector::Null));
}

bool g_refresh = true;
void CDynGlobalRetriever::refreshLrAround(const CVector &position, float radius)
{
	NLPACS_HAUTO_REFRESH_LR_AROUND

	// Main-loop stall detector (docs/VoxelVolumePaging.md § 6.7): the client
	// main loop calls this once per frame, so the interval between two calls is
	// the frame time. A gap >= 100 ms is a user-visible hitch; the log line
	// carries the paging deltas accumulated during the gap so the stall can be
	// attributed to terrain work or ruled out.
	{
		struct SPagingSnapshot
		{
			uint32 pageIns, queryPageIns, generations, queryGenerations;
			uint32 cacheFills, queryCacheFills, waits, queryWaits;
		};
		static thread_local NLMISC::TTicks s_lastFrameTime = 0;
		static thread_local SPagingSnapshot s_previous = { 0, 0, 0, 0, 0, 0, 0, 0 };

		const CVoxelPagingStats& stats = voxelPagingStats();
		SPagingSnapshot current;
		current.pageIns = stats.pageInChunk.m_count.load(std::memory_order_relaxed);
		current.queryPageIns = stats.pageInChunkQuery.m_count.load(std::memory_order_relaxed);
		current.generations = stats.mapGenMakeChunk.m_count.load(std::memory_order_relaxed);
		current.queryGenerations = stats.mapGenMakeChunkQuery.m_count.load(std::memory_order_relaxed);
		current.cacheFills = stats.cacheTryFill.m_count.load(std::memory_order_relaxed);
		current.queryCacheFills = stats.cacheTryFillQuery.m_count.load(std::memory_order_relaxed);
		current.waits = stats.pageInWaitChunk.m_count.load(std::memory_order_relaxed);
		current.queryWaits = stats.pageInWaitChunkQuery.m_count.load(std::memory_order_relaxed);

		const NLMISC::TTicks now = NLMISC::CTime::getPerformanceTime();
		if (s_lastFrameTime != 0)
		{
			const double gapMs = NLMISC::CTime::ticksToSecond(now - s_lastFrameTime) * 1000.0;
			if (gapMs >= 100.0)
			{
				voxelPagingStats().frameHitch.account(uint64(now - s_lastFrameTime));
				// deltas guard against a mid-session dyn_paging_stats reset
				auto delta = [](uint32 after, uint32 before) { return after >= before ? after - before : 0u; };
				nlwarning("DYNHITCH: main loop gap %.0f ms pos=(%.1f,%.1f,%.1f) | paging during gap: pageIns=%u (on query thread %u), freshGen=%u (on query thread %u), cacheFill=%u (on query thread %u), pageInWaits=%u (on query thread %u)",
					gapMs, position.x, position.y, position.z,
					delta(current.pageIns, s_previous.pageIns),
					delta(current.queryPageIns, s_previous.queryPageIns),
					delta(current.generations, s_previous.generations),
					delta(current.queryGenerations, s_previous.queryGenerations),
					delta(current.cacheFills, s_previous.cacheFills),
					delta(current.queryCacheFills, s_previous.queryCacheFills),
					delta(current.waits, s_previous.waits),
					delta(current.queryWaits, s_previous.queryWaits));
			}
		}
		s_lastFrameTime = now;
		s_previous = current;
	}

	if (g_refresh)
	{
		// Per-frame path — async, latest-wins (never blocks the main
		// loop; a query that outruns the prefetcher still blocks, since collision
		// queries always block). The box
		// is led by the camera's smoothed velocity; the player hot point is
		// requested from the collision entry points into the other slot.
		static thread_local SHotPointTracker s_cameraTracker;
		const CVector cameraVelocity = s_cameraTracker.update(position, NLMISC::CTime::getPerformanceTime());
		m_map->prefetchRegionAsync(s_hotRegionAround(position, cameraVelocity), CMapBase::PrefetchSlotCamera);
	}
	return;

	// check if retriever bank is all loaded, and if yes don't refresh it
	if (_RetrieverBank->allLoaded())
		return;

	std::list<CLrLoader>::iterator ite = _LrLoaderList.begin();
	while (ite != _LrLoaderList.end())
	{
		// Finished loaded a lr, stream it into rbank
		if (ite->Finished && ite->Successful)
		{
			if (!ite->_Buffer.isReading())
				ite->_Buffer.invert();

			ite->_Buffer.resetBufPos();

			//		NLMEMORY::CheckHeap (true);

			const_cast<CRetrieverBank*>(_RetrieverBank)->loadRetriever(ite->LrId, ite->_Buffer);

			//		NLMEMORY::CheckHeap (true);

			ite->_Buffer.clear();

			//		NLMEMORY::CheckHeap (true);

			//nlinfo("Lr '%s' loading task complete", ite->LoadFile.c_str());

			// Remove this entry
			_LrLoaderList.erase (ite);

			break;
		}

		// Next lr
		ite++;
	}

	CAABBox	box;
	box.setCenter(position);
	box.setHalfSize(CVector(radius, radius, radius));

	selectInstances(box, getInternalCST());

	set<uint>	newlr, in, out;
	map<uint, CVector>	lrPosition;

	uint	i;
	for (i=0; i<getInternalCST().CollisionInstances.size(); ++i)
	{
		uint lrId = (uint)(_Instances[getInternalCST().CollisionInstances[i]].getRetrieverId());
		newlr.insert(lrId);
		lrPosition.insert (map<uint, CVector>::value_type(lrId, _Instances[getInternalCST().CollisionInstances[i]].getBBox().getCenter()));
	}

	const_cast<CRetrieverBank*>(_RetrieverBank)->diff(newlr, in, out);

	set<uint>::iterator	it;

	// unload all possible retrievers
	for (it=out.begin(); it!=out.end(); ++it)
	{
		const_cast<CRetrieverBank*>(_RetrieverBank)->unloadRetriever(*it);
		//nlinfo("Freed Lr '%s'", (_RetrieverBank->getNamePrefix() + "_" + toString(*it) + ".lr").c_str());
	}

	// if load task idle and more lr to load, setup load task
	set<uint>::iterator iteIn = in.begin();
	while (iteIn != in.end())
	{
		// Already exist ?
		ite = _LrLoaderList.begin();
		while (ite != _LrLoaderList.end())
		{
			if (ite->LrId == *iteIn)
				break;

			ite++;
		}

		// Not found ?
		if (ite == _LrLoaderList.end())
		{
			// Get the position for this LR
			map<uint, CVector>::iterator iteLR = lrPosition.find(*iteIn);
			nlassert (iteLR != lrPosition.end());

			_LrLoaderList.push_back (CLrLoader (iteLR->second));
			CLrLoader &loader = _LrLoaderList.back();
			loader.Finished = false;
			loader.LrId = *iteIn;
			loader.LoadFile = _RetrieverBank->getNamePrefix() + "_" + toString(loader.LrId) + ".lr";

			CAsyncFileManager::getInstance().addLoadTask(&loader);

			//nlinfo("Lr '%s' added to load", loader.LoadFile.c_str());
		}

		// Next lr to load
		iteIn++;
	}
}

bool CDynGlobalRetriever::selectInstances(const NLMISC::CAABBox &bbox, CCollisionSurfaceTemp &cst, UGlobalPosition::TType /*type*/) const
{
	m_map->selectSectors<TLoadingSector>(bbox, cst.CollisionInstances);
	return true;
}

// Retrieves the position of an estimated point in the global retriever (double instead.)
NLPACS::UGlobalPosition	CDynGlobalRetriever::retrievePosition(const CVectorD &estimated, double /* threshold */, NLPACS::UGlobalPosition::TType retrieveSpec) const
{
	// TODOKG: do snapping?
	NLPACS_HAUTO_RETRIEVE_POSITION

	// the retrieved position
	CGlobalPosition result = CGlobalPosition(-1, CLocalRetriever::CLocalPosition(-1, estimated));

	// get the best matching instances
	CAABBox	bbpos;
	bbpos.setCenter(estimated);
	bbpos.setHalfSize(CVector(0.f, 0.f, 0.f));
	if (!selectInstances(bbpos, getInternalCST(), retrieveSpec))
	{
		return result;
	}

	if (getInternalCST().CollisionInstances.empty())
	{
		return result;
	}

	TLoadingSector::TId id = getInternalCST().CollisionInstances[0];

	// get the UGlobalPosition of the estimation for this surface
	result.InstanceId = id;
	result.LocalPosition.Surface = 0;
	result.LocalPosition.Estimation = m_map->getLocalPosition(id, estimated);

#if 0 // temp, for reference
	if (!_BBox.include(CVector((float)estimated.x, (float)estimated.y, (float)estimated.z)))
	{
		_ForbiddenInstances.clear();
		return result;
	}


	// get the best matching instances
	CAABBox	bbpos;
	bbpos.setCenter(estimated);
	bbpos.setHalfSize(CVector(0.5f, 0.5f, 0.5f));
	if (!selectInstances(bbpos, _InternalCST, retrieveSpec))
	{
		return result;
	}

	uint	i;

	_InternalCST.SortedSurfaces.clear();

	// for each instance, try to retrieve the position
	for (i=0; i<_InternalCST.CollisionInstances.size(); ++i)
	{
		uint32							id = _InternalCST.CollisionInstances[i];
		const CRetrieverInstance		&instance = _Instances[id];
		const CLocalRetriever			&retriever = _RetrieverBank->getRetriever(instance.getRetrieverId());

		uint	j;
		for (j=0; j<_ForbiddenInstances.size(); ++j)
			if (_ForbiddenInstances[j] == (sint32)id)
				break;

		if (j<_ForbiddenInstances.size() || !retriever.isLoaded())
			continue;

		instance.retrievePosition(estimated, retriever, _InternalCST);
	}

	_ForbiddenInstances.clear();

	if (!_InternalCST.SortedSurfaces.empty())
	{
		// if there are some selected surfaces, sort them
		std::sort(_InternalCST.SortedSurfaces.begin(), _InternalCST.SortedSurfaces.end(), CCollisionSurfaceTemp::CDistanceSurface());

		uint	selInstance;
		float	bestDist = 1.0e10f;
		for (selInstance=0; selInstance<_InternalCST.SortedSurfaces.size(); ++selInstance)
		{
			uint32						id = _InternalCST.SortedSurfaces[selInstance].Instance;
			const CRetrieverInstance	&instance = _Instances[id];

			if (instance.getType() == CLocalRetriever::Interior && _InternalCST.SortedSurfaces[selInstance].Distance < bestDist+6.0f)
				break;

			if (selInstance == 0)
				bestDist = _InternalCST.SortedSurfaces[0].Distance;
		}

		if (selInstance >= _InternalCST.SortedSurfaces.size())
			selInstance = 0;

		uint32							id = _InternalCST.SortedSurfaces[selInstance].Instance;
		const CRetrieverInstance		&instance = _Instances[id];
		const CLocalRetriever			&retriever = _RetrieverBank->getRetriever(instance.getRetrieverId());

		// get the UGlobalPosition of the estimation for this surface
		result.InstanceId = id;
		result.LocalPosition.Surface = _InternalCST.SortedSurfaces[selInstance].Surface;
		result.LocalPosition.Estimation = instance.getLocalPosition(estimated);

		CRetrieverInstance::snapVector(result.LocalPosition.Estimation);

		// if there are more than 1 one possible (and best matching) surface, insure the position within the surface (by moving the point)
		//		if (_InternalCST.SortedSurfaces.size() >= 2 &&
		//			_InternalCST.SortedSurfaces[1].Distance-_InternalCST.SortedSurfaces[0].Distance < InsureSurfaceThreshold)
		if (_InternalCST.SortedSurfaces[selInstance].FoundCloseEdge)
		{
			bool	moved;
			uint	numMove = 0;
			do
			{
				moved = retriever.insurePosition(result.LocalPosition);
				++numMove;
			}
			while (moved && numMove < 100);
			// the algo won't loop infinitely

			if (numMove > 1)
			{
				nldebug("PACS: insured position inside surface (%d,%d)-(%f,%f,%f), %d moves needed", result.InstanceId, result.LocalPosition.Surface, estimated.x, estimated.y, estimated.z, numMove-1);
			}

			if (moved)
			{
				nlwarning ("PACS: couldn't insure position (%.f,%.f) within the surface (surf=%d,inst=%d) after 100 retries", result.LocalPosition.Estimation.x, result.LocalPosition.Estimation.y, result.LocalPosition.Surface, result.InstanceId);
			}
		}

		// and after selecting the best surface (and some replacement) snap the point to the surface
		instance.snap(result.LocalPosition, retriever);


		if (PacsRetrieveVerbose)
			nlinfo("retrievePosition(%f,%f,%f) -> %d/%d/(%f,%f,%f) - %s/%s",
			estimated.x, estimated.y, estimated.z,
			result.InstanceId, result.LocalPosition.Surface,
			result.LocalPosition.Estimation.x, result.LocalPosition.Estimation.y, result.LocalPosition.Estimation.z,
			retriever.getIdentifier().c_str(),
			retriever.getType() == CLocalRetriever::Interior ? "Interior" : "Landscape");
	}
	else
	{
		if (PacsRetrieveVerbose)
			nlwarning("PACS: unable to retrieve correct position (%f,%f,%f)", estimated.x, estimated.y, estimated.z);
		//		nlSleep(1);
	}
#endif

	return result;
}

// The water plane is defined in WORLD space (dyn_water_defs.h) while the
// grounds and the whole PACS estimation frame are sector-LOCAL
// (CMapBase::getGroundHeight subtracts the sector z origin). Anchor the water
// ground on the plane translated into the position's sector frame, else the
// ground delta against a bank measures the sector origin (~tens of metres)
// and refuses every move out of the water. InvalidId (the test worlds) has no
// origin: the conversion short-circuits to identity.
static float waterPlaneLocalZ(TLoadingSector::TId instanceId)
{
	if (instanceId == TLoadingSector::InvalidId)
		return DynWater::planeWorldZ();

	sint32 sectorX, sectorY, sectorZ;
	TLoadingSector::s_idToPos(instanceId, sectorX, sectorY, sectorZ);
	return DynWater::planeWorldZ()
		- float(sectorZ * TLoadingSector::SideSizeInVoxels) * TLoadingSector::VoxelSize;
}

float CDynGlobalRetriever::getMeanHeight(const UGlobalPosition &pos) const
{
	CVector testPos = pos.LocalPosition.Estimation;

	// a non-finite input would climb/descend forever on garbage; proceed from
	// the chunk-bottom ground level instead so the caller keeps a usable z
	if (!std::isfinite(testPos.x) || !std::isfinite(testPos.y) || !std::isfinite(testPos.z))
	{
		nlwarning("MVNAN: getMeanHeight refuses non-finite input (%f,%f,%f)",
			testPos.x, testPos.y, testPos.z);
		testPos = CVector::Null;
	}

	// Water columns are a surface at the shared plane, not at the lakebed.
	// Stock PACS does the same: CLocalRetriever::getHeight() returns the water
	// height for an underwater surface, and the client floats/swims the body
	// there. Returning the lakebed made PACS treat a swimmer as walking on the
	// submerged terrain (the GPMS ground/cliff rule then blocked moves against
	// underwater slopes). isWaterPosition is the dyn equivalent of "the surface
	// under this body is underwater". The plane is returned in the position's
	// sector-local frame, like every other height of this interface.
	float waterHeight;
	if (isWaterPosition(pos, waterHeight))
		return waterPlaneLocalZ(pos.InstanceId);

	// iso-level ground (plan B7): the marching-cubes threshold crossing in the
	// column, continuous (no floor quantization). The bounded walk climbs out
	// of a solid start and descends to the first solid cell, exactly like the
	// old type walk but on the density field the mesh is built from.
	float groundZ;
	if (!m_map->getGroundHeight(pos.InstanceId, testPos, groundZ))
	{
		// no ground within the bounded search (empty/unpaged column): keep
		// the caller's z rather than the old deep-z return
		return testPos.z;
	}

	return groundZ;
}

CVector CDynGlobalRetriever::getGlobalPosition(const NLPACS::UGlobalPosition &global) const
{
	return m_map->getGlobalPosition(global.InstanceId, global.LocalPosition.Estimation);
}

CVectorD CDynGlobalRetriever::getDoubleGlobalPosition(const NLPACS::UGlobalPosition &global) const
{
	return m_map->getDoubleGlobalPosition(global.InstanceId, global.LocalPosition.Estimation);
}

UGlobalPosition CDynGlobalRetriever::doMove(const UGlobalPosition &startPos, const CVector &delta, float t, CCollisionSurfaceTemp &cst, bool rebuildChains) const
{
	// attribute any page-in wait paid on this thread to the movement query
	// cohort (dyn_paging_stats: pageInWaitChunkQuery, docs/VoxelVolumePaging.md § 6.7)
	CVoxelPagingRoleScope pagingRole(EVoxelPagingRole::Query);

	UGlobalPosition result = startPos;

	// clamp factor.
	clamp(t, 0.0f, 1.0f);

	// reset CollisionDescs.
	cst.CollisionDescs.clear();

	CVector		start = startPos.LocalPosition.Estimation;

	// guard against non-finite input (margins: a NaN/inf delta or a poisoned
	// primitive position would propagate into the voxel conversions and hit
	// the CVectorI checkedComponent assert; log and refuse the move instead)
	if (!std::isfinite(start.x) || !std::isfinite(start.y) || !std::isfinite(start.z)
		|| !std::isfinite(delta.x) || !std::isfinite(delta.y) || !std::isfinite(delta.z))
	{
		nlwarning("MVNAN: doMove refuses non-finite input, start=(%f,%f,%f) delta=(%f,%f,%f)",
			start.x, start.y, start.z, delta.x, delta.y, delta.z);
		return startPos;
	}

	// compute end with real delta position.
	UGlobalPosition endPos(startPos);
	endPos.LocalPosition.Estimation = start + delta * t;

	// prefetch the player hot point (docs/VoxelVolumePaging.md § 6.7: the
	// camera can sit behind/far from the player)
	s_prefetchPlayerHotPoint(m_map, startPos);

	// Next session: can we compare those local heights? What if the 2 positions are on different origin?
	float startHeight = getMeanHeight(startPos);
	float endHeight = getMeanHeight(endPos);

	if (g_dynCollisionDebug && startHeight != endHeight)
	{
		nlwarning("MVBDG6: doMove startHeight/endHeight %f/%f", startHeight, endHeight);
	}

	if (!std::isfinite(startHeight) || !std::isfinite(endHeight))
	{
		nlwarning("MVNAN: doMove refuses non-finite ground, start=(%f,%f,%f) delta=(%f,%f,%f) ground=%f..%f",
			start.x, start.y, start.z, delta.x, delta.y, delta.z, startHeight, endHeight);
		return startPos;
	}

	result.LocalPosition.Estimation = endPos.LocalPosition.Estimation;
	result.LocalPosition.Estimation.z = endHeight;

	// update instance
	CVectorD globalEstimation = getDoubleGlobalPosition(result);
	result = retrievePosition(globalEstimation);

	return result;
#if 0
//	H_AUTO(PACS_GR_doMove);

	CSurfaceIdent	startSurface(startPos.InstanceId, startPos.LocalPosition.Surface);

	// clamp factor.
	clamp(t, 0.0f, 1.0f);

	// 0. reset.
	//===========
	// reset CollisionDescs.
	cst.CollisionDescs.clear();

	// In a surface ?
	if (startPos.InstanceId==-1)
	{
		// Warining: this primitive is not on a surface
		//nlassertonce (0);

		// Return startpos
		return startPos;
	}

	if(!rebuildChains)
	{
		// same move request than prec testMove() ??.
		if( cst.PrecStartSurface != startSurface ||
			cst.PrecStartPos!=startPos.LocalPosition.Estimation ||
			cst.PrecDeltaPos!=delta ||
			!cst.PrecValid)
		{
			// if not, just return start.
			//nlstop;
			//nlwarning ("BEN: you must fix this, it s happen!!!");
			return startPos;
		}
		// Since we are sure we have same movement than prec testMove(), no need to rebuild cst.CollisionChains.
	}
	else
	{
		// we don't have same movement than prec testMove(), we must rebuild cst.CollisionChains.
		// Prec settings no more valids.
		cst.PrecValid= false;
	}




	// 1. Choose a local basis (same than in testMove()).
	//===========
	// Take the retrieverInstance of startPos as a local basis.
	CVector		origin;
	origin= getInstance(startPos.InstanceId).getOrigin();


	// 2. test collisions with CollisionChains.
	//===========
	CVector		start= startPos.LocalPosition.Estimation;
	// compute end with real delta position.
	CVector		end= start + delta*t;

	// If asked, we must rebuild array of collision chains.
	if(rebuildChains)
	{
//		H_AUTO(PACS_GR_doMove_rebuildChains);

		// compute bboxmove.
		CAABBox		bboxMove;
		// must add some extent, to be sure to include snapped CLocalRetriever vertex (2.0f/256 should be sufficient).
		// Nb: this include the precision problem just below (move a little).
		float	radius= 4.0f/Vector2sAccuracy;
		bboxMove.setCenter(start-CVector(radius, radius, 0));
		bboxMove.extend(start+CVector(radius, radius, 0));
		bboxMove.extend(end-CVector(radius, radius, 0));
		bboxMove.extend(end+CVector(radius, radius, 0));

		// find possible collisions in bboxMove+origin. fill cst.CollisionChains.
		findCollisionChains(cst, bboxMove, origin);
	}


	// look where we arrive.
	CSurfaceIdent	endSurface;
	CVector			endRequest= end;
	const sint		maxPbPrec= 32;	// move away from 4 mm at max, in each 8 direction.
	sint			pbPrecNum= 0;

	// must snap the end position.
	CRetrieverInstance::snapVector(endRequest);
	end= endRequest;

	// verify start is already snapped
	{
		CVector		startTest= start;
		CRetrieverInstance::snapVector(startTest);
		nlassert( start == startTest );
	}


	// Normally, just one iteration is made in this loop (but if precision problem (stopOnEdge, startOnEdge....).
	for(;;)
	{
		// must snap the end position.
		CRetrieverInstance::snapVector(end);

		CVector2f	startCol(start.x, start.y);
		CVector2f	endCol(end.x, end.y);

		// If same 2D position, just return startPos (suppose no movement)
		if(endCol==startCol)
		{
			UGlobalPosition		res;
			res= startPos;
			// keep good z movement.
			res.LocalPosition.Estimation.z= end.z;
			return res;
		}

		// search destination problem.
		UGlobalPosition	restart;
		endSurface= testMovementWithCollisionChains(cst, startCol, endCol, startSurface, restart);

		// if no precision problem, Ok, we have found our destination surface (or anormal collide against a wall).
		if (endSurface.SurfaceId >= -1)
		{
			break;
		}
		// left an interior, retrieved position and ask to restart collision from retrieved position
		else if (endSurface.SurfaceId == -3)
		{
			start = getDoubleGlobalPosition(restart) - origin;
			startSurface.RetrieverInstanceId = restart.InstanceId;
			startSurface.SurfaceId = restart.LocalPosition.Surface;
			// should be snapped here
			CVector		startTest= start;
			CRetrieverInstance::snapVector(startTest);
			nlassert( start == startTest );
		}
		/* else we are in deep chit, for one on those reason:
			- traverse on point.
			- stop on a edge (dist==0).
			- start on a edge (dist==0).
			- run // on a edge (NB: dist==0 too).
		*/
		else if (endSurface.SurfaceId == -2)
		{
			// For simplicty, just try to move a little the end position
			if(pbPrecNum<maxPbPrec)
			{
				static struct	{sint x,y;}   dirs[8]= { {1,0}, {1,1}, {0,1}, {-1,1}, {-1,0}, {-1,-1}, {0,-1}, {1,-1}};
				sint	dir= pbPrecNum%8;
				sint	dist= pbPrecNum/8+1;
				CVector		dta;

				// compute small move.
				dta.x= dirs[dir].x * dist * 1.0f/SnapPrecision;
				dta.y= dirs[dir].y * dist * 1.0f/SnapPrecision;
				dta.z= 0;

				// add it to the original end pos requested.
				end= endRequest + dta;

				pbPrecNum++;
			}
			else
			{
				// do not move at all.
				endSurface= CSurfaceIdent(-1,-1);
				break;
			}
		}
	}

	// 3. return result.
	//===========
	// Problem?? do not move.
	if(endSurface.SurfaceId==-1)
		return startPos;
	else
	{
		// else must return good GlobalPosition.
		CGlobalPosition		res;

		res.InstanceId= endSurface.RetrieverInstanceId;
		res.LocalPosition.Surface= endSurface.SurfaceId;

		// compute newPos, localy to the endSurface.
		// get delta between startPos.instance and curInstance.
		// NB: for float precision, it is important to compute deltaOrigin, and after compute newPos in local.
		CVector		deltaOrigin;
		deltaOrigin= origin - getInstance(res.InstanceId).getOrigin();

		// Because Origin precision is 1 meter, and end precision is 1/1024 meter, we have no precision problem.
		// this is true because we cannot move more than, say 4*160 meters in one doMove().
		// So global position should not be bigger than 1024 * 1024/1024 meters.  => Hence 20 bits of precision is
		// required. We have 23 with floats.
		res.LocalPosition.Estimation= end + deltaOrigin;


		// result.
		return res;
	}
#endif
}

// --- movement collision parameters (issue #2, phase B2 of
// docs/PLAYER_WALL_CLIFF_COLLISION_PLAN.md; decided with the user: slide-along
// wall, climb up/down at most ONE voxel regardless of slope/density, no
// falling) ---

// acceptance rule (plan §4.2): climb up/down ONE voxel per move at most;
// anything taller is a wall. Keep this at 1 voxel: raising it auto-climbs
// metre-high faces and breaks the block tests
static const float g_AutoStep = TLoadingSector::VoxelSize;
// the iso ground is continuous, so a nominally one-voxel step measures up to
// ~1/4 voxel more/less depending on where the threshold crossing falls inside
// the surface cell (marching-cubes residual, docs/VoxelTerrainCollision.md
// §8.3). Absorb that without letting a two-voxel step through.
static const float g_IsoSurfaceTolerance = TLoadingSector::VoxelSize / 4.f;
// walkable ground change: one voxel plus the iso residual
static const float g_WalkableGroundDelta = g_AutoStep + g_IsoSurfaceTolerance;
// blocked-by-ground-shape contacts fire at once (a contact near the end of the
// move makes the PACS reaction's push-back term DIST_BACK/(dt-ContactTime)
// explode: the remaining gap shrinks by 0.001 each blocked tick so the kick
// grows x1000 per tick, compounding _Speed to inf then NaN)
static const float g_GroundBlockedContactTime = 0.f;
// body wall spans: the three voxel cells above the feet cell
static const sint g_BodySpanCount = 3;

const TCollisionSurfaceDescVector* CDynGlobalRetriever::testCylinderMove(const UGlobalPosition &startPos, const CVector &delta, float radius, CCollisionSurfaceTemp &cst) const
{
	// attribute any page-in wait paid on this thread to the movement query
	// cohort (dyn_paging_stats: pageInWaitChunkQuery, docs/VoxelVolumePaging.md § 6.7)
	CVoxelPagingRoleScope pagingRole(EVoxelPagingRole::Query);

	// real movement test on the voxel terrain. The body radius is honoured by
	// sweeping a ring of rays spread over the cylinder silhouette (the centre
	// plus 8 points on the radius circle, docs/VoxelTerrainCollision.md §2)
	// rather than a single centre ray, which left the body able to sink into
	// walls by its radius.
	cst.CollisionDescs.clear();

	// prefetch the player hot point (docs/VoxelVolumePaging.md § 6.7: the
	// camera can sit behind/far from the player)
	s_prefetchPlayerHotPoint(m_map, startPos);

	const CVector &start = startPos.LocalPosition.Estimation;

	// non-finite input would poison the descs (normals, contact times) — refuse
	if (!std::isfinite(start.x) || !std::isfinite(start.y) || !std::isfinite(start.z)
		|| !std::isfinite(delta.x) || !std::isfinite(delta.y) || !std::isfinite(delta.z))
	{
		nlwarning("MVNAN: testCylinderMove refuses non-finite input, start=(%f,%f,%f) delta=(%f,%f,%f)",
			start.x, start.y, start.z, delta.x, delta.y, delta.z);
		return &cst.CollisionDescs;
	}

	// the hit voxels come back from traceSegment in GLOBAL voxel coords while
	// the grounds and the feet cell are sector-local: decode the sector origin
	// once so the sweep comparisons stay in one frame. InvalidId positions
	// (the test worlds) have no sector origin — the conversions short-circuit
	// to identity — so the offset stays zero (s_unpackId asserts on InvalidId
	// and would decode garbage in release).
	sint sectorOx = 0, sectorOy = 0, sectorOz = 0;
	sint sectorOriginVoxelZ = 0;
	if (startPos.InstanceId != TLoadingSector::InvalidId)
	{
		TLoadingSector::s_idToPos(startPos.InstanceId, sectorOx, sectorOy, sectorOz);
		sectorOriginVoxelZ = sectorOz * TLoadingSector::SideSizeInVoxels;
	}

	// MVDBG (temporary, plan B6): identifies the sector-id <-> estimation
	// frame mismatch that lands the body sweep on a mirrored/doubled column
	// for nonzero sector ids. Off by default (dyn_collisiondebug): it emits
	// one warning per move query, i.e. ~100 lines/s while walking.
	if (g_dynCollisionDebug)
	{
		const CVectorD dbgGlobal = m_map->getDoubleGlobalPosition(startPos.InstanceId, start);
		nlwarning("MVDBG: id=%" NL_I64 "u sector=(%d,%d,%d) est=(%.3f,%.3f,%.3f) global=(%.3f,%.3f,%.3f)",
			(sint64)startPos.InstanceId, sectorOx, sectorOy, sectorOz,
			start.x, start.y, start.z, dbgGlobal.x, dbgGlobal.y, dbgGlobal.z);
	}

	// horizontal movement only: the vertical is owned by the ground search
	// (no falling in v1), and a zero-length move has nothing to test
	CVector move(delta.x, delta.y, 0.f);
	const float moveLen = move.norm();
	if (moveLen < 0.001f)
		return &cst.CollisionDescs;

	// destination ground, evaluated with the same walk getMeanHeight uses for
	// the doMove z snap (so the test and the accept agree about the ground).
	// The ground search result is kept separate from its value: a column with
	// NO iso crossing (a sub-threshold band over air, a void, an unpaged
	// column) has no rendered surface and must not be entered on foot. The old
	// getMeanHeight fallback kept the caller's z for such a column, which made
	// the ground delta zero and let the body walk out over the visual cliff
	// edge on air (finding §6.11).
	//
	// Both grounds also report walkability: the iso surface is a 3D level set,
	// so a cliff edge is a near-vertical plane that the vertical column
	// crossing alone cannot see (it still reports the top edge, finding
	// §6.12).
	//
	// A water column has no walkable terrain surface at the body level: its
	// surface is the shared water plane (getMeanHeight returns it, exactly like
	// stock PACS returns the water height for an underwater surface). Testing
	// the lakebed here made GPMS treat a swimmer as walking on the submerged
	// terrain, blocking moves against underwater slopes. The ground rule and
	// the body sweep therefore anchor on the water plane whenever the body is
	// in the water volume (isWaterPosition: flooded column AND body within the
	// water-entry drop of the plane — a rim or overhang well above a flooded
	// column stays dry land, so its move to the lakebed measures as the cliff
	// it is and is refused); only terrain rising above the plane can still be
	// a wall. The plane is a WORLD height while the grounds are sector-LOCAL:
	// anchor on waterPlaneLocalZ, else the delta against a bank measures the
	// sector z origin and refuses every move out of the water.
	UGlobalPosition endPos(startPos);
	endPos.LocalPosition.Estimation.x += move.x;
	endPos.LocalPosition.Estimation.y += move.y;

	const float waterPlaneZ = waterPlaneLocalZ(startPos.InstanceId);

	float startWaterZ = 0.f;
	const bool startInWater = isWaterPosition(startPos, startWaterZ);
	float startGroundZ = startPos.LocalPosition.Estimation.z;
	bool startWalkable = true;
	bool startGroundFound;
	if (startInWater)
	{
		startGroundZ = waterPlaneZ;
		startGroundFound = true;
	}
	else
	{
		startGroundFound = m_map->getGroundHeight(
			startPos.InstanceId, startPos.LocalPosition.Estimation, startGroundZ,
			4 * TLoadingSector::SideSizeInVoxels, &startWalkable);
	}

	float endWaterZ = 0.f;
	const bool endInWater = isWaterPosition(endPos, endWaterZ);
	float endGroundZ = startGroundZ;
	bool endWalkable = true;
	bool endGroundFound;
	if (endInWater)
	{
		endGroundZ = waterPlaneZ;
		endGroundFound = true;
	}
	else
	{
		endGroundFound = m_map->getGroundHeight(
			endPos.InstanceId, endPos.LocalPosition.Estimation, endGroundZ,
			4 * TLoadingSector::SideSizeInVoxels, &endWalkable);
	}

	// MVDBG2 (temporary, plan B6): the walkability inputs next to the frame
	// trace — the stand z against the two grounds tells whether the snap
	// itself is one voxel low (surface inside the next voxel up). Off by
	// default (dyn_collisiondebug): one warning per move query.
	if (g_dynCollisionDebug)
	{
		nlwarning("MVDBG2: startGround=%.3f endGround=%.3f est.z=%.3f startFound=%d endFound=%d startWalkable=%d endWalkable=%d",
			startGroundZ, endGroundZ, startPos.LocalPosition.Estimation.z,
			startGroundFound ? 1 : 0, endGroundFound ? 1 : 0,
			startWalkable ? 1 : 0, endWalkable ? 1 : 0);
	}

	// Ground rule (plan B7). The ground heights are the laterally blended iso
	// surface, so they follow the rendered mesh across a cell instead of
	// reporting the column's own top (the old exact-column fallback floated the
	// body up to 2.4 m above the mesh at a cliff edge, finding §6.12). Cases,
	// in order:
	//  - no rendered surface at the destination: refused while the body is
	//    supported (the old fallback let it keep its z and walk out on air);
	//  - a body already standing on an unwalkable cell (a steep face): an
	//    older build, a teleport, a PACS slide or a terrain edit can leave it
	//    there, embedded in the solid with the walkable ground above its head.
	//    It must be free to leave in any direction, else the bad position is a
	//    trap (the live 2.4 m float case). Nothing is gated in that state;
	//  - a steep destination (cliff face, ramp over the walkable limit):
	//    refused, so a body on walkable ground cannot enter a face and climb
	//    it tick by tick (issue #2's original complaint);
	//  - a water destination: the plane supports the body, so swimming across
	//    a submerged drop-off and stepping/jumping into water from a bank are
	//    never cliff refusals;
	//  - a walkable destination: the ±1 voxel step rule applies. The blended
	//    surface is continuous across cell boundaries, so a realistic move
	//    onto adjacent ground measures a small delta.
	const bool startInvalid = startGroundFound && !startWalkable;
	bool groundBlocked = false;
	if (!endGroundFound)
		groundBlocked = startGroundFound;
	else if (startInvalid)
		groundBlocked = false;
	else if (endInWater)
		groundBlocked = false;
	else if (!endWalkable)
		groundBlocked = true;
	else if (startGroundFound)
		groundBlocked = fabsf(endGroundZ - startGroundZ) > g_WalkableGroundDelta + 0.001f;

	// wall detection: sweep the body cells above the feet cell with a small
	// set of rays spread over the body radius (the centre plus a ring), so the
	// body no longer sinks into a wall by its radius (the old centre-only
	// sweep did). A hit whose iso surface top is more than the walkable step
	// above the START ground is a wall; a reachable rise is the auto-step
	// zone. Skipped while the ground itself is blocked (the slope contact
	// below covers that case) and for a body standing on an unwalkable cell:
	// such a body is embedded in the face, so its centre ray starts embedded
	// and would oppose (and block) every direction — the recovery case above
	// must not be re-blocked here.
	bool wallBlocked = false;
	float wallTime = 1.f;
	CVector wallNormal;
	int wallRay = -1;
	float wallHitTop = 0.f;
	TVoxelPos wallVoxel(0, 0, 0);
	if (!groundBlocked && !startInvalid)
	{
		// feet cell = the sample cell holding the start ground (the water plane
		// when swimming); the body spans are the samples above it. The render
		// convention places sample m at voxel coordinate m, so the ray z equals
		// the sample index (no half voxel, docs/VoxelTerrainCollision.md §8.4).
		const sint feetCell = (sint)floor(startGroundZ * TLoadingSector::InvVoxelSize);

		// silhouette samples: the centre plus a ring on the body radius in the
		// horizontal plane (walls are vertical). A non-positive radius keeps
		// the single centre ray.
		static const uint kBodyRingCount = 8;
		CVector rayOffset[kBodyRingCount + 1];
		rayOffset[0] = CVector::Null;
		const float ringRadius = (radius > 0.f) ? radius : 0.f;
		for (uint i = 0; i < kBodyRingCount; ++i)
		{
			const float angle = float(i) * (2.f * float(NLMISC::Pi) / float(kBodyRingCount));
			rayOffset[i + 1] = CVector(float(std::cos(angle)) * ringRadius, float(std::sin(angle)) * ringRadius, 0.f);
		}
		const uint rayCount = (ringRadius > 0.f) ? (kBodyRingCount + 1) : 1;

		for (sint span = 1; span <= g_BodySpanCount; ++span)
		{
			const float sweepZ = float(feetCell + span) * TLoadingSector::VoxelSize;
			for (uint r = 0; r < rayCount; ++r)
			{
				const CVector rayStart(start.x + rayOffset[r].x, start.y + rayOffset[r].y, sweepZ);
				const CVector rayEnd(rayStart.x + move.x, rayStart.y + move.y, sweepZ);
				CMapBase::TSegmentHit hit;
				if (!m_map->traceSegment(startPos.InstanceId, rayStart, rayEnd, hit))
					continue;
				// keep only the earliest contact (a later/equal ray cannot win)
				if (hit.m_t >= wallTime)
					continue;

				// top of the solid mass the sweep entered, in sector-local
				// meters: the iso surface height of the hit column, so a
				// rising terrain surface (auto-step zone) is accepted while a
				// wall/overhang above the zone blocks. Computed from the hit
				// voxel in GLOBAL coords and translated back (the old
				// global-frame hitTop inflated by the sector z origin turned
				// every rising sheet into a phantom wall at sector z != 0).
				float topVoxelZ = float(hit.m_voxelPos.z + 1);
				if (!m_map->getBlockingTopHeight(hit.m_voxelPos.x, hit.m_voxelPos.y, hit.m_voxelPos.z, topVoxelZ))
				{
					// no top within the bound: treat the hit cell as a full
					// cell (the pre-iso fallback)
					topVoxelZ = float(hit.m_voxelPos.z + 1);
				}
				const float hitTop = (topVoxelZ - float(sectorOriginVoxelZ)) * TLoadingSector::VoxelSize;

				// MVDBG3/MVDBG4 (temporary, plan B6): is the hit voxel a real
				// terrain lip at our own column, or a mirrored-volume sample?
				// prints the hit cell's content, its point-mirrored
				// counterpart's, and the column profile. Centre ray only so a
				// ring sweep does not multiply the log. Off by default: the
				// mirrored read pages in (and can generate) a chunk at the
				// mirrored world location, i.e. the probe buys itself a
				// movement-thread stall (docs/VoxelTerrainCollision.md § 5).
				if (g_dynCollisionDebug && r == 0)
				{
					const Voxel hitVoxel = m_map->getVoxelAt(hit.m_voxelPos);
					TVoxelPos mirrorPos(-hit.m_voxelPos.x, -hit.m_voxelPos.y, hit.m_voxelPos.z);
					const Voxel mirrorVoxel = m_map->getVoxelAt(mirrorPos);
					nlwarning("MVDBG3: hit=(%d,%d,%d) type=%d density=%u | mirror type=%d density=%u | feetCell=%d hitTop=%.3f startGround=%.3f endGround=%.3f",
					    hit.m_voxelPos.x, hit.m_voxelPos.y, hit.m_voxelPos.z,
					    (int)hitVoxel.getType(), (uint)hitVoxel.getDensity(),
					    (int)mirrorVoxel.getType(), (uint)mirrorVoxel.getDensity(),
					    feetCell, hitTop, startGroundZ, endGroundZ);

					// MVDBG4 (temporary): the vertical profile of the hit
					// column around the sweep's z — voxel hitZ-2..+5 —
					// resolves where the marched surface band caps
					// relative to the reported ground
					std::string profile;
					for (sint32 vz = hit.m_voxelPos.z - 2; vz <= hit.m_voxelPos.z + 5; ++vz)
					{
						const Voxel v = m_map->getVoxelAt(TVoxelPos(hit.m_voxelPos.x, hit.m_voxelPos.y, vz));
						profile += toString("[%d:t%d,d%u] ", vz, (int)v.getType(), (uint)v.getDensity());
					}
					nlwarning("MVDBG4: profile z=%d..%d  %s",
						hit.m_voxelPos.z - 2, hit.m_voxelPos.z + 5, profile.c_str());
				}

				// a rise reachable from the START ground (the player's own
				// level) is an auto-step, not a wall; anchoring on the
				// destination ground mis-read a small bump before a dip as a
				// wall (docs/VoxelTerrainCollision.md §3 invariant 3)
				if (hitTop <= startGroundZ + g_WalkableGroundDelta + 0.001f)
					continue;

				// a walkable-slope contact: the sweep can touch the uphill
				// terrain staircase a whole voxel above the body's blended
				// ground (the start ground is a 4-column blend while the
				// blocking top is a raw column, and the DDA contact can sit a
				// cell past the silhouette). Such a contact is terrain the
				// body steps onto, not a wall. Sample the ground a tenth of a
				// metre before the contact (the surface the body is stepping
				// from) and excuse the hit when its top stays within one
				// walkable step of that ground. The ground field ignores
				// Object voxels, so a wall or an overhang stays solid well
				// above its own ground and still blocks.
				float contactGroundZ = 0.f;
				float contactT = hit.m_t;
				if (moveLen > 1e-6f)
					contactT -= 0.1f / moveLen; // 0.1 m before the contact
				if (contactT < 0.f)
					contactT = 0.f;
				const CVector contactPoint(
					rayStart.x + contactT * move.x,
					rayStart.y + contactT * move.y,
					sweepZ);
				if (m_map->getGroundHeight(startPos.InstanceId, contactPoint, contactGroundZ)
					&& hitTop <= contactGroundZ + g_WalkableGroundDelta + 0.001f)
					continue;

				CVector normal = hit.m_faceNormal;
				if (normal.norm() < 1e-6f)
				{
					if (r == 0)
					{
						// embedded start has no face normal: oppose the move
						// head-on
						normal = move * (-1.f / moveLen);
					}
					else
					{
						// embedded radius ray: the wall lies on the far side of
						// the sample from the body axis, so push back along
						// -offset; this also lets the body slide along a wall it
						// is already touching instead of sticking to it
						normal = CVector(-rayOffset[r].x, -rayOffset[r].y, 0.f) * (1.f / ringRadius);
					}
				}

				// only a surface the body actually moves into may block: a
				// contact whose normal points along the move is one the body is
				// leaving. This is what frees a body stopped flush against a
				// wall — the radius-ray sample on the wall side starts embedded
				// (t = 0) and would otherwise pin it there forever, even when
				// walking away. A normal perpendicular to the move (sliding
				// parallel to a wall) does not block either.
				if (normal.x * move.x + normal.y * move.y + normal.z * move.z >= -1e-4f)
					continue;

				wallBlocked = true;
				wallTime = hit.m_t;
				wallNormal = normal;
				wallRay = (int)r;
				wallHitTop = hitTop;
				wallVoxel = hit.m_voxelPos;
			}
		}
	}

	// MVDBG5 (temporary, plan B6): one line per blocking move query with the
	// winning ray (0 = centre, 1..8 = radius ring), so a stuck body can be
	// diagnosed without per-ray spam. Off by default (dyn_collisiondebug).
	if (g_dynCollisionDebug && wallBlocked)
	{
		nlwarning("MVDBG5: wall ray=%d t=%.4f n=(%.2f,%.2f,%.2f) hit=(%d,%d,%d) hitTop=%.3f startGround=%.3f move=(%.3f,%.3f)",
			wallRay, wallTime, wallNormal.x, wallNormal.y, wallNormal.z,
			wallVoxel.x, wallVoxel.y, wallVoxel.z, wallHitTop, startGroundZ,
			move.x, move.y);
	}

	if (wallBlocked)
	{
		// wall face contact: the face normal already opposes the traversal
		// (horizontal by construction: the sweep keeps z constant)
		CCollisionSurfaceDesc desc;
		desc.ContactNormal = CVectorD(wallNormal.x, wallNormal.y, 0.0);
		desc.ContactTime = wallTime;
		// (-1,-1) is unresolvable through CGlobalRetriever::getSurfaceById:
		// the move container treats the contact as a wall
		desc.ContactSurface = CSurfaceIdent(-1, -1);
		cst.CollisionDescs.push_back(desc);
	}

	if (groundBlocked)
	{
		// ground shape contact: the move is refused head-on (no gradient work;
		// the slide that remains is the move projected on the obstacle plane)
		CVector contactNormal = move * (-1.f / moveLen);
		contactNormal.z = 0.f;
		contactNormal.normalize();

		CCollisionSurfaceDesc desc;
		desc.ContactNormal = CVectorD(contactNormal.x, contactNormal.y, 0.0);
		desc.ContactTime = g_GroundBlockedContactTime;
		desc.ContactSurface = CSurfaceIdent(-1, -1);
		cst.CollisionDescs.push_back(desc);
	}

	return &cst.CollisionDescs;
}

/// Test if the position is an interior
bool CDynGlobalRetriever::isInterior(const UGlobalPosition &pos) const
{
	return false;
}

/// Test if the position is in water
bool CDynGlobalRetriever::isWaterPosition(const UGlobalPosition &pos, float &waterHeight) const
{
	if (m_map == NULL)
		return false;

	// Resolve the COLUMN, not the single cell under the query z: in deep water
	// the PACS/ground z of a body is the lakebed (a solid cell), so a
	// cell-at-entity-z test would answer "no water" exactly where swimming
	// matters. The dyn world has a single water plane, so reading the cell at
	// that z tells whether this column is water-filled. A second gate below
	// keeps bodies standing WELL above the plane (cliff rim, overhang,
	// bridge) out of the water answer.
	const CVectorD world = m_map->getDoubleGlobalPosition(pos.InstanceId, pos.LocalPosition.Estimation);
	const CVectorD voxelPos = world * TLoadingSector::InvVoxelSize;
	const sint32 cellX = (sint32)floor(voxelPos.x);
	const sint32 cellY = (sint32)floor(voxelPos.y);

	const Voxel cell = m_map->getVoxelAt(TVoxelPos(cellX, cellY, DynWater::WaterLevelVoxel));
	if (cell.getType() != Voxel::Liquid || cell.getLiquidType() != Voxel::Water)
	{
		// Land column, cave floor, lakebed under a dry column or a fully solid
		// column: the cell at the plane is Raw, so the column takes no water.
		return false;
	}

	// A flooded column is water only for a body AT or BELOW the surface, or
	// within the water-entry drop above it (stepping/jumping off a bank into
	// the water). The column test alone cannot see height: the rim of a
	// cliff, an overhang or a bridge stands above a flooded column but is dry
	// land, and answering "water" there made doMove/getMeanHeight snap the
	// body's z down to the plane (approaching a water-filled hole teleported
	// the body into it) and testCylinderMove anchor it there (trapped — water
	// columns offer no climbable ground).
	if (world.z > DynWater::planeWorldZ() + DynWater::surfaceEntryDropWorldZ())
		return false;

	// Same world Z as the rendered plane so the stock surface float puts the
	// body on the visible water.
	waterHeight = DynWater::planeWorldZ();
	return true;
}

const string& CDynGlobalRetriever::getIdentifier(const UGlobalPosition &position) const
{
	static const string nullString = string("");
	return nullString;
}

void CDynGlobalRetriever::getBorders(const UGlobalPosition &pos, std::vector<std::pair<CLine, uint8> > &edges)
{
	
}