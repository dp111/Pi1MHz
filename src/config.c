/* config.c - Pi1MHz.cfg key/value configuration store. See config.h. */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "config.h"
#include "lib/textparse.h"
#include "rpi/rpi.h"               /* LOG_DEBUG          */
#include "BeebSCSI/filesystem.h"   /* filesystemReadFile */


typedef struct {
   const char *key;
   const char *value;
} config_entry_t;

static config_entry_t config_entries[CONFIG_MAX_KEYS];
static int            config_count;
static char          *config_buf;     /* retained NUL-terminated image */
static bool           config_loaded;
static bool           config_found;   /* config_load read the file   */


bool config_line_split(const char *line, size_t len, config_line_t *out)
{
   if (len == 0u)
      return false;                             /* blank line            */
   if (line[0] == '#')
      return false;                             /* comment line          */
   if (line[0] == ' ' || line[0] == '\t')
      return false;                             /* key must be at column 0 */

   /* key: up to whitespace or '=' */
   size_t p = 0;
   while (p < len && line[p] != ' ' && line[p] != '\t' && line[p] != '=')
      p++;
   size_t kend = p;

   /* optional whitespace then optional '=' then optional whitespace */
   while (p < len && (line[p] == ' ' || line[p] == '\t'))
      p++;
   if (p < len && line[p] == '=') {
      p++;
      while (p < len && (line[p] == ' ' || line[p] == '\t'))
         p++;
   }

   /* value: rest of line, stopping at a trailing '#' comment */
   size_t vstart = p;
   size_t vend = len;
   for (size_t q = vstart; q < len; q++) {
      if (line[q] == '#') {
         vend = q;
         break;
      }
   }
   while (vend > vstart && (line[vend - 1] == ' ' || line[vend - 1] == '\t'))
      vend--;

   out->key_len = kend;
   out->value_start = vstart;
   out->value_end = vend;
   return kend > 0u;
}

void config_parse(char *buf, size_t len)
{
   size_t i = 0;
   while (i < len) {
      size_t ls = i;
      while (i < len && buf[i] != '\n' && buf[i] != '\r')
         i++;
      size_t le = i;
      while (i < len && (buf[i] == '\n' || buf[i] == '\r'))
         i++;

      config_line_t l;
      if (!config_line_split(&buf[ls], le - ls, &l))
         continue;
      buf[ls + l.key_len] = '\0';
      buf[ls + l.value_end] = '\0';

      if (config_count < CONFIG_MAX_KEYS) {
         config_entries[config_count].key   = &buf[ls];
         config_entries[config_count].value = &buf[ls + l.value_start];
         config_count++;
      }
   }
}

const char *config_get(const char *key)
{
   for (int k = 0; k < config_count; k++) {
      if (strcasecmp(config_entries[k].key, key) == 0)
         return config_entries[k].value;
   }
   return NULL;
}

int config_emulator_override(const char *name, uint8_t *addr)
{
   char key[128];
   size_t n = strlen(name);
   if (n > sizeof(key) - 6u)        /* leave room for "_addr" + NUL */
      n = sizeof(key) - 6u;
   memcpy(key, name, n);
   memcpy(key + n, "_addr", 6u);    /* 5 chars + the NUL terminator */

   const char *v = config_get(key);
   if (v == NULL)
      return 0;
   int32_t t;
   /* A FRED base is one byte.  A negative value disables the emulator; so
      does one past 0xFF - truncating it to a byte (as this did) turned a typo
      like BeebSID_addr=0x140 into base 0x40, the SCSI emulator's default, and
      the two fought over the same callbacks with no diagnostic.  So does
      anything that isn't a number: strtol read "off" as 0, base &FC00, where
      the emulator then sat on whatever owns the page's first bytes. */
   if (!text_parse_s32_str(v, INT32_MIN, INT32_MAX, &t) || t < 0 || t > 0xFF)
      return -1;
   *addr = (uint8_t)t;
   return 1;
}

void config_load(const char *filename)
{
   if (config_loaded)
      return;
   config_loaded = true;

   uint8_t *raw = NULL;
   uint32_t n = filesystemReadFile(filename, &raw, 0);
   if (n == 0 || raw == NULL) {
      /* A save (filesystemWriteFileSafe) renames the file to ".bak" before
         it renames the new one in: a power cut between the two leaves only
         the ".bak", which is the settings as they were. */
      char bak[256];
      free(raw);
      raw = NULL;
      n = 0;
      if (snprintf(bak, sizeof bak, "%s.bak", filename) < (int)sizeof bak)
         n = filesystemReadFile(bak, &raw, 0);
      if (n == 0 || raw == NULL) {
         free(raw);
         return;
      }
   }
   config_found = true;

   config_buf = malloc((size_t)n + 1u);
   if (config_buf == NULL) {
      free(raw);
      return;
   }
   memcpy(config_buf, raw, (size_t)n);
   config_buf[n] = '\0';
   free(raw);

   config_parse(config_buf, (size_t)n);
   LOG_DEBUG("CONFIG: %s parsed, %d key(s)\n", filename, config_count);
}

bool config_file_found(int *keys)
{
   *keys = config_count;
   return config_found;
}

bool config_get_flag(const char *key, bool dflt)
{
   const char *v = config_get(key);
   if (v == NULL || v[0] == '\0')
      return dflt;
   if (v[0] == '0' || v[0] == 'n' || v[0] == 'N' || v[0] == 'f' || v[0] == 'F'
       || strncasecmp(v, "off", 3) == 0)
      return false;
   if ((v[0] >= '1' && v[0] <= '9') || v[0] == 'y' || v[0] == 'Y' || v[0] == 't' || v[0] == 'T'
       || strncasecmp(v, "on", 2) == 0)
      return true;
   return dflt;
}

bool config_get_bool(const char *key)
{
   return config_get_flag(key, false);
}

uint32_t config_get_uint(const char *key, uint32_t max, uint32_t dflt)
{
   uint32_t v;
   return text_parse_u32_str(config_get(key), max, &v) ? v : dflt;
}

bool config_beeb_write_protected(void)
{
   return config_get_bool("Beeb_write_protect");
}

bool config_private(void)
{
   return config_get_bool("config_private");
}

static size_t config_part_fold(const char *s, size_t n, char *out)
{
   while (n > 0u && (s[n - 1u] == '.' || s[n - 1u] == ' '))
      n--;                               /* FatFs opens "a.cfg." as a.cfg */
   for (size_t i = 0u; i < n; i++)
      out[i] = (s[i] >= 'A' && s[i] <= 'Z') ? (char)(s[i] + ('a' - 'A')) : s[i];
   return n;
}

bool config_path_canon(const char *base, const char *path, char *out, size_t size)
{
   size_t o = 0u;
   if (size == 0u)
      return false;
   out[0] = '\0';
   for (int pass = 0; pass < 2; pass++) {
      const char *p = pass ? path : base;
      if (p == NULL)
         continue;
      if (p[0] != '\0' && p[1] == ':')
         p += 2;
      if (pass == 1 && (p[0] == '/' || p[0] == '\\')) {
         o = 0u;                         /* absolute after all */
         out[0] = '\0';
      }
      while (*p != '\0') {
         while (*p == '/' || *p == '\\')
            p++;
         const char *s = p;
         while (*p != '\0' && *p != '/' && *p != '\\')
            p++;
         size_t n = (size_t)(p - s);
         if (n == 0u || (n == 1u && s[0] == '.'))
            continue;
         if (n == 2u && s[0] == '.' && s[1] == '.') {
            char *sl = strrchr(out, '/');
            o = sl != NULL ? (size_t)(sl - out) : 0u;
            out[o] = '\0';
            continue;
         }
         if (o + n + 2u > size)
            return false;
         if (o > 0u)
            out[o++] = '/';
         o += config_part_fold(s, n, out + o);
         out[o] = '\0';
      }
   }
   return true;
}

/* The names config_private hides in the Pi's folder: the config, the WiFi
   profile *JOIN writes (it holds the passphrase), and the copies the safe
   write keeps for a moment (".new", ".bak").  leaf is folded already. */
bool config_private_leaf(const char *leaf)
{
   static const char *const names[] = { "pi1mhz.cfg", "wifi.profile" };
   for (size_t i = 0u; i < sizeof names / sizeof names[0]; i++) {
      size_t n = strlen(names[i]);
      if (strncmp(leaf, names[i], n) == 0 &&
          (leaf[n] == '\0' || strcmp(leaf + n, ".bak") == 0 || strcmp(leaf + n, ".new") == 0))
         return true;
   }
   return false;
}

bool config_private_canon_hit(const char *c)
{
   static const char dir[] = "pi1mhz/";
   if (strncmp(c, dir, sizeof dir - 1u) != 0)
      return false;
   const char *leaf = c + sizeof dir - 1u;
   if (strchr(leaf, '/') != NULL)
      return false;
   /* an 8.3 alias (WIFI~1.PRO) names a long one: in this folder, hidden */
   return config_private_leaf(leaf) || strchr(leaf, '~') != NULL;
}

bool config_private_path(const char *base, const char *path)
{
   char c[300];
   if (!config_private())
      return false;
   if (!config_path_canon(base, path, c, sizeof c))
      return true;
   return config_private_canon_hit(c);
}
