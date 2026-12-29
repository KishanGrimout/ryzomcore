# DYNWORLD_MICROVEG_RULES_PLAN — unified slope/height rules for dynworld microvegetation

> Plan doc. Replaces the per-category species whitelists
> (`VegetAboveWater` / `VegetUnderWater` / `VegetFalaise`) with one per-biome
> `Veget` rule list: every `.veget` shape is bound to a slope range and a
> height range with uniform density inside the declared range, soft slope
> blending, an optional density multiplier, and signed slope support for
> overhangs/ceilings.
>
> Depends on: `docs/DynMicroVegetation.md` (current placement/commit/atlas
> pipeline and the whitelist implementation this plan supersedes),
> `docs/DynWater.md` (single shared water plane
> `DynWater::planeWorldZ()`), `docs/DynFlora.md` §1 (cfg list typing / quoted
> entries / optional-var parse traps). The `.flora`/`.plant` ecosystem is a
> separate system and is not changed here.

## 0. Why

The current microvegetation config only says *which shapes* are allowed in
three hardcoded surface categories (`AboveWater`, `UnderWater`, `Falaise`).
The category split is geometric (`|normal.z| < 0.7`, facet centroid vs water
plane), so within a category there is no control over:

- actual facet slope (a 46° slope and a 90° wall are both `Falaise`;
  a 0° and a 44° slope are both flat);
- root height/depth (a submerged facet at -0.5 m and at -20 m are both
  `UnderWater`), so tall algae cannot be restricted to the 1–2 m band below
  the water surface, and height-based zoning (beach, plateau, shore, lake
  bed) cannot be expressed;
- soft transitions at category boundaries (hard 45.6° / water-plane cuts);
- overhangs: `fabsf(normal.z)` lumps walls and ceilings together for the
  steep test and excludes flat ceiling cliff-material facets as "flat cliff
  tops", while flat ceilings are forced into the above/under-water lists.

The data needed to evaluate per-species slope and height rules already exists
at commit time: each 2 m bucket keeps its member triangle areas/corners, and
`vegetBucketResolvePosition` resolves every generated candidate instance to an
exact world position and facet normal.

## 1. Decisions

- **D1 — One unified `Veget` list per environment.** Replace the three
  category whitelists with a single quoted attr list parsed by
  `CEnvironmentDefinition` (same `key=value` attribute pattern as the flora
  lists; see `environment_definition.cpp`). `Veget` entries are the
  authoritative per-shape placement rules for microvegetation in that biome.
  When `Veget` is declared, the old three vars are ignored (warn if both are
  present). When `Veget` is absent, the legacy whitelist/unfiltered path is
  kept unchanged as a compatibility fallback; the shipped cfgs are migrated
  in this plan so no shipped cfg depends on the fallback.
  Matching is case-insensitive and tolerates the optional `.veget` suffix
  (same normalizer as today). Duplicate shape entries in one cfg: keep the
  first, log a warning.

- **D2 — Entry grammar.**

  ```
  "Shape[.veget] [slope=min..max] [slope_blend=deg] [height=min..max]
                 [density=f]"
  ```

  Attributes are space-separated `key=value` tokens; every entry of a list
  that carries attributes must be quoted (NeL cfg list typing, `docs/DynFlora.md` §1).
  Unknown key / malformed value ⇒ reject that entry with a warning (same
  clean-list rule as flora entries; do not abort the cfg).

  - `slope=min..max` — degrees between the facet normal and `+Z`:
    `slope = acos(clamp(normal.z, -1, 1)) * 180/pi`.
    `0` = flat up-facing, `90` = vertical wall, `>90` = downward-facing
    overhang/ceiling, `180` = flat ceiling. Range `0..180`. Default `0..90`
    (ground + walls; overhangs require an explicit `max > 90`). Inclusive
    support.
  - `slope_blend=deg` — soft transition width in degrees, default `5` (`0` =
    hard gate). Weight is `1` inside `[min + f, max - f]` and linear from
    `0` at `min`/`max` to `1` at the inner edges, with
    `f = min(slope_blend, (max - min) / 2)`. Outside `[min, max]` weight is `0`.
    This keeps the declared range as the true support while avoiding hard
    population seams when terrain crosses the boundary.
  - `height=min..max` — root height in metres relative to the shared water
    plane: `h = instancePos.z - DynWater::planeWorldZ()`. Negative = under
    water, `0` = water surface, positive = above water. Default: omitted =
    no height restriction. When present, density is **uniform** over the
    inclusive range: weight `1` inside `[min, max]`, `0` outside (no peak,
    no falloff curve; `min == max` is a single-height slice and is warned
    against as degenerate).
  - `density=f` — positive multiplier applied to the species' stock
    `CVegetable::Density` from the tileset desc (default `1`). Implemented on
    a local copy of the desc `CVegetable` (scale `Density.Abs` and
    `Density.Rand`), never on the shared desc.

  Example:

  ```
  Veget = {
      "TR_Alga_A.veget slope=0..25 slope_blend=5 height=-3..-0.5",
      "TR_Alga_B.veget slope=0..35 height=-6..-1 density=0.8",
      "TR_Herb_A.veget slope=0..40 height=0..4",
      "TR_Palm.veget   slope=0..30 height=0..12",
      "TR_Cling.veget  slope=90..170 slope_blend=10 height=-2..8",
  };
  ```

- **D3 — Material/tileset desc remains the availability + base parameter
  source.** The tile vegetable desc resolved for the facet's
  `(biome, material, texture family)` decides which shapes are offered and
  supplies their stock `CVegetable` parameters (base density, noise,
  scale/rotation/color/bend, `DistType` lists). The `Veget` rule adds the
  slope/height acceptance and optional density multiplier on top. A shape in
  a cfg rule still plants only on facets whose resolved desc offers that
  shape.

- **D4 — Per-instance evaluation at commit time.** Do not change the worker's
  placement segmentation or store per-species placement in sector data.
  `computeVegetPlacements` keeps the existing deterministic
  `(steep texture family, water state, biome, material)` groups and 2 m
  buckets (only additive bucket height/slope bounds for cheap band
  feasibility). At `CDynVegetableBlock::createIgForDistType`:

  1. For each desc species, look up the `Veget` rule for its shape. No rule
     in unified mode ⇒ shape is not planted. (Legacy fallback path uses the
     old category whitelist filter.)
  2. Generate the candidate UVs with stock `CVegetable::generateGroup` as
     today (using the local copy with `density=` applied).
  3. Resolve each candidate with `vegetBucketResolvePosition` → exact world
     position + landing facet normal.
  4. Compute `w_slope(normal) * w_height(pos.z)` for the candidate; accept
     with a deterministic hash uniform in `[0,1)` compared to that weight.
     `w_height` is a plain `0/1` range gate; only the slope blend is
     fractional. No stock `PseudoRandom`/noise draw is consumed and no
     persistent state is used. The hash mixes the normalized shape name,
     bucket identity (cell center), and the candidate UV/index (fixed-point
     bits), so the accepted set is identical across clients/runs for the same
     mesh + cfg.
  5. Cache accepted positions/normals, then reserve exactly the accepted
     count (`reserveIgAddInstances`) and emit the instances as today. Empty
     results create no IG.
  6. Water state comes from the existing facet/group `UnderWater` flag
     (`CVegetable::UnderWater` vs `AboveWater`); the height rule sign
     matches it naturally and a species range may cross the water plane to
     plant on both sides.
  7. The stock desc `CVegetable` also carries an own angle-density modulation
     (`_AngleType`, set by `setAngleGround/Wall/Ceiling`). The cfg slope rule
     must be the sole slope control: pass `generateGroup` the angle-middle
     synthetic normal (`z = (getCosAngleMin() + getCosAngleMax()) / 2`, so
     `angleFact == 1`) when a rule governs the species. No NeL edit needed.

- **D5 — Height weighting is a uniform range gate.** No height curve, no
  peak, no sharpness/LUT. An instance at `h = pos.z - planeWorldZ()` passes
  iff `hmin <= h <= hmax`; within that interval probability is `1`
  (modulo the slope weight and density multiplier), outside it is `0`. This
  is the "even density on the range" model and directly expresses tall algae
  as e.g. `height=-3..-0.5` (uniform presence across that band, nothing
  shallower or deeper).

- **D6 — Overhang support (signed slope).** Because slope is computed from
  `normal.z` without `fabsf`, values `> 90°` address ceilings/overhangs.
  Required changes:
  - Worker placement admission (`vegetation_placement.cpp`): keep the
    existing all-3-corners Raw rule and soil/mud admission; for cliff
    materials (`Wood`/`Bark`) change "flat cliff face excluded" from the
    abs-normal test to "up-facing flat top excluded" (exclude only
    `normal.z > 0.7`, i.e. slope `< ~45.6°` top-facing). Steep walls and
    downward-facing cliff overhangs are admitted; flat upward cliff tops stay
    bare.
  - Bucket/desc family classification: keep grouping by current texture
    family (`|normal.z| < 0.7` → side texture scan, otherwise top scan) and
    water state, so existing desc resolution and bucket layout are
    untouched; verify in-engine that ceiling facets pick a sane
    texture/desc family.
  - Instance basis: `createIgForDistType` already builds the surface-aligned
    basis from the resolved facet normal; for a downward normal the local
    +Z points down (plant roots on the ceiling and extends away from it).
    Validate hanging orientation/lighting (`shade` already uses
    `max(0, normal.z)` so undersides are dark) with a probe species; if a
    species needs upright leaves or a different twist, handle it in the same
    phase (documented follow-up, not assumed).
  - Slope rules with `max <= 90` exclude overhangs; a cfg rule with
    `slope=90..180` (or e.g. `70..170`) is required to plant them.

- **D7 — No sector/chunk-cache bump.** Microvegetation placements are
  client-side derived from the extracted mesh (`m_vegetPlacements` on
  `CRegionMesh`), not persisted in the sector chunk cache; these changes
  only change cfg-driven commit filtering (and additive in-memory bucket
  bounds). Determinism of geometry and seeds is preserved.

- **D8 — Footprint.** All edits stay in dynworld-owned files:
  `ryzom/common/src/game_share/dynworld/environment_definition.{h,cpp}`,
  `vegetation_placement.{h,cpp}`,
  `ryzom/client/src/dynworld/dyn_landscape.{h,cpp}` and
  `dyn_landscape.h` bucket data, env cfgs, tests, docs. Zero NeL/shared
  engine edits.

## 2. Phases

- **P0 — Rule model + cfg parser (common, dynworld-owned).**
  Add `CVegetRule` (normalized shape name, slope min/max, slope blend,
  has-height flag, height min/max, density) and rule lookup on
  `CEnvironmentDefinition`. Parse `Veget` with the existing per-var
  nested-try pattern; keep legacy vars untouched. Implement pure helpers for
  slope angle/weight, height range gate, and shape normalization in common
  code. Unit tests: parse valid/invalid entries, defaults, duplicate
  first-wins, bad ranges/min==max warn, optional vars never abort cfg;
  weight tests (slope blend ramp, outside-range zero, height gate inside
  =1/outside=0, density parse); update/replace whitelist tests.

- **P1 — Commit-phase per-instance filtering (client dynworld).**
  In `CDynLandscape::resolveVegetDescForGroup` keep desc resolution and
  texture family/water split. In `CDynVegetableBlock::init` /
  `createIgForDistType` / `update`: replace unified-mode whitelist lookup
  with `findVegetRule`; restructure candidate generation → resolve → rule
  filter → reserve accepted count → generate instances; add local
  `CVegetable` copy for `density=` and angle neutralization; add deterministic
  hash helper; skip empty bands; update budget feasibility with bucket
  height/slope bounds (additive bucket fields filled by
  `computeVegetPlacements` or cheap per-entry bounds). Extend `dyn_vegetdump`
  / add a rule dump (`dyn_vegetrules` or dump section) showing each biome's
  rules and resolved feasibility. Update `docs/DynMicroVegetation.md` only
  after validation.

- **P2 — Overhang/signed-slope support.**
  Change cliff admission as D6, add unit tests for signed slope
  classification/overhang facets (ceiling soil, ceiling cliff material,
  upward cliff top still excluded), verify basis/orientation and texture
  family in-engine with a probe rule (`slope=90..180`) on a known overhang
  or cave ceiling. Fix any orientation/desc-family issue found here.

- **P3 — Cfg migration + in-engine tuning.**
  Migrate the five shipped env cfgs (`forest`, `jungle`, `desert`, `lakes`,
  `prime_roots`) from the three whitelist lists to unified `Veget` entries.
  Initial slope ranges mirror the old category intent with `slope_blend`:
  AboveWater/UnderWater species `slope=0..45 slope_blend=5`, Falaise species
  `slope=45..90 slope_blend=5`; height ranges authored from each biome's
  terrain/water range so `UnderWater` entries stay below the water plane and
  `AboveWater` entries above it, then tuned visually. Lakes gets the tall
  algae / shallow-water bands (e.g. range `-3..-0.5`).
  Keep all five cfgs valid with quoted entries. Rebuild client and run all
  dynworld tests (Release, direct-exe convention per
  `docs/TestEnvironmentNotes.md`); validate in-engine per biome and with
  `dyn_vegetdump` / rule debug; tune to acceptance.

- **P4 — Cleanup + documentation.**
  Remove the legacy whitelist path if shipped cfgs and tests no longer need
  the fallback (or mark it clearly as deprecated fallback and strippable
  after validation). Consolidate findings in `docs/DynMicroVegetation.md`
  (system doc): new cfg schema, slope/height semantics, soft `slope_blend` ramp,
  uniform height range, overhang rule, tall-algae band, debug commands,
  validation history. Keep this plan doc as history with no inbound
  references once finalized.

## 3. Acceptance criteria

1. With a cfg containing only legacy whitelists (no `Veget`), behavior is
   identical to today; all shipped cfgs migrated to `Veget` contain no
   `VegetAboveWater` / `VegetUnderWater` / `VegetFalaise` vars.
2. A `Veget` rule only plants on instances inside its slope support and
   inside its height range (weight 0 outside); inside the height range every
   accepted candidate has the same density weight (uniform, no peak curve);
   a species with `slope_blend > 0` has a reduced count in the blend margins
   and zero beyond the range; a `slope=0..90`-max rule never plants on a
   downward overhang.
3. Lakes tall-algae entries plant only with roots in their configured
   shallow-water band (no instances at a deeper/shallower bed for that
   shape); underwater instances still use the underwater render state, and
   a species range crossing the plane produces instances on both sides with
   the correct state.
4. `density` scales instance counts linearly; `height=min..max` is inclusive
   and produces a uniform instance distribution across the band (statistical
   unit test over a lattice).
5. Same voxel mesh + same cfg ⇒ bit-identical accepted instance sets across
   two runs/clients (deterministic hash, no RNG drift); re-extraction after
   an unrelated voxel edit replants unchanged buckets identically.
6. With overhang support enabled, a ceiling/overhang facet can be planted by
   a rule covering `>90°` slope; flat upward cliff-material tops remain bare;
   orientation/lighting is visually validated.
7. A malformed rule (bad key/value, bad range, duplicate shape) warns and
   skips only that entry and never aborts environment cfg load.
8. Debug dump reports the effective rules per biome; all dynworld test suites
   pass; client builds; in-engine validation per biome completed; zero
   shared/NeL edits and no chunk-cache version bump.

## 4. Risks / notes

- The uniform height gate has a hard cutoff at `height min/max`; if terrain
  visibly steps across a boundary, an optional height-edge blend can be
  added later (same linear ramp idea as `slope_blend`), not in initial scope.
- Desc species availability still gates what can appear on a material: a
  cfg rule naming a shape not offered by that material's resolved tileset
  desc plants nothing there (debug dump makes this visible). Revisit only
  if cfg-authoritative species membership is wanted later.
- Overhang appearance (basis twist/lighting/texture family) is the least
  certain piece; P2 validates it with a probe rule before authoring overhang
  species.
- Candidate filtering runs only on commit/band creation (2 m buckets, small
  instance counts); accepted positions are cached so resolve is not repeated
  for generation. Budget feasibility uses bucket bounds to avoid generating
  obviously empty bands.

## 5. Progress notes

- 2026-12-24: P0-P3 implemented, all 16 dynworld test executables green
  (Release, direct-exe, deployment DLL dir on PATH), `ryzom_client` builds
  clean, and the five shipped env cfgs migrated to `Veget` rules. P4 docs
  consolidated in `docs/DynMicroVegetation.md`; legacy whitelist path kept as
  a deprecated fallback (strippable once no cfg depends on it). Remaining
  before closing: in-engine visual validation per biome (height bands,
  overhang/ceiling orientation + lighting with a `slope=90..180` probe rule,
  texture-family sanity) and cfg tuning based on that validation. `dyn_vegetdump`
  reports the effective per-biome rules for that check.
- 2026-12-29: design revision after in-engine validation (Ju_HerbeHauteA
  planting its 4x-tall ceiling desc variant on flat ground): the cfg slope
  attributes are dropped (`slope=`/`slope_blend=` are now rejected as unknown
  keys) and slope placement returns to the stock desc angle modulation
  (`generateGroup` with the real bucket normal, as in `CPatchVegetable`),
  which also restores the ground/ceiling disambiguation of same-name desc
  entries. The uniform height gate and the density multiplier are kept. Stock
  `IntersectWater` is emulated for buckets straddling the water plane (their
  instances render without the ZSort distance fade). Knowledge consolidated
  in `docs/DynMicroVegetation.md`.
