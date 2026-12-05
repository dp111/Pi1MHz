#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <math.h>

#include "../rpi/info.h"
#include "../rpi/armtimer.h"
#include "../rpi/auxuart.h"
#include "../rpi/base.h"
#include "../rpi/interrupts.h"
#include "../rpi/asm-helpers.h"
#include "../rpi/screen.h"

#include "../Pi1MHz.h"
#include "../helpers.h"
#include "screen_modes.h"
#include "../mouseredirect.h"    /* the pointer sprite is lifted around the VDU drain */
#include "../config.h"           /* vdu_log= */
#include "../rpi/systimer.h"     /* timestamps for the VDU log */
#include <stdlib.h>
#include "framebuffer.h"
#include "swrmirror.h"
#include "primitives.h"
#include "fonts.h"

// Current screen mode
static screen_mode_t *screen = NULL;

// Current font
static font_t font_normal;
static font_t font_teletext;
static int font_width;
static int font_height;
static int text_height; // of whole screen
static int text_width;  // of whole screen
static int cursor_start;
static int cursor_end;
static int cursor_off;  // controlled by VDU 23,0,10

// Text area clip window
static t_clip_window_t t_window;

#define COLOUR_MASK 0x3f
#define TINT_MASK   0xc0

// Character colour
static pixel_t c_bg_col;
static pixel_t c_fg_col;

static uint8_t c_bg_gcol;
static uint8_t c_bg_tint;
static uint8_t c_fg_gcol;
static uint8_t c_fg_tint;

// Character cursor status and position
static int16_t c_enabled;  // controlled by VDU 23,1
static int16_t c_x_pos;
static int16_t c_y_pos;

// Edit cursor status and position
static int16_t e_enabled;  // controlled by use of the cursor keys
static int16_t e_x_pos;
static int16_t e_y_pos;

// Block cursor position and current visibility
static int16_t b_x_pos;
static int16_t b_y_pos;
static int16_t b_visible;

// Flashing cursor position and current visibility
static int16_t f_x_pos;
static int16_t f_y_pos;
static int16_t f_visible;

// Graphics colour / cursor position
static pixel_t white_col;

static uint8_t g_bg_gcol;
static uint8_t g_bg_tint;
static uint8_t g_fg_gcol;
static uint8_t g_fg_tint;

// These are occasionally manipulated by primitives (e.g. Horizontal Line Fill)
int16_t g_x_pos;
int16_t g_x_pos_last1;
int16_t g_x_pos_last2;
int16_t g_y_pos;
int16_t g_y_pos_last1;
int16_t g_y_pos_last2;

static int16_t g_x_origin;
static int16_t g_y_origin;

// Sprites
static uint8_t current_sprite;

// Graphics area clip window
static g_clip_window_t g_window;

// Text or graphical cursor for printing characters
static int8_t text_at_g_cursor;

// The Master's shadow screen (docs/dev/shadow-screen-plan.md).  The helper's
// hooks report OSBYTEs 112-114 (shadow_report); until they have, shadow_live
// is false and VDU draws into and shows one screen, as ever - so a Model B,
// or a Master without the hooks, is unchanged.  The rule, measured on MOS 3.20
// (beebjit, test S1): a MODE is a shadow one if its number has bit 7 set or
// OSBYTE 114 last set 0; a MODE resets OSBYTE 112 and 113 to 0; 0 means
// "as the MODE", 1 the main screen, 2 the shadow one.
static bool    shadow_live;
static uint8_t shadow_v112, shadow_v113;   // OSBYTE 112 (draw), 113 (display)
static uint8_t shadow_v114 = 1;            // OSBYTE 114: 0 = the next MODE is a shadow one
static bool    shadow_mode;                // this MODE is a shadow one

// Vsync flag
static volatile int vsync_flag = 0;

// Colour Flash Rate (in 20ms fields)
static volatile uint8_t flash_mark_time  = 25;
static volatile uint8_t flash_space_time = 25;

// VDU Queue
#define VDU_QSIZE 8192
// VDU 23,0,<this>: the copy cursor report (edit_cursor_emit), not a CRTC register
#define EDIT_CURSOR_REG 0xFFu
// VDU 23,0,<this>,...: helper 2's reports (shadow_report,
// 6502code/shadowhooks.asm), whole VDU 23s - SHADOW_REPORT_START,type,ACCCON
// and the payload's first 5 bytes, then SHADOW_REPORT_NEXT and its next 7, as
// many as it takes.  Not CRTC registers.
#define SHADOW_REPORT_START 0xFCu
#define SHADOW_REPORT_NEXT  0xFDu
// The types, and the payloads: a binary one's type is its length
#define SHADOW_REP_CLI    1u    // a *SR command's text after the "SR", to its CR
#define SHADOW_REP_OSBYTE 2u    // an OSBYTE's A and X
#define SHADOW_REP_TUBE   3u    // helper 2's: OSBYTE 234's byte (non-zero: a Tube), 1 used
#define SHADOW_REP_OSW42  10u   // an OSWORD &42 block
#define SHADOW_REP_CLI_MAX 126u // a longer command is one the Pi cannot follow
// The copy cursor stubs (fb_edit_cursor_init): offsets from their base
#define EDIT_REMV_OFF 0x00u   // the REMV stub: JMP (idle) or CMP (reporting) old REMV
#define EDIT_INSV_OFF 0x1Au   // the INSV stub: a keyboard-buffer key arms the REMV stub
#define EDIT_KEY_OFF  0x1Au   // its port
#define EDIT_INSV_JMP 0x21u   // its JMP old INSV
// Non-zero once the stub has run since the reset (the helper indexes them)
#define EDIT_LIVE_INSV 0x27u
#define EDIT_LIVE_REMV 0x29u
#define EDIT_OP_JMP 0x4Cu
#define EDIT_OP_CMP 0xCDu
// How long the REMV stub keeps reporting after the last key (us)
#define EDIT_ARM_US 100000u
#define VDU_BUF_LEN 16

/* VDU log (vdu_log=1 in Pi1MHz.cfg): every command the drain consumes,
   oldest first, read over /vdulog - the way to see whether the Beeb's bytes
   reached the Pi at all and what the drain did with them.  Fixed 16-byte
   entries so the ring wraps on a command boundary.  Off (the default) it
   costs one test per drained command; the storage exists only when on. */
#define VDU_LOG_ENTRIES 4096u                 /* 64 KB: ~4000 characters of history */
typedef struct { uint32_t ms; uint8_t len; uint8_t executed; uint8_t b[10]; } vdu_log_t;
static vdu_log_t *vdu_log;                    /* NULL = off */
static uint32_t vdu_log_count;                /* total ever recorded; index = % entries */
static uint32_t vdu_fiq_drops;                /* commands the FIQ refused for want of queue space */
static volatile unsigned int vdu_wp = 0;
static volatile unsigned int vdu_rp = 0;
// The ring is over-allocated by VDU_BUF_LEN bytes. Every write to an index
// < VDU_BUF_LEN is mirrored at index + VDU_QSIZE, so any whole VDU command
// (at most 10 bytes) is contiguously readable at &vdu_queue[vdu_rp] even
// across the wrap point - the consumer hands the handler a direct pointer.
NOINIT_SECTION static uint8_t vdu_queue[VDU_QSIZE + VDU_BUF_LEN];
// Parameter bytes still to come for a Beeb command whose first byte the FIQ
// producer has accepted: that space is reserved so vdu_enqueue cannot take
// it and a partial command can never enter the queue (see fb_emulator_vdu)
static unsigned int vdu_fiq_cmd_remaining;
// VDU 21 disables the VDU drivers until VDU 6 (commands and parameters are
// still consumed so the stream stays in sync)
static bool vdu_enabled = true;

typedef struct {
   int len;
   void (*handler)(const uint8_t *buf);
} vdu_operation_t;

// Append one complete multi-byte VDU command to the queue (defined below).
static void fb_writen(const uint8_t *buf, unsigned int len);

// Queue a string *literal*: the length is computed at compile time with
// sizeof, so there is no runtime strlen(). Valid only for a string literal
// or char array - never a char* (sizeof would yield the pointer size). Use
// fb_writes() for runtime strings.
#define fb_writes_literal(s) fb_writen((const uint8_t *)(s), (unsigned int)(sizeof(s) - 1u))

static void vdu_4(const uint8_t *buf);
static void vdu_5(const uint8_t *buf);
static void vdu_16(const uint8_t *buf);
static void vdu_17(const uint8_t *buf);
static void vdu_18(const uint8_t *buf);
static void vdu_19(const uint8_t *buf);
static void vdu_20(const uint8_t *buf);
static void vdu_22(const uint8_t *buf);
static void vdu_23(const uint8_t *buf);
static void vdu_24(const uint8_t *buf);
static void vdu_25(const uint8_t *buf);
static void vdu_26(const uint8_t *buf);
static void vdu_27(const uint8_t *buf);
static void vdu_28(const uint8_t *buf);
static void vdu_29(const uint8_t *buf);
static void vdu_6(const uint8_t *buf);
static void vdu_21(const uint8_t *buf);
static void vdu_nop(const uint8_t *buf);
static void vdu_default(const uint8_t *buf);

/* The nine control codes whose meaning depends on VDU 4 / VDU 5.  They
   dispatch on text_at_g_cursor rather than being patched into the table, so
   the table itself can be const and the VDU 4/5 mode state has exactly one
   representation. */
static void vdu_cursor_left (const uint8_t *buf);
static void vdu_cursor_right(const uint8_t *buf);
static void vdu_cursor_down (const uint8_t *buf);
static void vdu_cursor_up   (const uint8_t *buf);
static void vdu_area_clear  (const uint8_t *buf);
static void vdu_cursor_col0 (const uint8_t *buf);
static void vdu_cursor_home (const uint8_t *buf);
static void vdu_cursor_tab  (const uint8_t *buf);
static void vdu_delete      (const uint8_t *buf);

/* const: read from the FIQ path (.len, when sizing a queued command) and
   never written.  Codes 8-13, 30, 31 and 127 change meaning between VDU 4
   and VDU 5; that is handled by the dispatchers above, not by rewriting
   entries here. */
/* [32 ... 255] is a GCC range designator (not ISO C) and [127] deliberately
   overrides part of that range; both are exactly what we want here, so the
   two diagnostics are turned off for this table only. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Woverride-init"
static const vdu_operation_t vdu_operation_table[256] = {
   { 0, vdu_nop }, // 0 -  Does nothing
   { 1, vdu_nop }, // 1 -  Send next character to printer only (do nothing)
   { 0, vdu_nop }, // 2 -  Enable printer (do nothing)
   { 0, vdu_nop }, // 3 -  Disable printer (do nothing)
   { 0, vdu_4   }, // 4 -  Write text at text cursor
   { 0, vdu_5   }, // 5 -  Write text at graphics cursor
   { 0, vdu_6   }, // 6 -  Enable VDU drivers
   { 0, vdu_nop }, // 7 -  Make a short beep (do nothing)
   { 0, vdu_cursor_left  }, // 8 -  Backspace cursor one character
   { 0, vdu_cursor_right }, // 9 -  Forward space cursor one character
   { 0, vdu_cursor_down  }, // 10 - Move cursor down one line
   { 0, vdu_cursor_up    }, // 11 - Move cursor up one line
   { 0, vdu_area_clear   }, // 12 - Clear text area
   { 0, vdu_cursor_col0  }, // 13 - Move cursor to start of current line
   { 0, vdu_nop }, // 14 - Page mode on (do nothing)
   { 0, vdu_nop }, // 15 - Page mode off (do nothing)
   { 0, vdu_16  }, // 16 - Clear graphics area
   { 1, vdu_17  }, // 17 - Define text colour
   { 2, vdu_18  }, // 18 - Define graphics colour
   { 5, vdu_19  }, // 19 - Define logical colour
   { 0, vdu_20  }, // 20 - Reset logical colours to defaults
   { 0, vdu_21  }, // 21 - Disable VDU drivers (until VDU 6)
   { 1, vdu_22  }, // 22 - Select screen mode
   { 9, vdu_23  }, // 23 - Re-program display character (+many other things)
   { 8, vdu_24  }, // 24 - Define graphics window
   { 5, vdu_25  }, // 25 - PLOT mode,x,y
   { 0, vdu_26  }, // 26 - Restore default windows
   { 1, vdu_27  }, // 27 - Escape next character
   { 4, vdu_28  }, // 28 - Define text window
   { 4, vdu_29  }, // 29 - Define graphics origin
   { 0, vdu_cursor_home  }, // 30 - Home text cursor to top left
   { 2, vdu_cursor_tab   }, // 31 - Move text cursor to x,y
   /* Everything from 32 up is an ordinary printable/unhandled code; 127 is
      the one exception.  GCC range designators keep this a static table
      instead of a boot-time fill loop. */
   [32 ... 255] = { 0, vdu_default },
   [127]        = { 0, vdu_delete  }
};
#pragma GCC diagnostic pop

// ==========================================================================
// Static methods
// ==========================================================================

static void update_font_size(void);
static void update_text_area(void);
static void init_variables(void);
static void reset_areas(void);
static void set_text_area(const t_clip_window_t *window);
static void invert_cursor(int x_pos, int y_pos, int start, int end);
static void enable_edit_cursor(void);
static void disable_edit_cursor(void);
static void edit_cursor_report(uint8_t on, uint8_t x, uint8_t y);
static void update_cursors(void);
static void cursor_interrupt(void);
static void edit_cursor_up(void);
static void edit_cursor_down(void);
static void edit_cursor_left(void);
static void edit_cursor_right(void);
static void text_area_scroll(scroll_dir_t dir);
static void update_g_cursors(int16_t x, int16_t y);
static void change_mode(screen_mode_t *new_screen);
static void shadow_apply(void);
static void set_graphics_area(const screen_mode_t *scr, const g_clip_window_t *window);
static int read_character(int x_pos, int y_pos);

// These are used in VDU 4 mode
static void text_cursor_left(const uint8_t *buf);
static void text_cursor_right(const uint8_t *buf);
static void text_cursor_up(const uint8_t *buf);
static void text_cursor_down(const uint8_t *buf);
static void text_cursor_col0(const uint8_t *buf);
static void text_cursor_home(const uint8_t *buf);
static void text_cursor_tab(const uint8_t *buf);
static void text_area_clear(const uint8_t *buf);
static void text_delete(const uint8_t *buf);

// These are used in VDU 5 mode
static void graphics_cursor_left(const uint8_t *buf);
static void graphics_cursor_right(const uint8_t *buf);
static void graphics_cursor_up(const uint8_t *buf);
static void graphics_cursor_down(const uint8_t *buf);
static void graphics_cursor_col0(const uint8_t *buf);
static void graphics_cursor_home(const uint8_t *buf);
static void graphics_cursor_tab(const uint8_t *buf);
static void graphics_area_clear(const uint8_t *buf);
static void graphics_delete(const uint8_t *buf);

static void update_font_size(void) {
   // get the current font from the screen
   font_t *font = screen->font;
   // Calculate the font size, taking account of scale and spacing
   font_width  = font->get_overall_w(font);
   font_height = font->get_overall_h(font);
   // Calculate the start/end of the flashing cursor
   // - in MODES 0,1,2,4,5 the cursor is 1px high (rows 7)
   // - in MODES 3,6 the cursor is 3px high (rows 7,8,9)
   int cursor_height = font_height >> 3;
   if (cursor_height < 1) {
      cursor_height = 1;
   }
   if (screen->mode_flags & (F_BBC_GAP | F_GAP)) {
      cursor_height += 2;
   }
   cursor_start = font_height - cursor_height;
   cursor_end = font_height - 1;
   // Calc screen text size
   text_width = screen->width / font_width;
   text_height = screen->height / font_height;
   // Custom modes can be smaller than one character cell, or wider than
   // the uint8_t text window fields can address - keep the grid usable
   if (text_width < 1)    text_width = 1;
   if (text_width > 256)  text_width = 256;
   if (text_height < 1)   text_height = 1;
   if (text_height > 256) text_height = 256;
}

static void update_text_area(void) {
   // Make sure font size hasn't changed
   update_font_size();
   // Make sure text area is on the screen
   if (t_window.right >= text_width) {
      t_window.right = (uint8_t)(text_width - 1);
      if (t_window.left > t_window.right) {
         t_window.left = t_window.right;
      }
   }
   if (t_window.bottom >= text_height) {
      t_window.bottom = (uint8_t)(text_height - 1);
      if (t_window.top > t_window.bottom) {
         t_window.top = t_window.bottom;
      }
   }
   // Make sure the cursors are on the (possibly smaller) grid.  Only the
   // grid: update_cursors draws them with the current metrics, so one left
   // below a shrunken grid would be drawn off the screen.  Clipping the
   // window above keeps a cursor that was inside it inside it; a cursor a
   // new VDU 28 window leaves outside is set_text_area's business.
   int16_t tmp_x  = (int16_t)(c_x_pos < text_width  ? c_x_pos : text_width  - 1);
   int16_t tmp_y  = (int16_t)(c_y_pos < text_height ? c_y_pos : text_height - 1);
   int16_t tmp_ex = (int16_t)(e_x_pos < text_width  ? e_x_pos : text_width  - 1);
   int16_t tmp_ey = (int16_t)(e_y_pos < text_height ? e_y_pos : text_height - 1);
   if (c_x_pos != tmp_x || c_y_pos != tmp_y || e_x_pos != tmp_ex || e_y_pos != tmp_ey) {
      c_x_pos = tmp_x;
      c_y_pos = tmp_y;
      e_x_pos = tmp_ex;
      e_y_pos = tmp_ey;
      if (!text_at_g_cursor) {
         update_cursors();
      }
   }
}

// This is used by VDU 17, VDU 18 and VDU 23,17 to calculate a new pixel_t colour
// when ever the VDU colour or tint is altered.
static pixel_t calculate_colour(uint8_t col, uint8_t tint) {
   // Colour masking here is a precaution, it is also done in VDU 17/18
   col &= COLOUR_MASK;
   if (screen->ncolour < 255) {
      // Tint is ignored in 1,2,4 and 16 colour modes
      // Colour masking here is a precaution, it is also done in VDU 17/18
      return col & ((uint8_t)screen->ncolour);
   } else {
      // This should be the only place TINT_MASK is used,
      tint &= TINT_MASK;
      return screen->get_colour(screen, (uint8_t)((col << 2) | (tint >> 6)));
   }
}

static void set_default_colours(void) {

   // Lookup the pixel_t value for white...
   uint8_t white_gcol = screen->white;
   white_col = screen->get_colour(screen, white_gcol);

   // Character colour
   c_bg_col  = 0;                          // Black is always 0
   c_bg_gcol = 0;
   c_bg_tint = 0;
   c_fg_col  = white_col;                  // White depends on the screen bit depth
   c_fg_gcol = white_gcol;
   c_fg_tint = 0xFF;

   // Graphics colour
   g_bg_gcol = 0;
   g_bg_tint = 0;
   prim_set_bg_col(screen, 0);
   g_fg_gcol = white_gcol;
   g_fg_tint = 0xFF;
   prim_set_fg_col(screen, white_col);
}

static void init_variables(void) {

   // Separate global cursor disabled flag
   cursor_off = 0;

   // Text cursor
   c_enabled = 1;

   // Edit cursor
   e_x_pos   = 0;
   e_y_pos   = 0;
   e_enabled = 0;

   // Default colours and plot mode
   set_default_colours();
   prim_set_bg_plotmode(screen, PM_NORMAL);
   prim_set_fg_plotmode(screen, PM_NORMAL);

   // Reset dot pattern and pattern length to defaults
   prim_set_dot_pattern_len(screen, 0);

   // Reset ECF patterns to defaults
   prim_set_ecf_default(screen);

   // Sprites
   current_sprite = 0;

   // Cursor mode
   vdu_4(NULL);

   // Reset text/graphics areas and home cursors (VDU 26 actions)
   reset_areas();

}

static void reset_areas(void) {
   // Calculate the size of the text area
   update_font_size();
   // Initialize the text area to the full screen
   // (left, bottom, right, top)
   t_clip_window_t default_t_window = {0, (uint8_t)(text_height - 1), (uint8_t)(text_width - 1), 0};
   set_text_area(&default_t_window);
   // Set the graphics origin to 0,0
   g_x_origin = 0;
   g_y_origin = 0;
   // Initialize the graphics area to the full screen
   // (left, bottom, right, top)
   g_clip_window_t default_graphics_window = {0, 0, (int16_t)((screen->width << screen->xeigfactor) - 1), (int16_t)((screen->height << screen->yeigfactor) - 1)};
   set_graphics_area(screen, &default_graphics_window);
   // Home the text cursor
   c_x_pos = t_window.left;
   c_y_pos = t_window.top;
   // Home the graphics cursor
   g_x_pos       = 0;
   g_x_pos_last1 = 0;
   g_x_pos_last2 = 0;
   g_y_pos       = 0;
   g_y_pos_last1 = 0;
   g_y_pos_last2 = 0;
}

// 0,0 is the top left
static void set_text_area(const t_clip_window_t *window) {
   if (window->left > window->right || (int)window->right > text_width - 1 || window->top > window->bottom || (int)window->bottom > text_height - 1) {
      return;
   }
   // Shallow copy of the struct
   t_window = *window;
   // Update any dependent variables
   update_text_area();
   // A cursor the new window leaves outside it goes to the window's top
   // left, each cursor on its own - what MOS 3.20's VDU 28 does (it homes
   // the edit cursor, then the text cursor, with VDU 30)
   int moved = 0;
   if (c_x_pos < t_window.left || c_x_pos > t_window.right || c_y_pos < t_window.top || c_y_pos > t_window.bottom) {
      c_x_pos = t_window.left;
      c_y_pos = t_window.top;
      moved = 1;
   }
   if (e_enabled && (e_x_pos < t_window.left || e_x_pos > t_window.right || e_y_pos < t_window.top || e_y_pos > t_window.bottom)) {
      e_x_pos = t_window.left;
      e_y_pos = t_window.top;
      moved = 1;
   }
   if (moved && !text_at_g_cursor) {
      update_cursors();
   }
}

static void invert_cursor(int x_pos, int y_pos, int start, int end) {
   int x = x_pos * font_width;
   int y = screen->height - y_pos * font_height - 1;
   // CRTC cursor start/end registers can hold values beyond the character cell
   if (end >= font_height) {
      end = font_height - 1;
   }
   /* The Beeb's cursor inverts the colour on the screen.  Where the palette
      has an inverse half (fb_cursor_mirror) the cursor moves the pixel into
      it; elsewhere - 256 colours, 16/32 bpp - XOR with white is the inverse
      already, or the nearest there is. */
   pixel_t flip = fb_cursor_mirror(screen) ? (pixel_t)0x80u : white_col;
   // The cursor is the CRTC's, so it is on the screen shown, which on a
   // Master need not be the one VDU draws into (shadow_apply)
   unsigned char *draw_buf = fb_use_display();
   for (int i = start; i <= end; i++) {
      for (int j = 0; j < font_width; j++) {
         pixel_t col = screen->get_pixel(screen, x + j, y - i);
         col ^= flip;
         screen->set_pixel(screen, x + j, y - i, col);
      }
   }
   fb_use_draw(draw_buf);
}

static void update_cursors(void) {
   // Update the flashing cursor
   if (f_visible) {
      invert_cursor(f_x_pos, f_y_pos, cursor_start, cursor_end);
      f_visible = 0;
   }
   if (e_enabled || c_enabled) {
      f_x_pos = e_enabled ? e_x_pos : c_x_pos;
      f_y_pos = e_enabled ? e_y_pos : c_y_pos;
      invert_cursor(f_x_pos, f_y_pos, cursor_start, cursor_end);
      f_visible = 1;
   }
   // Update the block cursor
   if (b_visible) {
      invert_cursor(b_x_pos, b_y_pos, 0, font_height - 1);
      b_visible = 0;
   }
   if (e_enabled) {
      b_x_pos = c_x_pos;
      b_y_pos = c_y_pos;
      invert_cursor(b_x_pos, b_y_pos, 0, font_height - 1);
      b_visible = 1;
   }
}

static void enable_cursors(void) {
   c_enabled = !cursor_off;
}

static int disable_cursors(void) {
   int ret = c_enabled;
   c_enabled = 0;
   if (f_visible) {
      invert_cursor(f_x_pos, f_y_pos, cursor_start, cursor_end);
   }
   f_visible = 0;
   if (b_visible) {
      invert_cursor(b_x_pos, b_y_pos, 0, font_height - 1);
   }
   b_visible = 0;
   return ret;

}

static void cursor_interrupt(void) {
   if (c_enabled || e_enabled) {
      f_visible = !f_visible;
      invert_cursor(f_x_pos, f_y_pos, cursor_start, cursor_end);
   }
}

static void enable_edit_cursor(void) {
   if (!e_enabled && !text_at_g_cursor) {
      e_enabled = 1;
      e_x_pos = c_x_pos;
      e_y_pos = c_y_pos;
      update_cursors();
   }
}

static void disable_edit_cursor(void) {
   if (e_enabled) {
      e_enabled = 0;
      e_x_pos = 0;
      e_y_pos = 0;
      update_cursors();
   }
}

/* The Beeb's own copy cursor, as its MOS holds it (see fb_edit_cursor_init):
   on = the cursors are separate, x/y = the copy cursor's column and row on the
   screen (not the text window).  The MOS moves it itself, so the Pi only
   draws where it says. */
static void edit_cursor_report(uint8_t on, uint8_t x, uint8_t y) {
   if (!on) {
      disable_edit_cursor();
      return;
   }
   if (text_at_g_cursor || x >= text_width || y >= text_height)
      return;
   e_enabled = 1;
   e_x_pos = x;
   e_y_pos = y;
   update_cursors();
}

static void edit_cursor_up(void) {
   enable_edit_cursor();
   if (e_y_pos > t_window.top) {
      e_y_pos--;
   } else {
      e_y_pos = t_window.bottom;
   }
   update_cursors();
}

static void edit_cursor_down(void) {
   enable_edit_cursor();
   if (e_y_pos < t_window.bottom) {
      e_y_pos++;
   } else {
      e_y_pos = t_window.top;
   }
   update_cursors();
}

static void edit_cursor_left(void) {
   enable_edit_cursor();
   if (e_x_pos > t_window.left) {
      e_x_pos--;
   } else {
      e_x_pos = t_window.right;
      if (e_y_pos > t_window.top) {
         e_y_pos--;
      } else {
         e_y_pos = t_window.bottom;
      }
   }
   update_cursors();
}

static void edit_cursor_right(void) {
   enable_edit_cursor();
   if (e_x_pos < t_window.right) {
      e_x_pos++;
   } else {
      e_x_pos = t_window.left;
      if (e_y_pos < t_window.bottom) {
         e_y_pos++;
      } else {
         e_y_pos = t_window.top;
      }
   }
   update_cursors();
}

static void text_area_scroll(scroll_dir_t dir) {
   int tmp = disable_cursors();
   fb_text_scrolled(screen, &t_window, dir);   // the CRTC start, before the pixels move
   screen->scroll(screen, &t_window, c_bg_col, dir);
   if (tmp) {
      enable_cursors();
   }
   if (e_enabled) {
      if (dir == SCROLL_UP && e_y_pos > t_window.top) {
         e_y_pos--;
      } else if (dir == SCROLL_DOWN && e_y_pos < t_window.bottom) {
         e_y_pos++;
      }
   }
   update_cursors();
}

static void update_g_cursors(int16_t x, int16_t y) {
   g_x_pos_last2 = g_x_pos_last1;
   g_x_pos_last1 = g_x_pos;
   g_x_pos       = x;
   g_y_pos_last2 = g_y_pos_last1;
   g_y_pos_last1 = g_y_pos;
   g_y_pos       = y;
}

static void change_mode(screen_mode_t *new_screen) {
   // This stops the cursor interrupt having any effect
   disable_cursors();
   // Possibly re-initialize the screen
   bool relayout = false;
   if (new_screen && (new_screen != screen || new_screen->mode_num >= CUSTOM_8BPP_SCREEN_MODE)) {
      if (shadow_live) {
         fb_screens_keep(screen);  // the old layout's bytes, for the screen not cleared
         relayout = true;
      }
      screen = new_screen;
      if (screen->mode_flags & F_TELETEXT) {
         screen->init(screen, &font_teletext);
      } else {
         screen->init(screen, &font_normal);
      }
   }
   // the screens this MODE draws into and shows, before the clear below
   // clears the one it draws into
   shadow_apply();
   // reset the screen to it's default state
   screen->reset(screen);
   // Return the text cell to the mode's native grid.  The splash screen
   // leaves font_normal at scale 2 (select_font(12,2,2,0)) and a user
   // VDU 23,19 can do the same - without this every later mode renders
   // double-width (the "20 column" corruption seen after any framebuffer
   // re-init).  Here rather than in screen->reset, which VDU 20 calls too:
   // VDU 20 is colours only, and changing the cell behind the text grid's
   // back put glyphs outside the screen.  MODE 7's font is set by tt_reset.
   if (!(screen->mode_flags & F_TELETEXT)) {
      font_t *font = screen->font;
      char spacing_h = (screen->mode_flags & (F_BBC_GAP | F_GAP)) ? 2 : 0;
      font->set_scale_w(font, 1);
      font->set_scale_h(font, 1);
      font->set_spacing_w(font, 0);
      font->set_spacing_h(font, spacing_h);
      // The font and its rounding (VDU 23,19) are kept, but text is drawn
      // unclipped and relies on one cell fitting the screen: a mode too
      // small for the cell (a VDU 23,22 mode can be 8x8, a rounded cell is
      // 16x16) gets the default 8x8 font back.  MODEs 0-6 hold any cell
      // left after the reset above (at most 16x24), so only an (unsupported) VDU 23,22 mode gets here, and
      // the re-initialised font loses its user-defined characters -
      // documented, not handled.
      if (font->get_overall_w(font) > screen->width || font->get_overall_h(font) > screen->height) {
         initialize_font_by_number(DEFAULT_FONT, font);
         font->set_spacing_h(font, spacing_h);
      }
   }
   // update the colour flash rate
   if (screen->mode_flags & F_TELETEXT) {
      flash_mark_time  = 16;
      flash_space_time = 48;
   } else {
      flash_mark_time  = 25;
      flash_space_time = 25;
   }
   // initialize the primitives
   prim_init(screen);
   // initialise VDU variable
   init_variables();
   // clear screen
   text_area_clear(NULL);
   // reset all sprite definitions
   prim_reset_sprites(screen);
   // the screen this MODE does not draw into keeps its bytes (fb_screens_keep)
   if (relayout)
      fb_screens_restore(screen);
}

static void set_graphics_area(const screen_mode_t *scr, const g_clip_window_t *window) {
   // The MOS's rule (MOS 3.20 VDU 24): a window whose right edge is left of
   // its left edge, or whose top is below its bottom, is ignored - judged in
   // external units, and an edge may equal its opposite (a one-pixel
   // window); then, in pixels, so is one with any edge off the screen,
   // which prim_set_graphics_area judges.  g_window changes only with the
   // clipping window, so the two always agree.
   if (window->left > window->right || window->bottom > window->top) {
      return;
   }
   // Transform to screen coordinates
   int16_t x1 = (int16_t)(window->left   >> scr->xeigfactor);
   int16_t y1 = (int16_t)(window->bottom >> scr->yeigfactor);
   int16_t x2 = (int16_t)(window->right  >> scr->xeigfactor);
   int16_t y2 = (int16_t)(window->top    >> scr->yeigfactor);
   // Set the clipping window, and accept the window if that did
   if (prim_set_graphics_area(screen, x1, y1, x2, y2)) {
      g_window = *window;
   }
}

static int read_character(int x_pos, int y_pos) {
   int tmp = disable_cursors();
   int c = screen->read_character(screen, x_pos, y_pos, c_bg_col);
   if (tmp) {
      enable_cursors();
   }
   return c;
}

// ==========================================================================
// VDU 4 mode: cursor commands operate on text cursor
// ==========================================================================

static void text_cursor_left(const uint8_t *buf) {
   if (c_x_pos > t_window.left) {
      c_x_pos--;
   } else {
      c_x_pos = t_window.right;
      text_cursor_up(NULL);
   }
   update_cursors();
}

static void text_cursor_right(const uint8_t *buf) {
   if (c_x_pos < t_window.right) {
      c_x_pos++;
   } else {
      c_x_pos = t_window.left;
      text_cursor_down(NULL);
   }
   update_cursors();
}

static void text_cursor_up(const uint8_t *buf) {
   if (c_y_pos > t_window.top) {
      c_y_pos--;
   } else {
      text_area_scroll(SCROLL_DOWN);
   }
   update_cursors();
}

static void text_cursor_down(const uint8_t *buf) {
   if (c_y_pos < t_window.bottom) {
      c_y_pos++;
   } else {
      text_area_scroll(SCROLL_UP);
   }
   update_cursors();
}

static void text_cursor_col0(const uint8_t *buf) {
   disable_edit_cursor();
   c_x_pos = t_window.left;
   update_cursors();
}

static void text_cursor_home(const uint8_t *buf) {
   c_x_pos = t_window.left;
   c_y_pos = t_window.top;
   update_cursors();
}

static void text_cursor_tab(const uint8_t *buf) {
   int x = buf[1];
   int y = buf[2];
#ifdef DEBUG_VDU
   printf("cursor move to %d %d\n", x, y);
#endif
   // Take account of current text window, in int: a byte sum wraps (250
   // plus a window at column 10 is 4, left of the window) where the MOS's
   // signed compare refuses it
   x += t_window.left;
   y += t_window.top;
   if (x <= t_window.right && y <= t_window.bottom) {
      c_x_pos = (int16_t)x;
      c_y_pos = (int16_t)y;
      update_cursors();
   }
}

static void text_area_clear(const uint8_t *buf) {
   int tmp = disable_cursors();
   screen->clear(screen, &t_window, c_bg_col);
   fb_text_cleared(screen, &t_window);
   if (tmp) {
      enable_cursors();
   }
   c_x_pos = t_window.left;
   c_y_pos = t_window.top;
   update_cursors();
}

static void text_delete(const uint8_t *buf) {
   text_cursor_left(NULL);
   int tmp = disable_cursors();
   screen->write_character(screen, ' ', c_x_pos, c_y_pos, c_fg_col, c_bg_col);
   if (tmp) {
      enable_cursors();
   }
   update_cursors();
}

// ==========================================================================
// VDU 5 mode: cursor commands operate on graphics cursor
// ==========================================================================

// Notes:
//    g_x_pos/g_y_pos are in absolute external coordinates
//    g_window.left/max are also in absolute external coordinates
//    font_width/height are in screen pixels

static void graphics_cursor_left(const uint8_t *buf) {
   g_x_pos = (int16_t)(g_x_pos - (font_width << screen->xeigfactor));
   if (g_x_pos < g_window.left) {
      g_x_pos = (int16_t)(g_window.right + 1 - (font_width << screen->xeigfactor));
      graphics_cursor_up(NULL);
   }
}

static void graphics_cursor_right(const uint8_t *buf) {
   g_x_pos = (int16_t)( g_x_pos + (font_width << screen->xeigfactor));
   if (g_x_pos > g_window.right) {
      g_x_pos = g_window.left;
      graphics_cursor_down(NULL);
   }
}

static void graphics_cursor_up(const uint8_t *buf) {
   g_y_pos = (int16_t)(g_y_pos + (font_height << screen->yeigfactor));
   if (g_y_pos > g_window.top) {
      g_y_pos = (int16_t)((g_window.bottom - 1) + (font_height << screen->yeigfactor));
   }
}

static void graphics_cursor_down(const uint8_t *buf) {
   g_y_pos = (int16_t)(g_y_pos - (font_height << screen->yeigfactor));
   if (g_y_pos < g_window.bottom) {
      g_y_pos = g_window.top;
   }
}

static void graphics_cursor_col0(const uint8_t *buf) {
   g_x_pos = g_window.left;
}

static void graphics_cursor_home(const uint8_t *buf) {
   g_x_pos = g_window.left;
   g_y_pos = g_window.top;
}

static void graphics_cursor_tab(const uint8_t *buf) {
   int x = (int)buf[1];
   int y = (int)buf[2];
#ifdef DEBUG_VDU
   printf("cursor move to %d %d\n", x, y);
#endif
   // Scale to absolute external coordinates: column x from the left edge of
   // the graphics window and row y down from its top, the cell's top-left
   // landing on the cursor as it does for every VDU 5 character.  Measured
   // against MOS 3.20 (tools/vdutest vdu5-31-rows): row 0 is the top row.
   x = x * (font_width << screen->xeigfactor);
   y = y * (font_height << screen->yeigfactor);
   // Deliberately don't range check here
   g_x_pos = (int16_t)(g_window.left + x);
   g_y_pos = (int16_t)(g_window.top - y);
}

static void graphics_area_clear(const uint8_t *buf) {
   g_x_pos = g_window.left;
   g_y_pos = g_window.top;
   prim_clear_graphics_area(screen);
}

static void graphics_delete(const uint8_t *buf) {
   graphics_cursor_left(NULL);
   int x = g_x_pos >> screen->xeigfactor;
   int y = g_y_pos >> screen->yeigfactor;
   prim_fill_rectangle(screen, x, y, x + (font_width - 1), y - (font_height - 1), PC_BG);
}

// ==========================================================================
// VDU 23 commands
// ==========================================================================

// Point drawing and the display at the screens the state selects.  The
// cursor is on the screen shown, so it comes off before that can change.
static void shadow_apply(void) {
   bool draw = false, display = false;
   if (shadow_live) {
      draw    = shadow_v112 ? shadow_v112 == 2 : shadow_mode;
      display = shadow_v113 ? shadow_v113 == 2 : shadow_mode;
   }
   int tmp = disable_cursors();
   fb_shadow_select(screen, draw, display);
   if (tmp) {
      enable_cursors();
   }
}

// An OSBYTE 112, 113 or 114 the MOS has made with X = x (helper 2's report 3)
static void shadow_osbyte(uint8_t a, uint8_t x) {
   switch (a) {
   case 112: shadow_v112 = x; break;
   case 113: shadow_v113 = x; break;
   case 114: shadow_v114 = x; break;
   default:  return;
   }
   shadow_live = true;
   shadow_apply();
}

// A report is done: to the mirror, or the state.  The cursor is no part of
// the screen's bytes, so it comes off around them.
static void shadow_report_done(uint8_t type, uint8_t acccon, const uint8_t *pay, unsigned len) {
   static bool tube;              // helper 2 says, each time it runs
   int tmp = disable_cursors();
   switch (type) {
   case SHADOW_REP_CLI:
      swr_mirror_cli(screen, pay, len, acccon, tube);
      break;
   case SHADOW_REP_OSW42:
      swr_mirror_osword42(screen, pay, acccon, tube);
      break;
   case SHADOW_REP_OSBYTE:
      shadow_osbyte(pay[0], pay[1]);
      break;
   case SHADOW_REP_TUBE:
      tube = pay[0] != 0u;
      break;
   }
   if (tmp) {
      enable_cursors();
   }
}

// VDU 23,0,SHADOW_REPORT_START/NEXT,...: helper 2's reports, in the VDU queue
// so in order with the drawing around them.  A binary report ends at its
// type's length, a command at its CR; the rest of the last VDU 23 is not the
// report's.  A copy cut short - a new report before it was done, or a command
// longer than the Pi keeps - is one the mirror cannot follow, so it is told it
// lost track.
static void shadow_report(const uint8_t *buf) {
   static uint8_t pay[SHADOW_REP_CLI_MAX];
   static unsigned len, need;     // need 0: no report under way
   static uint8_t type, acccon;
   const uint8_t *b = buf + 2;    // after the 0 and the register
   unsigned n = 7;
   if (buf[1] == SHADOW_REPORT_START) {
      if (need != 0u && (type == SHADOW_REP_CLI || type == SHADOW_REP_OSW42))
         swr_mirror_lost();
      type = b[0];
      acccon = b[1];
      b += 2;
      n = 5;
      len = 0;
      need = type == SHADOW_REP_CLI ? sizeof pay
           : (type == SHADOW_REP_OSBYTE || type == SHADOW_REP_TUBE || type == SHADOW_REP_OSW42) ? type : 0u;
      if (need == 0u)
         return;                   // not a report this knows
   } else if (need == 0u) {
      return;                      // the rest of one it did not start
   }
   for (unsigned i = 0; i < n; i++) {
      pay[len++] = b[i];
      if (type == SHADOW_REP_CLI && b[i] == 13u) {
         need = 0;
         shadow_report_done(type, acccon, pay, len);
         return;
      }
      if (len == need) {
         need = 0;
         if (type == SHADOW_REP_CLI)
            swr_mirror_lost();     // no CR in what the Pi keeps
         else
            shadow_report_done(type, acccon, pay, len);
         return;
      }
   }
}

static void vdu23_0(const uint8_t *buf) {
   // VDU 23,0: Write CRTC Register
   int tmp;
   switch (buf[1]) {
   case EDIT_CURSOR_REG:
      edit_cursor_report(buf[2], buf[3], buf[4]);
      break;
   case SHADOW_REPORT_START:
   case SHADOW_REPORT_NEXT:
      shadow_report(buf);
      break;
   case 10:
   case 11:
      // Cursor Start or End
      tmp = disable_cursors();
      if (buf[1] & 1) {
         cursor_end = buf[2] & 0x1f;
      } else {
         cursor_start = buf[2] & 0x1f;
         // Writing x01x xxxx turns off the cursor
         cursor_off = (buf[2] & 0x60) == 0x20;
      }
      if (tmp) {
         enable_cursors();
      }
      break;
   }
}

static void vdu23_1(const uint8_t *buf) {
   // VDU 23,1: Enable/Disable cursor
   if (buf[1] & 1) {
      enable_cursors();
   } else {
      disable_cursors();
   }
   update_cursors();
}

static void vdu23_2(const uint8_t *buf) {
   // VDU 23,2: Set ECF1 Pattern
   prim_set_ecf_pattern(screen, 0, buf + 1);
}

static void vdu23_3(const uint8_t *buf) {
   // VDU 23,3: Set ECF2 Pattern
   prim_set_ecf_pattern(screen, 1, buf + 1);
}

static void vdu23_4(const uint8_t *buf) {
   // VDU 23,4: Set ECF3 Pattern
   prim_set_ecf_pattern(screen, 2, buf + 1);
}

static void vdu23_5(const uint8_t *buf) {
   // VDU 23,5: Set ECF4 Pattern
   prim_set_ecf_pattern(screen, 3, buf + 1);
}

static void vdu23_6(const uint8_t *buf) {
   // VDU 23,6: Set Dot Pattern
   prim_set_dot_pattern(screen, buf + 1);
}

static void vdu23_7(const uint8_t *buf) {
   // VDU 23,7,extent,direction,movement,0,0,0,0,0 (Scroll rectangle)
   // Extent
   t_clip_window_t window;
   switch (buf[1]) {
   case 0:
      window = t_window;
      break;
   case 1:
      window.left = 0;
      window.top = 0;
      window.right = (uint8_t)(text_width - 1);
      window.bottom = (uint8_t)(text_height - 1);
      break;
   default: return;
   }

   // Direction
   scroll_dir_t dir;
   switch (buf[2]) {
   case 0: dir = SCROLL_RIGHT; break;
   case 1: dir = SCROLL_LEFT ; break;
   case 2: dir = SCROLL_DOWN ; break;
   case 3: dir = SCROLL_UP   ; break;
   case 4: dir = SCROLL_RIGHT; break;
   case 5: dir = SCROLL_LEFT ; break;
   case 6: dir = SCROLL_DOWN ; break;
   case 7: dir = SCROLL_UP   ; break;
   default: return;
   }

   // Movement: TODO

   // Scroll
   int tmp = disable_cursors();
   fb_text_scrolled(screen, &window, dir);   // the CRTC start, before the pixels move
   screen->scroll(screen, &window, c_bg_col, dir);
   if (tmp) {
      enable_cursors();
   }
}

static void vdu23_8(const uint8_t *buf) {
  // VDU 23,8,t0,t1,x0,y0,x1,y1,0,0 (Clear Block)
   const uint8_t t[2] = { buf[1], buf[2] };
   uint8_t x[2] = { buf[3], buf[5] };
   uint8_t y[2] = { buf[4], buf[6] };

#ifdef DEBUG_VDU
   printf("%d %d %d %d %d %d\n", t[0], t[1], x[0], y[0], x[1], y[1]);
#endif
   // Cast everything to 8-bit so maths works out correctly
   uint8_t cx     = (uint8_t) ( c_x_pos - t_window.left );
   uint8_t cy     = (uint8_t) ( c_y_pos - t_window.top );
   uint8_t left   = (uint8_t) 0;
   uint8_t top    = (uint8_t) 0;
   uint8_t right  = (uint8_t) (t_window.right - t_window.left + 1);
   uint8_t bottom = (uint8_t) (t_window.bottom - t_window.top);

#ifdef DEBUG_VDU
   printf("cx=%d, cy=%d, l=%d, t=%d, r=%d, b=%d\n", cx, cy, left, top, right, bottom);
#endif

   // Calculate start position/end (in absolute characters cells)
   for (int i = 0; i < 2; i++) {
      switch (t[i]) {
      case 0:
         // top left of window
         x[i] = (uint8_t)(x[i] + left);
         y[i] = (uint8_t)(y[i] + top);
         break;
      case 1:
         // top of cursor column
         x[i] = (uint8_t)(x[i] + cx);
         y[i] = (uint8_t)(y[i] + top);
         break;
      case 2:
         // off top right of window
         x[i] = (uint8_t)(x[i] + right);
         y[i] = (uint8_t)(y[i] + top);
         break;
      case 4:
         // left of cursor line
         x[i] = (uint8_t)(x[i] + left);
         y[i] = (uint8_t)(y[i] + cy);
         break;
      case 5:
         // cursor position
         x[i] = (uint8_t)(x[i] + cx);
         y[i] = (uint8_t)(y[i] + cy);
         break;
      case 6:
         // off right of cursor line
         x[i] = (uint8_t)(x[i] + right);
         y[i] = (uint8_t)(y[i] + cy);
         break;
      case 8:
         // bottom left of window
         x[i] = (uint8_t)(x[i] + left);
         y[i] = (uint8_t)(y[i] + bottom);
         break;
      case 9:
         // bottom of cursor column
         x[i] = (uint8_t)(x[i] + cx);
         y[i] = (uint8_t)(y[i] + bottom);
         break;
      case 10:
         // off bottom right of window
         x[i] = (uint8_t)(x[i] + right);
         y[i] = (uint8_t)(y[i] + bottom);
         break;
      }

      // Maybe easier if x[] and y[] were int8_t rather than uint8_t
      if (x[i] >= 0x80 ) {
         x[i] = left;
      } else if (x[i] > right) {
         x[i] = right;
      }

      if (y[i] >= 0x80 ) {
         y[i] = top;
      } else if (y[i] > bottom) {
         y[i] = bottom;
      }
   }

#ifdef DEBUG_VDU
   printf("Clear %d,%d to %d,%d exclusive\n", x[0], y[0], x[1], y[1]);
#endif

   // Check again if end point is before the start point
   if (y[1] < y[0] || (y[1] == y[0] && x[1] <= x[0])) {
      // Nothing to clear
      return;
   }

     // Make absolute
   x[0] = (uint8_t)(x[0] + t_window.left);
   x[1] = (uint8_t)(x[1] + t_window.left);
   y[0] = (uint8_t)(y[0] + t_window.top);
   y[1] = (uint8_t)(y[1] + t_window.top);

   // Disable cursor to avoid artifacts
   int tmp = disable_cursors();

   t_clip_window_t window;

   // Special case, both start and end on same line
   if (y[0] == y[1]) {

      window.left   = x[0];
      window.right  = (uint8_t)(x[1] - 1); // Make x[1] inclusive
      window.top    = y[0];
      window.bottom = y[0];
      screen->clear(screen, &window, c_bg_col);

   } else {

      // ....................
      // ....................
      // ....AAAAAAAAAAAAAAAA
      // CCCCCCCCCCCCCCCCCCCC
      // CCCCCCCCCCCCCCCCCCCC
      // CCCCCCCCCCCCCCCCCCCC
      // BBBBBBBBBBB.........
      // ....................
      // ....................

      // Clear partial top line (A above, if it exists)
      if (x[0] > t_window.left) {
         window.left   = x[0];
         window.right  = t_window.right;
         window.top    = y[0];
         window.bottom = y[0];
         screen->clear(screen, &window, c_bg_col);
         // Move start row down a line
         y[0]++;
      }

      // Clear partial bottom line (B above, if it exists)
      if (x[1] <= t_window.right) { // <= as x[1] is exclusive
         // Gracefully handle the corner case where x[1] (exclusive) points to the first col in the window
         if (x[1] > t_window.left) {
            window.left   = t_window.left;
            window.right  = (uint8_t) (x[1] - 1); // Make x[1] inclusive
            window.top    = y[1];
            window.bottom = y[1];
            screen->clear(screen, &window, c_bg_col);
         }
         // Move end row back a line
         y[1]--;
      }

      // Clear any whole lines in between (C above, if it exists)
      if (y[1] >= y[0]) {
         window.left   = t_window.left;
         window.right  = t_window.right;
         window.top    = y[0];
         window.bottom = y[1];
         screen->clear(screen, &window, c_bg_col);
      }
   }

   // Re-enable cursors
   if (tmp) {
      enable_cursors();
   }
}

static void vdu23_9(const uint8_t *buf) {
   // VDU 23,9: Set flash mark (on) time
   flash_mark_time = buf[1];
}

static void vdu23_10(const uint8_t *buf) {
   // VDU 23,10: Set flash space (off) time
   flash_space_time = buf[1];
}

static void vdu23_11(const uint8_t *buf) {
   // VDU 23,11: Set Default ECF Patterns
   prim_set_ecf_default(screen);
   // Also sets the ECF Mode back to legacy BBC/Master
   prim_set_ecf_mode(screen, 0);
}

static void vdu23_12(const uint8_t *buf) {
   // VDU 23,12: Set ECF1 Pattern to a simple 2x4 pattern
   prim_set_ecf_simple(screen, 0, buf + 1);
}

static void vdu23_13(const uint8_t *buf) {
   // VDU 23,13: Set ECF2 Pattern to a simple 2x4 pattern
   prim_set_ecf_simple(screen, 1, buf + 1);
}

static void vdu23_14(const uint8_t *buf) {
   // VDU 23,14: Set ECF3 Pattern to a simple 2x4 pattern
   prim_set_ecf_simple(screen, 2, buf + 1);
}

static void vdu23_15(const uint8_t *buf) {
   // VDU 23,15: Set ECF4 Pattern to a simple 2x4 pattern
   prim_set_ecf_simple(screen, 3, buf + 1);
}

/* VDU 23,17 (tints, ECF mode and origin, swap text colours) is RISC OS's;
   the Master's MOS 3.20 ignores it, so the Pi does too and its picture keeps
   matching the Beeb's (dp111, 2026-10-08: VDU 23,17,5 swapped the text
   colours on the Pi but not on the Master).  The handler stays, behind
   FB_VDU23_17_RISCOS, for a build that wants the RISC OS behaviour. */
#define FB_VDU23_17_RISCOS 0
#if FB_VDU23_17_RISCOS
static void vdu23_17(const uint8_t *buf) {
   // vdu 23,17: Set subsidiary colour effects
   switch (buf[1]) {
   case 0:
      // VDU 23,17,0 - sets tint for text foreground colour
      c_fg_tint = buf[2];
      c_fg_col = calculate_colour(c_fg_gcol, c_fg_tint);
      break;
   case 1:
      // VDU 23,17,1 - sets tint for text background colour
      c_bg_tint = buf[2];
      c_bg_col = calculate_colour(c_bg_gcol, c_bg_tint);
      break;
   case 2:
      // VDU 23,17,2 - sets tint for graphics foreground colour
      g_fg_tint = buf[2];
      prim_set_fg_col(screen, calculate_colour(g_fg_gcol, g_fg_tint));
      break;
   case 3:
      // VDU 23,17,3 - sets tint for graphics background colour
      g_bg_tint = buf[2];
      prim_set_bg_col(screen, calculate_colour(g_bg_gcol, g_bg_tint));
      break;
   case 4:
      // VDU 23,17,4 - Select colour patterns mode
      prim_set_ecf_mode(screen, buf[2] & 1);
      break;
   case 5:
      // VDU 23,17,5 - Swap text colours
      {
         pixel_t tmp = c_fg_col;
         c_fg_col = c_bg_col;
         c_bg_col = tmp;
         break;
      }
   case 6:
      // VDU 23,17,6,x;y;0,0,0 - Set ECF origin
      {
         int16_t x = (int16_t)(buf[2] + (buf[3] << 8));
         int16_t y = (int16_t)(buf[4] + (buf[5] << 8));
         prim_set_ecf_origin(screen, x, y);
         break;
      }
   case 7:
      // TODO VDU 23,17,7 - Set character size and spacing
      // VDU 23,17,7,flags,xsize;ysize;0,0
      break;
   default:
      break;
   }
}
#endif

static void vdu23_19(const uint8_t *buf) {
   // Select Custom Font and/or Custom Font Metrics
   // VDU 23,19,0,<font number>,0,0,0,0,0,0
   // VDU 23,19,0,<font number>,<h scale>,<v_scale>,<h_spacing>,<v_spacing>,<rounding>,0
   // VDU 23,19,1,<h scale>,<v scale>,0,0,0,0,0
   // VDU 23,19,2,<h spacing>,<v spacing>,0,0,0,0,0
   // VDU 23,19,3,<rounding>
   // VDU 23,19,"FONTNAME" (max of 8 characters, with 0 terminator if less than 8)
   // VDU 23,19,128,<num>,0,0,0,0,0,0 (print the name of the font with number n)
   //
   // Notes:
   // - Any metric of value &FF is ignored
   // - A scale of value &00 is also ignored

   // On enter, buf points to 19, so increment
   buf++;

   // The cursors are drawn with the cell metrics: take them off the screen
   // with the old ones before anything below can change the cell
   int tmp = disable_cursors();

   font_t *font = &font_normal;

   // The text layer writes glyphs unclipped (set_pixel is too hot to carry a
   // bounds test), relying on the grid: text_width*font_width <= width and
   // likewise for height. That holds whenever one cell fits the screen, so a
   // request that grows the cell past the screen is refused here and the
   // previous font/metrics come back.  The metrics change only here and in
   // change_mode, which keeps the same rule for a smaller mode.
   uint32_t old_number    = font->get_number(font);
   char     old_scale_w   = font->get_scale_w(font);
   char     old_scale_h   = font->get_scale_h(font);
   char     old_spacing_w = font->get_spacing_w(font);
   char     old_spacing_h = font->get_spacing_h(font);
   char     old_rounding  = font->get_rounding(font);

   if (buf[0] >= 'A' && buf[0] <= 'Z') {
      // Select the font by name (up to 8 upper case characters)
      initialize_font_by_name((const char *)buf, font);
   } else {
      switch (buf[0]) {
      case 0:
         // Select the font by number
         initialize_font_by_number(buf[1], font);
         /* The extended form is any metric given at all; all zeros is the
            short form, the font alone.  A scale of 0 is ignored on its own,
            as VDU 23,19,1 does - it used to drop the spacing and rounding
            given with it as well. */
         if ((buf[2] | buf[3] | buf[4] | buf[5] | buf[6]) != 0) {
            if (buf[2] != 0 && buf[2] != 0xff) {
               font->set_scale_w(font, buf[2]);
            }
            if (buf[3] != 0 && buf[3] != 0xff) {
               font->set_scale_h(font, buf[3]);
            }
            if (buf[4] != 0xff) {
               font->set_spacing_w(font, buf[4]);
            }
            if (buf[5] != 0xff) {
               font->set_spacing_h(font, buf[5]);
            }
            if (buf[6] <= 2) {
               font->set_rounding(font, buf[6]);
            }
         }
         break;
      case 1:
         if (buf[1] != 0x00 && buf[1] != 0xff) {
            font->set_scale_w(font, buf[1]);
         }
         if (buf[2] != 0x00 && buf[2] != 0xff) {
            font->set_scale_h(font, buf[2]);
         }
         break;
      case 2:
         if (buf[1] != 0xff) {
            font->set_spacing_w(font, buf[1]);
         }
         if (buf[2] != 0xff) {
            font->set_spacing_h(font, buf[2]);
         }
         break;
      case 3:
         if (buf[1] <= 2) {
            font->set_rounding(font, buf[1]);
         }
         break;
      case 128:
         fb_writes(get_font_name(buf[1]));
         break;
      }
   }
   if (font->get_overall_w(font) > screen->width || font->get_overall_h(font) > screen->height) {
      if (font->get_number(font) != old_number) {
         initialize_font_by_number(old_number, font);
      }
      font->set_scale_w(font, old_scale_w);
      font->set_scale_h(font, old_scale_h);
      font->set_spacing_w(font, old_spacing_w);
      font->set_spacing_h(font, old_spacing_h);
      font->set_rounding(font, old_rounding);
   }
#ifdef DEBUG_VDU
   if (font != NULL)
   {
   printf("    Font name: %s\n",    font->get_name(font));
   printf("  Font number: %"PRId32"\n",    font->get_number(font));
   printf("   Font scale: %d,%d\n", font->get_scale_w(font),   font->get_scale_h(font));
   printf(" Font spacing: %d,%d\n", font->get_spacing_w(font), font->get_spacing_h(font));
   printf("Font rounding: %d\n",    font->get_rounding(font));
   }
#endif
   // As the font metrics have changed, update text area
   update_text_area();
   if (tmp) {
      enable_cursors();
   }
   update_cursors();
}

/* The OS's post-fill cursor rule.  VDU-layer semantics keyed to the PLOT
   code, so it belongs here with the dispatch that owns g_x_pos/g_y_pos -
   prim_fill_area used to reach into these globals from the pixel layer. */
static void apply_fill_cursors(const fill_result_t *r) {
   /* uses the file-scope `screen`, like the rest of the VDU dispatch */
   if (!r->drawn)
      return;
   switch (r->error) {
   case 1:
      // Error 1 (used for fill LR)
      //    set current cursor to the new point (which it already is)
      //    set last cursor to lie on a different line
      g_x_pos_last1 = g_x_pos;
      g_y_pos_last1 = (int16_t)(g_y_pos + (1 << screen->yeigfactor));
      break;
   case 2:
      // Error 2 (used for fill R)
      //    set last cursor to the new point
      //    set current cursor one pixel to the left
      g_x_pos_last1 = g_x_pos;
      g_y_pos_last1 = g_y_pos;
      g_x_pos = (int16_t)(g_x_pos - (1 << screen->xeigfactor));
      break;
   default:
      // No error, update with the line drawn
      g_x_pos =       (int16_t)(r->x_right << screen->xeigfactor);
      g_x_pos_last1 = (int16_t)(r->x_left  << screen->xeigfactor);
      g_y_pos_last1 = g_y_pos;
      break;
   }
}

static void vdu23_22(const uint8_t *buf) {
   // VDU 23,22,xpixels;ypixels;xchars,ychars,colours,flags
   // User Defined Screen Mode
   int x_pixels = buf[1] | (buf[2] << 8);
   int y_pixels = buf[3] | (buf[4] << 8);
   unsigned int n_colours = buf[7] & 0xff;
   if (n_colours == 0) {
      n_colours = 256;
   }
   /* Upper bound as well as lower.  x/y arrive as 16-bit values, so without
      this a VDU 23,22,255,255,255,255,0,0,0,0 asks for 65535x65535 - at
      32bpp that is pitch*height = 4.29e9, which overflows the uint32_t the
      allocation is sized with and can never be satisfied anyway.  Cap at
      4096 in each axis: comfortably above any real display, and it keeps
      pitch*height inside 64 MB so the arithmetic downstream stays exact.
      Anything the GPU still cannot satisfy is handled by the fallback in
      default_init_screen. */
   if (x_pixels < 8 || y_pixels < 8 || x_pixels > 4096 || y_pixels > 4096) {
      return;
   }

   fb_custom_mode(x_pixels, y_pixels, n_colours);
}

static void vdu23_27(const uint8_t *buf) {
   // VDU 23,27,0,N,0,0,0,0,0,0 - select sprite to be plotted
   // VDU 23,27,1,N,0,0,0,0,0,0 - define sprite
   if (buf[1] == 0) {
      // Select sprite to be plotted
      current_sprite = buf[2];
   } else if (buf[1] == 1) {
      // Define sprite
      int x_pos       = g_x_pos       >> screen->xeigfactor;
      int y_pos       = g_y_pos       >> screen->yeigfactor;
      int x_pos_last1 = g_x_pos_last1 >> screen->xeigfactor;
      int y_pos_last1 = g_y_pos_last1 >> screen->yeigfactor;
      prim_define_sprite(screen, buf[2], x_pos, y_pos, x_pos_last1, y_pos_last1);
   }
}
// ==========================================================================
// VDU commands
// ==========================================================================

static void vdu_4(const uint8_t *buf) {
   (void)buf;
   text_at_g_cursor = 0;
   enable_cursors();
}

/* Codes 8-13, 30, 31 and 127 act on the graphics cursor in VDU 5 mode and on
   the text cursor in VDU 4 mode.  Control codes are a vanishing fraction of
   VDU traffic - printable characters never reach these - so resolving the
   mode here costs nothing measurable and lets the table be const. */
static void vdu_cursor_left (const uint8_t *buf)
{ if (text_at_g_cursor) graphics_cursor_left (buf); else text_cursor_left (buf); }
static void vdu_cursor_right(const uint8_t *buf)
{ if (text_at_g_cursor) graphics_cursor_right(buf); else text_cursor_right(buf); }
static void vdu_cursor_down (const uint8_t *buf)
{ if (text_at_g_cursor) graphics_cursor_down (buf); else text_cursor_down (buf); }
static void vdu_cursor_up   (const uint8_t *buf)
{ if (text_at_g_cursor) graphics_cursor_up   (buf); else text_cursor_up   (buf); }
static void vdu_area_clear  (const uint8_t *buf)
{ if (text_at_g_cursor) graphics_area_clear  (buf); else text_area_clear  (buf); }
static void vdu_cursor_col0 (const uint8_t *buf)
{ if (text_at_g_cursor) graphics_cursor_col0 (buf); else text_cursor_col0 (buf); }
static void vdu_cursor_home (const uint8_t *buf)
{ if (text_at_g_cursor) graphics_cursor_home (buf); else text_cursor_home (buf); }
static void vdu_cursor_tab  (const uint8_t *buf)
{ if (text_at_g_cursor) graphics_cursor_tab  (buf); else text_cursor_tab  (buf); }
static void vdu_delete      (const uint8_t *buf)
{ if (text_at_g_cursor) graphics_delete      (buf); else text_delete      (buf); }

static void vdu_5(const uint8_t *buf) {
   (void)buf;
   /* the copy cursor too: cursor_interrupt goes on flashing it while it is
      enabled, over whatever is then plotted there */
   e_enabled = 0;
   disable_cursors();
   text_at_g_cursor = 1;
}

static void vdu_16(const uint8_t *buf) {
   prim_clear_graphics_area(screen);
}

static void vdu_17(const uint8_t *buf) {
   uint8_t col = (uint8_t)(buf[1] & COLOUR_MASK & screen->ncolour);
   if (buf[1] & 128) {
      c_bg_gcol = col;
      c_bg_col = calculate_colour(c_bg_gcol, c_bg_tint);
#ifdef DEBUG_VDU
      printf("bg = %"PRIx32"\n", c_bg_col);
#endif
   } else {
      c_fg_gcol = col;             ;
      c_fg_col = calculate_colour(c_fg_gcol, c_fg_tint);
#ifdef DEBUG_VDU
      printf("fg = %"PRIx32"\n", c_fg_col);
#endif
   }
}

static void vdu_18(const uint8_t *buf) {
   uint8_t mode = buf[1];
   uint8_t col = (uint8_t)(buf[2] & COLOUR_MASK & screen->ncolour);
   if (buf[2] & 128) {
      g_bg_gcol = col;
      prim_set_bg_plotmode(screen, mode);
      prim_set_bg_col(screen, calculate_colour(g_bg_gcol, g_bg_tint));
   } else {
      g_fg_gcol = col;
      prim_set_fg_plotmode(screen, mode);
      prim_set_fg_col(screen, calculate_colour(g_fg_gcol, g_fg_tint));
   }
}

static void vdu_19(const uint8_t *buf) {
   uint8_t l = buf[1];
   uint8_t p = buf[2];
   uint8_t r = buf[3];
   uint8_t g = buf[4];
   uint8_t b = buf[5];
   // Don't allow Palette Changes in MODE 7 (there is no technical
   // reason for this, but doing so breaks Acornsoft Basic Editor)
   if (screen->mode_flags & F_TELETEXT) {
      return;
   }
   // The logical colour is taken modulo the mode's colours, as the MOS does
   // (MOS 3.20 ANDs it with numberOfLogicalColoursMinusOne): VDU 19,2 in a
   // 2-colour mode is colour 0.  Unmasked it reached palette entries no
   // pixel of the mode uses - in MODE 3/6 entry 2 is BBC_GAP_COL, the
   // black gap lines.  The AND assumes 2^k colours, true of MODEs 0-7; a
   // VDU 23,22 custom mode with another count is outside the supported set
   // and is masked the same way (documented, not handled).
   if (screen->ncolour < 255) {
      l &= (uint8_t)screen->ncolour;
   }
   // See http://beebwiki.mdfs.net/VDU_19
   if (p < 16) {
      // Set to Physical Colour
      b = (p & 4) ? 0xff : 0;
      g = (p & 2) ? 0xff : 0;
      r = (p & 1) ? 0xff : 0;
      screen->set_colour(screen, l, r, g, b);
      if (p & 8) {
         screen->set_colour(screen, (uint16_t)(l + 0x100), (uint32_t)(0xff - r), (uint32_t)(0xff - g), (uint32_t)(0xff - b));
      } else {
         screen->set_colour(screen, (uint16_t)(l + 0x100), r, g, b);
      }
   } else {
      // Set to RGB Colour
      if (p == 16 || p == 17) {
         // First flashing physical colour
         screen->set_colour(screen, (uint16_t)l, r, g, b);
      }
      if (p == 16 || p == 18) {
         // Second flashing physical colour
         screen->set_colour(screen, (uint16_t)(l + 0x100), r, g, b);
      }
   }
}

static void vdu_20(const uint8_t *buf) {
   // Colours only, as MOS 3.20 does it: the palette, the text and graphics
   // colours and both GCOL actions.  The font and the text grid are left
   // alone.  MODE 7 has no logical palette (VDU 19 is refused there) and
   // its screen->reset is the MODE change one - SAA5050 font, reveal - so
   // it gets the colour reset alone, which is all the MOS does in MODE 7.
   if (!(screen->mode_flags & F_TELETEXT)) {
      screen->reset(screen);
   }
   set_default_colours();
   prim_set_bg_plotmode(screen, PM_NORMAL);
   prim_set_fg_plotmode(screen, PM_NORMAL);
}

static void vdu_22(const uint8_t *buf) {
   vdu_enabled = true; // a mode change always re-enables the VDU drivers
   uint8_t mode = buf[1] & 0x7F; // Map MODE 128 to MODE 0, etc
   screen_mode_t *new_screen = get_screen_mode(mode);
   if (new_screen != NULL) {
      // bit 7, or OSBYTE 114, makes it a shadow one; a MODE puts OSBYTE 112
      // and 113 back to "as the MODE" (shadow_live)
      shadow_mode = (buf[1] & 0x80) || shadow_v114 == 0;
      shadow_v112 = shadow_v113 = 0;
      change_mode(new_screen);
   } else {
      fb_writes_literal("Unsupported screen mode!\r\n");
   }
}

static void vdu_23(const uint8_t *buf) {
#ifdef DEBUG_VDU
      printf("VDU %X %X %X %X %X %X %X %X %X %X\n", buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7], buf[8], buf[9]);
#endif
   // User defined characters
   if (buf[1] >= 32) {
      define_character(&font_normal, buf[1], buf + 2);
   } else {
      switch (buf[1]) {
      case  0: vdu23_0 (buf + 1); break;
      case  1: vdu23_1 (buf + 1); break;
      case  2: vdu23_2 (buf + 1); break;
      case  3: vdu23_3 (buf + 1); break;
      case  4: vdu23_4 (buf + 1); break;
      case  5: vdu23_5 (buf + 1); break;
      case  6: vdu23_6 (buf + 1); break;
      case  7: vdu23_7 (buf + 1); break;
      case  8: vdu23_8 (buf + 1); break;
      case  9: vdu23_9 (buf + 1); break;
      case 10: vdu23_10(buf + 1); break;
      case 11: vdu23_11(buf + 1); break;
      case 12: vdu23_12(buf + 1); break;
      case 13: vdu23_13(buf + 1); break;
      case 14: vdu23_14(buf + 1); break;
      case 15: vdu23_15(buf + 1); break;
#if FB_VDU23_17_RISCOS
      case 17: vdu23_17(buf + 1); break;
#else
      case 17: break;               /* ignored, as the Master's MOS does */
#endif
      case 19: vdu23_19(buf + 1); break;
      case 22: vdu23_22(buf + 1); break;
      case 27: vdu23_27(buf + 1); break;
      default: screen->unknown_vdu(screen, buf);
      }
   }
}

static void vdu_24(const uint8_t *buf) {
   g_clip_window_t window;
   window.left   = (int16_t)(buf[1] + (buf[2] << 8));
   window.bottom = (int16_t)(buf[3] + (buf[4] << 8));
   window.right  = (int16_t)(buf[5] + (buf[6] << 8));
   window.top    = (int16_t)(buf[7] + (buf[8] << 8));
#ifdef DEBUG_VDU
   printf("graphics area left:%d bottom:%d right:%d top:%d\n",
          window.left, window.bottom, window.right, window.top);
#endif
   // Transform to absolute external coordinates
   window.left   = (int16_t)(window.left + g_x_origin);
   window.bottom = (int16_t)(window.bottom + g_y_origin);
   window.right  = (int16_t)(window.right + g_x_origin);
   window.top    = (int16_t)(window.top + g_y_origin);
   // Set the window
   set_graphics_area(screen, &window);
}


static void vdu_25(const uint8_t *buf) {
   int skew;
   uint8_t g_mode = buf[1];
   int16_t x = (int16_t)(buf[2] + (buf[3] << 8));
   int16_t y = (int16_t)(buf[4] + (buf[5] << 8));

#ifdef DEBUG_VDU
   printf("plot %d %d %d\n", g_mode, x, y);
#endif

   if (g_mode & 4) {
      // Relative to the graphics origin
      update_g_cursors((int16_t)(g_x_origin + x), (int16_t)(g_y_origin + y));
   } else {
      // Relative to the last point.
      update_g_cursors((int16_t)(g_x_pos + x), (int16_t)(g_y_pos + y));
   }

   // Transform plotting coordinates to screen coordinates
   int x_pos       = g_x_pos       >> screen->xeigfactor;
   int y_pos       = g_y_pos       >> screen->yeigfactor;
   int x_pos_last1 = g_x_pos_last1 >> screen->xeigfactor;
   int y_pos_last1 = g_y_pos_last1 >> screen->yeigfactor;
   int x_pos_last2 = g_x_pos_last2 >> screen->xeigfactor;
   int y_pos_last2 = g_y_pos_last2 >> screen->yeigfactor;

   if (g_mode & 0x03) {

      plotcol_t colour;

      if ((g_mode & 0x03) == 1) {
         colour = PC_FG;
      } else if ((g_mode & 3) == 3) {
         colour = PC_BG;
      } else {
         colour = PC_INV;
      }

      switch (g_mode & 0xF8) {

      case 0:
         // Plot solid line (both endpoints included)
         prim_draw_line(screen, x_pos_last1, y_pos_last1, x_pos, y_pos, colour, g_mode);
         break;
      case 8:
         // Plot solid line (final endpoint omitted)
         prim_draw_line(screen, x_pos_last1, y_pos_last1, x_pos, y_pos, colour, g_mode);
         break;
      case 16:
         // Plot dotted line (both endpoints included)
         prim_draw_line(screen, x_pos_last1, y_pos_last1, x_pos, y_pos, colour, g_mode);
         break;
      case 24:
         // Plot dotted line (final endpoint omitted)
         prim_draw_line(screen, x_pos_last1, y_pos_last1, x_pos, y_pos, colour, g_mode);
         break;
      case 32:
         // Plot solid line (initial endpoint omitted)
         prim_draw_line(screen, x_pos_last1, y_pos_last1, x_pos, y_pos, colour, g_mode);
         break;
      case 40:
         // Plot solid line (both endpoints omitted)
         prim_draw_line(screen, x_pos_last1, y_pos_last1, x_pos, y_pos, colour, g_mode);
         break;
      case 48:
         // Plot dotted line (initial endpoint omitted)
         prim_draw_line(screen, x_pos_last1, y_pos_last1, x_pos, y_pos, colour, g_mode);
         break;
      case 56:
         // Plot dotted line (both endpoints omitted)
         prim_draw_line(screen, x_pos_last1, y_pos_last1, x_pos, y_pos, colour, g_mode);
         break;
      case 64:
         // Plot point
         prim_set_pixel(screen, x_pos, y_pos, colour);
         break;
      case 72:
         // Horizontal line fill (left and right) to non-background
         { fill_result_t r; prim_fill_area(screen, x_pos, y_pos, colour, HL_LR_NB, &r);
           apply_fill_cursors(&r); }
         break;
      case 80:
         // Fill a triangle
         prim_fill_triangle(screen, x_pos_last2, y_pos_last2, x_pos_last1, y_pos_last1, x_pos, y_pos, colour);
         break;
      case 88:
         // Horizontal line fill (right only) to background
         { fill_result_t r; prim_fill_area(screen, x_pos, y_pos, colour, HL_RO_BG, &r);
           apply_fill_cursors(&r); }
         break;
      case 96:
         // Fill a rectangle
         prim_fill_rectangle(screen, x_pos_last1, y_pos_last1, x_pos, y_pos, colour);
        break;
      case 104:
         // Horizontal line fill (left and right) to foreground
         { fill_result_t r; prim_fill_area(screen, x_pos, y_pos, colour, HL_LR_FG, &r);
           apply_fill_cursors(&r); }
         break;
      case 112:
         // Fill a parallelogram
         prim_fill_parallelogram(screen, x_pos_last2, y_pos_last2, x_pos_last1, y_pos_last1, x_pos, y_pos, colour);
         break;
      case 120:
         // Horizontal line fill (right only) to non-foreground
         { fill_result_t r; prim_fill_area(screen, x_pos, y_pos, colour, HL_RO_NF, &r);
           apply_fill_cursors(&r); }
         break;
      case 128:
         // Flood fill to non-background
         { fill_result_t r; prim_fill_area(screen, x_pos, y_pos, colour, AF_NONBG, &r);
           apply_fill_cursors(&r); }
         break;
      case 136:
         // Flood fill to foreground
         { fill_result_t r; prim_fill_area(screen, x_pos, y_pos, colour, AF_TOFGD, &r);
           apply_fill_cursors(&r); }
         break;
      case 144:
         // Draw a circle outline
         prim_draw_circle(screen, x_pos_last1, y_pos_last1, x_pos, y_pos, colour);
         break;
      case 152:
         // Fill a circle
         prim_fill_circle(screen, x_pos_last1, y_pos_last1, x_pos, y_pos, colour);
         break;
      case 160:
         // Plot a circular arc
         prim_draw_arc(screen, x_pos_last2, y_pos_last2, x_pos_last1, y_pos_last1, x_pos, y_pos, colour);
         break;
      case 168:
         // Plot a filled chord segment
         prim_fill_chord(screen, x_pos_last2, y_pos_last2, x_pos_last1, y_pos_last1, x_pos, y_pos, colour);
         break;
      case 176:
         // Plot a filled sector
         prim_fill_sector(screen, x_pos_last2, y_pos_last2, x_pos_last1, y_pos_last1, x_pos, y_pos, colour);
         break;
      case 184:
         // Move/Copy rectangle
         prim_move_copy_rectangle(screen, x_pos_last2, y_pos_last2, x_pos_last1, y_pos_last1, x_pos, y_pos, ((g_mode & 2) == 0));
         break;
      case 192:
         // Plot ellipse outline
         skew = (y_pos > y_pos_last2) ? x_pos - x_pos_last2 : x_pos_last2 - x_pos;
         prim_draw_ellipse(screen, x_pos_last2, y_pos_last2, abs(x_pos_last1 - x_pos_last2), abs(y_pos - y_pos_last2), skew, colour);
         break;
      case 200:
         // Plot solid ellipse
         skew = (y_pos > y_pos_last2) ? x_pos - x_pos_last2 : x_pos_last2 - x_pos;
         prim_fill_ellipse(screen, x_pos_last2, y_pos_last2, abs(x_pos_last1 - x_pos_last2), abs(y_pos - y_pos_last2), skew, colour);
         break;
      case 232:
         // Draw Sprite
         prim_draw_sprite(screen, current_sprite, x_pos, y_pos);
         break;
      default:
#ifdef DEBUG_VDU
         /* This dispatch runs in IRQ context (the VDU queue drains from
            IRQHandler_main), and printf blocks on the 115200-baud UART - so
            an unimplemented PLOT issued in a loop by the Beeb must not be
            allowed to print per call in release builds. */
         printf("Unsupported plot code: %d\n", g_mode);
#endif
         break;
      }
   }
}

static void vdu_26(const uint8_t *buf) {
   reset_areas();
}

static void vdu_6(const uint8_t *buf) {
   vdu_enabled = true;
}

static void vdu_21(const uint8_t *buf) {
   vdu_enabled = false;
}

// Deliberate extension: real BBC VDU 27 takes no parameters and does
// nothing; here VDU 27,c is an escape used to inject the edit-cursor keys
static void vdu_27(const uint8_t *buf) {
   uint8_t c = buf[1];
   switch (c) {
   case 136:
      edit_cursor_left();
      break;
   case 137:
      edit_cursor_right();
      break;
   case 138:
      edit_cursor_down();
      break;
   case 139:
      edit_cursor_up();
      break;
   default:
      vdu_default(&c);
   }
}

static void vdu_28(const uint8_t *buf) {
   // left, bottom, right, top
   t_clip_window_t window = {buf[1], buf[2], buf[3], buf[4]};
   set_text_area(&window);
#ifdef DEBUG_VDU
   printf("text area left:%d bottom:%d right:%d top:%d\n",
          window.left, window.bottom, window.right, window.top);
#endif
}

static void vdu_29(const uint8_t *buf) {
   g_x_origin = (int16_t)(buf[1] + (buf[2] << 8));
   g_y_origin = (int16_t)(buf[3] + (buf[4] << 8));
#ifdef DEBUG_VDU
   printf("graphics origin %d %d\n", g_x_origin, g_y_origin);
#endif
}


static void vdu_nop(const uint8_t *buf) {
}

static void vdu_default(const uint8_t *buf) {
   uint8_t c = buf[0];
   if (text_at_g_cursor) {
      // Draw the character at the graphics cursor (VDU 5 mode)
      int x = g_x_pos >> screen->xeigfactor;
      int y = g_y_pos >> screen->yeigfactor;
      // Only draw the foreground pixels
      prim_draw_character(screen, c, x, y, PC_FG);
      // Advance the drawing position
      graphics_cursor_right(NULL);
   } else {
      // Draw the character at the text cursor (VDU 4 mode)
      // - Pixel 0,0 is in the bottom left
      // - Character 0,0 is in the top left
      // - So the Y axis needs flipping
      // Draw the foreground and background pixels
      int tmp = disable_cursors();
      screen->write_character(screen, c, c_x_pos, c_y_pos, c_fg_col, c_bg_col);
      if (tmp) {
         enable_cursors();
      }
      // Advance the drawing position
      text_cursor_right(NULL);
   }
}

// ==========================================================================
// Public interface
// ==========================================================================

static void select_font(int n, int sh, int sv, int r) {
   const uint8_t cmd[] = {
      23, 19, 0, (uint8_t)n, (uint8_t)sh, (uint8_t)sv, 0xff, 0xff, (uint8_t)r, 0
   };
   fb_writen(cmd, sizeof cmd);
}

static void cursor(int n) {
   const uint8_t cmd[] = { 23, 1, (uint8_t)n, 0, 0, 0, 0, 0, 0, 0 };
   fb_writen(cmd, sizeof cmd);
}

void fb_show_splash_screen(void) {
   // Select the default screen mode
   { const uint8_t c[] = { 22, DEFAULT_SCREEN_MODE }; fb_writen(c, sizeof c); }
   // Turn of the cursor (as there are some bugs when changing fonts)
   cursor(0);
   select_font(12, 2, 2, 0); // font 12 ("Computer") is not in the current catalog, so this falls back to the BBC font
   fb_writes_literal("Pi1MHz VDU Driver\r\n\n");

#ifdef DEBUG
   { const uint8_t c[] = { 17, 3 }; fb_writen(c, sizeof c); }  // Red in MODE 21
   fb_writes_literal("      DEBUG Kernel\r\n");
#else
   { const uint8_t c[] = { 17, 12 }; fb_writen(c, sizeof c); } // Green in MODE 21
   fb_writes_literal("      NORMAL Kernel\r\n");
#endif
   { const uint8_t c[] = { 17, 63 }; fb_writen(c, sizeof c); } // White in MODE 21

   char screeninfo[2048];
   size_t infolen = helpers_screen_setup(screeninfo, sizeof(screeninfo));
   fb_writen((const uint8_t *)screeninfo, (unsigned int)infolen);
  // cursor(1);
}

static void fb_initialize(void) {

   // The VDU operation table is fully initialised at compile time.

   // Fonts
   initialize_font_by_number(DEFAULT_FONT, &font_normal);
   initialize_font_by_name("SAA5050", &font_teletext);

   // Select the default screen mode *synchronously*: this sets the global
   // 'screen' pointer, and it must be valid before the timer IRQ is enabled
   // below - IRQHandler_main runs fb_process_flash() (which dereferences
   // 'screen') before it drains the VDU queue.
   { const uint8_t c[] = { 22, DEFAULT_SCREEN_MODE }; vdu_22(c); }

   // Enable the timer interrupts (flashing colours, cursor, etc)
   RPI_ArmTimerInit();
   RPI_GetIrqController()->Enable_Basic_IRQs = RPI_BASIC_ARM_TIMER_IRQ;

   screen_set_vsync(true);
}

void fb_custom_mode(int x_pixels, int y_pixels, unsigned int n_colours) {
   screen_mode_t *new_screen;
#if 0 /* Unreachable (review 2026-10-06 V10): the only caller takes the colour
         count from one byte of VDU 23,22, so it is at most 256. */
   if (n_colours > 0x10000) {
      new_screen = get_screen_mode(CUSTOM_32BPP_SCREEN_MODE);
   } else if (n_colours > 0x100) {
      new_screen = get_screen_mode(CUSTOM_16BPP_SCREEN_MODE);
   } else
#endif
   {
      new_screen = get_screen_mode(CUSTOM_8BPP_SCREEN_MODE);
   }
   new_screen->width = x_pixels;
   new_screen->height = y_pixels;
   // Calculate xeigfactor so minimum X dimension in OS Units is 1280
   // and the minimum xeigfactor is 1
   new_screen->xeigfactor = 0;
   do {
      new_screen->xeigfactor++;
      x_pixels <<= 1;
   } while (x_pixels < 1280);
   // Calculate yeigfactor so minimum Y dimension in OS Units is 1024
   // and the minimum yeigfactor is 1
   new_screen->yeigfactor = 0;
   do {
      new_screen->yeigfactor++;
      y_pixels <<= 1;
   } while (y_pixels < 1024);
   new_screen->ncolour = n_colours - 1;
   /* get_screen_mode() works out white and the flash filter from ncolour,
      and the call above saw the previous custom mode's (or none, the first
      time): derive them again from this one. */
   new_screen = get_screen_mode(new_screen->mode_num);
   new_screen->par = ((float) (1 << new_screen->xeigfactor)) / ((float) (1 << new_screen->yeigfactor));
   change_mode(new_screen);
}

void fb_process_flash(void)
{
   static uint8_t cursor_count = 0;

   // Note the vsync interrupt
   vsync_flag = 1;
   // Handle the flashing cursor (toggles every 160ms / 320ms)
   cursor_count++;
   if (cursor_count >= (e_enabled ? 8 : 16)) {
      cursor_interrupt();
      cursor_count = 0;
   }

   // Handle the flashing colours
   // - non-teletext mode, 500ms on, 500ms off
   // - teletext mode, 320ms on 960ms off
   // -
   if (screen->flash) {
      static uint8_t flash_count = 0;
      static uint8_t flash_state = 0;
      if (flash_mark_time == 0 || flash_space_time == 0) {
         // An on/off time of zero is infinite and flashing stops
         uint8_t tmp = (flash_mark_time == 0) ? 1 : 0;
         if (tmp != flash_state) {
            flash_state = tmp;
            screen->flash(screen, tmp);
            flash_count = 0;
         }
      } else {
         flash_count++;
         if (flash_count >= (flash_state ? flash_mark_time : flash_space_time)) {
            flash_state = !flash_state;
            screen->flash(screen, flash_state);
            flash_count = 0;
         }
      }
   }
}

void fb_process_vdu_queue(void) {
   if (RPI_GetIrqController()->IRQ_basic_pending & RPI_BASIC_ARM_TIMER_IRQ) {

      // Clear the ARM Timer interrupt
      RPI_GetArmTimer()->IRQClear = 0;

      // The mouse pointer is a software sprite in this framebuffer with its
      // background saved underneath: it must not be on screen while a command
      // prints, scrolls or clears under it. Lift it for the drain and re-plot
      // it after, at the latest position; a pass with nothing to draw and no
      // move touches nothing.
      const bool drawing = (vdu_rp != vdu_wp) || mouse_redirect_pointer_moved();
      if (drawing)
         mouse_redirect_pointer_hide();

      // Service the VDU queue one whole command at a time. The mirrored tail
      // (see vdu_queue) makes &vdu_queue[vdu_rp] contiguous for the whole
      // command, so the handler is given a direct pointer - no copy.
      while (vdu_rp != vdu_wp) {
         unsigned int rp = vdu_rp;
         const vdu_operation_t *vdu_op = vdu_operation_table + vdu_queue[rp];
         unsigned int needed = (unsigned int)vdu_op->len + 1u;
         // Stop if the whole command (command byte + parameters) has not
         // arrived yet; it is picked up on a later call.
         if (((vdu_wp - rp) & (VDU_QSIZE - 1)) < needed)
            break;
         // While VDU 21 has the drivers disabled, commands are consumed but
         // not executed. VDU 6 re-enables; VDU 22 (mode) does too so that a
         // Beeb BREAK (whose driver re-sends the mode) always recovers the
         // display - the disable state lives here, not in the Beeb's OS.
         // Helper 2's reports are not VDU output: an OSBYTE 113 or a
         // *SRREAD under VDU 21 still changes the Beeb's screens.
         const bool report = vdu_queue[rp] == 23 && vdu_queue[rp + 1] == 0
                          && (vdu_queue[rp + 2] == SHADOW_REPORT_START
                              || vdu_queue[rp + 2] == SHADOW_REPORT_NEXT);
         const bool execute = vdu_enabled || vdu_queue[rp] == 6 || vdu_queue[rp] == 22 || report;
         if (vdu_log != NULL) {
            vdu_log_t *e = &vdu_log[vdu_log_count % VDU_LOG_ENTRIES];
            e->ms = RPI_GetSystemTime() / 1000u;
            e->len = (uint8_t)((needed > sizeof e->b) ? sizeof e->b : needed);
            e->executed = execute ? 1u : 0u;
            memcpy(e->b, &vdu_queue[rp], e->len);
            vdu_log_count++;
         }
         if (execute)
            vdu_op->handler(&vdu_queue[rp]);
         vdu_rp = (rp + needed) & (VDU_QSIZE - 1);
      }

      if (drawing)
         mouse_redirect_pointer_show();
   }
}

// Append a block of bytes to the VDU queue. Interrupts are disabled per
// VDU_BUF_LEN-byte chunk: that keeps any single VDU command (<= 10 bytes,
// always passed as one block) atomic against a FIQ Beeb byte, while a long
// run of text only holds interrupts off for a bounded window at a time.
// Writes near the start of the ring are mirrored into the over-allocated
// tail so the consumer can read wrapped commands contiguously.
// If the queue is full a chunk is dropped whole, never partially: a VDU
// command is always a single chunk, so a command is dropped all-or-nothing
// and the consumer never sees a half-written command.
static void vdu_enqueue(const uint8_t *buf, unsigned int len) {
   unsigned int i = 0;
   while (i < len) {
      unsigned int chunk = len - i;
      if (chunk > VDU_BUF_LEN) chunk = VDU_BUF_LEN;
      unsigned int irq = _disable_interrupts_cspr();
      unsigned int wp = vdu_wp;
      // Free space: capacity is VDU_QSIZE-1 (one slot separates full from
      // empty). vdu_rp is stable here - the consumer IRQ is masked.
      unsigned int space = (vdu_rp - wp - 1u) & (VDU_QSIZE - 1);
      // Don't take space promised to a partially received Beeb command
      if (space < chunk + vdu_fiq_cmd_remaining) {
         _set_interrupts(irq);
         break;                          // queue full - drop the rest
      }
      for (unsigned int j = 0; j < chunk; j++) {
         uint8_t b = buf[i + j];
         vdu_queue[wp] = b;
         if (wp < VDU_BUF_LEN)
            vdu_queue[wp + VDU_QSIZE] = b;  // keep the mirrored tail in sync
         wp = (wp + 1) & (VDU_QSIZE - 1);
      }
      vdu_wp = wp;
      _set_interrupts(irq);
      i += chunk;
   }
}

void fb_writec(char c) {
   uint8_t b = (uint8_t)c;
   vdu_enqueue(&b, 1);
}

// Append one complete multi-byte VDU command as a single unit so a FIQ Beeb
// byte cannot be interleaved into the middle of it.
static void fb_writen(const uint8_t *buf, unsigned int len) {
   vdu_enqueue(buf, len);
}

void fb_writes(const char *string) {
   vdu_enqueue((const uint8_t *)string, (unsigned int)strlen(string));
}

int fb_get_cursor_x(void) {
   if (e_enabled) {
      return e_x_pos - t_window.left;
   } else {
      return c_x_pos - t_window.left;
   }
}

int fb_get_cursor_y(void) {
   if (e_enabled) {
      return e_y_pos - t_window.top;
   } else {
      return c_y_pos - t_window.top;
   }
}
// cppcheck-suppress unusedFunction
int fb_get_cursor_char(void) {
   if (e_enabled) {
      return read_character(e_x_pos, e_y_pos);
   } else {
      return read_character(c_x_pos, c_y_pos);
   }
}
// cppcheck-suppress unusedFunction
void fb_wait_for_vsync(void) {
   // Clear the VSYNC flag
   vsync_flag = 0;

   // Wait for the VSYNC flag to be set by the IRQ handler
   while (!vsync_flag);
}

screen_mode_t *fb_get_current_screen_mode(void) {
   return screen;
}

int32_t fb_read_vdu_variable(vdu_variable_t v) {
   if (v < 0x80) {
      return fb_read_mode_variable( (mode_variable_t) v, screen);
   }

   font_t *font = screen->font;
   // (ic) means internal coordinates: the origin is always the bottom left of the screen.
   // One unit is one pixel wide and one pixel high.
   //
   // (ec) means external coordinates: a pixel is (1 « XEigFactor) units wide and (1 « YEigFactor) units high,
   // where XEigFactor and YEigFactor are VDU variables.

   // g_window is in (ex) but with the origin applied (so it's neither ic or ec)

   switch (v) {
   case V_GWLCOL:
      // Graphics Window – Lefthand Column (ic)
      return g_window.left >> screen->xeigfactor;
   case V_GWBROW:
      // Graphics Window – Bottom Row  (ic)
      return g_window.bottom >> screen->yeigfactor;
   case V_GWRCOL:
      // Graphics Window – Righthand Column  (ic)
      return g_window.right >> screen->xeigfactor;
   case V_GWTROW:
      // Graphics Window – Top Row (ic)
      return g_window.top >> screen->yeigfactor;
   case V_TWLCOL:
      // Text Window – Lefthand Column
      return t_window.left;
   case V_TWBROW:
      // Text Window – Bottom Row
      return t_window.bottom;
   case V_TWRCOL:
      // Text Window – Righthand Column
      return t_window.right;
   case V_TWTROW:
      // Text Window – Top Row
      return t_window.top;
   case V_ORGX:
      // X coord of graphics Origin  (ec)
      return g_x_origin;
   case V_ORGY:
      // Y coord of graphics Origin  (ec)
      return g_y_origin;
   case V_GCSX:
      // Graphics Cursor X coord (ec)
      return g_x_pos - g_x_origin;
   case V_GCSY:
      // Graphics Cursor Y coord (ec)
      return g_y_pos - g_y_origin;
   case V_OLDERCSX:
      // Oldest gr. Cursor X coord (ic)
      return g_x_pos_last2 >> screen->xeigfactor;
   case V_OLDERCSY:
      // Oldest gr. Cursor Y coord (ic)
      return g_y_pos_last2 >> screen->yeigfactor;
   case V_OLDCSX:
      // Previous gr. Cursor X coord (ic)
      return g_x_pos_last1 >> screen->xeigfactor;
   case V_OLDCSY:
      // Previous gr. Cursor Y coord (ic)
      return g_y_pos_last1 >> screen->yeigfactor;
   case V_GCSIX:
      // Graphics Cursor X coord (ic)
      return g_x_pos >> screen->xeigfactor;
   case V_GCSIY:
      // Graphics Cursor Y coord (ic)
      return g_y_pos >> screen->yeigfactor;
   case V_NEWPTX:
      // New point X coord (ic) - TODO: no idea what this is
      return 0;
   case V_NEWPTY:
      // New point Y coord (ic) - TODO: no idea what this is
      return 0;
   case V_SCREENSTART:
      // As used by VDU drivers
      return (int)(fb_get_address());
   case V_DISPLAYSTART:
      // As used by display hardware
      return (int)(fb_get_display_address());
   case V_TOTALSCREENSIZE:
      return screen->height * screen->pitch;
   case V_GPLFMD:
      // GCOL action for foreground col
      return prim_get_fg_plotmode();
   case V_GPLBMD:
      // GCOL action for background col
      return prim_get_bg_plotmode();
   case V_GFCOL:
      // Graphics foreground col
      return g_fg_gcol;
   case V_GBCOL:
      // Graphics background col
      return g_bg_gcol;
   case V_TFORECOL:
      // Text foreground col
      return c_fg_gcol;
   case V_TBACKCOL:
      // Text background col
      return c_bg_gcol;
   case V_GFTINT:
      // Graphics foreground tint
      return g_fg_tint;
   case V_GBTINT:
      // Graphics background tint
      return g_bg_tint;
   case V_TFTINT:
      // Text foreground tint
      return c_fg_tint;
   case V_TBTINT:
      // Text background tint
      return c_bg_tint;
   case V_MAXMODE:
      // Highest built-in numbered mode known to kernel - TODO
      return 95;
   case V_GCHARSIZEX:
      // X size of VDU5 chars (pixels)
      return font->get_overall_w(font);
   case V_GCHARSIZEY:
      // Y size of VDU5 chars (pixels)
      return font->get_overall_h(font);
   case V_GCHARSPACEX:
      // X spacing of VDU5 chars (pixels)
      return 0;
   case V_GCHARSPACEY:
      // Y spacing of VDU5 chars (pixels)
      return 0;
   case V_HLINEADDR:
      // Address of horizontal line-draw routine - NOT IMPLEMENTED
      return 0;
   case V_TCHARSIZEX:
      // X size of VDU4 chars (pixels)
      return font->get_overall_w(font);
   case V_TCHARSIZEY:
      // Y size of VDU4 chars (pixels)
      return font->get_overall_h(font);
   case V_TCHARSPACEX:
      // X spacing of VDU4 chars (pixels)
      return 0;
   case V_TCHARSPACEY:
      // Y spacing of VDU4 chars (pixels)
      return 0;
   case V_GCOLORAEORADDR:
      // Addr of colour blocks for current GCOLs - NOT IMPLEMENTED
      return 0;
   case V_VIDCCLOCKSPEED:
      // VIDC clock speed in kHz3 - NOT IMPLEMENTED
      return 0;
   case V_LEFT:
      // border size
      return 0;
   case V_BOTTOM:
      // border size
      return 0;
   case V_RIGHT:
      // border size
      return 0;
   case V_TOP:
      // border size
      return 0;
   case V_CURRENT:
      // GraphicsV driver number - NOT IMPLEMENTED
      return 0;
   case V_WINDOWWIDTH:
      //  Width of text window in chars
      return text_width;
   case V_WINDOWHEIGHT:
      //  Height of text window in chars
      return text_height;
   }
   return 0;
}

static uint8_t read_legacy_vdu_variable_helper(vdu_variable_t v, uint8_t offset) {
   int value = fb_read_vdu_variable(v);
   if (offset & 1) {
      return (uint8_t)((value >> 8) & 0xff);
   } else {
      return (uint8_t)(value & 0xff);
   }
}
// cppcheck-suppress unusedFunction
uint8_t fb_read_legacy_vdu_variable(uint8_t v) {
   // VDU Variables are unfortunately platform specific, so try to do some mapping
   //
   // Where these correspond to RISCOS VDU variables, we use them directly.
   switch(v) {
      // &00/1 Current graphics window left column in pixels
      // &02/3 Current graphics window bottom row in pixels
      // &04/5 Current graphics window right column in pixels
      // &06/7 Current graphics window top row in pixels
   case 0x00:
   case 0x01:
      return read_legacy_vdu_variable_helper(V_GWLCOL, v);
   case 0x02:
   case 0x03:
      return read_legacy_vdu_variable_helper(V_GWBROW, v);
   case 0x04:
   case 0x05:
      return read_legacy_vdu_variable_helper(V_GWRCOL, v);
   case 0x06:
   case 0x07:
      return read_legacy_vdu_variable_helper(V_GWTROW, v);
      // &08   Current text window left hand column
      // &09   Current text window bottom row
      // &0A   Current text window right hand column
      // &0B   Current text window top column
   case 0x08:
      return read_legacy_vdu_variable_helper(V_TWLCOL, 0);
   case 0x09:
      return read_legacy_vdu_variable_helper(V_TWBROW, 0);
   case 0x0A:
      return read_legacy_vdu_variable_helper(V_TWRCOL, 0);
   case 0x0B:
      return read_legacy_vdu_variable_helper(V_TWTROW, 0);
      // &0C/D Current graphics X origin in external coordinates
      // &0E/F Current graphics Y origin in external coordinates
   case 0x0C:
   case 0x0D:
      return read_legacy_vdu_variable_helper(V_ORGX, v);
   case 0x0E:
   case 0x0F:
      return read_legacy_vdu_variable_helper(V_ORGY, v);
      // &10/1 Current graphics X position in external coordinates
      // &12/3 Current graphics Y position in external coordinates
   case 0x10:
   case 0x11:
      return read_legacy_vdu_variable_helper(V_GCSX, v);
   case 0x12:
   case 0x13:
      return read_legacy_vdu_variable_helper(V_GCSY, v);
      // &14/5 Old graphics X position in internal coordinates
      // &16/7 Old graphics Y position in internal coordinates
   case 0x14:
   case 0x15:
      return read_legacy_vdu_variable_helper(V_OLDCSX, v);
   case 0x16:
   case 0x17:
      return read_legacy_vdu_variable_helper(V_OLDCSY, v);
      // &18 Current absolute text X position (=POS+vduvar &08)
      // &19 Current absolute text Y position (=VPOS+vduvar &0B)
   case 0x18:
      return (uint8_t)((fb_get_cursor_x() + fb_read_vdu_variable(V_TWLCOL)) & 0xff);
   case 0x19:
      return (uint8_t)((fb_get_cursor_y() + fb_read_vdu_variable(V_TWTROW)) & 0xff);
      // &24/5 Current graphics X position in internal coordinates
      // &26/7 Current graphics Y position in internal coordinates
   case 0x24:
   case 0x25:
      return read_legacy_vdu_variable_helper(V_GCSIX, v);
   case 0x26:
   case 0x27:
      return read_legacy_vdu_variable_helper(V_GCSIY, v);
      // &4F Bytes per character for current mode
   case 0x4f:
      if (screen->mode_flags & F_TELETEXT) {
         return 1;
      } else {
         // Note: the values returned are the same as on the Beeb
         // and don't actually reflect the real frame buffer bit depths
         // in some cases. Also assumes an 8x8 font.
         switch (screen->ncolour) {
         case 0x01:
            return (uint8_t)8;   // actually 64
         case 0x03:
            return (uint8_t)16;  // actually 64
         case 0x0f:
            return (uint8_t)32;  // actually 64
         case 0xff:
            return (uint8_t)64;
         case 0xffff:
            return (uint8_t)128;
         case 0xffffff:
            return (uint8_t)0;   // actually 256
         default:
            return (uint8_t)0;   // should never hit this case
         }
      }
      // &55 Current screen mode read by OSBYTE &87
   case 0x55:
      return (uint8_t)(screen->mode_num & 0xff);
      // &60 Number logical colours -1
   case 0x60:
      return (uint8_t)(screen->ncolour & 0xff);
      // &61 Pixels per byte -1 (zero if text only mode)
   case 0x61:
      if (screen->mode_flags & (F_TELETEXT | F_BBC_GAP)) {
         return (uint8_t)0;
      } else {
         switch (screen->ncolour) {
         case 0x01:
            return (uint8_t)7;
         case 0x03:
            return (uint8_t)3;
         case 0x0f:
            return (uint8_t)1;
         default:
            return (uint8_t)0;
         }
      }
   }
   return (uint8_t) 0x00;
}
// cppcheck-suppress unusedFunction
void fb_set_flash_mark_time(uint8_t time) {
   flash_mark_time = time;
}
// cppcheck-suppress unusedFunction
void fb_set_flash_space_time(uint8_t time) {
   flash_space_time = time;
}
// cppcheck-suppress unusedFunction
uint8_t fb_get_flash_mark_time(void) {
   return flash_mark_time;
}
// cppcheck-suppress unusedFunction
uint8_t fb_get_flash_space_time(void) {
   return flash_space_time;
}
// cppcheck-suppress unusedFunction
int fb_point(int16_t x, int16_t y, pixel_t *colour) {
   // convert to absolute external coordinates
   x = (int16_t)(x + g_x_origin);
   y = (int16_t)(y + g_y_origin);
   if (x < g_window.left || x > g_window.right || y < g_window.bottom || y > g_window.top) {
      // -1 indicates pixel off screen
      return -1;
   } else {
      // convert to absolute pixel coordinates
      x = (int16_t)(x >> screen->xeigfactor);
      y = (int16_t)(y >> screen->yeigfactor);
      // read the pixel
      *colour = prim_get_pixel(screen, x, y);
      // 0 indicates pixel on screen
      return 0;
   }
}

// Set the foreground graphics colour directly, bypassing the colour/tint VDU variables
// cppcheck-suppress unusedFunction
void fb_set_g_fg_col(uint8_t action, pixel_t colour) {
   prim_set_fg_plotmode(screen, action);
   prim_set_fg_col(screen, colour);
}

// Set the background graphics colour directly, bypassing the colour/tint VDU variables
// cppcheck-suppress unusedFunction
void fb_set_g_bg_col(uint8_t action, pixel_t colour) {
   prim_set_bg_plotmode(screen, action);
   prim_set_bg_col(screen, colour);
}

// Set the foreground text colour directly, bypassing the colour/tint VDU variables
// cppcheck-suppress unusedFunction
void fb_set_c_fg_col(pixel_t colour) {
   c_fg_col = colour;
}

// Set the background text colour directly, bypassing the colour/tint VDU variables
// cppcheck-suppress unusedFunction
void fb_set_c_bg_col(pixel_t colour) {
   c_bg_col = colour;
}

// Extracts the VDU gcol number (0..255) from the 8-bit colour number
// It is an error to use this function in high colour modes
// cppcheck-suppress unusedFunction
uint8_t fb_get_gcol_from_colnum(uint8_t colnum) {
   if (screen->ncolour < 255) {
      return (uint8_t)(colnum & screen->ncolour);
   } else if (screen->ncolour == 255) {
      //                                     7  6  5  4  3  2  1  0
      // The  8-bit colour number format is B3 G3 G2 R3 B2 R2 T1 T0
      // The      VDU gcol number format is B3 B2 G3 G2 R3 R2 T1 T0
      return (uint8_t)((colnum & 0x87) | ((colnum & 0x70) >> 1) | ((colnum & 0x08) << 3));
   } else {
#ifdef DEBUG_VDU
      /* Any plausible caller is IRQ-context rendering code; keep the
         complaint out of release builds. */
      printf("Illegal use of get_gcol_from_colnum()\n");
#endif
      return 0;
   }
}

static unsigned int drop_remaining;  // bytes of a dropped command to swallow

static void vdu_fiq_put(uint8_t data)
{
   // FIQ context: append one VDU byte. Writes near the ring start are
   // mirrored into the over-allocated tail (see vdu_queue).
   if (drop_remaining != 0) {
      // The queue was full at this command's first byte: swallow the rest
      // of the command whole so the consumer never sees a partial command
      drop_remaining--;
      return;
   }

   unsigned int wp = vdu_wp;
   if (vdu_fiq_cmd_remaining == 0) {
      // First byte of a command: accept it only if the whole command fits
      unsigned int needed = (unsigned int)vdu_operation_table[data].len + 1u;
      unsigned int space = (vdu_rp - wp - 1u) & (VDU_QSIZE - 1);
      if (space < needed) {
         drop_remaining = needed - 1u;
         vdu_fiq_drops++;                 /* the /vdulog header reports these */
         return;
      }
      vdu_fiq_cmd_remaining = needed - 1u;
   } else {
      // Parameter byte: space was reserved when the command byte was accepted
      vdu_fiq_cmd_remaining--;
   }
   vdu_queue[wp] = data;
   if (wp < VDU_BUF_LEN)
      vdu_queue[wp + VDU_QSIZE] = data;  // keep the mirrored tail in sync
   vdu_wp = (wp + 1) & (VDU_QSIZE - 1);
}

/* The copy cursor stub (fb_edit_cursor_init) reports the MOS's copy cursor
   on keyboard-buffer REMVs while it is armed.  A change goes into the VDU
   queue as VDU 23,0,EDIT_CURSOR_REG,on,x,y,0,0,0,0 - in order with the Beeb's
   own VDU bytes, so it is drawn after whatever was printed before it.  6845
   register 255 (31) does not exist, so no real program sends that.  A report
   that lands inside a Beeb command waits until the command is whole. */
static uint8_t edit_x, edit_y;               /* latched from the stub's first two writes */
static uint8_t edit_sent_on, edit_sent_x, edit_sent_y;
static bool edit_pending;
static uint8_t edit_base;                    /* the stubs' FRED offset */
static bool edit_stub;                       /* the stubs are there (Editcursor_addr not off) */
static bool edit_live_remv, edit_live_insv;  /* the stubs have run since the Beeb's last reset */
static bool edit_armed;                      /* the REMV stub's first byte is EDIT_OP_CMP */
static uint32_t edit_armed_at;               /* the last key (us) */

static void edit_cursor_emit(void)
{
   if (vdu_fiq_cmd_remaining != 0 || drop_remaining != 0) {
      edit_pending = true;
      return;
   }
   edit_pending = false;
   const uint8_t msg[10] = { 23, 0, EDIT_CURSOR_REG, edit_sent_on, edit_sent_x, edit_sent_y, 0, 0, 0, 0 };
   for (unsigned int i = 0; i < sizeof msg; i++)
      vdu_fiq_put(msg[i]);
}

static void edit_cursor_live(bool *live, uint8_t offset)
{
   if (!*live) {
      *live = true;
      Pi1MHz_MemoryWrite_FIQ((uint32_t)edit_base + offset, 1u);
   }
}

static void fb_edit_cursor_x(unsigned int gpio) { edit_x = (uint8_t)GET_DATA(gpio); }
static void fb_edit_cursor_y(unsigned int gpio) { edit_y = (uint8_t)GET_DATA(gpio); }

static void fb_edit_cursor_status(unsigned int gpio)
{
   /* &D0 bit 6: the MOS has split the write and copy cursors */
   const uint8_t on = (GET_DATA(gpio) & 0x40u) ? 1u : 0u;
   edit_cursor_live(&edit_live_remv, EDIT_LIVE_REMV);
   if (on != edit_sent_on || (on && (edit_x != edit_sent_x || edit_y != edit_sent_y))) {
      edit_sent_on = on;
      edit_sent_x = edit_x;
      edit_sent_y = edit_y;
      edit_cursor_emit();
   }
   /* The MOS has long since acted on the last key: back to the JMP.  A copy
      cursor still on is sent again at the next report - the screen may drop
      it meanwhile (VDU 13) without the stub watching. */
   if (RPI_GetSystemTime() - edit_armed_at > EDIT_ARM_US) {
      edit_armed = false;
      if (edit_sent_on)
         edit_sent_on = 0xFFu;
      Pi1MHz_MemoryWrite_FIQ((uint32_t)edit_base + EDIT_REMV_OFF, EDIT_OP_JMP);
   }
}

/* A key into the keyboard buffer: the REMV stub reports until EDIT_ARM_US
   after the last one.  FIQ context. */
void fb_edit_cursor_arm(void)
{
   if (!edit_stub)
      return;
   edit_armed_at = RPI_GetSystemTime();
   if (!edit_armed) {
      edit_armed = true;
      Pi1MHz_MemoryWrite_FIQ((uint32_t)edit_base + EDIT_REMV_OFF, EDIT_OP_CMP);
   }
}

/* TelnetD's REMV handler tells the Pi each key a program takes (the serial
   redirector arms the REMV stub from it), and re-hooks the serial stub on
   every keyboard REMV - quickly only while INSV is the serial stub itself
   (~57 us a REMV otherwise, MEASURED).  So while it does, helper 2 leaves
   INSV alone: the INSV stub's live byte reads as set.  A reset clears it
   (fb_edit_cursor_init); TelnetD says again.  FIQ context. */
void fb_edit_cursor_keys_told(bool told)
{
   if (edit_stub)
      Pi1MHz_MemoryWrite_FIQ((uint32_t)edit_base + EDIT_LIVE_INSV, (told || edit_live_insv) ? 1u : 0u);
}

/* The INSV stub: a key through INSV into the keyboard buffer */
static void fb_edit_cursor_key(unsigned int gpio)
{
   (void)gpio;
   edit_cursor_live(&edit_live_insv, EDIT_LIVE_INSV);
   fb_edit_cursor_arm();
}

/* The helper hooks both stubs alike, writing the old vector after the first
   opcode; the INSV stub's goes on to its JMP */
static void fb_edit_cursor_insv_lo(unsigned int gpio)
{
   Pi1MHz_MemoryWrite_FIQ((uint32_t)edit_base + EDIT_INSV_JMP + 1u, (uint8_t)GET_DATA(gpio));
}

static void fb_edit_cursor_insv_hi(unsigned int gpio)
{
   Pi1MHz_MemoryWrite_FIQ((uint32_t)edit_base + EDIT_INSV_JMP + 2u, (uint8_t)GET_DATA(gpio));
}

static void fb_emulator_vdu(unsigned int gpio)
{
   // FIQ context: one Beeb VDU byte
   vdu_fiq_put((uint8_t)GET_DATA(gpio));
   if (edit_pending && vdu_fiq_cmd_remaining == 0 && drop_remaining == 0)
      edit_cursor_emit();
}

/* One entry as text: a printable character on its own, else a new
   "<ms> " line with the bytes in hex, "!" = consumed while VDU 21 had the
   drivers disabled.  out NULL measures it. */
static size_t vdu_log_entry_text(const vdu_log_t *e, char *out, size_t max)
{
   char tmp[64];
   size_t o;
   if (e->len == 1u && e->b[0] >= 0x20u && e->b[0] < 0x7Fu && e->executed) {
      tmp[0] = (char)e->b[0];
      o = 1u;
   } else {
      o = (size_t)snprintf(tmp, sizeof tmp, "\n%lu %s", (unsigned long)e->ms, e->executed ? "" : "!");
      for (unsigned i = 0; i < e->len && i < sizeof e->b; i++)
         o += (size_t)snprintf(tmp + o, sizeof tmp - o, "%02X ", e->b[i]);
   }
   if (out != NULL && o < max)
      memcpy(out, tmp, o);
   return o;
}

/* Oldest first, newest last.  A full ring is more text than `max` holds, so
   the oldest entries are the ones left out: the newest are what a look at
   the log is for.  Returns bytes written. */
size_t fb_vdu_log_text(char *out, size_t max)
{
   size_t o = 0u;
   if (vdu_log == NULL)
      return (size_t)snprintf(out, max, "VDU logging is off - set vdu_log=1 in Pi1MHz.cfg and reboot.\n");
   uint32_t n = (vdu_log_count < VDU_LOG_ENTRIES) ? vdu_log_count : VDU_LOG_ENTRIES;
   uint32_t first = (vdu_log_count < VDU_LOG_ENTRIES) ? 0u : vdu_log_count % VDU_LOG_ENTRIES;
   /* the newest entries that fit, beside the header and the final newline */
   const size_t budget = (max > 128u) ? max - 128u : 0u;
   size_t need = 0u;
   uint32_t skip = n;
   while (skip > 0u) {
      size_t len = vdu_log_entry_text(&vdu_log[(first + skip - 1u) % VDU_LOG_ENTRIES], NULL, 0u);
      if (need + len > budget)
         break;
      need += len;
      skip--;
   }
   o += (size_t)snprintf(out, max, "fiq_drops %lu  commands %lu  shown %lu  (newest last)\n",
                         (unsigned long)vdu_fiq_drops, (unsigned long)vdu_log_count,
                         (unsigned long)(n - skip));
   for (uint32_t k = skip; k < n; k++)
      o += vdu_log_entry_text(&vdu_log[(first + k) % VDU_LOG_ENTRIES], out + o, max - o);
   if (o < max - 1u)
      out[o++] = '\n';
   out[o] = '\0';
   return o;
}

/* BREAK forensics: the first VDU byte the Beeb writes after a reset is
   stamped by this one-shot, which then puts the real handler back in the
   callback table.  The hot path pays nothing: after one byte the table no
   longer points here.  (The drain cannot tell the Beeb's bytes from the Pi's
   own splash, which is why the stamp lives on the bus side.) */
static uint8_t fb_bus_address;
static void fb_emulator_vdu_first(unsigned int gpio)
{
   Pi1MHz_break.vdu_us = RPI_GetSystemTime();
   Pi1MHz_break.vdu_pending = 0u;
   Pi1MHz_Register_Memory(WRITE_FRED, fb_bus_address, fb_emulator_vdu);
   fb_emulator_vdu(gpio);
}

void fb_emulator_init(uint8_t instance, uint8_t address)
{
  fb_bus_address = address;

  fb_initialize();
  if (vdu_log == NULL && config_get_bool("vdu_log"))
     vdu_log = malloc(sizeof *vdu_log * VDU_LOG_ENTRIES);   /* NULL stays off */

  Pi1MHz_Register_Memory(WRITE_FRED, address, fb_emulator_vdu_first);   /* one-shot stamp, then fb_emulator_vdu */
 // Create 6 bytes of RAM for vector code
  Pi1MHz_MemoryWrite((uint32_t)(address+0), 0x8D); // STA abs
  Pi1MHz_MemoryWrite((uint32_t)(address+1), address);
  Pi1MHz_MemoryWrite((uint32_t)(address+2), 0XFC);
  Pi1MHz_MemoryWrite((uint32_t)(address+3), 0x4c); // JMP

  Pi1MHz_Register_Memory(WRITE_FRED, (address + 4u), Pi1MHz_EmulatedMemoryByte);
  Pi1MHz_Register_Memory(WRITE_FRED, (address + 5u), Pi1MHz_EmulatedMemoryByte);

 // Pi1MHz_Register_Poll(fb_emulator_poll, "fb");
}

/* The copy cursor stubs, hooked into REMV and INSV by the screen redirector
   (helper 2) at the same time as WRCHV.  The MOS moves the copy cursor
   itself, never through WRCHV, but takes each key out of the keyboard buffer
   through REMV and keeps calling it while it waits for the next (~10k calls
   a second at a prompt).  So the REMV stub hands the Pi the text cursor
   (&0318/&0319) and the VDU status byte on calls with X=0, and the Pi works
   out whether it changed.  While the cursors are split (&D0 bit 6) the MOS
   moves the text cursor as the copy cursor and keeps the write cursor in
   &0364/&0365, swapping the two only while it prints (MOS 1.20 &C56A,
   3.20/3.50 &E2AC).  Other buffers (sound, printer, RS423) are emptied from
   interrupts, which can land inside that swap - X=0 never does.

   Each report costs the Beeb ~27 1MHz-bus accesses, so the REMV stub reports
   only just after a key: its first byte is JMP old REMV (3 accesses) until
   the INSV stub sees a key go into the keyboard buffer (the keyboard
   interrupt, OSBYTE 138/153), then CMP, which falls into the report.  CMP
   reads the old handler's first byte, which is code, never a port, and
   leaves V alone: REMV takes it as examine/remove.
   TelnetD's keys skip the INSV vector (the serial stub calls the INSV it
   saved), so the serial redirector arms it itself (fb_edit_cursor_arm).
   EDIT_ARM_US after the last key the next report puts the JMP back.  The
   opcode is one byte, so the Beeb sees one or the other whole.  ESCAPE goes
   round INSV (the MOS raises the escape condition instead), but BASIC then
   starts a new line (VDU 13), which drops the copy cursor anyway.

   The INSV stub runs on every insert into every buffer (printer, sound,
   RS423), so it tests X first and goes straight on for the others: 8 bus
   accesses.  The helper hooks both stubs alike, writing the old vector at
   +1/+2; for the INSV stub those are CPX's operand and BNE's offset, whose
   writes the Pi moves to its JMP.  The ports are the stubs' own code bytes
   (TXA, BNE, its offset; CPX and its operand, BNE's offset): a write there is
   a callback, the code stays.  The helper looks for the TXA before hooking
   in.  This runs again on every Beeb reset, and a Master's BREAK
   can leave REMV in the chain through the stub (a ROM that claims REMV at
   reset then goes on to it).  The helper must not hook a stub in a second
   time - its saved vector would lead back to itself - so a byte after the
   stubs says whether each has run since the reset: the REMV stub reports at
   once after a reset (it starts armed), and the keys typed to run the helper
   go through INSV. */
void fb_edit_cursor_init(uint8_t instance, uint8_t address)
{
  (void)instance;
  edit_base = address;
  edit_stub = true;
  edit_live_remv = false;
  edit_live_insv = false;
  edit_pending = false;
  edit_sent_on = 0xFFu;
  edit_armed = true;
  edit_armed_at = RPI_GetSystemTime();
  Pi1MHz_MemoryWrite((uint32_t)(address + EDIT_LIVE_INSV), 0u);
  Pi1MHz_MemoryWrite((uint32_t)(address + EDIT_LIVE_REMV), 0u);
  static const uint8_t stub[] = {
     /* REMV */
     EDIT_OP_CMP,                            // +00 JMP/CMP old REMV
     0x00, 0x00,
     0x8A,                                   // +03 TXA        port: copy cursor X
     0xD0, 0x11,                             // +04 BNE +17    ports: Y, VDU status
     0xAD, 0x18, 0x03,                       // +06 LDA &0318  copy cursor X (while split)
     0x8D, 0x03, 0xFC,                       // +09 STA base+3
     0xAD, 0x19, 0x03,                       // +0C LDA &0319  copy cursor Y
     0x8D, 0x04, 0xFC,                       // +0F STA base+4
     0xA5, 0xD0,                             // +12 LDA &D0    VDU status
     0x8D, 0x05, 0xFC,                       // +14 STA base+5 (compares and reports)
     0x6C, 0x01, 0xFC,                       // +17 JMP (base+1)
     /* INSV */
     0xE0, 0x00,                             // +1A CPX #0     ports: a key; old INSV low
     0xD0, 0x03,                             // +1C BNE +21    (not the keyboard buffer); port: old INSV high
     0x8D, 0x1A, 0xFC,                       // +1E STA base+&1A
     0x4C, 0x00, 0x00,                       // +21 JMP old INSV
  };
  /* The operands are left alone, as fb_emulator_init leaves its own: a Pi
     that restarts (kernel.now) under a Beeb still hooked in must not send
     REMV or INSV to &0000. */
  static const uint8_t operand[] = { EDIT_REMV_OFF + 1u, EDIT_REMV_OFF + 2u, EDIT_INSV_JMP + 1u, EDIT_INSV_JMP + 2u };
  for (unsigned int i = 0; i < sizeof stub; i++) {
     if (memchr(operand, (int)i, sizeof operand) == NULL)
        Pi1MHz_MemoryWrite((uint32_t)(address + i), stub[i]);
  }
  /* the stubs' references to themselves, for any base */
  Pi1MHz_MemoryWrite((uint32_t)(address + 0x0Au), (uint8_t)(address + 3u));
  Pi1MHz_MemoryWrite((uint32_t)(address + 0x10u), (uint8_t)(address + 4u));
  Pi1MHz_MemoryWrite((uint32_t)(address + 0x15u), (uint8_t)(address + 5u));
  Pi1MHz_MemoryWrite((uint32_t)(address + 0x18u), (uint8_t)(address + 1u));
  Pi1MHz_MemoryWrite((uint32_t)(address + 0x1Fu), (uint8_t)(address + EDIT_KEY_OFF));
  Pi1MHz_Register_Memory(WRITE_FRED, address + 3u, fb_edit_cursor_x);
  Pi1MHz_Register_Memory(WRITE_FRED, address + 4u, fb_edit_cursor_y);
  Pi1MHz_Register_Memory(WRITE_FRED, address + 5u, fb_edit_cursor_status);
  Pi1MHz_Register_Memory(WRITE_FRED, address + EDIT_KEY_OFF, fb_edit_cursor_key);
  Pi1MHz_Register_Memory(WRITE_FRED, address + EDIT_INSV_OFF + 1u, fb_edit_cursor_insv_lo);
  Pi1MHz_Register_Memory(WRITE_FRED, address + EDIT_INSV_OFF + 2u, fb_edit_cursor_insv_hi);
  Pi1MHz_Register_Memory(WRITE_FRED, address + EDIT_REMV_OFF + 1u, Pi1MHz_EmulatedMemoryByte);
  Pi1MHz_Register_Memory(WRITE_FRED, address + EDIT_REMV_OFF + 2u, Pi1MHz_EmulatedMemoryByte);
}
