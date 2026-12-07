# DYNWORLD_MINIMAP_PLAN — in-game minimap from top-down terrain-mesh rendering

> **Plan doc** (scaffolding): decisions, phases, acceptance criteria, progress.
> System knowledge produced by this work goes into a new `docs/DynMinimap.md`
> system doc once validated (see §8). Related system docs:
> `docs/DynClientRuntime.md` (client init, `dyn_*` command catalog,
> `CDynLandscape` render path), `docs/VoxelMessageChain.md` (voxel edits),
> `docs/LegacyAssetInventory.md` (client run dir / sandbox).

## 1. Goal

An in-game map for dyn worlds whose terrain imagery is **generated from the
terrain meshes themselves**: orthographic top-down renders of the
`CRegionMesh`es, stored as **world-anchored tiles** and accumulated into a
persistent map of the areas the player has explored. The map is browsable
(pan/zoom, explorer-style) and is displayed north-up with the player marker and
entity dots on top. A small HUD minimap is one viewport over the same tile
store, not a separate always-recentered image.

Decisions confirmed with the product owner:

- **Form factor: north-up rectangle.** Own UI group (not the circular HUD
  radar), camera-independent orientation, player marker tracked on the map.
- **Growth by exploration, persisted.** The map is not an always-centered view
  of the surroundings: each visited area is captured once into a fixed
  world grid and stays on the map, so the player can later look at everything
  explored. Exploration accumulates across sessions and is never erased by
  moving away; terrain edits only refresh the affected tiles.
- **Freshness: on terrain change, asynchronous.** The image does not need to
  be super fresh: re-capture only when the affected terrain tiles change (voxel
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
| Stock radar is a round HUD bezel (`w_radar.png` is only the frame/crosshair art, `compass.xml:388`), with entity/landmark **spots** drawn over it by `CViewRadar::draw()` — no terrain imagery | `interface_v3/view_radar.cpp`, `graphics/interfaces/v3/w_radar.png` |
| Stock world map (`CGroupMap`, M key) draws a **single pre-baked island texture** `<Island>_sp.tga` with zoom/pan; those cartographer exports are 4096²–8192² (up to 64 MB TGA per island) and completely static | `interface_v3/group_map.cpp` (`loadMap`, `worldToMap`, `ISLAND_PIXEL_PER_METER`) |
| Stock fog of war is an 8-bit explored mask per continent (`IFogOfWar`: world bounds + pixel grid, 0 = unexplored) intended as an overlay on the island map — **stubbed out** (`load`/`save`/`explored` commented "see this when server ready"), so there is no working exploration state to reuse, only the data model | `ryzom/common/src/game_share/fog_of_war.h`, `continent.{h,cpp}` `CFogOfWar` |
| UI view registration point (shared file, one-line change) | `interface_v3/register_interface_elements.cpp` |
| UI draws through `CViewRenderer` (file-backed textures); a dynamic RT texture must be drawn by the view itself via the driver | `nel/include/nel/gui/view_renderer.h` (`CTextureId` has no dynamic-texture path) |
| Dyn-session gating flag for UI visibility | `IsInDynWorldSession` (`docs/DynClientRuntime.md` §1) |

Stock survey note (2026-12-03, after checking the actual assets): the HUD
"radar" is a 128² round bezel with a crosshair (`w_radar.png`) plus entity
spots — it carries no terrain. The real stock map is the `CGroupMap` window,
which draws one large pre-baked `_sp.tga` per island (`ISLAND_PIXEL_PER_METER`,
`SMap` world bounds from the world sheet) with zoom/pan and a (disabled) fog
mask over it. So everything the stock client shows is static cartography; a map
built from live dyn meshes, with real exploration accumulation, is new work.

## 4. Design decisions

- **D1 — Capture = ortho top-down pass over resident meshes, per world tile.**
  A dedicated dynworld-owned class (`CDynMinimapCapture` in
  `ryzom/client/src/dynworld/minimap*.cpp/h`) owns the tile textures, the
  request state and the dump/debug surface. The pass itself renders an exact
  world square (one tile, D3) into a tile texture:
  - save driver state → `setRenderTarget` → clear → ortho frustum + top-down
    camera (looking down −Z, world +X right, +Y up = north up) → iterate
    `m_regionsList` → restore render target and state;
  - the region meshes use the production landscape VP/PP + UBO (the builtin
    path renders them black), fog is pushed out of range and the sun is
    replaced by a fixed hillshade (D1 as built);
  - depth testing ON; lods drawn coarse → fine with a Z clear between lods, so
    the finest resident mesh wins where lods overlap.
- **D2 — Exploration-driven, per-tile dirty, debounced, main-thread.**
  "Asynchronous" means *scheduled*, not off-thread (the driver render pass must
  run on the render thread, like water env map updates).
  - **Reveal:** the tiles covering the area around the player (player tile +
    a reveal radius, default 1 → 3×3 tiles) are captured when the player
    enters a tile that is not yet in the store. Exploration is monotonic: a
    captured tile stays on the map, and moving away/paging out never erases it.
  - **Terrain edits:** region mesh insert/replace marks only the tiles
    overlapping the sector's world AABB dirty (`dyn_landscape_user.cpp` commit
    points — dynworld-owned), and a completed lod transition marks its next
    mesh dirty again (mid-transition the new mesh has `displayFactor < 1` and
    the capture skips it). The player is necessarily nearby, so the meshes are
    resident and the tile can be re-rendered.
  - **Explicit command:** `dyn_minimap capture` / `png` / `tga`.
  - A per-frame pump processes at most N dirty tiles per debounce window
    (start: ≥ 1 s and ≤ 2 tiles; one tile is ~0.25 MP, measured in P0),
    prioritizing the tile under the player. No re-centering is involved: tile
    identity makes the image world-anchored by construction.
- **D3 — World tile grid (fixed, integer).** Tile world size `T = 256 m` and
  density `d = 2 px/m` → `512×512` px per tile, both definitive for the
  store/resampling (a config change requires a store version bump). Tile index
  `(tx, ty) = (floor(x / T), floor(y / T))` over the whole world (negative
  indices valid), tile center `((tx + 0.5)·T, (ty + 0.5)·T)`. Every capture
  uses the same texel density and orientation, so tiles abut without
  resampling. Lods: the pass renders all resident meshes overlapping the tile,
  coarse → fine (P0 validated this ordering).
- **D4 — UI: dynworld-owned view class over the tile store.** *(As built:
  `CGroupDynMinimap : CInterfaceGroup` in `dynworld/minimap_view.{h,cpp}`,
  not a `CViewBase` view and not a `CGroupMap` child — see below.)*
  - **Why a group, not a view:** plain `CViewBase` elements receive no
    mouse/wheel events in normal play (CWidgetManager dispatches mouse events
    to captures (`CCtrlBase`) and to the window under the pointer), so
    panning/zooming (AC3.2) needs an interface group's `handleEvent`.
  - **Why not reuse `CGroupMap`:** checked and rejected. Its map imagery path
    is hardwired to one continent-sheet file texture (`setMap`/`computeUVRect`
    sample a single `SMap` texture sized by continent bounds) with no hook for
    per-tile raw `ITexture*`; the `IDeco` system can only add child views,
    never replace the map imagery; and the pan/zoom state it would be reused
    for (`_MapMinCorner`, `_Scale`, `_WorldOffset`, `computeOffsets`) is
    private, so a dynworld child would have to override `draw()` and
    `handleEvent()` entirely anyway — while inheriting continent-manager,
    fog-of-war, mission-DB and R2 coupling (`checkCoords`, `setActive`,
    `handleEvent`) that has no meaning in dyn sessions. A self-contained
    group costs the same single shared-file registration line.
  - `draw()`: `makeNewClip`/`restoreClip` around custom drawing; the visible
    explored tiles are drawn with `CViewRenderer::drawCustom` (one modulate
    `UMaterial`, raw `ITexture*` bound via `CMaterial::setTexture`), the
    background with `drawFilledQuad` (not driver-clipped: filled exactly to
    the group rect) and markers/dots clamped to the group rect manually.
  - **Orientation:** render-target tiles (`CTextureOffscreen`) are GL
    bottom-up (south at V=0); store images (`CTextureMem` from PNG, row 0 =
    north) are upright. `drawCustom` puts `uv0Min.V` at the top of the quad,
    so the view flips V for render-target tiles only
    (`CDynMinimapCapture::isTileRenderTarget`).
  - **Load throttling & budget:** the view never pumps the capture; it loads
    evicted tiles through `ensureTileLoaded()` (at most 2 synchronous disk
    loads per frame) and raises the capture's resident budget to 64 while
    displayed (restored to the 16 default when the group hides or dies; hard
    cap 128 ≈ 128 MiB in `setResidentBudget`).
  - The view is a **world-space viewport**, not a captured snapshot: it follows
    the player by default, panning breaks follow, the wheel zooms (anchored on
    the cursor when not following); unexplored tiles stay blank; the player
    marker and entity dots (`getDisplayInRadar()`/`getColor()`, the `CViewRadar`
    pattern) are drawn on top with the same world transform.
  - Hidden in legacy sessions: `draw`/`handleEvent` early-return on
    `!IsInDynWorldSession` (no UI variable exists for that flag).
  - Registration in `register_interface_elements.cpp` — **shared-file change
    #1** (`REGISTER_REFLECTABLE_CLASS(CGroupDynMinimap, CInterfaceGroup)` +
    `minimap_view.h` include; one line, permanent, justified here,
    not strippable but minimal). The factory key ("dynminimap") is registered
    by `NLMISC_REGISTER_OBJECT` in the dynworld TU, force-linked by that line.
  - XML: a new top-level group `dyn_minimap` in
    `data/gamedev/interfaces_v3/map.xml` (the map UI home; compass.xml hosts
    the radar, not the map), self-registered with `<tree node="dyn_minimap">`
    like the `map`/`respawn_map` windows there.
- **D5 — Renderer/driver support.** Target the GL3 driver's FBO path
  (already proven by bloom/water env map). No fallback CPU-rasterizer path in
  scope; if a driver lacks RT support the map simply stays empty (log once).
- **D6 — Tile store & persistence.** The tile store is the map:
  - **Memory:** one `CTextureOffscreen` per resident tile (color + depth/stencil),
    held in an LRU budget (16 tiles ≈ 32 MB). Eviction releases only the device
    copy: the tile stays known and its image stays on disk, so explored areas
    never disappear. `ensureTileLoaded()` reloads a tile into a `CTextureMem`
    when the UI needs it, and a re-capture replaces that with a fresh offscreen
    target.
  - **Disk:** `<client dir>/save/minimap/v2/<px>px_<m>m/<shardId>/<tx>_<ty>.png`,
    one PNG per tile, written when the tile is (re)captured. A half-written
    file is impossible (temporary file + `CFile::replaceFile`); a lost tile is
    bounded by the write-queue drain: a normal quit flushes the queued writes
    in `~CDynLandscape`, a hard kill/crash loses only the images queued in the
    last ~3–4 s, and those tiles self-heal (missing → the reveal re-captures
    them on the next visit). No manifest: the store version, tile
    size and density are *in the path*, so changing any of them (or the shard)
    starts a fresh store instead of reusing stale imagery. The store is
    shard-wide, not per character — the dyn terrain (and its voxel edits) is the
    world, shared by every character on that shard. **Encoding and writing run on
    the dyn world worker pool** (`CParallelTaskManager`, through
    `CMapDeferredCommandManager`, the same pool that generates terrain meshes):
    a 512² PNG costs 100–180 ms of libpng work, which on the render thread
    showed up as a frame freeze on every capture. The capture now only pays
    render + read-back; the queued image (1 MB) is encoded on a worker at a
    priority just after the terrain tasks (`CTaskManager` runs the lowest
    priority value first: terrain ∈ [−1, 1], the write at 1.1) and the tile
    file is replaced atomically. The map adds no thread of its own. The queue is capped
    (24 commands) — past the cap the caller writes inline, so a stalled pool
    cannot grow memory without bound. A `clear` bumps the store generation so a
    command that has not run yet skips its encode and one that is already
    encoding refuses to replace the deleted file.
  - **Loading:** tiles already on disk are adopted at the first pump after login
    (`scanStore()`), so a restart does not re-capture the explored area.
    `CTextureMem` decodes on load; the decode currently runs on the render
    thread (per-tile, on demand) — moving it off-thread is a P3 concern.
  - **Invalidation:** `clearGeneratedMeshes()` drops the in-memory tiles and
    re-adopts the disk store on the next pump; tiles covered by the new meshes
    are marked dirty as they are generated. `dyn_minimap clear` deletes the
    files. A blank capture (no resident mesh) is *not* written, so it can never
    mask a valid image from an earlier session.
  - **Steady state:** no capture, no read-back, no allocation, no disk I/O
    while the player stands still on already-explored tiles.

### D1 as built (P0)

The paragraph above is the accepted design; the pass itself is realized slightly
differently, for reasons found in the code:

- **The pass lives in `CDynLandscape::renderTopDown()`**
  (`dynworld/dyn_landscape.{h,cpp}`), not in the capture class: only the
  landscape owns the material, the user UBO and the region rendering plumbing,
  so the pass reuses `renderRegion()` instead of duplicating it. The capture
  class (`dynworld/minimap_capture.{h,cpp}`) keeps the tile store/textures, the
  request/debounce state, the driver save/restore, timing and the dump.
- **The real landscape VP/PP + UBO path is used, NOT a simplified material.**
  The builtin texgen path renders these meshes black (the region mesh
  attributes and triplanar coordinate contract are shader-side, see the
  headers of `ryzom/client/data/shaders/dyn_landscape_vp.glsl`), so "disable
  the custom programs for this pass" is not viable. The pass therefore runs the
  production shader and neutralizes fog by pushing the fog planes out of the
  terrain height range (the scene fragment stage applies linear fog from
  `fogParams` without consulting the fog enable flag).
- **Fixed map lighting: the image must not depend on the time of day, but must
  keep the relief readable.** The production fragment stage multiplies the
  triplanar textures by the sun (`nlLights[0]` ambient/diffuse) plus the
  frame's handed-off point lights, so a plain capture darkens at night and
  follows the player's lamp. The shared landscape UBO gained a dedicated flag
  (`landscapeLightingParams.y`, push in `dyn_landscape.cpp` + branch in
  `dyn_landscape_fp.glsl`): `renderTopDown()` sets it for the pass and clears
  it afterwards, and the stage then replaces the real lights with a constant
  north-west hillshade (`dynLandscapeMapLighting()`: ambient 0.55 + diffuse
  0.45 from `normalize(-0.55, 0.55, 0.63)`; flat ground ≈ 0.83). Pure albedo
  was tried first and made the terrain look flat — the hillshade keeps the
  topology visible while staying identical at noon and midnight. The flag is
  off in the normal frame path, so production shading is unchanged.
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
  written as a 32-bit PNG or TGA — the writer follows the file extension, so
  `dyn_minimap png` writes `minimap_capture.png` (smaller, directly viewable)
  and `dyn_minimap tga` keeps the raw 32-bit TGA.
- **Command registration:** `dyn_minimap` is registered from
  `dynworld/minimap_capture.cpp` like the other `dyn_*` probe commands, so P0
  needs **no shared-file change at all**.
- **P0 intermediate state (superseded):** P0 captured a single square centered
  on the player (512 m / 1024 px, clamped to the window) because it only had to
  prove the imagery. P1 retargets the same pass to the fixed tile grid: the
  pass receives the tile center and `TileMeters` (256 m) and the capture class
  owns one 512² texture per tile. The P0 `size`/`extent`/`capture [<extent>]`
  command surface is replaced by the tile commands (`png`, `tile <tx> <ty>`,
  `reveal`, `clear`).

## 5. Footprint discipline (dynworld rules)

| Touch | Type |
|---|---|
| `ryzom/client/src/dynworld/minimap*.h/.cpp` (capture + view class) | dynworld-owned, no gate |
| `dyn_landscape.{h,cpp}` — top-down pass (`renderTopDown`) + pump call | dynworld-owned, no gate |
| `dyn_landscape_user.cpp` commit points → mark dirty (per tile) | dynworld-owned, no gate |
| `interface_v3/register_interface_elements.cpp` (register view) | shared **minimal residual** — one registration line, justified here |
| `interface_v3/commands.cpp` `dyn_minimap*` commands | shared file, follows the existing `#if !FINAL_VERSION` `dyn_*` convention — **not used in P0**, the command is registered in `dynworld/minimap_capture.cpp` instead |
| `data/gamedev/interfaces_v3/*.xml` | client data, fine |
| `save/minimap/<world-id>/<character>/*.png` | runtime data produced by the client, not source; safe to delete (rebuilds by exploring) |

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

### P1 — World tiles & exploration lifecycle
Retarget the P0 pass to the fixed world grid and make exploration accumulate.
- **AC1.1** Captures are tile-anchored: walk away from a captured tile and the
  image on that tile does not change; entering an unexplored tile captures it
  (reveal radius 3×3 by default) into the store.
- **AC1.2** A voxel edit refreshes only the tile(s) overlapping the edited
  sector, within the debounce window, without any command.
- **AC1.3** Steady-state cost is zero when nothing changes (no captures, no
  read-back, no per-frame work beyond the pending-tile check), and capture
  spikes stay bounded (≤ 2 tiles per window).

### P2 — Tile store: memory budget & persistence
- **AC2.1** Resident tiles are LRU-bounded (16), and evicted tiles reload from
  disk on demand without visible corruption.
- **AC2.2** Tile PNGs are written per capture (crash-safe), the store
  version + tile size/density + shard id live in the path, and a version or
  shard change cannot reuse stale imagery. Loading is synchronous for now
  (per-tile, on demand); moving the decode off the render thread is a P3 task.
- **AC2.3** Steady state does no disk I/O; browsing a large explored area
  loads only the tiles in view.

### P3 — UI integration (world-space viewport)
- **AC3.1** A north-up rectangular view shows the explored tiles at their world
  position with the player marker and entity dots; unexplored tiles are blank
  (not a recentered snapshot).
- **AC3.2** The view follows the player by default (HUD minimap) and can be
  panned/zoomed to browse all explored areas; the marker stays correct at
  every zoom/pan.
- **AC3.3** The view renders correctly under UI scaling and window resize, does
  not disturb stock UI drawing (flush order / state restore), and is hidden in
  legacy sessions.

### P4 — Validation & consolidation
- **AC4.1** Live smoke in the client sandbox: enter dyn session, explore a
  large area across region borders, edit voxels, restart the client, verify the
  explored map is back, tiles refresh after edits, and steady-state cost is
  zero; record results in `docs/DynMinimap.md`.
- **AC4.2** System doc `docs/DynMinimap.md` exists (capture pipeline, tile
  store/persistence, dirty triggers, tuning knobs, debug commands, pitfalls);
  this plan carries no inbound references afterwards and its knowledge is
  consolidated.

## 7. Risks / open points

- **Driver state around RTT:** the landscape pass uses custom VP/PP + UBOs;
  the capture pass must neutralize them (`g_useVP/g_usePP` locals or program
  unbind) and restore. P0 AC0.2 exists for exactly this.
- **Fog & lighting baked into tiles:** unlit diffuse tiles look flat, and the
  real sun would make the map time-of-day dependent. Resolved in P0 with a
  fixed north-west hillshade in the landscape fragment stage (flag in the
  landscape UBO, see §4 D1 as built); shading-by-height is still future work.
- **Lod overlap / skirts:** transition meshes (`CSkirtRegionMesh`,
  `m_transitionsList`) may or may not be desirable in the capture; decide
  from P0 imagery (current P0 pass skips them).
- **Tile seams:** tiles are rendered independently. Risk of a 1-px seam or a
  missing sliver at tile borders (mesh culling AABB, edge sampling). Same
  density/orientation makes the geometry line up; if a seam shows, render a
  small apron or sample with clamp/bleed. Verify with a multi-tile montage.
- **Tile edge truncation:** a mesh straddling a tile border is rendered in
  both tiles with the same world transform, so shapes must continue; the
  AABB-overlap filter must be inclusive (>=/<), not exclusive.
- **World coordinate precision:** dyn positions are large (−34 km). Tile
  math (index, center, world→texel) uses `double`; only the pass receives
  `float` centers. Verify at large |x|,|y| that neighbouring tiles still align.
- **Disk growth:** one PNG per tile. A 512×512 PNG is ~200–800 KB; a large
  explored world can reach thousands of files. P2 leaves the store unbounded
  (never silently drop explored areas); a tile-count cap or a packed container
  is future work, and the store is safe to delete (`dyn_minimap clear`).
- **Store identity:** a dyn world reset (new seed, wiped shard) must not show
  old imagery. The path carries store version + tile geometry + shard id, so a
  version or shard change starts a fresh store; a *world reset on the same
  shard* still needs an explicit wipe (the shard's dyn data reset is expected
  to be accompanied by deleting `save/minimap`).
- **PNG decode on load:** decoding is CPU-heavy and currently runs on the
  render thread when a tile is loaded on demand. It is limited to the tiles the
  view actually asks for; if browsing hitches, move the decode to a worker
  (P3).
- **UI quad + custom texture:** drawing non-`CViewRenderer` textures inside
  `draw()` requires care with the UI quad cache flush; the water-env-map draw
  code and `CGroupMap::draw()` (world→screen scale, `drawCustom`) are the
  references.
- **Capture cost on the render thread:** PNG encoding moved to the dyn world
  worker pool, but a capture still renders and reads back ~20–40 ms on the
  render thread, up to twice per debounce window. A paging storm (many `regen`
  tiles) therefore still shows short hitches once per second. If that is too
  visible in play: capture one tile per window, or read back through a pixel
  buffer object (async `glReadPixels`) so the GPU stall leaves the frame.
  Measure with `lastMs` in `dyn_minimap state` and the `DYNHITCH` gap lines.
- **CLOSED — detail resolution of stored tiles (opened 2026-12-05, fixed
  2026-12-06 in two passes):**
  as the player moves away from an area, the map used to lose resolution there:
  the tiles were re-captured while the fine LODs had paged out near the old
  position, so the coarse-LOD pass *overwrote* the finer store content (the
  composite only protected background pixels — new content always won, and a
  coarse mesh covering a previously fine-captured pixel is new content). First
  fix: the pass reports the finest LOD it drew
  (`CDynLandscape::renderTopDown(center, extent, finestLod)`) and each tile
  remembers the finest LOD of its stored image (`STile::BestLod`; disk-adopted
  tiles start at 0 = finest); a pass coarser than `BestLod` composites in
  stored-wins mode. The live re-check showed the *mixed-lod* case still
  degraded: a pass can reach the finest LOD in one corner while most of its
  content is coarser, so `passFinestLod > BestLod` never fires. Second fix —
  per-pixel protection with a per-cell stored mask: the capture shader tags
  every pixel's alpha with the lod that drew it (the map pass disables the
  material's blend so the tag stays in alpha), the tile keeps a 128×128
  `LodMask` (one cell = 2 m) of the finest lod per cell, and the composite
  keeps a stored pixel wherever the store is strictly finer than that pass
  pixel. `BestLod` remains the fallback for maskless tiles (adopted/evicted). Details in `docs/DynMinimap.md`. **Live check pending:**
  walk away from a fine tile and compare its montage crop before/after (the
  `kept finer` / `coarser pass` log lines should appear and the detail must
  survive).
- **CLOSED — montage output truncation (opened 2026-12-05, fixed 2026-12-06):**
  `dyn_minimap montage` used to trim the explored area to a fixed 6×6 tiles
  centered on the last capture. It now composes **every** stored tile; when the
  span exceeds 4096 px per axis the per-tile images are downsampled by a power
  of two (down to 16 px per tile) instead of being dropped, and the log line
  reports the scale (`montage ... (scale 1/N)`). No truncation path remains.
  **Validated 2026-12-06:** a montage wider than 6 tiles contains every stored
  tile (downsampled where needed).

## 8. Progress

- [x] P0 capture prototype — **implemented 2026-12-02, live captures validated; signed off 2026-12-06**
  - `dynworld/minimap_capture.{h,cpp}`: render target (`CTextureOffscreen`,
    depth+stencil, no mipmaps, clamp), request state, driver save/restore,
    read-back, TGA dump, timing/counters, `dyn_minimap` command.
  - `dynworld/dyn_landscape.{h,cpp}`: `renderTopDown(center, extent)`, the
    `beginRegionDraw()`/`endRegionDraw()` extraction shared with `render()`,
    and the pump call at the end of `render()` (skipped while a water
    reflection pass is rendering).
  - Command surface: `dyn_minimap` (state), `dyn_minimap capture [<extent>]`,
    `dyn_minimap png [<extent>]` / `dyn_minimap tga [<extent>]` (render + dump
    `minimap_capture.png` / `minimap_capture.tga` in the client working
    directory; the writer follows the extension), `dyn_minimap size <px>`,
    `dyn_minimap extent <m>` (P0 surface; replaced by the tile commands in P1).
  - Capture center: the landscape refine center (player position), so the
    captured square follows the camera; texture = 1024 px by default, 512 m.
  - Compiled and linked clean (Release client, 2026-12-02); the worktree client
    build recipe (external package roots, the `LIBXML_STATIC` link trap,
    `FINAL_VERSION=OFF` for the sandbox client name) is in
    `docs/TestEnvironmentNotes.md` §4.1.
  - **First in-game capture (2026-12-02, sandbox client):** `dyn_minimap tga`
    rendered the 512 m square around the player into `minimap_capture.tga`
    (987×987 = the window height cap, 1432 meshes, **510 ms** for capture +
    read-back + TGA write — measured by AC0.3's log line). The image shows the
    textured terrain with its grass/sand regions and terrain relief: AC0.1's
    "textured terrain matching the world" holds. Dark rectangles at the image
    border are the capture background where no region mesh is resident (the
    captured square is larger than the loaded/rendered neighbourhood) — the
    background fill covers them; a wider capture extent is not useful until
    paging guarantees coverage.
  - **Time-of-day dependency found and fixed (2026-12-03):** the first capture
    followed the sun (dim green at night), because the production fragment
    stage multiplies the albedo by `nlLights[0]` + point lights. The pass now
    sets `landscapeLightingParams.y` and the stage uses a fixed north-west
    hillshade, so the image is identical at noon and midnight while the relief
    stays readable. Raw albedo (flag as a pure unlit switch) was tried in a
    second capture and flattened the image — terrain shapes were suddenly hard
    to read — which is why the flag selects the hillshade rather than "no
    light". The clamp also means the effective texture is
    `min(size, window height)`.
  - **Warm timing (2026-12-03 21:16-21:17):** capture #2 rendered + read back
    in **34 ms** but could not write its PNG (the file was open) — that isolates
    the capture pass itself; capture #3 with the PNG written took **670 ms**, so
    the PNG encode/write costs ≈ 0.6 s (libpng filtering, not the render pass).
    PNG size 1.2 MB vs 3.9 MB TGA. The capture frame shows up as a
    `DYNHITCH: main loop gap` of the same order — it is synchronous on the main
    loop, which is what the P1 lifecycle has to budget. For the UI path the dump
    is irrelevant (no read-back at all): D2 only has to budget the ~30 ms render
    pass, and P2 keeps the dump strictly a debug action. No GL/FBO errors after
    any capture.
  - **Signed off 2026-12-06:** AC0.2 (state restore) is exercised implicitly by
    every live session since — captures run every few seconds in normal play
    and the following frames render normally; AC0.1 "edits included" was
    validated live with the voxel-edit refresh. The P0 square commands were
    replaced by the tile surface in P1.
- [x] P1 world tiles & exploration lifecycle — **implemented 2026-12-03,
  validated live 2026-12-05**
  - `CDynMinimapCapture` is now a tile store: `std::map<(tx,ty), STile>` with
    one 512² `CTextureOffscreen` per tile (256 m → 2 px/m, D3), an LRU trim at
    16 resident tiles (≈32 MB with depth/stencil), and a pending queue with a
    per-tile reason.
  - **Reveal:** `pump()` calls `revealAround(refineCenter)`; when the player
    enters a new tile, the player tile + reveal radius (default 1 → 3×3) are
    queued if missing or blank. Walking never recenters — a captured tile stays
    where it is.
  - **Dirty:** `CDynLandscape::markMinimapDirtyForSector(lod, sectorId)`
    converts the resident mesh's world AABB with the same math as
    `renderTopDown()` and queues the overlapping tiles. `generateMeshes()` calls
    it for every generated/regenerated mesh, so paging in a sector fills its
    tile and a voxel edit refreshes exactly the edited area. A completed lod
    transition (`extractCompletedTransition`) marks its next mesh dirty too,
    because mid-transition the new mesh has `displayFactor < 1` and the pass
    skips it. Paging out no longer touches the map; `clearGeneratedMeshes()`
    drops the in-memory tiles and the next pump re-adopts the disk store (P2).
  - **Budget:** up to two tiles per debounce window (default 1000 ms); forced
    captures (`capture`, `png`, `tga`, `tile`) bypass it. One tile is 0.26 MP
    versus 0.97 MP for the P0 square, so a batch of two should cost about half
    the measured 34 ms pass (to confirm at runtime).
  - **Commands:** `state`, `capture`, `png [<file>]`, `tga [<file>]`,
    `tile <tx> <ty> [<file>]`, `montage [<file>]` (all stored tiles as one
    north-up image; later downsampled instead of capped at 6×6; every montage
    is kept — when the name exists the dump goes to the first free
    `<base>_<n>` name instead of overwriting),
    `reveal <radius>`, `auto [on|off]`, `debounce <ms>`, `clear`.
  - **Not yet:** the UI (P3). Evicted tiles reload from disk on demand (P2).
  - Compiled and linked clean (Release client, 2026-12-04); runtime validated
    in the P3 live sessions.
  - AC1.1 (accumulation, no recentering), AC1.2 (edit refreshes only the edited
    tile) and AC1.3 (steady-state zero, bounded spikes) validated live
    2026-12-05.
- [x] P2 tile store: memory budget & persistence — **implemented and live-validated 2026-12-04**
  - `save/minimap/v2/512px_256m/<shardId>/<tx>_<ty>.png`, written on every
    non-blank capture through a temporary file + `CFile::replaceFile`; no
    manifest, the version/geometry/shard live in the path (D6).
  - `scanStore()` adopts the tiles already on disk at the first pump after
    login (ShardId becomes known only then), so a restart does not re-capture
    the explored area and the reveal does not queue known tiles.
  - LRU eviction now releases only the texture; the tile stays known and its
    image stays on disk. `ensureTileLoaded()` reloads it into a `CTextureMem`
    (used by the UI later; the montage reads the PNGs directly).
  - `clearGeneratedMeshes()` drops memory and re-adopts the disk store;
    `dyn_minimap clear` deletes the files. `state` prints the store path and
    the resident/evicted counts.
  - **First runtime pass (2026-12-04):** the store write failed on every tile
    with `cannot create the tile store` — `CFile::createDirectoryTree()` reports
    the result of its *last* `mkdir`, so it returns false once the directory
    exists. The check is now `CFile::isDirectory()`. With that fixed the store
    filled up (14 tiles, 1.3 MB) and `dyn_minimap montage` showed the walked
    strip (AC2.1/AC2.2 checked by eye).
  - **Frame freezes:** the same pass measured 90–175 ms per capture, dominated
    by the PNG encode on the render thread (2 tiles/s → a visible hitch every
    second). The write path now goes through `CMinimapStoreWriteCommand`, an
    `IMapDeferredCommand` submitted to the dyn world worker pool
    (`CParallelTaskManager` via `CMapDeferredCommandManager`, the terrain
    generation pool) at the least urgent priority; no extra thread is created.
    `state` reports `writes=` (completed) and `pending=`, and `lastMs` is now the
    render + read-back cost only. `montage` flushes the queue first so it always
    includes the newest tiles.
  - **Second live pass (2026-12-04 21:30–21:33):** the store writes never ran
    (`state` showed `writes=0 pending=9` after 14 captures): the write command
    sat at priority 10 while terrain generation tasks use
    `getPriorityToPlayer()` ∈ [−1, 1] and *lower runs first* in `CTaskManager`,
    so the write starved behind terrain until the 24-command cap forced every
    capture into an inline write (89–228 ms hitches each second). The capture
    cadence made it worse: every mesh generation and lod-transition completion
    re-queued the same few tiles, and with the writes stuck the queue never
    drained. Fixed on two fronts: the write priority is now 1.1 (after any
    terrain task, but it runs as soon as a worker queue holds no terrain work),
    and the capture queue gained classes (edit → reveal → regen, drained most
    important first, at most 2 tiles per window but a background regen stops
    the batch after one tile) with a per-tile regen cooldown of 10 s — a tile
    whose image is younger is not re-queued by background regen (voxel edits
    reach the map through the same regen path, so 10 s is the worst
    edit-to-map delay; an edit-specific immediate class exists in the queue
    design for when an edit commit point can be identified).
  - **Third live pass (2026-12-04 21:56–21:58):** the cooldown worked
    (captures down to ~25/min, queue empty between batches) and writes started
    completing, but priority 1.1 still starved under sustained walking:
    terrain tasks keep *arriving* at higher priority, so a write only ran in
    rare idle gaps (17 completions in 80 s, 24 pending with zero progress over
    one 12 s window, 18 inline fallbacks). Fixed in the command itself:
    `CTaskManager` re-queries `getPriority()` of every waiting task at each
    scheduling pass, so the write now ages — 1.1 for the first 3 s (terrain
    wins bursts), then −2, ahead of all terrain work (the −3 prefetch tasks
    still win). And `queueTileWrite()` now keeps at most one pending encode
    per tile: a re-capture of a tile whose write is still queued no longer
    queues a duplicate 100–180 ms encode; the store lags one capture behind
    that tile at worst. Also diagnosed the "montage does not export again"
    report: the montage recomposes from the store PNGs, so with the writes
    starved its flush timed out and the file silently stayed stale; with the
    priority fixed the flush completes, and a dump open failure now warns
    "locked by another program?" (the third pass caught exactly that: the
    montage PNG was open in an image viewer, which blocks `fopen(..., "w")` on
    Windows).
  - **Fourth live pass (2026-12-04 22:05–22:09, aged priority + dedupe):**
    clean. `state` at 22:08:38: `captures=92 writes=85 pending=0` (7 blank
    captures legitimately write nothing) — the store writes track the captures
    and the queue drains to 0; zero "queue full" fallbacks in the whole run;
    `lastMs` 18–28 ms per capture; `evicted=2` exercised the LRU trim with the
    tiles reloaded from the store afterwards; the montage composed instantly
    (no flush timeout) from the fresh store PNGs and overwrote the previous
    file. The restart at 22:05 re-adopted 20 tiles from disk (`scanStore`) and
    the reveal only queued what was missing. The remaining `DYNHITCH` gaps in
    the log are terrain paging events (they carry `pageIns=` counts, no
    captures in the gap windows), not minimap work.
  - **Tile store at shutdown (2026-12-04, after a montage report):** tiles
    "disappearing" between montages were the queued store writes lost at
    client exit in the starved sessions: a queued image exists only in memory
    until its worker-pool write completes, nothing flushed at shutdown, and a
    restart forgets tiles whose PNG never landed (only re-captured when the
    player walks over them again). Now `~CDynLandscape` flushes the pending
    writes while the worker pool is still alive (normal quit and handled fatal
    errors log `flushed N pending store writes`), so a hard kill or crash loses
    only the captures queued in the last ~3–4 s (the drain is continuous, one
    pending encode per tile at most) — and such a tile self-heals: it is
    missing from the store after the crash, so the reveal re-captures it the
    next time the player's reveal square covers it.
  - P2 validated live (AC2.1 evict/reload and AC2.2 restart adoption + crash
    -safe writes by log evidence and montage/state inspection; AC2.3 no disk
    I/O at pending=0 while standing still). Remaining for P4: the full
    consolidated doc `docs/DynMinimap.md`.
- [x] P3 UI integration (world-space viewport: HUD minimap + pannable/zoomable map)
  — **implemented and live-validated 2026-12-05**
  - `dynworld/minimap_view.{h,cpp}`: `CGroupDynMinimap` (D4 as built, above).
    Parses `view_meters`/`min_view_meters`/`max_view_meters`/`follow`/
    `browsable`/`clamp_margin`/`bg_color`/`player_color`; draws background,
    visible explored tiles (V-flip for render-target tiles only), player
    marker (follow center) and entity dots; left-drag pans (breaks follow),
    wheel zooms (cursor-anchored when not following); all colors modulated by
    the global UI color like stock elements; clip set up via
    `makeNewClip`/`restoreClip` and restored, quad cache flushed only through
    `drawCustom`.
  - Capture side additions: `getStoredTiles`/`isTileStored`/`isTileRenderTarget`,
    `setResidentBudget`/`getResidentBudget` (active 64 while the view draws,
    default 16 restored on hide/destruction, hard cap 128), a driverless
    `ensureTileLoaded(tx, ty)` overload (uses the driver remembered by
    `pump()`), and a last-use touch in `ensureTileLoaded` so drawn tiles stay
    resident.
  - XML: group `dyn_minimap` added to `map.xml` (not compass.xml — that file
    hosts the radar) with its own `<tree node="dyn_minimap">`; no
    hierarchy.xml change. Hidden in legacy sessions by the draw/event gate.
  - **Live bugfix — tiles vanished at LOD transitions (2026-12-05):** a
    capture ran while a sector transition overlapped the tile; the next mesh
    is already in `m_regionsList` (a same-lod swap replaces the previous
    entry) but `displayFactor < 1`, which `renderTopDown` skips — the pass
    baked black holes into the tile image *and into the store PNG*
    (confirmed on `83_-133.png`), and the completed-transition refresh was
    cooldown-blocked. Also, the view never refreshed the drawn tiles'
    last-use stamp, so the post-capture LRU trim could evict on-screen
    tiles. Fixes: `CDynLandscape::hasTransitioningMesh()` + a capture gate
    in `captureTile` (a transitioning overlap defers the capture, re-queued
    with the regen cooldown bypassed; forced `command` captures still run),
    a blank re-capture no longer clobbers a stored image (the render target
    is released and the view reloads the store PNG), and the view touches
    every drawn tile (`touchTile`) so the LRU evicts others first. A store
    PNG already damaged by the old code heals on the next dirty mark over
    that sector (or `dyn_minimap tile <tx> <ty>`).
  - **Live bugfix — coverage loss composited (2026-12-05, second pass):**
    moving away from a tile re-captures it once its far corner has left every
    lod generation radius (the coarser replacements not generated yet), and
    the pass rendered background over previously captured terrain — baked
    into the store PNG as black chunks (seen on `84_-133.png`). The capture
    math itself is lod-size aware (per-lod `sideSize`/`scale`, world-space
    AABBs; coverage is equivalent across lods) — the loss is mesh residency,
    not grid math. Fix: `compositeOverStored` — a capture over an existing
    stored image keeps the stored pixel wherever the new pass rendered the
    neutral background (new content always wins); a cheap scan skips the
    store decode for full-coverage passes; when coverage actually shrank,
    the resident render target is replaced by the composite (`CTextureMem`,
    same kind the view loads from the store) so the map draws it at once.
  - **Live bugfix — capture stall after walking far (2026-12-05, third
    pass):** the transition gate could defer a tile forever. A sector
    transition that never becomes `isReady()` (its sectors left the
    generation radius before all their meshes were generated) stays in
    `m_transitionsList` holding its next meshes at `displayFactor = 0`, and
    `abortTransition` is never called — so every tile overlapping such a
    zombie transition was deferred indefinitely and the map stopped
    generating around the player. Fixes: the gate is time-capped
    (`MaxCaptureDeferMs` 10 s per tile, `_DeferStartTimes`; past it the
    capture runs anyway — the composite protects tiles that already have a
    store image), deferred captures no longer consume the whole pump batch
    (`continue` instead of `break`), and the defer stamps are cleared on
    capture success and `invalidateAll`.
  - **Live bugfix — spawn tiles frozen at a partial image (2026-12-05,
    fourth pass):** spawning in an ungenerated location and standing still
    left the player's tile at its first, tiny image ("dots" where terrain
    reached the player's height); rotating the camera made the missing
    chunks pop in at once, below-height terrain included. Root cause: the
    regen cooldown DROPPED dirty marks instead of deferring them. At spawn
    the first generated mesh captures the tile immediately (no transitions
    exist yet, `CRegionMesh::m_displayFactor` defaults to 1), then every
    later mesh of the generation burst (priority-sorted by distance to the
    player, so near/fine meshes first, far/below terrain last) marks the
    tile dirty within the 10 s `RegenCooldownMs` window and the mark was
    discarded; once generation settles nothing re-marks the tile, so it
    stays stale until camera rotation moves the `pos + 8 * cameraFront`
    selection center (`refreshLodSectors`) and generates new sectors.
    Ortho top-down rendering was never at fault — the capture simply never
    re-ran. Fix: trailing-edge regen — marks dropped by the cooldown are
    re-armed in `_PendingRegen` (key -> earliest eligible time) and
    `pump()` re-enqueues them once due; a capture success clears the
    tile's pending entry, and `dyn_minimap state` reports the count as
    `pendingRegen=`.
  - **Live bugfix — spawn dirty marks never fired at all (2026-12-05,
    fifth pass):** the trailing-edge fix above had no effect live: the
    player tile still froze at its first image. `generateMeshes()` — the
    only non-transition site that calls `markMinimapDirtyForSector` — is
    dead code (no callers): spawn-time generation runs entirely through
    `postGenerateMeshesCommands` / `updateGenerateMeshesCommands`, which
    inserted the completed mesh into `m_regionsList` WITHOUT marking the
    map dirty. So the spawn capture came from `reveal` alone (early, few
    meshes generated), and no dirty mark ever fired while the burst
    completed — the trailing regen had nothing to park. Camera rotation
    "worked" only because it triggers LOD transitions, whose completion
    (`extractCompletedTransition`) does mark. Fix: `updateGenerateMeshes
    Commands` now marks the tiles of a mesh it freshly inserts into
    `m_regionsList` (the no-transition branch), matching the synchronous
    path's contract.
  - **Live tuning — traveller tile latency (2026-12-05, log review):** the
    pipeline converges (spawn fills in, `client.log` shows the burst of
    regen captures tracking generation), but while travelling the tile
    under the player lagged tens of seconds behind: its first capture
    (reveal, on tile entry) runs before generation reaches the area → 0
    meshes → blank, and every later generation mark was parked for the
    full 10 s `RegenCooldownMs` trailing cycle. Fix: the tile under the
    player (tracked as `_PlayerTile` each `pump()`) refreshes on a short
    2 s interval (`PlayerTileRefreshMs`) instead of the 10 s cooldown —
    queue dedupe + debounce still cap the rate; other tiles keep the
    10 s trailing regen (LOD-transition churn across the vision area must
    not turn into a capture storm).
  - **Investigation — holes at the LOD0/LOD1 ring after respawn (2026-12-05,
    log + store audit):** the user respawned in an already-explored area and
    saw holes appear around the position. Evidence gathered: the on-disk
    store was decoded wholesale (background flood-fill per tile) and the
    neighbourhood of the spawn is full — zero interior holes, the only
    background is the legitimate edge-of-generated-area bite on far tiles;
    no `cannot bind` / `read-back failed` / decode warnings in the log;
    `scanStore` adopted the 45 previous-session tiles before any capture.
    So the composite IS protecting the store. Remaining suspects: (a) the
    hole pixels seen live are the partial recapture passes of the respawn
    rebuild window (region list regenerates from scratch, coarse LODs
    last), meaning they should be transient — to be confirmed; (b) a pass
    over a tile with NO stored image bakes its background as-is (only path
    that can bake a hole with content). Instrumentation added:
    `compositeOverStored` now logs pass-background px count and filled px
    count (or the reason it could not fill), and a pass that lost coverage
    without a stored image logs `holes kept`. Next repro: respawn, then
    check the `DYNMINI: composite` / `holes kept` lines against what the
    map view shows.
  - Release client builds and links clean (2026-12-05); AC3.1–AC3.3 to be
    checked live in the sandbox (P4).
  - **VALIDATED 2026-12-05 (live, sandbox):** AC3.1–AC3.3 checked over
    several play sessions — north-up world-anchored view with player marker,
    follow/pan/zoom, no holes appearing during LOD transitions, spawn in
    ungenerated areas fills in autonomously, and a long travel test updates
    the map correctly the whole way. Bugfixes 1–5 plus the trailing regen,
    deferred-mesh dirty mark and traveller fast-path above were all
    validated in these sessions. Restart persistence of the store confirmed
    by the log (each client restart re-adopts the previous session's tiles,
    e.g. `scanStore: 45 tiles from a previous session`). Voxel-edit refresh
    also validated live the same day: edited terrain reaches the map tiles
    through the `edit` queue path.
  - **Live bugfix — zoomed-out view flickered (2026-12-06):** at full zoom-out
    a few tiles were missing every frame and the missing set kept changing.
    Root cause: the view raised the resident budget to a fixed 64 while
    displayed, but a fully zoomed-out view spans up to 17×17 tile cells and the
    test store already had 69 explored tiles in view — the LRU evicted
    on-screen tiles every frame and the 2-loads-per-frame throttle re-loaded
    only a couple, so a rotating handful was always absent. Fix: the view now
    sizes the budget to the visible cell count + headroom (floor 64, capture
    hard cap raised 128 → 512), and the capture loads store images downscaled
    to 256² (exact /2 resample, 256 KiB vs 1 MiB per tile) so the wide
    viewport stays inside the ~128 MiB cap. Montage/tile dumps still use the
    full-resolution PNGs. A zoom-out now fills progressively and then stays
    stable. Details in `docs/DynMinimap.md`.
  - **Live bugfix — spawn capture overwrote a good tile before the store scan
    (2026-12-06, closes the respawn-holes investigation above):** spawning
    after a landscape reload left a dark 14.5% strip on the player's tile
    (`86_-132`, right next to the spawn point). The log gives the exact
    sequence: `invalidateAll` (landscape load) → `capture #1 (regen)` runs
    while `ShardId == 0` (so `scanStore()` is skipped) → `impulseShardId 901` →
    `scanStore: 69 tiles`. Because the in-memory tile set was empty, the
    player tile's `hadImage` was false even though a full PNG from the
    previous session existed (`21:05:15`, ~0% background); the 37-mesh spawn
    pass baked its background and the async write replaced the good file. All
    later captures (291…789 meshes) composited over the new hole and logged
    `filled 0`, so the strip stayed for the whole session. The LOD-ring
    investigation's suspect (b) is therefore confirmed, with a capture/store
    ordering race as the mechanism — the on-disk store itself was intact.
    Fixes: (1) `pump()` returns until `scanStore()` has actually run, so no
    reveal/regen/forced capture can run while `ShardId` is unknown (this also
    covers the `invalidateAll()` after `clearGeneratedMeshes()`); (2) the
    composite now loads the PNG from disk whenever the pass lost coverage,
    instead of trusting `hadImage`, so the file is the source of truth.
    **Validated 2026-12-06 on two fresh launches:** each logged
    `invalidateAll` → `SHARD_ID 901` → `scanStore: 69 tiles` → first capture,
    with no capture before the scan and no `holes kept` in either session. The
    second launch's first pass had 8 meshes but composited 99.6% from store,
    and the previously damaged `86_-132.png` is back to 0 background pixels.
    Details and the healing note in `docs/DynMinimap.md`.
- [x] P4 validation & doc consolidation — **closed 2026-12-06**
  — live smoke validated 2026-12-05; knowledge consolidated into
  `docs/DynMinimap.md`; the two open §7 items (stored-tile detail resolution,
  montage truncation) fixed 2026-12-06 and documented there, so the plan is
  closed and carries no inbound references.
  - AC4.1 live smoke: done — large-area exploration across tiles, long
    travel with continuous map updates, spawn in ungenerated areas,
    voxel-edit refresh, client restarts re-adopting the store (log:
    `scanStore: 45 tiles from a previous session`), steady-state cost
    within the capture throttle (see §7 capture-cost note).
  - AC4.2: `docs/DynMinimap.md` is the canonical system doc (added to the ToC;
    code-comment and `DynClientRuntime.md` references point at it). This plan
    stays as the decisions/history record only.
  - **Follow-up fixes (2026-12-06):** the stored-tile detail rule was
    strengthened to a per-cell lod mask after the live re-check showed the
    tile-level rule missed mixed-lod passes; the montage downsample was
    validated live. The per-cell rule compiles clean in the Release client and
    its walk-away live check is the remaining sandbox step (see §7). Code notes
    live in `docs/DynMinimap.md`.
