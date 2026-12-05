#!/bin/sh
# helper 2's hooks (6502code/shadowhooks.asm) are copied to the page OSHWM
# gives them, at the same offset, and every operand naming that page moved
# there from SH_RELOC_TABLE.  Assemble them at two bases a page apart and
# check that the bytes which differ are exactly the table's - an operand left
# out would jump into the wrong page on the Beeb.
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
SAVE "$B/sh$base.bin", sh_start, sh_end
ORG &3000
.table SH_RELOC_TABLE
SAVE "$B/shtable$base.bin", table, P%
ASSERT P% - table = SH_NRELOC
ASM
   (cd "$B" && "$beebasm" -i "img$base.asm" >/dev/null)
done
python3 - "$B" <<'PY'
import sys
b = sys.argv[1]
a, c = open(b + "/sh2005.bin", "rb").read(), open(b + "/sh2105.bin", "rb").read()
table = sorted(open(b + "/shtable2005.bin", "rb").read())
diff = [i for i in range(len(a)) if a[i] != c[i]]
bad = [i for i in diff if c[i] != a[i] + 1 or a[i] != 0x20]
ok = diff == table and not bad and len(set(table)) == len(table)
print("%s hooks image %d bytes, %d relocations, %d differing bytes%s" % ("PASS" if ok else "FAIL", len(a), len(table), len(diff),
      "" if ok else ": missing %s, extra %s, not a page %s" % (sorted(set(diff) - set(table)), sorted(set(table) - set(diff)), bad)))
sys.exit(0 if ok else 1)
PY
