;
; Pi1MHz 6502 helper code
;
newoswrch = &FCA0
editcursor = &FC45   ; the copy cursor stub (src/framebuffer fb_edit_cursor_init)
discaccess =newoswrch+6
OSBYTE = &FFF4
OSWRCH = &FFEE
OSNEWL = &FFE7
OSASCI = &FFE3

OSRDCH = &FFE0
OSWORD = &FFF1
OSFIND = &FFCE
OSGBPB = &FFD1

; ---------------------------------------------------------------------------
; SD card explorer (helper 17) - pages 17 and 31..45
;
; Runs entirely from the paged &FD00 window and uses no Beeb RAM outside
; the user zero page (&70-&8F), so serial and cassette keep working while
; it runs - pages &09 and &0A are the RS423/cassette buffers.
; Directory entries are fetched with FAT command 17 (readdir-ex), which
; fills fixed 128-byte records - attribute, size, a ready-to-print 38-char
; display line and the raw name - at &D00000 in the JIM transfer buffer.
;
; Anything the filing system must be pointed at (a filename for OSFIND, the
; OSWORD 0 line buffer, OSGBPB's data) lives in the transfer page: a page of
; the services buffer at &D90000 that &FC88 = &FE shows in the window (the
; firmware routes the FS's writes into it and restores the user's JIM page
; on the next select).  The calls are made by small stubs inside that page,
; so the FS reads and writes the very page it is running from.  The page is
; installed from the template helper page EXP_XFERT; its setup-only stubs
; share the data area, so it is reinstalled before each transfer or chdir.
; File data moves straight between that page and the SD file with fread /
; fwrite on file &D (command &FD, block &FFFD00) - no bounce buffer.
;
; Services buffer use, per the documented layout (docs/advanced.md): the
; explorer keeps to the program area - records &D00000, path &D80000,
; transfer page &D90000.  Clear of MMFS/MMFS2 (sector buffer &FFE000,
; command block &FFF000), the ROM loader (&F00000) and the command blocks.
; ---------------------------------------------------------------------------

; Helper numbers 18-30 are kept for other helpers (18 FujiNet, 19 serial,
; 20 telnet, 21 VFS; 22-30 free), so the explorer's own pages start above
; them.  Only EXP_HUB is a helper anybody runs; the rest are pages it chains
; through while it is running.

EXP_HUB   = 17      ; init
EXP_KEY   = 31      ; key dispatch loop
EXP_DIR   = 32      ; read directory into records
EXP_DRAW2 = 33      ; path row, then rows
EXP_DRAW  = 34      ; row rendering (entry 1: two rows, entry 4: all rows)
EXP_CD    = 35      ; chdir (entry 1: selected, entry 4: up)
EXP_GET1  = 36      ; get: prompt for FS name
EXP_GET2  = 37      ; get: open FS + SD files
EXP_GET3  = 38      ; get: copy loop
EXP_PUT1  = 39      ; put: prompt + open FS input
EXP_PUT2  = 40      ; put: create SD file + copy loop
EXP_FIN   = 41      ; close files, report, route on
EXP_ERR   = 42      ; BRK (filing system error) trap
EXP_EXIT  = 43      ; restore state and return
EXP_GET4  = 44      ; get: after the FS write of a chunk
EXP_PUT3  = 45      ; put: SD write half of the copy loop
EXP_XFERT = 46      ; transfer page template (installed at &D90000)

; &FC88 value that shows the transfer page instead of a helper page
XFER_SEL  = &FE
; &FC88 value that shows again what the select before it replaced (helpers.c): the RAM probe's
; way out of a stop, which may have landed while another helper ran
BACK_SEL  = &FD

; zero page - the user area &70-&8F, nothing else.  The list-state
; variables are single bytes, so their odd neighbours are free.
zp_count  = &70     ; number of entries (0-250)
old_fx4   = &71     ; *FX4 on entry
zp_sel    = &72     ; selected entry
old_fx229 = &73     ; *FX229 on entry
zp_top    = &74     ; first entry on screen
old_stack = &75     ; stack level to unwind to after a BRK
zp_idx    = &76     ; drawrow argument
old_brkv  = &77     ; BRKV on entry, low
zp_rows   = &78     ; row loop counter
old_brkv_hi = &79   ; BRKV on entry, high
zp_oldsel = &7A     ; previous selection (two-row redraw)
zp_ret    = &7B     ; transfer page stubs return to this page ...
zp_fshand = &7C     ; current-FS file handle, 0 = none
zp_off    = &7D     ; &7D-&7F 24-bit SD file offset
zp_prptr  = &80     ; &80/&81 inline-print pointer
zp_len    = &82     ; &82/&83 chunk length
zp_eof    = &84     ; get: last-chunk flag
zp_fail   = &85     ; transfer error flag
zp_reread = &86     ; reread directory after transfer
brk_stub  = &87     ; &87-&8E 8-byte BRK redirector, built by init
zp_rent   = &8F     ; ... at this entry offset - 1

; JIM transfer-buffer addresses (24 bit)
recs_hi   = &D0     ; records at &D00000, 128 bytes each
chunk_hi  = &D8     ; path buffer at &D80000
xfer_hi   = &D9     ; transfer page at &D90000
AM_DIR    = &10

; Transfer page layout, as seen in the window.  Entries 1-16 are the stubs'
; jump table; the persistent part (gbpb stub, return, OSGBPB block) is what a
; transfer needs, and DATA..&FDF6 holds either file data or - between
; transfers - the name buffer and the setup-only stubs.
XE_INSTALL = 1      ; template only: copy this page to &D90000
XE_OSWORD  = 4      ; OSWORD 0 into xname;           out: C = Escape, X = length
XE_OSFIND  = 7      ; X = OSFIND mode, name xname;   out: X = handle
XE_GBPB    = 10     ; X = OSGBPB fn, count zp_len;   out: C, block updated
XE_P2PAGE  = 13     ; X = max; port string -> xname; out: X = length
XE_P2PORT  = 16     ; xname -> port, NUL terminated
; Every stub returns with GOTOPAGE zp_ret, zp_rent+1 after a PHP: the entry
; it returns to must PLP first.
XBLK       = &FD37  ; OSGBPB control block, 13 bytes (persistent)
XBLK_COUNT = XBLK+5 ; its count field, left holding the bytes NOT moved
XFER_DATA  = &FD44  ; data area: file data, or the setup stubs + name
XFER_LEN   = &FDF7 - XFER_DATA   ; bytes of file data per chunk

; switch to another explorer page: every explorer page carries the common
; PAGESWITCH trailer at &FDF7, so this works from any of them.  target
; offset must be >= 1 (the pushed return address is &FD00+off-1).
MACRO GOTOPAGE bank, off
    LDA #bank
    LDY #off-1
    JMP &FDF7
ENDMACRO

; run a transfer page stub, returning to retpage entry retoff.  X passes
; straight through the page switch, so it carries the stub's parameter.
MACRO XCALL entry, retpage, retoff
    LDA #retpage
    STA zp_ret
    LDA #retoff-1
    STA zp_rent
    GOTOPAGE XFER_SEL, entry
ENDMACRO

; (re)install the transfer page from its template, then return as XCALL does
MACRO XINSTALL retpage, retoff
    LDA #retpage
    STA zp_ret
    LDA #retoff-1
    STA zp_rent
    GOTOPAGE EXP_XFERT, XE_INSTALL
ENDMACRO

; dispatch the command block for a slot and wait for completion.
; exits with A = result, flags set (BEQ = FR_OK)
MACRO DOCMD slot
{
    LDA #slot
    STA discaccess+4
.wait
    LDA discaccess+4
    BMI wait
}
ENDMACRO

; point the 24-bit buffer pointer at a slot's command block (&FFxx00)
MACRO SETCMDPTR slot
    LDA #0
    STA discaccess
    LDA #slot
    STA discaccess+1
    LDA #&FF
    STA discaccess+2
ENDMACRO

; point the buffer pointer at record[A]+off (off < 128; records are
; 128-byte aligned so the ORA can never carry).  clobbers A only.
MACRO SETRECPTR off
    LSR A
    STA discaccess+1
    LDA #0
    ROR A
    ORA #off
    STA discaccess
    LDA #recs_hi
    STA discaccess+2
ENDMACRO

; local print-inline-string subroutine; string follows the JSR,
; terminated by &FF (so teletext colour codes and VDU 31 zeros pass).
; expand as:  .print  PRSUB   (the label at the expansion site)
MACRO PRSUB
{
    PLA
    STA zp_prptr
    PLA
    STA zp_prptr+1
.prnext
    INC zp_prptr
    BNE prget
    INC zp_prptr+1
.prget
    LDY #0
    LDA (zp_prptr),Y
    CMP #&FF
    BEQ prdone
    JSR OSWRCH
    JMP prnext
.prdone
    LDA zp_prptr+1
    PHA
    LDA zp_prptr
    PHA
    RTS
}
ENDMACRO

; The explorer runs with *FX229,1 so its key loop reads ESC as ASCII 27, but
; then OSWORD 0 takes ESC as a character too and never returns C=1: a prompt
; could not be cancelled.  ESCON before the XE_OSWORD call lets Escape end the
; line; the local subroutine ESCOFF, called first thing on the way back, puts
; ESC back to ASCII 27 and only then reads the MOS Escape flag (bit 7 of &FF),
; not OSWORD 0's C: an ESC pressed after RETURN but before *FX229,1 sets the
; flag too, and left set it would turn up as a 27 at the next OSRDCH.  Any
; Escape is acknowledged and cancels the prompt.
; Out: C = Escape, X = length (lost on Escape, when it is not needed).
; expand as:  .escoff  ESCOFF   (the label at the expansion site)
MACRO ESCON
    LDA #229
    LDX #0
    LDY #0
    JSR OSBYTE
ENDMACRO

MACRO ESCOFF
{
    TXA
    PHA
    LDA #229
    LDX #1
    LDY #0
    JSR OSBYTE
    PLA
    TAX
    CLC
    BIT &FF                 ; the Escape flag, now nothing more can set it
    BPL done
    LDA #126                ; its effects (closes *EXEC, flushes buffers) are
    JSR OSBYTE              ; what any Escape does: accepted
    SEC
.done
    RTS
}
ENDMACRO

; local subroutine: blank the status row (row 23) of the explorer's screen,
; leaving the cursor at its end.  expand as:  .clearline  BLANKROW (not CLEARLINE: CLEAR is a keyword)
MACRO BLANKROW
{
    LDA #31 : JSR OSWRCH : LDA #0 : JSR OSWRCH : LDA #23 : JSR OSWRCH
    LDX #39 : LDA #' '
.clearchar
    JSR OSWRCH
    DEX
    BNE clearchar
    RTS
}
ENDMACRO

; send the VDU bytes from tab up to tabend (at most 255), in this page
MACRO VDUTAB tab, tabend
{
    LDX #0
.vduloop
    LDA tab,X
    JSR OSWRCH
    INX
    CPX #tabend-tab
    BNE vduloop
}
ENDMACRO

GUARD &FE00

MACRO PAGERTS
    LDX #&FF
    JMP &FC88
ENDMACRO

;; One bank of a ROM loader's search for sideways RAM, the bank selected
;; (&F4 and &FE30).  Two passes, told apart by bit 7 of the page's own
;; "pass" byte (set on the first):
;;   1. a RAM bank holding a ROM with the incoming ROM's title (the file is
;;      in the Pi's buffer at &F00000; compared up to the zero that ends the
;;      title, so the version does not matter);
;;   2. a RAM bank holding no ROM.
;; Branches to take with the bank to use, to next to try another.  The page
;; supplies .pass and .copyright (0, "(C)").  Used by page 47 (every bank)
;; and page 21 (VFS's own list), so the two cannot drift apart.
MACRO SWRBANKTEST next, take
    LDA     #'.'
    JSR     OSWRCH
    LDY     &8007                   ; is there a ROM here: a copyright string
    LDX     #0                      ; (X is free: the bank is in &F4)
.copylp
    LDA     &8000, Y
    CMP     copyright, X
    BNE     noromhere
    INY
    INX
    CPX     #4
    BNE     copylp
    BIT     pass                    ; a ROM: only the first pass looks closer
    BPL     next
    LDY     #9                      ; its title against the incoming one, from
    STY     discaccess              ; byte 9 of the buffer
    LDY     #0
    STY     discaccess+1
    LDA     #&F0
    STA     discaccess+2
.titlelp
    LDA     discaccess+3            ; auto increment register
    CMP     &8009, Y
    BNE     next
    INY
    TAX                             ; Z: the zero that ends the title
    BNE     titlelp
    BEQ     testram                 ; the same ROM: replace it if it is RAM
.noromhere
    BIT     pass                    ; no ROM: only the second pass takes it
    BMI     next
.testram
    LDA     &8006
    EOR     #&FF
    STA     &8006
    CMP     &8006
    BEQ     take
ENDMACRO

;; entry A bank to switch too
;; Y pointer into back - 1
;; X parameter for code
MACRO PAGESWITCHORG
    ORG &FE00-9
ENDMACRO

MACRO PAGESWITCH
    PAGESWITCHORG
;; stack rts data
    STA     &FC88 ; 3 do page switch
    LDA     #&FD  ; 2 high byte of return address
    PHA           ; 1
    TYA           ; 1 low byte of return address
    PHA           ; 1
    RTS           ; 1 off we go
                  ; 9 bytes total
ENDMACRO


MACRO ENDBLOCK pos
    SKIPTO &FE00
    COPYBLOCK &FD00, &FE00, pos
    CLEAR &FD00, &FE00
    GUARD &FE00
ENDMACRO

MACRO PRTSTRING string
FOR n,1,LEN(string)
    LDA # ASC(MID$(string,n,1))
    JSR &FFEE
NEXT

ENDMACRO

;; swrinstall's page (page 47, at the end of the file).
SWR_PAGE = 47

;; The ROM loaders, helpers 3-16, 18 and 21.  Each page opens its file and reads
;; all of it into the Pi's buffer at &F00000, then hands over to swrinstall in
;; page 47, which picks the bank, copies the buffer into it and resets the
;; machine.  The loader page only names the file; finding the bank is shared,
;; and can see the incoming ROM's title in the buffer: see swrinstall.
;; The ROM number on entry is pushed first: swrinstall restores it if there is
;; nowhere to load, and fileerror here if there is no file.
;; Expanded inside the loader's own { } so the labels are its own.  With
;; own TRUE the loader picks the bank itself: the read ends at its romread.
MACRO READROMFILE own
    LDY #0   : STY discaccess
    DEY      : STY discaccess+1
               STY discaccess+2

.fopenloop
    INY
    LDA fopenstring, Y: STA discaccess+3
    BPL fopenloop
    STA discaccess+4

.fopencheckloop
    LDA discaccess+4
    BMI fopencheckloop
    BNE fileerror ; file not found

    TAY      : STY discaccess       ; A is zero

.freadsetuploop
    LDA freaddata, Y: STA discaccess+3
    INY
    CMP #255
    BNE freadsetuploop
    STA discaccess+4

.freadcheckloop
    LDA discaccess+4
    BEQ readdone
    BMI freadcheckloop
    CMP #20
    BNE fileerror ; file open error

.readdone
IF own
    JMP romread
ELSE
    LDY #swrinstall-&FD01           ; on to page 47
    LDA #SWR_PAGE
    JMP pageswitch
ENDIF

.fileerror
    PLA
    sta    &f4
    sta    &fe30
    BRK
    EQUB &D6: EQUS "No ROM":EQUB 0

.freaddata
    EQUB 4, 0, &40, 0
    EQUB 0, 0, &F0, 0
    EQUB 0, 0, 0, 0
    EQUB &FF
ENDMACRO

MACRO LOADFILETOSWR filename
    LOADFILETOSWR_MODE filename, 1
ENDMACRO

; mode &41: FA_READ with the wildcard bit (&40), for a name with a '*' in
; its last part - the Pi opens the file it matches (docs/advanced.md).
MACRO LOADFILETOSWR_MODE filename, mode
{
    LDA     &F4
    PHA
    READROMFILE FALSE

.fopenstring
    EQUB 2, 0, mode : EQUS filename : EQUB 0, 255

    PAGESWITCHORG
.pageswitch
    PAGESWITCH
}
ENDMACRO

; As LOADFILETOSWR, but the file is chosen when it runs: the letter after
; "prefix" is patched to 'M' on a Master family machine (OSBYTE 0 with X=1
; gives 3 or more) and left 'B' otherwise.  For ROMs built separately for the
; B and the Master (fn-rom: workspace addresses and 65C02 code are fixed at
; build time), so one helper serves both.  The patch lasts only for this
; run: the Pi copies the page afresh each time it is selected.
MACRO LOADFILETOSWR_BY_MACHINE prefix, suffix
{
    LDA     &F4
    PHA
    LDA #0 : LDX #1 : JSR OSBYTE    ; X = machine: 3+ is the Master family
    CPX #3
    BCC fopen                       ; B, B+: keep 'B'
    LDA #'M' : STA machineletter
.fopen
    READROMFILE FALSE

.fopenstring
    EQUB 2, 0, 1 : EQUS prefix
.machineletter
    EQUS "B", suffix : EQUB 0, 255

    PAGESWITCHORG
.pageswitch
    PAGESWITCH
}
ENDMACRO

; ---------------------------------------------------------------------------
; The RAM probe's code outside the agent's page (see docs/dev/ramprobe.md).
;
; It runs from FRED, the Pi's own &FC00 page, as the serial redirector's stub does: the BBC's
; RAM holds nothing of it but a JMP at &0D00 for the NMI.  FRED never changes when the &FD00
; window does, so the way into the agent's page and the way out can run from there, and nothing
; the BBC does (a disc access, a game's workspace, *TAPE, a printer) can overwrite it.  The Pi
; writes these bytes into FRED itself at every reset, from its copy in page 23; the BBC writes
; only the old vectors' values (into the hooks' JMPs, which the Pi lets it change).
;
; Assembled at their FRED addresses before page 0, copied to scratch, and cleared; page 23
; carries them, and the Pi copies them from there.  These numbers are the C side's too, in
; src/ramprobe.h; the ASSERTs at the end of page 22 check them.
; ---------------------------------------------------------------------------
RP_AGENT_PAGE    = 22
RP_INSTALL_PAGE  = 23        ; the line typed: X%=23:CALL &FC88
RP_REPORT_HI     = &E0       ; the report at services &E00000 (services.h records it)
RP_HALTED_AT     = 7
RP_CALL_AT       = 8
RP_INSTALLED_AT  = 13
RP_INSTALLED     = &5A
RP_VERSION       = 1         ; at &FDFE in page 22: the Pi runs the probe only with its own
RP_EVNTV         = &0220
RP_IRQ2V         = &0206
RP_NMI           = &0D00     ; where the 6502's NMI goes (the OS's vector, fixed)
RP_SCRATCH       = &3800     ; above the saved image
RP_IDLE          = &4C       ; a hook's first byte: JMP, straight on to the old vector...
RP_WANTED        = &2C       ; ...or BIT, skipping that address, on into the way in: the Pi
                             ; changes this one byte to ask, so there's no flag to test

; The ladder: three ways into the same code, each with an interrupt frame on the stack.
;   rung 0  the vsync event: EVNTV, when the Pi has changed rp_event's first byte to BIT.
;           Ordinary programs; no NMI.
;   rung 1  the Pi's nIRQ: the OS finds no source of its own and calls IRQ2V, rp_irq2, whose
;           first byte the Pi has changed.  Programs with events off, or EVNTV taken.
;   rung 2  the Pi's NMI: &0D00, a JMP to rp_in.  Anything, even with interrupts off.
; The client picks the rung; the Pi tries only that one.

; Block A, &FC6F-&FC86: between the copy cursor (&FC45-&FC6E) and the helpers (&FC88).
ORG &FC6F
.rp_fred_a
.rp_irq2                 ; rung 1: IRQ2V, the frame on the stack and A at &FC
    JMP 0                ; RP_IDLE: the old IRQ2V, which the install writes here
    LDA &FC              ; the interrupted A, as the OS left it
.rp_in                   ; the way in, for every rung: A on the stack, the agent takes the rest
    EQUB 0               ; PHA, which only a Pi with this build's kernel writes in (RP_IN_OP):
                         ; one copying the block as it stands leaves a BRK, which the install refuses
    LDA #RP_AGENT_PAGE
    STA &FC88            ; ask for the agent's page...
.rp_ready
    CMP &FDFF            ; ...and wait until the Pi has served it, however long that took
    BNE rp_ready
    JMP &FD00
.rp_evback               ; rung 0 comes back here, to give the event to the old EVNTV
    LDA #4
.rp_evold
    JMP (rp_event+1)
.rp_fred_a_end
ASSERT rp_fred_a_end <= &FC88

; Block B, &FC8F-&FC9F: after the helpers' entry (&FC88-&FC8E).
ORG &FC8F
.rp_fred_b
.rp_event                ; rung 0: EVNTV, A the event
    JMP 0                ; RP_IDLE: the old EVNTV, which the install writes here
    CMP #4
    BNE rp_evold
    LDA #HI(rp_evback)   ; a frame to come back to: evback, P
    PHA
    LDA #LO(rp_evback)
    PHA
    PHP
    JMP rp_in
.rp_fred_b_end
ASSERT rp_fred_b_end <= &FCA0

; Block C, &FCB0-&FCB6: between the mouse (&FCAC-&FCAF) and the serial block (&FCB7).
ORG &FCB0
.rp_fred_c
.*rp_exit                ; the agent leaves with A the select (BACK_SEL: the window as the stop
    STA &FC88            ; found it), Y put back, and X and A on the stack above the frame
    PLA
    TAX
    PLA
    RTI
.rp_fred_c_end
ASSERT rp_fred_c_end <= &FCB7

RP_FRED_A_LEN = rp_fred_a_end - rp_fred_a
RP_FRED_B_LEN = rp_fred_b_end - rp_fred_b
RP_FRED_C_LEN = rp_fred_c_end - rp_fred_c
RP_FRED_LEN = RP_FRED_A_LEN + RP_FRED_B_LEN + RP_FRED_C_LEN
COPYBLOCK rp_fred_a, rp_fred_a_end, RP_SCRATCH
COPYBLOCK rp_fred_b, rp_fred_b_end, RP_SCRATCH + RP_FRED_A_LEN
COPYBLOCK rp_fred_c, rp_fred_c_end, RP_SCRATCH + RP_FRED_A_LEN + RP_FRED_B_LEN
CLEAR rp_fred_a, rp_fred_a_end
CLEAR rp_fred_b, rp_fred_b_end
CLEAR rp_fred_c, rp_fred_c_end

; Page 0: the help screen, and nothing else.  Selecting it makes the Pi
; copy the formatted screen to &FFE000 and then release the wait loop by
; rewriting the JMP's low byte (helpers.c).  It can be longer than the
; screen (a row for each user ROM), so it is paged here: after a text
; window's worth of lines, less one, it waits for any key.  Not the MOS's
; paged mode, which waits for SHIFT at the keyboard itself: a Beeb driven
; down the serial redirect or over telnet has keys to send, by OSRDCH, but
; no SHIFT.  Paged mode is turned off meanwhile (two pagers would stop
; twice) and put back as it was.  Escape ends the screen.  Lines are
; counted by their line feeds, so a line that wraps (the 20 column MODEs)
; counts as one.
{
ORG &FD00
.waitloop
    JMP waitloop    ; the Pi rewrites the low byte when the screen is in place
    ASSERT P% = &FD03
    LDA #117 : JSR OSBYTE       ; X = VDU status: bit 2 is paged mode
    TXA : PHA
    LDA #15  : JSR OSWRCH       ; paged mode off
    LDA #160 : LDX #10 : JSR OSBYTE ; Y = the text window's top row (&30B)
    STY top+1
    LDA #160 : LDX #9 : JSR OSBYTE  ; X = its bottom row (&309)
    TXA : SEC
.top
    SBC #0                      ; rows less one: the lines to a page
    STA lines+1
    TAY                         ; Y = lines left on this page
    LDA #0   : STA discaccess   ; the screen, at &FFE000
    LDA #&E0 : STA discaccess+1
    LDA #&FF : STA discaccess+2
.stringloop
    LDA discaccess+3            ; auto increment register
.next
    BEQ done
    JSR OSWRCH                  ; keeps A and Y
    CMP #10
    BNE stringloop
    DEY
    BNE stringloop
    LDX discaccess+3            ; a page shown: is there any more?
    BEQ done
    JSR OSRDCH                  ; any key (keeps X and Y)
    BCS escape
.lines
    LDY #0                      ; (a one row window never pages: Y wraps)
    TXA
    BNE next                    ; always
.escape
    LDA #126 : JSR OSBYTE       ; acknowledge it
.done
    PLA : AND #4                ; paged mode as it was
    BEQ notpaged
    LDA #14  : JSR OSWRCH
.notpaged
    PAGERTS
    PRINT "page 0 (help) spare bytes:", &FE00-9-P%

  ; no page switches to or from this one any more; the trailer stays so
  ; that every page a helper number can select has it
  PAGESWITCHORG
  PAGESWITCH
  ENDBLOCK &000
}
; Page 1: the status page and the Pi1MHz.cfg editor (helper 1).
; A terminal for the Pi, which does the rest (src/settings_helper.c,
; docs/dev/helper1-status-config.md): it sends a key in the command block at
; &FFFF00 (+0 command: 120 start, 121 a key; +1 the key; +2 the text
; window's width less one), waits for the answer, prints the text the Pi
; left at &DA0000 up to its &FF, and then either reads a key and goes
; round again (answer 0) or leaves (1).  An answer that never comes - a
; kernel without the service echoes &FF, busy, for ever - ends it after
; about 20 s rather than hanging the machine.  *FX4,1 and *FX229,1 while it
; runs (cursor keys and ESC as codes, for the editor), put back as they
; were.  It never switches page, so its variables live in the page.
SET_CMD_START = 120
SET_CMD_KEY   = 121
SET_TEXT_HI   = &DA
{
ORG &FD00
    LDA #4   : LDX #1 : LDY #0 : JSR OSBYTE : STX old4
    LDA #229 : LDX #1 : LDY #0 : JSR OSBYTE : STX old229
    LDA #SET_CMD_START : STA cmd
.send
    LDA #160 : LDX #8  : JSR OSBYTE ; X = the text window's left column (&308)
    STX left+1
    LDA #160 : LDX #10 : JSR OSBYTE ; X = its right column (&30A)
    TXA : SEC
.left
    SBC #0
    STA width                       ; the width less one
    LDA #0   : STA discaccess       ; the command block, &FFFF00
    LDA #&FF : STA discaccess+1 : STA discaccess+2
    LDA cmd   : STA discaccess+3
    LDA key   : STA discaccess+3
    LDA width : STA discaccess+3
    LDA #&FF : STA discaccess+4
    LDX #0 : LDY #0
    LDA #48 : STA tmo               ; 48 x 65536 polls: about 20 s
.wait
    LDA discaccess+4
    BPL answered
    DEX : BNE wait
    DEY : BNE wait
    DEC tmo : BNE wait
.noanswer
    LDA noanswertext,X : JSR OSASCI ; (X is 0 here)
    INX : CPX #noanswerend-noanswertext : BNE noanswer
    BEQ leave                       ; always
.answered
    STA result
    LDA #0 : STA discaccess : STA discaccess+1
    LDA #SET_TEXT_HI : STA discaccess+2
.print
    LDA discaccess+3                ; auto increment register
    CMP #&FF
    BEQ printed
    JSR OSWRCH
    JMP print
.printed
    LDA result
    BNE leave
    JSR OSRDCH
    BCC gotkey
    LDA #126 : JSR OSBYTE           ; an Escape all the same: acknowledge it
    LDA #27
.gotkey
    STA key
    LDA #SET_CMD_KEY : STA cmd
    JMP send
.leave
    LDA #4   : LDX old4   : LDY #0 : JSR OSBYTE
    LDA #229 : LDX old229 : LDY #0 : JSR OSBYTE
    PAGERTS
.noanswertext
    EQUS 13, "No answer from the Pi", 13
.noanswerend
.old4   EQUB 0
.old229 EQUB 0
.cmd    EQUB 0
.key    EQUB 0
.width  EQUB 0
.tmo    EQUB 0
.result EQUB 0
    PRINT "page 1 (status, settings) spare bytes:", &FE00-9-P%

    PAGESWITCHORG
    PAGESWITCH
    ENDBLOCK &100
}

; Helper 2's own pages: not helpers a user runs (each, run, returns), so at
; the end of the image, leaving the low numbers for helpers to come
SH_PG_HOOKS   = 48          ; the hooks' image and its copy loop
SH_PG_INSTALL = 49          ; the vectors, the state, the redirector
SH_PG_MORE    = 50          ; the page back after a soft BREAK, again, messages
SH_PG_PARSER  = 51          ; the *SR parser's image
SH_PG_COPY    = 52          ; the parser copied out, both pages relocated

; Page 2
; the screen redirector, with the Master's shadow screens
; (docs/dev/shadow-screen-plan.md).  On a Master it takes two pages at OSHWM
; for the hooks in shadowhooks.asm (BYTEV, WORDV, CLIV) and the *SR parser
; in shadowsr.asm above them, raising OSHWM and,
; when BASIC is the language with no program, BASIC's PAGE with it; then it
; tells the Pi the shadow state and runs the redirector (helper 24's code).
; With a program in memory it refuses: run it first (from !BOOT), or use
; helper 24.  On a BBC B or B+ it is helper 24.  Pages 48-52 carry on.
; BREAK puts CLIV, BYTEV, WORDV and WRCHV back (MEASURED, Beebium Master),
; so run it again after one, as before.
{
ORG &FD00
  CLC : BCC start           ; &FD00: run by hand
  SEC : BCS start           ; &FD03: the VFS ROM's, in its reset service call,
                            ; before BASIC is entered (so no BASIC to check)
.start
  ROR atreset               ; bit 7: the reset entry
  LDA #0 : LDX #1 : JSR OSBYTE
  CPX #3                    ; a Master (MEASURED: 3) or later
  BCS master
  LDX #24                   ; B, B+: helper 24, entered as any helper is (it has
  JMP &FC88                 ; no PAGESWITCH trailer for a page switch to land on)
.master
  LDA #0 : STA movepage     ; (a page's bytes can outlive a run)
  LDA &20B : STA sig+2      ; in already: BYTEV's page holds the hooks
  LDY #2
.sigloop
.sig
  LDA &FF00+SH_IMG_OFF,Y
  CMP sigtext,Y
  BNE notin
  DEY
  BPL sigloop
  LDX &20B                  ; in already: page 50, then 49, with their page
  LDA #SH_PG_MORE : LDY #LO(sh27_again-1)
  JMP &FDF7
.notin
  ASL atreset               ; C = the reset entry: a page switch keeps C, and
                            ; this page's bytes do not outlive one (each select
                            ; copies the page in fresh), so page 50 carries it
  LDA #SH_PG_MORE : LDY #LO(sh27_below-1)   ; the hooks' page below OSHWM already? (page 50)
  JMP &FDF7
.*sh2_take                  ; no: take two pages (C = the reset entry, from page 50)
  BCS raise                 ; at a reset: BASIC comes in after, at the new PAGE
  LDA #234 : LDX #0 : LDY #&FF : JSR OSBYTE
  TXA                       ; a Tube: the language is not in this memory
  BNE raise
  LDA #252 : LDX #0 : LDY #&FF : JSR OSBYTE
  STX lang+1
  LDA #187 : LDX #0 : LDY #&FF : JSR OSBYTE
.lang
  CPX #0                    ; BASIC is the language?
  BEQ basic
  LDX #sh27_msg_lang-sh27_msgs
  JMP refuse
.basic
  LDA #131 : JSR OSBYTE     ; Y = OSHWM's page
  CPY &18                   ; BASIC's PAGE
  BEQ atpage
  INY                       ; PAGE above both pages: BASIC is not in them (at
  CPY &18                   ; OSHWM+1 the parser would land on the program)
  BCC raise
  LDX #sh27_msg_prog-sh27_msgs        ; else not a BASIC this can follow
  JMP refuse
.atpage
  STY prog+2
.prog
  LDA &FF01                 ; the first line's number, or &FF: no program
  BPL program
  LDA #1 : STA movepage
  BNE raise                 ; always
.program
  LDX #sh27_msg_prog-sh27_msgs
  JMP refuse
.raise
  LDA #131 : JSR OSBYTE     ; Y = OSHWM's page: the hooks' page, the parser's above
  STY tpage
  INY : INY
  TYA : TAX
  LDA #180 : LDY #0 : JSR OSBYTE   ; OSHWM two pages up (MEASURED, S4)
  LDA movepage
  BEQ copy
  ; BASIC's PAGE up with it, and NEW there: the program is empty, so this
  ; is what NEW leaves (MEASURED, Beebium BASIC IV): &0D &FF at PAGE, TOP =
  ; LOMEM = VARTOP = PAGE+2, the variable and FN chains at &480-&4FF clear
  LDX tpage : INX : INX
  STX &18
  STX newp+2 : STX newp2+2
  LDA #13
.newp
  STA &FF00
  LDA #&FF
.newp2
  STA &FF01
  LDA #2
  STA &00 : STA &02 : STA &12
  STX &01 : STX &03 : STX &13
  LDA #0 : LDX #&7F
.clrvars
  STA &480,X
  DEX
  BPL clrvars
.copy
  LDX tpage                 ; page 48 copies the hooks there
  LDA #SH_PG_HOOKS : LDY #LO(sh25_copy-1)
  JMP &FDF7

.refuse                     ; X = the message, which page 50 prints
  LDA #SH_PG_MORE : LDY #LO(sh27_say-1)
  JMP &FDF7

.sigtext  EQUS "PiS"
.tpage    EQUB 0
.movepage EQUB 0
.atreset  EQUB 0

  PAGESWITCHORG
  PAGESWITCH
  ENDBLOCK &200
}

; Page 3
; ADFS
{
ORG &FD00
    LOADFILETOSWR "Pi1MHz/ADFS.rom"
    ENDBLOCK &300
}

; Page 4
; MMFS
{
ORG &FD00
    LOADFILETOSWR "Pi1MHz/SWMMFS.rom"
    ENDBLOCK &400
}

; Page 5
; MMFSv2
{
ORG &FD00
    LOADFILETOSWR "Pi1MHz/SWMMFS2.rom"
    ENDBLOCK &500
}
; Page 6
; BSROM
{
ORG &FD00
    LOADFILETOSWR "Pi1MHz/BSrom.rom"
    ENDBLOCK &600
}
; Page 7
; VFSROM
{
ORG &FD00
    LOADFILETOSWR "Pi1MHz/ATS.rom"
    ENDBLOCK &700
}
; Page 8
; ANFS for the BEEB
{
ORG &FD00
    LOADFILETOSWR "Pi1MHz/AUNFSBEEB.rom"
    ENDBLOCK &800
}
; Page 9
; ANFS for the M128
{
ORG &FD00
    LOADFILETOSWR "Pi1MHz/AUNFSM128.rom"
    ENDBLOCK &900
}
; Page 10
; User ROM10
{
ORG &FD00
    LOADFILETOSWR_MODE "Pi1MHz/ROM10*.rom", &41
    ENDBLOCK &A00
}
; Page 11
; User ROM11
{
ORG &FD00
    LOADFILETOSWR_MODE "Pi1MHz/ROM11*.rom", &41
    ENDBLOCK &B00
}
; Page 12
; User ROM12
{
ORG &FD00
    LOADFILETOSWR_MODE "Pi1MHz/ROM12*.rom", &41
    ENDBLOCK &C00
}
; Page 13
; User ROM13
{
ORG &FD00
    LOADFILETOSWR_MODE "Pi1MHz/ROM13*.rom", &41
    ENDBLOCK &D00
}
; Page 14
; User ROM14
{
ORG &FD00
    LOADFILETOSWR_MODE "Pi1MHz/ROM14*.rom", &41
    ENDBLOCK &E00
}
; Page 15
; User ROM15
{
ORG &FD00
    LOADFILETOSWR_MODE "Pi1MHz/ROM15*.rom", &41
    ENDBLOCK &F00
}

; Page 16
; 1MHz-WiFi with the UEF cassette filing system merged in (beeb/1mhz-wifi
; provides the WiFi half; the merged image carries a different licence -
; see CREDITS.md).
{
ORG &FD00
    LOADFILETOSWR "Pi1MHz/1mhz-wicfs.rom"
    ENDBLOCK &1000
}

; ---------------------------------------------------------------------------
; Page 17 : SD explorer entry - save state, trap BRK, set up MODE 7 screen
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP                     ; &FD01 is the GOTOPAGE-reachable entry
    TSX                     ; stack level to unwind to after a BRK
    STX old_stack
    LDA #4                  ; cursor keys return &88-&8B
    LDX #1
    LDY #0
    JSR OSBYTE
    STX old_fx4
    LDA #229                ; ESC returns ASCII 27
    LDX #1
    LDY #0
    JSR OSBYTE
    STX old_fx229
    LDX #7                  ; BRK redirector into page EXP_ERR
.stubcopy
    LDA stub,X
    STA brk_stub,X
    DEX
    BPL stubcopy
    LDA &0202
    STA old_brkv
    LDA &0203
    STA old_brkv_hi
    LDA #brk_stub AND &FF
    STA &0202
    LDA #brk_stub DIV 256
    STA &0203
    LDA #0
    STA zp_fshand
    VDUTAB vdutab, vdutabend
    GOTOPAGE EXP_DIR, 1

.stub
    EQUB &A9, EXP_ERR       ; LDA #EXP_ERR
    EQUB &8D, &88, &FC      ; STA &FC88
    EQUB &4C, &00, &FD      ; JMP &FD00

.vdutab
    EQUB 22,7                       ; MODE 7
    EQUB 23,1,0,0,0,0,0,0,0,0       ; cursor off
    EQUB 134 : EQUS "Pi1MHz SD card explorer"
    EQUB 31,0,24                    ; footer
    EQUB 133 : EQUS "RET=open/get P=put <-=up ESC=quit"
.vdutabend

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &1100
}


; ---------------------------------------------------------------------------
; Page 18
; fn-rom, the FujiNet filing system, built for the 1MHz bus: the Master
; build on a Master, the Model B build otherwise (docs/user/fujinet.md).
; ---------------------------------------------------------------------------
{
ORG &FD00
    LOADFILETOSWR_BY_MACHINE "Pi1MHz/fujinet", ".rom"
    ENDBLOCK &1200
}

; ---------------------------------------------------------------------------
; Helpers 19 and 20 : the Pi's serial stub hooked into INSV and IRQ1V
;
; Both pages are this macro, expanded once each.  The stub is the Pi's, in
; FRED (src/serial_redirect.c has its layout); the stub's FRED offset is
; patched into &FD07 by the Pi (src/helpers.c), so a relocated stub
; (Serial_addr=) needs no change here: that LDY # at &FD06 is also the first
; instruction of the probe both entries call.  Entry &FD00 hooks, &FD03
; unhooks; BREAK unhooks too.  Helper 19's page has no byte to spare.
;
; Each vector is taken on its own, as the TelnetD ROM's hookin does: one that
; is the stub's already is left (and its stash kept: the stub must never call
; itself); any other is stashed in the stub first - nothing runs the stub until
; the vector moves - and then pointed at it.  An IRQ1V into FRED or JIM that is
; not this stub is another program's hook (or a port: the RX gate's BIT reads
; the old IRQ1V target on every interrupt), and nothing is done.  So a stub of
; ours left in IRQ1V by a software BREAK is taken back, not refused.
;
;   ctrl    what goes to the stub's control port (+&28) when hooked: 1 says the
;           modem (RS423), &10 telnet mode (SER_CTL_* in src/serial_redirect.h)
;   report  TRUE: ctrl is ORed with the MODE, and the cursor goes first (&80 +
;           column, &E0 + row, then ctrl + MODE, which ends the report); also
;           *FX3,1 on the way in and *FX3,0 on the way out, and short messages
;           ended by OSNEWL
; ---------------------------------------------------------------------------
SER_INSV  = &022A
SER_IRQ1V = &0204
SER_TXOLD = &FC0A       ; stub offsets, indexed by Y = the stub base
SER_RXOLD = &FC0D
SER_EXOLD = &FC2B
SER_CTRL  = &FC28

MACRO SERHOOK ctrl, report
    JMP install             ; &FD00: hook the vectors
    JMP remove              ; &FD03: unhook them

; out: Y = stub offset, Z=1 if INSV already points at it; X kept.  No stub:
; reports it and leaves the helper.
.probe
    LDY #0                  ; &FD07: stub offset, patched by the Pi (0 = none)
    ASSERT probe = &FD06
    BEQ none
    LDA &FC00,Y : CMP #&E0 : BNE none        ; the stub's CPX #2
    LDA SER_INSV+1 : CMP #&FC : BNE probed
    CPY SER_INSV
.probed
    RTS
.none
    PLA : PLA
.fail
    LDX #msgnone-&FD00
    JMP print

.install
    JSR probe                                ; Y = the stub offset
    TYA : CLC : ADC #&0C : TAX               ; X = the stub's IRQ1V entry
    PHP : SEI                                ; both vectors are used in IRQs
    LDA SER_IRQ1V+1 : EOR #&FC : BNE notfred
    CPX SER_IRQ1V : BEQ irqin                ; the stub's already: kept as it is
.busy
    PLP                                      ; in FRED or JIM, not the stub: nothing done
  IF report
    JMP fail
  ELSE
    LDX #msgbusy-&FD00
    BNE print
  ENDIF
.notfred
    LSR A : BEQ busy                         ; JIM
    LDA SER_IRQ1V   : STA SER_RXOLD,Y : STA SER_EXOLD,Y   ; stash first: nothing runs
    LDA SER_IRQ1V+1 : STA SER_RXOLD+1,Y : STA SER_EXOLD+1,Y   ; the stub until the vectors move
.irqin
    JSR probe : BEQ insvin                   ; INSV the stub's already: kept as it is
    LDA SER_INSV    : STA SER_TXOLD,Y
    LDA SER_INSV+1  : STA SER_TXOLD+1,Y
.insvin
    STY SER_INSV                             ; both into the stub (no change to one that was)
    STX SER_IRQ1V
    LDA #&FC : STA SER_INSV+1 : STA SER_IRQ1V+1
    PLP
  IF report
    LDA #135 : JSR OSBYTE                    ; the screen MODE (Y) ...
    TYA : AND #7 : ORA #ctrl : PHA
    LDA #134 : JSR OSBYTE                    ; ... and the cursor (X = column, Y = row)
    TYA : ORA #&E0 : PHA
    TXA : ORA #&80
    LDY probe+1                              ; Y = the stub offset again
    STA SER_CTRL,Y                           ; &80 + column
    PLA : STA SER_CTRL,Y                     ; &E0 + row
    PLA : STA SER_CTRL,Y                     ; ctrl + MODE: the Pi may raise nIRQ now, and the
                                             ; end of the report
  ELSE
    LDA #ctrl : STA SER_CTRL,Y               ; the Pi may raise nIRQ now
  ENDIF
    LDA #156 : LDX #&40 : LDY #&1F : JSR OSBYTE  ; 6850: RTS high, no IRQs; keep format and divider
  IF report
    LDX #1 : LDA #msgon-&FD00 : BNE fx3      ; *FX3,1: the VDU stream to RS423 as well
  ELSE
    LDX #msgon-&FD00
    BNE print
  ENDIF

.remove
    LDX #msgnotin-&FD00
    JSR probe                                ; (X kept)
    BNE print                                ; not ours
    PHP : SEI
    LDA #0 : STA SER_CTRL,Y                  ; the Pi drops nIRQ first (and the stub goes back to RS423)
    LDA SER_TXOLD,Y   : STA SER_INSV
    LDA SER_TXOLD+1,Y : STA SER_INSV+1
    LDA SER_RXOLD,Y   : STA SER_IRQ1V
    LDA SER_RXOLD+1,Y : STA SER_IRQ1V+1
    PLP
  IF report
    LDX #0 : LDA #msgoff-&FD00               ; *FX3,0: the screen only
.fx3
    PHA : LDA #3 : LDY #0 : JSR OSBYTE : PLA : TAX
  ELSE
    LDX #msgoff-&FD00
  ENDIF
.print                                       ; the message at X, its last byte with bit 7 set
    LDA &FD00,X : PHA
    AND #&7F : JSR OSWRCH
    INX
    PLA : BPL print
  IF report
    JSR OSNEWL                               ; (the messages share this end of line)
  ENDIF
    PAGERTS

  IF report
.msgon    EQUS "Telnet", ASC("D")+&80
.msgoff   EQUS " Of", ASC("f")+&80
.msgnotin                              ; one text for the three ways it can fail:
.msgnone  EQUS " ", ASC("?")+&80
                                       ; not hooked in, the vector busy, no stub
  ELSE
.msgon    EQUS " Serial: Pi", 13, 10+&80
.msgoff   EQUS " Serial: 6850", 13, 10+&80
.msgnotin EQUS " Not hooked", 13, 10+&80
.msgbusy  EQUS " IRQ1V busy", 13, 10+&80
.msgnone  EQUS " No port", 13, 10+&80
  ENDIF
ENDMACRO

; ---------------------------------------------------------------------------
; Page 19 : serial redirector - the RS423 buffers, fed and drained by the Pi
;
; Hooks INSV (output buffer 2) and IRQ1V (input buffer 1) into the stub (see
; SERHOOK above), silences the 6850's interrupt bits (its divider and format
; stay, so &FD03 hands a working port back), and tells the Pi it may now raise
; nIRQ.
; ---------------------------------------------------------------------------
{
ORG &FD00
    SERHOOK 1, FALSE
    PRINT "helper 19 spare bytes:", &FE00-P%
    ENDBLOCK &1300
}

; ---------------------------------------------------------------------------
; Page 20 : telnet daemon - the keyboard and the screen, over the network
;
; The same stub as helper 19, hooked the same way (SERHOOK above), but it
; tells the Pi "telnet mode" (&10 + MODE in the control port, where helper 19
; says 1): what the Pi sends then goes into the MOS keyboard buffer, not the
; RS423 input buffer, so the real keyboard keeps working beside it and nothing
; needs *FX2.  It also sets *FX3,1, which copies everything the Beeb prints to
; RS423 and so to the Pi (src/telnetd.c has the network end).  Only OSBYTEs and
; the MOS vectors the BBC B, B+ and Master 128 share are used.  Entry &FD03
; undoes both, *FX3,0 included; BREAK undoes the hooks, and *FX3 with them.
; ---------------------------------------------------------------------------
{
ORG &FD00
    SERHOOK &10, TRUE
    PRINT "helper 20 spare bytes:", &FE00-P%
    ENDBLOCK &1400
}

; ---------------------------------------------------------------------------
; Page 21 : VFS, only into sideways RAM in banks 8, 3, 2, 1 or 0
;
; The other loaders hand the bank choice to page 47 (swrinstall), which tries
; every bank 15 to 0.  This one makes the same two passes itself over its own
; list - a RAM bank holding a ROM with the incoming title, then an empty RAM
; bank - and goes on to page 47's SWRfound with the bank selected, or to its
; noswr when none will do.  Page 47 then copies and resets as for any ROM.
; ---------------------------------------------------------------------------
{
ORG &FD00
    LDA     &F4
    PHA
    READROMFILE TRUE

.romread
.passlp
    LDA     #vfsbanksend-vfsbanks-1
    STA     idx
.banklp
    LDX     idx                     ; the last in the list first, as page 47
    LDA     vfsbanks, X             ; goes from 15 down
    STA     &F4
    STA     &FE30
    SWRBANKTEST banknxt, found
.banknxt
    DEC     idx
    BPL     banklp
    ASL     pass                    ; C = it was the first pass
    BCS     passlp
    LDY     #noswr-&FD01
    BNE     swrpage                 ; always
.found
    LDY     #SWRfound-&FD01
.swrpage
    LDA     #SWR_PAGE
    JMP     pageswitch

.copyright
    EQUB    0 : EQUS "(C)"
.pass
    EQUB    &80                     ; bit 7 set on the first pass
.idx
    EQUB    0
.vfsbanks
    EQUB    0, 1, 2, 3, 8
.vfsbanksend
.fopenstring
    EQUB    2, 0, 1 : EQUS "Pi1MHz/VFS.rom" : EQUB 0, 255

    PRINT "helper 21 spare bytes:", &FE00-9-P%
    PAGESWITCHORG
.pageswitch
    PAGESWITCH
    ENDBLOCK &1500
}

; ---------------------------------------------------------------------------
; Page 22 : the RAM probe's agent, running from the Pi's memory while the BBC is stopped.
; &FD00-&FD9F its code, &FDA0-&FDEF code the Pi writes for each call, &FDF0 the command
; (1 continue, 2 call), &FDF1 a sequence number, &FDF3-&FDF5 A, X and Y for the call, &FDFF
; the signature rp_in waits for.  A command is acted on when &FDF1 changes, so there's no
; clearing to race with.  It keeps what it saves on the stack, under the frame, with no RAM of
; its own: with S as reported (the frame at S+1 to S+3), A is at S, X at S-1, Y at S-2, and the
; program's services port pointer below them.  The Pi, which knows S, changes them there for a
; continue with new registers.  It waits and runs the Pi's code here, on the bus.
; ---------------------------------------------------------------------------
{
ORG &FD00
    TXA                  ; X and Y on the stack, under A (rp_in's)
    PHA
    TYA
    PHA
    LDA &FCA8            ; the program's services port pointer, for afterwards
    PHA
    LDA &FCA7
    PHA
    LDA &FCA6
    PHA
    LDA #0
    JSR port
    TSX                  ; the report: Y, X, A, P, PC low, PC high, as they are on the stack...
    LDY #6
.report
    LDA &0104,X
    STA &FCA9
    INX
    DEY
    BNE report
    TXA                  ; ...then S, with the frame on the stack
    STA &FCA9
    LDA #1
    STA &FCA9            ; +HALTED_AT: halted
                         ; Y = 0: no command seen yet (the Pi's sequence numbers aren't 0)
.wait
    CPY &FDF1            ; until a new sequence number, a new command (the Pi writes it last)
    BEQ wait
    LDY &FDF1
    LDA &FDF0
    CMP #1
    BNE call
    LDA #RP_HALTED_AT
    JSR port
    LDA #0
    STA &FCA9            ; not halted
    PLA                  ; the program's pointer back
    STA &FCA6
    PLA
    STA &FCA7
    PLA
    STA &FCA8
    PLA                  ; Y back
    TAY
    LDA #BACK_SEL        ; and the window as the stop found it (JIM RAM, or a helper's page as
    JMP rp_exit          ; it was left): out through rp_exit, in FRED
.call
    LDA &FDF3
    LDX &FDF4
    LDY &FDF5
.*rp_calljsr
    JSR &FDA0            ; the Pi's code
    PHP
    PHA
    LDA #RP_CALL_AT
    JSR port
    PLA
    STA &FCA9            ; A, X, Y, P
    STX &FCA9
    STY &FCA9
    PLA
    STA &FCA9
    LDY &FDF1
    STY &FCA9            ; the sequence number, last: the Pi waits for it
    JMP wait
.port
    STA &FCA6            ; the services port at the report, plus A
    LDA #0
    STA &FCA7
    LDA #RP_REPORT_HI
    STA &FCA8
    RTS
    ASSERT P% <= &FDA0
    PRINT "helper 22 (probe agent) spare bytes:", &FDA0-P%
    SKIPTO &FDFE
    EQUB RP_VERSION          ; RP_VERSION in ramprobe.h: this page and the firmware agree
    EQUB RP_AGENT_PAGE
    ENDBLOCK &1600
}
; What the Pi writes, checked against src/ramprobe.h (a change here wants one there).
ASSERT rp_calljsr + 1 - &FD00 = &61        ; RP_AGENT_JSR
ASSERT rp_irq2 = &FC6F                   ; RP_FRED_A, RP_HOOK_IRQ2
ASSERT rp_in = &FC74                     ; RP_FRED_A + RP_IN_AT, where the Pi writes its PHA
ASSERT rp_event = &FC8F                  ; RP_FRED_B, RP_HOOK_EVENT
ASSERT rp_fred_c = &FCB0                 ; RP_FRED_C
ASSERT RP_FRED_A_LEN = 24                ; RP_FRED_A_LEN
ASSERT RP_FRED_B_LEN = 17                ; RP_FRED_B_LEN
ASSERT RP_FRED_C_LEN = 7                 ; RP_FRED_C_LEN

; ---------------------------------------------------------------------------
; Page 23 : the RAM probe's install, typed once after switching on: X%=23:CALL &FC88.
; It points EVNTV and IRQ2V at the hooks in FRED, writing what they pointed at into the hooks'
; JMPs, unless they point at the hooks already (the line typed twice), and puts the JMP for the
; NMI at &0D00, if the Pi has put the FRED code in (else it does nothing).  It tells the Pi, turns the vsync event on (rung 0), sets *KEY10 to the line, so
; every soft Break puts it all back by itself, and says so.  The key runs the CALL only where
; HIMEM is under 40000: the BBC's own BASIC, never a second processor's, where &FC88 is RAM.
; Y%=1 (CALL passes its low byte in Y, which &FC88 leaves alone) keeps the BBC's own *KEY10:
; X%=23:Y%=1:CALL &FC88.  Its OS calls are safe: this is the foreground, called from BASIC,
; never from a stop.  It uses &70-&73, BASIC's zero page for CALLs.
; The FRED code itself is here too, at the end, for the Pi to copy (rp_fred).
; ---------------------------------------------------------------------------
{
ORG &FD00
    LDA rp_in            ; rp_in's PHA there?  Only a kernel that knows this 6502code.bin is its
    CMP #&48             ; own (RP_VERSION) writes one, and GET /bbc says so when it isn't: hook
    BNE said             ; nothing, or the way out (BACK_SEL) would mean something else
    TYA                  ; Y%, for later
    PHA
    SEI
    LDX #3
.setup
    LDA olds,X           ; &70-&73: where each hook keeps its old vector
    STA &70,X
    DEX
    BPL setup
    LDX #2
.nmi
    LDA nmijmp,X         ; the NMI's JMP at &0D00
    STA RP_NMI,X
    DEX
    BPL nmi
    LDX #2               ; IRQ2V (X=2), then EVNTV (X=0)
.vec
    LDY voff,X
    LDA &0200,Y
    CMP hooklo,X
    BNE vset
    LDA &0201,Y
    CMP #&FC
    BEQ vnext            ; already the hook: keep the old value it has
.vset
    LDA &0200,Y          ; the old value into the hook's JMP, in FRED
    STA (&70,X)
    INC &70,X
    LDA &0201,Y
    STA (&70,X)
    LDA hooklo,X
    STA &0200,Y
    LDA #&FC
    STA &0201,Y
.vnext
    DEX
    DEX
    BPL vec
    CLI
    LDA #RP_INSTALLED_AT ; tell the Pi
    STA &FCA6
    LDA #0
    STA &FCA7
    LDA #RP_REPORT_HI
    STA &FCA8
    LDA #RP_INSTALLED
    STA &FCA9
    LDA #14              ; the vsync event on: OSBYTE 14,4
    LDX #4
    JSR OSBYTE
    PLA                  ; Y%=1 keeps the BBC's own *KEY10
    CMP #1
    BEQ kept
    LDX #LO(keyline)
    LDY #HI(keyline)
    JSR &FFF7            ; OSCLI
.kept
    LDX #0
.say
    LDA msg,X            ; "Pi1MHz probe on"
    BEQ said
    JSR &FFE3
    INX
    BNE say
.said
    LDX #&FF
    JMP &FC88
.msg
    EQUS "Pi1MHz probe on", 13, 0
.keyline
    EQUS "KEY10 X%=23:IF HIMEM<40000 CALL &FC88|M", 13
.voff                    ; each vector's place in page 2 and its hook, for X = 0 and 2
    EQUB LO(RP_EVNTV)
hooklo = voff + 1
    EQUB LO(rp_event), LO(RP_IRQ2V), LO(rp_irq2)
.olds                    ; (&70,X): X=0 the EVNTV hook's JMP operand, X=2 the IRQ2V hook's
    EQUW rp_event+1, rp_irq2+1
.nmijmp
    JMP rp_in            ; for &0D00
    PRINT "helper 23 (probe install) spare bytes:", &FDFF-RP_FRED_LEN-P%
    SKIPTO &FDFF-RP_FRED_LEN
.*rp_fred                ; the FRED code, blocks A, B and C, for the Pi to copy
    SKIP RP_FRED_LEN
    EQUB RP_INSTALL_PAGE
    COPYBLOCK RP_SCRATCH, RP_SCRATCH + RP_FRED_LEN, rp_fred
    ENDBLOCK &1700
}
CLEAR RP_SCRATCH, RP_SCRATCH + &100
ASSERT rp_fred - &FD00 = &CF             ; RP_FRED_IN_PAGE

; ---------------------------------------------------------------------------
; Page 24 : helper 24, the redirector without shadow screens; pages 48-52
; (SH_PG_*) are the ones helper 2 runs on.  Pages 25-30 : free for future helpers
;
; Free slots, so a new helper can be added without moving the explorer's
; pages and rewriting every GOTOPAGE in it.  Each answers like any finished
; helper page, so running one before it does anything simply returns.
; (The telnet auto-start ROM, telnetd.rom, is loaded like any other ROM: no helper.)
; ---------------------------------------------------------------------------

; Page 24
; the oswrch redirector without shadow screens: helper 2 before the Master's
; shadow screens came in (2026-11), for anyone who does not want PAGE raised.
; Helper 2 runs it on a BBC B or B+, and enters at &FD09 itself.
{
ORG &FD00
  ; three entries, told apart by A: &FD00 and &FD03 send the MODE, &FD09
  ; (helper 2's, which has sent it) does not.  Each &2C is a BIT abs that
  ; steps over the next entry's two bytes.
  LDA #0 : EQUB &2C         ; &FD00
  LDA #0 : EQUB &2C         ; &FD03
  EQUB 0, 0 : EQUB &2C      ; (stepped over), then &2C over &FD09's LDA #1
  ASSERT P% = &FD09
  LDA #1                    ; &FD09
  STA nomode
  JSR setupredirector
.oswtchredirectexit
  PAGERTS

.setupredirector

  JSR hookremv

  LDA &20F
  CMP #(newoswrch DIV 256)
  BNE redirectnextbyte
  RTS

.redirectnextbyte

  STA newoswrch+4+1

  LDA &20E
  STA newoswrch+4

  LDA #(newoswrch MOD 256)
  STA &20E
  LDA #(newoswrch DIV 256)
  STA &20F

    LDA #&A0 : LDX #&55 : JSR OSBYTE  :\ Read current MODE

  ; Change mode on pi (unless helper 2 has)
    LDA nomode : BNE modesent
    LDA #22: STA newoswrch :STX newoswrch
.modesent

  ; read cursor enabled state directly from hardware
    LDA #10: STA &FE00: LDA &FE01 : PHA
    LDA #32: STA &FE01 ; disable beeb cursor

  ; now copy existing screen

  ; read screen width
    LDA #160: LDX #9 : JSR OSBYTE ; read screen width ; Y = width
    INY
    STY screenwidth+1 ; store screen width in variable
  ; read current cursor position

    LDA #134 : JSR OSBYTE ; get current cursor position X = HPOS, Y = VPOS
    INX:INY
    STX xcounter : STY ycounter

; set cursor position to the top of screen

    LDA #30 : JSR newoswrch+3    ; VDU 30: the text window's top left, as VDU 31,0,0

    ; disable Pi cursor
    LDX #0 : JSR cursoronoff
    BEQ dofirstchar           ; always: cursoronoff ends on Z set (DEY to 0)

.screenwidth
    LDA #0
    STA xcounter
.loopcopyscreen
    LDA #9 : JSR newoswrch+3  ; advance cursor

.dofirstchar
    ; loop read screen characters
    LDA #135 : JSR OSBYTE ; x = Char ; Y screen mode
    TXA : BNE copychar    ; 0: a cell the MOS cannot read (graphics over it) -
    LDA #' '              ; send a space, so the Pi's cursor keeps step
.copychar
    STA newoswrch ; write char to new screen

    DEC xcounter
    BNE loopcopyscreen

    DEC ycounter
    BNE screenwidth

    LDA #8 : STA newoswrch    ; the last read was the cell under the cursor: step the Pi back onto it

    LDX #0
  ;  LDA #10: STA &FE00 ; re-enable beeb cursor
    PLA :; STA &FE01

    CMP #32
    BEQ restorecursoroff
    INX
.restorecursoroff
.cursoronoff                  ; X = 0 off, 1 on: VDU 23,1,X,0,0,0,0,0,0,0
    LDA #23 : JSR newoswrch+3 ;STA newoswrch ; just the Pi cursor
    LDA #1 : JSR newoswrch+3
    TXA : LDY #8
.cursoronoffloop
    JSR newoswrch+3
    LDA #0 : DEY
    BNE cursoronoffloop

    RTS

.nomode
    EQUB 0
.xcounter
    EQUB 0
.ycounter
    EQUB 0

; The copy cursor: the MOS moves it without WRCHV, so the Pi's stubs at
; editcursor watch REMV (OSRDCH takes each key there and keeps calling it
; while it waits) and INSV (a key going into the keyboard buffer arms the
; REMV stub's report).  Each hooked like WRCHV: whatever the vector holds is
; chained, unless it is the stub already or the stub has run since the reset
; (a Master's BREAK can leave it in the chain behind a ROM's claim: hooked
; again, its saved vector would lead back to itself).  The old vector goes
; at +1/+2 of either stub (the Pi moves INSV's on to its JMP).  Not there
; (Editcursor_addr off) = no hook.  SEI: both vectors are called from
; interrupts.
ec_live = editcursor+&27    ; +0 the INSV stub has run since the reset, +2 REMV
.hookremv
  LDA editcursor+3 : CMP #&8A : BNE hookremvdone ; the REMV stub's TXA
  PHP : SEI
  LDX #2                                         ; X = 2 REMV (&22C), 0 INSV (&22A)
.hookloop
  LDY ecstub,X                                   ; the stub's FRED offset
  LDA &22B,X : CMP #&FC : BNE hooknow
  TYA : CMP &22A,X : BEQ hooknext                ; the stub already
.hooknow
  LDA ec_live,X : BNE hooknext                   ; in the chain already, behind another claim
  LDA &22A,X : STA &FC01,Y
  LDA &22B,X : STA &FC02,Y
  TYA : STA &22A,X
  LDA #&FC : STA &22B,X
.hooknext
  DEX : DEX : BPL hookloop
  PLP
.hookremvdone
  RTS
.ecstub
  EQUB (editcursor+&1A) MOD 256, 0, editcursor MOD 256

  PRINT "page 24 spare bytes:", &FE00-P%
  ENDBLOCK &1800
}

; Page 48 (SH_PG_HOOKS; not a helper: run by itself it returns)
; helper 2's hooks, assembled here for this page; copied to the page helper 2
; took at OSHWM, at the same offset, so only the high bytes of their operands
; that name this page or the parser's change (pages 51, 52)
SHADOW_TEST = 0
SH_IMG_OFF = 5
SH_TRAMP = 256-9            ; in the hooks' page: a copy of PAGESWITCH (page 49)
ORG &FD00
    PAGERTS
    ASSERT P% = &FD00+SH_IMG_OFF
IMG_BASE = &FD00+SH_IMG_OFF
INCLUDE "shadowhooks.asm"
ASSERT SH_IMG_OFF + sh_end - sh_start <= SH_TRAMP
.sh25_copy                  ; X = the page
    STX sh25_dst+2
    LDY #0
.sh25_loop
    LDA sh_start,Y
.sh25_dst
    STA &FF00+SH_IMG_OFF,Y
    INY
    CPY #sh_end-sh_start
    BNE sh25_loop
    LDA #SH_PG_COPY : LDY #LO(sh29_copy-1)   ; X = the page still
    JMP &FDF7
    PAGESWITCHORG
    PAGESWITCH
    ENDBLOCK SH_PG_HOOKS*&100

; Page 49 (SH_PG_INSTALL; not a helper: run by itself it returns)
; helper 2 again: the vectors hooked (pages 48, 51, 52 have put the hooks in), then the
; shadow state told to the Pi through the hooks themselves, the MODE, and the
; redirector (helper 24 at &FD09)
{
ORG &FD00
    PAGERTS
.*sh26_install              ; X = the hooks' page
    STX tp
    LDA #234 : LDX #0 : LDY #&FF : JSR OSBYTE
    TXA : AND #&80          ; &80: a Tube (OSBYTE 234 gives &FF)
    LDX tp : STX fl+2
.fl
    STA &FF00+SH_IMG_OFF+sh_flags-sh_start
    LDA tp : STA ov+2 : STA ov2+2
    PHP
    SEI
    LDY #4                  ; CLIV, BYTEV, WORDV
.hook
    LDX chain,Y             ; the old vector into the hook's JMP
    LDA &208,Y
.ov
    STA &FF00,X
    LDA &209,Y
.ov2
    STA &FF01,X
    LDA entry,Y
    STA &208,Y
    LDA tp
    STA &209,Y
    DEY
    DEY
    BPL hook
    PLP
    INC fresh               ; just put in (0 as the page comes: helper 2 again)
    JMP sh26_state
.*sh26_again                ; X = the hooks' page (page 50, when they are in already):
    STX tp                  ; the switch to helper 24 below copies PAGESWITCH there
.sh26_state
    LDA #114 : LDX #0 : JSR OSBYTE   ; the next MODE's shadow flag: these two
    LDA #114 : JSR OSBYTE            ; calls put it back (it returns the old,
                                     ; MEASURED), and the hook tells the Pi both
    LDA fresh               ; hooks just put in: the MODE and the screen copy
    BNE mode                ; always (the Pi starts following the screens now)
    LDA &20F
    CMP #&FC                ; in already, redirector too: the Pi has the screen
    BEQ state
.mode
    LDA #&A0 : LDX #&55 : JSR OSBYTE ; X = the MODE
    LDA &FE34 : AND #2      ; ACCCON E: VDU draws into the shadow screen
    BEQ nosh
    TXA : ORA #&80 : TAX
.nosh
    LDA #22 : STA newoswrch : STX newoswrch
.state
    LDA &FE34 : AND #2      ; OSBYTE 112 and 113 as they stand now (E, D):
    LSR A : ADC #1 : TAX    ; 1 main, 2 shadow
    LDA #112 : JSR OSBYTE
    LDA &FE34 : AND #1
    CLC : ADC #1 : TAX
    LDA #113 : JSR OSBYTE
    LDA &20F
    CMP #&FC
    BNE run
    LDA fresh
    BEQ done                ; in already, redirector too: nothing more
    PHP                     ; hooks just put in, the old redirector in: take
    SEI                     ; it out, so helper 24 puts it back with its copy
    LDA newoswrch+4         ; (WRCHV as it was, kept in its FRED stub)
    STA &20E
    LDA newoswrch+5
    STA &20F
    PLP
.run
    ; the redirector, helper 24 at &FD09.  A page switch runs the trailer's
    ; second half from the page it lands on, and page 24 has none, so the
    ; switch runs from a copy in the hooks' page (spare bytes past them)
    LDA tp : STA tr+2 : STA tj+2
    LDY #8
.trcopy
    LDA &FDF7,Y             ; this page's own trailer (PAGESWITCH)
.tr
    STA &FF00+SH_TRAMP,Y
    DEY
    BPL trcopy
    LDA #24 : LDY #8
.tj
    JMP &FF00+SH_TRAMP
.done
    PAGERTS

.tp      EQUB 0
.fresh   EQUB 0
.chain   EQUB SH_IMG_OFF+sh_chain_cli+1-sh_start, 0
         EQUB SH_IMG_OFF+sh_chain_byte+1-sh_start, 0
         EQUB SH_IMG_OFF+sh_chain_word+1-sh_start
.entry   EQUB LO(SH_IMG_OFF+sh_cli-sh_start), 0
         EQUB LO(SH_IMG_OFF+sh_byte-sh_start), 0
         EQUB LO(SH_IMG_OFF+sh_word-sh_start)

    PRINT "page 49 (helper 2) spare bytes:", &FDF7-P%
    PAGESWITCHORG
    PAGESWITCH
    ENDBLOCK SH_PG_INSTALL*&100
}

; Page 50 (SH_PG_MORE; not a helper: run by itself it returns)
; what of helper 2 does not fit in page 2: taking back the hooks' page after
; a soft BREAK (sh27_below), the way back in when the hooks are in already
; (sh27_again), and its messages (sh27_say)
{
ORG &FD00
    PAGERTS
.*sh27_below               ; a soft BREAK keeps OSHWM but puts the vectors
    ROR hwm                 ; bit 7 = C, page 2's reset entry, for .take
    LDA #131 : JSR OSBYTE   ; back (MEASURED, Master): two pages below OSHWM is
    DEY : DEY               ; then still the hooks' (their signature at +5).
    STY sig27+2             ; Take it again - no raise, BASIC untouched -
    LDX #2                  ; rather than climbing a page and copying the
.sig27loop                  ; hooks over the program there
.sig27
    LDA &FF00+SH_IMG_OFF,X
    CMP sig27text,X
    BNE take
    DEX
    BPL sig27loop
    TYA : TAX               ; X = that page
    CPY &209                ; CLIV or WORDV still in it: the hooks are live,
    BEQ sh27_again          ; with BYTEV claimed by something since - not a
    CPY &20D                ; soft BREAK.  Copying over them would chain each
    BEQ sh27_again          ; to itself: treat them as in already
    ; page 48 copies the hooks in again
    LDA #SH_PG_HOOKS : LDY #LO(sh25_copy-1)
    JMP &FDF7
.take
    ASL hwm                 ; C = the reset entry again, for page 2
    LDA #2 : LDY #LO(sh2_take-1)
    JMP &FDF7
.sig27text EQUS "PiS"
.*sh27_again                ; X = the hooks' page
    STX pg
    INX : INX               ; OSHWM still above the hooks and the parser?  (A
    STX hwm                 ; BREAK puts OSHWM back; were the vectors left,
    LDA #131 : JSR OSBYTE   ; BASIC would land on them)
    CPY hwm
    BCS hwmok
    LDX hwm
    LDA #180 : LDY #0 : JSR OSBYTE
.hwmok
    LDX pg                  ; the state again, and the screen copy
    LDA #SH_PG_INSTALL : LDY #LO(sh26_again-1)
    JMP &FDF7
.*sh27_say                  ; X = the message
    LDA sh27_msgs,X
    BEQ said
    JSR OSASCI
    INX
    BNE sh27_say
.said
    PAGERTS
.hwm EQUB 0
.pg  EQUB 0
.*sh27_msgs
.*sh27_msg_prog   EQUS "Program in memory: NEW, then helper 2 again, or helper 24 (PAGE stays)", 13, 0
.*sh27_msg_lang   EQUS "Helper 2 needs BASIC as language: or use helper 24", 13, 0
    PRINT "page 50 (helper 2) spare bytes:", &FDF7-P%
    PAGESWITCHORG
    PAGESWITCH
    ENDBLOCK SH_PG_MORE*&100
}

; Page 51 (SH_PG_PARSER; not a helper: run by itself it returns)
; helper 2's *SR parser (shadowsr.asm), assembled a page above the hooks
; (&FE05) and carried here, at the hooks' offset: it fills the page, so
; page 52 copies it out
CLEAR &FE00, &FF00
INCLUDE "shadowsr.asm"
{
ORG &FD00
    PAGERTS
    ASSERT P% = &FD00+SH_IMG_OFF
    COPYBLOCK sr_start, sr_end, &FD00+SH_IMG_OFF
    ORG &FD00+SH_IMG_OFF+sr_end-sr_start
    PAGESWITCHORG
    PAGESWITCH
    ENDBLOCK SH_PG_PARSER*&100
}
CLEAR &FE00, &FF00

; Page 52 (SH_PG_COPY; not a helper: run by itself it returns)
; helper 2 again: the parser into the page above the hooks', then every
; listed high byte in both pages - each names one of the two pages as
; assembled (&FD, &FE) - moved to the pages they are in; page 49 carries on.
; Page 51 is read from a copy loop put in the hooks' page, past their image
; (where the parser's block goes later): the JIM window can show only one
; page, and page 51 has no room for its own loop.  A page's bytes come back
; as the 6502code.bin has them each time it is selected (helpers.c), so the
; hooks' page comes back from the loop in X, not in tp29.
SH29_LOOP = SH_IMG_OFF + sh_end - sh_start    ; the loop's offset in the hooks' page
{
ORG &FD00
    PAGERTS
.*sh29_copy                  ; X = the hooks' page
    STX tp29
    STX lp+2
    LDY #loop_end-loop-1
.put                         ; the loop into the hooks' page
    LDA loop,Y
.lp
    STA &FF00+SH29_LOOP,Y
    DEY
    BPL put
    LDA tp29                 ; ... its store into the parser's page, and the
    STA lp2+2                ; hooks' page for the way back
    STA lp3+2
    STA jl0+2
.lp3
    STA &FF00+SH29_LOOP+back+1-loop
    TAX
    INX
    TXA
.lp2
    STA &FF00+SH29_LOOP+dst+2-loop
.jl0
    JMP &FF00+SH29_LOOP      ; the hooks' page
.loop                        ; runs in the hooks' page
    LDA #SH_PG_PARSER : STA &FC88   ; the parser's page into the JIM window, then a wait: the
    LDY #0                   ; window fills from its low end, and a read of its
.w1                          ; top too soon after the switch got the old byte
    DEY                      ; (MEASURED: its last byte came out 0)
    BNE w1
    LDY #sr_end-sr_start-1
.ll
    LDA &FD00+SH_IMG_OFF,Y
.dst
    STA &FF00+SH_IMG_OFF,Y
    DEY
    CPY #&FF
    BNE ll                   ; (relative: the same where the loop runs)
.back
    LDX #0                   ; the hooks' page (written above)
    LDA #SH_PG_COPY : STA &FC88     ; back here, with the same wait
.w2
    DEY
    BNE w2
    JMP sh29_reloc
.loop_end
.sh29_reloc                  ; X = the hooks' page
    STX tp29
    TXA                      ; the move: assembled at &FD and &FE, now at tp29 and tp29+1
    SEC
    SBC #HI(IMG_BASE)
    STA delta
    LDX tp29
    LDY #SH_NRELOC-1
    LDA #LO(tablea)
    JSR reloc
    LDX tp29
    INX
    LDY #SR_NRELOC-1
    LDA #LO(tableb)
    JSR reloc
    LDX tp29                 ; page 49: the vectors
    LDA #SH_PG_INSTALL : LDY #LO(sh26_install-1)
    JMP &FDF7
.reloc                       ; X = the page, Y = the table's last, A = LO(the table)
    STX rd+2
    STX wr+2
    STA tb+1
.relocl
.tb
    LDX &FD00,Y              ; an offset in that page's image
.rd
    LDA &FF00+SH_IMG_OFF,X
    CLC
    ADC delta
.wr
    STA &FF00+SH_IMG_OFF,X
    DEY
    BPL relocl
    RTS
.tp29    EQUB 0
.delta   EQUB 0
.tablea  SH_RELOC_TABLE
.tableb  SR_RELOC_TABLE
    ASSERT SH29_LOOP + loop_end - loop <= SH_TRAMP
    PRINT "page 52 (helper 2) spare bytes:", &FDF7-P%
    PAGESWITCHORG
    PAGESWITCH
    ENDBLOCK SH_PG_COPY*&100
}

; Pages 25-30: free for future helpers
FOR n, 25, 30
{
    ORG &FD00
    PAGERTS
    ENDBLOCK n*&100
}
NEXT


; ---------------------------------------------------------------------------
; Page 31 : key dispatch loop
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP
.keyloop                    ; &FD01
    JSR OSRDCH
    CMP #27
    BNE notesc
    GOTOPAGE EXP_EXIT, 1
.notesc
    CMP #&8B
    BEQ up
    CMP #&8A
    BEQ down
    CMP #&88
    BEQ left
    CMP #13
    BEQ enter
    AND #&DF                ; fold lower case
    CMP #'G'
    BEQ enter
    CMP #'U'
    BEQ left
    CMP #'P'
    BEQ doput
    JMP keyloop

.up
    LDA zp_sel
    BEQ keyloop
    STA zp_oldsel
    DEC zp_sel
    LDA zp_sel
    CMP zp_top
    BCS tworow              ; still on screen
    SEC                     ; off the top: show the previous page whole,
    SBC #19                 ; with the selection on its last row
    BCS settop
    LDA #0                  ; first page
.settop
    STA zp_top
    JMP fullrows
.down
    LDX zp_sel
    INX
    CPX zp_count
    BCS keyloop
    LDA zp_sel
    STA zp_oldsel
    STX zp_sel
    TXA
    SEC
    SBC #19
    BCC tworow              ; sel < 19 always fits
    CMP zp_top
    BCC tworow
    BEQ tworow
    STX zp_top              ; off the bottom: start a new page here (X = sel)
.fullrows
    GOTOPAGE EXP_DRAW, 4
.tworow
    GOTOPAGE EXP_DRAW, 1
.left
    GOTOPAGE EXP_CD, 4
.enter
    LDA zp_count
    BEQ keyloop
    LDA zp_sel
    SETRECPTR 0
    LDA discaccess+3        ; attribute byte
    AND #AM_DIR
    BNE isdir
    GOTOPAGE EXP_GET1, 1
.isdir
    GOTOPAGE EXP_CD, 1
.doput
    GOTOPAGE EXP_PUT1, 1

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &1F00
}

; ---------------------------------------------------------------------------
; Page 32 : read current directory into records at &D00000
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP                     ; &FD01
    SETCMDPTR &FC
    LDA #7                  ; fopendir
    STA discaccess+3
    LDA #0                  ; "" = current directory
    STA discaccess+3
    DOCMD &FC
    LDA #0
    STA zp_count
.rdloop
    LDA #0                  ; command block again (mid/hi still &FC/&FF)
    STA discaccess
    LDA #17                 ; readdir-ex
    STA discaccess+3
    LDA #4                  ; skip to destination field
    STA discaccess
    LDA zp_count            ; dest = &D00000 + count*128
    LSR A
    TAX
    LDA #0
    ROR A
    STA discaccess+3        ; dest lo
    TXA
    STA discaccess+3        ; dest mid
    LDA #recs_hi
    STA discaccess+3        ; dest hi
    LDA #0
    STA discaccess+3        ; dest top byte must be 0
    DOCMD &FC
    BNE rddone              ; 20 = no more entries (or error)
    INC zp_count
    LDA zp_count
    CMP #250
    BCC rdloop
.rddone
    LDA #0                  ; fclosedir
    STA discaccess
    LDA #8
    STA discaccess+3
    DOCMD &FC
    LDA #0
    STA zp_sel
    STA zp_top
    GOTOPAGE EXP_DRAW2, 1

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &2000
}

; ---------------------------------------------------------------------------
; Page 33 : draw path row, then fall on to the rows
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP                     ; &FD01
    SETCMDPTR &FC
    LDA #18                 ; getcwd -> &D80000
    STA discaccess+3
    LDA #4
    STA discaccess
    LDA #0
    STA discaccess+3        ; dest lo
    STA discaccess+3        ; dest mid
    LDA #chunk_hi
    STA discaccess+3        ; dest hi
    LDA #0
    STA discaccess+3
    DOCMD &FC
    LDA #31                 ; TAB(0,1)
    JSR OSWRCH
    LDA #0
    JSR OSWRCH
    LDA #1
    JSR OSWRCH
    LDA #130                ; green
    JSR OSWRCH
    LDA #0
    STA discaccess
    STA discaccess+1
    LDA #chunk_hi
    STA discaccess+2
    LDX #38
.ploop
    LDA discaccess+3
    BEQ pad
    JSR OSWRCH
    DEX
    BNE ploop
    BEQ prows
.pad
    LDA #' '
.padloop
    JSR OSWRCH
    DEX
    BNE padloop
.prows
    GOTOPAGE EXP_DRAW, 4

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &2100
}

; ---------------------------------------------------------------------------
; Page 34 : row rendering
;   entry &FD01 : redraw oldsel + sel rows (selection moved)
;   entry &FD04 : redraw all 20 rows
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP
    JMP tworow              ; &FD01
    JMP rowsall             ; &FD04
.tworow
    LDA zp_oldsel
    STA zp_idx
    JSR drawrow
    LDA zp_sel
    STA zp_idx
    JSR drawrow
    GOTOPAGE EXP_KEY, 1
.rowsall
    LDA zp_top
    STA zp_idx
    LDA #20
    STA zp_rows
.rowloop
    JSR drawrow
    INC zp_idx
    DEC zp_rows
    BNE rowloop
    GOTOPAGE EXP_KEY, 1

.drawrow
    LDA zp_idx              ; screen row = idx - top + 2
    SEC
    SBC zp_top
    CLC
    ADC #2
    TAY
    LDA #31
    JSR OSWRCH
    LDA #0
    JSR OSWRCH
    TYA
    JSR OSWRCH
    LDA zp_idx
    CMP zp_count
    BCS blankrow
    LDA zp_idx
    SETRECPTR 0
    LDA discaccess+3        ; attribute
    AND #AM_DIR
    BEQ isfile
    LDA #131                ; yellow directory
    BNE selchk
.isfile
    LDA #135                ; white file
.selchk
    LDX zp_idx
    CPX zp_sel
    BNE notsel
    LDA #130                ; green selection
.notsel
    JSR OSWRCH
    LDA zp_idx              ; back to record+8: the display line
    LSR A
    LDA #0
    ROR A
    ORA #8
    STA discaccess
    LDX #38
.dloop
    LDA discaccess+3
    JSR OSWRCH
    DEX
    BNE dloop
    RTS
.blankrow
    LDX #39
    LDA #' '
.bloop
    JSR OSWRCH
    DEX
    BNE bloop
    RTS

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &2200
}

; ---------------------------------------------------------------------------
; Page 35 : change directory
;   entry &FD01 : into the selected entry     entry &FD04 : up ".."
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP
    JMP cdsel               ; &FD01
    JMP cdup                ; &FD04
    JMP installed           ; &FD07 : transfer page ready
    JMP gotname             ; &FD0A : raw name now in the transfer page
    JMP named               ; &FD0D : ... and in the command block
.cdsel
    XINSTALL EXP_CD, 7
.installed
    PLP
    LDA zp_sel              ; raw name out of the record
    SETRECPTR 48
    LDX #63
    XCALL XE_P2PAGE, EXP_CD, 10
.gotname
    PLP
    SETCMDPTR &FC
    LDA #11                 ; fchdir
    STA discaccess+3
    XCALL XE_P2PORT, EXP_CD, 13
.named
    PLP
.dispatch
    DOCMD &FC
    GOTOPAGE EXP_DIR, 1     ; reread (on error the cwd is unchanged)
.cdup
    SETCMDPTR &FC
    LDA #11
    STA discaccess+3
    LDA #'.'
    STA discaccess+3
    STA discaccess+3
    LDA #0
    STA discaccess+3
    JMP dispatch

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &2300
}

; ---------------------------------------------------------------------------
; Page 36 : get (SD -> current FS), part 1 - choose the FS filename
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP
    JMP start               ; &FD01
    JMP installed           ; &FD04
    JMP typed               ; &FD07
    JMP defaulted           ; &FD0A
.start
    LDA #0
    STA zp_fail
    STA zp_reread
    XINSTALL EXP_GET1, 4
.installed
    PLP
    JSR print
    EQUB 31,0,23,135 : EQUS "Copy as: " : EQUB &FF
    ESCON
    XCALL XE_OSWORD, EXP_GET1, 7
.typed
    PLP
    JSR escoff
    BCS escaped
    TXA                     ; typed length
    BNE gotname
    LDA zp_sel              ; empty input: default to the SD name
    SETRECPTR 48
    LDX #30
    XCALL XE_P2PAGE, EXP_GET1, 10
.defaulted
    PLP
.gotname
    GOTOPAGE EXP_GET2, 1
.escaped
    JSR clearline           ; take the abandoned prompt off the status row
    GOTOPAGE EXP_KEY, 1

.clearline
    BLANKROW

.print
    PRSUB
.escoff
    ESCOFF

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &2400
}

; ---------------------------------------------------------------------------
; Page 37 : get, part 2 - open both files
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP
    JMP start               ; &FD01
    JMP opened              ; &FD04 : OSFIND returned, X = handle
    JMP gotname             ; &FD07 : raw SD name now in the transfer page
    JMP named               ; &FD0A : ... and in the command block
.start
    LDX #&80                ; OPENOUT the typed name on the current FS
    XCALL XE_OSFIND, EXP_GET2, 4
.opened
    PLP
    STX zp_fshand
    TXA                     ; handle 0 and no BRK: report failure
    BNE openfs
    LDA #1
    STA zp_fail
    GOTOPAGE EXP_FIN, 1
.openfs
    LDA zp_sel              ; raw SD name out of the record
    SETRECPTR 48
    LDX #63
    XCALL XE_P2PAGE, EXP_GET2, 7
.gotname
    PLP
    SETCMDPTR &FD
    LDA #2                  ; fopen
    STA discaccess+3
    LDA #0
    STA discaccess+3
    LDA #1                  ; FA_READ
    STA discaccess+3
    XCALL XE_P2PORT, EXP_GET2, 10
.named
    PLP
    DOCMD &FD
    BEQ openok
    LDA #1
    STA zp_fail
    GOTOPAGE EXP_FIN, 1
.openok
    LDA #0
    STA zp_off
    STA zp_off+1
    STA zp_off+2
    GOTOPAGE EXP_GET3, 1

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &2500
}

; ---------------------------------------------------------------------------
; Page 38 : get, part 3 - fread a chunk straight into the transfer page and
;           have its stub OSGBPB it to the FS; EXP_GET4 loops back to &FD04
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP
    JMP init                ; &FD01
    JMP chunk               ; &FD04 : loop re-entry from EXP_GET4
.init
    LDA #0
    STA zp_eof
.chunk
    SETCMDPTR &FD
    LDA #4                  ; fread
    STA discaccess+3
    LDA #XFER_LEN
    STA discaccess+3        ; length XFER_LEN
    LDA #0
    STA discaccess+3
    STA discaccess+3
    LDA #XFER_DATA AND &FF  ; dest = the transfer page's data area
    STA discaccess+3
    LDA #0
    STA discaccess+3
    LDA #xfer_hi
    STA discaccess+3
    LDA #0
    STA discaccess+3
    LDA zp_off              ; file offset
    STA discaccess+3
    LDA zp_off+1
    STA discaccess+3
    LDA zp_off+2
    STA discaccess+3
    LDA #0
    STA discaccess+3
    DOCMD &FD
    BEQ full
    CMP #20                 ; short read = final chunk
    BEQ short1
    LDA #1
    STA zp_fail
    GOTOPAGE EXP_FIN, 1
.full
    LDA #XFER_LEN
    STA zp_len
    LDA #0
    STA zp_len+1
    BEQ write               ; always
.short1
    LDA #1
    STA zp_eof
    STA discaccess          ; read back actual length from cmd+1/2
    LDA discaccess+3
    STA zp_len
    LDA discaccess+3
    STA zp_len+1
    ORA zp_len
    BEQ closeup
.write
    LDX #2                  ; OSGBPB 2: write the chunk to the FS file
    XCALL XE_GBPB, EXP_GET4, 1
.closeup
    GOTOPAGE EXP_FIN, 1

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &2600
}

; ---------------------------------------------------------------------------
; Page 39 : put (current FS -> SD), part 1 - name prompt and FS open
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP
    JMP start               ; &FD01
    JMP installed           ; &FD04
    JMP typed               ; &FD07
    JMP opened              ; &FD0A : OSFIND returned, X = handle
.start
    LDA #0
    STA zp_fail
    LDA #1
    STA zp_reread           ; a new SD file appears: reread after
    XINSTALL EXP_PUT1, 4
.installed
    PLP
    JSR print
    EQUB 31,0,23,135 : EQUS "Put file: " : EQUB &FF
    ESCON
    XCALL XE_OSWORD, EXP_PUT1, 7
.typed
    PLP
    JSR escoff
    BCS escaped
    TXA                     ; typed length
    BEQ escaped
    LDX #&40                ; OPENIN the typed name on the current FS
    XCALL XE_OSFIND, EXP_PUT1, 10
.opened
    PLP
    TXA                     ; set Z from the handle: 0 = not found
    BNE gotfile
    JSR print
    EQUB 31,0,23,129 : EQUS "Not found         " : EQUB &FF
    GOTOPAGE EXP_KEY, 1     ; the message stays on the status row
.escaped
    JSR clearline           ; take the abandoned prompt off the status row
    GOTOPAGE EXP_KEY, 1
.gotfile
    STA zp_fshand
    GOTOPAGE EXP_PUT2, 1

.clearline
    BLANKROW

.print
    PRSUB
.escoff
    ESCOFF

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &2700
}

; ---------------------------------------------------------------------------
; Page 40 : put, part 2 - create the SD file, have the transfer page's stub
;           OSGBPB FS chunks into its data area; page EXP_PUT3 does the SD
;           write, looping to &FD04
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP
    JMP create              ; &FD01
    JMP chunk               ; &FD04 : loop re-entry from EXP_PUT3
    JMP named               ; &FD07 : name now in the fopen block
    JMP gotchunk            ; &FD0A : OSGBPB 4 returned
.create
    SETCMDPTR &FD
    LDA #2                  ; fopen
    STA discaccess+3
    LDA #0
    STA discaccess+3
    LDA #&0A                ; FA_CREATE_ALWAYS | FA_WRITE
    STA discaccess+3
    XCALL XE_P2PORT, EXP_PUT2, 7    ; the typed name is still in xname
.named
    PLP
    DOCMD &FD
    BEQ createok
    LDA #1
    STA zp_fail
    GOTOPAGE EXP_FIN, 1
.createok
    LDA #0
    STA zp_off
    STA zp_off+1
    STA zp_off+2
.chunk
    LDA #XFER_LEN
    STA zp_len
    LDA #0
    STA zp_len+1
    LDX #4                  ; OSGBPB 4: read a chunk from the FS file
    XCALL XE_GBPB, EXP_PUT2, 10
.gotchunk
    PLP                     ; C set = EOF reached ...
    PHP                     ; ... kept for EXP_PUT3
    LDA #XBLK_COUNT AND &FF ; remaining count, updated in place by OSGBPB
    STA discaccess
    LDA #0
    STA discaccess+1
    LDA #xfer_hi
    STA discaccess+2
    SEC                     ; transferred = XFER_LEN - remaining
    LDA #XFER_LEN
    SBC discaccess+3
    STA zp_len
    LDA #0
    SBC discaccess+3
    STA zp_len+1
    ORA zp_len
    BEQ lastnone
    GOTOPAGE EXP_PUT3, 1
.lastnone
    PLP
    GOTOPAGE EXP_FIN, 1

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &2800
}

; ---------------------------------------------------------------------------
; Page 41 : finish a transfer - close both files, report, route on
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP                     ; &FD01
    LDY zp_fshand
    BEQ nofs
    LDA #0
    STA zp_fshand           ; clear first: a BRK in close cannot loop
    JSR OSFIND
.nofs
    SETCMDPTR &FD
    LDA #3                  ; fclose (error ignored)
    STA discaccess+3
    DOCMD &FD
    LDA zp_fail
    BNE badmsg
    JSR print
    EQUB 31,0,23,130 : EQUS "Done                " : EQUB &FF
    JMP route
.badmsg
    JSR print
    EQUB 31,0,23,129 : EQUS "Failed              " : EQUB &FF
.route
    LDA zp_reread
    BEQ tokey
    GOTOPAGE EXP_DIR, 1
.tokey
    GOTOPAGE EXP_KEY, 1

.print
    PRSUB

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &2900
}

; ---------------------------------------------------------------------------
; Page 42 : BRK trap - a filing system error unwound to here
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP                     ; also reached by JMP &FD00 from the RAM stub
    LDX old_stack           ; unwind to the CALL-time stack level
    TXS
    JSR print
    EQUB 31,0,23,129 : EQUB &FF
    LDY #1                  ; error string sits after the BRK (ptr at &FD)
.errloop
    LDA (&FD),Y
    BEQ errdone
    JSR OSWRCH
    INY
    BNE errloop
.errdone
    JSR print
    EQUS " - press a key" : EQUB &FF
    LDY zp_fshand           ; close anything the transfer left open
    BEQ nofs
    LDA #0
    STA zp_fshand
    JSR OSFIND
.nofs
    SETCMDPTR &FD
    LDA #3
    STA discaccess+3
    DOCMD &FD
    JSR OSRDCH
    GOTOPAGE EXP_DIR, 1

.print
    PRSUB

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &2A00
}

; ---------------------------------------------------------------------------
; Page 43 : exit - restore vectors, keys and cursor
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP                     ; &FD01
    LDA old_brkv
    STA &0202
    LDA old_brkv_hi
    STA &0203
    LDA #4
    LDX old_fx4
    LDY #0
    JSR OSBYTE
    LDA #229
    LDX old_fx229
    LDY #0
    JSR OSBYTE
    VDUTAB vdutab, vdutabend
    PAGERTS

.vdutab
    EQUB 23,1,1,0,0,0,0,0,0,0       ; cursor on
    EQUB 31,0,22                    ; park the cursor above the footer
.vdutabend

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &2B00
}

; ---------------------------------------------------------------------------
; Page 44 : get, part 4 - the chunk is on the FS (the transfer page's stub
;           did the OSGBPB): advance, loop or finish
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP                     ; &FD01
    PLP                     ; the stub's saved status
    CLC
    LDA zp_off
    ADC zp_len
    STA zp_off
    LDA zp_off+1
    ADC zp_len+1
    STA zp_off+1
    LDA zp_off+2
    ADC #0
    STA zp_off+2
    LDA zp_eof
    BNE closeup
    GOTOPAGE EXP_GET3, 4
.closeup
    GOTOPAGE EXP_FIN, 1

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &2C00
}

; ---------------------------------------------------------------------------
; Page 45 : put, part 3 - fwrite the staged chunk to SD, loop or finish
;           (a saved status byte from OSGBPB - C = EOF - is on the stack)
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP                     ; &FD01
    SETCMDPTR &FD
    LDA #5                  ; fwrite
    STA discaccess+3
    LDA zp_len
    STA discaccess+3
    LDA zp_len+1
    STA discaccess+3
    LDA #0
    STA discaccess+3
    LDA #XFER_DATA AND &FF  ; source = the transfer page's data area
    STA discaccess+3
    LDA #0
    STA discaccess+3
    LDA #xfer_hi
    STA discaccess+3
    LDA #0
    STA discaccess+3
    LDA zp_off
    STA discaccess+3
    LDA zp_off+1
    STA discaccess+3
    LDA zp_off+2
    STA discaccess+3
    LDA #0
    STA discaccess+3
    DOCMD &FD
    BEQ writeok
    PLP                     ; discard saved EOF state
    LDA #1
    STA zp_fail
    GOTOPAGE EXP_FIN, 1
.writeok
    CLC
    LDA zp_off
    ADC zp_len
    STA zp_off
    LDA zp_off+1
    ADC zp_len+1
    STA zp_off+1
    LDA zp_off+2
    ADC #0
    STA zp_off+2
    PLP
    BCS finished
    GOTOPAGE EXP_PUT2, 4
.finished
    GOTOPAGE EXP_FIN, 1

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &2D00
}

; ---------------------------------------------------------------------------
; Page 46 : transfer page template, installed at &D90000 (see the notes at
;           the top of the SD explorer).  Only entry 1 runs in this page; the
;           other entries run in the installed copy, shown by &FC88 = XFER_SEL.
; ---------------------------------------------------------------------------
{
ORG &FD00
    NOP
    JMP selfcopy            ; &FD01 XE_INSTALL - template only
    JMP osword              ; &FD04 XE_OSWORD
    JMP osfind              ; &FD07 XE_OSFIND
    JMP gbpb                ; &FD0A XE_GBPB
    JMP port2page           ; &FD0D XE_P2PAGE
    JMP page2port           ; &FD10 XE_P2PORT

; ---- persistent: survives the file data a transfer puts in XFER_DATA ----
.gbpb                       ; X = function, zp_fshand = handle, zp_len = count
    LDA zp_fshand
    STA XBLK
    LDA #XFER_DATA AND &FF  ; OSGBPB advances the address: reset it each call
    STA XBLK+1
    LDA zp_len              ; ... and counts the count down: reset that too
    STA XBLK+5
    LDA zp_len+1
    STA XBLK+6
    TXA
    LDX #XBLK AND &FF
    LDY #XBLK DIV 256
    JSR OSGBPB
.ret                        ; every stub leaves through here
    PHP
    LDA zp_ret
    LDY zp_rent
    JMP &FDF7

    ASSERT P% = XBLK
    EQUB 0                  ; +0 handle
    EQUB XFER_DATA AND &FF, XFER_DATA DIV 256, &FF, &FF   ; +1 address, I/O
    EQUD 0                  ; +5 count
    EQUD 0                  ; +9 pointer (unused: sequential calls)

; ---- XFER_DATA: file data during a transfer, these setup stubs before one ----
    ASSERT P% = XFER_DATA
.xname                      ; name buffer, CR terminated (63 + CR)
FOR n, 1, 64
    EQUB 0
NEXT
.xword                      ; OSWORD 0 block: into xname, max 30, chars 32-126
    EQUB xname AND &FF, xname DIV 256, 30, 32, 126
.osword
    LDA #0
    LDX #xword AND &FF
    LDY #xword DIV 256
    JSR OSWORD
    TYA                     ; length in X: Y does not survive the switch
    TAX
    JMP ret
.osfind                     ; X = mode
    TXA
    LDX #xname AND &FF
    LDY #xname DIV 256
    JSR OSFIND
    TAX                     ; handle in X
    JMP ret
.port2page                  ; X = max length; NUL-terminated at the port
    LDY #0
.p2loop
    LDA discaccess+3
    BEQ p2end
    STA xname,Y
    INY
    DEX
    BNE p2loop
.p2end
    LDA #13
    STA xname,Y
    TYA                     ; length in X
    TAX
    JMP ret
.page2port                  ; xname -> port, NUL terminated
    LDY #0
.ploop
    LDA xname,Y
    CMP #13
    BEQ pend
    STA discaccess+3
    INY
    CPY #63
    BNE ploop
.pend
    LDA #0
    STA discaccess+3
    JMP ret
.selfcopy                   ; template only: copy this whole page to &D90000
    LDA #0
    STA discaccess
    STA discaccess+1
    LDA #xfer_hi
    STA discaccess+2
    LDY #0
.scloop
    LDA &FD00,Y
    STA discaccess+3
    INY
    BNE scloop
    JMP ret

    ASSERT P% <= &FE00-9
    PAGESWITCH
    ENDBLOCK &2E00
}

; Page 47: swrinstall, the second half of every ROM loader - an internal
; page like the explorer's.  Run as helper 47 itself it only returns.
{
    ORG &FD00
    PAGERTS
    ASSERT P% = &FD05

;; swrinstall: the second half of every ROM loader (see READROMFILE).  The
;; ROM is in the Pi's buffer at &F00000 and the ROM number from before the
;; loader ran is on the stack.  Two passes over the banks, 15 down to 0:
;;   1. a RAM bank holding a ROM with the incoming ROM's title (compared up
;;      to the zero that ends it, so the version does not matter): loading
;;      again after CTRL-BREAK replaces the copy the last load left, rather
;;      than leaving two or finding no room;
;;   2. a RAM bank holding no ROM.
;; A bank holding any other ROM is never written, nor is one that is not RAM.
.*swrinstall                         ; pass is &80 here: the Pi copies the
.passlp                             ; page afresh on every select
    LDX #15
.romlp
    stx     &f4
    stx     &fe30
    SWRBANKTEST romnxt, SWRfound
.romnxt
    ldx     &f4
    dex
    bpl     romlp
    asl     pass                    ; C = it was the first pass
    bcs     passlp

.*noswr                             ; also a loader's own search's end
    JSR     fclose                  ; nowhere to put it
    PLA
    sta    &f4
    sta    &fe30
    BRK
    EQUB 255: EQUS "No SWR":EQUB 0

;; The bank may hold a live copy of this ROM, known to the MOS and perhaps
;; owning vectors or interrupts, so everything that calls the OS is done
;; before it is overwritten, and the copy runs with interrupts off: nothing
;; may enter the half-written bank.  C says which reset, and survives the
;; copy and fclose (neither touches it).
.*SWRfound                          ; the bank to load is selected (&F4, &FE30)
    LDA #0      ; get machine id
    LDX #1
    JSR OSBYTE
    CPX #3      ; C clear: BEEB or B+
    BCC copyrom
    LDA #200    ; master
    LDY #0
    LDX #2
    JSR OSBYTE
    SEC
.copyrom
    SEI
    LDY #0   : STY discaccess
             : STY discaccess+1
    LDA #&F0 : STA discaccess+2
                                    ; swrpointer is &8000: the page is fresh
    LDX #&C0-&80
.copyswrloop
    LDA discaccess+3
.swrpointer
    STA &8000,Y
    INY
    BNE copyswrloop

    INC swrpointer+2
    DEX
    BNE copyswrloop;
    JSR fclose
    BCS tubereset   ; Master: OSBYTE 200 above
    LDA #&7F        ; BEEB and B+
    STA &FE4E       ; clear IER
;; The jump through the reset vector restarts only this CPU, so the second
;; processor's reset is pulsed first, as the BREAK key's does (and F12's, in
;; serial_redirect.c): &A0 at &FEE0 sets P, &20 clears it.  Left running, a
;; second processor kept the Master from taking keys until a BREAK.  Without
;; a Tube nothing answers at &FEE0.
.tubereset
    LDA #&A0 : STA &FEE0
    AND #&7F : STA &FEE0
    JMP (&FFFC) ; Reset

.fclose
    LDY #0   : STY discaccess
    DEY      : STY discaccess+1
               STY discaccess+2
    LDA #3   : STA discaccess+3
               STY discaccess+4
    RTS

.copyright
    EQUB 0 : EQUS "(C)"
.pass
    EQUB &80    ; swrinstall's pass: bit 7 set on the first

    PRINT "page 47 (swrinstall) spare bytes:", &FE00-9-P%
    PAGESWITCHORG
    PAGESWITCH
    ENDBLOCK &2F00
}

.end

SAVE "../firmware/Pi1MHz/6502code.bin" , 0, (SH_PG_COPY+1)*&100
