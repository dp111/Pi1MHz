#ifndef SWRMIRROR_H
#define SWRMIRROR_H

/* The Master's sideways RAM, as far as the Pi has seen it go to and from the
   screens (docs/dev/shadow-screen-plan.md, "mirror, not push").  The helper's
   hooks report, after the MOS has done them, each OSWORD &42 and each *SR
   command (its text, which the Pi reads); the Pi keeps its own copy of the 16
   banks as BBC bytes with a known flag per byte:

   - screen -> SWR: the bytes are encoded from the Pi's own pixels: known;
   - SWR -> screen: known bytes are decoded into the screen's pixels;
   - a copy from memory the Pi cannot see, *SRLOAD, or a command the Pi
     cannot follow (an abbreviation two names start) makes the bytes unknown, and
     unknown bytes read into a screen are counted (swr_mirror_stale, only
     the tests read it: there is no resync).

   Pseudo addressing is followed in a fixed place of its own (swrmirror.c).
   The one blind spot: direct writes by a program to a paged-in bank. */

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "screen_modes.h"

/* ACCCON's X bit: the MOS's copies use the shadow screen's RAM when set
   (MEASURED, Beebium; the address's high word does not choose) */
#define SWR_ACCCON_X 0x04u

/* every byte unknown (the tests: nothing on the Pi resets it) */
void swr_mirror_reset(void);

/* a copy the Pi could not follow: every byte unknown, and a stale count */
void swr_mirror_lost(void);

/* a *SR command the MOS has done: its text after the "SR", to CR or len */
void swr_mirror_cli(screen_mode_t *screen, const uint8_t *text, size_t len, uint8_t acccon, bool tube);

/* an OSWORD &42 the MOS has done: its 10-byte block */
void swr_mirror_osword42(screen_mode_t *screen, const uint8_t *blk, uint8_t acccon, bool tube);

/* unknown bytes read into a screen since the reset */
uint32_t swr_mirror_stale(void);

#endif
