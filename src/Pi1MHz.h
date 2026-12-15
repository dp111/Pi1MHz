// Pi1MHz.h

#ifndef Pi1MHz_H
#define Pi1MHz_H

#include "rpi/rpi.h"
#include "rpi/base.h"
#include "rpi/lowmem.h"

// RELEASENAME (and GITVERSION / BUILD_DATE) are generated from git into
// scripts/gitversion.h - bump the release by creating a git tag, not here.
// Include that header directly in the few files that need these strings; it is
// deliberately not pulled in here to avoid recompiling the whole tree on every
// build (the timestamp changes each time a source file changes).

#define PAGE_SIZE    0x100

#define Pi1MHz_MEM_BASE_GPU (PERIPHERAL_BASE_GPU | (Pi1MHz_MEM_BASE & 0x00FFFFFF) )

//#define Pi1MHz_MEM_BASE ( PERIPHERAL_BASE + 0x9A0000+(1024*15))
//#define Pi1MHz_MEM_BASE ( PERIPHERAL_BASE + 0x402000 + 4096*3)
#define Pi1MHz_MEM_BASE (PERIPHERAL_BASE + 0xA04000 )

#define Pi1MHz_VPU_RETURN (PERIPHERAL_BASE + 0x600010 )
/* Post ring base (docs/dev/bus-post-ring.md): eight registers from the one
   the single-word post used, SMI DSR0.  Visible to the assembler (FIQ.s). */
#define Pi1MHz_POST_RING  Pi1MHz_VPU_RETURN

#define Pi1MHz_STRUCT_VADDR 0x100

#define Pi1MHZ_MEM_SIZE (PAGE_SIZE*2)
#define Pi1MHz_CB_BASE  (0x100 + 0x300u)
#define Pi1MHz_CB_SIZE  (PAGE_SIZE*2*2*4)

/* Raspberry Pi Pinout Bottom view

      +5v  Pin 2  o o Pin 1  +3.3v
      +5v  Pin 4  o o Pin 3  IO2  D0
      GND  Pin 6  o o Pin 5  IO3  D1
   TX IO14 Pin 8  o o Pin 7  IO4  D2
   RX IO15 Pin 10 o o Pin 9  GND
   A2 IO18 Pin 12 o o Pin 11 IO17 A1
      GND  Pin 14 o o Pin 13 IO27 CLK1MHZ
   A7 IO23 Pin 16 o o Pin 15 IO22 A6
nPCFC IO24 Pin 18 o o Pin 17 +3.3v
      GND  Pin 20 o o Pin 19 IO10 RnW
nPCFD IO25 Pin 22 o o Pin 21 IO9  D7
   D6 IO8  Pin 24 o o Pin 23 IO11 nNMI
   D5 IO7  Pin 26 o o Pin 25 GND
      IO1  Pin 28 o o Pin 27 IO0  TEST_PIN
      GND  Pin 30 o o Pin 29 IO5  D3
 nIRQ IO12 Pin 32 o o Pin 31 IO6  D4
      GND  Pin 34 o o Pin 33 IO13 PWM
   A0 IO16 Pin 36 o o Pin 35 1O19 A3
   A4 IO20 Pin 38 o o Pin 37 IO26 nRST
   A5 IO21 Pin 40 o o Pin 39 GND
*/

//CLK1MHZ- pin 13 - GPIO27
//  nRST - Pin 37 – GPIO26
// NPCFD - pin 22 - GPIO25
// NPCFC - pin 18 – GPIO24

//    RX - pin 10 - GPIO15
//    TX = pin 8  - GPIO14

//  NIRQ - pin 32 - GPIO12
//  NNMI - pin 23 - GPIO11
//   RnW - Pin 19 – GPIO10

//    A7 - Pin 16 – GPIO23
//    A6 - Pin 15 – GPIO22
//    A5 - Pin 40 – GPIO21
//    A4 - Pin 38 – GPIO20
//    A3 - Pin 35 – GPIO19
//    A2 - Pin 12 – GPIO18
//    A1 - Pin 11 – GPIO17
//    A0 – Pin 36 – GPIO16
//
//    D7 - Pin 21 – GPIO9
//    D6 - Pin 24 – GPIO8
//    D5 - Pin 26 – GPIO7
//    D4 - Pin 31 – GPIO6
//    D3 - Pin 29 – GPIO5
//    D2 – Pin 7  – GPIO4
//    D1 – Pin 5  – GPIO3
//    D0 - Pin 3  – GPIO2

// not used GPIO 0 GPIO1 These are id pins
//    TEST pin 27  GPIO0
//    AUDIO pin 13

#define CLK1MHZ_PIN  (27)
#define NRST_PIN     (26)
#define NPCFD_PIN    (25)
#define NPCFC_PIN    (24)

#define A7_PIN       (23)
#define A6_PIN       (22)
#define A5_PIN       (21)
#define A4_PIN       (20)
#define A3_PIN       (19)
#define A2_PIN       (18)
#define A1_PIN       (17)
#define A0_PIN       (16)

#define RX_PIN       (15)
#define TX_PIN       (14)

#define AUDIO_PIN    (13)

#define NIRQ_PIN     (12)
#define NNMI_PIN     (11)
#define RNW_PIN      (10)

#define D7_PIN       (9)
#define D6_PIN       (8)
#define D5_PIN       (7)
#define D4_PIN       (6)
#define D3_PIN       (5)
#define D2_PIN       (4)
#define D1_PIN       (3)
#define D0_PIN       (2)

#define NOE_PIN      (0)

#define CLK1MHZ_MASK (1 << CLK1MHZ_PIN)
#define NRST_MASK    (1 << NRST_PIN)
#define NPCFD_MASK   (1 << NPCFD_PIN)
#define NPCFC_MASK   (1 << NPCFC_PIN)

#define RX_MASK      (1 << RX_PIN)
#define TX_MASK      (1 << TX_PIN)

#define NIRQ_MASK    (1 << NIRQ_PIN)
#define NNMI_MASK    (1 << NNMI_PIN)
#define RNW_MASK     (1 << RNW_PIN)

#define A7_MASK      (1u << A7_PIN)
#define A6_MASK      (1u << A6_PIN)
#define A5_MASK      (1u << A5_PIN)
#define A4_MASK      (1u << A4_PIN)
#define A3_MASK      (1u << A3_PIN)
#define A2_MASK      (1u << A2_PIN)
#define A1_MASK      (1u << A1_PIN)
#define A0_MASK      (1u << A0_PIN)

#define D7_MASK      (1u << D7_PIN)
#define D6_MASK      (1u << D6_PIN)
#define D5_MASK      (1u << D5_PIN)
#define D4_MASK      (1u << D4_PIN)
#define D3_MASK      (1u << D3_PIN)
#define D2_MASK      (1u << D2_PIN)
#define D1_MASK      (1u << D1_PIN)
#define D0_MASK      (1u << D0_PIN)

#define DATABUS_MASK (D7_MASK | D6_MASK | D5_MASK | D4_MASK | D3_MASK | D2_MASK | D1_MASK | D0_MASK)
#define ADDRBUS_MASK (A7_MASK | A6_MASK | A5_MASK | A4_MASK | A3_MASK | A2_MASK | A1_MASK | A0_MASK)

#define DATABUS_TO_OUTPUTS ((1<<(D7_PIN*3))|(1<<(D6_PIN*3))|(1<<(D5_PIN*3))|(1<<(D4_PIN*3))|(1<<(D3_PIN*3))|(1<<(D2_PIN*3))|(1<<(D1_PIN*3))|(1<<(D0_PIN*3)))

#define DATABUS_SHIFT D0_PIN
#define ADDRBUS_SHIFT A0_PIN

#define TEST_PIN    (1)
#define TEST_MASK   (1 << TEST_PIN)

// if test pins aren't required set this to zero.
#define TEST_PINS_OUTPUTS (1<<(TEST_PIN*3))

#define Pi1MHz_MEM_PAGE  (1<<8)
#define Pi1MHz_MEM_RNW   (1<<9)

#define WRITE_FRED   0
#define WRITE_JIM                     Pi1MHz_MEM_PAGE
#define READ_FRED    Pi1MHz_MEM_RNW
#define READ_JIM    (Pi1MHz_MEM_RNW | Pi1MHz_MEM_PAGE)

#define CLEAR_IRQ 0
#define ASSERT_IRQ 1

#define CLEAR_NMI 0
#define ASSERT_NMI 1

#define GET_DATA(gpio) ((gpio) & (DATABUS_MASK>>DATABUS_SHIFT))
#define GET_ADDR(gpio) (((gpio) & (ADDRBUS_MASK>>DATABUS_SHIFT)) >> (ADDRBUS_SHIFT-DATABUS_SHIFT))

#ifndef __ASSEMBLER__

#include <stdbool.h>
#include <stdint.h>


extern uint8_t fx_register[256];

typedef void (*callback_func_ptr)( unsigned int);
typedef void (*func_ptr_parameter)( uint8_t instance, uint8_t address);

typedef struct
{
   uint8_t Memory[PAGE_SIZE*2];
   uint8_t * JIM_ram;
   size_t page_ram_addr;
   size_t byte_ram_addr;
   uint8_t JIM_ram_size; // Pi1MHz->JIM_ram_size is in 16Mbyte steps

   _Alignas(PAGE_SIZE)callback_func_ptr callback_table[PAGE_SIZE*2*2];
} Pi1MHz_t;

static Pi1MHz_t * const Pi1MHz = (Pi1MHz_t *) 0x100;

/* The struct and its callback table must stay clear of the VPU program,
   the chain-boot markers, the copier and the page table above them
   (rpi/lowmem.h). */
_Static_assert(Pi1MHz_STRUCT_VADDR + sizeof(Pi1MHz_t) <= LOWMEM_VPU_PROGRAM,
               "Pi1MHz struct runs into the VPU program in low RAM");

#define JIM_RAM_STEP ( 16u * 1024u * 1024u)
#define DISC_RAM_SIZE (2u * JIM_RAM_STEP)
#define DISC_RAM_BASE ((uint32_t)( ((size_t)Pi1MHz->JIM_ram_size) * JIM_RAM_STEP )- DISC_RAM_SIZE)

void Pi1MHz_LED(int led);
void Pi1MHz_Register_Memory(unsigned int access, unsigned int addr, callback_func_ptr function_ptr );
const char *Pi1MHz_EmulatorName(unsigned int idx);
/* Is the emulator called name (as in the table) running, and at what FRED
   base (*address; 0 for one with none)?  After the BBC reset's init, which
   applies the <name>_addr keys. */
bool Pi1MHz_EmulatorEnabled(const char *name, uint8_t *address);
/* name: short, static, shown against this slot in /status's "Poll max us"
   row. The row is positional, so without it every added poller silently
   renumbers the others and the row has to be decoded from the init order. */
void Pi1MHz_Register_Poll( func_ptr function_ptr, const char *name );
/* Swap a registered callback for another in the same slot, so a task with a
   slow start-up can register a boot callback, return from init at once, and
   later replace it with the steady-state one.  Keeps table length, slot
   identity and poll order fixed; clears that slot's recorded maximum.
   False (and no change) if new_fn is NULL, old_fn is not registered, or
   new_fn is already registered elsewhere. */
bool Pi1MHz_Replace_Poll( func_ptr old_fn, func_ptr new_fn, const char *name );

const char *Pi1MHz_poll_name(unsigned int idx);
/* Post ring (docs/dev/bus-post-ring.md): eight registers the VPU fills with
   tagged bus-cycle samples and the FIQ drains; base Pi1MHz_POST_RING above. */
#define Pi1MHz_POST_SLOTS 8u
#define Pi1MHz_post_ring  ((volatile uint32_t *)Pi1MHz_POST_RING)
extern uint32_t Pi1MHz_fiq_overruns;      /* post ring: FIQs that found the VPU a lap ahead; /status Bus diag "ovr" */
extern uint32_t Pi1MHz_fiq_ovr_first_us;  /* system-timer stamp of the first overrun since the last nRST, 0 = none */

/* BREAK forensics: microsecond stamps of the last Beeb reset, stored in
   paths that already run once per reset (the nRST IRQ, the poll loop's
   re-init, the first helper bank select and the first VDU byte after it)
   and read on demand by the /status "BREAK" row.  edges - inits = resets
   the IRQ saw but the poll loop never re-initialised for.  Not only
   forensics: inits, bumped before every re-init, is how the M5000 tells
   that a reset left it uninitialised (rec_flush_orphaned) - keep it. */
typedef struct {
   uint32_t edges;          /* nRST falling edges (IRQ) */
   uint32_t inits;          /* re-inits the poll loop ran for them */
   uint32_t rst_us;         /* last falling edge */
   uint32_t release_us;     /* first poll pass that saw nRST high again */
   uint32_t init_start_us;  /* poll loop entered init_emulator */
   uint32_t init_end_us;    /* init_emulator returned */
   uint32_t helper_us;      /* first helper bank select after the reset */
   uint32_t vdu_us;         /* first VDU byte drained after the reset */
   uint32_t ovr_at_rst;     /* Pi1MHz_fiq_overruns when nRST fell: overruns since = the difference */
   uint32_t init_max_us;    /* longest re-init seen */
   uint32_t rst_start_max_us; /* worst nRST edge -> init_start_us: how long the
                                 poll callback in flight held the re-init off.
                                 The Beeb is out of reset ~210 ms after the
                                 edge and its ROM probes us ~380 ms after it,
                                 so this is the number that decides whether a
                                 BREAK finds a Pi that can answer. */
   int32_t  margin_min_us;  /* smallest helper_us - init_end_us seen (negative = the ROM got there first) */
   uint8_t  helper_pending; /* set by the IRQ, cleared by the stamp */
   uint8_t  vdu_pending;
} Pi1MHz_break_t;
extern volatile Pi1MHz_break_t Pi1MHz_break;

/* Boot timing, stamped once during init (see Pi1MHz.c).  The system timer
   free-runs from the GPU's start, so _entry_us also measures the firmware
   load and kernel read that precede us. */
extern uint32_t Pi1MHz_boot_entry_us;
extern uint32_t Pi1MHz_boot_poll_us;
extern uint32_t Pi1MHz_boot_init_us[];
unsigned int Pi1MHz_emulator_count(void);
#ifdef DEBUG
/* Longest run of poll slot idx (us) since the last read with reset */
uint32_t Pi1MHz_poll_max_us(unsigned int idx, bool reset);
#endif
unsigned int Pi1MHz_poll_count(void);

void Pi1MHz_nIRQ_ASSERT(uint8_t src);
void Pi1MHz_nIRQ_CLEAR(uint8_t src);
uint32_t Pi1MHz_nIRQ_diag(void);   /* assert mask | pin-level<<31, for /status */

void Pi1MHz_SetnNMI(bool nmi);

/* When a write to the bus window reaches the Beeb (early read, e26cff73).
   The VPU loads the window word for a FRED/JIM read ONCE, as soon as the
   address appears in the 1MHzE low phase, and reloads it at the rise only
   if the address has moved.  So a byte the ARM writes after that load - in
   the last ~0.3-0.5 us before the rise, the time the address is valid
   before 1MHzE rises (INFERRED from the loop and Acorn AN003) - is NOT seen
   by that read: the Beeb gets the old byte, and the new one from its next
   read of the address.  The old loop reloaded every pass, so its cut-off
   was one pass (tens of ns) before the rise.
   - Polled registers (SCSI status, handshakes) are unaffected: the Beeb
     reads again.
   - A response the Beeb reads in its very next cycle after the write that
     triggers it is not guaranteed; nothing may rely on that.  The case that
     shows it is a JIM page select (&FCFF) read straight away at &FD00: the
     page copy (Pi1MHz_MemoryWritePage) loses the race at the top of the
     page.  MEASURED on a BBC B + Zero 2 W, 10 passes idle: master 2055
     stale bytes from index &D7, early read 5561 from &A7; with 2 PHA/PLA
     pairs between the select and the read, 0 on both.  The VFS ROM waits
     2 pairs after its BREAK page select for this reason (VFS 2.03).
   Design and measurements: docs/dev/vpu-loop-v3.md (../Pi1MHz-pw). */
void Pi1MHz_MemoryWrite(uint32_t addr, uint8_t data);
/* For callers already in FIQ context ONLY (FRED/JIM callbacks): skips the
   interrupt mask, which FIQ-in-FIQ makes redundant.  From the main loop it
   reintroduces the reverted-neighbour-byte races - use Pi1MHz_MemoryWrite. */
void Pi1MHz_MemoryWrite_FIQ(uint32_t addr, uint8_t data);
void Pi1MHz_MemoryWrite16(uint32_t addr, uint32_t data);
void Pi1MHz_MemoryWrite32(uint32_t addr, uint32_t data);
uint8_t Pi1MHz_MemoryRead(uint32_t addr);

void Pi1MHz_EmulatedMemoryByte(unsigned int gpio);

bool Pi1MHz_is_rst_active(void);

// This is an assembler function for performance.
// 'data' is the source page and must be 4-byte aligned (copied with LDM).
extern void Pi1MHz_MemoryWritePage(uint32_t addr, const void * data);
extern void _fast_scroll(void *dst, void *src, int num_bytes);
extern void _copyandreboot(void *src, int num_bytes);

/* The system time in microseconds, sampled once per poll-loop pass.  Pollers
   whose deadlines are milliseconds or longer should read this instead of
   calling RPI_GetSystemTime(): that is a Strongly-Ordered peripheral load
   costing ~47 cycles, and a dozen of them per pass was a fifth of the idle
   loop spent discovering nothing was due.  Stale by at most one pass. */
extern uint32_t Pi1MHz_now_us;
extern uint32_t Pi1MHz_poll_passes;   /* main-loop passes since boot (wraps) */
#endif

#endif
