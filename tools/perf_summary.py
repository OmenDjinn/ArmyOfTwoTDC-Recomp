#!/usr/bin/env python3
"""perf_summary.py RUN_DIR... [--from S] [--to S] : one line per test run for performance comparisons.

For the window (seconds since the run's first log line, default 205-270 = gameplay of the standard
autotest PRESS schedule): drawn frames/s and game speed ('Decouple:' lines, --ao2dc_fps_stats=true),
swap rate, memexport flush stalls and resolve readbacks ('Perf:' lines), host GPU utilisation
(gpu.csv from nvidia-smi, if the run has one) and the busiest threads (cpu.txt snapshot at 200 s).
"""
import csv, datetime, os, re, statistics, sys

args = [a for a in sys.argv[1:]]
t_from, t_to = 205.0, 270.0
if '--from' in args:
    i = args.index('--from'); t_from = float(args[i + 1]); del args[i:i + 2]
if '--to' in args:
    i = args.index('--to'); t_to = float(args[i + 1]); del args[i:i + 2]

ts_re = re.compile(r'^\[(\d{4}-\d\d-\d\d) (\d\d:\d\d:\d\d\.\d+)\]')
dec_re = re.compile(r'Decouple: modes 0x[0-9A-F]+, ([\d.]+) frames/s \(max ([\d.]+) ms\), ([\d.]+) steps/s at rate (\d+) \(game speed x([\d.]+)\)')
perf_re = re.compile(r'Perf: ([\d.]+) fps, resolve readbacks (\d+)/s .*?memexport (\d+) queued .*?, (\d+) flush stalls \((\d+) at swap, ([\d.]+) ms/s, max ([\d.]+) ms\)')
# Optional extra counters at the end of the Perf line (submissions per frame).
sub_re = re.compile(r'submissions ([\d.]+)/frame \(early ([\d.]+)\)')

for run in args:
    name = os.path.basename(run.rstrip('/'))
    t0 = None
    dec, perf = [], []
    wall0 = None
    for line in open(os.path.join(run, 'ui2.log'), errors='replace'):
        m = ts_re.match(line)
        if not m:
            continue
        t = datetime.datetime.strptime(m.group(1) + ' ' + m.group(2)[:15], '%Y-%m-%d %H:%M:%S.%f')
        if t0 is None:
            t0 = t
        s = (t - t0).total_seconds()
        if not (t_from <= s <= t_to):
            continue
        if wall0 is None:
            wall0 = t
        d = dec_re.search(line)
        if d:
            dec.append((float(d.group(1)), float(d.group(5))))
        p = perf_re.search(line)
        if p:
            q = sub_re.search(line)
            subs = (float(q.group(1)), float(q.group(2))) if q else None
            perf.append((float(p.group(1)), int(p.group(2)), int(p.group(4)), float(p.group(6)), subs))
    gpu = ''
    gpath = os.path.join(run, 'gpu.csv')
    if os.path.exists(gpath) and t0 is not None:
        vals = []
        for row in csv.reader(open(gpath)):
            if len(row) < 2:
                continue
            try:
                ts = datetime.datetime.strptime(row[0].strip(), '%Y/%m/%d %H:%M:%S.%f')
                util = float(row[1].strip().split()[0])
            except ValueError:
                continue
            s = (ts - t0).total_seconds()
            if t_from <= s <= t_to:
                vals.append(util)
        if vals:
            gpu = f'GPU {statistics.fmean(vals):.0f}%'
    threads = ''
    cpath = os.path.join(run, 'cpu.txt')
    if os.path.exists(cpath):
        txt = open(cpath).read()
        m = re.search(r'at 200s, process: (\d+)%\n((?:\s+[\d.]+ .+\n)+)', txt)
        if m:
            rows = [l.split(None, 1) for l in m.group(2).strip().splitlines()][:4]
            threads = f'CPU {m.group(1)}% (' + ', '.join(f'{r[1].strip()[:9]} {float(r[0]):.0f}' for r in rows) + ')'
    fps = f'{statistics.fmean(x[0] for x in dec):6.1f} fps' if dec else '   n/a fps'
    speed = f'x{statistics.fmean(x[1] for x in dec):.3f}' if dec else ''
    stalls = ''
    if perf:
        stalls = (f'swaps {statistics.fmean(p[0] for p in perf):.1f}/s, stalls {statistics.fmean(p[2] for p in perf) / 5:.0f}/s '
                  f'{statistics.fmean(p[3] for p in perf):.0f} ms/s, readbacks {statistics.fmean(p[1] for p in perf):.0f}/s')
        w = [p[4] for p in perf if p[4]]
        if w:
            stalls += f', submissions {statistics.fmean(x[0] for x in w):.1f}/frame (early {statistics.fmean(x[1] for x in w):.1f})'
    print(f'{name:38s} {fps} {speed:7s} {stalls}  {gpu}  {threads}')
