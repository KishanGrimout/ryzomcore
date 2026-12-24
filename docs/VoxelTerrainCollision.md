# VoxelTerrainCollision — dynworld voxel terrain collision & movement

> **System doc.** Documents the voxel-terrain movement/collision system, which runs the
> same code on client (prediction) and server (validation).
> The related **plan** (phases, acceptance criteria, open decisions, instrumentations to
> strip) is `docs/PLAYER_WALL_CLIFF_COLLISION_PLAN.md` (GitHub issue
> [KishanGrimout/ryzomcore#2](https://github.com/KishanGrimout/ryzomcore/issues/2)).
> Test-runner environment quirks: see `docs/TestEnvironmentNotes.md`.

Status: **Milestone M1 reached 2026-11-08; B7 (iso-level semantics) implemented 2026-11-23;
mesh alignment + radius-aware wall sweep 2026-11-25** — B1 + B2 validated in-engine (a
client session walks flat ground and downslopes free; walls/cliffs block head-on with
slide). B7 replaced the cell/density-fraction + floor ground with the marching-cubes
threshold crossing and the cell-solidity sweep with the iso blocking field (details §8.4);
ground z is now continuous (no whole-voxel snap → no walk bumps) and sub-threshold surface
sheets are air-like, matching the rendered mesh. The former half-voxel render/collision
sampling offset is gone: collision now samples the field at the render's integer positions
(no `+0.5`), which removes the ~¼ m float above the mesh and the ~¼ m late wall contact
(§8.4). The wall sweep is radius-aware (centre ray + 8 rays on the body-radius circle), so
the body no longer penetrates wall silhouettes by its radius; thin-wall pass-through at a
grazing angle remains the open residual.

## 1. Where the system lives

| Piece | Location | Role |
|---|---|---|
| `CMapBase` helpers | `ryzom/common/src/game_share/dynworld/map.{h,cpp}` | voxel query layer: `isBlockingVoxel`, `isBlockingPosition`, `traceSegment` (DDA), `getGroundNormal`, `castRay`, `getVoxelAt` |
| `CDynGlobalRetriever` | `ryzom/common/src/game_share/dynworld/dyn_global_retriever.cpp` | `getMeanHeight` (z provider), `testCylinderMove` (move test), `doMove` |
| Dyn PACS plug-in points | client `ryzom/client/src/pacs_client.cpp:96-103`; server `ryzom/server/src/server_share/dynworld/dyn_continent_container.cpp:57-98` | both sides construct `CDynRetrieverBank` / `CDynGlobalRetriever` / `CDynMoveContainer` |
| Server validation | gpm2 `CWorldPositionManager::movePlayer` (`ryzom/server/src/gpm2_service/world_position_manager.cpp:2111-2318`) | speed clamp; `> 1 m` divergence ⇒ mirror-correct + `TP:CORRECT`; client rollback via `CUserEntity::checkPos()` (`user_entity.cpp:1769-1879`) |
| Tests | `ryzom/tools/server/test_modules/game_share_test/test_dynworld_map_collision.cpp` (15 tests, `ryzom_dynworld_map_collision_test`), `test_dynworld_move_collision.cpp` (14 tests, `ryzom_dynworld_move_collision_test`, links `NeL::pacs` which `Ryzom::gameshare` does NOT propagate) | |

Design property: the move test is implemented **inside `CDynGlobalRetriever`**, not in
gpm2 service code — one implementation serves client prediction, GPMS server simulation,
and the existing divergence-correction machinery. Vanilla NeL chain-based collision
(`nel/src/pacs/global_retriever.cpp` `findCollisionChains`) is bypassed on dyn continents;
dyn IG prims are deliberately non-collisionable (`ig_callback.cpp:219`).

## 2. Move semantics as of B7 (current behavior)

- **Horizontal only** — `testCylinderMove` evaluates the horizontal segment; z comes from
  `getMeanHeight` at the accepted position. `getMeanHeight` is a thin wrapper over
  `CMapBase::getGroundHeight` (iso crossing, continuous — no floor quantization, and
  bilinearly blended between the 4 surrounding sample columns so the body follows the
  laterally interpolated mesh instead of a per-column z staircase; finding §6.10).
- **Ground walkability rule** — a destination is walkable when **both** hold:
  1. *Step rule*: the destination ground stays within **one voxel plus the iso residual
     tolerance** (`g_WalkableGroundDelta = g_AutoStep + VoxelSize/4`) of the **start**
     ground. The tolerance absorbs the marching-cubes residual of a nominally one-voxel
     step whose threshold crossing sits a fraction of a voxel above/below the cell level.
     Anchoring on the **start** ground (changed 2026-11-25) means a small bump followed by
     a dip is judged against the surface the body actually left, not against the lower
     destination — the old end-anchored comparison mis-read such a bump as a wall.
  2. *Steepness rule*: the destination cell's 4-column ground patch must have a normal
     above `MaxWalkableNormalZ` (`0.65`, i.e. 49.5°). The iso surface is a 3D level set,
     so a cliff edge is a near-vertical **plane**: the vertical column crossing still
     reports the top edge, and no rise/fall rule can see the face. The patch normal comes
     from the same bilinear blend the ground uses (`dhdx`/`dhdy` between the 4 column
     crossings), so a 1-voxel step plus iso residual (~47°, 0.68) stays walkable while a
     2-voxel step (63°, 0.45) and real cliffs are refused. The threshold was chosen from
     the step allowance: anything stricter would block the auto-step zone. The earlier
     45°/`cos 0.7` model was replaced on 2026-11-07 because it felt clumsy in play; this
     limit only judges the **destination cell patch**, not the per-tick surface delta, so
     it does not reintroduce that feel (2026-11-28).
  **Invalid start (recovery)** — a body that already stands on an unwalkable cell (a
  steep face) is in a position normal movement cannot reach: an older build, a teleport,
  a PACS slide or a terrain edit left it there, embedded in the solid with the walkable
  ground above its head. Nothing gates such a body — neither the slope/step rule nor the
  wall sweep (its centre ray starts embedded and would oppose every direction) — so it can
  walk out in any direction instead of being trapped. The **no-ground** rule still applies
  (it may not walk out over a void), and the normal rules resume as soon as it stands on
  walkable ground. This is what makes the live 2.4 m float recoverable after the snap
  drops the body onto the face (finding §6.12).
- **Wall sweep** — `traceSegment` (Amanatides & Woo DDA) over the **3 body cells above the
  feet cell**, run on the render's nearest-sample grid (`q = p + 0.5`, so DDA cell `k`
  holds density sample `k`; see §8.4). Blocking is an iso crossing from sub-threshold to
  solid between the previous and entered cells, refined by `tInterp` (a full-density wall
  keeps the exact sample-midpoint `t`; a partially dense wall's face is refined inside its
  cell). The sweep is **radius-aware**: the move test casts a centre ray plus **8 rays on
  the body-radius circle** in the horizontal plane and keeps the earliest contact, so the
  body is stopped when its silhouette (not just its axis) reaches the wall — this removed
  the old ~radius silhouette penetration. An embedded radius-ray hit (no face normal,
  e.g. the body starting partly inside a wall) synthesizes a normal pointing out of the
  wall (`-rayOffset`) so PACS can still slide. **Only contacts whose normal opposes the
  move may block** (`normal·move < 0`): a surface the body is leaving (normal along the
  move) or sliding parallel to (normal perpendicular) is ignored. This is what frees a
  body stopped flush against a wall — the radius-ray sample on the wall side starts
  embedded (`t = 0`) and would otherwise pin it there even when walking away (finding
  §6.9). Hits whose **iso surface top** (top of the contiguous blocking-solid mass in the
  hit column) is within the walkable delta of the start ground are treated as terrain rise
  (**auto-step zone**); real walls return the face normal + hit `t`.
  On a **rising walkable slope** the start-anchored test alone is not enough: `hitTop`
  is a **raw** column top while the start ground is the 4-column **blend**, so the
  uphill silhouette column reads up to a full voxel above the body's ground even when
  the destination patch is walkable — descent free, climb blocked (one-way slope,
  finding §6.13). A hit is therefore also excused when its top stays within
  `g_WalkableGroundDelta` of the **blended ground sampled 0.1 m before the contact**
  along the move (the ground the body is stepping onto, i.e. at the hit's own base).
  Both fields ignore
  `Object` voxels since issue #27 (D1), so a plant's Object cells never wall-block —
  its PACS primitive does the blocking instead (see finding §6.14). The hit comes back in
  GLOBAL voxel coords while the grounds/feet cell are sector-local: `hitTop` must
  translate the hit back into the sector frame first (finding §6.6). The whole sweep is
  **skipped for an invalid start** (a body on an unwalkable cell): it is embedded in the
  face, so its centre ray starts embedded and would block every direction, undoing the
  recovery override above.
- **Ground-block rejection** — the blocked desc opposes the move **head-on** (destination
  ground gradient flattened to horizontal, flipped to oppose movement), contact at the
  start of the move.
- **Unsupported destination** — a destination column with **no iso crossing** (a
  sub-threshold surface band over air at a cliff lip, a void, an unpaged column) has no
  rendered surface, so it cannot be stood on: when the body is currently supported, such a
  move is refused like a too-large step (finding §6.11). The old `getMeanHeight` "keep the
  caller's z" fallback made the ground delta zero and let the body walk out over the visual
  edge on air. A body already over a no-ground column keeps its freedom to move, so it can
  walk back onto real ground instead of being stranded.
- **PACS reaction compatibility** — all descs use `CSurfaceIdent(-1,-1)`, unresolvable
  through `getSurfaceById` ⇒ PACS treats the contact as a wall and **slides** the
  primitive along it.
- **Contact-time invariant (critical)**: ground-block descs report contact time **0**
  (immediate rejection). A contact reported near the end of the eval window (e.g. 0.999)
  makes the PACS reaction's `NELPACS_DIST_BACK / (dt − ContactTime)` push-back kick grow
  ×1000 per blocked tick, compounding `_Speed` to inf then NaN (`CVectorI::checkedComponent`
  assert from `getVoxelAt`/`isValidPosition`, with `_DeltaPosition` NaN, seen live in a
  client session). This is only reachable since B2's real descs exist — the stub `doMove`
  never used the delta.
- **Solid rule (B7 + issue #27/D1)**: two fields. *Ground field* = `Voxel::getDensity()` exactly as the
  mesh extraction samples it (`Air`/`Object` carry 0, `Liquid` participates); *blocking
  field* = the same with `Liquid → 0` (wading; pass-through stops at the solid behind)
  and **`Object → 0` since issue #27 (plan D1)**: Object voxels are flora identity
  markers, not collision — a plant's blocking comes from its PACS primitive, not the
  voxel cell. A cell is solid when its field density is `>= IsoThreshold`
  (`MaxDensity/2`). Sub-threshold samples (thin surface
  bands, d33/d6 sheets) are air-like for both ground and walls — they are invisible in the
  mesh and no longer block.
- `doMove` does not yet respect blocking (plan B3); today it still evaluates height at the
  requested (x,y) — the stub heritage.

## 3. Ground height model — invariants (do not regress)

Hard-won invariants from the M1 debugging chronicle; every one was a live phantom-block
or hang. When touching ground code, keep all of these true:

1. **Climb and descent paths must converge on the same surface pair.** Pre-B7,
   `getMeanHeight`'s climb-out loop overshot onto the first Air voxel above the surface
   while the descent stepped back onto the surface voxel, and only both paths running the
   density epilogue unconditionally kept them equal; a skipped epilogue returned one
   voxel high ⇒ a one-voxel descent was reported as a two-voxel drop ⇒ phantom blocks on
   gentle downslopes (`startGroundZ = 19.5` / `endGroundZ = 18.5` with real surface
   difference of one voxel). B7 makes this structural: `getGroundHeight`'s climb and
   descent loops both stop on the last solid cell / first solid cell and then apply the
   *same* threshold crossing to the (solid, non-solid-above) pair, so they cannot
   disagree. Regression test: `GentleOneVoxelDownslopeIsNotPhantomBlocked`.
2. **B7: ground is the iso crossing, continuous; no floor quantization.** A pre-B7
   experiment (subtract-density, plus doubled auto-step) re-buried the ground: the swept
   feet cell mapped onto the own start surface voxel (`traceSegment` embedded hit at
   `t = 0`, `hitTop` = start ground voxel top) and descents pushed the start ground top
   outside the auto-step zone → head-on rejection of gentle downslopes. B7 removed the
   whole cell/density-fraction + floor model: `getGroundHeight` climbs out of a solid
   start / descends to the first solid cell and returns the `IsoThreshold` crossing
   between that sample and the non-solid sample above (`(solidZ + t)·VoxelSize`, the same
   interpolation `MarchingCubesController` uses). A full sample under air reads the
   sample midpoint above it (`GroundStandZ = 1.25` for the 3-sample slab); a partial
   surface sample reads the sub-voxel crossing instead of a floored base. The climb and
   descent paths converge on the same (solid, non-solid above) pair, so invariant 1 holds
   structurally. Because a nominally one-voxel step can now measure up to ~¼ voxel
   more/less, the walkable rule uses `g_WalkableGroundDelta = VoxelSize + VoxelSize/4`
   (never two voxels). Regression tests: `GentleOneVoxelDownslopeIsNotPhantomBlocked`,
   `GentleFullVoxelDownslopeIsNotPhantomBlocked`,
   `GroundHeightIsTheIsoCrossingNotTheCellTop`.
3. **The auto-step zone is anchored on the START ground.** The comparison is
   `hitTop <= startGroundZ + g_WalkableGroundDelta` (changed 2026-11-25; it used to be
   anchored on the destination ground). Any change that lowers the start ground read (or
   raises the hit top) moves the zone boundary with it — enlarging the step allowance is
   not a fix for anchor-related blocks. Anchoring on the start is what keeps a one-voxel
   bump followed by a dip from being read as a wall.
   **A second, contact-anchored test covers rising slopes** (2026-12-01): `hitTop` is a
   raw column top, `startGroundZ` a 4-column blend, so on a walkable staircase the uphill
   silhouette column top sits a whole voxel above the blend at the body and no start-anchor
   delta frees it without also freeing real walls (finding §6.13). A hit is excused when
   `hitTop <= contactGroundZ + g_WalkableGroundDelta`, with `contactGroundZ` the blended
   ground at the point 0.1 m **before** the contact along the move. Keep both tests: the
   start anchor handles bump-then-dip, the contact anchor handles the uphill staircase;
   neither replaces the other.
4. **All meter→voxel conversions floor per axis.** `getVoxelAt` used to convert through
   the **truncating `CVectorI` float path** (`TVoxelPos(position)`): in the negative-y
   half of the world `trunc(−67658.88) = −67658` vs `floor = −67659` — a full-voxel error
   every other axis-half. Effects seen live (MVDBG4-frozen pair
   `est=(12.465, 26.559, 19.5)`, `sector=(662, −1058, 0)` round-tripping exactly): ground
   walk sampled the NEIGHBORING column, player snapped half a voxel buried, body DDA
   walked the true column's full-solid chest voxel ⇒ `wallBlocked` at `t = 0` on flat
   ground everywhere in negative y. Near-origin tests passed everywhere because
   trunc == floor for positive values (the `+WorldY` positive-half test world) — NEVER
   validate conversion code only near the origin. Fix: `getVoxelAt` floors per axis like
   `traceSegment` already did.
5. **`CMapBase` converters scale sector origins by `SideSize` (meters), not
   `SideSizeInVoxels`.** The pre-M1 code scaled by the wrong constant: every nonzero
   sector sampled 2 sectors off.
6. **Ground search loops are bounded (`4·SideSizeInVoxels`).** Pre-M1, an empty column
   hung the client (unbounded walk).
7. **Keep conversion validation off the mid-flight-mangled-edit path.** Two compile-clean
   red herrings (a `fabs`-on-float call and a sed-mangled intermediate test body) were
   chased during validation before the real root cause was found. See
   `docs/TestEnvironmentNotes.md` § "Process rules while validating collision changes".
   (Pre-B7 note, kept for history: the old ground was `surface voxel base + density
   fraction`, floor-quantized; B7 replaced it with the continuous iso crossing, so the
   "quantized ground differs by whole voxels" rationale no longer applies — the walkable
   rule now tolerates the sub-quarter-voxel iso residual.)
8. **Ground is continuous laterally too.** The per-column crossing is only continuous in
   z; in x,y it is a piecewise-constant staircase, while the rendered mesh interpolates
   between the 4 surrounding sample columns. Walking across a column boundary therefore
   made the body z jump by up to a fraction of a voxel per boundary (live jitter on
   visually smooth ground, finding §6.10). `getGroundHeight` bilinearly blends the
   crossings of `(cellX|cellX+1, cellY|cellY+1)` by the fractional position. **The blend
   is unconditional**: the old 1.5-voxel corner-spread guard was removed on 2026-11-28
   because it fell back to the exact column precisely on steep cells — that is, at cliff
   edges, where the column's own top is far above the mesh (the live 2.4 m float, finding
   §6.12). Only a corner with **no** ground (sector edge, void column) falls back to the
   exact column, because there is nothing to blend with. Regression tests:
   `GroundHeightBlendsLaterallyBetweenColumns`,
   `GroundHeightBlendsAcrossASteepCellAndReportsItUnwalkable`,
   `GroundHeightAtALiveCliffCellFollowsTheMeshNotTheColumn`.
9. **Walkability is the patch gradient, not the step delta.** The 4-column blend also
   yields the unbounded local slope (`dhdx`/`dhdy`, normal z `1/sqrt(1+dhdx²+dhdy²)`)
   that `getGroundHeight` reports as `outWalkable`; the move rule refuses an unwalkable
   destination cell (§2). This is the only place a slope test exists — the step rule is
   still a pure rise/fall comparison, so do not "simplify" the two into one (the slope
   test sees the cliff **plane**, the step rule sees the cell **tops**). A missing
   4-column patch reports walkable: the local slope is unknown, and the void destination
   rule (invariant 10) is what guards that edge. An unwalkable **start** instead means
   the body is in an invalid position and every move is allowed (recovery, §2) — do not
   turn that into a slope gate or the body is trapped in the face.
10. **A column without an iso crossing has no support.** `getGroundHeight` returns false
   when the column's field never reaches the threshold (a sub-threshold surface band over
   air at a cliff lip, a void, an unpaged column). That must not be read as "keep the
   current z and walk": the mesh has no surface there. The move test refuses a supported
   body's move into such a column (finding §6.11); only a body already over a no-ground
   column may move freely so it can recover. Regression tests:
   `VoidDestinationBlocksInsteadOfWalkingOnAir`, `SubThresholdLipBandIsNotSupport`,
   `BodyOverAVoidCanWalkBackOntoGround`.
11. **Water is density-0 Liquid and must stay out of the ground/collision model.** Dyn
    water cells are `Voxel::Liquid`/`Water` with **density 0**, so the `CMapBase` ground
    field, the blocking field and the extractor read the lakebed (the last solid sample)
    exactly as on dry land — water never becomes terrain or a walkable invisible floor.
    Swimming is layered on top at the retriever level:
    `CDynGlobalRetriever::isWaterPosition` reads the column cell at the shared plane and
    returns `DynWater::planeWorldZ()` (WORLD height, for the client's world-space float),
    and `getMeanHeight`/`testCylinderMove` anchor a wet column on that plane — translated
    into the position's sector-LOCAL frame by `waterPlaneLocalZ()`, since the grounds and
    the PACS estimation frame are sector-local (`docs/DynWater.md`). Do not "fix"
    swimming by giving water density or collision: it would create a walkable invisible
    floor and break the shoreline.

`CMapBase::getGroundNormal` already did the step-back onto the surface voxel
(`--groundCell.z`) and a central-difference density gradient over the 6-neighborhood
(same density semantics as `MarchingCubesController`), flipped outward (flat floor ⇒
`(0,0,+1)`, flat fallback when the gradient cancels), search bounded by
`searchMaxVoxels` (default `4·SideSizeInVoxels`, liquids stop the descent). It is no
longer used by the move test itself but stays as the tested free API for the B4/B6
ledge/ceiling work.

## 4. `CMapBase` helper reference (B1 + B7)

- `IsoThreshold` — `Voxel::MaxDensity / 2.f` (127.5), the marching-cubes threshold
  (matches the client's default `g_densityThreshold`; the B6 config layer will own it).
- `getGroundFieldDensity(voxel)` — `Voxel::getDensity()` exactly as mesh extraction
  samples it (`Air`/`Object` → 0, `Liquid` participates).
- `getBlockingFieldDensity(voxel)` — the ground field with `Liquid → 0` (wading) and
  `Object → 0` (issue #27/D1: flora collision comes from the plant's PACS primitive,
  not the voxel cell).
- `isBlockingVoxel` — the *type* rule: non-`Air`, non-`Liquid` **and non-`Object`**
  since issue #27 (D1); retained for callers/tests that want the type semantics; the
  movement path uses the iso fields.
- `isBlockingPosition` — position form of the type rule.
- `traceSegment` — DDA over the density samples of a segment in double-precision voxel
  space, run on the render's nearest-sample grid (`q = p + 0.5`, DDA cell `k` = sample
  `k`) with **per-axis floor**; blocking is an iso crossing from sub-threshold to solid
  between the previous and entered sample (refined by `tInterp`: positive steps use
  `tInterp − 0.5`, negative steps `0.5 − tInterp`, so a full-density face lands on the
  sample midpoint); returns `TSegmentHit` (`m_t` segment param, `m_voxelPos` = nearest
  sample index, outward `m_faceNormal`; embedded start ⇒ `m_t = 0`, no normal); region
  read-locked like `castRay`. The move test casts it along the centre and 8 body-radius
  rays (§2).
- `getGroundNormal` — see §3. Still uses the **type**-based ground walk (non-`Air`,
  liquids stop the descent) and the raw density gradient; it is the tested free API for
  the future B4/B6 ledge/ceiling work, not the movement z provider (`getGroundHeight` is).
  Its ground cell can therefore differ from the iso ground on sub-threshold sheets.
- `getGroundHeight` — the iso threshold crossing between the surface solid sample and the
  non-solid sample above, sector-local meters, continuous (no floor quantization),
  bilinearly blended between the 4 surrounding sample columns (unconditional; exact-column
  fallback only when a corner has no ground); bounded by `searchMaxVoxels`, returns false
  on an empty/over-solid column. `outWalkable` (patch normal z ≥ `MaxWalkableNormalZ`) is
  optional; `getMeanHeight` delegates to it and falls back to the input z on a miss.
- `getBlockingTopHeight` — global voxel-space z of the top of the contiguous
  blocking-solid mass in a column (iso crossing above the top solid cell). The move test
  uses it to tell a terrain rise (auto-step) from a wall/overhang above the zone.

## 5. Instrumentation registry

Kept-by-design until strip point (plan B6 / Phase-5 validation; then rebuild + redeploy):

| Marker | Where | Purpose | Strip |
|---|---|---|---|
| `MVNAN:` guards (3 `std::isfinite` sites) | `CDynGlobalRetriever::doMove` / `testCylinderMove` / `getMeanHeight` (`dyn_global_retriever.cpp`) | non-finite estimation/delta/ground input is logged and refused (move returns start position) instead of propagating NaN into voxel conversions (`CVectorI::checkedComponent` assert, seen live with `_DeltaPosition` NaN). Keep until the NaN birth site is confirmed fixed (suspects: PACS reaction speed projection with our descs, or `_Speed*(endTime-beginTime)` with poisoned times); then fix-and-strip, or keep as a permanent defensive guard (decide at B6). | B6 decision |
| `MVDBG` freeze-pair ground probe | `testCylinderMove` | replay a dumped estimation/sector pair through the round-trip + ground walk (used to pin the negative-y truncation) | B6 |
| `MVDBG2`/`MVDBG3` probes | `testCylinderMove` | intermediate move/ground debug returns; `MVDBG2` also logs `startWalkable`/`endWalkable` next to the two ground searches (added 2026-11-28 with the patch-slope rule) | B6 |
| `MVDBG4` column profile | `testCylinderMove` | column profile z−2..+5 with the height walk vs body DDA comparison (confirmed the `getVoxelAt` fix live) | B6 |
| `MVDBG5` wall summary | `testCylinderMove` | one line per **blocking** move query: winning ray (0 = centre, 1..8 = radius ring), `t`, normal, hit voxel, `hitTop`, start ground, move. Added 2026-11-25 to diagnose the stuck-flush-against-wall bug without per-ray spam | B6 |

All `MVDBG*` probes are **off by default** behind `bool g_dynCollisionDebug`
(`dyn_global_retriever.cpp`), toggled in-game by `dyn_collisiondebug [0|1]`
(client debug builds only). Reasons (2026-11-18 session):

- **They cost a page-in.** `MVDBG3` reads the point-mirrored voxel
  (`-hit.x, -hit.y, hit.z`) to prove the hit is *not* a mirror sample. The answer
  is now known (hits are at the true column), but each new mirrored column the
  player walks past is a chunk nobody generated, so the read pages it in — and
  when it is absent entirely, *generates* it on the movement thread. Measured:
  one such generation of 365 ms caused the only 387 ms hitch of a 110 s window,
  and every one of the 15 movement-thread page-ins in that window was at a
  mirrored coordinate.
- **They are one warning per move query** (`MVDBG` + `MVDBG2`): ~23 600 log lines
  in 2 minutes of walking (5 MB log rotation per minute), formatted on the
  movement path.

Confirmed live 2026-11-18 22:36+ (build with the gate): zero `MVDBG` lines, and
zero movement-thread page-ins over 197 s / 52 867 page-ins.

Known leftover that stays: the MVDBG4-style **cursor** conversion
(`voxelUnderCursor()`) uses its own truncating `CVectorI` path too — tooling only,
harmless for movement; left as-is (visible in
`docs/DynClientRuntime.md` voxel-selection notes).

## 6. Findings catalog (root causes already diagnosed — do not re-derive)

1. **Climb/descent asymmetry** in `getMeanHeight` (§3.1) — invisible blocks on gentle
   downslopes; fixed 2026-11-07, regression test added.
2. **Subtract-density experiment** (§3.2) — experiment reintroduced phantom blocks;
   reverted same day, regression test added.
3. **`getVoxelAt` truncation in negative coordinates** (§3.4) — the final root cause of
   the invisible walls; fixed, pinned by MVDBG4 in a client session (out-of-engine tests
   could not catch it: near-origin trunc == floor).
4. **Wrong sector-origin scale** (§3.5) and **unbounded search hang** (§3.6) — M1 fixes;
   unit-tested in the map_collision / move_collision suites.
5. **PACS reaction push-back explosion** (§2 contact-time invariant) — first client walk
   into blocking terrain died in `CVectorI::checkedComponent` with NaN `_DeltaPosition`;
   fixed by reporting ground-block contact at time 0.
6. **Global/local frame mismatch in the sweep's `hitTop`** (found live 2026-11-15,
   client session at sector `(661,-1063,1)`): `traceSegment` returns the hit voxel in
   GLOBAL voxel coords, but `testCylinderMove` compared `hitTop = (voxelZ+1)·VoxelSize`
   against the sector-LOCAL `endGroundZ` (from `getMeanHeight`, which works on
   `LocalPosition.Estimation`). In any sector with `z != 0` the hitTop is inflated by
   the sector z origin (32 m at z=1) ⇒ every rising-surface sheet hit outruns the
   auto-step zone ⇒ invisible phantom walls on gentle climbs. Live signature
   (MVDBG2/MVDBG3/4): `endGround=0.500` against `hitTop=33.000`, hit voxel the partial
   surface sheet (`Raw, d33`/`d6`) of the destination column. Why nothing caught it
   earlier: all prior sessions and the whole suite ran at sector `z=0` or with
   `InvalidId` (no translation) — same lesson as invariant 4: NEVER validate
   frame-dependent code only at zero sector origins. Fix: translate the hit back into
   the sector-local frame (`m_voxelPos.z − sectorZ·SideSizeInVoxels`) before the
   comparison, with the InvalidId short-circuit (no origin). Regression tests:
   `OneVoxelRiseSheetInZShiftedSectorIsAutoStepped`,
   `BodyHeightWallInZShiftedSectorStillBlocks` (14/14; full dynworld set green).
7. **Half-voxel render/collision sampling offset** (settled 2026-11-25): the mesh
   renderer places density sample `m` at world `m·VoxelSize`, but collision sampled the
   field at `m+0.5` (a `+0.5` in the ground/top interpolation and a cell-boundary DDA).
   The two symptoms were a constant ~0.25 m float above the rendered surface and wall
   contacts ~0.25 m late (body visibly touching the wall before it blocked). Fixed by
   dropping the `+0.5` (`solidZ + t`) and running the DDA in `q = p + 0.5` with the
   `tInterp` refinement adjusted per step sign (§8.4). Regression: all ground/wall
   expectations in both suites moved by exactly half a voxel.
8. **Wall silhouette penetration (~body radius)** (fixed 2026-11-25): the sweep was a
   single centre-point column, so the body's radius sank into the wall before the axis
   reached it. The move test now sweeps the centre ray plus 8 rays on the body-radius
   circle and keeps the earliest contact (§2); embedded radius hits synthesize an outward
   normal so sliding still works.
9. **Body stuck flush against a wall** (found live 2026-11-25, `MVDBG` showed the same
   start position re-tested thousands of times with flat ground and no centre-ray hit):
   once the radius sweep stopped the body at the wall face, the ring sample on the wall
   side started embedded (`t = 0`), so every tick returned a wall desc even when the
   player pressed away — the body could not leave the wall. Fix: only contacts whose
   normal opposes the move may block (`normal·move < 0`); the embedded wall-side sample's
   synthesized normal points along the escape move and is now ignored, while a genuine
   wall ahead still has an opposing normal and blocks. Regression tests:
   `BodyFlushAgainstAWallCanWalkAway` + `BodyFlushAgainstAWallStillBlocksMovingIn`.
10. **Vertical jitter on visually smooth ground** (found live 2026-11-25 after the
   flush-wall fix, `g_dynCollisionDebug` on): `MVDBG2` showed `est.z == startGround` for
   every sample (the snap itself was exact) and ground deltas ≤ ~0.1 m, with no blocking
   contact; the player z nevertheless moved in discrete ~0.06–0.31 m steps over irregular
   horizontal moves. Root cause: `getGroundHeight` returned one crossing per sample
   **column**, i.e. a piecewise-constant (staircase) height in x,y, while the rendered
   marching-cubes surface interpolates laterally between columns — the body was snapped to
   the staircase. Fix: bilinear blend of the 4 surrounding column crossings (§3.8). Not a
   wall/auto-step/z-provider bug; do not "fix" it by loosening the walkable delta.
11. **Walking on air at a cliff lip** (found live 2026-11-26): a column can hold only a
   sub-threshold surface band over the void (live report: a lone 47-density Raw voxel at
   `(42434,-67978,53)` with solid neighbours at z 53–56 and air beyond the lip). Such a
   column has **no iso crossing**, so the marching-cubes mesh has no surface there and
   visually drops at the lip. `getGroundHeight` correctly returned false, but
   `getMeanHeight` kept the caller's z, so the ground delta was zero and the move was
   accepted — the body walked out over the edge on air. Fix: the move test now uses the
   ground-search *result*, not just its value, and refuses a supported body's move into a
   no-ground destination (invariant 10). Regression tests:
   `VoidDestinationBlocksInsteadOfWalkingOnAir`, `SubThresholdLipBandIsNotSupport`,
   `BodyOverAVoidCanWalkBackOntoGround`.
12. **Floating above the mesh at a cliff edge** (found live 2026-11-26/28, after the
    void fix: the body no longer walked off the lip but stood ~2.4 m above the visible
    ground). The void guard never fired — `MVDBG2` showed `startFound=1 endFound=1` with
    `startGround == endGround` — because the column under the body *does* have an iso
    crossing; it is just far above the rendered surface. Decoding the live sector
    (`9223363236301111958`) pinned it: the 4 columns of the body's cell cross at
    `56.482 / 53.500 / 54.203 / 51.272` voxels (a ~75° ramp); the body at voxel
    `(1.926, 53.956)` got the exact-column value `56.482` (28.24 m) while the bilinear
    blend there is `51.587` (25.79 m) — and a trilinear field crossing at the same point
    gives `51.631` (25.82 m), so the blend matches the mesh. Two causes, both removed on
    2026-11-28: (a) the 1.5-voxel corner-spread guard (invariant 8) fell back to the exact
    column on exactly such steep cells; (b) there was no 3D slope test at all, so nothing
    noticed the near-vertical face. Fix: the blend is unconditional (fallback only for a
    corner with no ground) and `getGroundHeight` reports `outWalkable` from the blend
    gradient, which the move rule uses to refuse a steep **destination** cell (invariant 9).
    A body that is *already* on an unwalkable cell (the live session's position after the
    snap) is treated as an invalid start: every direction is allowed so it can walk out,
    otherwise the embedded body is trapped (§2 recovery). Regression tests:
    `GroundHeightAtALiveCliffCellFollowsTheMeshNotTheColumn` (reproduces the live densities
    in `CLiveCliffCellMap`),
    `GroundHeightBlendsAcrossASteepCellAndReportsItUnwalkable`,
    `BodyOnASteepFaceIsFreeToMoveOut`, `BodyOnATallFaceCanClimbOntoThePlateau`,
    `OneMetreFaceBlocksARealisticTickMove`, `CliffFaceBlocksBeforeTheTeleportOnTop`.
13. **One-way walkable slope: descent works, climb reads as a wall** (found live
    2026-12-01 on the cliff-edge walkability branch: the player walked down a ~41.5°
    slope but could not climb back). Neither ground rule refuses: the destination patch
    is walkable (normal `cos 41.5° = 0.75 > 0.65`) and the step delta is within one
    voxel. The **wall sweep** did. `MVDBG5` showed winning ring hits on the slope's
    stair-step column with `hitTop − startGround = 0.65…1.42 m` against a walkable delta
    of `0.625 m`: `hitTop` is `getBlockingTopHeight`'s **raw column** top while
    `startGroundZ` is the **bilinear blend** (invariant 8), and on a rising staircase the
    uphill silhouette column is a full voxel above the blend at the body — the ring only
    reaches it once the silhouette touches the body, which is always the uphill tick and
    never the downhill one (the uphill column is behind the body). A 45° full-voxel
    staircase reproduces it deterministically as a per-tick phase (body voxel x=110.5,
    move 0.28 vox: `hitTop = 0.75` vs `startGround + delta = 0.625`). Fix: the
    contact-ground excuse of §2/invariant 3 — excuse a hit whose top stays within
    `g_WalkableGroundDelta` of the blended ground 0.1 m before the contact. Do **not**
    loosen `g_WalkableGroundDelta` or `MaxWalkableNormalZ` for this: the raw-vs-blend gap
    is a whole voxel, so any delta that freed the slope would also free real one-voxel
    walls. A genuine floating mass above the slope still blocks — the live `d > 1.2`
    outliers were a real obstacle at local `(12,19)`, not the slope. **Confirmed live
    the same day**: the previously one-way slope is climbed up and down normally now.
    Regression tests: `WalkableSteepSlopeIsClimbedAndDescended`,
    `SteeperThanWalkableRampIsStillRefused` (2 voxels/column = 63°, still refused).
14. **Object voxels were blanket-solid cell blockers** (issue #27, plan D1, settled
    2026-12-19): `isBlockingVoxel` treated any non-Air/non-Liquid type as blocking and
    `getBlockingFieldDensity` mapped `Object → MaxDensity`, so every plant's Object
    column was an invisible full-cell wall (the visual is the billboard/shape, not the
    cell). Fix: both fields now map `Object → 0` — Object voxels are flora identity
    markers whose collision comes from the plant's PACS primitive (client: dyn-owned
    prim creation in `CDynInstanceGroupUser`; server parity: plan P4, pending — see
    finding 15). Pinned by `ObjectStemDoesNotBlockMovementOrGround` and
    `ObjectCurtainDoesNotHideTheSolidWallBehind` (map_collision suite).
15. **gpm2 entity prims cannot be blocked by obstacle prims (NC obstacle gating)** —
    issue #27 plan D8 gate, settled by code inspection 2026-12-19 (runtime validation
    still pending, plan P4): `CWorldEntity::createPrimitive` builds the entity prim with
    `addNonCollisionablePrimitive()` + `setObstacle(false)` + `NotATrigger`
    (`world_entity.cpp`). In `CMoveContainer::evalPrimAgainstPrimCollision` the blocking
    flag is `collision = contact && primitive->isObstacle() && otherPrimitive->isObstacle()`;
    with the entity prim not an obstacle this is **structurally false**, and the NC path
    returns false whenever `!collision` — so `evalNCPrimitiveCollision` never reports a
    flora-prim contact and gpm2 player movement is **not blocked by flora prims**.
    (`testMove=true` returns the raw contact and is unaffected; the gating only bites the
    NC/evalCollision path.) **Stock-game context (same finding, confirmed 2026-12-19)**:
    stock continents DO load IG flora/tree prim blocks server-side
    (`CContinentContainer::loadPacsPrims`, `LoadPacsPrims` config default true), so the
    prims exist in the container but are inert for player movement — stock flora
    collision is client-side prediction only (the stock client registers the static WI
    and its `testMove` sweeps return raw contact); the server blocks on **terrain only**
    (via the global retriever in `evalOneTerrainCollision`). Minimal justified
    adjustment if server blocking is required: `setObstacle(true)` on the entity prim in
    `CWorldEntity::createPrimitive` (shared gpm2 file — mark strippable, validate the
    entity-vs-entity side effects at runtime before keeping). Recorded here per plan D8;
    do not assume blocking works.
16. **Dyn move container grid was Null-anchored: prim-vs-prim collision inert**
    (issue #27, found live 2026-12-23): the dyn `CDynGlobalRetriever` never adds
    instances, so its bbox stays Null (-FLT_MAX) and the `CMoveContainer` cell
    grid math computes indices through an int overflow — the cell loops never
    run and **no primitive is ever inserted into a cell**, so prim-vs-prim
    collision is inert in the dyn client (terrain collision is unaffected: it
    uses the retriever path, not cells). Found via temporary DYN-PACS DBG
    logging: flora prims created correctly, player prim moving through PACS,
    grid logged as `xmin=-3.4e38`. Fix (dyn-owned,
    `CDynMoveContainer::initDynGrid`): large fixed grid (±1000 km, 16×16
    cells) + `_PrimitiveMaxSize = 100` (left X-walk bound needs ≥ 2× the
    largest scaled flora radius). Verified live 2026-12-23: walking into
    plants blocks on the trunk cylinder. Knowledge in `docs/DynFlora.md` §11.

100%-static-rule reminders: pack collision constants where they evolve (plan B6); when
changing ground semantics, re-run the full dynworld exe set green before considering the
change landed (list + runner pitfalls in `docs/TestEnvironmentNotes.md`).

## 7. Test layout

- `ryzom_dynworld_map_collision_test` — 20 tests: rule matrix, air sweep, wall face +
  `t`/normal, embedded start, liquid pass-through with solid behind, Object stem/curtain
  pass-through with solid behind (issue #27/D1, findings §6.14),
  vertical-sweep
  axis, flat-ground normal, step-edge 45° normal, bounded miss, water-top stop, plus the
  B7 iso helpers (`GroundHeightIsTheIsoCrossingNotTheCellTop` incl. threshold continuity,
  `GroundHeightReportsNoGroundOnAnEmptyColumn`, the lateral blend
  `GroundHeightBlendsLaterallyBetweenColumns`, the steep-cell blend + unwalkable report
  `GroundHeightBlendsAcrossASteepCellAndReportsItUnwalkable`, the live-sector
  reproduction `GroundHeightAtALiveCliffCellFollowsTheMeshNotTheColumn`
  (`CLiveCliffCellMap`), `SubThresholdWallDoesNotBlockButSolidDoes` with the partial-wall
  `t` refinement, `BlockingTopHeightUsesTheIsoCrossing`).
- `ryzom_dynworld_move_collision_test` — 31 tests: flat free, wall face contact
  `t`/normal, body flush against a wall walking away free / moving in blocked, 1-voxel
  auto-step accepted, 1 m face blocked at tick distance, cliff foot
  blocked, a body left on a steep face free to move out in any direction, a body on a
  tall face climbing out onto the plateau, ledge edge no-fall, void destination blocked /
  sub-threshold lip band not support / body over a void can walk back onto ground
  (finding §6.11), liquid free wade,
  liquid pass-through blocking at the
  solid behind, the `Gentle*Downslope*` regressions, the M1 converter/invariant
  regressions, and the z-shifted-sector frame regressions
  (`OneVoxelRiseSheetInZShiftedSectorIsAutoStepped`,
  `BodyHeightWallInZShiftedSectorStillBlocks`, finding §6.6). B7 updated the ground
  expectations to the iso values; the 2026-11-25 mesh alignment moved them all by half a
  voxel (`Gentle*` 0.998/0.498, shifted-sector 0.287 local, stand z 1.25) and added the
  radius-ray wall contacts (`0.41875`, `0.291667`); all re-verified. The 2026-12-01
  one-way-slope fix added `WalkableSteepSlopeIsClimbedAndDescended` and
  `SteeperThanWalkableRampIsStillRefused` (a `CSlopeMap` fixture with a
  `voxelsPerColumn` parameter: 1/voxel = 45° walkable, 2/voxels = 63° refused), both
  directions climbing the same slope — 23/23 at the time; the issue #27 PACS primitive
  lifecycle test (`FloraPrimitiveBlockAddRemoveLifecycle`: programmatic `CPrimitiveBlock`
  add → registered/obstacle-flagged → `removePrimitive` → unregistered, on a
  `CDynMoveContainer` with WI0 `setAsStatic(0)` per plan D4) brings the suite to 31/31.
  Note:
  `CCollisionSurfaceTemp` is ~384 KB, so a test holds **one** instance and reuses it
  (`testCylinderMove` clears `CollisionDescs`) — two in one frame overflow the default
  1 MB stack with `0xC00000FD` (`docs/TestEnvironmentNotes.md`).
- Validation convention (Release, exes run directly from `build\bin\Release`; the full
  dynworld exe set must be green after every change): `docs/TestEnvironmentNotes.md`.

## 8. Visual-mesh consistency (marching-cubes surface vs collision model)

> Added 2026-11-08 (user observation: "densities of a single voxel alone do not reflect
> the visual mesh"). This section records how the visual mesh is produced and how its
> semantics differ from the B1/B2 collision model; the plan
> (`docs/PLAYER_WALL_CLIFF_COLLISION_PLAN.md` §6) owns the decision on converging them.
> Session-level investigation of 2026-11-08.

### 8.1 How the visual mesh is produced

- **Only the client extracts meshes**: `CMapClient::extractMesh`
  (`ryzom/client/src/dynworld/map_client.cpp:255-344`), called from
  `CDynLandscapeUser` (`dyn_landscape_user.cpp:163, 402`) with
  `MarchingCubesController controller(g_densityThreshold)`.
  `g_densityThreshold` defaults to `Voxel::MaxDensity / 2.f` = 127.5 and is a
  client-side mutable global (`dyn_landscape_user.cpp:55`, runtime `setThreshold`).
  The server-side `CMapServer` (`map_server.h`) has **no** mesh facility: GPMS sees
  the raw paged volume only.
- Everything the extraction needs (`TSampleVolume`, `VolumeResampler`,
  `extractMarchingCubesMesh`, `MarchingCubesController`) already lives in the shared
  game_share/polyvox layer (`polyvox_defs.h`), so factoring the ~60-line extraction
  out of client src into `CMapBase` is mechanical.
- `MarchingCubesController::convertToDensity` is raw `Voxel::getDensity`, which is 0
  for `Air` **and `Object`** voxels (anything `type <= LastNoDensity`);
  `interpolateDensity` method 0 = `(threshold − da) / (db − da)` between adjacent
  voxel centers (`marching_controller.cpp`). `g_interpolationMethod` (method 1
  branch) is dead-but-mutable global config — a determinism hazard to pin before any
  mesh-faithful collision.
- **Level-set semantics**: the surface exists only where adjacent voxel-center
  densities **cross the threshold**. Consequences:
  - a fully solid voxel (`density = 255`) next to a 0 center meshes at the midpoint
    between the two samples. This is the half-voxel question settled in §8.4: the render
    places sample `m` at world `m·VoxelSize` (a point, per `renderSelectedVoxel` and the
    `initMesh`/`renderRegions` transform), so the full/air crossing lands at
    `(m + 0.5)·VoxelSize`. Collision now uses the same integer sample positions
    (`solidZ + t`), so the ground and wall contacts coincide with the rendered surface;
    the earlier `+0.5` sampling (`GroundStandZ = 1.5` "felt correct" in play but sat a
    half voxel above the rendered surface) is gone (§8.4);
  - a lone voxel (or whole cluster) with `density < 127.5` surrounded by air produces
    **no triangles at all** — it is invisible; pre-B7 `isValidPosition` (non-Air) counted
    it as ground and `traceSegment` blocked it as a wall. B7's iso blocking field (§8.4)
    makes it air-like for both, matching the mesh.

### 8.2 Where the B1/B2 collision model deviates from the surface

| B1/B2 collision semantic | Marching-cubes semantic | Consequence |
|---|---|---|
| solid = non-`Air`/non-`Liquid` **cell** (any density > 0) | solid = density field **above threshold 127.5** after interpolation | collides with ground/walls the mesh never renders (low-density thin sheets); misses the true surface placement inside the cell |
| ground z = surface-voxel base + `density/MaxDensity`, then **floor-quantized** (§3 invariant 2) | surface z = threshold crossing between voxel centers (per-triangle planar over the cell interior) | quantized snap loses the density fraction ⇒ the documented "visual penetration up to ~½ voxel on thin surface sheets" residual |
| wall face = first non-`Air` cell face hit by the DDA | wall face = polygon on the interpolated level set, potentially well inside the cell (or nonexistent) | wall silhouette penetration (~radius) + thin-wall pass-through residuals |
| `Liquid` non-blocking | liquid participates in the density field (its top is meshed) | wading z computed the same base+fraction way — small mismatch on water tops |
| `Object` blanket-solid (plan §6 decision, **superseded by issue #27/D1**) | MC's density field ignores `Object` (density 0); its visual is the billboard, not the MC mesh | blanket rule **removed**: Object cells are air-like in both fields; the plant blocks through its PACS primitive instead |

### 8.3 Option assessment (2026-11-08, feasibility note for plan §6)

**Option A — iso-level collision semantics** (re-derive collision queries from the
same threshold field, no mesh):

- Ground z: walk the destination column to the threshold crossing using
  `MarchingCubesController::interpolateDensity` semantics between voxel centers
  instead of base + fraction; drop the quantization. The 1-voxel walkable rule then
  compares continuous heights.
- Blocking: a body-height sample point is inside terrain when the interpolated
  density crosses the threshold; refine the hit position by one interpolation step
  (or bisection) along the segment between voxel centers.
- `Object` voxels are air-like in both fields since issue #27 (D1) — the plant's PACS
  primitive provides its collision (see §8.2 row 5 and finding §6.14).
- Cost: a handful of extra voxel samples per move; everything stays inside
  `CDynGlobalRetriever`; deterministic once the constants are pinned in shared config
  (plan B6 config layer).
- Fidelity: matches the mesh within MC's own approximation error — MC interpolates
  only along lattice edges and triangulates cell interiors, so a column-wise crossing
  deviates from the triangle plane by up to a fraction of a voxel on steep/convex
  surfaces. Residuals drop from ~½ voxel to well under ~¼ voxel, but not to zero.

**Option B — reuse the extracted mesh for collision** (exact silhouette), on both
sides:

- **Feasible on GPMS** (each piece verified 2026-11-08): the server already holds the
  full-resolution paged volume (`CMapServer`); the extraction depends only on shared
  layers; the mesh organization matches the generation layout (`TMeshSectorLod`
  32 m at LOD0, 64 voxels/side). No data crosses the client/server boundary —
  collision must be derived server-side, never received from a client.
- Work items: factor `extractMesh` into `CMapBase`; per-sector decoded-mesh cache
  (like the client's) + a flat triangle list with an AABB/quad index for
  segment/cylinder queries; produce today's `CSurfaceIdent(-1,-1)` descs unchanged;
  wire `voxelTouched` → dirty-sector re-extraction so SET_VOXEL batches keep mesh
  and collision in sync (issue #6 chain).
- Cost concerns: extraction is a full 64³ region scan per 32 m LOD0 sector (the same
  work the client pays per sector today) — acceptable only in a worker thread, and it
  joins the map's read-side contention on the volume lock (issue #4); decoded-mesh
  memory ~ a few hundred kB per sector; GPMS caches only sectors entities touch, as
  today.
- Determinism prerequisites: one shared threshold constant (today `g_densityThreshold`
  is client-side and mutable), `g_interpolationMethod` pinned to 0, identical LOD0
  extraction on both sides (no LOD downsampling in the collision path).
- Caveat: the mesh is a **shell** — it cannot answer "am I inside solid", nor recover
  a buried entity. The grid climb path (`getMeanHeight`) stays the z provider /
  recovery path even in this option (plan §2 already fixes the division of labor).

**Option C — hybrid** (extracted mesh near entities + iso-level field queries as
fallback where no mesh is cached). Only worth it if Option A's residual shows in
play; Option B alone has no ground truth in uncached sectors when needed in-frame.

**Recommendation (recorded in plan §6): A now** — it absorbs the M2 candidate
"density-fraction standing height" as an iso-threshold standing height; **B is a
validated reserve**: every individual piece is verified feasible; the decision to pay
the GPMS-side extraction cost should wait until A's measured residual in a client
session is unacceptable (or a feature needs exact silhouettes, e.g. tight overhangs).

### 8.4 B7 implementation notes (2026-11-23)

Option A is implemented in `CMapBase` + `CDynGlobalRetriever` (constants and helpers in
§4). Behavior changes:

- **Ground** — `getMeanHeight` → `getGroundHeight`: climb-out/descent on the iso field,
  then the threshold crossing between the solid sample and the non-solid sample above
  (`(solidZ + t)·VoxelSize`, `t = (127.5 − d_solid)/(d_above − d_solid)`). No floor
  quantization: the ground is continuous in z, which removes the whole-voxel snap bumps.
  A full sample under air reads the sample midpoint above it (the `GroundStandZ = 1.25`
  reference for the 3-sample slab); a half-density surface sample on a full slab reads
  0.998 m; a 15% sheet over a full sample reads 1.794 m. Follow-up 2026-11-25: the
  crossings of the 4 surrounding sample columns are bilinearly blended by the fractional
  position (empty-corner guard: a corner without ground falls back to the exact column;
  the old 1.5-voxel spread guard was removed 2026-11-28, finding §6.12), so the ground is
  continuous in x,y too and matches the laterally interpolated mesh (§3.8, §6.10).
- **Walls** — `traceSegment` blocks on a sub-threshold → solid crossing between the
  previous and entered samples, refined by `tInterp`; sub-threshold sheets no longer block
  at all (they are invisible in the mesh). `getBlockingTopHeight` gives the auto-step
  comparison the iso surface top of the hit column instead of the sample top. The move
  test sweeps the centre and 8 body-radius rays (§2), removing the radius penetration.
- **Walkable rule** — `g_WalkableGroundDelta = VoxelSize + VoxelSize/4` absorbs the
  marching-cubes residual of a nominally one-voxel step (a d33 sheet on a one-voxel rise
  measures 1.074 voxels); a two-voxel step stays blocked. The destination cell's patch
  slope (`MaxWalkableNormalZ = 0.65`) is a second, independent condition (§2).
- **Miss handling** — an empty/over-solid column returns false and `getMeanHeight`
  returns the caller's z (the old deep-z return is gone). The move test does **not** treat
  that as walkable: a supported body's move into a no-ground destination is refused
  (finding §6.11, invariant 10).

**Resolved 2026-11-25 — half-voxel render offset.** The mesh render transform
(`CDynLandscape::renderRegions`, `region_mesh.cpp:initMesh`/`variationCellOf`) places
volume sample `m` at world `m·VoxelSize` (confirmed by `renderSelectedVoxel`, which draws
voxel `m` centered on `m·VoxelSize`, and by the IG sector world box, which spans
`[-0.25, 15.75]` m for mesh sector 0). Collision used to sample through `getVoxelAt`,
which floors the world voxel coordinate, treating sample `m` as if it sat at `m+0.5` —
a constant ~0.25 m offset between the collision surface and the rendered mesh, visible in
play as a float above the ground and a late wall contact. The fix drops every half-voxel
term so collision samples the field at the render's integer positions:

- `getGroundHeight` / `getBlockingTopHeight` return `solidZ + t` (no `+0.5`);
- `traceSegment` runs its DDA in `q = p + 0.5` (DDA cell `k` holds sample `k`; nearest
  sample = `round(p)`), refines with `tInterp − 0.5` for positive steps and `0.5 − tInterp`
  for negative steps, and reports the nearest sample index in `m_voxelPos`;
- `testCylinderMove` derives `feetCell = floor(startGroundZ · InvVoxelSize)` and sweeps
  the body spans at `(feetCell + span)·VoxelSize` (no `+0.5`).

A full solid sample under air now crosses at its midpoint (`2.5` voxels for the 3-sample
slab → 1.25 m stand z), so the resting z and every wall contact moved by exactly half a
voxel; both suites' expectations were updated and re-verified. Remaining B7/B8 residual:
the marching-cubes lattice-edge vs column-crossing approximation (well under ~¼ voxel).

**Lateral blend validated against the field (2026-11-28).** On the live cliff cell of
finding §6.12 (corner crossings `56.482 / 53.500 / 54.203 / 51.272` voxels) the bilinear
blend at the body's position (`voxel 1.926, 53.956`) gives `51.587` voxels = `25.79` m,
while the trilinear interpolation of the same 4 columns' density samples crosses
`127.5` at `51.631` voxels = `25.82` m. The two agree within `0.03` m, so the column-blend
is a faithful stand-in for the interpolated mesh at cliff faces too — which is why the
spread guard could be dropped instead of being replaced by a mesh query. The same patch
gradient feeds the walkability test (`MaxWalkableNormalZ = 0.65`), so the steep-cell
refusal needs no extra density sampling; the move rule then only has to skip the gate for
a body already on such a cell (§2 recovery).
