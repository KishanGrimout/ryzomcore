# AGENTS.md — working rules for AI agents / contributors

## Documentation location and layout

All project-specific documentation produced or maintained during this integration work
lives in the **`docs/` folder at this repo root**. Keep it the single source of truth.

Two kinds of docs, kept strictly separate:

- **System/reference docs** — one per independent system discovered or worked on. Named
  `CamelCase.md` (NOT all-caps), e.g. `docs/VoxelTerrainCollision.md`.
  **All findings about how a system behaves, its invariants, root causes, error codes,
  runtime lessons and instrumentation registries go INTO the system's doc**, not into a
  chat history and not into the roadmap. If no doc exists for a newly-discovered system,
  create one (CamelCase) and add it to the table of contents below.
- **Plan docs** — named with `_PLAN` suffix or clearly marked as investigations/handoffs
  (e.g. `docs/PLAYER_WALL_CLIFF_COLLISION_PLAN.md`). A plan holds decisions, phases,
  acceptance criteria and progress — it must **link to the system docs it depends on**
  instead of duplicating their content ("decisions vs knowledge" separation).

`docs/LEGACY_DYNWORLD_INTEGRATION.md` is the **integration roadmap**: port status, unit
checklists, integration-level decisions and phase validation history. It is *not* the
place to dump system findings.

Session protocol:

- Read the table of contents below, then the system docs relevant to your task, then the
  roadmap if the task touches port status / integration phases.
- Append findings to the relevant **system doc** (or plan, for plan progress); create a
  new system doc for a new domain; update the roadmap only for integration-level state.

Rules:

- Plans and issues are scaffolding, not knowledge. When the work a plan or issue
  covers is **finalized** (merged and validated, findings consolidated into the
  system doc and the roadmap), strip every reference to it from the rest of the
  tree: plan-doc links and `§` references into them, phase tags (`P0`–`P5`,
  `B0`–`B6`, …) and issue numbers/titles — in code comments, log/command
  strings, test comments, system docs and the roadmap. The finalized plan doc
  itself stays where it is (it records decisions and history) but must carry no
  inbound references; the owning **system doc** is the canonical reference.
- New docs, checklists and notes of project-wide relevance → create them under `docs/`.
- Upstream `README.md` (Ryzom Core project readme) stays at the repo root untouched.
- Deployment-local READMEs that travel with the artifacts they describe
  (e.g. `pipeline/client_dev/local/README_SANDBOX.md`) may stay next to those
  artifacts, but link to them from `docs/` when they document integration-wide state.
- When moving docs, use `git mv` so the history stays connected.

## Documentation index (ToC)

System/reference docs (CamelCase):

| Doc | Topic |
|---|---|
| `docs/VoxelTerrainCollision.md` | dynworld voxel terrain collision & movement (CMapBase helpers, `CDynGlobalRetriever::testCylinderMove`/`doMove`, ground-height invariants, MVDBG/MVNAN instrumentation, phantom-block findings) |
| `docs/VoxelMessageChain.md` | `DYN_WORLD:SET_VOXEL` client→FE→MS→EGS→GPMS message chain, msg.xml rules (single-child-branch trap), `sendMessageViaMirror` silent drop paths, client voxel commands |
| `docs/ShardRuntimeOps.md` | local shard runtime ops: 16-service roster/start-stop scripts, AES port 46997 law, NeL mirror no-reconnect law, XAMPP web/DB, 4010 login lifecycle, shard-side instrumentation registry |
| `docs/DynClientRuntime.md` | client dynworld init & runtime: session routing, `PreDataPath` needs, material library/shader failure modes, `dyn_*` debug command catalog, render toggles |
| `docs/TestEnvironmentNotes.md` | test runner & validation environment: `0xC0000135` ctest DLL quirk, direct-exe convention, Release-validation config, debugging process rules |
| `docs/UnitTesting.md` | how to add and run unit tests: the two test homes (NeL `ut_*`, ryzom `test_modules`), `add_test_executable` checklist, build/run commands, pitfalls |
| `docs/LegacyAssetInventory.md` | survey of the legacy tree `D:\Programmation\ryzomcore_old` (client run dir, data repos, Mercurial access recipe, external ANL/PolyVox checkouts) |
| `docs/DynMicroVegetation.md` | client-side microvegetation on soft soil (stock NeL vegetable system reuse, placement engine, block/band lifecycle, commit budgets, debug command catalog) |
| `docs/DynLandscapeTextureVariations.md` | dyn landscape texture variations (full-pool binding + 256 preference, 1 m variation cells, steepness-gated 2D/3D torus slot tables with hash floor, guarantees & limits, artifact gallery, debug commands) |
| `docs/VoxelVolumePaging.md` | voxel volume & chunk paging (PolyVox PagedVolume integration, lock inventory on read/write/pageIn paths, paging pipeline, contention chains) |
| `docs/DynMinimap.md` | in-game minimap (ortho top-down tile capture pipeline, world-anchored persistent tile store, freshness/composite rules, stock MAP window integration, user landmarks, `dyn_minimap` debug commands; fog-of-war border deferred to issue #24) |
| `docs/DynWater.md` | dynworld water: single water plane (`dyn_water_defs.h`), water voxel fill, Liquid-safe terrain extraction, stock `CWaterShape` ocean surface (`CDynWater`), swim query `isWaterPosition`, `dyn_water` debug command |
| `docs/DynShadows.md` | dynworld dynamic shadows: stock shadow-map receiver overlay on dyn terrain (design, clip-plane convention, suppression guards), bounded flora caster selector, stock MultiLOD casting limitation, validated runtime results, open blob artifact |
| `docs/DynFlora.md` | environment flora lists (`BigFlora`/`SmallFlora`/`WaterFlora`) → `Voxel::Object` sheet id → plant sheet → shape/texture asset chain, mandatory-var parse trap, failure signatures, shipped-id asset audit, PACS plant collision + missing-prim fallback (issue #27) |
| `docs/DynVoxelSectorData.md` | dynworld voxel sector data: coordinate systems, sector id packing, `cache/map/<pack_id>.sector` chunk cache format, Morton ordering, voxel bit layout, `docs/scripts/read_sector.py` reader |

Plan/handoff docs:

| Doc | Topic |
|---|---|
| `docs/LEGACY_DYNWORLD_INTEGRATION.md` | the legacy-dynworld integration roadmap (audit conclusions, port status, unit checklists, phase validation) |
| `docs/PLAYER_WALL_CLIFF_COLLISION_PLAN.md` | GitHub issue #2 — player blocking on walls/cliffs (phases B0–B6, acceptance criteria) |
| `docs/SET_VOXEL_ROUND_TRIP_VALIDATION.md` | GitHub issue #6 — paused SET_VOXEL round-trip investigation (suspects, resume protocol, instrumentation inventory) |
| `docs/DYNLANDSCAPE_GLSL_MIGRATION_PLAN.md` | dyn landscape shaders vp1/arbfp1 assembly → hand-authored GLSL via the GL3 driver (assessment, phases 0–5) |
| `docs/DYNWORLD_TEXTURE_VARIATIONS_PLAN.md` | dyn landscape material texture variations — prefer 256×256 tiles, intra-mesh texture-group split (anti-tiling), `bindSet` rebind fix (**closed 2026-11-22**; knowledge in `docs/DynLandscapeTextureVariations.md`) |
| `docs/DYNWORLD_LANDSCAPE_TRANSITIONS_PLAN.md` | GitHub issue #16 — transition textures (48 alpha-masked transition tiles per tileset) and displacement maps for the dyn landscape material blend (bank investigation, decisions D1–D5, phases P0–P4) |
| `docs/DYNWORLD_LANDSCAPE_DIFFUSE_PLAN.md` | resolution-aware diffuse world-space repeat — re-enable 128px variation tiles at matched pixel density (configurable `TextureDensity` px/m knob + per-submesh repeat factor; implement before the transitions plan) |
| `docs/DYNWORLD_MICROVEGETATION_PLAN.md` | GitHub issue #7 — reuse the stock NeL microvegetation system, planted client-side from extracted meshes on soft soil (audit, decisions D1–D4, phases P0–P5) |
| `docs/DYNWORLD_MICROVEG_RULES_PLAN.md` | unified cfg-driven microvegetation rules — one per-biome `Veget` list replacing the three category whitelists; uniform height range relative to the water plane + density multiplier (slope control returned to the stock desc angle modulation 2026-12-29; `IntersectWater` emulated for water-plane-straddling buckets) (decisions D1–D8, phases P0–P4, acceptance criteria) |
| `docs/VOXEL_PAGING_CONTENTION_PLAN.md` | voxel paging mutex contention — instrument, profile, optimize (decisions D1–D5, phases P0–P5; **closed 2026-11-20**, P4 async paging out of scope, markers kept; knowledge in `docs/VoxelVolumePaging.md`) |
| `docs/DYNWORLD_MINIMAP_PLAN.md` | in-game minimap — ortho top-down render of the dyn terrain meshes into world-anchored tiles, north-up rectangular UI, dirty-driven debounced capture (**closed 2026-12-06**; knowledge in `docs/DynMinimap.md`) |
| `docs/DYNMINIMAP_UI_INTEGRATION_PLAN.md` | dyn minimap into the stock MAP window — sibling overlay + DB-node session gating, `dynmap_*` button dispatchers with stock fallback, dynworld-owned user landmarks (**closed 2026-12-10**; knowledge in `docs/DynMinimap.md`; fog-of-war border deferred to issue #24) |
| `docs/DYNWORLD_WATER_PLAN.md` | water voxels at/below the water level + a separate stock `CWaterShape` surface (step 1 world ocean, step 2 generated water-surface mesh; decisions D1–D6, phases P0–P6, acceptance criteria) |
| `docs/DYNWORLD_UNDERWATER_FLORA_PLAN.md` | no big flora under the water plane, `WaterFlora` environments excepted (decisions D1–D6, phases P0–P4, acceptance criteria; **closed 2026-12-13**; knowledge in `docs/DynWater.md`, asset audit in `docs/DynFlora.md`) |
| `docs/DYNWORLD_FLORA_PARAMS_PLAN.md` | data-driven flora placement from the legacy `.flora` sheet semantics — weighted species pick, per-biome density, client-side scale/rotation (issue #9), micro-life ambient FX, optional size-aware placement, water-flora surface/bed mode + depth gate on the shared water level, flora list widening from `.flora` plant references (decisions D1–D9, phases P0–P7, acceptance criteria) |
| `docs/DYNWORLD_LANDSCAPE_TRANSITIONS_PLAN.md` | bank-owned landscape transition alpha sets, world-space mask modulation, season-aware resolution, and later displacement maps (GitHub issue #16) |
| `docs/DYNWORLD_SHADOWS_PLAN.md` | dynamic stock shadow maps projected onto dyn terrain — **v1 closed 2026-12-18** (receiver + bounded CMesh flora casters; knowledge in `docs/DynShadows.md`); v2 active plan: dyn-owned MultiLOD flora casters (§8) |
| `docs/DYNWORLD_FLORA_PACS_COLLISION_PLAN.md` | GitHub issue #27 — replace the Voxel::Object blanket-solid plant collision with PACS collision of the plant's real `.pacs_prim` shape + voxel-centric destruction access (decisions D1–D9, phases P0–P5, acceptance criteria; client side P1–P3 implemented, P4 server parity deferred 2026-12-19) |

Deployment-local (stay where they are, linked from here):

- `pipeline/shard_dev/README_SHARD_OPS.md` — manual shard bring-up kit.
- `pipeline/client_dev/local/README_SANDBOX.md` — client sandbox setup.

## Shard research/debugging conventions (summary — details in the system docs)

- Deployed shard: `pipeline/shard_dev/*`, client sandbox: `pipeline/client_dev/local`.
- Runtime error codes shown by the client login UI are defined in the web-shard PHP
  layer (`code/web/.../login_translations.php`), NOT in C++ source — grep `code/web`
  for them; meanings are recorded in `docs/ShardRuntimeOps.md` (e.g. 4010).
- Kept-by-design instrumentation is cataloged per system doc (strip only after the
  relevant validation completes, then rebuild + redeploy):
  - shard side (`LOOP_SNAIL`, `MS_SNAIL`, cbTick gap alarm, FE/MS chain traces):
    `docs/ShardRuntimeOps.md` § 8;
  - collision side (`MVNAN`, `MVDBG2/3/4`): `docs/VoxelTerrainCollision.md` § 5.
- msg.xml: never leave a message branch with a single child (see
  `docs/VoxelMessageChain.md` § 2).

## Work methodology

New tasks and features should be done into a branch of dev/dyn, which is the "main" branch for dynworld development.

### Tool scripts

One-off analysis/harvest/generation scripts (log extractors, packed-sheets
parsers, cfg generators...) are part of the work. `pipeline/*` is OUTSIDE the
git repo (repo root is `code/`), so scripts living there
(e.g. `pipeline/client_dev/flora_widening/`) are deployment-local and cannot
be committed — which means anything produced ONLY by such a script is lost on
a checkout reset. Therefore: whenever a script's output matters to a plan or
system doc (candidate lists, ids, weights, dump conclusions), record those
results **verbatim in the doc or in the committed data files themselves**
(e.g. the env cfgs carry the full MicroLife id lists), and name the script in
the doc so it can be re-created. Never leave a result in an untracked script
output only.

### Dynworld footprint discipline

Dynworld changes must live in dynworld-owned files (`ryzom/client/src/dynworld/*`,
`ryzom/common/src/game_share/dynworld/*`, dynworld test modules, `docs/`). Shared/stock
engine code (`nel/*`, non-dynworld `ryzom/*`) may only be modified when no dynworld-side
extension point exists. Before editing a shared file, look for one:

- a virtual with a stock-safe default no-op (overridden ONLY by a dynworld child class),
- a new pure-dynworld child class instead of editing a stock class,
- a wrapper/dispatcher in dynworld code (or a dynworld-owned pointer) that absorbs the
  call so shared dispatchers stay untouched.

Any residual change in a shared file must be minimal, justified in the relevant plan or
system doc, and marked strippable with the phase/validation that gates its removal.

### Log parsing

Client and shard logs can be very big. Don't read them directly. Instead, create scripts to extract the information and conclusions you need from the logs in order to save tokens.
