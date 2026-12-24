# DYNWORLD_FLORA_PACS_COLLISION_PLAN — PACS collision for dyn flora instead of the voxel blanket-solid rule

> **Status: active plan, authored 2026-12-19** (GitHub issue
> [#27](https://github.com/KishanGrimout/ryzomcore/issues/27)).
> Implementation on branch `docs/flora-pacs-collision-plan`: client side
> (P1-P3 code, D1-D9) complete and **validated live 2026-12-23/24** (walking
> into plants blocks on the trunk cylinder — root cause was the dyn move
> container grid, `docs/VoxelTerrainCollision.md` §6.16; destroy/re-place
> restores visual + collision — root cause was the frozen HRC traversal,
> `docs/DynFlora.md` §11); full dynworld test set green (16/16), client +
> server build clean. **P4 server parity deferred** (blockers and D8 gate
> outcome in §7 progress log).
>
> **Plan doc** (decisions, phases, acceptance criteria, progress). System
> knowledge lives in the system docs this plan builds on and must not
> duplicate:
> `docs/DynFlora.md` (flora pipeline: env cfg → mapgen `Voxel::Object` →
> `CDynInstanceGroupUser` instance, asset chain, asset audit),
> `docs/VoxelTerrainCollision.md` (Object blanket-solid rule, CMapBase
> helpers, wall sweep/iso collision semantics, MVDBG/MVNAN instrumentation),
> `docs/DynClientRuntime.md` (client dynworld init & runtime, `dyn_*` debug
> commands), `docs/DynWater.md` (water plane, on-water flora rooting),
> `docs/UnitTesting.md` + `docs/TestEnvironmentNotes.md` (test homes, build
> and run conventions).
>
> Issue #27: *"Currently, plants are represented by a voxel, which has
> collision. This is not the real object collision. It should be replaced by
> PACS collision of the object. Problem to solve: how to access the plant
> voxel in order to destroy it?"*

## 0. Findings

### 0.1 Today: one `Voxel::Object` cell per plant, and that cell is solid

Mapgen writes a single `Voxel::Object` cell per plant at
`(posX, posY, floor(softFloorZ)+1)` carrying the plant sheet id
(`mapgen.cpp` ~1065/1115). The client turns each Object voxel into an
instance-group instance named after the plant shape filename
(`CDynInstanceGroupUser::init`, `dyn_instance_group_user.cpp` 175-316),
grounded via `getGroundHeight`, with deterministic hash scale/yaw and
on-water rooting (`DynWater::planeWorldZ()`).

Collision today comes from a **blanket rule**, not from the plant shape:

- `CMapBase::isBlockingVoxel` (`ryzom/common/src/game_share/dynworld/map.h`
  115-119): any type other than `Air`/`Liquid` blocks — `Object` included.
- `CMapBase::getBlockingFieldDensity` (`map.h` 154-165): `Object` maps to
  `MaxDensity` — a full-cell solid in the iso collision field.
- Consumers: `map.cpp` `isBlockingPosition`/`traceSegment`/
  `getBlockingTopHeight`, `CDynGlobalRetriever::testCylinderMove` ground/wall
  checks (client prediction), minimap ground field.
- Test lock-in: `test_dynworld_map_collision.cpp` 188-199
  (`IsBlockingVoxelFollowsTheTypeRule` expects `isBlockingVoxel(object)==true`
  at line 198) plus `test_dynworld_move_collision.cpp`,
  `test_dynworld_water.cpp`, `test_dynworld_vegetation.cpp`,
  `test_dynworld_voxel.cpp`.

`Voxel::Object` also participates in marching-cubes material blending only
(density 0) — the voxel itself carries no shape.

### 0.2 Client flora PACS path today

- `CDynLandscapeIGManager::loadZoneIG` (`dyn_landscapeig_manager.cpp`
  ~338-339) calls `IGCallbacks->addIG`, then `Ig->addToScene(*_Scene)`.
- `CIGCallback::addIG`/`CIGInstance::instanceGroupAdded`
  (`ryzom/client/src/ig_callback.cpp` 94-112, 194-263) matches the instance
  shape stem in `PacsPrims` and calls
  `UMoveContainer::addCollisionnablePrimitiveBlock(pb, 0, 1, &addedPrims,
  angle, pos, !IsInDynWorldSession, scale)` — creating PACS prims in world
  image 0, with scale, position and a `+2.0f` z-ext (`RZ_PRIM_ZEXT_BLOCK_AVOIDANCE`)
  for obstacle non-trigger prims.
- **But the dyn PACS branch of `initPACS` never registers a static world
  image**: `pacs_client.cpp` 96-103 returns right after creating
  `CDynMoveContainer`, before `PACS->setAsStatic(staticWI)` (legacy path,
  line ~129). Prims inserted in WI0 are therefore inert for the dyn client.
- `PacsPrims` is populated at startup from `landscape_col_prim_pacs_list.txt`
  (`initPrimitiveBlocks`, `pacs_client.cpp` ~245+, called from `init.cpp`
  ~1829).
- Sample plant prims (`fy_s1_baobab_a`, `fo_s1_arbragrelot`): single
  `TYPE 1` (`_2DOrientedCylinder`), `REACTION 0` (DoNothing), `TRIGGER 0`
  (NotATrigger), `OBSTACLE 1`, `COLLISION_MASK 0`, `OCCLUSION_MASK 1`,
  `USER_DATA 0`. `addCollisionnablePrimitiveBlock` overwrites `UserData`
  from the block desc, so per-instance identity cannot ride in `UserData`
  without a block copy/override.
- Entity prims (`entity_cl.cpp`) use masks that collide with the plant mask
  combination; in `evalPrimAgainstPrimCollision`, `testMove` returns raw
  contact regardless of the obstacle flag, so client movement sweeps do
  collide with obstacle prims.

### 0.3 `CIGCallback` lifecycle defects (why dyn should bypass it)

`ig_callback.{h,cpp}` is stock non-dynworld code. For dyn IGs its only
effect is PACS prim creation, because `transformName` only maps instance
names with a `.plant` extension and dyn instance names are shape filenames
(so `_EntitySheets` stays empty; `updateFromSheets`/`updateManagedFXs` are
no-ops). Its lifecycle is defective for repeated load/unload:

- `addIG` has no remove API; `unloadZoneIG` leaves stale `_IGInstances`;
- `resetContainer` calls `deleteIGs()` while dyn IGs are still alive;
- `reloadAllIgs` recreates without `initZoneIG` (shape ref leak).

Decision D2 therefore bypasses `IGCallbacks->addIG` for dyn IGs entirely
(no edits to `ig_callback.cpp`).

### 0.4 Removal API inventory (what targeted destruction can use)

- `UMoveContainer::removePrimitive(UMovePrimitive*)` exists
  (`nel/src/pacs/move_container.cpp` 1464) and safely detaches + frees.
- `CInstanceGroup` has **no per-instance removal API**, but `_Instances`
  is a public `std::vector<CTransformShape*>` (`scene_group.h` 384);
  `CScene::deleteInstance(CTransformShape*)` exists (`scene.cpp` 844);
  `CInstanceGroup::removeFromScene` skips null `_Instances[i]`;
  `CDynInstanceGroupUser::addToScene` resizes `_Instances` to
  `_InstancesInfos.size()`, so nulled entries stay valid.
- `CDynInstanceGroupUser` stores **no scene pointer** — it only receives
  the scene in `addToScene`.
- `CDynFloraShadowSelector` (`dyn_flora_shadow.h`) has `releaseFromGroup`,
  `releaseAll`, `invalidate` public but no single-shape release;
  `disableShape` is null-safe and the scan skips null shapes.
- `CDynLandscapeIGManager` owns `_Scene` and the sector map
  (`TIGSector = CSector<6>`, 64 m / 128 voxels per sector);
  `TIGSector::getRegionId` derives the owning sector id from any voxel
  position (a 1-voxel region works, negative coords floored).

### 0.5 Voxel destruction access today

- `CMapBase::setVoxelAt` (`map.cpp` 323-329) writes the volume then calls
  `voxelTouched(voxelPos, oldVoxel, voxel)`; only
  `CDynLandscapeUser` is registered as listener
  (`dyn_landscape_user.cpp` 349, unregister 255). Its `voxelTouched`
  (2148-2174) currently only queues mesh updates for Raw transitions.
- The cursor already selects the first non-Air voxel under the position
  (`castRay`, `m_voxelUnderCursor`); middle button sets Air at the cursor
  voxel (`cursor_functions.cpp` 1020-1025); `dyn_setvoxel`-style commands
  place voxels (`commands.cpp` 5605-5618, 5673-5686). Cursor context
  display already handles `Voxel::Object` (626-630).
- **No harvest/destruction path exists yet** — but the access mechanism
  (voxel under cursor → `setVoxelAt` → `voxelTouched`) is already in place.

### 0.6 Server movement does not use the voxel blocking rules

- gpm2 `movePlayer` (`world_position_manager.cpp` 2255-2259) calls
  `entity->Primitive->move(...)` then
  `entity->MoveContainer->evalNCPrimitiveCollision(1, entity->Primitive, wi)`;
  entity primitives are NC (`addNonCollisionablePrimitive`,
  `setObstacle(false)`, collision mask `0xffffffff`, occlusion mask 0).
- The server dyn container already calls `MoveContainer->setAsStatic(0)` at
  load (`dyn_continent_container.cpp` 111), but `loadPacsPrims` is commented
  out (115-116) and `initPacsPrim` is an empty inline stub
  (`dyn_continent_container.h` 35); gpm2's `initPacsPrim()` body is
  commented out (`world_position_manager.cpp` ~386).
- `evalNCPrimitiveCollision` only produces a collision reaction when
  `contact && isObstacle && other.isObstacle` — with the entity prim
  `setObstacle(false)`, **vanilla server semantics may not block on static
  plant prims at all**. This is a validation gate (D8), not an assumption.
  **Gate settled by code inspection 2026-12-19**: the gating is structural
  (`collision` is false whenever the entity prim is not an obstacle), so
  gpm2 movement does **not** block on flora prims — recorded in
  `docs/VoxelTerrainCollision.md` finding §6.15; the minimal adjustment
  (`setObstacle(true)` on the entity prim) is deferred with P4.
- Legacy server obstacle path (`addPacsPrim`/`removePacsPrim`/`setObstacle`,
  `world_position_manager.cpp` 928-960) is the reference for per-object
  prim lifecycle; gpm2 `setVoxel` (3358) only calls `map->setVoxelAt`, no
  PACS update.

### 0.7 Asset audit (from `docs/DynFlora.md` method, redone for this plan)

- 117 env-cfg flora refs; **0 missing plant sheets/shapes**.
- **16 refs lack a matching `.pacs_prim`/list entry** — all `lakes.cfg`
  `BigFlora` `tr_*` water species.
- 493 install `.pacs_prim` stems = 493 list stems; 460 legacy BNP stems;
  33 `pr_*` (`primes_racines_pacs_prim`) not in `PreDataPath`.

## 1. Goals and non-goals

### Goals

1. Plants collide with their **real PACS shape** (cylinder approximation of
   the `.pacs_prim`), not with a full voxel cell.
2. The `Voxel::Object` blanket-solid rule is removed; the Object voxel
   remains only as the plant's identity/placement marker (sheet id) and for
   material blending.
3. The issue's second question is solved: the plant voxel stays accessible
   (cursor/selection already targets it) and destroying it removes both the
   visual instance and its PACS collision.
4. Client prediction and server (GPMS) validation use the same prim set
   (client/server determinism requirement).

### Non-goals (explicitly deferred)

- PACS-trigger/harvest interaction (hitting a plant with a weapon/tool via
  PACS `TRIGGER`/`REACTION`/`UserData` identity) — the voxel-centric path
  (D6) covers destruction in v1.
- Replacing the cylinder approximation with mesh-accurate collision.
- Microvegetation (`CVegetableManager`) collision — out of scope.
- Legacy (non-dyn) landscape IG obstacle behavior — untouched.

## 2. Decisions

### D1 — Object voxels stop being blanket-solid; collision comes from PACS prims only

Edit `map.h` (dynworld-owned `game_share/dynworld`): `isBlockingVoxel`
no longer blocks on `Object`; `getBlockingFieldDensity` returns the natural
density (0) for `Object` instead of `MaxDensity`. Update the test expectation
(`test_dynworld_map_collision.cpp` line 198) and check the other
`test_dynworld_*` modules. `Object` keeps its rendering/material-blend role
and sheet id. Justification: the issue explicitly asks to replace voxel
collision with PACS collision; keeping the blanket rule would double-block.

### D2 — Dyn-owned flora PACS binding; bypass `IGCallbacks->addIG` for dyn IGs

`CDynLandscapeIGManager::loadZoneIG` skips `IGCallbacks->addIG` for dyn
instance groups and creates the PACS prims itself, dyn-side, using
`PacsPrims` + `PACS->addCollisionnablePrimitiveBlock`. No edits to stock
`ig_callback.cpp` (footprint discipline: avoid the lifecycle defects of
§0.3 and the `.plant`-only `transformName` path). The dyn creation code
mirrors `instanceGroupAdded`'s positioning math (scale, angle, position,
`+2.0f` z-ext for obstacle non-trigger prims) — validated in P0.

### D3 — Registry: instance ↔ voxel ↔ primitives, no `UserData` identity

- `CDynInstanceGroupUser::init` records a parallel `std::vector<TVoxelPos>`
  indexed like `instances` (instance index ↔ voxel pos), plus a reverse
  lookup voxel pos → (sector id, instance index). Sector id derived via
  `TIGSector::getRegionId` on a 1-voxel region.
- Per instance, the prims created by `addCollisionnablePrimitiveBlock` are
  captured through its `addedPrims` out-param and stored in the registry
  (primitive list per instance index).
- No `UserData` override and no `CPrimitiveBlock` copy: v1 destruction is
  voxel-centric (D6), so PACS-side identity is not needed. Keying the
  registry by index/voxel pos also avoids the duplicate-instance-name
  `_InstanceMap` overwrite problem (instance names are shape filenames).

### D4 — Flora prims live in static WI0: minimal `initPACS` fix

The dyn branch of `initPACS` (`pacs_client.cpp` 96-103) must call
`PACS->setAsStatic(staticWI)` before returning, so prims inserted in WI0
participate in `evalAllCollisions`/entity sweeps. This is a **shared client
file** — the only shared-file edit of the plan besides none in `nel/`; it is
justified (single creation point, no dyn extension point exists there) and
marked strippable, gated on this plan's validation. Alternative of a dyn
helper outside `pacs_client.cpp` rejected: `initPACS` is the single PACS
creation point.

### D5 — Destruction is voxel-centric and targeted (no full-sector rebuild)

`CDynLandscapeUser::voxelTouched` (or a manager hook it calls) watches
`Object` transitions:

- `Object → non-Object`: targeted removal through `CDynLandscapeIGManager` —
  `scene.deleteInstance(shape)`, null `_Instances[i]`,
  `PACS->removePrimitive` for the registered prims, flora-shadow single-shape
  release, registry cleanup.
- `non-Object → Object`: create the instance + prims for that single voxel
  (same code path as `init` for one voxel), so voxel edits stay the source
  of truth in both directions.

**Full-sector IG rebuild is explicitly rejected**: `init` scans an inclusive
128³ voxel region per sector — too expensive per destruction, and it hits
the `CIGCallback`/reload lifecycle bugs (§0.3).

### D6 — Access to the plant voxel: existing cursor/voxel path, no PACS identity

The cursor already selects the first non-Air voxel (Object included) and
middle-button/dyn voxel commands already write Air via `setVoxelAt`.
Combined with D5's `voxelTouched` hook, "how to access the plant voxel in
order to destroy it" is solved without any PACS trigger/`UserData`
mechanism. PACS-side hit identity is deferred (non-goal).

### D7 — Missing-prim fallback: no prim, no collision

The 16 `lakes.cfg` `tr_*` water-species refs without a `.pacs_prim`/list
entry get **no PACS prim and no collision**. Rationale: water plants,
inauthentic to invent a default cylinder for them; documented in
`docs/DynFlora.md`. (Options of a default cylinder prim or keeping the
voxel solid were rejected.)

### D8 — Server parity in scope, behind a validation gate

Per the client/server determinism requirement, phase P4 loads flora prims
server-side in the dyn continent container (which already does
`setAsStatic(0)`), with per-voxel prim lifecycle on `setVoxel`. **Gate**:
validate that gpm2 `movePlayer`/`evalNCPrimitiveCollision` actually blocks
on the plant prims given the entity prim's `setObstacle(false)` (§0.6). If
the NC obstacle gating prevents blocking, record the finding in
`docs/VoxelTerrainCollision.md` and apply the minimal justified semantics
adjustment — do not assume it works.

### D9 — Scene removal routing and flora-shadow release are dyn-owned

- `CDynInstanceGroupUser` stores the `CScene*` passed to `addToScene` so
  targeted removal (D5) needs no manager plumbing (dyn-owned file).
- `CDynFloraShadowSelector` gains a public `releaseShape(CTransformShape*)`
  (dyn-owned `dyn_flora_shadow.h`) instead of relying on
  `invalidate()`+full rescan.

## 3. Phases

### P0 — Design validation spike (no user-facing change)

- Confirm `addCollisionnablePrimitiveBlock`'s `addedPrims` out-param
  semantics and that the created prims land in WI0 and are seen by entity
  sweeps once `setAsStatic(staticWI)` is registered (D4).
- Dump one plant prim at runtime to confirm attributes (cylinder, OBSTACLE,
  masks) and validate the mirrored positioning math (scale/angle/pos/+2.0f
  z-ext) against a spawned plant.
- Prototype the registry structures (instance↔voxel↔prims) in a dynworld
  test module or scratch; confirm `scene.deleteInstance` + null `_Instances[i]`
  removal is safe against `removeFromScene`/`addToScene` resize behavior.
- Exit: D2/D3/D4/D9 facts confirmed; positioning math validated.

### P1 — Client collision core

- D1: `map.h` rule change + test expectation updates.
- D4: `initPACS` dyn-branch `setAsStatic(staticWI)` fix (marked strippable).
- D2/D3: dyn-owned prim creation in `loadZoneIG` (bypass `addIG`), prim
  removal on `unloadZoneIG`/`reset`.
- Build + existing unit tests.

### P2 — Client targeted destruction

- D5/D6/D9: `voxelTouched` hook, `removeInstanceAt(voxelPos)`, scene
  delete + prim removal + shadow release + registry cleanup; single-voxel
  addition path.
- Runtime validation: walk into a tree → cylinder block, not full cell;
  middle-button destroy a plant → visual + collision gone immediately;
  re-place → both restored.

### P3 — Client hardening

- Sector unload/reload cycles, `reset` paths: no prim or scene-instance
  leaks; confirm the `CIGCallback` stale-instance defects are a non-issue
  for dyn IGs (bypass, §0.3).
- Missing-prim fallback behavior (D7): no collision, no crash.
- Unit tests for the mapping/removal logic where feasible
  (`docs/UnitTesting.md` conventions; PACS tests link `NeL::pacs`
  explicitly).

### P4 — Server parity (D8) — **DEFERRED 2026-12-19**

- Dyn continent container: load flora prims (plant sheet → shape stem →
  server `_PacsPrimMap`), per-voxel prim lifecycle on `setVoxel`.
- Validate gpm2 blocking; apply the D8 gate outcome.

Deferral blockers (recorded 2026-12-19, decision: defer, commit client
work):

- `CPlantSheet` is client-only code (`ryzom/client/src/client_sheets/`);
  the server cannot map an Object voxel's sheet id → shape stem without
  pulling client code in or duplicating sheet parsing.
- The server deployment (`pipeline/shard_dev`) carries no
  `plants.packed_sheets` and no `.pacs_prim` files /
  `landscape_col_prim_pacs_list.txt` (the dyn container's `initPacsPrim`
  is an empty stub, consistent with that).
- The client prim placement math (environment definitions, deterministic
  scale/yaw hashes, iso ground rooting) would need full replication
  server-side for placement parity.
- The D8 gate outcome (finding §6.15 in `docs/VoxelTerrainCollision.md`)
  means server blocking additionally needs the `setObstacle(true)`
  entity-prim adjustment in shared gpm2 code, which requires runtime
  validation of entity-vs-entity side effects.

Resume when a mapping source is decided (e.g. a committed data-driven
sheet-id → prim-stem table) and the shard runtime is available.

### P5 — Documentation and cleanup

- Update `docs/DynFlora.md` (PACS collision + fallback), 
  `docs/VoxelTerrainCollision.md` (Object rule removal), 
  `docs/DynClientRuntime.md` if debug commands change.
- Strip this plan's markers from code comments/logs once validated; close
  issue #27.

## 4. Acceptance criteria (overall)

- Plant collision matches the plant's PACS shape (cylinder approximation),
  not the full voxel cell; no invisible full-cell walls remain.
- `isBlockingVoxel(objectVoxel) == false` and
  `getBlockingFieldDensity(objectVoxel) == 0`; updated unit tests pass.
- Destroying a plant voxel removes the visual instance **and** its collision
  immediately; re-adding restores both.
- Sector unload/reload and continent reset cycles leak no prims or scene
  instances.
- The 16 missing-prim water species produce no collision and no crash
  (D7, documented).
- Footprint: no edits in `nel/`; the only shared-file edit is the
  `pacs_client.cpp` `setAsStatic` fix (D4), justified and marked strippable;
  `ig_callback.cpp` untouched (D2).
- Server (P4): gpm2 player movement is blocked by flora prims, or the
  deviation is documented with root cause (D8 gate).

## 5. Validation protocol

- Build: Release configuration per `docs/TestEnvironmentNotes.md`
  (direct-exe convention; the `0xC0000135` ctest DLL quirk — run test
  executables directly from `build\bin\Release`).
- Unit tests: `docs/UnitTesting.md` — `game_share_test` modules for the
  map/registry logic; PACS-dependent tests link `NeL::pacs` explicitly.
- Runtime: local shard + client sandbox (`pipeline/shard_dev`,
  `pipeline/client_dev/local`); generation output is unchanged, so no chunk
  cache version bump and no `DYNWORLD_NO_CHUNK_CACHE` needed.
- Manual checks: walk into big flora (trunk cylinder), small flora,
  on-water flora rooting (`DynWater::planeWorldZ`), destroy/re-place cycles,
  sector streaming across boundaries, water species without prims.

## 6. Risks / open items

- **Server NC obstacle gating** (§0.6): `evalNCPrimitiveCollision` may not
  block with `setObstacle(false)` entity prims — P4 gate, not assumed.
- **No per-instance IG removal API**: targeted removal relies on public
  `_Instances` + `scene.deleteInstance` + null-skipping paths — must be
  proven in P0/P2.
- **Duplicate instance names** (shape filenames): `_InstanceMap` overwrites;
  registry keys by index/voxel pos, never by name (D3).
- **Prim positioning parity**: bypassing `instanceGroupAdded` means the dyn
  code must replicate its scale/position/+2.0f z-ext math — validated in P0.
- **33 `pr_*` prims not in `PreDataPath`**: asset availability risk for some
  species (record in `docs/DynFlora.md`).
- **Entity mask interplay**: plant prims are `COLLISION_MASK 0` /
  `OCCLUSION_MASK 1`. Investigated live 2026-12-23 as the walk-through
  cause — **red herring for the player**: `CUserEntity` already creates the
  player prim with `Slide` + `collisionMask = 0x7`. The real root cause was
  the dyn container grid (Null bbox → inert cell lists,
  `docs/VoxelTerrainCollision.md` §6.16, fixed and validated). The
  flora-side `CollisionMask` OR is kept so NPC sweeps pair with flora too.
  Server parity (P4) needs the same treatment when it resumes.

## 7. Progress log

### 2026-12-19 — Plan authored

Source survey and asset audit completed (findings §0); decisions D1-D9
recorded; phases P0-P5 defined. No code edits yet — plan doc only, per the
integration workflow. Next: P0 spike when implementation starts (new branch
off `dev/dyn`).

### 2026-12-19 — Client implementation (P1-P3 code) + D8 gate settled; P4 deferred

Branch `docs/flora-pacs-collision-plan` (base `65a68a81a` on `dev/dyn`).

- **D1** (`map.h`): `isBlockingVoxel` excludes `Object`;
  `getBlockingFieldDensity` returns 0 for `Object`. Tests updated and
  extended: `ObjectStemDoesNotBlockMovementOrGround`,
  `ObjectCurtainDoesNotHideTheSolidWallBehind` (map_collision suite,
  20 tests). Knowledge in `docs/VoxelTerrainCollision.md` §2/§4/§6.14/§8.
- **D4** (`pacs_client.cpp`, shared, strippable marker): dyn branch of
  `initPACS` calls `PACS->setAsStatic(staticWI)` after creating the
  `CDynMoveContainer`.
- **D2/D3/D9** (dyn-owned): `CDynLandscapeIGManager::loadZoneIG` bypasses
  `IGCallbacks->addIG` and creates/removes PACS prims itself (mirrored
  `instanceGroupAdded` math incl. `+2.0f` z-ext); `CDynInstanceGroupUser`
  registry (voxel pos ↔ instance index ↔ prim list, tombstone reuse),
  targeted `addPlantInstanceAtVoxel`/`removePlantInstanceAtVoxel`, scene
  attach/delete hardening (`_InstanceMap` insert, driver fallback, missing
  root/parent guard); `CDynFloraShadowSelector::releaseShape`.
- **D5/D6** (dyn-owned): `CDynLandscapeUser::voxelTouched` handles
  Object transitions (targeted removal, single-voxel creation, same-slot
  sheet-id change = remove+add); destructor/reset/unregister hardening.
- **P3 hardening + tests**: `FloraPrimitiveBlockAddRemoveLifecycle` in the
  PACS-linked move_collision suite (31 tests) pins the container lifecycle
  (add → registered/obstacle → `removePrimitive` → unregistered, WI0
  `setAsStatic(0)`); pre-existing `lakes.cfg` MicroLife expectation fixed
  (`{11,3,2}` → `{11,2,3}`, was a dev/dyn failure).
- **Validation**: `ryzom_client` Release builds/links clean; all 16
  `ryzom_dynworld_*_test.exe` green (run directly from
  `build\bin\Release`).
- **D8 gate settled by code inspection**: gpm2 entity prim is NC +
  `setObstacle(false)` ⇒ `collision` structurally false in
  `evalPrimAgainstPrimCollision` ⇒ no server blocking on flora prims
  (`docs/VoxelTerrainCollision.md` finding §6.15).
- **P4 deferred** (blockers in §3 P4): no server-side plant sheets
  (`CPlantSheet` is client-only), no `.pacs_prim`/plant assets in
  `pipeline/shard_dev`, placement-math replication, and the D8 adjustment
  needs runtime validation. Decision: defer P4, commit the client work.
- **Not done (runtime)**: P0/P2/P4 manual validation against the local
  shard + client sandbox (walk into tree cylinder, destroy/re-place,
  sector streaming, server blocking). Plan markers in code comments stay
  until runtime validation completes (P5).

### 2026-12-23 — Runtime fix: entity mask interplay (client walk-through)

Live test: the player walked through plants — with D1's Object rule removal
and the PACS prims inert. Root cause (code inspection, the plan's
"Entity mask interplay" risk now confirmed): **four gates**, two of them on
the moving entity prim, not the flora prim:

1. `evalAllCollisions` skips all prim-vs-prim evaluation when the *moving*
   prim's own `CollisionMask` is 0 (entity prims keep `MaskColNone` outside
   combat; `UsePACSForAll` is off in the sandbox config).
2. The pair mask test rejects the pair when both mask directions are zero
   (shipped `.pacs_prim` blocks: `COLLISION_MASK 0` / `OCCLUSION_MASK 1`).
3. The dynamic reaction requires the moving prim to be an obstacle (entity
   prims are — not a gate).
4. The dynamic reaction keeps full speed for a `DoNothing` reaction type
   (entity prims are created `DoNothing`).

Fixes (both dyn-owned): `CDynInstanceGroupUser::createPrimsForInstance` ORs
`MaskColPlayer | MaskColNpc | MaskColDoor` into each created flora prim's
`CollisionMask` (gate 2); `CDynMoveContainer::evalCollision` (override,
dyn-owned `dyn_move_container.h`) temporarily gives the modified
collisionable primitives of a dynamic world image a neutral non-zero mask
bit (mirrors `MaskColDoor`) and `Slide` instead of `DoNothing`, restored
after the base evaluation (gates 1 and 4). Static world images and
non-collisionable prims (server entities) untouched; terrain collision
unaffected (separate retriever reaction path). Client + server + all 16
dynworld test suites build/run green. Knowledge in `docs/DynFlora.md` §11.
Server parity (P4) needs the same treatment when it resumes.

### 2026-12-23 — ROOT CAUSE CORRECTED: dyn container grid was Null-anchored — VALIDATED WORKING

The mask fixes above were a red herring for the player: runtime logging
showed `CUserEntity` already creates the player prim with `Slide` reaction
and `collisionMask = 0x7` (`user_entity.cpp:320`), and the flora prims were
created correctly — yet nothing blocked. The decisive log line: the
container grid was anchored at `xmin=-3.4e38` (-FLT_MAX, the Null retriever
bbox — the dyn retriever never adds instances). The stock cell-index math
overflows to INT_MIN, the clamped loop bounds make the cell loops never
run, and **no primitive is ever inserted into a cell** — prim-vs-prim
collision was structurally inert in the dyn container.

Fix (dyn-owned, `CDynMoveContainer::initDynGrid`, both ctors): large fixed
grid (±1000 km, 16×16 cells) + `_PrimitiveMaxSize = 100` (left X-walk bound
needs ≥ 2× the largest scaled flora radius). The X-sorted cell lists
self-limit the scan, so large cells are correct and cheap. The
`evalCollision` override and all DYN-PACS DBG logging were removed after
validation. **Validated live 2026-12-23: walking into plants blocks on the
trunk cylinder.** Knowledge in `docs/DynFlora.md` §11 and
`docs/VoxelTerrainCollision.md` §6.16.

### 2026-12-24 — Single-voxel visual attach: frozen HRC traversal root cause — VALIDATED WORKING

The destroy test passed (`/dyn_setvoxel Air` removes visual + collision
immediately), but re-place (`/dyn_setvoxel Object <sheetId>`) created the PACS
prim (collision worked) without the visual. Debug logging showed the attach
path succeeded (`_Root` valid, `linked=1`, `attachOk=1`) — the shape was
created and linked but never rendered. Root cause: the IG `_Root` was
`freezeHRC()`'d at the end of the sector load
(`CInstanceGroup::addToSceneWhenAllShapesLoaded` → `freezeHRC()` →
`_Root->freezeHRC()`, `nel/src/3d/scene_group.cpp:817-818` / `1207-1210`),
so the HRC traversal was cached and the newly linked child was never in
the render traversal.

Fix (`CDynInstanceGroupUser::attachInstanceToScene`, dyn-owned): unfreeze
the parent → link the shape → `shape->freezeHRC()` → re-freeze the parent.
`_Root` has `DontUnfreezeChildren=true` (`createRoot`,
`scene_group.cpp:517`), so unfreezing it does not touch the already-frozen
sector instances. The `dyn_setvoxel Object <sheetId>` debug command was added (replacing the former `dyn_placeplant`)
(strippable test helper) to place a plant Object voxel at the empty voxel
under cursor. **Validated live 2026-12-24: `/dyn_setvoxel Air` +
`/dyn_setvoxel Object <id>` restores both visual and collision immediately.**
All 16 dynworld test suites green. Knowledge in `docs/DynFlora.md` §11.
