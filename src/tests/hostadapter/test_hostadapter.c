/* test_hostadapter.c - the host adapter's block transfer (harddisc_emulator.c)
   against a Beeb played by a thread.  See run_tests.sh. */
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "Pi1MHz.h"
#include "config.h"
#include "harddisc_emulator.h"
#include "rpi/asm-helpers.h"
#include "rpi/audio.h"
#include "rpi/systimer.h"
#include "rpi/rpi.h"
#include "BeebSCSI/hostadapter.h"
#include "BeebSCSI/filesystem.h"
#include "BeebSCSI/scsi.h"

/* ---- platform stubs ------------------------------------------------- */

static Pi1MHz_t pi1mhz_obj;
Pi1MHz_t * const Pi1MHz = &pi1mhz_obj;
uint8_t fx_register[256];
uint8_t scsiHostID;

/* IRQ+FIQ mask = one recursive lock; the Beeb thread holds it to run a
   callback, so a callback and a masked section never interleave. */
static pthread_mutex_t mask;
unsigned int _disable_interrupts_cspr(void) { pthread_mutex_lock(&mask); return 0; }
void _restore_cpsr(unsigned int cpsr) { (void)cpsr; pthread_mutex_unlock(&mask); }

static callback_func_ptr cb[2][PAGE_SIZE];       /* [0] write FRED, [1] read FRED */
void Pi1MHz_Register_Memory(unsigned int access, unsigned int addr, callback_func_ptr f)
{
   cb[access == READ_FRED ? 1 : 0][addr & 0xFFu] = f;
}
static volatile uint8_t bus[PAGE_SIZE];          /* what the Beeb reads in FRED */
void Pi1MHz_MemoryWrite(uint32_t addr, uint8_t data) { bus[addr & 0xFFu] = data; Pi1MHz->Memory[addr] = data; }
void Pi1MHz_MemoryWrite_FIQ(uint32_t addr, uint8_t data) { Pi1MHz_MemoryWrite(addr, data); }
void Pi1MHz_nIRQ_ASSERT(uint8_t src) { (void)src; }
void Pi1MHz_nIRQ_CLEAR(uint8_t src) { (void)src; }
void Pi1MHz_Register_Poll(func_ptr f, const char *name) { (void)f; (void)name; }
static atomic_bool rst_active;
bool Pi1MHz_is_rst_active(void) { return atomic_load(&rst_active); }
_Noreturn void reboot_now(void) { abort(); }
uint32_t RPI_GetSystemTime(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return (uint32_t)(t.tv_sec * 1000000u + (uint32_t)(t.tv_nsec / 1000));
}
void RPI_WaitMicroSeconds(uint32_t us)
{
   uint32_t t0 = RPI_GetSystemTime();
   while (RPI_GetSystemTime() - t0 < us) { }
}
void audio_pump(void) { }
void audio_pump_until(volatile const bool *abort) { (void)abort; }
const char *config_get(const char *key) { (void)key; return NULL; }
uint32_t config_get_uint(const char *key, uint32_t max, uint32_t dflt) { (void)key; (void)max; return dflt; }
bool filesystemChooseStorage(filesystem_storage_t s) { (void)s; return true; }
bool filesystemEject(void) { return true; }
bool filesystemEjected(void) { return false; }
uint8_t filesystemGetLunDirectory(void) { return 0; }
uint8_t filesystemGetLunDirectoryVFS(void) { return 0; }
void filesystemInitialise(uint8_t j) { (void)j; }
void filesystemInitialiseVFS(uint8_t j) { (void)j; }
bool filesystemInsert(void) { return true; }
void filesystemReset(void) { }
void filesystemStopDirectoryLuns(uint8_t l) { (void)l; }
bool filesystemStorageOnSmb(void) { return false; }
const char *filesystemStorageRoot(void) { return ""; }
void scsiInitialise(void) { }
void scsiJukeboxSwap(uint8_t lun) { (void)lun; }
void scsiProcessEmulation(void) { }
void scsiReset(uint8_t id) { (void)id; }
bool scsiSetControllerName(const char *n) { (void)n; return true; }
bool scsiSetGeometryName(const char *n) { (void)n; return true; }

/* ---- the Beeb ------------------------------------------------------- */

#define HD 0x40u
#define REQ 0x20u

static bool req(void) { return (bus[HD + 1u] & REQ) != 0; }
static uint8_t beeb_read(void)
{
   pthread_mutex_lock(&mask);
   uint8_t v = bus[HD];
   cb[1][HD](0);                     /* FRED read: the FIQ callback */
   pthread_mutex_unlock(&mask);
   return v;
}
static void beeb_write(unsigned int a, uint8_t v)
{
   pthread_mutex_lock(&mask);
   bus[a] = v;
   cb[0][a](v);                      /* GET_DATA(gpio) = the data byte */
   pthread_mutex_unlock(&mask);
}

typedef struct {
   bool write;            /* data-out (the Beeb writes) */
   unsigned blind;        /* bytes moved without looking at REQ, after one wait */
   unsigned paced;        /* then bytes moved one REQ wait each */
   unsigned pace_us;      /* pause between paced bytes */
   int stop_after;        /* -1, or stop the block here and... */
   int then;              /* 0 nothing, 1 SEL, 2 nRST */
   uint8_t got[2048];     /* data-in: what the Beeb read */
   const uint8_t *give;   /* data-out: what the Beeb writes */
   atomic_bool done;      /* the main side returned: stop servicing */
} beeb_t;

static void *beeb_thread(void *arg)
{
   beeb_t *b = arg;
   unsigned n = 0;
   while (!req())
      if (atomic_load(&b->done))
         return NULL;
   for (unsigned i = 0; i < b->blind + b->paced; i++, n++) {
      if (b->stop_after >= 0 && n == (unsigned)b->stop_after) {
         if (b->then == 1)
            beeb_write(HD + 2u, 0x01);           /* select: the host restarted */
         else if (b->then == 2) {
            atomic_store(&rst_active, true);     /* nRST, and its IRQ handler */
            hd_emulator_bus_reset();
         } else if (b->then == 3) {
            atomic_store(&rst_active, true);     /* an nRST glitch: over before */
            hd_emulator_bus_reset();             /* the main loop looks */
            atomic_store(&rst_active, false);
         }
         return NULL;
      }
      if (i >= b->blind) {
         while (!req())
            if (atomic_load(&b->done))
               return NULL;
         if (b->pace_us)
            usleep(b->pace_us);
      }
      if (b->write)
         beeb_write(HD, b->give[i]);
      else
         b->got[i] = beeb_read();
   }
   /* the old byte loop may still want bytes it missed: keep it moving */
   while (!atomic_load(&b->done))
      if (req()) {
         if (b->write) beeb_write(HD, 0xEE); else (void)beeb_read();
      }
   return NULL;
}

/* ---- tests ---------------------------------------------------------- */

static int fails;
#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)

static void reset_bus(bool irq_mode)
{
   atomic_store(&rst_active, false);
   hostadapterWriteResetFlag(false);
   hostadapterWriteBusyFlag(true);    /* BSY clears a latched SEL, as the engine's next command does */
   hostadapterWriteBusyFlag(false);
   beeb_write(HD + 3u, irq_mode ? 1u : 0u);   /* the adapter IRQ: on = the main-loop byte loop */
}

static uint32_t run(beeb_t *b, uint8_t *buf, uint32_t len)
{
   pthread_t t;
   atomic_store(&b->done, false);
   pthread_create(&t, NULL, beeb_thread, b);
   uint32_t n = b->write ? hostadapterPerformWriteDMALen(buf, len)
                         : hostadapterPerformReadDMALen(buf, len);
   atomic_store(&b->done, true);
   pthread_join(t, NULL);
   return n;
}

static unsigned mismatches(const uint8_t *a, const uint8_t *b, unsigned n)
{
   unsigned m = 0;
   for (unsigned i = 0; i < n; i++)
      m += a[i] != b[i];
   return m;
}

int main(void)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   pthread_mutexattr_t ma;
   pthread_mutexattr_init(&ma);
   pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
   pthread_mutex_init(&mask, &ma);
   harddisc_emulator_init(1, HD);

   static uint8_t pat[2048];
   for (unsigned i = 0; i < sizeof pat; i++)
      pat[i] = (uint8_t)(i * 7u + 3u + (i >> 8));
   static beeb_t b;
   static uint8_t buf[2048];

   /* 1. data-in, ADFS's sector loop: one REQ wait, 256 blind reads */
   reset_bus(false);
   memset(&b, 0, sizeof b); b.blind = 256; b.stop_after = -1;
   uint32_t n = run(&b, pat, 256);
   CHECK(n == 256 && mismatches(b.got, pat, 256) == 0 && !req(),
         "data-in, 256 blind reads: %u moved, %u wrong, REQ %s", n, mismatches(b.got, pat, 256), req() ? "up" : "down");

   /* 2. data-out, ADFS's write loop: one REQ wait, 256 blind writes */
   reset_bus(false);
   memset(&b, 0, sizeof b); b.write = true; b.give = pat; b.blind = 256; b.stop_after = -1;
   memset(buf, 0, sizeof buf);
   n = run(&b, buf, 256);
   CHECK(n == 256 && mismatches(buf, pat, 256) == 0 && !req(),
         "data-out, 256 blind writes: %u moved, %u wrong", n, mismatches(buf, pat, 256));

   /* 3. a 2048-byte block, as a 2 KB-sector LUN moves */
   reset_bus(false);
   memset(&b, 0, sizeof b); b.blind = 2048; b.stop_after = -1;
   n = run(&b, pat, 2048);
   CHECK(n == 2048 && mismatches(b.got, pat, 2048) == 0, "data-in, 2048 blind reads: %u moved, %u wrong", n, mismatches(b.got, pat, 2048));

   /* 4. a slow host waiting for REQ on every byte (the VFS ROM, ~60 us) */
   reset_bus(false);
   memset(&b, 0, sizeof b); b.paced = 64; b.pace_us = 60; b.stop_after = -1;
   n = run(&b, pat, 64);
   CHECK(n == 64 && mismatches(b.got, pat, 64) == 0, "data-in, REQ per byte at 60 us: %u moved", n);
   reset_bus(false);
   memset(&b, 0, sizeof b); b.write = true; b.give = pat; b.paced = 64; b.pace_us = 60; b.stop_after = -1;
   memset(buf, 0, sizeof buf);
   n = run(&b, buf, 64);
   CHECK(n == 64 && mismatches(buf, pat, 64) == 0, "data-out, REQ per byte at 60 us: %u moved", n);

   /* 5. one byte */
   reset_bus(false);
   memset(&b, 0, sizeof b); b.blind = 1; b.stop_after = -1;
   n = run(&b, pat, 1);
   CHECK(n == 1 && b.got[0] == pat[0] && !req(), "data-in, one byte: %u moved", n);

   /* 6. the host stops after 100: the transfer gives up on the timeout */
   reset_bus(false);
   memset(&b, 0, sizeof b); b.blind = 256; b.stop_after = 100; b.then = 0;
   uint32_t t0 = RPI_GetSystemTime();
   n = run(&b, pat, 256);
   uint32_t ms = (RPI_GetSystemTime() - t0) / 1000u;
   CHECK(n == 100 && !hostadapterReadResetFlag() && !req() && ms >= 90 && ms < 1000,
         "host stops at 100: %u moved after %u ms, restarted %d, REQ %s", n, ms, hostadapterReadResetFlag(), req() ? "up" : "down");

   /* 7. a selection mid-block: the host restarted */
   reset_bus(false);
   memset(&b, 0, sizeof b); b.blind = 256; b.stop_after = 50; b.then = 1;
   t0 = RPI_GetSystemTime();
   n = run(&b, pat, 256);
   ms = (RPI_GetSystemTime() - t0) / 1000u;
   CHECK(n == 50 && hostadapterReadResetFlag() && ms < 50, "SEL at 50: %u moved in %u ms, restarted %d", n, ms, hostadapterReadResetFlag());

   /* 8. nRST mid-block (bus_reset from its IRQ, nRST held) */
   reset_bus(false);
   memset(&b, 0, sizeof b); b.write = true; b.give = pat; b.blind = 256; b.stop_after = 30; b.then = 2;
   n = run(&b, buf, 256);
   CHECK(n == 30 && hostadapterReadResetFlag(), "nRST at 30 (data-out): %u moved, restarted %d", n, hostadapterReadResetFlag());
   /* and a block after it is clean: nothing armed is left over */
   reset_bus(false);
   memset(&b, 0, sizeof b); b.blind = 256; b.stop_after = -1;
   n = run(&b, pat, 256);
   CHECK(n == 256 && mismatches(b.got, pat, 256) == 0, "the next block after nRST: %u moved, %u wrong", n, mismatches(b.got, pat, 256));

   /* 8b. an nRST glitch, over before the main loop looks: the block still
      ends at once and counts as a restart (not a 100 ms timeout) */
   reset_bus(false);
   memset(&b, 0, sizeof b); b.blind = 256; b.stop_after = 40; b.then = 3;
   t0 = RPI_GetSystemTime();
   n = run(&b, pat, 256);
   ms = (RPI_GetSystemTime() - t0) / 1000u;
   CHECK(n == 40 && hostadapterReadResetFlag() && ms < 50,
         "nRST glitch at 40: %u moved in %u ms, restarted %d", n, ms, hostadapterReadResetFlag());

   /* 9. a stray read after the block is done changes nothing */
   (void)beeb_read();
   CHECK(!req(), "a stray data read after the block: REQ stays down");

   /* Control: the same blind host against the main-loop byte loop (taken
      when the adapter IRQ is on).  The main loop is not there between the
      bytes, so blind reads see stale bytes and blind writes are lost - the
      failure the FIQ transfer removes.  Expected to show mismatches. */
   reset_bus(true);
   memset(&b, 0, sizeof b); b.blind = 256; b.stop_after = -1;
   n = run(&b, pat, 256);
   unsigned bad_in = mismatches(b.got, pat, 256);
   reset_bus(true);
   memset(&b, 0, sizeof b); b.write = true; b.give = pat; b.blind = 256; b.stop_after = -1;
   memset(buf, 0, sizeof buf);
   (void)run(&b, buf, 256);
   unsigned bad_out = mismatches(buf, pat, 256);
   /* The control must show the hazard, or this harness cannot tell the
      two paths apart and the passes above prove nothing.  It is the
      fallback path in this tree, with a host at native speed: it shows
      the logic of the hazard, not the Pi's timing (that is the bench's). */
   CHECK(bad_in > 0 && bad_out > 0,
         "CONTROL main-loop byte loop, blind host: data-in %u of 256 wrong, data-out %u of 256 wrong",
         bad_in, bad_out);
   reset_bus(false);

   printf("%d failed\n", fails);
   return fails != 0;
}
