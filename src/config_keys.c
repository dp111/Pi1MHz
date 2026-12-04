/* config_keys.c - the table of Pi1MHz.cfg keys.  See config_keys.h.
 *
 * One row per key the firmware reads.  The order is the editor's: sections
 * in the order a user is likely to need them, keys within a section by how
 * often they are wanted.  Defaults are what the firmware does with no line
 * (docs/user/configuration.md says the same in more words).
 */
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "config_keys.h"
#include "lib/textparse.h"

#define S_CORE    "Core"
#define S_NET     "Network"
#define S_WEB     "Web and WebDAV"
#define S_SHARE   "Storage and network share"
#define S_DISC    "Hard disc"
#define S_SOUND   "Sound"
#define S_DISPLAY "Display"
#define S_TIME    "Date and time"
#define S_SERVICE "Network services, FujiNet"
#define S_TELNET  "Telnet daemon"
#define S_ECONET  "Econet (AUN)"
#define S_TTX     "Teletext"
#define S_DEVICE  "Devices (<name>_addr)"
#define S_DIAG    "Diagnostics"

#define KEY_FLAG(s, n, d, h)           { s, n, CK_FLAG,    0, 1, d, NULL, h }
#define KEY_PRESENT(s, n, h)           { s, n, CK_PRESENT, 0, 1, "", NULL, h }
#define KEY_NUM(s, n, lo, hi, d, h)    { s, n, CK_NUM,    lo, hi, d, NULL, h }
#define KEY_INT(s, n, lo, hi, d, h)    { s, n, CK_INT,    lo, hi, d, NULL, h }
#define KEY_CHOICE(s, n, c, d, h)      { s, n, CK_CHOICE,  0, 0, d, c, h }
#define KEY_TEXT(s, n, d, h)           { s, n, CK_TEXT,    0, 0, d, NULL, h }
#define KEY_SECRET(s, n, h)            { s, n, CK_SECRET,  0, 0, "", NULL, h }
#define KEY_IPV4(s, n, c, d, h)        { s, n, CK_IPV4,    0, 0, d, c, h }
#define KEY_ADDR(n, d, h)              { S_DEVICE, n, CK_ADDR, -1, 255, d, NULL, h }

const config_key_t config_keys[] = {
   KEY_FLAG(S_CORE, "Pi1MHznOE", "1", "0 if the interface board has no nOE pin on its data buffer"),
   KEY_CHOICE(S_CORE, "usb_mode", "host|device|auto", "host", "USB port: host (mouse, flash drive) or device (MTP file access)"),
   KEY_NUM(S_CORE, "watchdog", 0, 15, "0", "Seconds (1-15): reboot the Pi if the firmware locks up. 0 = off"),
   KEY_FLAG(S_CORE, "Beeb_write_protect", "0", "1: every write the Beeb makes to the card is silently ignored"),
   KEY_FLAG(S_CORE, "config_private", "0", "1: the Beeb cannot see or change Pi1MHz.cfg; the web needs a login for it"),

   KEY_TEXT(S_NET, "wifi_ssid", "", "The WiFi network to join. Needed for any network function"),
   KEY_SECRET(S_NET, "wifi_password", "The WiFi passphrase (8-63 characters, no #)"),
   KEY_TEXT(S_NET, "wifi_hostname", "Pi1MHz", "The Pi's name on the network (one word)"),
   KEY_TEXT(S_NET, "wifi_country", "GB", "Two-letter country code for radio rules, e.g. US, DE"),
   KEY_IPV4(S_NET, "wifi_ip", "dhcp", "dhcp", "dhcp, or a fixed address such as 192.168.1.40"),
   KEY_IPV4(S_NET, "wifi_netmask", NULL, "255.255.255.0", "Netmask, for a fixed address only"),
   KEY_IPV4(S_NET, "wifi_gateway", NULL, "", "Gateway, for a fixed address only"),
   KEY_IPV4(S_NET, "wifi_dns", NULL, "", "DNS server, for a fixed address only"),
   KEY_TEXT(S_NET, "wifi_domain", "", "DNS domain added to one-word names. Unset: the one DHCP gives"),
   KEY_CHOICE(S_NET, "wifi_security", "open|wep|wpa|wpa2", "", "Unset: WPA2 with a password, open without"),
   KEY_CHOICE(S_NET, "network", "auto|ethernet|wifi", "auto", "Pi 3B+ only: use the Ethernet socket, WiFi, or auto"),
   KEY_IPV4(S_NET, "static_ip", NULL, "", "Older way to give a fixed address (leave wifi_ip unset)"),
   KEY_TEXT(S_NET, "SSID", "", "Older name for wifi_ssid"),
   KEY_SECRET(S_NET, "SSIDpassword", "Older name for wifi_password"),

   KEY_TEXT(S_WEB, "webdav_user", "", "User name for the web pages and WebDAV (with webdav_password)"),
   KEY_SECRET(S_WEB, "webdav_password", "Password for the web pages and WebDAV. Unset: open to the network"),
   KEY_TEXT(S_WEB, "webdav_realm", "Pi1MHz", "The name shown in the login prompt"),
   KEY_NUM(S_WEB, "wifi_http_port", 1, 65535, "80", "TCP port of the web server"),
   KEY_INT(S_WEB, "webdav_utc_offset_minutes", -1440, 1440, "0", "Minutes east of UTC, for WebDAV file dates (60 = BST)"),

   KEY_CHOICE(S_SHARE, "storage", "sd|usb|smb", "sd", "Where the Beeb's discs and files are: SD card, USB drive or share"),
   KEY_TEXT(S_SHARE, "beeb_folder", "", "A folder on that storage the Beeb sees as its root, e.g. /Games"),
   KEY_TEXT(S_SHARE, "smb_server", "", "The network share's computer: an address or a name"),
   KEY_TEXT(S_SHARE, "smb_share", "", "The share's name on that computer"),
   KEY_TEXT(S_SHARE, "smb_user", "", "The user the Pi logs on to the share as"),
   KEY_SECRET(S_SHARE, "smb_password", "That user's password"),
   KEY_TEXT(S_SHARE, "smb_domain", "", "The user's Windows domain, if it has one"),
   KEY_FLAG(S_SHARE, "smb_encrypt", "0", "1 encrypts every message to the share"),

   KEY_NUM(S_DISC, "SCSIJUKE", 0, 255, "0", "Which /BeebSCSIn disc set to use at power-on"),
   KEY_NUM(S_DISC, "VFSJUKE", 0, 255, "0", "Which /BeebVFSn VFS volume set to use at power-on"),
   KEY_NUM(S_DISC, "SCSIID", 0, 255, "0", "SCSI ID to answer; 0 answers every ID"),
   KEY_CHOICE(S_DISC, "DriveController", "Mixed|ACB-4000|ACB-4070|SASI|SCSI", "Mixed", "The controller emulated behind the SCSI adaptor (Mixed = Pi1MHz's own)"),
   KEY_CHOICE(S_DISC, "DriveGeometry", "Auto|CFG", "Auto", "A drive .cfg with no geometry page: deduce it (Auto) or not (CFG)"),

   KEY_NUM(S_SOUND, "M5000_Gain", 0, 2000, "5", "Music 5000 gain (3 through the Beeb). +1000: no auto-scaling"),
   KEY_CHOICE(S_SOUND, "M5000_Filter", "hardware|off", "hardware", "The real Music 5000's output filter, or off (brighter)"),
   KEY_FLAG(S_SOUND, "BeebAudio_Off", "0", "1 mutes the emulated sound into the Beeb's own speaker"),
   KEY_CHOICE(S_SOUND, "Audio_out", "beeb|hdmi", "beeb", "Where the Music 5000, SID and video sound goes"),

   KEY_TEXT(S_DISPLAY, "Display_refresh", "50", "Refresh rate for the monitor's native mode; off = config.txt's"),
   KEY_TEXT(S_DISPLAY, "Display_par", "1/1", "Pixel shape trim N/D for a screen without square pixels"),

   KEY_TEXT(S_TIME, "ntp_timezone", "", "Time zone with summer time, e.g. BST, CET, PST8PDT"),
   KEY_TEXT(S_TIME, "ntp_server", "", "Time server. Unset: the network's, else pool.ntp.org"),
   KEY_TEXT(S_TIME, "time_shift", "", "Another date for old software: y1990, 31.12.1999, h2, -d10"),
   KEY_INT(S_TIME, "wifi_service_utc_offset_minutes", -1440, 1440, "0", "Older fixed time zone in minutes from UTC; prefer ntp_timezone"),

   KEY_FLAG(S_SERVICE, "wifi_service_enable", "0", "1 answers the 1MHz-WiFi ROM (*JOIN, *LAP, *DATE, *UEF)"),
   KEY_FLAG(S_SERVICE, "net_enable", "0", "1 lets the Beeb use the network (*WGET, modem, FujiNet)"),
   KEY_FLAG(S_SERVICE, "wifi_service_uef_filev_repair", "1", "0 sends *UEF tapes exactly as stored"),
   KEY_TEXT(S_SERVICE, "fujinet_boot", "", "The disc fn-rom's *FBOOT mounts: sd0:/path or tnfs:// URL"),

   KEY_NUM(S_TELNET, "telnetd_port", 0, 65535, "0", "TCP port for the telnet daemon (23); 0 = off"),
   KEY_TEXT(S_TELNET, "telnetd_user", "", "The telnet login's user name"),
   KEY_SECRET(S_TELNET, "telnetd_password", "The telnet login's password (may be empty)"),
   KEY_FLAG(S_TELNET, "telnetd_login", "1", "0: no login at all, open to the network"),
   KEY_NUM(S_TELNET, "telnetd_raw_port", 1, 65535, "", "A second port for teletype mode (no telnet)"),
   KEY_FLAG(S_TELNET, "telnetd_ansi", "1", "0 sends the Beeb's output with no ANSI translation"),
   KEY_FLAG(S_TELNET, "telnetd_utf8", "1", "The pound sign as UTF-8; 0 sends Latin-1"),
   KEY_NUM(S_TELNET, "telnetd_mode", 0, 7, "7", "The Beeb's MODE until it sends one"),
   KEY_FLAG(S_TELNET, "telnetd_copycursor", "1", "0 does not mark the copy cursor in the terminal"),
   KEY_FLAG(S_TELNET, "telnetd_tek", "1", "Draw graphics in xterm's Tektronix window; 0: never"),
   KEY_FLAG(S_TELNET, "telnetd_debug", "0", "1 shows the daemon's diagnostics on the status page"),

   KEY_TEXT(S_ECONET, "aun_station", "0.32", "This station: net.station, a number, ip or ip.ip"),
   KEY_NUM(S_ECONET, "aun_port", 1, 65535, "32768", "UDP port to listen on (32768 is AUN's)"),
   KEY_TEXT(S_ECONET, "aun_map", "", "Other stations: net.stn=ip[:port],... "),
   KEY_TEXT(S_ECONET, "aun_learn", "", "A network number whose stations are learned from traffic"),
   KEY_TEXT(S_ECONET, "aun_machine", "", "Eight hex digits for a machine peek reply"),
   KEY_PRESENT(S_ECONET, "aun_debug", "Present at all (even =0): log Econet events (debug builds)"),

   KEY_TEXT(S_TTX, "teletext_server1", "", "Channel 1 source as ip:port (port 19761 if none)"),
   KEY_TEXT(S_TTX, "teletext_server2", "", "Channel 2 source as ip:port"),
   KEY_TEXT(S_TTX, "teletext_server3", "", "Channel 3 source as ip:port"),
   KEY_TEXT(S_TTX, "teletext_server4", "", "Channel 4 source as ip:port"),
   KEY_PRESENT(S_TTX, "teletext_debug", "Present at all (even =0): log teletext events (debug builds)"),

   KEY_ADDR("Harddisc_addr", "0x40", "SCSI hard disc at &FC40. -1 = off"),
   KEY_ADDR("M5000_addr", "0x00", "Music 5000 (no FRED base). -1 = off"),
   KEY_ADDR("BeebSID_addr", "", "SID chip: 0x20 turns it on at &FC20 (and the M5000 off)"),
   KEY_ADDR("Teletext_addr", "0x10", "Acorn Teletext Adapter at &FC10. -1 = off"),
   KEY_ADDR("Mouseredirect_addr", "0xAC", "Mouse pointer registers at &FCAC. -1 = off"),
   KEY_ADDR("Serial_addr", "0xCC", "Serial redirector at &FCCC (TelnetD needs 0xCC)"),
   KEY_ADDR("Telnetd_addr", "", "-1 turns the telnet daemon off whatever else is set"),
   KEY_ADDR("ramprobe_addr", "0x00", "-1 turns the RAM probe off"),
   KEY_ADDR("Helpers_addr", "0x88", "Helper functions at &FC88"),
   KEY_ADDR("Rampage_addr", "0xFD", "Paged JIM RAM registers at &FCFD"),
   KEY_ADDR("Rambyte_addr", "0x00", "Byte-access RAM registers at &FC00"),
   KEY_ADDR("Services_addr", "0xA6", "Services port at &FCA6. Do not move: the helpers need it"),
   KEY_ADDR("Videoplayer_addr", "0x00", "Video plane (no FRED base). -1 = off"),
   KEY_ADDR("Framebuffer_addr", "0xA0", "HDMI framebuffer at &FCA0. Do not move: the helpers need it"),
   KEY_ADDR("Editcursor_addr", "0x45", "Copy cursor at &FC45 (do not move). -1 = off"),
   KEY_ADDR("usb_addr", "0x00", "USB (no FRED base). -1 = off"),
   KEY_ADDR("wifi_addr", "0x00", "The network stack (no FRED base). -1 = off"),
   KEY_ADDR("aun_addr", "0x00", "Econet over AUN (no FRED base). -1 = off"),
   KEY_ADDR("net_addr", "0x00", "Network sockets (also needs net_enable). -1 = off"),
   KEY_ADDR("WiFiSvc_addr", "0x00", "1MHz-WiFi ROM service (also wifi_service_enable). -1 = off"),
   KEY_ADDR("fujinet_addr", "0x00", "FujiNet device (no FRED base). -1 = off"),
   KEY_ADDR("secure_addr", "0x00", "SSH service, in builds that have it. -1 = off"),
   KEY_ADDR("Watchdog_addr", "0x00", "Watchdog (use the watchdog key instead)"),

   KEY_FLAG(S_DIAG, "fcode_log", "0", "1 keeps the last 320 F-code exchanges for the /fcodes page"),
   KEY_FLAG(S_DIAG, "vdu_log", "0", "1 keeps the last 4096 VDU commands for the /vdulog page"),
   KEY_FLAG(S_DIAG, "wifi_debug", "0", "1: verbose WiFi logging (debug builds only)"),
   KEY_FLAG(S_DIAG, "wifi_diag", "0", "1 adds WiFi link histograms to /status"),
   KEY_NUM(S_DIAG, "wifi_txglom", 0, 255, "0", "Limit for batching sent WiFi frames; 0 = off"),
   KEY_FLAG(S_DIAG, "wifi_ampdu", "0", "1 sends the older, smaller aggregation limits"),
   KEY_CHOICE(S_DIAG, "wifi_ampdu_rts", "0|1", "", "RTS/CTS around aggregated frames. Unset: the chip's own"),
   KEY_TEXT(S_DIAG, "wifi_test_iovars", "", "Up to 4 name=value WiFi chip settings, for bench tests"),
   KEY_FLAG(S_DIAG, "wifi_emulator", "0", "1: carry on when the WiFi chip never comes ready"),
   KEY_FLAG(S_DIAG, "wifi_sdio_probe", "0", "1 enables extra SDIO probing"),
   KEY_FLAG(S_DIAG, "wifi_sdio_tx_probe", "0", "1 enables SDIO transmit probing"),
   KEY_CHOICE(S_DIAG, "wifi_sdio_tx_probe_command", "version|magic|up|infra|auth|ssid|wpa_auth|wsec|pmk|join", "version", "What the transmit probe sends"),
   KEY_NUM(S_DIAG, "wifi_sdio_rx_sweep_limit", 0, 255, "16", "Frames the probe's receive sweep decodes (probe builds only)"),
   KEY_TEXT(S_DIAG, "wifi_sdio_host", "", "Accepted but ignored"),
};

const size_t config_keys_count = sizeof config_keys / sizeof config_keys[0];

/* Keys read with a computed name (a prefix, then a number): not rows of the
   editor's pages - it lists the ones the file has on its last page, with
   this help. */
#define KEY_FAMILY(prefix, h)          { S_SERVICE, prefix, CK_TEXT, 0, 0, "", NULL, h }
static const config_key_t config_key_families[] = {
   KEY_FAMILY("modem_phone_", "The WiFi modem's phone book: modem_phone_1=host:port, dialled by ATDT1"),
};

const config_key_t *config_key_family(const char *name)
{
   for (size_t i = 0; i < sizeof config_key_families / sizeof config_key_families[0]; i++) {
      const char *prefix = config_key_families[i].name;
      if (strncasecmp(name, prefix, strlen(prefix)) == 0)
         return &config_key_families[i];
   }
   return NULL;
}

const config_key_t *config_key_find(const char *name)
{
   for (size_t i = 0; i < config_keys_count; i++)
      if (strcasecmp(config_keys[i].name, name) == 0)
         return &config_keys[i];
   return NULL;
}

const char *config_value_check_text(const char *value)
{
   size_t n = strlen(value);
   for (size_t i = 0; i < n; i++) {
      unsigned char c = (unsigned char)value[i];
      if (c == '#')
         return "No # in a value: it starts a comment";
      if (c < 32u || c == 127u)
         return "No control characters";
   }
   if (n != 0u && (value[0] == ' ' || value[0] == '\t' || value[n - 1] == ' '))
      return "No space at either end";
   return NULL;
}

/* Is value one of the '|'-separated words in list (any case)? */
static bool config_key_in_list(const char *list, const char *value)
{
   size_t n = strlen(value);
   while (list != NULL && *list != '\0') {
      const char *bar = strchr(list, '|');
      size_t len = bar != NULL ? (size_t)(bar - list) : strlen(list);
      if (len == n && strncasecmp(list, value, n) == 0)
         return true;
      list = bar != NULL ? bar + 1 : NULL;
   }
   return false;
}

const char *config_key_check(const config_key_t *k, const char *value)
{
   const char *why = config_value_check_text(value);
   if (why != NULL)
      return why;
   switch (k->type) {
   case CK_FLAG:
      if (strcmp(value, "0") == 0 || strcmp(value, "1") == 0)
         return NULL;
      return "1 (on) or 0 (off)";
   case CK_PRESENT:
      return NULL;
   case CK_NUM: {
      uint32_t v;
      if (text_parse_u32_str(value, (uint32_t)k->max, &v) && v >= (uint32_t)k->min)
         return NULL;
      return "A number in the range shown";
   }
   case CK_INT:
   case CK_ADDR: {
      int32_t v;
      if (text_parse_s32_str(value, k->min, k->max, &v))
         return NULL;
      return k->type == CK_ADDR ? "-1 (off) or 0x00-0xFF" : "A number in the range shown";
   }
   case CK_CHOICE:
      return config_key_in_list(k->choices, value) ? NULL : "One of the values shown";
   case CK_IPV4: {
      if (text_parse_ipv4_str(value, NULL) || config_key_in_list(k->choices, value))
         return NULL;
      return k->choices != NULL ? "dhcp or an address like 192.168.1.40"
                                : "An address like 192.168.1.40";
   }
   case CK_TEXT:
   case CK_SECRET:
   default:
      return NULL;
   }
}
