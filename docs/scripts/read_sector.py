#!/usr/bin/env python3
"""read_sector.py -- standalone reader for the dynworld client voxel sector cache.

Decodes the files written by CDiskFileDataBase (cache/map/<pack_id>.sector) so
that terrain/water/object data can be inspected without running the client.
Companion of docs/DynVoxelSectorData.md, which documents the format this
script implements (sources: map_sector.h, voxel.h, disk_file_db.h,
map_cache_manager.cpp).

Requires: Python 3.8+, no third-party packages.

Usage:
  python read_sector.py info   <pack_id>                        # header of one cache file
  python read_sector.py voxel  <wx> <wy> <wz>                   # world position (meters) -> voxel dump
  python read_sector.py column <wx> <wy> [--zmin Z] [--zmax Z]  # column summary at world x,y
  python read_sector.py key    <vx> <vy> <vz>                   # voxel position -> chunk file key
  python read_sector.py chunk  <vx> <vy> <vz>                   # decode whole 64^3 chunk (z histogram)

World coordinates are meters; voxel = world * 2 (VoxelSizeShift = 1),
floored toward -infinity (python // on ints does exactly that).
"""

import argparse
import lzma
import math
import os
import struct
import sys
from collections import Counter

# ---------------------------------------------------------------------------
# Configuration
# ---------------------------------------------------------------------------

# Default client cache directory (CDiskFileDataBase::ms_defaultPath,
# disk_file_db.cpp:19, relative to the client run directory).
DEFAULT_CACHE_DIR = r"D:\Programmation\ryzomcore\pipeline\client_dev\local\cache\map"

# PolyVox PagedVolume chunk side, in voxels (map.cpp: new TVolume(pager,
# memoryLimit, 64, ...)). Chunks are stored one file per TLoadingSector,
# i.e. one file covers exactly one 64^3-voxel chunk.
CHUNK_SIDE = 64

# Voxel value constants (voxel.h).
TYPE_SHIFT = 27
BIOME_SHIFT = 24
SUBTYPE_SHIFT = 30
FIELD_MASK = 0x7
SUBTYPE_MASK = 0x3
TYPE_AIR, TYPE_OBJECT, TYPE_LIQUID, TYPE_RAW = 0, 1, 2, 3
TYPE_NAMES = {0: "Air", 1: "Object", 2: "Liquid", 3: "Raw"}
ISO_THRESHOLD = 127.5  # map.h:128 (Voxel::MaxDensity / 2)

# TLoadingSector = CSector<5>: SideSize 32 m, SideSizeInVoxels 64.
# Cache keys use TLoadingSector::getRegionId (one chunk per key).
SECTOR_SIDE_VOXELS = 64


# ---------------------------------------------------------------------------
# Sector id packing (CSector::s_posToId, map_sector.h)
# ---------------------------------------------------------------------------

def pack_id(sx: int, sy: int, sz: int) -> int:
    """Pack sector coordinates into the 64-bit cache-file key.

    Layout: [pz:20][py:22][px:22], each component biased so negatives wrap:
    x,y offset +2097151 (22 bits), z offset +524287 (20 bits).
    """
    px = (sx + 2097151) & ((1 << 22) - 1)
    py = (sy + 2097151) & ((1 << 22) - 1)
    pz = (sz + 524287) & ((1 << 20) - 1)
    return (pz << 44) | (py << 22) | px


def unpack_id(key: int):
    px = key & ((1 << 22) - 1)
    py = (key >> 22) & ((1 << 22) - 1)
    pz = (key >> 44) & ((1 << 20) - 1)
    return (px - 2097151, py - 2097151, pz - 524287)


def chunk_key(vx: int, vy: int, vz: int) -> int:
    """Cache key of the 64^3 chunk containing voxel (vx, vy, vz).

    TLoadingSector::getRegionId(regionLower) with the chunk's lower corner:
    floor division by SideSizeInVoxels (64). Python // is floor for
    negatives, matching the C++ adjustment in map_sector.h:70-75.
    """
    return pack_id(vx // SECTOR_SIDE_VOXELS,
                   vy // SECTOR_SIDE_VOXELS,
                   vz // SECTOR_SIDE_VOXELS)


def sector_id_world(wx: float, wy: float, wz: float, sector_pow: int):
    """Sector coordinates (TLoadingSector or TIGSector) containing a world pos.

    sector_pow 5 = TLoadingSector (32 m), 6 = TIGSector (64 m).
    """
    side = float(1 << sector_pow)  # meters
    # CSector::s_worldToSector: floor of world/side (verified against usage).
    return (int(math.floor(wx / side)),
            int(math.floor(wy / side)),
            int(math.floor(wz / side)))


# ---------------------------------------------------------------------------
# Morton ordering (PagedVolumeChunk::index, polyvox PagedVolumeChunk.inl:116)
# ---------------------------------------------------------------------------

def _build_morton(bits: int):
    mx, my, mz = [], [], []
    for i in range(1 << bits):
        vx = vy = vz = 0
        for b in range(bits):
            if (i >> b) & 1:
                vx |= 1 << (3 * b)
                vy |= 1 << (3 * b + 1)
                vz |= 1 << (3 * b + 2)
        mx.append(vx)
        my.append(vy)
        mz.append(vz)
    return mx, my, mz


MX, MY, MZ = _build_morton(6)  # 64 entries each -> 18-bit index

# Inverse: flat index -> (x, y, z) inside the chunk.
_INV_MORTON = {}
for _x in range(CHUNK_SIDE):
    for _y in range(CHUNK_SIDE):
        for _z in range(CHUNK_SIDE):
            _INV_MORTON[MX[_x] | MY[_y] | MZ[_z]] = (_x, _y, _z)


# ---------------------------------------------------------------------------
# Voxel decoding (voxel.h)
# ---------------------------------------------------------------------------

def v_type(v: int) -> int:
    return (v >> TYPE_SHIFT) & FIELD_MASK


def v_subtype(v: int) -> int:
    return (v >> SUBTYPE_SHIFT) & SUBTYPE_MASK


def v_param(v: int, shift: int) -> int:
    return (v >> shift) & 0xFF


def decode_voxel(v: int) -> dict:
    t = v_type(v)
    d = {"value": v, "type": TYPE_NAMES.get(t, "?%d" % t)}
    if t == TYPE_AIR:
        d["rgb"] = (v_param(v, 0), v_param(v, 8), v_param(v, 16))
    elif t == TYPE_OBJECT:
        d["sheet_id"] = v_param(v, 0) | (v_param(v, 8) << 8) | (v_param(v, 16) << 16)
        d["obj_subtype"] = "Static" if v_subtype(v) == 0 else "Dynamic"
    elif t == TYPE_LIQUID:
        d["liquid"] = "Water" if v_subtype(v) == 0 else "Sap"
        d["density"] = v_param(v, 0)
        d["material"] = v_param(v, 8)
    elif t == TYPE_RAW:
        d["material"] = v_param(v, 0)
        d["biome"] = (v >> BIOME_SHIFT) & FIELD_MASK
        d["density"] = v_param(v, 0)
    return d


def is_solid(v: int) -> bool:
    """Blocks movement: neither Air nor Liquid (map.h:113-118)."""
    t = v_type(v)
    return t != TYPE_AIR and t != TYPE_LIQUID


# ---------------------------------------------------------------------------
# Cache file loading
# ---------------------------------------------------------------------------

class SectorCache:
    """Loads and caches decoded 64^3 chunks from the client cache directory.

    File layout (map_cache_manager.cpp:99-156):
        [0]      u8   save version (must be 8)
        [1..4]   u32  SectorMetadata.m_revision (LE)
        [5]      u8   SectorMetadata.m_contentState (bitmask: 1=IsFull,
                      2=IsHeterogeneous, 4=HasObjects)
        [6..]         LZMA "alone" stream (5-byte props + 8-byte size header)
                      of 64^3 little-endian u32 voxel values, Morton-ordered.
    """

    def __init__(self, cache_dir: str = DEFAULT_CACHE_DIR):
        self.cache_dir = cache_dir
        self._chunks = {}

    def _path(self, key: int) -> str:
        return os.path.join(self.cache_dir, "%d.sector" % key)

    def load(self, vx: int, vy: int, vz: int):
        """Return (voxels_tuple, chunk_lower, meta) for the chunk at voxel pos,
        or None if the file does not exist."""
        key = chunk_key(vx, vy, vz)
        if key in self._chunks:
            return self._chunks[key]
        path = self._path(key)
        if not os.path.exists(path):
            self._chunks[key] = None
            return None
        raw = open(path, "rb").read()
        version = raw[0]
        if version != 8:
            raise ValueError("unsupported chunk save version %d in %s" % (version, path))
        revision, state = struct.unpack_from("<IB", raw, 1)
        data = lzma.decompress(raw[6:], format=lzma.FORMAT_ALONE)
        n = len(data) // 4
        voxels = struct.unpack("<%dI" % n, data)
        lower = ((vx >> 6) << 6, (vy >> 6) << 6, (vz >> 6) << 6)
        entry = (voxels, lower, {"key": key, "sector_xyz": unpack_id(key),
                                 "revision": revision, "state": state})
        self._chunks[key] = entry
        return entry

    def voxel_at(self, vx: int, vy: int, vz: int):
        """Decoded voxel at a global voxel position (0 if outside the cache)."""
        entry = self.load(vx, vy, vz)
        if entry is None:
            return None
        voxels, lower, _ = entry
        ox, oy, oz = vx - lower[0], vy - lower[1], vz - lower[2]
        if not (0 <= ox < CHUNK_SIDE and 0 <= oy < CHUNK_SIDE and 0 <= oz < CHUNK_SIDE):
            return None
        return voxels[MX[ox] | MY[oy] | MZ[oz]]

    def world_to_voxel(self, wx: float, wy: float, wz: float = 0.0):
        return (int(math.floor(wx * 2)), int(math.floor(wy * 2)),
                int(math.floor(wz * 2)))


# ---------------------------------------------------------------------------
# Commands
# ---------------------------------------------------------------------------

def cmd_info(args):
    key = int(args.key)
    path = os.path.join(args.cache_dir, "%d.sector" % key)
    raw = open(path, "rb").read()
    revision, state = struct.unpack_from("<IB", raw, 1)
    states = []
    if state & 1:
        states.append("IsFull")
    if state & 2:
        states.append("IsHeterogeneous")
    if state & 4:
        states.append("HasObjects")
    print("file:      %s" % path)
    print("pack_id:   %d  -> sector xyz %s" % (key, unpack_id(key)))
    print("version:   %d" % raw[0])
    print("revision:  %d" % revision)
    print("state:     %d (%s)" % (state, "|".join(states) or "IsEmpty"))
    print("payload:   %d bytes LZMA alone -> %d voxels expected"
          % (len(raw) - 6, CHUNK_SIDE ** 3))
    return 0


def cmd_voxel(args):
    cache = SectorCache(args.cache_dir)
    vx, vy, vz = cache.world_to_voxel(args.wx, args.wy, args.wz)
    print("world  (%.2f, %.2f, %.2f) m" % (args.wx, args.wy, args.wz))
    print("voxel  (%d, %d, %d)  [x2 per meter]" % (vx, vy, vz))
    print("chunk  key %d = sector %s" % (chunk_key(vx, vy, vz),
                                          unpack_id(chunk_key(vx, vy, vz))))
    entry = cache.load(vx, vy, vz)
    if entry is None:
        print("cache file MISSING for this chunk")
        return 1
    _, lower, meta = entry
    print("chunk  lower corner %s, revision %d, state %d" %
          (lower, meta["revision"], meta["state"]))
    v = cache.voxel_at(vx, vy, vz)
    for line in _fmt_voxel(v):
        print("  " + line)
    return 0


def cmd_column(args):
    cache = SectorCache(args.cache_dir)
    vx, vy, _ = cache.world_to_voxel(args.wx, args.wy)
    zmax, zmin = args.zmax, args.zmin
    print("world (%.2f, %.2f) -> voxel column (%d, %d), z in [%d, %d]"
          % (args.wx, args.wy, vx, vy, zmin, zmax))
    surface = None
    water = []
    missing = False
    for z in range(zmax, zmin - 1, -1):
        v = cache.voxel_at(vx, vy, z)
        if v is None:
            missing = True
            continue
        t = v_type(v)
        if t == TYPE_LIQUID:
            water.append(z)
        if surface is None and t != TYPE_AIR:
            surface = (z, v)
    if missing:
        print("  (some z layers have no cache file)")
    if surface:
        z, v = surface
        print("  top non-air voxel: z=%d (%.1f m) %s"
              % (z, (z + 0.5) / 2.0, _fmt_voxel(v)[0]))
    else:
        print("  top non-air voxel: none in range")
    if water:
        print("  water voxels: z %d..%d (%.2f..%.2f m), %d voxels"
              % (max(water), min(water), (min(water)) / 2.0,
                 (max(water) + 1) / 2.0, len(water)))
    else:
        print("  water voxels: none")
    return 0


def cmd_key(args):
    key = chunk_key(args.vx, args.vy, args.vz)
    print("voxel (%d, %d, %d)" % (args.vx, args.vy, args.vz))
    print("chunk lower (%d, %d, %d)"
          % ((args.vx >> 6) << 6, (args.vy >> 6) << 6, (args.vz >> 6) << 6))
    print("cache key %d = TLoadingSector %s" % (key, unpack_id(key)))
    print("file %s" % os.path.join(args.cache_dir, "%d.sector" % key))
    return 0


def cmd_chunk(args):
    cache = SectorCache(args.cache_dir)
    entry = cache.load(args.vx, args.vy, args.vz)
    if entry is None:
        print("cache file MISSING for chunk of voxel (%d, %d, %d)"
              % (args.vx, args.vy, args.vz))
        return 1
    voxels, lower, meta = entry
    print("chunk lower %s, key %d (sector %s), revision %d, state %d"
          % (lower, meta["key"], meta["sector_xyz"],
             meta["revision"], meta["state"]))
    types = Counter(TYPE_NAMES.get(v_type(v), "?") for v in voxels)
    print("type histogram: %s" % dict(types))
    # Water distribution per chunk z-slice (handy to locate a lake bottom).
    water_per_z = Counter()
    for idx, v in enumerate(voxels):
        if v_type(v) == TYPE_LIQUID:
            water_per_z[_INV_MORTON[idx][2]] += 1
    if water_per_z:
        print("water voxels per chunk-z: %s"
              % dict(sorted(water_per_z.items())))
    return 0


def _fmt_voxel(v) -> list:
    if v is None:
        return ["no data (outside cache)"]
    d = decode_voxel(v)
    out = ["value 0x%08X" % v]
    for k, val in d.items():
        if k != "value":
            out.append("%s=%s" % (k, val))
    return out


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.strip().splitlines()[0])
    p.add_argument("--cache-dir", default=DEFAULT_CACHE_DIR,
                   help="cache directory containing <pack_id>.sector files")
    sub = p.add_subparsers(dest="cmd", required=True)

    s = sub.add_parser("info", help="header of one cache file")
    s.add_argument("key", help="decimal pack_id (file name without .sector)")
    s.set_defaults(func=cmd_info)

    s = sub.add_parser("voxel", help="decode the voxel at a world position")
    s.add_argument("wx", type=float)
    s.add_argument("wy", type=float)
    s.add_argument("wz", type=float)
    s.set_defaults(func=cmd_voxel)

    s = sub.add_parser("column", help="column summary at world x,y")
    s.add_argument("wx", type=float)
    s.add_argument("wy", type=float)
    s.add_argument("--zmin", type=int, default=-64, help="min voxel z (default -64)")
    s.add_argument("--zmax", type=int, default=127, help="max voxel z (default 127)")
    s.set_defaults(func=cmd_column)

    s = sub.add_parser("key", help="voxel position -> chunk cache key")
    s.add_argument("vx", type=int)
    s.add_argument("vy", type=int)
    s.add_argument("vz", type=int)
    s.set_defaults(func=cmd_key)

    s = sub.add_parser("chunk", help="decode the 64^3 chunk at a voxel position")
    s.add_argument("vx", type=int)
    s.add_argument("vy", type=int)
    s.add_argument("vz", type=int)
    s.set_defaults(func=cmd_chunk)

    args = p.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
