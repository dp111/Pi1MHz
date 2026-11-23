#!/bin/sh -e
# Host tests for the SCSI host adapter's block transfer (harddisc_emulator.c,
# hd_fiq_transfer): the real file, with the bus, the BeebSCSI engine and the
# platform stubbed.  The Beeb is a thread that reads and writes the data
# register the way ADFS does - REQ checked once, then a block of bytes back
# to back - and the FIQ callbacks run in that thread under the same lock
# the stubbed _disable_interrupts_cspr() takes, so a callback is atomic
# against the main loop's masked sections, as it is on the Pi.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/../cflags.sh"
SRC=${SRC_DIR:-$HERE/../..}
B=$(mktemp -d)
trap 'rm -rf "$B"' EXIT
mkdir -p "$B/rpi" "$B/BeebSCSI"
cp "$SRC"/harddisc_emulator.c "$SRC"/harddisc_emulator.h "$SRC"/config.h "$B/"
cp "$SRC"/rpi/*.h "$B/rpi/"
cp "$SRC"/BeebSCSI/*.h "$B/BeebSCSI/"
# The shared struct is at a fixed low address on the Pi; here the test owns it.
sed 's/^static Pi1MHz_t \* const Pi1MHz = (Pi1MHz_t \*) 0x100;/extern Pi1MHz_t * const Pi1MHz;/' \
   "$SRC"/Pi1MHz.h > "$B/Pi1MHz.h"
grep -q '^extern Pi1MHz_t \* const Pi1MHz;' "$B/Pi1MHz.h"
cp "$HERE"/test_hostadapter.c "$B/"
gcc -std=gnu2x -Wall -Wextra -Wno-unused-parameter -g -O1 -pthread \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$B" -o "$B/t" "$B/test_hostadapter.c" "$B/harddisc_emulator.c"
"$B/t"
