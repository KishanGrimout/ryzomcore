# DynMicroVegetation

Client-side microvegetation (small flora: grass tufts, flowers, twigs) planted
on **soft soil** surfaces of the dynworld voxel terrain. Reuses the **stock NeL 3D
vegetable system** (`CVegetableManager` + tile-bank `.veget` data) unchanged;
the dynworld-specific work is the placement engine, the sector-block lifecycle,
and the commit-budget policy.

## What it is

- Pure **client visual**: no server/state involvement, no protocol. Deterministic:
  same voxel data ⇒ identical vegetation on every client.
- Distinct from `Voxel::Object` flora (mapgen-planted trees/bushes rendered via
  `CDynInstanceGroupUser`, `dyn_instance_group_user.cpp:113-162`); the soft-soil
  filter keys on `Raw` soil materials only so the two pipelines never overlap.
- Renders through the stock vegetable path under the GL3 driver (vegetable VP
  alpha, ZSort fade pass). The dyn landscape renders the manager with
  `textureDLM = nullptr` (no dynamic lighting of vegetables).

## Data flow

```
voxel edit / sector (re)extraction
  └─ async worker (dyn_landscape_user.cpp:142 soil table, :207 placement)
       m_soilIds = DYNWORLD::buildSoftSoilTable()        (main thread; needs CMaterialLibrary)
       DYNWORLD::vegetPlacementsFromMesh(sectorId, lod, soilIds, decodedMesh, regMesh)
         └─ computeVegetPlacements (vegetation_placement.cpp)   [pure data, no NL3D]
              soft-soil filter → surface groups → 2 m buckets → placements
              stored on regMesh->m_vegetPlacements (world-space, deterministic seeds)
  └─ main thread, per frame: CDynLandscape::updateVegetableBlocks(refineCenter)
       structural sync vs m_regionsList (lod 0/1 only) → create/erase CDynVegetableBlock
       band walk (4 dist bands × 10 m) → CVegetableManager IG create/delete
       commit budgets: shared g_maxVegetCommit=256, near pool 2×256
  └─ CDynLandscape::render → stock CVegetableManager render (VP pyramid,
       ZSort blend layers)
```

Placement is computed **only for LOD0/LOD1** meshes; LOD2 (far 350 m box) never
plants (`dyn_landscape_user.cpp:66-68`).

## Key rules and invariants

### Plantable-surface rule (soil + mud + cliff, water-state/falaise split)

A facet is plantable **iff** all three corners are `Raw`, share one
`(material, biome)`, and the material is plantable for the biome
(`vegetation_placement.cpp`): the biome's default soil, its default mud, or
a cliff-face material (`Wood`/`Bark`, the mapgen ground materials).
`buildVegetSurfaceTable` fills the per-biome table from the material library
(main thread only, captured by the mesh worker command); the legacy
`buildSoftSoilTable` + soil-only `computeVegetPlacements` overload remains
for tests and old callers. Everything else (rock, water tops, mixed-facet
boundaries) stays bare.

Each plantable facet is then classified into a surface group by
**(steepness, water state)**:

- steep (`|normal.z| < 0.7`, the renderer's ~45.6° side-texture threshold,
  `region_mesh.cpp`) → `Falaise` category;
- flat → `AboveWater` or `UnderWater` by the facet centroid against
  `DynWater::planeWorldZ()` (0.25 m = half a voxel above sample 0, so a
  facet at z=0 classifies as submerged);
- flat cliff-material facets are **not** plantable when up-facing (a cliff
  top is not a cliff face): only facets with `normal.z > 0.7` are excluded;
  downward-facing flat ceilings (`normal.z < -0.7`, signed slope 180°) and
  overhangs are admitted into the normal groups and governed by the signed
  slope rules (`Veget`, below).

Groups are keyed by (category, water state, biome, material) and clustered
into 2 m cells as before; see "Water-state split and falaise whitelists"
below for how the groups are planted.

### Vegetable data source per biome (environment-cfg banks)

The tile→desc resolution is **per-biome and uniform** — every biome resolves
through the same pipeline, jungle included
(`CDynLandscape::resolveVegetDescForGroup`, `dyn_landscape.cpp`):

1. The **biome's ecosystem bank** — a dedicated `CTileBank` per environment,
   loaded by `CDynLandscape::loadVegetSideBanks()` (called from `flushTiles`)
   from the file the environment cfg declares in `VegetBank`
   (`code\ryzom\common\data_leveldesign\dynworld\environments\*.cfg`):
   forest → `jungle.smallbank` (no dedicated forest bank in the shipped
   data), jungle → `jungle.smallbank`, desert → `desert.smallbank`, lakes →
   `lacustre.smallbank`, roots → `primes_racines.smallbank`. Tile match
   reuses the `bindSet` name-prefix rule against the material's texture base
   names (same case-sensitivity; first tileset with a non-empty desc wins).
   The banks are desc-only: no texture is ever loaded from them (the main
   `TileBank` — the newbieland sheet the dyn continent reuses — stays the
   only texture source). Season support: the session postfix recorded by
   `CDynLandscapeUser::postfixTileVegetableDesc` (applied to the main bank
   by the continent selection just before `flushTiles`) is applied per
   tileset via `applyVegetSeasonPostfix` — the postfixed `.vegetset` is used
   only when it resolves on the search paths, the base file is kept
   otherwise (a missing file would yield an empty desc and silently unplant
   the tileset).
2. No fallback to the main bank: a group with no non-empty desc in its
   biome's bank plants nothing (`CDynVegetableBlock::init` skips it).

Why dedicated banks exist: the dyn continent reuses the **newbieland sheet,
whose ecosystem is jungle** — the main bank holds only jungle tilesets, so
desert/lakes (and roots, whose `Humus` binds `PR-mousse*`) resolved to tiles
with no vegetable desc there and `CDynVegetableBlock::init` skipped their
whole groups (2026-11-14 root cause of "only jungle has veget"). The
uniform per-biome pipeline (jungle declaring its own bank) replaced the
earlier main-bank-first special case (2026-11-15). Data
sources: `desert_bank.bnp`/`desert_vegetables.bnp`/`desert_vegetable_sets.bnp`
and lacustre equivalents (already in the sandbox data dir); prime roots has
**no BNP** — it mounts from `pipeline/install/primes_racines_{bank,
vegetables,vegetable_sets}` (added to `PreDataPath` in
`pipeline/client_dev/local/client.cfg`). Banks live in `CDynLandscape`
(`m_vegetSideBanks`, keyed by biome id) and must outlive the vegetable
blocks (entries store desc pointers into them); reload releases the blocks
first.

### Lakes SawDust data source and water-state mix (2026-12-20)

At this revision (2026-12-20) microvegetation had **no water-state split**: the placement
engine groups facets by `(biome, material)` only
(`vegetation_placement.cpp`), `resolveVegetDescForGroup` returns one desc per
`(biome, material)` group, and `CDynVegetableBlock::createIgForDistType`
creates every species from each dist-type list with
`CVegetable::AboveWater` / `CVegetableUV8()` unconditionally
(`dyn_landscape.cpp`). Dry shore facets and submerged lakebed facets therefore
share the same `.vegetset`, and submerged instances are also placed in the
above-water ZSort layer.

Concrete chain for the lakes (`lakes.cfg` -> `saw_dust.cfg` ->
`lacustre.smallbank` -> `.vegetset` -> `.veget`):

1. `code/ryzom/common/data_leveldesign/dynworld/environments/lakes.cfg`:
   `DefaultSoil = "SawDust"`, `VegetBank = "lacustre.smallbank"`,
   `VegetAtlas = "microveget_tryker.dds"`, `VegetAtlasQuarter = 2`.
2. `.../materials/saw_dust.cfg`: `Env:Lakes` texture base names in order:
   `y-sable-marin`, `y-plages` (raw `Type = "Raw"` soil material).
3. `pipeline/install/lacustre_bank/lacustre.smallbank` (12 tilesets, 2324
   tiles): name-prefix resolution against the bank's tile diffuse names.
   - `y-sable-marin`: 10 tiles (index 1615-1624) match the prefix but **no
     tileset references them** (`getTileXRef` leaves `tileSetId = -1`), so the
     resolver's bounds check skips them.
   - `y-plages`: 70 tiles (index 865-934, transitions/tile128/tile256) belong
     to tileset 1, whose vegetable desc file is `Tryker_Plage.vegetset`. It is
     the first owned tile with a non-empty desc, so **all lakes SawDust
     surfaces resolve to `Tryker_Plage.vegetset`**.
4. `pipeline/install/lacustre_vegetable_sets/tryker_plage.vegetset` (base and
   `_sp`/`_su`/`_au`/`_wi` files all carry the identical shape list):
   `TR_Egg`, `TR_Palm`, `TR_Crabeye`, `TR_Fantom`, `TR_Oursin`,
   `TR_Alga_A`, `TR_Herb_B`, `TR_Alga_B`, `TR_Bivalve`, `TR_Seastar`,
   `TR_Compostel`, `TR_Tortelloni`, `TR_Herb_A`, `TR_cucumber`,
   `TR_rozo_A`, `TR_Rozo_B` (the serialized list contains duplicate shape
   entries). This shore/beach set deliberately mixes land shapes (palm,
   herbs, rozo, fantom) with clearly marine-named shapes (algae, bivalve,
   seastar, cucumber, `TR_Oursin`, `TR_Compostel`, `TR_Tortelloni`,
   `TR_Egg`, `TR_Crabeye`), which is why lakes visibly mix ground and
   underwater vegetation both above and below the water plane.
5. Shapes: `pipeline/install/lacustre_vegetables/TR_*.veget`; atlas:
   `pipeline/install/lacustre_maps/microveget_tryker*.dds` (merged-atlas
   quarter 2).

The full lacustre family -> tileset desc map (bank order is not the order of
this table; one tileset per texture family in this bank) is: `y-racines` ->
`Tryker_Racines`, `y-plages` -> `Tryker_Plage`, `y-constructible` -> empty
desc, `y-fondmarin2plages` / `y-fondsmarin` / `y-mousse_marine` ->
`Tryker_FondMarin`, `y-marecages` -> `Tryker_Marais`, `y-parois-marines` /
`y-iles-marine` -> `Tryker_ParoieMarine`, `y-bassesiles` ->
`Tryker_VegetHaute`, `y-moussey` -> `Tryker_HerbeMousse`, `y-iles` ->
`Tryker_Falaise`; `y-sable-marin` is unreferenced (no tileset). Of these,
only `Tryker_Plage` is selected for lakes `SawDust` today. Shape content:
`Tryker_Racines` = mushrooms/lichens/leaves, `Tryker_Marais` = swamp
plants/branches/carnivore/tuba, `Tryker_FondMarin` and
`Tryker_ParoieMarine` = marine-only, `Tryker_HerbeMousse` / `Tryker_Falaise`
= moss/flowers/herbs, `Tryker_VegetHaute` = trees.

Implemented since (2026-12-21): the per-category species whitelists described
below — see "Water-state split and falaise whitelists (2026-12-21)".

### Water-state split and falaise whitelists (implemented 2026-12-21)

> Superseded by the unified per-shape `Veget` rules (2026-12-24, below) for
> all shipped environments. The three whitelist vars remain only as a
> deprecated compatibility fallback for cfgs that declare no `Veget` list
> (strippable once no such cfg remains); their group/desc-resolution
> classification stays in use as the desc-family split.

The microvegetation commit now splits every surface group by water state and
steepness and filters the planted species through per-environment cfg
whitelists, all in repo-tracked `environments/*.cfg` (no stock NeL/data file
is modified):

- **Cfg schema** — each environment may declare `VegetAboveWater`,
  `VegetUnderWater` and `VegetFalaise` shape lists. Presence of **any** of
  the three vars enables whitelist mode for that environment: each category
  only plants the listed shapes, and an absent or empty list plants nothing
  for that category. With **no** var at all the legacy unfiltered behavior
  applies. Matching is case-insensitive and tolerates the optional `.veget`
  suffix (`CEnvironmentDefinition::allowsVegetSpecies`).
- **Whitelist category is selected water-state first**: a submerged facet
  (flat **or** steep) uses `VegetUnderWater`, a dry steep facet
  `VegetFalaise`, a dry flat facet `VegetAboveWater`. A submerged cliff
  therefore plants underwater species even though its desc resolved through
  the falaise side-texture lists.
- **Desc resolution mirrors the renderer**
  (`CDynLandscape::resolveVegetDescForGroup(biome, material, category)`):
  falaise (steep) facets scan the material's `m_texturesSides` first, flat
  facets `m_textures` first, with `m_texturesTop` as last fallback — so the
  vegetable desc comes from the same texture family the facet renders with.
  The tile match is now case-insensitive with bindSet's next-char `'\0'`/`-`
  guard, which fixes the Roots `pr-*` vs `PR-*` case mismatch (Wood/Bark
  previously resolved no desc) and nested base names (`f-desert` vs
  `f-desertalternatif`).
- **Commit** (`CDynVegetableBlock`): entries carry the group's category,
  water state and environment def. `createIgForDistType` filters each
  dist-type species list through the whitelist and plants submerged groups
  with `CVegetable::UnderWater` (above-water ZSort layer otherwise).
  Groups whose desc offers no allowed species are skipped entirely (no sort
  block, no commit budget); the `update()` band budget counts only bands
  with at least one allowed species.
- **Shipped lists** (list sizes above/underwater/falaise): forest 19/8/8,
  jungle 19/8/8 (jungle bank: Humus→ForetSol/top + Terre/sides, Mud→Marais,
  Wood→PlateauFalaise/top + FalaiseCrevasse/sides), desert 6/4/6 (SawDust→
  Fyros_Desert, Mud→DesertOasis, Wood→Fyros_Falaise), lakes 6/17/6 (the
  shared Tryker_Plage desc splits into land species above water and marine
  species underwater, plus FondMarin/ParoieMarine underwater; dry Wood
  cliffs resolve to the all-marine ParoieMarine desc so they stay bare),
  prime_roots 14/18/13 (Humus→moussespongieuse/top + moussesol/sides,
  Wood/Bark→souche; Mud has no Roots texture set so submerged flat facets
  stay bare). All lists are the union of the species of the descs each
  category can resolve for that biome — trim them in the cfg to taste.
- **Tests**: `test_dynworld_environment_definition.cpp`
  (`VegetSpeciesFiltersAreOptional`/`AreParsed`,
  `ShippedEnvironmentCfgsHaveVegetSpeciesFilters` pins the list sizes and
  the lakes land/marine split) and `test_dynworld_vegetation.cpp`
  (water-state/falaise classification, mud/cliff admission, legacy
  overload stays soil-only).

### Unified per-shape placement rules (implemented 2026-12-24)

The per-category whitelists are replaced by one quoted `Veget` rule list per
environment cfg (`ryzom/common/data_leveldesign/dynworld/environments/*.cfg`,
parsed by `CEnvironmentDefinition`, model `CVegetRule`). Every species is
bound to an explicit signed slope range and an optional root-height range
relative to the shared water plane; shapes absent from the list plant
nothing when `Veget` is declared.

- **Cfg grammar.** `"Shape[.veget] [slope=min..max] [slope_blend=deg]
  [height=min..max] [density=f]"` - space-separated `key=value` attributes,
  shape matching case-insensitive and suffix-optional (same normalizer as
  the whitelist). List entries carrying attributes must be quoted (NeL list
  typing, `docs/DynFlora.md` § 1). Defaults: `slope=0..90`,
  `slope_blend=5`, `height` absent = unrestricted, `density=1`. Malformed
  entries (unknown key, bad number/range, `slope` outside `0..180`,
  `slope min > max`, `height min > max`, `density <= 0`) warn and skip only
  that entry; duplicate shapes keep the first and warn; degenerate
  `slope min == max` or `height min == max` are accepted with a
  single-angle/single-height-slice warning. No cfg load is aborted.
- **Slope (signed).** `slope = acos(clamp(normal.z, -1, 1)) * 180/pi`
  degrees between the landing facet normal and `+Z`: `0` = flat upward,
  `90` = vertical wall, `>90` = downward overhang/ceiling, `180` = flat
  ceiling. The declared inclusive range `[min, max]` is the true support
  (outside = weight `0`). `blend = min(slope_blend, (max - min) / 2)`:
  weight ramps linearly inward from `0` at each declared edge to `1` at the
  inner edges and is `1` in between; `slope_blend = 0` is a hard `0/1` gate.
  Slope comparisons carry a `1e-4°` tolerance so boundary facets stay
  inclusive despite trig/acos rounding (and single-angle slices remain
  reachable). Rules with `max <= 90` never plant overhangs.
- **Height (uniform water-relative gate).** `h = instancePos.z -
  DynWater::planeWorldZ()` in metres: negative underwater, `0` at the water
  surface, positive above. When `height=min..max` is present the weight is
  `1` inside the inclusive range and `0` outside (uniform density, no
  peak/falloff curve); absent means no height restriction. A species whose
  range crosses `0` plants on both sides, with the water state still coming
  from the surface group's `UnderWater` flag (`CVegetable::UnderWater` vs
  `AboveWater`).
- **Density multiplier.** `density=f` scales a local copy of the desc
  `CVegetable` (`Density.Abs`, `Density.Rand`, and positive `MaxDensity` by
  `f`); the shared desc is never mutated. It is linear in generated count
  (the manager global density still applies afterwards).
- **Commit-time per-instance evaluation.** `CDynVegetableBlock::init`
  resolves the per-band desc list and skips buckets whose additive
  `ZMin/ZMax` and signed `SlopeMinDegrees/SlopeMaxDegrees` bounds cannot
  overlap any rule (`vegetRuleOverlapsRanges`). `createIgForDistType`
  resolves each band's species through `findVegetRule` (desc must also
  offer the shape), copies the `CVegetable`, applies `density=`, neutralizes
  the stock `CVegetable` angle-density modulation by calling
  `generateGroup` with a synthetic normal whose `z` is the species'
  `(getCosAngleMin() + getCosAngleMax()) / 2` (so `angleFact == 1` and the
  cfg slope rule is the sole slope control), then for each generated UV
  resolves the exact landing position/facet normal with
  `vegetBucketResolvePosition`, computes
  `weight = evaluateVegetRuleWeight(rule, normal, pos.z - waterZ)`, and
  accepts fractional weights by comparing against a deterministic hash in
  `[0,1)` mixing the normalized shape name, bucket center, candidate index
  and UV. No RNG/manager state is consumed. Accepted positions/normals are
  cached; `reserveIgAddInstances` reserves exactly the accepted counts and
  empty results create no IG or consume commit budget. This preserves the
  existing group/bucket layout, texture-family/water split and sector-cache
  data format (no chunk-cache version bump).
- **Overhang/ceiling support.** `computeVegetPlacements` keeps the
  `fabsf(normal.z) < 0.7` desc texture-family split and water-state group
  split, but records signed slope bounds per bucket and admits
  cliff-material facets unless they are up-facing flat tops
  (`isCliff && normal.z > 0.7`). Downward ceilings and overhangs can
  therefore be planted by rules covering `>90°`; instance basis is built
  from the resolved landing facet normal (local `+Z` points down for a
  ceiling). Flat ceiling facets still resolve descs through the top/non-side
  family (unchanged classification); visual orientation/lighting of ceiling
  instances needs in-engine check with a `slope=90..180` probe rule.
- **Legacy fallback.** If an environment cfg declares no `Veget` var at all
  (and no whitelist vars), the unfiltered legacy behavior remains; if it
  declares only the old `VegetAboveWater`/`VegetUnderWater`/`VegetFalaise`
  lists, the legacy category whitelist path stays active unchanged. If
  both `Veget` and whitelist vars are present, `Veget` wins and a warning
  notes the ignored lists.
- **Shipped cfg migration.** All five shipped cfgs (`forest`, `jungle`,
  `desert`, `lakes`, `prime_roots`) now declare `Veget` and no legacy
  `Veget*` lists. Initial rules mirror the former category membership:
  above-water-only species `slope=0..45 height=0..1000` (or `0..90
  height=0..1000` where the old dry support included steep facets);
  falaise-only `slope=45..90 height=0..1000`; underwater-only `slope=0..90
  height=-1000..0`; species present in all / mixed underwater+falaise
  categories `slope=0..90` without height (a single rectangle cannot
  express every legacy union exactly; tune per biome as needed). Lakes tall
  algae (`TR_Alga_A..D`) use the shallow band `slope=0..30 height=-3..-0.5`.
  Values are starting points for visual tuning, not immutable legacy pins.
- **Debug.** `dyn_vegetdump` now logs the effective placement rules per
  biome before the material/desc resolution dump: `unified Veget rules=N`
  plus one line per rule (`shape`, `slope`, `slope_blend`, `height` or
  `any`, `density`), or `LEGACY whitelist mode` with the filter counts.

### Merged microveget atlas (one stage-1 texture for all biomes)

Vegetable shapes carry Tex0 UVs of **their ecosystem's atlas** (each
per-ecosystem atlas is an independent 512x512 DXT5 texture:
`MicroVeget_Jungle`/`_Fyros`/`_Tryker`/`_prime_roots`, in
`*_maps.bnp` / `primes_racines_maps`). The stock `CVegetableManager` binds
**one** stage-1 texture for the whole render pass
(`_VegetableMaterial.setTexture(1, …)`, set once by `loadTexture`), so a dyn
session — which plants all ecosystems at once — cannot work with the
sheet-driven single atlas: the dyn continent sheet says
`microveget_jungle.tga`, and after the side-bank fix desert/lakes/roots
plants (`Fy_*`/`Tryker_*`/`Pr_*` shapes) rendered **jungle-atlas texels**
(2026-11-14 user report: "desert plants look wrong — mesh or uv mapping";
the shapes themselves are fine, the UV→texture pairing was wrong).

Fix (two halves, both dyn-side, no NeL core change):

1. **Composite texture** — `CMicroVegetDynAtlasTexture`
   (`dyn_landscape.cpp`): an `ITexture` that composes the ecosystem
   atlases declared by the environment cfgs (`VegetAtlas` +
   `VegetAtlasQuarter`) into one 2x2 1024x1024 RGBA texture at `doGenerate`
   time (raw-row `blit` quarters; `buildMipMaps` precomputed). Installed by
   `CDynLandscape::loadDynVegetableAtlas()` (called from
   `dyn_continent.cpp`; falls back to the stock season-postfixed
   `loadVegetableTexture` when a source is missing or none is declared).
   Sources resolve via
   CPath: jungle/desert/lacustre from the legacy bed BNPs, prime roots
   from `pipeline/install/microveget_dyn/microveget_prime_roots.dds` (a
   deployment-local COPY — the whole `primes_racines_maps` dir must not
   be mounted: its `fy_nothing.dds` bytes differ from `desert_maps.bnp`'s
   and would shadow the bed's, verified 2026-11-14).
2. **Shape UV remap** — `CDynLandscape::ensureVegetShapeAtlasRemap(shape,
   biome)`: scales the cached `CVegetableShape::VB` Tex0 of every shape of
   a group's desc into its biome's quarter (uv = quarterMin + uv·0.5)
   BEFORE the first IG of that shape compiles (Tex0 is copied into the
   vegetable VBs at compile time). Biome→quarter comes from the
   environment cfgs (`VegetAtlasQuarter`): forest+jungle → 0/top-left
   (jungle atlas, stock Matis), desert → 1/top-right (fyros), lakes →
   2/bottom-left (tryker), roots → 3/bottom-right (prime roots); quarter
   index → min UV = `dynVegetQuarterMinUV` in `dyn_landscape.cpp` (v axis:
   the GL3 driver uploads bitmap rows without a vertical flip, so v=0 is
   the first stored row both when composing and
   when remapping). Idempotent per shape name (record in
   `m_vegetShapeAtlasQuarter`, mutable cache); cross-quarter reuse of one
   shape name warns once and keeps the first quarter. The remap is gated
   on the composite being actually installed
   (`m_vegetMergedAtlasInstalled`): under the stock fallback the shapes
   keep their full-range UVs (remapping quarters into a single
   512x512-atlas was the 2026-11-14 "jungle shows desert texels" bug).

**Season support (2026-11-14, user request after merged-atlas sign-off
"desert and jungle look OK")**: the composite is season-aware —
`loadDynVegetableAtlas(uint8 season)` (0..3 = spring/summer/autumn/winter,
>= 4/0xFF = base) names the season-postfixed source variants
(`…_Sp/_Su/_Au/_Wi.dds`, same convention as `CSeasonFileExt`); a missing
seasonal variant falls back to that quarter's BASE (one-shot warning).
`CDynContinent::select` re-runs `complete=true` on a mid-session season
change (continent_manager.cpp), which reinstalls the composite for the new
season. The quarter layout is season-independent, so the per-shape
`m_vegetShapeAtlasQuarter` remap records (and already-compiled Tex0s)
stay valid across season changes — no remap reset needed. All four
ecosystems ship all four seasonal variants (`MicroVeget_*` in the
jungle/desert/lacustre `*_maps.bnp`s, `microveget_prime_roots_*` loose in
`primes_racines_maps`).

Consequences/limits: season is fixed per complete continent select — like
the stock client, no instant atlas swap outside a re-select. Mip level n
blends quarter texels at quarter borders (no gutters) — only visible as
slight distance bleeding at quarter edges.

The remap model was verified against the binary format (2026-11-14,
offline decode of the loose `PR_*.veget` shapes): Tex0 in a shape's VB is
**full 0..1 ecosystem-atlas UV space** (not pre-quarter space), scattered
across all four quadrants of the source atlas; the `.veget` layout is
`CVegetableShape::serial` (ver 1, 4 NELID checks + 4 bools + BendCenterMode
sint32) + `CVertexBuffer::serial` ver 2 with header ver 3
(`SerialOldPreferredMemory` on in the producing build) + subset ver 2
(8-byte UVRouting); shapes parse byte-exact.

### Seed determinism

Bucket index + per-bucket seed derive from sector geometry only (world-space
bucket coordinates); the RNG is re-seeded per bucket, so re-extraction after a
voxel edit replants untouched buckets identically ("planting is deterministic"
— user sign-off 2026-11-13). See `vegetation_placement.cpp` header comment.

### Band-walk reference point = alpha reference point

The band distance classification must use the **same** center as the VP alpha:
`View.refinePos()` (the player, 3rd person) — not `MainCam.getPos()`. Stock
does the same (`CLandscape::refine`, `landscape.cpp:739`; alpha at
`:1829`). Mixing the two was the "fading missing"/pop root cause.
Block classification uses `CVegetBucket::SurfaceCenter` (area-weighted
centroid, real z), **not** `Center` (z=0) — the inflated band distance of
z=0 centers caused the close-pop bug. `Center` is unchanged so layout
sizes stay bit-identical.

### Block lifecycle decoupled from sector-transition factor

Blocks are created when the mesh is inserted into `m_regionsList` and erased
only when it leaves it (recreated on pointer change = re-extraction). Deliberately
**not** gated on `m_displayFactor`: a factor gate makes vegetation pop in after
the terrain is visible and vanish at fade-out start. Same-lod voxel edits
then do erase+create+fill in one commit window (see budgets).

### Lock / fast-floor discipline

Every block batch create/delete runs inside
`OptFastFloorBegin() … _VegetableManager->lockBuffers() … unlockBuffers() …
OptFastFloorEnd()`. `generateInstance` is main-thread only (VB allocator state).

### Commit budgets (`dyn_landscape.cpp`)

- Shared per-frame pool `g_maxVegetCommit = 256` IG creates (knob via
  `dyn_vegetbudget <n>`), consumed near-first (blocks sorted by distance to the
  view center — reused static buffer, main thread only).
- **Near pool** `nearBudget = 2 × 256` for blocks within
  `NL3D_VEGETABLE_DEFAULT_DIST_MAX` (60 m): a freshly (re)created near block
  fills completely in its creation frame, so erase+create+fill is atomic
  pre-render — kills the voxel-edit vegetation blink.
- Worst case (full 16 m sector = 64 buckets × 4 bands = 256 IGs) fits one
  near-pool frame.
- Budget-starved entries retry next frame (all-or-nothing per entry per band).

### Lighting (v1)

White ambient; diffuse shade from the landing facet slope; water state
`AboveWater`. `blendDistMax = (distType+1) × 10` (stock spatial alpha;
a "late-create fade" shift was tried and disabled — tombstone comment in
`createIgForDistType`).

## The stock manager (untouched except noted)

- Created in the `CLandscape` ctor (`nel/src/3d/landscape.cpp:230`) with VB
  quotas Unlit 50000 / Lighted 5000 AGP vertices (`landscape_def.h:57-58`);
  `CDynLandscape` inherits it, releases its blocks before the base dtor.
- Measured steady state at default density: ~14 clip blocks ≈ 3780 faces ≈
  ~8k AGP verts — ~16% of the Unlit quota (~6x headroom).
- No engine-side change remains (2026-11-14 footprint strip): the
  `NL3D_VegetFadeSlopeScale` knob and the `getVegetProbeState`/
  `updateSortBlockForIg` helpers were removed from
  `nel/src/3d/vegetable_manager.{h,cpp}` and
  `vegetable_blend_layer_model.cpp` (stock files again); the merged-atlas
  hook goes through a dyn-side `dynamic_cast<CDynLandscapeUser*>` in
  `dyn_continent.cpp` instead of a `u_landscape.h` virtual. Sort-block
  refresh uses the stock public `CVegetableSortBlock::updateSortBlock`
  (same idiom as `CDynVegetableBlock`).

## Species previews

Offline-rendered contact sheets of the microvegetation shapes referenced by the
environment cfgs (grouped by the former `VegetAboveWater` / `VegetUnderWater` /
`VegetFalaise` category lists; now migrated to `Veget` rules) plus the shipped
shapes not listed in any list:
`docs/microveget_previews/index.html` (see `forest.png`, `jungle.png`,
`desert.png`, `lakes.png`, `prime_roots.png`, `unlisted.png`). Rendered from
the `.veget` shape meshes with each biome's ecosystem atlas; not in-engine
screenshots.

## Live config

`ClientCfg.MicroVeget` / `MicroVegetDensity` work unchanged for the dyn
landscape: the stock toggle path (`main_loop_utilities.cpp:167-196`,
`continent_manager.cpp:245-256`) calls `enableVegetable` /
`setVegetableDensity`, both forwarded through `CDynLandscapeUser`.

## Debug command catalog (client console)

| Command | Effect |
|---|---|
| `dyn_veget [0|1]` | Toggle microvegetation. Disable releases all blocks (frees VB space) via `CDynLandscape::setVegetableActive`; re-enable recreates via the structural sync. No arg = flip. |
| `dyn_vegetdensity <pct>` | Set density % (forwards to `setVegetableDensity`); no arg prints current. |
| `dyn_vegetdump` | Per-block inventory (`block lod=… sector=(…) center=… entries=… igs=…`) + global state. Also logs the effective per-biome placement rules (unified `Veget` rules or legacy whitelist mode/counts), then the material/env desc binding (main-bank tile + tileset, "side-bank vegetDesc OK", or "no vegetDesc"). |
| `dyn_vegettest` | Synthetic ~30-instance patch at the player feet (probe path, kept). |
| `dyn_renderveget` | Render toggle for the whole vegetable pass. |
| `dyn_vegetseason <0-3|255>` | Force the merged atlas season variant (0=Sp 1=Su 2=Au 3=Wi, 255=base). Only swaps the veget atlas; tile colors etc. still follow the session season. |
| `dyn_vegetbudget <n>` | Set `g_maxVegetCommit`. |
| `dyn_vegetstats` | Render state + dyn-side block inventory (blocks/entries/IGs) + last-frame face count. |

Known removed: `dyn_wireframe` — driver-level polygon-mode switching corrupts
GL3 render state after one frame; **do not re-add** (tombstone comment in
`dyn_landscape_user.cpp`). `dyn_vegfade` — fade-slope A/B knob, removed with
its `NL3D_VegetFadeSlopeScale` engine knob in the 2026-11-14 footprint strip
(the A/B verdict stands: the VP alpha path is live).

## Validation history

All 13 dynworld test suites green (2026-11-13, direct-exe Release run);
regression tests in `game_share_test/test_dynworld_vegetation.cpp`.

### 2026-11-14 — desert/lakes/roots vegetation missing (side-bank fix)

User report: only jungle had vegetation; desert and lakes stayed bare (prime
roots too). Root cause (§ "Vegetable data source per biome" above): the dyn
session loads only the jungle ecosystem bank (newbieland sheet →
`Ecosystem = jungle.ecosystem` → `jungle.smallbank`), and the soft-soil
materials of the other biomes bind tiles that live in other ecosystems'
banks — `SawDust` desert/lakes → `f-desert*` / `y-sable-marin` (desert/
lacustre banks), `Humus` roots → `PR-mousse*` (primes_racines bank). In the
jungle bank those groups resolved to tiles with **no vegetable desc**
(proof in the 2026-11-13 20:18 `dyn_vegetdump`: `material 'Humus' env=0/1
-> tile 1573 … OK` vs `material 'SawDust' env=2/3 -> tile 523/1615 tileset
'<no tileset>' EMPTY/MISSING`), so `CDynVegetableBlock::init` skipped them.
The placement engine was never at fault.

Fix: per-biome side banks (see the section above) + `dyn_vegetdump`
resolution reporting. All 13 dynworld test suites green (2026-11-14,
direct-exe Release run); client build green. In-engine validation: pending
user sign-off (expect desert/lakes to plant `Fyros_*`/`Tryker_*` flora and
roots `Pr_*`/`PR_*` flora; jungle unchanged).

### 2026-11-14 — desert plants wrong texels (merged atlas fix)

Follow-up after the side-bank fix: user validated in-engine that
desert/lakes now plant, but reported (1) desert **plants** look wrong
("mesh or uv mapping" — confirmed: the plants, not the terrain) and
(2) lakes sawdust unreachable (blocked by wall/cliff — separate issue).
Root cause of (1) (§ "Merged microveget atlas"
above): the manager's single stage-1 texture was the sheet's
`microveget_jungle.tga` atlas, so the newly planted non-jungle shapes
sampled jungle texels. Fix: `CMicroVegetDynAtlasTexture` (2x2 composite of
the four ecosystem atlases) + `ensureVegetShapeAtlasRemap` per-biome UV
remap at first shape use. Build green, all 13 dynworld test suites green
(2026-11-14, direct-exe Release run). In-engine validation pending: expect
correct per-ecosystem plant texels (jungle unchanged, desert = Fyros
atlas, lakes = Tryker atlas, roots = prime_roots atlas).

### 2026-11-14 — jungle mixes desert texels (remap ran under the fallback atlas)

User report after the merged-atlas fix: "desert still looks off, but
different. And now jungle is broken: veget looks a bit like desert ones".
Root cause (deployment + code): (1)
`pipeline/install/microveget_dyn` had gone missing from the sandbox
`client.cfg` PreDataPath, so the composite precheck failed and the stock
single-atlas fallback was silently bound; (2) `ensureVegetShapeAtlasRemap`
was unconditional, so shapes still had their Tex0 quarter-compressed while
a single 512x512 atlas was bound — every plant rendered a quarter-sized
crop, jungle showing a fyros-major crop ("bit like desert ones") and
desert another wrong crop ("off, but different"). Fix: restored the
PreDataPath entry AND gated the remap on a new
`m_vegetMergedAtlasInstalled` flag (remap no-ops, one-shot warning, under
the fallback). Build green, 13 dynworld suites green (direct-exe Release
run). In-engine sign-off: desert and jungle look OK now.

### 2026-11-14 — per-season merged atlases (user request after sign-off)

The composite shipped BASE-only at first (documented limitation); user
asked for the season mapping to work. Implemented: season-aware
`loadDynVegetableAtlas(uint8 season)` with `_Sp/_Su/_Au/_Wi` source
variants (per-quarter BASE fallback), installed per complete continent
select (mid-session season changes re-select with the new season); same
quarter layout, remap records stay valid. Build green, 13 dynworld suites
green (direct-exe Release run). The TEMP debug instrumentation from the
atlas rounds (TGA dumps, remap log, fallback info log, load-time one-shot
dump) was stripped in this pass — durable warnings and the `dyn_*` command
catalog remain; season validation hint: `dyn_vegetseason <0-3|255>`.

### 2026-11-14 — shared-engine footprint strip (AGENTS.md dynworld-footprint rule)

Per the new AGENTS.md footprint rule, the branch's shared-file changes were
reduced to zero in `nel/`: `vegetable_manager.{h,cpp}` and
`vegetable_blend_layer_model.cpp` are back to stock (fade knob
`NL3D_VegetFadeSlopeScale`, the `getVegetProbeState` probe accessors, and
`updateSortBlockForIg` stripped — the `dyn_vegettest` probe now calls the
public `CVegetableSortBlock::updateSortBlock` like the production
`CDynVegetableBlock` path); the `u_landscape.h` `loadDynVegetableAtlas`
virtual was replaced by a dyn-side `dynamic_cast<CDynLandscapeUser*>`
dispatch in `dyn_continent.cpp` (the Landscape global is a
`CDynLandscapeUser` in dyn sessions). `dyn_vegfade` went with the knob;
`dyn_vegetstats` now reports the dyn-side block inventory plus the stock
`getNumVegetableFaceRendered()`. Accepted residual shared-file changes
(additive): `game_share` CMake registration of `vegetation_placement`, the
`game_share_test` registration, and the `Voxel::Raw` guard in
`cursor_functions.cpp` (dynworld-only lines in an existing dyn hook).

### 2026-11-15 — review round: cfg-driven data references, uniform per-biome pipeline

User review of the merged feature (post-merge, no rebuild yet): two changes.

1. **Data references moved to the environment cfgs** — the hardcoded tables
   left `dyn_landscape.cpp`: per-environment `VegetBank` (ecosystem tile
   bank with the vegetable descs), `VegetAtlas` + `VegetAtlasQuarter`
   (merged-atlas quarter source and its grid position) now live in
   `environments/*.cfg`, parsed by `CEnvironmentDefinition` (optional vars:
   absent = the environment plants nothing / has no atlas quarter).
   `loadVegetSideBanks` iterates the environments instead of a static
   table; the atlas composition and the biome→quarter remap read the env
   defs (`dynVegetAtlasSources`/`dynVegetBiomeToQuarter`). Adding a biome
   is now a cfg change only.
2. **Same pipeline for every biome** — jungle no longer special-cases
   through the main TileBank (the newbieland sheet): `jungle.cfg` (and
   `forest.cfg`, which has no dedicated bank in the shipped data and plants
   with the jungle one) declares `jungle.smallbank` like every other
   biome, and `resolveVegetDescForGroup` resolves exclusively through the
   biome's cfg-declared bank. Season fidelity is preserved: the session
   postfix recorded by `CDynLandscapeUser::postfixTileVegetableDesc` is
   applied per tileset on load (`applyVegetSeasonPostfix`), with the base
   `.vegetset` kept when the postfixed file is absent (all four ecosystems
   ship base + season variants; the side-bank path previously used base
   only — desert/lakes/roots now get season desc lists like jungle did).
   Expected in-engine behavior change: none for jungle (same bank data,
   same postfix), season desc lists now vary for desert/lakes/roots.

Doc cleanup per the new AGENTS.md rule: plan/issue/phase references
(`DYNWORLD_MICROVEGETATION_PLAN.md`, issue #7, `P0`–`P5`, `§6.x`) stripped
from the code comments, this doc and the roadmap; the finalized plan doc
stays as history.

Validation (2026-11-15, Release): `ryzom_gameshare`, `ryzom_client`
(compile + link) and the gtest suites
`ryzom_dynworld_vegetation_test` (12/12) and
`ryzom_dynworld_environment_definition_test` (1/1, includes the
independent per-var try/catch for the new `Veget*` vars) all pass.
Note: the test exes need the redist DLL dir on PATH
(`redist\nel_tools_win_x64`) or they die with the known
`0xC0000135` loader quirk (see `docs/TestEnvironmentNotes.md` § 1).
In-engine validation (desert/lakes/roots should now plant with
season-postfixed desc lists, jungle unchanged) is expected but still
pending user check.



### 2026-12-17 — lakes: microvegetation pops at band edges (no distance fade)

User report: fade works in jungle/forest and desert, but on lakeshores the
microvegetation pops in/out at a hard edge consistent with the camera
distance (the same ring symptom as the close-pop bug, but steady — visible
standing still too).

Not a code regression: the whole fade path (band walk, IG creation,
`CVegetableManager` ZSort pass, blend-layer VP alpha) is byte-identical to
the 2026-11-14/15 validated state; `vegetation_placement.cpp`, the env-cfg
vegetable data and all vegetable system files are unchanged since. Root
cause is in the **legacy lacustre (Tryker) `.veget` data**: whether a plant
shape fades is decided per shape by the `AlphaBlend` flag baked in its
`.veget` file (`CVegetableShape::serial`, byte offset 20 after the
`NEL__VEGETABLE__` header; `instanceZSort = shape->AlphaBlend` in
`CVegetableManager::generateInstance` decides the opaque pass vs the ZSort
fade pass — a non-blending shape renders opaque and is created/deleted at
the 10 m band edges with no fade).

Flag audit (byte 20 of every `pipeline/install/<eco>_vegetables/*.veget`,
spring tilesets — one-liner:
`xxd -p -s 20 -l 1 <file>`):

| Ecosystem | AlphaBlend=1 / total |
|---|---|
| desert (Fy) | 19/25 — every in-use tileset 100% |
| jungle | 33/35 |
| prime_roots | 21/21 |
| **lacustre (TR)** | **22/45** |

Per lacustre tileset (`*_sp.vegetset` references): `tryker_marais` 1/8,
`tryker_paroiemarine` 1/5, `tryker_fondmarin` 4/9, `tryker_plage` 7/9 —
the shore/swamp tilesets the lakes biome resolves for SawDust soil are
majority non-blending (swamp plants `TR_Swampplant_A/B`, `TR_Branch_A/B/C`,
`TR_Carnivore`, `TR_Tuba`, beach `TR_Alga_A/B`, `TR_Rozo_A/B`,
`TR_Compostel`, `TR_Seastar`, `TR_Tortelloni`, `TR_cucumber`,
`TR_Bivalve`...). A minority (`TR_Herb_A/B`, `TR_Fantom`, `TR_Crabeye`,
`TR_Palm`...) does fade — hence the mixed look. The lacustre bank was only
wired in the 2026-11-14 merged-atlas round and its in-engine check was
never done (desert/jungle were signed off, lakes/roots not); the water/lake
content (2026-12-12+) is what first made the biome visible/playable, which
is why the issue *appears* recent.

Fix (chosen 2026-12-17): adapt in code — stock data is never touched. New
dynworld-side one-shot `CDynLandscape::ensureVegetShapeDistanceFade(shape)`
(`dyn_landscape.h/.cpp`): looks the name-keyed `CVegetableShape` up in the
vegetable manager cache (the same pointer `CVegetable::registerToManager`
caches, so the flag change propagates to every pass decision and
`reserveIgAddInstances` at IG-creation time) and forces `AlphaBlend = true`
only when the ZSort pass guard allows it (`!AlphaBlend && DoubleSided &&
(!Lighted || PreComputeLighting)`). Called for every shape name at
`createIgForDistType` time (next to the atlas remap) and from the
`vegetTest` probe; one-shot per shape via a mutable record set that survives
`clear()`, with a retry on nullptr cache miss. The ZSort pass keeps its 0.5
alpha test, so cutout edges are preserved and only the distance fade is
gained. Rejected alternative: patching the flag in the deployment-local
lacustre `.veget` files — stock data stays untouched.

### 2026-12-21 - water-state split + falaise whitelists (issue follow-up)

Per-category species whitelists (`VegetAboveWater`/`VegetUnderWater`/
`VegetFalaise`) implemented in the environment cfgs, the placement
classification (soil + mud + cliff materials, water-state/falaise groups) and
the commit phase (species filtering + `CVegetable::UnderWater` for submerged
groups); desc resolution now scans side/top texture lists case-insensitively
with the bindSet prefix guard (Roots `pr-*`/`PR-*` fix). Design and list
sources: § "Water-state split and falaise whitelists" above. Validation:
all 14 dynworld ctest suites green (Release, `redist\nel_tools_win_x64` on
PATH); client `ryzom_client` builds clean. Also fixed two pre-existing test
rot issues in `test_dynworld_environment_definition.cpp`: the stale lakes
MicroLife surface/bed pins (cfg moved `la_serpent_sub` to bed in 9bf9be96e)
and the shipped-cfg dir probing under ctest (added the ctest working
directory candidate).

### 2026-12-24 - unified `Veget` slope/height rules

Implemented the unified cfg-driven microvegetation rule system (design
decisions in `docs/DYNWORLD_MICROVEG_RULES_PLAN.md`, consolidated in the
section above). Summary of changes:

- Common (`environment_definition.{h,cpp}`): `CVegetRule` model, `Veget`
  parser (quoted key=value entries, defaults, malformed-entry skip with
  warning, duplicate first-wins, degenerate min==max warning), pure helpers
  `vegetNormalSlopeDegrees`, `vegetRuleSlopeSupport`,
  `evaluateVegetRuleWeight` (inward slope feather + uniform inclusive height
  gate) and `vegetRuleOverlapsRanges`. Legacy whitelist getters/helpers kept
  untouched for the compatibility fallback.
- Placement (`vegetation_placement.{h,cpp}`): additive bucket
  `ZMin/ZMax/SlopeMinDegrees/SlopeMaxDegrees` bounds; signed facet slope via
  `vegetNormalSlopeDegrees`; cliff-material admission now excludes only
  up-facing flat tops (`isCliff && normal.z > 0.7`), admitting downward
  ceilings/overhangs.
- Client commit (`dyn_landscape.{h,cpp}`): unified-mode rule lookup,
  per-band/bucket overlap feasibility, local `CVegetable` copy for
  `density=` + synthetic angle-middle normal neutralization, per-candidate
  resolve/weight/deterministic-hash filter, accepted-position cache, exact
  reserve count and no empty IG creation; `dyn_vegetdump` logs effective
  per-biome rules. No NeL or other shared edits; chunk-cache format
  untouched.
- Cfgs: migrated all five shipped environments (`forest`, `jungle`, `desert`,
  `lakes`, `prime_roots`) to `Veget` rules (lakes tall algae band
  `slope=0..30 height=-3..-0.5`, other underwater/mixed bands as above).
- Tests: extended `test_dynworld_environment_definition.cpp` (shipped cfg
  pins, parse/malformed/duplicate/degenerate cases, slope/height/feather
  weights, uniform height lattice, empty `Veget` plants nothing) and
  `test_dynworld_vegetation.cpp` (signed slope bucket bounds, downward
  ceiling admission above/below water, cliff-material ceiling admitted,
  flat cliff top still excluded).

Validation (2026-12-24, Release): `ryzom_dynworld_environment_definition_test`
17/17 and `ryzom_dynworld_vegetation_test` 23/23 pass; all 16
`ryzom_dynworld_*_test.exe` suites green via direct-exe convention with
`D:\Programmation\ryzomcore\pipeline\client_dev\local` on PATH;
`ryzom_client_dev_r.exe` builds clean. In-engine visual validation (per-biome
tuning, overhang/ceiling orientation/lighting with a `slope=90..180` probe,
height-band appearance) still pending.
