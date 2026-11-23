#if 0
#include <avr/io.h>
#include <avr/pgmspace.h>
#include <avr/interrupt.h>
#else
#define pgm_read_byte *
#define pgm_read_word *
#define PSTR
/* The AVR original turned interrupts off while it moved a sector's bytes.
   The Pi needs the audio DMA interrupt off there: an IRQ-driven synth render
   landing between the bytes of a sector hangs ADFS, which takes each byte
   ~5 us after its ACK without looking at REQ (harddisc_emulator.c,
   hd_transfer_begin).  Everything else - FIQ (the bus), UART, vsync, USB -
   stays live, so serial bytes are not lost.  Host tests: no-ops. */
#if defined(__arm__)
#ifndef HD_TRANSFER_DECLARED
#define HD_TRANSFER_DECLARED
void hd_transfer_begin(void);
void hd_transfer_end(void);
#endif
#define cli() hd_transfer_begin()
#define sei() hd_transfer_end()
#else
#define sei()
#define cli()
#endif
#define PROGMEM
#endif
