/* Host tests for helper 1's Pi1MHz.cfg editing (config_edit.c) and the key
 * table (config_keys.c).  Built by run_tests.sh under ASan/UBSan. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>

#include "config.h"
#include "config_edit.h"
#include "config_keys.h"

/* config_load's file read: never reached here. */
uint32_t filesystemReadFile(const char *f, uint8_t **a, unsigned int m)
{
   (void)f; (void)a; (void)m;
   abort();
}

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* apply, terminated, as a fresh string */
static char *apply(const char *img, const char *key, const char *value)
{
   size_t len = strlen(img);
   size_t need = cfgedit_apply(img, len, key, value, NULL, 0u);
   char *out = calloc(need + 1u, 1u);
   size_t got = cfgedit_apply(img, len, key, value, out, need);
   CHECK(got == need);
   /* a buffer one short is reported as too short, and not overrun */
   if (need > 0u) {
      char *tight = malloc(need - 1u + 1u);
      CHECK(cfgedit_apply(img, len, key, value, tight, need - 1u) == need);
      free(tight);
   }
   return out;
}

/* What config_parse makes of img: key's value, or NULL. */
static char parsed[256];
static const char *parse_get(const char *img, const char *key)
{
   return cfgedit_get(img, strlen(img), key, parsed, sizeof parsed) ? parsed : NULL;
}

static void expect(const char *img, const char *key, const char *value, const char *want)
{
   char *got = apply(img, key, value);
   if (strcmp(got, want) != 0) {
      printf("FAIL set %s=%s\n--- in\n%s--- want\n%s--- got\n%s---\n", key,
             value ? value : "(unset)", img, want, got);
      fails++;
   }
   free(got);
}

static void test_edit(void)
{
   /* in place: separator, comment and its spacing, key spelling kept */
   expect("# head\nSCSIJUKE=0          # start set\nwatchdog=10\n", "scsijuke", "3",
          "# head\nSCSIJUKE=3          # start set\nwatchdog=10\n");
   expect("wifi_ssid HomeNet\n", "wifi_ssid", "Other Net",
          "wifi_ssid Other Net\n");
   expect("a = 1   # c\n", "a", "22", "a = 22   # c\n");
   /* a bare flag gains a separator; an empty value before a comment stays apart */
   expect("aun_debug\nx=1\n", "aun_debug", "1", "aun_debug=1\nx=1\n");
   expect("k   # note\n", "k", "v", "k   v # note\n");
   expect("k=\n", "k", "v", "k=v\n");
   expect("k=old\n", "k", "", "k=\n");
   /* unknown keys, comments, blank lines, indented lines untouched */
   expect("mystery=7\n\n  indented=1\n# c\nk=1\n", "k", "2",
          "mystery=7\n\n  indented=1\n# c\nk=2\n");
   /* the first active line is the one config_get reads: only it changes */
   expect("k=1\nk=2\n", "k", "9", "k=9\nk=2\n");
   /* unset comments out every active line, so no duplicate takes over */
   expect("k=1\nother=1\nK=2\n", "k", NULL, "# k=1\nother=1\n# K=2\n");
   expect("other=1\n", "k", NULL, "other=1\n");
   /* absent: after a commented example and its continuation, else appended */
   expect("# a\n# k=5           # example\n#                 # more\n# next\nz=1\n", "k", "6",
          "# a\n# k=5           # example\n#                 # more\nk=6\n# next\nz=1\n");
   expect("#k = 5\n", "k", "6", "#k = 5\nk=6\n");
   expect("# kk=5\n# k is the thing\nz=1\n", "k", "6", "# kk=5\n# k is the thing\nz=1\nk=6\n");
   expect("z=1\n", "k", "6", "z=1\nk=6\n");
   expect("z=1", "k", "6", "z=1\nk=6\n");
   expect("", "k", "6", "k=6\n");
   /* CRLF files stay CRLF, including a new line */
   expect("# x\r\nk=1 # c\r\nz=2\r\n", "k", "2", "# x\r\nk=2 # c\r\nz=2\r\n");
   expect("z=2\r\n", "k", "2", "z=2\r\nk=2\r\n");
   expect("z=2", "k", "2", "z=2\nk=2\n");
   expect("# k=1\r\nz=2\r\n", "k", "2", "# k=1\r\nk=2\r\nz=2\r\n");
   expect("k=1\r\n", "k", NULL, "# k=1\r\n");
   /* a lone CR ends a line too, as config_parse reads it */
   expect("a=1\rk=1\r", "k", "5", "a=1\rk=5\r");

   /* the result parses back to the value, with spaces inside it */
   {
      char *s = apply("# c\nwifi_password=old # keep\n", "wifi_password", "correct horse battery");
      CHECK(parse_get(s, "wifi_password") != NULL
            && strcmp(parse_get(s, "wifi_password"), "correct horse battery") == 0);
      CHECK(strstr(s, "# keep") != NULL);
      free(s);
   }
   CHECK(parse_get("k=1\nk=2\n", "K") != NULL && strcmp(parsed, "1") == 0);
   CHECK(parse_get("# k=1\n", "k") == NULL);
   CHECK(parse_get(" k=1\n", "k") == NULL);
}

/* Round trip through the real parser: the edited image as config_parse sees it. */
static void test_parse_agrees(void)
{
   const char *img = "a=1\r\n# b=2\r\nc   three words  # x\r\n\r\nd\r\n";
   char *s = apply(img, "c", "four");
   size_t n = strlen(s);
   char *buf = malloc(n + 1u);
   memcpy(buf, s, n + 1u);
   config_parse(buf, n);
   CHECK(config_get("a") && strcmp(config_get("a"), "1") == 0);
   CHECK(config_get("b") == NULL);
   CHECK(config_get("c") && strcmp(config_get("c"), "four") == 0);
   CHECK(config_get("d") && config_get("d")[0] == '\0');
   free(s);                         /* buf stays: the store points into it */
}

static void test_table(void)
{
   CHECK(config_keys_count > 90u);
   CHECK(config_keys_count < CONFIG_MAX_KEYS);
   for (size_t i = 0; i < config_keys_count; i++) {
      const config_key_t *k = &config_keys[i];
      for (size_t j = 0; j < i; j++)
         if (strcasecmp(config_keys[j].name, k->name) == 0) {
            printf("FAIL duplicate key %s\n", k->name);
            fails++;
         }
      if (strlen(k->help) > CONFIG_KEY_HELP_MAX || k->help[0] == '\0') {
         printf("FAIL help of %s is %zu characters (1-%u)\n", k->name, strlen(k->help),
                CONFIG_KEY_HELP_MAX);
         fails++;
      }
      if (k->dflt[0] != '\0' && config_key_check(k, k->dflt) != NULL) {
         printf("FAIL default '%s' of %s fails its own check: %s\n", k->dflt, k->name,
                config_key_check(k, k->dflt));
         fails++;
      }
      if ((k->type == CK_CHOICE) != (k->choices != NULL && k->type != CK_IPV4)
          && k->type != CK_IPV4) {
         printf("FAIL %s: choices only for CK_CHOICE/CK_IPV4\n", k->name);
         fails++;
      }
      if (k->section == NULL || strlen(k->section) > 30u) {
         printf("FAIL section of %s\n", k->name);
         fails++;
      }
      CHECK(config_key_find(k->name) == k);
   }
   /* a section's rows are together: the editor pages by section */
   for (size_t i = 1; i < config_keys_count; i++)
      for (size_t j = 0; j + 1u < i; j++)
         if (strcmp(config_keys[j].section, config_keys[i].section) == 0
             && strcmp(config_keys[i - 1u].section, config_keys[i].section) != 0) {
            printf("FAIL section %s is split (%s)\n", config_keys[i].section, config_keys[i].name);
            fails++;
            break;
         }
}

static void test_checks(void)
{
   const config_key_t *k;
   CHECK((k = config_key_find("SCSIJUKE")) != NULL);
   CHECK(config_key_check(k, "3") == NULL);
   CHECK(config_key_check(k, "0x10") == NULL);
   CHECK(config_key_check(k, "&10") == NULL);
   CHECK(config_key_check(k, "256") != NULL);
   CHECK(config_key_check(k, "3a") != NULL);
   CHECK(config_key_check(k, "") != NULL);
   CHECK(config_key_check(k, "-1") != NULL);
   CHECK((k = config_key_find("wifi_http_port")) != NULL);
   CHECK(config_key_check(k, "0") != NULL);
   CHECK(config_key_check(k, "8080") == NULL);
   CHECK((k = config_key_find("watchdog")) != NULL);
   CHECK(config_key_check(k, "15") == NULL && config_key_check(k, "16") != NULL);
   CHECK((k = config_key_find("net_enable")) != NULL);
   CHECK(config_key_check(k, "1") == NULL && config_key_check(k, "0") == NULL);
   CHECK(config_key_check(k, "yes") != NULL);
   CHECK((k = config_key_find("storage")) != NULL);
   CHECK(config_key_check(k, "USB") == NULL && config_key_check(k, "us") != NULL);
   CHECK(config_key_check(k, "usb|smb") != NULL);
   CHECK((k = config_key_find("wifi_ip")) != NULL);
   CHECK(config_key_check(k, "dhcp") == NULL && config_key_check(k, "10.0.0.2") == NULL);
   CHECK(config_key_check(k, "10.0.0") != NULL && config_key_check(k, "10.0.0.256") != NULL);
   CHECK((k = config_key_find("wifi_gateway")) != NULL);
   CHECK(config_key_check(k, "dhcp") != NULL);
   CHECK((k = config_key_find("Harddisc_addr")) != NULL);
   CHECK(config_key_check(k, "-1") == NULL && config_key_check(k, "0x50") == NULL);
   CHECK(config_key_check(k, "0x100") != NULL && config_key_check(k, "off") != NULL);
   CHECK(config_key_check(k, "-2") != NULL);
   CHECK((k = config_key_find("webdav_utc_offset_minutes")) != NULL);
   CHECK(config_key_check(k, "-300") == NULL);
   CHECK((k = config_key_find("wifi_password")) != NULL);
   CHECK(config_key_check(k, "pass word") == NULL);
   CHECK(config_key_check(k, "pa#ss") != NULL);
   CHECK(config_key_check(k, " lead") != NULL && config_key_check(k, "trail ") != NULL);
   CHECK(config_key_check(k, "ctl\x01") != NULL);
   CHECK((k = config_key_find("telnetd_password")) != NULL);
   CHECK(config_key_check(k, "") == NULL);         /* documented: may be empty */
   CHECK(config_value_check_text("anything goes") == NULL);
   CHECK(config_key_find("no_such_key") == NULL);
   CHECK(config_key_find("scsijuke") != NULL);     /* keys ignore case */
}

int main(void)
{
   test_edit();
   test_parse_agrees();
   test_table();
   test_checks();
   if (fails) {
      printf("%d failure(s)\n", fails);
      return 1;
   }
   printf("cfgedit + key table: all passed\n");
   return 0;
}
