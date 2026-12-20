// Minimal streaming LZMA ("LZMA alone") decoder for the in-place apply of codec 4 (see ota_lzma.h).
// Only what the MeshCore packager emits: lc=0, lp=0, pb=0 (one literal table, one pos state), a dictionary of
// at most OTA_LZMA_DICT_MAX bytes in a RAM ring, and the real unpacked size in the header. The decode steps
// follow the LZMA SDK's reference decoder (LzmaSpec); ~1.2 KB of code instead of LzmaDec's ~6.4 KB.
// Pull API: ota_lzma_read() decodes exactly as many bytes as asked for (a match may span two calls).
// SINGLE SOURCE OF TRUTH — keep byte-identical with the other copy (bootloader src/, MeshCore src/helpers/ota/lzma/).
#include "ota_lzma.h"

#define PROB_BITS   11
#define PROB_ONE    (1u << PROB_BITS)
#define MOVE_BITS   5

// next input byte; past the end it returns 0 and flags the stream as broken
static uint8_t in(ota_lzma_t* d) { if (d->src < d->end) return *d->src++; d->err = 1; return 0; }

// probability layout for lc=lp=pb=0 (offsets into probs[])
enum { P_LIT = 0, P_ISMATCH = P_LIT + 0x300, P_ISREP = P_ISMATCH + 12, P_ISREPG0 = P_ISREP + 12,
       P_ISREPG1 = P_ISREPG0 + 12, P_ISREPG2 = P_ISREPG1 + 12, P_ISREP0L = P_ISREPG2 + 12,
       P_POSSLOT = P_ISREP0L + 12, P_ALIGN = P_POSSLOT + 4 * 64, P_POSDEC = P_ALIGN + 16,
       P_LEN = P_POSDEC + 115, P_REPLEN = P_LEN + 514, P_END = P_REPLEN + 514 };
typedef char ota_lzma_probs_fit[(P_END == OTA_LZMA_NPROBS) ? 1 : -1];

static void rc_norm(ota_lzma_t* d) {
  if (d->range < (1u << 24)) { d->range <<= 8; d->code = (d->code << 8) | in(d); }
}
static unsigned bit(ota_lzma_t* d, uint16_t* p) {
  uint32_t bound = (d->range >> PROB_BITS) * *p; unsigned s;
  if (d->code < bound) { *p += (PROB_ONE - *p) >> MOVE_BITS; d->range = bound; s = 0; }
  else { *p -= *p >> MOVE_BITS; d->code -= bound; d->range -= bound; s = 1; }
  rc_norm(d); return s;
}
static uint32_t direct(ota_lzma_t* d, unsigned n) {
  uint32_t r = 0;
  while (n--) {
    d->range >>= 1; d->code -= d->range;
    uint32_t t = 0u - (d->code >> 31); d->code += d->range & t;
    if (d->code == d->range) d->err = 1;
    rc_norm(d); r = (r << 1) + (t + 1);
  }
  return r;
}
static unsigned tree(ota_lzma_t* d, uint16_t* p, unsigned nbits) {
  unsigned m = 1; for (unsigned i = 0; i < nbits; i++) m = (m << 1) + bit(d, p + m);
  return m - (1u << nbits);
}
static unsigned rtree(ota_lzma_t* d, uint16_t* p, unsigned nbits) {
  unsigned m = 1, s = 0;
  for (unsigned i = 0; i < nbits; i++) { unsigned b = bit(d, p + m); m = (m << 1) + b; s |= b << i; }
  return s;
}
static unsigned len_dec(ota_lzma_t* d, uint16_t* p) {     // choice, choice2, low[8], mid[8], high[256]
  if (!bit(d, p)) return tree(d, p + 2, 3);
  if (!bit(d, p + 1)) return 8 + tree(d, p + 2 + 8, 3);
  return 16 + tree(d, p + 2 + 16, 8);
}
static uint8_t dget(const ota_lzma_t* d, uint32_t back) {   // byte `back` positions ago (1 = last)
  uint32_t i = d->pos >= back ? d->pos - back : OTA_LZMA_DICT_MAX - back + d->pos;
  return d->dict[i];
}
static uint8_t dput(ota_lzma_t* d, uint8_t b) {
  d->dict[d->pos] = b; if (++d->pos == OTA_LZMA_DICT_MAX) d->pos = 0;
  d->total++; return b;
}

static uint32_t le32(const volatile uint8_t* p) { return p[0] | (p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

int ota_lzma_begin(ota_lzma_t* d) {
  const volatile uint8_t* h = d->src;                      // 13-byte header, then the range coder's 5 bytes
  if (d->end - h < 13 + 5) return -1;
  if (h[0] != 0 || le32(h + 1) > OTA_LZMA_DICT_MAX) return -2;   // lc=lp=pb=0, dictionary fits the ring
  if (le32(h + 9)) return -3;                              // real unpacked size (< 4 GB) required
  d->unpacked = le32(h + 5);
  for (unsigned i = 0; i < OTA_LZMA_NPROBS; i++) d->probs[i] = PROB_ONE >> 1;
  d->pos = d->total = d->pending = d->state = 0; d->rep0 = d->rep1 = d->rep2 = d->rep3 = 0; d->err = 0;
  d->range = 0xFFFFFFFFu; d->code = (uint32_t)h[14] << 24 | (uint32_t)h[15] << 16 | (uint32_t)h[16] << 8 | h[17];
  d->src = h + 18;
  return (h[13] != 0 || d->code == d->range) ? -1 : 0;
}

// Decode one LZMA symbol: a literal (returns 1 byte in *out, pending = 0) or a match (sets pending = length).
static int step(ota_lzma_t* d, uint8_t* out) {
  uint16_t* P = d->probs;
  unsigned st = d->state;
  if (!bit(d, P + P_ISMATCH + st)) {                       // literal
    unsigned s = 1;
    if (st >= 7) {                                         // matched literal
      unsigned mb = dget(d, d->rep0 + 1);
      do {
        unsigned m = (mb >> 7) & 1; mb <<= 1;
        unsigned b = bit(d, P + P_LIT + ((1 + m) << 8) + s);
        s = (s << 1) | b;
        if (m != b) break;
      } while (s < 0x100);
    }
    while (s < 0x100) s = (s << 1) | bit(d, P + P_LIT + s);
    *out = dput(d, (uint8_t)s);
    d->state = st < 4 ? 0 : (st < 10 ? st - 3 : st - 6);
    return 1;
  }
  unsigned len;
  if (bit(d, P + P_ISREP + st)) {                          // repeated match
    if (!d->total) return -4;
    if (!bit(d, P + P_ISREPG0 + st)) {
      if (!bit(d, P + P_ISREP0L + st)) {                   // short rep: one byte
        d->state = st < 7 ? 9 : 11;
        *out = dput(d, dget(d, d->rep0 + 1)); return 1;
      }
    } else {
      uint32_t dist;
      if (!bit(d, P + P_ISREPG1 + st)) dist = d->rep1;
      else {
        if (!bit(d, P + P_ISREPG2 + st)) dist = d->rep2;
        else { dist = d->rep3; d->rep3 = d->rep2; }
        d->rep2 = d->rep1;
      }
      d->rep1 = d->rep0; d->rep0 = dist;
    }
    len = len_dec(d, P + P_REPLEN);
    d->state = st < 7 ? 8 : 11;
  } else {                                                 // simple match
    d->rep3 = d->rep2; d->rep2 = d->rep1; d->rep1 = d->rep0;
    len = len_dec(d, P + P_LEN);
    d->state = st < 7 ? 7 : 10;
    unsigned slot = tree(d, P + P_POSSLOT + ((len < 3 ? len : 3) << 6), 6);
    uint32_t dist = slot;
    if (slot >= 4) {
      unsigned nd = (slot >> 1) - 1;
      dist = (2u | (slot & 1u)) << nd;
      if (slot < 14) dist += rtree(d, P + P_POSDEC + dist - slot, nd);
      else { dist += direct(d, nd - 4) << 4; dist += rtree(d, P + P_ALIGN, 4); }
      if (dist == 0xFFFFFFFFu) return -5;                  // end marker: we always know the size
    }
    d->rep0 = dist;
  }
  if (d->rep0 >= OTA_LZMA_DICT_MAX || d->rep0 >= d->total) return -6;   // distance outside what we have
  d->pending = len + 2;
  return 0;
}

int32_t ota_lzma_read(ota_lzma_t* d, uint8_t* out, uint32_t n) {
  uint32_t got = 0;
  while (got < n && d->total < d->unpacked) {
    if (d->pending) { d->pending--; out[got++] = dput(d, dget(d, d->rep0 + 1)); continue; }
    int r = step(d, out + got);
    if (r < 0) return r;
    got += (uint32_t)r;
    if (d->err) return -7;
  }
  return (int32_t)got;
}
