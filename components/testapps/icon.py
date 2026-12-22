#!/usr/bin/env python3
"""icon.py NAME DIR: the test application's icon, a cube in the scene's colours, on green for Metal blue for OpenGL, and violet for
Shaders."""
import sys

from PIL import Image, ImageDraw

name, where = sys.argv[1:3]
back = {'GLTest': (24, 62, 122), 'MetalTest': (22, 96, 70), 'Shaders': (84, 48, 140)}[name]
for scale in (2, 3):
    n, big = 60 * scale, 60 * scale * 4
    image = Image.new('RGB', (big, big), back)
    draw = ImageDraw.Draw(image)
    c, r = big / 2, big * 0.33
    h = r * 0.866
    top, left, right = (c, c - r), (c - h, c - r / 2), (c + h, c - r / 2)
    low_left, low_right, low, mid = (c - h, c + r / 2), (c + h, c + r / 2), (c, c + r), (c, c)
    draw.polygon([top, right, mid, left], fill=(255, 204, 0))
    draw.polygon([left, mid, low, low_left], fill=(255, 59, 48))
    draw.polygon([mid, right, low_right, low], fill=(0, 122, 255) if name != 'GLTest' else (52, 199, 89))
    image.resize((n, n), Image.LANCZOS).save('%s/AppIcon60x60@%dx.png' % (where, scale))
