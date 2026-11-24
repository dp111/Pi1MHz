/* swrmirror.c - the Master's sideways RAM as the Pi has seen it (swrmirror.h). */
#include <string.h>
#include "swrmirror.h"

#define SWR_BANKS     16u
#define SWR_BANK_SIZE 0x4000u
#define SWR_BASE      0x8000u

static uint8_t  swr[SWR_BANKS][SWR_BANK_SIZE];
static uint8_t  known[SWR_BANKS][SWR_BANK_SIZE / 8u];
static uint32_t stale;

static void set_known(uint32_t bank, uint32_t off, bool k)
{
   uint8_t bit = (uint8_t)(1u << (off & 7u));
   if (k)
      known[bank][off >> 3] |= bit;
   else
      known[bank][off >> 3] &= (uint8_t)~bit;
}

static bool is_known(uint32_t bank, uint32_t off)
{
   return (((uint32_t)known[bank][off >> 3] >> (off & 7u)) & 1u) != 0u;
}

static void forget_bank(uint32_t bank)
{
   memset(known[bank], 0, sizeof known[bank]);
}

static void forget_all(void)
{
   memset(known, 0, sizeof known);
}

void swr_mirror_reset(void)
{
   forget_all();
   stale = 0;
}

uint32_t swr_mirror_stale(void)
{
   return stale;
}

/* The screen a copy reaches, if the host address is the I/O processor's:
   a second processor's memory is not one the Pi can see.  Without a Tube
   every high word is the I/O processor (MEASURED: FFFF, FFFE, FFFD, 0000);
   with one, only FFFF is taken to be (INFERRED - untested). */
static bool host_is_io(uint32_t host, bool tube)
{
   return !tube || (host >> 16) == 0xFFFFu;
}

/* host bytes -> SWR.  Each byte is known if it came from a screen the Pi
   has, else unknown.  Copies stop at the bank's end (MEASURED: a copy past
   &BFFF is cut off there). */
static void host_to_swr(screen_mode_t *screen, uint32_t host, bool io, int which,
                        uint32_t bank, uint32_t sw, uint32_t len)
{
   if (bank >= SWR_BANKS)
      return;
   if (sw < SWR_BASE || sw >= SWR_BASE + SWR_BANK_SIZE) {
      forget_bank(bank);                   /* not a copy the Pi can follow */
      return;
   }
   for (uint32_t i = 0; i < len; i++) {
      uint32_t off = sw - SWR_BASE + i;
      if (off >= SWR_BANK_SIZE)
         break;
      set_known(bank, off, io && fb_screen_get(screen, which, (uint16_t)(host + i), &swr[bank][off]));
   }
}

/* SWR -> host bytes.  Known bytes landing in a screen go into it; unknown
   ones are counted - that screen wants a resync.  At most a bank's worth
   (a copy stops at its end), whatever length the command gave: a huge one
   must not hold the VDU drain. */
static void swr_to_host(screen_mode_t *screen, uint32_t host, bool io, int which,
                        uint32_t bank, uint32_t sw, uint32_t len)
{
   if (!io || bank >= SWR_BANKS)
      return;
   if (sw < SWR_BASE || sw >= SWR_BASE + SWR_BANK_SIZE) {
      stale++;                             /* not a copy the Pi can follow */
      return;
   }
   for (uint32_t i = 0; i < len; i++) {
      uint16_t a = (uint16_t)(host + i);
      uint32_t off = sw - SWR_BASE + i;
      if (off >= SWR_BANK_SIZE)
         break;                            /* cut off at the bank's end, as writes are */
      if (!is_known(bank, off)) {
         uint8_t dummy;
         if (fb_screen_get(screen, which, a, &dummy) || which == 1)
            stale++;                       /* a screen byte the Pi cannot know */
         continue;
      }
      fb_screen_put(screen, which, a, swr[bank][off]);
   }
}

/* Pseudo addressing: the MOS spreads a 64 KB address over banks W-Z.
   Domesday uses it for both of its screen copies, always writing and reading
   back the same pseudo addresses, so the mirror only needs a fixed place for
   each one: bank 4 + p / &4000, at &8000 + p % &4000.  (The MOS's own
   placement skips each bank's 16-byte *SRDATA header - MEASURED - which
   matters only to a program that also reads the bank by absolute address.) */
#define SWR_PSEUDO_BANK0 4u
#define SWR_PSEUDO_BANKS 4u

static void pseudo_copy(screen_mode_t *screen, uint32_t host, bool io, int which,
                        bool write, uint32_t p, uint32_t len)
{
   while (len > 0u && p < SWR_PSEUDO_BANKS * SWR_BANK_SIZE) {
      const uint32_t off = p % SWR_BANK_SIZE;
      const uint32_t bank = SWR_PSEUDO_BANK0 + p / SWR_BANK_SIZE;
      const uint32_t n = (len < SWR_BANK_SIZE - off) ? len : SWR_BANK_SIZE - off;
      if (write)
         host_to_swr(screen, host, io, which, bank, SWR_BASE + off, n);
      else
         swr_to_host(screen, host, io, which, bank, SWR_BASE + off, n);
      host += n;
      p += n;
      len -= n;
   }
}

/* A copy the Pi cannot follow: the screen it may have read into wants a
   resync, the SWR it may have written is unknown */
static void lost(void)
{
   forget_all();
   stale++;
}

// ==========================================================================
// *SR commands
// ==========================================================================

/* MOS 3.20's names; an abbreviation (letters then '.') that starts two of
   them is one the Pi cannot tell (SR_LOST); a name that is none of them is
   another ROM's command (SR_OTHER).  Names are matched without regard to
   case (MEASURED). */
enum { SR_DATA, SR_LOAD, SR_READ, SR_ROM, SR_SAVE, SR_WRITE, SR_NONE, SR_OTHER = SR_NONE, SR_LOST };
static const char *const sr_names[] = { "SRDATA", "SRLOAD", "SRREAD", "SRROM", "SRSAVE", "SRWRITE" };

static int upper(int c)
{
   return (c >= 'a' && c <= 'z') ? c - 32 : c;
}

static int sr_command(const uint8_t **pp, const uint8_t *end)
{
   const uint8_t *p = *pp;
   char word[8];
   size_t n = 0;
   while (p < end && upper(*p) >= 'A' && upper(*p) <= 'Z') {
      if (n == sizeof word)
         return SR_OTHER;
      word[n++] = (char)upper(*p++);
   }
   bool abbrev = p < end && *p == '.';
   if (abbrev)
      p++;
   int found = SR_NONE;
   for (int i = 0; i < SR_NONE; i++) {
      size_t len = strlen(sr_names[i]);
      if (abbrev ? (n <= len && memcmp(word, sr_names[i], n) == 0)
                 : (n == len && memcmp(word, sr_names[i], n) == 0)) {
         if (found != SR_NONE)
            return SR_LOST;                /* two match: which ran is unknown */
         found = i;
      }
   }
   *pp = p;
   return found;
}

static void skip_spaces(const uint8_t **pp, const uint8_t *end)
{
   while (*pp < end && **pp == ' ')
      (*pp)++;
}

/* A hex number, as the MOS reads them (no '&': MEASURED) */
static bool hex(const uint8_t **pp, const uint8_t *end, uint32_t *v)
{
   skip_spaces(pp, end);
   const uint8_t *p = *pp;
   uint32_t x = 0;
   int digits = 0;
   while (p < end && digits < 8) {
      int c = upper(*p);
      if (c >= '0' && c <= '9')
         x = (x << 4) | (uint32_t)(c - '0');
      else if (c >= 'A' && c <= 'F')
         x = (x << 4) | (uint32_t)(c - 'A' + 10);
      else
         break;
      p++;
      digits++;
   }
   *pp = p;
   *v = x;
   return digits > 0;
}

void swr_mirror_cli(screen_mode_t *screen, const uint8_t *text, size_t len, uint8_t acccon, bool tube)
{
   const uint8_t *p = text, *end = text + len;
   for (const uint8_t *q = text; q < end; q++)
      if (*q == '\r') { end = q; break; }
   while (p < end && (*p == ' ' || *p == '*'))
      p++;
   if (end - p < 2 || upper(p[0]) != 'S' || upper(p[1]) != 'R')
      return;                               /* not an SR command */
   int cmd = sr_command(&p, end);
   switch (cmd) {
   case SR_DATA:
   case SR_ROM:
   case SR_SAVE:
      return;                               /* change no RAM */
   case SR_LOAD:
      forget_all();                         /* from a file */
      return;
   case SR_READ:
   case SR_WRITE:
      break;
   case SR_OTHER:
      return;                               /* another ROM's command */
   default:
      lost();
      return;
   }
   /* <start> (<end> | +<length>) <sideways start> [<bank>] */
   uint32_t start, stop, sw, bank;
   if (!hex(&p, end, &start)) { lost(); return; }
   skip_spaces(&p, end);
   bool plus = p < end && *p == '+';
   if (plus)
      p++;
   if (!hex(&p, end, &stop) || !hex(&p, end, &sw)) { lost(); return; }
   const uint32_t n = plus ? stop : stop - start;   /* the end is exclusive (MEASURED) */
   const bool io = host_is_io(start, tube);
   const int which = (acccon & SWR_ACCCON_X) ? 1 : 0;
   skip_spaces(&p, end);
   if (p < end && upper(*p) >= 'W' && upper(*p) <= 'Z') {
      bank = (uint32_t)(upper(*p) - 'W' + 4);       /* W-Z: banks 4-7 (MEASURED) */
   } else if (!hex(&p, end, &bank)) {
      pseudo_copy(screen, start, io, which, cmd == SR_WRITE, sw, n);   /* no bank */
      return;
   } else if (bank >= SWR_BANKS) {
      lost();                                       /* not measured: assume the worst */
      return;
   }
   if (cmd == SR_WRITE)
      host_to_swr(screen, start, io, which, bank, sw, n);
   else
      swr_to_host(screen, start, io, which, bank, sw, n);
}

// ==========================================================================
// OSWORD &42
// ==========================================================================

/* The block (MEASURED, Beebium Master 128): +0 bit 7 set = host -> SWR, clear
   = SWR -> host; bit 6 pseudo addressing; +1..+4 host address; +5,+6 length;
   +7 the bank; +8,+9 the sideways address */
void swr_mirror_osword42(screen_mode_t *screen, const uint8_t *blk, uint8_t acccon, bool tube)
{
   const bool write = (blk[0] & 0x80u) != 0;
   const uint32_t host = (uint32_t)blk[1] | ((uint32_t)blk[2] << 8) | ((uint32_t)blk[3] << 16) | ((uint32_t)blk[4] << 24);
   const uint32_t n = (uint32_t)blk[5] | ((uint32_t)blk[6] << 8);
   const uint32_t bank = blk[7];
   const uint32_t sw = (uint32_t)blk[8] | ((uint32_t)blk[9] << 8);
   const bool io = host_is_io(host, tube);
   const int which = (acccon & SWR_ACCCON_X) ? 1 : 0;
   if (blk[0] & 0x40u) {                    /* pseudo: +7 is ignored (MEASURED) */
      pseudo_copy(screen, host, io, which, write, sw, n);
      return;
   }
   if (bank >= SWR_BANKS) {
      lost();                               /* not measured: assume the worst */
      return;
   }
   if (write)
      host_to_swr(screen, host, io, which, bank, sw, n);
   else
      swr_to_host(screen, host, io, which, bank, sw, n);
}
