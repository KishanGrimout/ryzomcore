#!/usr/bin/env python3
"""Analyze which alpha-noise sets (A/B/C/D) and displacement maps each tileset uses,
across all biome .bank files. Usage: analyze_transitions.py <texture_tiles_root>"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from read_bank import read_bank


def main():
    root = sys.argv[1]
    for biome in sorted(os.listdir(root)):
        biome_dir = os.path.join(root, biome)
        if not os.path.isdir(biome_dir):
            continue
        banks = [f for f in os.listdir(biome_dir) if f.endswith('.bank')]
        for bank_file in sorted(banks):
            path = os.path.join(biome_dir, bank_file)
            try:
                bank = read_bank(path)
            except Exception as e:
                print(f"{biome}/{bank_file}: ERROR {e}")
                continue
            print(f"\n=== {biome}/{bank_file} (version {bank['version']}, "
                  f"{len(bank['tilesets'])} tilesets, {len(bank['tiles'])} tiles, "
                  f"{len(bank['displacement_maps'])} displacement maps) ===")
            for i, ts in enumerate(bank['tilesets']):
                # alpha sets used by transitions
                alpha_sets = {}
                diffuse_families = set()
                for slot, tile_idx in enumerate(ts['transitions']):
                    if tile_idx < 0:
                        continue
                    t = bank['tiles'][tile_idx]
                    alpha = t['alpha'].replace('\\', '/')
                    diffuse = t['diffuse'].replace('\\', '/')
                    if alpha:
                        parts = alpha.split('/')
                        aset = parts[-2] if len(parts) >= 2 else alpha
                        alpha_sets[aset] = alpha_sets.get(aset, 0) + 1
                    if diffuse:
                        diffuse_families.add(diffuse.split('/')[0])
                # displacement maps used: _DisplacementBitmap[slot] indexes the
                # bank's _DisplacementMap array (CTileNoise filenames), NOT tiles.
                disp = []
                for slot, map_idx in enumerate(ts['displace']):
                    if map_idx == 0:
                        continue
                    if map_idx < len(bank['displacement_maps']):
                        disp.append(bank['displacement_maps'][map_idx].replace('\\', '/'))
                print(f"  [{i:2}] {ts['name']!r}: alpha_sets={alpha_sets} "
                      f"diffuse_folders={sorted(diffuse_families)}")
                if disp:
                    print(f"       displace: {disp}")


if __name__ == '__main__':
    main()
