#!/usr/bin/env python3
"""Black frames and flicker in a run's captures (capture/tSSSS.S.ppm).

  tools/autotest_flicker.py RUN_DIR [T_FROM T_TO]
black: mean luminance below 0.5. dip: a capture at least 35% darker than both neighbours
(one-capture flicker). Prints counts and the episodes.
"""
import glob, os, re, sys

run = sys.argv[1]
t0 = float(sys.argv[2]) if len(sys.argv) > 2 else 0
t1 = float(sys.argv[3]) if len(sys.argv) > 3 else 1e9

def mean_luma(path):
    with open(path, 'rb') as f:
        data = f.read()
    parts = data.split(b'\n', 3)  # P6 / W H / 255 / pixels
    px = parts[3]
    idx = range(0, len(px) - 2, 3 * 7)  # every 7th pixel is plenty
    s = 0.0
    for i in idx:
        s += 0.299 * px[i] + 0.587 * px[i + 1] + 0.114 * px[i + 2]
    return s / max(1, len(idx))

caps = []
for p in glob.glob(os.path.join(run, 'capture', 't*.ppm')):
    t = float(re.match(r't(\d+\.\d)', os.path.basename(p)).group(1))
    if t0 <= t <= t1:
        caps.append((t, p))
caps.sort()
lum = [(t, mean_luma(p)) for t, p in caps]
black = [t for t, l in lum if l < 0.5]
dips = [lum[i][0] for i in range(1, len(lum) - 1)
        if lum[i][1] >= 0.5 and lum[i][1] < 0.65 * lum[i - 1][1] and lum[i][1] < 0.65 * lum[i + 1][1]]
episodes = []
for t in black:
    if episodes and t - episodes[-1][1] <= 0.15:
        episodes[-1][1] = t
    else:
        episodes.append([t, t])
print(f'{len(lum)} captures {lum[0][0] if lum else 0:.1f}-{lum[-1][0] if lum else 0:.1f}s: '
      f'{len(black)} black ({len(episodes)} episodes), {len(dips)} single-capture dips')
print('black episodes:', ', '.join(f'{a:.1f}-{b:.1f}' if b > a else f'{a:.1f}' for a, b in episodes))
print('dips:', ', '.join(f'{t:.1f}' for t in dips))
