#!/usr/bin/env python3
"""Pasa a PNG las capturas "[fb] n y hex" del registro serie (dc_script.c): capturas.py registro salida.png"""
import re, sys
from PIL import Image, ImageDraw

shots = {}
for n, y, row in re.findall(r'\[fb\] (\d+) (\d+) ([0-9a-f]{640})', open(sys.argv[1], errors='replace').read()):
    shots.setdefault(int(n), {})[int(y)] = bytes.fromhex(row)
if not shots:
    sys.exit('sin capturas')
cols = min(4, len(shots))
sheet = Image.new('RGB', (cols * 320, (len(shots) + cols - 1) // cols * 240), 'magenta')
for i, n in enumerate(sorted(shots)):
    img = Image.new('RGB', (320, 240), 'magenta')
    img.putdata([((v >> 5) * 255 // 7, (v >> 2 & 7) * 255 // 7, (v & 3) * 85)
                 for y in range(240) for v in shots[n].get(y, bytes(320))])
    ImageDraw.Draw(img).text((4, 2), str(n), fill='yellow')
    sheet.paste(img, (i % cols * 320, i // cols * 240))
sheet.save(sys.argv[2])
print(len(shots), 'capturas')
