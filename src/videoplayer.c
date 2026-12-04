/*

    Take video from SDCARD and display it on the screen

    Hardware video player: a "video.pvf" file (built offline by
    tools/make_pvf.py: all-intra H264 + PCM at the rate in its header,
    48000 Hz by default + frame index) is
    decoded with the VideoCore hardware H264 decoder (rpi/h264dec.c,
    MMAL-over-VCHIQ) into two GPU frame buffers that double as the HVS
    4:2:0 plane sources. The ARM never touches pixel data: it reads
    ~30 KB of bitstream per frame from SD into an uncached staging
    buffer and flips three HVS pointer registers per frame. Everything
    runs from a Pi1MHz poll task; the decoder needs the FULL start.elf
    and gpu_mem=64 (see docs/dev/h264-hardware-decode.md).

    Playback control mirrors a Philips LaserVision player: the F-code
    layer (BeebSCSI/fcode.c) calls the videoplayer_* functions below
    for goto/still/play/step, which is what the Domesday VFS ROM
    drives. Every frame is an IDR picture so any picture number can be
    shown with a single seek + single decode; freeze frame is simply
    "stop feeding the decoder".

    With no video file, or without the firmware to decode one, the
    video plane stays disabled and the Beeb display is unchanged.

*/

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <inttypes.h>
#include "rpi/screen.h"
#include "BeebSCSI/fatfs/ff.h"
#include "BeebSCSI/filesystem.h"
#include "rpi/rpi.h"
#include "rpi/asm-helpers.h"
#include "rpi/systimer.h"
#include "rpi/audio.h"
#include "rpi/h264dec.h"
#include "rpi/vchiq.h"
#include "rpi/lowmem.h"
#include "rpi/cache.h"
#include "Pi1MHz.h"
#include "pvf.h"
#include "videoplayer.h"
#include "fsroute.h"
#include "chapters.h"

#define YUV_PLANE 0

/* Why the last lazy bring-up failed, for /status - release builds have no
   other way to see it ("-" = never failed / cleared by success). */
static const char *vp_fail = "-";

/* The video for the current VFS jukebox directory, same convention as
   the scsi0.dat LUN images: /BeebVFS<n>/video.pvf - and only there. */
#define PVF_FILENAME VFS_VIDEO_FILENAME
static char pvf_path[40 + FILESYSTEM_FOLDER_MAX];

/* Where the GPU buffer handles are parked so the NEXT kernel can hand them
 * back over a kernel.now chain-boot - see the detailed rationale in git
 * history / docs: the VideoCore keeps allocations across an ARM warm
 * restart and the allocating and releasing kernels are different builds,
 * so the handles live at a fixed low-RAM address, not in .noinit
 * (rpi/lowmem.h; 0x7C20 until the page table took 0x4000-0x7FFF).
 *
 * [0] magic 'VBUF', [1] still-frame buffer handle of a PRE-1.31 kernel
 *     - or magic 'VCHQ', [1] the VCHIQ shared block handed on (below)
 * [2] magic 'VBF2', [3][4] the two H264 frame buffer handles
 *
 * 'VBUF' is only ever released here, never written: the 4:2:2 still
 * frame it belonged to is gone, but chain-booting from an older kernel
 * would otherwise leak its 864 KB out of the pool the decoder needs.
 *
 * 'VCHQ' is written by videoplayer_shutdown just before a kernel.now: the
 * VideoCore will not take a second VCHIQ_INIT, so the connection itself is
 * handed on (rpi/vchiq.h) and the next kernel finds it by [1].  A kernel
 * that predates it reads neither word, starts a fresh connection that the
 * VideoCore ignores, and has no video until a power cycle - as before.
 */
#define VIDEOBUF_PERSIST_BASE LOWMEM_VIDEOBUF_PERSIST
#define videobuf_magic    (((volatile uint32_t *)VIDEOBUF_PERSIST_BASE)[0])
#define videobuf_handle   (((volatile uint32_t *)VIDEOBUF_PERSIST_BASE)[1])
#define videobuf_magic2   (((volatile uint32_t *)VIDEOBUF_PERSIST_BASE)[2])
#define videobuf_handle2(n) (((volatile uint32_t *)VIDEOBUF_PERSIST_BASE)[3 + (n)])
#define VIDEOBUF_MAGIC    0x56425546u   /* 'VBUF' */
#define VIDEOBUF_MAGIC2   0x56424632u   /* 'VBF2' */
#define VIDEOBUF_LINK     0x56434851u   /* 'VCHQ' */
/* After every change: a kernel.now copies with the D-cache on, and the next
   kernel must find the block in RAM, not in this one's dirty line. */
#define videobuf_persist_clean() \
    _clean_cache_area((const void *)VIDEOBUF_PERSIST_BASE, 5u * sizeof(uint32_t))

/* ------------------------------------------------------------------ */
/* Player state                                                       */
/* ------------------------------------------------------------------ */

typedef enum {
    VP_IDLE,                         /* no video open */
    VP_STILL,                        /* frozen on cur_picture */
    VP_PLAY,                         /* pipelined forward play */
    VP_PLAY_REV,                     /* the same pipeline, fed backwards */
} vp_mode_t;

#define NUM_FRAME_BUFFERS 2

static struct {
    bool open;
    FIL file;
    pvf_header_t hdr;
    uint32_t *index;                 /* frame_count record offsets */

    uint32_t frame_bytes;            /* width*height*3/2 */
    uint32_t buf_phys[NUM_FRAME_BUFFERS];
    uint32_t displayed_phys;         /* buffer currently scanned out (0 = none) */
    uint32_t pending_phys;           /* decoded, waiting for display slot */
    int64_t  pending_pts;

    vp_mode_t mode;
    vp_mode_t prev_mode;             /* for the 'Q' goto op */
    uint32_t speed_fast;             /* SxxxF: speed = value/2 x normal, 2..40 */
    uint32_t speed_slow;             /* SxxxS: speed = 2/value x normal, 2..250 */
    uint32_t stride;                 /* pictures per displayed frame (fast play) */
    bool play_audio;                 /* slow/fast motion runs silent */
    bool show_picture;               /* D1: draw the picture number overlay */
    uint32_t cur_picture;            /* 1-based, on screen */
    uint32_t next_frame;             /* 0-based, next to feed the decoder;
                                        reverse: one past it, 0 = none left */
    uint32_t last_fed;               /* reverse: the record the tail push repeats */
    uint32_t stop_picture;           /* stop register, 0 = none */
    int32_t  in_flight;              /* AUs submitted minus frames back */

    int32_t  seek_frame;             /* pending random access, -1 = none */
    char     seek_op;

    /* pacing */
    uint32_t frame_period_us;
    uint32_t next_frame_due;         /* systimer target for the next flip */
    uint32_t flip_wait_since;        /* when the current frame was armed */
    uint32_t flip_wait_vsync;        /* end-of-frame count when it was armed */
    int64_t  armed_pts;              /* pts of the frame handed to the IRQ */

    /* audio: the PCM goes straight from the .pvf record into the audio
       core's ring; channel mutes (A/B soundtracks) are applied at the
       output by the core so they stay in sync */
    bool audio_present;
    bool audio_on[2];                /* F-codes A0/A1, B0/B1 */
    audio_producer_t producer;

    bool reopen;
    bool     lazy_pending;       /* bring-up deferred until first player use */
    bool     plane_on;           /* YUV plane enabled (first real frame shown) */
    uint32_t dup_owed;               /* still's duplicate AU not yet sent (record+1) */
    bool tail_pushed;                /* end of play range: last picture's pusher sent */

    /* diagnostics */
    uint32_t feeds, feed_fail, frames_back, flips;
#ifdef DEBUG
    uint32_t resume_max_us, feed_max_us;     /* timer reads per feed and per seek */
#endif
    uint32_t clmt_entries;           /* cluster link map size in use (0 = none) */
} vp;

/* Host video gate (F-code E0/E1) and the stop-register completion latch.
   Both belong to the player's own output, which is all the F-code layer may
   touch. */
static bool vp_video_off;
static bool vp_stop_reached;

/* ------------------------------------------------------------------ */
/* Chapters (F-codes Qxx, ?C, C0/C1; ?P's "chapter numbers exist")     */
/* ------------------------------------------------------------------ */

/* The side's chapters.txt, read the first time something asks and kept until
   the side changes: one small read per side, never at boot or BBC reset, and
   a side without the file costs one failed open.  Independent of the video
   being open - ?P asks before any goto has brought the player up. */
#define CHAPTERS_FILENAME  "chapters.txt"
#define CHAPTERS_FILE_MAX  4096u
static chapter_table_t vp_chap;
static int32_t vp_chap_dir = -1;     /* the VFS directory vp_chap is for; -1 = stale */
static bool    vp_show_chapter;      /* C1: chapter number overlay */

static const chapter_table_t *vp_chapters(void)
{
    int32_t dir = (int32_t)filesystemGetLunDirectoryVFS();
    if (dir == vp_chap_dir)
        return &vp_chap;

    static FIL  f;
    static char text[CHAPTERS_FILE_MAX];
    char path[sizeof(pvf_path)];
    UINT n = 0;

    vp_chap_dir = dir;
    vp_chap.count = 0;
    filesystemVFSFilePath((uint8_t)dir, CHAPTERS_FILENAME, path, sizeof path);
    if (fsr_open(&f, path, FA_READ) != FR_OK)
        return &vp_chap;                     /* no chapters on this side */
    FRESULT fr = fsr_read(&f, text, sizeof text, &n);
    (void)fsr_close(&f);
    if (fr != FR_OK || n == sizeof text) {
        LOG_DEBUG("videoplayer: %s: unreadable or over %u bytes - no chapters\n",
                  path, CHAPTERS_FILE_MAX - 1u);
        return &vp_chap;
    }
    unsigned bad = 0;
    if (!chapters_parse(text, n, &vp_chap, &bad)) {
        LOG_DEBUG("videoplayer: %s line %u is not \"CC FFFFF\" in order - no chapters\n",
                  path, bad);
    }
    return &vp_chap;
}

bool videoplayer_has_chapters(void)
{
    return vp_chapters()->count != 0u;
}

bool videoplayer_chapter_first(uint32_t chapter, uint32_t *picture)
{
    const chapter_table_t *t = vp_chapters();
    int i = chapters_find(t, chapter);
    if (i < 0)
        return false;
    *picture = t->first[i];
    return true;
}

bool videoplayer_chapter_last(uint32_t chapter, uint32_t *picture)
{
    const chapter_table_t *t = vp_chapters();
    int i = chapters_find(t, chapter);
    if (i < 0)
        return false;
    uint32_t last = chapters_last(t, i);
    *picture = last ? last : UINT32_MAX;
    return true;
}

int videoplayer_chapter_at(uint32_t picture)
{
    const chapter_table_t *t = vp_chapters();
    int i = chapters_at(t, picture);
    return i < 0 ? -1 : (int)t->number[i];
}


/* ------------------------------------------------------------------ */
/* SD reading / decoder feeding                                       */
/* ------------------------------------------------------------------ */

/* Read record 'frame' (0-based) and submit its access unit. Audio PCM is
   pulled into the ring when 'with_audio'. 'eos' forces the decoder to
   emit the picture immediately (used for stills/steps). */
/* Read 'len' bytes of the current record into 'dst' in pieces, keeping the
   audio DMA fed between them: an 80 KB access unit after a random seek
   was measured at ~54 ms (two reads, ~1.5 MB/s on this path) against a
   9.5 ms runway, so even 16 KB pieces starved it - 4 KB keeps each gap
   under 3 ms. This is the one long read in the loop. */
static bool read_chunked(void *dst, uint32_t len)
{
    uint8_t *p = dst;
    UINT n;
    while (len) {
        uint32_t piece = len < 4096u ? len : 4096u;
        if (fsr_read(&vp.file, p, piece, &n) != FR_OK || n != piece)
            return false;
        p += piece;
        len -= piece;
        audio_pump();
    }
    return true;
}

/* Submit the access unit of record 'frame' (0-based) as one input buffer;
   the audio PCM goes into the ring when 'with_audio'. Returns false when
   no staging buffer is free or the read failed. */
static bool submit_au(uint32_t frame, bool with_audio, bool count)
{
    if (frame >= vp.hdr.frame_count)
        return false;

    uint32_t max;
    uint8_t *staging = h264dec_get_input_buffer(&max);
    if (!staging)
        return false;                /* both input buffers in flight */

    pvf_record_t rec;
    UINT n;
    if (fsr_lseek(&vp.file, vp.index[frame]) != FR_OK ||
        fsr_read(&vp.file, &rec, sizeof(rec), &n) != FR_OK || n != sizeof(rec) ||
        rec.video_len > max) {
        static bool said;                /* once: a corrupt file repeats this per frame */
        if (!said) {
            said = true;
            LOG_INFO("videoplayer: bad record %"PRIu32"\n", frame);
        }
        h264dec_cancel_input();
        return false;
    }

    uint32_t vlen = (rec.video_len + 3u) & ~3u;
    if (!read_chunked(staging, vlen)) {
        h264dec_cancel_input();
        vp.feed_fail++;
        return false;
    }

    if (with_audio && vp.audio_present && rec.audio_len) {
        /* Straight from SD into the audio ring, in one or two pieces if
           it wraps. A frame that does not fit (ring full) is skipped -
           the pacing loop never lets that happen in practice. */
        uint32_t frames = rec.audio_len / 4u;
        if (frames <= audio_free_frames()) {
            while (frames) {
                uint32_t contig;
                int16_t *dst = audio_write_ptr(&vp.producer, &contig);
                if (!dst || !contig)
                    break;
                if (contig > frames)
                    contig = frames;
                if (fsr_read(&vp.file, dst, contig * 4u, &n) != FR_OK || n != contig * 4u)
                    break;
                audio_commit(contig);
                frames -= contig;
            }
        }
    }

    /* pts carries the frame number so the display side knows what it is
       looking at without any other bookkeeping. Never an EOS: after one
       the component takes nothing until it is flushed, and a flush was
       found not to be enough to get it decoding again. */
    if (!h264dec_submit_input(rec.video_len, (int64_t)frame, false)) {
        vp.feed_fail++;
        return false;
    }
    if (count)
        vp.in_flight++;
    vp.feeds++;
    return true;
}

/* Feed record 'frame'. A still ('eos' - the name is historical) is made
   the way the decoder naturally works: it emits picture N when picture
   N+1 arrives, so the same access unit is submitted twice. The duplicate
   is not counted in in_flight - it stays inside the decoder until the
   next flush (a seek, play, or reverse step), which is what h264dec_
   resume() in those paths is for. If both staging buffers are not free
   the duplicate is owed and the poll task sends it. */
static bool feed_frame(uint32_t frame, bool with_audio, bool eos)
{
#ifdef DEBUG
    uint32_t t0 = RPI_GetSystemTime();
#endif
    if (!submit_au(frame, with_audio, true))
        return false;
    if (eos) {
        if (!submit_au(frame, false, false))
            vp.dup_owed = frame + 1u;   /* 1-based so 0 = none */
    }
#ifdef DEBUG
    uint32_t dt = RPI_GetSystemTime() - t0;
    if (dt > vp.feed_max_us) vp.feed_max_us = dt;
#endif
    return true;
}

/* Decoded frame callback - runs inside h264dec_poll(); record only. */
static void frame_decoded(uint32_t phys, int64_t pts, bool eos)
{
    if (eos && !phys)
        return;
    vp.frames_back++;
    if (vp.in_flight > 0)
        vp.in_flight--;
    if (vp.pending_phys && vp.pending_phys != vp.displayed_phys) {
        /* Overrun: a frame was never displayed (e.g. seek burst). Give
           its buffer back so the decoder is not starved. */
        h264dec_recycle_output(vp.pending_phys);
    }
    vp.pending_phys = phys;
    vp.pending_pts = pts;
}

/* The Beeb's own 8x8 glyphs (framebuffer/fonts/bbc.fnt.h, 8 bytes per
   character, MSB = leftmost pixel) render the VP415-style on-screen
   picture number - one font in the image, not two. */
extern const uint8_t fontbbc[];

/* Draw a number of 'digits' digits (the picture number: 5, the chapter: 2)
   into a frame's Y plane, 2x scaled, at the top left - the frame buffers are
   in the VC heap (uncached), so the HVS sees the pixels immediately. Chroma
   is left alone: white text. */
static void draw_number(uint32_t phys, uint32_t value, int digits)
{
    uint8_t *y = (uint8_t *)(uintptr_t)phys;
    uint32_t w = vp.hdr.width;
    uint32_t x0 = 32, y0 = 28;

    for (int digit = digits - 1; digit >= 0; digit--) {
        uint32_t d = value % 10u;
        value /= 10u;
        uint32_t dx = x0 + (uint32_t)digit * 20u;
        const uint8_t *glyph = &fontbbc[(uint32_t)('0' + d) * 8u];
        for (uint32_t row = 0; row < 8; row++) {
            uint8_t bits = glyph[row];
            for (uint32_t col = 0; col < 8; col++) {
                uint8_t v = (bits & (0x80u >> col)) ? 0xEB : 0x10;
                uint8_t *p = y + (y0 + row * 2u) * w + dx + col * 2u;
                p[0] = p[1] = v;
                p[w] = p[w + 1] = v;
            }
        }
    }
}

/* Showing a picture is split across two contexts, because the timing has to
   be exact but the work around it cannot run in an interrupt.
 *
 *   arm  (poll loop) - draw the picture number, hand the buffer over
 *   commit (vsync IRQ) - three register writes, nothing else
 *   reap (poll loop)  - recycle the previous buffer through MMAL, count it
 *
 * The commit must happen inside the end-of-frame interrupt: the HVS latches
 * the plane pointers at its next fetch, so writing them during blanking gives
 * the picture a whole number of refreshes and cannot tear.  Writing them from
 * the poll loop - even gated on "a vsync has happened" - lands wherever the
 * loop happens to be, up to a poll pass (tens of ms) later, which is halfway
 * down a frame: torn, and 1, 2 or 3 refreshes per picture at random.  At
 * 50 Hz with 25 fps material a correct commit is every second refresh,
 * exactly, which the "gap" figures in /status report (DEBUG builds). */
static volatile uint32_t vp_armed_phys;      /* handed to the IRQ */
static volatile uint32_t vp_committed_phys;  /* what the IRQ programmed */
#ifdef DEBUG
/* Cadence is measured AT THE COMMIT, not when the poll loop notices it:
   sampling in the poll loop measures poll jitter (1-3 refreshes) and says
   nothing about what the display did.  DEBUG only: it is work in the
   vsync IRQ. */
static volatile uint32_t vp_commit_vsync;    /* count at the last commit */
static volatile uint8_t  vp_gap_min, vp_gap_max;
static volatile uint32_t vp_commit_irq, vp_commit_poll;
#endif

/* IRQ context (and the poll-loop fallback below, IRQs masked): register
   writes only. */
void videoplayer_vsync_flip(void)
{
    uint32_t phys = vp_armed_phys;
    if (!phys)
        return;
    /* The rule every display-list write keeps: only between HVS frames (see
       screen_between_frames).  An end of frame serviced late leaves the
       picture armed for the next one - shown a refresh later, rather than
       its pointers written mid-frame. */
    if (!screen_between_frames())
        return;
    vp_armed_phys = 0;
#ifdef DEBUG
    {
        uint32_t v = screen_vsync_count();
        uint32_t gap = v - vp_commit_vsync;      /* refreshes the last one held */
        if (vp_commit_vsync && gap && gap < 255u) {
            if (!vp_gap_min || gap < vp_gap_min) vp_gap_min = (uint8_t)gap;
            if (gap > vp_gap_max) vp_gap_max = (uint8_t)gap;
        }
        vp_commit_vsync = v;
    }
    vp_commit_irq++;
#endif
    uint32_t w = vp.hdr.width, h = vp.hdr.height;
    screen_set_YUV_pointers(YUV_PLANE,
                            phys,
                            phys + w * h,                      /* Cb (U) */
                            phys + w * h + (w / 2) * (h / 2)); /* Cr (V) */
    vp_committed_phys = phys;
}

/* Poll loop: prepare the next picture and hand it to the interrupt. */
static void arm_flip(void)
{
    uint32_t phys = vp.pending_phys;
    if (!phys)
        return;
    vp.pending_phys = 0;
    if (vp_show_chapter) {
        /* Nothing before the first chapter, as a picture with no chapter
           code shows none. */
        const chapter_table_t *t = vp_chapters();
        int c = chapters_at(t, (uint32_t)vp.pending_pts + 1u);
        if (c >= 0)
            draw_number(phys, t->number[c], 2);
    } else if (vp.show_picture) {
        draw_number(phys, (uint32_t)vp.pending_pts + 1u, 5);
    }
    vp.armed_pts = vp.pending_pts;
    vp.flip_wait_since = RPI_GetSystemTime();
    vp.flip_wait_vsync = screen_vsync_count();
    vp_armed_phys = phys;
}

/* Poll loop: pick up what the interrupt showed - MMAL calls and the
   bookkeeping cannot run in interrupt context.  Also covers the case where
   no end of frame is being serviced at all: after a frame period with none,
   commit from here instead, so the video can never freeze waiting for an
   edge that will not come.  Only then - while ends of frame are being
   counted, a picture still armed was held for a late one and the next one
   takes it; writing it from here would land wherever the loop is, mid-frame. */
static void reap_flip(void)
{
    if (vp_armed_phys) {
        uint32_t limit = vp.frame_period_us ? vp.frame_period_us : 40000u;
        if ((int32_t)(RPI_GetSystemTime() - vp.flip_wait_since) >= (int32_t)limit &&
            screen_vsync_count() == vp.flip_wait_vsync) {
#ifdef DEBUG
            vp_commit_poll++;                  /* no vsync IRQ: don't stall */
#endif
            /* IRQs masked: the IRQ is the other reader and clearer of
               vp_armed_phys, and must not flip the same picture between our
               read and our clear.  IRQ only - FIQ (the bus) stays live. */
            unsigned int cpsr = _disable_irq_cspr();
            videoplayer_vsync_flip();
            _restore_cpsr(cpsr);
        }
    }

    uint32_t phys = vp_committed_phys;
    if (!phys || phys == vp.displayed_phys)
        return;

    if (!vp.plane_on) {
        /* A real frame exists now.  Show it unless the host has switched the
           disc video off with E0 - the plane still may not be enabled
           without a frame, so the two conditions are separate. */
        vp.plane_on = true;
        if (!vp_video_off)
            screen_plane_enable(YUV_PLANE, true);
    }
    if (vp.displayed_phys)
        h264dec_recycle_output(vp.displayed_phys);
    vp.displayed_phys = phys;
    vp.flips++;
    vp.cur_picture = (uint32_t)vp.armed_pts + 1u;
}

/* ------------------------------------------------------------------ */
/* Poll task                                                          */
/* ------------------------------------------------------------------ */

static void pvf_reopen(void);
static void vp_bring_up(void);
static bool pvf_open_file(void);
static void reset_speed(void);

static void videoplayer_poll(void)
{
    /* The share holding the video went (storage=smb link loss): as a
       jukebox to an empty drive - the reopen fails, the plane goes black. */
    if (vp.open && fsr_lost(&vp.file))
        vp.reopen = true;
    if (vp.reopen) {
        vp.reopen = false;
        if (vp.open)
            pvf_reopen();
        else
            vp.lazy_pending = true;  /* new directory: bring up on first use */
    }
    if (!vp.open)
        return;

    h264dec_poll();
    reap_flip();                     /* pick up whatever the IRQ showed */

    if (vp.dup_owed) {
        if (submit_au(vp.dup_owed - 1u, false, false))
            vp.dup_owed = 0;
    }

    /* Feed the PWM before any SD work: the DMA runway is short and a
       seek-burst of AU reads below can exceed it (the core also pumps
       from its own poll; this is the early call) */
    audio_pump();

    /* Pending random access? Flush whatever is mid-pipeline first. */
    if (vp.seek_frame >= 0) {
        uint32_t target = (uint32_t)vp.seek_frame;
#ifdef DEBUG
        uint32_t t0 = RPI_GetSystemTime();
#endif
        h264dec_resume();            /* discard stale pictures and a held still duplicate */
#ifdef DEBUG
        uint32_t dt = RPI_GetSystemTime() - t0;
        if (dt > vp.resume_max_us) vp.resume_max_us = dt;
#endif
        vp.in_flight = 0;
        vp.dup_owed = 0;
        vp.tail_pushed = false;
        /* A decoded picture still waiting for a display slot belongs to the
           position we are leaving: arm_flip would put it on screen for a
           refresh or two before the sought one lands - a visible flash of
           the wrong frame. Hand its buffer back.
           vp_armed_phys is deliberately NOT touched: the vsync IRQ already
           has it and the HVS may be scanning it, so cancelling would race
           the compositor and could recycle a buffer still on screen. */
        if (vp.pending_phys && vp.pending_phys != vp.displayed_phys)
            h264dec_recycle_output(vp.pending_phys);
        vp.pending_phys = 0;
        audio_flush();

        bool play = (vp.seek_op == 'N') ||
                    (vp.seek_op == 'Q' && vp.prev_mode == VP_PLAY);
        if (play)
            reset_speed();           /* goto-and-play is normal speed with sound */
        if (feed_frame(target, play, !play)) {
            vp.seek_frame = -1;
            vp.next_frame = target + 1u;
            /* The player is logically AT this picture the moment the AU is
               fed, not when the flip reaches the screen - reap_flip sets
               the same value a frame later. Without this, a transport
               command arriving in between resumes from the previous
               position (or 0 before anything has been displayed), which is
               what made *PLAY after a *FRAME restart the disc. */
            vp.cur_picture = target + 1u;
            vp.mode = play ? VP_PLAY : VP_STILL;
            vp.next_frame_due = RPI_GetSystemTime() + vp.frame_period_us;
        }
        /* else: staging busy, retry next poll */
    }

    switch (vp.mode) {
    case VP_PLAY: {
        /* Keep the decoder pipeline primed (up to 2 AUs deep) */
        uint32_t limit = vp.stop_picture ? vp.stop_picture : vp.hdr.frame_count;
        if (limit > vp.hdr.frame_count)
            limit = vp.hdr.frame_count;   /* register set before the file was open */
        while (vp.in_flight < 2 && vp.next_frame < limit) {
            if (!feed_frame(vp.next_frame, vp.play_audio, false))
                break;
            vp.next_frame += vp.stride ? vp.stride : 1u;
        }
        /* The decoder emits a picture only when the next one arrives, so
           the last picture of the range needs a pusher: submit it again
           (uncounted, like a still's duplicate) once everything else is
           in. The flush below discards the duplicate. */
        if (vp.next_frame >= limit && vp.in_flight == 1 && !vp.tail_pushed) {
            if (submit_au(limit - 1u, false, false))
                vp.tail_pushed = true;
        }

        /* Display at the frame rate, on a frame boundary */
        {
            uint32_t now = RPI_GetSystemTime();
            if (vp.pending_phys && !vp_armed_phys &&
                (int32_t)(now - vp.next_frame_due) >= 0) {
                arm_flip();                       /* the IRQ shows it */
                vp.next_frame_due += vp.frame_period_us;
            }
        }

        /* End of play range -> still on the last picture. The stop
           register is one-shot, as on the real player: reaching it clears
           it, so a later bare 'N' plays on rather than instantly
           re-stilling. */
        /* With a stride the last displayed picture can fall short of the
           limit by up to stride-1 - the range still ended */
        if (vp.cur_picture + (vp.stride ? vp.stride : 1u) > limit &&
            !vp.in_flight && !vp.pending_phys) {
            vp.mode = VP_STILL;
            vp.tail_pushed = false;
            audio_flush();
            if (vp.stop_picture && vp.cur_picture >= vp.stop_picture) {
                vp.stop_picture = 0;
                vp_stop_reached = true;  /* the F-code layer owes an A2 */
            }
            h264dec_resume();
        }
        break;
    }

    case VP_PLAY_REV: {
        /* Forward play's pipeline fed backwards.  Every picture is an IDR,
           so the decoder takes them in any order, and as going forwards the
           next AU pushes the previous picture out: one SD read per picture,
           up to 2 in flight.  The stop register ends the range here too
           (VFS *PLAY <start>,<end> with end < start sends 'O'); a record
           below 'low' is not played. */
        const uint32_t step = vp.stride ? vp.stride : 1u;
        const uint32_t low = (vp.stop_picture && vp.stop_picture <= vp.cur_picture)
                           ? vp.stop_picture - 1u : 0u;
        while (vp.in_flight < 2 && vp.next_frame > low) {
            uint32_t rec = vp.next_frame - 1u;
            if (!feed_frame(rec, false, false))
                break;
            vp.last_fed = rec;
            vp.next_frame = (rec >= low + step) ? rec + 1u - step : low;
        }
        /* The last picture needs a pusher, as at the end of forward play */
        if (vp.next_frame <= low && vp.in_flight == 1 && !vp.tail_pushed) {
            if (submit_au(vp.last_fed, false, false))
                vp.tail_pushed = true;
        }

        /* Display at the frame rate, on a frame boundary */
        {
            uint32_t now = RPI_GetSystemTime();
            if (vp.pending_phys && !vp_armed_phys &&
                (int32_t)(now - vp.next_frame_due) >= 0) {
                arm_flip();
                vp.next_frame_due += vp.frame_period_us;
            }
        }

        /* Ended once the last picture fed is the one on screen: cur_picture
           only follows a flip when it is reaped, a pass after the commit */
        if (vp.next_frame <= low && !vp.in_flight && !vp.pending_phys &&
            vp.cur_picture == vp.last_fed + 1u) {
            vp.mode = VP_STILL;
            vp.tail_pushed = false;
            /* Stopped on the register's picture (with a stride, up to
               stride-1 above it) - not at picture 1 under a forward
               register still set above us */
            if (vp.stop_picture && vp.cur_picture >= vp.stop_picture &&
                vp.cur_picture < vp.stop_picture + step) {
                vp.stop_picture = 0;
                vp_stop_reached = true;  /* the F-code layer owes an A2 */
            }
            h264dec_resume();
        }
        break;
    }

    case VP_STILL:
    case VP_IDLE:
    default:
        if (vp.pending_phys && !vp_armed_phys)
            arm_flip();              /* shown at the next frame boundary */
        break;
    }

    audio_pump();
}

/* ------------------------------------------------------------------ */
/* F-code control surface                                             */
/* ------------------------------------------------------------------ */

/* E0 / E1 - switch the disc video off or on.  Independent of plane_on: the
   plane is still only enabled once a real decoded frame exists. */
void videoplayer_set_video(bool on)
{
    vp_video_off = !on;
    if (vp.plane_on)
        screen_plane_enable(YUV_PLANE, on);
}

/* True once, when the stop register has been reached.  The VP415 gives the
   stop acknowledgement then, not when the register is loaded. */
bool videoplayer_take_stop_reached(void)
{
    bool hit = vp_stop_reached;
    vp_stop_reached = false;
    return hit;
}

bool videoplayer_active(void)
{
    return vp.open;
}

/* For the ?P player-status reply: a goto is outstanding until the poll
   loop has serviced it. */
bool videoplayer_seeking(void)
{
    return vp.seek_frame >= 0;
}

bool videoplayer_audio_enabled(int channel)
{
    return (channel >= 0 && channel < 2) ? vp.audio_on[channel] : false;
}

/* The VFS directory a bring-up has already failed on. Retrying it costs an
   SD directory walk inside the SCSI poll on EVERY display F-code, and on a
   menu side (no video.pvf at all) that is the normal steady state. */
static int32_t vp_failed_dir = -1;

void videoplayer_media_changed(void)
{
    /* Called from the jukebox/remount paths, possibly in FIQ context: just
       note it; the poll task does the file work. */
    vp.reopen = true;
    vp_failed_dir = -1;          /* a new side is worth trying again */
    vp_chap_dir = -1;            /* and its chapters read again */
}

/* SD card eject (filesystemEject): the file is going, so the poll drops it
   and - the reopen finding no card - blanks the plane rather than leave the
   last frame up while the card is out.  Insert remounts, which calls
   videoplayer_media_changed again and brings the picture back. */
static bool videoplayer_eject(void)
{
    videoplayer_media_changed();
    return true;
}

/* The VFS jukebox directory changed, or the card was remounted (which
   invalidates every open FIL): drop the file and index, reopen whatever
   video the new directory holds, and show its picture 1. The decoder and
   the frame buffers stay up. */
static void pvf_reopen(void)
{
    if (!h264dec_running())
        return;                      /* never came up: nothing to reopen into */

    bool     was_open = vp.open;
    uint32_t prev_pic = vp.cur_picture;
    char     prev_path[sizeof(pvf_path)];
    memcpy(prev_path, pvf_path, sizeof(prev_path));

    if (vp.open) {
        h264dec_resume();            /* discard anything in flight */
        vp.in_flight = 0;
        vp.dup_owed = 0;             /* the old file's owed still is void */
        audio_flush();
        fsr_close(&vp.file);
        free(vp.index);
        vp.index = NULL;
        vp.open = false;
    }
    vp.mode = VP_STILL;
    vp.seek_frame = -1;
    /* Hand the pending frame buffer back before dropping the reference.
       pending_phys names a buffer the decoder returned, so its slot is
       with_caller = true and arm_output_buffers skips it - dropping the name
       leaked it.  With NUM_FRAME_BUFFERS == 2 one media change during
       playback (the play loop runs up to 2 AUs ahead, so pending_phys is
       usually set) left the decoder single-buffered, and a second left it
       with none: the picture freezes until a Beeb BREAK.  frame_decoded()
       and the seek branch both recycle first, the latter with a comment
       explaining exactly why; this path did not. */
    if (vp.pending_phys && vp.pending_phys != vp.displayed_phys)
       h264dec_recycle_output(vp.pending_phys);
    vp.pending_phys = 0;
    vp_armed_phys = 0;               /* buffers are about to go back */
    vp_committed_phys = 0;
    vp.stop_picture = 0;

    uint32_t old_w = vp.hdr.width, old_h = vp.hdr.height;
    if (!pvf_open_file()) {
        /* Reopen failed (no video in the new directory): blank the plane -
           consistent with the no-automatic-display rule. */
        screen_plane_enable(YUV_PLANE, false);
        vp.plane_on = false;
        if (vp.audio_present)
            audio_release(&vp.producer);
        vp.audio_present = false;
        return;
    }
    if (vp.hdr.width != old_w || vp.hdr.height != old_h) {
        /* The decoder and the GPU frame buffers were sized at boot;
           decoding a different geometry into them corrupts GPU memory.
           A dimension change needs a Beeb reset (full re-init). */
        LOG_INFO("videoplayer: %s is %"PRIu32"x%"PRIu32", player is %"PRIu32"x%"PRIu32" - reset to switch\n",
                 pvf_path, vp.hdr.width, vp.hdr.height, old_w, old_h);
        fsr_close(&vp.file);
        free(vp.index);
        vp.index = NULL;
        vp.hdr.width = old_w;
        vp.hdr.height = old_h;
        screen_plane_enable(YUV_PLANE, false);   /* never a stale frame */
        vp.plane_on = false;
        if (vp.audio_present)
            audio_release(&vp.producer);   /* the synths get the sound back */
        vp.audio_present = false;
        return;
    }
    /* A DIFFERENT disc side (VFS jukebox / eject flip): blank the h264
       frame buffers to black I420 so no later plane enable can ever
       re-show the previous disc's last frame.  A same-path reopen (card
       remount, repoke of the current directory) keeps its frames -
       blanking there would black out a playing disc for nothing. */
    if (strcmp(prev_path, pvf_path) != 0) {
        for (int i = 0; i < NUM_FRAME_BUFFERS; i++) {
            if (vp.buf_phys[i]) {
                uint8_t *bp = (uint8_t *)(uintptr_t)vp.buf_phys[i];
                memset(bp, 0x10, vp.hdr.width * vp.hdr.height);
                memset(bp + vp.hdr.width * vp.hdr.height, 0x80,
                       vp.hdr.width * vp.hdr.height / 2u);
            }
        }
    }

    vp.frame_period_us = (uint32_t)((uint64_t)1000000 * vp.hdr.fps_den / vp.hdr.fps_num);
    /* audio_rate is the one header field nothing else validates: a corrupt
       value must not reach the PWM/HDMI clock divisors */
    vp.audio_present = (vp.hdr.audio_rate >= 8000 && vp.hdr.audio_rate <= 192000);
    if (vp.audio_present) {
        vp.producer.rate = vp.hdr.audio_rate;
        vp.producer.latency_frames = (vp.hdr.audio_bytes_per_frame / 4u) * 8u;
        vp.producer.name = "video";
        vp.producer.dma_frames = AUDIO_DMA_FRAMES_MAX;
        audio_claim(&vp.producer);
        vp.audio_on[0] = vp.audio_on[1] = true;
    }
    vp.open = true;
    /* Reselecting the same video (an ADFS-side jukebox, or a poke naming
       the current directory, both of which remount and so invalidate the
       old FIL) must not rewind a playing disc: reopen at the old picture. */
    uint32_t start_pic = 1;
    if (was_open && strcmp(prev_path, pvf_path) == 0 &&
        prev_pic >= 1 && prev_pic <= vp.hdr.frame_count)
        start_pic = prev_pic;
    vp.cur_picture = start_pic;
    vp.next_frame  = start_pic;      /* see vp_bring_up */
    /* No automatic display: after a media change the old frame is stale -
       blank the plane and wait for the Beeb's next player command. */
    vp.mode = VP_STILL;
    screen_plane_enable(YUV_PLANE, false);
    vp.plane_on = false;
}

uint32_t videoplayer_picture_number(void)
{
    return vp.cur_picture;
}

const char *videoplayer_status(void)
{
    static char buf[384];
    static char closed[40];
    snprintf(closed, sizeof closed, "closed d%d arm%d last:%s",
             filesystemGetLunDirectoryVFS(), vp.lazy_pending ? 1 : 0, vp_fail);
#ifdef DEBUG
    snprintf(buf, sizeof buf, "%s mode %d pic %lu seek %ld inflight %ld feeds %lu fail %lu back %lu flips %lu gap %u-%u irq %lu late %lu resume_max %luus feed_max %luus clmt %lu%s",
             vp.open ? pvf_path : closed, (int)vp.mode, (unsigned long)vp.cur_picture,
             (long)vp.seek_frame, (long)vp.in_flight, (unsigned long)vp.feeds,
             (unsigned long)vp.feed_fail, (unsigned long)vp.frames_back,
             (unsigned long)vp.flips,
             (unsigned int)vp_gap_min, (unsigned int)vp_gap_max,
             (unsigned long)vp_commit_irq, (unsigned long)vp_commit_poll,
             (unsigned long)vp.resume_max_us,
             (unsigned long)vp.feed_max_us, (unsigned long)vp.clmt_entries,
             vp.file.cltbl ? "" : " (slow seeks)");
#else
    snprintf(buf, sizeof buf, "%s mode %d pic %lu seek %ld inflight %ld feeds %lu fail %lu back %lu flips %lu clmt %lu%s",
             vp.open ? pvf_path : closed, (int)vp.mode, (unsigned long)vp.cur_picture,
             (long)vp.seek_frame, (long)vp.in_flight, (unsigned long)vp.feeds,
             (unsigned long)vp.feed_fail, (unsigned long)vp.frames_back,
             (unsigned long)vp.flips, (unsigned long)vp.clmt_entries,
             vp.file.cltbl ? "" : " (slow seeks)");
#endif
    /* Display state, the ground truth for "the plane is black": what is
       enabled, what is scanned out, what is waiting, and what the F-code
       layer last asked for. */
    size_t o = strlen(buf);
    snprintf(buf + o, sizeof buf - o, " | plane %s vid %s disp %lx pend %lx arm %lx dup %lu stop %lu op %c",
             vp.plane_on ? "on" : "off", vp_video_off ? "OFF" : "on",
             (unsigned long)vp.displayed_phys, (unsigned long)vp.pending_phys,
             (unsigned long)vp_armed_phys, (unsigned long)vp.dup_owed,
             (unsigned long)vp.stop_picture, vp.seek_op ? vp.seek_op : '-');
    return buf;
}


/* First player use: perform the deferred bring-up once. */
static void vp_ensure(void)
{
    if (!vp.open && vp.lazy_pending) {
        int32_t dir = (int32_t)filesystemGetLunDirectoryVFS();
        if (dir == vp_failed_dir)
            return;                  /* known to have no video: fail free */
        vp.lazy_pending = false;
        if (h264dec_running() && vp.buf_phys[0] != 0)
            pvf_reopen();            /* decoder AND its output buffers still
                                        live (jukebox path): a second bring-up
                                        would double-register buffers */
        else
            vp_bring_up();           /* fresh, or post-BREAK: videoplayer_init
                                        released the buffers (buf_phys zeroed
                                        by its memset) though the decoder
                                        component may still be running */
        /* A failed attempt re-arms, but only for a DIFFERENT side: the
           re-arm exists so a jukebox to a side that does have video works
           without a Beeb reset, and videoplayer_media_changed clears the
           latch for exactly that case. Re-probing the same empty directory
           buys nothing and starves the Beeb. */
        if (!vp.open) {
            vp.lazy_pending = true;
            vp_failed_dir = dir;
        }
    }
}

void videoplayer_goto(uint32_t picture, char op)
{
    if (picture == 0)
        return;

    switch (op) {
    /* The registers only store a number: programming them must not wake
       the lazy player (no file access until a display command). With the
       player closed the header is unknown, so the play path clamps the
       stop register against frame_count at its point of use. */
    case 'S':                        /* stop register */
        if (vp.open && picture > vp.hdr.frame_count)
            picture = vp.hdr.frame_count;
        vp.stop_picture = picture;
        return;
    case 'I':                        /* info register */
        if (vp.open && picture > vp.hdr.frame_count)
            picture = vp.hdr.frame_count;
        return;
    case 'R':                        /* goto & still */
    case 'N':                        /* goto & play */
    case 'Q':                        /* goto & previous mode */
        break;                       /* the display ops - the only ones
                                        allowed to wake the lazy player */
    default:
        return;
    }

    vp_ensure();
    if (!vp.open)
        return;
    if (picture > vp.hdr.frame_count)
        picture = vp.hdr.frame_count;

    vp.prev_mode = (vp.mode == VP_PLAY) ? VP_PLAY : VP_STILL;
    vp.seek_frame = (int32_t)(picture - 1u);
    vp.seek_op = op;
}

/* The .pvf's own frame period; only meaningful with a file open */
static uint32_t nominal_period_us(void)
{
    if (!vp.hdr.fps_num)
        return 40000;                /* no file: any sane value */
    return (uint32_t)((uint64_t)1000000 * vp.hdr.fps_den / vp.hdr.fps_num);
}

/* Normal-speed transport: back to nominal pacing with sound */
static void reset_speed(void)
{
    vp.frame_period_us = nominal_period_us();
    vp.stride = 1;
    vp.play_audio = true;
}

void videoplayer_play_fwd(void)
{
    vp_ensure();
    if (!vp.open)
        return;
    reset_speed();

    /* A goto is still queued: make it a goto-and-play and let the poll's
       seek branch run it. Starting the play here instead is undone a
       moment later - that branch re-derives the mode from seek_op, and an
       'R' goto resolves to VP_STILL, silently swallowing the play. */
    if (vp.seek_frame >= 0) {
        vp.seek_op = 'N';
        return;
    }

    if (vp.mode != VP_PLAY) {
        /* Resume from the picture on screen. This path discards whatever is
           mid-pipeline (in_flight = 0 + h264dec_resume below), and the play
           loop runs up to 2 AUs ahead of the display, so resuming from
           next_frame instead would skip the pictures it throws away - a
           dropped frame on every pause/resume. The seek branch keeps
           cur_picture current, so the stale-position case is covered there. */
        vp.next_frame = vp.cur_picture;      /* picture is 1-based */
        vp.in_flight = 0;
        vp.dup_owed = 0;
        vp.tail_pushed = false;
        h264dec_resume();
        audio_flush();
        vp.mode = VP_PLAY;
#ifdef DEBUG
        vp_gap_min = vp_gap_max = 0;             /* fresh cadence stats */
#endif
        vp.next_frame_due = RPI_GetSystemTime() + vp.frame_period_us;
    }
}

void videoplayer_play_rev(void)
{
    vp_ensure();
    if (!vp.open)
        return;
    reset_speed();
    h264dec_resume();
    vp.in_flight = 0;
    vp.dup_owed = 0;
    vp.tail_pushed = false;
    /* the picture before the one on screen (pictures 1-based, records 0);
       last_fed starts as the one on screen, for a range with nothing in it */
    vp.next_frame = vp.cur_picture > 1u ? vp.cur_picture - 1u : 0u;
    vp.last_fed = vp.cur_picture ? vp.cur_picture - 1u : 0u;
    audio_flush();
    vp.mode = VP_PLAY_REV;
    vp.next_frame_due = RPI_GetSystemTime() + vp.frame_period_us;
}

/* Halt/pause stop motion that is already showing: on a closed player
   there is nothing to stop, and the VFS ROM sends '*' from its own init
   path - so neither may wake the lazy player (5s of SD/GPU bring-up
   inside one poll pass starves the Beeb's FS handshake). */
void videoplayer_halt(void)
{
    if (!vp.open)
        return;
    vp.mode = VP_STILL;
    audio_flush();                   /* sound stops with the picture */
}

void videoplayer_pause(void)
{
    if (!vp.open)
        return;
    vp.mode = VP_STILL;
    audio_flush();
}

void videoplayer_step(int delta)
{
    vp_ensure();
    if (!vp.open || vp.cur_picture == 0)
        return;
    int32_t target = (int32_t)vp.cur_picture + delta;   /* new picture, 1-based */
    if (target < 1)
        target = 1;
    videoplayer_goto((uint32_t)target, 'R');
}

void videoplayer_speed(uint32_t value, bool fast)
{
    if (value < 2u)
        value = 2u;
    if (fast) {
        if (value > 40u)
            value = 40u;
        vp.speed_fast = value;
    } else {
        if (value > 250u)
            value = 250u;
        vp.speed_slow = value;
    }
}

/* Slow motion: every picture held for 'speed' fields, silent */
static void start_motion(vp_mode_t mode, uint32_t period_us, uint32_t stride)
{
    if (!vp.open)
        return;
    if (!period_us)
        period_us = nominal_period_us();
    h264dec_resume();
    vp.in_flight = 0;
    vp.dup_owed = 0;
    vp.tail_pushed = false;
    audio_flush();
    vp.frame_period_us = period_us;
    vp.stride = stride;
    vp.play_audio = false;
    vp.next_frame = vp.cur_picture;  /* see videoplayer_play_fwd */
    if (mode == VP_PLAY_REV) {       /* one past the record 'stride' back */
        vp.next_frame = vp.cur_picture > stride ? vp.cur_picture - stride : 0u;
        vp.last_fed = vp.cur_picture ? vp.cur_picture - 1u : 0u;
    }
    vp.mode = mode;
    vp.next_frame_due = RPI_GetSystemTime() + period_us;
}

/* Slow: 2/xxx x normal -> each picture held xxx/2 frame times, i.e. a
   period of 20000*xxx us (xxx=2 is the nominal 40 ms). */
void videoplayer_slow_fwd(void)
{
    vp_ensure();
    start_motion(VP_PLAY, 20000u * (vp.speed_slow ? vp.speed_slow : 6u), 1u);
}

void videoplayer_slow_rev(void)
{
    vp_ensure();
    start_motion(VP_PLAY_REV, 20000u * (vp.speed_slow ? vp.speed_slow : 6u), 1u);
}

/* Fast: xxx/2 x normal. The SD card sustains barely more than 25 AUs/s,
   so speed comes from skipping pictures (every one is an IDR): stride =
   xxx/2 at the nominal frame rate. Fractional factors round down, so
   S3F (1.5x) plays at normal speed - a documented approximation. */
static void fast_motion(vp_mode_t mode)
{
    vp_ensure();
    uint32_t stride = (vp.speed_fast ? vp.speed_fast : 6u) / 2u;
    if (stride < 1u)
        stride = 1u;
    start_motion(mode, 0, stride);   /* 0 = nominal period */
}

void videoplayer_fast_fwd(void)  { fast_motion(VP_PLAY); }
void videoplayer_fast_rev(void)  { fast_motion(VP_PLAY_REV); }

void videoplayer_clear(void)
{
    vp.stop_picture = 0;
}

/* On a still the digits are already burnt into the displayed buffer (or
   missing from it): re-decode the current picture to repaint. */
static void overlay_repaint(void)
{
    if (vp.open && vp.mode == VP_STILL && vp.cur_picture)
        videoplayer_goto(vp.cur_picture, 'R');
}

/* D0 and D1 both switch the chapter number display off (VP415 manual). */
void videoplayer_show_picture_number(bool on)
{
    if (vp.show_picture == on && !vp_show_chapter)
        return;
    vp.show_picture = on;
    vp_show_chapter = false;
    overlay_repaint();
}

/* C1 switches the picture number display off; C0 leaves it off. */
void videoplayer_show_chapter_number(bool on)
{
    if (vp_show_chapter == on)
        return;
    if (on) {
        vp.show_picture = false;
        (void)vp_chapters();     /* read now, not in the flip path */
    }
    vp_show_chapter = on;
    overlay_repaint();
}

void videoplayer_audio_enable(int channel, bool on)
{
    /* audio_set_channel_mute is a core-wide control: unless THIS player
       claimed the audio (open, with a sound track), the core belongs to
       a synth and an A0 sent at a bare VFS LUN must not silence it. */
    if (!vp.open || !vp.audio_present)
        return;
    if (channel >= 0 && channel < 2)
        vp.audio_on[channel] = on;
    audio_set_channel_mute(!vp.audio_on[0], !vp.audio_on[1]);
}

/* ------------------------------------------------------------------ */
/* Init                                                               */
/* ------------------------------------------------------------------ */

static bool pvf_open_file(void)
{
    UINT n;
    filesystemVFSFilePath(filesystemGetLunDirectoryVFS(), PVF_FILENAME, pvf_path, sizeof(pvf_path));
    /* Only the jukeboxed directory's own video: a jukebox to an empty
       directory must stay cheap - no SD work beyond this failed open. */
    if (fsr_open(&vp.file, pvf_path, FA_READ) != FR_OK) {
        vp_fail = "open";
        return false;
    }

    /* Random access seeks constantly: a fast-seek link map makes f_lseek
       O(1) instead of a FAT-chain walk (50-80 ms per *FRAME on a 2.9 GB
       side, enough to starve the audio DMA). Sized by the filesystem
       helper to the file's real fragmentation. */
    static DWORD *clmt;
    static uint32_t clmt_entries;
    if (!filesystemAttachLinkMap(&vp.file, &clmt, &clmt_entries))
        LOG_INFO("videoplayer: %s: no cluster map; seeks will be slow\n", pvf_path);
    vp.clmt_entries = clmt_entries;

    if (fsr_read(&vp.file, &vp.hdr, sizeof(vp.hdr), &n) != FR_OK ||
        n != sizeof(vp.hdr) ||
        vp.hdr.magic != PVF_MAGIC || vp.hdr.version != PVF_VERSION ||
        vp.hdr.frame_count == 0 ||
        vp.hdr.frame_count > 400000 ||   /* bounds the index malloc too */
        vp.hdr.fps_num == 0 || vp.hdr.fps_den == 0 ||
        vp.hdr.audio_bytes_per_frame > 65536 ||
        vp.hdr.width == 0 || vp.hdr.width > 1920 ||
        vp.hdr.height == 0 || vp.hdr.height > 1088) {
        LOG_INFO("videoplayer: bad " PVF_FILENAME " header\n");
        vp_fail = "header";
        fsr_close(&vp.file);
        return false;
    }

    vp.index = malloc(vp.hdr.frame_count * sizeof(uint32_t));
    if (!vp.index) {
        vp_fail = "nomem";
        fsr_close(&vp.file);
        return false;
    }
    if (fsr_lseek(&vp.file, vp.hdr.index_offset) != FR_OK ||
        fsr_read(&vp.file, vp.index, vp.hdr.frame_count * sizeof(uint32_t), &n) != FR_OK ||
        n != vp.hdr.frame_count * sizeof(uint32_t)) {
        LOG_INFO("videoplayer: bad " PVF_FILENAME " index\n");
        vp_fail = "index";
        free(vp.index);
        vp.index = NULL;
        fsr_close(&vp.file);
        return false;
    }

    /* This side's picture alignment (scsi0.cfg LDVideoXoffset/LDVideoYoffset,
       Beeb pixels and rows).  Absent means -5,-2: five pixels left and two rows
       up, where the owner's discs register with the Beeb's graphics.  Read
       here so a jukebox to another side re-applies that side's values. */
    {
        int ax = -5, ay = -2;
        uint8_t dir = (uint8_t)filesystemGetLunDirectoryVFS();
        (void)filesystemReadVFSCfgIntDir(dir, LDVIDEOXOFFSET, &ax);
        (void)filesystemReadVFSCfgIntDir(dir, LDVIDEOYOFFSET, &ay);
        screen_set_video_align(ax, ay);
    }
    return true;
}

/* Abandon the hardware-decode path part way through bring-up: give
   everything back and leave the video plane disabled. The order matters:
   h264dec_reset() first, so the decoder drops its SMEM imports and
   disables the output port, before any frame buffer goes back to the GPU
   pool - otherwise the VideoCore could still be armed to decode into
   memory we have just returned.  A reset that fails leaves them to the
   VideoCore: leaked, never freed under it. */
static void video_give_up(uint32_t handles[NUM_FRAME_BUFFERS])
{
    bool released = h264dec_reset();
    for (int i = 0; i < NUM_FRAME_BUFFERS; i++)
        if (handles[i]) {
            if (released)
                screen_release_buffer(handles[i]);
            handles[i] = 0;
        }
    free(vp.index);
    vp.index = NULL;
    fsr_close(&vp.file);
    vp.open = false;
    screen_plane_enable(YUV_PLANE, false);
    vp.plane_on = false;
}

void videoplayer_init(uint8_t instance, uint8_t address)
{
    (void)instance;
    (void)address;

    screen_plane_enable(YUV_PLANE, false);

    /* Warm re-init (Beeb reset re-runs emulator inits): tear the previous
       instance down FIRST. h264dec_reset() detaches the frame buffers
       from the still-running decoder - without it, releasing the GPU
       buffers below would leave the VideoCore free to DMA into freed
       memory. Then release the heap the old instance held. */
    /* Detach the frame buffers from the decoder even when the player is
       closed (e.g. a reopen that failed into an empty directory leaves the
       decoder up with buffers registered) - the release below must never
       free memory the VideoCore still holds armed.  A reset that fails
       leaves them leaked instead. */
    if (h264dec_running() && !h264dec_reset())
        videobuf_magic2 = 0u;        /* leaked: the VC may still decode into them */
    if (vp.open) {
        fsr_close(&vp.file);
        audio_release(&vp.producer);
    }
    free(vp.index);

    memset(&vp, 0, sizeof(vp));
    vp.seek_frame = -1;

    /* The handle block is only worth anything while the VideoCore instance
       that allocated the buffers lives: across a kernel.now (the VC is not
       reset) and across a BREAK.  Any other boot - power-on, watchdog,
       crash - restarted the VC, so whatever the block holds names nothing,
       or something new; releasing it could free another user's memory.
       Decided once, at the first init, where it is known which boot this
       was; a BREAK re-init keeps the release below. */
    static bool persist_checked;
    if (!persist_checked) {
        persist_checked = true;
        if (!RPI_ChainBooted()) {
            videobuf_magic = 0u;
            videobuf_magic2 = 0u;
            videobuf_persist_clean();
        } else if (videobuf_magic == VIDEOBUF_LINK) {
            /* Only noted: the connection is taken over lazily, by the
               first bring-up, like everything else video. */
            vchiq_adopt(videobuf_handle);
            videobuf_magic = 0u;
            videobuf_handle = 0u;
        }
    }

    /* An older kernel's 4:2:2 still-frame buffer, if we chain-booted from
       one: the still is gone, so just give the memory back. */
    if (videobuf_magic == VIDEOBUF_MAGIC && videobuf_handle != 0u) {
        screen_release_buffer(videobuf_handle);
        videobuf_handle = 0u;
        videobuf_magic = 0u;
    }

    /* Release H264 frame buffers a previous chain-booted kernel leaked */
    if (videobuf_magic2 == VIDEOBUF_MAGIC2) {
        for (int i = 0; i < NUM_FRAME_BUFFERS; i++)
            if (videobuf_handle2(i)) {
                screen_release_buffer(videobuf_handle2(i));
                videobuf_handle2(i) = 0;
            }
        videobuf_magic2 = 0;
    }
    videobuf_persist_clean();

    /* LAZY BRING-UP (2026-08-25): opening the video file, starting the
       hardware decoder and allocating GPU frame buffers used to happen right
       here - at every cold boot AND at every BBC BREAK re-init - putting
       seconds of SD/GPU work (and any SD stall) inside the boot watchdog
       window and the Beeb's FS-probe race. The clean forensics traced a
       watchdog death to videoplayer_poll after a BREAK. Now nothing is
       touched until the Beeb actually uses the player: the first F-code
       player command performs the bring-up (vp_ensure). */
    vp.lazy_pending = true;
    /* Beeb reset returns the video mixer to power-on state: VP gates
       cleared (all layers shown again) and normal keyed palettes - a
       BREAK during VP1/VP5 must not leave layers hidden or the inverted
       highlight palette armed. */
    screen_mixer_reset();
    Pi1MHz_Register_Poll(videoplayer_poll, "video");
    filesystemRegisterEject(videoplayer_eject, NULL);
}

/* kernel.now (chainboot.c, from the main loop, just before the jump): the
   VideoCore is not reset by the jump, so the player shuts itself down
   rather than leave the decoder running on the GPU with nobody behind it.
   Only the player's own output is touched - its plane and its sound.  The
   decoder goes down completely (h264dec_shutdown) and the VCHIQ connection
   is handed on, so the next kernel can play video again without a power
   cycle.  Never a reason not to jump: a step that fails is logged (DEBUG),
   and whatever the VideoCore may still hold is leaked rather than freed
   under it - the frame buffers' handles are then dropped from the block
   instead of left for the next kernel to release.  True if it was clean. */
bool videoplayer_shutdown(void)
{
    vp_armed_phys = 0;               /* the vsync IRQ flips nothing more */
    vp_committed_phys = 0;
    screen_plane_enable(YUV_PLANE, false);
    vp.plane_on = false;
    if (vp.open) {
        fsr_close(&vp.file);
        if (vp.audio_present)
            audio_release(&vp.producer);
        vp.audio_present = false;
        vp.open = false;
    }
    free(vp.index);
    vp.index = NULL;
    vp.pending_phys = vp.displayed_phys = 0;
    vp.mode = VP_IDLE;

    bool clean = h264dec_shutdown();
    if (!clean)
        videobuf_magic2 = 0u;        /* leaked: the VC may still decode into them */
    uint32_t link = vchiq_handover();
    videobuf_magic = link ? VIDEOBUF_LINK : 0u;
    videobuf_handle = link;
    videobuf_persist_clean();
    return clean;
}

/* The deferred bring-up: everything videoplayer_init used to do inline. */
static void vp_bring_up(void)
{
    if (!pvf_open_file()) {
        /* No video file: leave the plane off, the Beeb display is all
           there is to show. */
        LOG_DEBUG("videoplayer_init: no " PVF_FILENAME "\n");
        return;
    }

    vp.frame_bytes = vp.hdr.width * vp.hdr.height * 3u / 2u;
    uint64_t period = (uint64_t)1000000 * vp.hdr.fps_den / vp.hdr.fps_num;
    vp.frame_period_us = (uint32_t)period;

    /* Start the hardware decoder first - if the firmware is start_cd.elf
       this fails cleanly and the video plane simply stays off. */
    if (!h264dec_init(vp.hdr.width, vp.hdr.height, frame_decoded)) {
        LOG_INFO("videoplayer: no hardware decoder - check start.elf/gpu_mem\n");
        vp_fail = "decoder";
        free(vp.index);
        vp.index = NULL;
        fsr_close(&vp.file);
        return;
    }

    /* Zeroed: screen_allocate_buffer does not write the handle when the
       allocation tag itself fails, and the cleanup below tests them */
    uint32_t handles[NUM_FRAME_BUFFERS] = {0};
    for (int i = 0; i < NUM_FRAME_BUFFERS; i++) {
        vp.buf_phys[i] = screen_allocate_buffer(vp.frame_bytes, &handles[i]);
        if (!vp.buf_phys[i]) {
            LOG_INFO("videoplayer: no GPU memory for frames (gpu_mem too small?)\n");
            vp_fail = "gpumem";
            video_give_up(handles);
            return;
        }
        /* black I420 */
        uint8_t *p = (uint8_t *)(uintptr_t)vp.buf_phys[i];
        memset(p, 0x10, vp.hdr.width * vp.hdr.height);
        memset(p + vp.hdr.width * vp.hdr.height, 0x80,
               vp.hdr.width * vp.hdr.height / 2u);
        if (!h264dec_add_output_buffer(vp.buf_phys[i], vp.frame_bytes)) {
            /* Without every output buffer the decoder can never produce a
               frame, so carrying on would leave the screen permanently
               black - give everything back instead. */
            LOG_INFO("videoplayer: output buffer %d not registered\n", i);
            video_give_up(handles);
            return;
        }
    }

    videobuf_magic2 = VIDEOBUF_MAGIC2;
    for (int i = 0; i < NUM_FRAME_BUFFERS; i++)
        videobuf_handle2(i) = handles[i];
    videobuf_persist_clean();

    screen_create_YUV420_plane(YUV_PLANE, vp.hdr.width, vp.hdr.height,
                               vp.buf_phys[0]);
    vp.displayed_phys = 0;           /* nothing decoded on it yet */
    /* Plane stays OFF: nothing is decoded yet - enabling now would put a
       black rectangle over the Beeb display. reap_flip() turns it on
       when the first commanded frame is ready. */

    vp.audio_present = (vp.hdr.audio_rate >= 8000 && vp.hdr.audio_rate <= 192000);
    if (vp.audio_present) {
        /* Take the audio output. Supersedes the Music 5000 (which cannot
           run alongside VFS anyway) or BeebSID; they get it back on the
           next Beeb reset if the video is gone. ~8 video frames of lead
           rides out SD seek bursts. */
        vp.producer.rate = vp.hdr.audio_rate;
        vp.producer.latency_frames = (vp.hdr.audio_bytes_per_frame / 4u) * 8u;
        vp.producer.name = "video";
        vp.producer.dma_frames = AUDIO_DMA_FRAMES_MAX;   /* ride out SD latency spikes */
        audio_claim(&vp.producer);
        vp.audio_on[0] = vp.audio_on[1] = true;
    }

    vp.open = true;
    vp_fail = "-";
    vp.mode = VP_STILL;
    vp.cur_picture = 1;
    /* next_frame is the position the resume commands read; bring-up
       establishes it here because it does not go through the seek path */
    vp.next_frame = vp.cur_picture;
    /* Speeds are NOT reset here: an S F-code may legally arrive before the
       first display command, and bring-up must not clobber it. Zero (the
       init memset) means the VP415 default via the use-site `? : 6u`s. */
    vp.stride = 1;
    vp.play_audio = true;

    Pi1MHz_Register_Poll(videoplayer_poll, "video");

    LOG_INFO("videoplayer: %s %"PRIu32"x%"PRIu32" %"PRIu32" frames%s\n",
             pvf_path, vp.hdr.width, vp.hdr.height, vp.hdr.frame_count,
             vp.audio_present ? " + audio" : "");
}
