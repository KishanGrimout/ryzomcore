# DynClientRuntime — client-side dynworld init & runtime

> **System doc.** How a client session enters a dynamic world and what the client needs
> at runtime: session routing, data search path, material library, landscape init,
> debug commands, config knobs.
> Deployment/server side: `docs/ShardRuntimeOps.md` (§7 dyn deltas).
> Voxel apply commands & message chain: `docs/VoxelMessageChain.md`.
> Client sandbox details: `pipeline/client_dev/local/README_SANDBOX.md`.
> Client boot smoke history / sandbox gotcha list: roadmap Phase 5 in
> `docs/LEGACY_DYNWORLD_INTEGRATION.md`.

## 1. Session routing into a dyn world

- EGS mirrors `isInDynWorldSession` to the client via `CUserCharMsg` bit 3 (write side
  `character.cpp:7703` = `IsDynamicContinent.get()`; client read `net_manager.cpp:430` →
  `bool IsInDynWorldSession`).
- `CContinentManager::select()` routes `select("dynamic")` (`continent_manager.cpp:407`)
  → `CDynContinent` + `CDynLandscape` instead of the legacy continent path.
- Verify live **by behavior, not by config echo**: NeL `CVariable`s don't log. Proof
  markers: legacy `Looking into %s` continent logs absent + dyn landscape init lines + (a
  successful entry) `3D: dynlandscape vertex program available` +
  `pixel program available` (`dyn_landscape.cpp:427/457`).

## 2. Client data search path (dynworld runtime assets)

1. `code/ryzom/client/data/shaders` — required before any dyn landscape init:
   `CDynLandscape` init does `CIFile(CPath::lookup("dyn_landscape.vp1"), true)`
   (`dyn_landscape.cpp:124/129`); strict-`CIFile` means a missing shader source =
   unhandled `EPathNotFound` crash class during world entry.
2. `code/ryzom/common/data_leveldesign/dynworld` — needed by
   `CMaterialLibrary::initialize("material_library.cfg")`, called at in-game init
   (`init_main_loop.cpp:549`). Without it the load throws inside a `catch(...)` that only
   logs `Error when loading MaterialLibrary infos` (that warning is filtered out of the
   log entirely) and the library stays **empty**, which leads to the assert flood below.
   The dir is registered recursively so `environments/*.cfg` (5 biomes) and
   `materials/*.cfg` (9 materials) resolve. This dir is also what the **server** needs in
       its `Paths` (discoverable with zero extra config there, Phase 5 verified).

   The shaders and dynworld data entries exist as commented `[DYN_WORLD]` blocks in the
   client cfg sandbox; enable them together with dyn session routing, never partially.

   Stock tile textures and transition masks are expected in the client's existing BNP
   packages. `CPath::lookup` indexes BNP entries by basename, so transition masks should be
   resolved by their bank-derived basename without adding loose install directories.

3. Prime-roots flora data (biome 4): `pipeline/install/primes_racines_shapes`
   (the 26 `PR_S*.shape` models) and `pipeline/install/primes_racines_maps`
   (their `.dds` textures). `primes_racines_bank`/`_vegetables`/`_vegetable_sets`
   were already listed but the shapes/maps dirs were not, so prime-roots plants
   loaded no model (and prime textures were missing everywhere). Both are now in
   the sandbox `client.cfg`. Asset-chain details: `docs/DynFlora.md` §4.

## 3. Failure mode catalog (client init)

| Symptom in log | Root cause | Effect |
|---|---|---|
| crash/EPathNotFound at world entry | `data/shaders` missing from `PreDataPath` | strict `CIFile` construction throws on missing `dyn_landscape.vp1` |
| repeated `nlassert` flood → client Not Responding | `data_leveldesign/dynworld` missing → empty `CMaterialLibrary` → `getMaxEnvironmentId()==0` → `CBiomeManager::getBiome` computes `biome=0` → `nlassert(CMaterialLibrary::instance().isValidEnvironment(biome))` **every frame** (`biome_manager.cpp:98`) | unusable in-world state, log flood; looks like a hang |
| `Error when loading MaterialLibrary infos` (single line, easy to miss) | throw inside `initialize()` caught by `catch(...)`; the warning may be filtered out by the log system | missing or malformed env/material cfg set |
| black dyn terrain after a GLSL fragment-program edit | A used `samplerN` is missing from either per-profile fragment prefix (`GLSLFPPrefixSSO` / `GLSLFPPrefix300es`); NeL binds declared `sampler0..N` uniforms to matching material texture units | check shader compile diagnostics; declare every referenced sampler in both prefixes (the transition pass uses `sampler2`) |
| per-frame `EUnknownVar` entries during material-library init | optional-var `try`/`catch` lookups (`MicroLife`, `VegetBank`, `TexturesTop`/`TexturesSides` in some material cfgs) | benign — same code+data as legacy. **Exception:** `BigFlora`/`SmallFlora` are mandatory; a missing/typo'd one aborts the rest of the environment parse (empty flora lists *and* lost `VegetBank`/`VegetAtlas`) — fixed in `prime_roots.cfg`, see `docs/DynFlora.md` §1 |
| `Failed to open file './cache/map/....sector'` at first dyn entry | empty local `.sector` cache | benign |

## 4. Runtime config knobs

- `ChunksMemoryCache` — client cfg `uint32` added by the integration (U-C1): ctor default
  `1024U` (≈1 GB), legacy dev value `3072`; read via `READ_INT_FV` in `client_cfg.cpp`.
- `AllowDebugCommands = 1` — needed for the `dyn_*` command set below (legacy client.cfg
  already ships it).
- `StartupHost 127.0.0.1:40916` — the local shard's FE web port (see
  `docs/ShardRuntimeOps.md` web/DB section).
- `PreDataPath = { "user", "patch", "data", "examples" }` (client_default.cfg) bakes
  recursively — a directory inside `data/` is automatically on `CPath` (this is why the
  shaders dir needs no extra registration once copied under `data/`).

## 5. Debug command catalog (`#if !FINAL_VERSION` block, `commands.cpp`; the `dynworld/*.cpp` probe commands register themselves)

19 `NLMISC_COMMAND(dyn_*)` commands in the shared block (added U-C7, all resolve
live); the dynworld-owned files add the vegetable/texture-variation/minimap probes
listed below.

- Terrain/voxel: `dyn_setvoxel`, `dyn_addvoxel`, `dyn_voxelselection` (usage + the
  selection-cube default-off caveat → `docs/VoxelMessageChain.md` §4).
- Mesh/regen: `dyn_regenvoxels`, `dyn_regenmesh`, `dyn_cubicgen`, `dyn_rebuildshaders`.
- Shader debug: `dyn_shaderdebug <n>` — writes the fragment-stage debug selector
  into `landscapeParams.w` (0 = production, 1 flat magenta, 2 unlit textured,
  3 lighting only, 4 fog only, 5 texcoords as color, 6 production color with
  alpha forced 1, 7 triplanar weights as color, 8 object normal as color).
  Applies immediately, no program rebuild. (Mode 9, the texture-variation-index
  view, is reachable through `dyn_variationdebug` below — `dyn_shaderdebug`'s
  0..8 range guard lives in the shared `commands.cpp` which stays out of the
  dynworld footprint.)
- Texture variation: `dyn_texturevariations [<groups> [<cellSize>]]` — inspect/
  tune the mesh texture-variation split (default 32 groups; cell size auto-aligns
  to `TextureDensity` unless a manual lod0-voxel override is supplied, 0 = auto;
  applies to newly generated meshes). `dyn_variationdebug` — toggles fragment mode 9, coloring
  each patch by the bound tile's index inside its material's variation pool:
  two adjacent patches with the SAME color render the SAME texture (fold
  collision / region-seam repeat); dark gray = unbound. `dyn_variationpools` —
  dumps per (material, biome) family the bound pool composition and pick order
  (ground truth behind the mode-9 colors). System reference for the whole
  variation mechanism: `docs/DynLandscapeTextureVariations.md`.
- Position/camera: `dyn_refreshpos`, `dyn_igdist`, `dyn_prefetchextents`.
- Map capture (`dynworld/minimap_capture.cpp`): `dyn_minimap` — top-down
  ortho capture of the resident dyn terrain meshes into **world-anchored
  tiles** (256 m, 512 px = 2 px/m). `state` (default) dumps the store state;
  `capture` captures the tile under the player on the next frame; `png [<file>]`
  / `tga [<file>]` do the same plus write `minimap_capture.png` /
  `minimap_capture.tga` (32-bit, upright; the writer follows the extension) into
  the client working directory; `tile <tx> <ty> [<file>]` captures and dumps a
  specific tile; `montage [<file>]` writes every stored tile as one image
  (`minimap_montage.png`, north up; large areas are downsampled instead of
  truncated) so the accumulated explored map can be inspected without the UI;
  montages are all kept on disk
  — when the name exists the next one is written to the first free
  `minimap_montage_<n>.png`; `reveal <radius>` sets the
  reveal radius in tiles (default 1 → 3×3 around the player); `auto [on|off]`
  toggles the exploration-driven auto capture (on by default); `debounce <ms>`
  sets the minimum delay between auto captures (default 1000 ms); `clear`
  deletes the on-disk store as well.
  Auto captures are triggered by generated/regenerated region meshes (paging,
  voxel edits) and by entering an unexplored tile; each
  `DYNMINI: capture #n (<reason>): tile (tx, ty) …` log line names the trigger
  and the tile. The image uses the production landscape shader (real tiles +
  voxel edits) with a dedicated map pass: fog is neutralized by pushing the fog
  planes out, and the sun/point lights are replaced by a fixed north-west
  hillshade (map flag in the landscape UBO), so the map is independent of the
  time of day and of the player's lamp while the relief stays readable. Each
  captured tile is written to
  `save/minimap/v2/512px_256m/<shardId>/<tx>_<ty>.png` (temporary file +
  replace, encoded on the dyn world worker pool — `CMapDeferredCommandManager`,
  the terrain generation workers — so the frame never waits for libpng) and
  reloaded from there after a restart or an LRU eviction, so the explored map
  persists; the resident budget is 16 textures. `state` also reports
  `writes=`/`pending=` for the pending store writes. The UI viewport is
  documented in `docs/DynMinimap.md`.
- Lod/render switches: `dyn_baselod`, `dyn_maxlod`, `dyn_fardist`, `dyn_useVP`,
  `dyn_usePP`, `dyn_reloadenvconfig`, `dyn_renderoldlandscape`.
- Movement: `dyn_snap` — toggles `g_noSnap` (`entity_cl.cpp`: client PACS ground-snap is
  hard-disabled for dyn worlds via `bool g_noSnap = true;` + early return feeding
  `if (g_noSnap) needSnap = false;`).
- Query: `dyn_floorheight`, `dyn_voxelselection` readouts (`CMaterialLibrary` name +
  density readout of the voxel under cursor).
- Water (`dynworld/dyn_water.cpp`): `dyn_water [state | on | off | toggle |
  offset <m>]` — state dumps the surface instance (level, source stock shape,
  visible), `on`/`off`/`toggle` show/hide it, `offset` moves the **rendered**
  plane only (gameplay water level stays at the shared constant) to compare it
  with the terrain. System reference: `docs/DynWater.md`.
- Reload: `dyn_reloadenvconfig`.
- Flora/micro-life (`dynworld/dyn_landscape_user.cpp`): `dyn_floraparams` —
  dumps every environment's placement parameters and flora lists; `dyn_microlife`
  — dumps every environment's `MicroLifeThreshold` and micro-life ambient FX
  list (system reference: `docs/DynFlora.md` §7).

ShowInfos debug cycle extended by one level (`%6` → `%7` in `debug_client.cpp` +
`interface_v3/action_handler_debug.cpp`); `main_loop.cpp` calls
`displayDebugGeneration()` on level 6 (`main_loop_debug.cpp`). The runnable-stats
`CTasksStats` section was stripped (U-M2 decision) — that debug page has no
thread-stats section.

## 6. Landscape render toggles / Phase-5 render smoke material

- Globals exercised by the upcoming render validation: `g_rebuildShaders`,
  `g_useVP`, `g_usePP`, `g_renderLegacyLandscape` (contrast: new VP/PP path vs legacy
  landscape render).
- `CDynLandscape` shaders (GLSL primary since 2026-11-09): `dyn_landscape_vp.glsl` +
  `dyn_landscape_fp.glsl` — hand-authored, compiled as `glsl300esv`/`glsl300esf`
  (linked) or `glsl330v`/`glsl330f` (SSO) by the `NLDRIVERGL3` driver; per-profile
  `#version` + attribute/varying prefixes live in `dyn_landscape.cpp`
  (`GLSL*Prefix*`), the UBO headers (`NlModel`/`NlCamera`/`NlLightTable` builtins +
  user `NlDynLandscape { vec4 landscapeParams; }`) are spliced by the driver.
  `nelvp`/`arbfp1` assembly (`dyn_landscape.vp1`/`.arbfp1`, frozen) remains the GL1
  fallback pair. Runtime failure on GL3 without the GLSL pair lands on the builtin
  programs with texgen (rendered black pre-migration, note in
  `docs/DYNLANDSCAPE_GLSL_MIGRATION_PLAN.md` §5 Phase 0).
- `dyn_rebuildshaders` → `reloadPrograms()`: single compile attempt, restores the
  previous sources on failure, falls back to builtins on double failure (no retry
  spin). Shaders are re-read from disk each reload.
- The former `.cg` pair (`dyn_landscape_vp.cg` / `dyn_landscape_fp.cg`) was deleted
  (2026-11-09) — it had been authoring-only and stale.
- `CDynLandscape::render()` replaces the **whole** render path including vegetables
  (trailing `bool doVegetables = true` param accepted and unused in the impl).

## 7. Interaction notes

- Contextual cursor: the "VOXEL" context (uim texture `uimGcmExtractRM`) + voxel
  under-cursor selection branch with the `CMaterialLibrary` name + density readout;
  `checkUnderCursor` resets via `CDynContinent::MAP->unselectVoxel()`.
- Click-parameter change (integration U-C6): contextual cursor actions now receive
  `NLMISC::TMouseButton` (left/right/middle) instead of a `bool rightClick` — the middle
  button = carve voxel (below fill: left = fill, middle = carve to `Air`), fill speed
  `g_voxelFillSpeed = 255`.
- Known gaps to watch: `contextSetVoxel` density operations currently write straight to
  `CDynContinent::MAP` without going through the deferred-command path (TODO markers in
  the source, same as legacy).

## 8. Sandbox/runtime environment notes (client)

- Client import set: `libxml2/lua/libcurl/zlib/libssl-1_1/libcrypto-1_1/freetype/
  vorbis/vorbisfile/jpeg62/libpng16` + fresh `nel_drv_*` DLLs from
  `build\bin\Release` — the shipped `redist\ryzom_client_win_x64` bulk copy also carries
  **stale 2022 `nel_drv_*` driver DLLs** whose exported `NL3D_interfaceVersion()` predates
  the current `IDriver::InterfaceVersion` (0x74) → driver-version gate rejects them ⇒
  fresh driver DLLs must be copied in AFTER the redist bulk copy (see
  `pipeline/client_dev/local/README_SANDBOX.md` for the live copy recipe).
- Legacy asset run dir (`ryzom_core_client`): chosen client runtime bed; details in
  `docs/LegacyAssetInventory.md`.
- **Exclude the voxel cache directory from real-time AV scanning.** With Windows
  Defender scanning `pipeline\client_dev\local\cache`, every voxel chunk page-in
  pays an AV filter on `open`: measured 3.89 ms vs 1.15 ms per ~4 KB cache file
  (paging CPU 0.70 → 0.39 core). This is an environment fix, not a code fix;
  numbers and method: `docs/VoxelVolumePaging.md` § 6.8.2. Note the cache lives
  wherever the client runs, so exclude the run dir's `cache\` subtree, not a
  fixed absolute path.
