#!/bin/sh -e
# Host tests for helper 1's Pi side (src/settings_helper.c): the status page
# and the Pi1MHz.cfg editor, driven through its services command as the 6502
# page drives it, on stub firmware (stubs.c).  Then, with py65 about, the
# 6502 page itself (page 1 of firmware/Pi1MHz/6502code.bin) against the same
# C code, loaded as a shared library.  Under ASan/UBSan (the C test).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/../cflags.sh"
SRC=${SRC_DIR:-$HERE/../..}
B=$(mktemp -d)
trap 'rm -rf "$B"' EXIT
mkdir -p "$B/lib" "$B/smb" "$B/rpi" "$B/wifi" "$B/BeebSCSI"
cp "$SRC/settings_helper.c" "$SRC/settings_helper.h" "$SRC/config.c" "$SRC/config.h" \
   "$SRC/config_keys.c" "$SRC/config_keys.h" "$SRC/config_edit.c" "$SRC/config_edit.h" \
   "$SRC/services.h" "$SRC/services_latch.h" "$SRC/helpers.h" "$SRC/harddisc_emulator.h" \
   "$SRC/telnetd.h" "$SRC/usb_ether.h" "$SRC/usb_mouse.h" "$SRC/usb_storage.h" "$B/"
cp "$SRC/smb/smb_client.h" "$B/smb/"
cp "$SRC/lib/textparse.c" "$SRC/lib/textparse.h" "$B/lib/"
cp -r "$HERE/stubs/." "$B/"
printf '#pragma once\n#define LOG_DEBUG(...) ((void)0)\n#define LOG_INFO(...) ((void)0)\n' > "$B/rpi/rpi.h"
FILES="$B/settings_helper.c $B/config.c $B/config_keys.c $B/config_edit.c $B/lib/textparse.c $HERE/stubs.c"

echo "== compile-check settings_helper.c (strict) =="
gcc -std=gnu2x -I"$B" -c "$B/settings_helper.c" -o "$B/sh.o" \
   -Wall -Wextra -Wconversion -Wsign-conversion -Wshadow -Wcast-qual \
   -Wpointer-arith -Wstrict-prototypes -Wundef -Werror

echo "== status page and editor =="
gcc -std=gnu2x -Wall -Wextra -g -fsanitize=address,undefined -fno-sanitize-recover=all \
   -I"$B" -o "$B/t" "$HERE/test_settings.c" $FILES
"$B/t"

echo "== the 6502 page against it (py65) =="
PY65=${PY65:-$SRC/../../py65}
if PYTHONPATH="$PY65${PYTHONPATH:+:$PYTHONPATH}" python3 -c "import py65" 2>/dev/null; then
   gcc -std=gnu2x -Wall -Wextra -g -shared -fPIC -I"$B" -o "$B/libsettings.so" $FILES
   PYTHONPATH="$PY65${PYTHONPATH:+:$PYTHONPATH}" python3 "$HERE/check_page.py" \
      "$SRC/../firmware/Pi1MHz/6502code.bin" "$B/libsettings.so"
else
   echo "SKIPPED: no py65 (pip install py65, or PY65=<its checkout>)"
fi
echo "SETTINGS TESTS PASSED"
