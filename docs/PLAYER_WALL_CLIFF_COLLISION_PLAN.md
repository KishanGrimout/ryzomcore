# Player blocking on dynworld terrain — plan for GitHub issue #2

Issue: <https://github.com/KishanGrimout/ryzomcore/issues/2> — "Players should be blocked
by walls and cliffs". Currently the player is just placed on the terrain surface, no
matter the height; steep terrain is climbed instead of blocking.

Status: **Milestone M1 reached 2026-11-08; B7 (iso-level semantics) implemented
2026-11-23; mesh alignment + radius-aware wall sweep 2026-11-25; lateral ground blend +
cliff-lip support 2026-11-26; walkable-slope climb fix 2026-12-01** — B1 + B2 validated
in-engine (a client session walks flat ground and downslopes free, walls block head-on
with slide). B7 replaced the quantized cell/density-fraction ground with the
marching-cubes threshold crossing (continuous z, no walk bumps) and the cell-solidity
sweep with the iso blocking field (sub-threshold sheets no longer block). The 2026-11-25
follow-up removed the half-voxel render/collision sampling offset (no more float above
the mesh, no late wall contact), made the wall sweep radius-aware (centre + 8
body-radius rays, no more silhouette penetration) and fixed the stuck-flush-against-wall
case (only contacts opposing the move block). The 2026-11-26 follow-up removed the
remaining smooth-ground jitter (bilinear lateral ground blend) and refuses moves into
columns with no iso surface (no more walking on air past a cliff lip). Details:
`docs/VoxelTerrainCollision.md` §8.4. Integration roadmap:
`docs/LEGACY_DYNWORLD_INTEGRATION.md`.

**Paused 2026-12-01.** The walkable-slope climb fix landed and is live-validated
(follow-up section below), B0 and B5 are closed, B8 is dropped. Remaining work (B3 `doMove` clamp, B4 client UX,
B6 tuning/perf/cleanup) reopens as separate tasks; the plan checkboxes and the
open decisions in §6 stay as the handoff.

## Reference documentation

- `docs/VoxelTerrainCollision.md` — **system doc** for this plan's subject: system
  architecture, move semantics, ground-height invariants (do-not-regress list),
  instrumentation registry (`MVNAN`/`MVDBG*`), findings catalog, tests. Read it before
  touching collision code; this plan only tracks decisions and phases.
- `docs/TestEnvironmentNotes.md` — validation environment quirks (`0xC0000135` ctest
  DLL issue, direct-exe convention) referenced by phase validations below.
- `docs/DynClientRuntime.md` (§Debug command catalog, §4 movement: `g_noSnap`) —
  referenced by B4's client-UX work.
- `docs/LegacyAssetInventory.md` — legacy tree survey/background (source working copy,
  legacy assets, external ANL/PolyVox checkouts).

## Milestone log

- **M1 — 2026-11-08** (branch `dev/dyn`): GLM "walking is not teleported/clipped anymore".
  In-engine: flat walk + gentle downslopes free; wall/cliff contacts produce descs.
  23 unit tests green (12 move-collision + 11 map-collision + whole dynworld exe set
  exit 0). Fixes landed on the road there (all found in client sessions, root causes and
  invariants documented in `docs/VoxelTerrainCollision.md` §§3/6):
  1. `getMeanHeight` climb/descent paths unify on the surface voxel (the climb path
     used to read one voxel high → two-voxel phantom drops);
  2. density `+=` + floor quantization restored (a subtract experiment re-buried the
     ground and re-armed the phantom);
  3. `CMapBase` converters scale sector origins by `SideSize` (were
     `SideSizeInVoxels`: every nonzero sector sampled 2 sectors off);
  4. `getVoxelAt` floors per axis (was the truncating `CVectorI` path: the whole
     negative-y half of the world read the NEIGHBORING column — the final root
     cause of the invisible walls);
  5. both ground-search loops in `getMeanHeight` bounded (`4·SideSizeInVoxels`) —
     an empty column used to hang the client.
  Kept instrumentation (strip at B6): `MVNAN:` guards (3 sites), `MVDBG/2/3/4` probes
  in `testCylinderMove`.
- **Known residuals after M1** (next milestones): visual penetration up to ~half a
  voxel where the surface sheet is thin (the quantized snap floors the density
  fraction; M2 candidate: density-fraction standing height); wall silhouette
  penetration (~radius) + thin-wall pass-through (the sweep is a center-point
  column; M2/M3 candidate: real cylinder or side-offset spans, plan §2 note).
  2026-11-08 investigation added the semantic root for all of these — the collision
  model is cell/density-fraction based while the visual mesh is a marching-cubes
  level set; see `docs/VoxelTerrainCollision.md` §8 and the open decision in §6
  below (iso-level semantics vs mesh reuse).
  - *Resolution (B7, 2026-11-23):* the quantized density-fraction ground + cell-solidity
    sweep were replaced by iso-level semantics, removing the thin-sheet phantom
    blocking and the quantized snap bumps (continuous z). The residual half-voxel
    render/collision sampling offset was fixed 2026-11-25 (collision samples the field
    at the render's integer positions), and the wall silhouette penetration was fixed
    by the radius-aware sweep (centre + 8 body-radius rays); both documented in
    `docs/VoxelTerrainCollision.md` §8.4. Thin-wall pass-through at a grazing angle is
    the remaining wall residual.
- **2026-12-01** (branch `dev/dyn-cliff-edge-walkability`): walkable-slope climb fix —
  the wall sweep compared a raw column blocking top against the blended start ground,
  so a ~41.5° walkable slope could be descended but not climbed. A hit is now also
  excused when its top stays within `g_WalkableGroundDelta` of the blended ground 0.1 m
  before the contact (details: `docs/VoxelTerrainCollision.md` §2 / invariant 3 /
  §6.13). Regression tests in the new `CSlopeMap` fixture (45° accepted, 63° refused);
  move-collision suite 23/23, full dynworld set green, client rebuilt; live-validated
  the same day (the slope is climbed up and down normally). Plan status:
  B0 closed (superseded), B5 closed (confirmed in play), B8 dropped (won't do); plan
  paused, remaining B3/B4/B6 reopen as separate tasks.

## 1. Verified current behavior (audit findings, 2026-11-07)

> Audit baseline for the plan (kept as the "before" record). The living documentation of
> what is implemented NOW is `docs/VoxelTerrainCollision.md` — §1 where the system lives,
> §2 move semantics.

In dyn sessions both sides use the dyn PACS stack, whose move functions are stubs:

- Client plugs in `CDynRetrieverBank` / `CDynGlobalRetriever` / `CDynMoveContainer`
  (`ryzom/client/src/pacs_client.cpp:96-103`). Server does the same
  (`ryzom/server/src/server_share/dynworld/dyn_continent_container.cpp:57-98`).
- `CDynGlobalRetriever::getMeanHeight()` (`ryzom/common/src/game_share/dynworld/dyn_global_retriever.cpp:357-407`)
  climbs out of solid voxels step-by-step, then interpolates by `Voxel::Density`.
- `CDynGlobalRetriever::doMove()` (`dyn_global_retriever.cpp:419-455`) ignores the
  horizontal segment entirely: it just evaluates height at the requested (x,y) and
  returns it — stepping "into" a cliff teleports the player on top of it.
- `CDynGlobalRetriever::testCylinderMove()` (`dyn_global_retriever.cpp:651-655`) returns
  an always-empty collision list → no rejection ever fires on either side.
- Movement is client-authoritative: client predicts with local primitives, sends
  `POSITION` (`user_entity.cpp:1701-1727`), FE routes it to GPMS
  (`frontend_service/id_impulsions.cpp`), GPMS `cbClientPosition` →
  `CWorldPositionManager::movePlayer()` (`ryzom/server/src/gpm2_service/world_position_manager.cpp:2111-2318`)
  which only clamps speed. Because the dyn `doMove` returns the requested position
  verbatim, `finalPos == targetPos` always → the existing divergence-correction channel
  (`> 1 m` ⇒ mirror-correct + `TP:CORRECT` bury message, lines 2278-2317) never fires.
- Client-side prediction guard exists and works against a real server sim:
  `CUserEntity::checkPos()` (`user_entity.cpp:1769-1879`) runs the same move on a
  `_CheckPrimitive` and reverts to `_LastPositionValidated` when positions diverge.
- Vanilla NeL PACS chain-based collision (`nel/src/pacs/global_retriever.cpp`
  `findCollisionChains` / `testMovementWithCollisionChains`) is bypassed on dyn
  continents; dyn IG prims are deliberately non-collisionable (`ig_callback.cpp:219`, system doc §1).
- Source data available for a collision test: `Voxel::Type` (`Air=0 / Object / Liquid /
  Raw` — solid = not Air, this is what `isValidPosition` checks),
  `Voxel::Density`, and the marching-cubes gradient normal already computed in
  `CMapBase::castRay()` (`ryzom/common/src/game_share/dynworld/map.cpp:279-287`,
  `PolyVox::computeCentralDifferenceGradient`). `castRay` and `getVoxelAt` compile on
  both client and server (same `SRC_DYNWORLD` lib in `game_share/CMakeLists.txt`).

## 2. Design direction

> The current implemented semantics (B1/B2) are documented in
> `docs/VoxelTerrainCollision.md` §2; this section records the design rationale.

Implement a real move test **inside `CDynGlobalRetriever`** (`testCylinderMove` +
`doMove`), not in gpm2 service code. Rationale: the same classes run on client and
server, so one implementation gives client prediction, GPMS server simulation, and the
existing `> 1 m` / `TP:CORRECT` correction + `checkPos()` rollback machinery for free.

Collision model (voxel-grid queries, no mesh extraction per move):

1. **Ground/walkability** — the move is walkable when the destination ground stays
   within one voxel of the start ground (climb up/down 1 voxel only), whatever the
   local slope or voxel density; anything steeper blocks (decided 2026-11-07, user:
   the earlier 45°-slope/gradient-normal model felt clumsy — replaced by this pure
   height rule; the blocked desc's normal simply opposes the move).
2. **Walls/overhangs** — sweep the horizontal segment with a voxel DDA (Amanatides &
   Woo) sampling solidity at body-height spans (feet + chest, a real cylinder
   approximation can come later). First solid voxel hit ⇒ stop the move at the hit
   point, compute the blocking face normal, and **project the remaining movement onto
   the wall plane** (slide); return a collision desc so
   `evalNCPrimitiveCollision`/`movePlayer` sees the event
   (slide-along decided 2026-11-07, user).
3. **Step allowance** — permit auto-step of at most one voxel
   (`TLoadingSector::VoxelSize`) so small bumps/stairs are climbable; anything taller
   is a wall (decided 2026-11-07, user).
4. **Ceiling/tunnels** — reject the move if the *target* position is solid at body
   height (today `getMeanHeight` would instead teleport the player onto the roof).
5. **Solids** — any non-`Air` voxel at body span blocks; `Voxel::Liquid` is
   non-blocking (wading). No special-casing of `Object` voxels in v1 (blanket-solid
   rule; see §6).
6. **Walkable-slope threshold** — none since 2026-11-07: the ground rule is a pure
   1-voxel rise/fall check (see 2.1); no slope-cosine test, no gradient normal in
   the move path.

Keep `getMeanHeight` as the z provider; collision decides the accepted (x,y).

> Mesh-consistency note (2026-11-08, user): the cell/density-fraction queries above
> do **not** reproduce the rendered marching-cubes surface (threshold
> `MaxDensity/2` interpolated between voxel centers — thin sheets below the threshold
> are invisible yet block, wall faces sit off the cell boundary). Options (iso-level
> collision semantics now / mesh reuse on GPMS as a reserve, feasibility verified
> piecewise) are analyzed in `docs/VoxelTerrainCollision.md` §8; the decision is
> tracked in §6 below. The "keep getMeanHeight as z provider" division of labor holds
> in every option: the mesh is only a shell and cannot answer "am I inside solid" /
> recover a buried entity, the grid climb path can.

## 3. Phases

- [x] **B0 — Baseline.** Closed 2026-12-01 as **superseded**: no standalone baseline note
      was written, but the behavior it was meant to record is captured by the later live
      sessions and their findings (flat walk free, cliff teleport, tunnel pass-through —
      `docs/VoxelTerrainCollision.md` §§2/6), and B1/B2 shipped against that diagnosis.
- [x] **B1 — Query helpers (no behavior change).** Done 2026-11-07 on
      `integration/legacy-dynworld`: added to `CMapBase`
      (`ryzom/common/src/game_share/dynworld/map.{h,cpp}`):
      - `isBlockingVoxel()` static rule (non-`Air` and non-`Liquid` block; blanket
        `Object` rule), `isBlockingPosition()`,
      - `traceSegment()` — Amanatides & Woo DDA over the voxel cells of a segment,
        returning the first blocking voxel (`TSegmentHit`: `m_t` segment param,
        `m_voxelPos`, outward `m_faceNormal`; embedded start ⇒ `m_t = 0`, no normal),
        double-precision voxel space with per-axis `floor` (not the truncating
        `CVectorI` float path), region read-locked like `castRay`,
      - `getGroundNormal()` — same ground search walk as
        `CDynGlobalRetriever::getMeanHeight` (climb out of non-Air / descend to first
        non-Air, liquids stop the descent), bounded by
        `searchMaxVoxels` (default `4 * SideSizeInVoxels`), then a central-difference
        density gradient over the 6-neighborhood (same density semantics as
        `MarchingCubesController`), flipped outward (flat floor ⇒ `(0,0,+1)`), with a
        flat fallback when the gradient cancels.
      Tests: `ryzom/tools/server/test_modules/game_share_test/test_dynworld_map_collision.cpp`
      (11 tests: rule matrix, air sweep, wall face + `t`/normal, embedded start,
      liquid pass-through with solid behind, vertical-sweep axis, flat-ground normal,
      step-edge 45° normal, bounded miss, water-top stop), registered as
      `ryzom_dynworld_map_collision_test` in the game_share_test CMakeLists.
      Validation (Release): all 11 pass; whole dynworld test set passed
      (map_cache 2, voxel 4, noise 3, mapgen_params 2, environment_definition 1,
      disk_file_db 5, deferred_command 5, map_sector 10, scenario parser 10 — passed
      on first direct run); `ctest`-launched unrelated exes (`nel_misc_test`,
      scenario parser flaky) fail with `0xC0000135` DLL-not-found — pre-existing
      PATH/loader environment quirk, see `docs/TestEnvironmentNotes.md`. B0 runtime baseline still
      pending (needs a client run).
      Next: B2 (`CDynGlobalRetriever::testCylinderMove` for real) consumes exactly
      these three helpers; constants (walkable cos 0.7, 1-voxel step) live in B2/B3.
- [x] **B2 — `testCylinderMove` for real.** Done 2026-11-07: implemented in
      `CDynGlobalRetriever::testCylinderMove`
      (`ryzom/common/src/game_share/dynworld/dyn_global_retriever.cpp`): horizontal
      move only; ground walkability = the destination ground stays within one
      voxel of the start ground (climb up/down 1 voxel only — simplified the
      same day with the user: the earlier `moveLen * slope-ratio + 1 voxel`
      model plus the gradient contour normal felt clumsy in play;
      `getGroundNormal` no longer used by the move test); wall sweep of the
      3 body cells above the feet cell via
      `traceSegment`, hits whose voxel top is within one voxel of the destination
      ground treated as terrain rise (auto-step zone) rather than a wall; wall descs
      carry the face normal + hit `t`, ground descs the move opposed head-on,
      contact time 0 (an immediate
      rejection: a contact at the window end makes the PACS reaction's
      `DIST_BACK/(dt − ContactTime)` push-back explode `_Speed` to inf/NaN —
      found in the client session, see `docs/VoxelTerrainCollision.md` §2); all descs use
      `CSurfaceIdent(-1,-1)` (unresolvable through
      `getSurfaceById` ⇒ PACS treats the contact as a wall and slides).
      Tests: `ryzom/tools/server/test_modules/game_share_test/test_dynworld_move_collision.cpp`
      (8 tests: flat free, wall face contact with `t`/normal, 1-voxel auto-step
      accepted, 1 m face blocked at tick distance, cliff foot blocked, ledge edge
      no-fall, liquid free wade, liquid pass-through blocking at the solid behind),
      target `ryzom_dynworld_move_collision_test` (links `NeL::pacs` — NOT
      propagated by `Ryzom::gameshare`). Validation (Release, direct exes from
      `build\bin\Release`): 8/8 pass; whole dynworld set green (51 tests, 10 exes,
      all exit 0). Caveats discovered while validating: (1) use `fabsf`, not
      `fabsl`, on floats (compile-clean but wrong type); (2) deterministic
      pre-`main` process deaths (exit 127 = the environment's `0xC0000135`
      loader-quirk signature with zero output) appeared on some freshly linked
      exes — including a mid-flight sed-mangled test body — while older exes in
      the same shell still passed; after cleanly rewriting the test body the
      whole suite passes. Never diagnose the collision logic from a mangled
      intermediate edit: rewrite cleanly and re-run before trusting a crash
      signal.
      Follow-up fix (found in a client session, same day): invisible collisions on
      gentle downslopes — `getMeanHeight`'s climb-out path (input z inside a
      partial surface voxel) returned the first *Air* voxel base (surface base +
      1 voxel) while the descent path returned the surface voxel base, so a
      one-voxel descent was compared as a two-voxel drop and the ground rule
      phantom-blocked. Both paths in `getMeanHeight` now end on the surface voxel
      (descent + density epilogue run unconditionally, see§2.1 semantics);
      `getGroundNormal` already stepped back onto the surface voxel and is
      unchanged. Regression test `GentleOneVoxelDownslopeIsNotPhantomBlocked`
      added (9/9; full dynworld set green). Details in `docs/VoxelTerrainCollision.md` § 6.
      Follow-up 2 (same day): an experiment that subtracted the density term
      and commented out the floor quantization (auto-step doubled to 2
      voxels) reintroduced phantom blocks: the sunk ground read put the
      sweep's feet cell onto the start surface voxel (embedded t=0 hit) and
      descents pushed the start ground top outside the auto-step zone
      anchored on the end ground. Density is `+=` and the quantization is
      back; `g_AutoStep` stays 1 voxel (plan §4.2). New regression
      `GentleFullVoxelDownslopeIsNotPhantomBlocked` (10/10; set green).
      Follow-up 3 (2026-11-15, live client session at sector `(661,-1063,1)`):
      invisible walls on gentle UPHILLS in any sector with `z != 0` — the
      sweep's `hitTop` was computed from the GLOBAL hit voxel z and compared
      against the sector-LOCAL `endGroundZ`, so in a z=1 sector every rising
      surface sheet (partial-density Raw, d33/d6 in the live log) outran the
      auto-step zone and wall-blocked. Fixed by translating the hit back into
      the sector frame (`m_voxelPos.z − sectorZ·SideSizeInVoxels`, InvalidId
      short-circuits to no origin). Regressions
      `OneVoxelRiseSheetInZShiftedSectorIsAutoStepped` +
      `BodyHeightWallInZShiftedSectorStillBlocks` (14/14; full dynworld set
      green, `ryzom_dynworld_vegetation_test` included — needs the redist dirs
      on PATH, see `docs/TestEnvironmentNotes.md` § 1). Details in
      `docs/VoxelTerrainCollision.md` § 6 (finding 6). Earlier same-day
      suspicion of flora/Object voxels as the blocker was disproved by the
      live MVDBG3/4 profiles (the hit voxels were the surface sheet, not
      `Object` billboards).
- [ ] **B3 — `doMove` respects blocking.** Stop at the first collision event, clamp
      the accepted segment, z = `getMeanHeight(accepted)`; keep the code path minimal
      and shared.
- [ ] **B4 — Client UX.** Investigate `g_noSnap` (hard-disabled visual snap,
      `entity_cl.cpp:1628,1698-1699`, toggle command `dyn_snap` in
      `commands.cpp:5392-5395`): decide whether to keep it disabled (PACS z is
      authoritative) once movement is blocked. Decide ledge-fall behavior (see open
      questions).
- [x] **B5 — Server validation.** Closed 2026-12-01: **confirmed in play** (user
      observation) — when the server disagrees with a move, the reposition happens
      correctly. No code change needed. Not separately instrumented: the per-path
      assertion (`movePlayer` finalPos ≠ targetPos ⇒ `TP:CORRECT`, ring `checkMove` at
      `move_checker.cpp:172-174`) was not wired; it stays an option if a divergence bug
      ever surfaces.
- [ ] **B6 — Tuning, perf, cleanup.** Constants in a config layer (continent cfg or
      `client_default.cfg`-style); measure per-tick query cost (map reads race with
      generation — see issue #4 contention); strip temp logs per §5; update roadmap.

Out of scope for v1 (decided 2026-11-07, user: no falling/gravity):
jumping/gravity impulses, ledge falls and vertical motion of any kind, collision with
NPC/primitive-based collision content (vanilla trag prims), creature-collision
authoring — file later issues if they surface.

Proposed phases (2026-11-08, **B7 committed and implemented 2026-11-23**; analysis in
`docs/VoxelTerrainCollision.md` §8):

- [x] **B7 — iso-level collision semantics (Option A).** Replaced the
      base+density-fraction quantized ground and the cell-solidity sweep with
      threshold-field queries sharing `MarchingCubesController` semantics
      (`IsoThreshold = MaxDensity/2`; crossing interpolated between the surface solid
      cell and the non-solid cell above; wall blocking decided by a sub-threshold →
      solid crossing between the previous and entered DDA cells, `t` refined by
      `tInterp`; floor quantization dropped; `Object` voxels stay explicit cell solids
      via the blocking field). Absorbs the M2 candidate "density-fraction standing
      height" (residual 1) and the sub-threshold-sheet phantom blocking; the then-remaining
      wall-face mismatch was the pre-existing half-voxel render/collision sampling
      offset (system doc §8.4), not a density issue. Implemented in `CMapBase`
      (`getGroundHeight`/`getBlockingTopHeight`, iso fields in `traceSegment`) and
      `CDynGlobalRetriever` (`getMeanHeight`, `g_WalkableGroundDelta`). §3 invariants
      re-derived (invariant 2 retired, 3 updated). Validated: full dynworld exe set
      green (15 exes; map_collision 15/15 incl. 4 new iso tests, move_collision 14/14
      with iso ground expectations). Constants move to the B6 config layer.
      Follow-up 2026-11-25: dropped the half-voxel sampling offset (ground/wall now at
      the render's integer sample positions) and made the wall sweep radius-aware
      (centre + 8 body-radius rays, start-ground-anchored auto-step). A live session then
      exposed a stuck-flush-against-wall bug (the embedded wall-side ring sample blocked
      every tick, even walking away); fixed by only letting contacts whose normal opposes
      the move block, with two regression tests. A second live session still showed
      vertical jitter on visually smooth ground: `getGroundHeight` was a per-column
      (piecewise-constant in x,y) crossing while the mesh interpolates laterally, so the
      body followed a z staircase. Fixed by bilinearly blending the 4 surrounding column
      crossings (cliff/empty-corner guard keeps faces sharp), with two regression tests.
      A third live report (2026-11-26) exposed walking on air at a cliff lip: a column
      holding only a sub-threshold surface band over the void has no iso crossing (no mesh
      surface), but `getMeanHeight` kept the caller's z so the move looked walkable. Fixed
      by refusing a supported body's move into a no-ground destination (a body already in
      the air may still move back), with three regression tests. A fourth live report
      (2026-11-26/28) was the opposite: the body floated ~2.4 m above the mesh at a cliff
      edge because the 1.5-voxel corner-spread guard fell back to the exact column on
      steep cells and no slope test existed. Fixed by making the 4-column blend
      unconditional and reporting walkability from its gradient
      (`MaxWalkableNormalZ = 0.65`); an unwalkable start position is left free to move out
      so a body left on a face is never trapped (follow-up section below).
      Suites were 18/18 + 21/21 at that point (23/23 after the 2026-12-01 slope fix);
      full set still green. Live session reports since have confirmed no jitter, the
      float gone, walls blocking at the mesh face, cliff faces refused, walking away from
      a wall and no walking off cliff lips; the walkable-slope **climb** fix (2026-12-01)
      is unit- and live-validated (the slope is climbed up and down normally).
- [x] **B8 — mesh-reuse collision (Option B).** **Dropped 2026-12-01** (user: won't do);
      B7's residual is accepted, no mesh-reuse work. Historical rationale: it was only to
      be taken if B7's residual (~¼ voxel worst case, MC lattice-edge interpolation vs
      column crossing) showed in play or exact silhouettes became a requirement.
      Prerequisites and work items in system doc §8.3: factor `extractMesh` into
      the shared lib, per-sector mesh cache + triangle index on client and GPMS,
      dirty-sector re-extraction on SET_VOXEL, shared threshold constant +
      pinned `g_interpolationMethod`, worker-thread extraction (issue #4
      contention), grid stays the z provider / buried-entity recovery.

### Follow-up investigation — smooth-ground movement jitter (2026-11-25)

The local-height assignment in `CDynGlobalRetriever::doMove` is not mixing
reference frames: `endPos` copies `startPos`, so both `getMeanHeight` calls use
the same `InstanceId`. `getGroundHeight` converts each point through global
voxel coordinates and converts the returned Z back using that same sector's Z
origin. The accepted position is then converted to global coordinates before
`retrievePosition` chooses its resulting sector. Thus assigning `endHeight` to
the end position's local Z is consistent, including when a move crosses a
sector boundary.

The client log has 1,671 `MVBDG6` start/end-height records. The largest logged
single-move difference is about 0.254 m. Those records do not include position
or instance ID, so they cannot associate a height change with a voxel boundary
or establish whether that change caused the visible jitter. In the `MVDBG2`
smooth-walk sample, ground values rise gradually (26.260, 26.272, 26.286,
26.302, 26.322, 26.345, 26.373), with no alternating jump in that sequence.

**Resolved 2026-11-25.** The column-versus-mesh lead was confirmed as the
cause: a debug session with `g_dynCollisionDebug` showed `est.z == startGround`
on every sample (the snap and z provider agree), ground deltas ≤ ~0.1 m, no
blocking contact, yet player z moved in discrete ~0.06–0.31 m steps over
irregular horizontal moves — a per-column (piecewise-constant in x,y) ground
under a laterally interpolated mesh. `CMapBase::getGroundHeight` now bilinearly
blends the iso crossings of the 4 surrounding sample columns by the fractional
position; any missing corner or a corner spread above 1.5 voxels falls back to
the exact column so cliff faces stay sharp. Regression tests
`GroundHeightBlendsLaterallyBetweenColumns` and
`GroundHeightKeepsCliffFacesSharp` (the latter replaced on 2026-11-28 when the
spread guard turned out to be the float's cause — see the cliff-edge follow-up); suites
17/17 + 16/16, full dynworld set
green. Findings recorded in `docs/VoxelTerrainCollision.md` §3.8 / §6.10. Do not
change the local-Z assignment: it was never the problem.

### Follow-up — walking on air at a cliff lip (2026-11-26)

Live report at a cliff edge: the body stood on a 47-density Raw voxel at
`(42434,-67978,53)` with solid neighbours at z 53–56 and air beyond the lip; the mesh
visually dropped before the body's position. Root cause: a column whose field never
reaches the iso threshold (a sub-threshold surface band over the void) has no rendered
surface, so `getGroundHeight` returns false; `getMeanHeight`'s "keep the caller's z"
fallback made the ground delta zero and the move walkable. Fixed in
`CDynGlobalRetriever::testCylinderMove`: it now uses the ground-search result for start
and destination and refuses a supported body's move into a no-ground column (contact
time 0, head-on normal, normal slide behavior); a body already over a no-ground column
may still move so it can recover. Regression tests
`VoidDestinationBlocksInsteadOfWalkingOnAir`, `SubThresholdLipBandIsNotSupport`,
`BodyOverAVoidCanWalkBackOntoGround`; suites 17/17 + 19/19, full dynworld set green.
Findings: `docs/VoxelTerrainCollision.md` invariant 10 / §6.11.

### Follow-up — floating above the mesh at a cliff edge (2026-11-28)

Live report after the cliff-lip fix: the body no longer walked off the edge, but it stood
~2.4 m **above** the visible ground at the cliff edge. `MVDBG2` showed the void guard never
firing (`startFound=1 endFound=1`, `startGround == endGround`), so the destination column
did have an iso crossing — just far above the rendered surface. User diagnosis, confirmed
by decoding the live sector (`9223363236301111958`): a cliff edge is not only a Z-column
crossing, it also has a **vertical plane**, so walkability must look at the surrounding
voxels (a 3D gradient), not at a single column.

Decoded cell (sector-local voxels): the 4 corner crossings of the body's cell are
`56.482 / 53.500 / 54.203 / 51.272` (a ~75° ramp); the body at `(1.926, 53.956)` read
`56.482` voxels (28.24 m) from the exact column, while the bilinear blend is `51.587`
(25.79 m) and a trilinear field crossing at the same point is `51.631` (25.82 m) — the
blend matches the mesh, the column does not. Two defects, both fixed in `CMapBase` /
`CDynGlobalRetriever`:

- the 1.5-voxel corner-spread guard fell back to the exact column precisely on steep cells;
  the blend is now unconditional (fallback only when a corner has no ground);
- there was no slope test at all. `getGroundHeight` now reports `outWalkable` (the 4-column
  patch normal z ≥ `MaxWalkableNormalZ = 0.65`, i.e. 49.5°), and the move rule refuses an
  unwalkable **destination** cell, so a body on walkable ground can no longer enter a face
  and climb it tick by tick.

The 0.65 limit is derived from the step allowance: a 1-voxel step plus iso residual is
~47° (0.68, must pass), a 2-voxel step is 63° (0.45, must block). Decision D-B7-1
(49.5° destination-patch slope) is recorded here; the system-doc invariants 8/9 and finding
§6.12 hold the details.

Recovery is deliberately blunt: the live body ends up **on** the face (embedded in the
solid, walkable ground 2.4 m above its head), where every direction looks like a wall to
the sweep and the step rule refuses the climb. An unwalkable **start** therefore disables
the ground slope/step rule *and* the wall sweep (the no-ground rule stays), so such a body
walks out in any direction and normal rules resume on walkable ground. The first design
tried "uphill only"; it cannot work — the embedded centre ray opposes every move and the
plateau is a wall, so the body stayed trapped. Regression tests:
`GroundHeightBlendsAcrossASteepCellAndReportsItUnwalkable`,
`GroundHeightAtALiveCliffCellFollowsTheMeshNotTheColumn` (live densities replayed in
`CLiveCliffCellMap`), `BodyOnASteepFaceIsFreeToMoveOut`,
`BodyOnATallFaceCanClimbOntoThePlateau`, `OneMetreFaceBlocksARealisticTickMove`,
`CliffFaceBlocksBeforeTheTeleportOnTop`; suites 18/18 + 21/21, full dynworld set green
(15 exes). Pending: live client retest (stand z on the mesh at the edge, no climb up the
face from walkable ground, recovery off a face).

### Follow-up — walkable slope could be descended but not climbed (2026-12-01)

Live report: on a ~41.5° slope the body walked down freely but could not climb back up,
while the slope is walkable and the destination patch normal passes the 49.5° gate. The
`MVDBG5` traces showed the wall sweep winning on the slope's own stair-step column,
`hitTop − startGround = 0.65…1.42 m` against a `0.625 m` walkable delta — the raw
column top vs the 4-column ground blend (invariant 8), amplified uphill by the radius
ring reaching the silhouette column that sits a full voxel above the body. The fix is a
second, contact-anchored excuse in the sweep: a hit is excused when its top stays within
one walkable step of the blended ground sampled **0.1 m before the contact** along the
move. Real walls and overhangs are unaffected (their ground field ignores `Object`
voxels, so their tops stay far above their own ground). No constant was loosened.
Regression tests added to the `CSlopeMap` fixture: `WalkableSteepSlopeIsClimbedAndDescended`
(45° staircase, both directions) and `SteeperThanWalkableRampIsStillRefused` (63° still
refused); 23/23 in the move-collision suite, full dynworld set green. Findings:
`docs/VoxelTerrainCollision.md` §2 wall sweep / invariant 3 / §6.13. **Validated live
the same day**: the slope that could only be descended is now climbed up and down
normally; no false `MVDBG5` block remained on walkable terrain.

## 4. Acceptance criteria

1. Walking into a 1+ voxel wall stops the forward movement into the wall and lets the
   player slide along it (client + sync on server mirror).
2. Walking into terrain rising more than one voxel between start and destination
   blocks forward motion with sliding along the obstacle plane; a destination cell whose
   local ground patch is steeper than 49.5° also blocks (cliff faces are refused, not
   climbed step by step — revised 2026-11-28, supersedes the earlier "slopes, however
   steep, are climbable step by step" wording). A body left standing on a steep cell is
   exempt and can move out in any direction so it is never trapped.
3. Slopes below the threshold remain walkable; single-voxel steps auto-climb.
4. Moving into an occupied tunnel/overhang is rejected (no "pop to roof").
5. Forced divergence: legal client message but positions the server does not accept ⇒
   server mirror never adopts the illegal position and `TP:CORRECT` is sent.
6. No stutter regression on generation-side contention (issue #4 metrics).

## 5. Instrumentation policy

Policy: log in `testCylinderMove`/`doMove` only when a move is **rejected** (event,
not per-frame), tagged e.g. `MVBLK:`; one server-side counter/engine dump in
`movePlayer` when `TP:CORRECT` fires.

The kept-and-strip marker registry lives in the system doc —
`docs/VoxelTerrainCollision.md` § 5 (`MVNAN` guards ×3 with their strip conditions, and
the `MVDBG`/`MVDBG2/3/4` probes). Update that registry, not this plan, when
instrumentation is added or stripped.

## 6. Open decisions

Resolved 2026-11-07:

- Steep-slope and wall response: **slide along the wall** (project remaining movement
  on the blocking plane), not hard stop.
- **Walkable-slope threshold:** 45° (`cos 0.7`) as of 2026-11-07, **replaced the
  same day by the pure 1-voxel rise/fall rule** (user: the gradient/slope model
  felt clumsy in play — simplified per §2.1, no more slope-cosine test and no more
  gradient normal in the move path; `getGroundNormal` stays as a tested CMapBase
  API for the ledge work in B4/B6). **Step height:** 1 voxel. **Re-opened 2026-11-28
  (D-B7-1):** the step rule alone cannot see a cliff **plane**, so a destination-cell
  patch-slope test was added back (`MaxWalkableNormalZ = 0.65` = 49.5°) — this does not
  reintroduce the clumsy model: it judges the destination cell's 4-column ground patch,
  not the per-tick surface delta, and a body already on an unwalkable cell is exempt
  (recovery).
- **Falling/ledges:** out of scope for #2 v1 (no vertical motion at all);
  reevaluate once blocking removes the cliff-teleport class.

Still open:

- **Object-voxel rule (working decision until user says otherwise):** v1 uses a
  blanket rule — every non-`Air` voxel at body height blocks, `Liquid` never blocks.
  `Object` voxels (decor/entity billboards carrying a `SheetId`) are therefore just
  solid; if some objects should be walked through, add a per-material/per-subtype
  exception list later instead of blocking config now.
- **Server map coverage:** collision queries on GPMS need the voxel map to be resident
  where the entity is (`map_cache_manager` / slave paging) — confirm what the server
  has loaded before trusting server-side rejection (ties into issue #6's mirror-link
  findings and issue #1 "make GPMS2 authoritative").
- **Collision vs visual mesh (opened 2026-11-08, user observation).** The B1/B2
  queries are voxel-cell true, not mesh-faithful: the rendered terrain is a
  marching-cubes level set at threshold `MaxDensity/2` interpolated between voxel
  centers (`docs/VoxelTerrainCollision.md` §8 for the full mismatch table). Feasibility
  verified 2026-11-08: intermediate work items are mechanical, the server can extract
  and cache per-sector meshes since it already holds the full-resolution volume (no
  data crossing the wire).
  - **Working recommendation:** implement Option A (B7, iso-level semantics) next —
    it subsumes the planned M2 "density-fraction standing height" candidate, is a
    contained change inside `CDynGlobalRetriever`, and collapses the residuals from
    ~½ voxel to under ~¼ voxel.
  - **Reserve:** mesh reuse on GPMS (Option B, B8) is a validated long-term
    candidate — adopt only if A's residual shows in play, or exact silhouettes
    (tight overhangs) become a requirement; it pays one 64³ extraction scan per
    32 m sector server-side plus introduces two determinism prerequisites
    (shared threshold constant, pinned interpolation method) that should land with
    the B6 config layer either way.
  - Status: **decision made — Option A (B7) implemented 2026-11-23** (see the B7
    checkbox in §3 and `docs/VoxelTerrainCollision.md` §8.4); the 2026-11-25 follow-up
    removed the half-voxel sampling offset and added the radius-aware sweep, so the
    residual is now only the marching-cubes lattice-vs-column approximation. Option B
    (B8) was **dropped 2026-12-01** — the residual is accepted. B5 is closed
    (confirmed in play); B3/B4/B6 remain for a later task.
