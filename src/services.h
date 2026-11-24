#ifndef SERVICES_H
#define SERVICES_H

/* The services port - the &FCA6 command mailbox (formerly "Discaccess").

   Three FRED registers set a 24-bit address into the JIM buffer, +3 is an
   auto-incrementing data port, and a write to +4 dispatches the page-aligned
   command block it names.  The FAT/SD commands were the first user, AUN
   (Econet over UDP) the second; a future Beeb-visible service should claim
   a command range here rather than a new FRED base.

   This header is the ONE authority for command-space allocation - a new
   service's range is added below, so a collision is a merge conflict
   instead of two switch statements silently fighting over a number. */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "Pi1MHz.h"   /* JIM_ram, DISC_RAM_BASE/SIZE - see the bounds helpers below */

#define SERVICE_CMD_FAT_FIRST    0u   /* FAT/SD access - fat_service.c     */
#define SERVICE_CMD_FAT_LAST    29u
#define SERVICE_CMD_AUN_FIRST   30u   /* Econet over AUN/UDP - AUN/        */
#define SERVICE_CMD_AUN_LAST    44u
#define SERVICE_CMD_NET_FIRST   45u   /* IP sockets / N: device - net_service.c */
#define SERVICE_CMD_NET_LAST    79u   /* sockets 45-56, IRQ 57, N: dev 60-64   */
#define SERVICE_CMD_WIFI_FIRST 80u /* ElkWiFi compatibility service        */
/* The UEF cluster is now in: 86 (guard image) sits inside the range and 93
   (UEF stream) is its top, both handled by uef_service.c. */
#define SERVICE_CMD_WIFI_LAST  93u
#define SERVICE_CMD_SECURE_FIRST  94u /* RNG and managed SSH - secure_service.c */
#define SERVICE_CMD_SECURE_LAST  113u
#define SERVICE_CMD_FUJI_FIRST  114u  /* FujiNet device for fn-rom - fujibus_service.c */
#define SERVICE_CMD_FUJI_LAST   119u  /* 114 = FujiBus exchange; the rest reserved */
#define SERVICE_CMD_SETTINGS_FIRST 120u /* helper 1: status page, cfg editor - settings_helper.c */
#define SERVICE_CMD_SETTINGS_LAST  121u /* 120 = start, 121 = a key */
/* 122..255 unallocated */

/* ---- fixed regions of the services area ----------------------------------
   Offsets from DISC_RAM_BASE that a module uses at a fixed place, so the next one can see
   what's taken.  Add yours.
     &800000-&BFFFFF  shared memory (ramprobe.h, RP_SHARED): the program area's first 4 MB
                      (docs/advanced.md), which the probe also serves over HTTP, /bbc/shared
     &E00000-&E100FF  the RAM probe's report (&100) and peek/poke data (64 KB), ramprobe.c:
                      only once its install line has been typed on the BBC
     &DA0000-&DA0FFF  helper 1's text for the Beeb to print, settings_helper.c (the program
                      area, beside the SD explorer's &D00000-&D9xxxx)
*/
#define SERVICES_SHARED_FIRST   0x800000u
#define SERVICES_SHARED_LAST    0xBFFFFFu
#define SERVICES_RAMPROBE_FIRST 0xE00000u
#define SERVICES_RAMPROBE_LAST  0xE100FFu
#define SERVICES_SETTINGS_TEXT  0xDA0000u
#define SERVICES_SETTINGS_SIZE  0x1000u

/* ---- untrusted-input bounds checks -------------------------------------
   Every service takes an offset and a length from the Beeb, so this is one
   predicate with one definition rather than the five near-copies these
   replaced (fat_service, net_service, AUN, and open-coded in wifi_service).
   Five copies meant the next hardening fix had to be made five times, and
   they had already drifted apart.

   secure_service_core.c deliberately keeps its own: it is parameterised on
   a caller-supplied (jim, jim_size) so it can be exercised on the host, and
   folding it in here would tie it to the globals.

   A zero-length buffer at exactly the end is accepted, matching the form the
   FAT, net and AUN services all used. */
static inline bool service_buffer_ok(uint32_t offset, uint32_t length)
{
   if (offset > DISC_RAM_SIZE)
      return false;
   return length <= (DISC_RAM_SIZE - offset);
}

/* A NUL terminator exists within `cap` bytes of the absolute JIM_ram offset
   `start`, and before the end of the disc RAM region, so that strlen() and
   FatFs cannot run off the end of the JIM_ram allocation.  `cap` is the
   caller's own limit - DISC_MAX_PATH for the FAT service, NET_MAX_HOSTNAME
   for net - which is why it is a parameter and not baked in. */
static inline bool service_string_ok(uint32_t start, uint32_t cap)
{
   uint32_t limit = start + cap;
   if (limit > (uint32_t)(DISC_RAM_BASE + DISC_RAM_SIZE))
      limit = (uint32_t)(DISC_RAM_BASE + DISC_RAM_SIZE);
   for (uint32_t i = start; i < limit; i++)
      if (Pi1MHz->JIM_ram[i] == 0)
         return true;
   return false;
}

/* services_register() rejects an overlapping claim at run time, which is the
   backstop.  These catch the same mistake when the ranges above are edited -
   at compile time, in every build, rather than when a Beeb command silently
   reaches the wrong service. */
_Static_assert(SERVICE_CMD_FAT_FIRST     <= SERVICE_CMD_FAT_LAST,     "FAT range inverted");
_Static_assert(SERVICE_CMD_AUN_FIRST     <= SERVICE_CMD_AUN_LAST,     "AUN range inverted");
_Static_assert(SERVICE_CMD_NET_FIRST     <= SERVICE_CMD_NET_LAST,     "net range inverted");
_Static_assert(SERVICE_CMD_WIFI_FIRST <= SERVICE_CMD_WIFI_LAST, "ElkWiFi range inverted");
_Static_assert(SERVICE_CMD_SECURE_FIRST  <= SERVICE_CMD_SECURE_LAST,  "secure range inverted");
_Static_assert(SERVICE_CMD_FAT_LAST     < SERVICE_CMD_AUN_FIRST,     "FAT overlaps AUN");
_Static_assert(SERVICE_CMD_AUN_LAST     < SERVICE_CMD_NET_FIRST,     "AUN overlaps net");
_Static_assert(SERVICE_CMD_NET_LAST     < SERVICE_CMD_WIFI_FIRST, "net overlaps ElkWiFi");
_Static_assert(SERVICE_CMD_WIFI_LAST < SERVICE_CMD_SECURE_FIRST,  "ElkWiFi overlaps secure");
_Static_assert(SERVICE_CMD_FUJI_FIRST   <= SERVICE_CMD_FUJI_LAST,    "FujiNet range inverted");
_Static_assert(SERVICE_CMD_SECURE_LAST  < SERVICE_CMD_FUJI_FIRST,    "secure overlaps FujiNet");
_Static_assert(SERVICE_CMD_SETTINGS_FIRST <= SERVICE_CMD_SETTINGS_LAST, "settings range inverted");
_Static_assert(SERVICE_CMD_FUJI_LAST    < SERVICE_CMD_SETTINGS_FIRST, "FujiNet overlaps settings");

/* What a Beeb sees when a service is not there.  Three states, deliberately
   distinguishable, because a ROM has to tell them apart:

     - Range never claimed - the service is absent from the build, or tested
       its config key BEFORE services_register() and returned.  The dispatcher
       echoes the command byte back untouched, which a ROM reads as "this Pi
       has no such service".  The ElkWiFi ROM depends on exactly that.
     - Range claimed, service disabled at run time - it registered and then
       refuses, returning its own error code (net_service answers
       NET_ERR_DISABLED).  A Beeb can then distinguish "present but switched
       off" from "not present at all".
     - Range claimed and live - the handler's own result byte.

   So where a service tests its config key is an ABI decision, not a style
   one: before the claim to disappear, after it to refuse.  Disappearing also
   costs no poll slot, which is why a service with per-boot setup work (a
   profile read, a socket table) prefers it. */

/* JIM offset of the command block a write of `page` (&F0-&FF) to the
   command register names: the top 64 KB of the service RAM, so &F0 is
   DISC_RAM_BASE + 0xFFF000 and &FF is DISC_RAM_BASE + 0xFFFF00.  The
   dispatcher passes this to every handler as command_pointer. */
#define SERVICE_CMD_BLOCK(page) \
   (DISC_RAM_BASE | 0xFF0000u | ((uint32_t)(page) << 8))

/* Handler for one service's command range.  FIQ context: called from the
   FRED write callback, so anything slow must be queued for the main loop
   (the AUN service is the pattern).  command_pointer is the absolute JIM
   offset of the page-aligned command block; addr is the FRED register the
   result is written back to (via Pi1MHz_MemoryWrite); data is the raw
   command-register value (the FAT service uses its low nibble as the
   file-handle index). */
typedef void (*service_command_fn)(uint32_t command_pointer, uint32_t addr,
                                   uint8_t data);

/* Claim [first, last] (inclusive).  Returns false when the range overlaps
   one already claimed or the table is full.  Commands nobody claims are
   ignored, exactly as unknown command numbers always were. */
bool services_register(uint8_t first, uint8_t last, service_command_fn handler);

/* Services-port IRQ support.  The port owns its IRQ status register at
   base+5 (so it tracks a relocated Services_addr instead of a hard-coded
   address) and the shared nIRQ line.  A service publishes a status byte and
   raises/clears its nIRQ contribution in one call, keyed by the nIRQ source
   id it was handed at init (the emulator-table `instance`).  status 0
   publishes 0 and clears the source.

   The single status byte currently carries AUN's AUNFS-ROM layout; a second
   service that needs nIRQ but must not disturb that byte should read its own
   state through its command (the FujiNet PROCEED-then-STATUS model) and this
   API can grow a line-only variant when that lands. */
void services_irq(uint8_t source, uint8_t status);

/* Line-only nIRQ: raise/lower this service's contribution to the shared
   nIRQ line WITHOUT touching the base+5 status byte (that byte is AUN's
   AUNFS-ROM ABI).  A service that signals events this way exposes the detail
   through its own status command (the FujiNet PROCEED-then-STATUS model)
   rather than a shared status register.  This is the path new services (the
   IP/net service) use; AUN keeps services_irq(). */
void services_irq_set(uint8_t source, bool asserted);

void services_emulator_init(uint8_t instance, uint8_t address);

/* The FAT/SD service (commands 0-18 and 20 today; the range reserves up to 29). */
void fat_service_init(void);

/* True while the Beeb holds host_path open through the FAT service, or
   host_path is a directory containing such a file.  Advisory (fails open
   for unrecordable paths) - the webserver's counterpart to
   filesystemHostPathBusy() for the SCSI LUN images. */
bool fat_service_file_in_use(const char *host_path);

/* The files wildcard opens (mode bit 0x40) of n patterns in one directory
   would open, found in one pass of it: the name pats[i] chooses goes to
   leaf + i * size, cut to fit, "" for none (or a directory that cannot be
   read).  dir is a Beeb name ending '/'; n is 6 at most.  Main loop only:
   it reads the directory. */
void fat_service_wild_leaves(const char *dir, const char *const *pats, unsigned int n,
                             char *leaf, size_t size);

/* True if the Beeb has host_path in use by any route: a started SCSI LUN
   image (filesystemHostPathBusy) or a file open through the FAT service
   (fat_service_file_in_use).  Host-side writers ask this, not the halves. */
bool beeb_path_busy(const char *host_path);
/* The same but for the hard disc's LUN interlock: for a writer holding a LUN's host lock
   itself, which asks the LUN its own questions (revoked, started). */
bool beeb_path_busy_besides_lun(const char *host_path);

#endif
