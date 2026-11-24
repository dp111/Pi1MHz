/*
    Pi1MHz is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    Pi1MHz is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Pi1MHz.  If not, see <http://www.gnu.org/licenses/>.

   Raspberry Pi 1MHz emulator

   The main program and the Fast Interrupt handle the interface side of things

   Emulated devices provided the following functions

   xxx_init() This registers which memory locations the device requires callbacks on and any other
      initialization required  called when reset is active.

   Functions provided

   Pi1MHz_Register_Memory(unsigned int access, unsigned int addr, func_ptr *func_ptr )
         This needs to be called for each memory location that requires a call back
         The function will be run in FIQ mode and use the FIQ stack. If it needs to do anything
         complex e.g. allocate memory this should be put into a queue so the polled function can
         then execute code.
         For access variable use WRITE_FRED WRITE_JIM READ_FRED READ_JIM definitions
         When the function is called the parameter is the GPIO pin status. use GET_DATA and GET_ADDR
         macros

   Pi1MHz_Register_Poll( func_ptr *func_ptr )
         This registers a polling function that is called in a tight loop while idle.
         tasks must yield otherwise the system will lock up.

   Pi1MHz_Memory[]
         This array is used for reads by FIQ function. Tasks must put the data to be read by the
         host in the correct location.

   For reference from mdfs :

   Page &FC (252) - FRED I/O Space
===============================
See mdfs.net/Docs/Comp/BBC/Hardware/FREDaddrs for full details
&FC00-&FC03 Byte-Wide Expansion RAM
&FC04-&FC05 BeebOPL - *** Audio ****
&FC08-&FC0F Ample M2000 MIDI Interface (see also FCF0)
&FC10-&FC13 Teletext Hardware
&FC14-&FC1F Prestel Hardware
&FC20-&FC3F SID Interface  *** Audio ***
&FC20-&FC27 IEEE Interface
&FC28-&FC2F Electron Econet
&FC30-&FC3F Cambridge Ring interface
&FC40-&FC4F Hard Drive Access
&FC50-&FC5F
&FC60-&FC6F Electron Serial
&FC70-&FC7F Electron expansion
&FC80-&FC87 LCD Display Control
&FC88-&FC8F
&FC90-&FC9F Electron sound and speech
&FCA0-&FCAF
&FCB0-&FCBF Electron 6522 VIA expansion
            PRISMA Video System
&FCC0-&FCCF Morley Electronics RAMDisk
&FCC0-&FCCF Electron floppy disk expansion
&FCD0-&FCDB
&FCDC-&FCDF PRES Battery-backed RAM
&FCE0-&FCEF Electron Tube expansion
&FCF0-&FCF7 JGH/ETI MIDI Control (see also FC08)
&FCF8-&FCFB USB port
&FCFC-&FCFF Page-Wide Expansion RAM


Page &FD (253) - JIM I/O Space
==============================
See mdfs.net/Docs/Comp/BBC/Hardware/JIMAddrs for full details
&FD00-&FDFF Page-wide expansion RAM window
&FD40-&FD4F Torch SASI/SCSI Hard Drive Access
&FDFE-&FDFF Reset Test vector

*/

#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>

#include "rpi/asm-helpers.h"
#include "rpi/auxuart.h"
#include "rpi/cache.h"
#include "rpi/info.h"
#include "rpi/gpio.h"
#include "rpi/interrupts.h"
#include "rpi/screen.h"
#include "rpi/display_mode.h"
#include "rpi/systimer.h"
#include "rpi/armc-cstubs.h"
#include "Pi1MHz.h"

#include "Pi1MHzvc.c"
_Static_assert(sizeof(Pi1MHzvc_asm) <= LOWMEM_VPU_PROGRAM_SIZE,
               "the VPU program no longer fits below the low-RAM markers");

#include "scripts/gitversion.h"

#include "BeebSCSI/filesystem.h"
#include "config.h"

#define Pi1MHZ_FX_CONTROL 0xCA

// add new emulators to the lists below

#include "ram_emulator.h"
#include "harddisc_emulator.h"
#include "M5000_emulator.h"
#include "BeebSID/BeebSid.h"
#include "rpi/audio.h"
#include "framebuffer/framebuffer.h"
#include "services.h"
#include "net_service.h"
#include "fujibus_service.h"
#include "ramprobe.h"
#include "helpers.h"
#include "mouseredirect.h"
#include "serial_redirect.h"
#include "videoplayer.h"
#include "usb.h"
#include "wifi/wifi.h"
#include "wifi_service.h"
#ifdef PI1MHZ_SSH
#include "secure_service.h"
#endif
#include "AUN/aun_emulator.h"
#include "teletext_emulator.h"
#include "watchdog.h"
#include "lib/textparse.h"

typedef struct {
   const char *name;
   const func_ptr_parameter init;
   uint8_t address;
   uint8_t enable;
} emulator_list;

static emulator_list emulator[] = {
   {"Rampage",rampage_emulator_init, 0xFD, 1}, // first: status address 0 reads the JIM RAM size
   {"Rambyte",rambyte_emulator_init, 0x00, 1},
   {"Harddisc",harddisc_emulator_init, 0x40, 1},
   {"M5000",M5000_emulator_init, 0, 1},
   /* Default off — enable with BeebSID_addr=0x20 in Pi1MHz.cfg (disables M5000). */
   {"BeebSID", BeebSID_emulator_init, 0x20, 0},
   /* The services port: FAT/SD commands plus the ranges other services
      (AUN) claim via services_register(). */
   {"Services",services_emulator_init, 0xA6, 1 },
   {"Videoplayer",videoplayer_init, 0x00, 1},  // start before frame buffer , but after filesystem
   {"Framebuffer",fb_emulator_init, 0xA0, 1},
   /* The copy cursor stubs at &FC45-&FC6E that the screen redirector (helper 2)
      hooks into REMV and INSV; helper 2 looks for them here, so leave it at 0x45. */
   {"Editcursor",fb_edit_cursor_init, 0x45, 1},
   {"Mouseredirect",mouse_redirect_init, 0xAC, 1 },
   {"usb",usb_init, 0x00, 1 },
   {"wifi",wifi_emulator_init, 0x00, 1 },
   {"aun",aun_emulator_init, 0x00, 1 },
   /* IP sockets on the services port (commands 45-79). After wifi and aun so
      its poll runs once lwIP has drained inbound frames; off unless
      net_enable=1 in Pi1MHz.cfg. */
   {"net",net_service_init, 0x00, 1 },
   /* Off unless wifi_service_enable=1 in Pi1MHz.cfg (checked in its init). */
   {"WiFiSvc",wifi_service_init, 0x00, 1 },
   /* The FujiNet device for fn-rom (commands 114-119): answers FujiBus
      packets from the ROM's 1MHz link. See docs/dev/fujinet-device.md. */
   {"fujinet",fujibus_service_init, 0x00, 1 },
#ifdef PI1MHZ_SSH
   /* Only built when -DPI1MHZ_SSH=ON supplied wolfSSL/wolfSSH; its init
      claims 94..113 and registers a poll slot. */
   {"secure",secure_service_init, 0x00, 1 },
#endif
   {"Teletext",teletext_emulator_init, 0x10, 1 },  // Acorn Teletext Adapter at &FC10
   /* RS423 redirected to the Pi: a stub at &FCCC-&FCFC that helper 19 hooks
      INSV and IRQ1V into, with its escape routine (&FCBF-&FCC9) and the TelnetD
      ROM's workspace (&FCB7-&FCBE) below it: the block is base-0x15 to base+0x30.  Before Helpers, which patches its base into that
      helper's page. */
   {"Serial",serial_redirect_init, 0xCC, 1 },
   /* After every emulator it reports on (the help screen is formatted at init
      and shows the hard disc and M5000 settings); the table index is the
      instance number, so moving an entry renumbers those after it. */
   {"Helpers",helpers_init, 0x88, 1 },
   /* The RAM probe: typing its install line on the BBC turns it on.  Its 6502 code is helpers 22
      and 23, in 6502code.bin, and its hooks run from FRED: &FC6F-&FC86, &FC8F-&FC9F and
      &FCB0-&FCB6.  See ramprobe.h and docs/dev/ramprobe.md. */
   {"ramprobe",ramprobe_init, 0x00, 1 },
   /* Last, so its poll callback re-arms the watchdog only after every other
      emulator has had its turn - a poll that stops responding still trips it. */
   {"Watchdog",watchdog_init, 0x00, 1 }
};

#define NUM_EMULATORS (sizeof(emulator)/sizeof(emulator_list))

const char *Pi1MHz_EmulatorName(unsigned int idx)
{
   return (idx < NUM_EMULATORS) ? emulator[idx].name : "?";
}

bool Pi1MHz_EmulatorEnabled(const char *name, uint8_t *address)
{
   for (unsigned int i = 0; i < NUM_EMULATORS; i++)
      if (strcmp(emulator[i].name, name) == 0) {
         *address = emulator[i].address;
         return emulator[i].enable == 1;
      }
   return false;
}

// Memory for VPU to read FRED and JIM
static volatile uint32_t * const Pi1MHz_Memory_VPU = (uint32_t *)Pi1MHz_MEM_BASE;

uint32_t Pi1MHz_fiq_overruns;       /* post ring: FIQs that found the VPU a lap ahead (docs/dev/bus-post-ring.md) */
uint32_t Pi1MHz_fiq_ovr_first_us;   /* system-timer stamp of the first of them since the last nRST, 0 = none */
volatile Pi1MHz_break_t Pi1MHz_break = { .margin_min_us = INT32_MAX };    /* BREAK forensics, see Pi1MHz.h */

// Table of polling functions to call while idle.  Its own size: polls are not one per emulator
// (the serial redirect's modem and telnetd have one each, many emulators have none).
#define POLL_SLOTS 32u
_Static_assert(POLL_SLOTS <= 255u, "Pi1MHz_polls_max is a uint8_t");
NOINIT_SECTION static func_ptr Pi1MHz_poll_table[POLL_SLOTS];
NOINIT_SECTION static const char *Pi1MHz_poll_names[POLL_SLOTS];
// holds the total number of polling functions to call
static uint8_t  Pi1MHz_polls_max;
uint32_t Pi1MHz_poll_passes;        /* main-loop passes since boot: /status shows the rate */

/* Boot timing, captured once during init and read on demand by /status.
   The BCM system timer free-runs from the GPU's own start, so the value
   read at kernel entry also measures everything before us - the firmware
   load and the kernel image read - which no other counter here sees. */
uint32_t Pi1MHz_boot_entry_us;      /* system time on entry to kernel_main */
uint32_t Pi1MHz_boot_poll_us;       /* ... on entry to the main poll loop  */
uint32_t Pi1MHz_boot_init_us[NUM_EMULATORS];  /* per-emulator init cost    */

// *fx register buffer
NOINIT_SECTION uint8_t fx_register[256];

_Static_assert(offsetof(Pi1MHz_t, callback_table) == 0x300, "callback_table must be at offset 0x300 for FIQ.s");

_Static_assert(Pi1MHz_STRUCT_VADDR + offsetof(Pi1MHz_t, callback_table) == Pi1MHz_CB_BASE, "Pi1MHz_CB_BASE must equal &Pi1MHz->callback_table[0]");

_Static_assert(sizeof(Pi1MHz_t) <= 0x2000, "Pi1MHz_t must fit into low memory");

static inline void mem_write_raw(uint32_t addr, uint8_t data)
{
   uint32_t other = Pi1MHz->Memory[addr ^ 1u] | 0xff00u;
   uint32_t mine  = 0xff00u | data;

   Pi1MHz_Memory_VPU[addr>>1] = (addr & 1u) ? ((mine << 16) | other)
                                            : (mine | (other << 16));

   Pi1MHz->Memory[addr] = data;
}

void Pi1MHz_MemoryWrite(uint32_t addr, uint8_t data)
{
   // One VPU word holds two adjacent bus addresses, so this used to read the
   // word back to preserve the other half. Timed on hardware (ARM1176,
   // 200k iterations, 1MHz system timer):
   //
   //    this function, with the read-back        200 ns
   //    this function, as written below          126 ns
   //    VPU word read alone                       76 ns
   //    VPU word write alone                      16 ns
   //
   // The read-back is avoidable because Pi1MHz->Memory[] already shadows
   // every byte, and every writer of the VPU window maintains it: this
   // function, MemoryWrite16/32, and the assembly MemoryWritePage. So the
   // other half is reconstructed from the shadow instead. That is not a cache
   // that can go stale - it is the shadow the write path already keeps - but
   // it does mean a new writer of the VPU window must maintain both, exactly
   // as the existing ones do.
   //
   // The rest is ordering, and it is worth more than the read-back was. The
   // shadow store must come AFTER the VPU store, not before:
   //
   //    shadow store then VPU store              126 ns
   //    VPU store then shadow store               18 ns
   //    VPU store alone                           17 ns
   //    shadow store alone                         0 ns
   //
   // Pi1MHz_MEM_BASE is Strongly-Ordered, so a pending buffered write must
   // drain before it can issue. Storing the shadow first parks a write in the
   // buffer that the VPU store then has to wait out - 108ns of stall for a
   // store that costs nothing on its own. Reversed, the shadow write is
   // absorbed by the buffer and the function costs no more than the bus
   // access it has to make anyway.
   //
   // The reversal also skews which side sees the update first, in the better
   // direction: the bus now gets the new byte immediately and the CPU-side
   // copy lags by a few ns, rather than the other way round.
   // The compose-from-shadow makes this a critical section: the FIQ writes
   // the NEIGHBOUR byte of the same VPU word (the SCSI data port &FC40
   // pairs with the status byte &FC41 the main loop writes). A FIQ landing
   // between the neighbour read below and the two stores makes one side
   // write back a stale byte: a reverted data byte corrupts a transfer
   // (ADFS "Bad sum"/"Bad map"), a reverted status byte leaves BSY set in
   // the VPU word while the ARM copy says busfree - VFS then polls that
   // stale status forever (the post-BREAK *VFS wedge). ~4 instructions of
   // CPSID here; the FIQ itself cannot be preempted, so masking only this
   // side makes both directions atomic.
   unsigned int cpsr = _disable_interrupts_cspr();
   mem_write_raw(addr, data);
   _restore_cpsr(cpsr);
}

/* The same write for callers already IN FIQ context (the FRED/JIM
   callbacks).  FIQ cannot preempt FIQ, so the mask above buys nothing
   there and its mrs/cpsid/msr are pure overhead on the bus-service path.
   Never call this from the main loop - that reintroduces the reverted
   data/status byte races the comment above describes. */
void Pi1MHz_MemoryWrite_FIQ(uint32_t addr, uint8_t data)
{
   mem_write_raw(addr, data);
}

void Pi1MHz_MemoryWrite16(uint32_t addr, uint32_t data)
{
   // addr is always even and Pi1MHz->Memory is page-aligned, so the
   // destination is 2-byte aligned. memcpy + assume_aligned lets the
   // compiler emit a single STRH on every CPU (incl. ARMv6) with no
   // aliasing UB and no -Wcast-align warning.
   // VPU store first, shadow second - same ordering rule as
   // Pi1MHz_MemoryWrite above: a buffered shadow store issued first must
   // drain before the Strongly-Ordered VPU store can, costing ~108 ns.
   Pi1MHz_Memory_VPU[addr >> 1] = 0xFF00FF00 | (data&0xFF) | (data<<8);

   uint16_t v = (uint16_t) data;
   memcpy(__builtin_assume_aligned(&Pi1MHz->Memory[addr], 2), &v, sizeof v);
}

// cppcheck-suppress unusedFunction
void Pi1MHz_MemoryWrite32(uint32_t addr, uint32_t data)
{
   // addr is always a multiple of 4, so the destination is 4-byte aligned.
   // memcpy + assume_aligned -> a single STR on every CPU (incl. ARMv6),
   // no aliasing UB, no -Wcast-align warning.
   // VPU stores first, shadow second (see Pi1MHz_MemoryWrite's ordering
   // rule; the first VPU store would otherwise stall behind the buffered
   // shadow store).
   uint32_t ad = addr >> 1;

   Pi1MHz_Memory_VPU[ad++] = 0xFF00FF00 | (data&0xFF) | (data<<8);
   Pi1MHz_Memory_VPU[ad] = 0xFF00FF00 | (data>>16) | (data>>24)<<16;

   memcpy(__builtin_assume_aligned(&Pi1MHz->Memory[addr], 4), &data, sizeof data);
}

uint8_t Pi1MHz_MemoryRead(uint32_t addr)
{
   return Pi1MHz->Memory[addr];
}

void Pi1MHz_EmulatedMemoryByte(unsigned int gpio)
{
   Pi1MHz_MemoryWrite_FIQ(GET_ADDR(gpio), GET_DATA(gpio));
}

// For each location in FRED and JIM which a task wants to be called for
// it must register its interest. Only one task can be called per location
// for access variable use WRITE_FRED WRITE_JIM READ_FRED READ_JIM
void Pi1MHz_Register_Memory(unsigned int access, unsigned int addr, callback_func_ptr function_ptr )
{
   /* access selects the FRED/JIM read/write quadrant; addr is the offset
      within it.  config_emulator_override accepts any non-negative address,
      so a FRED registration with addr > 255 would land in the JIM quadrant
      (BeebSID_addr=0xF0 plus its register span was enough). */
   if (addr >= PAGE_SIZE)
      return;
   Pi1MHz->callback_table[access+addr] = function_ptr;
}

// For each task that needs to be polled during idle it must register itself.
// is can only register once
/* Emulator table accessor, so /status can size the boot-timing row without
   the table being visible outside this file.  Names come from the existing
   Pi1MHz_EmulatorName() above. */
unsigned int Pi1MHz_emulator_count(void) { return NUM_EMULATORS; }

const char *Pi1MHz_poll_name(unsigned int idx)
{
   if (idx >= Pi1MHz_polls_max || Pi1MHz_poll_names[idx] == NULL)
      return "?";
   return Pi1MHz_poll_names[idx];
}

void Pi1MHz_Register_Poll( func_ptr function_ptr, const char *name )
{
   uint8_t i;

   if (function_ptr == NULL)
      return;

   for (i = 0u; i < Pi1MHz_polls_max; ++i) {
      if (Pi1MHz_poll_table[i] == function_ptr)
         return;
   }

   if (Pi1MHz_polls_max >= POLL_SLOTS) {
      LOG_INFO("Poll registration ignored: table full (%u)\n",
               (unsigned int)POLL_SLOTS);
      return;
   }

   Pi1MHz_poll_table[Pi1MHz_polls_max] = function_ptr;
   Pi1MHz_poll_names[Pi1MHz_polls_max] = (name != NULL) ? name : "?";
   Pi1MHz_polls_max++;
}

bool Pi1MHz_is_rst_active(void) {
   return ((RPI_GpioBase->GPLEV0 & NRST_MASK) == 0);
}

/* nIRQ is a shared open-collector line; multiple emulators may want to
 * assert it. Each caller owns one bit of the mask, indexed by its
 * emulator-table slot (the 'instance' passed to <emu>_init), so one
 * emulator releasing its request cannot clear another's.
 *
 * The read-modify-write (and the GPIO function-select RMW inside
 * RPI_SetGpioPinFunction) is guarded because callers run in different
 * contexts - harddisc from the FIQ FRED callbacks, AUN from the main
 * loop - and a FIQ preempting the main loop must not lose an update. */
static volatile uint32_t Pi1MHz_nirq_mask = 0;

/* /status forensics: the per-source assert mask and the real pin level
   (0 = line pulled low = interrupting the Beeb). A wedge with the mask
   clear but the line low - or the reverse - is a driver-side bug; both
   clear and high exonerates the Pi's IRQ path entirely. */
uint32_t Pi1MHz_nIRQ_diag(void)
{
   return Pi1MHz_nirq_mask |
          ((RPI_GpioBase->GPLEV0 & NIRQ_MASK) ? (1u << 31) : 0u);
}

/* Every nIRQ source id is an emulator-table slot, so every slot needs its
   own bit of the mask below bit 31, which Pi1MHz_nIRQ_diag uses for the pin
   level.  (A uint8_t mask once made AUN's slot 11 a no-op.) */
_Static_assert(NUM_EMULATORS < 8u * sizeof(Pi1MHz_nirq_mask),
               "nIRQ mask has no bit for every emulator slot (bit 31 is the diag pin level)");

inline static void Pi1MHz_SetnIRQ_src(uint8_t src, bool assert_irq)
{
   unsigned int cpsr = _disable_interrupts_cspr();
   uint32_t old  = Pi1MHz_nirq_mask;
   uint32_t mask = old;
   if (assert_irq)
      mask |= (1u << src);
   else
      mask &= ~(1u << src);
   Pi1MHz_nirq_mask = mask;
   /* The pin function depends only on whether ANY source is asserted, so
    * touch GPFSEL only when that changes. This matters: the SCSI DMA loops
    * call us once per byte with the bit already set, so 255 of every 256
    * calls used to do a read-modify-write of GPFSEL - two Strongly-Ordered
    * (uncached, unbuffered) peripheral round trips - writing back the value
    * just read, with FIQ masked throughout. The mask RMW above still has to
    * be guarded, because harddisc really does call this from FIQ context. */
   if ((old != 0u) != (mask != 0u))
      RPI_SetGpioPinFunction(NIRQ_PIN, (mask != 0) ? FS_OUTPUT : FS_INPUT);
   _restore_cpsr(cpsr);
}

void Pi1MHz_nIRQ_ASSERT(uint8_t src) {
   Pi1MHz_SetnIRQ_src(src, true);
}

void Pi1MHz_nIRQ_CLEAR(uint8_t src) {
   Pi1MHz_SetnIRQ_src(src, false);
}

void Pi1MHz_SetnNMI(bool nmi)
{
   RPI_SetGpioPinFunction(NNMI_PIN, nmi?FS_OUTPUT:FS_INPUT);
}

static volatile uint8_t status_addr;

// Enables the beeb to read and write status info
// setup the address for status read write
static void Pi1MHzBus_addr_Status(unsigned int gpio)
{
   uint8_t data = GET_DATA(gpio);
   uint32_t addr = GET_ADDR(gpio);
   status_addr = data;
   Pi1MHz_MemoryWrite_FIQ(addr, data); // enable read back
   Pi1MHz_MemoryWrite_FIQ(addr+1, fx_register[data]);
}

/* Set by init_emulator from the emulator table: the nRST edge handler runs
   in IRQ context and must not walk the table to find out whether the SCSI
   emulator is enabled. */
static volatile bool harddisc_enabled;

// take data written by the beeb and put it to the correct place
static void Pi1MHzBus_write_Status(unsigned int gpio)
{
   uint8_t data = GET_DATA(gpio);
   uint32_t addr = GET_ADDR(gpio);
   fx_register[status_addr] = data;
   Pi1MHz_MemoryWrite_FIQ(addr, data); // enable read back
}

static void Pi1MHzBus_read_Status(unsigned int gpio)
{
   // Placeholder for future expansion
}

// cppcheck-suppress unusedFunction
void IRQHandler_main(void) {
   _data_memory_barrier();
   const uint32_t pending_1 = RPI_GetIrqController()->IRQ_pending_1;

   /* nRST fell: hand the SCSI side back to BUS FREE now, not whenever the
      poll loop next comes round to noticing the reset. */
   if (RPI_GpioBase->GPEDS0 & NRST_MASK) {
      RPI_GpioBase->GPEDS0 = NRST_MASK;    /* write 1 clears, before the work */
      Pi1MHz_break.rst_us = RPI_GetSystemTime();
      Pi1MHz_break.edges++;
      Pi1MHz_break.helper_pending = 1u;
      Pi1MHz_break.vdu_pending = 1u;
      Pi1MHz_break.ovr_at_rst = Pi1MHz_fiq_overruns;
      Pi1MHz_fiq_ovr_first_us = 0u;
      /* With Harddisc_addr=-1 this used to write SCSI status to &FC00/&FC01
         and clear the Helpers slot's nIRQ mask on every BREAK. */
      if (harddisc_enabled)
         hd_emulator_bus_reset();
   }

   // Check for USB IRQ (IRQ #9 in Enable_IRQs_1)
   if (pending_1 & (1 << 9)) {
      /* Host mode is polled from the main loop (usb.c) and never raises it. */
      if (!usb_is_host())
         tud_int_handler(0);
   }

   RPI_AuxMiniUartIRQHandler();
   if (screen_check_vsync())
   {
      videoplayer_vsync_flip();   /* plane pointers, during blanking: tear-free */
      fb_process_flash();
      screen_plane_commit();      /* last: the flash tick only marks plane 1;
                                     the flip writes its pointers itself */
   }
   /* After the vsync work, which must land in the blanking: an IRQ-driven
      synth renders its next block here, on its own DMA interrupt only, while
      the DMA plays the last one it had.  Before the VDU drain, which can be
      long. */
   audio_irq_service(pending_1);
   // Periodically also process the VDU Queue
   fb_process_vdu_queue();

   _data_memory_barrier();
}

static void init_emulator(void) {
   LOG_INFO("\n\n**** Raspberry Pi 1MHz Emulator %s %s " BUILD_DATE " ****\n\n",RELEASENAME, GITVERSION);

   // Load Pi1MHz.cfg from the SD card before any emulator reads its config.
   // All emulator/option keys come from this file via config_get(); only the
   // boot-essential keys read before this point (disk_led_gpio, baud_rate)
   // still come from cmdline.txt. (filesystemReadFile self-mounts the FAT.)
   watchdog_boot_kick();       /* the card mount inside here can be slow */
   config_load("/Pi1MHz/Pi1MHz.cfg");
   watchdog_boot_kick();
   RPI_BootStage(BOOT_STAGE_CONFIG);

   /* Native resolution at 50 Hz from the monitor's EDID (Display_refresh).
      Before any emulator: they size their planes from the display.  The
      mode set makes the monitor resync, which can take a while. */
   watchdog_boot_kick();
   display_mode_select();
   watchdog_boot_kick();
   RPI_BootStage(BOOT_STAGE_DISPLAY);

   /* Report the previous attempt, now the config is up.  Anything short of
      BOOT_STAGE_RUNNING means the last boot died there - and unlike the
      serial log, this survives the reset and does not depend on how far the
      64 KB TX ring had drained. */
   {
      boot_stage_t prev = RPI_BootStagePrevious();
      if (prev != 0u && prev != BOOT_STAGE_RUNNING)
         LOG_WARN("PREVIOUS BOOT DIED AT STAGE %u\n", (unsigned int)prev);
   }

   RPI_IRQBase->Disable_IRQs_1 = 0x200; // Disable USB IRQ which can be left enabled
   RPI_PropertySetWord(0x00038030,12,1); // Set domain 12 ISP
   {
      /* VPU core 0's interrupt controller (IC0, bus 0x7E002000), on this
         board's peripheral base.  Word 0x20 is IC0_MASK4: eight 4-bit fields
         for VideoCore interrupts 32-39, the HVS being 33.  Writing 0 masks
         all eight from core 0 - HostPort, CCP2, SDC, DSI0, AVE, CAM0/1 as
         well as the HVS - which is what the Zero W has always done; IC1
         (0x7E002800, core 1) is not touched.  The literal 0x20002000 this
         used to be was BCM2835-only, so kernel7 masked nothing and zeroed a
         word of ARM RAM at 512 MB + 0x2020 instead. */
      volatile uint32_t *ico = (volatile uint32_t *)(PERIPHERAL_BASE + 0x2000);
      ico[0x20/4] = 0x00000000;   // IC0_MASK4: VC interrupts 32-39 off on core 0
   }

   _enable_interrupts();

   for( uint8_t i=0; i <NUM_EMULATORS; i++)
      {
         // "<name>_addr=0xNN" overrides the FRED base address; a negative
         // value (e.g. "<name>_addr=-1") disables the emulator.
         int ov = config_emulator_override(emulator[i].name, &emulator[i].address);
         if (ov < 0)
            {
               LOG_DEBUG("Disabling %s\n", emulator[i].name);
               emulator[i].enable = 0;
            }
         else if (ov > 0)
            {
               LOG_DEBUG("%s address = 0x%02x\n", emulator[i].name, emulator[i].address);
               /* Config address enables emulators that default to off (e.g. BeebSID). */
               emulator[i].enable = 1;
            }
      }

   harddisc_enabled = false;
   for (uint8_t i = 0; i < NUM_EMULATORS; i++)
      if (emulator[i].enable == 1 && strcmp(emulator[i].name, "Harddisc") == 0)
         harddisc_enabled = true;

   /* BeebSID and M5000 share AUDIO_PIN / rpi_audio — only one may run. */
   {
      uint8_t beebsid_on = 0;
      for (uint8_t i = 0; i < NUM_EMULATORS; i++) {
         if (emulator[i].enable == 1 && strcmp(emulator[i].name, "BeebSID") == 0) {
            beebsid_on = 1;
            break;
         }
      }
      if (beebsid_on) {
         for (uint8_t i = 0; i < NUM_EMULATORS; i++) {
            if (strcmp(emulator[i].name, "M5000") == 0 && emulator[i].enable == 1) {
               LOG_INFO("BeebSID enabled: disabling M5000 (shared audio path)\n");
               emulator[i].enable = 0;
            }
         }
      }
   }

   Pi1MHz_polls_max = 0;

   memset(&Pi1MHz->callback_table[0], 0, Pi1MHz_CB_SIZE);
   /* FRED and JIM are cleared for a fresh Beeb: a cold boot and every BBC
      reset.  Not on the first init after a kernel.now: the Beeb has not
      reset, and hooks it installed live in FRED with operands only it
      wrote - the screen redirector's WRCHV stub at &FCA0 jumps on to the
      vector the Beeb saved in &FCA4/5, and the copy cursor's REMV/INSV
      stubs likewise.  Cleared, the Beeb's next character jumped to &0000
      and the Master hung.  The emulator inits below rewrite their own
      bytes either way. */
   static bool first_init = true;
   const bool keep_bus_memory = first_init && RPI_ChainBooted();
   first_init = false;
   if (!keep_bus_memory)
      memset(&Pi1MHz->Memory[0],0,sizeof(Pi1MHz->Memory)); // Clear FRED and JIM memory
   /* The JIM fields live in the same fixed struct and nothing else clears
      them: with Rampage disabled (Rampage_addr=-1) they would hold whatever
      the previous kernel or the boot left there, and the "no JIM RAM" tests
      in the helpers, rambyte and M5000 inits would pass on a stale pointer.
      rampage_emulator_init republishes them when it runs. */
   /* First: the Music 5000 renders from the audio DMA interrupt, and its
      recording appends through JIM_ram. */
   audio_bbc_reset();
   Pi1MHz->JIM_ram = NULL;
   Pi1MHz->JIM_ram_size = 0;

   /* The copy the VPU serves the Beeb's reads from: kept with the above */
   if (!keep_bus_memory)
      for(int i=255; i>=0; i--)
         Pi1MHz_Memory_VPU[i]=0;          // Clear VPU ram.
   /* Launch the VPU bus handler ONCE.  init_emulator runs again on every
      Beeb reset, and TAG_LAUNCH_VPU1 against a VPU1 that is already running
      the poll loop does not reliably restart it (measured 2026-09-10: after
      a BREAK the old code often carried on with its old post-ring tag while
      the ARM had reset its sequence to 0, so the ring was out of step and
      the ROM's helper select was lost - CTRL-BREAK failing ~60% of the time).
      Nothing the launch passes changes on a reset, so the ring simply keeps
      flowing across it.

      Post ring (docs/dev/bus-post-ring.md), FIQ masked until the consumer
      is set: a bus cycle in the gap would post into a ring the consumer is
      about to be pointed at.  The 5-bit tag in bits 27-31 is slot (27-29) +
      lap (30-31).

      Cold boot: each slot is cleared to its own slot number with lap 3,
      which the consumer (starting at lap 0) reads as "last lap's entry, not
      written yet", never as an overrun; consumer sequence 0; the VPU starts
      at tag 0 when launched.

      kernel.now chain-boot: the VPU is still running the previous kernel's
      handler with its own tag and cannot be relaunched, so the ring is left
      alone and the consumer is seeded from it.  That handler is the one a
      cold boot copied to LOWMEM_VPU_PROGRAM, under the kernel where the
      incoming image cannot overwrite it - it used to run straight out of
      .rodata, which the copy replaced with whatever the new image held
      there.  The other side of that: this kernel's Pi1MHzvc_asm is never
      used after a chain-boot, so a change to the VPU program only takes
      effect from a cold boot (an SD install).  The producer writes the
      slots in order, so the one place round the ring where the lap drops by
      one is its position: the next entry is that slot with the previous
      slot's lap, or slot 0 with the next lap if every slot carries the same
      one (a fresh fill reads as slot 0, lap 0, the cold-boot answer). */
   static bool vpu_launched;
   if (!vpu_launched)
   {
      vpu_launched = true;
      unsigned int ring_cpsr = _disable_interrupts_cspr();
      if (RPI_ChainBooted())
      {
         uint32_t tag[Pi1MHz_POST_SLOTS];
         for (unsigned s = 0; s < Pi1MHz_POST_SLOTS; s++)
            tag[s] = Pi1MHz_post_ring[s] >> 27;
         uint32_t next_slot = 0u, next_lap = ((tag[Pi1MHz_POST_SLOTS - 1u] >> 3) + 1u) & 3u;
         for (unsigned s = 0; s < Pi1MHz_POST_SLOTS; s++) {
            uint32_t prev_lap = tag[(s + Pi1MHz_POST_SLOTS - 1u) % Pi1MHz_POST_SLOTS] >> 3;
            if (((prev_lap - (tag[s] >> 3)) & 3u) == 1u) {
               next_slot = s;
               next_lap = prev_lap;
               break;
            }
         }
         _fiq_set_consumer(((next_lap << 3) | next_slot) << 27);
      }
      else
      {
         for (unsigned s = 0; s < Pi1MHz_POST_SLOTS; s++)
            Pi1MHz_post_ring[s] = (s | 24u) << 27;
         _fiq_set_consumer(0);                 /* Pi1MHz_fiq_overruns is cumulative: the BREAK row shows the delta */

         /* The VPU fetches the program itself, so the copy has to be in
            RAM, not in a dirty D-cache line.  Skipped when the bytes are
            already there: if this were a chain-boot misread as cold, the
            VPU would be executing them.  The plain ARM address is passed,
            as it always was (the uncached alias would change the bus
            loop's timing).  On the BCM2836/7 the ARM's stores bypass the
            VideoCore L2 the VPU fetches through: code written by the ARM
            and fetched by the VPU there is the one coherency point not yet
            proved, and the kernel7 cold-boot test settles it. */
         if (memcmp((const void *)LOWMEM_VPU_PROGRAM, Pi1MHzvc_asm,
                    sizeof(Pi1MHzvc_asm)) != 0) {
            memcpy((void *)LOWMEM_VPU_PROGRAM, Pi1MHzvc_asm, sizeof(Pi1MHzvc_asm));
            _clean_cache_area((const void *)LOWMEM_VPU_PROGRAM, sizeof(Pi1MHzvc_asm));
         }

         RPI_PropertyStart(TAG_LAUNCH_VPU1, 7);
         RPI_PropertyAdd(LOWMEM_VPU_PROGRAM); // VPU function (ARM address, passed as before)
         RPI_PropertyAdd (Pi1MHz_MEM_BASE_GPU); // r0 address of register block in IO space
         RPI_PropertyAdd((PERIPHERAL_BASE_GPU | (Pi1MHz_POST_RING & 0x00FFFFFF) )); // r1: the post ring base (docs/dev/bus-post-ring.md)

         /* r2: the external nOE pin, unless Pi1MHznOE is 0 (or off/no) */
         if (config_get_flag("Pi1MHznOE", true))
            RPI_PropertyAdd(1<<(NOE_PIN)); // r2 ( External nOE pin)
         else
            RPI_PropertyAdd(0); // r2  No external nOE pin

         RPI_PropertyAdd(DATABUS_TO_OUTPUTS); // r3
         RPI_PropertyAdd(TEST_PINS_OUTPUTS | (1<<(NOE_PIN<<3))); // r4
         RPI_PropertyAdd(0); // r5 TEST_MASK
         RPI_PropertyProcess(false);
      }

      RPI_IRQBase->FIQ_control = 0x80 + 67; // doorbell FIQ
      _restore_cpsr(ring_cpsr);              /* consumer set (and, cold, the VPU launched): FIQ may run again */
   }

   /* nRST edge -> interrupt.  The SCSI teardown has to happen while nRST is
      still asserted; the poll loop cannot promise that, because one pass can
      run to 20 ms and a reset ADFS selects us long before then.  GPFEN latches
      the falling edge in GPEDS and raises gpio_int[0] (IRQ 49), so
      hd_emulator_bus_reset() runs microseconds after the Beeb resets.  The
      latch is sticky, so a pulse shorter than a poll pass cannot be missed
      either. */
   RPI_GpioBase->GPEDS0 = NRST_MASK;              /* drop any stale latch    */
   RPI_GpioBase->GPFEN0 |= NRST_MASK;             /* falling edge = asserted */
   RPI_GetIrqController()->Enable_IRQs_2 = 1u << (49u - 32u);   /* gpio_int[0] */

   // make sure we aren't causing an interrupt.  On a BBC RST this runs
   // again while nIRQ may currently be ASSERTED (some source - SCSI, AUN,
   // teletext - had it driven low at the instant of reset).  Force the pin
   // back to an input directly: zeroing Pi1MHz_nirq_mask first and then
   // calling Pi1MHz_nIRQ_CLEAR() would see no asserted->idle transition
   // (old==0, new==0) and never touch GPFSEL, leaving the pin an output
   // driving nIRQ low into the freshly-reset Beeb.
   Pi1MHz_nirq_mask = 0;
   RPI_SetGpioPinFunction(NIRQ_PIN, FS_INPUT);
   Pi1MHz_SetnNMI(CLEAR_NMI);

   // Register Status read back
   Pi1MHz_Register_Memory(WRITE_FRED, Pi1MHZ_FX_CONTROL  , Pi1MHzBus_addr_Status );
   Pi1MHz_Register_Memory(WRITE_FRED, Pi1MHZ_FX_CONTROL+1, Pi1MHzBus_write_Status );
   Pi1MHz_Register_Memory( READ_FRED, Pi1MHZ_FX_CONTROL+1, Pi1MHzBus_read_Status );

   /* BeebAudio_Off routes the shared audio pin once here, so whichever PWM
      audio emulator (M5000/BeebSID) runs doesn't have to read it itself. */
   {
      rpi_audio_mute_beeb(config_get_flag("BeebAudio_Off", false));
   }

   for( uint8_t i=0; i <NUM_EMULATORS; i++)
      {
         LOG_DEBUG("Init %s at 0x%02x\n",emulator[i].name, emulator[i].address);
         /* Each emulator's init is well under the boot timeout, but the
            sequence as a whole is not - so feed the dog between them. */
         watchdog_boot_kick();
         RPI_BootDetail(i + 1u);   /* a death here names emulator[i] on the next boot */
         if (emulator[i].enable == 1) {
            uint32_t t0 = RPI_GetSystemTime();
            emulator[i].init(i, emulator[i].address);
            Pi1MHz_boot_init_us[i] = RPI_GetSystemTime() - t0;
         }
         /* watchdog_init() is what takes ownership of the boot watchdog -
            it either registers the kicking poll or stands the dog down. If
            the config disabled this entry ("Watchdog_addr=-1", the documented
            way to disable any device) its init never ran, so the 15 s boot
            watchdog stays armed with nothing to feed it: the Pi full-resets,
            reboots, re-arms, and resets again for ever, recoverable only by
            editing the SD card on another machine. Stand it down here. */
         else if (emulator[i].init == watchdog_init) watchdog_stop();
      }
   /* Paint the boot screen only now: it prints the helper, hard disc and
      M5000 addresses, and Helpers inits after the Framebuffer, so painting
      it from fb_emulator_init showed a zero helper address (CALL &FC0). */
   fb_show_splash_screen();

   usb_power_post();    /* last: nothing after this may wait on the mailbox */

   RPI_BootStage(BOOT_STAGE_EMULATORS);
}

static uint8_t led_pin;

/* Called by the SCSI emulation on every pass: the pin is written only when the state changes. */
void Pi1MHz_LED(int led)
{
   static int shown = -1;
   if (led_pin != 255 && led != shown) {
      shown = led;
      RPI_SetGpioValue(led_pin , led);
   }
}

static void init_hardware(void)
{
   // enable overriding default LED option using command.txt
   // depending on the pi use either bcm2708.disk_led_gpio=xx or bcm2709.disk_led_gpio=xx
   /* A GPIO number, 0-53; anything else (or none) is no LED.  atoi() made
      a typo GPIO 0 and drove it as an output. */
   const char *prop = get_cmdline_prop("disk_led_gpio");
   uint32_t pin;
   if (text_parse_u32_str(prop, 53u, &pin))
   {
      led_pin = (uint8_t)pin;
      RPI_SetGpioOutput(led_pin);
   }
   else
      led_pin = 255;

   LOG_DEBUG("LED pin %d\n",led_pin);

   // Configure our pins as default state as inputs
   // Pins default to inputs so only setup Outputs and alternate modes

   RPI_SetGpioPinFunction(AUDIO_PIN, FS_ALT0); // PWM1

   RPI_SetGpioHi(NOE_PIN);          // disable external data bus buffer
   RPI_SetGpioOutput(NOE_PIN);      // external data buffer nOE pin

   RPI_SetGpioOutput(TEST_PIN);

   RPI_SetGpioLo(NIRQ_PIN);   // Set outputs low ready for interrupts when pin is changed to FS_OUTPUT
   RPI_SetGpioLo(NNMI_PIN);

#ifdef DEBUG
   dump_useful_info();
#endif
   RPI_BootStage(BOOT_STAGE_INFO);
}
// cppcheck-suppress unusedFunction
/* Published once per poll-loop pass; see the loop in kernel_main. */
uint32_t Pi1MHz_now_us;

/* Poll-loop cycle profiler.  Off by default; set to 1, rebuild, and the
   firmware prints a per-callback cycle breakdown once after
   POLL_PROFILE_PASSES passes and then stops.  Uses the ARM1176 cycle counter
   (CP15 c15,c12) rather than RPI_GetSystemTime(), because the system timer is
   a Strongly-Ordered peripheral read - reading it per callback would cost more
   than most callbacks do. */
#define POLL_PROFILE 0
#define POLL_PROFILE_PASSES 200000u

/* Passes between the LOG_INFO heartbeats of the main loop. */
#define MAIN_POLL_HEARTBEAT_PASSES 10000000u

#ifdef DEBUG
/* Per-callback run-time measurement (the /status "Poll max us" row and the
   slow-poll warning): DEBUG builds only.  Release pays no timestamp per
   callback - the cheap c15 counter read on ARM1176 is still a read, and on
   the A53 it is a Strongly-Ordered peripheral load per poller per pass. */
#if (__ARM_ARCH >= 7)
/* Cortex-A53 (kernel7.img): the ARM1176 CP15 c15 performance-monitor
   registers do NOT exist on the A53 and every access faults as an Undefined
   Instruction - this crashed every kernel7 boot at STAGE 2, latent until a
   Pi Zero 2 was actually run (kernel7 had only ever been built, never
   booted, on real A53 silicon).  The c15 counter was purely an arm1176
   micro-optimisation to dodge the Strongly-Ordered system-timer read per
   callback; here just use the 1 MHz system timer.  poll_ticks is measured in
   microseconds, so POLL_TICKS_PER_MS is 1000 and the reported duration and
   the 50 ms threshold below both come out correct without further scaling. */
#define POLL_TICKS_PER_MS 1000u
static inline uint32_t poll_ticks(void) { return RPI_GetSystemTime(); }
static void poll_ticks_start(void) { }

#else
/* ARM1176 (kernel.img): the low-overhead CP15 c15 cycle counter, ticking
   once per 64 processor cycles (the /64 divider keeps a 32-bit counter from
   wrapping inside any interval we care about: ~275 s at 1 GHz).  A CP15
   register read costs a couple of cycles against 47 for RPI_GetSystemTime(),
   which is a Strongly-Ordered peripheral load - and the slow-poll check
   wants a timestamp per callback, so seven peripheral reads per pass were
   costing ~330 cycles, over 10% of the idle loop, purely to police a 50 ms
   threshold. */
#define POLL_TICKS_PER_MS 15625u          /* 1 GHz / 64 / 1000 */

static inline uint32_t poll_ticks(void)
{
   uint32_t v;
   __asm volatile ("mrc p15,0,%0,c15,c12,1" : "=r" (v));
   return v;
}

static void poll_ticks_start(void)
{
   /* enable counters, reset them, reset CCNT, /64 divider on */
   uint32_t ctrl = 0x000Fu;
   __asm volatile ("mcr p15,0,%0,c15,c12,0" :: "r" (ctrl) : "memory");
}
#endif

#define POLL_SLOW_TICKS (50u * POLL_TICKS_PER_MS)

/* Longest single run of each poll callback since last read, for /status:
   the way to find out which poller is starving the audio DMA. */
static uint32_t poll_max_ticks[POLL_SLOTS];

/* ticks -> microseconds, exact for any POLL_TICKS_PER_MS (15625 neither
   divides by 1000 nor is divisible by it - truncating either way skews
   the figure by 4%). */
static inline uint32_t poll_ticks_to_us(uint32_t ticks)
{
   return (uint32_t)((uint64_t)ticks * 1000u / POLL_TICKS_PER_MS);
}
#endif /* DEBUG */

/* Swap one registered callback for another IN PLACE.
 *
 * The use is a task with a slow start-up: register a boot callback from
 * init and return at once so the poll loop begins, then replace it with the
 * steady-state callback when the start-up finishes.  Every later pass then
 * calls the real work directly, with no "am I still starting?" test.
 *
 * Deliberately a replace rather than a deregister-and-re-register.  Both
 * dispatch loops cache the table length on entry, so removing an entry
 * mid-pass would leave them walking a compacted table to a stale count.
 * Removal would also move the slot, and the slot is the identity used by
 * Pi1MHz_poll_name() and the poll_max_ticks[] statistics - and re-adding at
 * the end would change poll ORDER, which matters here (net must poll after
 * wifi has drained inbound frames).  Replacing keeps the length, the
 * position and the order fixed.
 *
 * The slot's recorded maximum is cleared: it belongs to the callback that
 * has just left, and carrying it over would attribute one task's stall to
 * another on the /status row.
 *
 * Returns false, changing nothing, if new_fn is NULL, if old_fn is not
 * registered, or if new_fn is already registered in another slot - that
 * last case would break the one-entry-per-callback rule Register_Poll
 * maintains. Replacing a callback with itself succeeds and only renames.
 */
bool Pi1MHz_Replace_Poll( func_ptr old_fn, func_ptr new_fn, const char *name )
{
   uint8_t i;
   uint8_t slot = POLL_SLOTS;

   if (old_fn == NULL || new_fn == NULL)
      return false;

   for (i = 0u; i < Pi1MHz_polls_max; ++i) {
      if (Pi1MHz_poll_table[i] == old_fn)
         slot = i;
      else if (Pi1MHz_poll_table[i] == new_fn)
         return false;            /* already registered elsewhere */
   }

   if (slot >= POLL_SLOTS)
      return false;               /* old_fn was never registered */

   Pi1MHz_poll_table[slot] = new_fn;
   Pi1MHz_poll_names[slot] = (name != NULL) ? name : "?";
#ifdef DEBUG
   poll_max_ticks[slot] = 0u;
#endif
   return true;
}

#ifdef DEBUG
uint32_t Pi1MHz_poll_max_us(unsigned int idx, bool reset)
{
   if (idx >= Pi1MHz_polls_max)
      return 0;
   uint32_t t = poll_max_ticks[idx];
   if (reset)
      poll_max_ticks[idx] = 0;
   return poll_ticks_to_us(t);
}
#endif

unsigned int Pi1MHz_poll_count(void)
{
   return Pi1MHz_polls_max;
}

#if POLL_PROFILE
#if (__ARM_ARCH >= 7)
#error "POLL_PROFILE uses the ARM1176 CP15 c15 cycle counter, which faults on the A53 (kernel7). Profile on kernel.img (rpi) instead."
#endif
static uint32_t poll_prof_cycles[POLL_SLOTS];
static uint32_t poll_prof_overhead;
static uint32_t poll_prof_passes;

static inline uint32_t poll_prof_ccnt(void)
{
   uint32_t v;
   __asm volatile ("mrc p15,0,%0,c15,c12,1" : "=r" (v));
   return v;
}

static void poll_prof_start(void)
{
   /* enable counters + reset CCNT; divider bit (8) left clear so CCNT counts
      every cycle rather than every 64th */
   uint32_t ctrl = 0x0007u;
   __asm volatile ("mcr p15,0,%0,c15,c12,0" :: "r" (ctrl) : "memory");
}

static void poll_prof_report(void)
{
   uint32_t total = poll_prof_overhead;
   for (unsigned int i = 0; i < Pi1MHz_polls_max; i++)
      total += poll_prof_cycles[i];

   LOG_INFO("POLL PROFILE over %lu passes, %u callbacks\n",
            (unsigned long)poll_prof_passes, (unsigned int)Pi1MHz_polls_max);
   for (unsigned int i = 0; i < Pi1MHz_polls_max; i++)
      LOG_INFO("  idx %2u %-24s: %6lu cycles/pass\n", i,
               Pi1MHz_poll_name(i),
               (unsigned long)(poll_prof_cycles[i] / poll_prof_passes));
   LOG_INFO("  loop overhead: %6lu cycles/pass\n",
            (unsigned long)(poll_prof_overhead / poll_prof_passes));
   LOG_INFO("  TOTAL: %lu cycles/pass\n",
            (unsigned long)(total / poll_prof_passes));

   /* What does one system-timer read actually cost?  It is a
      Strongly-Ordered peripheral load, so the core cannot proceed until the
      peripheral bus answers - and the pollers call it repeatedly per pass. */
   {
      uint32_t t0 = poll_prof_ccnt();
      uint32_t sink = 0u;
      for (unsigned int i = 0; i < 1000u; i++)
         sink += RPI_GetSystemTime();
      LOG_INFO("  RPI_GetSystemTime: %lu cycles each (sink %lu)\n",
               (unsigned long)((poll_prof_ccnt() - t0) / 1000u),
               (unsigned long)(sink & 1u));
   }
}
#endif

_Noreturn void kernel_main(void)
{
   Pi1MHz_boot_entry_us = RPI_GetSystemTime();
   RPI_ChainBootConsume();

   /* A kernel.now arrives with the previous kernel's doorbell FIQ still
      selected, the VPU still ringing it, and the callback table at
      Pi1MHz_CB_BASE still holding that kernel's function pointers - into
      what is now this image's code.  init_emulator unmasks interrupts well
      before it clears that table and seeds the post ring, so the doorbell is
      deselected here, as it already is at a cold boot, and init_emulator
      selects it again once both are done (the "doorbell FIQ" line). */
   RPI_IRQBase->FIQ_control = 0;

   /* Take over any inherited countdown rather than switching it off.  A
      kernel.now chain-boot inherits the previous kernel's armed watchdog (the
      PM block does not reset on a warm jump); stopping it used to leave the
      machine unguarded for the whole of boot, which is exactly when a failed
      chain-boot dies.  See watchdog_boot_kick(). */
   watchdog_boot_kick();
   RPI_BootStage(BOOT_STAGE_ENTRY);

   /* Before any property request - get_cmdline_prop below is one: a
      chain-boot inherits the VideoCore's mailbox state, and a stale reply
      desynchronises every later call. */
   RPI_MailboxInit();
   RPI_BootStage(BOOT_STAGE_MAILBOX);

   unsigned int baud_rate = 115200;
   const char * const prop = get_cmdline_prop("baud_rate");
   uint32_t b;
   if (text_parse_u32_str(prop, 4000000u, &b) && b > 0u)
      baud_rate = (unsigned int) b;

   RPI_AuxMiniUartInit( baud_rate );

   enable_MMU_and_IDCaches(0);
   RPI_BootStage(BOOT_STAGE_MMU);

   // Setup malloc memory
   {
      /* A zero here is not a small problem.  mem_info() returns 0 when its
         mailbox query fails, arm_setup_heap_limit() then rejects it, and
         _sbrk falls back to the 4 MB early limit - which is enough for the
         main loop but not for TinyUSB and lwIP, so the Pi comes up with no
         USB and no network and cannot be reached to be fixed.  That has
         happened, and it cost an SD card swap.

         So: ask more than once, and if the VC still will not answer, use a
         figure low enough to be safe on any GPU split (the smallest leaves
         the ARM 64 MB) and high enough to run the whole system.  Booting
         with a modest heap and a working network beats booting unreachable. */
      uint32_t arm_memory_bytes = mem_info(1);
      unsigned int retry;

      for (retry = 0u; arm_memory_bytes == 0u && retry < 3u; ++retry)
         arm_memory_bytes = mem_info(1);

      if (arm_memory_bytes == 0u)
         arm_memory_bytes = 32u * 1024u * 1024u;

      arm_setup_heap_limit((void *) (uintptr_t) arm_memory_bytes);
      RPI_BootStage(BOOT_STAGE_HEAP);
   }

   init_hardware();

   filesystemInitialise(0); // default filesystem
   filesystemInitialiseVFS(0);

   init_emulator();
#if POLL_PROFILE
   poll_prof_start();
#elif defined(DEBUG)
   poll_ticks_start();
#endif
   Pi1MHz_boot_poll_us = RPI_GetSystemTime();

   RPI_BootStage(BOOT_STAGE_RUNNING);

   bool oldreset = Pi1MHz_is_rst_active();
   uint32_t heartbeat_left = MAIN_POLL_HEARTBEAT_PASSES;
   do {
      if ( Pi1MHz_is_rst_active() )
      {
         if (oldreset == false)
         {
            LOG_INFO("Reset detected\n");
            RPI_BootDetail(0xFEu);  /* re-init pass marker: a death in config_load shows FE */
            Pi1MHz_break.init_start_us = RPI_GetSystemTime();
            /* The edge is latched in IRQ but the re-init runs from this
               cooperative loop, so it waits for whatever callback was in
               flight.  That wait is the whole BREAK budget: record the worst
               one, because a wedged Beeb leaves nothing else behind. */
            {
               uint32_t wait = Pi1MHz_break.init_start_us - Pi1MHz_break.rst_us;
               if (wait > Pi1MHz_break.rst_start_max_us)
                  Pi1MHz_break.rst_start_max_us = wait;
            }
            Pi1MHz_break.inits++;
            init_emulator();
            Pi1MHz_break.init_end_us = RPI_GetSystemTime();
            if (Pi1MHz_break.init_end_us - Pi1MHz_break.init_start_us > Pi1MHz_break.init_max_us)
               Pi1MHz_break.init_max_us = Pi1MHz_break.init_end_us - Pi1MHz_break.init_start_us;
            /* Re-stamp RUNNING: without this the session runs forever at
               "stage 7" after a BREAK re-init and every later runtime death
               is misreported as an init death. */
            RPI_BootStage(BOOT_STAGE_RUNNING);
            oldreset = true;
         }
      } else
      {
         if (oldreset)
            Pi1MHz_break.release_us = RPI_GetSystemTime();   /* nRST seen high again: the MOS is running */
         oldreset = false;
      }
      /* One peripheral clock read per pass, published for the pollers whose
         deadlines are measured in milliseconds or longer - see
         Pi1MHz_now_us.  Anything needing sub-pass precision (teletext field
         phases, SDIO command timeouts) still reads the timer itself.
         Both loops below need it: the profiler's froze it at 0, which
         stopped the watchdog kick and every poller gated on it. */
      Pi1MHz_now_us = RPI_GetSystemTime();
      /* One system-timer read per poll, not two.  RPI_GetSystemTime() is a
         Strongly-Ordered peripheral load the core waits on, and each poll's
         "after" timestamp is the next poll's "before", so carrying it over
         halves the round trips across the whole loop. */
      /* One loop for every build: the profiler times the same callbacks
         in the same order as a normal pass, and a release build compiles
         to the bare loop. */
#if POLL_PROFILE
      uint32_t mark = poll_prof_ccnt();
#elif defined(DEBUG)
      uint32_t before_ticks = poll_ticks();
#endif
      for (size_t i=0 , n=Pi1MHz_polls_max ; i<n; i++ )
      {
         func_ptr poll_fn = Pi1MHz_poll_table[i];

#if !POLL_PROFILE && defined(DEBUG)
            /* The one marker release cannot afford: this is per poll callback
               per pass, i.e. the hot loop.  Boot-time markers stay in. */
            RPI_BootDetail((uint32_t)(i + 1u) << 8);  /* a runtime hang names the callback */
#endif
            poll_fn();
#if POLL_PROFILE
            {
               uint32_t after = poll_prof_ccnt();
               poll_prof_cycles[i] += after - mark;
               mark = after;
            }
#elif defined(DEBUG)
            {
               uint32_t after_ticks = poll_ticks();
               uint32_t duration_ticks = after_ticks - before_ticks;
               before_ticks = after_ticks;

               if (duration_ticks > poll_max_ticks[i])
                  poll_max_ticks[i] = duration_ticks;
               if (duration_ticks > POLL_SLOW_TICKS) {
               LOG_INFO("Slow poll callback idx=%u duration_us=%lu\n",
                        (unsigned int)i,
                        (unsigned long)poll_ticks_to_us(duration_ticks));
               }
            }
#endif
      }
#if POLL_PROFILE
      poll_prof_overhead += poll_prof_ccnt() - mark;

      if (++poll_prof_passes >= POLL_PROFILE_PASSES) {
         poll_prof_report();
         poll_prof_passes = 0u;
         poll_prof_overhead = 0u;
         for (unsigned int i = 0; i < POLL_SLOTS; i++)
            poll_prof_cycles[i] = 0u;
      }
#endif

#ifdef DEBUG
      /* Clears the per-callback stamp above.  Release sets no runtime
         marker, and RPI_BootStage(BOOT_STAGE_RUNNING) already clears the
         init markers, so this store would be a dead one in the hot loop. */
      RPI_BootDetail(0u);
#endif
      Pi1MHz_poll_passes++;
      if (--heartbeat_left == 0u) {     /* a countdown: a modulo is a multiply per pass */
         heartbeat_left = MAIN_POLL_HEARTBEAT_PASSES;
         LOG_INFO("Main poll heartbeat loops=%lu callbacks=%u\n",
                  (unsigned long)Pi1MHz_poll_passes,
                  (unsigned int)Pi1MHz_polls_max);
      }
   } while (1);
}
