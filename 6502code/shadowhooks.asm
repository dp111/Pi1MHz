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
;   BYTEV  OSBYTE 112-114   report 3: A, X
;   WORDV  OSWORD &42       report 2: the 10-byte block
;   CLIV   every command    report 1: the text, to its CR (the Pi picks the *SR
;                           ones: a filter here would not fit in the page)
; Each report is its type (bit 7 set: a Tube is on), ACCCON, then the above,
; one byte to a VDU 23,0,reg,b,0,0,0,0,0,0: reg &FC for the first byte, &FD
; for the rest.  All of it goes straight to the Pi (SEND), never through
; OSWRCH, with interrupts off so no interrupt's output lands inside it.  See
; src/framebuffer/framebuffer.c (shadow_report) and
; docs/dev/shadow-screen-plan.md.
;
; In: IMG_BASE; SHADOW_TEST (0: SEND is a write to the Pi's port newoswrch;
; 1: a JSR to a capture routine at &0A00, for src/tests/shadowhooks).

SH_CLI_LEN_MAX = 120         ; a longer command is cut off: the Pi loses track

MACRO SEND                   ; the byte in A to the Pi; keeps A, X, Y and the flags
  IF SHADOW_TEST
    JSR &0A00
  ELSE
    STA newoswrch
  ENDIF
ENDMACRO

ORG IMG_BASE
.sh_start
.sh_sig      EQUS "PiS"      ; helper 2 finds the hooks already in by this, at BYTEV's page

; ---- BYTEV: OSBYTE 112, 113 and 114 ---------------------------------------
.sh_byte
    CMP #112
    BCC sh_chain_byte
    CMP #115
    BCS sh_chain_byte
.shr01 STA sh_bpay
.shr02 STX sh_bpay+1
.shr03 JSR sh_chain_byte     ; the MOS's first
    PHP
    PHA
    TXA
    PHA
    TYA
    PHA
    LDX #LO(sh_bpay)         ; its own: a *FX makes this call inside CLIV's
.shr04 LDY #HI(sh_bpay)
    LDA #3
    BNE sh_report            ; always
.sh_chain_byte
    JMP &FFFF                ; the old BYTEV, written by the install

; ---- WORDV: OSWORD &42 -----------------------------------------------------
.sh_word
    CMP #&42
    BNE sh_chain_word
.shr05 STX sh_wpay           ; the block
.shr06 STY sh_wpay+1
.shr07 JSR sh_chain_word
    PHP
    PHA
    TXA
    PHA
    TYA
    PHA
.shr08 LDX sh_wpay
.shr09 LDY sh_wpay+1
    LDA #2
    BNE sh_report            ; always
.sh_chain_word
    JMP &FFFF                ; the old WORDV

; ---- CLIV: every command -------------------------------------------------
.sh_cli
.shr10 STX sh_cpay           ; the text
.shr11 STY sh_cpay+1
.shr12 JSR sh_chain_cli      ; the MOS's first
    PHP
    PHA
    TXA
    PHA
    TYA
    PHA
.shr13 LDX sh_cpay
.shr14 LDY sh_cpay+1
    LDA #1

; A = the report's type, XY = its payload.  Sends it, then returns from the
; hook with the MOS's A, X, Y and flags, which the hook pushed.
.sh_report
    SEI
.shr15 STX sh_src+1
.shr16 STY sh_src+2
    LDY #10                  ; report 2: the block
    CMP #2
    BEQ sh_len_set
    LDY #2                   ; report 3: A, X
    BCS sh_len_set
    LDY #SH_CLI_LEN_MAX      ; report 1: to the CR
.sh_len_set
.shr17 STY sh_len
    LDX #&FC                 ; the first byte: a new report
.shr18 STX sh_reg
.shr19 ORA sh_flags
.shr20 JSR sh_put
    LDA &FE34                ; ACCCON: X (bit 2) is the RAM the MOS copied
.shr21 JSR sh_put
    LDY #0
.sh_payload
.shr22 JSR sh_src
.shr23 JSR sh_put
    INY
    CMP #13                  ; a command ends at its CR
    BNE sh_more
.shr24 LDX sh_len
    CPX #SH_CLI_LEN_MAX
    BEQ sh_sent
.sh_more
.shr25 CPY sh_len
    BCC sh_payload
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

; One byte of a report: VDU 23,0,sh_reg,A,0,0,0,0,0,0, then sh_reg = &FD.
; Keeps A and Y.
.sh_put
    PHA
    LDA #23 : SEND
    LDA #0 : SEND
.shr26 LDA sh_reg : SEND
    LDA #&FD
.shr27 STA sh_reg
    PLA : SEND
    PHA
    LDA #0
    LDX #6
.sh_put_pad
    SEND
    DEX
    BNE sh_put_pad
    PLA
    RTS

.sh_src
    LDA &FFFF,Y              ; the payload, written above
    RTS

.sh_reg      EQUB &FD
.sh_flags    EQUB 0          ; &80: a Tube is on (the install writes it)
.sh_len      EQUB 0
.sh_bpay     EQUB 0, 0       ; each hook's payload: one can run inside another
.sh_wpay     EQUB 0, 0
.sh_cpay     EQUB 0, 0
.sh_end

ASSERT sh_end - sh_start <= 256 - 5 - 9 - 23    ; page 25: PAGERTS, the image, its copy loop, PAGESWITCH

; The relocations: the offset in the image of each high byte that names the
; image's own page (an absolute operand's second byte; shr04's immediate)
MACRO SH_RELOC_TABLE
    EQUB shr01+2-sh_start, shr02+2-sh_start, shr03+2-sh_start, shr04+1-sh_start
    EQUB shr05+2-sh_start, shr06+2-sh_start, shr07+2-sh_start, shr08+2-sh_start
    EQUB shr09+2-sh_start, shr10+2-sh_start, shr11+2-sh_start, shr12+2-sh_start
    EQUB shr13+2-sh_start, shr14+2-sh_start, shr15+2-sh_start, shr16+2-sh_start
    EQUB shr17+2-sh_start, shr18+2-sh_start, shr19+2-sh_start, shr20+2-sh_start
    EQUB shr21+2-sh_start, shr22+2-sh_start, shr23+2-sh_start, shr24+2-sh_start
    EQUB shr25+2-sh_start, shr26+2-sh_start, shr27+2-sh_start
ENDMACRO
SH_NRELOC = 27
