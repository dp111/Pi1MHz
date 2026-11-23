#include "cache.h"
#include "systimer.h"
#include "audio.h"
#include "hdmi_audio.h"
#include "rpi.h"
#include "gpio.h"
#include "info.h"    // board_jack_on_gpio40_41
#include "../Pi1MHz.h"   // for AUDIO_PIN
#include "../config.h"   // Audio_out
#include "asm-helpers.h"
#include "interrupts.h"
#include <string.h>

/* ------------------------------------------------------------------ */
/* A two-buffer DMA ring into a peripheral FIFO                        */
/*                                                                    */
/* Both sinks are the same machine: two control blocks chained forever,*/
/* each carrying a block of frames as word pairs (PWM_OSR pairs per    */
/* producer frame for the PWM, one for HDMI); the DMA reads            */
/* them into the PWM FIFO (channel 5) or the HDMI MAI FIFO (channel 4) */
/* paced by the peripheral's DREQ; we refill whichever buffer the DMA  */
/* is not in, once it has entered the other.                           */
/* ------------------------------------------------------------------ */

struct bcm2708_dma_cb {
   uint32_t info;
   uint32_t src;
   uint32_t dst;
   uint32_t length;
   uint32_t stride;
   uint32_t next;
   uint32_t pad[2];
};

typedef struct {
   rpi_dmax_t *chan;                /* channel registers */
   uint32_t    chan_no;
   struct bcm2708_dma_cb *cb;       /* [2], 32-byte aligned, NOINIT */
   uint32_t   *buf;                 /* [2][buf_words], 32-byte aligned, NOINIT */
   uint32_t    buf_words;           /* one buffer's capacity, words */
   uint32_t    osr;                 /* word pairs per producer frame */
   uint32_t    dst_bus;             /* FIFO bus address */
   uint32_t    permap;              /* DREQ source */

   /* buffer_state: bit 0/1 set = cb[0]/[1] filled and not yet played */
   uint8_t     buffer_state;
   uint32_t   *next_buffer;
   bool        was_in_first;
   uint32_t    last_handover_us;
   bool        stalled;
   uint32_t    block_period_us;

   uint32_t    blocks_played;       /* handovers seen - proves the sink is alive */
   uint32_t    underruns;           /* the DMA replayed a buffer nobody refilled */
   uint32_t    frames;              /* producer frames per block in use */
} dma_sink_t;

/* CS for a running channel: go, mid priority, wait for outstanding writes.
   Also the value an interrupt acknowledge writes (with INT): a write of 0
   to ACTIVE would pause the channel. */
#define DMA_CS_RUN (0x10880000u | BCM2708_DMA_ACTIVE)

NOINIT_SECTION static __attribute__ ((aligned (0x20))) struct bcm2708_dma_cb pwm_cb[2];
NOINIT_SECTION static __attribute__ ((aligned (0x20))) struct bcm2708_dma_cb hdmi_cb[2];
/* The PWM runs at PWM_OSR times the producer's rate (see pwm_emit_stereo): its
   buffers hold PWM_OSR word pairs per frame.  Block sizes, latency and
   every count a producer sees stay in producer frames. */
#define PWM_OSR_SHIFT  2u
#define PWM_OSR        (1u << PWM_OSR_SHIFT)
#define PWM_BUF_WORDS  (AUDIO_DMA_FRAMES_MAX * 2u * PWM_OSR)
#define HDMI_BUF_WORDS (AUDIO_DMA_FRAMES_MAX * 2u)
NOINIT_SECTION static __attribute__ ((aligned (0x20))) uint32_t pwm_buf[2 * PWM_BUF_WORDS];
NOINIT_SECTION static __attribute__ ((aligned (0x20))) uint32_t hdmi_buf[2 * HDMI_BUF_WORDS];

static dma_sink_t pwm_sink  = { .chan = RPI_DMA5Base, .chan_no = 5, .cb = pwm_cb,  .permap = 5,
                                .buf = pwm_buf,  .buf_words = PWM_BUF_WORDS,  .osr = PWM_OSR };
static dma_sink_t hdmi_sink = { .chan = RPI_DMA4Base, .chan_no = 4, .cb = hdmi_cb, .permap = HDMI_AUDIO_DREQ,
                                .buf = hdmi_buf, .buf_words = HDMI_BUF_WORDS, .osr = 1 };

static volatile bool irq_parked;      /* silence: the active sink's DMA IRQ is off */
static uint32_t quiet_blocks;         /* silent blocks in a row from the IRQ producer */

static size_t dma_free_space(dma_sink_t *s)
{
   uint32_t src = s->chan->SRC_ADR;
   bool in_first = src < (((uint32_t)&s->buf[s->buf_words]) | GPU_BASE);
   uint8_t playing_bit = in_first ? 1u : 2u;
   uint8_t other_bit   = in_first ? 2u : 1u;
   static uint32_t calls;

   if (in_first != s->was_in_first) {
      /* The DMA has moved on to the next buffer: that buffer is now being
         consumed. If nobody had refilled it since it last played, or no
         handover has been seen for longer than the two-buffer runway,
         the listener heard a replay - an underrun. */
      uint32_t now = RPI_GetSystemTime();
      s->was_in_first = in_first;
      s->blocks_played++;
      if (!s->stalled &&
          (!(s->buffer_state & playing_bit) ||
           (now - s->last_handover_us) > s->block_period_us * 5u / 2u))
         s->underruns++;
      s->last_handover_us = now;
      s->stalled = false;
      s->buffer_state &= (uint8_t)~playing_bit;
   } else if (((++calls) & 15u) == 0u && !s->stalled &&
              (RPI_GetSystemTime() - s->last_handover_us) > s->block_period_us * 5u / 2u) {
      /* No handover seen for 2.5 blocks: the main loop was away longer
         than the runway and the DMA has been replaying. The timer read is
         rate-limited so the idle loop does not pay for it. */
      s->stalled = true;
      s->underruns++;
      s->buffer_state = 0;          /* both buffers are stale now */
   }

   if (s->buffer_state & other_bit)
      return 0;                     /* other buffer filled and pending */

   s->next_buffer = in_first ? &s->buf[s->buf_words] : &s->buf[0];
   return s->frames;
}

/* Mark the just-filled buffer ready. 'frames' may be SHORT of the block
   size: the control block's length is set to match, so a partial fill
   plays for exactly as long as the audio it carries - no silence padding
   and therefore no drift between the ring and the wall clock when a fill
   is cut short (an aborted pump, or simply a low ring). */
static void dma_samples_written(dma_sink_t *s, uint32_t frames)
{
   bool first = s->next_buffer < &s->buf[s->buf_words];
   struct bcm2708_dma_cb *cb = first ? &s->cb[0] : &s->cb[1];
   cb->length = frames * s->osr * 2u * sizeof(uint32_t);
   s->buffer_state |= first ? 1u : 2u;
   // the header (length) and the samples both have to reach memory
   _clean_cache_area(cb, sizeof(*cb));
   _clean_cache_area(s->next_buffer, cb->length);
}

static void dma_init_buffer(dma_sink_t *s, size_t buf, uint32_t fill)
{
   struct bcm2708_dma_cb *cb = &s->cb[buf];
   uint32_t *data = &s->buf[buf * s->buf_words];
   uint32_t words = s->frames * s->osr * 2u;
   /* INT_EN: every finished block raises the channel's interrupt, which
      drives an IRQ-driven producer (audio_irq_service); the ARM IRQ line
      is enabled only for the active sink (dma_irq_route). */
   cb->info = BCM2708_DMA_PER_MAP(s->permap) | BCM2708_DMA_S_WIDTH | BCM2708_DMA_S_INC |
              BCM2708_DMA_D_DREQ | BCM2708_DMA_WAIT_RESP | BCM2708_DMA_INT_EN;
   cb->src = ((uint32_t)data) | GPU_BASE;
   cb->dst = s->dst_bus;
   cb->length = words * sizeof(uint32_t);
   cb->stride = 0;
   cb->next = (uint32_t)&s->cb[(buf + 1) % 2].info | GPU_BASE;
   cb->pad[0] = 0;
   cb->pad[1] = 0;
   for (size_t i = 0; i < words; i++)
      data[i] = fill;
   _clean_cache_area(cb, sizeof(*cb));
   _clean_cache_area(data, cb->length);
}

static void dma_start(dma_sink_t *s, uint32_t rate, uint32_t fill, uint32_t frames)
{
   s->frames = (frames && frames <= AUDIO_DMA_FRAMES_MAX) ? frames : AUDIO_DMA_FRAMES;
   /* block_period_us (below) stays in the producer's frames and rate:
      the PWM's PWM_OSR packs more words into the same time */
   s->buffer_state = 0;
   dma_init_buffer(s, 0, fill);
   dma_init_buffer(s, 1, fill);
   /* The DMA starts in buffer 0, so that one counts as being consumed */
   s->buffer_state = 2;
   s->was_in_first = true;
   s->block_period_us = (uint32_t)((uint64_t)s->frames * 1000000u / rate);
   s->last_handover_us = RPI_GetSystemTime();
   s->stalled = false;

   RPI_DMABase->Enable |= 1u << s->chan_no;
   s->chan->CS = BCM2708_DMA_RESET;
   usleep(10);
   s->chan->CS = BCM2708_DMA_INT | BCM2708_DMA_END;
   s->chan->ADDR = (uint32_t)&s->cb[0].info | GPU_BASE;
   s->chan->Debug = 7;              // clear debug error flags
   usleep(10);
   s->chan->CS = DMA_CS_RUN;
}

static void dma_stop(dma_sink_t *s)
{
   RPI_GetIrqController()->Disable_IRQs_1 = 1u << (16u + s->chan_no);
   s->chan->CS = BCM2708_DMA_RESET;
}

/* The ARM IRQ line of the active sink's DMA channel only: the PWM block
   runs even when HDMI has the sound (see audio_claim), and its interrupts
   would otherwise arrive for a sink nobody is filling. */
static volatile bool irq_held;        /* audio_irq_hold(): a SCSI transfer is moving bytes */
static bool held_flat;                /* the hold flattened the buffers */

static void dma_irq_route(const dma_sink_t *on)
{
   rpi_irq_controller_t *ic = RPI_GetIrqController();
   ic->Disable_IRQs_1 = (1u << (16u + pwm_sink.chan_no)) | (1u << (16u + hdmi_sink.chan_no));
   if (on && !irq_held)
      ic->Enable_IRQs_1 = 1u << (16u + on->chan_no);
}

/* A kernel.now chain-boot copies the incoming image over this kernel's
   .noinit, where pwm_cb/hdmi_cb live, and the DMA engine keeps following
   their next pointers whatever the ARM is doing: real bytes landing there
   could point it at any address, to write anywhere.  So both channels are
   reset before the jump - unconditionally: resetting an idle channel is
   harmless, and 4 and 5 are this firmware's alone. */
void audio_stop_dma(void)
{
   dma_stop(&pwm_sink);
   dma_stop(&hdmi_sink);
}

/* ------------------------------------------------------------------ */
/* PWM sink (the Beeb pin / Pi jack)                                  */
/* ------------------------------------------------------------------ */

/* The PWM clock is PLLD / PWM_CLK_DIV (no fraction) = 71.4 MHz, and the
   PWM runs at PWM_OSR = 4 times the producer's rate, each sample linearly
   interpolated from the last (pwm_emit_stereo/_mono) and noise-shaped by a fourth-order
   FIR (pwm_quant).  A 1 kHz M5000 tone at gain 10 on a 3B+ jack, A-weighted
   THD+N for a loud / mid / quiet note (MEASURED 2026-11; the real Music
   5000: 0.56 / 1.43 / 58 %):
     /2, first-order, no OSR (shipped for years)   3.74 / 3.91 / 11.4 % (gain 16)
     /12, first-order, no OSR                      0.67 / 3.63 / 36.5 %
     /7, x4, this shaper                           0.81 / 1.24 / 12.9 %
   The loud note's distortion was the pin's edge non-linearity, which grows
   with the PWM clock: /4 and /6 at x4 measured worse on loud notes, /8
   matched /7 but plays 1000 ppm sharp (its range rounds badly).  Dither,
   second-order shaping, x2, and a MASH fractional divider for exact pitch
   (about 6 dB more noise) all measured worse.  The price is levels - a range
   of 381 at 46875 Hz - so producers must use more of int16 (the M5000's
   DEFAULT_GAIN; docs/dev/m5000-audio-plan.md).  PLLD is 500 MHz on every Pi
   this firmware runs on (not a Pi 4's). */
#define PWM_PLLD_HZ 500000000u
#define PWM_CLK_DIV 7u

/* Q12 error-feedback taps: the noise transfer function is
   1 - sum pwm_taps[k] z^-(k+1), the least A-weighted noise at 187.5 kHz.
   From tools/pwm_shaper_design.py, which designed them for OSR 4 - rerun it
   for any other, do not hand-edit. */
#define PWM_SHAPER_TAPS 4
static const int16_t pwm_taps[PWM_SHAPER_TAPS] = { 11038, -10645, 3747, -86 };
_Static_assert(PWM_OSR == 4u, "pwm_taps[] is designed for 4x: rerun tools/pwm_shaper_design.py");

static uint32_t audio_range;   // PWM full-scale count, 0 = PWM not running
static uint32_t pwm_rate;
static bool beeb_muted;        // last state set via rpi_audio_mute_beeb()

static uint32_t pwm_frames;

static void pwm_start(uint32_t samplerate, uint32_t frames)
{
   /* Same rate, different block size (a producer handover): restart only
      the DMA. The full path below KILLs the CM PWM clock for a moment,
      and the whole FRED/JIM read window rides on that clock - a Beeb
      polling a status register during the gap reads &7F. */
   if (audio_range != 0 && pwm_rate == samplerate) {
      pwm_frames = frames;
      dma_stop(&pwm_sink);
      dma_start(&pwm_sink, samplerate, audio_range >> 1, frames);
      return;
   }

   pwm_frames = frames;
   /* samplerate * PWM_OSR = PWM_PLLD_HZ / PWM_CLK_DIV / range.  Rounded,
      not truncated: 46875 Hz plays -125 ppm flat (range 381; -107 ppm
      MEASURED) where truncation would be 2500 ppm (4 cents) sharp. */
   uint32_t pwm_hz = samplerate * PWM_OSR;
   audio_range = (PWM_PLLD_HZ + PWM_CLK_DIV * pwm_hz / 2u) / (PWM_CLK_DIV * pwm_hz);
   pwm_rate = samplerate;              /* the producer's: the OSR is internal */

   RPI_CLKBase->PWM_CTL = PM_PASSWORD | BCM2835_PWMCLK_CNTL_KILL;
   RPI_PWMBase->PWM_CONTROL = 0;

   // Bits 0..11 Fractional Part Of Divisor = 0, Bits 12..23 Integer Part Of Divisor
   RPI_CLKBase->PWM_DIV = PM_PASSWORD | (PWM_CLK_DIV << 12);
   /* the source first, then ENAB: the clock manager must not see both change at once */
   RPI_CLKBase->PWM_CTL = PM_PASSWORD | BCM2835_PWMCLK_CNTL_PLLD;
   RPI_CLKBase->PWM_CTL = PM_PASSWORD | BCM2835_PWMCLK_CNTL_ENABLE | BCM2835_PWMCLK_CNTL_PLLD ;

   usleep(1);

   RPI_PWMBase->PWM0_RANGE = audio_range;
   RPI_PWMBase->PWM1_RANGE = audio_range;

   pwm_sink.dst_bus = ((uint32_t)(&RPI_PWMBase->PWM_FIFO) & 0x00ffffff) | PERIPHERAL_BASE_GPU;
   dma_start(&pwm_sink, samplerate, audio_range >> 1, frames);   /* mid-rail = silence */

   usleep(1);

   RPI_PWMBase->PWM_DMAC = PWMDMAC_ENAB | PWMDMAC_THRSHLD;

   // it feels as that we should have | BCM2835_PWM0_REPEATFF | BCM2835_PWM1_REPEATFF  enabled
   //but this appears to half the output frequency.  May be we need to set up PWMDMAC_THRSHLD differently
   RPI_PWMBase->PWM_CONTROL = BCM2835_PWM1_USEFIFO | BCM2835_PWM1_ENABLE |
                              BCM2835_PWM0_USEFIFO | BCM2835_PWM0_ENABLE | BCM2735_PWMx_CLRF ;
}

/* Shaper state of one PWM channel: the last four errors (Q14 counts) as
   int16 pairs - e01 holds the newest in its low half and the one before in
   its high half, e23 the two before those - and the last sample in, where
   the next interpolation starts; x[] is the interpolation EQ's history
   (pwm_eq).  |error| <= 2^13 and every tap fits int16,
   so the 4-tap sum is two dual 16x16 multiply-accumulates (ARMv6 SMLAD/
   SMUAD, the ARM1176 included) on half the registers: with both channels'
   state in registers at once the stereo loop no longer spills. */
typedef struct { uint32_t e01, e23; int32_t prev; int32_t x[6]; } pwm_shaper_t;

#define PWM_PACK16(lo, hi) (((uint32_t)(uint16_t)(lo)) | ((uint32_t)(uint16_t)(hi) << 16))

#if defined(__ARM_FEATURE_SIMD32)
#include <arm_acle.h>
#define pwm_smuad(a, b)    __smuad((int16x2_t)(a), (int16x2_t)(b))
#define pwm_smlad(a, b, c) __smlad((int16x2_t)(a), (int16x2_t)(b), (c))
#else   /* host tests: the same sums */
static inline int32_t pwm_smuad(uint32_t a, uint32_t b)
{
   return (int16_t)a * (int16_t)b + (int16_t)(a >> 16) * (int16_t)(b >> 16);
}
static inline int32_t pwm_smlad(uint32_t a, uint32_t b, int32_t c)
{
   return c + pwm_smuad(a, b);
}
#endif

/* One value, scaled to 16.16 PWM counts, to a count: FIR error feedback,
   Q12 taps on a Q14 error, rounding.  The taps sum to under 8.0 in
   magnitude, so the sum fits int32 with room.  The error is bounded
   whatever the input, so the loop cannot run away; a clip resets it all
   the same.  e01 and e23 point at the caller's locals (pwm_emit_*). */
static inline __attribute__((always_inline))
uint32_t pwm_quant(int32_t v, int32_t range, uint32_t *e01, uint32_t *e23)
{
   const uint32_t t01 = PWM_PACK16(pwm_taps[0], pwm_taps[1]);
   const uint32_t t23 = PWM_PACK16(pwm_taps[2], pwm_taps[3]);
   v += pwm_smlad(*e01, t01, pwm_smuad(*e23, t23)) >> 10;
   int32_t out = (v + 0x8000) >> 16;
   int32_t err = (v - (out << 16)) >> 2;        /* |err| <= 2^13 */
   *e23 = (*e01 >> 16) | (*e23 << 16);
   *e01 = PWM_PACK16(err, *e01);
   if (out < 0)          { out = 0;     *e01 = *e23 = 0; }
   else if (out > range) { out = range; *e01 = *e23 = 0; }
   return (uint32_t)out;
}

/* The interpolation in the pack loops below (and the hold of each word)
   rolls off like a triangular kernel: -1.3 dB at 10 kHz and -2.9 at 15 kHz
   at 46875 Hz, the same fraction of any producer's rate.  Every producer
   on the PWM gets it, so it is taken out here, at the producer's rate:
   a linear-phase FIR, 7 taps symmetric about x[n-3] (3 samples' delay),
   within 0.28 dB of flat to 20 kHz at 46875 Hz.  Q14, from
   tools/pwm_interp_eq.py - rerun it, do not hand-edit; the Music 5000's
   per-path filters count this EQ as part of the PWM.  The taps' magnitudes
   sum to under 2.0, so |in| <= 2^16 keeps the sum inside int32; the output
   can pass int16 a little (+5.7 dB at the top), which pwm_quant clamps. */
#define PWM_EQ_TAPS 4
static const int32_t pwm_eq_taps[PWM_EQ_TAPS] = { 21928, -3510, 1002, -264 };

static inline int32_t pwm_eq(int32_t in, int32_t x[6])
{
   int32_t acc = pwm_eq_taps[0] * x[2] + pwm_eq_taps[1] * (x[1] + x[3]) +
                 pwm_eq_taps[2] * (x[0] + x[4]) + pwm_eq_taps[3] * (in + x[5]);
   x[5] = x[4]; x[4] = x[3]; x[3] = x[2]; x[2] = x[1]; x[1] = x[0]; x[0] = in;
   return (acc + (1 << 13)) >> 14;
}

/* The pack loops below write PWM_OSR word pairs per frame on [0..range].
   Zero sits at count range/2 rounded down, the value of flat silence
   (dma_fill_flat, dma_start): a zero input then quantises to exactly it
   with no error, so shaped and flat silence are the same words and a
   park, wake or reset makes no step.  The words step linearly from the previous sample to
   this one, ending exactly on it, and the shaper runs on every word.  The
   shaper state lives in locals for the frame: dst is a uint32_t store,
   which may alias the state, and would otherwise force a reload on every
   word. */

/* The stereo jack: L and R into the two slots of each pair, the two
   channels' independent shaper chains interleaved. */
static void pwm_emit_stereo(int32_t l, int32_t r, pwm_shaper_t *sl, pwm_shaper_t *sr,
                            uint32_t *dst)
{
   const int32_t range = (int32_t)audio_range;
   const int32_t mid = (range >> 1) << 16;
   l = pwm_eq(l, sl->x);
   r = pwm_eq(r, sr->x);
   uint32_t l01 = sl->e01, l23 = sl->e23, r01 = sr->e01, r23 = sr->e23;
   int32_t vl = sl->prev * range + mid, vr = sr->prev * range + mid;
   const int32_t stepl = ((l - sl->prev) * range) >> PWM_OSR_SHIFT;
   const int32_t stepr = ((r - sr->prev) * range) >> PWM_OSR_SHIFT;
#pragma GCC unroll 4
   for (uint32_t k = 1u; k < PWM_OSR; k++) {
      vl += stepl;
      vr += stepr;
      dst[0] = pwm_quant(vl, range, &l01, &l23);
      dst[1] = pwm_quant(vr, range, &r01, &r23);
      dst += 2;
   }
   dst[0] = pwm_quant(l * range + mid, range, &l01, &l23);    /* exact on the sample */
   dst[1] = pwm_quant(r * range + mid, range, &r01, &r23);
   sl->e01 = l01; sl->e23 = l23; sl->prev = l;
   sr->e01 = r01; sr->e23 = r23; sr->prev = r;
}

/* The Beeb pin's mono feed: one channel, each word in both slots. */
static void pwm_emit_mono(int32_t sample, pwm_shaper_t *st, uint32_t *dst)
{
   const int32_t range = (int32_t)audio_range;
   const int32_t mid = (range >> 1) << 16;
   sample = pwm_eq(sample, st->x);
   uint32_t e01 = st->e01, e23 = st->e23;
   int32_t v = st->prev * range + mid;
   const int32_t step = ((sample - st->prev) * range) >> PWM_OSR_SHIFT;
#pragma GCC unroll 4
   for (uint32_t k = 1u; k < PWM_OSR; k++) {
      v += step;
      dst[0] = dst[1] = pwm_quant(v, range, &e01, &e23);
      dst += 2;
   }
   dst[0] = dst[1] = pwm_quant(sample * range + mid, range, &e01, &e23);
   st->e01 = e01; st->e23 = e23; st->prev = sample;
}

void rpi_audio_mute_beeb(bool mute)
{
   // The Pi's PWM audio and the Beeb's own audio share AUDIO_PIN. Setting it
   // to an input (hi-Z) turns off Beeb audio; ALT0 routes PWM1 back to it.
   beeb_muted = mute;
   RPI_SetGpioPinFunction(AUDIO_PIN, mute ? FS_INPUT : FS_ALT0);
   /* With the Beeb pin off, PWM0/PWM1 carry L/R apart (pack_frame): on a
      Pi 3B/3B+ route them to the jack, GPIO 40/41 ALT0 - nothing else sets
      those, so the jack was silent.  Back to inputs when the pin has the
      sound again, as they were before. */
   if (board_jack_on_gpio40_41()) {
      RPI_SetGpioPinFunction(RPI_GPIO40, mute ? FS_ALT0 : FS_INPUT);
      RPI_SetGpioPinFunction(RPI_GPIO41, mute ? FS_ALT0 : FS_INPUT);
   }
}

bool rpi_audio_beeb_muted(void)
{
   return beeb_muted;
}

/* ------------------------------------------------------------------ */
/* The ring and its owner                                             */
/* ------------------------------------------------------------------ */

/* 16384 stereo frames = 64 KB: the video player wants ~8 video frames of
   lead (15360 frames at 48 kHz); the synths use a few hundred. Power of
   two for the index masks. */
#define RING_FRAMES 16384u
NOINIT_SECTION static int16_t ring[RING_FRAMES * 2];
static uint32_t ring_wr, ring_rd;             /* monotonic frame counts */

static const audio_producer_t *owner;
static bool owner_mono;
static bool mute_l, mute_r;
static pwm_shaper_t err_l, err_r;            /* pwm_emit_* shaper state */
static uint32_t hdmi_rate;

/* Which sink: PWM to the Beeb pin (default) or HDMI, driven directly
   (rpi/hdmi_audio.c). Audio_out=hdmi in Pi1MHz.cfg. If HDMI cannot be
   started (DVI link, no display) we fall back to PWM so there is always
   sound somewhere. Read once, on the first claim. */
static enum { SINK_UNSET, SINK_PWM, SINK_HDMI } sink;
static dma_sink_t *active;

static void sink_select(void)
{
   if (sink != SINK_UNSET)
      return;
   const char *p = config_get("Audio_out");
   sink = (p && strcasecmp(p, "hdmi") == 0) ? SINK_HDMI : SINK_PWM;
}

bool audio_out_is_hdmi(void)
{
   sink_select();
   return sink == SINK_HDMI;
}

uint32_t audio_queued_frames(void)
{
   return ring_wr - ring_rd;
}

static void audio_poll(void);

void audio_flush(void)
{
   ring_rd = ring_wr;
}

static void claim(const audio_producer_t *p);

/* Ownership and the sink are changed with IRQs masked (FIQ, the bus,
   stays live): an IRQ-driven producer renders from the DMA interrupt and
   must never see a half-switched owner, ring or sink. */
/* The old owner is dropped and the interrupt unrouted with IRQs masked,
   so the IRQ never renders for a half-switched owner, ring or sink; the
   sink is then reconfigured with IRQs live - an HDMI start waits up to
   2 x 100 ms, which masked would overrun the UART's FIFO - and claim()
   publishes the new owner masked again. */
void audio_claim(const audio_producer_t *p)
{
   unsigned int cpsr = _disable_irq_cspr();
   owner = NULL;
   dma_irq_route(NULL);
   _set_interrupts(cpsr);
   claim(p);
}

static void claim(const audio_producer_t *p)
{
   /* NOINIT ring: never let /audio.wav serve whatever was in RAM */
   static bool ring_zeroed;
   if (!ring_zeroed) {
      memset(ring, 0, sizeof(ring));
      ring_zeroed = true;
   }
   audio_flush();
   mute_l = mute_r = false;
   err_l = err_r = (pwm_shaper_t){ 0 };
   sink_select();
   uint32_t frames = p->dma_frames ? p->dma_frames : AUDIO_DMA_FRAMES;
   if (sink == SINK_HDMI) {
      if (hdmi_rate != p->rate || hdmi_sink.frames != frames) {
         if (hdmi_rate)
            dma_stop(&hdmi_sink);
         if (hdmi_audio_start(p->rate)) {
            hdmi_sink.dst_bus = hdmi_audio_fifo_bus();
            dma_start(&hdmi_sink, p->rate, 0, frames);   /* zero subframes = silence */
            hdmi_rate = p->rate;
            active = &hdmi_sink;
         } else {
            LOG_INFO("audio: HDMI unavailable, using the Beeb pin\n");
            sink = SINK_PWM;
         }
      }
   }
   /* The PWM block ALWAYS runs, whichever sink is selected. Hardware-proven
      2026-08-23: with the PWM never started, every FRED/JIM read from the
      Beeb returns &7F and ADFS hangs - the bus handler's shared window only
      reads once the clock manager's PWM clock (PLLD) is enabled, which
      rpi_audio_init() had been doing as a side effect for years. Enabling
      the clock alone is enough; running the whole block costs nothing and
      keeps the Beeb pin at a quiet mid-rail when HDMI has the sound. */
   if (audio_range == 0 || pwm_rate != p->rate || (sink == SINK_PWM && pwm_frames != frames))
      pwm_start(p->rate, sink == SINK_PWM ? frames : AUDIO_DMA_FRAMES);
   if (sink == SINK_PWM)
      active = &pwm_sink;

   unsigned int cpsr = _disable_irq_cspr();
   owner = p;
   owner_mono = p->mono;
   irq_parked = false;
   quiet_blocks = 0;
   if (active) {
      /* whatever the buffers held was not this owner's: not underruns */
      active->stalled = true;
      active->buffer_state = 0;
      if (active == &hdmi_sink)
         hdmi_audio_block_restart();
   }
   /* Only an IRQ-driven owner needs the block interrupt: the others are
      pumped from the main loop, and the IRQ would only acknowledge it. */
   dma_irq_route(p->render ? active : NULL);
   _set_interrupts(cpsr);
   /* The core drains the ring from the idle loop itself, whoever the
      producer is (registration is idempotent). */
   Pi1MHz_Register_Poll(audio_poll, "audio");
}

void audio_release(const audio_producer_t *p)
{
   unsigned int cpsr = _disable_irq_cspr();
   if (owner == p) {
      owner = NULL;
      audio_flush();
   }
   _set_interrupts(cpsr);
}


static void dma_flatten(dma_sink_t *s);

void audio_bbc_reset(void)
{
   /* An IRQ-driven producer (the Music 5000) renders from the DMA
      interrupt and its recording appends to JIM RAM, whose pointer the
      reset is about to clear, and its init then rewrites the state the
      render reads.  So it stops here; its init claims the output again.
      Both buffers are flattened, or the DMA would loop the last block
      through the reset.  Other producers are pumped from the main loop,
      which a reset does not interrupt. */
   unsigned int cpsr = _disable_irq_cspr();
   const audio_producer_t *o = owner;
   if (o && o->render) {
      owner = NULL;
      audio_flush();
      if (active)
         dma_flatten(active);
   }
   _set_interrupts(cpsr);
}

bool audio_owner_is(const audio_producer_t *p)
{
   return owner == p;
}

uint32_t audio_free_frames(void)
{
   if (!owner)
      return 0;
   uint32_t queued = ring_wr - ring_rd;
   uint32_t limit = owner->latency_frames;
   if (limit > RING_FRAMES)
      limit = RING_FRAMES;
   return queued >= limit ? 0 : limit - queued;
}

int16_t *audio_write_ptr(const audio_producer_t *p, uint32_t *contig_frames)
{
   if (p != owner) {
      if (owner != NULL || p == NULL) {
         *contig_frames = 0;
         return NULL;
      }
      /* Ownerless core (the video player released it - jukebox to an
         empty directory, or close): the first producer that tries to
         write takes over, so the Music 5000 / BeebSID come back without
         a reboot. A video open still supersedes via audio_claim(). */
      audio_claim(p);
   }
   uint32_t pos = ring_wr & (RING_FRAMES - 1u);
   uint32_t free = audio_free_frames();
   uint32_t to_wrap = RING_FRAMES - pos;
   *contig_frames = free < to_wrap ? free : to_wrap;
   return &ring[pos * 2u];
}

#ifdef DEBUG
static int32_t peak_level;                    /* decaying |sample| max, for /status */
#endif

void audio_commit(uint32_t frames)
{
#ifdef DEBUG
   /* A level meter is the only way to see, from the web, that a producer
      is making sound at all.  DEBUG only: it is two compares per sample in
      the audio pump, the one place the release build must not spend. */
   uint32_t pos = ring_wr & (RING_FRAMES - 1u);
   int32_t pk = peak_level - (peak_level >> 6);  /* decay */
   for (uint32_t i = 0; i < frames; i++) {
      int32_t l = ring[pos * 2u], r = ring[pos * 2u + 1u];
      pos = (pos + 1u) & (RING_FRAMES - 1u);
      if (l < 0) l = -l;
      if (r < 0) r = -r;
      if (l > pk) pk = l;
      if (r > pk) pk = r;
   }
   peak_level = pk;
#endif
   ring_wr += frames;
}

#ifdef DEBUG
uint32_t audio_peak(void)
{
   return (uint32_t)peak_level;
}
#endif

uint32_t audio_ring_snapshot(int16_t *dst, uint32_t max_frames)
{
   /* The most recently WRITTEN frames, in order: what the producer is
      making, whether or not any sink has played it yet. */
   if (max_frames > RING_FRAMES)
      max_frames = RING_FRAMES;
   uint32_t start = ring_wr - max_frames;
   for (uint32_t i = 0; i < max_frames; i++) {
      uint32_t pos = (start + i) & (RING_FRAMES - 1u);
      dst[i * 2u]      = ring[pos * 2u];
      dst[i * 2u + 1u] = ring[pos * 2u + 1u];
   }
   return max_frames;
}

void audio_set_channel_mute(bool left, bool right)
{
   mute_l = left;
   mute_r = right;
}

/* ------------------------------------------------------------------ */
/* Ring -> sink                                                       */
/* ------------------------------------------------------------------ */

/* One frame into the active sink's format. Shared by the data and the
   silence paths so they cannot diverge (mute/mono/dither all in one
   place). */
static inline uint32_t *pack_frame(const dma_sink_t *s, int32_t l, int32_t r, uint32_t *dst)
{
   /* One channel muted = the other on both outputs (a VP415 with one
      sound track selected plays it mono), not silence on one side. */
   bool one_track = mute_l != mute_r;
   if (one_track) {
      if (mute_l) l = r; else r = l;
   } else if (mute_l) {
      l = r = 0;
   }
   if (s == &hdmi_sink) {
      hdmi_audio_pack((int16_t)l, (int16_t)r, dst);
      return dst + 2;
   }
   /* the PWM: PWM_OSR word pairs per frame */
   if (beeb_muted) {
      /* pin hi-Z: L/R separately, stereo on a Pi 3B+ jack */
      pwm_emit_stereo(l, r, &err_l, &err_r, dst);
   } else if (owner_mono || one_track) {
      /* a mono producer (BeebSID), or one track copied to both slots
         above: the same full-scale sample in both, the pin takes it
         as-is, no summing */
      pwm_emit_mono(l, &err_l, dst);
   } else {
      /* the Beeb pin (PWM1) is mono: it gets L+R, unhalved and saturated,
         as the Music 5000 has always summed (summed before the
         interpolator, so it interpolates the pin's own signal) */
      int32_t sum = l + r;
      if (sum > 32767) sum = 32767; else if (sum < -32768) sum = -32768;
      pwm_emit_mono(sum, &err_l, dst);
   }
   return dst + 2u * PWM_OSR;
}

static void pump(dma_sink_t *s, volatile const bool *abort);

/* Silence the DMA may loop by itself: every word exact mid-rail (PWM) or
   zero (HDMI), and the PWM shaper and interpolator cleared to match - the
   shaped silence pack_frame() makes is not constant (its error feedback
   dithers), and a block holding the end of a note or the ramp down from it
   would replay as a buzz at the block rate. */
static void dma_fill_flat(dma_sink_t *s, uint32_t *dst, uint32_t frames)
{
   const uint32_t fill = (s == &hdmi_sink) ? 0u : audio_range >> 1;
   for (uint32_t i = 0, n = frames * s->osr * 2u; i < n; i++)
      dst[i] = fill;
   if (s == &pwm_sink)
      err_l = err_r = (pwm_shaper_t){ 0 };
}

/* Both buffers flat at once, the one playing included (it plays flat from
   here on), and the sink's handover state reset to match: the DMA loops
   silence on its own until the producer renders again. */
static void dma_flatten(dma_sink_t *s)
{
   for (uint32_t b = 0; b < 2u; b++) {
      uint32_t *buf = &s->buf[b * s->buf_words];
      dma_fill_flat(s, buf, s->frames);
      _clean_cache_area(buf, s->frames * s->osr * 2u * sizeof(uint32_t));
   }
   s->stalled = true;
   s->buffer_state = 0;
}

/* One block of flat silence into the free buffer, consuming the (silent)
   frames the producer has just rendered. */
static void pump_flat(dma_sink_t *s)
{
   if (!dma_free_space(s))
      return;
   uint32_t avail = ring_wr - ring_rd;
   ring_rd += avail < s->frames ? avail : s->frames;
   dma_fill_flat(s, s->next_buffer, s->frames);
   dma_samples_written(s, s->frames);
}


void audio_pump_until(volatile const bool *abort)
{
   /* An IRQ-driven owner is pumped from its interrupt only: a main-loop
      pump racing it could pack the same ring frames twice. */
   const audio_producer_t *o = owner;
   if (!active || (o && o->render))
      return;
   pump(active, abort);
}

void audio_irq_service(uint32_t irq_pending_1)
{
   /* Only on the active sink's own block interrupt: every other IRQ source
      (USB, UART, vsync) would otherwise run the render too.  The other
      sink's INT is left set - its line is off (dma_irq_route), and a parked
      or held sink's pending INT is what makes it render the moment its
      line comes back on. */
   dma_sink_t *s = active;
   if (!s || !(irq_pending_1 & (1u << (16u + s->chan_no))) || irq_parked || irq_held)
      return;
   s->chan->CS = DMA_CS_RUN | BCM2708_DMA_INT;   /* acknowledge; RUN keeps it going */

   const audio_producer_t *o = owner;
   if (o && o->render) {
      bool sounding = o->render();
      /* Silence parks the interrupt until the producer wakes it (an idle
         synth then costs no IRQs at all), and the DMA replays its two
         buffers meanwhile - so both must hold flat silence first.  The
         first silent block is packed as usual: it carries the
         interpolation down from the note's last sample.  The next two are
         flat, and the interrupt parks with both buffers holding them. */
      quiet_blocks = sounding ? 0u : quiet_blocks + 1u;
      if (quiet_blocks < 2u)
         pump(s, NULL);
      else
         pump_flat(s);
      if (quiet_blocks >= 3u) {
         irq_parked = true;
         dma_irq_route(NULL);
      }
   }
}

/* The SCSI layer's byte loops: a render landing between two bytes of a
   sector hangs ADFS, whose 6502 loop takes each byte ~5 us after its ACK
   without looking at REQ.  So the audio DMA interrupt - and only that one:
   UART, vsync and USB stay live - is off while bytes move.  The synth
   underruns meanwhile, as the real unit's sequencer stops for disc access.
   Not nested; release is idempotent (the error paths call it twice). */
void audio_irq_hold(void)
{
   unsigned int cpsr = _disable_irq_cspr();
   irq_held = true;
   dma_irq_route(NULL);
   /* A sector's bytes outlast the DMA's two buffers (an ADFS sector is
      ~1.3 ms, 16-frame blocks 0.34 ms each), and the DMA would loop them
      through the hold: a buzz at the block rate.  Flat silence instead -
      the synth gaps while the disc moves. */
   const audio_producer_t *o = owner;
   if (active && o && o->render && !irq_parked) {
      dma_flatten(active);
      held_flat = true;
   }
   _set_interrupts(cpsr);
}

void audio_irq_release(void)
{
   unsigned int cpsr = _disable_irq_cspr();
   if (irq_held) {
      irq_held = false;
      if (held_flat && active == &hdmi_sink)
         hdmi_audio_block_restart();
      held_flat = false;
      const audio_producer_t *o = owner;
      if (active && o && o->render && !irq_parked)
         dma_irq_route(active);       /* a block finished meanwhile: renders at once */
   }
   _set_interrupts(cpsr);
}

void audio_irq_wake(void)
{
   if (!irq_parked)
      return;
   unsigned int cpsr = _disable_irq_cspr();
   if (irq_parked && active) {
      irq_parked = false;
      quiet_blocks = 0;
      /* The DMA replayed silence while parked: not underruns */
      active->stalled = true;
      active->buffer_state = 0;
      if (active == &hdmi_sink)
         hdmi_audio_block_restart();
      dma_irq_route(active);          /* its INT is pending: renders at once */
   }
   _set_interrupts(cpsr);
}

bool audio_irq_parked(void)
{
   return irq_parked;
}

static void pump(dma_sink_t *s, volatile const bool *abort)
{

   /* Only FULL blocks are committed: a stalled main loop then replays a
      full block (a stutter, as the old design), never a sub-millisecond
      fragment (an audible buzz), and the two-buffer runway keeps its
      full length. Less than a block in the ring means wait - the synths
      refill within a poll, the video player's ring holds hundreds of ms.
      The one exception is the abort path, where answering the host beats
      everything: its partial block plays short (no timeline drift) and
      the window for it to be replayed is small. */
   while (dma_free_space(s)) {
      uint32_t *dst = s->next_buffer;
      uint32_t avail = ring_wr - ring_rd;
      uint32_t blk = s->frames;
      uint32_t pos = ring_rd & (RING_FRAMES - 1u);
      uint32_t done = 0;

      if (avail == 0) {
         /* Nothing queued: one whole block of silence so an idle
            producer's output stays clean */
         for (uint32_t i = 0; i < blk; i++)
            dst = pack_frame(s, 0, 0, dst);
         dma_samples_written(s, blk);
         break;
      }
      if (avail < blk)
         break;                      /* wait for a full block's worth */

      while (done < blk) {
         if (abort && (done & 15u) == 0u && *abort)
            break;                   /* answer whoever we were waiting on */
         dst = pack_frame(s, ring[pos * 2u], ring[pos * 2u + 1u], dst);
         pos = (pos + 1u) & (RING_FRAMES - 1u);
         done++;
      }

      if (done == 0)
         return;                     /* aborted before anything was packed */
      ring_rd += done;
      dma_samples_written(s, done);  /* == blk except on abort */

      if (abort && *abort)
         break;
   }
}

void audio_pump(void)
{
   audio_pump_until(NULL);
}

/* The main loop's call: a block lasts milliseconds, so a look every AUDIO_POLL_US is
   plenty, and the passes between cost a compare instead of a read of the DMA's SRC_ADR (a
   peripheral load the core waits for).  Callers inside a long wait (SMB, a SCSI transfer,
   the player) call audio_pump() itself: Pi1MHz_now_us stands still while they run. */
#define AUDIO_POLL_US 100u
static void audio_poll(void)
{
   static uint32_t last_us;
   if ((uint32_t)(Pi1MHz_now_us - last_us) < AUDIO_POLL_US)
      return;
   last_us = Pi1MHz_now_us;
   audio_pump_until(NULL);
}

/* ------------------------------------------------------------------ */
/* Diagnostics                                                        */
/* ------------------------------------------------------------------ */

const char *audio_owner_name(void)
{
   return owner ? owner->name : "none";
}

uint32_t audio_rate(void)
{
   return active == &hdmi_sink ? hdmi_rate : pwm_rate;
}

const char *audio_sink_name(void)
{
   if (active == &hdmi_sink)
      return "HDMI";
   return beeb_muted ? "Beeb pin off (stereo jack)" : "Beeb pin L+R";
}

uint32_t audio_underruns(void)
{
   return active ? active->underruns : 0;
}

uint32_t audio_blocks_played(void)
{
   return active ? active->blocks_played : 0;
}
