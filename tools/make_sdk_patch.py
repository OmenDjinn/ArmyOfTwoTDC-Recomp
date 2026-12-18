#!/usr/bin/env python3
"""Write a new SDK patch from the live SDK files and update the patch stamp.

  tools/make_sdk_patch.py WORKTREE NAME FILE...

(WORKTREE: git -C thirdparty/rexglue-sdk worktree add --detach /some/scratch/dir 90b55848; remove it after.)

WORKTREE: a git worktree of thirdparty/rexglue-sdk (any commit; it is reset to 90b55848). It gets
every existing patch except NAME applied and committed, then the live versions of FILE...,
committed; the new patch is that commit's diff. Then a fresh 90b55848 + all patches must equal the
live tree for every file any patch touches, and every modified/untracked file of the live SDK must be
one of them (configure's libmspack/cabextract symlink stand-ins excepted). Only then is the stamp
(sha256 of "name:sha256;" for the sorted set, as cmake/apply_sdk_patches.cmake computes it) written.
"""
import hashlib, os, re, shutil, subprocess, sys

R = '/mnt/alpha/Dev/third-party/ArmyOfTwoTDC-Recomp'
S = R + '/thirdparty/rexglue-sdk'
P = R + '/thirdparty/patches'
W, NAME, FILES = sys.argv[1], sys.argv[2], sys.argv[3:]
assert re.match(r'^\d{4}-[a-z0-9-]+\.patch$', NAME), NAME
assert FILES


def sh(*args, cwd=W):
    r = subprocess.run(args, cwd=cwd, capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"FAILED {' '.join(args)}\n{r.stdout}\n{r.stderr}")
    return r.stdout


def read(path):
    with open(path, 'rb') as f:
        return f.read()


def commit(msg):
    sh('git', 'add', '-A')
    sh('git', '-c', 'user.name=ao2dc', '-c', 'user.email=ao2dc@localhost', 'commit', '-q', '--allow-empty', '-m', msg)


def apply_series(names):
    sh('git', 'reset', '-q', '--hard', '90b55848')
    sh('git', 'clean', '-qfdx')
    for n in names:
        sh('git', 'apply', '--ignore-whitespace', os.path.join(P, n))


old = sorted(n for n in os.listdir(P) if n.endswith('.patch') and n != NAME)
apply_series(old)
commit('existing patches')
for f in FILES:
    os.makedirs(os.path.dirname(os.path.join(W, f)), exist_ok=True)
    shutil.copyfile(os.path.join(S, f), os.path.join(W, f))
commit(NAME)
diff = sh('git', 'diff', 'HEAD~1', 'HEAD')
assert diff.strip(), 'no difference: nothing to patch'
with open(os.path.join(P, NAME), 'w', newline='') as f:
    f.write(diff)
print(f'wrote {NAME}: {len(diff.splitlines())} lines')

# A fresh apply of the whole set must equal the live tree.
series = sorted(old + [NAME])
apply_series(series)
touched = set()
for n in series:
    for line in open(os.path.join(P, n), errors='replace'):
        m = re.match(r'\+\+\+ b/(\S+)', line)
        if m:
            touched.add(m.group(1))
bad = [f for f in sorted(touched) if not os.path.exists(os.path.join(S, f)) or
       read(os.path.join(W, f)) != read(os.path.join(S, f))]
live_changed = set()
for line in sh('git', 'status', '--porcelain', '--untracked-files=all', cwd=S).splitlines():
    path = line[3:]
    if path == '.ao2dc_patches_applied':
        continue
    if re.search(r'(libmspack|cabextract)', path):
        continue  # configure's symlink stand-ins, not patch content
    live_changed.add(path)
extra = sorted(live_changed - touched)
print('touched files:', len(touched))
if bad or extra:
    print('MISMATCH:', bad)
    print('live changes in no patch:', extra)
    sys.exit(1)
print(f'fresh 90b55848 + {len(series)} patches equals the live SDK tree')

h = ''
for n in sorted(os.listdir(P)):
    if n.endswith('.patch'):
        h += f'{n}:{hashlib.sha256(read(os.path.join(P, n))).hexdigest()};'
stamp = hashlib.sha256(h.encode()).hexdigest()
with open(os.path.join(S, '.ao2dc_patches_applied'), 'w') as f:
    f.write(stamp)
print('stamp', stamp)
