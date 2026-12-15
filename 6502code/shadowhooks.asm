; shadowhooks.asm - helper 2's resident page: the Master shadow-screen hooks
;
; Assembled at IMG_BASE and copied by helper 2 to the page it takes at OSHWM,
; at the same offset in the page, so only the high bytes of the operands that
; name this page change: SH_RELOC_TABLE lists them, from the .shrNN labels.
; src/tests/shadowhooks assembles the image at two bases and checks the list
; against every byte that differs.
;
; The hooks report to the Pi, after the MOS has done them (an error never
; returns, so a failed command is never reported):
;   BYTEV  OSBYTE 112-114     SH_REP_OSBYTE: A, X
;   WORDV  OSWORD &42         SH_REP_OSWORD: the 10-byte block
;   CLIV   *SR...             SH_REP_CLI: the text after "SR", to and with
;                             its CR (the Pi reads READ and WRITE in it, and
;                             LOAD; DATA, ROM, SAVE change no RAM)
; A report is whole VDU 23s, as the Pi's VDU queue takes them: VDU
; 23,0,&FC,type,ACCCON and the payload's first five bytes, then VDU 23,0,&FD
; and its next seven, as many as it takes; the last one's rest is whatever
; follows the payload (the Pi knows each type's length, and the text's CR).
; ACCCON bit 2 is the RAM the MOS copied.  Whether a Tube is on, the install
; tells the Pi once (SH_REP_TUBE, page 49 of 6502code.asm).  All of it goes
; straight to the Pi (SEND), never through OSWRCH, with interrupts off so no
; interrupt's output lands inside it.  See src/framebuffer/framebuffer.c
; (shadow_report) and docs/dev/shadow-screen-plan.md.
;
; In: IMG_BASE; SHADOW_TEST (0: SEND is a write to the Pi's port newoswrch;
; 1: a JSR to a capture routine at &0A00, for tools/shadowhooks_golden.py).
;
; sh_src is the address of the payload being sent; sh_ch, the command's
; text, which only the CLI hook writes.  The CLI hook writes both before the
; MOS runs the command and reads them after, so a report made inside the
; command (a *FX112-114, an OSWORD &42) moves sh_src: its test and the CR
; are still the command's own, but the bytes sent would be that report's
; payload (the Pi then fails to read a READ/WRITE, and must take it as lost
; track).  Neither MOS 3.20 nor 3.50 makes a report inside *SR (MEASURED on
; 3.20; from the source on 3.50).  Nothing reports inside OSWORD &42, so the
; word hook can write sh_src before the MOS runs it.

SH_REP_OSBYTE = 2            ; A, X                 (a binary report's type
SH_REP_OSWORD = 10           ; the block             is its length)
SH_REP_CLI    = 1            ; the text after "SR", to and with its CR
SH_REP_TUBE   = 3            ; the install's: OSBYTE 234's byte (non-zero: a Tube), in
                             ; the first packet (sent with sh_report: <= 5 bytes)

MACRO SEND                   ; the byte in A to the Pi; keeps A, X, Y and the flags
  IF SHADOW_TEST
    JSR &0A00
  ELSE
    STA newoswrch
  ENDIF
ENDMACRO

; Helper 2 finds the hooks already in by their first bytes, at BYTEV's page
; (6502code.asm compares these with the page at the image's offset): the
; BYTEV hook's CMP #112 and its BCC's opcode.  Constants, not a macro, as
; page 2 names them before this file is assembled
SH_SIG0 = &C9                ; CMP #
SH_SIG1 = 112
SH_SIG2 = &90                ; BCC

ORG IMG_BASE
.sh_start

; ---- BYTEV: OSBYTE 112, 113 and 114 ---------------------------------------
.sh_byte                     ; first in the image: SH_SIG0-2
    CMP #SH_SIG1
    BCC sh_chain_byte
    CMP #115
    BCC sh_byte_ours
.sh_chain_byte               ; not ours: straight through (the usual case)
    JMP &FFFF                ; the old BYTEV, written by the install
.sh_byte_ours
.shr01 STA sh_bpay
.shr02 STX sh_bpay+1
.shr03 JSR sh_chain_byte     ; the MOS's first
    PHP
    PHA
    TXA
    PHA
    TYA
    PHA
    LDA #LO(sh_bpay)         ; its own: a *FX makes this call inside CLIV's
.shr04 LDY #HI(sh_bpay)
    LDX #SH_REP_OSBYTE

; X = the report's type, which is its length; AY = its payload's address
.sh_report
.shr05 STA sh_src+1
.shr06 STY sh_src+2
.sh_report_x                 ; the address already in sh_src
.shr07 STX sh_lim+1
    LDY #0
    BEQ sh_send              ; always

; ---- WORDV: OSWORD &42 -----------------------------------------------------
.sh_word
    CMP #&42
    BEQ sh_word_ours
.sh_chain_word               ; not ours: straight through (the usual case)
    JMP &FFFF                ; the old WORDV
.sh_word_ours
.shr08 STX sh_src+1          ; the block
.shr09 STY sh_src+2
.shr10 JSR sh_chain_word
    PHP
    PHA
    TXA
    PHA
    TYA
    PHA
    LDX #SH_REP_OSWORD
    BNE sh_report_x          ; always

; ---- CLIV: a command starting SR, after any spaces and *s -------------------
.sh_cli
.shr11 STX sh_ch+1           ; the text, to test
.shr18 STX sh_src+1          ; and to send
.shr12 STY sh_ch+2
.shr19 STY sh_src+2
.shr13 JSR sh_chain_cli      ; the MOS's first
    PHP
    PHA
    TXA
    PHA
    TYA
    PHA
    LDY #0
.sh_cli_skip
.shr14 JSR sh_ch
    CMP #' '
    BEQ sh_cli_skip
    CMP #'*'
    BEQ sh_cli_skip
    AND #&DF                 ; upper case, if a letter
    CMP #'S'
    BNE sh_sent
.shr15 JSR sh_ch
    AND #&DF
    CMP #'R'
    BNE sh_sent
    TYA                      ; the text after "SR"
    PHA
.sh_cli_cr                   ; its CR - unless the command wrote over its
.shr16 JSR sh_ch             ; own text (*SRREAD can): Z = Y wrapped, a
    BEQ sh_cli_nocr          ; whole page with no CR, so no report
    CMP #13
    BNE sh_cli_cr
.shr17 STY sh_lim+1          ; sent to and with it
    PLA
    TAY
    LDX #SH_REP_CLI

; X = the type; sends sh_src's bytes Y to sh_lim as the report, then returns
; from the hook with the MOS's A, X, Y and flags, which the hook pushed
.sh_send
    SEI                      ; till the hook's PLP: nothing else lands inside
    LDA #23 : SEND           ; the first packet: VDU 23,0,&FC,type,ACCCON
    LDA #0 : SEND
    LDA #&FC : SEND
    TXA : SEND
    LDA &FE34 : SEND
    LDX #5                   ; and the payload's first five bytes
.sh_bytes
.sh_src
    LDA &FFFF,Y              ; the payload, written by the hooks
    INY
    SEND
    DEX
    BNE sh_bytes
.sh_lim
    CPY #0                   ; the end, written above
    BCS sh_sent
    LDA #23 : SEND           ; the next packet: VDU 23,0,&FD
    TXA : SEND               ; (X = 0 after the loop)
    LDA #&FD : SEND
    LDX #7                   ; and seven more
    BNE sh_bytes             ; always
.sh_cli_nocr
    PLA                      ; the "SR" index the CR search kept
.sh_sent
    PLA
    TAY
    PLA
    TAX
    PLA
    PLP
    RTS

.sh_chain_cli
    JMP &FFFF                ; the old CLIV

.sh_ch                       ; A = the command's byte Y, then Y on to the next
    LDA &FFFF,Y              ; the CLI hook writes its address here
    INY
    RTS

.sh_bpay     EQUB 0, 0       ; the byte hook's payload
.sh_end

ASSERT sh_end - sh_start <= 256 - 5 - 9 - 23    ; page 48: PAGERTS, the image, its copy loop, PAGESWITCH
ASSERT sh_byte = sh_start                        ; SH_SIG0-2 are the image's first

; The relocations: the offset in the image of each high byte that names
; this page (an absolute operand's second byte; shr04's immediate)
MACRO SH_RELOC_TABLE
    EQUB shr01+2-sh_start, shr02+2-sh_start, shr03+2-sh_start, shr04+1-sh_start
    EQUB shr05+2-sh_start, shr06+2-sh_start, shr07+2-sh_start, shr08+2-sh_start
    EQUB shr09+2-sh_start, shr10+2-sh_start, shr11+2-sh_start, shr12+2-sh_start
    EQUB shr13+2-sh_start, shr14+2-sh_start, shr15+2-sh_start, shr16+2-sh_start
    EQUB shr17+2-sh_start, shr18+2-sh_start, shr19+2-sh_start
ENDMACRO
SH_NRELOC = 19
