#!/usr/bin/env python3
"""Read a NeL CTileBank binary (.bank) file and dump its structure.

Format (CTileBank::_Version = 4, see nel/src/3d/tile_bank.cpp):
  serialCheck("BANK")  -> string: uint32 len + bytes
  serialVersion(4)     -> uint8 (0xFF then uint32 if >= 0xFF)
  serialCont(_DisplacementMap) : sint32 count + CTileNoise { serialVersion(0):uint8, string _FileName }
  serial(_AbsPath)     -> string
  serialCont(_LandVector)      : sint32 count + CTileLand { version:uint8, string _Name, set<string> _TileSet }
  serialCont(_TileSetVector)   : sint32 count + CTileSet (see CTileSet::serial)
  serialCont(_TileVector)      : sint32 count + CTile { version:uint8, uint32 _Flags, 3 strings (diffuse, additive, alpha) }

Strings are uint32 length + raw bytes. Bools are 1 byte. All integers little-endian.

Usage: read_bank.py <file.bank> [--tilesets] [--transitions] [--displace] [--tiles]
"""
import struct
import sys


class Reader:
    def __init__(self, data):
        self.data = data
        self.pos = 0

    def read(self, n):
        b = self.data[self.pos:self.pos + n]
        if len(b) != n:
            raise EOFError(f"read past end at {self.pos}")
        self.pos += n
        return b

    def u8(self):
        return self.read(1)[0]

    def u32(self):
        return struct.unpack('<I', self.read(4))[0]

    def i32(self):
        return struct.unpack('<i', self.read(4))[0]

    def string(self):
        n = self.u32()
        return self.read(n).decode('latin-1')

    def version(self):
        b = self.u8()
        if b == 0xFF:
            return self.u32()
        return b

    def border(self):
        self.version()          # CTileBorder::_Version = 0
        set_flag = self.u8()    # _Set bool
        width = self.i32()
        height = self.i32()
        counts = []
        for _ in range(4):      # top/bottom/left/right vector<CBGRA>: count then data
            n = self.i32()
            counts.append(n)
            self.read(n * 4)    # CBGRA = 4 bytes (B,G,R,A)
        return {'set': bool(set_flag), 'w': width, 'h': height, 'counts': counts}


def read_tileset(r):
    ver = r.version()           # CTileSet::_Version = 5
    surface = r.u32() if ver >= 5 else None
    oriented = r.u8() if ver >= 4 else None
    veg = r.string() if ver >= 3 else None
    displace = [r.u32() for _ in range(16)] if ver >= 2 else [0] * 16
    name = r.string()
    tile128 = [r.i32() for _ in range(r.i32())]
    tile256 = [r.i32() for _ in range(r.i32())]
    transitions = []
    for _ in range(48):
        tv = r.version()        # CTileSetTransition::_Version = 1
        transitions.append(r.i32())
    children = [r.string() for _ in range(r.i32())]  # set<string> _ChildName
    borders = {}
    borders['128_diffuse'] = r.border()
    borders['128_additive'] = r.border()
    borders['256_diffuse'] = r.border()
    borders['256_additive'] = r.border()
    trans_borders = []
    for _ in range(48):
        entry = {}
        for kind in ('diffuse', 'additive', 'alpha'):
            entry[kind] = r.border()
        trans_borders.append(entry)
    return {
        'version': ver, 'name': name, 'oriented': oriented, 'veg': veg,
        'displace': displace, 'tile128': tile128, 'tile256': tile256,
        'transitions': transitions, 'children': children,
        'borders': borders, 'trans_borders': trans_borders,
    }


def read_bank(path):
    with open(path, 'rb') as f:
        data = f.read()
    r = Reader(data)
    check = r.string()
    assert check == 'BANK', f"bad magic: {check!r}"
    ver = r.version()
    assert ver >= 2, f"unsupported bank version {ver}"
    displacement_maps = []
    if ver >= 4:
        for _ in range(r.i32()):
            r.version()         # CTileNoise version 0
            displacement_maps.append(r.string())
    abs_path = r.string() if ver >= 3 else ''
    lands = []
    tilesets = []
    tiles = []
    if ver >= 2:
        for _ in range(r.i32()):
            r.version()         # CTileLand version 0
            lands.append({'name': r.string(),
                          'tilesets': [r.string() for _ in range(r.i32())]})
        for _ in range(r.i32()):
            tilesets.append(read_tileset(r))
        for _ in range(r.i32()):
            tv = r.version()    # CTile::_Version = 4
            flags = r.u32()
            tiles.append({
                'version': tv, 'flags': flags,
                'rot': flags & 0xF,
                'group': (flags & 0xFFFFF0) >> 4,
                'free': bool(flags & 0x80000000),
                'diffuse': r.string(), 'additive': r.string(), 'alpha': r.string(),
            })
    return {
        'version': ver, 'displacement_maps': displacement_maps,
        'abs_path': abs_path, 'lands': lands,
        'tilesets': tilesets, 'tiles': tiles,
        'bytes_consumed': r.pos, 'file_size': len(data),
    }


def main():
    path = sys.argv[1]
    bank = read_bank(path)
    print(f"bank version {bank['version']}, {bank['bytes_consumed']}/{bank['file_size']} bytes consumed")
    print(f"abs_path: {bank['abs_path']!r}")
    print(f"displacement maps ({len(bank['displacement_maps'])}):")
    for i, name in enumerate(bank['displacement_maps']):
        print(f"  [{i:2}] {name}")
    print(f"lands: {[l['name'] for l in bank['lands']]}")
    for l in bank['lands']:
        print(f"  land {l['name']!r}: tilesets {l['tilesets']}")
    print(f"tilesets ({len(bank['tilesets'])}):")
    for i, ts in enumerate(bank['tilesets']):
        n_trans = sum(1 for t in ts['transitions'] if t >= 0)
        n_disp = sum(1 for d in ts['displace'] if d != 0)
        print(f"  [{i:2}] {ts['name']!r}: 128px={len(ts['tile128'])} 256px={len(ts['tile256'])} "
              f"transitions={n_trans}/48 displace_slots={n_disp}/16 children={ts['children']}")
    if '--transitions' in sys.argv:
        print("\ntransition detail (tileset, slot, tile index, tile diffuse/alpha, rot):")
        for i, ts in enumerate(bank['tilesets']):
            for slot, tile_idx in enumerate(ts['transitions']):
                if tile_idx < 0:
                    continue
                t = bank['tiles'][tile_idx]
                print(f"  ts[{i}] {ts['name']} slot {slot:2}: tile {tile_idx} "
                      f"diffuse={t['diffuse']!r} alpha={t['alpha']!r} rot={t['rot']}")
    if '--displace' in sys.argv:
        print("\ndisplacement slots (tileset, slot, tile index -> displacement map filename):")
        for i, ts in enumerate(bank['tilesets']):
            for slot, tile_idx in enumerate(ts['displace']):
                if tile_idx == 0:
                    continue
                # _DisplacementBitmap holds a tile index; the tile's diffuse name
                # is the displacement map file (32x32 grayscale).
                name = bank['tiles'][tile_idx]['diffuse'] if tile_idx < len(bank['tiles']) else '?'
                print(f"  ts[{i}] {ts['name']} slot {slot:2}: tile {tile_idx} -> {name!r}")
    if '--tiles' in sys.argv:
        print(f"\ntiles ({len(bank['tiles'])}):")
        for i, t in enumerate(bank['tiles']):
            if t['free']:
                continue
            print(f"  [{i:4}] rot={t['rot']} diffuse={t['diffuse']!r} alpha={t['alpha']!r}")


if __name__ == '__main__':
    main()
