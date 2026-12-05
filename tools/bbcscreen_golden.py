#!/usr/bin/env python3
"""Record the golden screen memory for src/tests/bbcscreen from a real Master ROM.

For each case in src/tests/bbcscreen/golden/<case>.vdu (VDU bytes, decimal), run
the bytes on Beebium's Master 128 (MOS 3.20 ROM) from a BASIC program.  The
bytes are the stream the Pi sees: each of helper 2's reports (23,0,&FC/&FD,...)
is made on the Beeb as what it reports - an OSBYTE, an OSWORD &42, or a *SR
command.  Each case starts
from VDU 22,7,22,0 (on the Pi too), so both screens start cleared.  Then read back the
main screen memory [base, &8000), the shadow one (LYNNE), the CRTC start
address (&350/&351) and the screen on show (ACCCON bit 0), and write
golden/<case>.beeb.gz, <case>.lynne.gz and <case>.start ("start display").
src/tests/bbcscreen runs the same bytes through the Pi's own VDU code and checks
that bbc_screen_encode() of both buffers gives these bytes exactly, and that
the Pi shows the same screen.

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
    # helper 2's reports (23,0,&FC,type,ACCCON,5 bytes then 23,0,&FD,7 bytes
    # ..., as 6502code/shadowhooks.asm sends them) become what they report: an
    # OSBYTE -1,a,x; an OSWORD &42 -3,x,block; a *SR command -4,x,n,the n
    # characters after its "SR" - x = 1 if ACCCON X was set, which *FX108 sets
    # around it.  Type 3 (helper 2's Tube state) does nothing on the Beeb
    data, i, rep = [], 0, None
    def flush(rep):
        if rep is None:
            return []
        x = 1 if rep[1] & 4 else 0               # rep: type, ACCCON, payload
        if rep[0] == 2:
            return [-1, rep[2], rep[3]]
        if rep[0] == 10:
            return [-3, x] + rep[2:12]
        if rep[0] == 1:
            text = rep[2:rep.index(13, 2)]
            return [-4, x, len(text)] + text
        return []
    while i < len(vdu):
        if vdu[i:i + 2] == [23, 0] and i + 10 <= len(vdu) and vdu[i + 2] in (0xFC, 0xFD):
            if vdu[i + 2] == 0xFC:
                data += flush(rep)
                rep = []
            rep += vdu[i + 3:i + 10]
            i += 10
        else:
            data += flush(rep)
            rep = None
            data.append(vdu[i])
            i += 1
    data += flush(rep)
    # HIMEM below the screens, so BASIC's stack never lands in them; MODE 7 then
    # MODE 0 first, as src/tests/bbcscreen does on the Pi: both start cleared
    prog = ("5 HIMEM=&3000:VDU 22,7,22,0\n"
            "10 DIM K% 15:READ N%:FOR I%=1 TO N%:READ B%:IF B%<0 PROCx ELSE VDU B%\n"
            "15 NEXT\n20 REPEAT UNTIL FALSE\n"
            "30 DEF PROCx\n"
            "40 IF B%=-1 READ A%,X%:I%=I%+2:CALL &FFF4:ENDPROC\n"
            "50 READ Q%:I%=I%+1:IF Q% A%=108:X%=1:CALL &FFF4\n"
            "70 IF B%=-3 FOR J%=0 TO 9:READ T%:K%?J%=T%:NEXT:I%=I%+10:A%=&42:X%=K% AND 255:Y%=K% DIV 256:CALL &FFF1\n"
            "75 IF B%=-4 READ N%:C$=\"\":FOR J%=1 TO N%:READ T%:C$=C$+CHR$T%:NEXT:I%=I%+N%+1:OSCLI \"SR\"+C$\n"
            "80 IF Q% A%=108:X%=0:CALL &FFF4\n"
            "90 ENDPROC\n"
            "100 DATA " + str(len(data)) + "\n")
    for i in range(0, len(data), 20):
        prog += "%d DATA %s\n" % (101 + i // 20, ",".join(str(x) for x in data[i:i + 20]))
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
        mode = ram.read(0x355, 1)[0]                               # the MOS's MODE
        s = ram.read(0x350, 2)
        start = s[0] | (s[1] << 8)
        main = ram.read(BASE[mode], 0x8000 - BASE[mode])
        lynne = bbc.memory.region("lynne").peek.read(BASE[mode], 0x8000 - BASE[mode])
        display = bbc.memory.address.bus.read(0xFE34, 1)[0] & 1   # ACCCON D
    finally:
        bbc.close()
    for ext, data in ((".beeb.gz", main), (".lynne.gz", lynne)):
        with open(os.path.join(GOLD, name + ext), "wb") as f:
            f.write(gzip.compress(data, mtime=0))   # mtime 0: the same bytes record the same file
    open(os.path.join(GOLD, name + ".start"), "w").write("0x%04X %d\n" % (start, display))
    print("%s: MODE %d, start &%04X, shows %s; non-zero bytes: main %d, shadow %d" % (name, mode & 7, start,
          "shadow" if display else "main", sum(1 for b in main if b), sum(1 for b in lynne if b)))

names = sys.argv[1:] or sorted(f[:-4] for f in os.listdir(GOLD) if f.endswith(".vdu"))
for n in names:
    record(n)
