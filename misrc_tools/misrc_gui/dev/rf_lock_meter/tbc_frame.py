"""Extract one woven frame from a vhs-decode / ld-decode .tbc (16-bit luma)
as an 8-bit PGM, at an RF-file time (uses the .tbc.json fileLoc of field 1).

usage: tbc_frame.py <tbc> <json> <rf_rate_hz> <time_s> <out.pgm>
"""
import sys, json, struct
tbc, js, rate, t, out = sys.argv[1], sys.argv[2], float(sys.argv[3]), float(sys.argv[4]), sys.argv[5]
meta = json.load(open(js))
vp = meta['videoParameters']
w, h = vp['fieldWidth'], vp['fieldHeight']
black, white = vp['black16bIre'], vp['white16bIre']
fields = meta['fields']
start = fields[0]['fileLoc'] / rate
# the field whose RF position (fileLoc, in samples at `rate`) is nearest t,
# moved to a first field so the frame weaves in order
i = min(range(len(fields)), key=lambda k: abs(fields[k]['fileLoc'] / rate - t))
while i + 1 < len(fields) and not fields[i]['isFirstField']:
    i += 1
print(f'tbc starts at {start:.3f} s; using fields {i}+{i+1} (first={fields[i]["isFirstField"]}) for t={t}')
rows = []
with open(tbc, 'rb') as f:
    for k in (i, i + 1):
        f.seek(k * w * h * 2)
        data = f.read(w * h * 2)
        rows.append([struct.unpack_from('<%dH' % w, data, y * w * 2) for y in range(h)])
frame = []
for y in range(h):
    frame.append(rows[0][y]); frame.append(rows[1][y])
with open(out, 'wb') as o:
    o.write(b'P5\n%d %d\n255\n' % (w, len(frame)))
    for r in frame:
        o.write(bytes(max(0, min(255, int((v - black) / (white - black) * 219 + 16))) for v in r))
print('wrote', out, w, 'x', len(frame))
