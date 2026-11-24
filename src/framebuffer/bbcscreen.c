/* bbcscreen.c - BBC screen memory bytes <-> the overlay's pixels (bbcscreen.h). */
#include <string.h>
#include "bbcscreen.h"

/* Per MODE: bytes in a character row, screen size, pixels per byte (8, 4 or
   2 for 1, 2 or 4 bits per pixel), character rows, picture lines per
   character row (10 in the gap modes: 8 of data, then 2 blank) */
typedef struct {
   uint16_t row_bytes;
   uint16_t size;
   uint8_t  ppb;
   uint8_t  rows;
   uint8_t  lines;
} bbc_mode_layout_t;

static const bbc_mode_layout_t layout[7] = {
   { 640, 0x5000, 8, 32,  8 },   /* MODE 0: 640x256, 2 colours */
   { 640, 0x5000, 4, 32,  8 },   /* MODE 1: 320x256, 4 colours */
   { 640, 0x5000, 2, 32,  8 },   /* MODE 2: 160x256, 16 colours */
   { 640, 0x4000, 8, 25, 10 },   /* MODE 3: 80x25 text, 640x250 */
   { 320, 0x2800, 8, 32,  8 },   /* MODE 4: 320x256, 2 colours */
   { 320, 0x2800, 4, 32,  8 },   /* MODE 5: 160x256, 4 colours */
   { 320, 0x2000, 8, 25, 10 },   /* MODE 6: 40x25 text, 320x250 */
};

bool bbc_screen_supported(int mode)
{
   return mode >= 0 && mode <= 6;
}

uint16_t bbc_screen_base(int mode)
{
   return (uint16_t)(0x8000u - layout[mode].size);
}

/* Where the byte at addr is: the top-down line of its first pixel and the
   x of its leftmost pixel.  False when it is not in the picture. */
static bool place(const bbc_mode_layout_t *l, uint16_t base, uint16_t start,
                  uint16_t addr, uint32_t *line, uint32_t *x)
{
   if (addr < base || addr >= 0x8000u)
      return false;
   /* offset from the top left, wrapping in [base, &8000) as the CRTC does */
   uint32_t off = (uint32_t)(addr - start + l->size) % l->size;
   uint32_t row = off / l->row_bytes;
   if (row >= l->rows)
      return false;                     /* the unused tail of MODEs 3 and 6 */
   uint32_t in_row = off % l->row_bytes;
   *line = row * l->lines + (in_row & 7u);
   *x = (in_row >> 3) * l->ppb;
   return true;
}

/* The logical colour of pixel i (0 = leftmost) of byte v */
static uint8_t pixel_of(uint32_t v, uint32_t ppb, uint32_t i)
{
   uint32_t c;
   switch (ppb) {
   case 8:  c = (v >> (7u - i)) & 1u; break;
   case 4:  c = (((v >> (7u - i)) & 1u) << 1) | ((v >> (3u - i)) & 1u); break;
   default: c = (((v >> (7u - i)) & 1u) << 3) | (((v >> (5u - i)) & 1u) << 2) |
                (((v >> (3u - i)) & 1u) << 1) |  ((v >> (1u - i)) & 1u); break;
   }
   return (uint8_t)c;
}

/* Pixel i's bits of colour c, placed in a byte */
static uint32_t bits_of(uint32_t c, uint32_t ppb, uint32_t i)
{
   switch (ppb) {
   case 8:  return (c & 1u) << (7u - i);
   case 4:  return (((c >> 1) & 1u) << (7u - i)) | ((c & 1u) << (3u - i));
   default: return (((c >> 3) & 1u) << (7u - i)) | (((c >> 2) & 1u) << (5u - i)) |
                   (((c >> 1) & 1u) << (3u - i)) |  ((c & 1u) << (1u - i));
   }
}

uint32_t bbc_screen_decode(uint8_t *buf, uint32_t pitch, const bbc_screen_geom_t *g,
                           uint16_t addr, const uint8_t *bytes, uint32_t len)
{
   if (!bbc_screen_supported(g->mode))
      return 0;
   const bbc_mode_layout_t *l = &layout[g->mode];
   const uint16_t base = bbc_screen_base(g->mode);
   uint32_t done = 0;
   for (uint32_t n = 0; n < len; n++) {
      uint32_t line, x;
      if (!place(l, base, g->start, (uint16_t)(addr + n), &line, &x))
         continue;
      uint8_t *p = buf + line * pitch + x;
      for (uint32_t i = 0; i < l->ppb; i++)
         p[i] = pixel_of(bytes[n], l->ppb, i);
      done++;
   }
   return done;
}

uint32_t bbc_screen_encode(const uint8_t *buf, uint32_t pitch, const bbc_screen_geom_t *g,
                           uint16_t addr, uint8_t *bytes, uint32_t len)
{
   if (!bbc_screen_supported(g->mode))
      return 0;
   const bbc_mode_layout_t *l = &layout[g->mode];
   const uint16_t base = bbc_screen_base(g->mode);
   /* the mode's colours: 1, 3 or 15 */
   const uint32_t mask = (1u << (8u / l->ppb)) - 1u;
   uint32_t done = 0;
   for (uint32_t n = 0; n < len; n++) {
      uint32_t line, x;
      bytes[n] = 0;
      if (!place(l, base, g->start, (uint16_t)(addr + n), &line, &x))
         continue;
      const uint8_t *p = buf + line * pitch + x;
      uint32_t b = 0;
      for (uint32_t i = 0; i < l->ppb; i++)
         b |= bits_of(p[i] & mask, l->ppb, i);
      bytes[n] = (uint8_t)b;
      done++;
   }
   return done;
}

uint16_t bbc_screen_size(int mode)
{
   return layout[mode].size;
}

uint16_t bbc_screen_row_bytes(int mode)
{
   return layout[mode].row_bytes;
}

uint16_t bbc_screen_char_bytes(int mode)
{
   return (uint16_t)(8u * (8u / layout[mode].ppb));   /* 8 lines of an 8-pixel cell */
}

uint16_t bbc_screen_tail_size(int mode)
{
   const bbc_mode_layout_t *l = &layout[mode];
   return (uint16_t)(l->size - l->rows * l->row_bytes);
}

/* delta as an offset in [0, size) */
static uint32_t ring_offset(const bbc_mode_layout_t *l, int32_t delta)
{
   int32_t d = delta % (int32_t)l->size;
   return (uint32_t)(d < 0 ? d + (int32_t)l->size : d);
}

/* Both work relative to the start: the picture's top left is taken to be at
   the base, so offset o from the start is address base + o. */
/* A move of exactly one row, the one a scroll makes: the picture shifts a
   character row and only one row's bytes go through the codec, where the
   whole-ring path below does them all (MODE 3: ~200 us on a desktop, too
   much for each scroll inside the IRQ).  Offsets are from the old start;
   P = the picture's bytes, T = the tail's, R = a row's.
   Up:   new rows 0..n-2 = old rows 1..n-1; the new last row = the old tail
         then old row 0's bytes 0..R-T-1; the new tail = old row 0's R-T..R-1.
   Down: new rows 1..n-1 = old rows 0..n-2; the new row 0 = the old last
         row's bytes T..R-1 then the old tail; the new tail = its bytes 0..T-1. */
static void move_one_row(uint8_t *buf, uint32_t pitch, int mode, bool up, uint8_t *tail)
{
   const bbc_mode_layout_t *l = &layout[mode];
   const uint16_t base = bbc_screen_base(mode);
   const uint32_t R = l->row_bytes, T = (uint32_t)l->size - (uint32_t)l->rows * R;
   const uint32_t row_px = (uint32_t)l->lines * pitch;           /* a character row of pixels */
   const uint32_t pic_px = (uint32_t)l->rows * row_px;
   static uint8_t edge[640], fresh[640];
   bbc_screen_geom_t g = { (uint8_t)mode, base };                /* start at the base: relative */
   const uint16_t edge_row = up ? 0u : (uint16_t)((l->rows - 1u) * R);
   bbc_screen_encode(buf, pitch, &g, (uint16_t)(base + edge_row), edge, R);
   if (up) {
      memmove(buf, buf + row_px, pic_px - row_px);
      memcpy(fresh, tail, T);
      memcpy(fresh + T, edge, R - T);
      memcpy(tail, edge + (R - T), T);
      bbc_screen_decode(buf, pitch, &g, (uint16_t)(base + (l->rows - 1u) * R), fresh, R);
   } else {
      memmove(buf + row_px, buf, pic_px - row_px);
      memcpy(fresh, edge + T, R - T);
      memcpy(fresh + (R - T), tail, T);
      memcpy(tail, edge, T);
      bbc_screen_decode(buf, pitch, &g, base, fresh, R);
   }
}

void bbc_screen_move_start(uint8_t *buf, uint32_t pitch, int mode, int32_t delta, uint8_t *tail)
{
   if (!bbc_screen_supported(mode))
      return;
   if (delta == (int32_t)layout[mode].row_bytes || delta == -(int32_t)layout[mode].row_bytes) {
      move_one_row(buf, pitch, mode, delta > 0, tail);
      return;
   }
   const bbc_mode_layout_t *l = &layout[mode];
   const uint16_t base = bbc_screen_base(mode);
   const uint32_t pic = (uint32_t)l->rows * l->row_bytes;
   const uint32_t tn = l->size - pic;
   const uint32_t d = ring_offset(l, delta);
   static uint8_t ring[0x5000];
   bbc_screen_geom_t g = { (uint8_t)mode, base };
   bbc_screen_encode(buf, pitch, &g, base, ring, l->size);
   memcpy(ring + pic, tail, tn);
   g.start = (uint16_t)(base + d);
   bbc_screen_decode(buf, pitch, &g, base, ring, l->size);
   for (uint32_t i = 0; i < tn; i++)
      tail[i] = ring[(d + pic + i) % l->size];
}

void bbc_screen_move_tail(const uint8_t *buf, uint32_t pitch, int mode, int32_t delta, uint8_t *tail)
{
   if (!bbc_screen_supported(mode))
      return;
   const bbc_mode_layout_t *l = &layout[mode];
   const uint16_t base = bbc_screen_base(mode);
   const uint32_t pic = (uint32_t)l->rows * l->row_bytes;
   const uint32_t tn = l->size - pic;
   const uint32_t d = ring_offset(l, delta);
   const bbc_screen_geom_t g = { (uint8_t)mode, base };
   uint8_t moved[BBC_SCREEN_TAIL_MAX];
   for (uint32_t i = 0; i < tn; i++) {
      uint32_t o = (d + pic + i) % l->size;
      if (o < pic)
         bbc_screen_encode(buf, pitch, &g, (uint16_t)(base + o), &moved[i], 1);
      else
         moved[i] = tail[o - pic];
   }
   memcpy(tail, moved, tn);
}
