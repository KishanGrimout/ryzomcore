# DynVoxelSectorData

How the dynworld client stores and lays out its voxel terrain data: coordinate
systems, sector id packing, voxel encoding, and the on-disk chunk cache
(`cache/map/<pack_id>.sector`). Everything here was verified against the
running client's cache in `pipeline/client_dev/local/cache/map/`.

A standalone Python reader implementing this format lives at
`docs/scripts/read_sector.py` (no third-party packages required).

Source files of truth:

| File | Content |
|---|---|
| `ryzom/common/src/game_share/dynworld/voxel.h` | 32-bit voxel bit layout |
| `ryzom/common/src/game_share/dynworld/map_sector.h` | `CSector<sidePow>`, id packing, `getRegion`, `SectorMetadata` |
| `ryzom/common/src/game_share/dynworld/map.h` / `.hpp` / `map.cpp` | `CMapBase::selectSectors`, `getGroundHeight`, PolyVox volume setup |
| `ryzom/common/src/game_share/dynworld/disk_file_db.h` / `.cpp` | cache file naming (`<key>.sector`), default path `./cache/map/` |
| `ryzom/common/src/game_share/dynworld/map_cache_manager.cpp` | cache file format (version byte, metadata, LZMA) |
| PolyVox fork `D:\Programmation\polyvox` (branch kishan-dynworld), `Impl/PagedVolumeChunk.inl` | Morton ordering of chunk data |

## 1. Units and coordinate systems

Three unit systems (map_sector.h header comment):

- **World units**: meters, float. The client world x/y matches the legacy
  Ryzom coordinates (e.g. fish dump `pos=(21953.0, -34349.5, 7.0)`).
- **Voxel units**: integers, **2 voxels per meter** (`VoxelSizeShift = 1`,
  `VoxelSize = 0.5 m`). `voxel = floor(world * 2)` per axis — floor toward
  −infinity, not truncation (negative coordinates are common; z is negative
  below the water plane). World of a voxel center: `(voxel + 0.5) / 2`.
- **Sector units**: integer indices of fixed-size 3D regions
  (`sector = floor(voxel / SideSizeInVoxels)`).

The water plane is at global voxel z = 0 (`DynWater::WaterLevelVoxel = 0`,
`dyn_water_defs.h`), i.e. world z = 0.25 m; a soil column is "flooded" iff its
first Raw voxel is at z ≤ −1.

## 2. Sector types

`CSector<sidePow>`: `SideSize = 1 << sidePow` meters,
`SideSizeInVoxels = SideSize << 1`. Two typedefs are in use
(dyn_landscapeig_manager.h):

| Type | Definition | Side | Side in voxels | Used for |
|---|---|---|---|---|
| `TLoadingSector` | `CSector<5>` | 32 m | 64 | paging unit; **one cache file per sector** |
| `TIGSector` | `CSector<6>` | 64 m | 128 | instance groups (meshes, flora, micro-life hooks) |

Warning: the `// 64 m, 128 voxels side` style comments near the typedefs are
stale; trust the template parameter and the formulas above.

`CSector::getRegion(id, region)` (map_sector.h:86) maps a sector id to its
voxel region: `lower = sector * SideSizeInVoxels` per axis, `upper = lower +
SideSizeInVoxels − 1`. So a TIGSector at (343, −537, −1) covers voxels
x 43904–44031, y −68736…−68609, z −128…−1.

## 3. Sector id packing and cache keys

`CSector::s_posToId(x, y, z)` (map_sector.h) packs the three signed sector
coordinates into one 64-bit `TGenericSectorId`:

```
pack_id = (pz << 44) | (py << 22) | px
px = (x + 2097151) & (2^22 - 1)     # x, y: 22 bits, bias +2097151
pz = (z + 524287)  & (2^20 - 1)     # z:    20 bits, bias +524287
```

The cache file name is this id **of the chunk's lower corner expressed as a
TLoadingSector** (`CDiskFileDataBase::getFileName`,
disk_file_db.h:29 → `toString(key) + ".sector"`).

Key derivation for a voxel position — this is the step that is easy to get
wrong:

1. Chunk lower corner: `lower = (vx >> 6) << 6` per axis (PolyVox chunk side
   is **64 voxels**, map.cpp: `new TVolume(pager, memoryLimit, 64, cache)`).
2. Key sector: `TLoadingSector::getRegionId(lower)` = **floor division of the
   lower corner by 64** per axis (map_sector.h:63-83; the negative adjustment
   `v -= SideSizeInVoxels - 1` before truncating division is exactly floor).
   In Python: `vx // 64` (python `//` floors).
3. `key = pack_id(sx, sy, sz)`.

Traps learned the hard way:

- The key is per **64-voxel chunk / TLoadingSector**, NOT per TIGSector:
  dividing by 128 produces wrong keys that silently miss the cache.
- Python truncation (`int(v/64)`) is wrong for negative v; use `v // 64`.
- Chunk data inside the file is **Morton-ordered** (see § 5), not linear
  x-major.

Example: voxel (43831, −68606, −4) → chunk lower (43776, −68608, −64) →
key sector (684, −1072, −1) → key `9223345644077318827` →
`cache/map/9223345644077318827.sector`.

File resolution at runtime: `CPath::lookup("<key>.sector")` first (any data
path), else `./cache/map/<key>.sector` relative to the client run directory
(disk_file_db.cpp:19). In the client sandbox that is
`pipeline/client_dev/local/cache/map/` (~184k files for one session).

## 4. Cache file format

Written by `CMapCacheManagerImpl` (map_cache_manager.cpp:99-156),
`s_ChunkSaveVersion = 8`:

```
offset  size  field
0       1     u8  save version (must be 8)
1       4     u32 revision (LE)          -- SectorMetadata.m_revision
5       1     u8  content state bitmask -- SectorMetadata.m_contentState
6       ...   LZMA "alone" format stream (5-byte props + 8-byte uncompressed
              size header) of 64^3 = 262144 little-endian u32 voxel values,
              Morton-ordered
```

Content state bits (map_sector.h:245-251): `IsEmpty = 0`, `IsFull = 1`,
`IsHeterogeneous = 2`, `HasObjects = 4`.

Python decode: `lzma.decompress(data[6:], format=lzma.FORMAT_ALONE)` then
`struct.unpack("<262144I", ...)`.

## 5. Morton order inside a chunk

`PagedVolumeChunk::index(x, y, z)` interleaves the 6-bit per-axis offsets:
x contributes bits 0, 3, 6, …; y bits 1, 4, 7, …; z bits 2, 5, 8, …
(PagedVolumeChunk.inl:116 and the `morton256_*` LUTs). Flat index:

```
index = morton6(ox) | morton6(oy) << 1-shifted | ...   -- see read_sector.py
```

i.e. `index = interleave(ox, oy, oz)` with x in the low bits of each 3-bit
group. To iterate a z-slice you must decode (x, y, z) from the index; the
script builds the inverse LUT for all 64³ positions.

## 6. Voxel encoding (voxel.h)

One 32-bit word per voxel; the top bits are a 3-bit type selector
(`TypeShift = 27`, `FieldMask = 0x7`) and per-type parameter bytes
(`getParameter(shift)` = byte at bits 8·k):

| Type (bits 27-29) | Name | bits 30-31 | bits 24-26 | byte 2 (16-23) | byte 1 (8-15) | byte 0 (0-7) |
|---|---|---|---|---|---|---|
| 0 | `Air` | – | – | blue | green | red |
| 1 | `Object` | object subtype (0 Static, 1 Dynamic) | – | sheet id b23-16 | sheet id b15-8 | sheet id b7-0 |
| 2 | `Liquid` | liquid subtype (0 Water, 1 Sap) | – | material | – | density |
| 3 | `Raw` | – | biome (3 bits) | material | – | density |

Notes:

- `SubtypeShift = 30`, `BiomeShift = 24`.
- Density exists only for `Liquid`/`Raw` (`getType() > LastNoDensity`);
  `IsoThreshold = 127.5` (`Voxel::MaxDensity / 2`, map.h:128) decides the
  marching-cubes surface.
- `Air` stores an RGB color (albedo), alpha always 0.
- Pure water voxel value is `0x10000000` (Liquid, Water, density 0).
- "Solid" for collision = neither Air nor Liquid; Object voxels block like
  Raw (map.h:113-118).

## 7. Using `docs/scripts/read_sector.py`

Run from anywhere (default cache dir points at the client sandbox; override
with `--cache-dir`):

```text
python docs/scripts/read_sector.py column <wx> <wy> [--zmin -64 --zmax 127]
    Column summary at world x,y (meters): top non-air voxel + water range.
python docs/scripts/read_sector.py voxel <wx> <wy> <wz>
    Full decode of the voxel at a world position, with chunk/key info.
python docs/scripts/read_sector.py key <vx> <vy> <vz>
    Voxel position -> chunk lower corner, cache key, file path.
python docs/scripts/read_sector.py chunk <vx> <vy> <vz>
    Type histogram + per-z-slice water count of the containing chunk.
python docs/scripts/read_sector.py info <pack_id>
    Header of one cache file.
```

The script also exposes the reusable primitives (`pack_id`, `unpack_id`,
`chunk_key`, `SectorCache`, `decode_voxel`, Morton LUTs) for import in
ad-hoc analysis scripts.

Verified examples (session of 2026-12-16, lake near voxel (43831, −68606)):

- `column 21900 -34310` → voxel (43800, −68620): water voxel at z = 0, top
  non-air `0x10000000` (pure Water) — inside the lake.
- `chunk 43800 -68620 -4` → chunk (684, −1073, −1): 5641 Liquid voxels in
  slices z 58–63 (= global voxel z −6…−1), i.e. the water body sits just
  under the plane as expected.
- `column 21953.0 -34349.5` → voxel (43906, −68699): no water, top non-air
  at z = 14 (7.2 m) — dry hillside; this is what proved the fish-FX positions
  dumped there were on dry land (see `docs/DynFlora.md` § 7).

## 8. Related investigations

- Fish FX outside water / z-layer IG sectors: `docs/DynFlora.md` § 7.
- Paging pipeline and locks around these chunks: `docs/VoxelVolumePaging.md`.
