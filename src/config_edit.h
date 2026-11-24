/* config_edit.h - change one key in a Pi1MHz.cfg image, keeping the rest.
 *
 * Pure text in, text out: no file access, so the host tests drive it
 * directly (src/tests/cfgkeys).  Lines are read with config_line_split, the
 * parser's own tokenizer, so "which line is the key" is answered exactly as
 * config_get answers it: the first line, at column 0, whose key matches in
 * any case.
 *
 * Everything that is not the edited value passes through byte for byte:
 * comments, blank lines, unknown keys, the order, the key's own spelling,
 * the separator, a trailing comment and the spaces before it, and each
 * line's ending.
 */
#ifndef CONFIG_EDIT_H
#define CONFIG_EDIT_H

#include <stdbool.h>
#include <stddef.h>

#include "config.h"       /* config_line_t */

/* The next active key line at or after *pos: true with *line and *line_len (no
 * line ending) and *l filled, *pos moved past it; false at the end. */
bool cfgedit_next_key(const char *img, size_t len, size_t *pos,
                      const char **line, size_t *line_len, config_line_t *l);

/* The value config_get would give key in img, copied to out (cut to size,
 * always terminated).  False if the key has no active line. */
bool cfgedit_get(const char *img, size_t len, const char *key, char *out, size_t size);

/* img with key set to value, or - value NULL - with every active line of
 * key commented out ("# " in front), so the default applies and no later
 * duplicate takes over.  Setting a key the file does not have inserts
 * "key=value" after a commented example of it ("# key=..." and the comment
 * lines that continue it), else at the end; in the file's own line ending.
 * value must already be one the file can hold (config_value_check_text).
 * Writes at most out_size bytes to out and returns the length the result
 * needs, as snprintf does (no terminator is counted or required): a result
 * longer than out_size was cut, and the caller must not use it. */
size_t cfgedit_apply(const char *img, size_t len, const char *key, const char *value,
                     char *out, size_t out_size);

#endif
