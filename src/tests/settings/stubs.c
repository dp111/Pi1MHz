/* stubs.c - the rest of the firmware, as far as settings_helper.c sees it,
 * for the host tests: a JIM buffer and a services port, a card holding one
 * file (Pi1MHz.cfg), the running config store, and a network that can be
 * up or down.  sim_* is the test's side, called from test_settings.c and,
 * through ctypes, from the 6502 harness (check_page.py). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Pi1MHz.h"
#include "services.h"
#include "config.h"
#include "settings_helper.h"
#include "wifi/wifi.h"
#include "wifi/wifi_lwip.h"

/* ---- the machine ---------------------------------------------------------- */

static Pi1MHz_t pi;
Pi1MHz_t *Pi1MHz = &pi;
uint32_t Pi1MHz_now_us;
static uint8_t fred[256];
static func_ptr polls[8];
static unsigned int npolls;
static service_command_fn handler;
static uint8_t handler_first, handler_last;

void Pi1MHz_MemoryWrite(uint32_t addr, uint8_t data) { fred[addr & 0xFFu] = data; }

void Pi1MHz_Register_Poll(func_ptr f, const char *name)
{
   (void)name;
   for (unsigned int i = 0; i < npolls; i++)
      if (polls[i] == f)
         return;
   polls[npolls++] = f;
}

bool services_register(uint8_t first, uint8_t last, service_command_fn h)
{
   handler = h;
   handler_first = first;
   handler_last = last;
   return true;
}

static const char *emulators_on[] = { "Harddisc", "M5000", "Teletext", "Mouseredirect", "Serial", NULL };
bool Pi1MHz_EmulatorEnabled(const char *name, uint8_t *address)
{
   *address = 0;
   for (unsigned int i = 0; emulators_on[i]; i++)
      if (strcmp(emulators_on[i], name) == 0)
         return true;
   return false;
}

/* ---- the card: one file ---------------------------------------------------- */

static char    *card_file;       /* NULL: no Pi1MHz.cfg */
static size_t   card_len;
static unsigned card_writes;
static int      card_fail_writes;

uint32_t filesystemReadFile(const char *filename, uint8_t **address, unsigned int max_size)
{
   (void)max_size;
   if (strcmp(filename, "/Pi1MHz/Pi1MHz.cfg") != 0 || card_file == NULL)
      return 0;
   *address = malloc(card_len + 1u);
   memcpy(*address, card_file, card_len);
   (*address)[card_len] = 0;
   return (uint32_t)card_len;
}

bool filesystemWriteFileSafe(const char *filename, const uint8_t *address, uint32_t length)
{
   if (strcmp(filename, "/Pi1MHz/Pi1MHz.cfg") != 0 || card_fail_writes)
      return false;
   free(card_file);
   card_file = malloc(length + 1u);
   memcpy(card_file, address, length);
   card_file[length] = 0;
   card_len = length;
   card_writes++;
   return true;
}

bool filesystemStorageOnUsb(void) { return false; }
bool filesystemStorageOnSmb(void) { return false; }
uint8_t filesystemGetLunDirectory(void) { return 3; }
uint8_t filesystemGetLunDirectoryVFS(void) { return 0; }
void smb_client_status(char *out, size_t size) { snprintf(out, size, "-"); }

/* ---- the rest -------------------------------------------------------------- */

static wifi_config_t wcfg = { "HomeNet", WIFI_IP_MODE_DHCP, 80 };
static wifi_lwip_context_t lw = { true, { { 0x2A00A8C0u } } };   /* 192.168.0.42 */
static bool link_up = true;
const wifi_config_t *wifi_get_config(void) { return &wcfg; }
wifi_state_t wifi_get_state(void) { return WIFI_STATE_HTTP_READY; }
const char *wifi_last_error(void) { return ""; }
bool wifi_link_is_wired(void) { return false; }
const wifi_lwip_context_t *wifi_lwip_get_context(void) { return &lw; }
bool sdio_runtime_link_is_up(void) { return link_up; }
void sdio_runtime_request_rssi(void) {}
bool sdio_runtime_get_rssi(int32_t *out) { *out = -52; return true; }
bool usb_ether_link_up(void) { return false; }
char *get_info_string(void) { static char s[] = "902120 1000MHz"; return s; }
uint32_t get_temp_millidegrees(void) { return 47250u; }
uint64_t RPI_GetSystemTime64(void) { return 7500000000ull; }   /* 2h05m */
const char *helpers_firmware_version(void) { return "V1.42-1-gtest 241124 R"; }
bool telnetd_enabled(void) { return false; }
bool usb_is_host(void) { return true; }
void usb_mouse_status(char *buf, size_t len) { snprintf(buf, len, "none"); }
void usb_storage_status(char *buf, size_t len) { snprintf(buf, len, "none"); }

static int hd_instance = 2;
static unsigned restarts;
uint8_t harddisc_emulator_get_instance(void) { return (uint8_t)hd_instance; }
bool hd_card_restart_request(void) { restarts++; return hd_instance != 0xFF; }

/* ---- the test's side ------------------------------------------------------- */

#define CMD_PAGE 0xFFu
#define RESULT_REG 0xAAu       /* the services port's command register, &FCAA */

void sim_init(void)
{
   if (pi.JIM_ram == NULL) {
      pi.JIM_ram = calloc(DISC_RAM_SIZE, 1u);
      pi.JIM_ram_size = 1;
   }
   settings_helper_init();
}

/* The running store: what the Pi started with. */
void sim_live_cfg(const char *text)
{
   size_t n = strlen(text);
   char *buf = malloc(n + 1u);       /* the store keeps pointers into it */
   memcpy(buf, text, n + 1u);
   config_parse(buf, n);
}

void sim_card(const char *text)
{
   free(card_file);
   card_file = NULL;
   card_len = 0;
   if (text != NULL) {
      card_len = strlen(text);
      card_file = malloc(card_len + 1u);
      memcpy(card_file, text, card_len + 1u);
   }
}

const char *sim_card_text(void) { return card_file; }
unsigned sim_card_writes(void) { return card_writes; }
void sim_card_fail(int fail) { card_fail_writes = fail; }
void sim_hd(int instance) { hd_instance = instance; }
unsigned sim_restarts(void) { return restarts; }
void sim_link(int up) { link_up = up != 0; lw.address_ready = up != 0; }

void sim_poll(uint32_t advance_us)
{
   Pi1MHz_now_us += advance_us;
   for (unsigned int i = 0; i < npolls; i++)
      polls[i]();
}

/* The block the 6502 writes, then the command register write; the poll's
   answer.  Returns the result byte, with the text (to its &FF, which is
   not copied) in out; -1 if the command register stays busy. */
int sim_command(int cmd, int key, int width_less_one, char *out, int size, int *len)
{
   uint32_t cp = SERVICE_CMD_BLOCK(CMD_PAGE);
   pi.JIM_ram[cp] = (uint8_t)cmd;
   pi.JIM_ram[cp + 1u] = (uint8_t)key;
   pi.JIM_ram[cp + 2u] = (uint8_t)width_less_one;
   if (handler == NULL || cmd < handler_first || cmd > handler_last)
      return -2;
   handler(cp, RESULT_REG, CMD_PAGE);
   if ((fred[RESULT_REG] & 0x80u) == 0u)
      return -3;                      /* the FIQ half must read busy */
   sim_poll(1000u);
   if (fred[RESULT_REG] & 0x80u)
      return -1;
   const uint8_t *t = &pi.JIM_ram[DISC_RAM_BASE + SERVICES_SETTINGS_TEXT];
   int n = 0;
   while (n < (int)SERVICES_SETTINGS_SIZE && t[n] != 0xFFu) {
      if (n < size)
         out[n] = (char)t[n];
      n++;
   }
   *len = n;
   return fred[RESULT_REG];
}
