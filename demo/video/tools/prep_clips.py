"""Turns the transparent character clips (.mov with alpha) into sprite sheets the
renderer can step through frame by frame. Needs ffmpeg on PATH.
Usage: python -I tools/prep_clips.py <dir with 01-intro.mov ...> <scratch dir>"""
import sys, os, json, subprocess, glob, math
from PIL import Image

SRC, TMP = sys.argv[1], sys.argv[2]
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'assets')
CLIPS = {'intro': ('01-intro.mov', 12), 'clipboard': ('02-clipboard.mov', 12),
         'typing': ('03-typing.mov', 12), 'caught': ('04-caught.mov', 24)}
MAX_H = 800
meta = {}
for name, (file, fps) in CLIPS.items():
    d = os.path.join(TMP, name); os.makedirs(d, exist_ok=True)
    for f in glob.glob(os.path.join(d, '*.png')): os.remove(f)
    subprocess.run(['ffmpeg', '-y', '-loglevel', 'error', '-i', os.path.join(SRC, file),
                    '-vf', f'fps={fps}', '-pix_fmt', 'rgba', os.path.join(d, '%03d.png')], check=True)
    frames = [Image.open(f).convert('RGBA') for f in sorted(glob.glob(os.path.join(d, '*.png')))]
    box = None
    for im in frames:                                   # union bounding box, so nothing jitters
        b = im.getchannel('A').point(lambda v: 255 if v > 8 else 0).getbbox()
        if b: box = b if box is None else (min(box[0], b[0]), min(box[1], b[1]), max(box[2], b[2]), max(box[3], b[3]))
    s = min(1.0, MAX_H / (box[3] - box[1]))
    fw, fh = round((box[2] - box[0]) * s), round((box[3] - box[1]) * s)
    cols = math.ceil(math.sqrt(len(frames) * fh / fw))
    rows = math.ceil(len(frames) / cols)
    sheet = Image.new('RGBA', (cols * fw, rows * fh), (0, 0, 0, 0))
    for i, im in enumerate(frames):
        sheet.paste(im.crop(box).resize((fw, fh), Image.LANCZOS), ((i % cols) * fw, (i // cols) * fh))
    sheet.save(os.path.join(OUT, f'clip-{name}.png'))
    meta[name] = {'n': len(frames), 'fps': fps, 'fw': fw, 'fh': fh, 'cols': cols, 'rows': rows}
    print(name, meta[name], sheet.size)
print('CLIPS=' + json.dumps(meta))
