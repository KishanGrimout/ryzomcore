# DYNWORLD_TEXTURE_VARIATIONS_PLAN — use all material texture variations in the dyn landscape

> **CLOSED 2026-11-22** — validated in the sandbox; the canonical system
> reference is `docs/DynLandscapeTextureVariations.md` (this plan keeps the
> decision history only and carries no other inbound references).

> **Plan doc.** Put the unused `CMaterialTextureDef::m_variations` entries to work in
> the dyn landscape rendering: prefer the 256×256 tiles over the 128×128 ones and
> spread the variants across surfaces deterministically. Decisions, phases,
> acceptance criteria. This plan grew out of the OpenCode session
> *"RyzomCore seasonal texture variations"* (2026-11-21), which died on a provider
> usage limit mid-validation — § 2 records what that session established.
>
> Seasonal note up front (§ 2.3): the user's hypothesis that `m_variations` holds all
> seasons is **refuted** — seasons were already handled before binding. This plan is
> about *resolution/alpha variants* and *per-surface variety*, not about adding
> season support.
>
> Depends on: `docs/DynClientRuntime.md` (dyn landscape client runtime, `dyn_*`
> commands, client sandbox), `docs/LEGACY_DYNWORLD_INTEGRATION.md` (roadmap),
> `docs/TestEnvironmentNotes.md` (validation env), `docs/UnitTesting.md` (test homes).

## 1. Goal & motivation

Material config files (`ryzom/common/data_leveldesign/dynworld/materials/*.cfg`, e.g.
`bark.cfg`) define per-biome texture base names, and each base name has on disk, per
season, several tile variants (`-128-a-01` … `-256-a-10` style). The renderer used
exactly one of them:

```cpp
// dyn_landscape_user.cpp, bindRegionMeshTexture (before this plan):
const CMaterialTextureDef& textDef = textSet->m_textures[0];
uint16 tileID = textDef.m_variations[0];   // always the 128×128 -a-01 tile
```

So per biome it renders only the **first cfg base name** (`m_textures[0]`, order in
the cfg is the knob) and only its **first tile variant** — which, by bank order, is
the low-resolution **128×128** variant. Everything else (12 more variants for
`j-falaisejungle`, the 256px set, the other cfg base names) is unused.

**Ruling during validation:** spreading variants *across meshes* (one variant per
mesh, first attempt) still tiles *inside* every mesh. The goal was therefore
refined: **several variants inside the same mesh**, by carving submeshes into
spatial texture groups (decision D6).

Goal: prefer the 256×256 tiles when the bound bank has any, pick among the
candidates deterministically per surface for visual variety, fix the rebind
accumulation bug in `bindSet`, and validate in the sandbox client.

## 2. State of the code (assessment — established in the OpenCode session of 2026-11-21)

### 2.1 Data layout

| Location | Content |
|---|---|
| `ryzom/common/data_leveldesign/dynworld/materials/*.cfg` | per biome `Env:X` lists of texture base names (`j-falaisejungle`, `f-falaisesn`, …), multiple names per biome |
| `graphics/landscape/_texture_tiles/<eco>[_sp|_su|_au|_wi]/` | source PNGs: one folder per ecosystem per season, each holding all resolution/alpha variants of every base name |
| `pipeline/install/jungle_tiles/` | installed DDS, all four season postfixes present per variant |
| `pipeline/install/jungle_bank/jungle.smallbank` | the main tile bank; base names only, **no** season suffixes |

For `j-falaisejungle` the bank holds 13 tiles: 4× 128px (`-128-a-01..04`) and 9×
256px (`-256-a-01..10`), in that order (128 first ⇒ `m_variations[0]` == 128px).
Verified: `-128-` files are genuinely 128×128 PNGs, `-256-` are 256×256.

### 2.2 Binding mechanism

- `CMaterialTextureSet::bindSet` (`material_definition.cpp`) walks **the current
  tile bank** and pushes every tile whose diffuse relative filename *starts with*
  the cfg base name into `m_variations` (tile indices). The path prefix is already
  stripped by `CTileBank::makeAllPathRelative()` (`TroncFileName`), so the
  `find(baseName) == 0` prefix match works.
- Seasons are applied **before** binding: `CDynContinent::select`
  (`dyn_continent.cpp`) does `loadBankFiles` →
  `postfixTileFilename(CSeasonFileExt::getExtension(Season))` (`_Sp/_Su/_Au/_Wi`)
  → `flushTiles` → `CMaterialLibrary::bindMaterials`. `bindSet` therefore sees
  already-season-postfixed filenames.

### 2.3 Findings (session verdicts)

- **F1 (refutes the user's hypothesis):** `m_variations` does **not** contain all
  seasons. It contains all resolution/alpha variants of one base name *for the
  currently loaded (season-postfixed) bank*. Any pick inside `m_variations` is
  season-safe — it can never cross seasons.
- **F2:** only `m_textures[0].m_variations[0]` was ever used ⇒ the landscape always
  rendered the 128×128 `-a-01` variant of the first cfg base name per biome. The
  bark.cfg Jungle entry order decides which family that is (the user's pre-existing
  cfg swap is exactly that knob).
- **F3 (latent bug):** `bindSet` never cleared `m_variations` before appending, so
  every `flushTiles`/continent re-select (season change, re-enter, `dyn_reloadenv`
  path without re-init) accumulated duplicate indices. Harmless while `[0]` was
  used with a stable bank; wrong once random picking or a changed bank layout is in
  play.
- **F4:** the highest clean way to detect a tile's resolution is
  `CTileBank::getTileXRef` → `TTileType` (`_128x256`/`_256x256`/`undefined`),
  populated by `computeXRef()` (called on bank serial read) — no filename-parsing
  convention needed.
- **F5:** the dyn continent reuses newbieland's bank (`jungle.smallbank`), which is
  a *combined* bank holding jungle + desert + lakes tile families
  (`f-falaisesn`, `y-parois-marines`, `y-racines`, …); prime-roots families
  (`pr-sol-stalagmite`, `pr-parois`) are absent from it and bind nothing —
  pre-existing, informational only.
- **F6:** per-surface seed must not use the sector id alone (`TGenericSectorId` is
  LOD-relative); `CSectorLod::idToWorldPos(lod, sectorId)` gives an LOD-stable
  world origin for aligned sector grids. `bindRegionMeshTexture` had exactly two
  call sites (`generateMesh`, `updateGenerateMeshesCommands`), both with sectorId
  and lod in hand, and is not virtual — signature change is contained.
- **F7 (scope discipline):** `dyn_landscape.cpp`'s `dumpVegetableData` also reported
  `m_variations[0]`; it was updated to report the *rendered* tile instead so the
  debug line can't contradict the renderer.

### 2.4 Provenance — how the *original* game achieves tile variation (investigated 2026-11-21)

Answer to "data level or code?": **data level at runtime; randomness offline, in the
painter tool.** Evidence in this repo:

- Zone format (`nel/include/nel/3d/zone.h`, `CPatchInfo::Tiles`): each terrain patch
  stores a serialised array of `CTileElement`, one per 2×2 m cell
  (`nel/include/nel/3d/tile_element.h`). Each cell bakes the **exact tile-bank index**
  (`Tile[3]`, i.e. which specific 128/256 variant), a **rotation** (2 bits), the
  **256-quadrant UV offset** (which of the four 128-quadrants of a 256×256 tile), and
  sub-noise. The client engine (`nel/src/3d/landscape.cpp`, `patch.cpp`) only reads these
  — **zero randomisation at runtime**.
- The variety was authored offline by the 3dsmax patch-painter plugin, of which
  `nel/tools/3d/zone_painter` (CPaintCore) is a port. Variant selection is
  `CPaintCore::selectTile` (`paint_core.cpp:selectTile`):
  `index = selectCycle ? m_TileCycle++ : rand(); ts->getTile256(index % numTile256)` —
  pure random modulo over the tile set's 256-tile list, optionally narrowed to a bank
  "group" (`m_GroupTile256[tileSet][group-1]`; group 0 = whole set — same concept as our
  per-material `m_variations256`).
- The original does **not** guarantee adjacent cells differ: it is plain `rand() % N`
  with no adjacency constraint. Visual anti-tiling comes from the combinatorics —
  variant index × rotation (4, solved per-neighbor in `paint_ops.cpp`
  `propagateBorder`/corner logic) × case256 quadrant (4 per 256 tile) — plus artists
  painting large patches so repeats are rare and non-aligned. Transition/border logic
  (`CTileSet::TFlagBorder`, `_1111/_1110/…`) additionally constrains choices at patch
  borders to keep terrain edges continuous — a constraint we do not have, since our
  voxel materials are per-face with no transition tiles.

Mapping to this work: we generate voxel meshes client-side with no zone data, so the
painter's offline job becomes runtime code — our `(A·cx + B·cy + C·cz) mod K` slot
lattice + noise-displaced cells play the painter's role, with a stronger adjacency
guarantee than the original ever had.

## 3. Decisions

- **D1 — Seasons stay as they are.** No new season plumbing: the bank postfix pass
  already selects the season before binding. No seasonal behavior change in this
  plan.
- **D2 — Prefer 256×256 tiles.** `bindSet` classifies matching tiles once at bind
  time into `m_variations256` (via `getTileXRef`, F4); picking prefers that subset
  and falls back to `m_variations` when empty. Unknown/untyped tiles are treated as
  non-256 (they stay in the fallback set).
- **D3 — Deterministic per-surface seeding.** Seed =
  hash(`CSectorLod::idToWorldPos(lod, sectorId)` × material × biome), murmur3
  finalizer. World position (not the LOD-relative sector id) so overlapping LODs of
  the same area resolve identically (F6); sharing a variant across the whole
  submesh (one per material/biome per mesh) keeps visuals stable across
  re-extraction. Unbound sets return `0xFFFF` and leave `DiffuseTop/DiffuseSide`
  null, preserving the existing fallback.
  **Superseded by D6** (the user inspected the result: one variant per surface is
  exactly uniform per mesh — the visible tiling stays) — kept as history; the
  seed/format it introduced still lives on under D6.
- **D4 — Fix the accumulation bug** (F3): `bindSet` clears both vectors before
  filling. Covered by a unit test.
- **D5 — Base-name lists untouched.** `resolveVegetDescForGroup` and the cfg
  semantics (several base names per biome, first is used) stay as-is; only the
  variation choice inside `m_textures[0]`'s tile set changes.
- **D6 — Intra-mesh variation split (anti-tiling), ruling after four runtime
  checks (slot half SUPERSEDED by D11 2026-11-22 — the D6 lattice produced
  runtime artifacts, see D11; the cell quantization, the variant-count fold
  concept and the bind half below remain in force).** One variant per (biome,
  material) submesh tiles obviously; a plain
  per-cell random carve then showed *squares of equal texture* with adjacent
  repeats (both sides pick the same variant ~1/K of the time). Final scheme, in
  two halves:
  - **Slot lattice (extraction, `region_mesh.cpp`), final form = v4.** Triangles
    are grouped per world-space quantized cell (4 lod0 voxels = 2 m, default),
    but the sample is displaced by a smooth value-noise before quantizing
    (organic, wavy patch boundaries — no readable grid). This is safe to do
    without geometry work because the vertex program builds UVs from position
    (`TEX0 = localPos * scale`) and the vertex buffer has no UV attribute at
    all — re-texturing triangle groups is seamless. The slot is
    `((A·cx + B·cy + C·cz) mod K)` where `cx/cy/cz` are the cell coords and the
    shear `(A, B, C)` is rolled per 8×8×8-cell region.
    - **Lattice v4 (current)** with the default `K = 16`: the per-region shear is
      a *signed assignment of `{2, 3, 4}` with 4 kept on z*. Any nonempty signed
      subset sum of `{2, 3, 4}` lies in `[-9, 9] \ {0}`, so it is never `0 mod 16`
      (nor was it 0 mod 8 in v3): **all 26 neighbors** of a cell (axis,
      face-diagonal, corner) land in a different slot — no two adjacent cells
      share a variant. Residues, inherent to the skeleton: the exact-zero lattice
      vector `(-3, 2, 0)` (~7 m, diagonal, non-adjacent) recurs for any modulus,
      and `4·C = 16 = 0` repeats the slot 4 cells apart vertically (8 m, cliff
      faces).
    - **v3 (superseded):** same structured shear mod 8 — worked, dropped with the
      K raise below (the doubled variant pool made 8 slots the ceiling).
    - **v2 (superseded, the diagonal-stripe bug):** random independent
      coefficients in `[1, K-1]` with `K = 5`. Verified property: *every* such
      coefficient set admits some neighbor offset `d` with `A·dx + B·dy + C·dz ≡ 0`
      (64/64 sets checked; typically the unit diagonal, e.g. `(+1,+1,0)` when
      `A+B = 5`). The level sets of a linear lattice are planes, so same-slot
      cells lined up into **contiguous diagonal stripes** — plainly visible as
      large diagonal bands of one texture (screenshot 2026-11-21; noisy
      per-triangle staircase edges from the noise displacement made it read as
      "individual triangles, textures don't tile correctly").
    - The lattice modulates the **lod-wise** `groupCount`, never the global
      `s_variationGroups` — with a fixed global K the far-LOD carve (`groupCount
      = 1`) spilled slot indices into the *next family's* submeshes (out of
      bounds for the last family). `s_variationGroupCount` also clamps a tuned
      `0/1` groups value to 1 (the carve loop would otherwise index a zero-sized
      submesh array).
    - **Variant-count fold (carve time):** the slot is folded
      `slot mod variantCount(family)` (memoized per mesh from
      `CMaterialLibrary`, degrading to 1 while nothing is bound). This changes
      nothing about the bound tile (`pickVariation` reduces the seed to the
      candidate list anyway) but merges the overflowing slots of one variant
      into a single submesh, keeping the draw-call count at the variant count
      rather than the slot count. Adjacent cells keep distinct folded slots
      only while `variantCount` divides none of the shear sums: the fold maps
      slots `s` and `s+Δ` to the same tile exactly when `variantCount | Δ`
      (tile = `m_variations[slot mod V]`); with the K=16 shear `{2,3,4}` the
      signed sums are `{±2..±7, ±9}`, so families with `V ∈ {1..7, 9}` (and
      only those — `V = 8`, `V = 10..16` divide none) can show adjacent
      same-texture patches. This is the **fold-collision hole**, confirmed as
      the cause of the user-visible adjacent identical patches (2026-11-22;
      see the debug view below and Phase 1d).
  - **Slot → texture (bind, `dyn_landscape_user.cpp`).** The variation slot is
    recovered from the submesh index (`family*K + slot`); the tile comes from
    `pickVariation(slot)`, i.e. distinct slots map to **distinct** tile variants
    while the family has ≥ K tiles. **Variant pool (2026-11-22): `pickVariation`
    uses ALL the bank's tiles for the material (`m_variations`), 256px and
    128px alike — the 128px variants are distinct images (same detail level,
    verified side by side), not downscaled duplicates — so the pool roughly
    doubles. `m_variations256` remains as a subset list for potential
    high-res-only uses but no longer gates picking. Combining both halves: adjacent
    patches never show the same texture while the family has ≥ 8 or ≥ 10
    variants (see the fold-collision hole above).
  - Far LOD (meshLod ≥ 2) keeps 1 slot per submesh; draw-call cost ≤ K slots
    per (biome, material) family, slots materialized lazily from the extraction.
  - **Honest limit (stated 2026-11-22):** with a finite pool of `V` distinct
    textures per family, zero long-range repetition is impossible (pigeonhole).
    What the scheme guarantees: adjacent patches never repeat (axis *and*
    diagonal), and same-tile reappearances are scattered lattice points ≥ ~7 m
    apart, non-contiguous, with wavy noise-displaced boundaries — no stripes, no
    grids, no adjacency. Making the repeat distance larger than that requires a
    larger `V` (more tiles per material), not more code.
  - `IRegionMesh::initMesh` receives `(decodedMesh, meshLod, worldOrigin)` so the
    extraction can compute world-space cells itself; everything is a pure
    function of world position ⇒ textures are identical at every lod and
    re-extraction.
  - Tunable at runtime: `dyn_texturevariations [<groups> [<cellVoxels>]]`
    (`0` = disable the split); applies to newly generated meshes.
- **D7 — Per-submesh mirror UV variety — REVERTED 2026-11-22 (user verdict:
  the mirror junctions stayed visible wherever two near-identical variant
  tiles met — triangle-shaped sampling seams in the production view; the whole
  mechanism is stripped from shaders and `region_mesh`, see Phase 1c). History
  of what was tried, before the revert:** Second variation channel, inspired by the original's
  paint-time variant × rotation choice (§ 2.4): each submesh gets a 3-bit
  orientation flag (`variationMirrorBits`, CPU-side in `region_mesh.cpp`,
  hashed from its **(family, folded slot)** pair with
  `variationLatticeHash(family, slot, salt) & 7`; the slot is the carve-time
  variant-count-folded index (D6 above), 0 when the slot lattice is off or on
  far lods). The bit flag travels per vertex in the widened
  `Empty` channel (`Float2: x = per-vertex alpha [unchanged], y = encoded
  bits`); the dyn landscape VP forwards it as `texCoord0.w` (previously
  unused — the builtin mega PP and the asm paths only swizzle `.xyz`), and
  the FP mirrors the triplanar texel sample position per axis in a 2 m
  world-aligned lattice (fold mapping `p' = 2·cellMin + cellSize − p`,
  phases verified seamless at every aligned boundary).
  **Why bits = f(slot), not f(cell) — the runtime lesson:** the first
  iteration picked the mirror bits from a position hash *inside the FP*, so
  the mirror state flipped mid-territory on its own 2 m grid and produced
  visible same-image mirrored-against-itself junctions (the user saw "where
  the mirroring happens"). Since a submesh *is* one (family, slot), deriving
  the bits from the slot makes the state constant within a variation patch:
  orientation changes coincide exactly with variant/material changes, where
  the two sides bind different images — every mirror junction is masked and
  the fold-line symmetry disappears (residual cases: ~1/K region-border slot
  coincidences and the pigeonhole reuse below). No integer-bit work in the
  shader at all — necessary for GLSL ES (see the portability lesson below).
  **Why the mask fails in practice (revert reason):** the argument needs the
  two variant tiles to look *different*; within one family — e.g. the desert
  sand tiles — neighboring variants can be near-indistinguishable, and a
  mirrored sampling of a near-identical tile reads as a seam (slope reversal
  + the fold phase). The D6 lattice + doubled pool achieves the anti-tiling
  goal without any sampling transform, so the mirror adds risk without owner.
  Not implemented on purpose: 90°-rotation variety (not wrap-seamless, no
  transition tiles to hide the seams); a UBO knob (driver block layout is
  fixed).
  **Hash portability lesson (runtime-validated):** an intermediate iteration
  implemented the FP-side hash with `precision highp uint;` — the sandbox
  client runs GLSL 300 es (ANGLE), whose fragment stage has no default uint
  precision and whose driver rejects the statement (`error C1151: precision
  specifier with invalid type`, client.log 2026-11-21); the FP failed to
  compile, the terrain fell back to the builtin PP and rendered **black**.
  The final form needs no shader-side hash at all
  (vertex-carried floats). LESSON: no `uint` and no integer precision
  statements in dyn GLSL programs; hash work belongs CPU-side and travels
  as per-vertex float attributes.
- **D8 — 256px-preferred picking (`pickPool`), 128px reuse suspended — decision
  2026-11-22 (user).** 128px tiles spanning the same 1 m world area as 256px
  tiles read blurry next to them; until the resolution story is revisited,
  the pick pool is `m_variations256` when non-empty, else `m_variations`
  (desert/jungle families without any 256 tiles keep working via the
  fallback). Encapsulated as `CMaterialTextureDef::pickPool()`
  (material_definition.h); same-pool invariant extended: pickVariation, the
  carve-time fold count (`variantCountOf`) and the debug-view identity
  (`m_variationIndex`) all read `pickPool()`. Supersedes the "128px are
  distinct textures, pool holds both" rationale of the 2026-11-22 morning
  round (kept as history in Phase 1d).
- **D9 — Texture-grid-aligned variation cells (jitter removed) — 2026-11-22.**
  The fragment stage maps the world-aligned diffuse with a 1 m repeat, so a
  variation cell of 4 voxels (2 m) contained several partial occurrences, and
  the value-noise-jittered, per-triangle-centroid quantization cut those
  occurrences mid-pattern — the "cut" repeats and saw-shaped patch contours
  the user reported. Fix: `s_variationCellVoxels = 2` (1 m cell = exactly one
  full texture occurrence) and raw centroid quantization — `variationJitter`
  deleted; cell borders now coincide with the texture tile grid. Patch
  semantics (the direct answer to "what does each patch of color
  represent?"): **one variation cell = one 1 m × 1 m world-aligned square =
  exactly one full occurrence of the texture bound to its slot.** Same-slot
  cells recur via the D6 lattice (min repeat ~7 m); neighboring 1 m cells
  always differ while the family pool has ≥ 2 entries.
- **D10 — 256 classification by filename token — 2026-11-22.** The runtime
  desert dump showed `pool256=0` although the loaded bed bank
  (`ryzomcore_old/ryzom_core_client/data/desert_bank.bnp::desert.smallbank`)
  contains `f-desert-256-a-01..20.tga` and the bed's `desert_tiles.bnp` has
  all 140 f-desert-256 Sp/Su/Au/Wi dds files. The XRef type of those tiles is
  not `_256x256` in that bank, so `bindSet` left them out of the 256 subset.
  `bindSet` now also classifies by the `-256-` diffuse-name token (XRef type
  kept as the primary signal). Important consequence: **the client loads the
  legacy bed's BNP-packed banks** (`PreDataPath` mounts
  `ryzom_core_client/data`; desert/lacustre have no loose install mount —
  see `pipeline/client_dev/local/README_SANDBOX.md` §PreDataPath), not
  `pipeline/install/*_bank` — that README treats bank provenance authoritatively.
- **D11 — Random 3D torus slot table replaces the D6 lattice — 2026-11-22** (**partially superseded by D12** the same day: the tight-count lattice fallbacks and the on-slopes 3D choice are gone; the W ≥ 12 3D torus survives only for steep triangles).
  With mode-9 debugging enabled (D9's 1 m cells), two new runtime artifacts
  appeared and killed the D6 slot lattice for good; it is fully superseded for
  regular slot counts:
  - **Root causes (mode-9 screenshots 2026-11-22):**
    - *Readable argyle* — a sheared lattice is a linear function of the cell
      coords, so its level structure tiles the ground in a periodic diamond
      motif; the `{±2,±3,±4}` skeleton's exact-zero lattice vector `(-3,2,0)`
      (~7 m) added recurring same-slot diagonal chains. Structured = visible.
    - *Smooth "key lines"* — **user correction, 2026-11-22: these are smooth
      curves following the terrain shape**, i.e. level sets of the height
      field, NOT the ~8 m straight region borders also present. Root cause:
      the lattice's `c·z` term re-phases the whole in-plane arrangement at
      every 1 m z-cell boundary; on any slope those boundaries follow the
      contours — a coherent re-phase line along each crossing. (The same trap
      rules out the tempting "2D torus + `(37,61)·z` coordinate offset"
      variant: it re-phases at z boundaries too.)
  - **New scheme:** a random **32×32×32 3D torus table** `T` per slot count W
    (`W = min(groupCount, variantCount(family))`), solved at first use so
    *every* cell's full 26-neighborhood (axis + face-diagonal + corner,
    wraparound included) holds different slots. Runtime:
    `slot = T[x mod 32][y mod 32][z mod 32]` — a pure function of the cell
    (no regions, no seams across meshes, no lod differences; mod-32 arithmetic
    exact on unsigned overflow for negative coords).
    - Why 3D: a z-cell boundary becomes an ordinary table step with a
      guaranteed different slot — no coherent re-phase, so **contour seam
      lines are not even representable**.
    - Solver: deterministic LCG; seed = the (proper) 2×2×2 block pattern with
      a random palette permutation per 2×2×2 block, then **min-conflicts**
      repair (fewest-conflict candidate value, ties by lowest random key),
      96-pass cap, then a full verify scan. Convergence measured by
      simulation (2026-11-22): W=12 → 55 passes, 14 → 10, 16 → 8, 24 → 2,
      32 → 2 (cap respected; naive bump-relaxation converges only for
      W ≥ 32 and is NOT used). Plain per-cell random hashing was evaluated and
      rejected: it cannot hold the adjacency guarantee (~1/W collisions).
    - **Tight slot counts 2..11:** the solver does not converge there, and
      the exact colorings are forced-periodic anyway (the 2×2×2 8-clique
      pins any W=8 coloring to a period-2 core). Fallbacks, proven by the
      subset-sum argument: the signed-`{2,3,4}` lattice is proper-26 for
      every W except {3,5,9} (its 26 offsets give odd sums `±{1,3,5,9}`,
      never 0 mod W there); {3,5,9} take the best-effort 2×2×2 block
      pattern. These are tuning endpoints, not production paths.
      (**Superseded by D12: no lattice fallback, and W = 8..11 now solve
      on an 18-neighborhood; W ≤ 7 degrades to the cell hash.**)
    - Threading: mesh carving runs on `CMapDeferredCommandManager` worker
      threads → per-W `std::call_once` build, tables immutable afterwards,
      no lock on the hot read path (deliberate leak, destruction-order
      safe; cf. the mutex-contention lessons in
      `docs/VoxelVolumePaging.md`).
    - Cost: one-time solve per W used (~0.1–0.5 s in a carve thread for the
      tightest realistic case W=12; typical pools W ≥ 14 converge in a few
      passes). Memory 32 KB per built table.
    - Slot layout: `initMesh` now computes
      `effGroup[i] = variationSlotOf(cell, W_i)` with
      `W_i = min(groupCount, variantCountOf(mat))` per family — the fixup
      lives in mod-W space, so the adjacency guarantee survives the fold
      exactly (`bindRegionMeshTexture` unchanged: slot < W ≤ V ⇒
      `pickVariation` indexes the pool directly).
  - **Honest limit (unchanged from D6):** finite pool ⇒ zero long-range
    repetition is impossible (pigeonhole). Now with the argyle gone there is
    no readable pattern at all; residuals are the 32 m arrangement period and
    single-tile repeats at non-adjacent cells.
- **D12 — Steepness-gated dual slot fields + structureless hash floor; all lattices retired — 2026-11-22.**
  Two further mode-9 runtime artifacts from the D11 build finished the
  lattice story (both user-confirmed):  - *Contour lines survive the pure 3D torus.* The user's corrected reading of
    the "key lines" (smooth curves following the terrain) was apparent even
    with NO z-dependent structure in the slot function: on a random 3D table,
    the z-domains between 1 m height contours are internally coherent regions,
    and the eye segments them — any z-dependent slot field on sloped terrain
    produces contour-visible domains. Consequence: **flat surfaces must be
    z-free**, period.
  - *Woven period-2/3 checkerboard on cliffs.* The D11 tight-count fallback
    (signed-`{2,3,4}` lattice, proven-proper but linear) renders as a regular
    woven pattern on wall faces; the user's cliff screenshot showed exactly
    the expected y-period-2/z-period-3 mod-6 structure of a small pool
    (W ≈ 6) family. Consequence: **no lattice fallback anywhere** — a
    guaranteed-proper but periodic arrangement loses to a random imperfect
    one for walls (scattered ~1/W same-slot pairs beat a 100%-regular
    pattern).
  - **New scheme (`region_mesh.cpp`):** `initMesh` computes the triangle
    normal from the decoded positions and gates:
    - **Flat triangle** (`|n.z| ≥ 0.7·|n|`, ~45.6°; degenerate normal →
      flat): slot = **z-free 2D torus** `T2D[x mod 64][y mod 64]`,
      8-neighborhood proper (wraparound included) — a single coherent
      mosaic; domain contour lines are **not representable** (no z
      dependence exists to slice into domains).
    - **Steep triangle** (wall faces): slot = **3D torus**
      `T3D[x mod 32][y mod 32][z mod 32]` (vertical anti-banding). Solver
      ladder: full 26-neighborhood for W ≥ 12; for W = 8..11 a fallback
      neighborhood **without the pure corner diagonals (18)** — empirically
      the 26-neighborhood solver stalls below ~12, and the 18-neighborhood
      random-wall case is colorable there (the exact 18-chromatic number is
      ≥ 8, so W ≤ 7 remains impossible for both). Every rung of the ladder
      **verifies before claiming** (full clean rescan), so a false prediction
      about W thresholds degrades gracefully, never incorrectly.
    - **Hash floor:** any solver failure, or W ≤ 7 (pigeonhole: the 2×2×2
      block is an 8-clique — W < 8 admits NO 26-proper coloring):
      `variationCellHash(x, y, z) mod W` — a structureless integer hash, the
      "smiley" pattern: no readable structure, no domains; adjacent same-slot
      probability ~1/W, scattered uniformly. Forbidden zone: W = 8..11 on
      the 18-neighborhood, between ceiling and floor.
    - The regimes meet at cliff lips only, where DiffuseTop ≠ DiffuseSide
      already differs by design — no new seams.
  - **Honest limits (D12 final):** W ≥ 8 steep / W ≥ 8 flat keep the full
    adjacency guarantee up to the neighborhood actually solved (residual:
    corner-diagonals for W = 8..11); W ≤ 7 (rare small pools, cliff walls)
    accept ~1/W scattered adjacent duplicates — unavoidable by pigeonhole;
    table arrangement periods 32 m (3D) / 64 m (2D); non-adjacent single-tile
    repeats always possible.

## 4. Phases

### Phase 0 — Investigation & hypothesis check — **RESULT: done 2026-11-21** (§ 2)

Bank/binary string inspection, resolution measurement of the source PNGs, code-path
tracing. Findings F1–F7.

### Phase 1 — Implementation — **RESULT: done 2026-11-21, in the working tree (uncommitted)**

- `material_definition.h` / `.cpp`: `m_variations256` subset +
  `CMaterialTextureDef::pickVariation(uint32 seed)` (D2), `bindSet` clears before
  filling and classifies by `getTileXRef` type (D4).
- `dyn_landscape_user.h` / `.cpp`: `bindRegionMeshTexture(CRegionMesh*, sectorId,
  lod)` (both call sites updated), anonymous-namespace `dynSurfaceSeed` helper
  (D3, later extended per D6), all three diffuse picks (top, sides) via
  `pickVariation(seed)`.
- `dyn_landscape.cpp`: `dumpVegetableData` reports the rendered tile (F7).

### Phase 1b — Intra-mesh variation split (D6) — **RESULT: done 2026-11-21, three iterations, in the working tree (uncommitted)**

Triggered by the runtime inspection of Phase 1's result (uniform per mesh ⇒ tiling
remains), then a second user inspection (random per-cell picks ⇒ visible equal-texture
squares with adjacent repeats), then a third (mode-9 screenshot ⇒ contiguous
**diagonal same-slot stripes** from the v2 lattice — see D6 v2/v3 above). Final state:

- `region_mesh_interface.h`: `IRegionMesh::initMesh(decodedMesh, meshLod,
  worldOrigin)`.
- `region_mesh.h` / `.cpp`: `s_variationGroups` (default 8, structured
  `{2,3,4}`-mod-8 shear; other values = generic lattice, stripes possible) /
  `s_variationCellVoxels` (default 4) statics; per-triangle world-space cell
  (value-noise-displaced quantization, `variationCellOf`) → slot
  (`variationSlotOf(cell, groupCount)`, per-region sheared lattice, lod-wise
  modulus); variant-count fold (`variantCountOf` memo, folded slot = submesh
  slot); submesh array `env × mat × K`; lod ≥ 2 keeps 1 slot
  (`s_variationGroupCount` clamps tuned 0/1 to 1 — guards the zero-sized-array
  carve and the far-lod slot spill).
- `map_client.cpp`: `extractMesh` passes `meshLod` and the sector world origin down
  to `initMesh`.
- `dyn_landscape_user.cpp`: slot recovered from the submesh index, tile =
  `pickVariation(slot)` (distinct slots → distinct tiles); + `dyn_texturevariations`
  debug command (inspect/set groups & cell size).

### Phase 1c — Per-submesh mirror UV variety (D7) — **RESULT: implemented in three runtime iterations 2026-11-21, REVERTED 2026-11-22 (see D7); the machinery below is stripped**

Iteration 1 (FP position-hash + `precision highp uint`) — rejected at runtime:
ANGLE/C1151 compile failure, black terrain (see D7's portability lesson).
Iteration 2 (FP sin-based position hash) — compiled, but the user saw the
mirroring: bits = f(cell) flip the sampling mid-territory → same-image
mirrored-against-itself junctions. Iteration 3 (final, bits = f(family,
slot) via the vertex data, D7):

- `region_mesh.h` / `.cpp`: `CRegionSubMesh::m_variationMirrorBits` (uint8,
  set per submesh at `bindBuffers` time from family & slot);
  `variationMirrorBits(family, slot, groupCount)` helper;
  `Empty` VB channel widened `Float1` → `Float2` (x = alpha untouched,
  y = encoded bits).
- `dyn_landscape_vp.glsl`: `texCoord0.w = empty.y` (the VP header notes the
  asm contract stays: its TEX0.w is unread there).
- `dyn_landscape_fp.glsl`: the FP mirrors the triplanar sample per axis from
  the decoded bits — no shader-side hash, no `uint`; debug mode 9 paints the
  per-submesh bits.
- `ryzom/client/src/commands.cpp`: `dyn_shaderdebug` mode range 8→9.
- Rebuilt + linked clean (2026-11-21, third build of the channel).
- Not implemented on purpose: 90° rotations per cell (seam math — D7); a UBO
  knob for the cell size (driver block layout is fixed; the constant lattice
  suffices).

### Phase 1d — Variation-index debug view + fold-collision diagnosis — **RESULT: implemented 2026-11-22, runtime confirmation pending**

User report after the v4 + pool-doubling build: identical textures still
appear on adjacent patches, and some textures appear "cut". Root-cause
analysis of the first symptom:

- **Fold-collision hole (the adjacent-identical cause).** The carve folds the
  slot to the family's real variant count (`effGroup = slot % V`), and the
  bind maps the folded slot through `pickVariation` = `m_variations[seed % V]`.
  Net bound tile identity = `slot mod V`, so two adjacent cells whose slots
  differ by exactly `V` render the identical image. With the K=16 structured
  shear `{2,3,4}` the adjacent slot differences are the signed subset sums
  `{±2..±7, ±9}` — so this can only bite families with `V ∈ {1..7, 9}`;
  `V = 8` and `V ≥ 10` are safe. Guaranteed fix (pending, next step): per-family
  shear / fold choice so that no sum is divisible by `V`, or an unfused
  non-modular fold for the odd small `V` (e.g. `V = 9` is already safe with a
  `slot mod 8` coloring that pairs opposite slots — wastes one of the 9 tiles,
  keeps the guarantee). Cross-region seams are a second possible source: the
  shear is per region, so the lattice has no guarantee across region borders.
- **The "cut" textures** (hard texture edges mid-surface) are most likely
  either variant-boundary patches of the same kind, or the triplanar
  floor/side sampler swap on near-vertical normals — both visible in mode 2
  vs mode 9 comparison; confirm at runtime before acting.

New debug instrumentation (all dynworld-owned; `commands.cpp` stays untouched —
`dyn_shaderdebug`'s 0..8 guard is NOT widened, the variation view gets its own
command):

- `CRegionSubMesh::m_variationIndex` (`region_mesh.h`) — 0-based position of
  the bound tile inside the family's pool (image identity; -1 unbound), set in
  `bindRegionMeshTexture` (`dyn_landscape_user.cpp`) by matching the picked
  tileID against `textDef.m_variations`.
- `Empty` VB channel widened back to `Float2` (`region_mesh.cpp::bindBuffers`):
  `.x` = alpha (unchanged), `.y` = variation index (defaults -1, overwritten
  once per generated mesh by a read-modify-write lock in
  `bindRegionMeshTexture`). Same widening the reverted D7 used — proven
  plumbing.
- VP (`dyn_landscape_vp.glsl`): `texCoord0.w = empty.y` (forward only;
  production FP never reads `.w`).
- FP (`dyn_landscape_fp.glsl`): debug mode 9 paints a cos-palette color of
  `floor(texCoord0.w + 0.5)` (16 hues, 22.5° per index; dark gray for unbound).
  **Interpretation: two touching patches with the same color render the exact
  same texture image.**
- Command `dyn_variationdebug` (`dyn_landscape_user.cpp`) — toggles
  `g_shaderDebugMode` between 9 and 0, avoiding the shared `commands.cpp`
  range edit this time.
- Command `dyn_variationpools` (`dyn_landscape_user.cpp`) — dumps, per
  (material, biome) family, each bound texture def's base name, total pool
  size (`m_variations`, the list the debug colors index into), 256-subset
  size, and the full pick order as tile filenames (the `-128-`/`-256-` token
  in each name gives the resolution). Ground truth for the color view.

Built + linked clean (exe, previous LNK1104 lock resolved);
`ryzom_dynworld_material_definition_test` still green (4/4, 2026-11-22).

Runtime round with the debug view (2026-11-22, Desert SawDust spot, mode-9 +
production screenshots of the same spot) — second root cause found and fixed:

- The user saw **only 128px textures**, ~4 distinct images cycling, saw-tooth
  patch contours in the debug view. Cause: `variantCountOf` (the carve-time
  fold memo in `region_mesh.cpp::initMesh`) still counted the **256-only
  subset** (`m_variations256.empty() ? m_variations : m_variations256` — a
  pre-pool-doubling leftover), while `pickVariation` draws from the full
  pool. With a 4-tile 256 subset the fold collapsed every slot to 0..3 and
  `pickVariation(0..3)` returned the first full-pool entries — which bank
  order puts at the 128px positions. So the whole family rendered its 128px
  tiles only, tiling a 4-slot pattern (adjacent collisions at Δ = ±2, ±4, ±6
  guaranteed) and merging same-effGroup cells into single color regions —
  the saw contours in the debug view are that merged-cell geometry plus the
  per-triangle cell granularity.
- **Fix:** the fold memo now counts `def.m_variations` (the exact pool
  `pickVariation` draws from). Same-pool invariant: fold count == pick pool.
- Consequences after the fix: families whose FULL pool has `V = 8` or
  `V ≥ 10` variants are back under the full adjacency guarantee; the debug
  view should now show ~`V` distinct colors per family (128px and 256px
  both appearing) and no saw-toothed same-color merging. A residual fine
  staircase at patch boundaries is the per-triangle cell assignment
  (whole triangles join one cell, so boundaries follow the terrain
  triangulation) — inherent to the carving, only visible as tiny edge
  serrations.
- **Runtime re-check (2026-11-22): the debug view is unchanged** — same color
  layout, no new colors. The 256-subset fold was therefore only part of the
  story: on-disk evidence shows the loaded banks DO contain both resolutions
  (e.g. `jungle.smallbank` holds all 4× `-128-` and 10× `-256-` tile names for
  `j-terrejungle`), so if the runtime pool still effectively holds ~4–6
  128px-only entries, either `bindSet`'s prefix classification
  (`tileFilename.find(m_baseName) == 0`) drops the 256 tiles for some naming
  reason, or the visuals are an un-restarted client / a different family than
  assumed. Added the `dyn_variationpools` dump command (below) to get the
  per-(material, biome) pool ground truth at runtime before touching
  `bindSet` again.
- **`dyn_variationpools` ground truth (2026-11-22, `client.log`):** the command
  only logs `DYNSHADER: mat=...` lines to `client.log` (NeL truncates a log
  line at ~1.1 KB, so long `picks=[...]` lists are cut — read the head of each
  line). Findings:
  - The pools are NOT 128-only: e.g. `Earth/Jungle top[1] base='j-terrejungle'
    pool=124 pool256=20` — `bindSet`'s prefix match works.
  - But the pool is full of **duplicate diffuse bitmaps**: `jungle.smallbank`
    re-declares the same diffuse PNG once per alpha-noise transition variant
    (each a distinct `CTile` with the same diffuse file), and bank order puts
    those duplicates first (`pool=124` = 4 distinct 128px images × many
    alpha-noise/orientation entries, then 10 distinct 256px).
  - Killer interaction: the D6 lattice has `groupCount = 16` slots
    (`region_mesh.cpp s_variationGroups`), and `pickVariation(slot) =
    m_variations[slot % pool]` with `slot ∈ 0..15` — the lattice only ever
    reads the **first 16 pool entries**, which are all duplicates of the 4
    distinct 128px bitmaps. Hence "looks exactly the same": effective variety
    ≈ 4 images per family, no matter the pool size.
- **Fix — pool dedup (2026-11-22):** `CMaterialTextureSet::bindSet`
  (`material_definition.cpp`, dynworld-owned) now keeps **one pool entry per
  distinct diffuse filename** (`std::set<std::string> seenDiffuse`, first/
  lowest bank index wins). `j-terrejungle`: 124 → 14 entries (4×128 + 10×256)
  = `V = 14 ≤ 16`, so every lattice slot reaches a distinct image and the fold
  invariant (fold count == pick pool) still holds via the existing
  `variantCountOf`. New unit test `BindDeduplicatesSharedDiffuseBitmaps`
  simulates the duplicate-128 bank layout; suite green (5/5) 2026-11-22.
- **Side finding (data, left as-is):** `earth.cfg` lists `j-terrauxjungle`
  (missing an `e`; the bank has `j-terreauxjungle`), so Earth's `top[0]`
  matches no tile and binds nothing — same in the legacy data
  (`ryzomcore_old/.../materials/earth.cfg` line 7–8), so it is original-data
  behavior, kept per D5 (base-name lists untouched). Earth's `top[1]`
  (`j-terrejungle`) is bound but unused by the current `m_textures[0]`-only
  binding path. Candidate for a later decision if Earth ground looks untextured.

### Phase 1e — Patch alignment + 256 pool (D8–D10) — **RESULT: done 2026-11-22, in the working tree (uncommitted), runtime validation pending**

User verdict on the pool-dedup build (desert screenshot, SawDust): saw-shaped
patch contours cutting the 1 m texture pattern mid-occurrence; ~6 cut
occurrences inside one color patch; 128px tiles blurry next to 256px ones.
Diagnosis + fixes (all implemented this phase):

- Cut occurrences & saw contours → **D9** (cell = 1 m, jitter removed,
  `region_mesh.cpp`).
- Blurry 128px → **D8** (pickPool 256-preferred, `material_definition.*`,
  `region_mesh.cpp` fold, `dyn_landscape_user.cpp` debug identity).
- Desert 256 tiles missing from the pool despite being in the loaded bank →
  **D10** (name-token classification fallback in `bindSet`).
- Unit tests updated to the 256-preferred semantics + new
  `BindClassifies256ByNameTokenWithoutXRef`; suite green (6/6) 2026-11-22;
  client relink clean.

Residual known repeats (honest limits, see D6): the (-3,2,0) exact-zero
lattice vector (~7 m diagonal) and 4·C≡0 mod 16 (~8 m vertical) still recur;
pigeonhole collisions when a family's pool < 16. (Superseded 2026-11-22 by
Phase 1f: the whole lattice was replaced — see below.)

### Phase 1f — Random 3D torus slot table (D11) — **RESULT: implemented + built 2026-11-22, in the working tree (uncommitted), runtime validation pending**

User verdict on the Phase 1e build (mode-9 desert screenshots): readable
argyle pattern + "key lines" that are **smooth curves following the terrain**.
Diagnosis and replacement per **D11**: D6 lattice deleted (its
`variationLatticeHash`, the 8×8×8 regions, and the `_region`-shear all removed
from `region_mesh.cpp`); slot = solved 32×32×32 torus for W ≥ 12, proven
lattice/2×2×2 fallbacks below. `initMesh` folds per family in mod-W space;
only `region_mesh.cpp` touched.

State: builds clean (Release, client + test targets, 2026-11-22); unit suite
green (6/6 — the material-definition tests are untouched by this change);
**runtime visual validation pending**. Retest protocol: restart the client
(meshes carve at load; mode 9 via `dyn_variationdebug`) → expect: a random
mosaic of pool colors, no argyle motifs, no 8 m region lines, no
contour-following seams (slopes), adjacent 1 m cells always different while
the family pool ≥ 12; residual: 32 m arrangement period, non-adjacent repeats.

*(Runtime result: contours REMAINED on slopes and cliffs showed a woven
checkerboard — see D12; superseded by Phase 1g the same day.)*

### Phase 1g — Steepness-gated dual torus fields + hash floor (D12) — **RESULT: implemented, built and runtime-validated 2026-11-22 (uncommitted at closure)**

User verdict on the Phase 1f build (mode-9): contour lines still wander over
hills/valleys even on the pure random 3D torus, and cliff walls show a woven
period-2/3 checkerboard (small-pool family, W ≈ 6, on the retired lattice
fallback — see D12 for both root causes). Implementation (only
`region_mesh.cpp` touched):

- `latticeVariationSlot` / `blockVariationSlot` deleted (lattices fully
  retired); `variationCellHash` added (structureless integer hash floor).
- `buildVariationTorusTable3D`: solver ladder 26-neighborhood (W ≥ 12) →
  18-neighborhood (W = 8..11), 2 attempts each, ~15% random-walk escape, then
  a full verify scan per attempt; `buildVariationTorusTable2D` new
  (64×64, 8-neighborhood, same seed/solver/verify scheme, W ≥ 8).
- `variationSlotOf(cell, W, steepSurface)`: steep → 3D table, flat → 2D
  table, failure / W ≤ 7 → cell hash. Per-W `std::call_once` accessors
  unchanged (threading per D11/D12).
- `initMesh`: per-triangle normal from decoded positions,
  `steepSurface = |n.z| < 0.7·|n|` (~45.6°; degenerate normal → flat), passed
  as the third `variationSlotOf` argument.

State: builds clean (Release, client + test, 2026-11-22); unit suite green
(6/6). Retest protocol: restart the client (meshes carve at load; mode 9 via
`dyn_variationdebug`) → expect:

- Slopes/flat ground (both screenshots' checkerboard floor): uniform random
  mosaic, **no contour curves, no domain boundaries** — `dyn_variationdebug`
  mode 9 should show no coherent colored regions anywhere on walkable
  terrain.
- Cliff walls: random per-cell colors (no woven checkerboard); small-pool
  families (W < 8, check `dyn_variationpools`) may show scattered ~1/W
  same-color adjacent pairs — accepted floor (pigeonhole).
- Residuals: 32 m / 64 m arrangement periods, non-adjacent repeats.

### Phase 2 — Unit tests — **RESULT: done 2026-11-21**

`ryzom/tools/server/test_modules/game_share_test/test_dynworld_material_definition.cpp`
(+ `CMakeLists.txt` registration as `ryzom_dynworld_material_definition_test`,
linked `NeL::misc`, `Ryzom::gameshare`, `NeL::3d`), 4 tests:

- `BindSplitsVariationsByResolution` — bank built with 1×128 + 2×256 + 1
  non-matching tile; `m_variations`/`m_variations256` sizes and 256-only picks.
- `RebindDoesNotAccumulateVariations` — second `bindMaterials` call keeps sizes
  (D4 regression).
- `FallsBackTo128WhenNo256Variant` — 128-only base name returns 128 tiles.
- `UnboundVariationIsInvalid` — empty set ⇒ `0xFFFF`.
- `BindDeduplicatesSharedDiffuseBitmaps` (2026-11-22) — duplicate-128 bank
  layout produces a unique-image pool (see Phase 1d, pool dedup fix).

A synthetic `CTileBank` is built in-test (`addTileSet`/`addTile128`/`addTile256`/
`setTile*`/`computeXRef`), no asset files needed. Suite green (5/5) 2026-11-22
(4/4 on 2026-11-21) including the `static NLMISC::CApplicationContext`
follow-up edit (silences the NeL-context warning raised by
`CTile::setFileName`).

### Phase 3 — Build validation — **RESULT: done 2026-11-21**

- `ryzom_dynworld_material_definition_test` rebuilt and green (4/4) — first run of
  the OpenCode session's suite, including its pending app-context edit.
- Client: the OpenCode session died mid-build (provider limit); the first relink
  hit `LNK1104` (exe locked by the running sandbox client); after the D6 second
  iteration, `ryzom_client_dev_r.exe` compiled and linked clean; relinked again
  clean after the lattice v3 + variant-count-fold changes (same day).

### Phase 4 — Runtime visual validation — **RESULT: done 2026-11-22** (desert/jungle spots, mode-9 + production views)

Validation rounds across phases 1–1g (mode-9 debug view + `dyn_variationpools`
ground truth + production screenshots), each producing a root-cause fix —
final state:

- Floor (all walkable terrain): uniform random mosaic, no contour curves,
  no domain boundaries, no readable patterns (user: "floor is good").
- Cliff walls: random per-cell colors, no woven checkerboard; the small-pool
  (W < 8) hash floor may leave scattered same-color adjacent pairs —
  **accepted by the user** with the caveat that wall field seams remain
  visible there ("production result is good anyway").
- The checklists drafted earlier in this section for the lattice schemes are
  obsolete (superseded by D12); the standing expectations live in
  `docs/DynLandscapeTextureVariations.md` § 3.

### Phase 5 — Docs & roadmap bookkeeping — **RESULT: done 2026-11-22**

- System knowledge consolidated into `docs/DynLandscapeTextureVariations.md`
  (created; added to the AGENTS.md ToC) — binding path, slot fields,
  guarantees/limits, artifact gallery, standing laws, debug commands.
- Plan/decision scaffolding (D-numbers, plan-path references) stripped from
  code comments; the plan carries no inbound references elsewhere.
- Roadmap: no port-status entry needed (this system is new work, not a port;
  integration-level state unchanged).

## 5. Acceptance criteria

- `ryzom_dynworld_material_definition_test` green (4 tests, re-updated for the
  all-tiles pool 2026-11-22); full dynworld exe set still green per
  `docs/UnitTesting.md`.
- Client builds and links Release; no warnings introduced in the touched files.
- In the sandbox: rendering uses the material's full tile pool for at least the
  Jungle and Desert families, in all four seasons, with **several variants inside
  one sector mesh**, **no two adjacent patches of the same texture** (where the
  family has `V = 8` or `V ≥ 10` tiles — 256px and 128px both count; smaller/
  `V = 9` families remain exposed to the fold-collision hole until the
  per-family fold fix lands; `dyn_variationdebug` verifies by color), organic
  patch boundaries, and no unbound-texture regressions (previously textureless
  surfaces stay textureless, nothing new goes missing).
- `dyn_texturevariations 0` restores the uniform-per-mesh behavior; restoring to 16
  re-enables the split on newly generated meshes.
- **No sampling seams anywhere** (the D7 revert's criterion): no triangle-shaped
  displacement, no mirror lines, identical behavior across LODs (pure function of
  world position). Accepted deviation (user, 2026-11-22): wall-field seams on
  small-pool (W < 8) cliff families where the hash floor applies.
- `bindSet` re-entry (two continent selects in one session) leaves vector sizes
  unchanged.

## 6. Risk register / open items

| Risk | Mitigation |
|---|---|
| 256px variant UV-mapping changes visual scale on submeshes tuned against 128px | Ph4 visual check; `dyn_texturevariations 0` reverts to one uniform variant |
| `getTileXRef` type undefined for tiles no tileset owns | Such tiles never reach `m_variations256` and stay in the fallback (D2); unit-covered |
| Patch pattern/variant flips across LOD transitions | Slotting is a pure function of world position (world-origin passed to `initMesh`), cells lod-aligned by construction; lod 2 unsplit; re-check in Ph4 |
| K slots > family variant count (pigeonhole: some slots reuse a tile) | Only families with few variants affected — data limit, not code; raise the family's variant count in the pipeline or lower `s_variationGroups` |
| Fold-collision hole: adjacent cells whose slots differ by exactly `V` fold to the same tile (`tile = slot mod V`) — bites `V ∈ {1..7, 9}` only with the `{2,3,4}` shear (sums `{±2..±7, ±9}`); observed at runtime 2026-11-22 | Diagnose via `dyn_variationdebug` (same color = same image); planned fix: per-family shear/fold choice (e.g. `V = 9` safe with a `slot mod 8` coloring); `V = 8` / `V ≥ 10` already guaranteed |
| Region-border adjacent pairs can share a slot (~1/K of border pairs) | Rare + scattered; acceptable; a larger region (the `>> 3` constant in `variationSlotOf`) trades border frequency vs pattern repetition |
| Diagonal (corner-touching) neighbors unconstrained | Corner contact is barely visible in the noise-displaced layout; revisit only if Ph4 shows it |
| Mirror variety (D7): mirror junctions visible between near-identical variant tiles (triangle-shaped sampling seams — the actual runtime outcome) | **REVERTED 2026-11-22**: the whole mirror mechanism stripped; the anti-tiling goal rests on the D6 lattice + doubled tile pool alone |
| Linear slot lattice aligns same-slot cells into visible diagonal stripes (v2 runtime finding) | Solved by the structured shear (signed `{2,3,4}`: all 26 touching neighbors differ for any modulus ≥ 10); generic lattice for non-default group counts keeps the flaw — documented, tuning-only |
| Families with fewer variants than slots show one image split across slots | Solved by the carve-time variant-count fold (overflowing slots merge into one submesh) — with the fold-collision exception above |
| GLSL ES (ANGLE) rejects `uint` precision statements in PP (C1151 → black terrain) | Standing law from the D7 iterations: no `uint` / integer precision statements in dyn GLSL programs; hash work belongs CPU-side |
| Dynamic-path is GLSL-only — GL1/asm fallback path stays unvaried | Accepted: the GLSL migration is the primary path (see `DYNLANDSCAPE_GLSL_MIGRATION_PLAN.md`); asm fallbacks keep stock behavior |
| Up to 16 submeshes per (biome, material) pair on lod 0/1 meshes (K=16) | Slots materialize lazily and fold to the family's variant count; lod 2 unsplit; reduce `s_variationGroups` via `dyn_texturevariations` if profiling demands |
| bark.cfg working-tree swap is a *user experiment*, not this plan's change | Left in place; documented below (§ 7) |

## 7. Pre-existing working-tree edits *not* from this work (context)

These were already modified before the OpenCode session and are unrelated:

- `ryzom/common/data_leveldesign/dynworld/materials/bark.cfg` — Jungle entry order
  swapped (user experiment with the `m_textures[0]` knob, F2).
- `nel/src/3d/landscape_user.cpp` — `setLightScale`/`getLightScale` re-routed to
  `_Landscape->getLandscape()` (stock NeL edit; per the dynworld footprint
  discipline it needs its own justification if kept — follow up on `setLightScale`
  in the roadmap).

## 8. Files touched (planned / current state)

| File | Change | Status |
|---|---|---|
| `ryzom/common/src/game_share/dynworld/material_definition.h` | `m_variations` (all tiles) + `m_variations256` (unused for picking), `pickVariation()` | in tree |
| `ryzom/common/src/game_share/dynworld/material_definition.cpp` | `bindSet` clear + classification, `pickVariation` impl (pool = all tiles, 256 & 128) | in tree |
| `ryzom/common/src/game_share/dynworld/region_mesh_interface.h` | `initMesh` gains `meshLod` + `worldOrigin` | in tree |
| `ryzom/client/src/dynworld/region_mesh.h/.cpp` | noise-displaced world cells, per-region sheared slot lattice (v4: structured `{2,3,4}`-mod-16 signed shear, lod-wise modulus, `s_variationGroups` default 16), variant-count slot fold (`variantCountOf`, counts the **full** pool — same-pool invariant), `s_variationCellVoxels` statics; `Empty` VB channel Float2 (`.x` alpha, `.y` variation-index debug staging per the D7 precedent) | in tree |
| `ryzom/client/src/dynworld/map_client.cpp` | `extractMesh` passes `meshLod` + world origin to `initMesh` | in tree |
| `ryzom/client/src/dynworld/dyn_landscape_user.h/.cpp` | slot-indexed texture binding (bindRegionMeshTexture also stages the bound-variant index into the VB for the debug view); `dyn_texturevariations`, `dyn_variationdebug`, `dyn_variationpools` commands | in tree |
| `ryzom/client/src/dynworld/dyn_landscape.cpp` | debug dump reports rendered tile | in tree |
| `ryzom/client/data/shaders/dyn_landscape_fp.glsl` | production path samples `texCoord0.xyz` (plain lattice UV); debug mode 9 = variation index as color (D7 mirror transform **removed**) | in tree |
| `ryzom/client/data/shaders/dyn_landscape_vp.glsl` | emits `texCoord0 = vec4(position · scale, empty.y)` (debug forward only; production reads xyz); D7 mirror-bit forwarding **removed** | in tree |
| `ryzom/tools/server/test_modules/game_share_test/test_dynworld_material_definition.cpp` | new suite (4 tests) | in tree (untracked) |
| `ryzom/tools/server/test_modules/game_share_test/CMakeLists.txt` | test target registration | in tree |
