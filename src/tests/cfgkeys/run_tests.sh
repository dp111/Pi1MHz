#!/bin/sh -e
# Host tests for helper 1's Pi1MHz.cfg editor: the line editing
# (config_edit.c), the key table (config_keys.c), and the completeness check
# that every key the firmware reads is in that table and in the user docs
# (check_keys.py).  Under ASan/UBSan.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/../cflags.sh"
SRC=${SRC_DIR:-$HERE/../..}
B=$(mktemp -d)
trap 'rm -rf "$B"' EXIT
mkdir -p "$B/rpi" "$B/BeebSCSI" "$B/lib"
printf '#pragma once\n#define LOG_DEBUG(...) ((void)0)\n#define LOG_INFO(...) ((void)0)\n' > "$B/rpi/rpi.h"
printf '#pragma once\n#include <stdint.h>\nuint32_t filesystemReadFile(const char *f, uint8_t **a, unsigned int m);\n' > "$B/BeebSCSI/filesystem.h"
cp "$SRC/config.c" "$SRC/config.h" "$SRC/config_edit.c" "$SRC/config_edit.h" \
   "$SRC/config_keys.c" "$SRC/config_keys.h" "$B/"
cp "$SRC/lib/textparse.c" "$SRC/lib/textparse.h" "$B/lib/"

echo "== compile-check config_edit.c, config_keys.c (strict) =="
for f in config_edit config_keys; do
   gcc -std=gnu2x -I"$B" -c "$B/$f.c" -o "$B/$f.o" \
      -Wall -Wextra -Wconversion -Wsign-conversion -Wshadow -Wcast-qual \
      -Wpointer-arith -Wstrict-prototypes -Wundef -Wredundant-decls -Werror
done

echo "== functional test =="
gcc -std=gnu2x -Wall -Wextra -g -fsanitize=address,undefined -fno-sanitize-recover=all \
   -I"$B" -o "$B/t" "$HERE/test_cfgedit.c" "$B/config.c" "$B/config_edit.c" \
   "$B/config_keys.c" "$B/lib/textparse.c"
"$B/t"

echo "== config_load falls back to the .bak =="
gcc -std=gnu2x -Wall -Wextra -g -fsanitize=address,undefined -fno-sanitize-recover=all \
   -I"$B" -o "$B/tl" "$HERE/test_cfgload.c" "$B/config.c" "$B/lib/textparse.c"
"$B/tl"

echo "== completeness: every key read is in the table and the docs =="
python3 "$HERE/check_keys.py" "$SRC"
echo "CFGKEYS TESTS PASSED"
