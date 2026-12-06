# DynMinimap

In-game minimap for dynworld sessions: an orthographic top-down render of the
dyn terrain meshes into world-anchored tiles, persisted on disk and shown in a
north-up rectangular UI viewport. Everything lives in dynworld-owned files
(`ryzom/client/src/dynworld/minimap_capture.*`, `minimap_view.*`,
`dyn_landscape.*` helpers) plus one strippable registration line in shared code
(see § Footprint).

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

- **Composite over stored:** if the pass has background pixels and the tile
  has a stored image, every background pixel is refilled from the store
  (logged as `DYNMINI: composite ... filled N from store`). New content always
  wins; only background is refilled. The resident texture is then replaced by
  the composite (`CTextureMem`, same kind the view loads from the store).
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
- Resident budget: LRU over in-memory textures, 16 default, raised to 64 while
  the map view is displayed, hard cap 128 (~128 MiB). Evicted tiles reload
  from the store on demand (PNG decode on the render thread — move to a worker
  if browsing hitches).

## Map view (`CGroupDynMinimap`, XML type `"dynminimap"`)

- Registered in `register_interface_elements.cpp`; group configured in
  `gamedev/interfaces_v3/map.xml` (`view_meters`/`follow`/`browsable`/...).
- Viewport on the accumulating store: draws visible explored tiles at their
  world position (V-flip for render-target textures only), player marker,
  entity dots; follows the player until panned, wheel zoom is cursor-anchored
  when not following. Gated on `IsInDynWorldSession`.
- Calls `touchTile` for every drawn tile (LRU) and raises the resident budget
  while displayed; throttled to 2 disk loads per frame.

## Debug commands (`dyn_minimap`)

- `state` — counters: tiles/resident/queued/`pendingRegen`/evicted/captures/
  store writes, last capture reason/tile/meshes/ms, store dir.
- `capture` / `png [<file>]` / `tga [<file>]` — forced capture of the player
  tile (bypasses gate, debounce and cooldown), optional file dump.
- `tile <tx> <ty> [<file>]` — forced capture of a specific tile.
- `montage [<file>]` — dump all stored tiles into one PNG (store content, not
  live RTs). Composed at a fixed 6-tile span cap — large explored areas get
  truncated (open point).
- `reveal <radius>` / `auto [on|off]` / `debounce <ms>` / `clear`.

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
  pass rendered background; compare against the exact clear color.
- **LOD selection is camera-coupled:** `refreshLodSectors` centers the
  selection on `playerPos + 8 * cameraForward` — rotating the view moves the
  generated/selected set, which shows up as sudden map chunk updates if
  captures are event-starved.

## Tuning knobs

| Knob | Default | Effect |
|---|---|---|
| `TileMeters` / `TilePixels` | 256 / 512 | tile world size / resolution (2 px/m) |
| `RegenCooldownMs` | 10 000 | per-tile background refresh cooldown |
| `PlayerTileRefreshMs` | 2 000 | fast refresh interval for the player's tile |
| `_DebounceMs` | 1 000 | capture batch window |
| `MaxCaptureDeferMs` | 10 000 | transition-gate cap per tile |
| `_RevealRadius` | 1 | tiles around the player probed for reveal |
| `_ResidentBudget` | 16 (64 with view) | LRU in-memory tile textures (cap 128) |

## Open points

- Stored tiles can lose detail: a re-capture made while the fine LODs have
  paged out overwrites fine pixels with coarse content (the composite only
  protects background). Candidates: never replace fine with coarser, keep the
  best-LOD capture per tile, or re-capture when fine LODs page back in.
- `dyn_minimap montage` truncates on large explored areas (fixed span cap,
  single image).
- Both are tracked with analysis in `docs/DYNWORLD_MINIMAP_PLAN.md` §7.

## Footprint

Dynworld-owned files only, except one strippable line pair in shared code:
`ryzom/client/src/interface_v3/register_interface_elements.cpp` (include +
`REGISTER_REFLECTABLE_CLASS` for `CGroupDynMinimap`) — the stock registration
table has no dynworld extension point.
