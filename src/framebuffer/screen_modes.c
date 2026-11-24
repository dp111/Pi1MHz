#include <stdio.h>
#include <string.h>
#include <inttypes.h>

#include "../rpi/screen.h"
#include "../rpi/base.h"
#include "../Pi1MHz.h"
#include "screen_modes.h"
#include "fonts.h"
#include "teletext.h"
#include "framebuffer.h"
#include "../mouseredirect.h"
#include "bbcscreen.h"

/* The buffer VDU draws into: every set_pixel/fill_hline/scroll uses it. */
unsigned char* fb = NULL;

/* The Master's shadow screen (docs/dev/shadow-screen-plan.md).  Both screens
   share one CRTC, so one mode, palette and VDU state: only the pixels
   differ.  fb_buf[0] is the main screen, fb_buf[1] the shadow one, which
   exists only once a selection has asked for it (fb_shadow_select), only in
   MODEs 0-6, and only for the screen mode it was made for (fb_buf1_screen).
   fb is fb_buf[fb_draw]; the HVS plane shows fb_buf[fb_disp].  Until
   something selects the shadow screen both are 0: one buffer, as ever. */
static unsigned char *fb_buf[2];
static uint32_t fb_handle[2];
static const screen_mode_t *fb_buf1_screen;
static uint8_t fb_draw, fb_disp;
/* Where the CRTC start is, as bytes past the mode's base: hardware scrolls
   move it a row at a time, a full-screen CLS or a MODE puts it back (MEASURED
   on MOS 3.20, src/tests/bbcscreen s7-s12).  Both screens hang off it, so the
   one VDU is not drawing into moves with it (fb_start_move).  fb_tail[n] is
   screen n's bytes off the picture (bbc_screen_move_start). */
static uint32_t fb_start_off;
static uint8_t fb_tail[2][BBC_SCREEN_TAIL_MAX];

/* Last-resort framebuffer.  The VDU code keeps running whatever the GPU says,
   and set_pixel is far too hot to carry a NULL test - so if a buffer cannot be
   obtained at all, fb points here and the mode is shrunk to match, instead of
   being left NULL with every write going through address 0 (the vectors, the
   VPU-shared low RAM at 0x100 and the kernel image itself).  Sized for the
   worst case, 32bpp, so it is valid whatever log2bpp the mode uses. */
#define FB_LAST_RESORT_W  64
#define FB_LAST_RESORT_H  32
static unsigned char fb_last_resort[FB_LAST_RESORT_W * FB_LAST_RESORT_H * 4];

// Maximum number of logical colours
#define NUM_COLOURS 256

typedef struct {
   int x1;
   int y1;
   int x2;
   int y2;
} rectangle_t;

#define SCREEN_PLANE 1

static void fb_start_move(const screen_mode_t *screen, int32_t delta);
static bool shadow_capable(const screen_mode_t *screen);

// ==========================================================================
// Screen Mode Definitions
// ==========================================================================

#define BBC_GAP_COL 0x02

/* NOT const, despite being the largest single .data object: init_screen() and
   the mode-setup path below write ->width, ->height, ->pitch and ->font
   through the pointer get_screen_mode() returns. */
static screen_mode_t screen_modes[] = {
   {
      .mode_num      = 0,
      .width         = 640,
      .height        = 256,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 1,
      .par           = 0.5f
   },
   {
      .mode_num      = 1,
      .width         = 320,
      .height        = 256,
      .xeigfactor    = 2,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 3,
      .par           = 1.0f
   },
   {
      .mode_num      = 2,
      .width         = 160,
      .height        = 256,
      .xeigfactor    = 3,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 4,
      .ncolour       = 15,
      .par           = 2.0f
   },
   {
      .mode_num      = 3,
      .mode_flags    = F_NON_GRAPHICS | F_BBC_GAP,
      .width         = 640,
      .height        = 250,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 1,
      .par           = 0.5f
   },
   {
      .mode_num      = 4,
      .width         = 320,
      .height        = 256,
      .xeigfactor    = 2,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 1,
      .par           = 2.0f
   },
   {
      .mode_num      = 5,
      .width         = 160,
      .height        = 256,
      .xeigfactor    = 3,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 4,
      .ncolour       = 3,
      .par           = 2.0f
   },
   {
      .mode_num      = 6,
      .mode_flags    = F_NON_GRAPHICS | F_BBC_GAP,
      .width         = 320,
      .height        = 250,
      .xeigfactor    = 2,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 1,
      .par           = 1.0f
   },
   // mode 7 is implemented in teletext.c
   {
      .mode_num      = 8,
      .width         = 640,
      .height        = 256,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 3,
      .par           = 0.5f
   },
   {
      .mode_num      = 9,
      .width         = 320,
      .height        = 256,
      .xeigfactor    = 2,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 15,
      .par           = 1.0f
   },
   {
      .mode_num      = 10,
      .mode_flags    = F_FULL_PALETTE,
      .width         = 160,
      .height        = 256,
      .xeigfactor    = 3,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 4,
      .ncolour       = 255,
      .par           = 2.0f
   },
   {
      .mode_num      = 11,
      .mode_flags    = F_GAP,
      .width         = 640,
      .height        = 250,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 3,
      .par           = 0.5f
   },
   {
      .mode_num      = 12,
      .width         = 640,
      .height        = 256,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 15,
      .par           = 0.5f
   },
   {
      .mode_num      = 13,
      .mode_flags    = F_FULL_PALETTE,
      .width         = 320,
      .height        = 256,
      .xeigfactor    = 2,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 255,
      .par           = 2.0f
   },
   {
      .mode_num      = 14,
      .mode_flags    = F_GAP,
      .width         = 640,
      .height        = 250,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 15,
      .par           = 0.5f
   },
   {
      .mode_num      = 15,
      .mode_flags    = F_FULL_PALETTE,
      .width         = 640,
      .height        = 256,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 255,
      .par           = 0.5f
   },
   {
      .mode_num      = 16,
      .width         = 1056,
      .height        = 256,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 15,
      .par           = 0.5f
   },
   {
      .mode_num      = 17,
      .mode_flags    = F_GAP,
      .width         = 1056,
      .height        = 250,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 15,
      .par           = 0.5f
   },
   {
      .mode_num      = 18,
      .width         = 640,
      .height        = 512,
      .xeigfactor    = 1,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 1,
      .par           = 1.0f
   },
   {
      .mode_num      = 19,
      .width         = 640,
      .height        = 512,
      .xeigfactor    = 1,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 3,
      .par           = 1.0f
   },
   {
      .mode_num      = 20,
      .width         = 640,
      .height        = 512,
      .xeigfactor    = 1,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 15,
      .par           = 1.0f
   },
   {
      .mode_num      = 21,
      .mode_flags    = F_FULL_PALETTE,
      .width         = 640,
      .height        = 512,
      .xeigfactor    = 1,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 255,
      .par           = 1.0f
   },
   {
      .mode_num      = 22,
      .width         = 768,
      .height        = 288,
      .xeigfactor    = 0,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 15,
      .par           = 0.5f
   },
   {
      .mode_num      = 23,
      .mode_flags    = F_HIRES_MONO | F_DOUBLE_HEIGHT_VDU_CHARS,
      .width         = 1152,
      .height        = 896,
      .xeigfactor    = 1,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 1,
      .par           = 1.0f
   },
   {
      .mode_num      = 24,
      .mode_flags    = F_FULL_PALETTE,
      .width         = 1056,
      .height        = 256,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 255,
      .par           = 0.5f
   },
   {
      .mode_num      = 25,
      .width         = 640,
      .height        = 480,
      .xeigfactor    = 1,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 1,
      .par           = 1.0f
   },
   {
      .mode_num      = 26,
      .width         = 640,
      .height        = 480,
      .xeigfactor    = 1,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 3,
      .par           = 1.0f
   },
   {
      .mode_num      = 27,
      .width         = 640,
      .height        = 480,
      .xeigfactor    = 1,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 15,
      .par           = 1.0f
   },
   {
      .mode_num      = 28,
      .mode_flags    = F_FULL_PALETTE,
      .width         = 640,
      .height        = 480,
      .xeigfactor    = 1,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 255,
      .par           = 1.0f
   },
   {
      .mode_num      = 29,
      .width         = 800,
      .height        = 600,
      .xeigfactor    = 1,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 1,
      .par           = 1.0f
   },
   {
      .mode_num      = 30,
      .width         = 800,
      .height        = 600,
      .xeigfactor    = 1,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 3,
      .par           = 1.0f
   },
   {
      .mode_num      = 31,
      .width         = 800,
      .height        = 600,
      .xeigfactor    = 1,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 15,
      .par           = 1.0f
   },
   {
      .mode_num      = 32,
      .mode_flags    = F_FULL_PALETTE,
      .width         = 800,
      .height        = 600,
      .xeigfactor    = 1,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 255,
      .par           = 1.0f
   },
   {
      .mode_num      = 33,
      .width         = 768,
      .height        = 288,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 1,
      .par           = 0.5f
   },
   {
      .mode_num      = 34,
      .width         = 768,
      .height        = 288,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 3,
      .par           = 0.5f
   },
   {
      .mode_num      = 35,
      .width         = 768,
      .height        = 288,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 15,
      .par           = 0.5f
   },
   {
      .mode_num      = 36,
      .mode_flags    = F_FULL_PALETTE,
      .width         = 768,
      .height        = 288,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 255,
      .par           = 0.5f
   },
   {
      .mode_num      = 37,
      .width         = 896,
      .height        = 352,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 1,
      .par           = 0.5f
   },
   {
      .mode_num      = 38,
      .width         = 896,
      .height        = 352,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 3,
      .par           = 0.5f
   },
   {
      .mode_num      = 39,
      .width         = 896,
      .height        = 352,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 15,
      .par           = 0.5f
   },
   {
      .mode_num      = 40,
      .mode_flags    = F_FULL_PALETTE,
      .width         = 896,
      .height        = 352,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 255,
      .par           = 0.5f
   },
   {
      .mode_num      = 41,
      .width         = 640,
      .height        = 352,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 1,
      .par           = 0.5f
   },
   {
      .mode_num      = 42,
      .width         = 640,
      .height        = 352,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 3,
      .par           = 0.5f
   },
   {
      .mode_num      = 43,
      .width         = 640,
      .height        = 352,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 15,
      .par           = 0.5f
   },
   {
      .mode_num      = 44,
      .width         = 640,
      .height        = 200,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 1,
      .par           = 0.5f
   },
   {
      .mode_num      = 45,
      .width         = 640,
      .height        = 200,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 3,
      .par           = 0.5f
   },
   {
      .mode_num      = 46,
      .width         = 640,
      .height        = 200,
      .xeigfactor    = 1,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 15,
      .par           = 0.5f
   },
   {
      .mode_num      = 47,
      .mode_flags    = F_FULL_PALETTE,
      .width         = 360,
      .height        = 480,
      .xeigfactor    = 2,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 255,
      .par           = 2.0f
   },
   {
      .mode_num      = 48,
      .width         = 320,
      .height        = 480,
      .xeigfactor    = 2,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 15,
      .par           = 2.0f
   },
   {
      .mode_num      = 49,
      .mode_flags    = F_FULL_PALETTE,
      .width         = 320,
      .height        = 480,
      .xeigfactor    = 2,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 255,
      .par           = 2.0f
   },
   {
      .mode_num      = 50,
      .width         = 320,
      .height        = 240,
      .xeigfactor    = 2,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 1,
      .par           = 1.0f
   },
   {
      .mode_num      = 51,
      .width         = 320,
      .height        = 240,
      .xeigfactor    = 2,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 3,
      .par           = 1.0f
   },
   {
      .mode_num      = 52,
      .width         = 320,
      .height        = 240,
      .xeigfactor    = 2,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 15,
      .par           = 1.0f
   },
   {
      .mode_num      = 53,
      .mode_flags    = F_FULL_PALETTE,
      .width         = 320,
      .height        = 240,
      .xeigfactor    = 2,
      .yeigfactor    = 2,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 255,
      .par           = 1.0f
   },
   // 8 bpp
   {
      .mode_num      = 64,
      .mode_flags    = F_FULL_PALETTE,
      .width         = 640,
      .height        = 512,
      .xeigfactor    = 1,
      .yeigfactor    = 1,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 255,
      .par           = 1.0f
   },
   {
      .mode_num      = 65,
      .mode_flags    = F_FULL_PALETTE,
      .width         = 1280,
      .height        = 1024,
      .xeigfactor    = 0,
      .yeigfactor    = 0,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .ncolour       = 255,
      .par           = 1.0f
   },
   // 16 bpp
   {
      .mode_num      = 66,
      .width         = 640,
      .height        = 512,
      .xeigfactor    = 1,
      .yeigfactor    = 1,
      .log2bpp       = 4,
      .log2bpc       = 4,
      .ncolour       = 0xffff,
      .par           = 1.0f
   },
   {
      .mode_num      = 67,
      .width         = 1280,
      .height        = 1024,
      .xeigfactor    = 0,
      .yeigfactor    = 0,
      .log2bpp       = 4,
      .log2bpc       = 4,
      .ncolour       = 0xffff,
      .par           = 1.0f
   },
   // 32 bpp
   {
      .mode_num      = 68,
      .width         = 640,
      .height        = 512,
      .xeigfactor    = 1,
      .yeigfactor    = 1,
      .log2bpp       = 5,
      .log2bpc       = 5,
      .ncolour       = 0xffffff,
      .par           = 1.0f
   },
   {
      .mode_num      = 69,
      .width         = 1280,
      .height        = 1024,
      .xeigfactor    = 0,
      .yeigfactor    = 0,
      .log2bpp       = 5,
      .log2bpc       = 5,
      .ncolour       = 0xffffff,
      .par           = 1.0f
   },
   {
      .mode_num      = CUSTOM_8BPP_SCREEN_MODE,
      .mode_flags    = F_FULL_PALETTE,
      .log2bpp       = 3,
      .log2bpc       = 3,
      .par           = 0.0f
   },
   {
      .mode_num      = CUSTOM_16BPP_SCREEN_MODE,
      .log2bpp       = 4,
      .log2bpc       = 4,
      .par           = 0.0f
   },
   {
      .mode_num      = CUSTOM_32BPP_SCREEN_MODE,
      .log2bpp       = 5,
      .log2bpc       = 5,
      .par           = 0.0f
   },
   {
      .mode_num      = -1,
   }
};

// ==========================================================================
// Static methods
// ==========================================================================
// cppcheck-suppress constParameterCallback
static void update_palette(screen_mode_t *screen, int mark) {
   static int last_mark = 0;
   if (mark < 0) {
      mark = last_mark;
   }

   screen_set_palette(SCREEN_PLANE,mark?0:1,1);

   // Remember the currently selected palette
   last_mark = mark;
}

static void init_colour_table(screen_mode_t *screen) {
   if (screen->ncolour == 1) {
      // Default 2-Colour Palette
      // Colour  0 = Black
      // Colour  1 = White
      for (uint32_t i = 0; i < NUM_COLOURS * 2; i++) {
         switch (i & 1) {
         case 0:
            screen->set_colour(screen, i, 0x00, 0x00, 0x00);
            break;
         case 1:
            screen->set_colour(screen, i, 0xff, 0xff, 0xff);
            break;
         }
      }
   } else if (screen->ncolour == 3) {
      // Default 4-Colour Palette
      // Colour  0 = Black
      // Colour  1 = Red
      // Colour  2 = Yellow
      // Colour  3 = White
      for (uint32_t i = 0; i < NUM_COLOURS * 2; i++) {
         switch (i & 3) {
         case 0:
            screen->set_colour(screen, i, 0x00, 0x00, 0x00);
            break;
         case 1:
            screen->set_colour(screen, i, 0xff, 0x00, 0x00);
            break;
         case 2:
            screen->set_colour(screen, i, 0xff, 0xff, 0x00);
            break;
         case 3:
            screen->set_colour(screen, i, 0xff, 0xff, 0xff);
            break;
         }
      }
   } else if (screen->ncolour == 15) {
      // Default 16-Colour Palette
      // Colour  0 = Black
      // Colour  1 = Red
      // Colour  2 = Green
      // Colour  3 = Yellow
      // Colour  4 = Blue
      // Colour  5 = Magenta
      // Colour  6 = Cyan
      // Colour  7 = White
      // Colour  8 = Black/White
      // Colour  9 = Red/Cyan
      // Colour 10 = Green/Magenta
      // Colour 11 = Yellow/Blue
      // Colour 12 = Blue/Yellow
      // Colour 13 = Magenta/Green
      // Colour 14 = Cyan/Red
      // Colour 15 = White/Black
      for (uint32_t i = 0; i < NUM_COLOURS * 2; i++) {
         uint32_t c = ((i & 0x108) == 0x108) ? 7 - (i & 7) : (i & 7);
         uint32_t b = (c & 4) ? 0xff : 0x00;
         uint32_t g = (c & 2) ? 0xff : 0x00;
         uint32_t r = (c & 1) ? 0xff : 0x00;
         screen->set_colour(screen, i, r, g, b);
      }
   } else {
      // Default 256-colour mode palette
      // Bits 1,0 = Tint (0x00, 0x11, 0x22, 0x33) added
      // Bits 4,2 = R    (0x00, 0x44, 0x88, 0xCC)
      // Bits 6,5 = G    (0x00, 0x44, 0x88, 0xCC)
      // Bits 7,3 = B    (0x00, 0x44, 0x88, 0xCC)
      for (uint32_t i = 0; i < NUM_COLOURS * 2; i++) {
         // Tint
         uint32_t tint = (i & 0x03) * 0x11;
         // Colour
         uint32_t r = (((i >> 3) & 0x02) | ((i >> 2) & 0x01)) * 0x44 + tint;
         uint32_t g = (((i >> 5) & 0x02) | ((i >> 5) & 0x01)) * 0x44 + tint;
         uint32_t b = (((i >> 6) & 0x02) | ((i >> 3) & 0x01)) * 0x44 + tint;
         screen->set_colour(screen, i, r, g, b);
      }
   }
}

static void to_rectangle(const screen_mode_t *screen, const t_clip_window_t *text_window, rectangle_t *r) {
   if (text_window == NULL) {
      r->x1 = 0;
      r->y1 = 0;
      r->x2 = screen->width - 1;
      r->y2 = screen->height - 1;;
   } else {
      font_t *font = screen->font;
      int font_width  = font->get_overall_w(font);
      int font_height = font->get_overall_h(font);
      r->x1 = text_window->left * font_width;
      r->y1 = screen->height - 1 - (text_window->bottom * font_height + font_height - 1);
      r->x2 = (text_window->right + 1) * font_width - 1;
      r->y2 = screen->height - 1 - text_window->top * font_height;
   }
}

static int is_full_screen(const screen_mode_t *screen, const rectangle_t *r) {
   return (r->x1 == 0 && r->y1 == 0 && r->x2 == screen->width - 1 && r->y2 == screen->height - 1);
}
// cppcheck-suppress constParameterCallback
static void null_handler( screen_mode_t *screen, int mark) {
}

// ==========================================================================
// Default handlers
// ==========================================================================

// These are non static so it can be called by custom modes

void default_init_screen(screen_mode_t *screen, font_t *font) {

   uint32_t handle;

   screen_plane_enable(SCREEN_PLANE, false);
   mouse_redirect_mouseoff();
   /* both screens go: a new mode starts on the main one, and the caller
      (change_mode) re-selects the shadow screen if the mode asks for it */
   screen_release_buffer(fb_handle[0]); // doesn't do anything if fb is NULL
   screen_release_buffer(fb_handle[1]);
   fb_handle[1] = 0;
   fb_buf[1] = NULL;
   fb_buf1_screen = NULL;
   fb_draw = fb_disp = 0;
   fb_start_off = 0;
   memset(fb_tail, 0, sizeof fb_tail);
   screen->pitch = (screen->width << (uint32_t) screen->log2bpp) >>3;
   /* No guard line: the scaler clamps at its source edge and never reads
      outside the picture - proven by filling the guard with the background
      instead of a copy of row 0, which changed the output by not one level. */
   uint32_t temp = screen_allocate_buffer((uint32_t)((uint32_t)screen->pitch * (uint32_t)screen->height) , &handle);
   if (temp == 0) {
      /* change_mode() has already committed `screen` to the new mode, so we
         cannot refuse it here - the mode and the buffer would then disagree
         and every write would run off the end.  Shrink the mode to something
         that always fits and keep the two consistent instead. */
      screen->width  = FB_LAST_RESORT_W;
      screen->height = FB_LAST_RESORT_H;
      screen->pitch  = (screen->width << (uint32_t) screen->log2bpp) >> 3;
      temp = screen_allocate_buffer((uint32_t)((uint32_t)screen->pitch * (uint32_t)screen->height), &handle);
   }
   if (temp == 0) {
      /* The GPU has nothing at all - the machine has bigger problems, but the
         1MHz bus service must keep running, so give the VDU code a real buffer
         to scribble in and leave the plane off rather than corrupt low memory. */
      fb = fb_last_resort;
      handle = 0;
   } else {
      fb = (unsigned char *) temp;
   }
   fb_buf[0] = fb;
   fb_handle[0] = handle;
   if (temp != 0) {
      /* The new plane and the palette that follows it go in during blanking:
         see screen_wait_blanking. */
      screen_wait_blanking();
      screen_create_RGB_plane(SCREEN_PLANE,(uint32_t)screen->width, (uint32_t)screen->height, screen->par, (uint32_t) screen->log2bpp , (uint32_t) fb );
   }

    // Initialize colour table and palette
    screen->font = font;
    screen->reset(screen);

    /* Clear the screen to the background colour */
    screen->clear(screen, NULL, 0);


    if (temp != 0)
       screen_plane_enable(SCREEN_PLANE, true);

}

void default_reset_screen(screen_mode_t *screen) {
    /* Copy default colour table */
    init_colour_table(screen);

    /* Select the flash bank (a no-op in 16/32-bpp modes).  A mode with no
       flash stays on bank 0, the first flashing colour that VDU 19,l,17
       writes; mark 0 is the twin, bank 1, where only 16 and 18 reach. */
    screen->update_palette(screen, screen->flash ? 0 : 1);

    /* Colours only: VDU 20 calls this too, and must not touch the font -
       the cell metrics belong to framebuffer.c, which resets them on a MODE
       change (change_mode). */
}

void default_clear_screen(const screen_mode_t *screen, const t_clip_window_t *text_window, pixel_t bg_col) {
   rectangle_t r;
   // Convert text window to screen graphics coordinates (0,0 = bottom left)
   to_rectangle(screen, text_window, &r);
   // Clear to the background colour, a row at a time: a call per pixel took
   // 6.7 ms for MODE 0 (0.1 ms this way), and a MODE change clears twice
   for (int y = r.y1; y <= r.y2; y++) {
      // Special case the black lines in BBC Gap Modes
      pixel_t col = ( (screen->mode_flags & F_BBC_GAP) && (y % 10 < 2) ) ? BBC_GAP_COL : bg_col;
      screen->fill_hline(screen, r.x1, r.x2, y, col);
   }
}

void default_scroll_screen(screen_mode_t *screen, const t_clip_window_t *text_window, pixel_t bg_col, scroll_dir_t dir) {
   rectangle_t r;
   font_t *font = screen->font;
   int font_height = font->get_overall_h(font);
   int font_width  = font->get_overall_w(font);
   // Convert text window to screen graphics coordinates (0,0 = bottom left)
   to_rectangle(screen, text_window, &r);
   rectangle_t blank = r;
   if (dir == SCROLL_UP && is_full_screen(screen, &r)) {
      // Scroll the screen upwards one row, and clear the bottom text line to the background colour
#if 0 /* Dead (review 2026-10-06 V10): the bottom line is blanked a pixel at
         a time below, so a word-replicated bg_col has no effect. */
      if (screen->log2bpp == 3) {
         bg_col = bg_col | (bg_col << 8) | (bg_col << 16) | (bg_col << 24);
      } else if (screen->log2bpp == 4) {
         bg_col = bg_col | (bg_col << 16);
      }
#endif
      LOG_DEBUG("Scrolling screen up by %d pixels\n", font_height);
      LOG_DEBUG("Screen: %d x %d, Pitch: %d\n", screen->width, screen->height, screen->pitch);
      LOG_DEBUG("fb : %p\n", fb);
      _fast_scroll(fb, fb + font_height * screen->pitch, (screen->height - font_height) * screen->pitch);
      // Now blank the bottom line
      blank.y2 = r.y1 + (font_height - 1);
   } else {
      switch (dir) {
      case SCROLL_UP:
         // Scroll from upwards, working top to bottom
         for (int y = r.y2 ; y >= r.y1 + font_height; y--) {
            int z = y - font_height;
            for (int x = r.x1; x <= r.x2; x++) {
               screen->set_pixel(screen, x, y, screen->get_pixel(screen, x, z));
            }
         }
         // Now blank the bottom line
         blank.y2 = r.y1 + (font_height - 1);
         break;
      case SCROLL_DOWN:
         // Scroll downwards, working bottom to top
         for (int y = r.y1 ; y <= r.y2 - font_height; y++) {
            int z = y + font_height;
            for (int x = r.x1; x <= r.x2; x++) {
               screen->set_pixel(screen, x, y, screen->get_pixel(screen, x, z));
            }
         }
         // Now blank the top line
         blank.y1 = r.y2 - (font_height - 1);
         break;
      case SCROLL_RIGHT:
         // Scroll rightwards, working right to left
         for (int x = r.x2 ; x >= r.x1 + font_width; x--) {
            int z = x - font_width;
            for (int y = r.y1; y <= r.y2; y++) {
               screen->set_pixel(screen, x, y, screen->get_pixel(screen, z, y));
            }
         }
         // Now blank the left line
         blank.x2 = r.x1 + (font_width - 1);
         break;
      case SCROLL_LEFT:
         // Scroll leftwards, working left to right
         for (int x = r.x1 ; x <= r.x2 - font_width; x++) {
            int z = x + font_width;
            for (int y = r.y1; y <= r.y2; y++) {
               screen->set_pixel(screen, x, y, screen->get_pixel(screen, z, y));
            }
         }
         // Now blank the right line
         blank.x1 = r.x2 - (font_width - 1);
         break;
      }
   }
   // Blank the top/bottom line or left/right column
   for (int y = blank.y1; y <= blank.y2; y++) {
      // Special case the black lines in BBC Gap Modes
      pixel_t col = ( (screen->mode_flags & F_BBC_GAP) && (y % 10 < 2) ) ? BBC_GAP_COL : bg_col;
      for (int x = blank.x1; x <= blank.x2; x++) {
         screen->set_pixel(screen, x, y, col);
      }
   }
}
// cppcheck-suppress constParameterCallback
void default_set_colour_8bpp(screen_mode_t *screen, colour_index_t index, uint32_t r, uint32_t g, uint32_t b) {
   /* A mode with fewer than 128 colours only ever puts 0-127 in a pixel, so
      the upper half of each palette bank holds the PHYSICAL inverse of the
      lower: the cursor XORs a pixel with 0x80 (invert_cursor) and shows the
      inverted colour, as the Beeb's cursor does (red -> cyan, yellow ->
      blue), where XORing the logical colour gave red -> yellow.  Writes
      straight into the upper half (the default palettes fill all 256
      entries with repeats) are dropped, so they cannot clobber it. */
   if (fb_cursor_mirror(screen)) {
      if (index & 0x80u)
         return;
      screen_update_palette_entry( index | 0x80u, 0xffu - (r & 0xffu), 0xffu - (g & 0xffu), 0xffu - (b & 0xffu) );
   }
   screen_update_palette_entry( index, r , g , b );
}

// cppcheck-suppress constParameterCallback
void default_set_colour_16bpp(screen_mode_t *screen, colour_index_t index, uint32_t r, uint32_t g, uint32_t b) {
}

// cppcheck-suppress constParameterCallback
void default_set_colour_32bpp(screen_mode_t *screen, colour_index_t index, uint32_t r, uint32_t g, uint32_t b) {
}

pixel_t default_get_colour_8bpp(const screen_mode_t *screen, uint8_t gcol) {
   //                                     7  6  5  4  3  2  1  0
   // The          GCOL number format is B3 B2 G3 G2 R3 R2 T1 T0
   // The  8-bit colour number format is B3 G3 G2 R3 B2 R2 T1 T0
   if (screen->ncolour == 255) {
      return (pixel_t)((gcol & 0x87) | ((gcol & 0x38) << 1) | ((gcol & 0x40) >> 3));
   } else {
      return (pixel_t)(gcol & screen->ncolour);
   }
}

pixel_t default_get_colour_16bpp(const screen_mode_t *screen, uint8_t gcol) {
   //                                     7  6  5  4  3  2  1  0
   // The          GCOL number format is B3 B2 G3 G2 R3 R2 T1 T0
   //                                    15 14 13 12 11 10  9  8  7  6  5  4  3  2  1  0
   // The 16-bit colour number format is R4 R3 R2 R1 R0 G5 G4 G3 G2 G1 G0 B4 B3 B2 B1 B0
   int r = ((gcol & 0x0C)     ) | (gcol & 0x03);
   int g = ((gcol & 0x30) >> 2) | (gcol & 0x03);
   int b = ((gcol & 0xC0) >> 4) | (gcol & 0x03);
   return (pixel_t)((r << 12) | (g << 7) | (b << 1));
}

pixel_t default_get_colour_32bpp(const screen_mode_t *screen, uint8_t gcol) {
   //                                     7  6  5  4  3  2  1  0
   // The          GCOL number format is B3 B2 G3 G2 R3 R2 T1 T0
   // The 32-bit colour number format is xxBBGGRR i.e. the same as RISC OS
   // (this requires framebuffer_swap=0 in config.txt)
   int r = ((gcol & 0x0C)     ) | (gcol & 0x03);
   int g = ((gcol & 0x30) >> 2) | (gcol & 0x03);
   int b = ((gcol & 0xC0) >> 4) | (gcol & 0x03);
   r |= r << 4;
   g |= g << 4;
   b |= b << 4;
   return (pixel_t)((b << 16) | (g << 8) | r);
}

pixel_t default_nearest_colour_8bpp(const struct screen_mode *screen, uint8_t r, uint8_t g, uint8_t b) {
   // Max distance is 7 * 255 * 255 which fits easily in an int

   int distance = 0x7fffffff;
   colour_index_t best = 0;
   for (colour_index_t i = 0; i <= screen->ncolour && distance != 0; i++) {
      pixel_t colour = screen_get_palette_entry(i);
      // xxRRGGBB
      int dr = (int)(r - ((colour >> 16 ) & 0xff));
      int dg = (int)(g - ((colour >> 8  ) & 0xff));
      int db = (int)(b - ((colour       ) & 0xff));
      int d = 2 * dr * dr + 4 * dg * dg + db * db;
      if (d < distance) {
         distance = d;
         best = i;
      }
   }
   return best;
}

pixel_t default_nearest_colour_16bpp(const struct screen_mode *screen, uint8_t r, uint8_t g, uint8_t b) {
   //                                    15 14 13 12 11 10  9  8  7  6  5  4  3  2  1  0
   // The 16-bit colour number format is R4 R3 R2 R1 R0 G5 G4 G3 G2 G1 G0 B4 B3 B2 B1 B0
   return (pixel_t)(((r & 0xF8) << 8) | ((g & 0xF8) << 3) | ((b & 0xF8) >> 3));
}

pixel_t default_nearest_colour_32bpp(const struct screen_mode *screen, uint8_t r, uint8_t g, uint8_t b) {
   // The 32-bit colour number format is xxBBGGRR i.e. the same as RISC OS
   // (this requires framebuffer_swap=0 in config.txt)
   return (pixel_t)((b << 16) | (g << 8) | r);
}


void default_set_pixel_8bpp(const screen_mode_t *screen, int x, int y, pixel_t value) {
   uint8_t *fbptr = (uint8_t *)(fb + (screen->height - y - 1) * screen->pitch + x);
   *fbptr = (uint8_t)value;
}

void default_set_pixel_16bpp(const screen_mode_t *screen, int x, int y, pixel_t value) {
   // p is 2-byte aligned (fb page-aligned, pitch a multiple of 2, x*2 even).
   // memcpy + assume_aligned -> a single STRH, no -Wcast-align / aliasing UB.
   uint8_t *p = fb + (screen->height - y - 1) * screen->pitch + x * 2;
   uint16_t v = (uint16_t)value;
   memcpy(__builtin_assume_aligned(p, 2), &v, sizeof v);
}
void default_set_pixel_32bpp(const screen_mode_t *screen, int x, int y, pixel_t value) {
   // p is 4-byte aligned (fb page-aligned, pitch a multiple of 4, x*4).
   // memcpy + assume_aligned -> a single STR.
   uint8_t *p = fb + (screen->height - y - 1) * screen->pitch + x * 4;
   memcpy(__builtin_assume_aligned(p, 4), &value, sizeof value);
}

void default_fill_hline_8bpp(const screen_mode_t *screen, int x1, int x2, int y, pixel_t value) {
   uint8_t *p = fb + (screen->height - y - 1) * screen->pitch + x1;
   memset(p, (int)(value & 0xffu), (size_t)(x2 - x1 + 1));
}

void default_fill_hline_16bpp(const screen_mode_t *screen, int x1, int x2, int y, pixel_t value) {
   uint8_t *p = fb + (screen->height - y - 1) * screen->pitch + x1 * 2;
   uint16_t v = (uint16_t)value;
   for (int x = x1; x <= x2; x++) {
      memcpy(__builtin_assume_aligned(p, 2), &v, sizeof v);   // single STRH
      p += 2;
   }
}

void default_fill_hline_32bpp(const screen_mode_t *screen, int x1, int x2, int y, pixel_t value) {
   uint8_t *p = fb + (screen->height - y - 1) * screen->pitch + x1 * 4;
   for (int x = x1; x <= x2; x++) {
      memcpy(__builtin_assume_aligned(p, 4), &value, sizeof value);   // single STR
      p += 4;
   }
}

pixel_t default_get_pixel_8bpp(const screen_mode_t *screen, int x, int y) {
   const uint8_t *fbptr = (uint8_t *)(fb + (screen->height - y - 1) * screen->pitch + x);
   return *fbptr;
}

pixel_t default_get_pixel_16bpp(const screen_mode_t *screen, int x, int y) {
   uint8_t *p = fb + (screen->height - y - 1) * screen->pitch + x * 2;
   uint16_t v;
   memcpy(&v, __builtin_assume_aligned(p, 2), sizeof v);   // single LDRH
   return v;
}

pixel_t default_get_pixel_32bpp(const screen_mode_t *screen, int x, int y) {
   uint8_t *p = fb + (screen->height - y - 1) * screen->pitch + x * 4;
   uint32_t v;
   memcpy(&v, __builtin_assume_aligned(p, 4), sizeof v);   // single LDR
   return v;
}

void default_write_character(screen_mode_t *screen, int c, int col, int row, pixel_t fg_col, pixel_t bg_col) {
   font_t *font = screen->font;
   // Convert Row/Col to screen coordinates
   int x = col * font->get_overall_w(font);
   int y = screen->height - row * font->get_overall_h(font) - 1;
   // Pass down to font to do the drawing
   font->write_char(font, screen, c, x, y, fg_col, bg_col);
}

int default_read_character(screen_mode_t *screen, int col, int row, pixel_t bg_col) {
   font_t *font = screen->font;
   // Convert Row/Col to screen coordinates
   int x = col * font->get_overall_w(font);
   int y = screen->height - row * font->get_overall_h(font) - 1;
   // Pass down to font to do the reading
   return font->read_char(font, screen, x, y, bg_col);
}

// cppcheck-suppress constParameterCallback
void default_unknown_vdu(screen_mode_t *screen, const uint8_t *buf) {
}

static void default_flash(screen_mode_t *screen, int mark) {
   update_palette(screen, mark);
}

// ==========================================================================
// Public methods
// ==========================================================================

screen_mode_t *get_screen_mode(int mode_num) {
   // Ask the teletext mode to resolve the screen first
   screen_mode_t *sm = tt_get_screen_mode(mode_num);

   // Then search the the screen mode table in this file
   if (sm == NULL) {

      screen_mode_t *tmp = screen_modes;
      while (tmp->mode_num >= 0) {
         if (tmp->mode_num == mode_num) {
            sm = tmp;
            break;
         }
         tmp++;
      }
   }
   // Fill in any default functions
   if (sm) {
      if (!sm->init) {
         sm->init = default_init_screen;
      }
      if (!sm->reset) {
         sm->reset = default_reset_screen;
      }
      if (!sm->clear) {
         sm->clear = default_clear_screen;
      }
      if (!sm->scroll) {
         sm->scroll = default_scroll_screen;
      }
      if (!sm->write_character) {
         sm->write_character = default_write_character;
      }
      if (!sm->read_character) {
         sm->read_character = default_read_character;
      }
      if (!sm->unknown_vdu) {
         sm->unknown_vdu = default_unknown_vdu;
      }
      switch (sm->log2bpp) {
      case 4:
         sm->set_colour     = default_set_colour_16bpp;
         sm->get_colour     = default_get_colour_16bpp;
         sm->nearest_colour = default_nearest_colour_16bpp;
         sm->update_palette = null_handler;
         sm->set_pixel      = default_set_pixel_16bpp;
         sm->get_pixel      = default_get_pixel_16bpp;
         sm->fill_hline     = default_fill_hline_16bpp;
         break;
      case 5:
         sm->set_colour     = default_set_colour_32bpp;
         sm->get_colour     = default_get_colour_32bpp;
         sm->nearest_colour = default_nearest_colour_32bpp;
         sm->update_palette = null_handler;
         sm->set_pixel      = default_set_pixel_32bpp;
         sm->get_pixel      = default_get_pixel_32bpp;
         sm->fill_hline     = default_fill_hline_32bpp;
         break;
      default:
         sm->set_colour     = default_set_colour_8bpp;
         sm->get_colour     = default_get_colour_8bpp;
         sm->nearest_colour = default_nearest_colour_8bpp;
         sm->update_palette = update_palette;
         sm->set_pixel      = default_set_pixel_8bpp;
         sm->get_pixel      = default_get_pixel_8bpp;
         sm->fill_hline     = default_fill_hline_8bpp;
         break;
      }

      /* Flashing colours exist only in the 2, 4 and 16 colour modes and
         teletext; in a 256-colour mode the flash tick would just swap the
         plane between two identical banks.  Decided afresh each time, not
         once: the custom 8 bpp mode is one struct whose ncolour each
         VDU 23,22 changes, and a filter set once stayed set. */
      if (!sm->flash || sm->flash == default_flash) {
         sm->flash = (sm->log2bpp == 3 &&
                      (sm->ncolour <= 15 || (sm->mode_flags & F_TELETEXT)))
                   ? default_flash : NULL;
      }

      // Set the colour index for while, avoiding flashing colours in 16-colour modes
      if (sm->ncolour == 1) {
         sm->white = 1;
      } else if (sm->ncolour == 3) {
         sm->white = 3;
      } else if (sm->ncolour == 15) {
         sm->white = 7;
      } else {
         sm->white = 255;
      }
   }
   return sm;
}

uint32_t fb_get_address(void) {
//cppcheck-suppress CastAddressToIntegerAtReturn
   return (uint32_t) fb;
}

// ==========================================================================
// Shadow screen (see fb_buf)
// ==========================================================================

/* The MODEs whose screen memory the Master can double: 0-6, at the Beeb's
   resolution in logical colours (bbcscreen.h); MODE 7 and the custom modes
   stay on one buffer. */
static bool shadow_capable(const screen_mode_t *screen)
{
   return screen->mode_num <= 6 && screen->log2bpp == 3 &&
          !(screen->mode_flags & F_TELETEXT) && fb_buf[0] != fb_last_resort;
}

/* The shadow screen for this mode: made the first time one is asked for (a
   mode change released the last one), cleared as a MODE clears.  False if
   the mode cannot have one or the GPU has no room. */
static bool make_shadow(screen_mode_t *screen)
{
   if (fb_buf1_screen == screen)
      return true;
   if (fb_buf[1] != NULL) {
      screen_release_buffer(fb_handle[1]);
      fb_buf[1] = NULL;
      fb_handle[1] = 0;
   }
   fb_buf1_screen = NULL;
   uint32_t temp = 0;
   if (shadow_capable(screen))
      temp = screen_allocate_buffer((uint32_t)screen->pitch * (uint32_t)screen->height, &fb_handle[1]);
   if (temp == 0) {
      fb_handle[1] = 0;
      return false;
   }
   fb_buf[1] = (unsigned char *)temp;
   fb_buf1_screen = screen;
   memset(fb_tail[1], 0, sizeof fb_tail[1]);
   unsigned char *draw_buf = fb;
   fb = fb_buf[1];
   screen->clear(screen, NULL, 0);
   fb = draw_buf;
   return true;
}

bool fb_shadow_select(screen_mode_t *screen, bool draw, bool display)
{
   if ((draw || display) && !make_shadow(screen))
      draw = display = false;              /* no second screen: the main one */
   fb_draw = draw;
   fb = fb_buf[fb_draw];
   if (fb_disp != (uint8_t)display) {
      fb_disp = display;
      if (fb_buf[0] != fb_last_resort)
         screen_set_RGB_buffer(SCREEN_PLANE, (uint32_t)fb_buf[fb_disp]);
   }
   return draw || display;
}

unsigned char *fb_screen_buffer(screen_mode_t *screen, int which, bool create)
{
   if (!shadow_capable(screen))
      return NULL;
   if (which == 0)
      return fb_buf[0];
   if (create)
      make_shadow(screen);
   return fb_buf1_screen == screen ? fb_buf[1] : NULL;
}

uint16_t fb_screen_start(const screen_mode_t *screen)
{
   return (uint16_t)(bbc_screen_base(screen->mode_num) + fb_start_off);
}

/* addr's place in screen n's tail, or -1 if it is in the picture */
static int tail_index(const screen_mode_t *screen, uint16_t addr)
{
   const int mode = screen->mode_num;
   const uint32_t size = bbc_screen_size(mode);
   const uint32_t pic = size - bbc_screen_tail_size(mode);
   const uint32_t o = ((uint32_t)addr - fb_screen_start(screen) + size) % size;
   return o < pic ? -1 : (int)(o - pic);
}

bool fb_screen_get(screen_mode_t *screen, int which, uint16_t addr, uint8_t *byte)
{
   const unsigned char *buf = fb_screen_buffer(screen, which, false);
   if (buf == NULL || addr < bbc_screen_base(screen->mode_num) || addr >= 0x8000u)
      return false;
   const int t = tail_index(screen, addr);
   if (t >= 0) {
      *byte = fb_tail[which][t];
   } else {
      const bbc_screen_geom_t g = { (uint8_t)screen->mode_num, fb_screen_start(screen) };
      bbc_screen_encode(buf, (uint32_t)screen->pitch, &g, addr, byte, 1);
   }
   return true;
}

bool fb_screen_put(screen_mode_t *screen, int which, uint16_t addr, uint8_t byte)
{
   unsigned char *buf = fb_screen_buffer(screen, which, true);
   if (buf == NULL || addr < bbc_screen_base(screen->mode_num) || addr >= 0x8000u)
      return false;
   const int t = tail_index(screen, addr);
   if (t >= 0) {
      fb_tail[which][t] = byte;
   } else {
      const bbc_screen_geom_t g = { (uint8_t)screen->mode_num, fb_screen_start(screen) };
      bbc_screen_decode(buf, (uint32_t)screen->pitch, &g, addr, &byte, 1);
   }
   return true;
}

/* A MODE that changes the layout: on the Beeb the MOS clears only the screen
   it will draw into, and the other keeps its bytes, read now the new mode's
   way (MEASURED: src/tests/bbcscreen h2).  The Pi re-makes both buffers for a
   new layout, so it reads both out first and puts the other one back after.
   fb_kept[n] is screen n's memory from fb_kept_from[n] (&8000: nothing). */
static uint8_t fb_kept[2][0x5000];
static uint16_t fb_kept_from[2] = { 0x8000u, 0x8000u };

void fb_screens_keep(screen_mode_t *screen)
{
   fb_kept_from[0] = fb_kept_from[1] = 0x8000u;
   if (screen == NULL || !shadow_capable(screen))
      return;
   const uint16_t base = bbc_screen_base(screen->mode_num);
   for (int n = 0; n < 2; n++) {
      if (fb_screen_buffer(screen, n, false) == NULL)
         continue;
      for (uint32_t a = base; a < 0x8000u; a++)
         fb_screen_get(screen, n, (uint16_t)a, &fb_kept[n][a - 0x3000u]);
      fb_kept_from[n] = base;
   }
}

void fb_screens_restore(screen_mode_t *screen)
{
   const unsigned other = fb_draw ^ 1u;
   const uint16_t from = fb_kept_from[other];
   fb_kept_from[0] = fb_kept_from[1] = 0x8000u;
   if (from >= 0x8000u || !shadow_capable(screen))
      return;
   uint16_t base = bbc_screen_base(screen->mode_num);
   if (base < from)
      base = from;                 /* below what was kept: the Pi never had it */
   for (uint32_t a = base; a < 0x8000u; a++)
      fb_screen_put(screen, (int)other, (uint16_t)a, fb_kept[other][a - 0x3000u]);
}

uint32_t fb_get_display_address(void) {
//cppcheck-suppress CastAddressToIntegerAtReturn
   return (uint32_t) fb_buf[fb_disp];
}

unsigned char *fb_use_display(void)
{
   unsigned char *draw_buf = fb;
   fb = fb_buf[fb_disp];
   return draw_buf;
}

void fb_use_draw(unsigned char *draw_buf)
{
   fb = draw_buf;
}

/* Turn a whole buffer over by `lines` pixel lines: > 0 up (the top ones
   come round to the bottom), < 0 down.  A row at a time through tmp when it
   fits, which is every scroll; three reversals otherwise (a CLS after many). */
static void rotate_lines(unsigned char *buf, const screen_mode_t *screen, int lines)
{
   static unsigned char tmp[32 * 640];
   const size_t total = (size_t)screen->pitch * (size_t)screen->height;
   size_t n = ((size_t)(lines < 0 ? -lines : lines) * (size_t)screen->pitch) % total;
   if (n == 0)
      return;
   if (lines < 0)
      n = total - n;                       /* down by n = up by total - n */
   if (n <= sizeof tmp) {
      memcpy(tmp, buf, n);
      memmove(buf, buf + n, total - n);
      memcpy(buf + total - n, tmp, n);
   } else if (total - n <= sizeof tmp) {
      memcpy(tmp, buf + n, total - n);
      memmove(buf + total - n, buf, n);
      memcpy(buf, tmp, total - n);
   } else {
      for (size_t i = 0, j = n - 1; i < j; i++, j--)       { unsigned char t = buf[i]; buf[i] = buf[j]; buf[j] = t; }
      for (size_t i = n, j = total - 1; i < j; i++, j--)   { unsigned char t = buf[i]; buf[i] = buf[j]; buf[j] = t; }
      for (size_t i = 0, j = total - 1; i < j; i++, j--)   { unsigned char t = buf[i]; buf[i] = buf[j]; buf[j] = t; }
   }
}

/* The CRTC start moves by delta bytes.  The screen VDU is not drawing into
   keeps its bytes where they are, so its picture moves (a hardware scroll
   turns it over with wrap; nothing clears it); the one it draws into has its
   picture moved by VDU itself, so only its tail follows.  Where the screen
   memory is whole rows (MODEs 0-2, 4, 5) moving the picture is a rotate by
   8 lines a row; MODEs 3 and 6 carry a tail and go through the codec. */
static void fb_start_move(const screen_mode_t *screen, int32_t delta)
{
   if (!shadow_capable(screen))
      return;
   const int mode = screen->mode_num;
   const int32_t size = (int32_t)bbc_screen_size(mode);
   if (fb_buf[1] != NULL && fb_buf1_screen == screen) {
      const unsigned other = fb_draw ^ 1u;
      const int32_t row = (int32_t)bbc_screen_row_bytes(mode);
      if (bbc_screen_tail_size(mode) == 0 && delta % row == 0)
         rotate_lines(fb_buf[other], screen, (int)(delta / row) * 8);
      else      /* a tail, or a character across (VDU 23,7 left/right) */
         bbc_screen_move_start(fb_buf[other], (uint32_t)screen->pitch, mode, delta, fb_tail[other]);
   }
   /* the drawn screen's tail too, shadow or not: a *SRWRITE of it saves those
      bytes, and a restore after a CLS brings them into the picture */
   if (bbc_screen_tail_size(mode) != 0)
      bbc_screen_move_tail(fb_buf[fb_draw], (uint32_t)screen->pitch, mode, delta, fb_tail[fb_draw]);
   fb_start_off = (uint32_t)((((int32_t)fb_start_off + delta) % size + size) % size);
}

void fb_text_scrolled(const screen_mode_t *screen, const t_clip_window_t *text_window, scroll_dir_t dir)
{
   rectangle_t r;
   to_rectangle(screen, text_window, &r);
   if (!is_full_screen(screen, &r) || !shadow_capable(screen))
      return;
   /* The Beeb scrolls a full-screen text window in hardware: the start moves
      a row up or down, or (VDU 23,7) a character left or right - 8 lines of
      a character's bytes (MEASURED, MOS 3.20: src/tests/bbcscreen s13, s14) */
   const int32_t row = (int32_t)bbc_screen_row_bytes(screen->mode_num);
   const int32_t chr = (int32_t)bbc_screen_char_bytes(screen->mode_num);
   switch (dir) {
   case SCROLL_UP:    fb_start_move(screen,  row); break;
   case SCROLL_DOWN:  fb_start_move(screen, -row); break;
   case SCROLL_LEFT:  fb_start_move(screen,  chr); break;
   case SCROLL_RIGHT: fb_start_move(screen, -chr); break;
   }
}

void fb_text_cleared(const screen_mode_t *screen, const t_clip_window_t *text_window)
{
   rectangle_t r;
   to_rectangle(screen, text_window, &r);
   if (!is_full_screen(screen, &r) || !shadow_capable(screen))
      return;
   /* the whole screen memory is cleared, the start goes back to the base */
   if (fb_start_off != 0)
      fb_start_move(screen, -(int32_t)fb_start_off);
   memset(fb_tail[fb_draw], 0, sizeof fb_tail[fb_draw]);
   fb_start_off = 0;
}

int32_t fb_read_mode_variable(mode_variable_t v, const screen_mode_t *screen) {
   switch (v) {
   case M_MODEFLAGS:
      // Assorted flags
      return screen->mode_flags;
   case M_SCRRCOL:
      // Number of text columns -1, assumes system font is 8x8
      return (screen->width >> 3) - 1;
   case M_SCRBROW:
      // Number of text rows -1, assumes system font is 8x8
      return (screen->height >> 3) - 1;
   case M_NCOLOUR:
      // Maximum logical colour
      return (int32_t) screen->ncolour;
   case M_XEIGFACTOR:
      // Conversion factor between OS units and pixels
      return screen->xeigfactor;
   case M_YEIGFACTOR:
      // Conversion factor between OS units and pixels
      return screen->yeigfactor;
   case M_LINELENGTH:
      // Number of bytes per pixel row
      return screen->width * (1 << (screen->log2bpp - 3));
   case M_SCREENSIZE:
      // Number of bytes for entire screen display
      return screen->height * screen->width * (1 << (screen->log2bpp - 3));
   case M_YSHIFTSIZE:
      // Deprecated. Do not use
      return 0;
   case M_LOG2BPP:
      // Log base 2 of bits per pixel
      return screen->log2bpp;
   case M_LOG2BPC:
      // Log base 2 of bytes per character
      return screen->log2bpc;
   case M_XWINDLIMIT:
      // Number of x pixels on screen -1
      return screen->width - 1;
   case M_YWINDLIMIT:
      // Number of y pixels on screen -1
      return screen->height - 1;
   case NUM_MODE_VARS:
   default:
      return 0;
   }
   return 0;
}
