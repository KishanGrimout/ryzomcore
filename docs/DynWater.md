# DynWater

Dynworld water: the world's basins are flooded at a single horizontal level,
the terrain extractor never renders the water voxels, and the client draws a
stock Ryzom water surface (`CWaterShape`) over the flooded areas. Bodies swim
at that surface through the shared `isWaterPosition` query.

Everything lives in dynworld-owned files, with no change needed in the stock
water renderer:

| Concern | Owner |
|---|---|
| water level constant + world-Z convention | `ryzom/common/src/game_share/dynworld/dyn_water_defs.h` |
| water voxel fill | `ryzom/common/src/game_share/dynworld/mapgen/mapgen.{h,cpp}` |
| terrain extraction guard | `marching_controller.cpp`, `ryzom/client/src/dynworld/region_mesh.cpp` |
| swim/gameplay query | `dyn_global_retriever.cpp` (`isWaterPosition`) |
| rendered surface | `ryzom/client/src/dynworld/dyn_water.{h,cpp}` (`CDynWater`), hooked from `dyn_continent.cpp` |

## Water voxels

`CMapGen::generateWater()` runs at the very end of `makeChunk()` (after the
terrain and cave passes) and floods each chunk column:

- Only `Voxel::Air` cells are replaced; terrain, trees and everything already
  generated stays untouched.
- A cell becomes water when `z <= WaterLevelVoxel` and `z > floor(soilFloorZ)`.
  A column whose soil floor is at or above the water level gets no water, so
  hills and cliffs stay dry and caves below the floor are not flooded.
- Water cells are `Voxel::Liquid` with liquid type `Voxel::Water` and
  **density 0**.

Density 0 is what keeps water invisible to the terrain pipeline: the marching
cubes level set and the ground/blocking fields only see full terrain samples,
so water neither produces triangles nor blocks movement or ground queries.
`m_isEmpty` / `m_isFull` are deliberately left unchanged, because water is
transparent to terrain extraction and to sector paging state.

Columns are indexed with the same extended-region map as the terrain copy loop
(`x + g_AdditionnalBorder`, `ExtendedSide`), so the shoreline agrees with the
generated soil surface.

### Fill range helper

`getWaterFillRange(soilSurfaceZ, waterLevel, firstZ, topZ)` (declared in
`mapgen.h`) is the single place that decides the flooded z range. It returns
false when the column is dry and otherwise the global range, which
`generateWater` clamps to the chunk before writing. Unit tests exercise it
directly (dry columns, shoreline, deep water), so a rule change cannot silently
skip a chunk band.

## Flora on flooded columns

`CMapGen::generateTrees()` runs **before** `generateWater()` in `makeChunk()` and
knew nothing about the plane: a density candidate on a submerged column planted a
big-flora `Voxel::Object` at `floor(softFloorZMap) + 1` (the lakebed), and the
water pass — which only replaces `Air` — kept it. That is how palmtrees and bamboo
ended up standing at the bottom of lakes and the ocean.

The placement rule now uses the same flood predicate as the fill
(`isFloodedColumn()`, a thin wrapper over `getWaterFillRange()`, both in
`mapgen.h`), checked after the existing `posZ` range test and before the flora-id
pick. There is no separate `WaterFlora` list: every entry of the unified
`BigFlora`/`SmallFlora` lists carries `onwater=no|surface|bed` (default `no`,
`EFloraWaterMode`), and columns select matching entries:

| Column | Entry mode | Result |
|---|---|---|
| flooded | `onwater=surface` or `bed` | eligible for the pick; `surface` roots at the shared water plane, `bed` on the lake bed |
| flooded | `onwater=no` | never planted underwater |
| dry | `onwater=no` | normal land placement |
| dry | `onwater=surface` or `bed` | never planted on dry ground |

- A flooded column with no matching `surface`/`bed` entry in its environment
  simply plants nothing (no `Object` voxel). This applies to both big and small
  flora; the `WaterFloraDepth` gate (voxels of water above the bed) also applies
  to both flooded loops.
- `environments/lakes.cfg` is the shipped environment with water species:
  its former `WaterFlora` entries were merged into `BigFlora` with explicit
  `onwater=surface|bed` (4 surface floaters, 11 bed-rooted including wigweed).
  Desert/forest/jungle water species are annotated the same way where present;
  MicroLife entries carry the same tri-state (`docs/DynFlora.md` §7).
- The shipped water list was audited for real assets (2026-12-13): the ids
  `tr_s2_aquabole_a` (29232), `tr_s2_nenufly_b` (31536) and `tr_s2_sailtree_b`
  (33584) name plant sheets that the client data does not contain (runtime
  `Sheet Id … is unknown or not a plant sheet`), so they were removed and every
  flooded column now picks a loadable species. Full chain and the remaining
  cosmetic texture gap (`tr_s1_kelp_a_X` in the aquafeather shapes):
  `docs/DynFlora.md`.
- Placement stays at `floor(softFloorZMap) + 1` (the lakebed), like land flora;
  `generateWater` preserves `Object` cells, so the two passes do not interact.
  The client lifts `onwater=surface` instances to the shared water plane
  (`rootsOnWaterSurface()`); `bed` entries stay on the lake bed.
- Dry/flooded species selection consumes one RNG draw when at least one entry
  matches the column and none when no entry matches; the footprint/spacing
  checks run after the species draw. No global RNG-sequence guarantee is
  claimed for cfgs whose unified list changes which entries are eligible.
- Generated content changes, so `CMapCacheManagerImpl::s_ChunkSaveVersion` was
  bumped (1 → 2) — same law as the water pass — and chunks cached with underwater
  land flora are discarded and regenerated. The later flora sheet-id audit
  (removed unresolvable ids, `prime_roots` list now parsed) bumped it again
  (2 → 3), and the P6 footprint/unified-mode changes bumped it through 6/7/8:
  `docs/DynFlora.md` §10.

## The single water plane

`DynWater::WaterLevelVoxel = 0` in every environment: all mapgen params
configs are normalized to that value (`WaterLevel` still exists in the params
but is only read by the `Flat` terrain flag). The mapgen fill, the client
surface and `isWaterPosition` all read the constant, so they cannot drift.

The rendered plane is **`DynWater::planeWorldZ()` =
`(WaterLevelVoxel + 0.5) * VoxelSize` = 0.25 m** for level 0. Marching cubes
places a full sample at its integer voxel coordinate and crosses the iso
surface half a voxel above it (see `docs/VoxelTerrainCollision.md` §8.4), so
the top face of the highest water sample sits at 0.25 m and a column whose last
full sample is the water level has its terrain surface exactly on the plane:
that is the shoreline.

### Where water ends up (measured)

The environments do **not** share a terrain offset: each `globalOffset` shifts
the noise result, which is what makes one biome wet and another dry. Sampling
the real configs through `CMapGen::baseTerrainLevelFromNoise` over an 8 km
square around the dev-shard spawn (`~20700, ~-34100`), 32 m steps (guarded by
`DynworldWater.ShippedEnvironmentsDipsBelowTheWaterPlane`):

| Env | `globalOffset` | soil surface (voxel z) | columns below the plane |
|---|---|---|---|
| desert | +50 | −27.9 … 126.5 | 0.4 % (oases) |
| forest | +35 | −26.0 … 105.1 | 1.9 % |
| jungle | +20 | −41.7 … 97.2 | 10.1 % |
| lakes | 0 | −61.0 … 70.1 | 28.5 % |
| prime_roots | 0 | −61.0 … 70.1 | 28.5 % |

So the world ocean is mostly a lakes/prime-roots sea, with ponds and oases
elsewhere; near the desert spawn water is rare and must be looked for. The
test fails if a shipped environment stops dipping below the plane (water
unreachable) or no sampled column is at least two voxels deep (no swimming).

## Terrain extraction guard

The water voxels must never leak into the terrain mesh, even when a water cell
is a neighbour of a marching-cubes cell:

- `blendMaterials()` (`marching_controller.cpp`) ignores `Liquid`: when the
  blend resolves to a liquid, it falls back to `Raw`/`Object`, and to `Air`
  only if neither is available.
- The client LOD downsampler (`VolumeResampler` in `map_client.cpp`) keeps only
  the highest **`Raw`** voxel of a cube as its representative, via the shared
  predicate `MarchingCubesController::isTerrainSample()`. `Liquid` ranks above
  `LastNoDensity` and owns a density field, so the old `type >
  LastNoDensity` test kept a water voxel above the soil and stamped the cube's
  averaged (soil-dominated) density on it. The extractor then emitted a *dense*
  Liquid vertex and `Voxel::getMaterial()` asserted in the terrain submesh.
  Water is density 0, so dropping it here is also correct for the level set:
  it contributes exactly what the `Air` it replaced contributed.
- `CRegionMesh` (`region_mesh.cpp`) defensively substitutes a
  biome-default-soil `Raw` material for any vertex or triangle material that is
  not `Raw` (`asTerrainMaterial()`), in both `initMesh()` and `bindBuffers()`,
  and normalizes the material table. This is the safety net for edge/LOD
  configurations where a liquid still reaches a triangle, and it keeps
  `getMaterial()`/`getMaterialAndBiome()`'s assertions quiet.

## Client surface (`CDynWater`)

`CDynWater` owns the rendered surface:

1. **Shape source.** It loads the first reachable stock water shape from
   `CPath` and clones it under a dyn-only bank name
   (`dyn_ocean_water.shape`), so the authored shape and stock/IG water are
   never aliased. The source name is logged and exposed for the debug command.
2. **Geometry.** The authored pond polygon is replaced by one world-anchored
   quad (100 km half extent). The instance origin stays at the world origin
   and `setDistMax(1e9)` disables the per-shape distance cull that
   `CScene::createInstance` copies from the stock pond.
3. **Features.** Splash, realtime reflection and both scene water env-map
   flags are disabled: the dyn client has no `CWaterMap` and no scene-wide
   water env map, so the stock shape's own day/night env maps and bump maps
   are the baseline.
4. **Lifecycle.** `CDynContinent::select(complete)` creates it (skipped for
   light clients and indoor scenes) at the end of the terrain load, and
   `CDynContinent::unselect()` releases it before the stock continent teardown
   while the scene is still alive. The shape stays in the scene shape bank, so
   a re-select reuses it.

Shape candidates (first one that loads and is a `CWaterShape` wins):

| Shape | BNP | Notes |
|---|---|---|
| `Water_village_nb_01.shape` | `lacustre_shapes.bnp` | preferred: generic `Water*` textures, self-contained |
| `Water_bassin-3.shape` | `lacustre_shapes.bnp` | same texture set |
| `ju_water_marais_01.shape` | `jungle_shapes.bnp` | marais textures |
| `Water_Fyros_Oasis_est.shape` | `desert_shapes.bnp` | brandon textures not mounted in the sandbox |
| `Fy_brandon_lake.shape` | `desert_shapes.bnp` | as above |

The generic textures (`WaterEnvmap`, `WaterUnderEnvmap`, `WaterBump`,
`WaterDisplace`, `WaterDiffuse`, ...) ship as `.dds` in
`newbieland_maps.bnp`; the client's `CPath::remapExtension("dds", "tga")` in
`init.cpp` resolves the `.tga` names stored in the shapes. No extra data path
is needed.

Rendering uses the stock water model (`CWaterShape::createInstance` via
`CScene::createInstance`), so the scene water pass order, observer-height
handling and grid tessellation are the stock ones.

## Gameplay: swim at the surface

`CDynGlobalRetriever::isWaterPosition()` reads the **column cell at the water
plane** (`DynWater::WaterLevelVoxel`), not the cell under the entity z: in deep
water the entity's PACS/ground z is the lakebed, a solid cell, so a cell-at-z
test would answer "no water" exactly where swimming matters. When the column
cell is water it returns `DynWater::planeWorldZ()` as the water height —
the same value the rendered plane uses — so the stock surface float puts the
body on the visible water. `InstanceId == InvalidId` (client-local position)
is supported.

**Body-height gate (the rim-snap fix).** A per-column answer alone cannot tell
a swimmer from a body standing ON something above the water: a cliff rim, an
overhang or a bridge stands over a flooded column but is dry land. Without a
height gate, `doMove`/`getMeanHeight` snapped the body's z down to the plane as
soon as its hot point crossed into the flooded column (approaching a
water-filled hole teleported the body into it) and `testCylinderMove` anchored
it there — and since a water column offers no climbable ground, the body was
trapped. `isWaterPosition` therefore also requires the query z (world frame)
to be at/below the plane or within `DynWater::surfaceEntryDropWorldZ()` (four
voxels, 2 m) above it — the water-entry drop: a step/jump off a bank into the
water stays a supported move (the validated one-metre bank entry keeps
passing), while anything higher measures as the cliff it is and is refused,
exactly like a tall drop onto land. The gate lives in the shared query, so
every consumer (client swim-mode switch, visual float, GPMS water flag, AI
scan, r² placement, the movement anchors) agrees.

Known limit: a body in a cave **under** a flooded column (below the plane) is
still answered "water" — the column test dominates there; pre-existing, low
impact.

No collision change is involved: water cells are density 0, so the terrain
PACS/ground queries report the lakebed as usual; swimming comes from the stock
swim modes plus the `isWaterPosition` water height.

**Movement anchor and the sector frame.** The retriever layer anchors a wet
column on the plane instead of the lakebed: `getMeanHeight()` returns the
water surface and `testCylinderMove()` uses it as the start/end ground (the
ground rule and the body sweep), so GPMS treats a swimmer as floating on the
surface — the lakebed anchor made every underwater slope a cliff refusal. The
plane is a WORLD height while the grounds and the whole PACS estimation frame
are sector-LOCAL (`CMapBase::getGroundHeight` subtracts the sector z origin);
the anchor goes through `waterPlaneLocalZ()`, which translates the plane into
the position's sector frame (`InvalidId` short-circuits to identity). The
un-converted plane pinned the body one sector-height below the surface and
measured the sector origin as a cliff on every move out of the water — the
swimmer could enter but never leave. `isWaterPosition`'s `waterHeight` stays
WORLD: the client adds its per-people `WaterOffset` to it in world space.

**Minimap.** The map capture tints the pixels whose terrain column is under
the plane with a depth-shaded water colour (`CDynMinimapCapture` water
post-pass, see `docs/DynMinimap.md`): the decision is geometric (blended
column surface below the plane), which is exactly where the rendered ocean
plane covers the terrain, so the map coastline matches the 3D one without
running the water shader in the ortho pass.

## Debug commands

`dyn_water [state | on | off | toggle | offset <m>]`

- `state` — active/visible flags, rendered level, render offset, source shape
  name.
- `on` / `off` / `toggle` — show/hide the surface instance without removing
  it (use it to confirm the depth interaction of the plane with the terrain).
- `offset <m>` — **render-only** vertical offset of the plane, for eyeballing
  the shoreline. Gameplay (`isWaterPosition`, water voxels) keeps using the
  shared level; the log line states both values. `offset 0` restores the
  authored plane.

Outside a dyn session the command reports that no dyn continent is selected.

## Limits and pitfalls

- **One level everywhere.** The fill, the plane and the query share one
  constant; a per-environment water level is not supported by design. The
  `offset` debug command deliberately changes only the rendered plane.
- **Ocean, not a water-volume mesh.** Step 1 draws a global plane: it is
  visible out to the horizon where no dyn terrain exists, and it slices cave
  mouths / underhangs that breach the plane laterally. The follow-up is a
  generated water-surface mesh (top boundary of the water volume, one body per
  connected region) reusing the same scene integration.
- **Edited terrain is not re-flooded.** Digging below the plane on a loaded
  chunk leaves dry air until the chunk is regenerated (non-goal).
- **Chunk cache version.** `CMapCacheManagerImpl::s_ChunkSaveVersion` is at **3**:
  0 → 1 with the water pass, 1 → 2 with the underwater flora rule, 2 → 3 with the
  flora sheet-id audit (unresolvable flora ids removed from the environment cfgs,
  `prime_roots` flora list actually parsed — `docs/DynFlora.md`). Chunks cached
  before the latest bump are discarded and regenerated; a shard/client must not
  keep serving pre-water or pre-flora-rule chunks.
- **No water callback.** The dyn scene has no `CWaterMap`, so splash and
  realtime reflection are off and no water surface is registered with a
  callback; anything that expects `CScene::getWaterCallback()` to be non-null
  must not be used for the dyn surface.
- **Static GPU programs.** `CWaterShape` water vertex programs are static GPU
  resources and block multiple driver instances: never instantiate dyn water
  in tools/tests that create several drivers (the game client is
  single-driver).
- **Shape availability.** If no candidate loads, the surface stays disabled
  and a single warning is logged; terrain, water voxels and swimming are
  unaffected (`isWaterPosition` does not depend on the renderer).

## Validation status

- Unit tests (`ryzom_dynworld_water_test`): fill range, synthetic
  chunk fill (dry/shoreline/deep), the unified water-mode flora rule (flooded
  columns plant only `onwater=surface|bed` entries, dry columns only
  `onwater=no` entries, flooded columns without a matching entry plant nothing,
  small flora filtered the same way), footprint/slope checks (4-sample ring,
  sub-voxel skip, water-level surface rule) and footprint spacing,
  extraction never yields a Liquid material, the LOD terrain-sample predicate,
  `isWaterPosition` for deep water, shallow water, land, dry columns and the
  body-height gate (within the entry drop = water, above it = land), and the
  shipped-environment terrain sampling above. Green.
- Move-collision tests (`ryzom_dynworld_move_collision_test`, 30 tests) green,
  including the bank-entry pair: a one-metre bank step into water is allowed,
  a tall rim over a water-filled hole is refused (`WalkingIntoWaterFromATallRimIsRefused`,
  the rim-snap regression test).
- `ryzom_dynworld_environment_definition_test` (10 tests): base config load,
  unified dry-default and tri-state `onwater=no|surface|bed` parse for flora
  and MicroLife, malformed entry rejection, placement/scale/footprint attrs
  and shipped cfg pins (merged lakes list, halved footprints, MicroLife mode
  counts). Green.
- Build: `ryzom_client` (Release) relinked after the underwater flora change;
  the relinked client was run and confirmed working (2026-12-13).
- First in-client run found the LOD downsampler manufacturing dense Liquid
  samples (`Voxel::getMaterial()` assertion in `CRegionSubMesh::bindBuffers`);
  fixed as described in "Terrain extraction guard" (client rebuilt, tests
  green). Re-run of the live validation is pending.
- In-engine underwater flora check (2026-12-13, user-validated): the lakes
  (`lacustre` biome) carries no bamboo/palmtree/lokness/mangrove/nenufly under
  water and shows kelp/sailtree/aquabole on the lakebeds; desert oases and
  forest/jungle ponds have no trees standing in the water; trees are still
  planted on dry ground at the shoreline; old cached chunks regenerated (version
  bump) without stale underwater trees.
- In-client visual/swim validation (coastline, reflections off, no land
  z-fighting, swim + surface float from gentle and steep shores) is still to
  be recorded here. **Body-height gate validated in-client (2026-12-14,
  user-tested)**: walking against a cliff rim above a water-filled hole now
  blocks as a wall — no snap into the water, no trap. Recovery of the
  pre-fix stuck character via the EGS console `Position` command
  (`docs/ShardRuntimeOps.md` § 9).
  Useful probes while doing the remaining checks: `dyn_water state` (surface
  created, source shape), `dyn_water offset <m>` (plane vs. terrain), and
  `dyn_floorheight` (column height) when looking for a basin in a dry biome.
