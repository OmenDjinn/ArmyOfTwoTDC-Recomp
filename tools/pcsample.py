#!/usr/bin/env python3
"""Where the game's threads spend their time: sample PCs with gdb, name guest functions.

  tools/pcsample.py PID MAPFILE [ROUNDS] [THREAD_NAME_SUBSTR]

PID: the Wine process of "ArmyOfTwoTDC X360 Recomp.exe" (pgrep -f 'xwin-release\\\\ArmyOfTwo').
MAPFILE: a linker map of ao2dc_AO4_Main.dll - relink once with -Wl,/map:ao2dc_AO4_Main.map
appended to the DLL's link command (ninja -t commands ao2dc_AO4_Main.dll | tail -1). Each round
attaches gdb briefly (all threads stop for ~0.3 s), so expect hitches while it runs.
Wine maps the DLL anonymously at some base; it is found by its PE header (same SizeOfImage).
PCs in it map to the generated sub_XXXXXXXX names; others show gdb's symbol (libc ioctl /
syscall = ntsync / futex waits, ntdll SRW locks, ...).
"""
import bisect, collections, os, re, subprocess, sys, time

pid = int(sys.argv[1])
mapfile = sys.argv[2]
rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 25
name_filter = sys.argv[4] if len(sys.argv) > 4 else 'JobManager'
DLL = 'ao2dc_AO4_Main.dll'
IMAGE_BASE = 0x180000000

syms = []
for line in open(mapfile, errors='replace'):
    m = re.match(r'\s*[0-9a-f]{4}:[0-9a-f]{8}\s+(\S+)\s+([0-9a-f]{16})\s', line)
    if m and not m.group(1).startswith('__imp__'):
        syms.append((int(m.group(2), 16), m.group(1)))
syms.sort()
addrs = [a for a, _ in syms]

def pe_image_size(data):
    if len(data) < 0x200 or data[:2] != b'MZ':
        return None
    pe = int.from_bytes(data[0x3C:0x40], 'little')
    if data[pe:pe + 4] != b'PE\0\0':
        return None
    return int.from_bytes(data[pe + 24 + 56:pe + 24 + 60], 'little')  # SizeOfImage (PE32+)

maps = []
for line in open(f'/proc/{pid}/maps'):
    parts = line.split(None, 5)
    start, end = (int(x, 16) for x in parts[0].split('-'))
    maps.append((start, end, parts[5].strip() if len(parts) > 5 else ''))
want = pe_image_size(open(os.path.join(os.path.dirname(os.path.abspath(mapfile)), DLL), 'rb').read(0x1000))
dll_base = None
with open(f'/proc/{pid}/mem', 'rb') as mem:
    for start, end, path in maps:
        if end - start < 0x1000 or (path and not path.endswith(DLL)):
            continue
        try:
            mem.seek(start)
            if pe_image_size(mem.read(0x1000)) == want:
                dll_base = start
                break
        except OSError:
            continue
if dll_base is None:
    sys.exit(f'{DLL} not found in memory')

def module_of(pc):
    for start, end, path in maps:
        if start <= pc < end:
            return path.rsplit('/', 1)[-1] or 'anon'
    return '?'

names = {}
for t in os.listdir(f'/proc/{pid}/task'):
    try:
        names[int(t)] = open(f'/proc/{pid}/task/{t}/comm').read().strip()
    except OSError:
        pass
wanted = {tid for tid, n in names.items() if name_filter in n}
hist = collections.Counter()
per_thread = collections.defaultdict(collections.Counter)
total = 0
for _ in range(rounds):
    out = subprocess.run(['gdb', '-p', str(pid), '-batch', '-nx', '-ex', 'set pagination off',
                          '-ex', 'info threads'], capture_output=True, text=True).stdout
    for line in out.splitlines():
        m2 = re.search(r'\(LWP (\d+)\)', line)
        if not m2 or int(m2.group(1)) not in wanted:
            continue
        m = re.search(r'\b(0x[0-9a-f]{6,}) in (\S+)', line)
        if not m:
            continue
        pc, gdb_fn = int(m.group(1), 16), m.group(2)
        if dll_base <= pc < dll_base + want:
            va = pc - dll_base + IMAGE_BASE
            k = bisect.bisect_right(addrs, va) - 1
            fn = syms[k][1] if k >= 0 else hex(va)
        else:
            mod = module_of(pc)
            fn = f'{mod}:{gdb_fn}' if gdb_fn != '??' else f'{mod}:{pc:#x}'
        hist[fn] += 1
        per_thread[names.get(int(m2.group(1)))][fn] += 1
        total += 1
    time.sleep(0.15)
print(f'{DLL} at {dll_base:#x}; {total} samples ({rounds} rounds) of {len(wanted)} threads matching "{name_filter}"')
for fn, n in hist.most_common(25):
    print(f'{100.0 * n / max(total, 1):5.1f}%  {fn}')
for t, c in sorted(per_thread.items()):
    print(t, '|', ', '.join(f'{w} x{n}' for w, n in c.most_common(4)))
