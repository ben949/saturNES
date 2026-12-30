/* video.h - the NES picture drawn by the Saturn's video chips.
 *
 * Background: VDP2 NBG0, 16-colour 8x8 cells, one 64x64-cell map holding
 * the four NES nametables (one per 32x32 quarter), with a per-line scroll
 * table giving every line its own X and Y (fine scrolling, split screens).
 * Sprites: VDP1, one normal-sprite command per NES sprite.
 * Text (borders, the stats overlay): VDP2 NBG1, 8x8 font, on top.
 * Menus: one picture on NBG0, made by ui.c.
 */
#ifndef SATURNES_VIDEO_H
#define SATURNES_VIDEO_H

#include <stdint.h>
#include "ppu.h"

#define TEXT_COLS 40
#define TEXT_ROWS 30

/* Once, at start-up (before vdp2_sync). */
/* nes_rgb555: [emphasis 0-7][64] */
void video_init(const uint16_t *nes_rgb555, ppu_page_t *pool, const uint8_t *pool_mem);

/* The menus: a picture of 320 x 240 dots (ui.h). It stays until a game begins; before the first
 * video_menu_on nothing of it is seen. x, y, w, h: the part that has changed */
void video_menu_on(const uint16_t colours[256]);
void video_menu_copy(const uint8_t *picture, int x, int y, int w, int h);
/* Text over the game: a 40x30 character grid. */
void video_text_line(int row, int col, const char *s);   /* on black, direct */
/* A box over the game (ui.h: ui_panel): 0 the statistics, at the lower right; 1 a message, at the lower left (stats: are
 * the statistics there too?). w: how many cells wide (0: none) */
void video_panel(int which, const uint32_t *cells, int w, int stats);

/* 8 KB of low work RAM for the video (0xD6000-0xD8000 of it): video.c's tables, and the
 * palettes of each frame snapshot (main.c: ppu_frame_t.pals) */
#define VIDEO_LW            0x002D6000UL
#define VIDEO_LW_PALS(k)    ((ppu_pals_t *)(VIDEO_LW + 0x900UL + (uint32_t)(k) * 0x100UL))

/* The menu's "4:3" (the NES picture stretched across the whole screen) or "16:15" (not);
 * taken up at the next video_game_begin. */
void video_set_wide(int on);

/* Game mode on/off (master, with the drawing CPU idle). */
void video_game_begin(void);
void video_game_end(void);

/* Drawing CPU: turn one snapshot into VDP data. video_slot_free() must
 * return true first. */
int  video_slot_free(void);
void video_build(const ppu_frame_t *f);
/* Publish the frame whose emulation started in `field` (video_field() then). */
void video_publish_at(uint32_t field);
uint32_t video_field(void);
extern volatile uint32_t video_late, video_skipped;   /* (stats) */

/* Master, VBLANK-IN interrupt. */
void video_vblank(void);
/* Both by the master's timer, once a field: some 14 lines into the vblank, and
 * two lines after it (0: it still lasts, call again soon). */
void video_vblank_end(void);
int  video_draw_next(void);
/* crash report: lock given up in the vblank, frames with no slot; the back screen colour */
extern volatile uint32_t video_lock_lost, video_no_slot;
void video_alarm(uint16_t rgb);

extern volatile uint32_t video_flips;   /* frames shown */

#endif
