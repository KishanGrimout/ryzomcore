# DYNWORLD_UNDERWATER_FLORA_PLAN

Remove big-flora generation from under the water plane, except in environments
that declare `WaterFlora` (e.g. `environments/lakes.cfg`), where the underwater
candidates plant water flora instead.

**Status: complete (2026-12-13)** — implemented, dynworld suites green, client
relinked, in-engine checklist validated.

Depends on:

- `docs/DynWater.md` — water voxel fill, `getWaterFillRange`, `DynWater::WaterLevelVoxel`, chunk-cache version law.
- `docs/DynMicroVegetation.md` — only to delimit scope: the client-side
  microvegetation (soft-soil) pipeline is NOT touched by this plan.

## Problem

`CMapGen::generateTrees()` (`ryzom/common/src/game_share/dynworld/mapgen/mapgen.cpp:756`)
plants a big-flora `Voxel::Object` at `floor(softFloorZMap) + 1` for every
density candidate, with no knowledge of the water plane. It runs **before**
`generateWater()` in `makeChunk()` (`mapgen.cpp:106` vs `:124`), and
`generateWater` only replaces `Air` cells, so a tree planted on a flooded
column persists as an Object voxel standing on the lakebed — palmtrees and
bamboo at the bottom of lakes and the ocean.

The data for the exception already exists: `environments/lakes.cfg` declares a
`WaterFlora` list (kelp, aquabole, sailtree, wigweed, champiflot), but
`CEnvironmentDefinition` parses only `BigFlora`/`SmallFlora`
(`ryzom/common/src/game_share/dynworld/environment_definition.cpp:46-60`) —
`WaterFlora` is silently ignored today.

## Decisions

- **D1 — one flood predicate.** A candidate column is *flooded* iff
  `getWaterFillRange(soilSurfaceZ, DynWater::WaterLevelVoxel, firstZ, topZ)`
  returns true — exactly the predicate `generateWater` uses
  (`mapgen.h:58`). No second, drifting definition of "under water".
- **D2 — placement rule.** For a flooded candidate column:
  - environment declares `WaterFlora` → the big-flora loop picks from the
    water-flora sheet ids instead of the big-flora ones;
  - environment has no `WaterFlora` → the candidate is skipped (no Object
    voxel).
  Dry columns keep the current BigFlora behavior unchanged.
- **D3 — small flora follows the same skip.** A flooded column also skips the
  small-flora loop (no water-flora substitution: water flora are big plants).
  Shipped `SmallFlora` lists are all empty, so no visible change today; the
  rule simply prevents future underwater grass.
- **D4 — placement position unchanged.** Water flora sits at
  `floor(softFloorZMap) + 1` (the lakebed), like land flora. `generateWater`
  already preserves Object voxels, so no interaction.
- **D5 — determinism / cache.** The flood check slots in next to the existing
  `posZ` range check (a `continue` before the flora-id pick). No RNG-order
  invariant is claimed, but generated content changes, so
  `CMapCacheManagerImpl::s_ChunkSaveVersion` is bumped (1 → 2,
  `map_cache_manager.cpp:80`) so cached chunks holding underwater trees
  regenerate — same law as the water pass (`docs/DynWater.md` § Limits).
- **D6 — footprint.** All changes are dynworld-owned
  (`game_share/dynworld/*`, `environments/*.cfg`, `game_share_test`); no
  shared/stock file is touched. Nothing strippable to track.

## Phases

### P1 — parse `WaterFlora` in `CEnvironmentDefinition`

- `environment_definition.{h,cpp}`: optional `WaterFlora` var →
  `m_waterFloraSheetIds` + `getWaterFloraSheetIds()`; absent var = empty
  (same optional-var pattern as `BigFlora`/`SmallFlora`).
- Unit test in `test_modules/game_share_test/test_dynworld_environment_definition.cpp`
  (independent per-var try/catch, like the `Veget*` vars).

### P2 — underwater placement rule in `generateTrees`

- Small pure helper in `mapgen.h` next to `getWaterFillRange`, e.g.
  `isFloodedColumn(soilSurfaceZ, waterLevel)` (thin wrapper over
  `getWaterFillRange`), so the rule is unit-testable without a volume.
- `generateTrees`: in both loops, after the `posZ` range check and before the
  flora-id pick: if flooded → per D2/D3.
- The sheet-id selection becomes: flooded + WaterFlora ids → pick from them;
  else dry → big/small ids as today.

### P3 — chunk cache version bump

- `s_ChunkSaveVersion` 1 → 2 (D5).

### P4 — validation

- Unit tests (extend `test_dynworld_water.cpp`, which already owns a synthetic
  chunk harness + `CMapGenTestAccess`; add `generateTrees` to the access
  struct):
  - flooded column, lakes-like env (WaterFlora declared) → the planted Object
    voxel carries a water-flora sheet id, never a BigFlora id;
  - flooded column, env without WaterFlora → no Object voxel in the column;
  - dry column → BigFlora behavior unchanged.
- Build + run: `ryzom_gameshare`, `ryzom_dynworld_water_test`,
  `ryzom_dynworld_environment_definition_test` (direct-exe Release convention,
  see `docs/TestEnvironmentNotes.md`), plus client build.
- Doc updates: the flora rule goes into `docs/DynWater.md` (new section after
  "Water voxels"); roadmap entry in `docs/LEGACY_DYNWORLD_INTEGRATION.md`.
- In-engine checklist:
  - lakes (`lacustre` biome): no bamboo/palmtree/lokness/mangrove/nenufly
    underwater; kelp/sailtree/aquabole present on lakebeds;
  - desert oases, forest/jungle ponds: no trees standing in water;
  - shoreline: trees still planted on dry ground right at the coast;
  - old cached chunks regenerate without stale underwater trees (P3).

## Acceptance criteria

1. No `Voxel::Object` voxel with a BigFlora sheet id exists below
   `DynWater::planeWorldZ()` in any generated chunk.
2. In a WaterFlora environment, flooded columns may only carry water-flora
   sheet ids.
3. Environments without `WaterFlora` generate no flora on flooded columns.
4. Chunk cache version bumped; stale cached chunks are discarded.
5. All dynworld test suites green; no shared-file change.

## Progress

- P1 — done: `WaterFlora` parsed into `m_waterFloraSheetIds` /
  `getWaterFloraSheetIds()` (optional var, independent try/catch);
  `test_dynworld_environment_definition.cpp` covers declared and absent.
- P2 — done: `isFloodedColumn()` in `mapgen.h`; `generateTrees` big-flora loop
  picks the water list on flooded columns (or skips) and the small-flora loop
  skips them. Dry columns unchanged.
- P3 — done: `s_ChunkSaveVersion` bumped (final value 3: 2 for this rule, 3 for
  the flora sheet-id audit of the same session, see `docs/DynFlora.md` §4).
- P4 — complete (2026-12-13): all 14 dynworld test exes green in Release
  (`ryzom_dynworld_water_test` 9 tests incl. the three flora cases + the helper,
  `ryzom_dynworld_environment_definition_test` 2 tests, plus the rest of the set);
  `docs/DynWater.md` gained "Flora on flooded columns", the chunk-cache limit note
  and the validation-status update; roadmap entry added. Client relinked and run
  successfully. In-engine checklist validated: lakes biome free of land flora
  under water with water flora on the lakebeds, oases/ponds clear, shoreline
  trees intact, cached chunks regenerated without stale underwater trees.
