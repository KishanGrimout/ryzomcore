# DYNWORLD_LANDSCAPE_TRANSITIONS_PLAN — transition textures & displacement maps for the dyn landscape

> **Plan doc.** GitHub issue #16 — *"Use transition textures"*: there are transition
> masks to blend between materials; put in configuration which `alpha_noise` texture
> best matches the material textures. This plan records the stock-data investigation
> (what the tile banks already declare), the design decisions, phases and acceptance
> criteria. **Sequencing: implement after `docs/DYNWORLD_LANDSCAPE_DIFFUSE_PLAN.md`**
> (resolution-aware diffuse repeat) — this plan is resolution-neutral under D2/D3,
> but shares the per-submesh repeat scale with the diffuse (see diffuse plan Q3).
>
> **Implementation status (2026-12-30): P0 implemented on
> `feature/dyn-landscape-transitions`: client dynworld binding records tile-set,
> alpha-set, and deduplicated displacement-map metadata; `dyn_transitionpools` dumps it.
> P0 is green in `ryzom_dynworld_material_definition_test`. P1 adds the mid-coverage
> ID-13 mask selection, seasonal/base fallback resolution, submesh mask binding,
> and mask paths in `dyn_transitionpools`. P1 is green in unit tests and client build.
> P2 adds third-sampler triplanar mask modulation with a 0/1 per-submesh enable flag
> and unchanged linear fallback. P3 is included through season-postfixed mask lookup
> plus base-folder fallback. A missing `sampler2` declaration in both GLSL fragment
> prefixes caused shader compilation failure and black terrain; the declarations are
> now present. Client-side runtime visual validation remains pending. P4 (displacement
> maps) is optional and not started.
>
> Depends on: `docs/DynLandscapeTextureVariations.md` (current variation
> system), `docs/DYNWORLD_TEXTURE_VARIATIONS_PLAN.md` (closed, decision history),
> `docs/DynClientRuntime.md`, `docs/TestEnvironmentNotes.md`, `docs/UnitTesting.md`.

## 1. Goal & motivation

Today the dyn landscape blends materials with a **simple linear alpha blend**:
`CRegionSubMesh::bindBuffers` (`region_mesh.cpp`) writes a per-vertex alpha of 0 or 1
(`vertexMaterial >= submeshMaterial ? 1 : 0`), the triangles of every (biome, material)
family are drawn as overlapping submeshes, and `dyn_landscape_fp.glsl` alpha-blends
them. The blend boundary is a straight linear ramp across one triangle — no texture-
space masking.

The stock tile banks already carry everything needed to do better:

- **48 transition tiles per tileset**, each = one of the tileset's own 128px diffuse
  tiles + an **alpha mask** (`Transitions\AlphaNoise{A|B|C|D}\alpha_noise_{ID}.png`)
  + a rotation (0–3). The 48 slots are the 12 unique alpha IDs (00, 01, 02, 06, 07,
  08, 12, 13, 14, 18, 19, 20) × rotations, per the wiki mapping
  (https://wiki.ryzom.dev/landscape/tile_transitions).
- **16 displacement map slots per tileset**, indexing 32×32 grayscale heightmaps
  (`displace\*.png`) — used by the authoring tools only, never by the runtime
  renderer in this codebase.

Goal: use those transition masks to blend materials in the dyn landscape, reading
the "which alpha_noise matches which material textures" mapping from the bank (the
single source of truth, decision D1). Treat displacement maps as a separate, later
phase (they deform geometry, not shading).

## 2. Investigation findings (stock data)

All findings below were produced with `docs/scripts/read_bank.py` (binary parser for
the NeL `CTileBank` v4 format, verified byte-exact against `desert.bank`) and
`docs/scripts/analyze_transitions.py` over
`D:\Programmation\ryzomcore\graphics\landscape\_texture_tiles\`.

### 2.1 Bank structure

| Bank | Tilesets | Transition alpha sets |
|---|---|---|
| `desert/desert.bank` | 14 | marecages→A, marecages_profond→A, citee→C, fond_canyon→D, falaise_bois_bande→A, boisbandeeclair→B, desert2boisbandee→C, falaise_normale→D, foretbrule→A, foretbrule2→B, desert→A, desertalternatif→A, desertalternatif2→A, routes→A |
| `jungle/jungle.bank` | 14 | junglemousse→A, junglefeuille→A, herbeseche→C, herbevieille→A, junglearaux→A, junglegoo→B, sciurejungle→B, terrejungle→C, terrejunglebis→B, falaisejungle→C, crevassejungle→C, paroisjungle→A, paroisjunglebis→A, vasejungle→A |
| `lacustre/lacustre.bank` | 12 | racines→A, plages→B, construction→A, fondmarins2plages→C, marecage→D, paroismarines→A, fondsmarins→B, moussemarine→C, basseiles→C, moussesol→C, ile-marine→D, iles→A |
| `primes_racines/primes_racines.bank` | 12 | mousse-sol→B, mousse-sol2→A, mouss-licken→C, mousse-spongieuse→A, creux→B, parois→B, stalagmite→B, terre→C, dome-moussu→D, souche→A, termitiere→A, mousse-additif→A |

Key facts:

- **Each tileset uses exactly ONE alpha set (A/B/C/D) for all 48 of its transitions.**
  The set choice is per-tileset, already baked into the bank — this *is* the
  "which alpha_noise best matches which material textures" answer, authored with the
  textures.
- Each transition tile's **diffuse is one of the tileset's own 128px variants**
  (cycling through them across the 48 slots), so a transition tile renders the
  foreground material with its own texture, masked by the alpha, over the
  background material.
- The slot↔alpha↔rotation mapping in the banks matches the wiki 12→48 table exactly
  (e.g. slots 0–2 = IDs 00/01/02 rot 0; slots 3–5 = IDs 00/01/02 rot 3; …).
- `CTileSet::_TransitionFlags[48][4]` (`nel/src/3d/tile_bank.cpp:858`) gives each
  slot's 4 edge flags (`_1111`, `_0111`, `_1110`, `_0001`, `_1000`, `_0000`);
  `getTransitionTile(top, bottom, left, right)` picks the slot matching a neighbor
  configuration. The stock landscape renderer uses this at tileset borders.
- **Displacement maps**: `_DisplacementBitmap[16]` indexes the bank's
  `_DisplacementMap[]` array (the `displace\*.png` filenames, 32×32 grayscale).
  Only the authoring tools (`tile_edit`, patch paint) read them; the runtime
  landscape renderer never does. Families have 4–16 maps each, named after the
  family (`f-marecage-noise*.png`, `j_foret*.png`, `pr_mousse*.png`, …).

### 2.2 Folder layout on disk

```
graphics/landscape/_texture_tiles/
  desert/  jungle/  lacustre/  primes_racines/          (+ _au/_sp/_su/_wi season folders)
    <NN-name>/          one folder per texture family (diffuse tiles)
    transitions/
      alphanoisea/  alphanoiseb/  alphanoisec/  alphanoised/
        alpha_noise_00.png … (12 unique IDs per set)
    displace/
      f-*.png / j_*.png / t-*.png / pr_*.png        (32×32 grayscale heightmaps)
    <eco>.bank          binary CTileBank v4
```

Note: the season folders (`_au` etc.) carry their own `transitions/` and `displace/`
folders and copies of the family tiles, but **only the base folders have `.bank`
files** — seasons are applied by filename postfix at load time
(`CDynContinent::select` → `postfixTileFilename`). The installed client packages the
season-postfixed masks in its tile BNPs; resolve the filename basename with
`CPath::lookup` so the existing BNP index selects the stock asset without a new loose
search path.

### 2.3 How the dynworld material cfgs map onto the bank

`ryzom/common/data_leveldesign/dynworld/materials/*.cfg` list per-biome texture base
names (`Textures` / `TexturesSides` / `TexturesTop`, entries after `Env:<Biome>`).
`CMaterialTextureSet::bindSet` (`material_definition.cpp`) scans the loaded
`CTileBank` for tiles whose diffuse filename starts with the base name (with the
next-char `-`/end guard) and builds the variation pools. The tiles a base name
matches belong to exactly one **tileset** — so the mapping chain is:

```
material cfg base name (e.g. "f-boisbande")
  → bank tiles with diffuse prefix        (bindSet today)
  → their CTileSet (e.g. "falaise_bois_bande")
  → that tileset's alpha set (A/B/C/D), 48 transitions, 16 displace slots
```

The bank is loaded per continent select (`CDynLandscapeUser::loadBankFiles`, main
`TileBank` from the continent sheet's `SmallBank`) and re-bound on every
`flushTiles` → `CMaterialLibrary::bindMaterials`. Per-biome vegetable side banks are
loaded from the environment cfg `VegetBank` field
(`CDynLandscape::loadVegetSideBanks`).

### 2.4 Alpha mask analysis (resolves former Q1)
Produced with `docs/scripts/analyze_alpha_masks.py` (PIL) over the
`transitions/alphanoise*/` folders of all four biomes:

- **The masks are grayscale 64×64 PNGs** (not 128×128 as the wiki text suggests);
  pixel luminance = blend factor (0 = background, 255 = foreground). Set `a` files
  are `alpha_noise_{ID}.png`, sets b/c/d use `alpha_noiseb_/c_/d_{ID}.png`.
- **All four biomes share byte-identical mask files** (verified by MD5) — there is
  one global set of 48 masks (4 sets × 12 IDs), not per-biome artwork.
- **The 12 IDs per set share identical border profiles across all 4 sets.** Border
  mean values are quantized (0 / ~64 / ~191 / 255) and identical for a given ID in
  every set — the borders encode the edge configuration (the `_TransitionFlags`
  interface), so the *shape* of each ID's blend is the same in all sets. (Masks are
  not self-tiling: top ≠ bottom by design — borders match *neighboring* transition
  tiles per the flag table, not themselves.)
- **Sets differ only in the interior noise realization**, plus a coverage tendency:
  sets **c/d are denser** (average opaque fraction ~29.5%) than **a/b** (~19.7%);
  mean luminance averages 117.6 (a/b) vs 125.8 (c/d). Same-ID cross-set pixel
  differences are large (mean abs diff 6–52), i.e. different noise, same shape.
- **Conclusion**: the 4 sets are **interchangeable in blend shape**; the bank's
  per-tileset A/B/C/D assignment chooses the noise realization and coverage density,
  not a different blend geometry. Trusting the bank assignment (D1) is safe; if a
  denser/softer look is wanted for a family, that is a bank-data choice (which set
  its tilesets reference), not a code or cfg concern.

## 3. Current dynworld rendering (what changes)

- `CRegionMesh::initMesh` (`region_mesh.cpp`) splits terrain triangles into submeshes
  per (biome, material) family; far LODs keep 1 slot, near LODs get up to 32
  variation slots (steepness-gated 2D/3D torus tables — see
  `docs/DynLandscapeTextureVariations.md`).
- `CRegionSubMesh::bindBuffers` writes per-vertex alpha 0/1 from the material
  ordering; `bindRegionMeshTexture` (`dyn_landscape_user.cpp`) binds one diffuse per
  submesh (`DiffuseTop` → sampler0, `DiffuseSide` → sampler1).
- `dyn_landscape_fp.glsl` production path: triplanar fetch of sampler0/1, lighting,
  fog, `alpha = texCoord2.w * displayFactor`. Overlapping submeshes alpha-blend →
  the current simple blend.
- Standing laws that any transition work must respect
  (`docs/DynLandscapeTextureVariations.md` § 5): **no `uint` / no integer precision
  statements in dyn GLSL** (GLSL 300 es / ANGLE reject them); hash/variation work
  stays CPU-side and travels as per-vertex float attributes; never reintroduce a
  periodic slot structure.

## 4. Decisions

### D1 — Alpha-set source: the bank is the single source of truth
The bank already declares the alpha set per tileset (the authored answer to issue
#16). **Read it from the bank in the client dynworld binding path**, immediately
following `CMaterialLibrary::bindMaterials` (per `CMaterialTextureDef`, record the
owning tileset's alpha set + transition tile indices). Do not add NeL 3D linkage to
`ryzom_gameshare` for this client-only metadata.
**No cfg override**: the bank is the single source of truth for this mapping — a
second config layer would only duplicate it and drift out of sync. If an authored
assignment ever looks wrong, the fix belongs in the bank data (rebuilt with
`tile_edit`), not in a parallel cfg. Per § 2.4 the 4 alpha sets are shape-
interchangeable (only noise realization and coverage density differ), so the
authored assignment is safe to trust as-is.

### D2 — How the masks are used: world-space mask-modulated blend (recommended)
The stock 48-slot system (`getTransitionTile` + `_TransitionFlags`) selects a
transition tile from a **4-neighbor tile grid** — it assumes large, clean borders
between tile-sized regions. Dynworld has **per-voxel materials**: boundaries are
fragmented at sub-meter scale and triangles already exist in several submeshes (a
triangle whose vertices carry different materials is emitted into each of those
families' submeshes, with per-vertex alpha 0/1 — that is how the current linear
blend works). Replicating the slot/flag machinery on top of that would not fit.

**Recommended: use the alpha mask as a world-space tiling mask that modulates the
blend factor** in the existing production pass — sample the family's alpha mask
with the same world-aligned triplanar UVs as the diffuse, and use its value to
perturb the interpolated per-vertex alpha (e.g. remap the blend through the mask
so the straight linear ramp becomes an organic, noise-shaped boundary). The mask
comes from the bank (D1: the tileset's alpha set; pick a mid-coverage ID per
family). This:
- uses the authored masks to blend the materials (the issue's goal),
- needs **no mesh restructuring, no slot selection, no extra geometry**,
- works with fragmented voxel boundaries,
- keeps the existing submesh/alpha-blend structure and its fallbacks.

Rejected alternative: boundary-aligned decal ribbons (build geometry along material
boundary curves and map masks across them) — more faithful to the stock look but
high complexity and risk for a voxel-scale fragmented boundary; revisit only if
the mask-modulated blend proves visually insufficient.

### D3 — Rendering: one extra mask sampler in the existing production pass
The production fragment shader already binds sampler0 (top) / sampler1 (side) and
computes `alpha = texCoord2.w * displayFactor`. **Bind the family's alpha mask to
a third sampler and modulate the blend factor with it** (world-aligned triplanar
fetch, same UV basis as the diffuse). No separate transition pass, no third
diffuse: the two families' regular textures are already bound, the mask only
shapes *where* the blend happens. Families without a bound mask keep the current
linear blend unchanged. Respect the standing GLSL laws (§ 3): float math only, no
`uint`, no periodic slot structures.

### D4 — Displacement maps: separate later phase
Displacement maps deform **geometry** (32×32 grayscale heightmaps, 16 slots per
tileset). The stock runtime never uses them; wiring them into dynworld means CPU-side
vertex displacement at mesh carve time (`CRegionMesh::initMesh`), keyed by the same
base-name → tileset mapping, with amplitude/width configuration. This is a
independent feature — phase P4 below, not part of the transition work.

### D5 — Seasons
Transition alpha masks and displace maps exist per season folder but the bank is
season-neutral. Like diffuse tiles, transition/displace lookups must apply the
season postfix (`_Sp/_Su/_Au/_Wi`) when resolving filenames — the alpha masks are
referenced from the bank with their base folder path
(`Transitions\AlphaNoiseA\alpha_noise_00.png`); the season variant exists on disk
under `<eco>_<season>/transitions/`. Resolve via `CPath::lookup` with the season
postfix, falling back to the base folder (same pattern as
`applyVegetSeasonPostfix`).

## 5. Phases & acceptance criteria

### P0 — Bank introspection API (no rendering change)
Extend `CMaterialTextureDef` with per-family metadata and populate it in the client
dynworld binding path after `CMaterialLibrary::bindMaterials`: owning tileset id and
its **alpha set name** (A/B/C/D), plus the tileset's displacement map indices for P4.
Add a debug dump command (e.g.
`dyn_transitionpools`) listing per (material, biome) family: base name → tileset →
alpha set → displace count. **Acceptance**: `dyn_transitionpools` output matches
the bank analysis in § 2.1 for all four biomes; unit tests in
`ryzom_dynworld_material_definition_test` cover the tileset/alpha-set extraction.

### P1 — Mask binding & selection
Resolve the alpha mask file for each family from the bank (D1) with season-aware
lookup (D5), and pick the mask ID per family (start with a mid-coverage ID; the
12 IDs span ~1%..81% opaque coverage, § 2.4). **Acceptance**: every family with a
tileset reports its resolved mask path via `dyn_transitionpools`; missing masks
fall back cleanly (family keeps the linear blend).

### P2 — Shader mask modulation
Implement D3: bind the mask sampler and modulate the blend factor in
`dyn_landscape_fp.glsl`. **Acceptance**: sandbox validation — a spot where two
materials meet shows an organic, mask-shaped blend boundary instead of the straight
linear ramp; `dyn_shaderdebug` modes still work; far LODs and unbound families
unchanged.

### P3 — Season-aware resolution
Apply D5 to transition and displace lookups. **Acceptance**: switching season in
the sandbox changes transition/displace textures where season variants exist, and
falls back cleanly where they don't.

### P4 — Displacement maps (optional, separate)
CPU-side vertex displacement at carve time from the tileset's displace maps (D4),
with cfg amplitude/width. **Acceptance**: visible micro-relief on a textured
surface; no effect when no displace maps are bound; performance budget respected
at carve time.

## 6. Open questions

- **Q1 (resolved, see § 2.4)**: the 4 alpha sets are shape-interchangeable — same
  borders per ID, different interior noise; c/d are denser than a/b. All biomes
  share byte-identical mask files. No further investigation needed.
- **Q2 (moot under D2/D3)**: the former question about which transition *diffuse*
  variant to use no longer applies — the mask-modulated blend reuses the two
  families' already-bound textures; no transition diffuse is bound.
- **Q3 (resolved by D2/D3)**: the boundary-triangle question was based on a wrong
  premise — triangles with mixed-material vertices already go into multiple
  submeshes. The real design choice (stock slot/flag selection vs. world-space
  mask modulation) is settled by D2: mask modulation recommended.
- **Q4 — 128px variations & the wiki tile semantics** → **moved to
  `docs/DYNWORLD_LANDSCAPE_DIFFUSE_PLAN.md`**, which reworks the diffuse world-space
  repeat (resolution-aware, re-enables 128px) and is to be implemented **first**.
  This plan is resolution-neutral under D2/D3 (no transition diffuse is bound), but
  any stock-style transition tiles (128px diffuses) would depend on that rework.
  Requirement for this plan's P2: the alpha-mask modulation fetch must use the same
  per-submesh repeat scale as the diffuse (see diffuse plan Q3 — **accepted**).
