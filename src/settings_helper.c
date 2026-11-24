/* settings_helper.c - helper 1: the Pi's status page, and an editor for
 * Pi1MHz.cfg, shown on the Beeb.  See docs/dev/helper1-status-config.md.
 *
 * The Beeb is a terminal.  Its page (helper 1 in 6502code.bin) sends a key
 * through the services port and prints the text that comes back, until the
 * answer says to leave:
 *
 *    command block &FFFF00: +0 SH_CMD_START or SH_CMD_KEY, +1 the key,
 *                           +2 text window width - 1, +3 its height - 1
 *    result:  SH_GO_ON (print, read a key, send it) or SH_LEAVE (print, stop)
 *    text:    services SERVICES_SETTINGS_TEXT, ended by SH_END (&FF), so
 *             VDU 23 and VDU 31 can carry their zeros
 *
 * The FIQ only latches the command; everything happens in the poll.  The
 * keys, their types and help come from config_keys.c alone, and the file is
 * changed a line at a time by config_edit.c, so this file knows no key by
 * name except to show the status.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "Pi1MHz.h"
#include "settings_helper.h"
#include "services.h"
#include "services_latch.h"
#include "config.h"
#include "config_keys.h"
#include "config_edit.h"
#include "helpers.h"
#include "harddisc_emulator.h"
#include "telnetd.h"
#include "usb.h"
#include "usb_ether.h"
#include "usb_mouse.h"
#include "usb_storage.h"
#include "BeebSCSI/filesystem.h"
#include "smb/smb_client.h"
#include "rpi/info.h"
#include "rpi/systimer.h"
#include "wifi/wifi.h"
#include "wifi/wifi_lwip.h"
#include "wifi/sdio.h"

#define SH_CMD_START  SERVICE_CMD_SETTINGS_FIRST
#define SH_CMD_KEY    (SERVICE_CMD_SETTINGS_FIRST + 1u)
#define SH_GO_ON      0u
#define SH_LEAVE      1u
#define SH_END        0xFFu

#define SH_CFG_PATH   "/Pi1MHz/Pi1MHz.cfg"     /* as config_load reads it */
#define SH_FILE_MAX   65536u                   /* bigger is not a cfg      */

/* OSRDCH's codes, with *FX4,1 for the cursor keys */
#define SH_KEY_LEFT   0x88u
#define SH_KEY_RIGHT  0x89u
#define SH_KEY_DOWN   0x8Au
#define SH_KEY_UP     0x8Bu
#define SH_KEY_RETURN 13u
#define SH_KEY_ESCAPE 27u
#define SH_KEY_DELETE 127u
#define SH_KEY_CTRL_U 21u

/* The editor's MODE 7 screen: 25 rows of 40; nothing is written in the
   last column, so the bottom row never scrolls the screen. */
#define SH_ROWS       25u
#define SH_COLS       40u
#define SH_WIDTH      39u
#define SH_LIST_TOP   1u
#define SH_LIST_ROWS  17u
#define SH_ROW_NAME   19u
#define SH_ROW_HELP   20u
#define SH_ROW_RANGE  22u
#define SH_ROW_MSG    23u
#define SH_ROW_KEYS   24u

/* teletext colours */
#define TT_RED     "\x81"
#define TT_GREEN   "\x82"
#define TT_YELLOW  "\x83"
#define TT_BLUE    "\x84"
#define TT_CYAN    "\x86"
#define TT_WHITE   "\x87"
#define TT_NEWBG   "\x9D"

/* After R: the Beeb has this long to print the goodbye and leave the page
   (milliseconds, at most a few hundred over telnet) before the Pi goes. */
#define SH_RESTART_US 1000000u

#define SH_VALUE_MAX  160u     /* the longest value the editor takes on   */
#define SH_STAGED_MAX 32u
#define SH_OTHER_MAX  32u
#define SH_OTHER_NAME 32u
#define SH_PAGES_MAX  32u

typedef enum {
   SH_STATUS,      /* the status page, in the Beeb's own MODE */
   SH_LIST,        /* the editor: moving round the keys       */
   SH_EDIT         /* the editor: typing a value              */
} sh_state_t;

/* A change made but not saved: an item, and its new value or NULL (back to
   the default: the line is commented out). */
typedef struct {
   unsigned int item;
   bool         unset;
   char         value[SH_VALUE_MAX];
} sh_change_t;

typedef struct {
   unsigned int first, count;    /* items                              */
   const char  *title;
   unsigned int part, parts;     /* a section longer than a page       */
} sh_page_t;

static service_latch_t sh_latch;

static struct {
   sh_state_t   state;
   char        *file;            /* Pi1MHz.cfg as the editor found it, or as saved */
   size_t       file_len;
   bool         file_found;
   sh_change_t  change[SH_STAGED_MAX];
   unsigned int changes;
   char         other[SH_OTHER_MAX][SH_OTHER_NAME];   /* file keys not in the table */
   unsigned int others;
   sh_page_t    page[SH_PAGES_MAX];
   unsigned int pages;
   unsigned int pg, row;         /* where the cursor is                */
   char         edit[SH_VALUE_MAX];
   size_t       edit_len;
   char         msg[SH_COLS];
   bool         quit_armed;      /* ESC once with changes unsaved      */
   bool         saved;           /* saved since the editor opened      */
   bool         restart;         /* R: restart once the Beeb has left  */
   uint32_t     restart_us;
   char         screen[SH_ROWS][SH_COLS];   /* what the Beeb shows now */
} sh;

/* ---- the text for the Beeb ------------------------------------------------ */

static char   sh_text[SERVICES_SETTINGS_SIZE];
static size_t sh_n;

static void sh_put(char c)
{
   if (sh_n + 1u < sizeof sh_text)                /* room for SH_END */
      sh_text[sh_n++] = ((uint8_t)c == SH_END) ? '?' : c;
}

static void sh_putn(const char *s, size_t n)
{
   for (size_t i = 0; i < n; i++)
      sh_put(s[i]);
}

static void sh_puts(const char *s)
{
   sh_putn(s, strlen(s));
}

/* Text from outside (a value, an SSID): printable or '?', so no stray VDU
   code reaches the Beeb. */
static void sh_clean(char *s)
{
   for (; *s != '\0'; s++)
      if ((uint8_t)*s < 32u || (uint8_t)*s > 126u)
         *s = '?';
}

/* ---- the status page ------------------------------------------------------ */

static unsigned int sh_width;    /* the Beeb's text window */

static void sh_line(const char *label, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sh_line(const char *label, const char *fmt, ...)
{
   char line[128];
   size_t lw = sh_width >= 40u ? 9u : 8u;
   size_t n = 0;
   if (label != NULL)
      n = (size_t)snprintf(line, sizeof line, "%-*s", (int)lw, label);
   va_list ap;
   va_start(ap, fmt);
   (void)vsnprintf(line + n, sizeof line - n, fmt, ap);
   va_end(ap);
   sh_clean(line);
   size_t len = strlen(line);
   if (len > sh_width - 1u)          /* a full row would wrap and leave a blank one */
      len = sh_width - 1u;
   sh_putn(line, len);
   sh_puts("\r\n");
}

/* A label and a list of words, onto as many rows as the width needs. */
static void sh_words(const char *label, const char *const *word, size_t n)
{
   char row[128];
   size_t lw = sh_width >= 40u ? 9u : 8u, len = 0;
   for (size_t i = 0; i < n; i++) {
      size_t wl = strlen(word[i]);
      if (len != 0u && len + 1u + wl > sh_width - 1u - lw) {
         sh_line(label, "%s", row);
         label = "";
         len = 0;
      }
      len += (size_t)snprintf(row + len, sizeof row - len, "%s%s", len ? " " : "", word[i]);
   }
   sh_line(label, "%s", len ? row : "none");
}

static void sh_ip_text(const ip4_addr_t *a, char *out, size_t size)
{
   uint32_t v = ip4_addr_get_u32(a);
   snprintf(out, size, "%u.%u.%u.%u", (unsigned)(v & 0xFFu), (unsigned)((v >> 8) & 0xFFu),
            (unsigned)((v >> 16) & 0xFFu), (unsigned)(v >> 24));
}

static void sh_status_network(void)
{
   const wifi_config_t *cfg = wifi_get_config();
   const wifi_lwip_context_t *lw = wifi_lwip_get_context();
   bool wired = wifi_link_is_wired();
   bool up = wired ? usb_ether_link_up() : sdio_runtime_link_is_up();
   char ip[20];

   if (wired)
      sh_line("Network", "Ethernet, link %s", up ? "up" : "down");
   else if (cfg == NULL || cfg->ssid[0] == '\0')
      sh_line("Network", "WiFi not set up (wifi_ssid)");
   else if (up)
      sh_line("Network", "WiFi %s: connected", cfg->ssid);
   else if (wifi_get_state() == WIFI_STATE_ERROR)
      sh_line("Network", "WiFi %s: %s", cfg->ssid, wifi_last_error());
   else
      sh_line("Network", "WiFi %s: not connected", cfg->ssid);

   if (lw != NULL && lw->address_ready) {
      sh_ip_text(netif_ip4_addr(&lw->netif), ip, sizeof ip);
      sh_line("IP", "%s (%s)", ip,
              cfg != NULL && cfg->ip_mode == WIFI_IP_MODE_STATIC ? "fixed" : "DHCP");
      if (cfg != NULL && cfg->http_port != 80u)
         sh_line("Web", "http://%s:%u/", ip, (unsigned)cfg->http_port);
      else
         sh_line("Web", "http://%s/", ip);
   } else if (cfg != NULL && (wired || cfg->ssid[0] != '\0')) {
      sh_line("IP", "none yet");
   }
   if (!wired && up) {
      int32_t rssi;
      sdio_runtime_request_rssi();         /* read in the network poll: R shows it */
      if (sdio_runtime_get_rssi(&rssi))
         sh_line("Signal", "%ld dBm", (long)rssi);
   }
}

static void sh_status_devices(void)
{
   static const char *const dev[][2] = {
      { "Harddisc", "SCSI" }, { "M5000", "M5000" }, { "BeebSID", "SID" },
      { "Teletext", "Teletext" }, { "Mouseredirect", "Mouse" }, { "Serial", "Serial" },
   };
   const char *word[8];
   char telnet[24];
   size_t n = 0;
   for (size_t i = 0; i < sizeof dev / sizeof dev[0]; i++) {
      uint8_t addr;
      if (Pi1MHz_EmulatorEnabled(dev[i][0], &addr))
         word[n++] = dev[i][1];
   }
   sh_words("Devices", word, n);

   n = 0;
   if (config_get_bool("wifi_service_enable"))
      word[n++] = "WiFi-ROM";
   if (config_get_bool("net_enable"))
      word[n++] = "Net";
   if (telnetd_enabled()) {
      snprintf(telnet, sizeof telnet, "Telnet:%lu",
               (unsigned long)config_get_uint("telnetd_port", 65535u, 0u));
      word[n++] = telnet;
   }
   sh_words("Services", word, n);
}

static void sh_status(void)
{
   char tmp[96];
   uint64_t up_s = RPI_GetSystemTime64() / 1000000u;
   long temp_tenths = (long)((get_temp_millidegrees() + 50u) / 100u);
   int keys;

   sh_puts("\r\n");
   sh_line(NULL, "Pi1MHz %s", helpers_firmware_version());
   sh_line("Pi", "%s %ld.%ldC up %luh%02lum", get_info_string(), temp_tenths / 10,
           temp_tenths % 10, (unsigned long)(up_s / 3600u), (unsigned long)(up_s / 60u % 60u));
   if (config_file_found(&keys))
      sh_line("Config", "Pi1MHz.cfg, %d keys", keys);
   else
      sh_line("Config", "no Pi1MHz.cfg: defaults");
   sh_status_network();

   if (filesystemStorageOnSmb()) {
      smb_client_status(tmp, sizeof tmp);
      sh_line("Storage", "share %s", tmp);
   } else {
      sh_line("Storage", "%s", filesystemStorageOnUsb() ? "USB drive" : "SD card");
   }
   sh_line("Discs", "BeebSCSI%u, VFS BeebVFS%u", (unsigned)filesystemGetLunDirectory(),
           (unsigned)filesystemGetLunDirectoryVFS());
   sh_status_devices();
   if (usb_is_host()) {
      char m[48], d[48];
      usb_mouse_status(m, sizeof m);
      usb_storage_status(d, sizeof d);
      sh_line("USB", "mouse %.12s, drive %.20s", m, d);
   } else {
      sh_line("USB", "file access (MTP)");
   }
   sh_puts("\r\n");
   sh_line(NULL, "E settings  R refresh  other: leave");
}

/* ---- the editor: items and values ----------------------------------------- */

/* Items are the table's rows, then the keys of the file the table lacks. */
/* The item's row: the table's, a family's (modem_phone_<n>), or NULL. */
static const config_key_t *sh_key(unsigned int item)
{
   return item < config_keys_count ? &config_keys[item]
                                   : config_key_family(sh.other[item - config_keys_count]);
}

static const char *sh_name(unsigned int item)
{
   return item < config_keys_count ? config_keys[item].name
                                   : sh.other[item - config_keys_count];
}

static sh_change_t *sh_change(unsigned int item)
{
   for (unsigned int i = 0; i < sh.changes; i++)
      if (sh.change[i].item == item)
         return &sh.change[i];
   return NULL;
}

/* The value in the file (out cut to size), or false for none. */
static bool sh_file_value(unsigned int item, char *out, size_t size)
{
   return sh.file != NULL && cfgedit_get(sh.file, sh.file_len, sh_name(item), out, size);
}

/* The value as it will be saved: a change, else the file's.  False: none. */
static bool sh_value(unsigned int item, char *out, size_t size)
{
   const sh_change_t *c = sh_change(item);
   if (c != NULL) {
      if (c->unset)
         return false;
      snprintf(out, size, "%s", c->value);
      return true;
   }
   return sh_file_value(item, out, size);
}

/* Saved in the file, but not what the Pi is running: it started with
   another value (the store is read once, at power-on). */
static bool sh_pending(unsigned int item)
{
   char v[SH_VALUE_MAX];
   bool in_file = sh_file_value(item, v, sizeof v);
   const char *live = config_get(sh_name(item));
   if (in_file != (live != NULL))
      return true;
   return in_file && strcmp(v, live) != 0;
}

/* Make item's change value (NULL: back to the default), or drop the change
   if that is what the file says already. */
static void sh_set(unsigned int item, const char *value)
{
   char now[SH_VALUE_MAX];
   bool in_file = sh_file_value(item, now, sizeof now);
   sh_change_t *c = sh_change(item);
   bool same = value == NULL ? !in_file : (in_file && strcmp(now, value) == 0);
   if (same) {
      if (c != NULL)
         *c = sh.change[--sh.changes];
      snprintf(sh.msg, sizeof sh.msg, "As in the file");
      return;
   }
   if (c == NULL) {
      if (sh.changes == SH_STAGED_MAX) {
         snprintf(sh.msg, sizeof sh.msg, "Too many changes: save (S) first");
         return;
      }
      c = &sh.change[sh.changes++];
      c->item = item;
   }
   c->unset = value == NULL;
   snprintf(c->value, sizeof c->value, "%s", value != NULL ? value : "");
   snprintf(sh.msg, sizeof sh.msg, "Changed: S saves");
}

/* ---- the editor: opening it ------------------------------------------------ */

static void sh_close_editor(void)
{
   free(sh.file);
   sh.file = NULL;
   sh.file_len = 0;
   sh.changes = 0;
   sh.others = 0;
   sh.pages = 0;
}

static void sh_add_page(unsigned int first, unsigned int count, const char *title)
{
   unsigned int parts = (count + SH_LIST_ROWS - 1u) / SH_LIST_ROWS;
   for (unsigned int p = 0; p < parts && sh.pages < SH_PAGES_MAX; p++) {
      sh_page_t *pg = &sh.page[sh.pages++];
      pg->first = first + p * SH_LIST_ROWS;
      pg->count = count - p * SH_LIST_ROWS > SH_LIST_ROWS ? SH_LIST_ROWS : count - p * SH_LIST_ROWS;
      pg->title = title;
      pg->part = p + 1u;
      pg->parts = parts;
   }
}

static bool sh_open_editor(void)
{
   uint8_t *raw = NULL;
   uint32_t n;

   sh_close_editor();
   n = filesystemReadFile(SH_CFG_PATH, &raw, 0);
   if (n > SH_FILE_MAX) {
      free(raw);
      return false;
   }
   sh.file_found = n != 0u;
   sh.file = (char *)raw;            /* NULL for a missing or empty file */
   sh.file_len = sh.file != NULL ? n : 0u;

   /* the file's keys that are not in the table: the last page */
   if (sh.file != NULL) {
      size_t pos = 0, ll;
      const char *line;
      config_line_t l;
      while (cfgedit_next_key(sh.file, sh.file_len, &pos, &line, &ll, &l)) {
         char name[SH_OTHER_NAME];
         if (l.key_len >= sizeof name || sh.others == SH_OTHER_MAX)
            continue;
         memcpy(name, line, l.key_len);
         name[l.key_len] = '\0';
         bool seen = config_key_find(name) != NULL;
         for (unsigned int i = 0; i < sh.others && !seen; i++)
            seen = strcasecmp(sh.other[i], name) == 0;
         if (!seen)
            memcpy(sh.other[sh.others++], name, l.key_len + 1u);
      }
   }

   for (unsigned int i = 0; i < config_keys_count;) {
      unsigned int j = i;
      while (j < config_keys_count && strcmp(config_keys[j].section, config_keys[i].section) == 0)
         j++;
      sh_add_page(i, j - i, config_keys[i].section);
      i = j;
   }
   if (sh.others != 0u)
      sh_add_page((unsigned int)config_keys_count, sh.others, "Other keys in your file");
   sh.pg = 0;
   sh.row = 0;
   sh.quit_armed = false;
   sh.saved = false;
   snprintf(sh.msg, sizeof sh.msg, "%s", sh.file_found ? "Changes need a Pi restart"
                                                       : "No Pi1MHz.cfg yet: S makes one");
   return true;
}

/* ---- the editor: drawing --------------------------------------------------- */

static char sh_next[SH_ROWS][SH_COLS];

/* Row r of the next screen, from a printf: cut to the width. */
static void sh_rowf(unsigned int r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sh_rowf(unsigned int r, const char *fmt, ...)
{
   char line[128];
   va_list ap;
   va_start(ap, fmt);
   (void)vsnprintf(line, sizeof line, fmt, ap);
   va_end(ap);
   size_t n = strlen(line);
   memset(sh_next[r], ' ', SH_COLS);
   memcpy(sh_next[r], line, n > SH_WIDTH ? SH_WIDTH : n);
}

/* What a list row shows for a value. */
static void sh_show_value(unsigned int item, char *out, size_t size)
{
   const config_key_t *k = sh_key(item);
   char v[SH_VALUE_MAX];
   if (!sh_value(item, v, sizeof v))
      snprintf(out, size, "-");
   else if (k != NULL && k->type == CK_SECRET)
      snprintf(out, size, "(set)");
   else if (v[0] == '\0')
      snprintf(out, size, "(empty)");
   else {
      sh_clean(v);
      snprintf(out, size, "%s", v);
   }
}

static void sh_range_text(const config_key_t *k, char *out, size_t size)
{
   switch (k != NULL ? k->type : CK_TEXT) {
   case CK_FLAG:    snprintf(out, size, "1 on, 0 off"); break;
   case CK_PRESENT: snprintf(out, size, "on if present"); break;
   case CK_NUM:
   case CK_INT:     snprintf(out, size, "%ld-%ld", (long)k->min, (long)k->max); break;
   case CK_CHOICE:  snprintf(out, size, "%s", k->choices); break;
   case CK_IPV4:    snprintf(out, size, "%s%s", k->choices != NULL ? "dhcp or " : "", "a.b.c.d"); break;
   case CK_ADDR:    snprintf(out, size, "-1 off, 0x00-0xFF"); break;
   case CK_SECRET:
   case CK_TEXT:
   default:         snprintf(out, size, "text"); break;
   }
}

/* The help, on two rows at most, broken between words. */
static void sh_help_rows(const char *help)
{
   const size_t w = SH_WIDTH - 1u;
   size_t len = strlen(help), cut = len;
   if (len > w) {
      cut = w;
      while (cut > 0u && help[cut] != ' ')
         cut--;
      if (cut == 0u)
         cut = w;
   }
   sh_rowf(SH_ROW_HELP, TT_CYAN "%.*s", (int)cut, help);
   while (cut < len && help[cut] == ' ')
      cut++;
   sh_rowf(SH_ROW_HELP + 1u, TT_CYAN "%.*s", (int)(len - cut), help + cut);
}

static void sh_compose_editor(void)
{
   const sh_page_t *pg = &sh.page[sh.pg];
   unsigned int item = pg->first + sh.row;
   const config_key_t *k = sh_key(item);
   char v[SH_VALUE_MAX], tmp[48];

   for (unsigned int r = 0; r < SH_ROWS; r++)
      memset(sh_next[r], ' ', SH_COLS);
   if (pg->parts > 1u)
      sh_rowf(0, TT_BLUE TT_NEWBG TT_YELLOW "%s %u/%u", pg->title, pg->part, pg->parts);
   else
      sh_rowf(0, TT_BLUE TT_NEWBG TT_YELLOW "%s", pg->title);
   snprintf(tmp, sizeof tmp, "%u/%u", sh.pg + 1u, sh.pages);
   memcpy(&sh_next[0][SH_WIDTH - strlen(tmp)], tmp, strlen(tmp));

   for (unsigned int r = 0; r < pg->count; r++) {
      unsigned int it = pg->first + r;
      char shown[SH_VALUE_MAX];
      sh_show_value(it, shown, sizeof shown);
      sh_rowf(SH_LIST_TOP + r, "%s%c%c %-18.18s %.16s",
              r == sh.row ? TT_YELLOW : TT_WHITE, r == sh.row ? '>' : ' ',
              sh_change(it) != NULL ? '*' : sh_pending(it) ? '!' : ' ',
              sh_name(it), shown);
   }

   if (sh_value(item, v, sizeof v)) {
      sh_show_value(item, v, sizeof v);
      sh_rowf(SH_ROW_NAME, TT_YELLOW "%s=%s", sh_name(item), v);
   } else {
      sh_rowf(SH_ROW_NAME, TT_YELLOW "%s (not set)", sh_name(item));
   }
   sh_help_rows(k != NULL ? k->help : "Not a key this firmware reads (a typo?)");
   sh_range_text(k, tmp, sizeof tmp);
   if (k != NULL && k->dflt[0] != '\0')
      sh_rowf(SH_ROW_RANGE, TT_GREEN "Default %s  (%s)", k->dflt, tmp);
   else
      sh_rowf(SH_ROW_RANGE, TT_GREEN "Default unset  (%s)", tmp);

   if (sh.state == SH_EDIT) {
      /* the end of what is typed, and a cursor; a secret as stars */
      const size_t room = SH_WIDTH - 8u;
      size_t from = sh.edit_len >= room ? sh.edit_len - room + 1u : 0u;
      char shown[SH_VALUE_MAX];
      size_t n = sh.edit_len - from;
      memcpy(shown, sh.edit + from, n);
      if (k != NULL && k->type == CK_SECRET)
         memset(shown, '*', n);
      shown[n] = '\0';
      sh_clean(shown);
      sh_rowf(SH_ROW_MSG, TT_WHITE "Value: %s_", shown);
      sh_rowf(SH_ROW_KEYS, TT_CYAN "RET=ok ESC=cancel DEL CTRL-U=clear");
   } else {
      sh_rowf(SH_ROW_MSG, TT_WHITE "%s", sh.msg);
      sh_rowf(SH_ROW_KEYS, TT_CYAN "Cursors RET=edit D=dflt S=save R ESC");
   }
}

/* Send the rows that differ from what the Beeb shows. */
static void sh_send_rows(void)
{
   for (unsigned int r = 0; r < SH_ROWS; r++) {
      if (memcmp(sh.screen[r], sh_next[r], SH_COLS) == 0)
         continue;
      sh_put(31);
      sh_put(0);
      sh_put((char)r);
      sh_putn(sh_next[r], SH_WIDTH);
      memcpy(sh.screen[r], sh_next[r], SH_COLS);
   }
}

/* MODE 7, cursor off, and all of it. */
static void sh_draw_all(void)
{
   static const char mode7[] = { 22, 7, 23, 1, 0, 0, 0, 0, 0, 0, 0, 0 };
   sh_putn(mode7, sizeof mode7);
   for (unsigned int r = 0; r < SH_ROWS; r++)
      memset(sh.screen[r], ' ', SH_COLS);
   sh_compose_editor();
   sh_send_rows();
}

static void sh_draw(void)
{
   sh_compose_editor();
   sh_send_rows();
}

/* ---- the editor: keys ------------------------------------------------------ */

static void sh_move(int d)
{
   const sh_page_t *pg = &sh.page[sh.pg];
   if (d < 0 && sh.row == 0u) {
      sh.pg = sh.pg == 0u ? sh.pages - 1u : sh.pg - 1u;
      sh.row = sh.page[sh.pg].count - 1u;
   } else if (d > 0 && sh.row + 1u >= pg->count) {
      sh.pg = sh.pg + 1u == sh.pages ? 0u : sh.pg + 1u;
      sh.row = 0;
   } else {
      sh.row = d < 0 ? sh.row - 1u : sh.row + 1u;
   }
}

static void sh_page(int d)
{
   sh.pg = d < 0 ? (sh.pg == 0u ? sh.pages - 1u : sh.pg - 1u)
                 : (sh.pg + 1u == sh.pages ? 0u : sh.pg + 1u);
   if (sh.row >= sh.page[sh.pg].count)
      sh.row = sh.page[sh.pg].count - 1u;
}

/* RETURN on a key whose values can be stepped through: the next one. */
static bool sh_step(unsigned int item)
{
   const config_key_t *k = sh_key(item);
   char v[SH_VALUE_MAX];
   bool have = sh_value(item, v, sizeof v);
   if (k == NULL)
      return false;
   switch (k->type) {
   case CK_FLAG: {
      /* the value as config_get_flag reads it, the default if it reads none */
      bool on = strcmp(k->dflt, "1") == 0;
      if (have && v[0] != '\0') {
         if (strchr("0nNfF", v[0]) != NULL || strncasecmp(v, "off", 3) == 0)
            on = false;
         else if (strchr("123456789yYtT", v[0]) != NULL || strncasecmp(v, "on", 2) == 0)
            on = true;
      }
      sh_set(item, on ? "0" : "1");
      return true;
   }
   case CK_PRESENT:
      sh_set(item, have ? NULL : "1");
      return true;
   case CK_CHOICE: {
      /* the word after the current one (or the default) in the list */
      const char *cur = have ? v : k->dflt;
      const char *p = k->choices, *next = k->choices;
      while (p != NULL) {
         const char *bar = strchr(p, '|');
         size_t n = bar != NULL ? (size_t)(bar - p) : strlen(p);
         if (strlen(cur) == n && strncasecmp(p, cur, n) == 0) {
            next = bar != NULL ? bar + 1 : k->choices;
            break;
         }
         p = bar != NULL ? bar + 1 : NULL;
      }
      char word[48];
      size_t n = strcspn(next, "|");
      if (n >= sizeof word)
         n = sizeof word - 1u;
      memcpy(word, next, n);
      word[n] = '\0';
      sh_set(item, word);
      return true;
   }
   default:
      return false;
   }
}

static void sh_start_edit(unsigned int item)
{
   const config_key_t *k = sh_key(item);
   char v[256];
   sh.edit_len = 0;
   sh.edit[0] = '\0';
   if (k == NULL || k->type != CK_SECRET) {
      if (sh_value(item, v, sizeof v)) {
         size_t n = strlen(v);
         if (n >= sizeof sh.edit) {
            snprintf(sh.msg, sizeof sh.msg, "Too long to edit here");
            return;
         }
         memcpy(sh.edit, v, n + 1u);
         sh.edit_len = n;
      }
   }
   sh.state = SH_EDIT;
}

/* Write the changes into the file, safely; the image becomes the file. */
static void sh_save(void)
{
   char *img = sh.file;
   size_t len = sh.file_len;

   if (sh.changes == 0u) {
      snprintf(sh.msg, sizeof sh.msg, "Nothing to save");
      return;
   }
   if (config_beeb_write_protected()) {
      snprintf(sh.msg, sizeof sh.msg, TT_RED "Beeb_write_protect is on");
      return;
   }
   if (config_private()) {
      /* a visitor must not turn it off, or set a web login they know: the
         settings change over the web (with its login) or on the card */
      snprintf(sh.msg, sizeof sh.msg, TT_RED "config_private: change on the web");
      return;
   }
   /* The file again: changed since the editor read it (the web pages, MTP,
      a read that failed either time), the changes would be made to a copy
      that is no longer the file - refuse, and keep what is there. */
   {
      uint8_t *now = NULL;
      uint32_t n = filesystemReadFile(SH_CFG_PATH, &now, 0);
      bool same = n == len && (n == 0u || (now != NULL && memcmp(now, img, n) == 0));
      free(now);
      if (!same) {
         snprintf(sh.msg, sizeof sh.msg, TT_RED "File changed: ESC, E to reload");
         return;
      }
   }
   for (unsigned int i = 0; i < sh.changes; i++) {
      const sh_change_t *c = &sh.change[i];
      const char *value = c->unset ? NULL : c->value;
      size_t need = cfgedit_apply(img != NULL ? img : "", len, sh_name(c->item), value, NULL, 0);
      char *out = malloc(need + 1u);
      if (out == NULL) {
         if (img != sh.file)
            free(img);
         snprintf(sh.msg, sizeof sh.msg, TT_RED "Out of memory: not saved");
         return;
      }
      (void)cfgedit_apply(img != NULL ? img : "", len, sh_name(c->item), value, out, need);
      out[need] = '\0';
      if (img != sh.file)
         free(img);
      img = out;
      len = need;
   }
   {
      size_t pos = 0, ll, keys = 0;
      const char *line;
      config_line_t l;
      while (cfgedit_next_key(img, len, &pos, &line, &ll, &l))
         keys++;
      if (keys > CONFIG_MAX_KEYS) {
         if (img != sh.file)
            free(img);
         snprintf(sh.msg, sizeof sh.msg, TT_RED "Over %d keys: not saved", CONFIG_MAX_KEYS);
         return;
      }
   }
   if (!filesystemWriteFileSafe(SH_CFG_PATH, (const uint8_t *)img, (uint32_t)len)) {
      if (img != sh.file)
         free(img);
      snprintf(sh.msg, sizeof sh.msg, TT_RED "Could not write Pi1MHz.cfg");
      return;
   }
   if (img != sh.file) {
      free(sh.file);
      sh.file = img;
   }
   sh.file_len = len;
   sh.file_found = true;
   sh.changes = 0;
   sh.saved = true;
   snprintf(sh.msg, sizeof sh.msg, "Saved. R restarts the Pi to use it");
}

/* The editor's answer to key k in the list. */
static uint8_t sh_list_key(uint8_t key)
{
   const sh_page_t *pg = &sh.page[sh.pg];
   unsigned int item = pg->first + sh.row;
   bool armed = sh.quit_armed;

   sh.quit_armed = false;
   sh.msg[0] = '\0';
   switch (key) {
   case SH_KEY_UP:    sh_move(-1); break;
   case SH_KEY_DOWN:  sh_move(1); break;
   case SH_KEY_LEFT:  sh_page(-1); break;
   case SH_KEY_RIGHT: sh_page(1); break;
   case SH_KEY_RETURN:
      if (!sh_step(item))
         sh_start_edit(item);
      break;
   case 'D': case 'd':
      sh_set(item, NULL);
      break;
   case 'S': case 's':
      sh_save();
      break;
   case 'R': case 'r':
      if (sh.changes != 0u) {
         snprintf(sh.msg, sizeof sh.msg, "Save (S) or drop changes first");
      } else if (harddisc_emulator_get_instance() == 0xFFu) {
         /* the restart is the hard disc's (*FX147,203,3), and it is off */
         snprintf(sh.msg, sizeof sh.msg, "Switch off and on to restart");
      } else {
         /* not yet: the Beeb is running this helper from the Pi's page,
            and must have left it before the Pi goes (settings_poll) */
         sh.restart = true;
         sh.restart_us = Pi1MHz_now_us;
         return SH_LEAVE;
      }
      break;
   case SH_KEY_ESCAPE:
      if (sh.changes == 0u || armed)
         return SH_LEAVE;
      sh.quit_armed = true;
      snprintf(sh.msg, sizeof sh.msg, "Not saved! ESC again drops changes");
      break;
   default:
      break;
   }
   return SH_GO_ON;
}

static void sh_edit_key(uint8_t key)
{
   unsigned int item = sh.page[sh.pg].first + sh.row;
   const config_key_t *k = sh_key(item);

   switch (key) {
   case SH_KEY_ESCAPE:
      sh.state = SH_LIST;
      snprintf(sh.msg, sizeof sh.msg, "Not changed");
      break;
   case SH_KEY_RETURN: {
      const char *why = k != NULL ? config_key_check(k, sh.edit)
                                  : config_value_check_text(sh.edit);
      if (why != NULL) {
         sh.state = SH_LIST;
         snprintf(sh.msg, sizeof sh.msg, TT_RED "%s", why);
         break;
      }
      sh.state = SH_LIST;
      sh_set(item, sh.edit);
      break;
   }
   case SH_KEY_DELETE:
      if (sh.edit_len != 0u)
         sh.edit[--sh.edit_len] = '\0';
      break;
   case SH_KEY_CTRL_U:
      sh.edit_len = 0;
      sh.edit[0] = '\0';
      break;
   default:
      if (key >= 32u && key < 127u && sh.edit_len + 1u < sizeof sh.edit) {
         sh.edit[sh.edit_len++] = (char)key;
         sh.edit[sh.edit_len] = '\0';
      }
      break;
   }
}

/* ---- the command ----------------------------------------------------------- */

static uint8_t sh_leave_editor(void)
{
   static const char bye[] = { 22, 7 };
   sh_putn(bye, sizeof bye);
   if (sh.restart)
      sh_puts("The Pi is restarting.\r\nPress CTRL-BREAK when it is back.\r\n");
   else if (sh.saved)
      sh_puts("Settings saved. They take effect\r\nwhen the Pi restarts.\r\n");
   sh_close_editor();
   sh.state = SH_STATUS;
   return SH_LEAVE;
}

static uint8_t sh_command(uint8_t cmd, uint8_t key)
{
   if (cmd == SH_CMD_START) {
      sh_close_editor();
      sh.state = SH_STATUS;
      sh_status();
      return SH_GO_ON;
   }
   switch (sh.state) {
   case SH_STATUS:
      if (key == 'E' || key == 'e') {
         if (!sh_open_editor()) {
            sh_puts("Pi1MHz.cfg is too big to edit here\r\n");
            return SH_LEAVE;
         }
         sh.state = SH_LIST;
         sh_draw_all();
         return SH_GO_ON;
      }
      if (key == 'R' || key == 'r') {
         sh_status();
         return SH_GO_ON;
      }
      return SH_LEAVE;
   case SH_LIST:
      if (sh_list_key(key) == SH_LEAVE)
         return sh_leave_editor();
      sh_draw();
      return SH_GO_ON;
   case SH_EDIT:
      sh_edit_key(key);
      sh_draw();
      return SH_GO_ON;
   default:
      return SH_LEAVE;
   }
}

static void settings_command(uint32_t command_pointer, uint32_t addr, uint8_t data)
{
   /* FIQ context: latch only, and read busy until the poll answers */
   service_latch_post(&sh_latch, command_pointer, addr, data);
   Pi1MHz_MemoryWrite(addr, (uint8_t)(data | 0x80u));
}

static void settings_poll(void)
{
   uint32_t cp, addr;
   uint8_t data;

   if (sh.restart && Pi1MHz_now_us - sh.restart_us > SH_RESTART_US) {
      sh.restart = false;
      (void)hd_card_restart_request();
   }
   if (!service_latch_pending(&sh_latch))
      return;
   service_latch_take(&sh_latch, &cp, &addr, &data);

   const uint8_t *blk = &Pi1MHz->JIM_ram[cp];
   unsigned int w = (unsigned int)blk[2] + 1u;
   sh_width = w < 16u ? 16u : w > 120u ? 120u : w;
   sh_n = 0;
   uint8_t result = sh_command(blk[0], blk[1]);
   sh_text[sh_n++] = (char)SH_END;
   memcpy(&Pi1MHz->JIM_ram[DISC_RAM_BASE + SERVICES_SETTINGS_TEXT], sh_text, sh_n);
   Pi1MHz_MemoryWrite(addr, result);
}

void settings_helper_init(void)
{
   /* A BBC reset ends whatever the Beeb was doing in the editor; a latched
      command is still answered (the busy bit must not be stranded). */
   sh_close_editor();
   sh.state = SH_STATUS;
   (void)services_register(SERVICE_CMD_SETTINGS_FIRST, SERVICE_CMD_SETTINGS_LAST,
                           settings_command);
   Pi1MHz_Register_Poll(settings_poll, "settings");
}
