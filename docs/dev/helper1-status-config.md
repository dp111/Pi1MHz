# Helper 1: status page and Pi1MHz.cfg editor

STATUS 2026-11-24: PROPOSED; implemented on branch `helper1-status` and host
tested (src/tests/cfgkeys, src/tests/settings: the C side, and the 6502 page
on py65 against it).  Not yet run on a BBC or a Pi.

Helper 1 shows a one-screen summary of the Pi (firmware, network, storage,
devices) on the Beeb, and from there an editor for `Pi1MHz.cfg`.  The Pi does
all the work; the 6502 page is a terminal: it sends a key, prints the text the
Pi sends back, and repeats.

## Data path

One services-port command, range 120-121 (`SERVICE_CMD_SETTINGS_*`,
`src/services.h`), handled by `src/settings_helper.c`:

    block &FFFF00 (slot &FF, the helpers' slot - the ROM loaders use it too)
      +0  120 start (show the status page) / 121 a key
      +1  the key (OSRDCH's code; cursor keys &88-&8B with *FX4,1)
      +2  text window width - 1     (OSBYTE 160: &30A - &308)
    result (command register)
      0   text ready: print it, read a key, send it
      1   text ready: print it and leave
      bit 7 set: busy (the 6502 waits, about 20 s at most, then says so)
    text at services &DA0000, at most 4 KB, ended by &FF (not 0: VDU 23 and
      VDU 31 need zeros; the Pi never sends &FF and maps it out of user text)

The FIQ only latches the command (`service_latch_t`, as fat_service does);
the poll composes the reply in the main loop, where it may read the card
(the editor reads `Pi1MHz.cfg` when it opens and writes it on Save).

&DA0000 is in the documented program area (8-14 MB) next to the SD
explorer's buffers, recorded in services.h's fixed regions.  Unlike
helper 0 it does not use &FFE000, the MMFS sector buffer.

The 6502 page (page 1 of 6502code.bin, 239 of its 247 bytes) saves and restores
*FX4 and *FX229 (cursor keys as codes, ESC as 27) and keeps them in its own
page, which the helper never leaves while it runs.  An old kernel that
does not claim command 120 echoes &FF (busy) for ever: the 20 s timeout
turns that into "No answer from the Pi" rather than a hung Beeb.

## The key table - one source of truth

`src/config_keys.c` holds `config_keys[]`: for every key the firmware
reads, its section, name, type (flag, number with range, signed number,
choice list, text, secret text, IPv4, emulator address, presence flag), the
default shown to the user, and a one-line help.  The editor's screens, its
value checks and its help line come from this table only; the 6502 code
knows nothing about keys.

Completeness is enforced by a host test, `src/tests/cfgkeys`:

- `check_keys.py` finds every key the firmware reads: every string literal
  passed to `config_get`, `config_get_uint`, `config_get_bool`,
  `config_get_flag`; the literals passed to the two wifi.c wrappers that
  take key names; `<name>_addr` for each row of the emulator table in
  `Pi1MHz.c` plus `config_emulator_override("Telnetd")`.
- A call with a non-literal key that the script does not know about fails
  the test with its file and line: whoever adds one must either use a
  literal or teach the script (it has a short, commented list of the
  indirect reads that exist: the teletext server array, the modem phone
  book family, the store's own readers and the editor's comparison).
- Every key read must be in the table, every table key must be read
  somewhere (no stale entries), and every table key must appear in
  `docs/user/configuration.md`.
- `test_config_keys.c` checks the table itself: unique names, a default
  that passes the key's own check, help that fits the editor's two lines.

So adding a `config_get("new_key")` without a table row fails CI.

Keys read through a family (`modem_phone_1`..`99`) are `KEY_FAMILY` rows
(the checker insists on one per family it finds), not editor pages: the
editor lists any key in the file that is not in the table on a last "Other
keys in your file" page, where it can be changed or removed as text, with
the family's help if it belongs to one and "not a key this firmware reads
(a typo?)" if not.

## UI

Status (any MODE, B/B+/Master, Tube or not): plain lines cut to the text
window's width, so a 20-column MODE stays one line per row:

    Pi1MHz V1.42-1-gtest 241124 R
    Pi       902120 1000MHz 47.3C up 2h05m
    Config   Pi1MHz.cfg, 23 keys
    Network  WiFi HomeNet: connected
    IP       192.168.0.42 (DHCP)
    Web      http://192.168.0.42/
    Signal   -52 dBm
    Storage  SD card
    Discs    BeebSCSI3, VFS BeebVFS0
    Devices  SCSI M5000 Teletext Mouse
             Serial
    Services none
    USB      mouse none, drive none

    E settings  R refresh  other: leave

(src/tests/settings' stub values.)  No wall-clock time: the Pi has no clock
of its own - *TIME asks an NTP server each time - so the uptime stands in.
The Pi line is helper 0's (board revision code and ARM clock).

Editor (MODE 7, like the SD explorer): one page per section of the table
(longer sections split), 17 keys a page, the selected key's help, default
and allowed values underneath, a message line and a key line.  The Pi keeps
a copy of the screen it last sent and sends only rows that changed, so
moving the cursor costs two or three rows, not a screen.

    Up/Down   move (on to the next/previous page at the ends)
    Left/Right  previous/next page
    RETURN    on/off and choice keys: next value; others: type a value
              (DELETE, CTRL-U clears, RETURN accepts, ESC cancels)
    D         back to the default (the line is commented out)
    S         save to Pi1MHz.cfg
    R         restart the Pi (after a save)
    ESC       leave (twice if there are unsaved changes)

Marks in the list: `*` changed, not saved yet; `!` saved but not running
yet (the file's value differs from the one the Pi started with).
Secrets (passwords) show as `(set)` in the list, and are echoed as `*`
while typed (a telnet or serial-redirect session mirrors the screen).

## Writing Pi1MHz.cfg

`src/config_edit.c` (pure, host tested) edits the image as text:

- the line tokenizer is `config_line_split()` in config.c, the same one
  `config_parse` uses, so the editor and the parser can never disagree
  about which line is a key;
- set: the first active line for the key (the one `config_get` returns)
  has only its value replaced; key spelling, separator, the spacing before
  a trailing `# comment` and the comment, and the line ending are kept;
- not present: inserted after a commented example of the key
  (`# key=...`, and its continuation comment lines) if the file has one,
  else appended; the file's own line ending (CRLF or LF) is used;
- default (unset): every active line for the key is commented out
  (`# ` prefixed), so a later duplicate cannot take over;
- all other lines, comments, blank lines and unknown keys pass through
  byte for byte;
- values containing `#`, control characters or leading/trailing spaces are
  refused (the parser would cut or trim them: there is no quoting).

The result is written with `filesystemWriteFileSafe` (write `.new`, read it
back, swap through `.bak`).  Before that the file is read again and
compared with the copy the editor opened: if anything changed it meanwhile
(the web pages, MTP, a read that failed either time), the save is refused
rather than writing the editor's edits over a file it has not seen.  `Beeb_write_protect` refuses the save, as it
refuses every other Beeb-initiated write.  Only `/Pi1MHz/Pi1MHz.cfg` is
ever written; never a disc image or a VFS volume.

`CONFIG_MAX_KEYS` goes from 96 to 160: the table has more keys than 96,
and a file past the limit silently lost the keys after it.

## What needs a restart

All of it.  `config_load` reads the file once per power-on; nothing re-reads
it at BREAK.  Applying values live would mean auditing ~110 keys for where
each is read (boot, BBC reset, on use) and making the store mutable - out of
scope.  So the editor says so once, marks `!` on every key whose saved value
is not yet running, and offers R: the Pi answers "leave" first, so the Beeb
is out of the &FD00 page, then restarts 1 s later through the hard disc's
existing restart path (`*FX147,203,3`: eject, then reboot).  The user
presses CTRL-BREAK once the Pi is back.  Without the hard disc emulator R
says to power-cycle instead.

## Risks

- Keyboard over telnet/serial: the editor needs cursor keys; a terminal
  that cannot send them can still use the status page.  (INFERRED: the
  TelnetD ROM maps ANSI arrows to &88-&8B; not checked.)
- A save over a card that is busy (MMFS streaming) - the Beeb is in the
  helper, so nothing else of its own is running; MTP/WebDAV writers can
  race, and the safe write keeps the old file if the read-back fails.
- MODE 7 for the editor clears the user's screen (as the explorer does).
- Not tested on hardware: the timing of the busy loop and the restart.


## config_private (owner, 2026-11-24)

`config_private=1` hides Pi1MHz.cfg - and so the WiFi and other passwords -
from everything a visitor at the Beeb, or on the network without the web
login, can reach.  Helper 1 already never shows a password (lists say
"(set)", editing one starts empty); the file itself was the leak.

- The Beeb's SD service (fat_service.c: the SD explorer, any Beeb program):
  every path goes through fat_storage or fat_beeb_name, which swap
  /Pi1MHz/Pi1MHz.cfg for a name FatFs refuses (FR_INVALID_NAME): no open,
  create, stat, rename, delete or attribute change.  Directory reads of
  /Pi1MHz (fopendir/readdir, readdir-ex, the explorer's blocks) skip it.
- FujiNet's card store: no open or delete; its directory walk returns an
  empty entry in its place (keeping the index numbering), which the lister
  skips.
- The web pages and WebDAV: with a login set, every route needs it already.
  With none, the file is not served, listed, uploaded over, or reached by a
  COPY, MOVE or DELETE of the folders that hold it (/ and /Pi1MHz).
- Matching is config_path_canon/config_private_path (config.c): FatFs's
  spellings - case, "\", "//", ".", "..", trailing dots and spaces, "N:" -
  all resolve to the same name; a path too long to resolve counts as it.
  Host-tested in src/tests/settings (11 checks fail with the match removed).
- Not covered: USB file access (MTP) and taking the card out - both need
  hands on the Pi.  The firmware's own reads (config.c, helper 1) are not
  affected.


## On hardware (2026-11-24, Master 128 + Tube, Zero W)

MEASURED with the branch kernel (V1.42-3-gf651566) and its 6502code.bin:
- `*FX147,136,1` + `*GOIO FD00` in MODE 7: the status page (firmware, Pi
  45.5C up 3h24m, WiFi connected, IP by DHCP, web URL, -33 dBm, storage,
  disc sets, devices, services, USB).
- `E`, cursor to watchdog, RETURN, 10, RETURN, `S`: the card's file gains
  exactly `watchdog=10`, under its commented example, every comment kept;
  `D` then `S` comments it out (`# watchdog=10` stays as a leftover line).
- Beeb_write_protect=1 and config_private=1 set from the editor, `R`
  restarts the Pi (a full reboot: from the SD card's kernel).
- Control for the fallback: the release kernel with this 6502code.bin -
  helper 1 prints "No answer from the Pi" and returns to BASIC, after 30-50 s
  (more than the ~20 s estimated).
- Beeb_write_protect=1: `S` answers "Beeb_write_protect is on" and the file
  is unchanged.
- config_private=1: the SD explorer's listing of /Pi1MHz has no Pi1MHz.cfg;
  the web (with the login the card has) still serves it (200).  Control,
  config_private unset: the explorer lists Pi1MHz.cfg (13302 bytes).

Seen, not changed: MODE 7 shows "_" as a dash, so key names read
"usb-mode", "Beeb-write-protect".  config_private hides Pi1MHz.cfg only - a
copy of it under another name (the bench card has
Pi1MHz-before-m5000test.cfg) is still readable from the Beeb.


## config_private: review fixes (2026-11-24)

An independent review found bypasses; fixed and host-tested, each against
master's code as the control (src/tests/fatfiles: 11 of 23 new checks fail
there; src/tests/settings: 9; src/tests/cfgkeys: the .bak fallback):
- fat_service.c had its own pre-check of the last name part, cut off at 16
  characters and blind to a trailing separator: "Pi1MHz.cfg/" and
  "Pi1MHz.cfg" + many dots or spaces opened the file.  It now resolves every
  name with config_path_canon first, as FatFs will.
- WiFi.profile (*JOIN writes the passphrase there) and the safe write's
  ".bak"/".new" copies are hidden too, and so is any 8.3 alias ("~") in
  /Pi1MHz - from the Beeb, FujiNet and the web.
- "N:name" (relative to drive N's own directory, which the service does not
  track, so with storage=usb/smb it resolved against the wrong folder) is
  hidden when its last part matches.
- /Pi1MHz cannot be renamed from the Beeb (it moved the file out of reach).
- Raw sector access to the card (FAT commands 0/1) is refused: the sectors
  hold the files whatever their names.  The MMFS ROMs built for the Pi1MHz
  use files; an older ROM that reads raw sectors does not work then.
- Helper 1 saves nothing while config_private is on: a visitor could turn
  it off, or set a web login they know.
- config_load falls back to Pi1MHz.cfg.bak when Pi1MHz.cfg is missing (a
  power cut between the safe write's two renames).
Left as they are (low): the completeness test trusts a few named wrapper
calls; a value over 159 characters always shows "!"; a misspelt password
key on the "Other keys" page shows in clear; pages past 32 are dropped.
