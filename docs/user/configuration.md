# Configuration Reference

Almost everything is configured in one plain-text file on the SD card:

```
/Pi1MHz/Pi1MHz.cfg
```

It is read once when the Pi starts up, so after changing it either
power-cycle the machine or reboot the Pi from the web interface.

You can also change it from the Beeb: helper 1 shows the Pi's status, and
pressing `E` there opens an editor for every key below, with each key's
meaning, default and allowed values on screen. It keeps your comments and
the order of the file. See [Helpers](helpers-and-roms.md#status-and-settings-helper-1).

Two settings live elsewhere, in `cmdline.txt` in the SD card root,
because they are needed before the SD card's filing system is fully up -
see [cmdline.txt settings](#cmdlinetxt-settings) at the end.

## File format

- One setting per line. The key must start at the very beginning of the
  line (a line starting with a space or tab is ignored).
- `key=value` or `key value` both work. The value is the rest of the
  line and may contain spaces.
- `#` starts a comment, either a whole line or after a value. This means
  a value **cannot contain a `#`** - everything from the first `#` is
  cut off (the parser stops the value at the first `#` anywhere on the
  line and trims the spaces before it). Watch out for it in passwords
  (`wifi_password`, `webdav_password`, `telnetd_password`,
  `smb_password`): a password containing `#` is silently truncated.
- Keys are not case-sensitive.
- On/off switches are on when the value starts with `1`, `y` or `t`
  (`net_enable=1`, `net_enable=yes`); anything else, or a key with no
  value, is off. The two exceptions are `aun_debug` and
  `teletext_debug`, which are on whenever the key is present at all -
  even `aun_debug=0`.
- Numbers are decimal, or hex written `0x2A` or `&2A`. A leading `0`
  is still decimal (`010` is ten). The value must be the number and
  nothing else: `60Hz`, `off` or a number out of the key's range is
  ignored and the key keeps its default.

Example:

```
# Join my network and give the Pi a fixed name
wifi_ssid=HomeNet
wifi_password=correct horse battery staple
wifi_hostname=beeb

SCSIJUKE=0          # start with the /BeebSCSI0 disc set
watchdog=10         # auto-reboot the Pi if it ever locks up
```

The shipped `Pi1MHz.cfg` contains a commented-out example of every key, in the same sections and order as helper 1's editor.

---

## Enabling, disabling and moving emulators

Each emulated device can be disabled, and those that occupy addresses
in FRED (the `&FCxx` page) can be moved. The key is the emulator's name
plus `_addr`:

- `<name>_addr=0xNN` - move the device to base address `&FCNN`
  (this also switches on a device that defaults to off, like BeebSID)
- `<name>_addr=-1` - disable the device completely
- anything else that isn't a number from `0x00` to `0xFF` (`off`, a
  typo) also disables the device, rather than moving it to `&FC00`

| Key | Default base | Device |
|---|---|---|
| `Helpers_addr` | `0x88` | Helper functions at `&FC88` |
| `Rampage_addr` | `0xFD` | Paged JIM RAM registers at `&FCFD-&FCFF` |
| `Rambyte_addr` | `0x00` | Byte-access RAM registers at `&FC00-&FC03` |
| `Harddisc_addr` | `0x40` | SCSI hard disc at `&FC40-&FC43` |
| `M5000_addr` | (none) | Music 5000/3000 (uses JIM paging, no FRED base) |
| `BeebSID_addr` | `0x20`, **off by default** | SID chip at `&FC20-&FC3F` - set an address to enable |
| `Services_addr` | `0xA6` | The services port at `&FCA6-&FCAB`: SD card / FAT access plus the Econet AUN commands |
| `Videoplayer_addr` | (none) | Video background plane |
| `Framebuffer_addr` | `0xA0` | HDMI framebuffer / VDU port at `&FCA0-&FCA5` |
| `Editcursor_addr` | `0x45` | The screen redirector's copy cursor routines at `&FC45-&FC6E` (helper 2 looks for it there: do not move it; `-1` turns the copy cursor off) |
| `Mouseredirect_addr` | `0xAC` | [Mouse pointer](screen-and-video.md#mouse-pointer) registers at `&FCAC-&FCAF` |
| `usb_addr` | (none) | USB MTP file access |
| `wifi_addr` | (none) | WiFi stack |
| `aun_addr` | (none) | Econet-over-WiFi engine |
| `net_addr` | (none) | Network sockets for the Beeb (also needs `net_enable`) |
| `WiFiSvc_addr` | (none) | The 1MHz-WiFi ROM's service (also needs `wifi_service_enable`) |
| `fujinet_addr` | (none) | The FujiNet device for fn-rom |
| `secure_addr` | (none) | The SSH service, only in builds made with it (`-DPI1MHZ_SSH=ON`) |
| `Teletext_addr` | `0x10` | Acorn Teletext Adapter at `&FC10-&FC13` |
| `Telnetd_addr` | (none), **off by default** | The telnet daemon (no FRED address): on when `telnetd_port` is set; `Telnetd_addr=-1` turns it off whatever else is set |
| `Serial_addr` | `0xCC` | The serial redirector (helper 19, and TelnetD) at `&FCB7-&FCFC`: its stub at `&FCCC-&FCFC`, the stub's escape routine at `&FCBF-&FCC9` and the TelnetD ROM's workspace at `&FCB7-&FCBE`. The whole block moves with the base (base-&15 to base+&30). The TelnetD ROM needs it at `0xCC` |
| `Watchdog_addr` | (none) | Watchdog (use the `watchdog` key below instead) |

**Two bases you should not move:** `Framebuffer_addr` (default `&FCA0`)
and `Services_addr` (default `&FCA6`) are hard-wired into the built-in
6502 helper code and the AUN filing systems. Moving either breaks the
helper functions (including ROM loading and the help screen) and Econet
over AUN. Leave both at their defaults unless you know exactly what you
are doing.

Example - you have real hardware at `&FC40` and want the Pi1MHz hard
disc out of the way:

```
Harddisc_addr=0x50
```

or off entirely:

```
Harddisc_addr=-1
```

---

## Core settings

| Key | Default | Meaning |
|---|---|---|
| `Pi1MHznOE` | `1` | Set `0` if your interface board has no external output-enable (nOE) pin on its data bus buffer. `1` (the default) drives the nOE pin, which also lets Pi1MHz share the 1MHz bus with other devices. Which one you need depends on the board - if the shipped default works, leave it alone. |
| `usb_mode` | `host` | What the Pi's USB port is: `host` for a [USB mouse](usb-mouse.md), `device` for [USB file access (MTP)](usb-file-access.md), `auto` for a host when an OTG adapter is plugged in and MTP otherwise (checked once, at start-up; not reliable on every Pi - a Zero 2 W with a plain lead to a computer has started as a host, so prefer `host` or `device`). On a Pi 1, 2 or 3 Model B the port is always a host - see [USB file access](usb-file-access.md). |
| `storage` | `sd` | `usb` keeps the Beeb's discs and files on a [USB flash drive](usb-flash-drive.md) instead of the SD card: ADFS hard discs, VFS discs, MMFS and the other files the Beeb reads through the Pi. Needs the port as a host (`usb_mode=host`, the default). Without a drive, the SD card is used. `smb` keeps them in a [network share](network-share.md) instead (set the `smb_` keys below); if the Pi can't log on, the SD card is used until a BREAK tries again. |
| `beeb_folder` | - | A folder on that storage (the SD card, the USB drive or the share) that the Beeb sees as its root, e.g. `/Games`. Everything the Beeb reaches goes in it: `BeebSCSI0`..., `BeebVFS0`..., `BEEB.MMB` and the other MMFS files, the `Transfer` folder, FujiNet's `sd0:` and Music 5000 recordings. `..` never leads out of it. The Pi's own `/Pi1MHz` folder stays at the card's root. A change takes effect when the Pi restarts. The folder must already be there: the Pi never makes it, and while it is missing the Beeb's discs and files fail (the `Beeb folder` row on `/status` says so). Not with MMFS builds that read the card's sectors themselves (the original MMFS): use the Pi1MHz builds, which open files. |
| `smb_server` | - | The [network share](network-share.md)'s computer: an address, or a name the DNS knows. |
| `smb_share` | - | The share's name on that computer. |
| `smb_user` | - | The user the Pi logs on as. |
| `smb_password` | - | That user's password, kept here as plain text. |
| `smb_domain` | - | The user's Windows domain, if it has one. |
| `smb_encrypt` | off | `1` encrypts every message to the share; they are always signed. |
| `watchdog` | off | A number of seconds (1-15). If set, the Pi's hardware watchdog reboots it automatically should the firmware ever lock up. `0` or absent = off. `watchdog=10` is a sensible value if you want it. |
| `BeebAudio_Off` | off | `1` mutes the emulated audio path into the BBC's internal speaker. For the Music 5000 on a Pi 3B, 3B+ or 3A+ this also enables proper stereo on the Pi's headphone jack. Applies to whichever audio emulator is running (Music 5000 or BeebSID). |
| `Audio_out` | `beeb` | `hdmi` sends the sound (Music 5000, BeebSID or the video player) out of the HDMI port instead of the Beeb pin/jack. Needs the display link in HDMI mode - `hdmi_drive=2` in `config.txt` if the screen's EDID does not advertise audio. |
| `Display_refresh` | `50` | The refresh rate to run the screen at. At boot Pi1MHz reads the monitor's EDID and switches to its native resolution at this rate, so any monitor plugged in gets its best picture at 50 Hz with nothing in `config.txt`. The Domesday video is 25 frames a second, and at 50 Hz every frame is shown exactly twice; at 60 Hz pans judder. A television is given its own 50 Hz mode (1080p, 720p or 576p) rather than a made-up one. `off` leaves the mode to `config.txt`. A monitor whose EDID says it cannot go as low as the rate asked for is left alone, and the Display mode row on the status page says what happened. |
| `Display_par` | `1/1` | Correction for a display whose pixels are not square. Pi1MHz already draws the video as a true 4:3 frame (and the Beeb picture registered on it) for any square-pixel display, so leave this alone unless the picture is visibly the wrong width. A 16:10 monitor fed a 1920x1080 signal stretches it 10/9 taller than wide: set `10/9`, or better, drive the monitor at its native mode in `config.txt` (see [Choosing the display mode](#choosing-the-display-mode)) and leave this at `1/1`. It is applied on top of the corrections Pi1MHz already makes (the 12/13 Beeb sample shape, and the television pixel shape on 576p and 480p). Any fraction `N/D` between 1/4 and 4/1 is accepted. |

## Hard disc settings

See [Hard discs](hard-discs.md) for what these mean in practice.

| Key | Default | Meaning |
|---|---|---|
| `SCSIJUKE` | `0` | Which `/BeebSCSIn` directory (disc set) to use at power-on. |
| `VFSJUKE` | `0` | Which `/BeebVFSn` directory to use for VFS volumes at power-on. |
| `SCSIID` | `0` | SCSI ID the emulation answers to. `0` (default) answers every ID. Only relevant if you run more than one SCSI adapter on a Master. |
| `Beeb_write_protect` | off | `1` stops the Beeb changing anything on the SD card: every write it makes is silently ignored and reported as a success. Writes over USB and the web interface still work. See [MMFS](mmfs.md). |
| `config_private` | off | `1` hides the files that hold the WiFi and web passwords - `Pi1MHz.cfg` and `WiFi.profile` in the `Pi1MHz` folder, and their `.bak` copies - from the Beeb: the SD explorer, Beeb programs and FujiNet cannot open, list, rename or delete them, the `Pi1MHz` folder cannot be renamed, and raw sector access to the card is refused (the MMFS ROMs shipped with Pi1MHz use files and still work; an older MMFS ROM that reads raw sectors does not). Helper 1 then saves no changes. The web pages serve the files only after a login (`webdav_user` and `webdav_password`); with no login set they do not serve, list or replace them, or copy, move or delete the folders that hold them. Helper 1 never shows passwords either way. For a machine on public show, use it with `Beeb_write_protect=1` and a web login. A copy of `Pi1MHz.cfg` under another name is not hidden: delete such copies. |
| `DriveController` | `Mixed` | The controller behind the Acorn 1MHz-bus SCSI host adaptor (a BBC/Master, the FileStore E01's adaptor board, the E01S main board), one for all drives. The default, `Mixed`, is Pi1MHz's own behaviour as it has always been; the other values are strict emulations of one kind of hardware, which decide the commands the drives answer, their error (sense) format and how FORMAT lays out a track - see [Drive controllers](#drive-controllers) below. |
| `DriveGeometry` | `Auto` | What to do with a drive `.cfg` that has no geometry page (page 4 under `DriveController=SCSI`; page 0 or 4 under the others). `Auto`: the geometry is deduced from the image size and published as the page. `CFG`: nothing is invented - MODE SENSE refuses the page as a drive without it would, and an Adaptec board answers 1C (not formatted by the board). Either way a debug build logs the drive and the missing page, once per drive until the drives change (a BREAK, a card change or `*SCSIJUKE`); a release build says nothing. An unknown value is `Auto`, reported in the log. |

### Drive controllers

`DriveController=` takes one of these (any case). No line, or a value not in
the list, means `Mixed`; an unknown value is reported in the log.
Only `Mixed` is the behaviour of earlier releases: the others are opt-in.

| Value | Hardware | Behaviour |
|---|---|---|
| `Mixed` (default) | Any: Pi1MHz's own set, as before `DriveController=` existed | Every command is answered, INQUIRY, REASSIGN BLOCKS, READ DEFECT DATA and CERTIFY included. 4-byte sense; "not ready" is 02. MODE SENSE and MODE SELECT work with mode pages; a 22-byte MODE SELECT list with a block descriptor is the Adaptec's drive parameter list, with no limit on cylinders or heads (ADFS discs over about 276 MB). FORMAT: a drive at 32 or 33 sectors per track gets 32 for interleave 1 and 33 otherwise; any other value is kept. ADFS, SuperForm and the Acorn FileStore all work. |
| `ACB-4000` | Adaptec ACB-4000/4000A/4010 SASI board to an MFM drive: Acorn Winchester 110/120/130, Level 3 file server | No INQUIRY, REASSIGN BLOCKS, READ DEFECT DATA or CERTIFY (error 20). 4-byte sense; "not ready" is 04. MODE SENSE and MODE SELECT use the Adaptec's flat 22-byte list (header, block size, drive parameters) whatever page is asked for; cylinders 1-2048, heads 1-16; a new block size takes effect at the next FORMAT. FORMAT lays down the board's sectors per track: 32 (interleave 1) or 33 at 256 bytes, 17/18 at 512, 9 at 1024 - where the board chose the drive's value (the table's for its block size, or 32/33); a value set by hand in the drive's `.cfg` is kept. An interleave above sectors per track - 1 is error 24. |
| `ACB-4070` | Adaptec RLL board: Viglen, Technomatic, Watford 30 MB | As `ACB-4000`, with the RLL table: 46/47 at 256 bytes, 25/26 at 512, 14 at 1024; the interleave error is 1A. |
| `SASI` | Xebec S1410, DTC 510/520, OMTI 5x00, WD1002-SHD | For now as `ACB-4000`, but FORMAT keeps the sectors per track the drive's `.cfg` gives (geometry and sectors per track from the drive `.cfg`, as the patched EPROMs of the BBC kits did). |
| `SCSI` | Drives with their own controller, e.g. the Rodime RO652 in the FileStore E20 | INQUIRY, extended sense (70h: the FileStore reads byte 12, ADFS byte 0, so ADFS shows other error numbers), mode pages as the drive's `.cfg` gives them, pages 3 and 4 taking effect at FORMAT, and the drive's own sectors per track (`TrackFormat=`). No TRANSLATE. See [SCSI drive descriptors](scsi-cfg.md). |

Pi1MHz's own extensions work under every value: drives (LUNs) 2-7, the VFS /
Domesday volumes, `*SCSIJUKE` and BSSELECT, the FAT transfer commands and the
VFS F-codes. STOP/START UNIT is accepted by every type on purpose, as an
extension: a host stops the drives with it before the SD card is changed.
Some real drives refuse it (a Rodime RO652 answers "invalid
command").

A FileStore behind `ACB-4000` sees what it would see behind a real ACB-4000:
no INQUIRY, no mode pages, so its drive slots stay empty. Under `Mixed` it
works as before; `SCSI` emulates its drive strictly.

## Sound settings

See [Sound](sound.md).

| Key | Default | Meaning |
|---|---|---|
| `M5000_Gain` | `5` (`3` through the Beeb) | Music 5000 output gain; through the Beeb's audio the default is lower because left and right are added together. Add 1000 to the value to also switch off automatic scaling (which normally reduces gain if the output clips) - e.g. `M5000_Gain=1016` means gain 16, no auto-scaling. |
| `M5000_Filter` | `hardware` | The real Music 5000's output filter (worked out from its circuit), which makes the sound as mellow as the real unit, recordings included; `off` leaves it unfiltered and brighter. |
| `BeebSID_addr` | off | Set `0x20` to enable the SID chip at `&FC20`. Enabling BeebSID disables the Music 5000 - they share the audio output. |

## WiFi settings

See [WiFi setup](wifi.md). WiFi only starts at all when `wifi_ssid` is
set. On a Pi 3 Model B+ the Ethernet socket can carry the network instead
(see [Wired Ethernet](wifi.md#wired-ethernet-pi-3-model-b)); the `wifi_ip`,
`wifi_hostname` and other address settings below apply to it too.

| Key | Default | Meaning |
|---|---|---|
| `network` | `auto` | Pi 3B+ only: `ethernet` to use the Ethernet socket, `wifi` to use WiFi, `auto` to use Ethernet when a cable gives it a link within about 8 seconds of power-on, else WiFi. |
| `wifi_ssid` | (none) | Name of the network to join. **Required** for any WiFi function. (`SSID` is accepted as an older alias.) |
| `wifi_password` | (none) | WPA2 passphrase, 8-63 characters. It cannot contain `#`, which starts a comment and cuts the password short. (Alias: `SSIDpassword`.) |
| `wifi_hostname` | `Pi1MHz` | Network name, one label (not a full domain name). Lets you browse to `http://Pi1MHz/` (Windows) or `http://Pi1MHz.local/` (Mac/Linux/iOS), and is shown at the top left of the web interface. |
| `wifi_country` | `GB` | Two-letter ISO country code for radio regulations, e.g. `US`, `DE`. Set it to where the machine actually is. |
| `wifi_ip` | `dhcp` | `dhcp` to get an address from your router (the default), or a literal address such as `192.168.1.40` for a fixed one. |
| `static_ip` | (none) | Alternative way to give a fixed address: set this and leave `wifi_ip` unset. |
| `wifi_netmask` | `255.255.255.0` | Only used with a fixed address. |
| `wifi_gateway` | (none) | Only used with a fixed address. Needed for anything beyond your own network. |
| `wifi_dns` | (none) | Only used with a fixed address; with DHCP the router's DNS server (option 6) is used. |
| `wifi_domain` | (none) | DNS domain added to one-label names (`*NSLOOK nas` looks up `nas.<domain>`). Unset: the one DHCP gives (option 15). |
| `wifi_security` | auto | `open`, `wep`, `wpa` or `wpa2`. Unset (auto) joins with WPA2 when there is a password and as an open network when there is not. A WEP key is 5 or 13 characters, or 10 or 26 hex digits. |
| `wifi_http_port` | `80` | TCP port for the built-in web server. |
| `wifi_debug` | off | `1` prints verbose WiFi logging on the serial port. Only does anything on a debug build of the firmware - release builds print nothing. |

The `wifi_sdio_*`, `wifi_ampdu*`, `wifi_txglom`, `wifi_diag`,
`wifi_test_iovars` and `wifi_emulator` keys are diagnostic or tuning
switches; they are in [Advanced and diagnostic keys](#advanced-and-diagnostic-keys)
below. Leave them unset unless you are chasing a fault.

## Network and FujiNet settings

| Key | Default | Meaning |
|---|---|---|
| `wifi_service_enable` | off | `1` answers the [1MHz-WiFi ROM](wifi-rom.md)'s WiFi commands (`*JOIN`, `*LAP`, `*PING`, `*DATE` ...) and its WiCFS tape filing system (`*UEF`). |
| `ntp_timezone` | (none) | Your time zone with summer time for the ROM's `*DATE`/`*TIME`: a zone name such as `BST` (UK) or `CET`, or a POSIX string such as `PST8PDT`. If unset, the zone the network hands out (DHCP option 100), else `wifi_service_utc_offset_minutes`. See [Date and time](date-and-time.md#ntp_timezone). |
| `wifi_service_utc_offset_minutes` | 0 | The older, fixed time zone for `*DATE`/`*TIME`, in minutes from UTC, with no summer time - e.g. `60`. Kept so existing `Pi1MHz.cfg` files go on working; prefer `ntp_timezone`. Used only when there is no `ntp_timezone` and the network gives none. See [Date and time](date-and-time.md). |
| `ntp_server` | (none) | The time server for `*DATE`/`*TIME`, a name or an IPv4 address. If unset, the one the network hands out (DHCP option 42), else `pool.ntp.org`. See [Date and time](date-and-time.md#ntp_server). |
| `time_shift` | (none) | Shows another date or moves the clock, for software that expects another year: `y1990`, `31.12.1999`, `h2`, `-d10`. See [Date and time](date-and-time.md#time_shift). |
| `wifi_service_uef_filev_repair` | on | `0` sends `*UEF` tapes exactly as stored. On, a cassette loader that writes FILEV itself (`?&212=&D6:?&213=&F1`, common on the Electron) has those two statements blanked, so it does not knock WiCFS off the filing vector. |
| `net_enable` | off | `1` lets the Beeb use the Pi's network: the 1MHz-WiFi ROM's `*WGET`, `*NSLOOK` and `*DISCONNECT`, the N: device programs in `beeb/net/`, the [WiFi modem](serial-modem.md), and FujiNet's TNFS, `http://`, `https://` and `tcp://`. Needs WiFi set up. `https://` also needs `/cacert.pem` on the card - see [FujiNet](fujinet.md#https). |
| `modem_phone_1` ... `modem_phone_99` | (none) | The [WiFi modem](serial-modem.md)'s phonebook: `modem_phone_1=bbs.example.com:6502` makes `ATDT1` dial that host and port (port 23 if none). |
| `fujinet_boot` | (none) | The disc image fn-rom's `*FBOOT` mounts, read only, as `sd0:/path` or a `tnfs://` URL - normally fn-rom's utilities disc, `sd0:/FujiNet/FN-BOOTB.ssd` (BBC B) or `sd0:/FujiNet/FN-BOOTM.ssd` (Master). See [FujiNet](fujinet.md#the-utilities-disc). |

## Web interface / WebDAV settings

See [The web interface](web-interface.md).

| Key | Default | Meaning |
|---|---|---|
| `webdav_user` | (none) | Username for the web interface and WebDAV. Password protection is only enforced when **both** user and password are set; otherwise everything is open to your network. |
| `webdav_password` | (none) | The matching password. |
| `webdav_realm` | `Pi1MHz` | The name shown in the login prompt. Rarely needs changing. |
| `webdav_utc_offset_minutes` | `0` | Your timezone as minutes east of UTC (e.g. `60` for BST, `-300` for US Eastern). Used so file dates shown over WebDAV come out in local time. |
| `ramprobe_addr` | on | `-1` turns the RAM probe off: no poll, and no `/bbc` routes.  On, it does nothing to the BBC until its install line is typed there.  Its code runs from FRED at `&FC6F-&FC86`, `&FC8F-&FC9F` and `&FCB0-&FCB6`: keep other devices off those. See [the RAM probe](../dev/ramprobe.md). |

## Telnet daemon settings

See [The telnet daemon](telnetd.md).

| Key | Default | Meaning |
|---|---|---|
| `telnetd_port` | (off) | TCP port the daemon listens on (`23` is telnet): setting it turns TelnetD on. Absent or `0`, or `Telnetd_addr=-1`, turns it off, and then the auto-start ROM does not touch the Beeb. Helper 20 on the Beeb connects it. |
| `telnetd_user` | (none) | The telnet login's user name (up to 64 characters). Telnet's own, never the web interface's. |
| `telnetd_password` | (none) | The telnet login's password (up to 64 characters). It cannot contain `#`, which starts a comment and cuts the password short. It may be empty (`telnetd_password=` on its own): the password is then just RETURN. Without `telnetd_user` and a `telnetd_password` line every connection is refused, unless `telnetd_login=0`. |
| `telnetd_login` | `1` | `0`: no login at all, the daemon is open to the network. |
| `telnetd_raw_port` | (none) | A second port for teletype mode: no telnet, the Beeb's bytes as they are both ways (PuTTY's Raw connection, `nc`). A telnet client on the main port gets the same by asking for BINARY (`telnet -8`). |
| `telnetd_ansi` | `1` | `0` sends the Beeb's output as it is, with no ANSI translation. |
| `telnetd_utf8` | `1` | The pound sign as UTF-8; `0` sends Latin-1. |
| `telnetd_mode` | `7` | The Beeb's screen mode (0-7) until it sends a `MODE`. |
| `telnetd_copycursor` | `1` | `0` does not mark the copy cursor in the terminal. |
| `telnetd_tek` | `1` | Draw the Beeb's graphics in xterm's Tektronix window when the terminal says it is xterm; `0`: never. |
| `telnetd_debug` | `0` | `1` shows TelnetD's diagnostics on the status page (keys waiting, the screen MODE it follows and why it last changed, the TCP state) and the Telnetd TCP row. |

## Advanced and diagnostic keys

None of these is needed for normal use; they exist for chasing faults and
for bench tests. The on/off switches follow the usual rule (on when the
value starts with `1`, `y` or `t`).

| Key | Default | Meaning |
|---|---|---|
| `fcode_log` | off | `1` keeps the most recent 320 F-code exchanges (about 16 KB of RAM, allocated at the first F-code) for the `/fcodes` page of the [web interface](web-interface.md). Read once, so reboot after changing it. |
| `vdu_log` | off | `1` keeps the last 4096 VDU commands the screen redirector consumed (64 KB of RAM) for the `/vdulog` page. |
| `wifi_diag` | off | `1` adds WiFi link histograms (credit window depth and reopen latency) to `/status`. They cost a little per received frame. |
| `wifi_txglom` | `0` (off) | A number: the limit for batching several transmitted WiFi frames into one SDIO transfer. `0` is off. Larger values are clamped to the driver's compile-time ceiling. |
| `wifi_ampdu` | off | `1` sends the older, smaller aggregation limits (`ampdu_ba_wsize=8`, `ampdu_mpdu=4`, `ampdu_rx_factor=0`) when joining. Unset leaves the WiFi chip's own limits, which measured faster; set `1` only if your access point dislikes that. |
| `wifi_ampdu_rts` | (unset) | `0` or `1` sets RTS/CTS protection around each aggregated frame. Unset leaves the chip's default (on). |
| `wifi_test_iovars` | (none) | Up to 4 comma-separated `name=value` WiFi chip settings sent at start-up, for bench tests. An entry with no `=value` is read back instead of written. Values may be hex (`0x...`). |
| `wifi_emulator` | off | `1` lets WiFi start-up carry on when the chip's firmware never comes ready. For test rigs with no real chip. |
| `wifi_sdio_probe` | off | `1` enables extra SDIO probing. |
| `wifi_sdio_tx_probe` | off | `1` enables SDIO transmit probing. |
| `wifi_sdio_tx_probe_command` | `version` | Which command the transmit probe sends: `version`, `magic`, `up`, `infra`, `auth`, `ssid`, `wpa_auth`, `wsec`, `pmk` or `join`. An unknown value is `version`. |
| `wifi_sdio_rx_sweep_limit` | `16` | Frames the transmit probe's receive sweep decodes. Read only by a special probe build of the firmware; no effect on a normal one. |
| `wifi_sdio_host` | (none) | Accepted but ignored: a value only adds a notice to the WiFi status. |

## Econet (AUN) settings

See [Econet over WiFi](econet-aun.md).

| Key | Default | Meaning |
|---|---|---|
| `aun_station` | `0.32` | This machine's Econet station number, as `net.station` (e.g. `1.42`) or just `42`. The special value `ip` takes the station number from the last part of the Pi's IP address; `ip.ip` takes the network number from the third part too. |
| `aun_port` | `32768` | UDP port to listen on. 32768 is the AUN standard. |
| `aun_map` | (none) | Where to find other stations, as a comma-separated list of `net.stn=ip` or `net.stn=ip:port` entries. Example: `aun_map=1.254=192.168.1.10,1.200=192.168.1.11:32769` |
| `aun_learn` | (none) | A network number (e.g. `2`). Stations on that net are learned automatically from incoming traffic instead of needing `aun_map` entries. |
| `aun_machine` | (none) | Eight hex digits sent as the reply to a "machine peek". Leave unset unless a bridge needs a specific machine type. |
| `aun_debug` | off | Present at all (any value, even `0`) logs Econet events on the serial port (debug builds only). |

## Teletext settings

See [Teletext](teletext.md).

| Key | Default | Meaning |
|---|---|---|
| `teletext_server1` | (none) | TCP source for channel 1, as `ip.address:port`. The port is optional and defaults to 19761. |
| `teletext_server2` | (none) | Channel 2 source. |
| `teletext_server3` | (none) | Channel 3 source. |
| `teletext_server4` | (none) | Channel 4 source. |
| `teletext_debug` | off | Present at all (any value, even `0`) logs teletext events (debug builds only). |

---

## cmdline.txt settings

`cmdline.txt` (a single-line text file in the SD card root; create it
if it does not exist) is read before the SD card's filing system comes
up, which is why these two cannot live in `Pi1MHz.cfg`:

| Key | Default | Meaning |
|---|---|---|
| `disk_led_gpio=NN` | off | Flash an LED on Pi GPIO pin NN during disc activity. Traditionally written with a Pi-model prefix, e.g. `bcm2708.disk_led_gpio=16` (Pi Zero) or `bcm2709.disk_led_gpio=16` (Pi 3) - both prefixed and bare forms are recognised. |
| `baud_rate=NNNN` | `115200` | Speed of the serial debug port. Only relevant if you attach a serial lead. |

Everything on the `cmdline.txt` line goes in one line, separated by
spaces.

## config.txt

`config.txt` in the SD root is the standard Raspberry Pi firmware
configuration and is already set up correctly. Its `[pi2]` section makes
a Pi 2 load `kernel7a7.img`: the Pi 2's Cortex-A7 cannot run
`kernel7.img`, which is built for the Pi 3 and Zero 2 W. The only line you might
ever change is near the top: un-commenting `os_prefix=debug/` boots the
debug build of Pi1MHz from the `debug` folder, on every model of Pi, and
the debug build prints diagnostic messages on the serial port.
See [Troubleshooting](troubleshooting.md). Leave `hdmi_muting=0x10001`
in place: it lets the display mode switch at boot happen in a few tens
of milliseconds instead of well over a hundred.

### Choosing the display mode

Normally nothing needs setting: at boot Pi1MHz reads the monitor's EDID
and switches to its native resolution at 50 Hz (see `Display_refresh`
above), and the picture is drawn correctly for that size. The table is for
when you want to choose the mode yourself, with `Display_refresh=off` in
`Pi1MHz.cfg` and `hdmi_group`/`hdmi_mode` in `config.txt`: a monitor whose
EDID is missing or wrong, a screen that must be run below its native size,
or a mode Pi1MHz would not pick. Prefer a 50 Hz mode when the screen offers
one, for the same even 25-frame cadence. Monitors have square pixels, and
the two standard-definition television modes are recognised by their size
and given the television pixel shape, so the picture is right at every
mode listed. The two right-hand columns are what Pi1MHz draws on each: the
Beeb screen is scaled so that its 256 lines fill the height at a whole or
half-integer factor, and the video frame around it is a true 4:3.

| Screen | config.txt | Beeb screen | Video frame (visible) | Notes |
|---|---|---|---|---|
| 1920x1080 TV or monitor (16:9) | `hdmi_group=1`, `hdmi_mode=31 (50 Hz) or 16 (60 Hz)` | 1182x1024 | 1536x1080 | The shipped default. |
| 1280x720 TV (16:9) | `hdmi_group=1`, `hdmi_mode=19 (50 Hz) or 4 (60 Hz)` | 812x704 | 1056x720 |  |
| 1366x768 panel (16:9) | `hdmi_group=2`, `hdmi_mode=81` | 886x768 | 1152x768 | Common on small TVs and laptop-panel monitors. |
| 1600x900 monitor (16:9) | `hdmi_group=2`, `hdmi_mode=83` | 1034x896 | 1344x900 |  |
| 2560x1440 or 4K monitor | `hdmi_group=1`, `hdmi_mode=31 or 16` | 1182x1024 | 1536x1080 | The Pi Zero cannot drive these natively; send 1080p and let the monitor scale it. |
| 1920x1200 monitor (16:10) | `hdmi_group=2`, `hdmi_mode=69` | 1330x1152 | 1728x1200 |  |
| 1680x1050 monitor (16:10) | `hdmi_group=2`, `hdmi_mode=58` | 1182x1024 | 1536x1050 |  |
| 1440x900 monitor (16:10) | `hdmi_group=2`, `hdmi_mode=47` | 1034x896 | 1344x900 |  |
| 1280x800 monitor (16:10) | `hdmi_group=2`, `hdmi_mode=28` | 886x768 | 1152x800 |  |
| 1280x1024 monitor (5:4) | `hdmi_group=2`, `hdmi_mode=35` | 1182x1024 | 1280x1024 | The video loses a little at each side. |
| 1600x1200 monitor (4:3) | `hdmi_group=2`, `hdmi_mode=51` | 1330x1152 | 1600x1200 | The video loses a little at each side. |
| 1024x768 monitor (4:3) | `hdmi_group=2`, `hdmi_mode=16` | 886x768 | 1024x768 | The video loses a little at each side. |
| 800x600 monitor (4:3) | `hdmi_group=2`, `hdmi_mode=9` | 664x576 | 800x600 | The video loses a little at each side. |
| 720x576 PAL television, SCART or HDMI (576p, 4:3) | `hdmi_group=1`, `hdmi_mode=17` | 553x512 | 720x576 | 50 Hz. On a widescreen set use `hdmi_mode=18` and set `Display_par=3/4`. |
| 720x480 NTSC television (480p, 4:3) | `hdmi_group=1`, `hdmi_mode=2` | 580x448 | 720x480 | 60 Hz. |

Sound over HDMI (`Audio_out=hdmi`) needs the link in HDMI mode: add
`hdmi_drive=2` if the screen's EDID does not advertise audio, and
`hdmi_force_hotplug=1` if the Pi boots before the screen is on. If a
screen has to be run at a mode that is not its native shape and the
picture looks too narrow or too wide, `Display_par` in `Pi1MHz.cfg` is
the final trim on the width, applied on top of whatever the table row
already gets right.

The mode numbers are the standard Raspberry Pi ones (group 1 = CEA/TV
modes, group 2 = DMT/monitor modes); any other resolution in the Pi's
tables works too - Pi1MHz derives its scaling from whatever the firmware
reports.

