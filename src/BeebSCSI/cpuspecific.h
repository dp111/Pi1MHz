#if 0
#include <avr/io.h>
#include <avr/pgmspace.h>
#include <avr/interrupt.h>
#else
#define pgm_read_byte *
#define pgm_read_word *
#define PSTR
/* The AVR original turned interrupts off while it moved a sector's bytes.
   The Pi needs the same: the IRQ (an IRQ-driven synth, the VDU drain) must
   not land between the bytes of a sector, because ADFS ACKs each within
   ~5 us and a pause there hangs it (harddisc_emulator.c, hd_wait_ack).
   IRQ only: FIQ is the 1 MHz bus itself.  Host tests: no-ops. */
#if defined(__arm__)
#define cli() __asm volatile ("cpsid i" ::: "memory")
#define sei() __asm volatile ("cpsie i" ::: "memory")
#else
#define sei()
#define cli()
#endif
#define PROGMEM
#endif
