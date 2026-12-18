#!/usr/bin/env python3
"""Summarise the in-process sampling profiler's output (AO2DC_PROFILE_MS, src/main_hooks/stack_sampler.cpp).

  tools/profan.py PROFILE_DIR [FIRST_SECOND] [LAST_SECOND] [--group NAME] [--stacks N]

Reads PROFILE_DIR/NNNN.folded (windows whose start second is in [FIRST, LAST]) and prints, per thread
group (thread name without its trailing number, e.g. JobManager1..5 -> JobManager):
  - the share of samples by innermost function (self time), by innermost guest function (sub_X:
    which game code the time is attributed to, kernel calls included), by innermost SDK function,
  - the most common call stacks (function names only).
Frames of rexruntime.dll / rexgpu-xenos.dll are named from linker maps next to the DLLs in the
build folder (relink once with -Wl,/map:NAME.map); Wine DLLs from their export tables.
"""
import collections, glob, os, re, subprocess, sys

R = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.environ.get('AO2DC_BUILD', os.path.join(R, 'out/build/xwin-release'))
PROTON = os.environ.get('PROTONPATH', '/mnt/alpha/Protons/proton-wineland-11.0-20261106-x86_64_v3')

args = [a for a in sys.argv[1:]]
group_filter = None
n_stacks = 12
if '--group' in args:
    i = args.index('--group'); group_filter = args[i + 1]; del args[i:i + 2]
if '--stacks' in args:
    i = args.index('--stacks'); n_stacks = int(args[i + 1]); del args[i:i + 2]
pdir = args[0]
first = int(args[1]) if len(args) > 1 else 0
last = int(args[2]) if len(args) > 2 else 10 ** 9

_undname_cache = {}


def undname(names):
    todo = [n for n in names if n not in _undname_cache and n.startswith('?')]
    if todo:
        out = subprocess.run(['llvm-undname'], input='\n'.join(todo) + '\n', capture_output=True,
                             text=True).stdout.split('\n')
        # llvm-undname prints "name\nresult\n\n" per input, or "name\n\n" if it can't demangle it.
        res, i = {}, 0
        for n in todo:
            while i < len(out) and out[i] != n:
                i += 1
            if i + 1 < len(out) and out[i + 1]:
                res[n] = out[i + 1]
            i += 1
        for n, d in res.items():
            d = re.sub(r'^(public|private|protected): ', '', d)
            d = re.sub(r'\b(static|virtual) ', '', d)
            d = re.sub(r'__cdecl ', '', d)
            m = re.search(r'([\w:~<>,`\' ]+?)\(', d)
            _undname_cache[n] = m.group(1).split(' ')[-1] if m else d
    return [_undname_cache.get(n, n) for n in names]


def load_map(path):
    syms = []
    if not os.path.exists(path):
        return syms
    for line in open(path, errors='replace'):
        m = re.match(r'\s*[0-9a-f]{4}:[0-9a-f]{8}\s+(\S+)\s+([0-9a-f]{16})\s', line)
        if m and not m.group(1).startswith('__imp_'):
            syms.append((int(m.group(2), 16) - 0x180000000, m.group(1)))
    syms.sort()
    names = undname([n for _, n in syms])
    return [(a, n) for (a, _), n in zip(syms, names)]


def load_exports(dll):
    path = None
    for sub in ('lib/wine/x86_64-windows', 'lib64/wine/x86_64-windows'):
        p = os.path.join(PROTON, 'files', sub, dll)
        if os.path.exists(p):
            path = p
            break
    if not path:
        return []
    out = subprocess.run(['llvm-objdump', '-p', path], capture_output=True, text=True).stdout
    syms = []
    on = False
    for line in out.splitlines():
        if 'Export Table' in line:
            on = True
            continue
        m = re.match(r'\s+\d+\s+0x([0-9a-f]+)\s+(\S+)', line) if on else None
        if m:
            syms.append((int(m.group(1), 16), m.group(2)))
    syms.sort()
    return syms


_tables = {}


def table(mod):
    if mod not in _tables:
        if mod in ('rexruntime.dll', 'rexgpu-xenos.dll'):
            _tables[mod] = load_map(os.path.join(BUILD, mod[:-4] + '.map'))
        else:
            _tables[mod] = load_exports(mod)
    return _tables[mod]


_sym_cache = {}


def sym(frame):
    if frame in _sym_cache:
        return _sym_cache[frame]
    m = re.match(r'(sub_[0-9A-F]{8})\+0x[0-9A-F]+$', frame)
    if m:
        r = m.group(1)
    else:
        m = re.match(r'(.+?)\+0x([0-9A-F]+)$', frame)
        if not m:
            r = frame
        else:
            mod, off = m.group(1), int(m.group(2), 16)
            t = table(mod.lower())
            import bisect
            i = bisect.bisect_right(t, (off, '￿')) - 1
            short = mod.lower().replace('.dll', '')
            r = f'{short}!{t[i][1]}' if i >= 0 else f'{short}+0x{off:X}'
    _sym_cache[frame] = r
    return r


groups = collections.defaultdict(collections.Counter)  # group -> Counter(tuple(frames outer->inner))
files = sorted(glob.glob(os.path.join(pdir, '*.folded')))
used = []
for f in files:
    sec = int(os.path.basename(f).split('.')[0])
    if not (first <= sec <= last):
        continue
    used.append(sec)
    for line in open(f, errors='replace'):
        line = line.rstrip('\n')
        if not line:
            continue
        stack, _, n = line.rpartition(' ')
        parts = stack.split(';')
        name = re.sub(r' \(F[0-9A-F]+\)$', '', parts[0])
        g = re.sub(r'\d+$', '', name)
        if group_filter and group_filter not in g:
            continue
        groups[g][tuple(parts[1:])] += int(n)

print(f'windows: {used[0] if used else "-"}..{used[-1] if used else "-"} s ({len(used)} files)')
for g, stacks in sorted(groups.items(), key=lambda kv: -sum(kv[1].values())):
    total = sum(stacks.values())
    leaf = collections.Counter()
    guest = collections.Counter()
    sdk = collections.Counter()
    collapsed = collections.Counter()
    for frames, n in stacks.items():
        names = [sym(x) for x in frames]
        leaf[names[-1]] += n
        gi = next((nm for nm in reversed(names) if nm.startswith('sub_')), '(no guest frame)')
        guest[gi] += n
        si = next((nm for nm in reversed(names) if nm.startswith(('rexruntime!', 'rexgpu-xenos!'))), '-')
        sdk[si] += n
        # collapse: drop thread-start frames, merge consecutive duplicates
        c = []
        for nm in names:
            if nm.startswith(('ntdll!RtlUserThreadStart', 'kernel32!BaseThreadInitThunk', 'ucrtbase!')):
                continue
            if not c or c[-1] != nm:
                c.append(nm)
        collapsed[' > '.join(c[-9:])] += n
    print(f'\n===== {g}: {total} samples')
    for title, ctr, k in (('self (innermost function)', leaf, 18), ('innermost guest function', guest, 18),
                          ('innermost SDK function', sdk, 12)):
        print(f'-- {title}')
        for nm, n in ctr.most_common(k):
            print(f'  {100.0 * n / total:5.1f}%  {nm}')
    print('-- top stacks (innermost last, last 9 frames)')
    for st, n in collapsed.most_common(n_stacks):
        print(f'  {100.0 * n / total:5.1f}%  {st}')
