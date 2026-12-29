#!/usr/bin/env python3
"""Analyze the transition alpha masks (transitions/alphanoise{X}/alpha_noise*.png).

The masks are grayscale (mode L) images: pixel value = blend factor
(0 = background material, 255 = foreground material). Set 'a' files are named
alpha_noise_{ID}.png; sets b/c/d use alpha_noiseb_/c_/d_{ID}.png.

Answers: do the 4 sets (A/B/C/D) differ in character, and are same-ID masks across
sets the same shape? Measures per mask: size, luminance stats, border profile (the
wiki requires matching borders so masks tile), and pairwise comparison across sets.

Usage: analyze_alpha_masks.py <texture_tiles_root> [biome]
"""
import os
import sys
from PIL import Image

IDS = ['00', '01', '02', '06', '07', '08', '12', '13', '14', '18', '19', '20']
SETS = ['a', 'b', 'c', 'd']
# file name pattern per set
NAMES = {'a': 'alpha_noise_{i}.png', 'b': 'alpha_noiseb_{i}.png',
         'c': 'alpha_noisec_{i}.png', 'd': 'alpha_noised_{i}.png'}


def load_mask(path):
    img = Image.open(path)
    if img.mode != 'L':
        img = img.convert('L')
    return img.size, img


def border_profile(img, size):
    w, h = size
    px = img.load()
    top = sum(px[x, 0] for x in range(w)) / w
    bottom = sum(px[x, h - 1] for x in range(w)) / w
    left = sum(px[0, y] for y in range(h)) / h
    right = sum(px[w - 1, y] for y in range(h)) / h
    return top, bottom, left, right


def stats(img, size):
    w, h = size
    hist = img.histogram()
    total = w * h
    mean = sum(i * c for i, c in enumerate(hist)) / total
    opaque = sum(hist[250:]) / total
    transparent = sum(hist[:6]) / total
    return mean, opaque, transparent


def main():
    root = sys.argv[1]
    biome = sys.argv[2] if len(sys.argv) > 2 else 'desert'
    base = os.path.join(root, biome, 'transitions')
    masks = {}
    for s in SETS:
        for i in IDS:
            p = os.path.join(base, f'alphanoise{s}', NAMES[s].format(i=i))
            if not os.path.exists(p):
                print(f'MISSING: {p}')
                continue
            size, img = load_mask(p)
            masks[(s, i)] = (size, img)

    print(f'Loaded {len(masks)} masks from {biome}/transitions')
    sizes = {m[0] for m in masks.values()}
    print(f'Sizes: {sizes}')

    print('\n=== Per-mask stats ===')
    print(f'{"set":4} {"id":4} {"mean":>6} {"opaque%":>8} {"transp%":>8}  borders(t,b,l,r)')
    for s in SETS:
        for i in IDS:
            if (s, i) not in masks:
                continue
            size, img = masks[(s, i)]
            mean, opaque, transp = stats(img, size)
            t, b, l, r = border_profile(img, size)
            print(f'{s:4} {i:4} {mean:6.1f} {opaque*100:7.1f}% {transp*100:7.1f}%  '
                  f'{t:5.1f} {b:5.1f} {l:5.1f} {r:5.1f}')

    print('\n=== Cross-set comparison, same ID (mean abs pixel diff) ===')
    for i in IDS:
        row = f'ID {i}: '
        for s1, s2 in [('a', 'b'), ('a', 'c'), ('a', 'd'), ('b', 'c'), ('b', 'd'), ('c', 'd')]:
            if (s1, i) not in masks or (s2, i) not in masks:
                continue
            img1 = masks[(s1, i)][1]
            img2 = masks[(s2, i)][1]
            if img1.size != img2.size:
                row += f'{s1}{s2}=SIZE? '
                continue
            w, h = img1.size
            p1, p2 = img1.load(), img2.load()
            diff = sum(abs(p1[x, y] - p2[x, y]) for y in range(h) for x in range(w)) / (w * h)
            row += f'{s1}{s2}={diff:5.1f} '
        print(row)

    print('\n=== Set character summary ===')
    for s in SETS:
        means, opaques = [], []
        for i in IDS:
            if (s, i) not in masks:
                continue
            size, img = masks[(s, i)]
            mean, opaque, _ = stats(img, size)
            means.append(mean)
            opaques.append(opaque)
        if means:
            print(f'set {s}: mean lum avg={sum(means)/len(means):5.1f} '
                  f'min={min(means):5.1f} max={max(means):5.1f} | '
                  f'opaque fraction avg={sum(opaques)/len(opaques)*100:5.1f}%')

    # Border continuity: do opposite borders match (top==bottom, left==right)?
    print('\n=== Border self-consistency (top vs bottom, left vs right mean abs diff) ===')
    for s in SETS:
        for i in IDS:
            if (s, i) not in masks:
                continue
            size, img = masks[(s, i)]
            w, h = size
            px = img.load()
            tb = sum(abs(px[x, 0] - px[x, h - 1]) for x in range(w)) / w
            lr = sum(abs(px[0, y] - px[w - 1, y]) for y in range(h)) / h
            flag = 'OK' if tb < 5 and lr < 5 else 'MISMATCH'
            print(f'  {s} {i}: top-bottom={tb:5.1f} left-right={lr:5.1f} {flag}')


if __name__ == '__main__':
    main()
