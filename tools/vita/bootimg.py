#!/usr/bin/env python3
"""The boot pictures, from the user's LiveArea (vita/sce_sys/livearea/contents: the sky bg0.png, the Infinite World
logo frame1.png), as the Tenkaichi 3 and Conduit 2 ports have them:
  vita/sce_sys/pic0.png  the system's splash while the app loads (960 x 544, 8-bit palette, as the system wants)
  vita/boot.z            the same picture in full colour, which the port shows from its start until the game's
                         first picture (960 x 544 RGBA, zlib; plat_vita.c)
The sky scaled to cover the screen, the logo in the middle.

    bootimg.py   (from the repository's top)"""
import zlib
from PIL import Image
LA = 'vita/sce_sys/livearea/contents/'
bg = Image.open(LA + 'bg0.png').convert('RGB')
logo = Image.open(LA + 'frame1.png').convert('RGBA')
s = max(960 / bg.width, 544 / bg.height)
bgs = bg.resize((round(bg.width * s), round(bg.height * s)), Image.LANCZOS)
x0, y0 = (bgs.width - 960) // 2, (bgs.height - 544) // 2
pic = bgs.crop((x0, y0, x0 + 960, y0 + 544)).convert('RGBA')
lg = logo.resize((round(logo.width * 1.12), round(logo.height * 1.12)), Image.LANCZOS)
pic.alpha_composite(lg, ((960 - lg.width) // 2, (544 - lg.height) // 2 - 10))
open('vita/boot.z', 'wb').write(zlib.compress(pic.tobytes(), 9))
pic.convert('RGB').quantize(colors=256, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.FLOYDSTEINBERG).save(
    'vita/sce_sys/pic0.png', optimize=True)
print('vita/boot.z, vita/sce_sys/pic0.png')
