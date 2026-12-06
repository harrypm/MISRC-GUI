"""Random dash count on a static scene: pixels that leave the per-pixel
temporal median by more than a fraction of the scene's luma span, in
horizontal runs of >= 3 px (a click/dropout dash, not grain).

usage: temporal_dash.py <x0> <x1> <y0> <y1> <frac> <frame> <frame> ...
Prints, per frame and on average, dark and bright dash pixels per 10k pixels
of the crop, so differently scaled decodes (TBC vs preview) compare directly.
"""
import sys

def read_luma(path):
    data = open(path, 'rb').read()
    tokens, pos = [], 0
    while len(tokens) < 4:
        while data[pos:pos + 1].isspace(): pos += 1
        s = pos
        while not data[pos:pos + 1].isspace(): pos += 1
        tokens.append(data[s:pos])
    kind, w, h = tokens[0], int(tokens[1]), int(tokens[2])
    px = data[pos + 1:]
    if kind == b'P5':
        return [px[y * w:(y + 1) * w] for y in range(h)]
    return [bytes((px[(y * w + x) * 3] * 77 + px[(y * w + x) * 3 + 1] * 150 + px[(y * w + x) * 3 + 2] * 29) >> 8
                  for x in range(w)) for y in range(h)]

x0, x1, y0, y1 = (int(v) for v in sys.argv[1:5])
frac = float(sys.argv[5])
frames = [read_luma(p) for p in sys.argv[6:]]
n = len(frames)
med = [[sorted(f[y][x] for f in frames)[n // 2] for x in range(x0, x1)] for y in range(y0, y1)]
vals = sorted(v for r in med for v in r)
span = vals[int(len(vals) * .98)] - vals[int(len(vals) * .05)]
thr = frac * span
area = (x1 - x0) * (y1 - y0) / 1e4
tot_d = tot_b = 0
for i, f in enumerate(frames):
    dark = bright = 0
    for yy in range(y0, y1):
        r, m = f[yy], med[yy - y0]
        for sign in (-1, 1):
            run = 0
            for xx in range(x0, x1 + 1):
                hit = xx < x1 and sign * (r[xx] - m[xx - x0]) > thr
                if hit: run += 1
                else:
                    if run >= 3:
                        if sign < 0: dark += run
                        else: bright += run
                    run = 0
    tot_d += dark; tot_b += bright
    print(f'  {sys.argv[6 + i].replace(chr(92), "/").split("/")[-1]:22s} dark {dark / area:7.1f}  bright {bright / area:7.1f}')
print(f'MEAN span {span}  dark {tot_d / n / area:7.1f}  bright {tot_b / n / area:7.1f}  per 10k px')
