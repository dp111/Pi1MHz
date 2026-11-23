#ifndef SCREEN_H
#define SCREEN_H

#include <stdint.h>
#include <stdbool.h>

// Function declarations
uint32_t screen_allocate_buffer( uint32_t buffer_size, uint32_t * handle );
void screen_release_buffer( uint32_t handle );
void screen_create_YUV420_plane( uint32_t planeno, uint32_t width, uint32_t height, uint32_t buffer );
/* Nudge the video plane on the Beeb's raster: x in Beeb MODE 0 pixels
   (positive = right), y in Beeb rows (positive = down).  Applied at plane
   creation and, if the plane exists, at the next blanking. */
void screen_set_video_align( int x_beeb_pixels, int y_beeb_rows );
void screen_set_YUV_pointers( uint32_t planeno, uint32_t y, uint32_t cb, uint32_t cr );
void screen_wait_blanking( void );
void screen_create_RGB_plane( uint32_t planeno, uint32_t width , uint32_t height, float par, uint32_t colour_depth, uint32_t buffer );
void screen_plane_enable(uint32_t planeno, bool enable);
void screen_plane_alpha(uint32_t planeno, uint32_t alpha);
void screen_set_RGB_buffer(uint32_t planeno, uint32_t buffer);
void screen_update_palette_entry(uint32_t entry, uint32_t r, uint32_t g, uint32_t b);
void screen_set_highlight(bool on);   /* VP5 *VOHIGHLIGHT keyed-palette inverse */
void screen_plane_treatment(uint32_t planeno, uint32_t palette_flags, uint32_t alpha);  /* VP mixer look; survives a plane rebuild */
void screen_plane_gate(uint32_t planeno, bool gated);   /* mixer-level hide: wanted && !gated shows */
void screen_mixer_reset(void);   /* Beeb reset: clear gates + highlight */
void screen_dim_strips(bool on);        /* VP5: dim the band around the computer's raster */
bool screen_dim_strips_report(uint32_t g[6]);  /* /status: rectangle the strips were built for */
void screen_geometry_report(uint32_t planeno, uint32_t *disp_w, uint32_t *disp_h, uint32_t *x, uint32_t *y, uint32_t *w, uint32_t *h, uint32_t *src_w, uint32_t *src_h);
bool screen_plane_shown(uint32_t planeno, bool *wanted, bool *gated);
void screen_set_palette(uint32_t planeno, uint32_t palette, uint32_t flags);
uint32_t screen_get_palette_entry( uint32_t entry );
void screen_set_vsync(bool enable);
bool screen_check_vsync(void);
bool screen_between_frames(void);  /* end-of-frame IRQ: may it write the display list now? */
void screen_plane_commit(void);  /* end-of-frame IRQ: push deferred plane writes */
uint32_t screen_refresh_mhz(void);   /* measured refresh, millihertz (0 = not yet) */
uint32_t screen_vsync_count(void);   /* end-of-frame counter, for tear-free flips */

#endif // SCREEN_H