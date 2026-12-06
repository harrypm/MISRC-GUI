"""Luma edge quality, scale-free: black trail after bright-to-dark edges,
10-90% edge width (ns), and flat-area noise.

usage: quality.py <frame.pgm|ppm> <ns_per_px> [x0 x1 y0 y1]
  trail  - dip below the background 1..8 px after a falling edge, as a
           fraction of the edge height (median / mean)
  rise   - 10-90% width of those edges in ns (median)  -> sharpness
  noise  - median |second difference| in flat areas, as % of (bright-dark)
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
        return w, h, [px[y * w:(y + 1) * w] for y in range(h)]
    return w, h, [bytes((px[(y * w + x) * 3] * 77 + px[(y * w + x) * 3 + 1] * 150 + px[(y * w + x) * 3 + 2] * 29) >> 8
                        for x in range(w)) for y in range(h)]

path, nspp = sys.argv[1], float(sys.argv[2])
w, h, Y = read_luma(path)
x0, x1, y0, y1 = (int(v) for v in sys.argv[3:7]) if len(sys.argv) >= 7 else (w // 10, w - w // 10, h // 12, h - h // 12)
vals = sorted(v for r in Y[y0:y1] for v in r[x0:x1])
hi, lo = vals[int(len(vals) * .98)], vals[int(len(vals) * .05)]
span = max(1, hi - lo)
trails, rises, flat = [], [], []
for y in range(y0, y1):
    r = Y[y]
    x = x0 + 3
    while x < x1 - 26:
        bright = max(r[x - 3:x])
        if bright >= lo + .75 * span and r[x + 2] < bright - .5 * span:
            bg = sorted(r[x + 10:x + 25])[7]
            if bright - bg > .5 * span:
                trails.append((bg - min(r[x + 1:x + 9])) / (bright - bg))
                top, bot = bright - .1 * (bright - bg), bg + .1 * (bright - bg)
                a = next((k for k in range(x - 3, x + 9) if r[k] <= top), None)
                b = next((k for k in range(x - 3, x + 9) if r[k] <= bot), None)
                if a is not None and b is not None and b >= a:
                    rises.append((b - a + 1) * nspp)
            x += 25
        else:
            x += 1
    for x in range(x0 + 1, x1 - 1):
        if max(r[x - 1], r[x], r[x + 1]) - min(r[x - 1], r[x], r[x + 1]) < .08 * span:
            flat.append(abs(r[x - 1] - 2 * r[x] + r[x + 1]))
med = lambda v: sorted(v)[len(v) // 2] if v else float('nan')
n = len(trails)
print(f'{path.replace(chr(92), "/").split("/")[-1]:28s} edges {n:4d}  trail med {med(trails):+.3f} mean {sum(trails)/max(1,n):+.3f}'
      f'  rise {med(rises):5.0f} ns  noise {100 * (sum(flat) / max(1, len(flat))) / span:.2f}%')
