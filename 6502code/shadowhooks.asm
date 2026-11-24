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
;   BYTEV  OSBYTE 112-114         report 3: A, X
;   WORDV  OSWORD &42             report 2: the 10-byte block
;   CLIV   *SRREAD and *SRWRITE   report 2: the same block, which the parser
;                                 in the page above (shadowsr.asm) makes
; Each report is its type (bit 7 set: a Tube is on), ACCCON, then the above,
; one byte to a VDU 23,0,reg,b,0,0,0,0,0,0: reg &FC for the first byte, &FD
; for the rest.  All of it goes straight to the Pi (SEND), never through
; OSWRCH, with interrupts off so no interrupt's output lands inside it.  See
; src/framebuffer/framebuffer.c (shadow_report) and
; docs/dev/shadow-screen-plan.md.
;
; In: IMG_BASE; SHADOW_TEST (0: SEND is a write to the Pi's port newoswrch;
; 1: a JSR to a capture routine at &0A00, for src/tests/shadowhooks).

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

; ---- CLIV: *SRREAD and *SRWRITE -------------------------------------------
.sh_cli
.shr10 STX sr_txt+1          ; the text, for sr_parse
.shr11 STY sr_txt+2
.shr12 JSR sh_chain_cli      ; the MOS's first
    PHP
    PHA
    TXA
    PHA
    TYA
    PHA
.shr13 JSR sr_parse          ; *SRREAD or *SRWRITE: XY = its OSWORD &42 block
    BCC sh_sent
    LDA #2

; A = the report's type (2 or 3), XY = its payload.  Sends it, then returns
; from the hook with the MOS's A, X, Y and flags, which the hook pushed.
.sh_report
    SEI
.shr15 STX sh_src+1
.shr16 STY sh_src+2
    LDY #10                  ; report 2: the block
    CMP #3
    BNE sh_len_set
    LDY #2                   ; report 3: A, X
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
.sh_bpay     EQUB 0, 0       ; the byte and word hooks' payloads: one can run inside another
.sh_wpay     EQUB 0, 0
.sh_end

ASSERT sh_end - sh_start <= 256 - 5 - 9 - 23    ; page 48: PAGERTS, the image, its copy loop, PAGESWITCH

; The relocations: the offset in the image of each high byte that names
; either page (an absolute operand's second byte; shr04's immediate)
MACRO SH_RELOC_TABLE
    EQUB shr01+2-sh_start, shr02+2-sh_start, shr03+2-sh_start, shr04+1-sh_start
    EQUB shr05+2-sh_start, shr06+2-sh_start, shr07+2-sh_start, shr08+2-sh_start
    EQUB shr09+2-sh_start, shr10+2-sh_start, shr11+2-sh_start, shr12+2-sh_start
    EQUB shr13+2-sh_start, shr15+2-sh_start, shr16+2-sh_start
    EQUB shr17+2-sh_start, shr18+2-sh_start, shr19+2-sh_start, shr20+2-sh_start
    EQUB shr21+2-sh_start, shr22+2-sh_start, shr23+2-sh_start
    EQUB shr25+2-sh_start, shr26+2-sh_start, shr27+2-sh_start
ENDMACRO
SH_NRELOC = 25
