"""resolve2png.py DUMP_DIR [OUT_DIR]: turn the resolve dumps written by ao2dc_dump_resolves
(NNN_wWRITTEN_bBASE_fFORMAT_pPITCH_hHEIGHT_eENDIAN.bin) into PNGs.

Each file holds guest memory from the written address; texels are Xenos 2D-tiled
(texture_util::GetTiledOffset2D). Visualisation only: 8-bit channels as is, 16-bit fixed as
value/256 offset, floats clamped to 0..1. The endian field is RB_COPY_DEST_INFO.copy_dest_endian
(0 none, 1 8in16, 2 8in32, 3 16in32); the dumped bytes are already big-endian words."""
import os, re, sys
import numpy as np
from PIL import Image

BPP = {2: 1, 6: 4, 22: 4, 23: 4, 26: 8, 31: 4, 32: 8, 36: 4, 37: 8, 38: 16}


def tiled_offset(x, y, pitch, log2):
    pitch = (pitch + 31) & ~31
    macro = ((x >> 5) + (y >> 5) * (pitch >> 5)) << (log2 + 7)
    micro = ((x & 7) + ((y & 0xE) << 2)) << log2
    offset = macro + ((micro & ~0xF) << 1) + (micro & 0xF) + ((y & 1) << 4)
    return (((offset & ~0x1FF) << 3) + ((y & 16) << 7) + ((offset & 0x1C0) << 2) +
            (((((y & 8) >> 2) + (x >> 3)) & 3) << 6) + (offset & 0x3F))


def unswap(raw, endian):
    a = np.frombuffer(raw, np.uint8).copy()
    n = len(a) - len(a) % 4
    if endian == 1:
        v = a[:n].reshape(-1, 2); a[:n] = v[:, ::-1].reshape(-1)
    elif endian == 2:
        v = a[:n].reshape(-1, 4); a[:n] = v[:, ::-1].reshape(-1)
    elif endian == 3:
        v = a[:n].reshape(-1, 2, 2); a[:n] = v[:, ::-1, :].reshape(-1)
    return a.tobytes()  # now big-endian per element word


def decode(path, out):
    m = re.match(r'(\d+)_w([0-9A-F]+)_b([0-9A-F]+)_f(\d+)_p(\d+)_h(\d+)_e(\d+)\.bin$', os.path.basename(path))
    if not m:
        return None
    seq, written, base, fmt, pitch, height, endian = m.groups()
    written, base = int(written, 16), int(base, 16)
    fmt, pitch, height, endian = int(fmt), int(pitch), int(height), int(endian)
    bpp = BPP.get(fmt)
    if not bpp or not pitch or not height:
        return None
    log2 = bpp.bit_length() - 1
    # Resolves already store guest (big-endian) words; no swap needed for reading.
    raw = open(path, 'rb').read()
    buf = np.frombuffer(raw, np.uint8)
    y, x = np.mgrid[0:height, 0:pitch]
    off = tiled_offset(x, y, pitch, log2) + (base - written)
    valid = (off >= 0) & (off + bpp <= len(buf))
    off = np.where(valid, off, 0)
    texel = buf[off[..., None] + np.arange(bpp)]  # H x W x bpp, big-endian words
    if fmt in (2,):
        img = texel[..., 0]
    elif fmt in (6, 22, 23):
        img = texel[..., [1, 2, 3]] if endian == 0 else texel[..., [1, 2, 3]]  # A R G B words
    elif fmt == 26:  # 16_16_16_16 fixed/integer
        v = texel.reshape(height, pitch, 4, 2).astype(np.int32)
        s = (v[..., 0] << 8) | v[..., 1]
        s = np.where(s >= 32768, s - 65536, s)
        img = np.clip(s[..., :3] / 64.0, 0, 255).astype(np.uint8)
    elif fmt in (31, 32):  # 16-bit float channels
        v = texel.reshape(height, pitch, bpp // 2, 2)
        h = ((v[..., 0].astype(np.uint16) << 8) | v[..., 1]).view(np.float16).astype(np.float32)
        h = np.nan_to_num(h)
        img = np.zeros((height, pitch, 3), np.float32); img[..., :min(3, h.shape[-1])] = h[..., :3]
        img = np.clip(img * 255, 0, 255).astype(np.uint8)
    elif fmt in (36, 37, 38):
        v = texel.reshape(height, pitch, bpp // 4, 4)
        f = ((v[..., 0].astype(np.uint32) << 24) | (v[..., 1].astype(np.uint32) << 16) |
             (v[..., 2].astype(np.uint32) << 8) | v[..., 3]).view(np.float32)
        f = np.nan_to_num(f)
        img = np.zeros((height, pitch, 3), np.float32); img[..., :min(3, f.shape[-1])] = f[..., :3]
        img = np.clip(img * 255, 0, 255).astype(np.uint8)
    else:
        return None
    img = np.where(valid[..., None] if img.ndim == 3 else valid, img, 0).astype(np.uint8)
    name = os.path.join(out, os.path.basename(path)[:-4] + '.png')
    Image.fromarray(img).save(name)
    return name


if __name__ == '__main__':
    src = sys.argv[1]
    out = sys.argv[2] if len(sys.argv) > 2 else src
    os.makedirs(out, exist_ok=True)
    for f in sorted(os.listdir(src)):
        if f.endswith('.bin'):
            r = decode(os.path.join(src, f), out)
            print(f, '->', os.path.basename(r) if r else 'skipped')
