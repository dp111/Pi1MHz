/* test_bbcscreen.c - the BBC screen-memory codec (src/framebuffer/bbcscreen.c).
   1. Against a real Master ROM: each golden/<case>.vdu runs through the Pi's own
      VDU code; bbc_screen_encode() of its main and shadow buffers must be
      golden/<case>.beeb and .lynne (recorded from MOS 3.20 by
      tools/bbcscreen_golden.py), byte for byte, after hardware scrolls too
      (the case's CRTC start in <case>.start), and it must show the screen the
      Beeb shows (ACCCON D, also in <case>.start).  The s* cases drive the
      shadow screen with the helper's OSBYTE 112-114 reports.
   2. decode then encode gives back every byte, for random contents and start
      addresses in every mode. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "framebuffer.h"
#include "screen_modes.h"
#include "bbcscreen.h"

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

/* The Pi's VDU state report, as the helper's hooks send it */
static void fx(uint8_t a, uint8_t x)
{
   const uint8_t c[] = { 23, 0, 0xFE, a, x, 0, 0, 0, 0, 0 };
   for (unsigned i = 0; i < sizeof c; i++)
      fb_writec((char)c[i]);
   fb_process_vdu_queue();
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
   bbc_screen_geom_t g = { (uint8_t)mode, (uint16_t)start };
   /* which buffer the Pi shows; then each buffer in turn, by pointing VDU at it */
   const uint32_t shown = fb_get_display_address();
   fx(112, 1);
   const uint32_t main_buf = fb_get_address();
   bbc_screen_encode((const uint8_t *)(uintptr_t)main_buf, (uint32_t)s->pitch, &g, base, got, n);
   unsigned d = compare("main", got, want_main, n, base);
   fx(112, 2);
   const uint32_t shadow_buf = fb_get_address();
   bbc_screen_encode((const uint8_t *)(uintptr_t)shadow_buf, (uint32_t)s->pitch, &g, base, got, n2);
   d += compare("shadow", got, want_shadow, n2, base);
   const int pi_shows_shadow = shown == shadow_buf && shadow_buf != main_buf;
   CHECK(n == 0x8000u - base && n2 == n && d == 0 && pi_shows_shadow == shows_shadow,
         "%-16s MODE %d start &%04X: main + shadow %u bytes each, %u differ; shows %s (Beeb %s)",
         name, mode, start, n, d, pi_shows_shadow ? "shadow" : "main", shows_shadow ? "shadow" : "main");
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
   round_trip();
   printf("%d failed\n", fails);
   return fails != 0;
}
