#ifndef SWRMIRROR_H
#define SWRMIRROR_H

/* The Master's sideways RAM, as far as the Pi has seen it go to and from the
   screens (docs/dev/shadow-screen-plan.md, "mirror, not push").  The helper's
   hooks report, after the MOS has done them, each *SR command and each
   OSWORD &42; the Pi keeps its own copy of the 16 banks as BBC bytes with a
   known flag per byte:

   - screen -> SWR: the bytes are encoded from the Pi's own pixels: known;
   - SWR -> screen: known bytes are decoded into the screen's pixels;
   - anything else that writes SWR (from memory the Pi cannot see, *SRLOAD,
     pseudo addressing, a command it cannot follow) makes it unknown, and
     unknown bytes read into a screen are counted (swr_mirror_stale): that
     screen wants a resync.

   Direct writes by a program to a paged-in bank are the one blind spot. */

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "screen_modes.h"

/* ACCCON's X bit: the MOS's copies use the shadow screen's RAM when set
   (MEASURED, Beebium; the address's high word does not choose) */
#define SWR_ACCCON_X 0x04u

/* every byte unknown (boot, BREAK) */
void swr_mirror_reset(void);

/* a *SR command the MOS has done: the text after the '*', to CR or len */
void swr_mirror_cli(screen_mode_t *screen, const uint8_t *text, size_t len, uint8_t acccon, bool tube);

/* an OSWORD &42 the MOS has done: its 10-byte block */
void swr_mirror_osword42(screen_mode_t *screen, const uint8_t *blk, uint8_t acccon, bool tube);

/* unknown bytes read into a screen since the reset */
uint32_t swr_mirror_stale(void);

#endif
