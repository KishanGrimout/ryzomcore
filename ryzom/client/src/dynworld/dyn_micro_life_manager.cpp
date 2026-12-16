// dyn_micro_life_manager.cpp

#include "stdpch.h"

#include "dyn_micro_life_manager.h"

#include "dynworld/dyn_continent.h"
#include "dynworld/dyn_landscapeig_manager.h"
#include "dynworld/map_client.h"

#include "game_share/dynworld/environment_definition.h"
#include "game_share/dynworld/material_library.h"
#include "game_share/dynworld/dyn_water_defs.h"
#include "game_share/dynworld/mapgen/mapgen.h"

#include "client_sheets/plant_sheet.h"
#include "sheet_manager.h"
#include "weather.h"

using namespace NLMISC;
using namespace std;

// ***************************************************************************

namespace
{

/**
 * Deterministic hash for micro-life spawn parameters (same mixing function
 * as the flora instance hash in dyn_instance_group_user.cpp, different salts:
 * duplicating the 20-line helper keeps the shared file untouched).
 */
uint64 microLifeHash(sint32 x, sint32 y, uint64 salt)
{
	uint64 h = salt
		^ (uint64(uint32(x)) * 0x9E3779B97F4A7C15ull)
		^ (uint64(uint32(y)) * 0xC2B2AE3D27D4EB4Full);
	h ^= h >> 33;
	h *= 0xFF51AFD7ED558CCDull;
	h ^= h >> 33;
	h *= 0xC4CEB9FE1A85EC53ull;
	h ^= h >> 33;
	return h;
}

/// 24-bit fraction of a hash, as [0, 1).
float microLifeHashFraction(uint64 h)
{
	return float(h >> 40) * (1.f / 16777216.f);
}

// Spawn parameter salts (all distinct from the flora salts in
// dyn_instance_group_user.cpp).
const uint64 MicroLifeGateSalt = 0x2545F4914F6CDD1Dull;
const uint64 MicroLifePickSalt = 0x9E3779B97F4A7C15ull;
const uint64 MicroLifeYawSalt = 0xBF58476D1CE4E5B9ull;
const uint64 MicroLifeScaleSalt = 0x94D049BB133111EBull;
const uint64 MicroLifeOffsetSalt = 0xD6E8FEB86659FD93ull;

// Candidate lattice: one micro-life candidate per square of that many voxels
// per side (with VoxelSizeShift = 1 a voxel is 0.5 m, so 4 voxels = 2 m).
const uint32 MicroLifeCellVoxels = 4;
// Lattice size (meters) of the coherent noise used for the threshold gate.
const float MicroLifeNoiseCellSize = 16.f;

/**
 * Spatially coherent value noise in [0, 1]: bilinear interpolation of hashed
 * lattice corner values over a square lattice of 'cellSize' meters. Used for
 * the environment MicroLifeThreshold gate so micro-life appears in patches
 * (stock CMicroLifeManager semantics) instead of a uniform scatter.
 */
float microLifeNoise(float x, float y, float cellSize, uint64 salt)
{
	const float fx = x / cellSize;
	const float fy = y / cellSize;
	const sint32 x0 = (sint32)floorf(fx);
	const sint32 y0 = (sint32)floorf(fy);
	float tx = fx - float(x0);
	float ty = fy - float(y0);
	// smoothstep for C1 continuity across cell borders
	tx = tx * tx * (3.f - 2.f * tx);
	ty = ty * ty * (3.f - 2.f * ty);
	const float v00 = microLifeHashFraction(microLifeHash(x0, y0, salt));
	const float v10 = microLifeHashFraction(microLifeHash(x0 + 1, y0, salt));
	const float v01 = microLifeHashFraction(microLifeHash(x0, y0 + 1, salt));
	const float v11 = microLifeHashFraction(microLifeHash(x0 + 1, y0 + 1, salt));
	const float a = v00 + (v10 - v00) * tx;
	const float b = v01 + (v11 - v01) * tx;
	return a + (b - a) * ty;
}

/**
 * Recovers the environment of a column by scanning down for the first soil
 * (Raw) voxel and reading its biome (same rule as the flora placement in
 * dyn_instance_group_user.cpp). Returns nullptr when the column holds no
 * soil inside the region; outSoilVoxelZ then receives the soil surface voxel
 * z for the shared flood rule.
 *
 * Ownership test: the scan must START IN OPEN AIR. The micro-life groups are
 * hooked per generated IG sector (dyn_landscapeig_manager.cpp), and IG
 * sectors are selected as a 3D cube around the player, so underground z
 * layers run this too (TIGSector z = -1 covers voxels -128..-1). For such a
 * region the first Raw voxel is the interior of the ground, not a soil
 * surface: the flood rule would then read a dry hill column as a deep
 * submerged bed (fish FX rooted at the hill top, docs/DynFlora.md 7.3), and
 * a lake column would spawn a duplicate of the z = 0 layer's group. Skipping
 * columns whose start voxel is not Air hands every column to exactly one
 * layer - the one whose region contains the air column above the surface,
 * whatever the terrain altitude (a 100 m ground is owned by the z = 1
 * layer, whose scan starts in air at voxel 255). "No Raw found" already
 * returns nullptr below, which discards the higher layers that see only air.
 */
const CEnvironmentDefinition* lookupColumnEnvironment(TVoxelPos pos, const TRegion& region, sint32& outSoilVoxelZ)
{
	if (CDynContinent::MAP == nullptr)
		return nullptr;
	if (CDynContinent::MAP->getVoxelAt(pos).getType() != Voxel::Air)
		return nullptr; // scan would start inside solid ground or water
	for (pos.z = std::max(pos.z, (sint32)region.getLowerZ()); pos.z >= (sint32)region.getLowerZ(); --pos.z)
	{
		Voxel v = CDynContinent::MAP->getVoxelAt(pos);
		if (v.getType() == Voxel::Raw)
		{
			outSoilVoxelZ = pos.z;
			return CMaterialLibrary::instance().getEnvironmentDef(v.getBiome());
		}
	}
	return nullptr;
}

} // anonymous namespace

// ***************************************************************************

namespace DYNWORLD
{

CDynMicroLifeManager &CDynMicroLifeManager::getInstance()
{
	static CDynMicroLifeManager instance;
	return instance;
}

// ***************************************************************************
void CDynMicroLifeManager::onSectorEnter(TGenericSectorId sectorId)
{
	// Idempotent: a re-enter (sector re-added to the scene after an unload,
	// possibly across a season change) respawns the group from scratch.
	std::map<TGenericSectorId, CTimedFXManager::TFXGroupHandle>::iterator old = m_Groups.find(sectorId);
	if (old != m_Groups.end())
	{
		CTimedFXManager::getInstance().remove(old->second);
		m_Groups.erase(old);
	}

	if (CDynContinent::MAP == nullptr)
		return;

	// Voxel region covered by this sector (inclusive PolyVox bounds).
	TRegion region;
	CDynLandscapeIGManager::TIGSector::getRegion(sectorId, region);

	const float voxelSize = CDynLandscapeIGManager::TIGSector::VoxelSize;

	// Candidate spawn lattice: one candidate per MicroLifeCellVoxels x
	// MicroLifeCellVoxels cell of the sector, at the cell center plus a
	// deterministic sub-cell offset (derived from the cell coordinates, so
	// every client computes the same position - not a per-frame jitter).
	// The lattice is expressed relative to the TIGSector region (the sector
	// this group belongs to), so the cell count must derive from the same
	// sector type: TIGSector spans 128 voxels per side, TLoadingSector only
	// 64 - the old 64-voxel lattice covered a quarter of the sector area
	// (docs/DynFlora.md 7.3).
	const uint32 cellsPerSide = CDynLandscapeIGManager::TIGSector::SideSizeInVoxels / MicroLifeCellVoxels;

	static std::vector<CTimedFX> fxToSpawn; // static for fast alloc, like the stock manager
	fxToSpawn.clear();

	for (uint32 cy = 0; cy < cellsPerSide; ++cy)
	{
		for (uint32 cx = 0; cx < cellsPerSide; ++cx)
		{
			// Cell top-face voxel coordinates inside the region.
			const sint32 vx = region.getLowerX() + sint32(cx * MicroLifeCellVoxels) + MicroLifeCellVoxels / 2;
			const sint32 vy = region.getLowerY() + sint32(cy * MicroLifeCellVoxels) + MicroLifeCellVoxels / 2;

			// Deterministic sub-cell offset, kept within the cell.
			const uint64 offsetHash = microLifeHash(vx, vy, MicroLifeOffsetSalt);
			const float offX = (microLifeHashFraction(offsetHash) - 0.5f) * float(MicroLifeCellVoxels - 1) * voxelSize;
			const float offY = (microLifeHashFraction(offsetHash >> 24) - 0.5f) * float(MicroLifeCellVoxels - 1) * voxelSize;

			const float worldX = (float(vx) + 0.5f) * voxelSize + offX;
			const float worldY = (float(vy) + 0.5f) * voxelSize + offY;

			// Environment gate: no MicroLife list in this biome -> nothing.
			TVoxelPos columnPos(vx, vy, region.getUpperZ());
			sint32 soilVoxelZ = region.getLowerZ();
			const CEnvironmentDefinition* envDef = lookupColumnEnvironment(columnPos, region, soilVoxelZ);
			if (envDef == nullptr)
				continue;
			const std::vector<uint32>& candidates = envDef->getMicroLifeSheetIds();
			if (candidates.empty())
				continue;
			const std::vector<CFloraEntry>& entries = envDef->getMicroLife();

			// Columns select the micro-life entries carrying the matching
			// onwater mode: dry columns take `no` entries, flooded columns
			// take `surface`/`bed` entries (docs/DynFlora.md 10).
			const bool flooded = isFloodedColumn(soilVoxelZ, DynWater::WaterLevelVoxel);

			// Noise gate (stock CMicroLifeManager semantics): spawn only
			// where the coherent noise exceeds the environment threshold,
			// so micro-life appears in patches.
			const float noise = microLifeNoise(worldX, worldY, MicroLifeNoiseCellSize, MicroLifeGateSalt ^ sectorId);
			if (noise <= envDef->getMicroLifeThreshold())
				continue;

			// Weighted species pick, deterministic per cell.
			float totalWeight = 0.f;
			for (const CFloraEntry& entry : entries)
			{
				if (entry.matchesColumn(flooded))
					totalWeight += std::max(1.f, entry.Weight);
			}
			if (totalWeight <= 0.f)
				continue;
			const float pick = microLifeHashFraction(microLifeHash(vx, vy, MicroLifePickSalt ^ sectorId));
			float roll = pick * totalWeight;
			const CFloraEntry* picked = nullptr;
			for (const CFloraEntry& entry : entries)
			{
				if (!entry.matchesColumn(flooded))
					continue;
				roll -= std::max(1.f, entry.Weight);
				if (roll < 0)
				{
					picked = &entry;
					break;
				}
			}
			if (picked == nullptr)
				continue;

			// The plant sheet carries the season FX definitions.
			CEntitySheet* sheet = SheetMngr.get(CSheetId(picked->SheetId));
			if (sheet == nullptr || sheet->type() != CEntitySheet::PLANT)
				continue;
			CPlantSheet* plantSheet = static_cast<CPlantSheet*>(sheet);
			const CSeasonFXSheet& sfs = plantSheet->getFXSheet(CurrSeason);
			if (sfs.FXName.empty())
				continue; // no FX for this plant this season

			// Root on the drawn surface, same rule as the flora placement.
			const CVector cellCenter(worldX, worldY, (float(region.getUpperZ()) + 0.5f) * voxelSize);
			float groundZ;
			if (!CDynContinent::MAP->getGroundHeight(TLoadingSector::InvalidId, cellCenter, groundZ))
				continue;

			// Rooting follows the entry's onwater mode (the soil surface
			// voxel found by the environment scan feeds the shared flood
			// rule, docs/DynWater.md): `surface` floats on the shared dyn
			// water plane, `bed` and dry `no` entries stay on the ground.
			if (picked->WaterMode == EFloraWaterMode::Surface)
				groundZ = DynWater::planeWorldZ();

			CTimedFX newFX;
#if !FINAL_VERSION
			newFX.FromIG = false; // generated dynamically (stock debug flag)
#endif
			newFX.SpawnPosition = CVector(worldX, worldY, groundZ + sfs.ZOffset);

			// Rotation: no landscape normal in the voxel world - keep it
			// simple and only apply the around-K yaw when the sheet allows
			// it (most micro-life FX are billboards/particles anyway).
			if (!sfs.DontRotate && !sfs.DontRotateAroundLocalZ)
			{
				const float yaw = microLifeHashFraction(microLifeHash(vx, vy, MicroLifeYawSalt ^ sectorId)) * 2.f * float(NLMISC::Pi);
				newFX.Rot = CQuat(CVector::K, yaw);
			}
			else
			{
				newFX.Rot = CQuat::Identity;
			}

			// Scale, following the sheet's own range.
			if (!sfs.WantScaling)
			{
				newFX.Scale.set(1.f, 1.f, 1.f);
			}
			else
			{
				const float blend = microLifeHashFraction(microLifeHash(vx, vy, MicroLifeScaleSalt ^ sectorId));
				if (sfs.UniformScale)
					newFX.Scale = blend * sfs.ScaleMax + (1.f - blend) * sfs.ScaleMin;
				else
					newFX.Scale.set(blend * sfs.ScaleMax.x + (1.f - blend) * sfs.ScaleMin.x,
						blend * sfs.ScaleMax.y + (1.f - blend) * sfs.ScaleMin.y,
						blend * sfs.ScaleMax.z + (1.f - blend) * sfs.ScaleMin.z);
			}

			newFX.FXSheet = &sfs;
			fxToSpawn.push_back(newFX);
		}
	}

	if (!fxToSpawn.empty())
	{
		CTimedFXManager::TFXGroupHandle handle = CTimedFXManager::getInstance().add(fxToSpawn, CurrSeason);
		m_Groups[sectorId] = handle;
	}
}

// ***************************************************************************
void CDynMicroLifeManager::onSectorLeave(TGenericSectorId sectorId)
{
	std::map<TGenericSectorId, CTimedFXManager::TFXGroupHandle>::iterator it = m_Groups.find(sectorId);
	if (it != m_Groups.end())
	{
		CTimedFXManager::getInstance().remove(it->second);
		m_Groups.erase(it);
	}
}

// ***************************************************************************
void CDynMicroLifeManager::clear()
{
	while (!m_Groups.empty())
	{
		CTimedFXManager::getInstance().remove(m_Groups.begin()->second);
		m_Groups.erase(m_Groups.begin());
	}
}

} // namespace DYNWORLD
