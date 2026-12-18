/* lzxdec <in.lzx> <out.bin> <window_size> <out_len> : raw XEX LZX stream -> image (libmspack). */
#include <stdio.h>
#include <stdlib.h>
#include "mspack.h"
#include "system.h"
#include "lzx.h"
int main(int argc, char **argv) {
  if (argc != 5) { fprintf(stderr, "usage\n"); return 2; }
  unsigned long win = strtoul(argv[3], 0, 0); long long outlen = strtoll(argv[4], 0, 0);
  int bits = 0; while ((1ul << bits) < win) bits++;
  struct mspack_system *sys = mspack_default_system;
  struct mspack_file *in = sys->open(sys, argv[1], MSPACK_SYS_OPEN_READ);
  struct mspack_file *out = sys->open(sys, argv[2], MSPACK_SYS_OPEN_WRITE);
  if (!in || !out) { fprintf(stderr, "open failed\n"); return 1; }
  struct lzxd_stream *s = lzxd_init(sys, in, out, bits, 0, 0x8000, outlen, 0);
  if (!s) { fprintf(stderr, "lzxd_init failed\n"); return 1; }
  int r = lzxd_decompress(s, outlen);
  lzxd_free(s); sys->close(in); sys->close(out);
  if (r) fprintf(stderr, "lzxd_decompress error %d\n", r);
  return r;
}
