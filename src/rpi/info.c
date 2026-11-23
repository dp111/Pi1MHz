#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include "info.h"
#include "../Pi1MHz.h"   /* Pi1MHz_now_us - the poll loop's clock read */
#include "rpi.h"

NOINIT_SECTION static char cmdline[PROP_SIZE];

NOINIT_SECTION static char info_string[PROP_SIZE];

static void print_tag_value(const char *name, const rpi_mailbox_property_t *buf, int hex) {
   LOG_INFO("%20s : ", name);
   if (buf == NULL) {
      LOG_INFO("*** failed ***");
   } else {
      for (uint32_t i = 0;  i < (buf->byte_length + 3) >> 2; i++) {
         if (hex) {
            LOG_INFO("%08"PRIx32, buf->data.buffer_32[i]);
         } else {
            LOG_INFO("%8"PRIu32, buf->data.buffer_32[i]);
         }
      }
   }
   LOG_INFO("\n");
}

/* 0 while unknown.  Kept once the VideoCore has answered - it never changes -
   so a later caller cannot lose it to a busy VC; a failed query is asked
   again next time.  board_revision_prime() asks with the full bound from
   boot context; anything later (board_usb_behind_hub from the USB poll
   callback, the help-screen line) only with the query bound. */
static uint32_t revision;

static uint32_t ask_revision(rpi_mailbox_property_t *(*get)(rpi_mailbox_tag_t, uint32_t)) {
   if (revision == 0u) {
      const rpi_mailbox_property_t *buf = get(TAG_GET_BOARD_REVISION, 0);
      if (buf)
         revision = buf->data.buffer_32[0];
   }
   return revision;
}

static uint32_t get_revision(void) {
   return ask_revision(RPI_PropertyGetWord);
}

/* Boot context only, before anything polls for the revision: one full-bound
   attempt per session, so a VC that failed it is not waited on again at
   every BREAK re-init. */
void board_revision_prime(void) {
   static bool primed;
   if (primed)
      return;
   primed = true;
   (void)ask_revision(RPI_PropertyGetWordLong);
}

/* Is the SoC's USB port behind an on-board hub, so it can only ever be a
   host?  True for the Pi 1/2/3 Model B family, from the revision code.  An
   unknown revision (the query failed) is NOT behind a hub: that leaves the
   choice to usb_mode in the config, where "host" still reaches a B's hub -
   whereas guessing "hub" would force a Zero, A+ or CM into host mode, with
   no MTP and no kernel.now, and no config setting could undo it.  A mailbox
   call (query bound) until the revision is known, so main loop only. */
bool board_usb_behind_hub(void) {
   uint32_t rev = get_revision() & 0xFFFFFFu;
   if (rev == 0u)
      return false;
   if (rev & (1u << 23)) {            /* new style: bits 4-11 are the type */
      switch ((rev >> 4) & 0xFFu) {
      case 0x01u: case 0x03u:         /* B, B+ */
      case 0x04u:                     /* 2B */
      case 0x08u: case 0x0Du:         /* 3B, 3B+ */
         return true;
      default:
         return false;
      }
   }
   switch (rev & 0xFFFFu) {           /* old style: every Pi 1 but these is a B */
   case 0x07u: case 0x08u: case 0x09u: case 0x12u: case 0x15u:   /* A, A+ */
   case 0x11u: case 0x14u:                                       /* CM1 */
      return false;
   default:
      return true;
   }
}

/* The Pi 3 Model B, B+ and A+ (new-style types 0x08, 0x0D, 0x0E): the
   3.5 mm jack's PWM0/PWM1 are on GPIO 40/41, ALT0 (their device trees: 3B
   and 3B+ audio_pins <40 41> function 4, 3A+ pwm0_gpio40/pwm1_gpio41; the
   3A+ is untested on hardware).  Unknown revision = no: the pins are left
   alone. */
bool board_jack_on_gpio40_41(void) {
   uint32_t rev = get_revision() & 0xFFFFFFu;
   if (!(rev & (1u << 23)))
      return false;
   switch ((rev >> 4) & 0xFFu) {
   case 0x08u: case 0x0Du: case 0x0Eu:   /* 3B, 3B+, 3A+ */
      return true;
   default:
      return false;
   }
}

/* The Pi 3 Model B+ (new-style type 0x0D), whose LAN7515 usb_ether.c drives.
   The older Model Bs' LAN951x is a different chip: not yet. */
bool board_wired_ethernet(void) {
   uint32_t rev = get_revision() & 0xFFFFFFu;
   return (rev & (1u << 23)) != 0u && ((rev >> 4) & 0xFFu) == 0x0Du;
}

uint32_t get_clock_rate(uint32_t clk_id) {
   rpi_mailbox_property_t *buf;
   buf = RPI_PropertyGetWord(TAG_GET_CLOCK_RATE, clk_id);
   if (buf) {
      return buf->data.buffer_32[1];
   } else {
      return 0;
   }
}

/* The VideoCore mailbox has ONE static property buffer and no locking, so it
   is MAIN-LOOP ONLY: a FIQ caller would overwrite a request the main loop had
   already posted and was spinning for, and the main loop would then parse the
   wrong reply - the "framebuffer allocated at address 0" class of fault.
   helpers.c builds the help screen in FIQ (a Beeb write to FRED), so what it
   needs is cached here and refreshed from the poll loop instead. */
static volatile uint32_t temp_milli_cached;

/* Millidegrees, exactly as the VideoCore reports them.  FIQ-safe: this only
   reads the cache. Callers that want a couple of decimal places should use
   this rather than get_temp(), which returns a float - FIQ.s saves no VFP
   state, so a float there corrupts whatever it interrupted. */
uint32_t get_temp_millidegrees(void) {
   return temp_milli_cached;
}

/* Main loop only. Refreshes the temperature at most once a second and primes
   the info string, so neither costs a mailbox exchange from FIQ.
   Uses Pi1MHz_now_us - the poll loop's one clock read per pass, published
   for exactly this: deadlines measured in milliseconds or longer have no
   business paying 47 cycles for a timer read of their own. Declining costs
   a compare. */
bool info_refresh_cached(void) {
   static uint32_t last_us;
   static bool primed;
   uint32_t now = Pi1MHz_now_us;

   if (primed && (now - last_us) < 1000000u)
      return true;
   /* A posted request is still out (usb_init's USB power-on takes the
      VideoCore about half a second from cold): asking now would wait for
      its reply.  Not this pass. */
   if (!RPI_PropertyReplyWaiting())
      return primed;
   last_us = now;
   primed = true;

   rpi_mailbox_property_t *buf = RPI_PropertyGetWord(TAG_GET_TEMPERATURE, 0);
   temp_milli_cached = (buf != NULL) ? buf->data.buffer_32[1] : 0u;

   /* Self-caching, but its FIRST call does three mailbox exchanges
      (revision + two clock rates) - and helpers.c is its only caller, in
      FIQ. Priming it here means FIQ never reaches that path. */
   (void)get_info_string();
   return true;
}

float get_temp(void) {
   uint32_t milli = get_temp_millidegrees();

   return ((float)milli) / 1E3F;
}

static float get_voltage(uint32_t component_id) {
   rpi_mailbox_property_t *buf;
   buf = RPI_PropertyGetWord(TAG_GET_VOLTAGE, component_id);
   if (buf) {
      return ((float) buf->data.buffer_32[1]) / 1E6F;
   } else {
      return 0.0F;
   }
}

// Model
// Speed
// Temp

uint32_t get_speed(void) {
   static uint32_t speed = 0;
   if (!speed) {
     speed = get_clock_rate(ARM_CLK_ID) / 1000000;
   }
   return speed;
}

char *get_info_string(void) {
   static uint8_t read = 0;
   if (!read) {
      /* The help screen's "Pi" line: the board's revision code, without
         the flag bits above it (warranty, OTP, overvoltage), and the ARM
         clock. */
      sprintf(info_string, "%"PRIx32" %"PRIu32"MHz",
         get_revision() & 0xFFFFFFu,
         get_clock_rate(ARM_CLK_ID) / 1000000);
      read = 1;
   }
   return info_string;
}

static char *get_cmdline(void) {
   static uint8_t read = 0;
   if (!read) {
      rpi_mailbox_property_t const *buf = RPI_PropertyGetBuffer( TAG_GET_COMMAND_LINE );
      if (buf) {
         size_t n = buf->byte_length;
         if (n >= sizeof(cmdline)) n = sizeof(cmdline) - 1;
         memcpy(cmdline, buf->data.buffer_8, n);
         cmdline[n] = 0;
         read = 1;          /* only a real answer is kept */
      } else {
         cmdline[0] = 0;    /* asked again next time */
      }
   }
   return cmdline;
}

extern char * strcasestr(const char *, const char *);

// cmdline.txt is now used only for the boot-essential keys that must be read
// before the SD card / Pi1MHz.cfg are available (disk_led_gpio, baud_rate).
// Everything else reads from the Pi1MHz.cfg store via config_get().
char *get_cmdline_prop(const char *prop) {
NOINIT_SECTION static char ret[PROP_SIZE];
   char *retptr = ret;
   char *cmdptr = get_cmdline();

   cmdptr = strcasestr(cmdptr, prop);
   if (cmdptr != 0) {
      size_t proplen = strlen(prop);
      // check for an equals in the expected place
      if (*(cmdptr + proplen) == '=') {
            // skip the equals
            cmdptr += proplen + 1;
            // copy the property value to the return buffer
            while (*cmdptr != ' ' && *cmdptr != '\0' && retptr < ret + sizeof(ret) - 1) {
               *retptr++ = *cmdptr++;
            }
            *retptr = '\0';
            return ret;
         }
   }
   return NULL;
}

static clock_info_t * get_clock_rates(uint32_t clk_id) {
NOINIT_SECTION static clock_info_t result;
   uint32_t *rp = (uint32_t *) &result;
   rpi_mailbox_tag_t tags[] = {
      TAG_GET_CLOCK_RATE,
      TAG_GET_MIN_CLOCK_RATE,
      TAG_GET_MAX_CLOCK_RATE
   };
   size_t n = sizeof(tags) / sizeof(rpi_mailbox_tag_t);

   rpi_mailbox_property_t *buf;
   for (size_t i = 0; i < n; i++) {
      buf = RPI_PropertyGetWord(tags[i],clk_id);
      *rp++ = buf ? buf->data.buffer_32[1] : 0;
   }
   return &result;
}

/* Fetch the Foundation-style board MAC via mailbox tag 0x10003.
   The VC4 firmware computes this from the SoC's board-serial OTP
   fuses during boot, so the result is stable across reboots and
   matches what Pi-OS would use on the same hardware.  The chip's
   own OTP MAC (a Cypress-OUI address) is unrelated and is what
   you would get back from cur_etheraddr if no NVRAM macaddr= line
   were patched in. */
bool rpi_get_board_mac(uint8_t mac[6])
{
   const rpi_mailbox_property_t *buf;

   if (mac == NULL)
      return false;

   buf = RPI_PropertyGetBuffer(TAG_GET_BOARD_MAC_ADDRESS);
   if (buf == NULL || buf->byte_length < 6u)
      return false;

   memcpy(mac, buf->data.buffer_8, 6u);
   return true;
}

uint32_t mem_info(int size)
{
   rpi_mailbox_property_t *buf;
   buf = RPI_PropertyGetWordLong(TAG_GET_ARM_MEMORY, 0);   /* boot only: page table, heap */
   if (buf)
      return buf->data.buffer_32[size];
   return 0;
}

void dump_useful_info(void) {
   rpi_mailbox_tag_t tags[] = {
      TAG_GET_FIRMWARE_VERSION,
      TAG_GET_BOARD_MODEL,
      TAG_GET_BOARD_REVISION,
      TAG_GET_BOARD_MAC_ADDRESS,
      TAG_GET_BOARD_SERIAL,
      TAG_GET_ARM_MEMORY,
      TAG_GET_VC_MEMORY
      //, TAG_GET_DMA_CHANNELS
      //, TAG_GET_CLOCKS
      //, TAG_GET_COMMAND_LINE
   };

   const char *tagnames[] = {
      "FIRMWARE_VERSION",
      "BOARD_MODEL",
      "BOARD_REVISION",
      "BOARD_MAC_ADDRESS",
      "BOARD_SERIAL",
      "ARM_MEMORY",
      "VC_MEMORY"
      //, "DMA_CHANNEL"
      //, "CLOCKS"
      //, "COMMAND_LINE"
   };

  const char *clock_names[] = {
      "RESERVED",
      "EMMC",
      "UART",
      "ARM",
      "CORE",
      "V3D",
      "H264",
      "ISP",
      "SDRAM",
      "PIXEL",
      "PWM"
   };

   size_t n = sizeof(tags) / sizeof(rpi_mailbox_tag_t);

   for (size_t i = 0; i < n; i++) {
      const rpi_mailbox_property_t *buf = RPI_PropertyGetWord(tags[i], 0);
      print_tag_value(tagnames[i], buf, 1);
   }

   for (uint32_t i = MIN_CLK_ID; i <= MAX_CLK_ID; i++) {
      const clock_info_t *clk_info = get_clock_rates(i);
      LOG_INFO("%15s_FREQ : %10.3f MHz %10.3f MHz %10.3f MHz\n",
             clock_names[i],
             (double) (clk_info->rate)  / 1.0e6,
             (double) (clk_info->min_rate)  / 1.0e6,
             (double) (clk_info->max_rate)  / 1.0e6
         );
   }

   LOG_INFO("           CORE TEMP : %6.2f °C\n", (double)get_temp());
   LOG_INFO("        CORE VOLTAGE : %6.2f V\n", (double)get_voltage(COMPONENT_CORE));
   LOG_INFO("     SDRAM_C VOLTAGE : %6.2f V\n", (double)get_voltage(COMPONENT_SDRAM_C));
   LOG_INFO("     SDRAM_P VOLTAGE : %6.2f V\n", (double)get_voltage(COMPONENT_SDRAM_P));
   LOG_INFO("     SDRAM_I VOLTAGE : %6.2f V\n", (double)get_voltage(COMPONENT_SDRAM_I));

   LOG_INFO("            CMD_LINE : %s\n", get_cmdline());

}
