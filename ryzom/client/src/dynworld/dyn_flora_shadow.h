// DynWorld - based on 'Ryzom - MMORPG Framework <http://dev.ryzom.com/projects/ryzom/>'
// Copyright (C) 2015 Winch Gate Property Limited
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

#ifndef CL_DYN_FLORA_SHADOW_H
#define CL_DYN_FLORA_SHADOW_H

#include "nel/misc/types_nl.h"
#include "nel/misc/vector.h"

#include <set>
#include <string>
#include <vector>

namespace NL3D
{
	class CInstanceGroup;
	class CTransformShape;
	class UInstanceGroup;
}

// ***************************************************************************
/**
 * Bounded selector of dyn flora instances that cast stock shadow maps.
 *
 * The stock shadow manager only generates/projects maps for CTransform
 * instances that report modelCanCastShadowMap() and had enableCastShadowMap()
 * called. Dyn flora lives in CInstanceGroup instance groups; enabling every
 * plant would allocate a shadow map per plant and starve the stock 8-map
 * per-frame budget. This selector scans active groups near the view center
 * on a throttled schedule and keeps at most a small configurable number of
 * nearest cast-capable instances enabled.
 *
 * Only shapes whose stock instance supports shadow casting are selected
 * (CMesh -> CMeshInstance); unsupported shape types are logged once and
 * excluded. Casters are released before their instance group is removed
 * from the scene (CDynLandscapeIGManager::unloadZoneIG) and whenever shadow
 * reception is turned off.
 */
class CDynFloraShadowSelector
{
public:
	CDynFloraShadowSelector();

	/// Reenable selection; false releases every active caster immediately.
	void				setEnabled(bool enabled);
	bool				isEnabled() const { return _Enabled; }

	/// Maximum number of simultaneously enabled flora casters.
	void				setMaxCasters(uint maxCasters);
	uint				getMaxCasters() const { return _MaxCasters; }

	/// Selection radius around the view center (metres).
	void				setRadius(float radius);
	float				getRadius() const { return _Radius; }
	float				getKeepRadius() const { return _KeepRadius; }

	/// Shadow reception (ClientCfg.Shadows / enableReceiveShadowMap) gate.
	void				setReceiveAllowed(bool allowed);
	bool				isReceiveAllowed() const { return _ReceiveAllowed; }

	/// Throttled scan check; true when the next update() should run.
	bool				isUpdateDue(const NLMISC::CVector &viewPos) const;

	/// Force the next isUpdateDue() to return true.
	void				invalidate() { _ForceUpdate = true; }

	/**
	 * Scan the given active instance groups and refresh the bounded active
	 * set. viewPos is the player/refine center used for distance ranking.
	 */
	void				update(const NLMISC::CVector &viewPos,
							   const std::vector<NL3D::UInstanceGroup *> &activeGroups);

	/// Disable and forget every active caster belonging to an IG that is
	/// about to be removed from the scene. Must be called while the IG's
	/// CTransformShape instances are still alive.
	void				releaseFromGroup(NL3D::UInstanceGroup *group);

	/// Disable and forget one active caster shape (targeted removal of a
	/// single flora instance). Must be called while the shape is alive.
	void				releaseShape(NL3D::CTransformShape *shape);

	/// Disable and forget every active caster.
	void				releaseAll();

	/// Log the selector configuration, counters and active caster list.
	void				logState() const;

	uint				getActiveCount() const { return (uint)_Active.size(); }
	uint				getUnsupportedShapeCount() const { return (uint)_LoggedUnsupportedShapes.size(); }

	/// Config/counter types (public for the state dump).
	float				getScanIntervalMs() const { return _ScanIntervalMs; }
	float				getMoveThreshold() const { return _MoveThreshold; }
	uint				getLastScannedGroups() const { return _ScannedGroups; }
	uint				getLastScannedInstances() const { return _ScannedInstances; }
	uint				getLastCandidateCount() const { return _CandidateCount; }

private:
	struct SActive
	{
		NL3D::CTransformShape	*Shape;
		NL3D::UInstanceGroup	*Group;
		std::string				ShapeName;
		NLMISC::CVector			Pos;
		float					Dist;
	};

	struct SCandidate
	{
		NL3D::CTransformShape	*Shape;
		NL3D::UInstanceGroup	*Group;
		std::string				ShapeName;
		NLMISC::CVector			Pos;
		float					Dist;
		float					Score;
		bool					Active;
	};

	static void			disableShape(NL3D::CTransformShape *shape);
	SActive				*findActive(NL3D::CTransformShape *shape);
	SActive				*makeActive(const SCandidate &candidate);
	void				trimActive();
	void				logActiveChange() const;
	void				scanGroup(NL3D::UInstanceGroup *group,
							  const NLMISC::CVector &viewPos,
							  float keepRadiusSq,
							  std::vector<SCandidate> &candidates,
							  uint &scannedInstances);

	bool							_Enabled;
	bool							_ReceiveAllowed;
	bool							_ForceUpdate;
	uint							_MaxCasters;
	float							_Radius;
	float							_KeepRadius;
	uint32							_ScanIntervalMs;
	float							_MoveThreshold;
	sint64							_LastScanMs;
	NLMISC::CVector					_LastViewPos;
	uint							_ScannedGroups;
	uint							_ScannedInstances;
	uint							_CandidateCount;

	std::vector<SActive>			_Active;
	std::set<std::string>			_LoggedUnsupportedShapes;
	std::set<std::string>			_LoggedFailedShapes;
};

#endif // CL_DYN_FLORA_SHADOW_H
