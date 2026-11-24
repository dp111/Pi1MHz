/* config.h - Pi1MHz.cfg key/value configuration store.
 *
 * Splits the ever-growing set of options out of the kernel cmdline.txt
 * into a dedicated Pi1MHz.cfg file on the SD card. Rules:
 *   - one key per line, the key starts at the beginning of the line
 *   - "key=value" or "key value"; the value is the rest of the line, so
 *     it may contain spaces
 *   - '#' starts a comment (whole-line or trailing)
 *   - blank lines are ignored
 *
 * The file is read and parsed once (config_load); thereafter lookups are
 * a simple table search - the file is never re-parsed. Each emulation module
 * keeps owning its own keys and reads them with config_get().
 *
 * THIS STORE AND cmdline.txt DO NOT CHAIN.  config_get() searches only
 * Pi1MHz.cfg, and get_cmdline_prop() (rpi/info.h) searches only the kernel
 * command line; neither falls back to the other, so a key works in exactly
 * one of the two files and is silently ignored in the other.  Two settings
 * are still read from cmdline.txt and belong there because they are needed
 * before, or independently of, the SD card being mounted:
 *
 *     baud_rate       - the debug UART, brought up before the filesystem
 *     disk_led_gpio   - board wiring, and conventionally spelled
 *                       bcm2708.disk_led_gpio / bcm2709.disk_led_gpio
 *
 * Everything else lives here.  Putting net_enable in cmdline.txt, or
 * baud_rate in Pi1MHz.cfg, does nothing at all.
 */

#ifndef CONFIG_H
#define CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Read <filename> from the SD card and build the key table. Safe to call
 * more than once; only the first call does any work. Missing file or read
 * error simply leaves the store empty. */
void config_load(const char *filename);

/* What config_load found, for /status: true if the file was read (a missing,
 * unreadable or empty file reads as not found), and *keys = the number of
 * keys in the store. */
bool config_file_found(int *keys);

/* Look up a key (case-insensitive). Returns the value string (which may
 * be empty for a bare flag) or NULL if the key is not present. The
 * returned pointer is owned by the store and stays valid. */
const char *config_get(const char *key);

/* Resolve an emulator's "<name>_addr" override from the config:
 *    returns  1 and writes *addr if an address override is present,
 *            -1 if the emulator is disabled (a negative address),
 *             0 if there is no "<name>_addr" key (leaving *addr untouched). */
int config_emulator_override(const char *name, uint8_t *addr);

/* How many keys the store holds; a file with more active lines loses the
 * ones after this many.  Above the number of keys the firmware reads
 * (src/config_keys.c), so a file that sets every one of them still fits. */
#define CONFIG_MAX_KEYS 160

/* One line of a config file, as config_parse reads it: line[0..key_len) is
 * the key, line[value_start..value_end) the value (trailing comment and
 * spaces cut off).  Offsets are from the start of the line. */
typedef struct {
   size_t key_len;
   size_t value_start;
   size_t value_end;
} config_line_t;

/* Split one line (len bytes, no line ending) by the rules above.  False for
 * a line that is not a key: blank, a comment, indented, or with no key
 * before its '='.  The one tokenizer: config_parse and the editor
 * (config_edit.c) both use it, so they cannot disagree about a line. */
bool config_line_split(const char *line, size_t len, config_line_t *out);

/* Parse an in-memory config image into the key table. The buffer is
 * modified in place (keys/values are NUL-terminated within it) and must
 * remain live for as long as the store is used; buf[len] must be a valid
 * writable byte. Exposed for host testing. */
void config_parse(char *buf, size_t len);

/* Interpret a key's value as a boolean flag: false if it begins with 0/n/f or
 * is "off", true if it begins with 1-9/y/t or is "on" (any case), else dflt
 * (absent, empty or anything else). Read from the store on each call (not
 * cached). The one boolean parser: every on/off key reads through it. */
bool config_get_flag(const char *key, bool dflt);

/* config_get_flag(key, false). */
bool config_get_bool(const char *key);

/* A key's value as a number: decimal, or hex after 0x or & (never octal: 010
 * is ten), the whole value and no more than max.  dflt if the key is absent,
 * empty, not a number, or over max - so a typo leaves the default rather than
 * becoming a setting, as atoi() made "off" 0 and "12abc" 12. */
uint32_t config_get_uint(const char *key, uint32_t max, uint32_t dflt);

/* True if "Beeb_write_protect" is set. When true, every write the Beeb
 * initiates to the SD card is a silent no-op (USB/MTP and web/WebDAV writes
 * are unaffected). Default (key absent) is false. */
bool config_beeb_write_protected(void);
/* config_private=1: Pi1MHz.cfg (which holds the passwords) is hidden from the Beeb */
bool config_private(void);
/* A card path's parts, "/"-joined with no leading "/", as FatFs resolves
   them: a leading "N:" dropped, "." and ".." applied, each part folded to
   lower case with its trailing dots and spaces dropped.  base (or NULL) is
   the directory a relative path is in.  False if it does not fit in size. */
bool config_path_canon(const char *base, const char *path, char *out, size_t size);
/* config_private is on and path (absolute, or relative to base) is one of
   the files it hides in /Pi1MHz (config_private_canon_hit); a path too long
   to resolve counts as one */
bool config_private_path(const char *base, const char *path);
/* A folded name (config_part_fold) is Pi1MHz.cfg, WiFi.profile, or either
   with ".bak" or ".new" after it */
bool config_private_leaf(const char *leaf);
/* A config_path_canon result is one of those files in /Pi1MHz, or an 8.3
   alias (a name with "~") there */
bool config_private_canon_hit(const char *canon);

#endif
