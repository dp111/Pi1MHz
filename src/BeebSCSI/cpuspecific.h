#if 0
#include <avr/io.h>
#include <avr/pgmspace.h>
#include <avr/interrupt.h>
#else
#define pgm_read_byte *
#define pgm_read_word *
#define PSTR
/* The AVR original turned interrupts off while it moved a sector's bytes.
   The Pi needs nothing here: the FIQ moves a sector's bytes itself
   (harddisc_emulator.c, hd_fiq_transfer), so no IRQ handler, however long,
   can come between them. */
#define sei()
#define cli()
#define PROGMEM
#endif
