STATUS (2026-11-23, branch m5000-audio): BUILT and
measured on the 3B+ bench - see "As built" directly below, which supersedes
the plan underneath it.  The plan body is kept as the record of why; where it
and "As built" differ, "As built" is right.  MEASURED / INFERRED as labelled.
Not yet measured: a Zero W or Zero 2 W (CPU per block), a Pi 3A+ jack
(routing from its device tree only), the Master's speaker output (its UMC
input is dead), HDMI on a real TV.

# Music 5000 audio: as built (2026-11-23)

Bench: Pi 3B+ (1399 MHz), Master 128; UMC1820 in1/2 a real Music 5000 on the
same bus, in3/4 the Pi jack, in5 the Master's mono audio output; HDMI audio
via the USB capture's "Digital Audio Interface" at 48 kHz.

## Output path (src/rpi/audio.c)

| | |
|---|---|
| Synth render | from the active sink's DMA block interrupt only (IRQ_pending_1), after the vsync work, 16-frame blocks (`M5000_BLOCK_FRAMES`) |
| Latency | one to two blocks: 0.34-0.68 ms at 46875 Hz (was 10.3-13.9 ms, 224-frame blocks from the main loop) |
| Cost (3B+) | ~1000 cycles per block + ~1000 per frame (synth 533, filter + int16 139, PWM pack ~235 after the dual-MAC rewrite, measured before the sink EQ was added); ~3.5 % of the core with one synth playing (INFERRED from the per-frame figures) |
| Idle | parked: after a silent block, two blocks of exact mid-rail and the interrupt is off - no IRQs at all |
| PWM | PLLD/7, 4x oversampled, linear interpolation, 4-tap error-feedback shaper on SMLAD/SMUAD (see the measured outcome at the end) |
| Sink EQ | 7-tap linear-phase FIR at the producer's rate undoes the interpolation's droop for every PWM producer (tools/pwm_interp_eq.py): the jack with no filter is its own 25.8 kHz pole within 0.12 dB |
| Jack | Pi 3B, 3B+, 3A+ (GPIO40/41 ALT0) with `BeebAudio_Off=1`; the 3A+ from its device tree, untested |
| HDMI | 48 kHz, IEC958 block restarted after the DMA has looped silence; parked HDMI loops zero words |
| BBC reset | `audio_bbc_reset()` before JIM_ram is cleared: the IRQ-driven owner is dropped and both buffers flattened; the M5000's init claims again |

## Output filter (`M5000_Filter`, default `hardware`, `off` to disable)

The real unit's stage (schematic, measured within 0.6/1.1 dB of a real
unit) times its DAC's hold, made per output path so that filter x path =
the real unit (tools/make_m5000_filter.py, src/m5000_filter.h):

| Design | Path it allows for | MEASURED vs the real unit |
|---|---|---|
| 46875_jack | PWM (interpolation x sink EQ) x the jack's 25.8 kHz pole | 0.07 dB, 200 Hz-15 kHz |
| 46875_pin | PWM x the Master's bus-pin path: 2-pole 7.0 kHz Q 0.69 (its 95 Hz high-pass left alone) | 0.37 dB above 1 kHz, 0.7 at 200 Hz (the high-pass) |
| 48000 | HDMI, taken as flat | within ~0.2 dB after the capture's own roll-off |
| 46875_flat | none: recordings | recorded WAV within 1.0 dB (was +15.6 dB at 15 kHz with the pin's design) |

The old single design stacked on the Beeb's low-pass: 12.3 dB too dull at
15 kHz at the Master's mono output (MEASURED).  The Master's speaker path is
not measured.

## Gain

`M5000_Gain` default 5 on the jack and HDMI, 3 where the Beeb pin carries
L+R summed (285 Beebium tunes: loudest per-channel peak clip-safe to 5.7,
summed to 3.36, 99th percentile 3.9).  Autorange still halves on a clip.

## Disc access

ADFS takes each byte of a sector ~5 us after the last without checking REQ
(ADFS-multi-target: HD_DataTransfer256, L8BA2, BGET/BPUT), so nothing may come
between two bytes of a block.  The FIQ moves a block's bytes itself
(harddisc_emulator.c, hd_fiq_transfer): the data-register callbacks put the
next byte on the bus, or store the host's, and keep REQ up to the last.  No
IRQ handler, however long, can come between them, and the synth keeps
playing through disc access (underruns over 30 ADFS loads: 9, against 1051
with the earlier audio-IRQ hold).  MEASURED on the 3B+: ADFS loads with a
note playing; with a deliberate 50 us of IRQ work every vsync (the old path
hung, this did not); three 16 KB *SAVE/*LOAD checksums.  Host test
src/tests/hostadapter (with a control and mutation checks).  With the
adapter's own interrupt enabled a transfer keeps the main-loop byte loop;
no ADFS/VFS data phase runs that way (INFERRED from the ADFS source).

Known limit (pre-release review, INFERRED, not fixed in V1.42): a synth
parked in silence is woken from the main loop's M5000 poll, so a note that
starts from full silence while a long SCSI command holds the main loop is
late by the rest of that command (an ADFS 16 KB load is ~0.2 s).  Music
already playing is not affected - a playing synth is never parked.

---

# Music 5000 audio: IRQ-driven output, output filter, PWM clock

## What was measured

| | Real M5000 | Pi1MHz today |
|---|---|---|
| Latency after the Beeb's write | reference | 12.2 ms (10.3-13.9) jack, 224-frame blocks |
| 6 kHz / 18 kHz | -20.3 / -55.4 dB (= schematic) | flat (no filter) |
| THD, full-scale 1 kHz | 0.71 % | 0.56 % digital (/audio.wav), 4.9 % at the jack |
| Alias spurs 3.9/11.6/13.6/19.9 kHz | removed by its filter | -42 dBc |

Experiments (MEASURED): 64-frame blocks give 3.1 ms (2.3-4.2), 128 give
6.5 ms (5.0-7.9), but each `/status` page then costs one underrun (main-loop
stall > 2.7 ms) and 64 also underruns ~2/min idle.  PWM clock /8 and /16
take the jack's H2 from -27 to -41 and -46 dBc (control /2 reproduced -27).

---

## 1. IRQ-driven synth output

### Why

Latency is the ring lead plus two DMA blocks, all filled from the main
loop, so it has to be long enough to ride out the worst main-loop stall.
Rendering from the DMA's own completion interrupt makes the synth
independent of the main loop: the block size can then be chosen for
latency alone.

### Shape

- **Interrupt source.** Set `INTEN` in both control blocks of the active
  sink (PWM: DMA 5, HDMI: DMA 4) and enable their ARM IRQs (bank 1, IRQ 16+n).
  Each completed block raises one IRQ; the handler acks it (`CS = INT`).
- **Handler, `audio_irq_service()`**, called first in `IRQHandler_main`:
  if the owner is an IRQ producer (M5000; BeebSID in a second step), call
  its render hook for one block straight into the ring, then pack that
  block into the free DMA buffer (the existing `pack_frame` path).
  Output delay becomes 1-2 blocks: 64 frames = 1.4-2.7 ms (INFERRED),
  32 frames = 0.7-1.4 ms.
- **Producer API.** `audio_producer_t` gains `void (*render)(int16_t *dst,
  uint32_t frames)`.  A producer with `render` set is IRQ-driven: the main
  loop no longer synthesises for it (`music5000_emulate` keeps only the
  recording start/stop/flush work).  The video player keeps `render = NULL`
  and the main-loop pump exactly as today.
- **One owner of the pump at a time.** `audio_pump()` from the main loop
  (video player, the SCSI transfer loop) returns at once when the owner
  renders in IRQ.  `audio_claim`/`audio_release` and every sink restart
  (`dma_start`/`dma_stop`) run with IRQs masked, so ownership cannot change
  under a running handler.
- **Block size.** `M5000_BLOCK_FRAMES` 64 to start; optional cfg key
  `M5000_Block=` (32-224) for tuning on slower boards.

### Traps found while planning

- **The IRQ already runs long work.** `IRQHandler_main` drains the whole
  VDU queue (`fb_process_vdu_queue`), so a big PLOT can hold the audio IRQ
  off.  Audio is serviced first in the handler, and the VDU drain loop
  calls `audio_irq_service()` between commands (one register read when no
  block is due).  Measure the worst VDU command time before choosing 32.
- **NEON registers are not saved on IRQ entry.** `arm_irq_handler` saves
  d0-d7 + FPSCR; its comment says that is "the whole of what is at risk",
  which holds for VFP-D16 but not for kernel7, built with
  `-mfpu=neon-fp-armv8`: d16-d31 are also caller-saved, and GCC -O2
  auto-vectorises.  Fix the entry for that build (`vpush {d16-d31}` too,
  under the FPU's own `#if`) rather than compiling the synth with
  `-mgeneral-regs-only`.  This is a latent hazard today too (INFERRED from
  the AAPCS and the flags; not seen to fire).
- **Recording.** `store_samples` runs in the render (IRQ); the WAV flush
  stays in the main loop.  `Audio_Index` becomes the hand-over point
  (written by IRQ, read by main loop) with a barrier.
- **Chain-boot.** `audio_stop_dma` before the jump also masks the DMA IRQs.

### Cost

Total synthesis time is unchanged (moved, not added).  At 64 frames there are
732 IRQs/s.  Measure the render time per block on a Zero W (ARM1176, the
slowest board) with both synths running: it delays the other IRQ work
(vsync flip, USB device, UART) by that much.  The FIQ (1 MHz bus) still
pre-empts the IRQ, so bus timing is unaffected (check: the Bus diag `ovr`
counter stays 0 under load).

### Tests

1. Latency, the 20-gate method (Pi jack against the real M5000): before
   and after, control = the shipped build.
2. Underruns (`/status` Audio `ur`): 60 s idle, 15 `/status` requests, an
   ADFS copy, a WebDAV PUT, a Domesday video seek - each must leave `ur`
   unchanged.
3. Handover: M5000 -> video player -> M5000 (Domesday), BREAK, kernel.now.
4. Zero W: render time per block, and the same underrun set.

---

## 2. Output filter option (Pi1MHz.cfg)

### Key

```
# Music 5000 output filter (default: hardware)
#   hardware  the real M5000's output stage, from its schematic
#   off       unfiltered, as before
M5000_Filter=hardware
```

Which should be the default is the owner's choice.  `hardware` is what a
real M5000 sounds like, and it also removes the alias spurs.  `off` keeps
today's sound.

### Design (computed 2026-11-22, `scratchpad m5k/fdesign2.py` / `fdesign3.py`)

- **The analogue stage**, fitted to the schematic's nodal model within
  0.04 dB / 0.5 deg over 10 Hz-40 kHz:
  - two real poles at 3149 Hz and 7867 Hz (the 1k||22n DAC loads and the
    difference amp's 15k||3n3);
  - a Sallen-Key pair at f0 3225 Hz, Q 0.670.
- **Digital: matched-z poles + a 3-tap fitted numerator.** It matches the
  real unit's magnitude, including its DAC hold, within 0.01 dB to 10 kHz
  and 0.12 dB to 20 kHz, at both rates:
  - 46875 Hz (the jack; the PWM's own hold is taken out of the target);
  - 48000 Hz (HDMI, no hold).
- **Plain bilinear is not good enough:** it is 5 dB too dull at 10 kHz and
  26 dB at 18 kHz.
- **Coefficients:**

  | | b | a |
  |---|---|---|
  | 46875 | 0.0011522, 0.0117619, 0.0174973 | 1, -2.3930094, 2.1475510, -0.8439355, 0.1198161 |
  | 48000 | 0.0140924, 0.0118896, 0.0022582 | 1, -2.4215484, 2.1983086, -0.8743917, 0.1259251 |

  These are to be re-derived in the source by a small generator script
  kept in `tools/`, and split into two biquads for fixed point.
- **Implementation:**
  - two biquads per channel;
  - Q2.29 coefficients, int32 state, 64-bit accumulate;
  - integer only, so it is IRQ-safe on every board;
  - about 10 MACs per sample per channel, about 1 M MAC/s for stereo.
- **Placement:** in the M5000 producer, on the integer L/R mix, before
  `music5000_to_s16`. That way every sink, `/audio.wav` and autorange see
  the filtered signal (the filter's 2-4 % overshoot then counts toward
  clipping, as on the real unit).  The coefficient set follows
  `m5000_freq_mul` (128 -> 46875, 125 -> 48000).
- **/status:** the Audio row shows `filter hardware|off`.

### Open choices for the owner

- Default `hardware` or `off`.
- The M5000 recording (`*FX147,202,3`): record before the filter (the DAC
  data) or after (what you hear).  Recommendation: after, so the WAV
  sounds like the speaker.

### Tests

Re-run the 16-step sweep: Pi against real within 1 dB to 10 kHz on the jack
and on HDMI.  Then the alias spurs (expect < -80 dBc).  Then the CPU time per
block on the Zero W.

---

## 3. PWM clock divisor: downsides

`audio_range = 500 MHz / (2 * rate)` with PLLD / 2 = 250 MHz in balanced
mode.  Raising the divisor fixes the jack's H2 (MEASURED above), but:

1. **Fewer PWM levels.**
   - At 46875 Hz the range falls from 5333 (12.4 bits) to 889 at /12 (9.8 bits) or 666 at /16.
   - Error-feedback dither keeps the average right, but quantisation noise rises ~16 dB at /12 (INFERRED).
   - The measured noise did not move at /16, but only because the alias spurs (-37 dB) dominated. Once the filter removes them, this noise floor will show, so re-measure with the filter.
   - At the M5000's default gain (peak +-840 of +-32767) a full-scale note spans only +-11 PWM counts at /12 (+-68 at /2), and a quiet one less than 1.
   - So the gain staging must change with it: a higher default `M5000_Gain` with autorange watching the sum. That needs its own test.
2. **Sample-rate rounding.** `range` is an integer, and today's code
   truncates (`500000000 / (div * rate)`), so the rate moves:

   | Divisor | Range at 46875 | Rate error | Range at 48000 | Rate error |
   |---|---|---|---|---|
   | /2 (today) | 5333 | +62 ppm | 5208 | +64 ppm |
   | /12, truncated | 888 | +1000 ppm (1.7 cents sharp) | 868 | +64 ppm |
   | /12, rounded | 889 | -125 ppm | 868 | +64 ppm |
   | /16 | 666 (667 rounded: -500 ppm) | +1000 ppm | 651 | +64 ppm |

   /12 with round-to-nearest is the best of these (0.2 cents).  Truncation
   at any divisor above 2 makes the M5000 audibly sharp.
3. **The 1 MHz bus depends on the PWM clock.**
   - `audio-plan.md` records that FRED/JIM reads return &7F unless the PWM clock is running ("the bus handler's shared window evidently sits behind that clock").
   - Changing its frequency from 250 to ~42 MHz is untested for the bus. My /8 and /16 runs wrote JIM and played, but I did not test reads, ADFS or Domesday.
   - This is the main risk.
4. **The Beeb pin is untested.**
   - Most users hear the M5000 through the Beeb's own audio (AUDIO_PIN, mono L+R), not a 3B+ jack.
   - The same edge effect probably applies there too, which would also be an improvement, but that needs measuring through the Master's output (UMC in5/in6).
5. **Every board and every rate.**
   - The divisor change affects every PWM user: BeebSID, the video player, every Pi model.
   - `audio_range` also hard-codes PLLD = 500 MHz, which is not true on a Pi 4 (750 MHz) if that port goes ahead.
6. **The PWM's own spurs move lower** in balanced mode as the count falls. They stay above the audio band at these rates (INFERRED); check with the filter off.

Mitigation if any of 3-5 fails: keep /2 on the Beeb pin and use the larger
divisor only when the PWM drives the 3B/3B+ jack (BeebAudio_Off, two
channels).  The jack is where the distortion was measured.

Tests: H2/THD and noise floor at /2, /12 on the jack and the Beeb pin, with
the filter on; pitch at 46875 and 48000; bus: the A7 JIM test, FRED reads,
ADFS `*COPY`, a Domesday seek with sound; Zero W boot and audio.

---

## 4. Gain staging, with the divisor change (owner: yes, 2026-11-22)

The divisor change and the gain change go together: fewer PWM levels are
only acceptable if the signal uses more of them.

- **Today.** `M5000_Gain` defaults to 3 with autorange: one full-scale note
  peaks at +-840 of +-32767 (-32 dBFS, MEASURED).  That headroom is for 32
  channels at once, but autorange already halves the gain on a clip, so it
  is mostly unused.
- **Change.**
  - Raise the default gain so that a typical loud mix sits near -6 dBFS.
  - Keep autorange as the guard.  It watches the L+R sum only on the Beeb
    pin, where the mix is summed; HDMI and the jack watch each channel.
  - The starting value comes from measuring real tunes (the In Concert
    peaks quoted in `music5000_to_s16`), not from one test note.
  - The autorange ratchet (one-way, -6 dB per clip, for the session) stays
    as it is.
- **Expected quantisation SNR for a full note** (INFERRED; the real M5000
  is about 55 dB, MEASURED):

  | Path | Today (gain 3) | Gain raised ~20 dB |
  |---|---|---|
  | HDMI, 16-bit | ~66 dB | ~86 dB |
  | PWM /2 (+-68 counts today) | ~44 dB | ~64 dB |
  | PWM /12 | ~28 dB | ~48-50 dB |

- **Noise shaping.**
  - Both quantisers (`music5000_to_s16`, `pwm_pack`) already use
    first-order error feedback.
  - Stronger shaping at 46875 Hz has nowhere to put the noise but
    12-20 kHz, so do not add it yet.
  - If, after the filter and the gain change, the jack's noise floor is
    still worse than the real unit's, the option is to oversample the PWM
    2-4x (93.75/187.5 kHz) with second-order shaping.  That costs an
    upsampler, larger DMA buffers and CPU.
- **Tests** (filter on, jack and Beeb pin, /2 and /12):
  - a full-note level and THD+N against the real unit;
  - the amplitude steps &7F..&0F (the quiet end should stop being 3 LSB);
  - a loud multi-channel tune for autorange: count the clips, and listen for
    the step;
  - BeebSID and the video player, which share the PWM sink, at their own
    levels.

## Order

1. Fix the IRQ entry's NEON save (independent, small).
2. The filter (no timing risk; it removes the alias spurs that hide the
   noise floor).
3. IRQ-driven M5000 with 64-frame blocks.
4. Gain staging, then the PWM divisor (with rounding) after its bus tests.
   Re-measure the noise and decide on oversampling/shaping only then.

---

## Measured outcome: PWM divisor, oversampling, noise shaping (2026-11-23)

Pi 3B+ jack, 1 kHz M5000 tone at gain 10, `M5000_Filter=hardware`,
A-weighted THD+N for a loud / mid / quiet note (MEASURED; the real Music
5000 measures 0.56 / 1.43 / 58 %):

| PWM | THD+N loud / mid / quiet | Pitch at 46875 |
|---|---|---|
| /2, no OSR, first-order (shipped) | 3.74 / 3.91 / 11.4 % (gain 16; strong H2 on loud notes) | +62 ppm |
| /12, no OSR, first-order | 0.67 / 3.63 / 36.5 % | -125 ppm |
| **/7, 4x, fourth-order FIR shaper, linear interpolation** | **0.81 / 1.24 / 12.9 %** | -107 ppm MEASURED (range 381) |
| /8, 4x, same shaper | 0.72 / 1.19 / 12.7 % | +1000 ppm (range rounds badly) |

Losers (MEASURED, all worse than the chosen row): the second-order shaper
with zeros at ~8 kHz; 2x oversampling; TPDF dither and second-order
shaping at 1x; /4 and /6 at 4x (loud notes: the pin's edge non-linearity
grows with the PWM clock); a MASH-1 fractional divider for exact pitch
(about 6 dB more noise).  The 4x shaper beats the shipped quantiser at
every level, and the mid note is near the real unit's.

Chosen and now fixed in `src/rpi/audio.c` (no config keys): `PWM_CLK_DIV`
7, `PWM_OSR` 4 (each producer sample becomes 4 PWM words, stepped linearly
from the previous one), and the shaper
NTF = 1 - sum h_k z^-k with Q12 taps {11038, -10645, 3747, -86}, designed
by `tools/pwm_shaper_design.py` (weighted linear prediction against the
A-weighting, out-of-band weight lambda 1e-5; `--table` re-runs the
ideal-PWM simulation that ranked the candidates).

Costs: the PWM DMA buffers grow 4x - `.noinit` +48 KB (two 32 KB PWM
buffers instead of two 8 KB ones inside the control blocks); 4 shaper
steps per channel per frame in the pack pass.  Pitch at /7 x4
(computed): 46875 -125 ppm, 48000 +64, 44100 -188, 32000 +64 - all under
the 500 ppm audible-ish line.

Open: the default `M5000_Gain` (placeholder 30, `DEFAULT_GAIN`).  Not
covered by the figures above: the Beeb pin through the Master's own
output, the 1 MHz bus at the new PWM clock (71.4 MHz), and boards other
than the 3B+.
