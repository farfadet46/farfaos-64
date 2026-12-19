#!/usr/bin/env python3
"""genbrand.py -- FarfaOS 64 brand assets (logo + wallpapers), from FarfaOS's own generators.

    python3 tools/farfaos/genbrand.py

Writes:
  resources/logo/os_logo_{16,24,32,48,64,128,256}.png   FarfaOS logo (blue-violet orb, white "F");
                                                         tools/convert_icon.py turns them into os_logo.c
  resources/backgrounds/background.jpg                   default wallpaper: FarfaOS "Lueur" (dark)
  resources/backgrounds/farfaos-*.jpg                    the other FarfaOS wallpapers (2560x1440)

The logo is FarfaOS tools/genicons.py ic_start(); the wallpapers are FarfaOS theme.c
wall_params() + wallpaper_build() (soft light blobs on a vertical gradient), same
parameters, computed on the same 160x100 grid then smoothly enlarged.
Needs Pillow and numpy.
"""
import os
import numpy as np
from PIL import Image, ImageDraw

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')
S = 256


def vgrad(size, c1, c2):
    w, h = size
    t = np.linspace(0, 1, h)[:, None, None]
    a = np.array(c1, float)[None, None, :] * (1 - t) + np.array(c2, float)[None, None, :] * t
    return Image.fromarray(np.repeat(a, w, axis=1).astype(np.uint8), 'RGBA')


def logo():
    im = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    g = vgrad((S, S), (56, 182, 255, 255), (104, 64, 230, 255))
    m = Image.new('L', (S, S), 0)
    ImageDraw.Draw(m).rounded_rectangle((16, 16, 240, 240), 64, fill=255)
    im.alpha_composite(Image.composite(g, Image.new('RGBA', (S, S), (0, 0, 0, 0)), m))
    d = ImageDraw.Draw(im)
    d.line([(178, 72), (86, 72), (86, 190)], fill=(255, 255, 255, 255), width=28, joint='curve')
    d.line([(86, 130), (160, 130)], fill=(255, 255, 255, 255), width=26)
    return im


# FarfaOS theme.c wall_params(): (top, bottom, [(x, y, r, colour, alpha)])
WALLS = {
    'lueur-clair': (0xDCE8F7, 0xEEF1FA, [(0.70, 0.55, 0.55, 0x3F7DF0, 0.85), (0.55, 0.75, 0.45, 0x7A5AF0, 0.6),
                                         (0.85, 0.35, 0.35, 0x5CC8FF, 0.7), (0.20, 0.20, 0.40, 0xFFFFFF, 0.6)]),
    'lueur-sombre': (0x0A1024, 0x12112A, [(0.70, 0.55, 0.55, 0x2456D6, 0.85), (0.52, 0.78, 0.45, 0x6236C9, 0.7),
                                          (0.88, 0.30, 0.30, 0x1FA2F2, 0.6)]),
    'aurore-clair': (0xD8F0EC, 0xE8F4F8, [(0.30, 0.40, 0.50, 0x2BC4A0, 0.7), (0.70, 0.65, 0.55, 0x2F8FE0, 0.6),
                                          (0.50, 0.15, 0.35, 0xB0F0C8, 0.6)]),
    'aurore-sombre': (0x04161A, 0x061322, [(0.30, 0.45, 0.50, 0x0E9C7E, 0.75), (0.72, 0.62, 0.50, 0x1D5FB8, 0.7),
                                           (0.55, 0.15, 0.30, 0x3CD69B, 0.5)]),
    'crepuscule-clair': (0xF6E6E8, 0xF4EAF4, [(0.25, 0.70, 0.50, 0xFF8A5C, 0.75), (0.60, 0.55, 0.50, 0xE0559B, 0.6),
                                              (0.85, 0.30, 0.40, 0x8C6CF0, 0.55)]),
    'crepuscule-sombre': (0x1A0A16, 0x120A1E, [(0.25, 0.72, 0.50, 0xD9572B, 0.75), (0.60, 0.55, 0.50, 0xB02C78, 0.7),
                                               (0.86, 0.28, 0.38, 0x5B3AC4, 0.6)]),
}


def rgb(c):
    return np.array([(c >> 16) & 255, (c >> 8) & 255, c & 255], float)


def wallpaper(name, w=2560, h=1440):
    top, bot, blobs = WALLS[name]
    GW, GH = 160, 100
    v = np.linspace(0, 1, GH + 1)[:, None, None]
    u = np.linspace(0, 1, GW + 1)[None, :, None]
    col = rgb(top)[None, None, :] * (1 - v) + rgb(bot)[None, None, :] * v
    col = np.repeat(col, GW + 1, axis=1)
    aspect = w / h
    for (bx, by, br, bc, ba) in blobs:
        dx = (u - bx) * aspect
        dy = v - by
        t = 1.0 - (dx * dx + dy * dy) / (br * br)
        t = np.clip(t, 0, None)
        t = t * t * (3 - 2 * t) * ba
        col = col + (rgb(bc)[None, None, :] - col) * t
    grid = Image.fromarray(np.clip(col, 0, 255).astype(np.uint8), 'RGB')
    big = np.asarray(grid.resize((w, h), Image.BICUBIC)).astype(np.int16)
    yy, xx = np.mgrid[0:h, 0:w]
    noise = (((xx * 7 + yy * 13) & 3) - 1)[:, :, None]          # FarfaOS: light dither against banding
    return Image.fromarray(np.clip(big + noise, 0, 255).astype(np.uint8), 'RGB')


def main():
    lg = logo()
    for sz in (16, 24, 32, 48, 64, 128, 256):
        lg.resize((sz, sz), Image.LANCZOS).save(os.path.join(ROOT, 'resources', 'logo', f'os_logo_{sz}.png'))
    bg = os.path.join(ROOT, 'resources', 'backgrounds')
    for name in WALLS:
        wallpaper(name).save(os.path.join(bg, f'farfaos-{name}.jpg'), quality=90)
    wallpaper('lueur-sombre').save(os.path.join(bg, 'background.jpg'), quality=90)
    print('FarfaOS brand: 7 logo sizes, %d wallpapers, default = lueur-sombre' % len(WALLS))


if __name__ == '__main__':
    main()
