# HDMI Screen, Mouse Pointer and Video

Plug an HDMI monitor (or a cheap HDMI capture dongle) into the Pi and
Pi1MHz can mirror the Beeb's screen output onto it.

## The screen redirector

This is not a video digitiser - Pi1MHz renders the stream of VDU
characters and control codes the Beeb prints, using the BBC fonts, on
its own HDMI output (the renderer is adapted from PiTubeDirect).

Switch it on with helper 2:

```
X%=2 : CALL &FC88
```

It starts by copying the text already on the Beeb's screen, and from
then on everything printed through the OS (`PRINT`, `*CAT`, listings,
MODE changes and so on) also appears on the HDMI screen.

Cursor editing shows too: when the cursor keys split the cursors, the
HDMI screen shows the copy cursor where the Beeb has it and the write
cursor as a block, as the Beeb's own screen does, until RETURN or
ESCAPE ends the edit.

Under the hood the Beeb-side hook sends each VDU byte to `&FCA0`, so
software can also write to `&FCA0` directly to print on the HDMI
display without affecting the Beeb's own screen. The MOS moves the copy
cursor without printing anything, so helper 2 also hooks the
buffer-insert and buffer-remove vectors (INSV, REMV) into small routines
at `&FC45-&FC6E`: for a moment after each key goes into the keyboard
buffer, the Beeb passes the copy cursor to the Pi as it reads the
buffer. The rest of the time the routine costs a program that polls the
keyboard a few microseconds a call. Like the VDU hook, BREAK undoes them
on a BBC B; a Master can keep them, and running helper 2 again then
leaves them as they are.

### Shadow screens (Master)

On a Master, helper 2 also follows the shadow screens: a shadow MODE
(`MODE 128+n`, or any MODE after `*SHADOW`), OSBYTE 112 and 113 choosing
which screen is drawn into and which is shown, and copies of the screen to
and from sideways RAM with `*SRWRITE`, `*SRREAD` and OSWORD &42 - so a
program that saves its screen, draws over it and puts it back (Domesday
does) shows the same on HDMI. MODEs 0-6 only; MODE 7 stays one screen.
`*SRWRITE` and `*SRREAD` are followed with a length
(`*SRWRITE FFFF3000 +500 0000`, as Domesday uses them) or an end address
(`*SRREAD 3000 3500 8000 4`), in full or abbreviated (`*SRW.`). An
abbreviation that two commands start (`*SRR.`: `*SRREAD` or `*SRROM`) is
one the Pi cannot follow: it forgets what it knew of sideways RAM.

For that it keeps a page of RAM for its hooks: it raises OSHWM by a page,
and BASIC's PAGE with it (`&E00` becomes `&F00`). With a second
processor BASIC's own PAGE does not move. So run it before loading
a program - with a BASIC program in memory it stops and says so. If you do
not want PAGE raised, use helper 24, today's redirector without shadow
screens; on a BBC B or B+ helper 2 is helper 24. As with the rest of the
redirector, BREAK undoes the hooks: run helper 2 again after one.

The Pi only sees what passes through the OS: a program that writes screen
memory directly, or copies into sideways RAM by paging it in itself, is not
followed.

You can see the same picture from another computer: with
[WiFi](wifi.md) running, the [web interface](web-interface.md) shows a
live snapshot at `http://Pi1MHz/framebuffer`.

## Mouse pointer

Pi1MHz can draw a mouse pointer into the HDMI picture - this is used
by VFS/Domesday software (`*MOUSE`, `*POINTER`), and your own programs
can drive it too, by writing `&FCAC-&FCAF`:

| Address | Contents |
|---|---|
| `&FCAC` | X position, low byte |
| `&FCAD` | X position, high byte |
| `&FCAE` | Y position, low byte |
| `&FCAF` | bits 0-3: Y position high bits; bits 4-7: pointer shape 0-3 (4 or more = pointer off) |

The pointer moves when `&FCAF` is written, so write it last. It is
drawn in MODE 0, 1 and 2 only. BREAK hides it, and it stays hidden
until a program sets a position again; the VFS ROM's `*POINTER 0`
hides it by writing shape 15.

Reading `&FCAC-&FCAF` gives a [USB mouse](usb-mouse.md)'s movement
instead - see that page for the layout.

## Video background

Pi1MHz emulates a LaserDisc player for the Domesday system: a 768x576
video plane behind the Beeb graphics, showing the Domesday LaserDisc
frames, driven by the same player commands ("F-codes") the VFS software
sends to a real Philips player.

If there is no video file the background is simply black, and none of
this affects anything else.

## Hardware video player

Pi1MHz contains a full-motion video
player that uses the Pi's **hardware H264 decoder**: video with sound,
plus LaserDisc-style random access - goto picture, freeze frame,
step forward/back, play, reverse - driven by the same F-codes the
Domesday VFS software sends. The ARM stays almost idle: the VideoCore
does all decoding and pixel moving, straight into the buffers the
display hardware is scanning out.

To use it you need three things:

1. **The full GPU firmware, and three config.txt settings.** The
   firmware folder ships `start.elf` and `fixup.dat` (the full GPU
   firmware; `start_cd.elf` is a cut-down build with no video codec
   support) - copy both to the card.  The shipped `config.txt` already
   selects them, with these lines:

   ```
   gpu_mem=64
   vd_use_vpu0=1
   vd_isp_disable=1
   ```

   (`gpu_mem=64` is what makes the firmware load `start.elf` rather than
   `start_cd.elf`; `gpu_mem=16` would pick the cut-down one.)

   `vd_use_vpu0=1` is **required**: Pi1MHz runs its 1MHz bus handler on
   VPU core 1, and without this key the firmware wants that core for
   decoding as well, so no frame is ever produced. With it set, video
   and the Beeb interface run together happily.

   `vd_isp_disable=1` is recommended rather than required - it makes the
   decoder convert its output format on the VPU instead of the ISP
   block, which is about 5% faster. The picture is effectively identical
   (1.3% of pixels differ by 1-4 levels out of 255, i.e. rounding in the
   colour conversion).

   The firmware must be recent enough to know `vd_use_vpu0` (2026
   releases are; a firmware from before the option silently decodes
   nothing - the decoder starts but the frame count on `/status` stays
   at 0).

2. **A `video.pvf` file** in the VFS jukebox directory -
   `/BeebVFS0/video.pvf` next to the volume's `scsi0.dat`. Made from
   any video with the offline tool:

   ```
   tools/make_pvf.py mydisc.mkv video.pvf
   tools/verify_pvf.py video.pvf
   ```

   For a LaserDisc capture decoded with ld-decode, use the `.pcm` file
   alongside the `.tbc` for the sound and deinterlace:

   ```
   tools/make_pvf.py disc.mkv video.pvf --audio-input disc.pcm \
       --vf "bwdif=mode=0:parity=0,scale=768:576"
   ```

   The tool re-encodes to 768x576 all-intra H264 (every frame
   individually seekable - that is what makes freeze frame and picture
   numbers work) and packs the audio ready-resampled for the Pi.
   A Domesday disc side comes to roughly 2 GB.

3. Nothing else - the player does nothing at boot; it opens the file
   the first time the Beeb asks it for a picture, and then follows the
   F-codes: `Fxxxxx R/N/Q/S/I`, `N`, `O`, `L`, `M`, `*`, `/`,
   `A0/A1`, `B0/B1`, `?F`, `+yy`/`-yy`, `X`, the VP415 speed set
   (`SxxxF`/`SxxxS` with `U`/`V`/`W`/`Z` slow and fast motion), and
   `D0`/`D1` for the player's own on-screen picture number. With the
   VFS ROM loaded that is `*FRAME`, `*PLAY`, `*STEP`, `*SLOW`, `*FCODE`
   and friends. Sound follows `Audio_out` in `Pi1MHz.cfg`: the Beeb
   (default) or `hdmi`.

4. **Chapters (optional): a `chapters.txt`** beside `video.pvf` lists
   the disc's chapters, one per line, in order:

   ```
   # British Garden Birds side 2
   05 00001
   06 18327
   07 28479
   08 42221
   ```

   The first number is the chapter as the disc numbers it (00-79), the
   second the picture it starts on - the number `Fxxxxx` takes, which is
   the video.pvf record + 1 (on a CLV side too). A chapter runs to the
   picture before the next one starts. `#` starts a comment. With it the
   player answers the chapter F-codes: `QxxR` (go to chapter xx and
   halt), `QxxN` (go and play), `?C` (which chapter is on screen),
   `C0`/`C1` (on-screen chapter number, which replaces the picture
   number), and `?P` reports that the disc has chapters. A line the
   player cannot read rejects the whole file, so a mistake shows up as
   "no chapters" rather than a goto to the wrong place. The play-a-list
   form `QxxyyzzS` is not supported.

Without the full firmware or without `video.pvf`, the video plane
simply stays off and the Beeb display is unaffected. A missing `vd_use_vpu0=1`
is the one setting that does *not* fall back: the decoder starts
normally but never produces a picture, so the screen stays black. If
that happens, check that line in `config.txt` first - `/status` will
show the H264 decoder running with 0 frames decoded.

### Performance

Measured on a Pi Zero W with a 768x576 all-intra test file, decoding
free-run with no display pacing and with the 1MHz bus handler running
as usual: **152 frames per second**. The player needs 25, so there is
about 6x headroom. If [WiFi](wifi.md) is enabled, the web interface's
`/status` page reports the decoder's frame count.

Developers: the full design - VCHIQ/MMAL protocol details, buffer
handling, the `.pvf` container - is in
[docs/dev/h264-hardware-decode.md](../dev/h264-hardware-decode.md).
