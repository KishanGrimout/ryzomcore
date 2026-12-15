# DYNWORLD_FLORA_PARAMS_PLAN — data-driven flora placement from the legacy `.flora` semantics

> Plan doc. Feasibility + phases for reusing the legacy flora sheet data
> (`flora.packed_sheets` / `.flora` Georges forms) in dynworld flora placement,
> plus two related additions: flora orientation (GitHub issue #9, folded into
> D4/P2) and stock-style micro-life ambient FX (D6/P5). Size-aware placement
> (D7/P6) is optional.
> Depends on: `docs/DynFlora.md` (plant sheet asset chain, env cfg flora lists,
> chunk-cache coupling), `docs/DynMicroVegetation.md` (grass microvegetation
> pipeline and sector-block lifecycle; untouched by P0–P4), `docs/DynWater.md`
> (flooded-column rule, water level).

## 0. Findings — where the data actually lives

### 0.1 How `flora.packed_sheets` is read

- Loaded by the stock client sheet manager: `CSheetManager::loadAllSheet` with
  extension `"flora"` → each sheet becomes a `CFloraSheet` (`CEntitySheet::FLORA`)
  (`ryzom/client/src/sheet_manager.cpp:237` source-form path, `:310` packed path).
- The binary file is the standard packed-sheets format from
  `nel/georges/load_form.h`: `PKSH` magic, version 5, then a **dependency block**
  listing the Georges `.dfn`/`.typ` files the sheet definition references, then
  one serialized entry per sheet. (Mechanism documented on the wiki:
  https://wiki.ryzom.dev/nel/georges/packed_sheets — `loadForm`, `CSheetId` map,
  version-gated rebuild.)
- The **readable text `floradensity`, `plantscalemax`, `plantscalemin`,
  `randomseed`** seen in the file is that dependency header: the names of the
  `.typ` files referenced by `leveldesign/DFN/world/flora.dfn`. They are
  **type-file names, not stored values**.
- What an entry actually serializes (`CFloraSheet::serial`,
  `ryzom/client/src/client_sheets/flora_sheet.cpp`):
  `Plants[]` = { plant sheet name (`File name`), cumulated weight
  (`MicroLifeWeight`) }, then `MicroLifeThreshold`, then the total weight.
  **No density, no scale, no seed is packed.**

### 0.2 The real values are in the source `.flora` forms

- 172 forms at `leveldesign/game_elem/plant/flora_template/<ecosystem>/*.flora`,
  defined by `flora.dfn` (`Include_patats`, `Exclude_patats`, `Plants`,
  `Jitter_Pos`, `Scale_Min`, `Scale_Max`, `Put_On_Water`, `Water_Height`,
  `Random_Seed`, `MicroLifeThreshold`); each `Plants[]` entry is
  `_plant_instance.dfn` = { `File name`, `Density`, `Falloff`,
  `MicroLifeWeight` }.
- `floradensity.typ` is an enum with numeric values: VeryDense 0.6, Dense 0.3,
  Normal 0.1, Rare 0.05, VeryRare 0.01, FX 0.0001.
- 166 of the 172 forms set `Density`; only 22 set `MicroLifeWeight` (default 1
  from the dfn ⇒ stock micro-life weighting is near-uniform for most sheets).
- Scale values are per-form, e.g. `Scale_Min 0.5 / Scale_Max 1.2`
  (`de_palmtree.flora`).

### 0.3 Who consumes it (stock)

- **Client, live**: `CMicroLifeManager` (`ryzom/client/src/micro_life_manager.cpp`)
  uses the `CFloraSheet` only for **micro-vegetation** on the stock landscape:
  micro-life prim zones → weighted plant pick (`getPlantInfoFromWeightedIndex`)
  → NeL vegetable system. `MicroLifeThreshold` gates per-tile micro-life.
- **Offline only**: the full param set (`Density`, `Falloff`, `Scale_Min/Max`,
  `Jitter_Pos`, `Random_Seed`, `Put_On_Water`, `Water_Height`, patat lists) is
  read by the world-editor export (`ryzom/tools/leveldesign/export/formFlora.cpp`)
  for the old patat-zone plant placement pipeline. The live client never uses
  these fields.
- Conclusion: there is no live stock consumer of density/scale/seed to reuse as
  runtime code — the **logic and value ranges** are what is reusable, not a
  runtime loader.

### 0.4 Current dynworld flora placement (what this plan changes)

- Which plants: `BigFlora` / `SmallFlora` / `WaterFlora` **flat lists of curated
  plant sheet ids** in `code/ryzom/common/data_leveldesign/dynworld/environments/*.cfg`,
  parsed by `CEnvironmentDefinition` (common code). These lists are the result of
  the 2026-12-13 asset audit (`docs/DynFlora.md` §4) — every id resolves to a
  shipped shape.
- How many: `CMapGen::generateTrees` (`mapgen.cpp:755+`) draws a per-chunk
  density from **hardcoded** noise ranges (`g_minFloraDensityMax` etc., split
  big/small) and picks a species **uniformly** from the list.
- How drawn: one `Voxel::Object` voxel carrying only the sheet id; the client
  (`dyn_instance_group_user.cpp:181`) instantiates it at fixed scale (1,1,1),
  rooted via `getGroundHeight` (`docs/DynFlora.md` §6).
- Identical placement on all clients (chunk cache determinism, `docs/DynFlora.md`
  §4 chunk-cache note: changing generation output requires a
  `CMapCacheManagerImpl::s_ChunkSaveVersion` bump).

### 0.5 Why NOT consume the `.flora` forms/lists directly

- The `.flora` plant lists are **not curated** for dynworld: they reference
  `.plant` ids proven absent (`fo_s3_tree`, the jungle/lakes broken ids of
  `docs/DynFlora.md` §4), include FX plants (bugs, colibris, treefalls), and are
  organized per old patat zone (`Include_patats`) which has no dynworld
  equivalent.
- Of the remaining flora-level fields, `Put_On_Water`/`Water_Height` were
  offline patat-placement flags (place plants on/in water at a given height,
  consumed only by the world editor + export tool) — in dynworld the water
  case is already owned by the flooded-column rule and the `WaterFlora` list
  (`docs/DynWater.md`), so they are not ported either.
- `CFloraSheet` lives in `ryzom/client/src/client_sheets` and depends on the
  client sheet manager; `CMapGen` is common (`game_share/dynworld`) code. Reading
  the packed file or forms inside mapgen would invert the dependency layer and
  drag Georges/client code into generation. The packed file also does not even
  carry the interesting fields (§0.1).
- Verdict: **feasible and worthwhile to port the semantics, not the data path.**
  Keep the curated env-cfg id lists as the source of truth for *which* plants;
  adopt the `.flora` *parameters* (per-species density weighting, per-biome
  density, scale range, jitter, seed) as new dynworld-owned data.

## 1. Decisions

- **D1 — Curated lists stay the source of truth.** Env cfg `BigFlora` /
  `SmallFlora` / `WaterFlora` id lists keep defining *which* plants exist per
  biome. `.flora` species lists are not imported wholesale (§0.5).
- **D2 — Parameters live in the environment cfgs**, parsed by
  `CEnvironmentDefinition` (same dynworld-owned common-code file mapgen and the
  client both already read). No new data format, no packed-file parsing, no
  client→common dependency. The cfg syntax gains optional, backward-compatible
  entries (missing ⇒ current behavior, exact values unchanged):
  - per-species weight: `BigFlora = { 9008 w=0.1, 9520 w=0.6, ... }` (weight
    scale mirrors `floradensity.typ` 0.0001–0.6; default 1 = current uniform
    pick — must normalize so existing cfgs behave identically until edited);
  - per-biome density: `BigFloraDensity = { Min=0, Max=5 }` and
    `SmallFloraDensity = { Min=5, Max=20 }` (defaults = the current hardcoded
    `g_min/maxFloraDensityMax` values);
  - per-species (or per-biome fallback) scale: `ScaleMin`/`ScaleMax` defaults
    1.0/1.0 (current behavior), informed by the `.flora` ranges (0.5–1.5);
  - optional `FloraRandomSeed` (default 0 = current region-derived seed).
- **D3 — Weighted pick replaces the uniform pick** in `CMapGen::generateTrees`,
  via a cumulative-weight table built once per environment at
  `CEnvironmentDefinition::initialize` (same pattern as
  `CFloraSheet::getPlantInfoFromWeightedIndex`). One `PseudoRandom` draw per
  plant as today, so RNG call count per chunk is unchanged.
- **D4 — Per-instance transform is computed client-side, not stored; no jitter.**
  (GitHub issue #9 for orientation.) The
  `Voxel::Object` payload stays a bare sheet id and the chunk format does not
  change. At instantiation (`CDynInstanceGroupUser::init`) the client derives
  deterministic per-instance values from one hash of
  `(voxelX,voxelY,voxelZ,sheetId)`:
  - scale `lerp(ScaleMin, ScaleMax, h1)`;
  - yaw rotation (issue #9): a uniform angle `h2 * 360°`, possibly restricted
    to the 4/8 axis-aligned steps if the shapes' collision or texture layout
    demands it.
  All clients compute identical values from the same voxel data — same
  determinism rule as `docs/DynMicroVegetation.md` placement (the issue's
  alternative of storing orientation bits in the voxel is rejected here for the
  same reason as scale: it would change the chunk format for purely visual
  data). Plants stay at their **exact voxel
  position**: the legacy `.flora` `Jitter_Pos` random offset is deliberately
  not ported (it would move plants off the voxel grid and away from the
  `getGroundHeight` rooting of `docs/DynFlora.md` §6); scale and rotation only
  transform the instance around its base and do not change its position.
- **D5 — `.flora` forms are reference material, not runtime input.** Their
  density/scale values are used only as authoring guidance when filling the cfg
  blocks (and by a one-off audit script, §2 P3). If literal `.flora` import is
  ever wanted, it becomes an offline converter emitting env-cfg blocks — never a
  runtime parse.
- **D6 — Micro-life is ambient FX, ported as its own dynworld feature.** Stock
  "micro-life" is **not** the grass micro-vegetation: `CMicroLifeManager`
  (`ryzom/client/src/micro_life_manager.h` class doc) spawns **timed ambient
  FX** (insects, fireflies, …) on stock-landscape tiles inside `micro_life`
  prim zones. Per tile: a noise value vs. the flora sheet's
  `MicroLifeThreshold` gates spawning; a weighted pick over the sheet's
  `Plants[]` (by `MicroLifeWeight`) selects a **plant sheet whose *season FX*
  block** (`CSeasonFXSheet`: `FXName`, cycle duration, day-hour window, scale,
  `AlignOnWater`, `ZOffset`, slope-angle filter against the tile normal) is
  then handed to the stock `CTimedFXManager`. Dynworld port (client-visual
  only, no protocol): a dynworld-owned ambient-FX manager reusing the stock
  `CTimedFXManager` unchanged — zones come from the environment cfgs (a new
  optional `MicroLife` plant-id list + threshold per biome, same D2 pattern)
  instead of prim polygons, tile lifecycle follows the dyn sector-block
  lifecycle (`docs/DynMicroVegetation.md` band/block model), positions are
  deterministic per sector (noise + hash, like microveg placements) and rooted
  with `getGroundHeight` (water alignment via the dyn water level,
  `docs/DynWater.md`).
- **D7 — Size-aware placement is optional, authored, generation-time.** The
  client `CPlantSheet` serializes no physical size (only `MaxDist`/
  `CoarseMeshDist` LOD distances), but the **source `.plant` forms do**:
  `_plant_3d_info.dfn` has `Bounding Radius` and `Collision Radius` (e.g.
  `fy_s2_palmtree_a.plant`: bounding 3.4 m, collision 1.1 m) — the same values
  the world editor consumes (`generate_primitive.cpp`) for the old patat
  placement. So the calibration data is already authored: a one-off script
  parses the source `.plant` XML (`3D.Bounding Radius`) and proposes the
  per-species `FootprintRadius` (voxels) for the env cfg — no shape-AABB
  extraction needed (it stays the fallback for plants whose form lacks the
  value). `CMapGen::generateTrees`
  then rejects a candidate column whose footprint (sampled in
  `m_softFloorZMap`) drops more than a tolerance or is missing ground —
  preventing big trees rooted at a cliff lip with their crown over void.
  Kept as an **optional** phase (P6) behind the core P0–P2 work.
- **D8 — Water flora placement mode, on the single shared water level.**
  Legacy semantics (found in `export.cpp:1741`, the only live consumer):
  `Put_On_Water` = when the ground under a candidate is **below** the water
  surface, lift the plant base **up to the surface** (floating plants — lily
  pads, reeds); `Water_Height` is **not an offset**, it is the **absolute
  world Z of that continent's water surface**, used as the clamp height:
  `if (pos.z < WaterHeight) pos.z = WaterHeight;`. Dynworld port:
  - the surface height is never re-authored — it is `DynWater::planeWorldZ()`,
    the single shared level also used by the fill pass, the water renderer and
    the swim query, so level changes move water and flora together;
  - new env-cfg flora-list entry syntax: each species in a flora list gains
    optional per-entry attributes (`id w=<weight>, id onwater=<mode>`), parsed
    by `CEnvironmentDefinition` alongside the bare-id form (bare id = all
    defaults). Water flora uses `onwater=surface|bed` — **per species**, since
    the shipped lists mix floaters (`nenufly`) and rooted plants (`aquabole`):
    **surface** roots the instance at the water plane, **bed** keeps today's
    bed rooting. Default = the biome-level `WaterFloraPutOnWater` (below), so
    the legacy per-flora-sheet behavior (whole sheet one mode) remains
    available and bare lists behave as today. Client side,
    `CDynInstanceGroupUser::init` roots each instance according to its
    species' mode: **surface** instances at `DynWater::planeWorldZ()` instead
    of `getGroundHeight` (the
    `Voxel::Object` voxel stays a bare sheet id — no chunk-format change; the
    voxel is written at the bed cell as today, and since `generateTrees` runs
    before `generateWater` and the fill pass skips non-Air cells, water
    surrounds the object voxel);
  - biome-level default: optional env-cfg bool `WaterFloraPutOnWater`
    (default **false** = today's bed rooting) — the fallback used by species
    without an explicit `onwater` attribute (this mirrors the legacy per-sheet
    flag, which the per-species attribute supersedes);
  - optional companion `WaterFloraDepth = { Min, Max }` (voxels of water above
    the bed, `waterLevelVoxel - soilSurfaceZ`), applying in **both** modes:
    `Min` keeps 1-voxel shore columns plantless (in surface mode a beached
    floating plant looks wrong); `Max` skips deep, barely visible beds.
    Defaults (`Min = 1`, `Max` unlimited) reproduce today's behavior exactly;
    non-default values regenerate cached chunks (same rule as P1/P4);
  - optional refinement, only if needed after visual validation:
    `WaterFloraSurfaceOffset` (voxels below the plane) to submerge the base
    slightly — the legacy data had no such offset.
- **D9 — Widen the curated lists from the `.flora` sheets' plant references.**
  The env cfg lists are hand-curated and narrower than what the shipped data
  offers. The 172 `.flora` source sheets (`leveldesign/game_elem/plant/
  flora_template/<ecosystem>/*.flora`, one dir per dynworld biome) reference
  plants the original designers grouped per ecosystem; many of those species
  are in no dynworld cfg today. Widening is data-driven and validated:
  1. **Harvest candidates**: the `Plants[].File name` of every `.flora` sheet
     of the matching ecosystem (the names are also in `flora.packed_sheets`
     entries, §0.1); exclude `Density = FX` plants (bugs, treefalls, …, §0.2).
  2. **Resolve each candidate** through the full chain with the audit method
     (`docs/DynFlora.md` §5): id in `sheet_id.bin` → `.plant` sheet in
     `plant.packed_sheets` → shape → texture stems; only fully resolving
     species are proposable (this is the same curation bar as §4 — a broken
     reference plants an empty spot, §1).
  3. **Propose per biome** (e.g. desert candidates from `desert/*.flora`),
     human-reviewed, then added to the cfg lists — optionally already with
     weights (`w=`) reflecting the source `Density` values.
  A second, optional sweep can widen further: the whole shipped
  `plant.packed_sheets` set (415 sheets) filtered the same way, for plants no
  `.flora` sheet references. Any accepted list change alters generation output
  ⇒ `s_ChunkSaveVersion` bump per the P1 cache rule. No asset work: plants
  that do not resolve are skipped, not fixed (the §4 removals stay removed).

## 2. Phases

- **P0 — Data + parse** (common, dynworld-owned):
  `environment_definition.{h,cpp}` parses the optional vars (nested-try pattern
  like `WaterFlora`, so a missing var never aborts the rest of the parse —
  see the mandatory-var trap in `docs/DynFlora.md` §1); per-list cumulative
  weight tables; getters. Defaults reproduce today's behavior exactly.
- **P1 — mapgen weighted pick + biome density** (`mapgen.cpp`): replace uniform
  index with weighted index (D3); read density range from the environment def
  instead of the `g_*` globals; apply the water-flora depth gate
  (`WaterFloraDepth`) and the per-species / biome-level placement mode
  (`onwater` attribute, `WaterFloraPutOnWater` fallback) to the water-flora
  branch (D8 — keep reading the level from `DynWater::WaterLevelVoxel`,
  never a flora-local value). **Cache rule (verified in
  `map_cache_manager.cpp`):** the chunk cache validates only via
  `s_ChunkSaveVersion` — no generation-param hash — so **every shipped-cfg
  change that alters placement output requires a version bump** to trash
  stale caches (precedent: bumps 2→3 in `docs/DynFlora.md` §4). Alternative
  if bumps become frequent: add a hash of the generation-relevant cfg values
  to `SectorMetadata` (dynworld-owned, optional). Iteration aid: the env var
  `DYNWORLD_NO_CHUNK_CACHE=1` disables the chunk disk cache entirely (no
  reads, no writes) so generation changes take effect without any bump.
- **P2 — Client per-instance transform** (`dyn_instance_group_user.cpp`):
  deterministic scale + yaw rotation (issue #9, D4, exact voxel position kept),
  plus the per-species water rooting: `onwater=surface` species root at
  `DynWater::planeWorldZ()`, the others at `getGroundHeight` as today (D8).
  Values are
  looked up through `CMaterialLibrary::instance().getEnvironmentDef(biome)`;
  the biome of an object voxel must be recoverable client-side (confirm during
  P2 — the object voxel itself does not carry the biome; if the column biome is
  not derivable, fall back to a global default scale range rather than guessing).
- **P3 — Validation + audit**: extend the `dyn_*`/`dyn_water`-style debug
  command family with a flora-param dump (per biome: density range, weighted
  table, scale range); one-off script comparing proposed cfg weights against the
  172 `.flora` forms' `Density`/`Scale` values (same method as
  `docs/DynFlora.md` §5); engine validation per `docs/TestEnvironmentNotes.md`.
- **P4 — Authoring pass** (optional, data-only): fill real weights/scales per
  biome from the audit; each cfg edit regenerates affected chunks (cache-trash
  line `Trashed data for chunk %u` is the expected signature).
  **DONE 2026-12-14** (`pipeline/client_dev/flora_widening/generate_cfg_edits.py`):
  every desert/forest/jungle/lakes flora entry carries `w=` derived from the
  max numeric source density across its ecosystem's forms (FX forms excluded,
  legacy default `Normal` = 0.1 when a plant appears in no numeric form —
  `floradensity.typ` truth: VeryDense 0.6 / Dense 0.3 / Normal 0.1 / Rare
  0.05 / VeryRare 0.01 / FX 0.0001, weight = density x1024 floored at 1);
  per-biome `FloraScaleMin/Max` from the forms' Scale_Min/Scale_Max (desert
  0.5–1.5, forest 0.25–2.5, jungle 0.5–1.5, lakes 0.5–3.6). `s_ChunkSaveVersion`
  bumped 3→4. prime_roots untouched (no source forms). Follow-up 2026-12-15:
  `pickFloraEntry`'s weighted roll capped at `PseudoRandom::next()`'s 15-bit
  range, so forest/jungle always picked their first entry; fixed by mapping
  the single draw across `totalWeight`, cache version bumped 4→5
  (`docs/DynFlora.md` §9; test `GenerateTreesWeightedPickSpansLargeWeights`).
- **P4b — Per-species scale override** (data + client): the P4 per-biome
  envelope was an artifact of aggregating every form of the biome; legacy
  `Scale_Min/Scale_Max` is **per `.flora` form**, and only a few big-tree
  forms exceed 1.5 (forest `fo_type_01_h` birch 0.5–2.5, `fo_type_03_l`
  spiketree 1.5–2.0, lacustre `tr_sailtree` 2.0–3.6). Applying the biome
  envelope to every plant over-scaled the small ones. **DONE 2026-12-14**
  (`pipeline/client_dev/flora_widening/harvest_plant_scales.py`): each flora
  entry now carries `smin=/smax=` = envelope (min/max) of the legacy forms
  that reference its plant, overriding the biome `FloraScaleMin/Max` at
  instance-build time in `CDynInstanceGroupUser::init` (0/0 = unset → biome
  fallback). Applied client-side from cfg + already-generated voxel data, so
  **no `s_ChunkSaveVersion` bump**: weights are the generation-side inputs,
  scale is not baked into chunk voxels. Parse pinned by
  `ShippedEnvironmentCfgsParseWithFloraData` (birch 11312, sailtree 33328,
  kelp 28720) and `FloraScaleAttrsAreParsed`; full dynworld test set green;
  client Release builds clean.
- **P5 — Micro-life ambient FX** (client, dynworld-owned, D6): env cfg
  `MicroLife` list + threshold per biome; a `CDynMicroLifeManager` following
  the microveg sector-block lifecycle, feeding the stock `CTimedFXManager`
  (unchanged) with the picked plant sheet's current-season `CSeasonFXSheet`;
  deterministic spawn positions per sector rooted on the dyn ground (water
  alignment via `docs/DynWater.md` level). Debug command: dump/spawn state per
  biome. This phase is independent of P1/P2 and can run in parallel.
  **DONE 2026-12-14** (knowledge in `docs/DynFlora.md` §7):
  `DYNWORLD::CDynMicroLifeManager` (`ryzom/client/src/dynworld/
  dyn_micro_life_manager.{h,cpp}`) hooked on the sector scene lifecycle in
  `dyn_landscapeig_manager.cpp` (`loadZoneIG` → onSectorEnter,
  `unloadZoneIG` → onSectorLeave); per-sector deterministic spawn lattice
  (hash of sector id + cell, coherent value-noise gate vs the env
  `MicroLifeThreshold`, default 0.5), weighted pick from the env `MicroLife`
  list, season FX from the plant sheet, flooded columns only spawn
  `AlignOnWater` FX at `DynWater::planeWorldZ()`; stock main loop already
  drives `CTimedFXManager`, zero stock-file edits. Candidate lists per biome
  harvested from the legacy FX-density `.flora` plants by
  `pipeline/client_dev/flora_widening/harvest_microlife.py` (verifies each id
  against `plant.packed_sheets` and drops the two sheets with empty season
  FX): desert 20, forest 38, jungle 27, lakes 11 (prime_roots: none, no
  source forms), all `w=1` (stock default). Follow-up 2026-12-15: forest
  list curated to 32 active entries (geyser + goo sub-biome forms excluded;
  commented out in the cfg). Cfg gotcha: `MicroLife` entries
  carry attributes so every entry must be QUOTED — a bare-id list with `w=`
  attributes is a hard cfg parse error killing the whole file (NeL list
  typing rule, `docs/DynFlora.md` §1). Parse pinned by
  `ShippedEnvironmentCfgsParseWithFloraData`; full dynworld test set green;
  client Release builds clean.
- **P6 — Size-aware placement** (**optional**, D7): per-species
  `FootprintRadius` in the env cfgs, calibrated by an offline script that reads
  the source `.plant` forms' `3D.Bounding Radius` (shape AABBs as fallback);
  footprint ground check in
  `CMapGen::generateTrees` using `m_softFloorZMap` samples around the
  candidate column. Radius 0 (default) = current behavior. Any change to
  shipped placement output here regenerates cached chunks (expected
  signature: `Trashed data for chunk %u`).
  **DONE 2026-12-15** (knowledge in `docs/DynFlora.md` §10):
  `pipeline/client_dev/flora_widening/harvest_plant_footprints.py` wrote
  `footprint=` on every shipped Big/Small/Water-flora entry (initial values
  desert 22 `0.8..22` voxels, forest 18 `1.6..20`, jungle 13 `1.6..30`,
  lakes 32 `1..44`, prime_roots 26 `0.8..30`; all resolved, no fallback;
  later halved in the follow-ups below). Mapgen
  `isFloraFootprintValid` samples 8 ring points bilinearly in
  `m_softFloorZMap` at `FootprintRadius`, rejecting differences above the
  legacy 0.8 m = 1.6 voxel tolerance or missing (non-finite) ground;
  out-of-border corners use `computeSoftFloorZFromNoise` (same terrain
  formula as `cacheTerrainLevel`) instead of rejecting/clamping. Radius 0
  keeps pre-P6 behavior and RNG draws are unchanged. `s_ChunkSaveVersion`
  bumped 5→6. Tests: `FloraFootprintCheckHonorsSlopeToleranceAndMissingGround`,
  `GenerateTreesRejectsSlopedFootprints`, `FloraFootprintAttrsAreParsed`,
  shipped cfg pins; affected dynworld tests green (water 14, env-definition
  10, mapgen/cache/sector/collision/voxel suites green).
  **Follow-up remarks 2026-12-15 (review):**
  - **DONE 2026-12-15** - Water surface plants (`onwater=surface`): check
    their footprint at water level 0 (the shared
    `DynWater::WaterLevelVoxel` plane) instead of the lake bed - do not
    consider slope below 0, since floating plants are not rooted in the
    submerged terrain. `isFloraFootprintValid` gained an
    `onWaterSurface` flag: samples are clamped to the water level, terrain
    rising above the plane is still checked against the 1.6-voxel
    tolerance, missing ground still rejects. Wired in `generateTrees` as
    `flooded && floraEntry->OnWaterSurface`. `s_ChunkSaveVersion` bumped
    6→7 (changes which water plants are planted); tests
    `FloraFootprintCheckHonorsSlopeToleranceAndMissingGround` (surface
    assertions) and `GenerateTreesSurfaceWaterFootprintIgnoresBedSlope`.
    Knowledge in `docs/DynFlora.md` §10.
  - **DONE 2026-12-15** - Shipped `footprint=` radii halved (Bounding Radius
    covers the whole plant volume/canopy, not just the ground footprint), then
    rounded; script formula updated (`radius_m * 0.5 * 2 voxels/m`). Ranges
    now desert `0.4..11`, forest `0.8..10`, jungle `0.8..15`, lakes `0.5..22`
    (29 merged entries), prime_roots `0.4..15`.
  - **DONE 2026-12-15** - Small footprints skip the ring check: radii below
    1 voxel (`kFloraFootprintMinRadius`) return true immediately, avoiding
    useless map samples for sub-voxel circles (0 remains fully disabled).
  - **DONE 2026-12-15** - Tree generation ring samples reduced from 8 to 4
    cardinal samples (`kFloraFootprintSampleCount = 4`).
  - **DONE 2026-12-15** - `WaterFlora` merged into the unified
    `BigFlora`/`SmallFlora` lists (list, members, getters and
    `WaterFloraPutOnWater` removed); all flora entries carry tri-state
    `onwater=no|surface|bed` with default `no` (`EFloraWaterMode`,
    `isWater()`, `matchesColumn()`, `rootsOnWaterSurface()`). Dry columns
    pick only `no`, flooded columns only `surface`/`bed`; `WaterFloraDepth`
    applies to both big and small flooded loops. Lakes' 15 former water
    entries appended to `BigFlora` with explicit modes (4 surface, 11 bed).
  - **DONE 2026-12-15** - `MicroLife` entries carry the same
    `onwater=no|surface|bed` (default `no`): column flooding filters eligible
    entries; `surface` spawns at `DynWater::planeWorldZ() + ZOffset`,
    `bed`/`no` at ground + `ZOffset`; FX-sheet `AlignOnWater` no longer drives
    placement. Shipped annotations: desert 4 surface + 1 bed (fishes),
    forest 2 surface, jungle 1 surface, lakes 3 surface + 2 bed (fishes).
  - **DONE 2026-12-15** - Per-species footprint radius also prevents plants
    being placed too close: chunk-local `placedFlora` list, rejects a
    candidate when its footprint strictly overlaps an already planted
    big/small entry (`dx^2 + dy^2 < (rCand + rOther)^2`), across both lists.
  - All follow-ups together bumped `s_ChunkSaveVersion` 7→8. Tests updated
    and extended: water suite 16 green (unified modes, small-flora water
    filter, sub-voxel skip, spacing), environment-definition suite 10 green
    (dry default, tri-state parse, merged lakes, halved pins, MicroLife
    modes); client Release builds clean. Knowledge consolidated in
    `docs/DynFlora.md` §10 and §7, `docs/DynWater.md`.
- **P7 — Flora list widening** (data only, D9): harvest the `.flora` plants
  per ecosystem, resolve them through the audit chain, propose the survivors
  per biome with source-`Density`-derived weights, review and ship the
  accepted ones into the env cfgs; bump `s_ChunkSaveVersion`; validate in
  engine (`Sheet Id … unknown` warnings must stay absent, chunks regenerate
  once with the richer lists). Independent of P1/P2 — can start anytime; the
  audit tooling of P3 reuses its scripts.
  **DONE 2026-12-14** (`pipeline/client_dev/flora_widening/harvest_flora_proposal.py`,
  review table in `proposal.md` next to it): 147 source forms → 19 new
  plantable survivors + 98 FX micro-life candidates (P5) + the rest unresolved
  (no shape/plant sheet). Shipped after user review: forest +2 bamboos
  (`Ju_S1_bamboo` w=51, `Ju_S3_bamboo` w=10, cross-listed from
  `fo_type_02_f.flora`), lakes +9 (`tr_s3_aquabole_a`, `tr_s3_nenufly_b`,
  4x `tr_s3_trumpet_*` in WaterFlora; 3x `tr_s3_flower_*` in SmallFlora; all
  w=1). Legacy `Put_On_Water=true` forms → `onwater=surface` on 4 lakes
  floaters (kelp a/b, champiflot, sailtree); all other water species root on
  the bed (wigweed was changed from surface to bed on 2026-12-15). Desert: the 6 burned trees were NOT planted — they stay in
  the dormant `BurnedFlora` desert.cfg list for a future burned-zone
  generation (with burned ground). Jungle: nothing to add (everything already
  shipped). Registry gotcha: the id mapping MUST use the legacy
  `ryzomcore-data/leveldesign/Game_elem/sheet_id.bin` (fy_s1_baobab_a = 48);
  the newer `pipeline/shard/data_leveldesign` regeneration uses a different
  numbering that does NOT match the shipped cfg ids.

## 3. Acceptance criteria

1. With unmodified env cfgs, generated chunks are byte-identical to before
   (no `s_ChunkSaveVersion` bump needed, no placement shift).
2. After setting distinct weights, per-species counts in a generated region
   match the weights (measured via the P3 dump command over ≥ 100 plants).
3. Scale variation is visible, bounded by `ScaleMin`/`ScaleMax`; plant yaw
   varies per instance (issue #9) and is identical across two clients on the
   same chunk data (same seed, same hash); every plant stays at its exact voxel
   x/y.
4. No change outside dynworld-owned files (`game_share/dynworld/*`,
   `ryzom/client/src/dynworld/*`, env cfgs, docs) except none — this plan
   requires zero shared-file edits.
5. A missing/typo'd optional var never aborts `CEnvironmentDefinition::initialize`
   (no regression of the §1 mandatory-var trap).
6. With unmodified cfgs, water flora appears on every flooded column, rooted at
   the bed (current behavior). With per-species `onwater` modes set, floaters
   are rooted exactly at `DynWater::planeWorldZ()` while rooted species stay at
   the bed in the same biome, water still surrounds every plant voxel, and
   shore columns shallower than `WaterFloraDepth.Min` (and deeper than `Max`,
   if set) carry none in any mode.

## 4. Risks / notes

- Chunk-cache coupling: any cfg change that alters placement output makes
  clients regenerate cached chunks (expected, one-time, logged per chunk).
- `.flora` `MicroLifeWeight` is set in only 22/172 forms, so stock weighting
  data is mostly unusable as-is; the `Density` enum values are the usable signal.
- FX plants (`.flora` `Density = FX`) must not be imported into placement lists.
- This plan does not touch the microvegetation pipeline
  (`docs/DynMicroVegetation.md`): small-flora *visuals* (grass tufts) keep being
  driven by soil materials + `.smallbank` vegetable descs; `SmallFlora` ids here
  remain voxel-object plants.
