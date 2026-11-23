#!/usr/bin/env python3
"""Record the golden screen memory for src/tests/bbcscreen from a real Master ROM.

For each case in src/tests/bbcscreen/golden/<case>.vdu (VDU bytes, decimal), run
the bytes on Beebium's Master 128 (MOS 3.20 ROM) from a BASIC program, then read
back the screen memory [base, &8000) and the CRTC start address (&350/&351) and
write golden/<case>.beeb.gz (the bytes) and golden/<case>.start (the address).
src/tests/bbcscreen runs the same bytes through the Pi's own VDU code and checks
that bbc_screen_encode() gives these bytes exactly.

Needs Beebium (beebium.client) and basictool.  Only needed to add or re-record
cases; the host test itself uses the recorded files.

  tools/bbcscreen_golden.py [case ...]
"""
import gzip, os, subprocess, sys
from beebium.client import Beebium

HERE = os.path.dirname(os.path.abspath(__file__))
GOLD = os.path.join(HERE, "..", "src", "tests", "bbcscreen", "golden")
SERVER = os.environ.get("BEEBIUM_SERVER", "/root/beebium/beebium-server-0.22.1-linux-amd64")
PRESET = os.path.join(SERVER, "share/beebium/presets/master-128.beebium-preset")
BASICTOOL = os.environ.get("BASICTOOL", "/mnt/c/Archlinux/basictool/basictool")
BASE = {0: 0x3000, 1: 0x3000, 2: 0x3000, 3: 0x4000, 4: 0x5800, 5: 0x5800, 6: 0x6000}

def record(name):
    vdu = [int(x) for x in open(os.path.join(GOLD, name + ".vdu")).read().split()]
    assert vdu[0] == 22
    mode = vdu[1]
    prog = ("10 READ N%:FOR I%=1 TO N%:READ B%:VDU B%:NEXT\n20 REPEAT UNTIL FALSE\n"
            "100 DATA " + str(len(vdu)) + "\n")
    for i in range(0, len(vdu), 20):
        prog += "%d DATA %s\n" % (101 + i // 20, ",".join(str(x) for x in vdu[i:i + 20]))
    tok = subprocess.run([BASICTOOL, "-t", "-", "-"], input=prog.encode(), capture_output=True, check=True).stdout
    bbc = Beebium.launch(server=SERVER, variant="master-128", preset=PRESET)
    try:
        bbc.system.set_speed_multiplier(0)
        bbc.run_for_emulated_seconds(3)
        bbc.memory.address.bus.write(bbc.basic.get_page() * 256, tok)
        bbc.basic.type_and_enter("OLD")
        bbc.basic.wait_for_prompt(timeout=5)
        bbc.basic.type_and_enter("RUN")
        bbc.run_for_emulated_seconds(6)
        ram = bbc.memory.region("main_ram").peek
        s = ram.read(0x350, 2)
        start = s[0] | (s[1] << 8)
        data = ram.read(BASE[mode], 0x8000 - BASE[mode])
    finally:
        bbc.close()
    with open(os.path.join(GOLD, name + ".beeb.gz"), "wb") as f:
        f.write(gzip.compress(data, mtime=0))   # mtime 0: the same bytes record the same file
    open(os.path.join(GOLD, name + ".start"), "w").write("0x%04X\n" % start)
    print("%s: MODE %d, start &%04X, %d bytes, %d non-zero" % (name, mode, start, len(data), sum(1 for b in data if b)))

names = sys.argv[1:] or sorted(f[:-4] for f in os.listdir(GOLD) if f.endswith(".vdu"))
for n in names:
    record(n)
