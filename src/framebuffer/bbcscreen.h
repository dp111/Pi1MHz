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

#endif
