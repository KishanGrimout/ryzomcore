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

#ifndef ENVIRONMENT_DEFINITION_HEADER
#define ENVIRONMENT_DEFINITION_HEADER

#include <string>
#include <vector>

#include "nel/misc/config_file.h"
#include "nel/misc/vector.h"

#include "game_share/dynworld/mapgen/mapgen_params.h"

/**
 * Tri-state water placement/rooting mode shared by every flora list entry
 * and by MicroLife (docs/DYNWORLD_FLORA_PARAMS_PLAN.md P6 follow-up):
 *  - None: dry land only (default when no `onwater` attribute is present);
 *  - Surface: flooded columns only, rooted at the shared water plane;
 *  - Bed: flooded columns only, rooted on the lake bed (or, for MicroLife,
 *    spawned underwater at the bed).
 * There is no separate WaterFlora list any more: water plants live in the
 * unified BigFlora/SmallFlora lists with this attribute.
 */
enum class EFloraWaterMode
{
	None = 0,
	Surface,
	Bed,
};

/**
 * Microvegetation surface categories (dyn landscape): each environment cfg
 * may whitelist the `.veget` shapes planted per category
 * (`VegetAboveWater`, `VegetUnderWater`, `VegetFalaise`).
 *  - AboveWater: dry soil/default-soil facets above the shared water plane;
 *  - UnderWater: submerged soil/mud facets below the water plane;
 *  - Falaise: steep cliff faces (mapgen `Wood` ground faces and steep soil).
 */
enum class EVegetSurfaceCategory : uint8
{
	AboveWater = 0,
	UnderWater = 1,
	Falaise = 2,
	Count = 3,
};

/**
 * One `Veget` placement rule (docs/DYNWORLD_MICROVEG_RULES_PLAN.md):
 * a microvegetation shape bound to a signed surface-slope range and an
 * optional root-height range relative to the shared water plane.
 *
 * - Slope is in degrees between the landing facet normal and +Z:
 *   0 = flat up-facing, 90 = vertical wall, >90 = overhanging/ceiling,
 *   180 = flat ceiling.  The declared range [SlopeMin, SlopeMax] is the
 *   true support (outside = 0).  Inside it, `SlopeBlend` feathers the weight
 *   inward from both edges: 0 at SlopeMin/SlopeMax, linear to 1 at
 *   SlopeMin+blend / SlopeMax-blend, 1 in between, where
 *   blend = min(SlopeBlend, (SlopeMax-SlopeMin)/2).  `SlopeBlend = 0` is a
 *   hard gate (1 throughout the declared range).
 * - Height is the instance root Z minus DynWater::planeWorldZ(), in metres:
 *   negative underwater, 0 at the water surface, positive above water.
 *   Absent (`HasHeight == false`) means no height restriction; present is a
 *   uniform gate: weight 1 inside [HeightMin, HeightMax], 0 outside.
 * - Density multiplies the species' stock CVegetable density (local copy).
 */
struct CVegetRule
{
	/// Normalized shape key: trimmed, optional `.veget` stripped, lower-case.
	std::string ShapeName;
	float SlopeMin = 0.f;
	float SlopeMax = 90.f;
	float SlopeBlend = 5.f;
	bool HasHeight = false;
	float HeightMin = 0.f;
	float HeightMax = 0.f;
	float Density = 1.f;
};

/// Signed slope angle in degrees of a facet normal relative to +Z (0..180).
float vegetNormalSlopeDegrees(const NLMISC::CVector& normal);

/// Declared inclusive slope support [outMin, outMax] (clamped to 0..180).
void vegetRuleSlopeSupport(const CVegetRule& rule, float& outMin, float& outMax);

/// Combined rule weight in [0,1] for one instance (slope feather * height gate).
float evaluateVegetRuleWeight(const CVegetRule& rule, const NLMISC::CVector& normal,
	float heightRelativeToWater);

/// Cheap feasibility test: can any facet whose slope lies in
/// [slopeMinDeg, slopeMaxDeg] and whose height (relative to water) lies in
/// [heightMinRel, heightMaxRel] receive a non-zero weight under the rule?
bool vegetRuleOverlapsRanges(const CVegetRule& rule, float slopeMinDeg, float slopeMaxDeg,
	float heightMinRel, float heightMaxRel);

/**
 * One flora-list entry: sheet id plus the authored placement parameters
 * (docs/DYNWORLD_FLORA_PARAMS_PLAN.md, decisions D2/D8).
 *
 * The legacy cfg form `BigFlora = { 9008, 9520 }` keeps working unchanged
 * (bare id = all defaults). Entries may also carry whitespace-separated
 * `key=value` attributes, quoted in the cfg:
 * `BigFlora = { "9520 w=0.6", "9008" }`:
 *  - `w=<float>`: species pick weight, legacy `floradensity.typ` scale
 *    (VeryRare 0.01 ... VeryDense 0.6; default 1 = uniform pick).
 *  - `onwater=<no|surface|bed>`: water placement mode (default `no`). `no`
 *    plants the species on dry columns only; `surface`/`bed` plant it on
 *    flooded columns only, rooted at the shared water plane (`surface`,
 *    legacy `Put_On_Water`) or the lake bed (`bed`).
 *  - `footprint=<radius>`: footprint radius in voxels (2 voxels per metre),
 *    calibrated offline from the legacy `.plant` form's `3D.Bounding Radius`
 *    and halved (the legacy radius covers the whole plant volume/canopy, not
 *    just the ground footprint). When >= 1 voxel, mapgen checks 4 ground
 *    samples on the footprint ring against the candidate column's soft-floor
 *    height and rejects the column when a sample differs by more than the
 *    legacy 0.8 m slope tolerance (or has no ground). The radius is also used
 *    to reject candidates overlapping an already planted footprint. Radii
 *    below 1 voxel skip the ring check; 0 disables the footprint entirely.
 */
class CFloraEntry
{
public:
	uint32 SheetId = 0;
	float Weight = 1.f;
	EFloraWaterMode WaterMode = EFloraWaterMode::None;
	/// Per-species legacy scale range (envelope of the .flora forms that
	/// reference the plant, docs/DynFlora.md 7). 0 = unset: the placement
	/// then falls back to the biome FloraScaleMin/Max.
	float ScaleMin = 0.f;
	float ScaleMax = 0.f;
	/// Per-species footprint / slope-check / spacing radius in voxels
	/// (D7/P6). 0 = disabled: the candidate is placed without any footprint
	/// check and contributes no spacing radius.
	float FootprintRadius = 0.f;

	/// True when this entry is a water species (planted on flooded columns).
	bool isWater() const { return WaterMode != EFloraWaterMode::None; }
	/// True when the entry matches a dry or flooded column placement pass.
	bool matchesColumn(bool flooded) const { return isWater() == flooded; }
	/// True when a flooded placement roots at the water plane.
	bool rootsOnWaterSurface() const { return WaterMode == EFloraWaterMode::Surface; }
};

class CEnvironmentDefinition
{
public:
	void initialize(const char* defFilename);

	const char* getName() const { return m_name.c_str(); }
	uint getId() const { return m_id; }

	const char* getDefaultSoilName() const { return m_defaultSoilName.c_str(); }
	uint getDefaultSoilId() const { return m_defaultSoilId; }
	void setDefaultSoilId(uint id) { m_defaultSoilId = id; }

	uint getDefaultMudId() const { return m_defaultMudId; }
	void setDefaultMudId(uint id) { m_defaultMudId = id; }

	/// \name Client-side microvegetation data references (dyn landscape).
	/// Optional: empty/-1 when the cfg declares none, and the environment
	/// then plants nothing.
	// @{
	/// Ecosystem tile bank carrying the vegetable descs (e.g. "jungle.smallbank").
	const char* getVegetBankFile() const { return m_vegetBankFile.c_str(); }
	/// Base microveget atlas texture of the merged 2x2 atlas quarter
	/// (e.g. "microveget_jungle.dds"; season variants get the postfix inserted).
	const char* getVegetAtlasName() const { return m_vegetAtlasName.c_str(); }
	/// Quarter index in the merged 2x2 atlas (0=top-left, 1=top-right,
	/// 2=bottom-left, 3=bottom-right; -1 = none). Two environments may share
	/// a quarter (forest and jungle both use the jungle atlas).
	sint getVegetAtlasQuarter() const { return m_vegetAtlasQuarter; }
	// @}

	/// \name Client-side microvegetation species whitelists (dyn landscape).
	/// Deprecated compatibility fallback: superseded by the unified `Veget`
	/// placement rules below whenever that var is declared. Strippable once
	/// no cfg declares only these vars.
	/// Optional: when none of the three vars is declared the legacy
	/// unfiltered behavior applies (every species of the resolved desc is
	/// planted on every plantable facet). When any var is declared, each
	/// surface category only plants the listed shapes; an absent or empty
	/// whitelist plants nothing for that category. Matching is
	/// case-insensitive and accepts the shape name with or without the
	/// ".veget" suffix.
	/// The whitelist category is selected water-state first: a submerged
	/// facet (flat OR steep) uses VegetUnderWater, a dry steep facet
	/// VegetFalaise, a dry flat facet VegetAboveWater - so a submerged cliff
	/// plants underwater species even though its desc resolved through the
	/// falaise (side-texture) lists.
	// @{
	bool hasVegetSpeciesFilters() const { return m_hasVegetSpeciesFilters; }
	const std::vector<std::string>& getVegetSpeciesFilter(EVegetSurfaceCategory category) const;
	bool allowsVegetSpecies(EVegetSurfaceCategory category, const std::string& shapeName) const;
	// @}

	/// \name Unified microvegetation placement rules (`Veget` cfg list).
	/// When `Veget` is declared it supersedes the legacy Veget* whitelists
	/// (the legacy vars are ignored; a warning is logged when both forms are
	/// present). Shapes without a matching rule plant nothing in unified mode.
	/// Matching uses the same case-insensitive, optional-`.veget` shape key.
	// @{
	bool hasVegetRules() const { return m_hasVegetRules; }
	const std::vector<CVegetRule>& getVegetRules() const { return m_vegetRules; }
	/// First rule matching shapeName (normalized), or nullptr.
	const CVegetRule* findVegetRule(const std::string& shapeName) const;
	// @}

	const CMapgenParams& getMapgenParams() const { return m_mapgenParams; }

	float getMinGroundHeight() const;
	float getMaxGroundHeight() const;

	/// \name Flora lists (D2/D8/D9).
	/// The entries carry the authored parameters; the flat id accessors below
	/// stay available (order preserved) for the existing callers. Water
	/// species are part of the same lists, selected per column by their
	/// `onwater` mode.
	// @{
	const std::vector<CFloraEntry>& getBigFlora() const { return m_bigFlora; }
	const std::vector<CFloraEntry>& getSmallFlora() const { return m_smallFlora; }

	const std::vector<uint32>& getBigFloraSheetIds() const { return m_bigFloraSheetIds; }
	const std::vector<uint32>& getSmallFloraSheetIds() const { return m_smallFloraSheetIds; }

	/// First flora entry carrying this sheet id, or nullptr. Searches big,
	/// then small, then micro-life (client-side per-instance lookup).
	const CFloraEntry* findFloraEntry(uint32 sheetId) const;
	// @}

	/// \name Placement parameters (D2/D8). All optional in the cfg; the
	/// defaults reproduce the pre-plan hardcoded behavior exactly.
	// @{
	/// Species density range of one chunk (voxels per chunk attempt scale).
	void getBigFloraDensityRange(float& minDensity, float& maxDensity) const { minDensity = m_bigFloraDensityMin; maxDensity = m_bigFloraDensityMax; }
	void getSmallFloraDensityRange(float& minDensity, float& maxDensity) const { minDensity = m_smallFloraDensityMin; maxDensity = m_smallFloraDensityMax; }
	/// Per-instance scale range (client-side deterministic hash, D4).
	float getFloraScaleMin() const { return m_floraScaleMin; }
	float getFloraScaleMax() const { return m_floraScaleMax; }
	/// Water-flora depth gate in voxels of water above the bed
	/// (waterLevelVoxel - soilSurfaceZ); defaults 1..INT_MAX = every flooded
	/// column (D8).
	sint32 getWaterFloraDepthMin() const { return m_waterFloraDepthMin; }
	sint32 getWaterFloraDepthMax() const { return m_waterFloraDepthMax; }
	/// Ambient micro-life FX sources (D6/P5): plant sheets whose
	/// current-season CSeasonFXSheet is handed to the stock CTimedFXManager.
	/// Empty list = no micro-life in this biome (pre-plan behavior).
	const std::vector<CFloraEntry>& getMicroLife() const { return m_microLife; }
	const std::vector<uint32>& getMicroLifeSheetIds() const { return m_microLifeSheetIds; }
	/// Noise-gate threshold: a sector candidate spawns only when its uniform
	/// noise exceeds this (stock CMicroLifeManager semantics, 0..1).
	float getMicroLifeThreshold() const { return m_microLifeThreshold; }
	/// Test/iteration hook: overrides the parsed density ranges (unit tests
	/// pin an exact candidate count; production values come from the cfg).
	void setFloraDensityRanges(float bigMin, float bigMax, float smallMin, float smallMax)
	{
		m_bigFloraDensityMin = bigMin;
		m_bigFloraDensityMax = bigMax;
		m_smallFloraDensityMin = smallMin;
		m_smallFloraDensityMax = smallMax;
	}
	// @}

private:
	NLMISC::CConfigFile m_config;

	std::string m_name;
	uint m_id;
	std::string m_defaultSoilName;
	uint m_defaultSoilId;
	uint m_defaultMudId;

	std::string m_vegetBankFile;
	std::string m_vegetAtlasName;
	sint m_vegetAtlasQuarter = -1;
	bool m_hasVegetSpeciesFilters = false;
	std::vector<std::string> m_vegetAboveWater;
	std::vector<std::string> m_vegetUnderWater;
	std::vector<std::string> m_vegetFalaise;
	bool m_hasVegetRules = false;
	std::vector<CVegetRule> m_vegetRules;

	CMapgenParams m_mapgenParams;

	/// Parses one flora list var into entries + the derived flat id vector.
	void parseFloraList(const char* varName, std::vector<CFloraEntry>& entries, std::vector<uint32>& sheetIds);
	/// Parses the unified `Veget` rule list into m_vegetRules.
	void parseVegetRuleList(NLMISC::CConfigFile::CVar& var);

	std::vector<CFloraEntry> m_bigFlora;
	std::vector<CFloraEntry> m_smallFlora;
	std::vector<CFloraEntry> m_microLife;
	std::vector<uint32> m_bigFloraSheetIds;
	std::vector<uint32> m_smallFloraSheetIds;
	std::vector<uint32> m_microLifeSheetIds;

	float m_bigFloraDensityMin = 0.f;
	float m_bigFloraDensityMax = 5.f;
	float m_smallFloraDensityMin = 5.f;
	float m_smallFloraDensityMax = 20.f;
	float m_floraScaleMin = 1.f;
	float m_floraScaleMax = 1.f;
	sint32 m_waterFloraDepthMin = 1;
	sint32 m_waterFloraDepthMax = 0x7FFFFFFF;
	float m_microLifeThreshold = 0.5f;
};

#endif
