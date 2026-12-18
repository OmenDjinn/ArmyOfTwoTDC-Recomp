#!/usr/bin/env python3
"""camera_pacing.py RUN_DIR... : frame pacing and camera smoothness in the gameplay part of camera test runs
(tools/autotest.sh with --ao2dc_camera_trace=true; copy out/build/xwin-release/logs/camera_trace.csv into
the run folder; the windows assume PRESS="...,215-235/0.2:RX+,240-262/0.2:LY+,248-262/0.2:RX-").

Per run, for the turning window (camera trace 214-230 s) and the walk+turn window (246-258 s):
frame rate, frame interval CV, mean |difference| between consecutive intervals (alternation),
how evenly the content time advances against wall time, and the angular speed CV against wall time
(what the eye sees on an even display). Also the frame cap the smoothing settled on (MaxVariableFps).
"""
import csv, math, os, re, statistics, sys

def load(path):
    rows = []
    for r in csv.DictReader(open(path)):
        if r.get('view') != '0' or any(v in (None, '') for v in r.values()):
            continue
        rows.append({k: float(v) for k, v in r.items()})
    return rows

def ang(a, b):
    na = math.sqrt(sum(x * x for x in a)); nb = math.sqrt(sum(x * x for x in b))
    d = sum(x * y for x, y in zip(a, b)) / (na * nb)
    return math.degrees(math.acos(max(-1, min(1, d))))

def cv(v):
    m = statistics.fmean(v)
    return m, (statistics.pstdev(v) / m if m else 0)

for run in sys.argv[1:]:
    name = os.path.basename(run.rstrip('/'))
    rows = load(os.path.join(run, 'camera_trace.csv'))
    caps = [float(m.group(1)) for m in re.finditer(r'MaxVariableFps ([\d.]+)', open(os.path.join(run, 'ui2.log'), errors='replace').read())]
    print(f'== {name}: frame cap (MaxVariableFps) last 10 s values: {caps[-10:]}')
    for lo, hi, label in [(214000, 230000, 'turn'), (246000, 258000, 'walk+turn')]:
        w = [r for r in rows if lo <= r['t_ms'] < hi]
        if len(w) < 20:
            print(f'  {label}: too few frames ({len(w)})'); continue
        dts = [c['t_ms'] - p['t_ms'] for p, c in zip(w, w[1:])]
        fps = 1000.0 / statistics.fmean(dts)
        m, c = cv(dts)
        alt = statistics.fmean(abs(b - a) for a, b in zip(dts, dts[1:]))
        dct = [((c2['counter'] + c2['alpha']) - (p['counter'] + p['alpha'])) / 60 * 1000 for p, c2 in zip(w, w[1:])]
        mc, cc = cv(dct)
        speeds = [ang((p['r2x'], p['r2y'], p['r2z']), (c2['r2x'], c2['r2y'], c2['r2z'])) / (dt / 1000)
                  for p, c2, dt in zip(w, w[1:], dts) if dt > 0]
        ms, cs = cv(speeds)
        zero = sum(1 for p, c2 in zip(w, w[1:]) if c2['counter'] == p['counter'])
        print(f'  {label:9s}: {fps:5.1f} fps, frame interval {m:5.2f} ms CV {c:.3f}, consecutive change {alt:.2f} ms; '
              f'content step {mc:5.2f} ms CV {cc:.3f}; turn speed {ms:6.1f} deg/s CV {cs:.3f}; frames without a step {100*zero/len(dts):.0f}%')
