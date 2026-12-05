/* test_bbcscreen.c - the BBC screen-memory codec (src/framebuffer/bbcscreen.c).
   1. Against a real Master ROM: each golden/<case>.vdu runs through the Pi's own
      VDU code; bbc_screen_encode() of its main and shadow buffers must be
      golden/<case>.beeb and .lynne (recorded from MOS 3.20 by
      tools/bbcscreen_golden.py), byte for byte, after hardware scrolls too
      (the case's CRTC start in <case>.start), and it must show the screen the
      Beeb shows (ACCCON D, also in <case>.start).  The s* and w* cases carry
      helper 2's reports (6502code/shadowhooks.asm) as it sends them.
   2. decode then encode gives back every byte, for random contents and start
      addresses in every mode. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "framebuffer.h"
#include "screen_modes.h"
#include "bbcscreen.h"
#include "swrmirror.h"

static int fails;
#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)

static unsigned load(const char *path, uint8_t *buf, unsigned max)
{
   FILE *f = fopen(path, "rb");
   if (!f) { perror(path); exit(2); }
   unsigned n = (unsigned)fread(buf, 1, max, f);
   fclose(f);
   return n;
}

static unsigned compare(const char *what, const uint8_t *got, const uint8_t *want, unsigned n, uint16_t base)
{
   unsigned diff = 0, firstd = 0;
   for (unsigned i = 0; i < n; i++)
      if (got[i] != want[i]) { if (!diff) firstd = i; diff++; }
   if (diff)
      printf("     %s: %u differ, first at &%04X: Beeb %02X, Pi %02X\n", what, diff, base + firstd, want[firstd], got[firstd]);
   return diff;
}

static void golden_case(const char *dir, const char *name)
{
   char path[512];
   static uint8_t want_main[0x5000], want_shadow[0x5000], got[0x5000];
   snprintf(path, sizeof path, "%s/%s.vdu", dir, name);
   FILE *f = fopen(path, "r");
   if (!f) { perror(path); exit(2); }
   /* from cleared screens, as tools/bbcscreen_golden.py starts the Beeb: MODE 7
      drops any shadow buffer, MODE 0 makes a fresh main one */
   const uint8_t fresh[] = { 22, 7, 22, 0 };
   for (unsigned i = 0; i < sizeof fresh; i++)
      fb_writec((char)fresh[i]);
   fb_process_vdu_queue();
   int v;
   while (fscanf(f, "%d", &v) == 1) {
      fb_writec((char)(uint8_t)v);
      fb_process_vdu_queue();
   }
   fclose(f);
   fb_process_vdu_queue();
   snprintf(path, sizeof path, "%s/%s.start", dir, name);
   f = fopen(path, "r");
   unsigned start = 0;
   int shows_shadow = 0;
   if (!f || fscanf(f, "%x %d", &start, &shows_shadow) != 2) { fprintf(stderr, "%s: no start\n", path); exit(2); }
   fclose(f);
   screen_mode_t *s = fb_get_current_screen_mode();
   const int mode = s->mode_num;
   const uint16_t base = bbc_screen_base(mode);
   snprintf(path, sizeof path, "%s/%s.beeb", dir, name);
   unsigned n = load(path, want_main, sizeof want_main);
   snprintf(path, sizeof path, "%s/%s.lynne", dir, name);
   unsigned n2 = load(path, want_shadow, sizeof want_shadow);
   /* screen memory as the Pi holds it - pixels, and the bytes off the picture
      (fb_screen_get) - for each screen; no shadow screen reads as zeros */
   for (unsigned i = 0; i < n; i++)
      if (!fb_screen_get(s, 0, (uint16_t)(base + i), &got[i])) got[i] = 0;
   unsigned d = compare("main", got, want_main, n, base);
   const char *dump = getenv("BBCSCREEN_DUMP");   /* a case's screens as the Pi has them, for a look */
   if (dump != NULL && strcmp(dump, name) == 0) {
      FILE *o = fopen("bbcscreen_main.bin", "wb");
      if (o) { fwrite(got, 1, n, o); fclose(o); }
   }
   for (unsigned i = 0; i < n2; i++)
      if (!fb_screen_get(s, 1, (uint16_t)(base + i), &got[i])) got[i] = 0;
   d += compare("shadow", got, want_shadow, n2, base);
   const uint32_t shown = fb_get_display_address();
   const unsigned char *shadow_buf = fb_screen_buffer(s, 1, false);
   const int pi_shows_shadow = shadow_buf != NULL && shown == (uint32_t)(uintptr_t)shadow_buf;
   CHECK(fb_screen_start(s) == start, "%-16s the Pi's CRTC start &%04X", name, fb_screen_start(s));
   CHECK(n == 0x8000u - base && n2 == n && d == 0 && pi_shows_shadow == shows_shadow,
         "%-16s MODE %d start &%04X: main + shadow %u bytes each, %u differ; shows %s (Beeb %s)",
         name, mode, start, n, d, pi_shows_shadow ? "shadow" : "main", shows_shadow ? "shadow" : "main");
}

static void mirror_unit(void)
{
   screen_mode_t *s;
   const uint8_t m1[] = { 22, 7, 22, 1 };
   for (unsigned i = 0; i < sizeof m1; i++) fb_writec((char)m1[i]);
   fb_process_vdu_queue();
   s = fb_get_current_screen_mode();
   /* OSWORD &42 blocks, as the WORDV hook sends them and as the CLI hook
      reads *SRREAD / *SRWRITE into them: a bank of -1 is pseudo addressing */
#define OSW(wr, host, n, bank, sw) do { \
      const uint32_t h_ = (host); \
      const uint8_t b_[10] = { (uint8_t)(((wr) ? 0x80u : 0u) | ((bank) < 0 ? 0x40u : 0u)), \
         (uint8_t)h_, (uint8_t)(h_ >> 8), (uint8_t)(h_ >> 16), (uint8_t)(h_ >> 24), \
         (uint8_t)(n), (uint8_t)((n) >> 8), (uint8_t)((bank) < 0 ? 0 : (bank)), \
         (uint8_t)(sw), (uint8_t)((sw) >> 8) }; \
      swr_mirror_osword42(s, b_, 0, false); } while (0)
   swr_mirror_reset();
   OSW(0, 0x3000, 0x10, 9, 0x8000);
   CHECK(swr_mirror_stale() == 16, "an unknown bank read into the screen: 16 stale bytes (%u)", swr_mirror_stale());
   swr_mirror_reset();
   OSW(1, 0x3000, 0x10, 9, 0x8000);
   OSW(0, 0x3000, 0x10, 9, 0x8000);
   CHECK(swr_mirror_stale() == 0, "written from the screen, then read back: none stale (%u)", swr_mirror_stale());
   OSW(1, 0x1000, 0x10, 9, 0x8000);
   OSW(0, 0x3000, 0x10, 9, 0x8000);
   CHECK(swr_mirror_stale() == 16, "written from memory the Pi cannot see: stale on the way back (%u)", swr_mirror_stale());
   swr_mirror_reset();
   OSW(1, 0x3000, 0x10, 9, 0x8000);
   swr_mirror_lost();
   CHECK(swr_mirror_stale() == 1, "a copy cut short: lost track (%u)", swr_mirror_stale());
   OSW(0, 0x3000, 0x10, 9, 0x8000);
   CHECK(swr_mirror_stale() == 17, "... and the bank is forgotten (%u)", swr_mirror_stale());
   swr_mirror_reset();
   /* pseudo addressing: p is kept in bank 4 + p / &4000 at &8000 + p % &4000 */
   OSW(1, 0xFFFF3000u, 0x20, -1, 0x3FF0);
   OSW(0, 0xFFFF3000u, 0x20, -1, 0x3FF0);
   CHECK(swr_mirror_stale() == 0, "a pseudo write then read, across a bank: none stale (%u)", swr_mirror_stale());
   swr_mirror_reset();
   {
      uint8_t blk[10] = { 0xC0, 0x00, 0x30, 0xFF, 0xFF, 0x10, 0x00, 9, 0x00, 0x80 };
      swr_mirror_osword42(s, blk, 0, false);     /* pseudo &8000, +7 ignored (MEASURED) */
      OSW(0, 0x3000, 0x10, -1, 0x8000);
      CHECK(swr_mirror_stale() == 0, "pseudo, whatever +7 says: none stale (%u)", swr_mirror_stale());
      OSW(0, 0x3000, 0x10, -1, 0x9000);
      CHECK(swr_mirror_stale() == 16, "... and a pseudo address never written is stale (%u)", swr_mirror_stale());
   }
   swr_mirror_reset();
   OSW(1, 0x3000, 0x10, 4, 0x8000);
   OSW(0, 0x3000, 0xFFFF, 4, 0x8000);
   CHECK(swr_mirror_stale() < 0x8000u, "a huge length stops at the bank's end (%u stale)", swr_mirror_stale());
   /* *SR commands, as the CLI hook sends them: the text after the "SR" */
#define CLI(t) swr_mirror_cli(s, (const uint8_t *)(t), sizeof (t) - 1u, 0, false)
   swr_mirror_reset();
   CLI("WRITE 3000 3010 8000 9\r");
   CLI("read 3000 +10 8000 9\r");
   CHECK(swr_mirror_stale() == 0, "*SRWRITE <end> then *SRREAD +<length>, any case: none stale (%u)", swr_mirror_stale());
   CLI("R. 3000 +10 8000 9\r");
   CHECK(swr_mirror_stale() == 1, "*SRR. could be READ or ROM: lost track (%u)", swr_mirror_stale());
   swr_mirror_reset();
   CLI("W. 3000 +10 8000 9\r");
   CLI("DATA 9\r");
   CLI("READ 3000 +10 8000 9\r");
   CHECK(swr_mirror_stale() == 0, "*SRW. is WRITE only; *SRDATA changes nothing: none stale (%u)", swr_mirror_stale());
   CLI("LOAD F 8000 9\r");
   CLI("READ 3000 +10 8000 9\r");
   CHECK(swr_mirror_stale() == 16, "*SRLOAD: the bank is unknown (%u)", swr_mirror_stale());
   swr_mirror_reset();
   CLI("FOO 3000\r");
   CLI("READ 3000\r");
   CHECK(swr_mirror_stale() == 1, "another ROM's *SRFOO ignored; a READ the Pi cannot read: lost (%u)", swr_mirror_stale());
#undef CLI
#undef OSW
}

/* bbc_screen_move_start's one-row fast path against its whole-ring path
   (the same move asked for as a row plus the screen's size), on random
   screens and tails, both ways, in every mode */
static void move_fast_vs_ring(void)
{
   static uint8_t a[256 * 640], b[256 * 640];
   uint8_t ta[BBC_SCREEN_TAIL_MAX], tb[BBC_SCREEN_TAIL_MAX];
   srand(114);
   for (int mode = 0; mode <= 6; mode++) {
      unsigned bad = 0;
      const int32_t row = (int32_t)bbc_screen_row_bytes(mode), size = (int32_t)bbc_screen_size(mode);
      for (int rep = 0; rep < 4; rep++) {
         /* a screen as the codec makes them: decoded from random bytes */
         static uint8_t bytes[0x5000];
         for (unsigned i = 0; i < sizeof bytes; i++) bytes[i] = (uint8_t)rand();
         memset(a, 0, sizeof a);
         const bbc_screen_geom_t g = { (uint8_t)mode, bbc_screen_base(mode) };
         bbc_screen_decode(a, 640, &g, bbc_screen_base(mode), bytes, (uint32_t)size);
         for (unsigned i = 0; i < sizeof ta; i++) ta[i] = (uint8_t)rand();
         memcpy(b, a, sizeof a);
         memcpy(tb, ta, sizeof ta);
         const int32_t d = (rep & 1) ? row : -row;
         bbc_screen_move_start(a, 640, mode, d, ta);           /* the fast path */
         bbc_screen_move_start(b, 640, mode, d + size, tb);    /* the ring path */
         bad += (unsigned)(memcmp(a, b, sizeof a) != 0) + (unsigned)(memcmp(ta, tb, bbc_screen_tail_size(mode)) != 0);
      }
      CHECK(bad == 0, "one-row move = whole-ring move, MODE %d, up and down: %u differ", mode, bad);
   }
}

static void round_trip(void)
{
   static uint8_t buf[256 * 640], bytes[0x5000], back[0x5000];
   srand(5000);
   for (int mode = 0; mode <= 6; mode++) {
      uint16_t base = bbc_screen_base(mode), n = (uint16_t)(0x8000u - base);
      unsigned bad = 0;
      for (int rep = 0; rep < 8; rep++) {
         bbc_screen_geom_t g = { (uint8_t)mode, (uint16_t)(base + (rep ? (rand() % n) & ~7u : 0)) };
         for (unsigned i = 0; i < n; i++) bytes[i] = (uint8_t)rand();
         memset(buf, 0x55, sizeof buf);
         bbc_screen_decode(buf, 640, &g, base, bytes, n);
         bbc_screen_encode(buf, 640, &g, base, back, n);
         for (unsigned i = 0; i < n; i++) {
            /* bytes outside the picture (MODEs 3, 6) encode as 0 */
            uint16_t a = (uint16_t)(base + i), off = (uint16_t)((a - g.start + n) % n);
            unsigned row_bytes = (mode == 0 || mode == 1 || mode == 2 || mode == 3) ? 640u : 320u;
            unsigned rows = (mode == 3 || mode == 6) ? 25u : 32u;
            uint8_t want = (off / row_bytes < rows) ? bytes[i] : 0;
            if (back[i] != want) bad++;
         }
      }
      CHECK(bad == 0, "round trip MODE %d, 8 starts: %u bytes wrong", mode, bad);
   }
   CHECK(!bbc_screen_supported(7) && !bbc_screen_supported(-1), "MODE 7 and -1 are not covered");
}

int main(int argc, char **argv)
{
   fb_emulator_init(0, 0xd0);
   for (int i = 2; i < argc; i++)
      golden_case(argv[1], argv[i]);
   mirror_unit();
   move_fast_vs_ring();
   round_trip();
   printf("%d failed\n", fails);
   return fails != 0;
}
