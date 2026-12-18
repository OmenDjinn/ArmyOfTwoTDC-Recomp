#!/usr/bin/env python3
"""Scan a frame dump (logs/dump of ao2dc_dump_resolves) for NaN / Inf / black resolves.

  tools/dumpscan.py DUMP_DIR

File names: NNN_wADDR_bBASE_fFMT_pPITCH_hH_eE[_sSXxSY_SSTART_LLEN].bin. Scaled dumps hold the
whole current scaled range from the destination base (each guest texel = SX*SY host samples in a
row); the written extent starts at (w - b) * SX * SY in the file. Sample 0 is analysed. Prints one
line per resolve in frame order: format, size, share of all-zero texels, NaN / Inf counts, max and
mean - compare a lit and a black frame of the same scene to find where a frame goes wrong.
"""
import glob, math, os, re, struct, sys

FMT = {2: ('k_8', 1, 'u8'), 6: ('k_8_8_8_8', 4, 'u8'), 7: ('k_2_10_10_10', 4, 'u32'),
       10: ('k_8_8', 2, 'u8'), 24: ('k_16', 2, 'u16'), 25: ('k_16_16', 4, 'u16'),
       26: ('k_16_16_16_16', 8, 'u16'), 30: ('k_16_FLOAT', 2, 'f16'), 31: ('k_16_16_FLOAT', 4, 'f16'),
       32: ('k_16_16_16_16_FLOAT', 8, 'f16'), 33: ('k_32', 4, 'u32'), 36: ('k_32_FLOAT', 4, 'f32'),
       37: ('k_32_32_FLOAT', 8, 'f32'), 38: ('k_32_32_32_32_FLOAT', 16, 'f32'),
       16: ('k_10_11_11', 4, 'u32'), 17: ('k_11_11_10', 4, 'u32')}

def half(h):
    e, m = (h >> 10) & 31, h & 0x3FF
    s = -1.0 if h & 0x8000 else 1.0
    if e == 31:
        return float('nan') if m else s * float('inf')
    if e == 0:
        return s * m * 2.0 ** -24
    return s * (1 + m / 1024.0) * 2.0 ** (e - 15)

rx = re.compile(r'(\d+)_w([0-9A-F]+)_b([0-9A-F]+)_f(\d+)_p(\d+)_h(\d+)_e(\d+)'
                r'(?:_s(\d+)x(\d+)_S([0-9A-F]+)_L([0-9A-F]+))?\.bin')
for path in sorted(glob.glob(os.path.join(sys.argv[1], '*.bin'))):
    m = rx.match(os.path.basename(path))
    if not m:
        continue
    seq, w, b, fmt, pitch, height, endian = (int(m.group(1)), int(m.group(2), 16),
                                             int(m.group(3), 16), int(m.group(4)),
                                             int(m.group(5)), int(m.group(6)), int(m.group(7)))
    data = open(path, 'rb').read()
    name, texel, kind = FMT.get(fmt, (f'fmt{fmt}', 4, 'raw'))
    if m.group(8):
        sx, sy = int(m.group(8)), int(m.group(9))
        area = sx * sy
        length = int(m.group(11), 16)
        start = (w - b) * area
        texels = [data[start + i * area * texel: start + i * area * texel + texel]
                  for i in range(length // texel) if start + (i + 1) * area * texel <= len(data)]
        scaled = f'{sx}x{sy}'
    else:
        texels = [data[i:i + texel] for i in range(0, len(data) - texel + 1, texel)]
        scaled = '1x'
    n = len(texels)
    if not n:
        continue
    nan = inf = zero = cnt = 0
    total = mx = 0.0
    for t in texels:
        if kind == 'f16':
            vals = [half(v) for v in struct.unpack('>%dH' % (len(t) // 2), t)]
        elif kind == 'f32':
            vals = list(struct.unpack('>%df' % (len(t) // 4), t))
        elif kind == 'u8':
            vals = [v / 255.0 for v in t]
        elif kind == 'u16':
            vals = [v / 65535.0 for v in struct.unpack('>%dH' % (len(t) // 2), t)]
        else:
            vals = [float(v) for v in struct.unpack('>%dI' % (len(t) // 4), t)]
        if all(v == 0 for v in vals):
            zero += 1
        for v in vals:
            if math.isnan(v):
                nan += 1
            elif math.isinf(v):
                inf += 1
            else:
                total += v
                cnt += 1
                mx = max(mx, abs(v))
    flag = '  <-- NaN/Inf' if nan or inf else ('  <-- all zero' if zero == n else '')
    print(f'{seq:03d} {name:<20} {scaled:<4} w{w:08X} b{b:08X} {pitch}x{height} e{endian}: '
          f'{n} texels, zero {100.0 * zero / n:5.1f}%, nan {nan}, inf {inf}, '
          f'max {mx:.4g}, mean {total / max(cnt, 1):.4g}{flag}')
