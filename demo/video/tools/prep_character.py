"""Crops the character drawings (transparent webp) and saves them as PNG assets.
Usage: python tools/prep_character.py <dir with 1.webp..4.webp>"""
import sys, os
from PIL import Image

SRC = sys.argv[1]
OUT = os.path.join(os.path.dirname(__file__), '..', 'assets')
NAMES = {'1': 'neutral', '2': 'typing', '3': 'caught', '4': 'worried'}
for key, name in NAMES.items():
    im = Image.open(os.path.join(SRC, key + '.webp')).convert('RGBA')
    im = im.crop(im.getchannel('A').point(lambda v: 255 if v > 8 else 0).getbbox())
    im.save(os.path.join(OUT, name + '.png'))
    print(name, im.size)
