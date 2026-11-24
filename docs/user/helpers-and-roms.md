# Loading ROMs and the Helper Functions

Pi1MHz includes a set of "helper functions" - small jobs the Beeb can
ask the Pi to do, the most useful of which is loading a filing-system
ROM straight into sideways RAM. No EPROMs, no ROM board: the ROM images
ship on the Pi's SD card in the `/Pi1MHz` directory.

## Calling a helper

From BASIC:

```
X%=n : CALL &FC88
```

where `n` is the helper number. Two equivalent forms, usable from the
command line:

```
*FX147,136,n
*GO FD00
```

(on a machine with a Tube second processor, `*GOIO FD00`).
`*FX147,136,n` pokes the helper number into `&FC88` and `*GO FD00`
runs the helper code that Pi1MHz supplies through its JIM window.

The helpers need the file `/Pi1MHz/6502code.bin` on the SD card - it is
part of the standard firmware set.

## The helpers

| n | What it does | ROM file used |
|---|---|---|
| 0 | Shows the help screen (version, build date, Pi model, temperature, this list, and the file each of helpers 10-15 would load). When it is longer than the screen it stops at each screenful: press any key to go on, Escape to stop. That works from the Beeb's keyboard, over the serial redirector and over telnet | - |
| 1 | Status - **not implemented yet** | - |
| 2 | Enables the screen redirector: everything the Beeb prints also appears on the Pi's HDMI output. On a Master it follows the shadow screens too, which raises PAGE by two pages. See [Screen and video](screen-and-video.md) | - |
| 3 | Loads ADFS into sideways RAM | `/Pi1MHz/ADFS.rom` |
| 4 | Loads MMFS into sideways RAM | `/Pi1MHz/SWMMFS.rom` |
| 5 | Loads MMFS2 into sideways RAM | `/Pi1MHz/SWMMFS2.rom` |
| 6 | Loads the BeebSCSI helper ROM (BeebSCSI utility commands) | `/Pi1MHz/BSRom.rom` |
| 7 | Loads the ATS teletext software ROM | `/Pi1MHz/ATS.rom` |
| 8 | Loads the Econet-over-WiFi filing system for the BBC B | `/Pi1MHz/AUNFSbeeb.rom` |
| 9 | Loads the Econet-over-WiFi filing system for the Master 128 | `/Pi1MHz/AUNFSM128.rom` |
| 10-15 | Loads a ROM of your own into sideways RAM. See [Your own ROMs](#your-own-roms) | `/Pi1MHz/ROM10*.rom` ... `/Pi1MHz/ROM15*.rom` |
| 16 | Loads the 1MHz-WiFi ROM with the UEF cassette filing system (`*JOIN`, `*WGET`, `*PING`, the RAM disc, and WiCFS) | `/Pi1MHz/1mhz-wicfs.rom` |
| 17 | SD card explorer: browse the Pi's SD card and copy files to/from the current filing system. See [SD card explorer](sd-explorer.md) | - |
| 18 | Loads fn-rom, the FujiNet filing system: the BBC B build on a B or B+, the Master build on a Master. See [FujiNet](fujinet.md) | `/Pi1MHz/fujinetB.rom`, `/Pi1MHz/fujinetM.rom` |
| 19 | Redirects the RS423 serial port to the Pi, where a Hayes-style modem dials out over WiFi. See [Serial redirector and modem](serial-modem.md) | - |
| 20 | Telnet daemon: the Beeb's keyboard and screen over the network, from any telnet client (`telnetd_port` in `Pi1MHz.cfg`). See [The telnet daemon](telnetd.md) | - |
| 21 | Loads VFS, for Domesday/VFS volumes, into sideways RAM in bank 8, 3, 2, 1 or 0 only. See [The VFS ROM](#the-vfs-rom) | `/Pi1MHz/VFS.rom` |
| 22, 23 | The RAM probe: `X%=23:CALL &FC88` installs it for remote debug and control over the network, and sets `*KEY10` so a soft Break reinstalls it (`X%=23:Y%=1:CALL &FC88` leaves your own `*KEY10`). **This opens the BBC to remote code execution over your WiFi.** See [the RAM probe](../dev/ramprobe.md) | - |
| 24 | The screen redirector without shadow screens: PAGE stays where it is. Helper 2 runs this on a BBC B or B+ | - |

After loading a ROM press **CTRL-BREAK** so the OS notices it.

## MMFS and MMFS2

Helpers 4 and 5 load the Pi1MHz builds of MMFS - the DFS-compatible
filing system that serves classic DFS disc images from the Pi's SD
card. See [MMFS and MMFS2](mmfs.md) for the disc-image files, the
`BEEB.MMB` store and how to use them.

## The 1MHz-WiFi ROM

Helper 16 loads the 1MHz-WiFi ROM: `*JOIN`, `*LAP`, `*PING`, `*NSLOOK`,
`*WGET`, `*DATE`, a small RAM disc and **WiCFS**, a UEF cassette filing
system, for the BBC B, B+, Master and the Electron. It needs
`wifi_service_enable=1` and `net_enable=1` in `Pi1MHz.cfg`. See
[The 1MHz-WiFi ROM and WiCFS](wifi-rom.md) for every command.

The image is **not** under Pi1MHz's GPL-3.0: WiCFS derives from Roland Leurs'
ElkWiFi and carries his non-commercial licence, quoted in `CREDITS.md`. The
WiFi half's sources are in `beeb/1mhz-wifi/` under the project's own licence;
`beeb/1mhz-wifi/build-merged.sh` rebuilds the shipped image, fetching the
filing system half at build time because it cannot live in this tree.

## Your own ROMs

Copy any 16K sideways ROM image onto the SD card as `/Pi1MHz/ROM10.rom`
(up to `ROM15.rom`) and load it with helper 10-15. This is an easy way
to try ROM software without hardware.

The name may carry a description after the number, so the card shows
what each one is: helper 10 loads any `/Pi1MHz/ROM10*.rom`, such as
`ROM10-Elite.rom`, and the help screen (helper 0) lists each helper with
the file it would load:

    10  ROM10-Elite.rom
    12  ROM12-View3.rom

If more than one file matches, plain `ROM10.rom` wins, then the first in
alphabetical order (case is ignored). Anything may follow the number,
so `ROM100.rom` is also helper 10's. A ROM copied to the card shows on
the help screen from the next showing after the copy, or after a BREAK.

## Requirements and limits

- ROM loading needs writable sideways RAM in the target machine (a
  Master has it built in; a BBC B needs a sideways RAM board or
  fitted RAM).
- The loader reads the ROM file first, then picks a sideways slot,
  looking from 15 downwards:
  1. a writable slot that already holds a ROM with the **same title** as
     the one being loaded (the version does not matter). Loading the same
     ROM again, after CTRL-BREAK or with a newer build on the SD card,
     replaces the earlier copy rather than filling a second slot;
  2. otherwise, the first empty writable slot.

  A slot holding any other ROM is never written. `No SWR` means there was
  nowhere to load; `No ROM` means the ROM file was missing from the SD
  card.

## The VFS ROM

`/Pi1MHz/VFS.rom` (for Domesday/VFS volumes) is loaded by helper 21. It
goes only into sideways RAM in bank 8, 3, 2, 1 or 0, tried in that order:
a bank already holding VFS first, so loading it again replaces that copy,
then an empty one. Sideways RAM in any other bank is left alone, so on a
Master with only its own sideways RAM (banks 4-7) the answer is "No SWR".
It can also be installed as a normal ROM. It is the Pi1MHz build of VFS:
it shows its pointer on the HDMI picture and also follows a
[USB mouse](usb-mouse.md) plugged into the Pi.
