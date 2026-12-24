# DynFlora — environment flora lists, plant sheets and asset chain

> **System doc.** What the dynworld environment cfgs' flora lists mean, how a sheet id
> becomes a rendered plant, where every link of that chain lives on disk, the exact
> failure signatures, and the asset audit of the shipped flora ids (2026-12-13).
> Water-specific placement rule (unified lists with `onwater=` on flooded columns): `docs/DynWater.md`.
> Client data search path: `docs/DynClientRuntime.md` §2.
> Microvegetation (separate, NeL vegetable system): `docs/DynMicroVegetation.md`.

## 1. Pipeline: cfg list → rendered plant

1. `CEnvironmentDefinition::initialize` (`ryzom/common/src/game_share/dynworld/environment_definition.cpp`)
   parses the environment cfg:
   - `BigFlora` and `SmallFlora` are **mandatory** — they are read with `m_config.getVar()`
     (which throws `EUnknownVar`) inside the one big `try` that wraps the whole parse.
   - `MicroLife` is optional (own nested `try`), like `VegetBank`/`VegetAtlas`/
     `VegetAtlasQuarter`; there is no separate `WaterFlora` list any more — water
     species live in the unified `BigFlora`/`SmallFlora` lists with an `onwater=`
     attribute (default `no`, see §10).
   - Trap: a missing/typo'd `BigFlora` or `SmallFlora` aborts **everything after it** in
     the parse — the later flora lists stay empty *and* the optional vars
     (`MicroLife`, `VegetBank`, `VegetAtlas`) are never read, so the biome also loses
     its micro-life and microvegetation bank/atlas. Log signature:
     `EUnknownVar ... variable "BigFlora" not found in file ...`.
2. `CMapGen::generateTrees` (`ryzom/common/src/game_share/dynworld/mapgen/mapgen.cpp`)
   samples a density noise per chunk and writes a `Voxel::Object` at
   `floor(softFloorZMap) + 1` carrying **only the sheet id**:
   - big/small flora → `getBigFlora()` / `getSmallFlora()`, filtered per column by the
     entry's `onwater` mode: dry columns pick `onwater=no` entries, flooded columns pick
     `onwater=surface|bed` entries (`isFloodedColumn`, see `docs/DynWater.md`); a
     flooded column with no matching water species is skipped;
   - The species pick honors the per-entry `w=` weight (uniform `range()` when all
     weights are equal, weighted roll otherwise; see §9) and does not check whether the
     id can be resolved, so an unresolvable id leaves an **empty spot** (it does not
     fall back to a sibling id). Removing a broken id therefore turns previously empty
     spots into plants of a working species.
   - The picked entry's `footprint=` radius (see §10) then gates the candidate on
     the surrounding soft-floor height and on spacing against already planted
     neighbors; radii below 1 voxel skip the ring check.
3. Client `CDynInstanceGroupUser::init` (`ryzom/client/src/dynworld/dyn_instance_group_user.cpp`)
   turns every `Object` voxel into an instance:
   `CSheetId(id)` → `SheetMngr.get()` must be a `CEntitySheet::PLANT` →
   `CPlantSheet::getShapeName()` becomes the instance mesh name (`Name`), position
   `voxel * VoxelSize` with `z -= VoxelSize`. Any other result logs
   `nlwarning("Sheet Id %d is unknown or not a plant sheet")` and renders nothing.
4. The instance name is a plain `.shape` file name resolved through `CPath` (client
   `PreDataPath` roots: loose directories and `.bnp` archives). The shape's materials
   carry the texture names.

## 2. Asset chain — where each link lives

| Chain link | File / location | Format notes |
|---|---|---|
| sheet id → sheet name | `pipeline/shard/data_leveldesign/sheet_id.bin` | `sint32 count`, then per entry `uint32 id`, `uint32 nameLen`, chars. The registry lists plant *names* even for ids whose plant sheet was never produced — names alone prove nothing. |
| sheet name → plant sheet | `pipeline/client_dev/data/plant.packed_sheets` (also in `pipeline/install/packedsheets/`) | `PKSH` (`0x504b5348`) header from `nel/georges/load_form.h`: version 5, stream version byte, dependency block, map count. Entry = `CSheetId` key, `serialEnum` type (`7` = `CEntitySheet::PLANT`), `CSheetId` id, then `CPlantSheet::serial`. 415 plant sheets ship. |
| `CPlantSheet::serial` | `ryzom/client/src/client_sheets/plant_sheet.cpp` | shape name string, `MaxDist` float, `CoarseMeshDist` float, then 4 × `CSeasonFXSheet::serial` (Spring, Summer, Autumn, Winter). |
| `CSeasonFXSheet::serial` field order | same file | `FXName` string, `Mode` enum (sint32), `CycleDuration`, `StartHourMin`, `StartHourMax`, `EndHourMin`, `EndHourMax`, `MinDuration`, `MaxDuration`, 4 × (`UserParamNMin`, `UserParamNMax`), `InheritScale`(bool), `InheritRot`(bool), `AngleMin`, `AngleMax`, `DontRotate`, `DontRotateAroundLocalZ`, `ScaleMin.xyz`, `ScaleMax.xyz`, `UniformScale`, `WantScaling`, `AlignOnWater`, `ZOffset`. Bools are 1 byte in `CIFile`; `ScaleMin.x/y/z` are plain floats (not a vector serial with version byte). An empty `FXName` ends that season block early. |
| shape name → shape asset | client `PreDataPath` roots | Loose directories and `.bnp` archives. BNP header: the **last** `uint32` of the file is the header offset; at it a `uint32` entry count, then per entry `uint8 nameLen`, name, `uint32 fileSize`, `uint32 filePos`. Entries are uncompressed. |
| shape → textures | strings inside the shape binary | The loader is **extension-agnostic** (`.dds` preferred, then `.tga`, then `.png`): validate by file **stem**. Shape material names use season codes `_Su`, `_Wi`, `_Au`, `_Sp` and the `_X` extra (mask/alpha) variant; e.g. `TR_S1_Kelp_A_Su.tga` ships as `tr_s1_kelp_a_su.dds`. A `.tga`-only check reports every flora texture as missing. |

Plant ids are allocated in 256-step blocks per ecosystem: desert `0…~8k`, forest
`~9k…15k`, jungle `~21k…25k`, lakes `~28k…35k`, prime roots `~35k…42k`. Unused slots are
gaps in the packed-sheet map (no entry at all), not empty sheets.

## 3. Failure signatures in the client log

| Line | Meaning |
|---|---|
| `Sheet Id %d is unknown or not a plant sheet` (`dyn_instance_group_user.cpp`) | no plant sheet for that id in `plant.packed_sheets` (registry name exists, asset does not). One line per refused voxel. |
| `CFileContainer::lookup : PATH: File (...) not found (...)` followed by `CTextureFile::buildBitmapFromFile : Missing textureFile:` | missing shape (first load of the model) or missing texture of a loaded shape. |
| `EUnknownVar ... variable "BigFlora" not found` (or `SmallFlora`) during material-library init | the env cfg is missing a mandatory flora var — that environment plants nothing (and loses its optional vars, see §1). |

## 4. Asset audit of the shipped environment cfgs (2026-12-13)

Method: parse `sheet_id.bin` (id → name), parse `plant.packed_sheets` (id → shape),
extract every `*Flora` id from the five `environments/*.cfg` (comments stripped), index
loose files + BNP entries of every mounted `PreDataPath` root, then check id → sheet →
shape → texture stems. Cross-checked against `client*.log` in
`pipeline/client_dev/local`.

Result: **106 references, all resolve** after the fixes below.

Fixed:

- **Plant ids without a plant sheet** — the name exists in `sheet_id.bin`, but no
  `.plant` sheet ships (and no source `.plant` exists in the leveldesign tree), so the
  id can never render:
  - `23088` `Ju_S3_Carni_tree.plant` (`jungle.cfg` BigFlora),
  - `29232` `tr_s2_aquabole_a.plant`, `31536` `tr_s2_nenufly_b.plant`,
    `33584` `tr_s2_sailtree_b.plant` (`lakes.cfg`: one BigFlora, two WaterFlora).
  These produced the runtime `Sheet Id … is unknown or not a plant sheet` warnings.
  Removed from the cfgs — every flooded column now picks a species that exists.
- **Plant sheet with a shape that exists nowhere** — `13104 fo_s3_tree.plant`
  (`forest.cfg` SmallFlora) points at `fo_S3_tree.shape`; the file is absent from the
  client data root, from every BNP of the old full client trees, and from the source art
  trees (`fo_s3_tree.shape` was logged missing 1215× in-game). Removed.
- **`prime_roots.cfg` declared `Flora = { … }` instead of `BigFlora`** — the list was
  never parsed, so the prime-roots biome planted **no flora at all** and, because the
  `getVar` exception aborted `initialize()`, also skipped `VegetBank`/`VegetAtlas`
  (§1 trap). Renamed to `BigFlora`, and an empty `SmallFlora = { }` added (mandatory
  var). The cfg log no longer reports `BigFlora` missing for it.
- **Prime-roots assets were not reachable** — the 26 `PR_S*` shapes live in
  `pipeline/install/primes_racines_shapes` and their textures (all `.dds`, named by
  stems such as `pr_s2_lumiseed_cil`, `pr_planipushes_blob`) in
  `pipeline/install/primes_racines_maps`; neither directory was a client
  `PreDataPath` root. Both were added to the sandbox `client.cfg` (see
  `docs/DynClientRuntime.md` §2). Without them the shapes were unloadable and the
  models untextured.

- **Chunk cache** — the flora ids are baked into the cached chunk voxels
  (`Voxel::Object` cells), so `CMapCacheManagerImpl::s_ChunkSaveVersion` was bumped
  2 → 3 (`ryzom/common/src/game_share/dynworld/map_cache_manager.cpp`). A cached
  chunk built with the removed ids is trashed on read (`Trashed data for chunk %u`)
  and regenerated with the new lists.

Known, left as is (stock art, cosmetic):

- `tr_s3_aquafeather_a/b/c.shape` reference the texture `TR_S1_kelp_a_X`, which exists
  in no archive or loose dir in any extension (the seasonal siblings
  `tr_s1_kelp_a_su_x.dds` / `_wi_x.dds` do exist). One `Missing textureFile` line at
  runtime; a secondary material stage of those three water plants renders untextured.
- Old converted plant sheets such as `fo_s1_arbreagrelot.plant` (id 9264) reuse the
  shape of a sibling (`fo_s1_arbragrelot.shape`), i.e. two species draw the same model.
  Intentional legacy data, not an error.

## 5. Re-running the audit

1. Parse `sheet_id.bin` (format in §2) → `id → name`. **Registry gotcha
   (2026-12-14):** use the legacy `ryzomcore-data/leveldesign/Game_elem/sheet_id.bin`
   — it is the dyn-era registry matching both the shipped env cfg ids and
   `plant.packed_sheets` keys (e.g. `fy_s1_baobab_a.plant` = 48,
   `tr_s1_kelp_a.plant` = 28720). The newer `pipeline/shard/data_leveldesign`
   regeneration (129245 names) numbers the same plants differently
   (`fy_s1_baobab_a.plant` = 63280) and does NOT match the runtime.
2. Parse `plant.packed_sheets` → `id → shape` (header + entry layout in §2; assert the
   stream ends exactly at EOF — 415 entries, 230159 bytes at the time of the audit).
3. Extract ids from `environments/*.cfg`: strip `//` comments first, then match
   `(\w*Flora)\s*=\s*\{([^}]*)\}` and take the integers. Watch the last entry of every
   block (no trailing comma — a comma-anchored regex drops it, which is how
   `fo_s3_tree` id 13104 stayed invisible during the first pass) and commented-out ids
   inside blocks (e.g. `//8752` in `forest.cfg`) which must be ignored.
4. Index the mounted client roots: loose file names plus every `.bnp` entry name
   (§2), and separately the **stem** set (name without extension).
5. Report per reference: id present in `sheet_id.bin`? plant sheet present? shape
   present? every texture stem referenced by the shape present? Then confirm the
   conclusions against the client log signatures of §3 — the log is the ground truth
   for what the running client actually failed to load.

## 6. Invisible flora voxels — sector-edge scan and plant rooting (2026-12-13)

Two client-side defects made plants that exist in the voxel data invisible or
floating; both fixed in `ryzom/client/src/dynworld/dyn_instance_group_user.cpp`
(`CDynInstanceGroupUser::init`), validated in engine.

**Defect A — plants on the last voxel plane of a sector never drawn.** The
object-voxel scan used a strict `<` against the region bounds, but the PolyVox
region convention (see `CSector::getRegion`) is inclusive:
`upper = lower + SideSizeInVoxels - 1`. An object voxel sitting on that plane
(x, y or z == upper) was instantiated by neither this sector (scan stops one
short) nor the next one (whose region starts at upper + 1), so the plant was
generated, stored in the chunk cache, and never drawn. Fix: scan with `<=`
on all three axes.

**Defect B — plant base off the drawn terrain.** The old base
`(pos.z - 1) * VoxelSize` assumed the soil surface sits exactly on the floor of
the object cell's cell below, but the marching-cubes iso surface crosses that
soil cell anywhere in `[floor - 0.5, floor + 0.5]` voxels, and more on a slope
where the surface is interpolated across columns — plants floated or sank by up
to half a voxel. Fix: take the object cell's center and root the plant at
`getGroundHeight(TLoadingSector::InvalidId, cellCenter, groundZ)`, i.e. the very
iso crossing the collision code walks on; when no crossing exists below the
object cell (unpaged or floating object) fall back to the old cell-floor rule.

Root cause of the pairing: generation (`mapgen.cpp generateTrees`) writes
`Voxel::Object` cells with no knowledge of the sector-instance rendering pass;
the two sides only agree if the scan covers the full inclusive region and the
placement uses the same surface the mesher drew.

## 7. Micro-life ambient FX (2026-12-14, DYNWORLD_FLORA_PARAMS_PLAN P5/D6)

The legacy `.flora` forms reference **FX-density plants** (`.plant` forms
with `Density = FX` or an `FX_*` name): critters, insects, birds, brumes,
tree falls, sand blasts... They have no 3D shape by design — their plant
sheet carries four `CSeasonFXSheet` entries (one per season, `FXName` →
`.ps` particle systems). The dynworld client spawns them as ambient
micro-life:

- **Config**: optional env-cfg `MicroLife = { "<id> w=1 onwater=surface", ... };`
  list + `MicroLifeThreshold` (0..1, default 0.5, stock noise-gate semantics).
  Entries accept the same `onwater=no|surface|bed` tri-state as flora, default
  `no` (dry land). Because the entries carry attributes, every entry must be
  quoted — a bare-id list with attributes is a HARD cfg parse error that kills
  the whole environment file (NeL list typing rule, § 1).
- **Runtime**: `DYNWORLD::CDynMicroLifeManager`
  (`ryzom/client/src/dynworld/dyn_micro_life_manager.{h,cpp}`), hooked on
  the sector scene lifecycle in `dyn_landscapeig_manager.cpp` (enter on
  `loadZoneIG` add-to-scene, leave on `unloadZoneIG`). Per entered sector it
  walks a 2-voxel candidate lattice, keeps candidates whose biome's
  environment declares a `MicroLife` list and whose coherent value noise
  (16 m lattice, hashed corners) exceeds the threshold (patchy stock-like
  distribution), filters entries by column flooding (`no` on dry columns,
  `surface`/`bed` on flooded columns), picks a species by weight from a
  per-cell hash, roots it on `getGroundHeight` plus the FX sheet's `ZOffset`
  — except `onwater=surface` entries, which root at
  `DynWater::planeWorldZ() + ZOffset`; the FX sheet's `AlignOnWater` flag no
  longer drives placement — and feeds the stock
  `CTimedFXManager::add(fxs, CurrSeason)` — the stock main loop already
  updates that manager, so no shared file is touched.
- **Determinism**: spawn positions, species picks, yaw and scale derive from
  hashes of (sector id, cell) — same voxel data ⇒ same micro-life on every
  client, nothing stored in chunks. Sub-cell offsets are deterministic per
  cell (not per-frame jitter).
- **Sheet verification**: ids were taken from the P7 harvest
  (`pipeline/client_dev/flora_widening/proposal.md` FX candidates) and
  verified against `plant.packed_sheets` by
  `pipeline/client_dev/flora_widening/harvest_microlife.py` (packs
  layout: `[key id][type][id][shape str][2 floats][4 x CSeasonFXSheet]`;
  CSeasonFXSheet = FXName str + Mode u32 + 7 floats + 8 floats + 2 bools +
  AngleMin/Max + 2 bools + 2 CVector + 3 bools + ZOffset). desert 20,
  forest 32 (curated 2026-12-15: 3 geysers + 3 goo sub-biome forms
  excluded in the cfg), jungle 27 (fx_ju-ghosta/ghostb dropped: sheet has
  empty season FX), lakes 11; prime_roots none (no legacy flora forms). All
  `w=1`: the legacy `MicroLifeWeight` is unset for these forms and the stock
  manager defaults to 1. Water annotations (2026-12-15): desert 4 `surface`
  (serpents/water serpents) + 1 `bed` (fishes 60976); forest 2 `surface`;
  jungle 1 `surface`; lakes 3 `surface` + 2 `bed` (fish shoals 56368/56624).
- **Debug**: `dyn_microlife` dumps every environment's threshold and
  MicroLife list, tagging `surface`/`bed` entries.

### 7.1 "Fish outside the water" — fish FX behavior vs placement (2026-12-16)

Observed in Lakes near voxel (43831, -68606): fish FX visible outside the
water. Investigation conclusion — the fish **are** the entries named for it
(lakes `MicroLife` 56368/56624, `FX_tr-fishes`/`FX_tr-fishesb.plant`, both
`onwater=bed`); placement gating is correct, but two effects make the fish
read as out of the water near the shore:

1. **The FX itself is a leaping-fish system, by legacy design.** `Tr-Fishes.ps`
   / `Tr-FishesB.ps` (legacy `SFX/environment`) emit `FishPart` ribbon fish
   from a `CPSEmitterRectangle` with a `CPSSpring` + `CPSBrownianForce`: the
   fish arc above the FX origin and fall back (FishesB adds `bulles` bubbles
   with `CPSZonePlane` surface interaction). Legacy used them in
   `tr_aquafaune_water_fx.flora` — fish jumping out of lakes is the intended
   look. The plant sheets carry `ZOffset = 0`, so the origin is the bed.
2. **Micro-life has no water-depth gate.** Flora flooded placements respect
   `WaterFloraDepth = { Min, Max }` (D8, mapgen), but `CDynMicroLifeManager`
   only checks `isFloodedColumn` — 1 water voxel (0.25–0.5 m) is enough. At
   the shore rim the fish origin sits 0.25–0.5 m under the plane and the
   leap arc is therefore mostly **above** the surface, over the shallow water
   and the beach. In deeper water the same arc stays submerged and reads
   correctly.

Secondary placement quirk (same manager): the flood/environment gate is
evaluated at the **cell-center column** `(vx, vy)` while the spawn point is
jittered up to ±0.75 m (`MicroLifeOffsetSalt` sub-cell offset) — a cell whose
center column is flooded can root its FX on dry beach ground. `bed` entries
root at `getGroundHeight` (4-column bilinear blend), which can also sit above
the water plane right at a steep shore.

Possible follow-ups if the shore visual is deemed wrong: gate `bed` micro-life
entries on a minimum water depth (reuse the `WaterFloraDepth.Min` semantics or
a micro-life-specific constant), and/or evaluate the flood gate at the jittered
spawn position instead of the cell center.

### 7.2 Coordinate audit of `CDynMicroLifeManager::onSectorEnter` (2026-12-16)

Follow-up after fish were also seen **far from shore** (mid-lake, near voxel
(43831, -68606, 5) ≈ 2.5 m above the water plane): full audit of the spawn
math — **no placement bug, no world/voxel confusion**:

- Region bounds are global voxel coords (`CSector::getRegion`, multiples of
  `SideSizeInVoxels = 128`); `VoxelSize = 0.5` (`CSector<6>`,
  `VoxelSizeShift = 1`). `(voxel + 0.5) * VoxelSize` is the same
  voxel→world convention as the flora placement (`dyn_instance_group_user.cpp`),
  which renders correctly.
- `getGroundHeight(InvalidId, ...)` treats its input as global world meters
  (`getDoubleGlobalPosition` returns `estimated` unchanged for `InvalidId`) —
  the manager passes global world coords, correct.
- Water voxels carry **density 0** (mapgen `fillWater`) and the ground field
  (`getGroundFieldDensity` = raw density) ignores them, so `getGroundHeight`
  descends through the water column and crosses at the **real bed** — `bed`
  rooting is the bed, not the water surface.
- `CTimedFX::SpawnPosition` is absolute world (identity-matrix translate in
  `getInstanceMatrix`, same as the stock callers: tile-corner barycenters and
  IG instance positions). The only horizontal offset is the deterministic
  ±0.75 m sub-cell jitter.

⇒ Mid-lake fish above the surface are the FX's own motion: the spring-driven
leap arcs 1–4 m above the bed origin (the `Tr-Fishes.ps` float gradient tops
at ≈ 4.35 m), so with the origin on the bed a few meters down, the fish spend
the top of their arc in the air over open water. Verify in-game with the stock
`dumpFXInfo` / `dumpFXToAdd` client commands: each spawned `tr-fishes*.ps`
prints its `SpawnPosition` — compare it against the bed height at that spot
(`dyn_microlife` lists the active sector groups).

### 7.3 Fish on dry land: micro-life runs on underground IG z-layers (2026-12-16, supersedes § 7.2's "no placement bug" conclusion)

`/dumpFXToRemove` showed `tr-fishes*.ps` origins at z = 5.9–15.7 m on columns
that the cache proves are **dry hillside** (no water voxels, surface at
voxels 13–25; decoded with `docs/scripts/read_sector.py`, format in
`docs/DynVoxelSectorData.md`). The spawn math itself is sound (§ 7.2 audit);
the gate is fed the wrong region:

1. `CDynLandscapeIGManager::refreshZonesAround` (dyn_landscapeig_manager.cpp)
   builds a box of half-size `g_igFar = 300 m` on **all three axes** and
   `CMapBase::selectSectors` (map.hpp) enumerates sector ids for z as well:
   with the player at sector z = 0, IG sectors for z ≈ −5…+4 are generated —
   including the fully underground z = −1 slab (voxels z −128…−1).
2. Every generated IG hooks micro-life (`onSectorEnter(id)`,
   dyn_landscapeig_manager.cpp ~342), whatever its z layer.
3. For the z = −1 sector the column scan starts at `region.getUpperZ()` =
   voxel −1 and `soilVoxelZ` defaults to `region.getLowerZ()` = −128
   (dyn_micro_life_manager.cpp ~175-176). On a dry hill column the first
   voxel at −1 is Raw (hill interior) → `soilVoxelZ = −1` →
   `isFloodedColumn(−1, 0)` = flooded → wet entries picked on dry land. The
   "first Raw from above = surface" assumption only holds when the scan
   starts above the terrain; underground regions violate it.
4. `getGroundHeight(cellCenter.z = −0.25 m)` starts inside solid rock and
   climbs to the hill surface — FX origins exactly at the hill height,
   matching the dumped z values. Lake columns get fish from **both** the
   z = 0 and z = −1 sectors (roughly doubled density).

Independent bug found along the way: the candidate lattice
`cellsPerSide = TLoadingSector::SideSizeInVoxels / MicroLifeCellVoxels` = 16
(dyn_micro_life_manager.cpp ~153) is offset from the TIGSector region lower
corner (128 voxels wide) — micro-life covered only 32×32 m of each 64×64 m IG
sector, a quarter of the area.

Fix (2026-12-16, implemented in `CDynMicroLifeManager`):

- **Column ownership test** in `lookupColumnEnvironment`: the column is
  discarded when its scan-start voxel (`region.getUpperZ()`) is not Air. The
  scan's "first Raw from above = soil surface" assumption only holds when it
  starts above the terrain; underground layers start inside solid ground
  (hill misfire) or water (lake doubling). With the test, every column is
  owned by exactly one layer — the one whose region contains the air column
  above the surface, at any altitude (a 100 m ground is handled by the
  z = 1 layer, whose scan starts in air at voxel 255). Layers entirely above
  the terrain already return nullptr ("no Raw found") and were never
  spawning; flora placement is unaffected (it anchors on explicit `Object`
  voxels written by mapgen just above real soil, never on a region-top scan).
- **Lattice size**: `cellsPerSide` now derives from
  `TIGSector::SideSizeInVoxels` (128 / 4 = 32 cells per side), covering the
  full 64×64 m sector. Candidate count per group goes 256 → 1024; the
  owning layer's column scans (air descent to the surface) are the same
  length as before, and non-owning layers now cost one voxel read per
  column instead of a full descent.

SectorMetadata `IsFull`/`IsEmpty` chunk states were considered and rejected
as the gate (they are per 64³ TLoadingSector chunk, not per TIGSector
region, and water is deliberately transparent to them — mapgen.cpp
`generateWater`: an all-water chunk is flagged `IsEmpty`). They remain
usable as descent fast-paths only.




## 8. Per-species scale (2026-12-14, DYNWORLD_FLORA_PARAMS_PLAN P4b)

Legacy `Scale_Min`/`Scale_Max` is **per `.flora` form**, not per biome. The
first P4 pass aggregated every form of a biome into one
`FloraScaleMin`/`FloraScaleMax` pair (desert 0.5–1.5, forest 0.25–2.5,
jungle 0.5–1.5, lakes 0.5–3.6) and applied it to all of the biome's plants —
an envelope artifact that over-scaled the small plants: the extremes come
from a handful of big-tree forms only.

- **Legacy outliers** (forms whose envelope exceeds 1.5): forest
  `fo_type_01_h` birch 0.5–2.5, forest `fo_type_03_l` spiketree 1.5–2.0,
  lacustre `tr_sailtree` 2.0–3.6. Desert and jungle forms all stay within
  0.5–1.2/1.5.
- **Cfg**: every BigFlora/SmallFlora entry (water species included after the
  unified-list merge, §10) carries `smin=X smax=Y` — the envelope (min/max) of
  the legacy forms referencing that plant sheet — harvested by
  `pipeline/client_dev/flora_widening/harvest_plant_scales.py` (handles
  `onwater=` tokens; entries are quoted as everywhere attributes are
  present, § 1).
- **Runtime**: `CFloraEntry::ScaleMin/ScaleMax` (0/0 = unset → per-biome
  fallback) override the biome range at instance-build time in
  `CDynInstanceGroupUser::init`, before the existing swap + hash-scale; the
  scale hash salt is unchanged, so a plant's picked scale stays stable
  across cfg edits that only touch the range.
- **No chunk-version bump**: scale is applied client-side at instance-build
  time from cfg + already-generated voxel data; only the weights are
  generation-side inputs baked into chunk voxels.
- **Parse pinned by** `ShippedEnvironmentCfgsParseWithFloraData` (birch
  11312 → 0.5/2.5, sailtree 33328 → 2/3.6 + `onwater=surface`, kelp 28720 →
  0.5/1.2, micro-life entries stay 0/0) and `FloraScaleAttrsAreParsed`
  (`smin=/smax=` parsing, bare-id fallback).

## 9. Weighted species pick — 15-bit roll cap (2026-12-15)

Symptom: forest showed only the **first** plant of each list
(`fo_s1_arbragrelot.plant` BigFlora, `FO_S2_birch.plant` SmallFlora); jungle
showed only its first bamboo. Desert and lakes were unaffected because all
their weights are 1 (the uniform path).

Root cause: `pickFloraEntry` (`mapgen.cpp`) scaled each weight by 1024
(`uint64(Weight * 1024 + 0.5)`, floor 1) and rolled
`uint64(rand.next()) % totalWeight`. `PseudoRandom::next()` only returns
`0..32767` (15 bits; `range()` asserts above ~3276), so the modulo result could
never exceed 32767. The shipped forest weights `w=102..461` scale to a total of
~1.4M, i.e. every possible roll landed inside the first entry's ~104k bucket
and no later species could ever be selected. The forest/jungle cfgs are the
only non-uniform lists, so they were the only biomes hit.

Fix: keep the one-draw invariant (and the exact legacy uniform path when all
weights are equal) but map the 15-bit draw across the **whole** weight range:
`roll = uint64(rand.next()) * totalWeight / 32768`. Resolution is
`totalWeight / 32768` (≈0.04 raw weight units for forest), well below the
smallest authored weight. Pinned by
`DynworldWater.GenerateTreesWeightedPickSpansLargeWeights` (weights 102/461,
asserts both species appear and the heavier one dominates).

`CMapCacheManagerImpl::s_ChunkSaveVersion` bumped **4 → 5**: chunks cached
before the fix baked the single-species output into their `Voxel::Object`
cells and must be regenerated.

## 10. Footprint / slope-aware placement and unified water modes (2026-12-15, DYNWORLD_FLORA_PARAMS_PLAN P6/D7)

The legacy world editor's `CExport::isWellPlaced` (`export.cpp`) rejects a
flora candidate whose 8 ring samples around it differ in ground height from
the centre by more than 0.8 m (`fabs(sample.z - center.z) > 0.8f`) or whose
ground lookup fails (`getZFromXY` returns `-100000`). Dynworld ports that rule
to mapgen, with the P6 follow-up simplifications below:

- **Data**: every entry of the shipped `BigFlora`/`SmallFlora` lists
  (including water species after the unified-list merge) carries
  `footprint=<voxels>` (optional attribute parsed by `parseFloraAttribute`;
  `CFloraEntry::FootprintRadius`; default 0 = check disabled). The value is
  `3D.Bounding Radius` of the legacy `.plant` form
  (`ryzomcore/leveldesign/game_elem/plant/ecosystem/<biome>/*.plant`) in
  metres × 2 voxels/m, **halved** (Bounding Radius covers the whole plant
  volume/canopy, not just the ground footprint), rounded to 3 decimals. All
  shipped entries resolve (no shape-AABB fallback was needed).
- **Unified water modes**: there is no separate `WaterFlora` list/member/
  getter any more. Every flora entry of `BigFlora`/`SmallFlora` (and
  `MicroLife`, see §7) supports `onwater=no|surface|bed`, default `no`
  (`EFloraWaterMode`; helpers `isWater()`, `matchesColumn(flooded)`,
  `rootsOnWaterSurface()`). Dry columns pick only `no` entries; flooded
  columns pick only `surface`/`bed` entries (land entries are never planted
  underwater and water entries never on dry ground). The `WaterFloraDepth`
  gate still applies to flooded columns for both big and small flora. The
  shipped `lakes.cfg` `WaterFlora` entries were appended to `BigFlora`
  (now 29 entries: 14 land `no`, 4 `surface` — 28720 kelp a, 28976 kelp b,
  29744 champiflot, 33328 sailtree — and 11 `bed`, including wigweed 33840).
- **Harvest** (`pipeline/client_dev/flora_widening/harvest_plant_footprints.py`,
  re-runnable; cfgs carry the full values so nothing lives only in script
  output): desert 22 entries `0.4..11` voxels; forest 18 `0.8..10`; jungle 13
  `0.8..15`; lakes 29 (14 land + 15 merged water) `0.5..22`; prime_roots 26
  `0.4..15`; all `missing=[]`. Lists are fully quoted (NeL list typing rule,
  §1). Pinned examples: desert baobab 48 → 6.5, forest birch 11312 → 2,
  lakes sailtree 33328 → 3.5, kelp 28720 → 1.7.
- **Check** (`CMapGen::isFloraFootprintValid`, called from `generateTrees`
  after `pickFloraEntry` for big/small flora): **4 cardinal** ring samples
  (0/90/180/270 degrees) at radius `FootprintRadius` voxels, bilinearly
  sampled in `m_softFloorZMap` (tree generation was slower with the legacy
  8 samples); rejects when any sample differs from the centre column's
  soft-floor height by more than 0.8 m = **1.6 voxels**, or when the
  centre/sample has non-finite ground. Radii **below 1 voxel** (0.5 m) skip
  the ring check entirely: the circle is sub-voxel and meaningless, so the
  check just wastes map samples. Corners outside the cached extended work
  map (`g_AdditionnalBorder = 5`, smaller than the largest footprint) are
  evaluated on demand with `computeSoftFloorZFromNoise` (same formula as
  `cacheTerrainLevel`, shared `adjustSoilAmount`), so chunk borders neither
  reject nor clamp big trees.
- **Spacing / overlap**: `generateTrees` also keeps a chunk-local list of
  already planted big/small plants with their `FootprintRadius`; a later
  candidate is rejected when `dx² + dy² < (rCandidate + rOther)²` (strict
  overlap; entries with combined radius ≤ 0 do not constrain each other).
  This uses the same footprint radius as the slope check and applies across
  big and small flora in the chunk; cross-chunk pairs are not checked.
- **Surface water plants** (`onwater=surface`, flooded columns only): the
  footprint is checked against the shared water plane
  (`DynWater::WaterLevelVoxel`, voxel z 0) instead of the lake bed. Every
  sample corner below the plane is clamped to the plane, so submerged bed
  slope/depth is ignored while terrain rising above the plane is still
  compared to the 1.6-voxel tolerance (a floating plant cannot overhang dry
  shore). Missing/non-finite ground still rejects. The client still roots
  `surface` entries at the plane (`rootsOnWaterSurface()`) and `bed`
  entries on the lake bed.
- **Defaults / determinism**: radius 0 returns true before touching the maps
  and contributes no spacing radius; the check runs after the single species
  RNG draw. The unified column filter consumes one draw when at least one
  entry matches the column and none when no entry matches, preserving the
  old per-column draw count.
- **Cache**: `CMapCacheManagerImpl::s_ChunkSaveVersion` bumped **5 → 6** (the
  shipped `footprint=` attrs reject steep candidates, changing planted
  `Voxel::Object` cells), **6 → 7** for the surface-plant water-level
  footprint rule, and **7 → 8** for the P6 follow-ups (halved radii, 4
  samples, sub-voxel skip, unified `onwater` lists, spacing check).
- **Tests**: `DynworldWater.FloraFootprintCheckHonorsSlopeToleranceAndMissingGround`
  (radius 0, flat pass, 1 voxel / 1.5 voxel pass, 2.5 voxel reject, NaN
  sample/centre reject, sub-1 radius skip, surface mode ignores bed slope
  below 0 and still rejects shore rise > 1.6 / NaN),
  `GenerateTreesRejectsSlopedFootprints` (flat plants, repeating cliffs
  reject all big candidates), `GenerateTreesSurfaceWaterFootprintIgnoresBedSlope`
  (steep submerged bed plants surface water flora; dry/flooded steps above
  the plane reject them), `GenerateTreesSpacingRejectsOverlappingFootprints`
  (all planted big/small pairs are at least combined-radius apart),
  `GenerateTreesPlantsWaterFloraOnFloodedColumns`,
  `GenerateTreesSkipsFloodedColumnsWithoutWaterFlora`,
  `GenerateTreesFiltersSmallFloraByWaterMode`,
  `FloraEntriesDefaultToDryLand`, `FloraEntryAttributesAreParsed` (tri-state
  parse/default/invalid-entry), and the shipped-cfg pins in
  `ShippedEnvironmentCfgsParseWithFloraData` (lakes list sizes/modes, halved
  footprint values, MicroLife mode counts).

## 11. PACS collision of the plant shape (2026-12-19, issue #27 / DYNWORLD_FLORA_PACS_COLLISION_PLAN)

Since issue #27 the `Voxel::Object` cell of a plant is **not solid** anymore
(`CMapBase::isBlockingVoxel`/`getBlockingFieldDensity` map `Object → 0`,
`docs/VoxelTerrainCollision.md` §6.14): the cell is only the plant's identity
marker (sheet id) and placement root. The plant's collision is its **PACS
primitive block** (`.pacs_prim`, usually a single `_2DOrientedCylinder`,
`OBSTACLE 1`, `NotATrigger`), created client-side by the dyn code:

- **Creation** (`CDynLandscapeIGManager::loadZoneIG`,
  `CDynInstanceGroupUser`): the dyn IG bypasses `IGCallbacks->addIG` and
  mirrors the stock `instanceGroupAdded` prim math — `PacsPrims` lookup by
  lowercased shape stem, instance matrix → PACS coords, `getInstanceScale`,
  `addCollisionnablePrimitiveBlock(pb, 0, 1, &addedPrims, angle, pos,
  dontSnapToGround, scale)`, `+2.0f` z-ext for obstacle non-trigger prims,
  size warning vs `RYZOM_PACS_PRIMITIVE_SIZE_MAX`. The dyn `initPACS` branch
  marks WI0 static (`pacs_client.cpp`, shared file, strippable marker, plan
  D4) so the prims participate in entity sweeps.
- **Prim-vs-prim collision was inert: dyn move container grid (root cause,
  found live 2026-12-23)**: the dyn global retriever never adds instances, so
  its bbox stays Null (-FLT_MAX). The stock `CMoveContainer` grid math then
  computes cell indices through an int overflow and the cell loops never run:
  **no primitive is ever inserted into a cell**, so prim-vs-prim collision is
  inert — flora prims were created correctly and the player prim moved through
  PACS, but nothing ever blocked. Fix (dyn-owned,
  `CDynMoveContainer::initDynGrid`): a large fixed grid (±1000 km, 16×16
  cells) plus `_PrimitiveMaxSize = 100` so the left X-walk bound covers
  scaled big flora (needs ≥ 2× the largest flora radius). The X-sorted cell
  lists self-limit the scan, so large cells are correct and cheap. Verified
  live: walking into plants now blocks on the trunk cylinder. Note: the
  player prim (`CUserEntity`, `user_entity.cpp:320`) is created with
  `Slide` reaction and `collisionMask = MaskColPlayer|MaskColNpc|MaskColDoor`
  already, so no entity-side mask change was needed for the player.
- **Flora prim masks (issue #27)**: the shipped `.pacs_prim` blocks carry
  `COLLISION_MASK 0`, so NPC entity prims (occlusion `MaskColNpc`, collision
  `MaskColNone`) never pair with flora prims. `createPrimsForInstance` ORs
  `MaskColPlayer | MaskColNpc | MaskColDoor` into each created flora prim's
  `CollisionMask` so NPC sweeps pair with flora too (the player prim pairs
  through its own mask either way).
- **Registry** (plan D3): per instance group, parallel `_InstanceVoxels`
  (voxel pos per instance index), a voxel → (sector, index) map, and the
  per-instance prim list captured from `addedPrims`. No `UserData` identity,
  no block copy — destruction is voxel-centric (plan D6).
- **Targeted destruction** (plan D5): `CDynLandscapeUser::voxelTouched`
  watches Object transitions — `Object → non-Object` removes the scene
  instance (`scene.deleteInstance` + null `_Instances[i]`), removes the
  registered prims (`PACS->removePrimitive`), releases the flora-shadow
  shape (`CDynFloraShadowSelector::releaseShape`) and cleans the registry;
  `non-Object → Object` creates the single instance + prims; a same-slot
  sheet-id change is remove+add. Full-sector rebuild is rejected.
- **Missing-prim fallback (plan D7)**: the 16 `lakes.cfg` `tr_*` water
  species refs without a `.pacs_prim`/list entry (asset audit §4) get **no
  prim and no collision** — no default cylinder is invented for water
  plants, and the Object cell itself no longer blocks either. No crash.
- **Server parity (plan P4, deferred 2026-12-19)**: not implemented. The
  server cannot map sheet id → shape stem (`CPlantSheet` is client-only
  code) and `pipeline/shard_dev` carries no plant sheets / `.pacs_prim`
  assets. The D8 gate is settled by code inspection: gpm2's entity prim is
  NC with `setObstacle(false)`, so `evalNCPrimitiveCollision` cannot block
  on obstacle prims (`docs/VoxelTerrainCollision.md` §6.15) — server
  blocking needs the `setObstacle(true)` adjustment plus runtime
  validation when P4 resumes.
- **Single-voxel visual attach — HRC freeze root cause (found live
  2026-12-24)**: when a plant Object voxel is placed at runtime
  (`voxelTouched` non-Object → Object, or the `dyn_setvoxel Object <sheetId>` debug
  command), the new `CTransformShape` was linked to the IG `_Root`
  without unfreezing it first. The root was `freezeHRC()`'d at the end of
  the sector load (`CInstanceGroup::addToSceneWhenAllShapesLoaded` →
  `freezeHRC()` → `_Root->freezeHRC()`, `nel/src/3d/scene_group.cpp:817-818`
  / `1207-1210`), so the HRC traversal was cached and the newly linked
  child was never rendered — the plant had collision but no visual.
  Fix (`CDynInstanceGroupUser::attachInstanceToScene`, dyn-owned): unfreeze
  the parent → link the shape → `shape->freezeHRC()` → re-freeze the
  parent, so the parent's traversal includes the frozen new child. `_Root`
  has `DontUnfreezeChildren=true` (`createRoot`, `scene_group.cpp:517`), so
  unfreezing it does not touch the already-frozen sector instances.
  Validated live 2026-12-24: `/dyn_setvoxel Air` + `/dyn_setvoxel Object <id>`
  restores both visual and collision immediately.
- **Runtime validation**: walking into plants blocks on the trunk cylinder
  (grid fix, 2026-12-23); destroy (`/dyn_setvoxel Air`) removes visual +
  collision immediately; re-place (`/dyn_setvoxel Object <id>`) restores both after
  the HRC fix (2026-12-24). Sector streaming leak check: prim counts
  stable across load/unload cycles (no growth observed).
