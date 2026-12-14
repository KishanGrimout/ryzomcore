// dyn_micro_life_manager.h

#ifndef CL_DYN_MICRO_LIFE_MANAGER_H
#define CL_DYN_MICRO_LIFE_MANAGER_H

#include "nel/misc/types_nl.h"
#include "game_share/dynworld/map_sector.h"
#include "timed_fx_manager.h"

#include <map>

namespace DYNWORLD
{

/**
 * CDynMicroLifeManager
 *
 * Client-side ambient micro-life (insects, birds, critters...) for dynworld
 * sectors. Reuses the stock CTimedFXManager season-FX pipeline: each dynworld
 * sector added to the scene gets a deterministic set of CTimedFX built from
 * the environment's MicroLife plant-id list (CPlantSheet season FX sheets),
 * gated by the per-environment noise threshold. The stock main loop already
 * initializes and updates CTimedFXManager (init_main_loop.cpp/main_loop.cpp),
 * so this manager only has to add/remove the per-sector FX groups on the
 * dynworld sector lifecycle (docs/DYNWORLD_FLORA_PARAMS_PLAN.md D6).
 *
 * Deterministic: spawn positions, species picks, rotations and scales derive
 * from a hash of the sector id and spawn cell, so every client computes the
 * same micro-life from the same voxel data, nothing is stored in the chunks.
 */
class CDynMicroLifeManager
{
public:
	static CDynMicroLifeManager &getInstance();

	/// A dynworld sector became visible: spawn its ambient FX set (idempotent,
	/// a re-enter after a leave respawns with the current season).
	void onSectorEnter(TGenericSectorId sectorId);

	/// A dynworld sector left the scene: remove its ambient FX group.
	void onSectorLeave(TGenericSectorId sectorId);

	/// Remove every group (continent switch, shutdown).
	void clear();

private:
	CDynMicroLifeManager() { }
	~CDynMicroLifeManager() { clear(); }
	CDynMicroLifeManager(const CDynMicroLifeManager &);
	CDynMicroLifeManager &operator=(const CDynMicroLifeManager &);

	std::map<TGenericSectorId, CTimedFXManager::TFXGroupHandle> m_Groups;
};

} // namespace DYNWORLD

#endif // CL_DYN_MICRO_LIFE_MANAGER_H
