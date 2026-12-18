# DYNWORLD_SHADOWS_PLAN — dynamic shadows on dyn terrain (entities and flora)

> **Status: version 1 CLOSED 2026-12-18** (receiver + bounded CMesh flora
> casters implemented, built and runtime-validated on the local shard;
> knowledge consolidated into `docs/DynShadows.md`, validation log in §7).
> The active plan from here on is **version 2 — the dyn-owned MultiLOD flora
> caster**, §8.
>
> **Plan doc** (investigation, decisions, phases, acceptance criteria).
> Goal: make the dynamic entity/character shadows that the stock client already
> renders project onto the dynworld voxel terrain, then add bounded shadow
> casting for dyn flora. Other shadow systems found during the audit are
> inventoried here with an explicit disposition.
>
> System docs this plan builds on and must not duplicate:
> `docs/DynClientRuntime.md` (dyn landscape render path, custom GLSL
> VP/PP/UBO state, debug commands), `docs/DynFlora.md` (big/small flora
> instance groups, plant sheet asset chain), `docs/DynMicroVegetation.md`
> (batched grass `CVegetableManager`), `docs/DynWater.md` (stock
> `CWaterShape` surface, reflection handling), `docs/DynMinimap.md` (separate
> orthographic top-down capture pass), `docs/VoxelTerrainCollision.md`
> (dyn terrain mesh lifecycle), `docs/DynShadows.md` (validated v1 receiver +
> selector knowledge).

## 0. Findings

### 0.1 Stock dynamic shadows are projected shadow-map overlays

The stock dynamic shadow path is **not** a light-space shadow map sampled by
terrain lighting. It is a per-caster projected shadow texture blended over the
already-rendered scene after landscapes:

1. `CClipTrav::clipShadowCasters()` (`nel/src/3d/clip_trav.cpp`) collects every
   registered `CTransform` caster, computes distance/screen fades and caps the
   candidate list (`maxCasterInScreen`, `maxCasterAround`), then
   `CShadowMapManager::selectShadowMapsToGenerate()` picks at most
   `maxPerFrame = 8` casters per frame. Casters are `CTransform` instances that
   implement `createShadowMap()`/`generateShadowMap()`; entities enable this
   through `CEntityCL::canCastShadowMap()`/`updateCastShadowMap()` and animated
   scene objects in `animated_scene_object.cpp`.
2. `CShadowMapManager::renderGenerate()` renders each selected caster into a
   small alpha-only shadow texture (then blurs it). `CShadowMap` owns the
   texture, `LocalProjectionMatrix`, `LocalClipPlanes`, `LocalBoundingBox`
   and fade values.
3. `CRenderTrav::traverse()` runs `renderGenerate()` → `renderLandscapes()` →
   `renderProject()`; the projection step is skipped during water-reflection
   renders. `renderProject()` sets fog to black, uses unlit material
   `_ReceiveShadowMaterial`:
   - stage 0 samples the shadow texture through object-space texcoord
     generation with a user texture matrix;
   - stage 1 samples the 512×1 edge-fade clamp texture with a second object-space
     texture matrix;
   - blend is `zero / invsrccolor`, depth write off, alpha test threshold
     `0.01`, unlit shading, and caster-dependent shadow color computed from
     ambient/diffuse and `getFinalFade()`.
4. For each receiver returned by the spatial grid, `renderProject()` computes
   `worldProjMat = shadowMap->LocalProjectionMatrix` translated by `casterPos`,
   derives `wsTextMat = invert(worldProjMat)`, applies the projector relative to
   `receiver->getReceiverRenderWorldMatrix()`, and calls
   `receiver->receiveShadowMap(...)`.

Only two receiver mechanisms exist in stock code: `CLandscape` (terrain) and
`CVisualCollisionManager` (collision/building meshes). `CTransform::receiveShadowMap`
is a no-op, so entities do not receive these shadow maps.

### 0.2 Why dyn terrain receives nothing today

The dyn landscape model already looks wired for receiving:

- `CDynLandscapeModel::traverseRender()` (`dyn_landscape_model.cpp`) calls
  `addShadowReceiver(this)` when `canReceiveShadowMap()`.
- `ClientCfg.Shadows` plus `!ClientCfg.Light` enables
  `Landscape->enableReceiveShadowMap(true)` at startup
  (`init_main_loop.cpp`), and the runtime config change calls
  `Landscape->enableReceiveShadowMap(ClientCfg.Shadows)` plus
  `ent->updateCastShadowMap()` (`main_loop_utilities.cpp`).
- `CDynLandscapeModel::receiveShadowMap()` calls the stock
  `CLandscape::receiveShadowMap()` with `_RenderWorldMatrix` and PZB.

But the stock `CLandscape::receiveShadowMap()` only renders
`CLandscape::_ShadowPolyReceiver` (with temporary `ZBias = -0.02`). That
triangle set is populated exclusively by stock tessellation through
`CLandscape::appendToShadowPolyReceiver(CTessFace *)`; dyn terrain never uses
stock tess faces and never adds a triangle to `_ShadowPolyReceiver`. The
receiver is therefore empty and every stock call draws nothing.

Two additional mismatches matter for any dyn receiver:

- **Transform mismatch.** Dyn regions are not rendered with the stock
  `_RenderWorldMatrix` / PZB-translated vertices. `CDynLandscape::renderRegion()`
  sets the model matrix to `translate(sectorPos) * scale(scale)` for each
  `CRegionMesh`, whose vertices are mesh-local. `CDynLandscapeModel`'s
  `_RenderWorldMatrix` is only `identity + PZBModelPosition`. The stock shadow
  material's user texture matrices are relative to
  `receiver->getReceiverRenderWorldMatrix()` (the PZB matrix), so reusing the
  passed material unchanged would project incorrectly on every region.
- **Clip-volume mismatch.** A whole region cannot simply be drawn with a
  projected texture: points outside the caster's shadow frustum/OBB would
  sample clamped or mirrored texture coordinates unless clipped against
  `shadowMap->LocalClipPlanes` translated by `casterPos`. Stock
  `CShadowPolyReceiver` performs this per-triangle clip; a direct overlay must
  preserve it.

`CDynLandscapeModel::getReceiverBBox()` uses a dummy box centered on
`Landscape->getOldRefineCenter()` with half-size `getTileNear() * 1.5f`, copied
from stock. Verify during implementation that this center is always refreshed
for dyn sessions (it is set by `CLandscape::refine()`, which the dyn model still
calls before `CDynLandscape::render()`) and that the radius covers every
resident mesh that can receive a nearby projected shadow.

Also note `CDynLandscapeModel::traverseRender()` currently lacks the stock
water-reflection guard (`!getOwnerScene()->getWaterReflectionManager().isRenderingReflection()`)
that `CLandscapeModel::traverseRender()` has. It must not register the receiver
(and the receiver must not run) during reflection passes.

### 0.3 Other shadow sources found

| Source | Current mechanism / wiring | Disposition in this plan |
|---|---|---|
| Player, NPCs, creatures, skeletons | `CEntityCL::canCastShadowMap()` / `updateCastShadowMap()` enable `CTransform` shadow maps when `ClientCfg.Shadows` is on. They already generate shadow textures. | Primary caster source for P1. Fix the dyn terrain receiver; no entity code changes expected. |
| Animated scene objects | `animated_scene_object.cpp` enables skeleton cast shadow map when `ClientCfg.Shadows`; same stock caster path. | Already covered by P1. |
| Big/small flora | `CDynInstanceGroupUser` wraps `CInstanceGroup`; `CInstanceGroup::addToScene()` creates `CTransformShape` instances from plant `shapeName`s (rooted/scaled by dyn placement). No cast-shadow flags are enabled, and enabling all instances would allocate/iterate many casters and compete with the stock 8-map budget. | P3: bounded, distance-capped selection of nearby `CTransformShape` instances via a dyn-owned selector. No per-plant permanent shadow maps. |
| Microvegetation (grass) | `CDynVegetableBlock` / `CVegetableManager` / `CVegetableInstanceGroup` render batched vegetation through the stock vegetable path; there is no `CTransform` or per-plant object. Stock vegetable rendering does not cast runtime shadow maps. | Out of the stock shadow-map caster path. P4 is an optional decision-gated cheap/grouped shadow or contact darkening only; no per-plant shadow maps. |
| Ambient micro-life FX | `CDynMicroLifeManager` spawns `CTimedFX` groups via `CTimedFXManager` (`CSeasonFXSheet`), not opaque `CTransform` meshes. | Excluded (particles/billboards; not meaningful shadow-map casters). |
| Dyn ocean surface | `CDynWater` clones a stock `CWaterShape` and replaces its polygon with one world quad; it is not registered as a shadow receiver or caster. `CDynWater` already disables realtime water reflection / scene water env-map features. | Excluded from the terrain overlay (do not darken water surface with terrain receiver). Revisit receiving on water only if separately requested; reflections must remain shadow-free. |
| Collision/building meshes | `CVisualCollisionManager::receiveShadowMap()` independently receives projected shadows on collision meshes. | Unchanged; ensure dyn receiver leaves driver/material state clean before/after VCM receives. |
| Legacy landscape polygon drawer | `CLandscapePolyDrawer` is a separate stock stencil/geometry path, not part of `CShadowMapManager`. | Unchanged / out of scope. |
| Static lightmaps and `DontCastShadow*` flags | Lightmap baking/static-lighting hints in `mesh_lightmapper` / `zone_lighter` / `instance_lighter`; not runtime projected shadow maps. | Out of scope; do not reuse as runtime caster toggles. |
| UI/text/drop shadows | Client UI rendering only. | Out of scope. |

### 0.4 Constraints discovered

- `CRegionSubMesh::bindBuffers()` clears its CPU `m_vertices`, `m_indices` and
  `m_indicesMapping` after uploading the VB/IB. Dyn terrain geometry in memory
  is effectively GPU-only; there is no cheap CPU triangle list to clip per
  shadow or to copy into `CShadowPolyReceiver`.
- Feeding dyn triangles into `CShadowPolyReceiver` (Alternative B) would
  require retaining or duplicating all terrain triangles in CPU memory plus a
  parallel world-space grid, add/remove work on every chunk page, LOD change
  and voxel edit, and a large persistent memory cost. It was rejected.
- `CDynLandscape::render()` sets and then tears down custom VP/PP/UBO state:
  `beginRegionDraw()` binds the dyn landscape program(s) and `NlDynLandscape`
  UBO; `endRegionDraw()` unbinds UBOs, clears material textures 0/1 and resets
  the model matrix to identity. The minimap top-down render is a separate
  orthographic pass (`CDynLandscape::renderTopDown()`), and shadow projection
  must not leak into it.
- `ClientCfg.Light` sessions intentionally skip stock landscape shadow
  reception at startup; keep that behavior. Runtime `ClientCfg.Shadows`
  changes must continue to enable/disable the receiver and casters.
- Stock caster selection caps casters globally (`maxPerFrame = 8`,
  `maxCasterInScreen = 16`, `maxCasterAround = 64`). Flora selection must stay
  small and must not starve entity shadows.

## 1. Goals and non-goals

### Goals

1. Entity (player, NPC, creature, animated object) dynamic shadows generated
   by the stock `CShadowMapManager` are visibly projected onto dynworld terrain
   with stock-like softness, color, fade and slope behavior.
2. The receiver is dynworld-owned, respects dyn region paging/LOD transitions
   and voxel edits without geometry-sync corruption, and adds no persistent
   CPU copy of terrain triangles.
3. Nearby big/small dyn flora casts bounded projected shadows without
   overwhelming the stock caster budget or leaking resources when instance
   groups unload.
4. Rendering is suppressed during water-reflection and minimap passes; stock
   lighting/reflection/UI behavior is unchanged; runtime `Shadows` toggle works.
5. Debug/control commands and validation steps make tuning and regression
   checks repeatable.

### Non-goals (explicitly deferred or out of scope)

- Replacing the stock shadow-map system with light-space shadow maps or
  modifying stock `CShadowMapManager`/`CShadowPolyReceiver`.
- Shadows received by entities, buildings, water, or the legacy stock
  landscape path.
- Real projected shadow maps for individual microvegetation blades or
  micro-life particles.
- Changing `CVisualCollisionManager` shadow reception or static lightmaps.
- Changing `ClientCfg.Light` behavior.

## 2. Decisions

### D1 — Dyn terrain receives stock shadow maps through a dyn-owned overlay

Keep the stock shadow generation, fade accounting, caster selection and
`renderProject()` loop as-is. Implement the receiver on the dyn side:
`CDynLandscapeModel::receiveShadowMap()` routes to a dyn-owned method on
`CDynLandscape` (a differently named method is fine; stock
`CLandscape::receiveShadowMap` is non-virtual and must not be changed).
The model remains registered as a shadow receiver only when
`canReceiveShadowMap()` is true and never during water reflections.

### D2 — Draw resident region meshes directly with a dyn receiver pass, not `CShadowPolyReceiver`

For each shadow passed to the dyn receiver:

- Build the same world-space projection basis from the stock data:
  `worldProj = shadowMap->LocalProjectionMatrix` with its position shifted by
  `casterPos`; per mesh compute its local-to-shadow texture matrix from
  `inverse(worldProj) * meshMatrix`. Use `meshMatrix =
  translate(sectorPos) * scale(scale)` exactly as `renderRegions()` /
  `renderTransitions()` do.
- Cull meshes by intersecting the world AABB
  `CAABox::transformAABBox(meshMatrix, mesh->m_bv)` with the shadow world AABB
  (`shadowMap->LocalBoundingBox` shifted by `casterPos`). Only draw overlapping
  resident meshes (`m_regionsList[0..LOD_COUNT)`, plus transitions only if
  fade-aware rendering is added later).
- Render the existing `CRegionSubMesh` VBs/IBs with a dyn-owned shadow-receiver
  shader/material rather than the stock `_ReceiveShadowMaterial` directly. The
  pass must reproduce stock visual semantics while solving the dyn transform
  and clip-volume mismatches:
  - sample the stock `shadowMap->getTexture()` (stage 0 alpha projection);
  - use the shadow color already computed by `renderProject()` in
    `shadowMat.getColor()` and the stock fade value baked into it;
  - reproduce the stock stage-1 edge fade analytically from the projected
    UVW/edge distances (or sample the same clamp profile implemented in the dyn
    shader), so no access to stock-private `_ClampTexture` is required;
  - clip against `shadowMap->LocalClipPlanes` transformed by `casterPos`
    (discard fragments outside any clip plane, matching the stock shadow-volume
    intent) so terrain outside the shadow frustum/OBB is not darkened;
  - blend `zero / invsrccolor`, depth write off, alpha threshold `0.01`, unlit
    output, depth bias `-0.02` (verify sign against actual depth compare in the
    dyn path; stock uses this for PZB precision, while dyn uses true-world
    matrices, so test for both peeking and peter-panning).
- Skip transition meshes (`m_displayFactor < 1`) in the first implementation.
  A fading previous/next LOD pair overlaps; drawing both with the overlay would
  double-darken. If visual validation shows a noticeable shadow pop during LOD
  transitions, add a displayFactor-aware overlay rather than drawing both.
- No PZB translation is applied to dyn geometry in this pass; keep all overlay
  geometry in the same coordinate convention as `renderRegion()` so depth
  matches the main terrain draw.

State discipline: save/restore the model matrix, active VP/PP, bound UBOs
(including `NlDynLandscape`), material textures/stages and any modified driver
state before returning, so the next receiver in `renderProject()` (including
`CVisualCollisionManager`) and the rest of the frame see a clean baseline. Do
not change fog or light setup owned by `renderProject()`.

### D3 — Fix registration, reflection and bounds in the dyn model

- Add the missing `isRenderingReflection()` guard in
  `CDynLandscapeModel::traverseRender()` to match stock. No shadow receiver
  registration or projection occurs during water reflection.
- Ensure `getReceiverBBox()` is centered on a refreshed dyn refine/view center
  and uses a radius covering the resident shadow-receiving range. If
  `getOldRefineCenter()` is ever stale in dyn sessions, override the center
  from the dyn refine center/camera and document the invariant in
  `docs/DynClientRuntime.md` (or the future `docs/DynShadows.md`).
- Respect `enableReceiveShadowMap()` and `ClientCfg.Shadows`; initial enable
  remains governed by the existing `!ClientCfg.Light` startup path and runtime
  toggles from `main_loop_utilities.cpp`.

### D4 — Flora casting uses a small dyn-owned selection of stock `CTransformShape` casters

- Big/small flora instances are real `CTransformShape` objects created by
  `CInstanceGroup::addToScene()` inside `CDynInstanceGroupUser`. A new
  dyn-owned selector (e.g. `CDynFloraShadowSelector`, dynworld files) will
  maintain a small bounded active set (default cap configurable, initially
  leave room for entities within the stock 8-map budget, e.g. max 4 enabled
  flora casters) chosen from in-scene flora groups near the player/camera
  inside a configurable radius.
- Enable `CTransformShape::enableCastShadowMap(true)` only for selected
  instances; disable and release on selection eviction, `CDynInstanceGroupUser`
  removal, continent clear, or `ClientCfg.Shadows` off. Use hysteresis/
  throttling so plants do not thrash the stock caster list or fade accounting.
- Verify on real plant shapes that `modelCanCastShadowMap()` is true and
  `createShadowMap()` works for their mesh type. If a plant shape type cannot
  cast through stock `CTransform`, exclude that shape and log it once in the
  probe rather than falling back to per-instance custom casters silently.
- Do not enable casting on every flora instance. No persistent shadow map per
  plant; stock `CShadowMap` objects/textures are only allocated for the bounded
  active casters.
- Microvegetation is not converted into per-plant casters. P4 is optional and
  decision-gated on visual/perf need (a grouped/cheap contact approach only).

### D5 — Keep separate shadow systems untouched; water is not an overlay target

- Leave `CVisualCollisionManager`, `CLandscapePolyDrawer`, static lightmap
  flags, micro-life FX and UI text shadows unchanged.
- The terrain receiver must not draw over the dyn water surface or water
  reflection pass. Water-surface receiving/casting is deferred unless separately
  requested.

### D6 — Dyn controls and observability

Add dyn debug commands (following the existing `dyn_*` catalog in
`dyn_landscape_user.cpp`), reporting only on change to avoid log spam:

- `dyn_shadow` — state: receive flag, `ClientCfg.Shadows`, reflection/minimap
  suppression, last frame's shadow count, receiver mesh count/draw triangles,
  approximate CPU/GPU timing (if profiling hook available).
- `dyn_shadowflora [state|on|off|max N|dist D]` — inspect/configure the flora
  selector cap and radius.

More commands only if needed during validation; keep them documented in the
future system doc.

### D7 — Footprint: dynworld-owned only

Expected files: `ryzom/client/src/dynworld/dyn_landscape.{h,cpp}` (receiver
pass/shader/material state), `dyn_landscape_model.{h,cpp}` (route, reflection
guard, bbox), `dyn_landscape_user.cpp` (debug commands), a new dynworld selector
pair for flora (e.g. `dyn_flora_shadow.{h,cpp}`), and docs. No `nel/*` or
non-dynworld client edits are planned. If a shared edit becomes unavoidable,
record the reason, keep it minimal, and mark the phase/validation that permits
removing it.

## 3. Phases

### P0 — Probe and validate render primitives (no user-facing change)

- Build a probe/diagnostic path in dynworld code to confirm on a live dyn
  landscape: a stock entity shadow map produces a non-null texture and valid
  `LocalProjectionMatrix` / `LocalClipPlanes` / `LocalBoundingBox`; the dyn
  region matrices are `translate(sectorPos) * scale(scale)`; a simple
  screen/test overlay can sample `shadowMap->getTexture()` and reproduce stock
  edge fade/alpha behavior.
- Confirm which dyn flora shapes are `CTransformShape` cast-capable
  (`modelCanCastShadowMap()` true, `createShadowMap()` safe) and inspect plant
  instance counts per active `CDynInstanceGroupUser`.
- Record exact stock shader math needed for the dyn receiver (projection UVW,
  edge fade, blend/color/alpha test, depth bias) in the plan/notes; no shared
  edits.

Acceptance: one test entity shadow is sampled and projected correctly onto a
resident dyn mesh with mesh-local transform and clip planes; probe confirms
plant shape capability and counts; no crashes; logs/commands documented.

### P1 — Dyn terrain receiver core (entity shadows)

- Implement the dyn receiver hook in `CDynLandscape` called from
  `CDynLandscapeModel::receiveShadowMap()`; implement the receiver pass and
  shader/material with per-mesh texture matrix, world-AABB culling, clip-volume
  discard, edge fade, stock blend/alpha/depth semantics, and state restoration.
- Add the water-reflection guard in `CDynLandscapeModel::traverseRender()` and
  keep receiver registration gated by `canReceiveShadowMap()`.
- Ensure minimap top-down captures do not run/contain the overlay (they are
  separate from `renderProject()`; verify state and pixels).
- Add `dyn_shadow state` basic diagnostics.

Acceptance: player/NPC/creature shadows are visible on flat and sloped dyn
terrain, stay clipped to the shadow volume, fade with distance, do not
z-fight or bleed through terrain, and disappear in water-reflection/top-down
passes. Toggling `ClientCfg.Shadows` off/on removes/restores shadows cleanly.
No shared files modified.

### P2 — Receiver robustness, transitions and performance

- Validate/refine `getReceiverBBox()` center and radius for dyn sessions;
  ensure teleports, paging and voxel edits under/near a shadow do not leave
  stale receiver geometry or missing shadows.
- Decide transition handling after testing LOD changes: if skipping
  `m_displayFactor < 1` causes visible pops, add fade-aware overlay; otherwise
  record the decision and keep skipping to avoid double-darkening.
- Test multiple simultaneous casters (up to the stock 8-map budget), stock
  debug toggles (`g_renderLegacyLandscape`, `g_useVP`, `g_usePP`), and
  `g_renderVegetables`/vegetable render paths for state leakage.
- Profile receiver cost in dense terrain: verify only shadow-bbox-overlapping
  meshes are drawn, no CPU vertex/IB readback per frame, and acceptable frame
  time with default casters.

Acceptance: stress checklist passes (teleport, voxel edit/regeneration,
sector eviction/addition during a shadow, LOD transition, multiple casters,
runtime toggle); no state contamination after the receiver; measured frame
time stays within agreed budget; results and any tuning constants recorded.

### P3 — Bounded big/small flora casters

- Implement `CDynFloraShadowSelector` (dynworld files) scanning active
  `CDynInstanceGroupUser` instance groups near the player/camera on a throttled
  schedule. Select up to the configured cap (e.g. default 4) within radius,
  with distance hysteresis, skipping ineligible/unloaded/hidden instances and
  (if appropriate) submerged foliage.
- Enable/disable `CTransformShape` cast shadow flags safely; hook teardown into
  instance-group removal, continent clear, `ClientCfg.Shadows` change and
  reflection pass guards. Verify entity shadows remain prioritized/visible
  alongside selected flora.
- Add `dyn_shadowflora` controls and state reporting.

Acceptance: nearest big/small flora visibly cast onto dyn terrain when on;
never more than the cap enabled; no repeated create/delete thrash while moving
slowly; disabling/teleporting/evicting the group releases casters without
crash/leak; entity shadows still render; DEBUG/state dump shows bounded counts.
Dense-flora frame-time delta measured and recorded.

### P4 — Optional microvegetation / cheap ground-contact shadows (decision gate)

Only if P3 validation shows the lack of grass shadows is visually important:
choose a dyn-owned cheap approach (e.g. grouped low-poly shadow proxies or a
soft contact-darkening pass driven by nearby plant placements) rather than
per-blade shadow maps. Requires its own budget/perf and visual acceptance
before landing. Default: defer; microvegetation remains without projected
shadow maps, matching stock vegetation behavior.

### P5 — Other sources, water and legacy parity verification

- Verify the dyn water surface is not darkened by the terrain overlay and that
  water-reflection renders never generate/project shadows; if the dyn water
  setup ever enables reflections again, confirm the new guard prevents double
  projection.
- Confirm micro-life FX, `CVisualCollisionManager` buildings, `CLandscapePolyDrawer`
  and the legacy stock landscape path are unaffected.
- Decide/document whether water-surface shadow receiving is wanted as a future
  item (default: out of scope).

Acceptance: regression pass on water/reflection/minimap/buildings/micro-life;
no unintended shadow overlay on water or in captures.

### P6 — Hardening, tests, documentation and handoff

- Add pure-unit tests for any extracted math helpers (AABB overlap, shadow
  clip-plane translation, mesh/local-to-shadow matrix derivation) in the dyn
  test home; keep GPU-only validation in the manual checklist.
- Promote validated system knowledge (pipeline, math, commands, performance
  numbers, pitfalls) to `docs/DynShadows.md`; update links/notes in
  `docs/DynClientRuntime.md`, `docs/DynFlora.md`, `docs/DynWater.md` only where
  their systems are affected. Add the new system doc row to `AGENTS.md` when it
  exists.
- Record final defaults (`dyn_shadowflora` cap/radius) and any deferred items
  (microvegetation, water receiving). Close the plan and strip plan references
  from code/comments per `AGENTS.md` once finalized, leaving the plan doc as
  historical scaffolding.

Acceptance: tests/build green; validation checklist recorded; system doc and
index updated; no dangling plan/phase tags in code or docs.

## 4. Acceptance checklist (overall)

- [ ] Entity shadows project onto dyn terrain (flat, slopes, ridges, valleys)
      with correct clip-volume bounds, fade, color and no z-fighting.
- [ ] `ClientCfg.Shadows` runtime toggle enables/disables receiver and casters;
      startup with `ClientCfg.Light` unchanged.
- [ ] No shadow overlay in water-reflection renders or minimap top-down
      captures; water surface not darkened as terrain.
- [ ] Terrain paging, LOD transitions, teleports and voxel edits do not leave
      stale shadow geometry or crash; no persistent per-frame CPU terrain copy.
- [ ] Flora selection is capped, has hysteresis, releases resources on
      unload/toggle, and leaves entity shadows visible.
- [ ] Micro-life, VCM buildings, legacy stencil drawer and static lighting
      untouched; only dynworld files plus docs modified.
- [ ] Performance and plant-capability numbers recorded in the plan/system doc;
      commands `dyn_shadow`/`dyn_shadowflora` work and are documented.

## 5. Validation protocol (manual + automated)

1. Build client and dyn test modules per `docs/TestEnvironmentNotes.md` /
   `docs/UnitTesting.md`; run existing dyn suites to ensure no regressions.
2. Launch a dyn session (`pipeline/client_dev/local` setup per
   `docs/DynClientRuntime.md`) with a terrain area containing a flat field, a
   steep cliff/slope and a valley; verify an entity cast shadow under the
   default sun in each area.
3. Toggle `ClientCfg.Shadows` off/on in console; verify overlay and entity
   casters toggle; dump `dyn_shadow state` before/after.
4. Capture a minimap tile and force a water-facing view if reflections are
   enabled; verify no shadow overlay appears in the capture or reflection.
5. Voxel-edit a tile under a projected shadow, let the mesh regenerate, and
   check the shadow follows the new surface without stale triangles/crash;
   teleport across sectors and observe LOD transitions.
6. Enable `dyn_shadowflora`, stand in dense flora, and verify nearest plants
   cast bounded shadows, move slowly to test hysteresis, unload a sector while
   a plant is casting, and toggle shadows off to verify teardown.
7. Log frame times with 0/1/4/8 casters and dense flora; record results in
   `docs/DynShadows.md`.

## 6. Open items to resolve during P0/P2

- Exact status of stock water reflection in dyn sessions when
  `CDynWater` disables realtime reflection: keep the guard regardless, but
  document the active path.
- Whether `getOldRefineCenter()` is reliably updated before dyn
  `traverseRender()` every frame; if not, switch the receiver bbox source to
  the dyn active refine/camera center.
- Whether stock `CShadowMap::LocalBoundingBox` is populated for every caster
  type used by entities/animated objects; if a caster leaves it empty, fall
  back to a conservative bounds test for that shadow (without widening every
  frame unnecessarily).
- Validate plant shape `modelCanCastShadowMap()` coverage and whether any
  `CTransformShape` casters need per-shape shadow depth settings
  (`ShadowZDirClampLandscape` / `ShadowMaxDepthLandscape`) to avoid long thin
  plant shadows or missing contact.
- **Intermittent dark ground blobs (open, P2)** — seen 2026-12-17/18 in the
  desert spawn area (world ≈ 21541,-33730) and near the player's feet in
  config screenshots. Evidence gathered 2026-12-18:
  - They disappear when `ClientCfg.Shadows` is toggled off, so they are
    shadow-overlay artifacts, not terrain texture.
  - At the blob location `dyn_shadow state` reports `lastShadows=1`
    (only the player entity casts; the flora selector is at 0/4 there), so
    the blobs come from the player's own shadow map projection — suspect
    shadow acne / clip-volume or z-bias tuning at distance/grazing angles.
  - They are view-angle dependent (not visible from every camera angle) and
    intermittent.
  - **Leading hypothesis (2026-12-18)**: the stock `_ReceiveShadowMaterial`
    has a second texture stage — the **clamp texture** (`_ClampTexture`, a
    512x1 near/far alpha gradient sampled along the light axis via user tex
    mat 1, `CShadowMapProjector::applyToMaterial`) that fades the shadow at
    the shadow-map frustum edges. If that stage is not effective in the dyn
    draw path (bind or texcoord-gen), the shadow map's clamped border
    sampling smears onto mid-distance terrain inside the clip volume —
    matching the blobs' soft round look, their location toward the light
    axis, and `lastShadows=1` (player map only). Verify by checking tex 1
    binding/texcoord gen in the GL3 driver for the dyn `renderTriangles`
    path; fallback: tighten the per-mesh draw to the projection frustum.
  - Separate, non-shadow glitched geometry also appears in the same area
    (white/pink translucent streak, dark cone, purple banded cylinder) —
    persists with shadows off; likely a microvegetation/vegetable atlas or
    material issue, tracked outside this plan (see `docs/DynMicroVegetation.md`).

## 7. Validation progress log

### 2026-12-18 — P1/P3 runtime validation (local shard + client, Release build 18:54)

Teleport note: client-side `/pos`/`.pos` is local-only and GPMS yanks the
player back (TP:CORRECT); use the EGS console command instead — type
`Position Dyna <x>,<y>,<z>` (case-sensitive) into the `egs_mainland` service
console window (see `docs/ShardRuntimeOps.md` §9).

- **P1 receiver**: player shadow renders correctly on dyn terrain (flat sand
  and slopes), soft gray stock look; `dyn_shadow state` counters sane
  (`clipPlanes=6`, meshes/draws/tris per frame).
- **P3 selector at the lakes** (teleported to `Position Dyna 21860,-34215,8`,
  dry shore at the `tr_s3_flower_*` cluster, sheets 46128/46384/46640):
  - `dyn_shadowflora state`: `active=4/4`, casters
    `tr_s3_flower_a.shape`@3.9m/@7.6m, `tr_s3_flower_b.shape`@10.4m/@11.0m;
    instance world positions match the voxel cache scan exactly
    (confirms `CInstance::Pos` is world-space for dyn IG groups).
  - Flora shadows visible on sand (A/B screenshots: shadow present with
    selector on, gone with selector off).
  - `/dyn_shadowflora off` → `active=0/4` (all released, shadows disappear);
    `on` → re-selects 4/4. Teleport away → `active=0/4` on IG unload
    (`releaseFromGroup`), no crash; teleport back → re-selects.
  - Unsupported shapes logged once each (11 at the lakes, incl. all
    CMeshMultiLod palms/birches/ferns); `interval=500ms` throttling confirmed
    (`CTime::getLocalTime()` is milliseconds on Win32 and Unix).
  - Scan cost at lakes: ~394 groups / ~865 instances per 500 ms scan;
    at desert spawn ~207 groups / ~651 instances.
- **Suppression guards**: water surface not darkened (receiver only draws on
  dyn region meshes; stock `CWaterShape` untouched); minimap capture uses
  `CDynLandscape::renderTopDown()` which draws meshes directly and never
  registers the receiver; water-reflection guard in `traverseRender()`.
- **Black blobs**: see open item above (§6) — shadow-overlay artifacts from
  the player's own shadow map; root cause not yet determined.

## 8. Version 2 (active plan) — dyn-owned MultiLOD flora casters

Goal: let the big flora and the desert/forest small flora (all
`CMeshMultiLod`, currently unable to cast dynamic shadow maps — see
`docs/DynShadows.md` § "Stock limitation") cast dynamic shadows onto dyn
terrain, without touching shared `nel/*` code.

Background: the stock `IsShadowMapCaster` flag is set only by `CMeshInstance`
and `CSkeletonModel`. Stock flora shadows in the legacy game are statically
baked by the `ig_lighter` static-light precompute, which cannot run at runtime
on procedurally generated dyn terrain. The v1 selector therefore covers only
the CMesh-capable lakes `tr_s3_flower_*`.

Proposed approach — a dyn-owned caster, footprint-clean:

- **D1 (v2)**: a dynworld-owned `CTransform` subclass (or wrapper) that
  renders a plant's LOD0 geometry into a stock `CShadowMap` during
  `renderGenerate()`. The stock shadow manager's caster list accepts any
  `CTransform*`, so a dyn caster can join it without stock changes.
- **D2 (v2)**: geometry source — extract the multi-LOD shape's highest-LOD
  mesh (or build a dyn-owned merged mesh from the plant sheet's mesh asset
  chain, see `docs/DynFlora.md`) once per shape name and share it between
  caster instances; do not copy geometry per instance.
- **D3 (v2)**: integration with the v1 selector — the selector's candidate
  probe currently rejects `modelCanCastShadowMap()==false` shapes; extend it
  so MultiLOD shapes become candidates backed by a dyn caster instead of the
  stock instance, keeping the same bounded cap/radius/hysteresis budget.
- **D4 (v2)**: lifecycle — dyn casters are created/destroyed with their IG
  (load/unload hooks already exist for the v1 selector), respect the stock
  8-maps-per-frame generation budget, and release before IG removal.
- **D5 (v2)**: validation — entity shadow priority under the generation
  budget with many dyn casters, frame cost with 0/1/4/8+ casters, and the
  black-blob open item (§6) must be understood first or in parallel, since
  dyn casters will exercise the same receiver path.

Open questions for v2:

- Does shadow generation (`CShadowMapManager::renderGenerate`) render the
  caster through virtual transform methods (so a dyn subclass can supply the
  geometry), or does it downcast to concrete model types? This decides
  whether D1 is a clean subclass or needs a small, documented, strippable
  stock hook.
- Per-shape shadow depth settings (`ShadowZDirClampLandscape` /
  `ShadowMaxDepthLandscape`) for long thin plant shadows — still open from
  v1 (§6).
