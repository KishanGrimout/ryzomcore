# DYNWORLD_MINIMAP_PLAN — in-game minimap from top-down terrain-mesh rendering

> **Plan doc** (scaffolding): decisions, phases, acceptance criteria, progress.
> System knowledge produced by this work goes into a new `docs/DynMinimap.md`
> system doc once validated (see §8). Related system docs:
> `docs/DynClientRuntime.md` (client init, `dyn_*` command catalog,
> `CDynLandscape` render path), `docs/VoxelMessageChain.md` (voxel edits),
> `docs/LegacyAssetInventory.md` (client run dir / sandbox).

## 1. Goal

An in-game minimap for dyn worlds whose terrain imagery is **generated from the
terrain meshes themselves**: an orthographic top-down render of the resident
`CRegionMesh`es into a render-target texture, displayed in a **north-up
rectangular** UI window with entity dots on top.

Decisions confirmed with the product owner:

- **Form factor: north-up rectangle.** Own UI group (not the circular HUD
  radar), camera-independent orientation, player marker centered or tracked.
- **Freshness: on terrain change, asynchronous.** The image does not need to
  be super fresh: re-capture only when nearby terrain meshes change (voxel
  edits, region paging), debounced and budgeted — never a per-frame render.

## 2. Why meshes (and what that buys)

- Dyn terrain is fully dynamic (voxel edits re-extract meshes); there is no
  static continent tile art to fall back on, so the map imagery must be
  derived from the same data that renders the world.
- The meshes already carry everything the minimap needs: world placement
  (`dyn_landscape.cpp:1745` `renderRegions` computes per-region
  translate/scale from `CSectorLod::idToPos`), per-submesh diffuse textures
  (`CRegionSubMesh::DiffuseTop`), and lods (`m_regionsList[LOD_COUNT]`).
- A mesh re-render automatically matches what the player sees (same textures,
  same shapes, including player-made edits) with zero extra data pipeline.

## 3. Key integration facts (verified in source)

| Fact | Where |
|---|---|
| Region meshes per (lod, sectorId), world matrix = translate(posF)·scale | `dyn_landscape.cpp:1745` `renderRegions`, `renderRegion` at `:1678` |
| Mesh commit points (all dynworld-owned files) | `dyn_landscape_user.cpp:438` (mesh visible), `:1367` (transition), `:1528` (deferred command) |
| Driver render-to-texture: `IDriver::setRenderTarget(ITexture*, …)`, texture needs `ITexture::setRenderTarget(true)` | `nel/include/nel/3d/driver.h:1062`; worked example: `nel/src/3d/water_env_map.cpp:131-227` (setup → render → `setRenderTarget(nullptr)` restore) |
| Stock radar is spots-only over a static `w_radar.tga` (`compass.xml:388,401`); entity-iteration + spot-draw pattern to reuse | `interface_v3/view_radar.cpp` `draw()` |
| UI view registration point (shared file, one-line change) | `interface_v3/register_interface_elements.cpp` |
| UI draws through `CViewRenderer` (file-backed textures); a dynamic RT texture must be drawn by the view itself via the driver | `nel/include/nel/gui/view_renderer.h` (`CTextureId` has no dynamic-texture path) |
| Dyn-session gating flag for UI visibility | `IsInDynWorldSession` (`docs/DynClientRuntime.md` §1) |

## 4. Design decisions

- **D1 — Capture = ortho top-down pass over resident meshes.** A dedicated
  dynworld-owned class (e.g. `CDynMinimapCapture` in
  `ryzom/client/src/dynworld/minimap*.cpp/h`) owns:
  - an `NL3D::ITexture` render target (`setRenderTarget(true)`, e.g. 1024×1024
    RGBA, wrapped in `CTextureUser` for driver calls);
  - a capture entry point that: saves driver state → `setRenderTarget` →
    clear → sets an ortho frustum + top-down camera (looking down −Z, world
    +X right, +Y up = north up) → iterates `m_regionsList` reusing the
    `renderRegions` matrix math with a **simplified material** (unlit
    diffuse-top texture, no fog, no landscape VP/PP — disable the custom
    programs for this pass so the builtin pipeline texmods the tile) →
    restores render target and state.
  - Depth testing ON with a z-range covering the terrain height span, so
    closer/finer geometry wins over coarse far-lod meshes where lods overlap.
- **D2 — Dirty-driven, debounced, main-thread.** "Asynchronous" means
  *scheduled*, not off-thread (the driver render pass must run on the render
  thread, like water env map updates). Triggers mark a dirty flag:
  - region mesh inserted/replaced within the capture extent (hook at the
    `dyn_landscape_user.cpp` commit points — dynworld-owned);
  - player moved more than `extent/4` from the last capture center
    (re-center + recapture);
  - explicit command (`dyn_minimap capture`).
  A per-frame pump coalesces dirty flags and captures at most once per
  debounce window (start: ≥ 1 s between captures; budget: one capture per
  frame max, optionally split per-lod into consecutive frames if a capture
  measurably spikes frame time — measure in P1 before adding splitting).
- **D3 — Extent & lods.** Capture covers a square around the player
  (default 512 m, config var + debug command). Prefer lod 0 meshes near the
  center; higher lods fill the outer area. All resident meshes of a lod may
  be rendered; the depth test plus lod ring layout makes explicit filtering
  unnecessary at first (verify in P0).
- **D4 — UI: dynworld-owned view class.** New `CViewDynMinimap`
  (dynworld client file) derives from `CViewBase`:
  - `draw()`: flush pending UI quads, then draw the RT texture as a quad via
    `CViewRenderer::getDriver()` with UI render states re-established
    afterwards (the RT is not a `CViewRenderer` file texture; `CTextureId`
    cannot hold it).
  - World→view mapping: north-up linear map (x → right, y → up), player at
    center; entity dots drawn on top reusing the `CViewRadar`
    entity-iteration/spot pattern (entities map through the same transform,
    clamped to the view edge when outside).
  - Registration in `register_interface_elements.cpp` — **shared-file change
    #1** (one `registerInterfaceElement`-style line; permanent, justified
    here, not strippable but minimal).
  - XML: a new group in `data/gamedev/interfaces_v3/compass.xml` (or a
    dedicated `minimap.xml` included from the HUD), visibility gated on
    `IsInDynWorldSession` via the standard UI conditional/link mechanism.
- **D5 — Renderer/driver support.** Target the GL3 driver's FBO path
  (already proven by bloom/water env map). No fallback CPU-rasterizer path in
  scope; if a driver lacks RT support the minimap simply stays empty (log
  once).

### D1 as built (P0)

The paragraph above is the accepted design; the pass itself is realized slightly
differently, for reasons found in the code:

- **The pass lives in `CDynLandscape::renderTopDown()`**
  (`dynworld/dyn_landscape.{h,cpp}`), not in the capture class: only the
  landscape owns the material, the user UBO and the region rendering plumbing,
  so the pass reuses `renderRegion()` instead of duplicating it. The capture
  class (`dynworld/minimap_capture.{h,cpp}`) keeps the render target, the
  request/debounce state, the driver save/restore, timing and the TGA dump.
- **The real landscape VP/PP + UBO path is used, NOT a simplified material.**
  The builtin texgen path renders these meshes black (the region mesh
  attributes and triplanar coordinate contract are shader-side, see the
  headers of `ryzom/client/data/shaders/dyn_landscape_vp.glsl`), so "disable
  the custom programs for this pass" is not viable. The pass therefore runs the
  production shader and neutralizes fog by pushing the fog planes out of the
  terrain height range (the scene fragment stage applies linear fog from
  `fogParams` without consulting the fog enable flag).
- **Camera:** the NeL 2D view basis (columns +X, +Z, −Y, i.e. the same rotation
  `CDriverUser::setMatrixMode2D()` uses — world +X → image right, +Y → image
  top = north up, view looking down −Z), translated above the tallest captured
  mesh; an identity rotation would look along world +Y, not down. The ortho
  projection is built with `CMatrix::ortho` and installed through
  `setFrustumMatrix()` — this never touches `_OODeltaZ`, and the saved frustum is
  restored with `setFrustumMatrix()` (view matrix via `setupViewMatrixEx()`
  with the camera position recovered from the saved inverse view).
- **Mesh selection:** region meshes only (`m_displayFactor >= 1`),
  transition/skirt meshes skipped; a per-mesh world-AABB overlap test on x/y
  against the captured square; lods drawn coarse → fine with a Z clear between
  lods so the finest resident mesh always wins.
- **Read-back:** `IDriver::getBufferPart()` while the capture FBO is still
  bound, then `CBitmap::flipV()` (getBufferPart keeps the GL bottom-up order),
  written as a 32-bit TGA into the client's current directory.
- **Command registration:** `dyn_minimap` is registered from
  `dynworld/minimap_capture.cpp` like the other `dyn_*` probe commands, so P0
  needs **no shared-file change at all**.

## 5. Footprint discipline (dynworld rules)

| Touch | Type |
|---|---|
| `ryzom/client/src/dynworld/minimap*.h/.cpp` (capture + view class) | dynworld-owned, no gate |
| `dyn_landscape.{h,cpp}` — top-down pass (`renderTopDown`) + pump call | dynworld-owned, no gate |
| `dyn_landscape_user.cpp` commit points → mark dirty | dynworld-owned, no gate |
| `interface_v3/register_interface_elements.cpp` (register view) | shared **minimal residual** — one registration line, justified here |
| `interface_v3/commands.cpp` `dyn_minimap*` commands | shared file, follows the existing `#if !FINAL_VERSION` `dyn_*` convention — **not used in P0**, the command is registered in `dynworld/minimap_capture.cpp` instead |
| `data/gamedev/interfaces_v3/*.xml` | client data, fine |

## 6. Phases & acceptance criteria

### P0 — Capture prototype (imagery proof)
Behind a `dyn_minimap` debug command (toggle / capture-now / write the RT to
a TGA for offline inspection). No UI yet.
- **AC0.1** `dyn_minimap capture` renders the current surroundings top-down
  into the RT and dumps a TGA that shows textured terrain matching the world
  (textures, shapes, edited voxels included).
- **AC0.2** Driver state after capture is fully restored (subsequent frames
  render identically to before — verify visually and via `dyn_shaderdebug`).
- **AC0.3** Capture cost measured (CPU/GPU timing in the log or a profiler
  note in `docs/DynMinimap.md`), informing the D2 debounce/split choices.

### P1 — Dirty tracking & capture lifecycle
- **AC1.1** A voxel edit near the player (fill/carve via contextual cursor)
  produces a refreshed minimap image within the debounce window, without any
  command.
- **AC1.2** Walking beyond `extent/4` recenters the image; paging in new
  regions at the extent border marks dirty too.
- **AC1.3** Steady-state cost is zero when nothing changes (no captures, no
  per-frame work beyond a dirty-flag check).

### P2 — UI integration
- **AC2.1** North-up rectangular minimap visible in dyn sessions (hidden in
  legacy sessions), showing the RT imagery + player marker + entity dots
  (reuse of radar spot textures acceptable).
- **AC2.2** The view renders correctly under UI scaling and window resize,
  and does not disturb stock UI drawing (flush order / state restore).
- **AC2.3** Full-screen map toggle or zoom control exists only if trivial;
  otherwise recorded as future work.

### P3 — Validation & consolidation
- **AC3.1** Live smoke in the client sandbox: enter dyn session, edit voxels,
  walk across region borders, verify imagery freshness and zero steady-state
  cost; record results in `docs/DynMinimap.md`.
- **AC3.2** System doc `docs/DynMinimap.md` exists (capture pipeline, dirty
  triggers, tuning knobs, debug commands, pitfalls); this plan carries no
  inbound references afterwards and its knowledge is consolidated.

## 7. Risks / open points

- **Driver state around RTT:** the landscape pass uses custom VP/PP + UBOs;
  the capture pass must neutralize them (`g_useVP/g_usePP` locals or program
  unbind) and restore. P0 AC0.2 exists for exactly this.
- **Fog & lighting baked into tiles:** unlit diffuse tiles may look flat;
  acceptable for a minimap v1 (shading-by-height is future work).
- **Lod overlap / skirts:** transition meshes (`CSkirtRegionMesh`,
  `m_transitionsList`) may or may not be desirable in the capture; decide
  from P0 imagery.
- **Texture aspect:** RT resolution vs extent ratio fixed at 2 px/m
  (1024/512); tunable via config.
- **UI quad + custom texture:** drawing a non-`CViewRenderer` texture inside
  `draw()` requires care with the UI quad cache flush; the water-env-map and
  radar draw code are the two references.

## 8. Progress

- [ ] P0 capture prototype — **implemented 2026-12-02, build/validation pending**
  - `dynworld/minimap_capture.{h,cpp}`: render target (`CTextureOffscreen`,
    depth+stencil, no mipmaps, clamp), request state, driver save/restore,
    read-back, TGA dump, timing/counters, `dyn_minimap` command.
  - `dynworld/dyn_landscape.{h,cpp}`: `renderTopDown(center, extent)`, the
    `beginRegionDraw()`/`endRegionDraw()` extraction shared with `render()`,
    and the pump call at the end of `render()` (skipped while a water
    reflection pass is rendering).
  - Command surface: `dyn_minimap` (state), `dyn_minimap capture [<extent>]`,
    `dyn_minimap tga [<extent>]` (writes `minimap_capture.tga` in the client
    working directory), `dyn_minimap size <px>`, `dyn_minimap extent <m>`.
  - Capture center: the landscape refine center (player position), so the
    captured square follows the camera; texture = 1024 px by default, 512 m.
  - Compiled and linked clean (Release client, 2026-12-02); the worktree client
    build recipe (external package roots, the `LIBXML_STATIC` link trap,
    `FINAL_VERSION=OFF` for the sandbox client name) is in
    `docs/TestEnvironmentNotes.md` §4.1.
  - Still to do for P0 sign-off: run in the sandbox, check AC0.1 (textured
    terrain, edits visible), AC0.2 (`dyn_shaderdebug` + visual comparison of the
    frame after a capture), AC0.3 (record the `DYNMINI: capture #n ... ms` line
    here and in the eventual system doc).
- [ ] P1 dirty tracking & lifecycle
- [ ] P2 UI integration
- [ ] P3 validation & doc consolidation
