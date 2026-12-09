# DynMinimap stock map-window integration plan

Goal: show the dyn minimap viewport (`CGroupDynMinimap`) **inside the stock MAP
window** (`ui:interface:map`) instead of the current always-on floating
overlay, hide the blank stock continent map in dynworld sessions, make the
window's stock buttons work on the dyn view, support **user landmarks** on
the dyn map, and give the explored terrain a **soft black falloff at its
border**. Legacy (non-dynworld) sessions keep the stock map window
pixel-identical to today.

Knowledge lives in [`docs/DynMinimap.md`](DynMinimap.md) (tile geometry,
capture pipeline, store, view, pitfalls); this plan holds only decisions,
phases and progress. Client runtime/validation environment:
[`docs/DynClientRuntime.md`](DynClientRuntime.md),
[`docs/TestEnvironmentNotes.md`](TestEnvironmentNotes.md).

Status: **in progress** (started 2026-12-06; P0/P1 implemented 2026-12-07;
P2 validated live 2026-12-07; P3 validated live except the other-shard and legacy
checks 2026-12-09; P3b reworked to a fog-of-war content feather 2026-12-09, live
validation pending).

## Current state (facts)

- `CGroupDynMinimap` (`ryzom/client/src/dynworld/minimap_view.*`, XML type
  `dynminimap`) is registered in
  `ryzom/client/src/interface_v3/register_interface_elements.cpp` (the single
  strippable shared-code line pair, see `docs/DynMinimap.md` § Footprint) and
  configured in `ryzom/client/data/gamedev/interfaces_v3/map.xml` as a
  standalone 200×200 group pinned `TR TR x=-16 y=-330`, self-gated on
  `IsInDynWorldSession` in `draw()`/`handleEvent()` (early return).
- The stock MAP window (`map.xml`, group id `map`, type `container`,
  `resizer="true"`, `savable="true"`) contains `map_content` with header
  buttons (`map_back`, `zoom_in`, `zoom_out`, `center`, `lm_search_btn`), the
  `time`/`weather` text views, a `box_widget` back (`back`) and
  `actual_map` (type `map`, shared `CGroupMap`). A second copy exists in the
  `respawn_map` window.
- The header buttons fire shared action handlers registered in
  `interface_v3/group_map.cpp` (`map_zoom_in`, `map_zoom_out`, `map_center`,
  `map_back`) which act on `CGroupMap` only.
- In dynworld sessions there is no continent, so `actual_map` draws only its
  background + player spot (the empty window observed in game).
- User landmarks in stock code live in `CContinent::UserLandMarks`
  (`CGroupMap::addUserLandMark`/`updateUserLandMarks`/...) — unusable as-is in
  dyn sessions (no continent object).
- Ryzom UI mechanics available for gating without C++: `<link
  expr="not(@...)" target="...:active"/>`, the `set` handler with
  `dblink=...`, and `lua`/`proc` action handlers
  (`map_proc_active`/`map_proc_deactive` already exist in `map.xml`).

## Decisions

- **D1 — sibling overlay, not a `CGroupMap` hook.** The dyn view stays a
  plain `CInterfaceGroup` placed inside the map window next to `actual_map`
  (same conclusion as `docs/DynMinimap.md` § Map view: `CGroupMap`'s
  pan/zoom is private and has no per-tile hook). Session gating switches the
  visible sibling; no shared `CGroupMap` change.
- **D2 — the floating overlay is removed.** The map window is the only
  surface. No resident-budget contention between two views (the capture's
  LRU budget is a singleton: `setResidentBudget` per draw would fight).
- **D3 — session gating via a local DB node + XML links, zero shared C++.**
  Dynworld-owned code maintains `Local:DYNWORLD:IN_SESSION` (sint32 0/1);
  pure-XML `<link>`s bind `actual_map:active` (and the dyn-only-irrelevant
  controls) to it. No `interface_v3` C++ edit.
  **Implementation note:** the dyn group itself is deliberately *not* bound to
  the node. Its `active` stays true so `draw()` keeps running (self-gated) and
  can publish the flag in both directions; `draw()` does not run on an
  inactive group, so linking the group would prevent it from ever syncing the
  flag after a legacy→dyn transition with the window open. The stock
  `actual_map`/`map_back`/`lm_search_btn` are the gated elements (inactive
  group members do not take mouse events, so the always-active dyn group stays
  inert in legacy sessions).
- **D4 — button dispatch in dynworld-owned handlers with stock fallback.**
  New action handlers (`dynmap_zoom_in`/`dynmap_zoom_out`/`dynmap_center`/
  `dynmap_back`) registered from `minimap_view.cpp` (registration is a free
  global table, no shared edit). In a dyn session they act on
  `CGroupDynMinimap`; otherwise they forward to the stock handlers via
  `CAHManager::runActionHandler(...)`. `map.xml` buttons repoint to the new
  names; legacy behavior is preserved by the fallback, not by duplicated XML.
- **D5 — user landmarks are dynworld-owned, stock menus reused.** Stock
  landmarks hang off `CContinent`; inventing a fake continent is worse than a
  small dynworld store. The dyn view renders landmark buttons (stock
  `LM_user.tga` family, `CUserLandMark` colors/types) as dynamic child
  controls and reuses the stock `user_land_mark_menu` /
  `enter_landmark_name` UI where possible.
- **D6 — `respawn_map` stays stock.** Death/respawn is not exercised in dyn
  sessions yet; its `actual_map` copy is untouched (it stays blank there, as
  today).
- **D7 — the fade belongs to the terrain content at the explored boundary
  (fog of war), not to the tile rectangle.** User decision (2026-12-09,
  after the first implementation painted black strips over the tiles'
  already-dark edge pixels): the *colored terrain* must fade into the
  background where exploration stops, and around holes, so the map melts into
  the unknown instead of showing a black frame or hard rectangular edges.
  The viewport frame keeps its current treatment.
- **D8 — the fade is a per-pixel alpha feather baked into the display
  textures, never into the store.** `CDynMinimapCapture::makeViewTexture()`
  is the single path that produces every map-view texture (fresh capture and
  disk load), so it feathers the downscaled copy it uploads while the queued
  PNG keeps its raw pixels. The distance field is built over the tile plus a
  one-tile border from the 3x3 neighbours' coarse content masks (2 m cells),
  so the ramp continues across tile edges and through full-coverage interior
  tiles (user feedback 2026-12-09: the first per-tile field reset at every
  tile border and read as squares). A smoothstep ramp, bilinear sampling and
  a small distance blur keep it soft. Void is transparent, so stored but
  unexplored areas never show as tile-colored rectangles. Default width is
  256 m (one tile), selected by the user.

## Footprint

- Dynworld-owned code only: `ryzom/client/src/dynworld/minimap_view.*`
  (+ a landmark store file in the same TU set if needed).
- Data only: `ryzom/client/data/gamedev/interfaces_v3/map.xml`.
- Shared code: **no new edits**. The existing strippable registration line
  pair in `register_interface_elements.cpp` stays (same as today).

## Phases

### P0 — move the view into the window, session gating

1. `CGroupDynMinimap`: maintain the `Local:DYNWORLD:IN_SESSION` DB node
   (write-on-change; must run **before** the `IsInDynWorldSession` early
   return in `draw()`, and in `setActive()`, so the flag also resets after
   logout while the node can still be observed).
2. `map.xml`:
   - delete the standalone `dyn_minimap` group block + its `<tree>` node;
   - add the group inside `map:content:map_content` as sibling of
     `actual_map`: `posparent="back"`, `sizeref="wh" w="-4" h="-4" x="2"
     y="-2"` (same inset as `actual_map`), `render_layer` above `back`,
     keeping the current `view_meters`/`follow`/`browsable`/color settings;
   - `<link expr="not(@Local:DYNWORLD:IN_SESSION)"
     target="ui:interface:map:content:map_content:actual_map:active"/>` and
     matching links to hide `map_back` (no parent-map concept in dyn mode)
     and the landmark-search button/group in dyn sessions;
   - add a `dynmap_sync` action step to the `map_proc_active` proc: re-syncs
     the DB node from the C++ flag when the window is (re)activated — covers
     the stale case "flag changed while the window was closed" (draw() does
     not run then).
3. Check the view renders correctly at arbitrary group sizes (it already
   derives `pxPerMeter = _WReal / _ViewMeters` and clips to the group rect).

**Acceptance**

- Dyn session: opening the MAP window shows the dyn tiles filling the frame
  (resizable), stock blank map/spot not visible, no floating overlay.
- Legacy session: MAP window behaves exactly as before (stock map, landmarks,
  dyn group inert); the DB node is 0.
- Transition both ways (login/logout) with the window open and closed: no
  stale gating state.

### P1 — stock header buttons drive the dyn view

1. `CGroupDynMinimap` public API: `zoomStep(float factor)` (multiplies
   `_ViewMeters` by `1/factor`, clamped to `_MinViewMeters`/`_MaxViewMeters`,
   anchored on the view center — matches stock center-anchored zoom) and
   `centerOnPlayer()` (`_FollowPlayer = true`, same semantics as
   `CGroupMap::centerOnPlayer`).
2. Dispatcher handlers (dynworld-owned, `minimap_view.cpp`):
   `dynmap_zoom_in` (factor 1.3), `dynmap_zoom_out` (1/1.3), `dynmap_center`,
   `dynmap_back` (no-op in dyn mode). Non-dyn fallback: `runActionHandler`
   of the stock handler with the caller's params.
3. `map.xml`: repoint the four buttons' `onclick_l`/`params_l` to the
   `dynmap_*` names (params keep the target id for the fallback path).
   Wheel zoom (cursor-anchored) and drag-pan are untouched.

**Acceptance**

- Dyn session: zoom in/out/center buttons and wheel behave sensibly; pan
  clamps to the explored-tile bounding box; `dynmap_back` does nothing
  harmful (button hidden per P0).
- Legacy session: buttons act on the stock map exactly as before (fallback
  path exercised, not just compiled).

### P2 — window lifecycle & store interaction at window sizes

1. Verify the resident-budget derivation (`visibleTileRange` span +
   headroom, cap 512) holds for a maximized window at max zoom-out
   (16384 px window / 4096 m view ≈ 16×16 cells — fits; a *bigger* view
   span than the old 200 px overlay's 17×17 must not reintroduce the
   eviction flicker of `docs/DynMinimap.md` § Pitfalls).
2. Confirm the `time`/`weather` header views still update (they live in
   `map_content`, outside the gated subtree).
3. Note the existing resolution caveat at large sizes: store tiles are 256²
   (1 px/m); a window wider than 256 device px at the closest zoom
   (256 m) softly undersamples — accepted trade, documented in
   `docs/DynMinimap.md` § Tile store; revisit `ViewTilePixels` only if it
   bothers in practice.
4. Confirm window geometry save/restore (`savable="true"`) is unaffected;
   zoom level stays session-local (as today).

**Acceptance**

- Resize/maximize/restore the map window while exploring: no tile flicker,
  no holes, budget grows/shrinks without log spam.
- A `dyn_minimap state` check shows the resident budget tracking the visible
  cell count.

**Findings (static pass, 2026-12-07)**

- *Budget derivation (item 1): verified by computation over the full zoom
  range.* `visibleTileRange` depends only on `_ViewMeters` (tile 256 m), not
  on window size — resizing changes `pxPerMeter` only. Worst case at max
  zoom-out (4096 m) is 17×17 = 289 cells (the same 17×17 as the old 200 px
  overlay), giving budget `289 + 16 = 305`, below the hard cap 512
  (`minimap_capture.cpp` `MaxResidentBudget`) and ≈ 76 MiB of 256 KiB
  resident textures. Budget ≥ visible cells + 16 headroom at every zoom, so
  the LRU can never evict an on-screen tile — the fixed-budget flicker of
  `docs/DynMinimap.md` § Pitfalls cannot recur. `setResidentBudget` logs
  nothing, so no spam. NB: the budget is zoom-derived, not window-derived —
  resizing does not move it (the acceptance wording above assumed it would).
- *Header views (item 2): update path intact.* `interface_manager.cpp` writes
  `time`/`weather` every 3 s via `getElementFromId`, the ids are unchanged,
  both views are direct children of `map_content` (never gated by the
  IN_SESSION links, which only touch `actual_map`/`map_back`/
  `lm_search_btn`/`lm_search`), and `checkCoords`/`updateCoords` run on active
  children. Live-confirmed by both P0 validation screenshots (text updates
  in dyn sessions); position fixed by the 0×0-button anchor fix (P0
  finding above).
- *Resolution caveat (item 3): the doc note was stale* — it described the
  old fixed 200×200 overlay. `docs/DynMinimap.md` § Tile store updated to the
  window case: at the closest zoom (256 m) the viewport spans exactly one
  tile, so a maximized frame undersamples the 256² store source by
  `window_width / 256` (≈7.5× for 1920 px at interface scale 1.0). Accepted
  trade; `ViewTilePixels` revisit deferred.
- *Save/restore (item 4): unaffected.* Savable windows persist only the
  `CGroupContainer`'s own properties; config save is opt-in via
  `wantSerialConfig()` (default false, `CGroupDynMinimap` does not override),
  so the dyn group never enters the save stream, and restoring re-parses
  `map.xml` (`view_meters` fresh). Zoom (`_ViewMeters`) is a plain member —
  mutated only by `zoomStep`/wheel, not bound to any DB node → session-local.

**Findings (runtime pass, 2026-12-07 — live-tested by user)**

- Resize, zoom in/out, pan, header buttons and player tracking all behave
  correctly at window sizes (map rendering comparable to the previous
  overlay integration); no tile flicker/holes observed.
- `dyn_minimap state` run twice at two zoom levels; resident budget tracked
  the visible cell count as expected.

**Follow-up: pan cursor & player marker icon (2026-12-07, uncommitted)**

- Pan cursor: added a stock-safe virtual
  `CGroupInterface::isPanningMap(bool&)` (default: no-op false, in
  `nel/include/nel/gui/interface_group.h`) and a branch in
  `CViewPointerRyzom::drawPan` (`ryzom/client/src/interface_v3/
  view_pointer_ryzom.cpp`) that consults it and draws `curs_pan.tga`/
  `curs_can_pan.tga` for any group answering true — `CGroupDynMinimap`
  overrides it from `_Panning`. Residual shared-code change (header virtual +
  pointer branch), **strippable** if dynworld ever moves off the shared
  pointer; see `docs/DynMinimap.md` § Footprint.
- Player marker icon: `CGroupDynMinimap::drawPlayerMarker` now lazily loads
  an optional `player_pos_tex` attribute (default `player_pos.tga`, same
  asset as stock `CGroupMap::loadPlayerPos`) and draws a heading-rotated
  driver quad (own scissor save/restore, `CQuadColorUV` math mirrored from
  `CGroupMap::draw`); falls back to the old circle markers if the texture
  fails to load. Dynworld-owned code only.

### P3 — user landmarks on the dyn map

1. Store (dynworld-owned): one file per shard next to the tile store
   (e.g. `save/minimap/v2/512px_256m/<shardId>/landmarks`), holding
   `(worldX, worldY, title, type)` entries; loaded with the store scan
   (after `ShardId` is known — same gate as the tiles, see
   `docs/DynMinimap.md` § Capture pipeline), saved on edit.
2. View: draw landmarks as dynamic child `CCtrlButton`s (stock
   `LM_user.tga` textures, `CUserLandMark` per-type colors) parented to the
   dyn group; reposition on zoom/pan (world→view conversion helpers on
   `CGroupDynMinimap`); right-click on a landmark opens the stock
   `user_land_mark_menu`; edit/delete/rename reuse the stock
   `enter_landmark_name` flow where it is group-agnostic — otherwise small
   dynworld-owned handlers alongside the D4 dispatchers.
3. Creation: right-click on the dyn view opens a dyn counterpart of
   `world_map_right_click` (menu reuse via XML) → "create landmark" → click
   places a landmark at the world position under the cursor.
4. Keep landmark state independent of the tile LRU (landmarks are UI
   children, not store tiles).

**Acceptance**

- Create/edit/rename/delete a landmark on the dyn map; it persists across a
  client restart on the same shard and is absent under another shard id.
- Landmarks track pan/zoom exactly (no drift at min/max zoom).
- Legacy sessions: stock landmark flow untouched.

**Findings (implementation pass, 2026-12-08)**

- *Store:* `dynworld/minimap_landmarks.{h,cpp}` (`CDynMinimapLandmarks`,
  singleton `dynMinimapLandmarks()`) keeps one `landmarks` file next to the
  tiles (magic + version + count header, then `(double X, double Y, ucstring
  Title, uint8 Type)` records, 128-entry safety cap). Writes go through a
  temporary file + `CFile::replaceFile`, like the tile store; saves are
  synchronous (a landmark edit is a rare user action). Loading runs from
  `CDynMinimapCapture::scanStore()`, i.e. under the same `ShardId` gate as the
  tiles; `load("")` returns early so an edit attempted before login is
  refused instead of accepted-then-lost. `clearStore()` now deletes only
  `*.png`, so clearing the tile cache keeps landmarks. The capture caches its
  store path with the shard id it was built for (`_StoreDirShardId`), so
  logging out and connecting to another shard without restarting the client
  neither reads nor writes the previous shard's landmarks.
- *View:* one `CCtrlButton` per entry, rebuilt only when the store revision
  changes (`checkCoords`), then repositioned every frame exactly like
  `CGroupMap::updateButtonPos` (same world→view mapping as
  `drawTiles`/`drawPlayerMarker`, `Hotspot_MM`, local group coords).
  Stock `LM_user.tga`/`LM_over.tga`/`LM_user_pushed.tga` textures and
  `CUserLandMark::_LandMarksColor` (white fallback while the color DB node is
  not applied); hidden when the view is inactive or off-screen. The group's
  `draw()` now calls `CInterfaceGroup::draw()` after its own quads, otherwise
  the child markers would be neither drawn nor hit-tested.
- *Input:* right-click on the empty map records the world position under the
  cursor and opens `dyn_map_menu`; right-click on a marker opens
  `dyn_land_mark_menu` with the marker as the menu's launching modal. Left
  click centers the view on the marker (the stock handler targets the
  compass, which has no dyn counterpart).
- *Dialogs/menus:* the stock modal-free `enter_landmark_name` container is
  reused verbatim. Its `validate_user_landmark_name` proc gained one
  `dynmap_validate_landmark_name` action before the stock handler: it is a
  no-op unless the dyn view opened the dialog (static flag). The stock
  `CAHValidateUserLandMarkName` also got a one-line `IsInDynWorldSession`
  early-out: it resolves the target through the file-static
  `LastClickedMap`/`LastSelectedLandMark`, which belong to the legacy map flow
  and can survive a legacy session in the same process, so "never set in a dyn
  session" is not a safe assumption. Marker actions cannot reuse the stock
  `user_land_mark_menu` handlers (all resolve the map through `CGroupMap`);
  the two dyn menus in `map.xml` call `dynmap_landmark_*` counterparts. Shared
  edits: the two dyn-only menu groups, the one proc action and the one
  handler guard (dyn-gated, strippable with the rest of this plan).
- *Build:* Release `ryzom_client` compiles and links.
- *Live validation (2026-12-09, user):* create, rename/type/remove, left-click
  centering, pan/zoom tracking and restart persistence (same shard) all pass.
  Other-shard absence and the legacy stock flow could not be exercised (no
  second shard / no legacy session available), so those two remain open.

### P3b — explored-border fog of war

Goal: where the stored terrain ends (edge of the explored area, or a hole
inside it), alpha-fade the *terrain content* into the map background over a
configurable width, so the colored map melts into the unknown. Void becomes
transparent (legacy blank captures and unexplored parts of stored tiles must
not show as background-colored rectangles), stored images are never modified,
and all markers stay untouched. The ramp is a property of the explored
content boundary, not of each tile rectangle, so it continues across tile
edges and through full-coverage interior tiles.

1. Configuration: `CGroupDynMinimap` XML attribute `border_fade` in meters
   (default 256 = one tile, `0` = hard edge, capped to one tile). The parse
   step forwards it to `CDynMinimapCapture::setViewFadeMeters()`; the capture
   side owns the feather because it owns the display textures.
2. Coarse content mask per tile: `STile::Coverage`, one byte per 2 m cell
   (128² per tile, built from the stored 512² image; a cell is content when
   any of its 4x4 pixels is not the capture background). Kept across texture
   eviction because neighbours need it; built lazily (decoded once) for
   tiles adopted from a previous session.
3. `fadeViewBorder(view, key)` in `minimap_capture.cpp`, called by
   `makeViewTexture()` after the 512→256 resample (the store write is queued
   from the untouched source bitmap):
   - build a union coverage grid over the 3x3 neighbourhood (tile + a
     one-tile pad, up to 384² cells; absent tiles and unreadable images are
     void), so full-coverage interior tiles and missing-neighbour borders
     both fade from the same field;
   - two-pass 1-2-1 chamfer distance to the nearest void cell, then two
     separable 1-2-1 blur passes (void restored to zero) to remove the
     chamfer's directional ridges;
   - per view pixel, void cells get alpha 0; content gets
     `alpha = 255 * smoothstep(d / border_fade)` with bilinear distance
     sampling, so the ramp starts and ends softly and is continuous across
     tile edges.
4. Neighbour invalidation: after a capture stores content, the four
   neighbours' view textures are dropped, so their edge re-feathers against
   the now-stored coverage on the next map draw; `ensureTileLoaded()`
   reloads them from disk.
5. Debug/tuning: `dyn_minimap state` prints the width in meters;
   `dyn_minimap border <m>` sets it live (`0` off). Changing it flushes
   pending store writes, then drops the resident view textures so the whole
   map re-feathers immediately.

**Acceptance**

- Exploring fresh terrain shows a continuous fog-of-war ramp of the
  configured width around the explored content, including tile-aligned outer
  borders and hole borders; no black frame over already-dark pixels, no hard
  rectangular steps, no tile-colored void rectangles. Interior content, the
  player marker, entity dots and landmarks are unaffected.
- The ramp continues across shared tile edges and through full-coverage
  tiles (no restart at each tile boundary).
- The stored PNGs stay byte-identical after a display-only change (feather
  width, eviction/reload); re-feathering needs no re-capture.
- `border_fade="0"` gives a hard content edge (void still transparent);
  legacy sessions stay inert (existing early return).
- Global interface transparency (`getGlobalColorForContent().A`) still dims
  the whole map.

### P4 — consolidation

- Update `docs/DynMinimap.md` (§ Map view: window integration, button
  dispatch, DB node, landmarks; § Debug commands unchanged) and the roadmap
  status; strip this plan's `§` references from the tree once merged and
  validated (per `AGENTS.md` rules).

## Risks / pitfalls

- **DB-node staleness:** `draw()` does not run while the window is closed —
  the write must not be the only sync path (hence the `map_proc_active`
  step and the `setActive()` write).
- **Gating failure exposes both maps:** if the DB node is never written
  (e.g. early return ordering bug), the stock blank map and the dyn view
  overlap. P0 acceptance covers this explicitly.
- **Handler-name collision:** `REGISTER_ACTION_HANDLER` names are global;
  the `dynmap_*` names must not exist in stock code (grep before adding).
- **Store-scan gate:** landmark load must respect the same
  "wait for `ShardId`/`scanStore`" discipline as captures
  (`docs/DynMinimap.md` § Capture pipeline) — nothing reads the store
  directory before the scan.
- **The fade marker is the capture clear colour (P3b):** the distance field
  relies on `MinimapBackgroundPixel`; terrain pixels must never match it.
  Changing the clear colour requires updating that constant, or the feather
  loses its notion of void.
- **Neighbour coverage and cached views (P3b):** the ramp is built from the
  3x3 neighbourhood's coverage masks, so a tile that becomes stored must drop
  the four neighbours' display textures; otherwise their already-feathered
  edge keeps a stale hard line until LRU eviction. `STile::Coverage` is kept
  when the display texture is evicted (16 KiB per tile) because neighbours
  need it; tiles adopted from a previous session build it lazily by decoding
  the stored PNG once. A tile whose neighbour is not in `_Tiles` yet (outside
  the loaded set) counts as void for that view build.
- **Display-only feather (P3b):** `makeViewTexture()` feathers a deep copy of
  the bitmap (CBitmap assignment deep-copies); the store write is queued from
  the untouched source. `setViewFadeMeters()` flushes pending writes before
  dropping resident views so a just-captured tile cannot be lost by a reload
  that races its PNG write.
- **Two map windows:** `respawn_map` also contains an `actual_map`; links
  added in P0 must target the `map` window's ids explicitly, not a shared
  template (D6).
- **Never-drawn buttons have a 0x0 size (P0 live-validation finding,
  2026-12-07).** Nel loads interface textures lazily on first draw
  (`CCtrlButton::updateCoords` takes `_W`/`_H` from
  `CViewRenderer::getTextureSizeFromId`, which is 0 until the texture file has
  been drawn once). The P0 gating hides `map_back` and `lm_search_btn` in dyn
  sessions, so those buttons never draw and stay 0x0; anything anchored to
  them then shifts: `zoom_in` (posparent `map_back`) pulled the button chain
  16 px left, and the `time`/date view (posparent `lm_search_btn`, 14x16
  expected) rode ~8 px up with its top half clipped by the map-content top.
  Fix (map.xml only): `zoom_in` anchors to `map_content` (`TL TL` x=24) and
  the `time` view to `center` (`MR ML` x=30 — `center` is always drawn, so
  its 16 px texture size is loaded; offsets keep the legacy position
  identical). Rule: active elements must posparent only on elements that stay
  drawn in every session state.

## Progress

| Phase | Status | Notes |
|---|---|---|
| P0 | code done, live validation pending | floating overlay removed; window sibling + XML gating + `dynmap_sync` in place; compile OK; first live pass fine except the 0x0-button anchor bug (fixed 2026-12-07, re-validation pending) |
| P1 | code done, live validation pending | `zoomStep`/`centerOnPlayer` + `dynmap_*` dispatchers with stock fallback; buttons repointed; compile OK |
| P2 | done 2026-12-07 | static pass (budget math, header views, save/restore) + live pass (resize/zoom/pan/buttons/tracking OK, `dyn_minimap state` at 2 zoom levels); pan-cursor & player-icon follow-up implemented, live validation of those two pending |
| P3 | live-validated 2026-12-09 (partial) | landmark store (`minimap_landmarks.*`, per-shard, loaded from the tile-store scan) + marker buttons + dyn menus/handlers reusing `enter_landmark_name`; create/rename/type/remove, left-click centering, pan/zoom tracking and restart persistence pass; other-shard absence and the legacy flow still untested (no second shard / legacy session available) |
| P3b | code done, live validation pending (reworked 2026-12-09) | fog-of-war alpha feather baked into `makeViewTexture()`: 128²/2 m coverage mask per tile, 3x3 union distance field (missing/incomplete neighbours and background = void), chamfer + blur + smoothstep, bilinear sampling; void transparent; neighbour views invalidated on capture; `border_fade` in meters (default 256 = one tile) + live `dyn_minimap border <m>`; store PNGs untouched; compile OK |
| P4 | pending | consolidate into `docs/DynMinimap.md` once validated |
