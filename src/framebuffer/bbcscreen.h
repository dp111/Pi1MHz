#ifndef BBCSCREEN_H
#define BBCSCREEN_H

/* The BBC's screen memory, as bytes, against the overlay's pixels, for the
   graphics and gap modes 0-6.  The overlay draws those modes at the Beeb's
   own resolution with one byte per pixel holding the logical colour (see
   default_get_colour_8bpp), so a screen byte and the pixels it covers map
   one to one: this is exact, both ways.

   An address maps through the CRTC's start address (the MOS's &350/&351:
   which byte is at the top left after hardware scrolls) and the mode's own
   screen base, wrapping at &8000 as the hardware does.  Bytes outside the
   picture (the unused tail of MODEs 3 and 6) are skipped. */

#include <stdbool.h>
#include <stdint.h>

typedef struct {
   uint8_t  mode;        /* 0..6 */
   uint16_t start;       /* address of the byte at the top left (&350/&351) */
} bbc_screen_geom_t;

/* MODE n is one the codec covers (0..6; MODE 7 is the teletext model) */
bool bbc_screen_supported(int mode);

/* The screen memory a MODE occupies: [base, 0x8000) */
uint16_t bbc_screen_base(int mode);

/* bytes[0..len) for addresses addr.. into the pixel buffer buf (top-down
   rows of `pitch` bytes, as the overlay's framebuffer); returns the bytes
   that landed in the picture */
uint32_t bbc_screen_decode(uint8_t *buf, uint32_t pitch, const bbc_screen_geom_t *g,
                           uint16_t addr, const uint8_t *bytes, uint32_t len);

/* The inverse: the bytes at addr.. from the pixels.  Pixel values are masked
   to the mode's colours, so a cursor drawn with the palette's inverse half
   (bit 7) reads as the colour under it.  Bytes outside the picture read 0;
   returns the bytes that came from the picture. */
uint32_t bbc_screen_encode(const uint8_t *buf, uint32_t pitch, const bbc_screen_geom_t *g,
                           uint16_t addr, uint8_t *bytes, uint32_t len);

/* The screen memory's size, a character row's bytes, and the bytes of it
   off the picture: MODE 3's 16 KB holds 25 rows of 640 and 384 bytes more
   (MODE 6: 192), which a hardware scroll brings round into view */
uint16_t bbc_screen_size(int mode);
uint16_t bbc_screen_row_bytes(int mode);
uint16_t bbc_screen_tail_size(int mode);
/* a character cell's bytes: a hardware scroll left or right moves the start by this */
uint16_t bbc_screen_char_bytes(int mode);
#define BBC_SCREEN_TAIL_MAX 384u

/* The CRTC start moves by delta bytes (a hardware scroll: +/- a row; CLS or a
   MODE: back to the base) under a screen nothing draws into.  Its bytes stay
   where they are in memory, so its picture is re-placed: buf (at the start
   before) becomes the picture at the start after, and tail - the bytes off
   the picture, in address order from start + the picture's size - follows. */
void bbc_screen_move_start(uint8_t *buf, uint32_t pitch, int mode, int32_t delta, uint8_t *tail);

/* The same move under the screen VDU draws into: VDU moves its picture
   itself, so only its tail follows.  Called with buf as it is before. */
void bbc_screen_move_tail(const uint8_t *buf, uint32_t pitch, int mode, int32_t delta, uint8_t *tail);

#endif
