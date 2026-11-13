#!/bin/sh
# Rebuild vita/sce_sys/icon0.png (128x128, 8-bit palette) from vita/icon-src.png.
# Square crop around the logo sized to fit the round bubble, clean downscale, light sharpen, pngquant palette.
set -e
T=$(mktemp -d)
python3 - "$T/tc.png" <<'PY'
import sys
from PIL import Image, ImageFilter
im = Image.open('vita/icon-src.png').convert('RGB')
cx, cy, half = 622, 592, 530
im = im.crop((cx-half, cy-half, cx+half, cy+half)).resize((256,256), Image.BOX).resize((128,128), Image.LANCZOS)
im.filter(ImageFilter.UnsharpMask(radius=0.7, percent=45, threshold=1)).save(sys.argv[1])
PY
pngquant --force --speed 1 --quality 0-100 --floyd=0.35 --strip -o vita/sce_sys/icon0.png "$T/tc.png"
rm -rf "$T"
