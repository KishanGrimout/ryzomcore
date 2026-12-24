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

#include "stdpch.h"

#include "dyn_flora_shadow.h"

#include "nel/misc/debug.h"
#include "nel/misc/time_nl.h"

#include "nel/3d/hrc_trav.h"
#include "nel/3d/scene_group.h"
#include "nel/3d/shadow_map.h"
#include "nel/3d/u_instance_group.h"
#include "nel/3d/transform_shape.h"

#include "dyn_instance_group_user.h"

#include "game_share/dynworld/dyn_water_defs.h"

#include <algorithm>

using namespace NLMISC;
using namespace NL3D;

namespace
{
	/// Active casters keep a little distance advantage over new candidates so
	/// small movements do not repeatedly allocate/free shadow maps at the cap
	/// boundary.
	const float	FloraShadowHysteresisFactor = 1.25f;
	const float	FloraShadowActiveScoreBias = 0.85f;

	/// A plant rooted below the shared water plane is submerged foliage and
	/// is not a visible shadow caster. Water-rooted plants sit exactly on the
	/// plane and are kept.
	const float	FloraShadowWaterEpsilon = 0.05f;
}

// ***************************************************************************
CDynFloraShadowSelector::CDynFloraShadowSelector()
	: _Enabled(true)
	, _ReceiveAllowed(false)
	, _ForceUpdate(true)
	, _MaxCasters(4)
	, _Radius(30.f)
	, _KeepRadius(30.f * FloraShadowHysteresisFactor)
	, _ScanIntervalMs(500)
	, _MoveThreshold(2.f)
	, _LastScanMs(0)
	, _LastViewPos(CVector::Null)
	, _ScannedGroups(0)
	, _ScannedInstances(0)
	, _CandidateCount(0)
{
}

// ***************************************************************************
void CDynFloraShadowSelector::setEnabled(bool enabled)
{
	if (_Enabled == enabled)
		return;

	_Enabled = enabled;
	if (!_Enabled)
		releaseAll();
	else
		_ForceUpdate = true;

	nlinfo("DYNSHADOWFLORA: enabled=%d active=%u/%u", (int)_Enabled, (uint)_Active.size(), _MaxCasters);
}

// ***************************************************************************
void CDynFloraShadowSelector::setMaxCasters(uint maxCasters)
{
	if (_MaxCasters == maxCasters)
		return;

	_MaxCasters = maxCasters;
	trimActive();
	_ForceUpdate = true;
	nlinfo("DYNSHADOWFLORA: max=%u", _MaxCasters);
}

// ***************************************************************************
void CDynFloraShadowSelector::setRadius(float radius)
{
	if (radius < 1.f)
		radius = 1.f;
	if (_Radius == radius)
		return;

	_Radius = radius;
	_KeepRadius = radius * FloraShadowHysteresisFactor;
	trimActive();
	_ForceUpdate = true;
	nlinfo("DYNSHADOWFLORA: dist=%.1f keep=%.1f", _Radius, _KeepRadius);
}

// ***************************************************************************
void CDynFloraShadowSelector::setReceiveAllowed(bool allowed)
{
	if (_ReceiveAllowed == allowed)
		return;

	_ReceiveAllowed = allowed;
	if (!_ReceiveAllowed)
		releaseAll();
	else
		_ForceUpdate = true;
}

// ***************************************************************************
bool CDynFloraShadowSelector::isUpdateDue(const CVector &viewPos) const
{
	if (!_Enabled || !_ReceiveAllowed)
		return false;
	if (_ForceUpdate)
		return true;

	const TTime now = CTime::getLocalTime();
	if (now - _LastScanMs >= (TTime)_ScanIntervalMs)
		return true;

	const CVector delta = viewPos - _LastViewPos;
	return delta.sqrnorm() >= _MoveThreshold * _MoveThreshold;
}

// ***************************************************************************
void CDynFloraShadowSelector::disableShape(CTransformShape *shape)
{
	if (shape == nullptr)
		return;
	if (shape->canCastShadowMap())
		shape->enableCastShadowMap(false);
}

// ***************************************************************************
CDynFloraShadowSelector::SActive *CDynFloraShadowSelector::findActive(CTransformShape *shape)
{
	for (auto &entry : _Active)
	{
		if (entry.Shape == shape)
			return &entry;
	}
	return nullptr;
}

// ***************************************************************************
CDynFloraShadowSelector::SActive *CDynFloraShadowSelector::makeActive(const SCandidate &candidate)
{
	SActive entry;
	entry.Shape = candidate.Shape;
	entry.Group = candidate.Group;
	entry.ShapeName = candidate.ShapeName;
	entry.Pos = candidate.Pos;
	entry.Dist = candidate.Dist;
	_Active.push_back(entry);
	return &_Active.back();
}

// ***************************************************************************
void CDynFloraShadowSelector::trimActive()
{
	bool changed = false;

	// Drop casters outside the retention radius.
	for (size_t i = 0; i < _Active.size();)
	{
		if (_Active[i].Dist > _KeepRadius)
		{
			disableShape(_Active[i].Shape);
			_Active.erase(_Active.begin() + i);
			changed = true;
		}
		else
		{
			++i;
		}
	}

	// Trim to the configured cap, farthest first.
	while (_Active.size() > _MaxCasters)
	{
		size_t farthest = 0;
		for (size_t i = 1; i < _Active.size(); ++i)
		{
			if (_Active[i].Dist > _Active[farthest].Dist)
				farthest = i;
		}
		disableShape(_Active[farthest].Shape);
		_Active.erase(_Active.begin() + farthest);
		changed = true;
	}

	if (changed)
		logActiveChange();
}

// ***************************************************************************
void CDynFloraShadowSelector::scanGroup(UInstanceGroup *uig,
	const CVector &viewPos,
	float keepRadiusSq,
	std::vector<SCandidate> &candidates,
	uint &scannedInstances)
{
	if (uig == nullptr)
		return;

	// Dyn flora lives in CDynInstanceGroupUser wrappers; the stock
	// CInstanceGroupUser is never used for dynamic sectors.
	CDynInstanceGroupUser *groupUser = dynamic_cast<CDynInstanceGroupUser *>(uig);
	if (groupUser == nullptr)
		return;

	CInstanceGroup &ig = groupUser->getInternalIG();
	const uint numInstances = std::min(ig.getNumInstance(), (uint)ig._Instances.size());
	const float waterZ = DynWater::planeWorldZ();

	for (uint i = 0; i < numInstances; ++i)
	{
		++scannedInstances;

		CTransformShape *shape = ig._Instances[i];
		if (shape == nullptr)
			continue;

		const CInstanceGroup::CInstance &info = ig.getInstance(i);
		if (info.DontCastShadow)
			continue;
		if (shape->getVisibility() == CHrcTrav::Hide)
			continue;

		const CVector &pos = info.Pos;
		if (pos.z < waterZ - FloraShadowWaterEpsilon)
			continue;

		const CVector delta = pos - viewPos;
		const float distSq = delta.sqrnorm();
		if (distSq > keepRadiusSq)
			continue;

		const std::string &shapeName = info.Name;

		// Capability probe: only shapes whose stock instance implements
		// shadow-map casting can be used. Log each unsupported shape once.
		if (!shape->modelCanCastShadowMap())
		{
			if (_LoggedUnsupportedShapes.insert(shapeName).second)
				nlinfo("DYNSHADOWFLORA: shape '%s' cannot cast stock shadow maps (modelCanCastShadowMap=false); excluded",
					shapeName.c_str());
			continue;
		}

		SActive *active = findActive(shape);
		const float dist = sqrtf(distSq);
		SCandidate candidate;
		candidate.Shape = shape;
		candidate.Group = uig;
		candidate.ShapeName = shapeName;
		candidate.Pos = pos;
		candidate.Dist = dist;
		candidate.Active = (active != nullptr);
		candidate.Score = candidate.Active ? dist * FloraShadowActiveScoreBias : dist;
		candidates.push_back(candidate);
	}
}

// ***************************************************************************
void CDynFloraShadowSelector::update(const CVector &viewPos,
	const std::vector<UInstanceGroup *> &activeGroups)
{
	_LastScanMs = CTime::getLocalTime();
	_LastViewPos = viewPos;
	_ForceUpdate = false;

	if (!_Enabled || !_ReceiveAllowed)
	{
		_ScannedGroups = 0;
		_ScannedInstances = 0;
		_CandidateCount = 0;
		return;
	}

	const float keepRadiusSq = _KeepRadius * _KeepRadius;
	std::vector<SCandidate> candidates;
	candidates.reserve(16);

	uint scannedInstances = 0;
	for (UInstanceGroup *group : activeGroups)
		scanGroup(group, viewPos, keepRadiusSq, candidates, scannedInstances);

	// Keep only candidates that are inside the normal radius, or currently
	// active and still inside the retention radius.
	std::vector<SCandidate> eligible;
	eligible.reserve(candidates.size());
	for (const SCandidate &candidate : candidates)
	{
		if (candidate.Active)
		{
			if (candidate.Dist <= _KeepRadius)
				eligible.push_back(candidate);
		}
		else if (candidate.Dist <= _Radius)
		{
			eligible.push_back(candidate);
		}
	}

	std::sort(eligible.begin(), eligible.end(),
		[](const SCandidate &a, const SCandidate &b)
		{
			if (a.Score != b.Score)
				return a.Score < b.Score;
			return a.Shape < b.Shape;
		});

	if (eligible.size() > _MaxCasters)
		eligible.resize(_MaxCasters);

	// Release casters that are no longer selected first, so the active count
	// never exceeds the configured cap and freed shadow textures are reused
	// by the stock manager.
	bool changed = false;
	for (size_t i = 0; i < _Active.size();)
	{
		bool stillWanted = false;
		for (const SCandidate &candidate : eligible)
		{
			if (candidate.Shape == _Active[i].Shape)
			{
				stillWanted = true;
				break;
			}
		}
		if (!stillWanted)
		{
			disableShape(_Active[i].Shape);
			_Active.erase(_Active.begin() + i);
			changed = true;
		}
		else
		{
			++i;
		}
	}

	// Refresh retained entries and enable the new ones.
	for (const SCandidate &candidate : eligible)
	{
		SActive *entry = findActive(candidate.Shape);
		if (entry != nullptr)
		{
			entry->Group = candidate.Group;
			entry->ShapeName = candidate.ShapeName;
			entry->Pos = candidate.Pos;
			entry->Dist = candidate.Dist;
			continue;
		}

		candidate.Shape->enableCastShadowMap(true);
		if (!candidate.Shape->canCastShadowMap() || candidate.Shape->getShadowMap() == nullptr)
		{
			if (_LoggedFailedShapes.insert(candidate.ShapeName).second)
				nlwarning("DYNSHADOWFLORA: failed to enable shadow casting for shape '%s'", candidate.ShapeName.c_str());
			disableShape(candidate.Shape);
			continue;
		}

		makeActive(candidate);
		changed = true;
	}

	_ScannedGroups = (uint)activeGroups.size();
	_ScannedInstances = scannedInstances;
	_CandidateCount = (uint)eligible.size();

	if (changed)
		logActiveChange();
}

// ***************************************************************************
void CDynFloraShadowSelector::releaseFromGroup(UInstanceGroup *group)
{
	if (group == nullptr || _Active.empty())
		return;

	bool changed = false;
	for (size_t i = 0; i < _Active.size();)
	{
		if (_Active[i].Group == group)
		{
			disableShape(_Active[i].Shape);
			_Active.erase(_Active.begin() + i);
			changed = true;
		}
		else
		{
			++i;
		}
	}

	if (changed)
	{
		_ForceUpdate = true;
		logActiveChange();
	}
}

// ***************************************************************************
void CDynFloraShadowSelector::releaseShape(CTransformShape *shape)
{
	if (shape == nullptr || _Active.empty())
		return;

	bool changed = false;
	for (size_t i = 0; i < _Active.size();)
	{
		if (_Active[i].Shape == shape)
		{
			disableShape(_Active[i].Shape);
			_Active.erase(_Active.begin() + i);
			changed = true;
		}
		else
		{
			++i;
		}
	}

	if (changed)
	{
		_ForceUpdate = true;
		logActiveChange();
	}
}

// ***************************************************************************
void CDynFloraShadowSelector::releaseAll()
{
	if (_Active.empty())
		return;

	for (SActive &entry : _Active)
		disableShape(entry.Shape);
	_Active.clear();
	_ForceUpdate = true;
	logActiveChange();
}

// ***************************************************************************
void CDynFloraShadowSelector::logActiveChange() const
{
	std::string list;
	for (const SActive &entry : _Active)
	{
		if (!list.empty())
			list += ", ";
		char buffer[256];
		smprintf(buffer, sizeof(buffer), "'%s'@%.1f", entry.ShapeName.c_str(), entry.Dist);
		list += buffer;
	}
	nlinfo("DYNSHADOWFLORA: active=%u/%u enabled=%d receive=%d shapes=[%s]",
		(uint)_Active.size(), _MaxCasters, (int)_Enabled, (int)_ReceiveAllowed, list.c_str());
}

// ***************************************************************************
void CDynFloraShadowSelector::logState() const
{
	nlinfo("DYNSHADOWFLORA: enabled=%d receive=%d active=%u/%u radius=%.1f keep=%.1f interval=%ums move=%.1fm scannedGroups=%u scannedInstances=%u candidates=%u unsupportedShapes=%u",
		(int)_Enabled, (int)_ReceiveAllowed, (uint)_Active.size(), _MaxCasters,
		_Radius, _KeepRadius, (uint)_ScanIntervalMs, _MoveThreshold,
		_ScannedGroups, _ScannedInstances, _CandidateCount, (uint)_LoggedUnsupportedShapes.size());

	for (const SActive &entry : _Active)
	{
		nlinfo("DYNSHADOWFLORA:   active shape='%s' dist=%.2f pos=(%.1f, %.1f, %.1f)",
			entry.ShapeName.c_str(), entry.Dist, entry.Pos.x, entry.Pos.y, entry.Pos.z);
	}
}
