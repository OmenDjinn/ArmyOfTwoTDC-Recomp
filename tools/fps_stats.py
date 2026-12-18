#!/usr/bin/env python3
"""fps_stats.py RUN_DIR [from_s to_s] : summarise the 'Decouple:' and 'Perf:' lines of a test run
(tools/autotest.sh with --ao2dc_fps_target and --ao2dc_fps_stats=true).

Prints the frame-rate log lines (mode switches, settings) and per-window averages of drawn frames,
simulation steps (game speed), frames without a step and alpha, plus the swap rate from Perf lines.
Times are seconds since the first log line of the run.
"""
import re, sys, datetime, os

run = sys.argv[1]
t_from = float(sys.argv[2]) if len(sys.argv) > 2 else 0.0
t_to = float(sys.argv[3]) if len(sys.argv) > 3 else 1e9
log = os.path.join(run, 'ui2.log')
ts_re = re.compile(r'^\[(\d{4}-\d\d-\d\d) (\d\d:\d\d:\d\d\.\d+)\]')
dec_re = re.compile(r'Decouple: modes 0x([0-9A-F]+), ([\d.]+) frames/s \(max ([\d.]+) ms\), ([\d.]+) steps/s at rate (\d+) \(game speed x([\d.]+)\), (\d+) frames without a step, alpha avg ([\d.-]+) min ([\d.-]+) max ([\d.-]+)')
perf_re = re.compile(r'Perf: ([\d.]+) fps.*worst frame ([\d.]+) ms')
t0 = None
rows, perf = [], []
for line in open(log, errors='replace'):
    m = ts_re.match(line)
    if not m:
        continue
    t = datetime.datetime.strptime(m.group(1) + ' ' + m.group(2)[:15], '%Y-%m-%d %H:%M:%S.%f')
    if t0 is None:
        t0 = t
    s = (t - t0).total_seconds()
    if 'Frame rate' in line and ('decoupled' in line or 'coupled (' in line or 'settings before' in line
                                 or 'hook entered' in line or 'ao2dc_fps_target =' in line):
        print(f'{s:7.1f}s {line.split("] ", 2)[-1].strip()}')
    if not (t_from <= s <= t_to):
        continue
    d = dec_re.search(line)
    if d:
        rows.append((s, int(d.group(1), 16), float(d.group(2)), float(d.group(3)), float(d.group(4)),
                     int(d.group(5)), float(d.group(6)), int(d.group(7)), float(d.group(8)),
                     float(d.group(9)), float(d.group(10))))
    p = perf_re.search(line)
    if p:
        perf.append((s, float(p.group(1)), float(p.group(2))))

def window(rs, a, b):
    return [r for r in rs if a <= r[0] < b]

if rows:
    print(f'\n{"window":>12} {"modes":>6} {"frames/s":>9} {"max ms":>7} {"steps/s":>8} {"speed":>6} {"0-step/s":>8} {"alpha avg":>9}')
    start = rows[0][0]
    end = rows[-1][0]
    w = 10.0
    a = start
    while a <= end:
        rs = window(rows, a, a + w)
        if rs:
            n = len(rs)
            modes = 0
            for r in rs:
                modes |= r[1]
            print(f'{a:6.0f}-{a + w:<5.0f} {modes:>#6x} {sum(r[2] for r in rs) / n:9.1f} {max(r[3] for r in rs):7.1f} '
                  f'{sum(r[4] for r in rs) / n:8.1f} {sum(r[6] for r in rs) / n:6.3f} {sum(r[7] for r in rs) / n:8.1f} '
                  f'{sum(r[8] for r in rs) / n:9.2f}')
        a += w
if perf:
    print(f'\nPerf (swap rate): mean {sum(p[1] for p in perf) / len(perf):.1f} fps over {len(perf)} lines, '
          f'min {min(p[1] for p in perf):.1f}, max {max(p[1] for p in perf):.1f}, '
          f'mean worst frame {sum(p[2] for p in perf) / len(perf):.1f} ms')
