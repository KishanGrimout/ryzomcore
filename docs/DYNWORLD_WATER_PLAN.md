# DYNWORLD_WATER_PLAN — water voxels below the water level + separate stock water surface

> **Plan doc** (scaffolding): decisions, phases, acceptance criteria, progress.
> System knowledge produced by this work gets consolidated into a future
> `docs/DynWater.md` system doc once validated (see §7). Knowledge it depends
> on lives in `docs/VoxelTerrainCollision.md` (voxel/liquid blocking semantics,
> `isWaterPosition`, collision fields), `docs/VoxelVolumePaging.md` (chunk
> paging), `docs/DynClientRuntime.md` (client init, `dyn_*` debug commands) and
> `docs/VoxelMessageChain.md` (voxel edits).

## 1. Goal & requirements

Make dyn worlds have water:

1. **Water voxels fill Air voxels at Z = 0 and below.** The filled region is
   the open air above the generated terrain surface, clipped at the water
   level; it must not flood sealed caves (see D1).
2. **The water surface is rendered separately from the terrain mesh** — never
   emitted by the marching-cubes terrain extraction and never part of a
   `CRegionMesh`. Rendering is a two-step roadmap: **step 1** is the world
   ocean as a flat stock `CWaterShape` plane; **step 2** replaces it with a
   dedicated water-surface mesh generated from the water volume, so other
   volumes (lakes, ponds) become possible later (see D4).
3. **Prefer the stock Ryzom water renderer/shader** (`CWaterShape` /
   `CWaterModel`, env map + bump/displace + optional color map) so the water
   keeps the original look instead of a new custom shader.
4. **The player and creatures swim at the water surface.** Entering water is
   allowed; the stock client already floats the entity at `waterHeight` and
   switches to the swim modes, so the water query must return the surface
   height (see D5).
5. Knowledge stays in the docs tree; dynworld footprint rules apply
   (`AGENTS.md` § "Dynworld footprint discipline").

## 2. Scope / non-goals

In scope:

- deterministic mapgen pass producing `Voxel::Liquid` / `LiquidType::Water`
  voxels with **density 0** (non-solid, non-blocking, extractor-invisible);
- terrain-extraction isolation so a Liquid voxel can never become a terrain
  triangle material;
- a stock `CWaterShape` surface at the dyn water level, owned by dynworld
  client code (step 1), with the generated-water-surface-mesh design kept open
  for step 2;
- `CDynGlobalRetriever::isWaterPosition` implemented from the voxel map so the
  stock swim modes and the surface float work;
- debug commands + validation.

Out of scope (explicit non-goals, may become follow-ups):

- dynamic water simulation / re-flooding edited terrain (dug holes below the
  water level stay dry until the chunk is regenerated);
- underwater camera fog, refraction, caustics, swim physics;
- rivers / waterfalls / flowing water / non-flat water surfaces;
- per-environment water levels with stepped lakes;
- the step-2 generated water-surface mesh itself (designed for, implemented
  later — see D4/P6);
- server message changes: generated water is deterministic, so no new
  `SET_VOXEL` traffic is required.

## 3. Key integration facts (verified in source)

| Fact | Where |
|---|---|
| `makeChunk` order: `generateGround` → `generateTrees` → `generateCaves`; the ground voxel copy loop fills `data.m_chunk` cell by cell | `ryzom/common/src/game_share/dynworld/mapgen/mapgen.cpp:94` (`makeChunk`), `:416` (`generateGround`), voxel copy loop `:597-672`, trees `:684`, caves `:112-117` |
| Terrain heights and region coordinates are in **voxel units**; world metres = voxel × `TLoadingSector::VoxelSize` (`1/2`) | `ryzom/common/src/game_share/dynworld/map_sector.h:41`, `:211`; `TLoadingSector` = 64 m / 128 voxels `:216` |
| `m_softFloorZMap` / `m_hardFloorZMap` give the per-column soil / stone surface over the extended region (including the extra border) and stay valid after generation | `mapgen.cpp:461-462`, `:516-522`, `:609-615` |
| `WaterLevel` exists in the mapgen params (default now `0`) and is used by the `Flat` flag; every env cfg is normalized to `0`, and the water pass/query/renderer read the shared `DynWater` constant instead | `mapgen_params.h:56`, `mapgen_params.cpp:45`, `:72-74`; `dyn_water_defs.h`; env cfgs e.g. `data_leveldesign/dynworld/environments/prime_roots.cfg:11` |
| `Voxel` encodes Liquid as a 2-bit subtype + 8-bit density; `getDensity()` returns 0 for Air/Object and the stored byte for Liquid/Raw | `ryzom/common/src/game_share/dynworld/voxel.h:57-72`, `:140-143` |
| `MarchingCubesController::convertToDensity` uses only `getDensity()`, so Liquid with density 0 is empty for extraction | `marching_controller.cpp:20-24` |
| `blendMaterials` picks the voxel with type > `LastNoDensity`; **Liquid (2) qualifies**, so it would let a Liquid neighbour become a triangle material — now filtered (P2) | `marching_controller.cpp:60-67`, `:76-100` |
| Terrain submesh creation reads `Voxel::getMaterialAndBiome()`, which `nlassert`s `type == Raw` | `ryzom/client/src/dynworld/region_mesh.cpp:776`, `:782`, `:796`; assert at `voxel.h:122-126` |
| Movement currently treats Liquid as non-blocking / wading; the ground field uses `getDensity()` (Liquid density 0 = empty) | `ryzom/common/src/game_share/dynworld/map.h:113-119`, `:144-165` |
| Cave carving treats Liquid as passable, but "large cave" branches unconditionally write Air (would punch holes through water if water were generated first) | `mapgen/cavegen.cpp:300-329` (`:323` small caves skip Air/Liquid) |
| The move test (`testCylinderMove`) is horizontal-only (it zeroes delta.z), refuses a destination with no ground, and blocks a ground delta > `g_WalkableGroundDelta`; walls are found by `traceSegment` + `getBlockingTopHeight` | `ryzom/common/src/game_share/dynworld/dyn_global_retriever.cpp:910-1052` |
| `doMove` snaps the resulting z to `getMeanHeight` → `CMapBase::getGroundHeight`; there is no falling path in the current implementation | `dyn_global_retriever.cpp:568-626`, `:530-556` |
| `CMapBase::getGroundHeight` walks the **ground field**; `traceSegment` / `getBlockingTopHeight` walk the **blocking field**; both use the iso threshold | `map.cpp:540-663`, `:336-460`, `:665-701`; `map.h:113-165` |
| `CDynGlobalRetriever::isWaterPosition` is a stub returning `false`; server callers use it (`gpm_service`, `gpm2_service`, `ai_data_service/pacs_scan.cpp`) and so does the client | `dyn_global_retriever.cpp:1206-1210`; `ryzom/server/src/gpm_service/world_position_manager.cpp:2274`; `ryzom/server/src/ai_data_service/pacs_scan.cpp:221`; `ryzom/client/src/character_cl.cpp:6333`, `entity_cl.cpp:1657/2174` |
| `CMapBase::getVoxelAt(TVoxelPos)` / `setVoxelAt` exist and are already used by the retriever | `map.h:107-108`; `dyn_global_retriever.cpp:1064-1080` |
| `CWaterShape` is a flat 2D polygon (`setShape` requires `CPolygon2D`, z = 0 everywhere), textured with env-above/under, two bump (height) maps and an optional color map; serial loads the textures by filename | `nel/include/nel/3d/water_shape.h:141-204`; `nel/src/3d/water_shape.cpp:557-576`, `serial` `:788-870` |
| `CWaterModel` renders in the scene's water pass (`UScene::FilterWater`), uses the shared scene water VB, the stock water VP/PP and the scene `CWaterReflectionManager`; the scene gets surfaces via `setWaterCallback` | `nel/src/3d/water_model.cpp:130-141`, `:955-990`, `:1705`; `nel/include/nel/3d/scene.h:645-674` |
| Dyn client has no water map (`initWaterMap()` commented out) and no `CWaterShape` usage yet | `ryzom/client/src/dynworld/dyn_continent.cpp:478-481`; grep in `ryzom/client/src` finds none |
| Dyn client already queries the water reflection manager (minimap pass gating) | `ryzom/client/src/dynworld/dyn_landscape.cpp:1715-1722` |
| `CScene::createInstance(shapeName)` loads through the scene shape bank and creates the instance | `nel/src/3d/scene.cpp:759-777`; `ryzom/client/src/dynworld/dyn_continent.cpp:106-107` (`extern UScene *Scene`) |
| Stock water assets reachable from the dev sandbox: the mounted legacy data BNPs already ship `CWaterShape` assets and the generic water textures. `newbieland_maps.bnp` holds `WaterEnvmap.dds`, `WaterUnderEnvmap.dds`, `WaterBump.dds`, `WaterDisplace.dds`, `WaterDiffuse.dds` (and marais/day-night variants); the client remaps `.tga` texture lookups to these `.dds` files (`init.cpp`, `CPath::remapExtension("dds","tga")`). Self-contained shapes: `Water_village_nb_01.shape`, `Water_bassin-3.shape` (`lacustre_shapes.bnp`) and `ju_water_marais_01.shape` (`jungle_shapes.bnp`); `Water_Fyros_Oasis_est.shape`/`Fy_brandon_lake.shape` (`desert_shapes.bnp`) reference brandon textures that are not in the mounted BNPs. The install/legacy loose trees also carry `water_fyros_oasis01.shape` + `waterfyrosoasis*.dds`, but they are not on the sandbox `PreDataPath`. | `D:\Programmation\ryzomcore_old\ryzom_core_client\data\{lacustre,jungle,desert,newbieland}_*.bnp` indexes; `ryzom/client/src/init.cpp` remap calls; `pipeline/install/fyros_shapes`, `pipeline/install/desert_maps` |

## 4. Design decisions

### D1 — Water is `Voxel::Liquid` / `LiquidType::Water`, density 0, only in the open column

- Type `Liquid`, subtype `Water`, **density 0**. Density 0 is what keeps the
  marching-cubes level set unchanged (`convertToDensity` = `getDensity()`), keeps
  the ground field empty (`getGroundFieldDensity`) and keeps movement
  non-blocking (`getBlockingFieldDensity`), i.e. the body wades/swims instead of
  climbing an invisible wall; the ground snap still resolves the lakebed, and
  the client draws the body at the water surface when `isWaterPosition` is true
  (D5).
- Fill rule (evaluated per column, chunk-local and deterministic):
  a chunk cell is water when it is **Air**, `z <= DynWater::WaterLevelVoxel`,
  and `z > softFloorZ` (the column's terrain surface). Because the generated
  terrain is a height field before caves, "above the soil surface" is exactly
  the open column; cells below the surface belong to caves and stay dry. This
  also means a submerged column (surface below the level) is filled from the
  surface up to the level, and a column whose surface is above the level gets
  no water at all. The level lives in `dyn_water_defs.h` and is shared by the
  fill pass, the renderer and `isWaterPosition` (see D2).
- The pass runs **after caves** (end of `makeChunk`) so "large cave" carving
  (`cavegen.cpp:300-316`, unconditional Air) cannot punch air pockets into an
  already-filled water column; cave interiors below the surface remain dry by
  the column rule.
- The pass must **not** change `m_isEmpty` / `m_isFull`: water is transparent
  for terrain extraction and sector content state. A water-only chunk must
  still be skipped by the extractor.
- No persistence work: the pass is a pure function of region/params/seed, so
  client and server generate identical water. Player edits are not re-flooded
  (see §2).

### D2 — One dyn water plane, height in voxel units, default 0

- The requirement ("0 Z and below") is a single horizontal plane. The
  authoritative level is the shared constant `DynWater::WaterLevelVoxel = 0`
  in `ryzom/common/src/game_share/dynworld/dyn_water_defs.h`; every dyn
  environment is normalized to `WaterLevel = 0` (currently all cfgs say `1`)
  so the data cannot disagree with the constant. This normalisation is
  confirmed: no per-environment levels (they would create visible steps at
  biome borders). The mapgen `WaterLevel` param remains in use only by the
  `Flat` terrain flag.
- World-space surface height for the renderer =
  `DynWater::planeWorldZ()` = `(WaterLevelVoxel + 0.5) * VoxelSize`. Marching
  cubes places sample `m` at voxel coordinate `m` and the isosurface half a
  voxel above the last solid sample (`map.cpp:598-609`), so the top face of
  the highest water sample sits half a voxel above it. A terrain column whose
  last full sample is `WaterLevelVoxel` renders exactly on this plane — the
  shoreline — so the fill rule, rendered plane and `isWaterPosition` agree by
  construction (the same header is included by all three). The mapgen code
  compares voxel indices with `surface_z_int` from the noise directly; the
  sampled field (see "Where water ends up" in `docs/DynWater.md`) spans roughly
  z −61 … +127 voxels in the shipped environments.

### D3 — Terrain extraction must be water-proof

Two layers, both in dynworld-owned files:

1. `MarchingCubesController::blendMaterials` must never return a `Liquid` voxel
   for a terrain triangle: when the type-based pick lands on Liquid, fall back
   to the other corner voxel (prefer Raw, then Object). This is the correct
   place because `Liquid` outranks `Object` in the current `type > LastNoDensity`
   test.
2. Defensive fallback in `CRegionMesh::initMesh` for a non-Raw `matUsed`
   (log once, substitute a valid material — e.g. the column's default soil
   material) because `Voxel::getMaterialAndBiome()` asserts `type == Raw` and
   would abort debug builds / read garbage in release.

A unit test asserts that a synthetic density/Liquid/air cube produces zero
Liquid materials through `convertToDensity`/`blendMaterials`.

### D4 — Water surface: step 1 world ocean via stock `CWaterShape`, step 2 dedicated surface mesh

**Rendering roadmap.** Two steps, same stock water material/shader throughout:

- **Step 1 (this plan, P3): world ocean as a flat stock water shape.** The
  ocean is one horizontal plane, so a `CWaterShape` is a perfect fit and needs
  no generated geometry.
- **Step 2 (future, P6): a dedicated water-surface mesh generated from the
  water volume.** Build the top boundary of the water voxels (the exposed
  water surface: quads where a water cell has air above) and render it with
  the stock water material/programs. This is what makes non-planar and
  multiple water bodies (lakes, ponds, rivers) possible. Step 1 must therefore
  stay a thin module behind a stable interface so step 2 can replace the
  geometry source without touching the water shading/scene integration.

**Step 1 design (chosen approach A):**

- A dynworld-owned manager (new `ryzom/client/src/dynworld/dyn_water.{h,cpp}`,
  class `CDynWater`) owns the ocean surface:
  1. load a stock water `.shape` through the scene shape bank
     (`water_fyros_oasis01.shape` first, legacy `Water01.shape` as fallback);
  2. take its `CWaterShape`, clone it (textures are `CSmartPtr`, so the clone
     shares them), replace the pond polygon with a flat world-anchored quad and
     call `setShape(quad)`;
  3. register the clone in the shape bank under a dyn-only name and create the
     scene instance with `Scene->createInstance(...)`; set the instance matrix to
     `translate(0, 0, planeHeight)` with identity rotation/scale, where
     `planeHeight` is the D2 world Z fixed in P0 (shared with
     `isWaterPosition`);
  4. keep `enableSplash(false)` (no `CWaterMap` in dyn sessions) and start with
     `enableRealtimeReflection(false)` so the stock env-map look is reproduced
     first; realtime planar reflections are an opt-in follow-up behind a toggle.
- The scene renders it in the stock water pass with the stock water VP/PP,
  env map, bump/displace scroll and color map — no new shader.
- Geometry: start with **one world-anchored quad** (a flat sea) because the
  water level is a single plane and terrain depth-tests over it; the stock
  water path tessellates the polygon in screen space, so a 4-vertex polygon is
  cheap and the coastline is the exact terrain intersection. If P3 profiling
  shows screen-tessellation/overdraw problems with a very large quad, the
  fallback is coarse world-anchored tiles (e.g. 512 m, snapped to the tile
  grid so wave/color mapping stays continuous) — same stock shape, more
  instances.
- The manager is driven from `CDynLandscape` (dynworld-owned hook) or the
  dyn landscape model; it only needs create/destroy and a level/z refresh, not
  per-frame geometry. `CScene` handles the render order
  (`FilterWater` after opaque).
- `CWaterMap` (`waterSurfaceAdded` → splash/water height) stays disabled, as
  it is today; gameplay water queries go through `isWaterPosition` (D5). If a
  future feature needs the water map, revisit D4.

**Step 2 design constraints (recorded now, implemented later):**

- Water-surface generation belongs to the common dynworld side (the same place
  the water voxels live), exposed through a mesh/polygon interface, so server
  and client agree on what is water.
- The surface is the **top boundary** of the water volume (water cell with a
  non-water cell above), split into flat quads per cell — not the marching
  cubes level set (water has no density gradient).
- Each connected water surface (water body) becomes one `CWaterShape`-style
  surface or one mesh with the stock water material; a per-body polygon/mesh
  keeps lakes/ponds independent (their own pool ID, height, future
  reflections).
- The step-1 ocean becomes the special case "one body whose surface is the
  water-level plane"; the rendering path must not depend on the plane
  assumption (no hard-coded z in the manager).

Rejected alternative (**B**): hand-write a new water mesh + custom shader.
It duplicates `CWaterModel`'s VB layout, per-vertex channel writing, planar
reflection UVs, env-map update and ordering logic, and drifts from the stock
look — not needed, step 2 reuses the stock water material/programs.

### D5 — Swim at the water surface (stock water query + stock swim modes)

Entering water is allowed; the body swims at the surface. This is stock
behaviour already wired to `isWaterPosition`, so no collision change is needed:

- **`isWaterPosition`** (`CDynGlobalRetriever`, currently a stub): test the
  **column**, not the single cell under the query z. The reason: the
  PACS/ground z of a body in deep water is the lakebed (a solid cell, not
  Liquid), so a cell-at-entity-z test would return false exactly where
  swimming matters. The query therefore resolves the column (x,y) and reads
  the cell at the water plane: when it is `Liquid`/`Water`, the column is
  water-filled — return `true` and `waterHeight` = the water-surface world Z
  (D2). A column whose terrain surface is above the plane, a cave column and a
  fully solid column all read Raw at the plane, so they return false.
- **World Z of the surface.** `waterHeight` must be the same value the
  renderer uses for the plane (D2, fixed in P0), so the floated body sits on
  the visible water, not a half-voxel above or below it.
- **Surface float is stock.** `CEntityCL` snaps a water entity to
  `waterHeight + WaterOffset` (per people, `WaterOffsetCreature` for fauna) and
  skips the ground snap (`entity_cl.cpp:1653-1691`); `CCharacterCL` and
  `CUserEntity` switch to `SWIM` / `MOUNT_SWIM` / `SWIM_DEATH` from the same
  query (`character_cl.cpp:6328-6370`, `user_entity.cpp:1776-1839`). So
  returning the correct surface height is what makes the body float instead of
  being drawn on the lakebed.
- **Collision unchanged.** Liquid keeps density 0 and stays non-blocking /
  wading (`map.h:113-119`, `:154-165`); the body can walk on the lakebed in
  shallow water and swim across deep water. No `testCylinderMove`/`doMove`
  change, no `isBlockingVoxel` change. Movement into water follows the terrain
  slope (PACS/ground follows the lakebed while the client draws the body at the
  surface); entering from a steep shore is an open point (see §6).
- **Server agreement.** Both sides build the same deterministic water voxels and
  use the same retriever, so the server water flags
  (`gpm_service/world_position_manager.cpp:2274`,
  `ai_data_service/pacs_scan.cpp:221`) agree with the client; no new messages.
- **Tests.** Add `isWaterPosition` unit tests next to the existing dyn map
  tests: water column (surface + deep) returns true with the plane height,
  lakebed/land/cave columns return false, and the returned height matches the
  water plane within a voxel. Client validation: swim modes + surface float in
  a deep basin; wade → swim transition at the shoreline; NPC/creature floats.

### D6 — Footprint discipline

Dynworld-owned files only:

- `ryzom/common/src/game_share/dynworld/mapgen/*` — water pass + params;
- `ryzom/common/src/game_share/dynworld/marching_controller.cpp` — extraction
  guard;
- `ryzom/common/src/game_share/dynworld/dyn_global_retriever.cpp` — water query;
- `ryzom/client/src/dynworld/dyn_water.{h,cpp}` (new) + one hook line in
  `dyn_landscape.cpp` / dyn continent;
- `ryzom/client/src/dynworld/region_mesh.cpp` — defensive fallback;
- tests + `docs/`.

No `nel/*` or stock `ryzom/*` change is planned. If a stock change becomes
unavoidable (e.g. exposing a `CWaterShape` clone hook), it must be minimal,
justified here, and marked strippable.

## 5. Phases & acceptance criteria

### P0 — Reconnaissance (blocking for P1/P3)

- Dump/live-check the terrain surface height range of a dyn environment and
  confirm the voxel-vs-metre convention (`surface_z`, `WaterLevel = 0`,
  world Z).
- Verify a stock water `.shape` and its textures are reachable through `CPath`
  in the dev sandbox (loose files under `pipeline/install/...` vs the
  `_old/ryzom_core_client/data` BNPs). If not, copy the needed
  `.shape` + `.dds` into a dynworld asset folder added to `PreDataPath` and
  record the exact files. **Resolved:** the legacy BNPs already mounted by the
  sandbox `PreDataPath` contain `CWaterShape` assets and the generic water
  textures, so no extra path/copy is needed (`newbieland_maps.bnp` textures are
  reached through the client's `.tga`→`.dds` extension remap).

Acceptance: written note (docs + this plan §7) with the measured surface range,
the chosen water level, the plane world Z convention (sample coordinate vs
iso-style top face, D2), and the exact asset path/file list. Resolved: the
dry-and-wet distribution comes from each env's `globalOffset` (desert +50 …
lakes 0); the field was sampled through the mapgen noise entry point around the
dev spawn (z −61 … +127 voxels, 0.4 % of the desert area below the plane up to
28.5 % in lakes) and recorded in `docs/DynWater.md` ("Where water ends up"), with
`DynworldWater.ShippedEnvironmentsDipsBelowTheWaterPlane` guarding it.

### P1 — Mapgen water pass

- Add the water fill pass at the end of `makeChunk`, driven by
  `DynWater::WaterLevelVoxel` (D1/D2). Implemented, unit tested.
- Set all environment cfgs to `WaterLevel = 0` (and the `CMapgenParams`
  default) so the data matches the shared constant. Done.
- Unit test: synthetic regions (above-level land, below-level basin, cave under
  land, submerged column) produce Liquid/Water/density-0 only in the open
  cells; `m_isEmpty`/`m_isFull` unchanged; deterministic across two runs.

Acceptance: unit test green; a generated basin contains water voxels and no
water in caves; terrain extraction triangle count identical to before.

### P2 — Extraction isolation

- `blendMaterials` guard + `CRegionMesh` defensive fallback (D3).
- The client LOD downsampler (`VolumeResampler` in `map_client.cpp`) keeps only
  a `Raw` voxel as cube representative (`MarchingCubesController::
  isTerrainSample`): Liquid also ranks above `LastNoDensity`, and a water voxel
  kept above the soil inherited the cube's averaged density, which the
  extractor emitted as a dense Liquid vertex (`getMaterial()` assert). Also
  normalize the per-vertex material in `CRegionSubMesh::bindBuffers`.
- Extend the mapgen/extraction unit tests: a Liquid neighbour never yields a
  Liquid material, Liquid is never a terrain sample, and no assertion fires in
  a debug build.

Acceptance: tests green; a debug client loads a water basin without hitting
`getMaterialAndBiome()`'s assert; terrain mesh visually unchanged.

### P3 — Stock water surface (step 1: world ocean)

- `CDynWater` manager, stock shape clone, global quad at the water level, scene
  instance (D4 step 1). Implemented in
  `ryzom/client/src/dynworld/dyn_water.{h,cpp}`.
- Hook create/destroy + level refresh; respect dyn session gating. Done:
  `CDynContinent::select(complete)` creates it (skipped in light/indoor) and
  `CDynContinent::unselect()` releases it.
- Keep the geometry source behind the step-2 interface (a `CDynWaterBody`
  polygon/mesh provider) so P6 can swap the flat quad for generated surfaces.
- Validation: env map + bump animation visible, coastline follows the terrain,
  no z-fighting on land (plane hidden by depth), scene water pass order
  respected, reflections off by default. Open (in-client).

Acceptance: in-sandbox screenshot/video of a basin with stock water; no terrain
material artifacts; stable fps compared to before (report the delta).

### P4 — Water query (swim at the surface)

- Implement `isWaterPosition` (D5).
- Add unit tests: water column (surface + deep) returns true with the plane
  height, lakebed/land/cave columns return false, height matches the water
  plane within a voxel.
- Validate in-sandbox: entering a deep basin switches to SWIM and floats the
  body at the surface, from a gentle and from a steep shore; the wade → swim
  transition happens at the shoreline; remote players and NPCs/creatures float;
  dry land and caves report no water; position corrections do not jitter a
  swimming body; no terrain/ground regressions.

Acceptance: client swim modes + surface float agree with the visual water
surface at several probe points; server `isWaterPosition` flags (GPM/EGS/AI)
agree with the client.

### P5 — Polish, tooling, docs

- Debug command: `dyn_water [state | on | off | toggle | offset <m>]` in
  `dyn_water.cpp` (registered next to the manager, like the other dyn probes);
  add it to the `dyn_*` catalog. `offset` is render-only on purpose, so the
  displayed plane can be compared with the filled voxels without desyncing
  gameplay. Done.
- Consolidate validated findings into `docs/DynWater.md` (new system doc) and
  index it in `AGENTS.md`; update `docs/VoxelTerrainCollision.md` (water =
  Liquid density 0, wading/swim, `isWaterPosition`) and
  `docs/DynClientRuntime.md` (commands). Doc created and indexed; the two
  cross-system docs are still to be updated once in-client validation lands.
- Close this plan (strip phase tags / plan references from code and docs per
  `AGENTS.md`), keeping P6 recorded as the follow-up outline.

Acceptance: commands behave; docs updated; no dangling plan references.

### P6 — Future: dedicated water-surface mesh (lakes, ponds, non-flat water)

Not part of this plan's implementation; recorded so step 1 stays compatible.

- Generate the top boundary of the water volume (per-cell quads where a water
  cell has a non-water cell above), grouped into connected water bodies.
- Render each body with the stock water material/programs (reuse the step-1
  scene integration; replace the flat ocean quad with generated geometry;
  per-body pool ID / height).
- Keeps the world ocean as the special case "one body whose top is the plane";
  enables lakes, ponds and (later) rivers without a new renderer.

## 6. Risks / open points

- **Unit ambiguity (highest risk).** `mapgen.cpp` compares voxel indices with
  noise-derived `surface_z_int` directly while `VoxelSize = 1/2`; P0 must
  settle the convention before D2/P3, otherwise the visible plane and the
  filled voxels disagree by a factor of two (or a half-voxel, sample vs.
  iso-style top face).
- **Asset availability.** Stock water shapes/textures live in the legacy tree /
  install dirs, not necessarily on the dev `CPath`; if only BNPs are present,
  confirm `CBigFile` already exposes them (the client preloads
  `characters.bnp`/`objects.bnp` by name, so the BNP mechanism exists but the
  legacy data dir may not be mounted as big files).
- **Large-quad screen tessellation.** A world-spanning polygon relies on the
  stock screen-grid tessellator; if precision/overdraw is poor, switch to
  coarse snapped tiles (D4 fallback).
- **Water beyond the generated world.** A global plane is visible where no dyn
  terrain exists (open horizon / skybox void). This is the chosen behaviour for
  step 1 (world ocean); step 2's generated surface will replace it with the
  actual water-volume top.
- **Reflection budget.** `MaxWaterReflections = 3` in the dev client; realtime
  reflection is off initially, so the stock env map is the baseline. Enabling
  it later makes the global plane a permanent budget candidate.
- **Static water GPU resources.** `CWaterShape` programs are static GPU
  resources ("blocks multiple driver instances" in
  `water_shape.h:317-338`); the game client is single-driver, but tests/tools
  that create several drivers must not instantiate dyn water.
- **Large caves vs. water.** Water is generated after caves, so carve-through
  holes cannot appear in the water column; however a large cave that breaches
  the water plane laterally will show the plane slice inside the cave mouth
  (acceptable, document it).
- **Edited terrain is not re-flooded** (non-goal). Digging below the plane on a
  loaded chunk leaves dry air until regeneration.
- **`isWaterPosition` semantics.** Stock flags a PACS *surface* underwater with
  a per-surface bit, not with the query z; the dyn column test must reproduce
  that per-column answer (D5) so a body whose PACS z is the lakebed still
  reads as "in water". Validate against the stock callers' expectations (they
  pass the entity position): a false negative at the shoreline delays the swim
  transition, a false positive on land breaks walking.
- **Entering water vs. the ground-step rule.** `testCylinderMove` refuses a
  destination with no ground or a ground drop larger than
  `g_WalkableGroundDelta`, and dyn has no falling path. A gentle underwater
  slope is fine (the body walks down the lakebed), but a steep shore into deep
  water can refuse entry before `isWaterPosition` ever turns true. P4 must test
  a gentle and a steep shore; if the steep case is refused, add a narrow water
  allowance (allow the move when the destination column is water) instead of
  relaxing the drop rule generally.
- **Swim while the PACS z is the lakebed.** The client floats the body at
  `waterHeight + offset` from `isWaterPosition`, but the movement/PACS z stays
  on the ground. Confirm that server-side replication and the client's
  position-correction check (`checkPos`/`testPacsPos`) stay consistent when the
  visual float differs from the PACS z, as they do in stock. The `WaterOffset`
  configs were tuned for the stock water map, so verify the visible float
  against the dyn plane and adjust only if clearly wrong (do not hide a
  plane-height bug with the offset).
- **Creatures vs. players.** `isWaterPosition` is shared by client and server,
  but some AI behaviours may write positions directly. P4 must probe actual
  creature floating/swimming, not only player movement.

## 7. Progress

- 2026-12-10: plan written from source reconnaissance (no code yet). P0 open.
- 2026-12-10 decisions confirmed by the product owner:
  - normalize every environment to `WaterLevel = 0` (single plane);
  - water is **swimmable at the surface** (stock swim modes + surface float,
    no collision change);
  - step 1 renderer = world ocean as the flat stock `CWaterShape` plane;
  - step 2 (future) = a dedicated water-surface mesh generated from the water
    volume, so lakes/ponds can be added later (D4/P6).
- 2026-12-11 P0 convention resolved from source: the water plane is
  `(WaterLevelVoxel + 0.5) * VoxelSize` (sample-at-integer + iso top face),
  shared through the new `dyn_water_defs.h`. Asset reachability (`CPath` live
  check) and the live terrain height range are still open.
- 2026-12-11 P1 done: `CMapGen::generateWater` at the end of `makeChunk`
  (open Air column above the soil surface, `Liquid`/`Water`, density 0,
  `m_isEmpty`/`m_isFull` untouched); all five env cfgs and the params default
  set to `WaterLevel = 0`. New `ryzom_dynworld_water_test` covers the fill
  rule, synthetic chunk generation (basin, land, tree, idempotency) and the
  collection-state invariants. `CMapCacheManagerImpl::s_ChunkSaveVersion` bumped
  to 1 so pre-water cached chunks regenerate.
- 2026-12-11 P2 done: `blendMaterials` never returns Liquid (prefers the Raw,
  then Object corner, else Air); `CRegionMesh::initMesh` normalizes any
  non-Raw triangle material to the biome default soil with a one-time warning.
  Unit tested; `ryzom_client` builds.
- 2026-12-11 P0 asset reachability resolved: no loose water assets are on the
  sandbox `PreDataPath`, but the legacy data BNPs it mounts already contain
  `CWaterShape` assets and the generic water textures (`newbieland_maps.bnp`),
  with `.tga`→`.dds` extension remapping done by `init.cpp`. The manager
  therefore loads a stock shape from the BNPs; no extra data path or copied
  asset is needed. The terrain field was then sampled offline through
  `CMapGen::baseTerrainLevelFromNoise` with the real env configs (8 km around
  the dev spawn): soil z −61 … +127 voxels, 0.4 % of desert below the plane up
  to 28.5 % in lakes/prime_roots, driven by each env's `globalOffset`
  (recorded in `docs/DynWater.md`; guarded by a unit test).
- 2026-12-11 P3 done: new `ryzom/client/src/dynworld/dyn_water.{h,cpp}`
  (`CDynWater`) clones the first reachable stock water shape into a dyn-only
  bank name, replaces its polygon with a world-anchored quad, disables splash,
  realtime reflection and scene env maps, and instantiates it at
  `DynWater::planeWorldZ()` (0.25 m). `CDynContinent` creates it on
  `select(complete)` (not light/indoor) and releases it in `unselect()`.
  `ryzom_client` builds; the shape-bank name logs the source shape. In-client
  visual validation (coastline, no land z-fighting, frame time) remains.
- 2026-12-11 P5 done (commands + docs): `dyn_water [state | on | off | toggle |
  offset <m>]` added next to the manager (`offset` is render-only). New system
  doc `docs/DynWater.md` written and indexed in `AGENTS.md`; it records the
  voxel fill rule, the plane convention, the extraction guard, the shape
  candidates/`.tga`→`.dds` remap, the `CDynWater` lifecycle and the limits.
- 2026-12-11 P4 done (common side): `isWaterPosition` tests the column cell at
  the water plane and returns the shared plane world Z; tested for deep water
  (query z on the lakebed), shallow water, land and dry columns. In-client
  swim/float validation remains.
- 2026-12-12 P2 follow-up from the first live client run: the LOD downsampler
  (`VolumeResampler` in `map_client.cpp`) kept the highest `type >
  LastNoDensity` voxel of a cube, which now included the water Liquid above the
  soil; it stamped the cube's averaged (soil-dominated) density on that water
  voxel, and the extractor emitted a dense Liquid vertex, asserting in
  `Voxel::getMaterial()` from `CRegionSubMesh::bindBuffers`. Fixed by keeping
  only a `Raw` representative (`MarchingCubesController::isTerrainSample`,
  unit tested) and by normalizing the per-vertex material in `bindBuffers`
  through `asTerrainMaterial` as well. Client rebuilt; 6 water tests green;
  the live validation run is to be repeated.
- 2026-12-12 P4 follow-up from the live GPMS run: the water anchors injected
  the WORLD plane (`planeWorldZ()`) into the sector-LOCAL PACS ground frame
  (`getGroundHeight` subtracts the sector z origin). Deep water lives in the
  z sector below the plane, so the anchor sat one sector-height low: `doMove`
  snapped the body ~32 m under the surface and every exit move measured the
  sector origin as a cliff — the swimmer could enter water but never leave.
  Fixed with `waterPlaneLocalZ()` (plane translated into the position's sector
  frame; `isWaterPosition`'s `waterHeight` stays world for the client float).
  New regression tests: the plane height and an exit move in the sector
  (0,0,-1) frame; repaired `SwimmingStopsAtTerrainAboveTheWaterPlane` (its
  3.5 m move landed the destination in the wall's walkability blend, so the
  steep-destination rule refused before the wall sweep — move lengthened to
  8 m) and removed its leaked `g_dynCollisionDebug`. All 29 move-collision
  tests + 6 water tests green; `ryzom_gpm2_service` and `ryzom_client`
  rebuilt; in-sandbox swim/exit validation is to be repeated.

## 8. References

- `docs/VoxelTerrainCollision.md` — liquid / ground / blocking field semantics,
  `isWaterPosition` call sites, movement heuristics, collision
  instrumentation.
- `docs/VoxelVolumePaging.md` — chunk volume/paging invariants the water pass
  must not disturb.
- `docs/DynClientRuntime.md` — client init, `dyn_*` command catalog, landscape
  render path.
- `docs/VoxelMessageChain.md` — voxel edit chain (non-goal for generated
  water).
- `docs/LEGACY_DYNWORLD_INTEGRATION.md` — port status / phase validation.
- Source anchors are listed in §3.
