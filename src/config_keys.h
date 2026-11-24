/* config_keys.h - every Pi1MHz.cfg key the firmware reads, in one table.
 *
 * The table (config_keys.c) is the one place a key is described for the
 * user: helper 1's editor (settings_helper.c) builds its screens, its value
 * checks and its help line from it, and nothing else lists keys.  The host
 * test src/tests/cfgkeys fails when a key read anywhere in src/ is missing
 * here, when an entry here is read nowhere, or when a key here is missing
 * from docs/user/configuration.md - so adding a config_get("new_key")
 * means adding its row.
 *
 * The rows are one macro call per line (KEY_FLAG(...), KEY_NUM(...) ...)
 * with the key's name as the second argument, so that test can read them.
 */
#ifndef CONFIG_KEYS_H
#define CONFIG_KEYS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
   CK_FLAG,      /* on/off, read with config_get_flag: 1 or 0              */
   CK_PRESENT,   /* on whenever the key is in the file, whatever its value */
   CK_NUM,       /* a number, min..max: decimal, 0x or & hex (no sign)    */
   CK_INT,       /* a signed decimal number, min..max                      */
   CK_CHOICE,    /* one of choices ("a|b|c"), any case                     */
   CK_TEXT,      /* anything the file can hold                             */
   CK_SECRET,    /* text, never shown on the Beeb                          */
   CK_IPV4,      /* a dotted quad, or one of choices if there are any      */
   CK_ADDR       /* an emulator's FRED base: -1 (off) or 0x00-0xFF        */
} config_key_type_t;

typedef struct {
   const char *section;   /* the editor's page title                        */
   const char *name;      /* as the firmware spells it (keys ignore case)   */
   config_key_type_t type;
   int32_t     min, max;  /* CK_NUM, CK_INT                                 */
   const char *dflt;      /* shown as the default; "" = none (unset)        */
   const char *choices;   /* CK_CHOICE, CK_IPV4: '|'-separated, else NULL   */
   const char *help;      /* one line, CONFIG_KEY_HELP_MAX characters at most */
} config_key_t;

/* The editor shows the help on two 38-column rows. */
#define CONFIG_KEY_HELP_MAX 76u

extern const config_key_t config_keys[];
extern const size_t       config_keys_count;

/* The row for name (any case), or NULL. */
const config_key_t *config_key_find(const char *name);

/* For a key the table has no row for, but whose name is one of a family the
 * firmware reads (modem_phone_<n>): the family's row, its name the prefix.
 * NULL for any other name. */
const config_key_t *config_key_family(const char *name);

/* Can value be stored for this key?  NULL if so, else why not, for the
 * user ("a number 0-255").  For every type: no '#' (it starts a comment),
 * no control characters, no space at either end (the parser trims them). */
const char *config_key_check(const config_key_t *k, const char *value);

/* The same rules as config_key_check, for a key not in the table: text. */
const char *config_value_check_text(const char *value);

#endif
