#!/bin/sh -e
# Host test of the BBC screen-memory codec (src/framebuffer/bbcscreen.c): the Pi's
# own VDU code, encoded, against main and shadow screen memory recorded from a real Master ROM
# (tools/bbcscreen_golden.py, Beebium), and a decode/encode round trip.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/../cflags.sh"
SRC=${SRC_DIR:-$HERE/../..}
ROOT=$SRC/..
B=$(mktemp -d)
trap 'rm -rf "$B"' EXIT
D=$SRC/framebuffer
gcc -O1 -g -Wall -Wno-int-to-pointer-cast -Wno-pointer-to-int-cast -I"$D" -I"$SRC" -o "$B/t" \
    "$HERE/test_bbcscreen.c" "$ROOT/tools/vdutest/stubs.c" \
    "$D/framebuffer.c" "$D/screen_modes.c" "$D/primitives.c" "$D/fonts.c" "$D/teletext.c" "$D/bbcscreen.c" "$D/swrmirror.c" -lm
cases=""
for v in "$HERE"/golden/*.vdu; do
   c=$(basename "$v" .vdu)
   cp "$v" "$HERE/golden/$c.start" "$B/"
   gzip -dc "$HERE/golden/$c.beeb.gz" > "$B/$c.beeb"
   gzip -dc "$HERE/golden/$c.lynne.gz" > "$B/$c.lynne"
   cases="$cases $c"
done
(cd "${DUMP_DIR:-$B}" && "$B/t" "$B" $cases)
