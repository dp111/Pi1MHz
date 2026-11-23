#!/bin/sh
# helper 2's hook page (6502code/shadowhooks.asm) is copied to whatever page
# OSHWM gives it, at the same offset, and every operand naming its own page
# moved there from SH_RELOC_TABLE.  Assemble it at two bases a page apart and
# check that the bytes which differ are exactly the table's - an operand left
# out of the table would jump into the wrong page on the Beeb.
# Needs beebasm (BEEBASM, PATH, or the in-tree clone ../beebasm).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$HERE/../../..
beebasm=${BEEBASM:-}
if [ -z "$beebasm" ]; then
   if command -v beebasm >/dev/null 2>&1; then beebasm=beebasm
   elif [ -x "$ROOT/../beebasm/beebasm" ]; then beebasm=$ROOT/../beebasm/beebasm
   else echo "shadowhooks: no beebasm, skipped"; exit 0; fi
fi
B=$(mktemp -d)
trap 'rm -rf "$B"' EXIT
for base in 2005 2105; do
   cat > "$B/img$base.asm" <<ASM
newoswrch = &FCA0
SHADOW_TEST = 0
IMG_BASE = &$base
INCLUDE "$ROOT/6502code/shadowhooks.asm"
SAVE "$B/img$base.bin", sh_start, sh_end
ORG &3000
.table SH_RELOC_TABLE
SAVE "$B/table$base.bin", table, P%
ASM
   (cd "$B" && "$beebasm" -i "img$base.asm" >/dev/null)
done
python3 - "$B" <<'PY'
import sys
b = sys.argv[1]
a, c = open(b + "/img2005.bin", "rb").read(), open(b + "/img2105.bin", "rb").read()
table = sorted(open(b + "/table2005.bin", "rb").read())
diff = [i for i in range(len(a)) if a[i] != c[i]]
bad = [i for i in diff if (a[i], c[i]) != (0x20, 0x21)]
ok = diff == table and not bad and len(set(table)) == len(table)
print("%s image %d bytes, %d relocations, %d differing bytes%s" % ("PASS" if ok else "FAIL", len(a), len(table), len(diff),
      "" if ok else ": missing %s, extra %s, not the page %s" % (sorted(set(diff) - set(table)), sorted(set(table) - set(diff)), bad)))
sys.exit(0 if ok else 1)
PY
