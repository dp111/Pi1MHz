/*
 Emulates Harddisc using beebSCSI
 This file combines the Verilog file, hostadapter.c, and the interface to Pi1MHz
 NB the inversions have been optimized out

*/

#include <stdlib.h>
#include "rpi/asm-helpers.h"
#include "Pi1MHz.h"
#include "rpi/audio.h"
#include "rpi/info.h"
#include "rpi/systimer.h"
#include "rpi/exceptions.h"
#include "rpi/rpi.h"			/* the boot-stage record, for a deliberate reboot */
#include "rpi/cache.h"
#include "config.h"

#include <stdbool.h>

// includes from the beebSCSI directory
#include "BeebSCSI/debug.h"
#include "BeebSCSI/filesystem.h"
#include "BeebSCSI/hostadapter.h"
#include "BeebSCSI/scsi.h"

static uint8_t HD_ADDR;
static uint8_t IRQ_NUM;
static bool hd_initialised;        /* IRQ_NUM is this emulator's instance */
/* Bus latches: the FIQ callbacks set them, the main loop (hostadapter*)
   reads and clears them; nRST and init clear all three flags. */
static volatile bool HD_ACK;          /* FIQ sets on data taken, main loop clears on REQ */
static volatile uint8_t HD_DATA;      /* FIQ writes (data/SEL), main loop reads */

static volatile bool HD_SEL;          /* FIQ sets on nSEL, main loop clears on BSY */
static volatile bool HD_IRQ_ENABLE;   /* FIQ writes (IRQ register), main loop reads */

/* A block being moved by the FIQ (hd_fiq_transfer): the data-register
   callbacks step through it themselves, so the next byte is on the bus -
   or the last one stored - before the host comes back, however long the
   main loop or an IRQ handler is away.  ADFS's sector loops take each byte
   ~5 us after the last without looking at REQ: a main loop that had to go
   round between bytes hung it whenever an IRQ ran long there.  Armed by
   the main loop with FIQ masked, disarmed by it or by nRST (bus_reset);
   len 0 = none. */
static const uint8_t *volatile hd_xfer_src;   /* data-in: the host's bytes */
static uint8_t *volatile hd_xfer_dst;         /* data-out: where the host's go */
static volatile uint32_t hd_xfer_idx;         /* bytes taken / given so far */
static volatile uint32_t hd_xfer_len;

#define CLEAR     0
#define ACTIVE    1

static uint8_t HD_status;
static volatile uint8_t HD_IRQ;

/* /status diagnostics: bus flags + last status register value */
uint32_t hd_diag_flags(void)
{
   return (uint32_t)HD_status | ((uint32_t)HD_SEL << 8) | ((uint32_t)HD_ACK << 9) |
          ((uint32_t)HD_IRQ << 10) | ((uint32_t)HD_DATA << 16);
}

#define HD_STATUS_Read (HD_status)

static void HD_STATUS_Write(uint8_t data)
{
   HD_status = data;
   Pi1MHz_MemoryWrite((uint32_t)(HD_ADDR+1), HD_status | HD_IRQ);
}

#define STATUS_CND (1<<7)
#define STATUS_INO (1<<6)
#define STATUS_REQ (1<<5)
#define STATUS_IRQ (1<<4)
#define STATUS_3   (1<<3)
#define STATUS_2   (1<<2)
#define STATUS_BSY (1<<1)
#define STATUS_MSG (1<<0)

/* Bus-event counters for /status: how many data writes / data reads /
   selects the Beeb has performed. A wedged VFS with all three static means
   the Beeb never even reached the adapter (FRED reads returning &7F). */
uint32_t hd_ev_writes, hd_ev_reads, hd_ev_sel;

static void hd_emulator_status(uint8_t bit, bool state);

/* Data-taken callbacks: drop REQ here in FIQ, as the real adapter does
   combinationally. Leaving it to the main loop's post-ACK clear leaves a
   stale REQ visible whenever the ARM is delayed (an IRQ, a poll-pass
   boundary between the status and message phases) - the 2 MHz host loops
   round in ~5 us, sees the stale REQ with stale phase bits, re-accesses
   the data register, and the byte stream desyncs by one, stranding the
   VFS ROM's timeout-less wait_for_scsi_REQ (the pause-freeze). REQ is
   cleared before ACK is latched so the main loop always wakes to a
   consistent register. */
static void hd_emulator_write_data(unsigned int gpio)
{
#ifdef DEBUG
   hd_ev_writes++;
#endif
   const uint8_t d = GET_DATA(gpio);
   HD_DATA = d;
   Pi1MHz_MemoryWrite_FIQ(HD_ADDR, d);
   if (hd_xfer_len && hd_xfer_dst) {
      uint32_t i = hd_xfer_idx;
      hd_xfer_dst[i++] = d;
      hd_xfer_idx = i;
      if (i < hd_xfer_len)
         return;                       /* REQ stays: ready for the next */
      hd_xfer_len = 0;                 /* the block is in */
   }
   hd_emulator_status(STATUS_REQ, CLEAR);
   HD_ACK = ACTIVE;
}

static void hd_emulator_read_data(unsigned int gpio __attribute__((unused)))
{
#ifdef DEBUG
   hd_ev_reads++;
#endif
   if (hd_xfer_len && hd_xfer_src) {
      const uint32_t i = hd_xfer_idx + 1u;
      hd_xfer_idx = i;
      if (i < hd_xfer_len) {
         /* the next byte is on the bus before the host can come back for
            it, and REQ stays asserted - a real adapter with it latched */
         Pi1MHz_MemoryWrite_FIQ(HD_ADDR, hd_xfer_src[i]);
         return;
      }
      hd_xfer_len = 0;                 /* the last byte taken */
   }
   hd_emulator_status(STATUS_REQ, CLEAR);
   HD_ACK = ACTIVE;
}

static void hd_emulator_nSEL(unsigned int gpio)
{
   HD_DATA = GET_DATA(gpio);
   HD_SEL = ACTIVE;
#ifdef DEBUG
   hd_ev_sel++;
#endif
}

static void hd_emulator_status(uint8_t bit, bool state)
{
   /* RMW shared between the main loop (phase flags, REQ raise/clear) and
      the data-taken FIQ callbacks (REQ clear): without the mask, a FIQ
      landing mid-RMW has its clear overwritten by the stale write-back. */
   unsigned int cpsr = _disable_interrupts_cspr();
   if (state == CLEAR)
      HD_STATUS_Write( HD_STATUS_Read & (uint8_t)~bit);
   else
      HD_STATUS_Write( HD_STATUS_Read | (uint8_t)bit);
   _restore_cpsr(cpsr);
}

static void hd_emulator_set_IRQ(void)
{
   HD_IRQ = STATUS_IRQ ;
   Pi1MHz_MemoryWrite((uint32_t)(HD_ADDR+1), HD_status | STATUS_IRQ);

}

static void hd_emulator_clear_IRQ(void)
{
   HD_IRQ = 0;
   Pi1MHz_MemoryWrite((uint32_t)(HD_ADDR+1), HD_status);
}

static void hd_emulator_IRQ(unsigned int gpio)
{
   unsigned int data = GET_DATA(gpio);
   // D0 used to enable / disable
   if (! ( data & 1 ))
   {
      HD_IRQ_ENABLE = CLEAR;
      Pi1MHz_nIRQ_CLEAR(IRQ_NUM);
      hd_emulator_clear_IRQ();
   } else
   {
      HD_IRQ_ENABLE = ACTIVE;
      if (HD_STATUS_Read & STATUS_REQ)
      {
         Pi1MHz_nIRQ_ASSERT(IRQ_NUM);
         hd_emulator_set_IRQ();
      }
   }

}
#ifdef DEBUG
static void hd_emulator_conf(unsigned int gpio)
{
   unsigned int databusValue = GET_DATA(gpio);

   // Read the databus value (containing the configuration command)
   // Don't invert the databus if we are connected to the internal bus
   //if (hostadapterConnectedToExternalBus()) databusValue = ~databusValue;

   // All debug off (Command 0)
   if (databusValue == 0)
   {
      debugFlag_filesystem = false;
      debugFlag_scsiCommands = false;
      debugFlag_scsiBlocks = false;
      debugFlag_scsiFcodes = false;
      debugFlag_scsiState = false;
      debugFlag_fatfs = false;
   }

   // All debug on (Command 1)
   if (databusValue == 1)
   {
      debugFlag_filesystem = true;
      debugFlag_scsiCommands = true;
      debugFlag_scsiBlocks = false;
      debugFlag_scsiFcodes = true;
      debugFlag_scsiState = true;
      debugFlag_fatfs = true;
   }

   // File system debug on/off (Command 10/11)
   if (databusValue == 10) debugFlag_filesystem = true;
   if (databusValue == 11) debugFlag_filesystem = false;

   // SCSI commands debug on/off (Command 12/13)
   if (databusValue == 12) debugFlag_scsiCommands = true;
   if (databusValue == 13) debugFlag_scsiCommands = false;

   // SCSI blocks debug on/off (Command 14/15)
   if (databusValue == 14) debugFlag_scsiBlocks = true;
   if (databusValue == 15) debugFlag_scsiBlocks = false;

   // SCSI F-codes debug on/off (Command 16/17)
   if (databusValue == 16) debugFlag_scsiFcodes = true;
   if (databusValue == 17) debugFlag_scsiFcodes = false;

   // SCSI state debug on/off (Command 18/19)
   if (databusValue == 18) debugFlag_scsiState = true;
   if (databusValue == 19) debugFlag_scsiState = false;

   // FAT FS debug on/off (Command 20/21)
   if (databusValue == 20) debugFlag_fatfs = true;
   if (databusValue == 21) debugFlag_fatfs = false;
}
#endif


/* The &FC41 jukebox poke arrives in FIQ context, but the swap does real
   FatFs/SD work (closing the swapped directory's LUN images) - the swap
   itself only sets a directory number and flags the video player for a
   reopen.  Milliseconds of card I/O inside the FIQ
   starves the VPU bus handler and the whole bus event path dies - the Beeb
   then polls a status register that reads &7F forever (a wedge that struck
   whenever the poke landed mid video/SD activity).  So the FIQ only
   latches the request; hd_juke_service(), called at the head of the SCSI
   poll, does the work in the main loop.  The Beeb's following *MOUNT is
   still ordered correctly: its SELECT is processed by the same poll, after
   the pending jukebox. */
static volatile uint16_t hd_juke_pending;      /* 0x100 | directory */

/* Request a jukebox switch from main-loop code (the eject simulation in
   fcode.c): same latch the FIQ poke uses, serviced by hd_juke_service at
   the head of the next SCSI poll. */
void hd_juke_request(uint8_t dir)
{
   unsigned int cpsr = _disable_interrupts_cspr();
   hd_juke_pending = 0x100u | (uint16_t)dir;
   _restore_cpsr(cpsr);
}

void hd_juke_service(void)
{
   /* Common case (nothing latched) costs a single test. Only when a poke
      is pending do we pay the masked read+clear, which prevents a poke
      landing between the read and the clear from being lost. */
   if (!hd_juke_pending)
      return;
   unsigned int cpsr = _disable_interrupts_cspr();
   uint16_t p = hd_juke_pending;
   hd_juke_pending = 0;
   _restore_cpsr(cpsr);
   if (!p)
      return;
   /* The SD card is ejected: a jukebox poke (or the F-code side flip) must
      not mount whatever is in the slot - only insert or a BBC reset may. */
   if (filesystemEjected())
      return;
   uint8_t dir = (uint8_t)(p & 0xFFu);
   /* Reselecting the directory that is already current is a no-op: it
      would stop that directory's LUNs for nothing, and a Domesday player
      re-poking its own directory must not have its disc rewound. */
   if (dir == ((scsiHostID >= 16) ? filesystemGetLunDirectoryVFS()
                                  : filesystemGetLunDirectory()))
      return;
   /* Deliberately the unguarded swap: *FX147,65,n swaps discs whatever was
      mounted, so the swapped directory's LUNs are stopped first.  Only
      those: this used to call filesystemReset(), whose remount changed the
      FatFs volume id under every other open file (FAT service, FujiNet,
      MTP, WebDAV) and stopped the other host's LUNs too - a Domesday side
      flip stopped ADFS, which never restarts a LUN on its own.  BSSELECT /
      *SCSIJUKE is the one that refuses while a LUN of that directory is
      started - see scsiJukeboxSwap's comment. */
   filesystemStopDirectoryLuns((scsiHostID >= 16) ? 8u : 0u);
   scsiJukeboxSwap(dir);
}

/* The SD card controls: *FX147,202,<this emulator's instance> then
   *FX147,203,v.  The FIQ only stores v in fx_register (the status port in
   Pi1MHz.c); the work is done here, in the main loop between SCSI commands,
   and the register goes back to 0 once it is done - or to &FF when no card
   could be mounted - so the Beeb can poll it with OSBYTE 146 &CB. */
#define HD_CARD_EJECT   1u    /* close, flush and dismount: safe to pull the card */
#define HD_CARD_INSERT  2u    /* mount whatever card is in the slot (as a BBC reset does) */
#define HD_CARD_REBOOT  3u    /* eject, then restart the Pi */
#define HD_CARD_USE_SD  4u    /* the Beeb's storage on the SD card, until the Pi restarts */
#define HD_CARD_USE_USB 5u    /* ... on the USB flash drive (storage=usb's choice, made now) */
#define HD_CARD_USE_SMB 6u    /* ... on the network share (storage=smb's choice, made now) */
#define HD_CARD_FAILED  0xFFu

/* Report a request's result - unless the Beeb has written a newer request
   meanwhile (the FIQ stores it at any time), which must not be lost. */
static void hd_card_done(uint8_t request, uint8_t result)
{
   unsigned int cpsr = _disable_interrupts_cspr();
   if (fx_register[IRQ_NUM] == request)
      fx_register[IRQ_NUM] = result;
   _restore_cpsr(cpsr);
}

void hd_card_service(void)
{
   uint8_t request = fx_register[IRQ_NUM];
   switch (request) {
   case 0u:
   case HD_CARD_FAILED:
      break;
   case HD_CARD_EJECT:
      if (filesystemEject())
         hd_card_done(request, 0u);
      break;
   case HD_CARD_INSERT:
      /* An insert is a swap: finish letting go of the old card first (a
         no-op if it was ejected already), or a recording still being
         written out when the request came would be cut off by the remount. */
      if (filesystemEject())
         hd_card_done(request, filesystemInsert() ? 0u : HD_CARD_FAILED);
      break;
   case HD_CARD_USE_SD:
   case HD_CARD_USE_USB:
   case HD_CARD_USE_SMB:
      /* A swap, as an insert is, with the storage chosen first: the choice
         only takes effect at the remount, after every file is closed.  No
         drive, or no share set up: refused before anything is closed.
         Repeating the choice while an eject takes several passes changes
         nothing. */
      if (!filesystemChooseStorage(request == HD_CARD_USE_USB ? STORAGE_USB
                                   : request == HD_CARD_USE_SMB ? STORAGE_SMB : STORAGE_SD)) {
         hd_card_done(request, HD_CARD_FAILED);
         break;
      }
      if (filesystemEject()) {
         bool ok = filesystemInsert();
         /* The share: log on now, so the Beeb's poll learns whether it
            could.  One that cannot be reached stays chosen - the Beeb is
            on the card until a BREAK tries it again. */
         if (ok && request == HD_CARD_USE_SMB) {
            (void)filesystemStorageRoot();     /* decides it: logs on */
            ok = filesystemStorageOnSmb();
         }
         hd_card_done(request, ok ? 0u : HD_CARD_FAILED);
      }
      break;
   case HD_CARD_REBOOT:
      if (filesystemEject()) {
#ifdef DEBUG
         RPI_BootDetail(0xFDu);  /* deliberate reboot - not a death */
         {
            const volatile unsigned int *blk = RPI_BootStageBlock();
            _clean_cache_area((const void *)(uintptr_t)blk, 64); /* reboot_now never flushes */
         }
#endif
         reboot_now();
      }
      break;
   default:
      hd_card_done(request, HD_CARD_FAILED);
      break;
   }
}

bool hd_card_restart_request(void)
{
   if (!hd_initialised)
      return false;
   unsigned int cpsr = _disable_interrupts_cspr();
   fx_register[IRQ_NUM] = HD_CARD_REBOOT;
   _restore_cpsr(cpsr);
   return true;
}

static void hd_emulator_write_scsijuke(unsigned int gpio)
{
   hd_juke_pending = 0x100u | (uint16_t)GET_DATA(gpio);
}

static uint8_t scsiid = 0;

/* Put the host adapter and the SCSI engine back to BUS FREE.
 *
 * Called from the nRST interrupt, microseconds after the Beeb resets and
 * while it still cannot drive the bus, so nothing cleared here can belong to
 * a command it has already begun.  That timing is the whole point: the poll
 * loop's re-init is far too late - one pass can be 20 ms, by which time a
 * freshly reset ADFS has already selected us, and clearing then throws its
 * selection away.  ADFS has no timeout, so it waits for a handshake step
 * nobody will drive and the machine sits there until the next reset.
 *
 * Register and variable writes only - no filesystem, no logging - because
 * this runs in interrupt context ahead of the ordinary re-init.  FIQ is
 * masked so a bus callback cannot land mid-clear and leave half of it. */
void hd_emulator_bus_reset(void)
{
   unsigned int cpsr = _disable_interrupts_cspr();
   hd_emulator_status(STATUS_MSG | STATUS_BSY | STATUS_REQ | STATUS_INO | STATUS_3 | STATUS_2 | STATUS_CND | STATUS_IRQ, CLEAR);
   hd_emulator_clear_IRQ();
   HD_ACK = CLEAR;
   HD_SEL = CLEAR;
   HD_IRQ_ENABLE = CLEAR;
   hd_xfer_len = 0;              /* a block in flight is dead */
   hd_juke_pending = 0;          /* a poke latched just before a BREAK must not fire after the re-init */
   scsiReset(scsiid);
   _restore_cpsr(cpsr);
}

void harddisc_emulator_init( uint8_t instance , uint8_t address)
{
   static bool PowerOn = 0 ;
   HD_ADDR = (uint8_t) address;
   IRQ_NUM = (uint8_t) instance;
   hd_initialised = true;
   fx_register[IRQ_NUM] = 0u;    /* .noinit: a request must not survive a reset, or appear from nowhere */

   /* On a BBC reset the nRST interrupt has already done this, and doing it
      again here - after the milliseconds this function spends on the card -
      would discard whatever the Beeb has started since.  First boot has had
      no interrupt yet, so it still needs the clear. */
   if (!PowerOn)
   {
      hd_emulator_status(STATUS_MSG | STATUS_BSY | STATUS_REQ | STATUS_INO | STATUS_3 | STATUS_2 | STATUS_CND | STATUS_IRQ, CLEAR);
      hd_emulator_clear_IRQ();
      HD_ACK = CLEAR;
      HD_SEL = CLEAR;
      HD_IRQ_ENABLE = CLEAR;
      hd_juke_pending = 0;
   }

   // register call backs
   // address FC40 read  = Read SCSI databus command
   Pi1MHz_Register_Memory(READ_FRED,  HD_ADDR, hd_emulator_read_data );
   // status doesn't need a call back
   // address FC41 read  = Read SCSI status byte command
   // address FC40 write = Write SCSI databus command
   Pi1MHz_Register_Memory(WRITE_FRED, HD_ADDR, hd_emulator_write_data );
   // address FC42 write = Assert SCSI nSEL command
   Pi1MHz_Register_Memory(WRITE_FRED, (HD_ADDR+2u), hd_emulator_nSEL     );
   // address FC43 write = Enable/Disable BBC nIRQ command
   Pi1MHz_Register_Memory(WRITE_FRED, (HD_ADDR+3u), hd_emulator_IRQ );

   Pi1MHz_Register_Memory(WRITE_FRED, (HD_ADDR+1u), hd_emulator_write_scsijuke );
#ifdef DEBUG
   Pi1MHz_Register_Memory(WRITE_FRED, (HD_ADDR+4u), hd_emulator_conf );
#endif

   /* VFS jukebox gets reset every break typically back to the menu*/
   filesystemInitialiseVFS((uint8_t)config_get_uint("VFSJUKE", 255u, 0u));
   // Initialise but only at power on
   // Fixes *SCSIJUKE surviving over shift break.
   if (!PowerOn)
   {
      uint8_t scsijuke = (uint8_t)config_get_uint("SCSIJUKE", 255u, 0u);
      scsiid = (uint8_t)config_get_uint("SCSIID", 255u, scsiid);

      // Initialise the SD Card and FAT file system functions
      filesystemInitialise(scsijuke);
      // Initialise the SCSI emulation
      scsiInitialise();

      // Which controller sits behind the host adaptor (absent: Mixed)
      if (!scsiSetControllerName(config_get("DriveController")))
         LOG_WARN("HD: DriveController=%s not known - using Mixed\n",
                  config_get("DriveController"));
      // A drive .cfg without its geometry page: deduce it (Auto) or not (CFG)
      if (!scsiSetGeometryName(config_get("DriveGeometry")))
         LOG_WARN("HD: DriveGeometry=%s not known - using Auto\n",
                  config_get("DriveGeometry"));

      PowerOn = 1;
      scsiReset(scsiid);         /* only now is the engine there to reset */
   }
   /* Runs on every BBC RST.  filesystemReset() remounts the card, which
      bumps the FatFs volume id and so invalidates any file handle the
      webserver or USB/MTP had open - a web/WebDAV/MTP transfer in flight
      when the Beeb is reset is aborted (a truncated upload, possibly a few
      lost clusters reclaimed on the next fsck).  Accepted: the FatFs id
      check makes this a clean abort, not corruption, and "a Beeb reset
      cancels an in-progress upload" is reasonable - the Beeb owns the card. */
   filesystemReset();
   // register polling function
   Pi1MHz_Register_Poll(scsiProcessEmulation, "scsi");
}

uint8_t harddisc_emulator_get_address(void)
{
   return HD_ADDR;
}

/* 0xFF with the hard disc disabled: the help screen must not point
   *FX147,202 at slot 0, which is Rampage's register. */
uint8_t harddisc_emulator_get_instance(void)
{
   return hd_initialised ? IRQ_NUM : 0xFFu;
}
/************************************************************************
   hostadapter.c

   BeebSCSI Acorn host adapter functions
    BeebSCSI - BBC Micro SCSI Drive Emulator
    Copyright (C) 2018 Simon Inns

   This file is part of BeebSCSI.

    BeebSCSI is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.

   Email: simon.inns@gmail.com

   This code has been changed to work with Pi1MHz

************************************************************************/

// Local includes
//#include "uart.h"
//#include "debug.h"
//#include "hostadapter.h"

// Maximum time to wait for the host to ACK a REQ. A healthy Beeb ACKs
// within microseconds; this bounds recovery from a wedged host so the
// main poll loop (audio, wifi, USB, teletext) is never frozen for seconds.
#define HD_ACK_TIMEOUT_US 100000u

// Wait for ACK (or host reset). Returns false unless the host ACKed: on
// timeout, selection or reset. The system timer is only read every 256th
// spin to keep the normal path fast.
#ifdef DEBUG
uint32_t hd_ack_timeouts;        // transfers abandoned: host never ACKed
uint32_t hd_service_max_us;      // longest audio_pump() inside a transfer
uint32_t hd_ack_wait_max_us;     // longest single wait for the host's ACK
#endif

/* Latched when hd_wait_ack() stops for a selection or a reset instead of an
   ACK: the host has restarted and the command in progress is dead.  SEL and
   nRST are both gone again by the time a caller looks (BUS FREE answers the
   new selection; a BREAK can begin and end inside one slow f_write), so the
   caller tests this through hostadapterReadResetFlag().  Cleared in BUS
   FREE by hostadapterWriteResetFlag(false), before the next command. */
static bool hd_host_restarted;

static bool hd_wait_ack(void)
{
   uint32_t counter = 0;
   uint32_t start = RPI_GetSystemTime();
   /* A selection arriving mid-wait means the host restarted: stop waiting
      for an ACK it will never send, rather than sitting out the timeout.
      Only an ACK is a byte: report the other two as a failed wait, so a
      transfer stops short instead of taking the stale HD_DATA latch. */
   while ((HD_ACK == CLEAR) && (HD_SEL == CLEAR) && !Pi1MHz_is_rst_active())
   {
      if ((++counter & 0xFFu) == 0u)
      {
         uint32_t waited = RPI_GetSystemTime() - start;
#ifdef DEBUG
         if (waited > hd_ack_wait_max_us)
            hd_ack_wait_max_us = waited;
#endif
         if (waited >= HD_ACK_TIMEOUT_US)
         {
#ifdef DEBUG
            hd_ack_timeouts++;
#endif
            return false;
         }
         /* The host is slow on this byte (the VFS ROM's F-code exchange
            takes ~60 us per byte, 16 ms per command) - keep the audio
            DMA fed meanwhile. Only after 100 us: ADFS's sector loop ACKs
            within ~5 us and must never see us busy when it does (a pause
            between its bytes hangs it), so the pump also aborts the
            instant ACK arrives. */
         if (waited > 100u)
            audio_pump_until(&HD_ACK);
      }
   }
   if (HD_ACK == CLEAR)
   {
      hd_host_restarted = true;
      return false;
   }
   return true;
}

// Keep the audio DMA fed during a multi-sector transfer, which holds the
// main loop far longer than its runway. This is for the video player, whose
// ring holds hundreds of ms (Domesday reads the disc constantly while
// playing).  The Music 5000 renders from the audio DMA interrupt and needs
// none of this.  Called by the SCSI layer between sectors; within a block
// the FIQ moves the bytes (hd_fiq_transfer), so a pause here costs nothing.
void hd_audio_service(void)
{
#ifdef DEBUG
   uint32_t t0 = RPI_GetSystemTime();
#endif
   audio_pump();
#ifdef DEBUG
   uint32_t dt = RPI_GetSystemTime() - t0;
   if (dt > hd_service_max_us)
      hd_service_max_us = dt;
#endif
}

// Databus manipulation functions -------------------------------------------------------

// Read a byte from the databus (directly)
uint8_t hostadapterReadDatabus(void)
{
   return HD_DATA;
}

// SCSI Bus action functions ------------------------------------------------------------

// Function to read a byte from the host (using REQ/ACK)
uint8_t hostadapterReadByte(void)
{
   // Set the REQuest signal
   hostadapterWriteRequestFlag(ACTIVE);

   // Wait for ACKnowledge
   hd_wait_ack();

   hostadapterWriteRequestFlag(CLEAR);

   return HD_DATA;
}

// Function to write a byte to the host (using REQ/ACK)
void hostadapterWriteByte(uint8_t databusValue)
{
   // Write the byte of data to the databus
   Pi1MHz_MemoryWrite(HD_ADDR, databusValue);

   // Set the REQuest signal
   hostadapterWriteRequestFlag(ACTIVE);

   // Wait for ACKnowledge
   hd_wait_ack();

   // Clear the REQuest signal
   hostadapterWriteRequestFlag(CLEAR);
}

// Host DMA transfer functions ----------------------------------------------------------

// Host reads data from SCSI device using DMA transfer (reads a block of
// length bytes: the LUN's block size, 128 to 2048)
// Returns number of bytes transferred (for debug in case of DMA failure)
/* One block through the FIQ (hd_xfer_*): src for data-in, dst for
   data-out.  The main loop only arms it and waits - for the last byte, a
   selection or nRST (the host restarted), or HD_ACK_TIMEOUT_US without a
   byte moving (a wedged host).  Returns the bytes moved, as the byte loops
   below do. */
static uint32_t hd_fiq_transfer(const uint8_t *src, uint8_t *dst, uint32_t length)
{
   unsigned int cpsr = _disable_interrupts_cspr();   /* no host access mid-arm */
   hd_xfer_src = src;
   hd_xfer_dst = dst;
   hd_xfer_idx = 0;
   hd_xfer_len = length;
   if (src)
      Pi1MHz_MemoryWrite(HD_ADDR, src[0]);
   hostadapterWriteRequestFlag(ACTIVE);
   _restore_cpsr(cpsr);

   uint32_t counter = 0, last = 0;
   uint32_t start = RPI_GetSystemTime();
   while (hd_xfer_len && (HD_SEL == CLEAR) && !Pi1MHz_is_rst_active()) {
      if ((++counter & 0xFFu) == 0u) {
         const uint32_t idx = hd_xfer_idx;
         const uint32_t now = RPI_GetSystemTime();
         if (idx != last) {
            last = idx;
            start = now;
            continue;
         }
         const uint32_t waited = now - start;
#ifdef DEBUG
         if (waited > hd_ack_wait_max_us)
            hd_ack_wait_max_us = waited;
#endif
         if (waited >= HD_ACK_TIMEOUT_US) {
#ifdef DEBUG
            hd_ack_timeouts++;
#endif
            break;
         }
         /* A host that has paused mid-block: feed the audio meanwhile -
            safe at any moment now, the FIQ moves the bytes. */
         if (waited > 100u)
            audio_pump();
      }
   }

   cpsr = _disable_interrupts_cspr();
   const uint32_t moved = hd_xfer_idx;
   /* still armed = the wait gave up (timeout, SEL, nRST); disarmed short =
      hd_emulator_bus_reset() did it - an nRST that may be over already */
   const bool disarmed_short = (hd_xfer_len == 0u) && (moved < length);
   hd_xfer_len = 0;
   _restore_cpsr(cpsr);
   if (moved < length) {
      hd_emulator_status(STATUS_REQ, CLEAR);
      if (disarmed_short || (HD_SEL != CLEAR) || Pi1MHz_is_rst_active())
         hd_host_restarted = true;
   }
   return moved;
}

uint32_t hostadapterPerformReadDMALen(const uint8_t *dataBuffer, uint32_t length)
{
   /* With the adapter's interrupt enabled every REQ also raises nIRQ, which
      the byte loop below does per byte: that stays on the main loop. */
   if (!HD_IRQ_ENABLE && length)
      return hd_fiq_transfer(dataBuffer, NULL, length);

   uint32_t currentByte = 0;

   // Loop to write bytes (unless a reset condition is detected)

   do {
      // Write the current byte to the databus and point to the next byte
      Pi1MHz_MemoryWrite(HD_ADDR, dataBuffer[currentByte++]);

      // Set the REQuest signal
      hostadapterWriteRequestFlag(ACTIVE);

      // Wait for ACKnowledge
      if (!hd_wait_ack())
         return currentByte - 1;

      // Clear the REQuest signal
      hostadapterWriteRequestFlag(CLEAR);
   } while (currentByte < length );

   return currentByte;
}

// The 256-byte block of the VFS LUNs, the F-codes and the FAT transfer
uint32_t hostadapterPerformReadDMA(const uint8_t *dataBuffer)
{
   return hostadapterPerformReadDMALen(dataBuffer, 256);
}

// Host writes data to SCSI device using DMA transfer (writes a block of
// length bytes)
// Returns number of bytes transferred (for debug in case of DMA failure)
uint32_t hostadapterPerformWriteDMALen(uint8_t *dataBuffer, uint32_t length)
{
   if (!HD_IRQ_ENABLE && length)
      return hd_fiq_transfer(NULL, dataBuffer, length);

   uint32_t currentByte = 0;

   // Loop to read bytes (unless a reset condition is detected)

   do {
      // Set the REQuest signal
      hostadapterWriteRequestFlag(ACTIVE);

      // Wait for ACKnowledge
      if (!hd_wait_ack())
         return currentByte;

      // Read the current byte from the databus and point to the next byte
      dataBuffer[currentByte++] = HD_DATA;
      // Clear the REQuest signal
      hostadapterWriteRequestFlag(CLEAR);
   } while (currentByte < length );

   return currentByte;
}

uint32_t hostadapterPerformWriteDMA(uint8_t *dataBuffer)
{
   return hostadapterPerformWriteDMALen(dataBuffer, 256);
}

// Host adapter signal control and detection functions ------------------------------------

// Function to determine if the host adapter is connected to the external or internal
// host bus
// cppcheck-suppress unusedFunction
inline bool hostadapterConnectedToExternalBus(void)
{
   //if ((INTNEXT_PIN & INTNEXT) != 0) return false; // Internal bus
   return true; // External bus
}

// Function to write the host reset flag
inline void hostadapterWriteResetFlag(bool flagState)
{
   hd_host_restarted = flagState;
}

// Function to return the state of the host reset flag
inline bool hostadapterReadResetFlag(void)
{
   return hd_host_restarted || Pi1MHz_is_rst_active();
}

// Function to write the data phase flags and control databus direction
// Note: all SCSI signals are inverted logic
void hostadapterWriteDataPhaseFlags(bool message, bool commandNotData, bool inputNotOutput)
{
   hd_emulator_status(STATUS_MSG, message);
   hd_emulator_status(STATUS_CND, commandNotData);
   hd_emulator_status(STATUS_INO, inputNotOutput);
}

// Function to write the host busy flag
// Note: all SCSI signals are inverted logic
void hostadapterWriteBusyFlag(bool flagState)
{
   hd_emulator_status(STATUS_BSY, flagState); // BSY = active

   if (flagState) HD_SEL = CLEAR;
}

// Function to write the host request flag
// Note: all SCSI signals are inverted logic
void hostadapterWriteRequestFlag(bool flagState)
{
   if (flagState==CLEAR)
   {
      // Clear the REQuest signal
      hd_emulator_status(STATUS_REQ, CLEAR); // REQ = 1 (inactive)
   }
   else
   {
      HD_ACK = CLEAR;
      hd_emulator_status(STATUS_REQ, ACTIVE); // REQ = 0 (active)
      if (HD_IRQ_ENABLE)
      {
         Pi1MHz_nIRQ_ASSERT(IRQ_NUM);
         hd_emulator_set_IRQ();
      }
   }
}

// Function to read the state of the host select flag
// Note: all SCSI signals are inverted logic
bool hostadapterReadSelectFlag(void)
{
   return HD_SEL;
}
