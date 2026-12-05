#!/usr/bin/env python3
"""Record end-to-end golden cases for src/tests/bbcscreen from helper 2's own hooks.

Helper 2's hooks (6502code/shadowhooks.asm, built with SHADOW_TEST=1 so each
byte for the Pi goes to a capture routine instead of the Pi's port) run on
Beebium's Master 128 (MOS 3.20) with BYTEV, WORDV and CLIV hooked as helper 2
hooks them, and WRCHV hooked into the same capture, as the redirector sends
every OSWRCH byte to the Pi.  A BASIC program then draws, switches screens and
copies them to and from sideways RAM.  The capture is exactly the stream the
Pi would get: it is written as golden/<case>.vdu, with the Beeb's main and
shadow screen memory, CRTC start and screen on show, as bbcscreen_golden.py
writes them.  src/tests/bbcscreen then checks the Pi turns that stream into
the Beeb's screens.

Needs Beebium, beebasm and basictool.  tools/shadowhooks_golden.py [case ...]
"""
import gzip, os, re, subprocess, sys, tempfile
from beebium.client import Beebium

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, "..")
GOLD = os.path.join(ROOT, "src", "tests", "bbcscreen", "golden")
SERVER = os.environ.get("BEEBIUM_SERVER", "/root/beebium/beebium-server-0.22.1-linux-amd64")
PRESET = os.path.join(SERVER, "share/beebium/presets/master-128.beebium-preset")
BASICTOOL = os.environ.get("BASICTOOL", "/mnt/c/Archlinux/basictool/basictool")
BEEBASM = os.environ.get("BEEBASM", os.path.join(ROOT, "..", "beebasm", "beebasm"))
BASE = {0: 0x3000, 1: 0x3000, 2: 0x3000, 3: 0x4000, 4: 0x5800, 5: 0x5800, 6: 0x6000}
CAP, CAP_END = 0x1500, 0x2F00          # the capture, below HIMEM's &3000... and above the images
IMG_PAGE = 0x13                        # the hooks' page: BASIC's HIMEM goes below

ASM = r'''
newoswrch = &FCA0
SHADOW_TEST = 1
IMG_BASE = &%02X05
INCLUDE "%s"
SAVE "img.bin", sh_start, sh_end
PRINT "chain", ~sh_chain_cli, ~sh_chain_byte, ~sh_chain_word
PRINT "entries", ~sh_cli, ~sh_byte, ~sh_word
ORG &0A00
.cap                        ; the byte in A, kept with X, Y and the flags
    PHP
    PHA
    LDA capst+2
    CMP #&%02X
    BCS full
    PLA
.capst
    STA &%04X
    INC capst+1
    BNE capd
    INC capst+2
.capd
    PLP
    RTS
.full
    PLA
    PLP
    RTS
.wrch                       ; WRCHV: to the capture, then on
    JSR cap
.wrold
    JMP &FFFF
SAVE "cap.bin", cap, P%%
PRINT "labels", ~capst, ~wrold, ~wrch
''' % (IMG_PAGE, os.path.join(ROOT, "6502code", "shadowhooks.asm"), CAP_END >> 8, CAP)

CASES = {
 # draw both screens, switch them, save the shadow one to SWR, overdraw it,
 # restore it (a bank by letter, a command in lower case), scroll the drawn one (the hidden one turns over), OSWORD &42
 "h1_hooks": r'''
10 VDU 22,129
20 GCOL0,1:MOVE 100,100:DRAW 900,700:PRINT TAB(2,2)"SHADOW SCREEN"
30 *FX113,1
40 *FX112,1
50 GCOL0,2:MOVE 0,500:DRAW 1200,200:PRINT TAB(5,10)"MAIN SCREEN";
60 *FX112,2
70 *FX108,1
80 *SRWRITE 3000 +4000 8000 4
90 *SRWRITE 7000 +1000 8000 5
100 *FX108,0
110 CLS:PRINT "OVERDRAWN":GCOL0,3:MOVE 300,300:DRAW 700,900
120 *FX108,1
130 *SRREAD 3000 +4000 8000 W
140 *srread 7000 +1000 8000 5
150 *FX108,0
160 FOR I%=1 TO 40:PRINT "LINE ";I%:NEXT
170 DIM B% 12:?B%=&80:B%!1=&FFFF3000:B%?5=0:B%?6=&28:B%?7=6:B%?8=0:B%?9=&80
180 A%=&42:X%=B% AND 255:Y%=B% DIV 256:CALL &FFF1
190 *FX113,2
200 REPEAT UNTIL FALSE
''',
 # MODE 0 non-shadow, OSBYTE 114 for the next MODE, then a shadow MODE 3 by it
 "h2_fx114_gap": r'''
10 VDU 22,0
20 PRINT "MAIN IN MODE 0":GCOL0,1:MOVE 0,0:DRAW 1279,1023
30 *FX114,0
40 VDU 22,3
50 FOR I%=1 TO 30:PRINT "SHADOW MODE 3 LINE ";I%:NEXT
60 *FX112,1
70 PRINT "NOW MAIN"
80 *FX114,1
90 REPEAT UNTIL FALSE
''',
 # G3 as typed on the bench: the program draws, then the rest is typed at the
 # prompt, so its echoes go into the shadow screen until *FX112,1
 "h4_typed_g3": (r'''
10 VDU 22,129
20 PRINT TAB(0,0)"TOP OF SHADOW";TAB(0,30)"ROW 30 OF SHADOW":MOVE 0,0:DRAW 1279,1023:END
30 FOR I%=1 TO 40:PRINT "MAIN LINE ";I%:NEXT:END
''', ["*FX113,1", "*FX112,1", "GOTO 30", "*FX113,2"]),
 # OSBYTE 113/112 made while VDU 21 has the drivers off: the Beeb's screens
 # still switch, so the Pi must act on the reports
 "h5_vdu21_osbyte": r'''
10 VDU 22,129
20 PRINT "SHADOW":MOVE 0,0:DRAW 1279,1023
30 *FX112,1
40 PRINT "MAIN":MOVE 0,1023:DRAW 1279,0
50 VDU 21
60 *FX113,1
70 *FX112,2
80 VDU 6
90 PRINT "BACK IN SHADOW"
100 REPEAT UNTIL FALSE
''',
 # G3 on the bench: draw the shadow screen, show and draw main, scroll it 40
 # lines (the hidden shadow screen turns over), then show shadow again
 "h3_hidden_scroll": r'''
10 VDU 22,129
20 PRINT TAB(0,0)"TOP OF SHADOW";TAB(0,30)"ROW 30 OF SHADOW":MOVE 0,0:DRAW 1279,1023
30 *FX113,1
40 *FX112,1
50 FOR I%=1 TO 40:PRINT "MAIN LINE ";I%:NEXT
60 *FX113,2
70 REPEAT UNTIL FALSE
''',
 # the *SR forms the Pi reads from the text: the <end> form (exclusive), an
 # abbreviation only one name starts, lower case, spaces and *s before it
 "h8_sr_forms": r'''
10 VDU 22,129
20 GCOL0,1:MOVE 0,0:DRAW 1279,1023:PRINT TAB(3,3)"SHADOW BEFORE";TAB(0,31)"LAST ROW"
30 *FX108,1
40 *SRW. 3000 7000 8000 4
50 *SRWRITE 7000 8000 8000 5
60 *FX108,0
70 CLS:PRINT "OVERDRAWN":GCOL0,2:MOVE 0,1023:DRAW 1279,0
80 *FX108,1
90 OSCLI "  **srread 3000 7000 8000 4"
100 *SRREAD 7000 +1000 8000 5
110 *FX108,0
120 REPEAT UNTIL FALSE
''',
 # Domesday's message box (kernel G421/G464, from the disassembly): with
 # shadow on show, save its first &500 bytes to SWR pseudo-address 0 under
 # OSBYTE 108,1, draw the box over them, restore them the same way
 "h6_domesday_box": r'''
10 VDU 22,129
20 *SRDATA 4
30 GCOL0,1:MOVE 0,1023:DRAW 1279,0:PRINT TAB(0,0)"DOMESDAY TOP ROW";TAB(3,1)"SECOND ROW":GCOL0,2:MOVE 0,980:DRAW 1279,1000
40 *FX108,1
50 *SRWRITE FFFF3000 +500 0000
60 *FX108,0
70 GCOL0,3:FOR Y%=960 TO 1023 STEP 4:MOVE 0,Y%:DRAW 1279,Y%:NEXT:PRINT TAB(2,0)"QUERY IS BLANK"
80 *FX108,1
90 *SRREAD FFFF3000 +500 0000
100 *FX108,0
110 REPEAT UNTIL FALSE
''',
 # Domesday's map save and restore (MAPPROC G727/G728, kernel G461): the
 # map is copied main -> shadow in chunks through SWR by OSWORD &42 with
 # pseudo addressing (flags &C0 out, &40 back), OSBYTE 108 paging the
 # source and destination in; a linked item overdraws main; on return
 # shadow is shown, copied back to main, and main shown again
 "h7_domesday_map": r'''
10 VDU 22,129
20 *SRDATA 4
30 *SRDATA 5
40 *FX112,1
50 *FX113,1
60 DIM B% 12
70 GCOL0,1:FOR I%=0 TO 1279 STEP 64:MOVE I%,0:DRAW 1279-I%,1023:NEXT:PRINT TAB(5,5)"THE MAP";TAB(1,30)"BOTTOM OF MAP"
80 *FX112,2
90 PRINT TAB(0,0)"SAVED MAP"
100 *FX112,1
110 PROCcopy(0,1)
120 *FX108,0
130 CLS:GCOL0,2:MOVE 0,0:DRAW 1279,1023:PRINT "A LINKED PHOTO"
140 *FX113,2
150 PROCcopy(1,0)
160 *FX113,1
170 *FX108,0
180 REPEAT UNTIL FALSE
190 DEF PROCcopy(S%,D%):LOCAL O%,N%
200 FOR O%=0 TO &4AFF STEP &1000:N%=&1000:IF O%+N%>&4B00 N%=&4B00-O%
210 A%=108:X%=S%:CALL &FFF4:PROCw(&C0,O%,N%)
220 A%=108:X%=D%:CALL &FFF4:PROCw(&40,O%,N%)
230 NEXT:ENDPROC
240 DEF PROCw(F%,O%,N%):?B%=F%:B%!1=&FFFF3000+O%:B%?5=N% AND 255:B%?6=N% DIV 256:B%?7=0:B%?8=O% AND 255:B%?9=O% DIV 256
250 A%=&42:X%=B% AND 255:Y%=B% DIV 256:CALL &FFF1:ENDPROC
''',
}

def peekw(m, a):
    d = m.peek.read(a, 2)
    return d[0] | (d[1] << 8)

def record(name, prog, img, cap, chain, labels):
    typed = []
    if isinstance(prog, tuple):          # (program, lines typed at the prompt after it)
        prog, typed = prog
    # HIMEM below the hooks; MODE 0 first, so the main screen starts clear (the
    # MODE 7 the machine starts in leaves spaces at &7C00 a shadow MODE keeps).
    # Then what helper 2 does once the hooks are in (6502code.asm, page 26): OSBYTE
    # 114 read and put back, OSBYTE 112 and 113 as they stand (MODE 7: main).
    prog = ("5 HIMEM=&%X00:VDU 22,0\n" % IMG_PAGE +
            "6 A%=114:X%=0:O%=(USR(&FFF4) AND &FF00) DIV 256:A%=114:X%=O%:CALL &FFF4\n"
            "7 A%=112:X%=1:CALL &FFF4:A%=113:X%=1:CALL &FFF4\n" + prog.strip() + "\n")
    tok = subprocess.run([BASICTOOL, "-t", "-", "-"], input=prog.encode(), capture_output=True, check=True).stdout
    b = Beebium.launch(server=SERVER, variant="master-128", preset=PRESET)
    try:
        b.system.set_speed_multiplier(0)
        b.run_for_emulated_seconds(3)
        bus = b.memory.address.bus
        m = b.memory.region("main_ram")
        bus.write(IMG_PAGE * 256 + 5, img)
        bus.write(0x0A00, cap)
        bus.write(b.basic.get_page() * 256, tok)
        b.basic.type_and_enter("OLD")
        b.run_for_emulated_seconds(1)
        # hook as helper 2 does: each old vector into its hook's JMP, the vector
        # to the hook; and WRCHV into the capture
        hooks = {0x208: (chain[0], "sh_cli"), 0x20A: (chain[1], "sh_byte"), 0x20C: (chain[2], "sh_word")}
        for vec, (jmp, _) in hooks.items():
            old = peekw(m, vec)
            bus.write(jmp + 1, bytes([old & 255, old >> 8]))
        oldw = peekw(m, 0x20E)
        bus.write(labels["wrold"] + 1, bytes([oldw & 255, oldw >> 8]))
        for vec, entry in ((0x208, labels["sh_cli"]), (0x20A, labels["sh_byte"]), (0x20C, labels["sh_word"]),
                           (0x20E, labels["wrch"])):
            bus.write(vec, bytes([entry & 255, entry >> 8]))
        b.basic.type_and_enter("RUN")
        b.run_for_emulated_seconds(8)
        for line in typed:
            b.basic.type_and_enter(line)
            b.run_for_emulated_seconds(4)
        end = peekw(m, labels["capst"] + 1)
        stream = m.peek.read(CAP, end - CAP)
        mode = m.peek.read(0x355, 1)[0]
        s = m.peek.read(0x350, 2)
        start = s[0] | (s[1] << 8)
        main = m.peek.read(BASE[mode], 0x8000 - BASE[mode])
        lynne = b.memory.region("lynne").peek.read(BASE[mode], 0x8000 - BASE[mode])
        display = bus.read(0xFE34, 1)[0] & 1
    finally:
        b.close()
    if end >= CAP_END:
        sys.exit("%s: the capture filled up" % name)
    open(os.path.join(GOLD, name + ".vdu"), "w").write(" ".join(str(x) for x in stream) + "\n")
    for ext, data in ((".beeb.gz", main), (".lynne.gz", lynne)):
        with open(os.path.join(GOLD, name + ext), "wb") as f:
            f.write(gzip.compress(data, mtime=0))
    open(os.path.join(GOLD, name + ".start"), "w").write("0x%04X %d\n" % (start, display))
    reports = sum(1 for i in range(0, len(stream) - 2) if stream[i] == 23 and stream[i + 1] == 0 and stream[i + 2] == 0xFC)
    print("%s: %d bytes captured, %d reports; MODE %d, start &%04X, shows %s; non-zero: main %d, shadow %d" % (
        name, len(stream), reports, mode, start, "shadow" if display else "main",
        sum(1 for x in main if x), sum(1 for x in lynne if x)))

def main():
    with tempfile.TemporaryDirectory() as d:
        open(os.path.join(d, "t.asm"), "w").write(ASM)
        out = subprocess.run([BEEBASM, "-i", "t.asm"], cwd=d, capture_output=True, text=True, check=True).stdout
        img = open(os.path.join(d, "img.bin"), "rb").read()
        cap = open(os.path.join(d, "cap.bin"), "rb").read()
    chain = entries = labels = None
    for line in out.splitlines():          # e.g. "chain&13AC &1328 &1348"
        m = re.match(r"(chain|entries|labels)\s*(.*)", line)
        if not m:
            continue
        v = [int(x, 16) for x in re.findall(r"&([0-9A-Fa-f]+)", m.group(2))]
        if m.group(1) == "chain":
            chain = v
        elif m.group(1) == "entries":
            entries = v
        else:
            labels = dict(zip(("capst", "wrold", "wrch"), v))
    if not (chain and entries and labels):
        sys.exit("beebasm did not print the labels:\n" + out)
    labels.update(zip(("sh_cli", "sh_byte", "sh_word"), entries))
    names = sys.argv[1:] or sorted(CASES)
    for n in names:
        record(n, CASES[n], img, cap, chain, labels)

main()
