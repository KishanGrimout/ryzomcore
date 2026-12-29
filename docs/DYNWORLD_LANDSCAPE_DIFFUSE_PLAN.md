# DYNWORLD_LANDSCAPE_DIFFUSE_PLAN — resolution-aware diffuse texture repeat (re-enable 128px variations)

> **Plan doc.** Rework how diffuse textures are mapped in world space so that 128px
> and 256px variation tiles can be mixed without the resolution blur penalty, per
> the stock tile semantics (wiki: https://wiki.ryzom.dev/landscape/tile_transitions
> and `tile_textures`). To be implemented **before** the transitions plan
> (`docs/DYNWORLD_LANDSCAPE_TRANSITIONS_PLAN.md`, issue #16) — that plan is
> resolution-neutral under its D2/D3, but any stock-style transition tiles (128px
> diffuses) would depend on this rework. Depends on:
> `docs/DynLandscapeTextureVariations.md` (current variation system, canonical
> reference), `docs/DYNWORLD_TEXTURE_VARIATIONS_PLAN.md` (closed, decision history),
> `docs/DynClientRuntime.md`, `docs/TestEnvironmentNotes.md`, `docs/UnitTesting.md`.

## 1. Goal & motivation

The dyn landscape maps **every** diffuse texture with the same world-space repeat:
`dyn_landscape_vp.glsl` computes `texCoord0 = position.xyz * landscapeParams.y`
where `landscapeParams.y` is a single per-region scale uniform (derived from the
LOD voxel size — `renderRegions`, `dyn_landscape.cpp`). At lod 0 this yields a
**1 m world repeat for every texture**, so:

| Tile | Repeat | Pixel density |
|---|---|---|
| 128×128 | 1 m | 128 px/m |
| 256×256 | 1 m | 256 px/m |

The 256px tiles therefore render twice as sharp as the 128px ones, which is why
128px reuse was **suspended 2026-11-22** (`pickPool()` returns the 256-subset when
non-empty — `docs/DynLandscapeTextureVariations.md` § 1).

The stock wiki semantics differ: a 128×128 tile covers a **2×2 m** area and a
256×256 tile a **4×4 m** area — **the pixel ratio is the same** (64 px/m); the
large tile covers more terrain, it is not sharper per metre. The wiki's point is
that 128px and 256px tiles are meant to be **mixed at equal density**.

Goal: make the world-space repeat **depend on the bound tile's pixel size** so both
resolutions render at the same pixel density, and re-enable the 128px variations in
the pick pools. **The density target is a configurable parameter, not a hardcoded
decision** (D1): one knob (px/m) covers every option, tunable via cfg and live via
debug command.

## 2. Current state (assessment)

- **Repeat is global, not per texture.** One scale uniform per region draw; all
  submeshes of a region share it. The FP triplanar fetch uses `texCoord0.xyz`
  directly (`dyn_landscape_fp.glsl`).
- **Variation cells**: originally 1 m world-aligned cells (`s_variationCellVoxels = 2`
  voxels; now density-aligned, see D1 cell alignment), one cell = one full texture
  occurrence at the 1 m repeat; per-cell variation
  slots with adjacency guarantees (steepness-gated 2D/3D torus tables — see
  `docs/DynLandscapeTextureVariations.md` § 2). The cell design assumes the 1 m
  repeat.
- **Submesh structure**: one submesh = one (biome, material) family + one variation
  slot + **one bound tile** (`bindRegionMeshTexture`, `dyn_landscape_user.cpp`).
  A per-submesh repeat scale is therefore well-defined: all triangles of a submesh
  share one texture.
- **Per-vertex attribute staging already exists**: the `Empty` vertex channel
  (Float2) carries per-vertex alpha (x) and the variation index (y), staged at
  bind time (`bindBuffers` / `bindRegionMeshTexture`). The standing law
  (`docs/DynLandscapeTextureVariations.md` § 5): CPU-side work travels as per-vertex
  float attributes; no `uint` in dyn GLSL.
- **Pool policy today**: `CMaterialTextureDef::pickPool()` = 256-subset when
  non-empty, else the full pool; `pickVariation(seed)` draws from it.

## 3. Decisions

### D1 — Density target: a configurable parameter `TextureDensity` (px/m)
The repeat of a bound tile becomes `repeat_m = tilePixels / TextureDensity`, so a
**single configurable number** (pixels per metre) covers every option — the former
A/B choice becomes preset values of one knob:

| `TextureDensity` | 128px patch (4 variants) repeat | 256px repeat | Density | Equivalent to |
|---|---|---|---|---|
| 256 (default) | 1 m (four 0.5 m quadrants) | 1 m | 256 px/m | option A — current 256px look preserved |
| 128 | 2 m (four 1 m quadrants) | 2 m | 128 px/m | intermediate |
| 64 | 4 m (four 2 m quadrants) | 4 m | 64 px/m | option B — wiki-literal stock density |

**Configuration plumbing**:
- **Cfg key**: optional `TextureDensity = <px/m>;` in the **environment cfg**
  (`ryzom/common/data_leveldesign/dynworld/environments/*.cfg`), read at bind time
  (same pattern as `VegetBank`/`VegetAtlas`), default **256** when absent.
  Per-biome tuning comes for free; all biomes ship the same default.
- **Debug command**: `dyn_texturedensity [<px/m>]` — inspect/tune live, applies to
  newly bound meshes (same pattern as the existing `dyn_texturevariations` knob).

**Cell alignment (resolved in implementation)**: the variation cell side must be
a whole number of bound-texture repeats so cell borders coincide with the
texture tile grid; a fixed 1 m cell cuts occurrences whenever `repeat_m =
tilePixels / density > 1 m` (density < 256). `CRegionMesh::variationCellMetersForBiome`
therefore derives the cell side automatically from the effective density: the
smallest integer multiple of the 256px-domain repeat (`256 / density`) that is at
least 1 m (density 256+ → 1 m, 128 → 2 m, 64 → 4 m; non-divisors round up to a
whole number of periods). 256px tiles and the 128px patch atlas (D5) share the
256px repeat domain, so both stay aligned; single 128px fallback tiles repeat
twice as fast and are also a whole number of periods per cell. The cell size is
resolved per biome, so per-environment densities remain aligned. A manual
`dyn_texturevariations <groups> <cellVoxels>` override (0 = auto) remains
available for diagnostics. `dyn_texturedensity` therefore needs `dyn_regenmesh`
to apply both the new cell grid and the new binding repeat.

### D2 — Per-submesh repeat scale via vertex attribute
The repeat correction must be **per bound tile resolution**, but the VP currently
multiplies by one global scale. **Stage a per-submesh repeat factor in the vertex
data** (widen the `Empty` channel, currently Float2 = alpha + variation index, to
carry a third float = repeat factor, written per vertex at bind time in
`bindRegionMeshTexture` when the tile is picked), and compute in the VP:
`texCoord0 = position.xyz * landscapeParams.y * repeatFactor`.
The factor is `repeatFactor = TextureDensity / tilePixels` (so that
`1 m × repeatFactor = tilePixels / TextureDensity` metres per repeat — e.g. 256px
at density 256 → factor 1.0, unchanged; 128px at density 256 → factor 2.0, repeat
0.5 m; 256px at density 64 → factor 0.25, repeat 4 m).
This follows the existing staging pattern and the standing laws (float attributes,
CPU-side decisions). Alternative considered: a per-submesh uniform set in the draw
loop — rejected because the GL3 path takes the params from a shared UBO.

**Uniform rule (Q2, confirmed)**: the repeat factor applies to **every** bound
texture of a submesh — `m_textures` (top), `m_texturesSides` (cliffs) and
`m_texturesTop` alike. `bindRegionMeshTexture` stages the factor whenever it
binds `DiffuseTop` or `DiffuseSide`, so all three lists follow the same rule.

### D3 — Pool policy: merge resolutions again
Once density is uniform (D1/D2), `pickPool()` can again draw from the **full pool**
(128px + 256px merged) instead of the 256-subset. The 256-preference existed only
to avoid the blur penalty; with per-resolution repeat the penalty is gone. Family
pools stay deduplicated by diffuse filename as today. Families without any 256px
tiles are unaffected (they already use the full pool).

### D4 — LOD behavior
The global scale already varies per LOD (voxel size × 2^lod). The per-submesh
repeat factor multiplies on top; far LODs (≥ 2) keep 1 slot and the same repeat
logic applies. Verify in validation that distant LODs do not shimmer from the
resolution-dependent repeat (mipmapping should handle it; flag if not).

### D5 — 128px variants compose a 2x2 patch atlas
A bound **128px** tile is no longer repeated as a single image. The four 128px
variants of the family are composed into a 256x256 2x2 RGBA atlas (four distinct
128px quadrants), bound instead of the single tile, and rotated cyclically from
the picked variant index so adjacent patches keep distinct arrangements. The
repeat factor uses the atlas pixel domain (256px), so at the default 256 px/m one
1 m patch displays all four 128px variants once each instead of repeating one
128px tile 4x. Families with fewer than four 128px variants cycle/repeat the
available variants (one variant reproduces the old tiled look exactly); families
with more than four use a cyclic four-variant window starting at the picked
variant. 256px tiles bind directly as before. The atlas is cached per ordered
season-postfixed source list and loaded lazily at driver generate time
(`CDynLandscape::findDiffusePatchAtlasTexture` /
`CDynDiffusePatchAtlasTexture`), mirroring the microvegetation merged atlas.
Diagnostic A/B switch: `dyn_diffuse128 0` restores the legacy 256px-only pools
and disables the atlas (`dyn_regenmesh` applies it); `dyn_diffuse128 1`
re-enables the merged pool and atlas.

## 4. Phases & acceptance criteria

### P0 — Measurement & characterization
Verify the actual world repeat per LOD in the sandbox (render a known texture with
the variation debug views), and record the exact current density per resolution.
**Acceptance**: measured repeat matches the 1 m @ lod 0 model above; findings
appended to this plan or `docs/DynLandscapeTextureVariations.md`.

### P1 — Config plumbing & per-submesh repeat scale (D1/D2)
Add the `TextureDensity` cfg key (environment cfgs, default 256) and the
`dyn_texturedensity` debug command; widen the `Empty` vertex channel, stage the
repeat factor per bound tile at bind time, apply it in the VP. **Acceptance**:
unit tests for the staging (where feasible in
`ryzom_dynworld_material_definition_test` / region mesh tests); sandbox check that
256px families render **unchanged** at the default density (factor 1.0) while a
forced 128px family renders at half the repeat distance; `dyn_texturedensity 64`
visibly changes the repeat live.

### P2 — Re-enable 128px in pools (D3/D5)
Switch `pickPool()` back to the full pool and compose the four 128px variants into
a 2x2 patch atlas (D5). **Acceptance**: `dyn_variationpools` shows merged pools;
unit coverage for cyclic atlas variant selection; sandbox validation with
`dyn_variationdebug` (mode 9) and the production view: no blur penalty on 128px
patches, four different 128px variants visible inside a 1 m patch at default
density, adjacent-cell guarantee intact (§ 3 of
`docs/DynLandscapeTextureVariations.md`), no new tiling patterns.

### P3 — Validation & documentation
Full sandbox pass (floor + cliff spots, all biomes if time allows), update
`docs/DynLandscapeTextureVariations.md` (pool policy, repeat model, debug commands)
and close this plan. **Acceptance**: the system doc reflects the new repeat model;
no regression in the variation guarantees.

## 4.1 Implementation progress (2026-12-29)

- **P0** (code characterization): the VP/region scale is world-aligned; at lod 0
  a 256px tile covers 1 m (256 px/m) and a 128px tile covers 1 m (128 px/m) —
  the density ratio is 2:1, matching §2. The scale (`voxelSize × 2^lod`) keeps
  the repeat world-aligned at every LOD (far LODs keep 1 slot). Sandbox visual
  measurement still to run with the rest of P3.
- **P1 implemented**: `TextureDensity` cfg key (default 256; the shipped env
  cfgs were subsequently set to 128), `dyn_texturedensity` debug command, `Empty` vertex channel
  widened to Float3 (`x` alpha, `y` variation index, `z` repeat factor),
  `bindRegionMeshTexture` stages `TextureDensity / tilePixelSize` per submesh
  (top wins, else side), VP multiplies `texcoord0` by `empty.z` (GLSL + vp1
  parity). Unit coverage: `CMaterialTextureDef::tilePixelSize` in
  `test_dynworld_material_definition.cpp`, cfg parse/default/real/invalid in
  `test_dynworld_environment_definition.cpp`; client `Release` build green.
- **P2 implemented**: `pickPool()` returns the merged full pool; tests updated;
  `m_variations256` retained for dump classification only. 128px picks now bind
  a cached dynworld-composed 2x2 256x256 RGBA atlas of the family's 128px
  variants (`CMaterialTextureDef::pickPatchAtlasTiles`, cyclic quadrant rotation
  from the picked variant, `CDynLandscape::findDiffusePatchAtlasTexture` /
  `CDynDiffusePatchAtlasTexture`); the repeat factor uses the 256px atlas domain.
  256px picks bind unchanged. Diagnostic `dyn_diffuse128 [0|1]` restores the
  legacy 256px-only pool / no-atlas behavior on demand. Unit tests:
  `PatchAtlasSelectsFour128VariantsCyclically`,
  `PatchAtlasCyclesWhenFewerThanFour128Variants` and
  `Disable128RestoresLegacy256PoolAndNoAtlas` (material test suite 9/9).
- **Cell-alignment fix (2026-12-29)**: switching `TextureDensity` to 128 made
  textures look cut at cell borders because the variation cells stayed 1 m while
  the 256px-domain repeat became 2 m. `CRegionMesh::variationCellMetersForBiome`
  now aligns the cell side to the per-biome effective density (2 m at 128, 4 m
  at 64, 1 m at 256+); `dyn_texturevariations` cell argument became an optional
  manual override (0 = auto), and `dyn_texturedensity` logs the resulting cell
  size and requires `dyn_regenmesh`.
- **P3 pending**: sandbox visual pass (default unchanged 256px, 128px 1 m patch
  showing four variants, `dyn_texturedensity 64` live change, mode 9 +
  production floor/cliff spots, distant LOD check) and final close-out.

## 5. Open questions

- **Q1 (resolved by D1)**: the density target is now a **configurable parameter**
  (`TextureDensity`, default 256 px/m = former option A; 64 = former option B,
  with the cell-alignment constraint of D1). No decision needed up front — tune
  live with `dyn_texturedensity` and bake the chosen value into the env cfgs.
- **Q2 (resolved, confirmed)**: the repeat factor applies uniformly to all three
  texture lists (`m_textures`, `m_texturesSides`, `m_texturesTop`) — recorded in D2.
- **Q3 (accepted)**: the transitions plan's P2 must fetch the alpha mask with the
  **same per-submesh repeat factor** as the diffuse so mask and diffuse stay
  registered. Recorded as a requirement in
  `docs/DYNWORLD_LANDSCAPE_TRANSITIONS_PLAN.md` (Q4 note); no action here.
