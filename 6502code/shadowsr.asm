; shadowsr.asm - helper 2's second resident page: *SRREAD and *SRWRITE read
;
; Assembled a page above shadowhooks.asm (IMG_BASE + &100) and copied by
; helper 2 to the page above the hooks' page, at the same offset; its
; operands naming either page are listed in SR_RELOC_TABLE, from the .srrNN
; labels (src/tests/shadowhooks checks the list).
;
; The CLI hook (sh_cli) calls sr_parse after the MOS has run a command, so
; the command is a valid one, with its text's address in sr_txt.  If it is
; *SRREAD or *SRWRITE - the full name, any case; abbreviations are not
; followed - sr_parse puts it in an OSWORD &42 block, the report the WORDV
; hook already sends for OSWORD &42:
;   +0 flags: bit 7 host -> SWR (*SRWRITE), bit 6 pseudo addressing (no bank)
;   +1..+4 host address, +5,+6 length, +7 bank, +8,+9 sideways address
; The syntax (MEASURED, MOS 3.20 and 3.50): <start> (<end> | +<length>)
; <sideways address> [<bank>]; numbers are hex, the end exclusive, the bank
; hex or W-Z (banks 4-7), no bank for pseudo addressing.  Followed: the
; +<length> form (Domesday's) with upper-case hex; <end> is not reported.
; Out: C set and XY = the block for *SRREAD/*SRWRITE, else C clear.  A, X,
; Y are not kept (the hook has them on its stack).

ORG IMG_BASE + &100
.sr_start
.sr_parse
    LDY #0
.sr_skip                     ; past spaces and *s
.srr01 JSR sr_ch
    CMP #' '
    BEQ sr_skip1
    CMP #'*'
    BNE sr_name
.sr_skip1
    INY
    BNE sr_skip              ; always
.sr_none
    CLC
    RTS
.sr_name                     ; SRWRITE, or SRRE(AD) - not SRROM
.srr02 JSR sr_chu
    CMP #'S'
    BNE sr_none
    INY
.srr03 JSR sr_chu
    CMP #'R'
    BNE sr_none
    INY
.srr04 JSR sr_chu
    LDX #&80                 ; SRWRITE: host -> SWR
    CMP #'W'
    BEQ sr_dir
    CMP #'R'
    BNE sr_none
    INY
.srr05 JSR sr_chu
    LDX #0                   ; SRREAD: SWR -> host
    CMP #'E'
    BNE sr_none
.sr_dir
.srr06 STX sr_blk
.sr_word                     ; the rest of the name
    INY
.srr07 JSR sr_chu
    CMP #'A'
    BCC sr_words
    CMP #'Z'+1
    BCC sr_word
.sr_words
    LDX #1                   ; <start>: the host address
.srr08 JSR sr_hex
.srr09 JSR sr_sp
    CMP #'+'                 ; +<length> (Domesday's form; <end> is not followed)
    BNE sr_none
    INY
    LDX #5
.srr10 JSR sr_hex
    LDX #8                   ; <sideways address>
.srr15 JSR sr_hex
.srr16 JSR sr_sp             ; [<bank>]
    AND #&DF
    SEC
    SBC #'W'
    CMP #4
    BCS sr_hexbank
    ADC #4                   ; W-Z: banks 4-7 (C clear here)
    BCC sr_bank              ; always
.sr_hexbank
    LDX #12
.srr17 JSR sr_hex
.srr18 LDA sr_blk+12
.srr19 LDX sr_n
    BNE sr_bank
    LDA #&40                 ; no bank: pseudo addressing
.srr20 ORA sr_blk
.srr21 STA sr_blk
    LDA #0
.sr_bank
.srr22 STA sr_blk+7
    LDX #LO(sr_blk)
.srr23 LDY #HI(sr_blk)
    SEC
    RTS

; A hex number from Y on (spaces first) into sr_blk+X..+X+3 (32 bits), its
; digits in sr_n; Y ends past it.  Ends with C set.
.sr_hex
    LDA #0
.srr24 STA sr_n
.srr25 STA sr_blk,X
.srr26 STA sr_blk+1,X
.srr27 STA sr_blk+2,X
.srr28 STA sr_blk+3,X
.srr29 JSR sr_sp
.sr_hdig
.srr30 JSR sr_ch             ; 0-9, A-F
    SEC
    SBC #'0'
    CMP #10
    BCC sr_hval
    SBC #'A'-'0'-10
    CMP #10
    BCC sr_hdone             ; between '9' and 'A'
    CMP #16
    BCS sr_hdone
.sr_hval
    PHA
    LDA #4
.srr31 STA sr_k
.sr_hshift
.srr32 ASL sr_blk,X
.srr33 ROL sr_blk+1,X
.srr34 ROL sr_blk+2,X
.srr35 ROL sr_blk+3,X
.srr36 DEC sr_k
    BNE sr_hshift
    PLA
.srr37 ORA sr_blk,X
.srr38 STA sr_blk,X
.srr39 INC sr_n
    INY
    BNE sr_hdig              ; always
.sr_hdone
    SEC
    RTS

.sr_sp                       ; A = the character at Y, past spaces
.srr40 JSR sr_ch
    CMP #' '
    BNE sr_spd
    INY
    BNE sr_sp                ; always
.sr_spd
    RTS

.sr_chu                      ; A = the command's character Y, in upper case
.srr41 JSR sr_ch             ; (if a letter)
    AND #&DF
    RTS
.sr_ch                       ; A = the command's character Y
.*sr_txt
    LDA &FFFF,Y              ; the hook writes the text's address here
    RTS

.sr_end

; Not copied, so in the hooks' page past their image (below the PAGESWITCH
; copy page 49 puts at SH_TRAMP): this page is full
sr_n   = sh_end              ; sr_hex's digits
sr_k   = sh_end+1
sr_blk = sh_end+2            ; the block (10 bytes), past it two numbers' room
ASSERT sr_blk+16 <= (IMG_BASE AND &FF00) + 256 - 9

ASSERT sr_end - sr_start <= 256 - 5 - 9    ; page 51: PAGERTS, the image, PAGESWITCH

; The relocations: the offset in this image of each high byte that names
; either page (an absolute operand's second byte; srr23's immediate)
MACRO SR_RELOC_TABLE
    EQUB srr01+2-sr_start, srr02+2-sr_start, srr03+2-sr_start, srr04+2-sr_start
    EQUB srr05+2-sr_start, srr06+2-sr_start, srr07+2-sr_start, srr08+2-sr_start
    EQUB srr09+2-sr_start, srr10+2-sr_start
    EQUB srr15+2-sr_start, srr16+2-sr_start
    EQUB srr17+2-sr_start, srr18+2-sr_start, srr19+2-sr_start, srr20+2-sr_start
    EQUB srr21+2-sr_start, srr22+2-sr_start, srr23+1-sr_start, srr24+2-sr_start
    EQUB srr25+2-sr_start, srr26+2-sr_start, srr27+2-sr_start, srr28+2-sr_start
    EQUB srr29+2-sr_start, srr30+2-sr_start, srr31+2-sr_start, srr32+2-sr_start
    EQUB srr33+2-sr_start, srr34+2-sr_start, srr35+2-sr_start, srr36+2-sr_start
    EQUB srr37+2-sr_start, srr38+2-sr_start, srr39+2-sr_start, srr40+2-sr_start
    EQUB srr41+2-sr_start
ENDMACRO
SR_NRELOC = 37
