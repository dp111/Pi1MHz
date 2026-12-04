// Music 5000 emulation for B-Em
// Copyright (C) 2016 Darren Izzard
//
// based on the Music 5000 code from Beech
//
// Beech - BBC Micro emulator
// Copyright (C) 2015 Darren Izzard
//
// This program is free software; you can redistribute it and / or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110 - 1301 USA.

// The code has been simplified to reduce the processor overheads of emulation

/*
Internal Waveform description
Use https://wavedrom.com/editor.html

{signal: [
  {name: 'clk',  wave: 'hlhlhlhlhlhlhlhlhlhlhlhlhlhlhlhlhlhlhlhlhlh.........................................'},
  {name: 'addr0',wave: 'l.h.l.h.l.h.l.h.l.h.l.h.l.h.l.h.l.h.l.h.l.h.'},
  {name: 'addr1',wave: 'l...h...l...h...l...h...l...h...l...h...l...h'},
  {name: 'addr2',wave: 'l.......h.......l.......h.......l.......h.......'},
  {name: 'pa1'  ,wave: 'h.l...h...l...h...l...h...l...h...l...h...l...h'},
  {name: 'pa2'  ,wave: 'h.l.......h.......l.......h.......l.......h.......'},
  {name: 'nS0'  ,wave: 'l.h.............l.h............................'},
  {name: 'nS1'  ,wave: 'h.l.h............................................'},
  {name: 'nS4'  ,wave: 'h.......l.h............................................'},
  {name: 'nS6'  ,wave: 'h...........l.h............................................'},
  {name: 'nS7'  ,wave: 'h.............l.h............................................'},
  {name: 'ram addr', wave: 'x.3.4.3.4.3.4.3.4.3.', data: ['Freqlo', 'x4', 'Freqmid', 'waveform','FreqHigh','Amplitude','wavedata','Control']},
  {name: 'adder A', wave: 'x...3.4.3.4.3.4.3.4.3.', data: ['Freqlo', 'x4', 'Freqmid', 'waveform','FreqHigh','Amplitude','wavedata','Control']},

  {name: 'CY4'  ,wave: 'l.......................................................'},
  {name: 'CY4d' ,wave: 'l.......................................................'},
  {name: 'C4D'  ,wave: 'l.......................................................'},
  {name: 'nSx'  ,        wave: 'h..........................................................'},
  {name: 'phase noe'    ,wave: 'h.l.h.l.h.l.h.l.h.l.h.l.h.l.h.l.h.l.h.'},
  {name: 'phase ICB4b 4',wave: 'h...l.h.l.h.l.h.....l.h.l.h.l.h.l.h.'},
  {name: 'phase nWE ',   wave: '.h...lh..lh..lh......lh.l.h.l.h.l.h.l.h.'},
  {name: 'phase addr',   wave: 'h.3...4...3...4...3...4.3.4.3.', data: ['0', '1', '2', '3','0','Amplitude','x3','Control']},
  {name: 'phase IC22mm',  wave: '.x...3x..3x..3xx..3...4.3.4.3.', data: ['sphl', 'sphm', 'sphh', 'amp','0','Amplitude','x3','Control']},
  {name: 'phase ramop',  wave: 'x.3.x.3.x.3.x.3.x.3...4.3.4.3.', data: ['phlo', 'phmid', 'phhigh', 'amp','0','Amplitude','x3','Control']},

  {name: 'adder B', wave: 'x.0.3.0.3.0.3.0.3.0..3...4.3.4.3.', data: ['phlo', 'phmid', 'phhigh', 'amp','0','Amplitude','x3','Control']},

  {name: 'sum bus', wave: 'x.0.3.0.3.0.3.0.3.0..3...4.3.4.3.', data: ['sphlo', 'sphmid', 'sphhigh', 'saudio','0','Amplitude','x3','Control']},


  {name: 'CY4'  ,    wave: 'l............h.......................................................'},
  {name: 'CY4d' ,    wave: 'l.............h.......................................................'},
  {name: 'C4D'  ,    wave: 'l..............h.......................................................'},
  {name: 'nSx'  ,    wave: 'h.............l.h............................................'},
  {name: 'phase noe',wave: 'h.l.h.l.h.l.h.....l.h.l.h.l.h.l.h.l.h.l.h.'},
  {name: 'phase ICB4b 4',wave: 'h...l.h.l.h.l...h...l.h.l.h.l.h.l.h.l.h.'},
  {name: 'phase nWE ', wave: '.h...lh..lh..lhlh....l.h.l.h.l.h.l.h.l.h.'},
  {name: 'phase addr', wave: 'h.3...4...3...4...3...4.3.4.3.', data: ['0', '1', '2', '3','0','Amplitude','x3','Control']},
  {name: 'phase IC22mm', wave: '.x...3x..3x..3x3x..3...4.3.4.3.', data: ['sphl', 'sphm', 'sphh', 'amp','0','Amplitude','x3','Control']},
  {name: 'phase ramop', wave: 'x.3.x.3.x.3.x.x...3...4.3.4.3.', data: ['phlo', 'phmid', 'phhigh', 'sum','0','Amplitude','x3','Control']},

  {name: 'adder B', wave: 'x.0.3.0.3.0.3.0.3.0..3...4.3.4.3.', data: ['phlo', 'phmid', 'phhigh', 'amp','0','Amplitude','x3','Control']},

  {name: 'sum bus', wave: 'x.0.3.0.3.0.3.0.3.0..3...4.3.4.3.', data: ['sphlo', 'sphmid', 'sphhigh', 'saudio','0','Amplitude','x3','Control']},

]}
*/

#include <inttypes.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include "Pi1MHz.h"
#include "rpi/audio.h"
#include "rpi/asm-helpers.h"
#include "rpi/gpio.h"
#include "rpi/info.h"
#include "config.h"
#include "BeebSCSI/filesystem.h"
#include "fsroute.h"			/* the WAV on the card, the USB drive or the share */
#include "M5000_emulator.h"
#include "m5000_filter.h"
#include "rpi/byteorder.h"
#include "BeebSCSI/fatfs/ff.h"

//NB ample software access the waveform ram with bit 7 and 8 equal
//Pi1MHz has the complete ram where as B-em masks bit 8 when the ram is written
//(the hardware ignores JIM bit 8 / page bit 0, so aliased addresses AMPLE
//never uses land elsewhere here).  Waveform 14 reads the normal register
//bank at 0xE00 exactly as the hardware does; waveform 15 maps to 0xF80,
//where the hardware would return the alternate bank (0xE80 in this layout).
#define I_WAVEFORM(n,a) (((unsigned int)((n)<<8)| ((unsigned int)(((n)<<7)&128)|((unsigned int)a))))
#define I_WFTOP (0x0E00)

#define I_FREQlo(c)  (*((c)+0x00))
#define I_FREQmid(c) (*((c)+0x10))
#define I_FREQhi(c)  (*((c)+0x20))
#define I_WAVESEL(c) (*((c)+0x50))
#define I_AMP(c)     (*((c)+0x60))
#define I_CTL(c)     (*((c)+0x70))
#define FREQ(c)      (I_FREQlo(c)|(I_FREQmid(c)<<8)|(I_FREQhi(c)<<16))
#define PHASESET(c)   (!!(I_FREQlo(c)&1))
#define AMP(c)       (I_AMP(c))
#define WAVESEL(c)   (I_WAVESEL(c)>>4)
#define CTL(c)       (I_CTL(c))
#define MODULATE(c)  (!!(CTL(c)&0x20))
#define INVERT(c)    (!!(CTL(c)&0x10))
#define PAN(c)       (CTL(c)&0xf)

/* M5000_Gain when the config does not set it: the loudest real tunes'
   peak, kept just below full scale.  Measured on 256 AMPLE tunes
   (Amplinex 1-16, Ample Bytes Back/Cosmix) in the Beebium emulator's
   Music 5000 model and scaled to this emulator by a reference tone
   (MEASURED 2026-11-23): the loudest, ANDANTE, peaks at about -1 dBFS at
   gain 5 (it would clip above 5.7); the median tune at about -10 dBFS.
   Autorange still halves it on a clip.  Up from 3, which left a full note
   at -32 dBFS: the PWM now has fewer levels (rpi/audio.c: PLLD/7, 4x
   oversampled, 381 at 46875 Hz instead of 5333), and its noise shaping
   makes up the rest.  This also sets the level of /audio.wav and M5000
   recordings, which use the same gain.
   The Beeb pin is mono and carries L+R summed, which peaks higher than
   either channel: over the same tunes the loudest sum (ANDANTE again)
   clips above gain 3.36 and the 99th percentile above 3.9, so where the
   pin sums the default is 3 (m5000_pin_sums). */
#define DEFAULT_GAIN 5
#define DEFAULT_GAIN_PIN 3
#define M5000_SAMPLE_RATE 46875   /* 6 MHz master clock / 128 */

// These variables can be setup form the Pi1MHz.cfg file.

static int gain;
static uint8_t autorange;

static int32_t M5000_left_error;
static int32_t M5000_right_error;

static uint8_t fx_pointer;

static size_t ram_max;

#define M5000_REC_BASE 0x100000u
#define M5000_REC_END ( DISC_RAM_SIZE)

static const unsigned char wavfmt[] = {
   'R','I','F','F',
   0x00, 0x00, 0x00, 0x00,
   0x57, 0x41, 0x56, 0x45, // "WAVE"
   0x66, 0x6D, 0x74, 0x20, // "fmt "
   0x10, 0x00, 0x00, 0x00, // format chunk size
   0x01, 0x00,             // format 1=PCM
   0x02, 0x00,             // channels 2=stereo
   0x1B, 0xB7, 0x00, 0x00, // sample rate (overwritten with the running rate at stop)
   0x6C, 0xDC, 0x02, 0x00, // byte rate   (likewise)
   0x04, 0x00,             // block align.
   0x10, 0x00,             // bits per sample.
   0x64, 0x61, 0x74, 0x61, // "DATA".
   0x00, 0x00, 0x00, 0x00, // length filled in later
   0x00, 0x00, 0x00, 0x00  // dummy sample
};


struct synth {
    uint32_t phaseRAM[16];
    int sleft, sright;
    uint8_t amplitude[16];
    uint8_t * ram;
    /* The hardware processes the channels in the order 0,8,1,9,..,7,15 and a
       channel's modulate output selects the register bank of the channel two
       slots later: n -> n+1 within each half, channel 7 -> channel 0 and
       channel 15 -> channel 8 on the next sample.  Two rings of eight. */
    uint8_t modulate;      /* channel 7's output: channel 0's bank next sample */
    uint8_t modulate_hi;   /* channel 15's output: channel 8's bank next sample */
};

static const uint8_t PanArray[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 6, 6, 6, 5, 4, 3, 2, 1 };

NOINIT_SECTION static struct synth m5000, m3000;

NOINIT_SECTION static int antilogtable[128];

static void synth_reset(struct synth *s, uint8_t * ptr)
{
   s->ram = ptr;
   s->modulate = 0;
   s->modulate_hi = 0;
   /* Real hardware reset writes zeros through the free-running sequencer:
      the normal register bank except the never-addressed +&30 row (112 of
      these 128 bytes), plus random waveform bytes picked by the phase.
      The alternate bank survives, and the amplitude store (phase RAM byte
      3) stays random until a channel's first wrap - cleared here. */
   memset(&s->ram[I_WFTOP], 0, 128);
   memset(&s->amplitude[0], 0, 16);
}

/* Mix domain -> int16, 16.16 fixed point. The old PWM path clipped the
   mix at +/-(512*range) around mid-rail (full span 1024*range), so that
   AMPLITUDE maps to int16 full scale with
   K = 32768 * 65536 / (512 * range) = 2^22 / range,
   with range the 5333 the PWM had at 46875 Hz with its clock at PLLD/2
   (M5000_S16_REF_RANGE).  That is now a fixed reference, NOT the live PWM
   range: the PWM sink (rpi/audio.c, pwm_emit_*) maps int16 onto whatever
   range the PWM has, so the PWM divisor changes the jack's resolution,
   not this level, and HDMI sees the same level as the pin.  The level is M5000_Gain's alone.
   (2^21 - "full scale was 1024*range" - halved the output by confusing
   the span with the amplitude.) */
#define M5000_S16_REF_RANGE (250000000 / M5000_SAMPLE_RATE)   /* 5333 */
static int32_t M5000_s16_scale;

/* .rate is set at init: the hardware's own 46875 Hz normally, or 48000
   when the sound goes to HDMI - HDMI sinks assume a standard rate and
   play 46875 a quartertone (2.4%) sharp. 46875/48000 = 125/128 exactly,
   so pitch is preserved by scaling every channel's phase increment by
   125/128 (m5000_freq_mul below); the error is under 1 LSB of the
   24-bit accumulator, well below a cent. */
static bool m5000_render(void);

/* Frames per DMA block, and so the latency: the synth renders each block
   from the sink's interrupt as the DMA starts on the other one, so a
   register write reaches the output one to two blocks later
   (16 frames: 0.34-0.68 ms at 46875 Hz).  Each block costs ~1000 cycles
   over its frames' own (MEASURED on a 3B+, 0bf73be9), so 16 rather than
   64 costs ~0.2% of the CPU.  The DMA's runway is one block, 341 us: an
   IRQ-masked stretch longer than that underruns. */
#define M5000_BLOCK_FRAMES 16u

static audio_producer_t m5000_producer = {
   .rate = M5000_SAMPLE_RATE,
   /* One DMA block of lead: enough that a block is always ready when the
      DMA frees one, no more - every extra frame here is delay between a
      register write and the speaker. */
   .latency_frames = M5000_BLOCK_FRAMES,
   .dma_frames = M5000_BLOCK_FRAMES,
   .render = m5000_render,
   .name = "Music 5000",
};

/* Phase increments are (FREQ * mul) >> 7: 128 = native rate (exact
   no-op), 125 = running the synth at 48000. */
static uint32_t m5000_freq_mul = 128;
/* True when the output path sums L+R onto the Beeb pin (autorange must
   then watch the sum); HDMI and the hi-Z jack keep the channels apart. */
static bool m5000_pin_sums;

// in Pi1MHz.cfg M5000_Gain=16 set the default audio gain
// if gain has >1000 then gain = gain - 1000 and auto ranging
// is OFF

static void M5000_gain(void) {
   /* 0-2000: a gain, plus 1000 for autoranging off.  Anything else, a
      negative value included, is the default (it clamps to 256 below). */
   gain = (int)config_get_uint("M5000_Gain", 2000u,
                               m5000_pin_sums ? DEFAULT_GAIN_PIN : DEFAULT_GAIN);

   if ( gain >1000 )
   {
      autorange = 0;
      gain = gain - 1000;
   }
   else
      autorange = 1;

   /* Bound the multiplier: v*gain is computed in 32 bits before widening,
      and the mix reaches ~2^22, so anything above this wraps into
      opposite-sign full-scale clicks. Far beyond any musical setting. */
   if (gain > 256)
      gain = 256;
   if (gain < 0)
      gain = 0;       /* a negative M5000_Gain= would wrap in the mixer */
}

/* How often the at-rest test below is repeated inside one block: 128
   frames is under 3 ms at either sample rate, so a note that starts
   while the synth is being skipped is never audibly late, and the test
   costs ~1 byte read per frame against the 16 channel updates it drops. */
#define M5000_REST_RECHECK 128u

/* False when the synth is at rest: every channel silent (latched
   amplitude zero) and stopped (frequency zero, so the phase accumulator
   cannot move and no carry can latch a new amplitude), with modulation
   off in both the register bank and the carried state.  update_channels()
   is then a no-op returning zero however many samples are asked for, and
   only a Beeb register write can change that - so the whole block's worth
   of channel updates can be skipped.  This is the resting state: the
   Music 5000 costs nothing until something plays through it. */
/* True when nothing can sound until the Beeb writes an amplitude: every
   channel's latched amplitude and amplitude register are zero and no
   modulation is on.  (synth_running() is the stricter "frozen" test; a
   tune usually ends with frequencies still set, which this ignores.) */
static bool synth_silent(const struct synth *s)
{
   if (s->modulate | s->modulate_hi)
      return false;
   const uint8_t *c = s->ram + I_WFTOP;
   for (int i = 0; i < 16; i++, c++)
      if (s->amplitude[i] | AMP(c) | (CTL(c) & 0x20))
         return false;
   return true;
}

static bool synth_running(const struct synth *s)
{
   if (s->modulate | s->modulate_hi)   /* stale bank select - take the slow path */
      return true;

   const uint8_t *c = s->ram + I_WFTOP;
   for (int i = 0; i < 16; i++, c++)
      if (s->amplitude[i] | I_FREQlo(c) | I_FREQmid(c) | I_FREQhi(c) |
          (CTL(c) & 0x20))
         return true;

   return false;
}

static void update_channels(struct synth *s)
{
    int sleft = 0;
    int sright = 0;
    uint8_t modulate = s->modulate;

    for (int i = 0; i < 16; i++) {
      int c4d; // c4d is used for "Synchronization" e.g. the "Wha" instrument
      if (i == 8) {               /* channel 7 feeds channel 0, channel 15 feeds channel 8 */
         s->modulate = modulate;
         modulate = s->modulate_hi;
      }
      const uint8_t * c = s->ram + I_WFTOP + modulate + i;
      if  (!PHASESET(c))
         {
            uint32_t sum = (((uint32_t)FREQ(c) * m5000_freq_mul) >> 7) + s->phaseRAM[i];
            s->phaseRAM[i] = sum & 0xffffff;
            c4d = sum & ( 1 << 24 );
            // only if there is a carry ( waveform crossing ) do we update the amplitude
            if (c4d)
               s->amplitude[i] = AMP(c);
         }
         else
         {
            s->phaseRAM[i] = (uint32_t)FREQ(c);   /* a phase load is a position, not a rate: no 125/128 */
            c4d = 0;
         }

      /* A channel at amplitude zero cannot contribute: the log-domain
         add below leaves the sign bit unchanged, so the accumulate is
         never reached.  The only other thing the rest of the body
         produces is `modulate`, which is zero anyway when MODULATE is
         clear, so everything after the phase update can be skipped.
         Released voices sit here, and so do all 32 channels whenever no
         Beeb software is driving the synth. */
      if (s->amplitude[i] == 0 && !MODULATE(c)) {
         modulate = 0;
         continue;
      }

      int sample = s->ram[ I_WAVEFORM( WAVESEL(c) , ( s->phaseRAM[i] >> 17) ) ];
      int sign = sample & 0x80;

      // The amplitude operates in the log domain
      // - sam holds the wave table output which is 1 bit sign and 7 bit magnitude
      // - amp holds the amplitude which is 1 bit sign and 8 bit magnitude (0x00 being quite, 0x7f being loud)
      // The real hardware combines these in a single 8 bit adder, as we do here
      //
      // Consider a positive wav value (sign bit = 1)
      //       wav: (0x80 -> 0xFF) + amp: (0x00 -> 0x7F) => (0x80 -> 0x7E)
      // values in the range 0x80...0xff are very small are clamped to zero
      //
      // Consider a negative wav vale (sign bit = 0)
      //       wav: (0x00 -> 0x7F) + amp: (0x00 -> 0x7F) => (0x00 -> 0xFE)
      // values in the range 0x00...0x7f are very small are clamped to zero
      //
      // In both cases:
      // - zero clamping happens when the sign bit stays the same
      // - the 7-bit result is in bits 0..6
      //
      // Note:
      // - this only works if the amp < 0x80
      // - amp >= 0x80 causes clamping at the high points of the waveform
      // - this behavior matches the FPGA implementation, and we think the original hardware

      sample += s->amplitude[i];
      modulate = ( MODULATE(c) && (!!(sign) || !!(c4d))) ? 128u : 0u ;

      if ((sign ^ sample) & 0x80) {
         uint8_t pan = PanArray[PAN(c)];
         // sign bits being different is the normal case
         sample &= 0x7f;

         //sam is now an 7-bit log value
         sample =  antilogtable[sample];

         if (INVERT(c)) {
            sign ^= 0x80;
         }

         if (sign) {
            // sign being zero is negative
            sample =-sample;
         }
         // sample is now a 14-bit linear sample
         // Apply panning. Divide by 6 taken out of the loop as a common subexpression
         sleft  += sample * pan;
         sright += sample * (6 - pan);
      }

    }
    s->sleft  = sleft;
    s->sright = sright;
    s->modulate_hi = modulate;
}

/* One channel of the mix to int16 with error-feedback dither. The sum for
   the Beeb's mono pin, and the stereo split for a Pi 3B+ jack, are the
   audio core's job now (rpi/audio.c): the synth always emits L and R. */
static inline int16_t music5000_to_s16(int v, int32_t *err, int *clip)
{
   // the range of sleft/right is (-8031..8031) i.e. 14 bits
   // so summing 16 channels gives an 18 bit output
   // now times 6 as pan division has been taken out of loop
   // so 21bits
   //
   // Worst case we should divide by 256 to get 20bits down to 12.x bits.
   // But this does loose dynamic range.
   //
   // Even loud tracks like In Concert by Pilgrim Beat rarely use
   // the full 18 bits:
   //
   //   L:-25086..26572 (rms  3626) R:-23347..21677 (rms  3529)
   //   L:-25795..31677 (rms  3854) R:-22592..21373 (rms  3667)
   //   L:-20894..20989 (rms  1788) R:-22221..17949 (rms  1367)
   //
   // So lets try a crude adaptive clipping system, and see what feedback we get!
   // 64-bit: the 21-bit mix times gain times the 9-bit scale can pass
   // 2^31 on a loud clip, and it is those samples that must saturate,
   // not wrap. One SMULL on ARM.
   int64_t acc = (int64_t)(v * gain) * M5000_s16_scale + *err;
   int32_t out = (int32_t)(acc >> 16);
   *err = (int32_t)(acc - ((int64_t)out << 16));
   if (out < -32768) { out = -32768; *err = 0; *clip = 1; }
   if (out >  32767) { out =  32767; *err = 0; *clip = 1; }
   return (int16_t)out;
}

/* M5000_Filter (on unless =off): the real unit's analogue output stage, as two
   biquads per channel (m5000_filter.h, generated from its schematic and the
   measured output paths by tools/make_m5000_filter.py), on the mix before
   the gain.  NULL = off. */
static const m5000_biquad_t *m5000_filter;
static int32_t m5000_filter_state[2][2][4];   /* [L/R][biquad]: x1 x2 y1 y2 */

static inline int32_t m5000_biquad(const m5000_biquad_t *q, int32_t *st, int32_t x)
{
   int64_t acc = (int64_t)q->b[0] * x + (int64_t)q->b[1] * st[0] + (int64_t)q->b[2] * st[1]
               - (int64_t)q->a[0] * st[2] - (int64_t)q->a[1] * st[3];
   int32_t y = (int32_t)((acc + (1 << (M5000_FILTER_Q - 1))) >> M5000_FILTER_Q);
   st[1] = st[0];
   st[0] = x;
   st[3] = st[2];
   st[2] = y;
   return y;
}

static inline int m5000_filter_run(const m5000_biquad_t *q, int v, int32_t st[2][4])
{
   v = m5000_biquad(&q[0], st[0], v);
   return m5000_biquad(&q[1], st[1], v);
}

/* Recordings get the real unit's sound itself, not the output path's
   correction (a WAV is played on someone else's DAC): their own filter
   and state while the output's is a corrected one - at 46875 Hz.  At
   48000 (HDMI) the output filter has no correction and is shared. */
static const m5000_biquad_t *m5000_rec_filter;
static int32_t m5000_rec_filter_state[2][2][4];

static volatile bool m5000_clipped;   /* autorange halved the gain (IRQ -> main loop) */

/* sl/sr: the mix, after the output filter when there is one */
static void music5000_store_sample(int sl, int sr, int16_t *out)
{
   int clip = 0;

   out[0] = music5000_to_s16(sl, &M5000_left_error,  &clip);
   out[1] = music5000_to_s16(sr, &M5000_right_error, &clip);

   /* The Beeb pin carries L+R summed (saturated silently by the sink),
      so the pin clips before either channel does on correlated content:
      autorange must watch the sum - but ONLY where summing happens.
      HDMI and the hi-Z stereo jack carry the channels separately, and
      autorange is a one-way ratchet: a false trigger costs 6 dB for the
      session. */
   if (m5000_pin_sums) {
      int32_t sum = (int32_t)out[0] + out[1];
      if (sum > 32767 || sum < -32768)
         clip = 1;
   }

   if (clip && autorange) {
      M5000_left_error = 0 ;
      M5000_right_error = 0 ;
      if (gain > 1) gain /= 2;
      m5000_clipped = true;         /* reported from the main loop: this runs in IRQ */
   }
}

/* The render runs in IRQ context and appends to the capture through
   these; the main loop starts and stops it (IRQs masked) and flushes. */
static volatile bool record = false;
static bool rec_started;
static volatile uint32_t Audio_Index;
static volatile bool rec_full;        /* the IRQ ran out of JIM RAM: main loop stops */

static void music5000_rec_start(void)
{
    Audio_Index = M5000_REC_BASE + sizeof(wavfmt);
    rec_started = false;
    if (Pi1MHz->JIM_ram_size <= ( M5000_REC_END/(JIM_RAM_STEP)))
      return;
    ram_max = (size_t)Pi1MHz->JIM_ram_size * JIM_RAM_STEP - M5000_REC_END ;
    rec_full = false;
    memset(m5000_rec_filter_state, 0, sizeof m5000_rec_filter_state);
    record = true;                 /* last: the IRQ render starts appending */
}

/* Stopping a recording flushes the JIM capture to a WAV on the card.  That
   used to be one f_open loop and one f_write from this poll callback: five
   minutes of music is ~56 MB, a full buffer ~384 MB, and at the card's bulk
   rate a long session blocked the cooperative loop for tens of seconds -
   past the watchdog - with the Beeb unable to reach the disc meanwhile.
   The flush is now a small state machine driven one step per poll: a few
   name probes per pass while picking the file, then one slice per pass.
   A new recording cannot start until the flush has released the buffer.
   A remount of the volume part-way closes the file and the flush picks it
   up again from REC_FLUSH_REOPEN - see M5000_remount. */
static FIL music5000_rec_fp;
static enum { REC_FLUSH_IDLE, REC_FLUSH_OPEN, REC_FLUSH_WRITE, REC_FLUSH_REOPEN } rec_flush = REC_FLUSH_IDLE;
static uint32_t rec_flush_pos;
static uint32_t rec_flush_end;
static uint32_t rec_flush_name;     /* next Musics%03d to try - kept across recordings */
static uint32_t rec_flush_probes;   /* names tried for this flush */
static char     rec_flush_path[24 + FILESYSTEM_FOLDER_MAX];
                                    /* "Musics%03d.wav" being written, relative, with the
                                       storage's volume ("1:" the drive, "2:" the share)
                                       and the beeb_folder ("/Games/Musics000.wav") */
static uint32_t rec_flush_inits;    /* Pi1MHz_break.inits when this emulator last initialised */
#define M5000_REC_FLUSH_SLICE  (64u * 1024u)   /* ~4 ms of card time per poll pass */
#define M5000_REC_FLUSH_PROBES 8u              /* Musics%03d.wav names tried per pass */

static void music5000_rec_stop(void)
{
   /* The render appends in IRQ context: stop it first, then the size */
   unsigned int cpsr = _disable_irq_cspr();
   record = false;
   _set_interrupts(cpsr);

   if (config_beeb_write_protected()) {     // write-protect: don't record to the SD card
      fx_register[fx_pointer] = 0;
      return;
   }

   memcpy(&Pi1MHz->JIM_ram[M5000_REC_BASE], wavfmt, sizeof(wavfmt));
   /* The template carries the hardware's 46875 Hz; with Audio_out=hdmi the
      synth runs at 48000 and the samples were captured at that rate, so a
      header left at 46875 played the recording 2.4% slow and flat. */
   put_le32(&Pi1MHz->JIM_ram[M5000_REC_BASE+24], m5000_producer.rate);
   put_le32(&Pi1MHz->JIM_ram[M5000_REC_BASE+28], m5000_producer.rate * 4u);   /* byte rate: stereo s16 */

   uint32_t size = Audio_Index - M5000_REC_BASE;
   put_le32(&Pi1MHz->JIM_ram[M5000_REC_BASE+4], size - 8u);
   put_le32(&Pi1MHz->JIM_ram[M5000_REC_BASE+40], size - 44u);

   rec_flush_pos = M5000_REC_BASE;
   rec_flush_end = Audio_Index;
   rec_flush_probes = 0;
   rec_flush = REC_FLUSH_OPEN;

   record = false;
   fx_register[fx_pointer] = 0;
}

static void music5000_rec_flush(void)
{
   switch (rec_flush) {
   case REC_FLUSH_IDLE:
      break;

   case REC_FLUSH_OPEN:
      /* Every FA_CREATE_NEW probe of a name that exists is a root-directory
         scan, so the name counter carries over from one recording to the
         next (wrapping at 1000) instead of re-probing every earlier file. */
      for (uint32_t n = 0; n < M5000_REC_FLUSH_PROBES; n++) {
         char name[16], fn[sizeof rec_flush_path];
         if (rec_flush_name >= 1000u)
            rec_flush_name = 0;
         sprintf(name, "Musics%.3lu.wav", (unsigned long)rec_flush_name++);
         rec_flush_probes++;
         fn[0] = '\0';
         /* the card, the drive or the share, in the beeb_folder */
         FRESULT result = filesystemStoragePath(name, fn, sizeof fn)
                        ? fsr_open(&music5000_rec_fp, fn, FA_CREATE_NEW | FA_WRITE) : FR_INVALID_NAME;
         LOG_DEBUG("Music5000 Filename : %s\n", fn);
         if (result == FR_OK) {
            strcpy(rec_flush_path, fn);        /* what beeb_path_busy() must refuse */
            rec_flush = REC_FLUSH_WRITE;
            break;
         }
         // Only a name clash is worth another probe; a missing card or a
         // full directory will not change between names.
         if (result != FR_EXIST || rec_flush_probes >= 1000u) {
            LOG_DEBUG("Music5000 recording stopped as we could not create a file\n");
            rec_flush = REC_FLUSH_IDLE;
            break;
         }
      }
      break;

   case REC_FLUSH_WRITE: {
      uint32_t n = rec_flush_end - rec_flush_pos;
      if (n > M5000_REC_FLUSH_SLICE)
         n = M5000_REC_FLUSH_SLICE;
      UINT written = 0;
      FRESULT result = fsr_write(&music5000_rec_fp, &Pi1MHz->JIM_ram[rec_flush_pos], n, &written);
      rec_flush_pos += written;
      if (result != FR_OK || written != n || rec_flush_pos >= rec_flush_end) {
         fsr_close(&music5000_rec_fp);
         rec_flush = REC_FLUSH_IDLE;
      }
      break;
   }

   case REC_FLUSH_REOPEN: {
      /* Carry on where M5000_remount closed it - but only onto a card this
         layer has mounted: after the Beeb's own "f unmount" an f_open here
         would mount it again behind filesystem.c's back.  A reset or a
         jukebox mounts before this pass, so those resume; anything else
         leaves the WAV closed at the length written.  And only if the file
         is still the one written - its length, and the header the capture
         starts with: the card may have been swapped meanwhile, and
         appending to some other file would be worse than a short
         recording.  The seek to the end walks the cluster chain, so this
         one pass costs more the further the flush had got. */
      uint8_t hdr[sizeof(wavfmt)];
      uint32_t done = rec_flush_pos - M5000_REC_BASE;
      UINT n = (done < sizeof(hdr)) ? (UINT)done : (UINT)sizeof(hdr);
      UINT got = 0;
      FRESULT result = FR_NOT_READY;
      if (filesystemMounted())
         result = fsr_open(&music5000_rec_fp, rec_flush_path, FA_OPEN_EXISTING | FA_READ | FA_WRITE);
      if (result != FR_OK) {
         LOG_DEBUG("Music5000 recording cut short: %s could not be reopened\n", rec_flush_path);
         rec_flush = REC_FLUSH_IDLE;
         break;
      }
      if (f_size(&music5000_rec_fp) != done ||
          fsr_read(&music5000_rec_fp, hdr, n, &got) != FR_OK || got != n ||
          memcmp(hdr, &Pi1MHz->JIM_ram[M5000_REC_BASE], n) != 0 ||
          fsr_lseek(&music5000_rec_fp, done) != FR_OK) {
         LOG_DEBUG("Music5000 recording cut short: %s is not the file being written\n", rec_flush_path);
         fsr_close(&music5000_rec_fp);
         rec_flush = REC_FLUSH_IDLE;
         break;
      }
      rec_flush = REC_FLUSH_WRITE;
      break;
   }
   }
}

/* init_emulator bumps Pi1MHz_break.inits before it re-runs the inits, so a
   recording or flush this emulator's init has not run since is never
   polled again: a BBC reset with M5000 disabled by an edited config,
   BeebSID taking the audio path, or no JIM RAM.  Left as it is, the path
   stays busy and an eject waits on it for ever; close what was written and
   let go.  A capture still running is dropped, never stopped: rec_stop
   would write its header into JIM RAM that is the Beeb's again. */
static void rec_flush_orphaned(void)
{
   if (rec_flush_inits == Pi1MHz_break.inits)
      return;
   if (record || rec_flush != REC_FLUSH_IDLE) {
      LOG_DEBUG("Music5000 recording cut short: the emulator is no longer running\n");
   }
   record = false;
   if (rec_flush == REC_FLUSH_WRITE)
      fsr_close(&music5000_rec_fp);
   rec_flush = REC_FLUSH_IDLE;
}

bool M5000_recording_path_busy(const char *host_path)
{
   rec_flush_orphaned();
   if ((rec_flush != REC_FLUSH_WRITE && rec_flush != REC_FLUSH_REOPEN) || host_path == NULL)
      return false;

   /* Same shape as fat_service_file_in_use(): the path is compared
      root-relative and case-insensitively, a directory that holds the file
      is busy too, and the file lives in the root (or the beeb_folder) - so
      the root itself is. */
   const char *q = host_path;
   while (*q == '/')
      q++;
   size_t qlen = strlen(q);
   while (qlen > 0u && q[qlen - 1u] == '/')
      qlen--;
   if (qlen == 0u)
      return true;                           /* the root holds the file */
   const char *p = rec_flush_path;
   while (*p == '/')
      p++;
   size_t plen = strlen(p);
   return qlen <= plen && strncasecmp(q, p, qlen) == 0 &&
          (p[qlen] == '\0' || p[qlen] == '/');   /* it, or the folder holding it */
}

static void store_samples(int sl, int sr)
{
   if (rec_started || sl || sr)
    {
      /* 12/1024 = 3/256 exactly.  With gain clamped to <=256 (M5000_gain)
         and |sl| <= 8031*6*16*2, |sl*gain*3| peaks at ~1.18e9: inside
         int32, so no widening - then saturate.  (M5000_Gain=16 used to
         overflow int16 here on any loud passage and invert it.) */
      int vl = (sl * gain * 3) / 256;
      int vr = (sr * gain * 3) / 256;
      sl = (vl > 32767) ? 32767 : (vl < -32768) ? -32768 : vl;
      sr = (vr > 32767) ? 32767 : (vr < -32768) ? -32768 : vr;
      if ((Audio_Index+4) >= ram_max)
      {
         record = false;              /* IRQ context: the main loop finishes the stop */
         rec_full = true;
         return;
      }
      put_le16(&Pi1MHz->JIM_ram[Audio_Index], (uint16_t)sl);
      put_le16(&Pi1MHz->JIM_ram[Audio_Index+2], (uint16_t)sr);
      Audio_Index += 4;
      rec_started = true;
    }
}

static void music5000_emulate(void)
{
   music5000_rec_flush();

   // The capture buffer is still being flushed: the start waits for it
   if ((record == false ) && (fx_register[fx_pointer] != 0) && (rec_flush == REC_FLUSH_IDLE))
   {
      music5000_rec_start();
   }

   if ((record ) && (fx_register[fx_pointer] == 0))
   {
      music5000_rec_stop();
   }

   if (rec_full) {
      rec_full = false;
      LOG_INFO("Music 5000 recording stopped as we have run out of JIM RAM\n");
      music5000_rec_stop();
   }
   if (m5000_clipped) {
      m5000_clipped = false;
      LOG_DEBUG("Music 5000 clipped, halving gain (multiplier now %i)\n", gain);
   }

   /* The synth itself runs from the audio interrupt (m5000_render).  Here
      only take the output back when nobody has it (the video player let
      it go): audio_write_ptr claims an ownerless core. */
   if (!audio_owner_is(&m5000_producer)) {
      uint32_t space;
      (void)audio_write_ptr(&m5000_producer, &space);
   } else if (audio_irq_parked() &&
              (record || !synth_silent(&m5000) || !synth_silent(&m3000))) {
      audio_irq_wake();               /* silence parked the interrupt: a note is coming */
   }
}

/* IRQ context (audio_irq_service): render one block into the ring.  Not
   the audio owner (the video player has the output): nothing.  Returns
   false for a block of exact zeros with both synths silent and no
   recording: the core may then park the interrupt (audio_irq_wake). */
static bool m5000_render(void)
{
   uint32_t space;
   int16_t *bufptr = audio_write_ptr(&m5000_producer, &space);
   int16_t any = 0;
   bool loud = false;   /* a sample outside -1..1 */
   if (bufptr && space)
   {
      for (uint32_t left = space; left != 0; ) {
         /* At rest a synth is unchanged by any number of
            update_channels() calls, so a whole run of samples can skip
            its 16 channel updates on one test instead of paying for
            them.  The run is capped at M5000_REST_RECHECK frames so that a
            synth woken by a register write part-way through a long block
            is not deferred to the next one; at the IRQ's 16-frame blocks
            (M5000_BLOCK_FRAMES) one test covers the block. */
         uint32_t n = left > M5000_REST_RECHECK ? M5000_REST_RECHECK : left;
         left -= n;

         const bool run5 = synth_running(&m5000);
         const bool run3 = synth_running(&m3000);
         if (!run5)
            m5000.sleft = m5000.sright = 0;
         if (!run3)
            m3000.sleft = m3000.sright = 0;

         for (size_t sample = n; sample !=0 ; sample--) {
            if (run5)
               update_channels(&m5000);
            if (run3)
               update_channels(&m3000);
            int sl = m5000.sleft  + m3000.sleft;
            int sr = m5000.sright + m3000.sright;
            /* the filter before the recording too (m5000_rec_filter): a
               capture should sound like the real unit */
            const int ml = sl, mr = sr;
            if (m5000_filter) {
               sl = m5000_filter_run(m5000_filter, sl, m5000_filter_state[0]);
               sr = m5000_filter_run(m5000_filter, sr, m5000_filter_state[1]);
            }

            music5000_store_sample(sl, sr, bufptr);
            if (record) {
               if (m5000_rec_filter == m5000_filter)
                  store_samples(sl, sr);
               else
                  store_samples(m5000_filter_run(m5000_rec_filter, ml, m5000_rec_filter_state[0]),
                                m5000_filter_run(m5000_rec_filter, mr, m5000_rec_filter_state[1]));
            }
            any |= (int16_t)(bufptr[0] | bufptr[1]);
            loud |= ((uint32_t)(bufptr[0] + 1) > 2u) | ((uint32_t)(bufptr[1] + 1) > 2u);
            bufptr += 2;
         }
      }
      audio_commit(space);
   }
   if (record)
      return true;
   if (!synth_silent(&m5000) || !synth_silent(&m3000))
      return true;
   /* The synths are silent, but the filter's tail can settle on a small
      DC offset that the int16 dither then turns into 0s and 1s for ever
      (MEASURED: 737-982 of the last 4096 frames, never parking).  Once a
      block is within +-1 the tail is spent: clear the filter and the
      dither, so the next block is exact zeros and the core can park. */
   if (any != 0 && !loud) {
      memset(m5000_filter_state, 0, sizeof m5000_filter_state);
      M5000_left_error = M5000_right_error = 0;
   }
   return any != 0;
}

/* SD card eject (filesystemEject): a recording in progress is stopped, and
   the card may go once its WAV file has been written out. */
static bool M5000_eject(void)
{
   rec_flush_orphaned();
   if (record)
      music5000_rec_stop();
   return rec_flush == REC_FLUSH_IDLE;
}

/* The volume is about to be re-registered (filesystemRegisterRemount: a BBC
   reset, a jukebox, the Beeb's f unmount, a mount after one), which would
   invalidate the open WAV for good - the recording lost, its clusters
   orphaned.  None of those can wait out a flush that may run for many
   seconds, so close the file now - its directory entry then holds what has
   been written so far, which plays as a truncated WAV if the flush cannot
   resume - and let REC_FLUSH_REOPEN carry on once the card is mounted.
   A reset calls this twice (dismount, then mount): the second finds the
   file closed already.  No orphan check here: a reset calls it from inside
   init_emulator, before this emulator's own init has run again. */
static void M5000_remount(void)
{
   if (rec_flush == REC_FLUSH_WRITE) {
      fsr_close(&music5000_rec_fp);
      rec_flush = REC_FLUSH_REOPEN;
   }
}

/* Everything that depends on where the sound goes - the rate, the gain's
   default, autorange's view of the pin's sum, the output filter - from the
   audio core's current sink.  Run before claiming, and again if the claim
   fell back from HDMI to the pin. */
static void m5000_output_setup(void)
{
   const bool hdmi = audio_out_is_hdmi();
   m5000_pin_sums = !hdmi && !rpi_audio_beeb_muted();
   M5000_gain();                     /* its default depends on m5000_pin_sums */
   if (hdmi) {
      m5000_producer.rate = 48000;
      m5000_freq_mul = 125;
   } else {
      m5000_producer.rate = M5000_SAMPLE_RATE;
      m5000_freq_mul = 128;
   }
   /* On unless M5000_Filter=off: the real unit's sound.  One design per
      output path, each taking out what that path does itself - the Pi
      jack's low-pass, the Beeb's 7 kHz low-pass from the bus pin (the PWM's
      interpolation is the sink's own EQ's to undo, rpi/audio.c) - so they
      do not stack (m5000_filter.h).  With the pin on, the jack is not
      driven (rpi_audio_mute_beeb). */
   const char *f = config_get("M5000_Filter");
   if (f && strcasecmp(f, "off") == 0) {
      m5000_filter = m5000_rec_filter = NULL;
   } else if (hdmi) {
      m5000_filter = m5000_rec_filter = m5000_filter_48000;
   } else {
      m5000_filter = m5000_pin_sums ? m5000_filter_46875_pin : m5000_filter_46875_jack;
      m5000_rec_filter = m5000_filter_46875_flat;
   }
   memset(m5000_filter_state, 0, sizeof m5000_filter_state);
}

void M5000_emulator_init(uint8_t instance, uint8_t address)
{
   fx_pointer = instance ;
   fx_register[fx_pointer] = 0;

   /* The synth's registers live in JIM RAM (0x3000 / 0x5000); with none,
      synth_reset would have written through a NULL base - and so would
      rec_stop's header below.  A recording left running is dropped by
      rec_flush_orphaned instead. */
   if (Pi1MHz->JIM_ram_size == 0)
      return;
   rec_flush_inits = Pi1MHz_break.inits;   /* polled again: a flush may carry on */
   if (record)
   {
      // stop recording
      music5000_rec_stop();
   }

   for (uint32_t n = 0; n <(sizeof(antilogtable)/sizeof(antilogtable[0])) ; n++) {
      // 12-bit antilog as per AM6070 datasheet
      // this actually has a 13 bit fsd ( sign bit makes it 14bit)
      int S = n & 15;
      uint32_t C = n >> 4;
      antilogtable[n] = ( (1<<C)*((S<<1) + 33) - 33);
   }

   synth_reset(&m5000, &Pi1MHz->JIM_ram[0x3000]);
   synth_reset(&m3000, &Pi1MHz->JIM_ram[0x5000]);

   /* The clip point stays referenced to the old PLLD/2 PWM range at the
      native rate, whatever rate the synth runs at and whatever the PWM
      divisor now is (see M5000_S16_REF_RANGE) */
   M5000_s16_scale = (int32_t)((1 << 22) / M5000_S16_REF_RANGE);
   M5000_left_error = M5000_right_error = 0;
   m5000_output_setup();
   audio_claim(&m5000_producer);
   /* Audio_out=hdmi with no HDMI audio (DVI, no display): the claim fell
      back to the Beeb pin, which the setup above did not plan for */
   if (m5000_producer.rate == 48000 && !audio_out_is_hdmi()) {
      audio_release(&m5000_producer);   /* no render while the setup changes under it */
      m5000_output_setup();
      audio_claim(&m5000_producer);
   }

   // register polling function
   Pi1MHz_Register_Poll(music5000_emulate, "m5000");
   filesystemRegisterEject(M5000_eject, NULL);
   filesystemRegisterRemount(M5000_remount);
}

uint8_t M5000_emulator_read_instance(void)
{
   return fx_pointer;
}