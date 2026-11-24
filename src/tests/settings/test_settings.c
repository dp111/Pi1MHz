/* Host tests for helper 1's Pi side (settings_helper.c): the status page and
 * the Pi1MHz.cfg editor, driven through the services command as the 6502
 * page drives it, with the replies played on a 40x25 MODE 7 screen model.
 * The card, network and store are stubs.c's.  Under ASan/UBSan. */
#include "config.h"
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void sim_init(void);
void sim_live_cfg(const char *text);
void sim_card(const char *text);
const char *sim_card_text(void);
unsigned sim_card_writes(void);
void sim_card_fail(int fail);
void sim_hd(int instance);
unsigned sim_restarts(void);
void sim_link(int up);
void sim_poll(unsigned advance_us);
int sim_command(int cmd, int key, int width_less_one, char *out, int size, int *len);

#define START 120
#define KEY   121
#define UP    0x8B
#define DOWN  0x8A
#define LEFT  0x88
#define RIGHT 0x89
#define RET   13
#define ESC   27
#define DEL   127

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* ---- a MODE 7 screen, as the VDU drivers would leave it ------------------- */

static char scr[25][41];
static int cx, cy;
static int width = 40;

static void cls(void)
{
   for (int r = 0; r < 25; r++) {
      memset(scr[r], ' ', 40);
      scr[r][40] = 0;
   }
   cx = cy = 0;
}

static void scroll(void)
{
   memmove(scr[0], scr[1], sizeof scr[0] * 24);
   memset(scr[24], ' ', 40);
}

static char last_text[8192];
static int last_len;

static void play(const char *t, int n)
{
   for (int i = 0; i < n; i++) {
      unsigned char c = (unsigned char)t[i];
      switch (c) {
      case 22: i++; cls(); break;
      case 23: i += 9; break;
      case 31:
         /* the editor's rows are sent whole, from column 0, 39 characters,
            so nothing is ever written in the last column */
         cx = (unsigned char)t[i + 1];
         cy = (unsigned char)t[i + 2];
         i += 2;
         CHECK(cx == 0);
         {
            int run = 0;
            while (i + 1 + run < n && (unsigned char)t[i + 1 + run] >= 32u)
               run++;
            CHECK(run == 39);
         }
         break;
      case 12: cls(); break;
      case 30: cx = cy = 0; break;
      case 13: cx = 0; break;
      case 10: if (++cy > 24) { cy = 24; scroll(); } break;
      default:
         CHECK(c >= 32u);              /* no stray control codes */
         CHECK(c != 0xFFu);
         scr[cy][cx] = (c >= 128u && c < 160u) ? ' ' : (char)c;
         if (++cx >= width) {
            cx = 0;
            if (++cy > 24) { cy = 24; scroll(); }
         }
      }
   }
}

static int cmd(int command, int key)
{
   int r = sim_command(command, key, width - 1, last_text, (int)sizeof last_text, &last_len);
   if (r >= 0)
      play(last_text, last_len);
   return r;
}

static int press(int key) { return cmd(KEY, key); }

static void type(const char *s)
{
   for (; *s; s++)
      CHECK(press((unsigned char)*s) == 0);
}

static bool on_screen(const char *s)
{
   for (int r = 0; r < 25; r++)
      if (strstr(scr[r], s) != NULL)
         return true;
   return false;
}

static void show(void)
{
   for (int r = 0; r < 25; r++)
      printf("   |%s|\n", scr[r]);
}

#define SEE(s) do { if (!on_screen(s)) { printf("FAIL %s:%d: \"%s\" not on screen\n", __FILE__, __LINE__, s); show(); fails++; } } while (0)

/* Move the cursor down to key (round all the pages if need be). */
static void go_to(const char *key)
{
   size_t n = strlen(key);
   for (int i = 0; i < 300; i++) {
      for (int r = 1; r <= 17; r++)
         if (scr[r][1] == '>' && strncmp(&scr[r][4], key, n) == 0 && scr[r][4 + n] == ' ')
            return;
      press(DOWN);
   }
   printf("FAIL: key %s not found\n", key);
   fails++;
}

static const char *CARD =
   "# Pi1MHz.cfg - test\n"
   "wifi_ssid=HomeNet\n"
   "wifi_password=secret1   # mind the hash\n"
   "# watchdog=10        # reboot on a lockup\n"
   "#                    # (seconds)\n"
   "SCSIJUKE=3\n"
   "my_own_key=keep me\n"
   "modem_phone_1=bbs.example.com:6502\n"
   "\n";

static void test_status(void)
{
   width = 40;
   cls();
   CHECK(cmd(START, 0) == 0);
   SEE("Pi1MHz V1.42-1-gtest 241124 R");
   SEE("Pi       902120 1000MHz 47.3C up 2h05m");
   SEE("Network  WiFi HomeNet: connected");
   SEE("IP       192.168.0.42 (DHCP)");
   SEE("Web      http://192.168.0.42/");
   SEE("Signal   -52 dBm");
   SEE("Discs    BeebSCSI3, VFS BeebVFS0");
   SEE("Devices  SCSI M5000 Teletext Mouse");
   SEE("         Serial");
   SEE("E settings  R refresh  other: leave");
   for (int r = 0; r < 25; r++)
      CHECK(scr[r][39] == ' ');     /* no line fills the row (it would wrap) */
   CHECK(press('R') == 0);          /* refresh: the page again */
   SEE("IP       192.168.0.42 (DHCP)");
   CHECK(press('x') == 1);          /* any other key leaves */
   CHECK(last_len == 0);

   /* a 20 column MODE: every line fits 19 */
   width = 20;
   cls();
   CHECK(cmd(START, 0) == 0);
   for (int r = 0; r < 25; r++)
      CHECK(scr[r][19] == ' ');
   SEE("IP      192.168.0.4");
   width = 40;

   /* no network */
   sim_link(0);
   cls();
   CHECK(cmd(START, 0) == 0);
   SEE("Network  WiFi HomeNet: not connected");
   SEE("IP       none yet");
   sim_link(1);
}

static void open_editor(void)
{
   cls();
   CHECK(cmd(START, 0) == 0);
   CHECK(press('E') == 0);
}

static void test_editor(void)
{
   sim_card(CARD);
   open_editor();
   SEE("Core");
   SEE(">  Pi1MHznOE");
   SEE("Changes need a Pi restart");
   SEE("Cursors RET=edit D=dflt S=save R ESC");

   /* a number: typed, checked, saved where the example is */
   go_to("watchdog");
   SEE("Seconds (1-15): reboot the Pi if the");
   SEE("Default 0  (0-15)");
   CHECK(press(RET) == 0);
   SEE("Value: _");
   type("99");
   CHECK(press(RET) == 0);
   SEE("A number in the range shown");
   CHECK(press(RET) == 0);
   type("1");
   CHECK(press(DEL) == 0);
   type("12");
   SEE("Value: 12_");
   CHECK(press(RET) == 0);
   SEE("Changed: S saves");
   SEE(">* watchdog");

   /* an on/off key steps on RETURN */
   go_to("Beeb_write_protect");
   CHECK(press(RET) == 0);
   SEE(">* Beeb_write_protect 1");
   CHECK(press(RET) == 0);          /* 0 is a change too: the file has no line */
   SEE(">* Beeb_write_protect 0");
   CHECK(press('D') == 0);          /* back to what the file says: no change */
   SEE("As in the file");
   SEE(">  Beeb_write_protect -");
   CHECK(press(RET) == 0);

   /* a choice steps through its list */
   go_to("usb_mode");
   CHECK(press(RET) == 0);
   SEE(">* usb_mode           device");

   /* a secret is never shown, and is typed as stars */
   go_to("wifi_password");
   SEE("wifi_password=(set)");
   CHECK(press(RET) == 0);
   SEE("Value: _");
   type("pass#");
   SEE("Value: *****_");
   CHECK(press(RET) == 0);
   SEE("No # in a value: it starts a comment");
   CHECK(press(RET) == 0);
   type("new pass");
   CHECK(press(RET) == 0);

   /* back to the default: commented out at the save */
   go_to("SCSIJUKE");
   CHECK(press('D') == 0);
   SEE(">* SCSIJUKE           -");

   /* a key the table does not have: on the last page, as text */
   CHECK(press(LEFT) == 0);         /* from the first page round to the last */
   while (!on_screen("Other keys in your file"))
      press(LEFT);
   SEE("my_own_key         keep me");
   SEE("Not a key this firmware reads (a");
   CHECK(press(DOWN) == 0);
   SEE("The WiFi modem's phone book:");

   unsigned writes = sim_card_writes();
   CHECK(press('S') == 0);
   SEE("Saved. R restarts the Pi to use it");
   CHECK(sim_card_writes() == writes + 1u);
   const char *want =
      "# Pi1MHz.cfg - test\n"
      "wifi_ssid=HomeNet\n"
      "wifi_password=new pass   # mind the hash\n"
      "# watchdog=10        # reboot on a lockup\n"
      "#                    # (seconds)\n"
      "watchdog=12\n"
      "# SCSIJUKE=3\n"
      "my_own_key=keep me\n"
      "modem_phone_1=bbs.example.com:6502\n"
      "\n"
      "Beeb_write_protect=1\n"
      "usb_mode=device\n";
   if (strcmp(sim_card_text(), want) != 0) {
      printf("FAIL saved file:\n%s---\nwant:\n%s---\n", sim_card_text(), want);
      fails++;
   }
   /* saved, but not what the Pi runs: '!' */
   go_to("watchdog");
   SEE(">! watchdog           12");

   /* nothing to save; ESC leaves */
   CHECK(press('S') == 0);
   SEE("Nothing to save");
   CHECK(press(ESC) == 1);
   SEE("Settings saved. They take effect");
}

static void test_unsaved_escape(void)
{
   sim_card(CARD);
   open_editor();
   go_to("SCSIJUKE");
   CHECK(press('D') == 0);
   CHECK(press(ESC) == 0);
   SEE("Not saved! ESC again drops changes");
   CHECK(press(DOWN) == 0);         /* anything else disarms it */
   CHECK(press(ESC) == 0);
   CHECK(press(ESC) == 1);
   CHECK(strcmp(sim_card_text(), CARD) == 0);
}

static void test_refusals(void)
{
   /* the file changed under the editor (the web pages, MTP): refused */
   sim_card(CARD);
   open_editor();
   go_to("SCSIJUKE");
   CHECK(press('D') == 0);
   sim_card("SCSIJUKE=5\n");
   CHECK(press('S') == 0);
   SEE("File changed: ESC, E to reload");
   CHECK(strcmp(sim_card_text(), "SCSIJUKE=5\n") == 0);
   CHECK(press(ESC) == 0);
   CHECK(press(ESC) == 1);

   /* a failed write leaves the changes, says so */
   sim_card(CARD);
   open_editor();
   go_to("SCSIJUKE");
   CHECK(press('D') == 0);
   sim_card_fail(1);
   CHECK(press('S') == 0);
   SEE("Could not write Pi1MHz.cfg");
   SEE(">* SCSIJUKE");
   sim_card_fail(0);
   CHECK(press('S') == 0);
   SEE("Saved.");
   CHECK(press(ESC) == 1);
}

/* Last: the store only grows, so this cannot be undone. */
/* config_private running: the editor saves nothing (a visitor must not turn
   it off, or set a web login they know).  Runs before test_write_protect:
   the store keeps its first entry for good, and Beeb_write_protect's own
   refusal comes first in sh_save. */
static void test_private_editor(void)
{
   CHECK(!config_private_path(NULL, "/Pi1MHz/Pi1MHz.cfg"));   /* off until set */
   sim_live_cfg("config_private=1\n");
   sim_card(CARD);
   open_editor();
   go_to("SCSIJUKE");
   CHECK(press('D') == 0);
   unsigned writes = sim_card_writes();
   CHECK(press('S') == 0);
   SEE("config_private: change on the web");
   CHECK(sim_card_writes() == writes);
}

static void test_write_protect(void)
{
   /* Beeb_write_protect running: nothing written */
   sim_live_cfg("Beeb_write_protect=1\n");
   sim_card(CARD);
   open_editor();
   go_to("SCSIJUKE");
   CHECK(press('D') == 0);
   unsigned writes = sim_card_writes();
   CHECK(press('S') == 0);
   SEE("Beeb_write_protect is on");
   CHECK(sim_card_writes() == writes);

}

static void test_no_file_crlf(void)
{
   /* no Pi1MHz.cfg: S makes one */
   sim_card(NULL);
   open_editor();
   SEE("No Pi1MHz.cfg yet: S makes one");
   go_to("net_enable");
   CHECK(press(RET) == 0);
   CHECK(press('S') == 0);
   CHECK(sim_card_text() != NULL && strcmp(sim_card_text(), "net_enable=1\n") == 0);
   CHECK(press(ESC) == 1);

   /* CRLF stays CRLF */
   sim_card("a=1\r\nSCSIJUKE=2\r\n");
   open_editor();
   go_to("SCSIJUKE");
   CHECK(press(RET) == 0);
   CHECK(press(DEL) == 0);
   type("4");
   CHECK(press(RET) == 0);
   CHECK(press('S') == 0);
   CHECK(strcmp(sim_card_text(), "a=1\r\nSCSIJUKE=4\r\n") == 0);
   CHECK(press(ESC) == 1);
}

static void test_restart(void)
{
   sim_card(CARD);
   open_editor();
   go_to("SCSIJUKE");
   CHECK(press('D') == 0);
   CHECK(press('R') == 0);
   SEE("Save (S) or drop changes first");
   CHECK(press('S') == 0);
   unsigned before = sim_restarts();
   CHECK(press('R') == 1);          /* leave first ... */
   SEE("The Pi is restarting.");
   sim_poll(500000u);
   CHECK(sim_restarts() == before); /* ... the Beeb still printing ... */
   sim_poll(600000u);
   CHECK(sim_restarts() == before + 1u);   /* ... then the hard disc's restart */
   sim_poll(2000000u);
   CHECK(sim_restarts() == before + 1u);   /* once */

   sim_hd(0xFF);                    /* no hard disc emulator: no restart */
   open_editor();
   CHECK(press('R') == 0);
   SEE("Switch off and on to restart");
   CHECK(press(ESC) == 1);
   sim_hd(2);
}

static void test_navigation(void)
{
   sim_card("");
   open_editor();
   /* up from the first key: the last key of the last page */
   CHECK(press(UP) == 0);
   SEE(">  wifi_sdio_host");
   CHECK(press(DOWN) == 0);
   SEE(">  Pi1MHznOE");
   /* every page can be shown, and the text stays inside the buffer */
   for (int i = 0; i < 40; i++)
      CHECK(press(RIGHT) == 0);
   /* a start in the middle of the editor goes back to the status */
   cls();
   CHECK(cmd(START, 0) == 0);
   SEE("E settings  R refresh  other: leave");
   CHECK(press('q') == 1);
}

/* config_private: the spellings FatFs would resolve to /Pi1MHz/Pi1MHz.cfg
   are all caught, and nothing else is */
static void test_private_path(void)
{
   /* config_private=1 since test_private_editor */
   CHECK(config_private_path(NULL, "/Pi1MHz/Pi1MHz.cfg"));
   CHECK(config_private_path(NULL, "/PI1MHZ/PI1MHZ.CFG"));
   CHECK(config_private_path(NULL, "0:/Pi1MHz/Pi1MHz.cfg"));
   CHECK(config_private_path(NULL, "\\Pi1MHz\\Pi1MHz.cfg"));
   CHECK(config_private_path(NULL, "//Pi1MHz//./Pi1MHz.cfg"));
   CHECK(config_private_path(NULL, "/Pi1MHz/Pi1MHz.cfg. "));
   CHECK(config_private_path(NULL, "/Pi1MHz./Pi1MHz.cfg"));
   CHECK(config_private_path(NULL, "/BeebSCSI0/../Pi1MHz/Pi1MHz.cfg"));
   CHECK(config_private_path("/Pi1MHz", "Pi1MHz.cfg"));
   CHECK(config_private_path("/BeebVFS0", "../Pi1MHz/Pi1MHz.cfg"));
   CHECK(config_private_path("/BeebVFS0", "/Pi1MHz/Pi1MHz.cfg"));
   CHECK(!config_private_path(NULL, "/Pi1MHz/Pi1MHz.cfgx"));
   CHECK(!config_private_path(NULL, "/Pi1MHz/config.txt"));
   CHECK(!config_private_path(NULL, "/Pi1MHz.cfg"));
   CHECK(!config_private_path(NULL, "/Other/Pi1MHz/Pi1MHz.cfg"));
   CHECK(!config_private_path("/BeebVFS0", "Pi1MHz.cfg"));
   /* review 2026-11-24: spellings FatFs accepts */
   CHECK(config_private_path(NULL, "/Pi1MHz/Pi1MHz.cfg/"));
   CHECK(config_private_path(NULL, "/Pi1MHz/Pi1MHz.cfg\\"));
   CHECK(config_private_path(NULL, "/Pi1MHz/Pi1MHz.cfg...................."));
   CHECK(config_private_path(NULL, "/Pi1MHz/Pi1MHz.cfg      "));
   /* the other files that hold passwords, and copies */
   CHECK(config_private_path(NULL, "/Pi1MHz/WiFi.profile"));
   CHECK(config_private_path(NULL, "/pi1mhz/wifi.PROFILE."));
   CHECK(config_private_path(NULL, "/Pi1MHz/Pi1MHz.cfg.bak"));
   CHECK(config_private_path(NULL, "/Pi1MHz/Pi1MHz.cfg.new"));
   CHECK(config_private_path(NULL, "/Pi1MHz/WiFi.profile.bak"));
   CHECK(config_private_path(NULL, "/Pi1MHz/WIFI~1.PRO"));     /* 8.3 alias */
   CHECK(config_private_path(NULL, "/Pi1MHz/PI1MHZ~1.BAK"));
   /* and what must stay visible */
   CHECK(!config_private_path(NULL, "/Pi1MHz/6502code.bin"));
   CHECK(!config_private_path(NULL, "/Pi1MHz/ROM10-Elite.rom"));
   CHECK(!config_private_path(NULL, "/Pi1MHz/Pi1MHz.cfg.old"));
   CHECK(!config_private_path(NULL, "/Pi1MHz/wifi"));
   CHECK(!config_private_path(NULL, "/BeebSCSI0/WIFI~1.PRO"));
   CHECK(!config_private_path(NULL, "/Pi1MHz/wifi/x.profile"));
   char c[8];
   CHECK(!config_path_canon(NULL, "/Pi1MHz/Pi1MHz.cfg", c, sizeof c));   /* too long */
}

int main(void)
{
   sim_init();
   sim_live_cfg("wifi_ssid=HomeNet\nwatchdog=10\n");
   test_status();
   test_editor();
   test_unsaved_escape();
   test_refusals();
   test_no_file_crlf();
   test_restart();
   test_navigation();
   test_private_editor();
   test_write_protect();
   test_private_path();
   if (fails) {
      printf("%d failure(s)\n", fails);
      return 1;
   }
   printf("settings helper: all passed\n");
   return 0;
}
