/* config_edit.c - change one key in a Pi1MHz.cfg image.  See config_edit.h. */
#include <string.h>
#include <strings.h>

#include "config_edit.h"

/* One physical line: [start, start+len) and its ending (0, 1 or 2 bytes:
   LF, CR LF or a lone CR, as config_parse also ends a line at either). */
static size_t cfgedit_line(const char *img, size_t len, size_t pos, size_t *line_len)
{
   size_t e = pos;
   while (e < len && img[e] != '\n' && img[e] != '\r')
      e++;
   *line_len = e - pos;
   if (e < len && img[e] == '\r' && e + 1u < len && img[e + 1u] == '\n')
      return 2u;
   return e < len ? 1u : 0u;
}

static bool cfgedit_key_is(const char *line, const config_line_t *l, const char *key)
{
   return l->key_len == strlen(key) && strncasecmp(line, key, l->key_len) == 0;
}

bool cfgedit_next_key(const char *img, size_t len, size_t *pos,
                      const char **line, size_t *line_len, config_line_t *l)
{
   while (*pos < len) {
      size_t ll;
      size_t eol = cfgedit_line(img, len, *pos, &ll);
      const char *s = img + *pos;
      *pos += ll + eol;
      if (config_line_split(s, ll, l)) {
         *line = s;
         *line_len = ll;
         return true;
      }
   }
   return false;
}

bool cfgedit_get(const char *img, size_t len, const char *key, char *out, size_t size)
{
   size_t pos = 0;
   const char *line;
   size_t ll;
   config_line_t l;
   while (cfgedit_next_key(img, len, &pos, &line, &ll, &l)) {
      if (!cfgedit_key_is(line, &l, key))
         continue;
      size_t n = l.value_end - l.value_start;
      if (size != 0u) {
         if (n >= size)
            n = size - 1u;
         memcpy(out, line + l.value_start, n);
         out[n] = '\0';
      }
      return true;
   }
   return false;
}

/* The output, counted past its end as snprintf does. */
typedef struct {
   char  *out;
   size_t size;
   size_t n;
} cfgedit_out_t;

static void put(cfgedit_out_t *o, const char *s, size_t n)
{
   for (size_t i = 0; i < n; i++, o->n++)
      if (o->n < o->size)
         o->out[o->n] = s[i];
}

static void puts_(cfgedit_out_t *o, const char *s)
{
   put(o, s, strlen(s));
}

/* "key=value" and a line ending. */
static void put_new_line(cfgedit_out_t *o, const char *key, const char *value, const char *eol)
{
   puts_(o, key);
   put(o, "=", 1u);
   puts_(o, value);
   puts_(o, eol);
}

/* A commented example of key: '#', spaces, the key, spaces, '='. */
static bool cfgedit_is_example(const char *s, size_t n, const char *key)
{
   size_t p = 1u, k = strlen(key);
   if (n == 0u || s[0] != '#')
      return false;
   while (p < n && (s[p] == ' ' || s[p] == '\t'))
      p++;
   if (n - p < k || strncasecmp(s + p, key, k) != 0)
      return false;
   p += k;
   while (p < n && (s[p] == ' ' || s[p] == '\t'))
      p++;
   return p < n && s[p] == '=';
}

/* A comment line that continues the one above it: '#', spaces, '#'. */
static bool cfgedit_is_continuation(const char *s, size_t n)
{
   size_t p = 1u;
   if (n == 0u || s[0] != '#')
      return false;
   while (p < n && (s[p] == ' ' || s[p] == '\t'))
      p++;
   return p > 1u && p < n && s[p] == '#';
}

size_t cfgedit_apply(const char *img, size_t len, const char *key, const char *value,
                     char *out, size_t out_size)
{
   cfgedit_out_t o = { out, out_size, 0u };
   const char *eol = "\n";
   bool have_active = false;

   /* The file's own line ending: its first one. */
   for (size_t i = 0; i < len; i++) {
      if (img[i] == '\n') {
         eol = "\n";
         break;
      }
      if (img[i] == '\r') {
         eol = (i + 1u < len && img[i + 1u] == '\n') ? "\r\n" : "\r";
         break;
      }
   }
   {
      size_t pos = 0, ll;
      const char *line;
      config_line_t l;
      while (cfgedit_next_key(img, len, &pos, &line, &ll, &l))
         if (cfgedit_key_is(line, &l, key))
            have_active = true;
   }

   /* Where a new line goes when there is none: after the first commented
      example and its continuation lines, else at the end (SIZE_MAX). */
   size_t insert_at = (size_t)-1;
   if (value != NULL && !have_active) {
      size_t pos = 0;
      while (pos < len) {
         size_t ll, e = cfgedit_line(img, len, pos, &ll);
         if (cfgedit_is_example(img + pos, ll, key)) {
            pos += ll + e;
            while (pos < len) {
               e = cfgedit_line(img, len, pos, &ll);
               if (!cfgedit_is_continuation(img + pos, ll))
                  break;
               pos += ll + e;
            }
            insert_at = pos;
            break;
         }
         pos += ll + e;
      }
   }

   bool done = false;          /* the value has been set */
   size_t pos = 0;
   while (pos < len) {
      if (pos == insert_at && !done) {
         put_new_line(&o, key, value, eol);
         done = true;
      }
      size_t ll, e = cfgedit_line(img, len, pos, &ll);
      const char *s = img + pos;
      config_line_t l;
      if (config_line_split(s, ll, &l) && cfgedit_key_is(s, &l, key)) {
         if (value == NULL) {
            put(&o, "# ", 2u);
            put(&o, s, ll);
         } else if (!done) {
            /* only the value changes: the key as spelt, the separator, the
               spaces and comment after the value all stay */
            put(&o, s, l.value_start);
            if (l.value_start == l.key_len)         /* a bare key: no separator */
               put(&o, "=", 1u);
            puts_(&o, value);
            if (l.value_start == l.value_end && l.value_end < ll && s[l.value_end] == '#'
                && value[0] != '\0')
               put(&o, " ", 1u);                     /* "key  # note" kept apart */
            put(&o, s + l.value_end, ll - l.value_end);
            done = true;
         } else {
            put(&o, s, ll);                          /* a later duplicate: unused */
         }
      } else {
         put(&o, s, ll);
      }
      put(&o, s + ll, e);
      pos += ll + e;
   }
   if (value != NULL && !done) {
      if (len != 0u && img[len - 1u] != '\n' && img[len - 1u] != '\r')
         puts_(&o, eol);                             /* finish the last line first */
      put_new_line(&o, key, value, eol);
   }
   return o.n;
}
