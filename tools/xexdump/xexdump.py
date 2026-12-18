"""xexdump.py <in.xex> <out.img> : retail XEX2 (AES normal + LZX normal compression) -> memory image
at its load address (same steps as rexglue's XexModule::ReadImageCompressed)."""
import struct, sys, subprocess, os, tempfile, hashlib
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
RETAIL = bytes([0x20,0xB1,0x85,0xA5,0x9D,0x28,0xFD,0xC3,0x40,0x58,0x3F,0xBB,0x08,0x96,0xBF,0x91])
def cbc_dec(key, data):
    data = data[:len(data)//16*16]
    d = Cipher(algorithms.AES(key), modes.CBC(b'\0'*16)).decryptor()
    return d.update(data) + d.finalize()
src, dst = sys.argv[1], sys.argv[2]
x = open(src,'rb').read()
assert x[:4] == b'XEX2'
_, hdr_size, _, sec_off, cnt = struct.unpack('>5I', x[4:24])
opt = {}
for i in range(cnt):
    k, v = struct.unpack('>2I', x[24+8*i:32+8*i]); opt[k] = v
img_size = struct.unpack('>I', x[sec_off+4:sec_off+8])[0]
load = struct.unpack('>I', x[sec_off+0x110:sec_off+0x114])[0]
aes = x[sec_off+0x150:sec_off+0x160]
ff = opt[0x3FF]
enc, comp = struct.unpack('>HH', x[ff+4:ff+8])
assert comp == 2, comp
window = struct.unpack('>I', x[ff+8:ff+12])[0]
blk_size = struct.unpack('>I', x[ff+12:ff+16])[0]; blk_hash = x[ff+16:ff+36]
data = x[hdr_size:]
if enc == 1:
    session = cbc_dec(RETAIL, aes)
    data = cbc_dec(session, data) + data[len(data)//16*16:]
out = bytearray(); p = 0
while blk_size:
    blk = data[p:p+blk_size]
    assert hashlib.sha1(blk).digest() == blk_hash, "block hash mismatch (wrong key?)"
    nxt_size, nxt_hash = struct.unpack('>I', blk[:4])[0], blk[4:24]
    q = 24
    while True:
        cs = (blk[q] << 8) | blk[q+1]; q += 2
        if not cs: break
        out += blk[q:q+cs]; q += cs
    p += blk_size; blk_size, blk_hash = nxt_size, nxt_hash
with tempfile.NamedTemporaryFile(delete=False) as t:
    t.write(out); tn = t.name
lz = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'lzxdec')
r = subprocess.run([lz, tn, dst, str(window), str(img_size)])
os.unlink(tn)
print(f"{src}: load=0x{load:08X} size=0x{img_size:X} window=0x{window:X} rc={r.returncode}")
