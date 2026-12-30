# DynLandscapeTextureVariations

Texture-variation system of the dyn landscape: it binds the full variant pool of
each (material, biome) tile family instead of a single tile, and spreads the
variants across terrain triangles deterministically so the world-aligned
texture grid does not read as tiling. The world-space repeat is
resolution-aware since 2026-12-29 (`docs/DYNWORLD_LANDSCAPE_DIFFUSE_PLAN.md`):
both 128px and 256px tiles render at the configured pixel density, and 128px
picks bind a composed 2x2 atlas of the four 128px variants so one 1 m patch
shows all four instead of repeating a single 128px tile 4x. Finalized
2026-11-22; the decision history lives in
`docs/DYNWORLD_TEXTURE_VARIATIONS_PLAN.md` (closed; this doc is the canonical
reference).

## 1. Data & binding path

- Material configs `ryzom/common/data_leveldesign/dynworld/materials/*.cfg`
  list texture base names per biome (first entry is used: `m_textures[0]`;
  the Jungle entry order in `bark.cfg` is the knob for which family renders).
- Seasons are applied **before** binding: `CDynContinent::select` post-fixes
  the bank filenames (`_Sp/_Su/_Au/_Wi`) and flushes tiles, so `bindSet` sees
  season-postfixed names — every pick inside a bound pool is season-safe and
  cannot cross seasons.
- `CMaterialTextureSet::bindSet` (`ryzom/common/src/game_share/dynworld/material_definition.cpp`):
  - clears both pools first (the rebind-accumulation bug fix),
  - pushes every bank tile whose diffuse filename starts with the base name
    into `m_variations`, **with a name-boundary check**: the base name must
    extend to the next `-` (or the end of the filename), so `f-desert` does
    not match `f-desertalternatif` (nested base names in the desert bank).
  - keeps **one pool entry per distinct diffuse bitmap** (bank re-declares the
    same diffuse once per alpha-noise transition variant; first bank index
    wins) — e.g. `j-terrejungle` 124 → 14 distinct,
  - classifies 256-tiles into `m_variations256` by `CTileBank::getTileXRef`
    type, with a `-256-` filename-token fallback (desert bank tiles have no
    256 XRef type).
- Candidate selection: `m_variations` is the full deduplicated bank-tile list;
  `m_variations256` is its 256px classification subset (`CMaterialTextureDef::tilePixelSize`
  uses XRef `_256x256` or filename `-256-`). In normal mode, when both
  resolutions exist, `variationCount()` counts each 256px tile separately and
  the entire 128px set as **one 2x2 atlas candidate**. Thus 4×128px + 10×256px
  gives 11 candidates: one atlas pick in eleven (about 9.1%), not four in
  fourteen. The atlas quadrants remain the four 128px variants. A family with
  only 128px variants retains one candidate per 128px tile (different atlas
  rotations); a family with only 256px variants is unchanged. The per-tile
  repeat correction equalizes pixel density, see §1.1.
  `dyn_diffuse128 0` restores legacy behavior: `m_variations256` is selected
  when non-empty, otherwise the full 128px pool is used without patch-atlas
  composition; changes apply to newly generated meshes (`dyn_regenmesh`).
  Same-candidate invariant: `pickVariationIndex`, `pickVariation`, the
  carve-time fold count (`variantCountOf`), debug-view identity
  (`m_variationIndex`) and `pickPatchAtlasTiles` all use the same effective
  candidate mapping.

### 1.1 Resolution-aware world-space repeat

- **Density target**: optional environment cfg var `TextureDensity = <px/m>;`
  (default 256, parsed by `CEnvironmentDefinition`; Forest, Jungle, Desert and
  Lakes currently set 128 px/m, while Roots sets 256 px/m). The world repeat
  of a bound tile is
  `boundTilePixels / TextureDensity` metres; pixel density is equal for every
  resolution. At the default 256: 256px repeat = 1 m (former look unchanged,
  factor 1.0), 128px patch atlas repeat = 1 m (factor 1.0).
- **128px patch atlas (2026-12-29)**: the selected 128px atlas candidate binds a
  composed 256x256 2x2 RGBA atlas instead of repeating one tile. For mixed
  families, all 128px variants form one candidate, with a fixed quadrant order
  (TL/TR/BL/BR); one 1 m patch at default density shows the first four 128px
  variants once each (each quadrant is 0.5 m at 256 px/m). 128px-only families
  retain the per-candidate cyclic rotations; families with fewer than four
  variants cycle/repeat the available ones.
  **Tile-bank border sampling:** the atlas generator blits each complete source
  bitmap into its quadrant, and the shader samples world coordinates scaled by
  `TextureDensity / 256`; neither path crops duplicate border texels or expands
  the UV range to compensate. The bank's identical edge/midline pixels remain
  in the bitmap and naturally match across repeats/quadrants, but the 127/128
  and 255/256 unique-content ratios are not corrected by the renderer. Thus the
  stated 0.5 m quadrant and 1 m atlas/tile repeats are nominal full-image spans.
  The atlas is cached by ordered, season-postfixed source list in
  `CDynLandscape::m_diffusePatchAtlases` and loaded lazily in
  `CDynDiffusePatchAtlasTexture::doGenerate` (`CDynLandscape::findDiffusePatchAtlasTexture`);
  the tile-bank cache is cleared on `clear()` / `loadBankFiles()`. Missing
  sources fall back to the first valid quadrant. 256px picks bind directly as
  before. Diagnostic switch: `dyn_diffuse128 0` restores the legacy 256px-only
  pools and single-tile 128px fallback with no atlas (`dyn_diffuse128 1`
  re-enables); run `dyn_regenmesh` afterwards.
- **Staging**: `bindRegionMeshTexture` computes
  `repeatFactor = TextureDensity / boundTilePixels` for the picked tile (256
  for a 128px patch atlas or a 256px tile, 128 only for an un-atlased fallback)
  and stages it per vertex in the `Empty` channel `.z` (channel widened to
  Float3: x = alpha, y = variation index, z = repeat factor).
  `CRegionSubMesh::m_repeatFactor` mirrors the value. The factor is per submesh
  (one bound tile family); top wins when both top and side resolve, else the
  bound side.
- **Shader**: `dyn_landscape_vp.glsl` computes
  `texCoord0 = vec4(position.xyz * landscapeParams.y * empty.z, empty.y)`;
  the legacy `dyn_landscape.vp1` mirrors the extra `MUL R0, R0, v[7].zzzz`.
  The FP triplanar fetches consume `texCoord0.xyz` unchanged, so the factor
  applies uniformly to `m_textures`, `m_texturesSides` and `m_texturesTop`.
- **Cell alignment (automatic since 2026-12-29)**: the variation cell side now
  follows the effective `TextureDensity` instead of being fixed at 1 m. Auto
  mode picks the smallest integer multiple of the bound 256px-domain repeat
  (`256 / density`) that is at least 1 m (`CRegionMesh::variationCellMetersForBiome`):
  density 256+ → 1 m, 128 → 2 m, 64 → 4 m (non-divisor densities round up to a
  whole number of texture periods, e.g. 192 → 1.333 m, 300 → 1.707 m). Cell
  borders therefore always coincide with the texture tile grid, so lowering
  density does not cut occurrences at patch borders. The 128px patch quadrants
  are half the atlas repeat, so the same cell is also a whole number of their
  periods. `s_variationCellVoxelsOverride` (manual `dyn_texturevariations
  <groups> <cellVoxels>`, 0 = auto) still forces a raw size for diagnostics.
  Cell side is computed per biome, so per-environment densities stay aligned
  even when they differ.
- **Live tuning**: `dyn_texturedensity [<px/m>]` overrides density for newly
  generated meshes (`0` clears back to per-env cfg; run `dyn_regenmesh` so cell
  and texture binding both follow the new density); no arg dumps per-environment
  effective densities, repeat distances and the resulting variation cell size.

## 2. Extraction: variation cells and slot fields (`ryzom/client/src/dynworld/region_mesh.cpp`)

All of the following is a pure function of world position: identical at every
LOD and on re-extraction. `IRegionMesh::initMesh(decodedMesh, meshLod,
worldOrigin)` receives the LOD-stable world origin
(`CSectorLod::idToWorldPos`); far LODs (meshLod ≥ 2) keep 1 slot (no split).

- **Cells (quantization).** Triangles are grouped per world-space cell whose
  side is `variationCellMetersForBiome` = the smallest integer multiple of the
  256px-domain texture repeat (`256 / TextureDensity`) at least 1 m (1 m at
  density 256, 2 m at 128, 4 m at 64): **one cell covers a whole number of
  texture occurrences** (for 128px picks the 2×2 patch atlas is one 256px-domain
  occurrence = four 128px quadrants; cell borders coincide with the texture
  grid; the value-noise jitter that used to cut occurrences mid-pattern was
  removed). A whole triangle joins one cell — boundaries follow the
  triangulation, visible only as tiny edge serrations. The cell side is
  resolved per corner biome (env cfg `TextureDensity` may differ per biome).
- **Per-set slot count.** `W = min(groupCount, variantCountOf(family))`,
  `groupCount = s_variationGroups = 32` on lod 0/1 (the cap must cover the
  merged pool; the historical 16 cut the tail of every set whose merged pool
  exceeded 16, hiding whole base names behind bank order). Slots 0..W-1
  index `m_variationPool` directly — distinct slots ⇒ distinct tiles.
- **Steepness gate (per triangle).** The normal from the decoded positions
  gates which slot field the triangle uses, threshold `|n.z| < 0.7·|n|`
  (~45.6°); degenerate normals count as flat. The regimes meet at cliff lips
  only, where DiffuseTop ≠ DiffuseSide already differ — no new seams:
  - **Flat triangle** (all walkable terrain): **z-free 2D torus**
    `T2D[x mod 64][y mod 64]`, 8-neighborhood proper (wraparound included).
    No z-dependence ⇒ z-domain contour lines are not representable.
  - **Steep triangle** (wall faces): **3D torus**
    `T3D[x mod 32][y mod 32][z mod 32]` (vertical anti-banding). Solver
    ladder: full 26-neighborhood (W ≥ 12), then a corner-diagonal-free
    18-neighborhood (W = 8..11), **each attempt verified before claiming**
    (full clean rescan) — a wrong threshold degrades gracefully, never
    incorrectly.
  - **Hash floor:** solver failure or W ≤ 7 (pigeonhole: the 2×2×2 block is
    an 8-clique; W < 8 admits no proper coloring) →
    `variationCellHash(x, y, z) mod W`, a structureless integer hash:
    adjacent same-slot probability ~1/W, scattered uniformly — no readable
    pattern, no domains. W = 8..11 sit between ceiling and floor (solved on
    the 18-neighborhood).
- **Solver.** Deterministic LCG (seeded per slot count / neighborhood /
  attempt); seed = the proper 2×2×2 (3D) / 2×2×2-block-style (2D) pattern
  with a random palette permutation per block; min-conflicts repair with a
  ~15% random-walk escape, 80-pass cap; verify scan. Measured convergence:
  26-nbr W ≥ 12 in 2–55 passes; 2D W ≥ 12 in ~2 passes.
- **Threading law.** Mesh carving runs on `CMapDeferredCommandManager`
  worker threads → per-W tables are built via `std::call_once` and immutable
  afterwards; the carve threads read without locking. Tables are deliberately
  never freed (destruction-order safe). Same lesson pattern as
  `docs/VoxelVolumePaging.md`.

## 3. Guarantees and honest limits

| Case | Guarantee |
|---|---|
| Flat, W ≥ 8 | adjacent cells (8-neighborhood) always render different tiles |
| Steep, W ≥ 12 | adjacent cells (26-neighborhood) always render different tiles |
| Steep, W = 8..11 | 18-neighborhood guaranteed; corner diagonal may repeat |
| W ≤ 7 (rare small pools, cliff walls) | no guarantee; ~1/W scattered adjacent duplicates, uniform (unavoidable: pigeonhole) |
| All cases | long-range repeats at the table arrangement period (32 m 3D / 64 m 2D); non-adjacent candidate repeats always possible (finite pool) |

User's standing expectation: no same texture on adjacent patches **by
design** for regular pools; no readable repetition patterns. Both validated
in the sandbox 2026-11-22 (mode-9 debug view + production view): floor clean,
walls random; the only accepted residue is the W ≤ 7 wall case above.

## 4. Runtime artifact history (what each defect looked like)

Each of these was produced by a specific retired construction — recorded so
they are never reintroduced:

- **Diagonal same-slot stripes** (v2 lattice, random coefficients): level sets
  of a linear lattice are planes ⇒ contiguous diagonal bands.
- **Readable argyle + same-color diagonal chains** (signed `{2,3,4}` lattice,
  K = 16): a linear function of cell coords tiles a periodic diamond motif;
  its exact-zero lattice vector `(-3,2,0)` (~7 m) chained same-color cells.
- **Smooth "key lines" following the terrain** (any z-dependent slot field on
  slopes): z-cell boundaries follow the height contours and the whole
  in-plane arrangement re-phases across each one. Even a **fully random** 3D
  table shows them — the eye segments the z-domains. Conclusion: flat
  surfaces must be z-free, no exceptions.
- **Woven period-2/3 checkerboard on cliff walls** (proven-proper lattice at
  small W ≈ 6): y-period-2/z-period-3 structure of a linear lattice mod 6. A
  guaranteed-proper but periodic arrangement loses to a random imperfect one.
- **Cut repeats + saw-shaped patch contours** (2 m cells + noise jitter):
  cell border cutting a 1 m texture occurrence mid-pattern.
- **128px-only cycling** (fold memo counting the 256 subset while picking
  from the full pool) and **duplicate-heavy pools** (bank re-declares
  diffuses) — both fixed in the binding path (§ 1).
- **Triangle-shaped sampling seams** (per-cell mirror UV variety): mirrored
  near-identical variant tiles read as seams; the whole mirror mechanism was
  stripped. No sampling transform exists in the current system.

## 5. Standing laws from this system

- **No `uint` and no integer precision statements in dyn GLSL programs**
  (GLSL 300 es / ANGLE rejects `precision highp uint` with C1151; the FP
  failed to compile and the terrain rendered black). Hash work belongs
  CPU-side and travels as per-vertex float attributes.
- **`dyn_shaderdebug`'s range guard in shared `commands.cpp` stays
  untouched** — the variation debug view (`mode 9`) is toggled by its own
  `dyn_variationdebug` command.
- **Never reintroduce a periodic slot structure** (linear lattice, block
  pattern) as a fallback; the verified-random-then-hash ladder in
  `region_mesh.cpp` is the only accepted degradation path.

## 6. Debug commands (client)

| Command | Effect |
|---|---|
| `dyn_texturevariations [<groups> [<cellVoxels\|0=auto>]]` | inspect/tune the split (default 32 groups; cell auto-aligned to `TextureDensity`, manual override in lod0 voxels max 64, `0` = auto); groups `0` disables; applies to newly generated meshes |
| `dyn_variationdebug` | toggles shader debug mode 9: colors patches by effective candidate index (32-hue cos palette — adjacent same-color patches use the same 256px tile or the same 128px atlas; mixed-family atlas quadrants show the first four 128px variants); dark gray = unbound |
| `dyn_variationpools` | dumps per (material, biome) family: raw pool size, 256-subset size, active effective-candidate count, and raw tile listing (to `client.log`; NeL truncates long lines) |
| `dyn_texturedensity [<px/m>]` | inspect/tune the diffuse texture density (px/m); no arg dumps per-environment cfg/effective density, 128/256 repeat metres and the aligned variation cell size; `<n>` sets a live override, `0` clears it; applies to newly generated meshes (`dyn_regenmesh`) |
| `dyn_diffuse128 [0\|1]` | diagnostic A/B switch: ON (default) = one 128px atlas candidate plus one per 256px tile in mixed families; OFF = legacy 256px-only candidates (when available) and no patch atlas; clears the atlas cache; applies to newly generated meshes (`dyn_regenmesh`) |

Also `dyn_landscape.cpp`'s vegetable dump reports the *rendered* tile, so it
cannot contradict the renderer.

## 7. Data quirks (pre-existing, kept)

- `earth.cfg` lists `j-terrauxjungle` (typo of `j-terreauxjungle`), so
  Earth's `top[0]` binds nothing — same in legacy data; candidate for a data
  fix if Earth ground looks untextured.
- Prime-roots families (`pr-sol-stalagmite`, …) are absent from
  `jungle.smallbank` and bind nothing (combined bank, pre-existing).

## 8. Testing & validation

- Unit suite: `ryzom_dynworld_material_definition_test`
  (`ryzom/tools/server/test_modules/game_share_test/`,
  `test_dynworld_material_definition.cpp`), 10 tests (includes the mixed-pool
  atlas-as-one-candidate case and fewer-than-four 128px cycling) — see
  `docs/UnitTesting.md` for the test-home rules. Run:
  `PATH="/d/Programmation/ryzomcore/pipeline/client_dev/local:$PATH"
  build/bin/Release/ryzom_dynworld_material_definition_test.exe`.
  `ryzom_dynworld_environment_definition_test` covers the `TextureDensity`
  cfg parse/default (`TextureDensityDefaultsAndParses`).
- Runtime validation: sandbox client in `pipeline/client_dev/local`
  (see `docs/TestEnvironmentNotes.md`, `pipeline/client_dev/local/README_SANDBOX.md`),
  mode-9 + production views of a slope spot and a cliff spot; pools checked
  via `dyn_variationpools`. Final state 2026-11-22: floor clean, walls
  random, small-pool wall case accepted (§ 3).
