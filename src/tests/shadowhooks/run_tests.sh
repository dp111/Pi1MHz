#!/bin/sh
# helper 2's two pages - the hooks (6502code/shadowhooks.asm) and the *SR
# parser above them (shadowsr.asm) - are copied to the pages OSHWM gives them,
# at the same offset, and every operand naming either page moved there from
# SH_RELOC_TABLE / SR_RELOC_TABLE.  Assemble them at two bases a page apart
# and check that the bytes which differ in each image are exactly its table's
# - an operand left out would jump into the wrong page on the Beeb.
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
for base in 2005 2105; do   # the hooks at &2005 / &2105, the parser a page above
   cat > "$B/img$base.asm" <<ASM
newoswrch = &FCA0
SHADOW_TEST = 0
IMG_BASE = &$base
INCLUDE "$ROOT/6502code/shadowhooks.asm"
INCLUDE "$ROOT/6502code/shadowsr.asm"
SAVE "$B/sh$base.bin", sh_start, sh_end
SAVE "$B/sr$base.bin", sr_start, sr_end
ORG &3000
.table SH_RELOC_TABLE
SAVE "$B/shtable$base.bin", table, P%
ORG &3100
.table2 SR_RELOC_TABLE
SAVE "$B/srtable$base.bin", table2, P%
ASM
   (cd "$B" && "$beebasm" -i "img$base.asm" >/dev/null)
done
python3 - "$B" <<'PY'
import sys
b = sys.argv[1]
fail = 0
for img in ("sh", "sr"):
    a, c = open(b + "/%s2005.bin" % img, "rb").read(), open(b + "/%s2105.bin" % img, "rb").read()
    table = sorted(open(b + "/%stable2005.bin" % img, "rb").read())
    diff = [i for i in range(len(a)) if a[i] != c[i]]
    bad = [i for i in diff if c[i] != a[i] + 1 or a[i] not in (0x20, 0x21, 0x22)]
    ok = diff == table and not bad and len(set(table)) == len(table)
    fail += not ok
    print("%s %s image %d bytes, %d relocations, %d differing bytes%s" % ("PASS" if ok else "FAIL", img, len(a), len(table), len(diff),
          "" if ok else ": missing %s, extra %s, not a page %s" % (sorted(set(diff) - set(table)), sorted(set(table) - set(diff)), bad)))
sys.exit(1 if fail else 0)
PY
