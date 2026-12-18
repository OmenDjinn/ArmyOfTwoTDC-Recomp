"""dis.py <img> <load_hex> <start_hex> <end_hex> : PowerPC disassembly of an image range (llvm-mc)."""
import sys, struct, subprocess
img = open(sys.argv[1],'rb').read(); base=int(sys.argv[2],16); a0=int(sys.argv[3],16); a1=int(sys.argv[4],16)
for a in range(a0, a1, 4):
    b = img[a-base:a-base+4]
    r = subprocess.run(['llvm-mc','--disassemble','-triple=powerpc64-unknown-unknown','-mcpu=pwr7'],
                       input=' '.join('0x%02x'%x for x in b), capture_output=True, text=True)
    txt = ' '.join(l.strip() for l in r.stdout.splitlines() if l.strip() and not l.strip().startswith('.text')) or '??'
    x = struct.unpack('>I', b)[0]
    if x>>26 in (16,18):  # branch: show absolute target
        if x>>26==18:
            li=x&0x03FFFFFC; li = li-0x04000000 if li&0x02000000 else li
        else:
            li=x&0xFFFC; li = li-0x10000 if li&0x8000 else li
        txt += f'   -> 0x{(a+li)&0xFFFFFFFF:08X}'
    print(f'{a:08X}: {x:08X}  {txt}')
