STATUS (2026-11-24): BUILT on branch shadow-screens (worktree
../Pi1MHz-shadow), host-tested against the MOS 3.20 ROM and HW-tested on a
Master (with and without a Tube) - see "As built" below, which supersedes
sections 1-5 where they differ (the push, the chunked records and the
23,0,254 state command were replaced).  2026-11-24: pseudo addressing
followed; *SRREAD/*SRWRITE read on the Beeb (shadowsr.asm), so no command
text goes to the Pi; helper 2 takes two pages at OSHWM, and its own helper
pages are 48-52.  2026-12-05 (branch shadow-1b): back to one page at OSHWM -
the CLI hook sends the text of *SR commands only, the Pi reads it (every
form), and each report is whole VDU 23s; shadowsr.asm is gone, helper 2's
pages are 48-51.  See "One page again" below.  Domesday on hardware: D1, D2 and the National A
bookmark (D5's mechanism) PASS, each with a V1.42 control, and S5 passes -
see "Domesday on hardware" below; D4 (City disc) runs through FINSTAT.
Not yet: MODE 7 shadow (G5).  The start-up copy stays the character copy
(owner, 2026-11-24: called from boot nearly always).  Earlier statuses:
IN PROGRESS (2026-11-23), PLAN ONLY (2026-11-22).
Every claim about the Master's MOS below is INFERRED unless marked MEASURED.
Trigger: the Domesday session's trace,
`/mnt/e/domsday_scratch/natfiles/pi1mhz_screen_copy_note.md` (from disassembly,
not hardware).

## Emulator results (2026-11-23)

Scripts in the session scratchpad (`shadow/s1_beebjit.py`, `bmrun.py`,
`s2m.bas`, `s4.py`).  MEASURED on the emulators named; the real Master is
still to confirm them.

**S1 - the selection rule** (beebjit -master, MOS 3.20; ACCCON &FE34 read
from BASIC after each step: D bit 0 = CRTC shows shadow, E bit 1 = VDU draws
shadow):

| step | result |
|---|---|
| MODE 0..7 | D=0 E=0 (with OSBYTE 114 at its default 1) |
| MODE 128..135 | D=1 E=1 |
| OSBYTE 114,0 | no change now; the next MODE 0..7 is shadow (D=1 E=1) and stays so until 114,1 |
| OSBYTE 112,1 / 2 / 0 | E = main / shadow / the mode's default; D unchanged |
| OSBYTE 113,1 / 2 / 0 | D = main / shadow / the mode's default; E unchanged |
| any MODE | resets 112 and 113 to 0 (both directions checked) |

So: `mode_shadow = (n >= 128) || (osbyte114 == 0)` latched at each MODE n,
`v112 = v113 = 0` at each MODE, `draw = v112 ? v112 == 2 : mode_shadow`,
`display = v113 ? v113 == 2 : mode_shadow`.

**S2 - *SRREAD does not use WORDV** (Beebium master-128): a WORDV hook
counting all calls and &42 calls saw 0 and 0 through *SRWRITE 3000 +100 8000 4,
*SRREAD 3000 +100 8000 4 and *SRREAD FFFE3000 +100 8000 4, and 1 call for
BASIC's TIME (OSWORD 1, the positive control).  The redirector needs a CLIV
hook for *SRREAD; the WORDV hook stays for programs that call OSWORD &42.
(beebjit hangs in *SRWRITE: "unimplemented write of TUBE region" - an
emulator gap, not a MOS behaviour.)

**S4 - OSHWM is writable** (Beebium master-128): OSBYTE 180 with X=&0F,
Y=0 moved OSHWM from &0E to &0F, and *BASIC then came up with PAGE=&F00.
That BREAK resets it was not read back (Beebium's screen read came back
empty after BREAK).

**Which screen *SRWRITE reads** (Beebium master-128, no Tube; distinct
patterns poked into main RAM and LYNNE at &3000, bank 4 read back after
each command):

| command | ACCCON X (OSBYTE 108) | copied from |
|---|---|---|
| *SRWRITE FFFF3000 / FFFE3000 / FFFD3000 / 3000 +10 8000 4 | 0 | main |
| the same four | 1 | shadow |

The address's high word does not pick the screen - the INFERRED "&FFFE =
shadow" in section 3 is wrong.  ACCCON X alone does.  (With a Tube the high
word still says I/O processor or second processor - INFERRED, untested.)

**More, 2026-11-23 evening (Beebium master-128, MOS 3.20; each a fresh
machine; all now golden cases in src/tests/bbcscreen):**

- *OSWORD &42 direction*: +0 bit 7 set copies host -> SWR, clear SWR -> host
  (main AA.., bank 11..: F=&80 left both AA, F=&00 both 11).  Bit 6
  (pseudo) with a bank in +7 is "Illegal parameter".  The earlier "every
  flag reads" came from reusing one machine across runs.
- *\*SRWRITE/\*SRREAD arguments*: the end address is exclusive; W-Z are
  banks 4-7; with no bank (pseudo addressing) and no *SRDATA it is
  "Illegal parameter"; a copy past &BFFF stops there; numbers are hex with
  no '&' ("&3000" is "Bad command"); "3000+10" needs no space; names match
  in any case; SRW. and SRWRI. work, SR. is "Bad name".
- *The CRTC start*: a full-screen text scroll moves it a row each way; a
  full-screen CLS and a MODE (the same one too) put it back to the base;
  CLG, VDU 5 + VDU 12 and a text window's scroll leave it.  The screen not
  drawn into keeps its bytes, so its picture moves with the start.
- *MODEs 3 and 6*: 16 KB / 8 KB hold 25 rows of 640 / 320 and 384 / 192
  bytes more, off the picture; a scroll brings them into view, and a
  *SRWRITE of the screen saves them.

## One page again (2026-12-05, branch shadow-1b)

Supersedes the two-page Beeb side of "As built" below.  One resident page
at OSHWM (OSHWM and an empty BASIC's PAGE up by &100), the hooks in
shadowhooks.asm, 213 bytes, relocated from SH_RELOC_TABLE (19 high bytes):

- BYTEV (OSBYTE 112-114) and WORDV (OSWORD &42) report as before; CLIV
  reports only a command whose first two letters, after spaces and `*`s,
  are SR (any case): the text after them, to and with its CR.  The Pi reads
  it (swr_mirror_cli, restored from 9a588790^ and taking the text after
  "SR"): READ/WRITE in every form - full or abbreviated, +<length> or
  <end>, a hex or W-Z bank or none (pseudo); LOAD forgets every bank; DATA,
  ROM, SAVE change nothing; an abbreviation two names start, or a READ/WRITE
  it cannot read, is lost track; other ROMs' SR... commands are ignored.
- Each report is whole VDU 23s, because the Pi's VDU queue frames commands
  by length (vdu_fiq_put, and the copy cursor's insertion): VDU
  23,0,&FC,type,ACCCON and the payload's first 5 bytes, then VDU 23,0,&FD
  and the next 7, as many as it takes; the last one's rest is whatever
  follows.  Types: 1 *SR text (to its CR), 2 OSBYTE (A, X), 3 Tube, 10
  OSWORD &42 block - a binary type is its length.  The Tube flag is no
  longer in every report: helper 2 (page 51) sends type 3 once per run, its
  payload the byte OSBYTE 234 reads (&27A), through the hooks' own
  sh_report.  An OSBYTE report is 1 VDU 23 (was 4), OSWORD &42 2 (was 12),
  `*SRREAD 3000 +10 8000 4` 4.
- A report made inside a *SR command would move the CLI hook's sh_src; MOS
  3.20 makes none (MEASURED: *SRREAD does not go through WORDV) and 3.50
  none by its source (sram_utils.s65).
- Helper pages: 48 the image and its copy loop, 49 the relocation and the
  vectors, 50 soft BREAK / again / messages, 51 the state, the MODE and the
  redirector (page 49 had no room for the Tube report: split).  The just-
  put-in flag crosses from 49 to 51 in C.  HELPER_PAGES 52.  The signature
  helper 2 finds the hooks by is their first three bytes (CMP #112, BCC).

Tests: src/tests/shadowhooks (one image, 19 relocations), h1-h7 re-recorded
from the new hooks with screens byte-identical, h8_sr_forms new (<end>
form, *SRW., lower case after spaces and `*`s), s* and w* streams converted
to the new reports with screens byte-identical when re-recorded from the
Master ROM (tools/bbcscreen_golden.py, which now also replays *SR text),
mirror unit checks for the text.  Controls: the Pi ignoring text reports
fails h1, h6, h8; ignoring &FD packets fails h1, h6-h8, w1-w5.  Hardware,
the hooks alone (2026-12-05, Master OS 3.20, k0-folder Pi, /vdulog): every
report whole VDU 23s as above; control with the old hooks gave the old
one-byte-per-VDU-23 format.  Then the whole of it (2026-12-05, Zero W +
Master OS 3.20, no Tube, kernel V1.42-2-gc5996be-dirty.59017509 by
kernel.now, this 6502code.bin): CTRL-BREAK installs at OSHWM &E00, PAGE
&F00, WRCHV &FCA0; the Tube report then OSBYTE 114 x2, the MODE, 112, 113
in /vdulog.  In shadow MODE 1, a screen saved by `*SRW. 3000 7000 8000 4`
and restored by ` *srread 3000 7000 8000 4` shows the saved screen on HDMI;
control, the V1.42-1 build with the two-page hooks: the same commands leave
OVERDRAWN on HDMI (its +<length> form restores, so the copy itself works).
The +<length> form restores on the new build too; *FX113,1/2 switch the
screen on show; a soft BREAK reuses the page (PAGE &F00 kept) and puts the
hooks and redirector back.  Found on the way: page 51 first JSRed into
sh_report with its pushes under the return address, so sh_report's RTS went
astray (MEASURED: the Tube report, then nothing; the Master came up at the
* prompt) - it now JSRs a routine that pushes and JMPs.

## As built (2026-11-24)

**Pi** (src/framebuffer):
- bbcscreen.c: screen bytes <-> the overlay's pixels for MODEs 0-6, and the
  CRTC start moves (bbc_screen_move_start/move_tail) for MODEs 3/6, whose
  screen memory has 384/192 bytes off the picture.
- screen_modes.c: fb = the draw buffer; fb_buf[0] main, fb_buf[1] shadow made
  on demand (MODEs 0-6); the display switch is a deferred y_ptr write
  (screen_set_RGB_buffer, through plane_mark).  The CRTC start is tracked:
  a full-screen text scroll moves it a row, a full-screen CLS or a MODE puts
  it back; the screen not drawn into moves with it.  fb_screen_get/put give
  screen memory as bytes (pixels + tail).  A MODE that re-makes the buffers
  puts back the screen it does not draw into (fb_screens_keep/restore).
- framebuffer.c: the reports, VDU 23,0,&FC,type then VDU 23,0,&FD,byte...
  (one byte per VDU 23): type (bit 7: Tube), ACCCON, then OSBYTE A,X (3)
  or an OSWORD &42 block (2: from OSWORD &42, or *SRREAD/*SRWRITE as the
  hooks read them).  OSBYTE 112-114 set the selection (rule S1); the blocks
  feed the mirror.  Nothing changes until the first report arrives.
- swrmirror.c: 16 banks of BBC bytes with a known bit each; host->SWR
  encodes from a screen, SWR->host decodes into one; pseudo addressing in a
  fixed place of its own; a copy cut short forgets.

**Beeb** (6502code): helper 2 = page 2 and pages 48-52 (SH_PG_*, at the
end of the image so the low numbers stay free for helpers to come).  Two
resident pages at OSHWM: the hooks (shadowhooks.asm, 200 bytes) and above
them the *SR parser (shadowsr.asm, 242 bytes; its block and counters in
the hooks' page), relocated by SH_RELOC_TABLE / SR_RELOC_TABLE.  The
parser reads *SRREAD/*SRWRITE - full names, any case, the +<length> form,
upper-case hex, a hex or W-Z bank or none (pseudo) - into an OSWORD &42
block; abbreviations and the <end> form are not reported (owner: Domesday
only needs the full form).  Page 52 copies page 51 out with a loop it puts
in the hooks' page, since the JIM window shows one page at a time; a page
comes back unchanged each time it is selected, so values cross a switch
in registers, and the loop waits ~1 ms after each switch (MEASURED: a read
of the window's top right after one got the old byte).  On a Master it
takes the two pages at OSHWM and raises OSHWM by &200 (MEASURED, Master +
Tube: hooks at &0E00, OSHWM &1000); run by hand with BASIC as the
language it moves PAGE (empty program) or refuses (a program); from the VFS
ROM's reset call (&FD03) it just takes the pages.  After a soft BREAK
(OSHWM kept, vectors reset: MEASURED) it reuses them.  It reports the
state through its own hooks (OSBYTE 114 read and put back, 112/113 from
ACCCON), sends the MODE, and runs helper 24 (the old redirector, entered at
&FD09 through a copy of PAGESWITCH) for WRCHV and the character copy.
B/B+: helper 24.

**Tests**: src/tests/bbcscreen (31 golden cases from Beebium's Master,
h1-h4 captured from the real hook code), src/tests/shadowhooks (relocation
table), tools/bbcscreen_golden.py, tools/shadowhooks_golden.py.  Hardware
(Zero W + Master, 2026-11-23): G1-G3, save/restore, soft BREAK + OLD, each
with a control.  /framebuffer.bmp shows read noise (isolated pixels of one
colour, different on each read; V1.42 too): not in memory - ten
save/restore cycles leave no persistent difference.

## Domesday on hardware (2026-11-24)

Zero W + Master 128 with a Tube, the Pico keyboard (f-keys, cursor keys
for the pointer, sent ~150 ms apart: Domesday's kernel misses faster taps),
HDMI captured at 1-4 frames/s.  Control: the held V1.42 kernel with
master's 6502code.bin (b4ded4c3), same steps.  All MEASURED.

- **D1** National A, f6 Find, RETURN on an empty query: "Query is blank"
  (OSWORD &42 C0 FFFF3000 +&500 -> pseudo 0, then 40 back).  Branch: the box
  is on HDMI for one frame, then the Find screen clean.  V1.42: the box stays
  (9 s+, every frame).
- **D2** Find badger -> BADGER: GB (COUNTY / KENT, f2: grid map), f4
  Compare, f3 Link, `FOX: GB`, RETURN (coincident map), f2 Main.  Branch:
  HDMI shows the badger map again, identical to the capture before the link.
  V1.42: the badger title and bar over an almost empty map.  (A %-change
  dataset cannot be linked: "Not an incidence dataset".)
- **D5's mechanism on National A**: Gallery, f1 Help, f4 Bookmark, f3 Set
  Mark (OSWORD &42 C0 FFFF3000 +&4AFF -> pseudo &0500), f1 Exit, f6 Find,
  f1 f4 f5 Go Mark (40, back).  Branch: the full Gallery.  V1.42: the Gallery
  without its top bar, after Exit and after Go Mark.  Countryside S2's own
  Bookmark is not reachable from its tables (Domesday session).
- Help -> Exit (Help draws on the other screen, OSBYTE 113/114) follows on
  HDMI.
- **D4** (V1.42 release kernel, City Disc Financial 1, BeebVFS11):
  Simulations -> Financial Statistics: "Starting FT..." (the launch's
  OSBYTE 112,2), then FINSTAT's MODE 1 title, the FINPAGE menu, FINTIME's
  MODE 6 menus and table and its MODE 4 graph, all as drawn; Z then
  `*RUN !BOOT` back to the City kernel's opening picture with the BASIC
  screen gone.  Bulls and Bears: "Starting BB...", the MODE 5 title and its
  animation as drawn (it takes no key from the Pico keyboard past the title:
  ESCAPE is off and SPACE is not seen, so the instructions were not
  reached).  The Beeb's own monitor was not compared.  Launching from
  Financial 2 (slot 13) asks for "Financial Disc, Side 1" and the disc flip
  goes 13 -> 14 (empty).  Slot numbers here are the old ones; the owner
  renumbered every side in partner pairs on 2026-11-24 (City Financial 1/2 =
  9/10, Culture 1/2 = 11/12), so the flip finds the other City disc.
- **S5** without a Tube (`*CONFIGURE NOTUBE`): PAGE and OSHWM &1000, a MODE
  129 program runs and shows.
- Not the shadow work, and not a fault: the MODE 2 map screens look the
  same on V1.42 (pale overlay over the video, small block capitals, a faint
  pointer) - pixel for pixel apart from the pointer.  MEASURED: on those
  screens Domesday prints its labels with bit 7 set ("Analyse" = C1 EE E1
  EC F9 F3 E5, VDU 5, 32 units back after each), and FONT2 defines all of
  32-255: OSWORD 10 reads &C8 back as 00 00 50 50 70 50 50 00, a 3-pixel
  wide H, which is what HDMI draws.  The pale look is VP4 (Domesday sends
  VP2/VP3/VP4), the VP415's transparent mix, which fcode.c builds on
  purpose; the pointer is in the same plane.

## Third review (2026-11-24, independent, after the V1.42 cut)

Fixed on branch helper2-review-fixes, each MEASURED on a Master (no Tube,
VFS unplugged) against the V1.42 6502code.bin:
- **The reset entry's flag was lost.**  &FD03 set `atreset` in page 2, but
  each page select copies the page in fresh, so after the trip through page
  50 `sh2_take` always ran the BASIC checks - at a reset, before BASIC
  exists.  Without a Tube, a program left at OSHWM made it refuse, and the
  VFS boot had no redirector.  The flag now rides in C across the page
  switches (page 50 keeps it in bit 7 of `hwm`).  Control: `10 REM` at
  PAGE=OSHWM, `?&FC88=2:CALL &FD03` refuses; fix: installs (OSHWM &1000).
- **PAGE = OSHWM+1 lost the program.**  It took the raise path and the
  parser was copied over the program.  Now PAGE must be at least OSHWM+2.
  Control: PAGE=&F00 with a program -> "Bad program"; fix: refuses, LIST
  intact.

Not done, judged low (none touches Domesday's use):
- A command that itself runs OSCLI overwrites `sr_txt` before the outer
  command is parsed (PLAUSIBLE; saving it on the stack costs ~6 bytes).
- An IRQ-time OSBYTE 112-114 or OSWORD &42 between a hook's payload store
  and its report can replace the outer call's payload (PLAUSIBLE).
- Page 49's fresh-install MODE takes "shadow" from ACCCON E, so a shadow
  MODE under *FX112,1 is reported as non-shadow; a later 112/113,0 then
  resolves differently on the Pi (code path CONFIRMED, impact INFERRED).
- The mirror and codec work runs in the VDU-drain timer IRQ (a 20 KB
  screen copy is ~20K per-byte codec calls); not measured.  A row-at-a-time
  path or the poll loop would suit it better.

Also MEASURED the same day: on a Master, a MODE change after `*FX112,2`
puts VDU writes back on the main screen (OSWORD 5 read of &3000 after
`MODE1:*FX112,2:MODE1:PRINT CHR$255` gives FF, 0 without the second MODE),
and HDMI matches the Beeb in both cases.

## Second review (2026-11-24): findings 1 and 2 fixed

- **1. Helper 2 run again after something claimed BYTEV** found its page
  below OSHWM and copied the hooks over themselves while CLIV and WORDV
  still pointed into it, so CLIV chained to itself: the next * command hung
  (MEASURED, Master: control hangs at *HELP).  Now a page below OSHWM that
  CLIV or WORDV still points into is taken as "in already" (page 50).
- **2. Helper 2 run with helper 24 already in** skipped the MODE and the
  screen copy, so the Pi, newly following the screens, showed an empty
  shadow screen (MEASURED, Master with VFS unplugged: control blank).  Now
  a fresh install always sends the MODE and, with the old redirector in,
  takes WRCHV back from its FRED stub so helper 24 hooks it again with its
  copy (page 49).  Only the "in already" path skips them.
- **Copy drift (helper 24, before this branch too), fixed on request:** the
  character copy sent OSBYTE 135's 0 for a cell it cannot read (graphics
  over text), which the Pi ignores, so its cursor fell a cell behind the
  Beeb's each time and the rest of the screen slid left (MEASURED, Master
  with VFS unplugged, MODE 4 text with a line through column 5: control
  loses the F column and drifts a cell per row).  Now such a cell is sent
  as a space (page 24; 1 byte spare after it).

## Review findings 2, 6, 7: not done (owner, 2026-11-24)

An independent review (2026-11-24) found these; the others are fixed
(e8e76c2e).  The owner's call: only what Domesday needs, and no new FRED
address.  Domesday needs none of them (from its disassembly):

- **2. A report made at interrupt time** can land inside a main-line VDU
  command.  Domesday's OSBYTE 113 calls are all main-line (MAPPROC, G448).
- **6. Interrupts off for a whole report**: ~4-5 ms for a 120-character
  command.  Domesday's commands are ~25 characters (~1 ms, INFERRED).
- **7. A Master power cycle with the Pi left on** leaves the mirror's known
  bytes stale.  Domesday always saves before it restores.

## Pseudo addressing (2026-11-24)

Domesday's message box (`*SRWRITE/*SRREAD FFFF3000 +500 0000`, no bank)
and map copy (OSWORD &42 flags &C0/&40) both use pseudo addressing, which
the mirror first ignored, so neither came back on HDMI (golden cases
h6_domesday_box, h7_domesday_map fail on e8e76c2e).  MOS 3.20 (MEASURED,
Beebium): pseudo p is bank 4 + p DIV &3FF0 at &8010 + p MOD &3FF0 (each
bank's first 16 bytes are the header *SRDATA writes, and *SRDATA writes
only those), a copy runs on into the next bank, an unclaimed bank is
"Illegal parameter", and OSWORD &42 with bit 6 ignores +7.  The mirror
keeps pseudo p at bank 4 + p DIV &4000, &8000 + p MOD &4000 instead (owner:
no header): Domesday reads back only what it wrote by the same pseudo
addresses, so only a program that mixes pseudo and absolute access to one
bank would see the difference.  HW (Master + Tube, Zero W): the box
sequence clears on HDMI with the fix and stays without it (control,
e8e76c2e build); the map sequence comes back.

## Redesign (2026-11-23, owner: yes): mirror, not push

Section 3's push sent the screen bytes back over the bus after every
*SRREAD.  Instead the Pi mirrors sideways RAM itself, as BBC bytes, from what
it already has:

- **The Pi keeps a copy of sideways RAM** (16 banks x 16 KB of bytes, and a
  known/unknown flag per byte).  It starts all unknown.
- **Screen -> SWR** (*SRWRITE, OSWORD &42 write, from an I/O address in the
  screen): the Pi encodes its own pixels for that address range back into BBC
  bytes (the overlay is at the Beeb's resolution in logical colours, so this
  is exact for MODEs 0-6) and stores them in its copy: known.
- **SWR -> screen** (*SRREAD, OSWORD &42 read, into the screen): the Pi decodes
  the bytes from its copy into the buffer for the screen ACCCON X selects.  An
  unknown byte leaves that screen marked for a resync (section 4).
- **Anything else that writes SWR** - *SRWRITE or OSWORD &42 from memory the
  Pi cannot see, *SRLOAD - marks that range unknown.  Direct writes to a
  paged-in bank are the one blind spot; for Domesday's save / draw / restore
  pattern the copy is exact.
- Encoding and decoding map an address through the screen start (&350/&351)
  and base (&34E) the hook sends, so they are right after hardware scrolls.
  The text cursor and the pointer are taken off the buffer around them.

So the 6502 side sends **parameters only**, as ordinary `VDU 23,0,<reg>,...`
private commands on the existing VDU port: no data port, no flow control.
The hooks (one page at OSHWM):

- BYTEV: OSBYTE 112/113/114 after the MOS -> the new value.
- CLIV: every command starting SR (SRREAD, SRWRITE, SRLOAD, any
  abbreviation) is forwarded as text, after the MOS returns from it (an error
  never returns, so a failed command is never mirrored), with ACCCON X, the
  Tube flag, screen start and base.  The Pi parses it - host-testable, and
  the 6502 needs no parser.
- WORDV: OSWORD &42 after the MOS -> its 12-byte block, same context.

The push transport (section 3) stays in the plan only as the fallback if a
measured case shows SWR contents the Pi could not have seen.

# Master shadow screens on the HDMI overlay

## The problem

The overlay is rebuilt only from the VDU stream (helper 2 points WRCHV at the
`&FCA0` stub; `vdu_fiq_put` queues the bytes; `fb_process_vdu_queue` draws).
The Master has two screens, main and shadow, and three independent selections:

| Selection | Set by | Hardware (ACCCON &FE34) |
|---|---|---|
| screen the VDU drivers draw into | OSBYTE 112; MODE 128-135; OSBYTE 114 / `*SHADOW` at the next MODE | E |
| screen the CRTC displays | OSBYTE 113; same mode rules | D |
| what the CPU sees at &3000-&7FFF | OSBYTE 108 | X |

The overlay has one screen and sees none of these, nor any write to screen
memory that bypasses VDU (OSWORD &42 / `*SRREAD`, direct pokes).  Domesday hits
both: the message box restore (`*SRREAD FFFF3000 +500`) and the map's
main/shadow copy plus OSBYTE 113 swap.

## Design

### 1. Two pixel buffers on the Pi, one mode

Both screens share one CRTC, so they share a mode, palette, flash state and
VDU state (cursor, windows, colours).  Only the pixels differ.

- `default_init_screen` allocates two buffers of `pitch*height` (MODE 0/1/2 at
  8 bpp: 160 KB each) instead of one, both cleared.
- `fb` (the global every `set_pixel`/`fill_hline`/scroll uses) becomes the
  **draw** buffer.  Switching what VDU draws into is one pointer store - no
  drawing code changes.
- The HVS plane is built on the **display** buffer.  Switching display
  re-creates the plane on the other buffer in blanking
  (`screen_wait_blanking` + `screen_create_RGB_plane`, as the mode change does
  now): no copy.
- Things that belong to the CRTC go to the display buffer, not `fb`: the
  cursor, the copy cursor, the mouse pointer sprite.  `framebuffer_export`
  (telnetd/VNC-style readers) exports the display buffer.
- Hardware scroll: on the Beeb a full-screen scroll moves the single CRTC start
  address, so the hidden screen's picture rotates by one character row too
  (with wrap; nothing clears it).  When the overlay scrolls the draw buffer for
  a full-screen (hardware) scroll it rotates the other buffer by the same
  rows.  Text-window (software) scrolls touch the draw buffer only.
- Before the hooks below have spoken, draw = display = main: today's
  behaviour exactly, and Model B / B+ never leave it.

Why pixels and not a BBC-layout byte model: the overlay already works at the
Beeb's own resolution (MODE 0 is 640x256, MODE 2 160x256) in logical colours
(8 bpp index, palette separate), so screen bytes and buffer pixels map one to
one in every graphics mode.  A byte model would mean re-rendering every VDU
operation through BBC memory layout - a rewrite of the overlay for no gain.
Only the push in 3 needs the byte->pixel decode, and that is one small
function per pixel depth.

### 2. State hooks: OSBYTE 112, 113, 114

A BYTEV hook (installed by helper 2 with the WRCHV one; saves and chains
whatever BYTEV holds) passes every call to the MOS first, then, for
A = 112, 113 or 114, sends the request to the Pi in the VDU queue as a private
command - the same channel and idiom the copy cursor already uses
(`VDU 23,0,reg,...` with a 6845 register number no real program writes).
Being in the VDU queue it stays in order with the drawing around it.

The Pi resolves the selections itself, from the MOS rule (to be MEASURED,
test S1):

```
mode_shadow = (MODE >= 128) || shadow_next     (shadow_next from OSBYTE 114)
draw        = v112 == 0 ? mode_shadow : v112 == 2
display     = v113 == 0 ? mode_shadow : v113 == 2
```

and the VDU 22 already in the stream supplies the MODE (today the overlay
masks it to 0-7; keep bit 7).  Whether a MODE resets 112/113 to 0 is one of
the things S1 settles.

OSBYTE 108 needs no hook: the push in 3 reads ACCCON's X bit itself at the
moment it reads the memory.

### 3. Direct writes to screen memory: push the bytes, don't model SWR

After any call that may have written screen memory behind VDU's back, the
hook reads the bytes that changed **from the Beeb's own RAM** and sends them
to the Pi, which decodes them into the buffer for the screen they came from.

- WORDV hook, OSWORD &42, SWR -> host direction, host address in
  &3000-&7FFF (FFFFxxxx): chain first, then push [addr, addr+len) clipped to
  the screen, screen = ACCCON X (the CPU view the copy itself used).
- `*SRREAD`: if the Master's MOS routes it through WORDV &42 (test S2) the
  WORDV hook covers it; if not, a CLIV hook that recognises `SRREAD` and
  pushes after the MOS returns.
- The push carries the screen start (VDU variables &350/&351) and screen base
  (&34E), so an address maps to the right buffer position under hardware
  scroll.

Why push and not mirror the SWR bounce on the Pi: the Pi never sees SWR, so a
mirror is a guess that goes stale the moment anything else writes that SWR
(Domesday reuses pseudo-address 0 for every message).  The push sends the
truth after the fact.  Cost (INFERRED, ~15 cycles a byte at 2 MHz with the
1 MHz write): &500 bytes ~10 ms, a full 20 KB screen ~150 ms - against the
OSWORD &42 copy it follows, which is itself slower.

Transport: a FRED data port (one byte per write) into a Pi-side screen-data
ring; the command in the VDU queue says "apply N bytes from the ring to screen
S at address A, start T".  Data goes first, command last, so when the main
loop reaches the command the bytes are already there.  Before a push the hook
reads the ring's free space from the port and waits for room with a bounded
wait (a dead Pi must never hang the Beeb); if it times out it sends a "lost"
command and the Pi marks that screen for a full resync.

Mode 7: the same push, decoded as characters into the teletext model at
&7C00 (main or shadow) instead of pixels.

Which screen: the MOS's I/O address convention also names it in the
address (INFERRED: &FFFExxxx = shadow, &FFFFxxxx = whatever X selects).  The
hook takes the screen from the address when it is &FFFE, from ACCCON X when it
is &FFFF.

Survey of all 11 disc images (Domesday session, static analysis): no disc
touches the 1 MHz bus, SHEILA, OSWORD 6, vectors or ROM select; the only
host-loaded file is FONT2 (&FFFF2800, below the screen).  So on the discs
themselves the shadow cases are the message box, the map swap and the City
discs' OSBYTE 112,2 (D1, D2, D4).

Other direct paths, from the Domesday session's VFS.rom disassembly (not
checked on hardware):

- **VFS data transfers.**  VFS.rom's OSWORD &62/&63 path sets or clears X in
  &FE34 itself (TSB/TRB &806A/&806F) for &FFFExxxx transfer addresses, so a
  disc read can land straight in either screen.  The WORDV hook also takes
  &62 (and ADFS's &72) whose address is in the screen, and pushes afterwards.
  No Domesday code has been found doing it; the hook costs nothing until
  something does.
- **The BBC's own mouse pointer.**  VFS plots its pointer straight into
  screen RAM (with X set when E is), and also reports the position on &FCAF
  for the Pi's pointer.  A push read back while it is plotted would freeze a
  second pointer into the HDMI picture.  The Pi masks it: when decoding a
  push it leaves alone the pixels under the BBC pointer's rectangle (position
  from &FCAF, size from the VFS pointer shape).  Reading back with the
  pointer erased would need calling into VFS, which the hook must not do.

### 4. Start-up and resync

Helper 2's start-up copy today walks the text cells with OSBYTE 135, so it
loses graphics and copies whichever screen VDU draws into.  Replace it with:
send MODE and the 112/113/114 state, then push the whole draw screen and, if
display differs, the display screen too (20 KB each, ~150 ms each), then the
palette (OSWORD 11 per logical colour -> VDU 19).  The same routine is a
resync entry (a helper number) for programs that poke screen memory directly,
which no hook can see.

### 5. Where the 6502 code lives

**Chosen direction (dp111 2026-11-22): raise PAGE.**  Helper 2 claims one
page of I/O memory at OSHWM, puts the hooks there and raises OSHWM by &100
(OSBYTE 180, INFERRED to be writable on the Master - test S4).  The hooks
then run from RAM at 2 MHz, need no FRED space and no JIM page switching,
and the BYTEV fall-through costs a few cycles.  Costs and limits:

- 256 bytes less for a language in the I/O processor.  With the Tube (the
  Domesday case) BASIC and BCPL run in the second processor, so nothing they
  see changes.
- The claim only reaches a language that starts after it: install before
  loading a program (BASIC copies OSHWM into PAGE on entry).  Without the
  Tube, if BASIC's PAGE (&18) is already at the old OSHWM and a program is
  there, helper 2 refuses rather than write over it.
- BREAK resets OSHWM and the vectors; the redirector already ends at BREAK.
- Domesday's I/O RAM use (Domesday session, static analysis of the discs
  and VFS 2.00; corrected 2026-11-24): HELP reads OSHWM (OSBYTE 180) but
  its OSHWM..&3000 branch is dead code on every disc with HELP (National A,
  Community N/S, Countryside S2, Volcanoes): it is taken only if a static
  is -1, and that static is &0000 and never written (MEASURED in the
  binaries; checked for National A here too).  HELP's MARK lives in the
  second processor and SWR.  The only I/O RAM above &0E00 Domesday touches
  is FONT2 (&2800-&2F43) and the screen; nothing reads OSHWM to use it.  So
  raising OSHWM by &200 cannot meet Domesday (INFERRED for code the newer
  Countryside/Volcanoes kernels reach only indirectly).
- That is how it starts already (MEASURED in the binary, not on hardware):
  `firmware/Pi1MHz/VFS.rom` at &9333 does `LDA &FC88 : CMP #&8E : BNE ... :
  LDA #2 : STA &FC88 : JSR &FD03` - VFS itself runs helper 2's quiet entry
  when the Pi1MHz is present.  Which service call that runs in, and whether
  an OSHWM write made there survives into the language, is test S5.

The text below was the alternative (FRED filters + JIM bodies), kept for
reference.

FRED is nearly full (ASSERTs at &FC88, &FCA0, &FCB7 in `6502code.asm`).  The
filters must be in FRED (BYTEV/WORDV run on every call): a few bytes each that
fall straight through unless A is 112-114 (BYTEV) or &42 (WORDV).  The bodies
(state send, push loop) run from a JIM page, entered the way the RAM probe's
hooks enter theirs (save &FCFF, select page, JSR, restore).  Code fetched from
the 1 MHz bus is slow, so the fall-through path is kept to a compare and a
jump; OSBYTE is called often (INKEY, keyboard).  Exact byte budget: first
implementation step.

Tube: all of this runs in the I/O processor, where BYTEV/WORDV/CLIV are
called for the second processor's calls too.

## Minimal build

What D1, D2 and D4 need, and nothing else:

1. Pi: two buffers (`fb` = draw, plane = display), the private state command
   (112/113/114 + MODE bit 7), and the push decode for the 20 KB modes
   (MODE 0/1/2, 8 bpp).
2. Beeb, one page at OSHWM: BYTEV filter for 112-114 -> state command;
   WORDV filter for &42 SWR->host into &3000-&7FFF -> push.  The push uses
   one FRED data address (to be found in &FCA0-&FCAF) and the existing VDU
   port for its header.
3. Helper 2 installs the page with the WRCHV hook; on a Model B / B+ it
   installs neither.

Left for later, each with its test: scroll rotate of the hidden buffer (G3),
cursor/pointer on the display buffer, VFS pointer masking (D3), start-up byte
copy and resync (G4), MODE 7 (G5), OSWORD &62/&72 into the screen, CLIV if
`*SRREAD` bypasses WORDV (S2).

## Order of work

1. Hardware tests S1-S3 below, on the Master, before any code.
2. Pi side: two buffers, draw/display pointers, scroll rotate, cursor and
   pointer onto display, the private state command.  Host-testable with a
   VDU byte script.
3. 6502: BYTEV filter + state send.  Proves the OSBYTE 113 flip on HDMI.
4. Push: data port + ring + WORDV &42 (+ CLIV if S2 says so).
5. Start-up copy and resync on the push.
6. Domesday tests D1, D2.

## Hardware tests

Settle the MOS first (Master, BASIC, Tube on; read ACCCON with
`A%=150:X%=&34:PRINT ~(USR&FFF4 AND &FF0000)DIV&10000`):

- **S1 - selection rules.**  ACCCON D/E/X after each of: MODE 0, MODE 128,
  `*SHADOW` then MODE 0, `*FX112,2`, `*FX113,2`, `*FX108,1`, then MODE 0 again
  (do 112/113 survive a MODE?).  E may be set only while the VDU drivers run;
  if it always reads 0, take the rule from the Reference Manual and check it by
  drawing into one screen and flipping 113.
- **S2 - does `*SRREAD` go through WORDV?**  Point WORDV at a counter stub,
  run `*SRREAD`/`*SRWRITE`, read the counter.
- **S3 - push timing.**  Time a 20 KB push loop from RAM against the
  estimate above.
- **S4 - OSHWM claim.**  OSBYTE 180 read, write +&100, read back; then
  `*BASIC` (no Tube) shows PAGE raised; with the Tube, I/O OSHWM raised and
  the second processor's PAGE unchanged.
- **S5 - claim from VFS's start-up.**  With the claim in helper 2's &FD03
  entry, BREAK into Domesday: I/O OSHWM read after boot is the raised value,
  the hook page is intact after HELP (set a MARK, read the page), and
  HELP's MARK still works.

Domesday (from the Domesday session's note; expected failures today):

- **D1 - message box clears.**  National A: submit an empty National Find
  ("Query is blank"), or a blocked move in a walk.  The BBC's screen restores
  after ~3 s; HDMI must restore too (today: the box never clears).  Also
  measure &350/&351 during the box: the save is &3000 +&500 but the box is at
  the bottom, so the screen may be hardware-scrolled.  Domesday's own code
  never reads &350/&351 or writes the 6845 (disassembly), so any scroll is
  the MOS's; if the start is &3000 the save simply does not cover the box,
  and HDMI must then match the BBC's leftover, not a clean screen.
- **D4 - City disc hand-off with VDU left in shadow.**  Financial 2 side 1:
  the menu into Bulls and Bears (`!BB`) and FINSTAT (`!FT`).  The kernel's
  G400 sends OSBYTE 112,2 before `*EXEC`, then the co-pro BASIC programs set
  MODE 1/4/5 themselves (disassembly; untested whether a MODE puts VDU back
  on main - S1 answers that).  HDMI must show what the BBC shows throughout,
  including on the way back through `*RUN !BOOT`.  They also use PLOT 85,
  GCOL 3, VDU 19/23/24/28/29, VDU 23,0 cursor-off and OSWORD 10 - the overlay
  already handles these, but this is their first test.
- **D3 - pointer during a restore.**  D1 with the VFS pointer on screen over
  the top two rows: no frozen pointer on HDMI afterwards.
- **D2 - map comes back.**  National A or Community: open a map, follow a
  link to a dataset or photo, come back.  HDMI must show the map again
  (today: the linked item's graphics stay).
- **D5 - Countryside S2 bookmark.**  Open an item, Help -> Bookmark, Set
  Mark; go to another item, Help -> Bookmark, Go Mark: the kernel saves and
  restores the whole main screen (&3000-&7FFF <-> SWR pseudo &0500) by
  OSWORD &42 under OSBYTE 108 (Domesday session, static).  Also ESCAPE from
  Help and the MAPPROC map display toggles (G348: main<->shadow copies).

General shadow (no Domesday):

- **G1** - MODE 128, draw, `*FX113,1` / `*FX113,2`: HDMI flips with the BBC.
- **G2** - `*FX112,2` draw into shadow while main is shown: HDMI unchanged
  until `*FX113,2`.
- **G3** - hardware scroll with shadow hidden, then flip: hidden picture
  rotated as on the BBC.
- **G4** - start the redirector over an existing MODE 1 graphics screen in
  shadow: HDMI shows the graphics, not only the text.
- **G5** - MODE 135 (shadow teletext): G1 and G4 in MODE 7.
- **G6** - Model B and B+: nothing changes (hooks do nothing, one buffer path).

## Not covered

- Programs writing screen memory directly (games, `?&3000=`): only the
  resync entry helps.
- B+ and Model B shadow boards (Aries, Watford): different hardware; the
  hooks stay off there.
- Anything writing ACCCON directly instead of through the OSBYTEs, except
  the VFS paths above (which save and restore it around their own access,
  so the selections the Pi tracks are unchanged afterwards).
