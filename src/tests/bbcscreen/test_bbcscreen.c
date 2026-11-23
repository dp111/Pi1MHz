/* test_bbcscreen.c - the BBC screen-memory codec (src/framebuffer/bbcscreen.c).
   1. Against a real Master ROM: each golden/<case>.vdu runs through the Pi's own
      VDU code; bbc_screen_encode() of the result must be golden/<case>.beeb
      (recorded from MOS 3.20 by tools/bbcscreen_golden.py), byte for byte,
      after hardware scrolls too (the case's CRTC start in <case>.start).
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

static void golden_case(const char *dir, const char *name)
{
   char path[512];
   static uint8_t want[0x5000], got[0x5000];
   snprintf(path, sizeof path, "%s/%s.vdu", dir, name);
   FILE *f = fopen(path, "r");
   if (!f) { perror(path); exit(2); }
   int v, mode = -1, first = 1;
   while (fscanf(f, "%d", &v) == 1) {
      if (first == 0 && mode < 0) mode = v;       /* the byte after 22 */
      first = 0;
      fb_writec((char)(uint8_t)v);
      fb_process_vdu_queue();
   }
   fclose(f);
   fb_process_vdu_queue();
   snprintf(path, sizeof path, "%s/%s.start", dir, name);
   f = fopen(path, "r");
   unsigned start = 0;
   if (!f || fscanf(f, "%x", &start) != 1) { fprintf(stderr, "%s: no start\n", path); exit(2); }
   fclose(f);
   snprintf(path, sizeof path, "%s/%s.beeb", dir, name);
   uint16_t base = bbc_screen_base(mode);
   unsigned n = load(path, want, sizeof want);
   screen_mode_t *s = fb_get_current_screen_mode();
   const uint8_t *buf = (const uint8_t *)(uintptr_t)fb_get_address();
   bbc_screen_geom_t g = { (uint8_t)mode, (uint16_t)start };
   bbc_screen_encode(buf, (uint32_t)s->pitch, &g, base, got, n);
   unsigned diff = 0, firstd = 0;
   for (unsigned i = 0; i < n; i++)
      if (got[i] != want[i]) { if (!diff) firstd = i; diff++; }
   CHECK(n == 0x8000u - base && diff == 0, "%-10s MODE %d start &%04X: %u bytes, %u differ%s", name, mode, start, n, diff,
         diff ? "" : "");
   if (diff)
      printf("     first at &%04X: Beeb %02X, Pi %02X\n", base + firstd, want[firstd], got[firstd]);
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
