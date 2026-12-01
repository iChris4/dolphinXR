// SPDX-License-Identifier: GPL-2.0-or-later
// sacomp_unpack: unpacks Sonic Adventure DX (GameCube) "SaCompGC" files, which hold the game's
// compressed REL modules (_Main.rel, _Stg*.rel, _Adv*.rel, ...), so that rel_link.py can link them
// and DolRecomp compile them (build-module.sh --movable-rel takes the unpacked files). The game
// unpacks them the same way before OSLink, so the module's chunks match what it links.
//
//   cc -O2 -o sacomp_unpack Tools/StaticRecomp/sacomp_unpack.c
//   for f in <disc>/files/_*.rel; do ./sacomp_unpack "$f" unpacked/$(basename "$f"); done
//
// Written from the format as the X-Hax SACompGC project documents it:
//   header (16 bytes, big-endian): "SaCompGC", u32 flags(4 bits)|size(28 bits), u8 offset_bits,
//   u8 length_bits, u16 pad; stage files put a 32-byte prefix (module id, size) before it.
//   body: 32-bit big-endian words read as a bitstream, low bits first. Flag bit 1: an 8-bit
//   literal; flag bit 0: copy (length_bits + 2) bytes from (offset_bits + 1) bytes back. When a
//   field straddles two words, the bits left in the first word are its high part.
// Usage: sacomp_unpack <in> <out>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct
{
  const uint8_t* src;
  size_t src_size;
  size_t pos;      // next word to load
  uint32_t bits;   // unread bits, low first
  unsigned count;  // number of unread bits
  int overrun;
} BitReader;

static uint32_t load_word(BitReader* r)
{
  if (r->pos + 4 > r->src_size)
  {
    r->overrun = 1;
    return 0;
  }
  const uint8_t* p = r->src + r->pos;
  r->pos += 4;
  return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint32_t take(BitReader* r, unsigned n)
{
  if (r->count >= n)
  {
    const uint32_t v = r->bits & ((1u << n) - 1u);
    r->bits >>= n;
    r->count -= n;
    return v;
  }
  const unsigned need = n - r->count;
  const uint32_t high = r->bits << need;
  const uint32_t word = load_word(r);
  const uint32_t v = high | (word & ((1u << need) - 1u));
  r->bits = word >> need;
  r->count = 32 - need;
  return v;
}

int main(int argc, char** argv)
{
  if (argc != 3)
  {
    fprintf(stderr, "usage: %s <in> <out>\n", argv[0]);
    return 2;
  }
  FILE* f = fopen(argv[1], "rb");
  if (!f)
  {
    perror(argv[1]);
    return 1;
  }
  fseek(f, 0, SEEK_END);
  const long in_size = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t* in = malloc((size_t)in_size);
  if (!in || fread(in, 1, (size_t)in_size, f) != (size_t)in_size)
  {
    fprintf(stderr, "%s: read failed\n", argv[1]);
    return 1;
  }
  fclose(f);

  size_t hdr = 0;
  while (hdr + 16 <= (size_t)in_size && memcmp(in + hdr, "SaCompGC", 8) != 0)
    hdr += 4;
  if (hdr + 16 > (size_t)in_size)
  {
    fprintf(stderr, "%s: no SaCompGC header\n", argv[1]);
    return 1;
  }
  const uint8_t* h = in + hdr;
  const uint32_t size =
      ((uint32_t)h[8] << 24 | (uint32_t)h[9] << 16 | (uint32_t)h[10] << 8 | h[11]) & 0x0FFFFFFFu;
  const unsigned offset_bits = h[12], length_bits = h[13];
  if (!size || !offset_bits || offset_bits > 24 || !length_bits || length_bits > 16)
  {
    fprintf(stderr, "%s: unexpected header\n", argv[1]);
    return 1;
  }

  uint8_t* out = calloc(size, 1);
  if (!out)
    return 1;
  BitReader r = {h, (size_t)in_size - hdr, 16, 0, 0, 0};
  size_t w = 0;
  while (w < size)
  {
    if (take(&r, 1))
    {
      out[w++] = (uint8_t)take(&r, 8);
      continue;
    }
    const uint32_t back = take(&r, offset_bits) + 1u;
    const uint32_t len = take(&r, length_bits) + 2u;
    if (back > w || len > size - w)
    {
      fprintf(stderr, "%s: bad copy (back %u, len %u) at %zu of %u\n", argv[1], back, len, w, size);
      return 1;
    }
    for (uint32_t i = 0; i < len; ++i, ++w)
      out[w] = out[w - back];
  }
  if (r.overrun)
  {
    fprintf(stderr, "%s: input ended early\n", argv[1]);
    return 1;
  }
  f = fopen(argv[2], "wb");
  if (!f || fwrite(out, 1, size, f) != size || fclose(f) != 0)
  {
    perror(argv[2]);
    return 1;
  }
  printf("%s: %u bytes (from %ld, header at %zu, %u/%u bits, %zu input bytes used)\n", argv[2], size,
         in_size, hdr, offset_bits, length_bits, hdr + r.pos);
  return 0;
}
