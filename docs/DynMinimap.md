# DynMinimap

In-game map for dynworld sessions: an orthographic top-down render of the dyn
terrain meshes into world-anchored tiles, persisted on disk and shown in a
north-up rectangular UI viewport. The view replaces the stock MAP window
surface in dyn sessions and adds user landmarks. Everything lives in
dynworld-owned files (`ryzom/client/src/dynworld/minimap_capture.*`,
`minimap_view.*`, `minimap_landmarks.*`, `dyn_landscape.*` helpers) plus a
small, strippable set of shared hooks (see § Footprint).

## Tile geometry

- Fixed world grid: **256 m per tile, 512×512 px = 2 px/m**. Tile key =
  `(floor(x/256), floor(y/256))` — tiles never move and are never re-centered,
  so the store accumulates into a persistent map of the explored world, not a
  snapshot of the surroundings.
- Tile math (`tileCenter`, montage composition) uses `double` for the center:
  dyn positions are large (−34 km) and `float` centers drift.

## Capture pipeline (`CDynMinimapCapture`)

`pump(driver, landscape, refineCenter)` runs once per frame from
`CDynLandscape::render()` — main pass only, never during water reflections
(the reflection pass re-renders the scene with world clip planes and its own
camera, which would cut the top-down view).

Per pump, in order: poll store writes → first-pump `scanStore()` (adopt tiles
already on disk) → `revealAround` (missing/blank tiles around the player) →
track `_PlayerTile` → flush due trailing regens → forced capture (debug) →
debounce check (1 s) → drain up to 2 tiles per window, most important class
first; a regen capture stops the batch after one tile.

**Store-adoption gate:** nothing may capture while the store has not been
scanned. `scanStore()` waits for `ShardId` (set by `impulseShardId` only after
login), and the pump returns while `_StoreScanned` is still false. Without this
gate the pump can capture during the login/spawn window with an empty in-memory
tile set: `revealAround` queues the player's neighbourhood as "missing" and a
coverage-loss pass is written over a valid previous-session PNG (observed at
spawn, see Pitfalls). The gate also covers the `invalidateAll()` reset done by
`clearGeneratedMeshes()` on landscape load.

### Queue classes (priority order)

1. `edit` — voxel edits; always queue, never cooldown.
2. `reveal` — missing/blank tiles near the player (radius 1 by default);
   retried when the player's tile changes.
3. `regen` — background refresh (mesh generation, LOD transitions).

### Reg freshness rules (the subtle part)

- **Regen cooldown (10 s per tile):** a tile whose image is fresh is not
  re-captured for 10 s. Marks arriving inside the window are NOT dropped —
  they are parked in `_PendingRegen` (trailing edge) and re-enqueued when due.
  Dropping them instead froze spawn tiles at their first, partial image: every
  later mesh of the generation burst marked inside the window and nothing
  re-marked afterwards.
- **Player-tile fast path (2 s):** the tile under the player refreshes on a
  2 s interval instead of the 10 s cooldown, so a traveller does not stare at
  a blank/partial tile while the terrain below is already generated. Queue
  dedupe + debounce still cap the rate.
- **Transition gate:** a capture must not run while a sector transition
  overlaps the tile — the next mesh is already in the region list with
  `displayFactor < 1`, which the render skips, so the pass would bake a hole.
  `CDynLandscape::hasTransitioningMesh(center, extent)` detects this; the
  capture re-queues (bypassing the cooldown) and the gate is time-capped
  (`MaxCaptureDeferMs` 10 s per tile) because zombie transitions exist (see
  Pitfalls). Forced `"command"` captures bypass the gate.
- **Deferred captures don't consume the batch** (`continue`, not `break`).

### The pass (`CDynLandscape::renderTopDown`)

- Gathers resident meshes overlapping the tile by world AABB (x/y only), skips
  `displayFactor < 1` (transitions in flight), coarse LODs first with a Z
  clear between LODs so the finest resident mesh wins.
- Ortho camera: eye above the tallest gathered mesh, view basis (+X, +Z, −Y)
  so +Y is image-top (north up); near/far cover the full gathered z range.
- Fog pushed to 1e6/1e7 (the landscape FP applies linear fog unconditionally);
  lighting swapped to the fixed north-west hillshade via the landscape UBO so
  tiles are time-of-day independent.
- Background cleared to exact `RGBA(26,26,30,255)` — this exact pixel marks
  "no mesh rendered here" everywhere downstream.
- Driver state (RT, viewport, frustum, view, fog, color mask) saved and
  restored around the pass.

### Post-pass rules

- **Water tint (docs/DynWater.md):** the ocean is a `CWaterShape` plane, not a
  terrain mesh, so the ortho pass alone shows the bare lakebed. After the
  read-back (and the lod-tag reset), pixels whose terrain column is under the
  water plane are tinted with a depth-shaded water colour (shallow shore to
  deep basin over 14 m). The per-pixel decision bilinearly blends the surface
  heights of the surrounding 2 m cells, each sampled from the voxel map with a
  bounded single-column iso crossing (`getGroundColumnWorldZ`, no lateral
  blend — the staircase is invisible at 2 px/m); the geometric rule (surface
  below the plane) is exactly where the rendered ocean plane covers the
  terrain, so the map coastline matches the 3D one. Only non-background
  pixels are considered (the column queries stay inside the chunks the pass
  already touched, and unmeshed holes keep their store composite), and the
  whole tint is skipped when even the lowest gathered mesh is above the plane
  (`renderTopDown`'s `outMinZ` gate). Water pixels are tagged lod 0 (finest)
  in the pass lod array: water is lod-independent content, so it always wins
  the composite over a stored lakebed pixel and never triggers the downgrade
  path. Tiles captured before the tint heal as they are recaptured (the
  player tile refreshes every 2 s); `dyn_minimap clear` resets everything.
- **Composite over stored:** if the pass has background pixels, the tile image
  on disk is loaded and every background pixel is refilled from it (logged as
  `DYNMINI: composite tile (x, y): ..., pass background N px (X%), filled M,
  kept finer K, replaced R`). New content wins where it is at least as fine as
  the stored content; background is always refilled. The file is the
  source of truth, **not** the in-memory `hadImage` flag: a tile can exist on
  disk before `scanStore()` adopted it, and trusting `hadImage` in that window
  bakes the pass background over a valid image (see Pitfalls). A missing file
  is expected for a never-visited tile and is the only case that keeps its
  holes (`holes kept`).
- **Never downgrade a stored tile to a coarser lod — per-pixel pass, per-cell
  stored mask:** the capture shader tags every rendered pixel's alpha with the
  lod that drew it
  (`landscapeLightingParams.z = LodTagBase + lod` during the map pass, see
  `dyn_landscape_fp.glsl`). After the read-back, `takePassLod` reads the tag,
  resets alpha to opaque and returns the exact per-pixel lod (255 = not
  tagged). The stored side is a 128×128 per-tile mask (one cell = 4 px = 2 m)
  holding the finest lod that covered the cell (255 = no content), so it is
  conservative. The composite then works per pixel: a stored pixel survives
  where the pass left background **and** wherever the stored pixel came from a
  strictly finer lod than the pass pixel; new content wins where the pass is at
  least as fine. The pass side is exact (per pixel), so a mixed-lod pass cannot
  slip a coarse pixel past a fine stored one inside a 2 m cell.
  The pass disables the landscape material's blend while it runs (every mesh it
  draws is fully displayed, so opaque blending was a no-op; keeping it would
  blend the low-alpha tag into the terrain RGB), so the tag only reaches the
  alpha channel.
  This catches the mixed-lod case a tile-level comparison misses: moving away
  from a tile can leave a pass whose *finest* lod still matches the store (one
  fine patch at an edge) while most of its content is coarser — the mask sees
  the downgrade everywhere it happens, not just when the whole pass is coarse.
- **Tile-level fallback:** `STile::BestLod` (finest lod of the stored image) is
  still kept for tiles without a mask — adopted from disk on startup, or
  evicted and reloaded (`LodMask` is dropped by the LRU to bound memory, ~16 KB
  per resident tile). For those, a pass that reaches a coarser lod than
  `BestLod` anywhere runs the composite with the stored pixel winning wherever
  the store has content (logged as `composite ... coarser pass ... stored
  content kept`). Disk-adopted tiles start at `BestLod = 0` (finest), so a
  coarse pass can never degrade them. `BestLod` is refreshed from the mask's
  finest value after every composite. The mask is session-local and is not
  persisted (no store version bump, PNG alpha stays opaque).
- **Write-back:** a composite that leaves the stored image unchanged is not
  re-encoded/written (the store file already holds exactly that image), and a
  blank pass is never stored.
- **Resident texture after a capture:** every capture swaps its 512² render
  target (colour + depth) for an upright 256² display image (the same kind the
  store loader makes), so the RT only lives for the duration of the pass and
  all resident textures are uniformly small.
- **Blank passes** (`0 meshes`) are never stored — they would hide a valid
  image from a previous session; the RT is released and the store image
  reloads.
- The only path that can bake a hole with content is a coverage-losing pass
  over a tile with **no** stored image (logged as `holes kept`).

## Dirty triggers (what marks tiles stale)

- `CDynLandscapeUser::updateGenerateMeshesCommands` — freshly visible mesh
  from the deferred generation path (the path spawn-time generation actually
  uses). NOTE: the synchronous `CDynLandscapeUser::generateMeshes` is dead
  code (no callers); its dirty mark exists but never fires.
- `extractCompletedTransition` — a transition's next meshes fully displayed.
- Voxel edits (`voxelTouched` → `updateTouchedMeshes` → `updateMesh`).

## Tile store (persistence)

- Location: `save/minimap/v2/512px_256m/<shardId>/<tx>_<ty>.png` — version +
  geometry + shard id in the path, so a version or shard change starts fresh.
  A dyn world reset on the same shard still needs an explicit wipe
  (`dyn_minimap clear` deletes the files and resets memory).
- Writes are async on the dyn world worker pool (encode + write off the render
  thread; temp name + replace so a crash leaves the previous tile intact).
  `flushStoreWrites` runs at landscape shutdown.
- Resident budget: LRU over in-memory textures, 16 default, raised while the
  map view is displayed to the **number of tile cells the viewport spans**
  (plus a small headroom, floor 64), hard cap 512. The view loads store images
  **downscaled to 256²** (an exact /2 resample, 256 KiB instead of 1 MiB per
  tile), so a fully zoomed-out viewport (up to 17×17 = 289 cells) fits the
  ~128 MiB cap. Debug dumps (montage, tile) still read the full 512² PNGs.
  Evicted tiles reload from the store on demand (PNG decode on the render
  thread — move to a worker if browsing hitches).
- Why 256² is enough for the view: at the closest zoom (256 m) the viewport
  spans exactly one tile, so the display stretches one 256² source (1 px/m)
  over the whole map-frame width. The original fixed 200×200 overlay
  oversampled (200 px per tile < 256). The map frame is the resizable MAP
  window body (256..16384 logical px × interface scale), so at the closest
  zoom a maximized window softly undersamples the 256² source (e.g. ~7.5× for
  a 1920 px frame at scale 1.0; the factor steps as `window_width / 256` while
  resizing). Accepted trade for fitting a full 17×17 viewport in memory; raise
  `ViewTilePixels` (and the resident cap accordingly) only if high-DPI
  crispness at max zoom-in becomes a requirement.

## Map view (`CGroupDynMinimap`, XML type `"dynminimap"`)

### Window placement and session gating

- Registered in `register_interface_elements.cpp`; the XML group lives inside
  `map:content:map_content` as a sibling of `actual_map` (`sizeref="wh"` with
  the stock 2 px inset), so the dyn view fills the resizable MAP window body.
  There is no floating overlay: the window is the only surface.
- The group is always `active="true"` and self-gates `draw()`/`handleEvent()`
  on `IsInDynWorldSession`; this is deliberate. An inactive group does not
  draw, and `draw()` is what publishes/syncs the gating flag. The stock
  `actual_map`, `map_back`, `lm_search_btn` and the `lm_search` panel are the
  elements bound to `LOCAL:DYNWORLD:IN_SESSION` (the search panel also needs
  `UI:VARIABLES:ISACTIVE:MAP_SEARCH`), so legacy sessions keep the stock map
  and dyn sessions hide it. `respawn_map` is untouched.
- Flag maintenance: `draw()` writes `LOCAL:DYNWORLD:IN_SESSION` before its own
  session early-out; `setActive()` writes it too (logout resets it while the
  node can still be observed). Because `draw()` does not run while the window
  is closed, the `map_proc_active` proc runs a `dynmap_sync` action step on
  (re)activation to resync the node.

### Navigation and buttons

- Viewport on the accumulating store: draws visible explored tiles at their
  world position (V-flip for render-target textures only), player marker,
  entity dots. `_ViewMeters` is the zoom (default 768 m, clamped to
  256..4096); it follows the player until the first pan, wheel zoom is
  cursor-anchored when not following, and panning is clamped to the
  explored-tile bounding box.
- Tile drawing calls `touchTile` for every drawn tile (LRU) and sizes the
  resident budget to the viewport while displayed (see § Tile store);
  loads are throttled to 2 disk tiles per frame, so a freshly zoomed-out view
  fills in progressively and then stays stable.
- Header buttons are repointed to dynworld handlers registered in
  `minimap_view.cpp`: `dynmap_zoom_in` (×1.3), `dynmap_zoom_out` (÷1.3),
  `dynmap_center` (re-enable follow), `dynmap_back` (no-op in dyn mode). In a
  non-dyn session they forward to the stock handler through
  `CAHManager::runActionHandler` with the caller's params, so legacy behavior
  needs no duplicated XML.
- Pan cursor: `CInterfaceGroup::isPanningMap(bool&)` (stock-safe virtual,
  default false) is overridden by the dyn group; `CViewPointerRyzom::drawPan`
  consults it and draws `curs_pan.tga` / `curs_can_pan.tga` for any group
  answering true. Shared residual, strippable (see § Footprint).
- Header `time` / `weather` views live in `map_content` outside the gated
  subtree and keep updating in dyn sessions.

### Player marker

- `drawPlayerMarker` lazily loads the optional `player_pos_tex` attribute
  (default `player_pos.tga`, the stock MAP window asset) and draws a
  heading-rotated quad (scissor state saved/restored); if the texture fails it
  falls back to the older circle marker.

### User landmarks

- Store: `CDynMinimapLandmarks` (`dynworld/minimap_landmarks.*`, singleton
  `dynMinimapLandmarks()`) keeps one `landmarks` file next to the tile PNGs in
  the per-shard store directory (`.../512px_256m/<shardId>/landmarks`).
  Format: magic + version + count header, then `(double X, double Y, ucstring
  Title, uint8 Type)` records, capped at 128. Writes use a temp file + replace
  and are synchronous (a landmark edit is a rare user action). Loading runs
  from `CDynMinimapCapture::scanStore()`, under the same `ShardId` gate as the
  tiles; `load("")` refuses edits attempted before login. `clearStore()`
  deletes only `*.png`, so clearing tiles keeps landmarks. The capture caches
  the store directory with its shard id (`_StoreDirShardId`), so switching
  shard without restarting neither reads nor writes the previous shard's
  landmarks.
- Markers: one `CCtrlButton` per entry, rebuilt only when the store revision
  changes, then repositioned every frame with the same world→view mapping as
  `drawTiles`/`drawPlayerMarker` (`Hotspot_MM`, local group coords). Stock
  `LM_user.tga` family and `CUserLandMark` colors (white fallback while the
  color DB node is not applied); hidden when the view is inactive or the
  marker is off-screen. The group's `draw()` must call
  `CInterfaceGroup::draw()` after its own quads, otherwise the children are
  neither drawn nor hit-tested.
- Input: right-click on the empty map records the world position under the
  cursor and opens `dyn_map_menu`; right-click on a marker opens
  `dyn_land_mark_menu` with the marker as the launching modal; left-click
  centers the view on the marker. Both menus are dyn-only groups in `map.xml`
  whose actions call `dynmap_landmark_*` handlers (the stock handlers resolve
  the map through `CGroupMap`, unusable here).
- Rename: the stock modal-free `enter_landmark_name` container is reused. Its
  `validate_user_landmark_name` proc gained a `dynmap_validate_landmark_name`
  step before the stock handler (no-op unless the dyn view opened the dialog,
  tracked by a static flag). The stock handler in `group_map.cpp` has an
  `IsInDynWorldSession` early-out because its file-static
  `LastClickedMap`/`LastSelectedLandMark` can survive a legacy session in the
  same process.
- Live validation (2026-12-09): create, rename/type/remove, left-click
  centering, pan/zoom tracking and restart persistence on the same shard pass.
  Other-shard absence and the legacy stock flow could not be exercised in the
  test environment (no second shard / no legacy session).

### UI integration pitfalls

- **Never-drawn controls have a 0x0 size.** Nel loads interface textures
  lazily on first draw; `CCtrlButton::updateCoords` takes `_W`/`_H` from
  `CViewRenderer::getTextureSizeFromId`, which is 0 until the texture has been
  drawn once. Dyn gating hides `map_back` and `lm_search_btn`, so anything
  anchored to them shifts (`zoom_in` pulled the button chain 16 px left; the
  `time` view rode up with its top half clipped). Anchors were fixed in XML:
  `zoom_in` on `map_content` and `time` on `center`, with offsets that keep the
  legacy position identical. Rule: active elements must posparent only on
  controls drawn in every session state.
- **The resident budget is zoom-derived, not window-derived.**
  `visibleTileRange` depends only on `_ViewMeters`, so resizing changes
  `pxPerMeter` but not the budget. Worst case at the 4096 m view is 17×17 =
  289 cells → budget 305, under the 512 cap.
- **Window save/restore does not persist zoom.** `CGroupDynMinimap` does not
  override `wantSerialConfig()`, so the group is not written to the interface
  save stream; restoring re-parses `map.xml` and `_ViewMeters` is session-local.

## Debug commands (`dyn_minimap`)

- `state` — counters: tiles/resident/queued/`pendingRegen`/evicted/captures/
  store writes, last capture reason/tile/meshes/ms, store dir.
- `capture` / `png [<file>]` / `tga [<file>]` — forced capture of the player
  tile (bypasses gate, debounce and cooldown), optional file dump.
- `tile <tx> <ty> [<file>]` — forced capture of a specific tile.
- `montage [<file>]` — dump **every** stored tile into one north-up PNG (store
  content, not live RTs). When the explored area is wider than 4096 px per
  axis, the tiles are downsampled by a power of two (never dropped; the log
  line reports `scale 1/N`).
- `reveal <radius>` / `auto [on|off]` / `debounce <ms>` / `clear`.

## Deferred

- **Explored-border fog of war (GitHub issue #24).** The view draws the raw
  store images, so the explored area ends on hard captured edges. The desired
  treatment is a fade of the terrain content into the background at the content
  boundary (including holes), continuous across tile edges, with the store PNGs
  untouched and markers unaffected. Three implementations were attempted and
  all were rejected visually on 2026-12-09/10: per-tile black strips (looked
  like a black frame), a per-tile colour distance field (the ramp restarted at
  tile edges — squares), and a 3×3-neighbour coverage/alpha feather (an offline
  render over the real store looked vertically mirrored and had no
  left-to-right fade). The code and all related attributes were reverted; the
  issue holds the acceptance criteria, attempt log and next-step hints
  (orientation probes, one shared row-0=north convention, avoiding PNG decodes
  on the render thread for off-screen neighbours).

## Pitfalls & lessons (validated 2026-12-05)

- **Zombie transitions:** a sector transition that left the generation radius
  before all its meshes were generated never becomes `isReady()` and
  `abortTransition` is never called — its next meshes stay at
  `displayFactor = 0` forever. Anything that waits on "no transitioning
  meshes" needs a time cap.
- **Dropped regen marks freeze tiles:** any mark discarded inside a cooldown
  window must be re-armed (trailing edge), or a tile captured early in a
  generation burst stays partial forever (nothing re-marks it once generation
  settles).
- **The deferred generation path is the real path:** dirty marks belong in
  `updateGenerateMeshesCommands`; marking only in the (dead) synchronous
  `generateMeshes` means spawn captures never refresh.
- **Composite protects, never degrades:** keep prior pixels wherever the new
  pass rendered background and wherever the stored pixel is finer than the
  pass pixel; compare against the exact clear color.
- **A re-capture can be coarser than the store:** the finest lod resident in a
  tile changes with the player distance, so "new content always wins" alone
  loses detail permanently when a tile is refreshed while its fine lods are
  paged out. Pass background is not the only thing that must be protected.
  The check must be per pixel/cell, not per tile: a pass can still reach the
  finest lod in a corner while most of the tile is coarse, so a tile-level
  `passFinestLod` comparison misses the degradation (observed on a walk-away
  re-capture, 2026-12-06). The shader alpha tag + `LodMask` close that gap;
  `BestLod` remains the fallback for maskless tiles.
- **LOD selection is camera-coupled:** `refreshLodSectors` centers the
  selection on `playerPos + 8 * cameraForward` — rotating the view moves the
  generated/selected set, which shows up as sudden map chunk updates if
  captures are event-starved.
- **A fixed resident budget smaller than the viewport flickers:** the view
  used to raise the budget to a constant 64 while displayed. At full zoom-out
  (4096 m over the 200 px group = a 17×17 tile span) an explored area of more
  than 64 tiles put more stored tiles on screen than the budget could hold, so
  the LRU evicted on-screen tiles every frame and the 2-loads-per-frame
  throttle re-loaded only a couple — a rotating handful of tiles was always
  missing. The budget must be derived from the visible cell count (an upper
  bound on visible stored tiles), not a constant; store images are downscaled
  to 256² so the wide viewport still fits the memory cap.
- **A capture that races the store scan overwrites a good tile (2026-12-06):**
  `ShardId` is set by `impulseShardId` only after login, and `scanStore()`
  waits for it, but the pump used to run captures in that window. With the
  in-memory tile set empty (fresh process, or right after
  `clearGeneratedMeshes()` → `invalidateAll()`), `revealAround` queued the
  player's neighbourhood as missing and `hadImage` was false even for tiles
  that had a valid PNG on disk, so a coverage-loss pass (spawn generation: 37
  meshes) baked its background and wrote it over the good image. Later passes
  composited over the new hole, `filled 0`, so it never healed. Observed at
  spawn: `capture #1 (regen)` ran milliseconds before `SHARD_ID 901` and
  `scanStore: 69 tiles`, replacing a full `86_-132.png` from the previous
  session with a 14.5% background strip (later captures logged `pass
  background 14.5%, filled 0` for 3 minutes). Two protections: the pump
  returns until `_StoreScanned` (store-adoption gate), and the composite reads
  the PNG on disk instead of trusting `hadImage`. A tile already damaged this
  way heals on the next capture that actually renders the missing pixels;
  otherwise recapture it (`dyn_minimap tile <tx> <ty>`) or delete its PNG.
  Validated on two fresh client launches (2026-12-06): both logged
  `invalidateAll` → `SHARD_ID 901` → `scanStore: 69 tiles` → first capture,
  never a capture before the scan. The second launch's first pass had only 8
  meshes yet logged `composite ... filled 261120 from store` (99.6%) instead
  of baking that background, no `holes kept` line appeared in either session,
  and the repaired `86_-132.png` ended with 0 exact-background pixels. The
  damage from the earlier session healed on the first re-launch (the
  composite refilled the intact 75% immediately; later full-coverage passes
  replaced the 14.5% strip).
- **Rendering holes vs. store holes:** a pass over a tile with no image at all
  still keeps its background (nothing to composite), so the first visit to an
  area can bake the transient LOD-ring coverage gap. It heals only when a
  later pass renders those pixels (new content wins) or the tile is recaptured
  once generation has settled; the store composite cannot invent pixels.

## Tuning knobs

| Knob | Default | Effect |
|---|---|---|
| `TileMeters` / `TilePixels` | 256 / 512 | tile world size / resolution (2 px/m) |
| `LodMaskPixels` | 128 | per-tile lod mask cells (4 px = 2 m per cell) |
| `RegenCooldownMs` | 10 000 | per-tile background refresh cooldown |
| `PlayerTileRefreshMs` | 2 000 | fast refresh interval for the player's tile |
| `_DebounceMs` | 1 000 | capture batch window |
| `MaxCaptureDeferMs` | 10 000 | transition-gate cap per tile |
| `_RevealRadius` | 1 | tiles around the player probed for reveal |
| `_ResidentBudget` | 16 (view: visible cells + 16, floor 64) | LRU in-memory tile textures (cap 512; store images loaded at 256²) |
| `view_meters` (XML) | 768 m (min 256, max 4096) | map view width / zoom level |
| `bg_color` (XML) | 20 24 28 200 | panel fill behind the tiles |
| `player_pos_tex` (XML) | `player_pos.tga` | player marker texture (stock asset) |

## Open points

- **Live check pending for the per-cell lod rule (2026-12-06):** walk away from
  a fine-captured tile and confirm the re-capture logs `composite ... kept
  finer N` (and, on maskless tiles, `coarser pass ... stored content kept`) and
  that the tile keeps its detail in the map/montage. The montage downsample
  was validated 2026-12-06.
- PNG decode on load still runs on the render thread (tiles the view asks for,
  throttled to 2 per frame); if browsing hitches, move the decode to a worker.
- A stored tile whose fine lods were never resident (first visit made from the
  coarse ring, or a coarse-only capture) stays coarse until a fine capture runs
  over it; the lod rule above prevents further degradation but cannot invent
  detail. Recapturing with `dyn_minimap tile <tx> <ty>` while standing near it
  fixes such a tile.

## Footprint

Dynworld-owned files only, except these strippable residuals in shared code:

- `ryzom/client/src/interface_v3/register_interface_elements.cpp` — include +
  `REGISTER_REFLECTABLE_CLASS` for `CGroupDynMinimap` (the stock registration
  table has no dynworld extension point).
- `nel/include/nel/gui/interface_group.h` — `virtual bool isPanningMap(bool&)
  const` with a no-op default, consulted by
  `CViewPointerRyzom::drawPan` in
  `ryzom/client/src/interface_v3/view_pointer_ryzom.cpp` (the stock
  `CGroupMap` path above it is unchanged). Remove both together if the dyn view
  moves off the shared pointer.
- `ryzom/client/src/interface_v3/group_map.cpp` — one `IsInDynWorldSession`
  early-out in the stock `validate_user_landmark_name` handler, so a
  dyn-session dialog cannot be resolved through the stale legacy
  `LastClickedMap`/`LastSelectedLandMark` statics. Dyn-gated; strippable with
  the landmark feature.
- Data only: `ryzom/client/data/gamedev/interfaces_v3/map.xml` (dyn group,
  session links, dyn menus, proc steps).
