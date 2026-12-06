"""Score field-1 rows of the PM5544 bar band against field 0 (correct there).

For each frame dump: per field row in the bar band, for each of the 6 bars,
compare the row's chroma (U, V from RGB) with field 0's mean for that bar.
A bar sample is 'grey' if its chroma magnitude < 25% of field 0's, 'wrong'
if its hue differs by more than 45 degrees, else 'ok'.
usage: hue_rows.py a.ppm [b.ppm ...]
"""
import sys, math

def read_ppm(path):
    data = open(path, 'rb').read()
    parts = data.split(maxsplit=4)
    w, h = int(parts[1]), int(parts[2])
    return w, h, parts[4]

def uv(px):
    r, g, b = px
    y = 0.299 * r + 0.587 * g + 0.114 * b
    return 0.492 * (b - y), 0.877 * (r - y)

# Bar band in frame rows / columns (from the 768x576 dump): rows 190-275,
# six bars between x=130 and x=650.
ROW0, ROW1, X0, X1 = 190, 274, 130, 650
for path in sys.argv[1:]:
    w, h, px = read_ppm(path)
    def at(x, y):
        i = (y * w + x) * 3
        return px[i], px[i + 1], px[i + 2]
    bars = [(X0 + (X1 - X0) * (k + 0.5) / 6.0) for k in range(6)]
    def bar_uv(y, k):
        su = sv = 0.0
        cx = int(bars[k])
        for x in range(cx - 20, cx + 21):
            u, v = uv(at(x, y))
            su += u; sv += v
        return su / 41, sv / 41
    ref = []
    for k in range(6):
        su = sv = 0.0; n = 0
        for y in range(ROW0 + (ROW0 % 2), ROW1, 2):   # field 0 = even frame rows
            u, v = bar_uv(y, k); su += u; sv += v; n += 1
        ref.append((su / n, sv / n))
    ok = grey = wrong = 0
    for y in range(ROW0 + 1 - (ROW0 % 2), ROW1, 2):   # field 1 = odd frame rows
        for k in range(6):
            u, v = bar_uv(y, k)
            ru, rv = ref[k]
            mag, rmag = math.hypot(u, v), math.hypot(ru, rv)
            if mag < 0.25 * rmag:
                grey += 1; continue
            d = math.degrees(math.atan2(v, u) - math.atan2(rv, ru))
            d = (d + 180) % 360 - 180
            if abs(d) > 45: wrong += 1
            else: ok += 1
    tot = ok + grey + wrong
    print(f"{path.split('/')[-1]:28s} field-1 bar samples: ok {100*ok/tot:5.1f}%  grey {100*grey/tot:5.1f}%  wrong-hue {100*wrong/tot:5.1f}%")
