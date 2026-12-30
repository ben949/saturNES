/*
 * video.c - the NES picture on the Saturn's own video hardware.
 *
 * VDP2 VRAM (4 x 128 KB banks). Each screen reads its pattern names and
 * its cells from banks on different VRAM chips (A / B), in access slots
 * T0-T3, as Sega's own layouts do; T4-T7 are left to the CPU.
 *   A0  NBG0 cells: one 2 KB block per pattern page of the pool (63 x 2 KB),
 *       the 64th block is blank. A pool page holds 1 KB of NES CHR (64
 *       tiles); as 16-colour 8x8 cells that is 64 x 32 bytes.
 *       Cell number = page * 64 + tile (12 bits: 1-word pattern names).
 *       In the menus: their picture, 512 x 240 dots of 256 colours (up to the blank block).
 *   B0  NBG0 maps, one per slot: 64x64 cells, 1-word pattern names (8 KB).
 *       Quarter (q & 1, q >> 1) holds NES nametable q; rows 30-31 of each
 *       quarter are blank and serve lines with the background turned off.
 *       Then the line scroll tables, one per slot (240 lines x (X, Y)).
 *   A1  NBG1 (text) map.
 *       Then a back screen table per slot (a colour for each line).
 *   B1  NBG1 font cells, and the back screen colour.
 * Colour RAM (mode 0): 0-255 the background: four NES palettes for each colour set (a
 *   game can change its colours on the way down the screen: see _sets), 256 + 128 the
 *   text, 512-767 the sprites, as the background, 768-1023 the menus.
 * VDP1 VRAM:
 *   0x00000  header: system clip, local coordinates (NES x 0 = screen x 32),
 *            then a "skip and jump" whose target selects the slot's list
 *   0x01000  one sprite list per slot
 *   0x10000  sprite characters: the same 2 KB per pool page, 4 bpp
 *
 * A frame (slot) goes through: built by the drawing CPU -> waiting (seldom) -> pending (VDP1
 * draws its list, or has) -> shown. See "From a frame to the screen".
 */
#include <yaul.h>
#include <string.h>

#include "video.h"
#include "ui.h"
#include "font8.h"
/* Code that runs rarely (start-up, text layer, game start/end): compiled for size */
#define COLD_CODE _Pragma("GCC push_options") _Pragma("GCC optimize (\"Os\")")
#define COLD_END  _Pragma("GCC pop_options")

#define SLOTS        6        /* building, waiting, pending, shown; two to spare */
/* Full width (the menu's "4:3"): the display runs with 640 dots a line, so that each NES pixel is 2 or
 * 3 dots wide (with 320 it was 1 or 2: one eye of a face twice as wide as the other).
 * NBG0 is zoomed by VDP2 (WIDE_STEP / 256 NES pixels a dot), and the sprites' rows are
 * stretched here at just the same dots. "16:15" has 320 dots, and none of this. */
#define WIDE_STEP    102u
static int _wide;
static int _hires;               /* the display is in the 640 mode */
static uint16_t _wx[264 + 1];    /* full width: dot where NES x starts */
/* Full width: a sprite is 20 or 21 dots wide, in characters of 24. A row of 8 pixels is
 * stretched two pixels at a time: _wt[t][4 * left + right] are the two words (of three)
 * that a pair gives, _wi[x] the table for each of the four pairs of a sprite at NES x.
 * (No shift by a variable: the SH-2 has none.) In low work RAM. */
#define WT_MAX       16

#define X_OFFSET     32

#define CELLS        VDP2_VRAM_ADDR(0, 0)
#define MAP_OFF(s)   ((s) < 4 ? (s) * 0x2000 : (s) == 4 ? 0xA000 : 0xE000)
#define MAP(s)       VDP2_VRAM_ADDR(2, MAP_OFF(s))
#define MAP_REG(s)   (32 + MAP_OFF(s) / 0x2000)  /* map address / 8 KB */
/* Each slot's second map (planes C and D: lines 512 further down use it):
 * rows shown with other pattern pages than their first line's */
#define ALT_OFF(s)   (0x10000 + (s) * 0x2000)
#define ALT(s)       VDP2_VRAM_ADDR(2, ALT_OFF(s))
#define ALT_REG(s)   (32 + ALT_OFF(s) / 0x2000)
#define LSTAB(s)     VDP2_VRAM_ADDR(2, (s) < 4 ? 0x8000 + (s) * 0x800 : (s) == 4 ? 0xC000 : 0xC800)
#define TEXT_MAP     VDP2_VRAM_ADDR(1, 0)
#define FONT         VDP2_VRAM_ADDR(3, 0)
#define BACK_SCREEN  VDP2_VRAM_ADDR(3, 0x1FFFE)

#define POOL_MAX     63
#define BLANK_CHAR   (POOL_MAX * 64)             /* an all-zero cell in A0 */
#define FONT_CHAR    (0x60000 / 32)              /* cell number of ' ' */
#define BLACK_CHAR   (FONT_CHAR + 96)
#define BOXED_CHAR   (FONT_CHAR + 97)            /* font on a black background */
#define TEXT_PAL     8                           /* CRAM 256 + 128-143 */
#define PANEL_PAL    9                           /* + 144-159: the boxes' over a game */
#define PANEL_CHAR   (FONT_CHAR + 200)           /* their cells, behind the letters */
#define SPR_CRAM     512
/* 1-word pattern name, auxiliary mode 1: palette 4 bits, cell 12 bits (the
 * upper cell number bits come from the screen's supplement register) */
#define PND(pal, ch) ((uint16_t)(((uint32_t)(pal) << 12) | ((uint32_t)(ch) & 0xFFF)))
/* the same from a page as _row_pages gives it: pool page | colour set << 8 */
#define PNDS(pal, pg, tile) ((uint16_t)(((uint32_t)(pal) << 12) | (((uint32_t)(pg) << 6) + (tile))))
#define BLANK_PND    PND(0, BLANK_CHAR)
#define BACK_TAB(s)  VDP2_VRAM_ADDR(2, 0x1C000 + (s) * 0x200)

/* In low work RAM (video.h: VIDEO_LW): */
#define SETS         4               /* colour sets of a frame */
#define _rowa        ((uint16_t (*)[30][4])(VIDEO_LW))            /* (see _rowp) */
#define _rowa2       ((uint16_t (*)[30][4])(VIDEO_LW + 0x400))
#define _set_of      ((uint8_t *)(VIDEO_LW + 0x800))              /* colour set of each recorded line */
#define SLOT_COL(s)  ((volatile uint16_t *)((VIDEO_LW + 0xC00 + (uint32_t)(s) * 0x100) | 0x20000000UL))
                                     /* a slot's colours: [set][0-15 background, 16-31 sprites] */
#define _wt          ((uint32_t (*)[16][2])(VIDEO_LW + 0x1200))   /* [WT_MAX], to 0x1A00 */
#define _wi          ((uint8_t (*)[4])(VIDEO_LW + 0x1A00))        /* [256], to 0x1E00 */
#define _wp          ((uint8_t *)(VIDEO_LW + 0x1E00))             /* [256]: which of the 9 ways to stretch 8 pixels */

#define V1_HEADER    0x00000
#define V1_JUMP      0x00040
#define V1_EMPTY     0x00060
#define V1_WIPE      0x00080         /* a black rectangle, then on to a slot's list */
#define V1_LIST(s)   (0x01000 + (s) * 0x900)
#define V1_CHARS     0x10000
#define V1_WIDE(s)   (0x30000 + (s) * 0x3000)                    /* 64 x WIDE_CHAR */
#define WIDE_CHAR    192u
/* Stretched sprites are kept: one that was made in the last frames is used again, wherever it is
 * on the screen (there are only 9 ways to stretch a row). 256 pairs; _ws says what each is of. */
#define V1_KEPT      0x42000                                     /* 512 x WIDE_CHAR, to 0x5A000 */
#define WS_N         512u
#define _ws          ((ws_t *)0x002FA000UL)                      /* low work RAM, to 0x2FB000 */
typedef struct { uint32_t what, ver; } ws_t;
static uint8_t _ws_used[WS_N];   /* the frame that used it last (lowest 8 bits) */
static uint8_t _ws_now;

#define VDP2_REG16(off) (*(volatile uint16_t *)VDP2(off))
#define VDP1_REG16(off) (*(volatile uint16_t *)VDP1(off))

typedef struct {
        uint16_t back;
        uint8_t  sets;               /* colour sets (SLOT_COL) */
        uint8_t  back_tab;           /* the back screen: 1 a colour for each line (BACK_TAB) */
        uint8_t  left_clip;
        int16_t  x0, y0, x1, y1;     /* what its sprites cover (y1 < 0: none) */
        uint16_t lines;              /* time VDP1 needs for them, in scan lines */
} slot_state_t;

static slot_state_t _slot[SLOTS] __uncached;

/* slot pipeline (see above); written by the drawing CPU and the vblank
 * interrupt only in the orders described at each use */
static volatile int32_t _pending __uncached = -1;  /* in VDP1's picture that is not shown, drawn or being drawn */
static volatile int32_t _shown __uncached = -1;
static volatile uint32_t _field __uncached;         /* vblanks counted here */
static volatile int32_t _wait[4] __uncached;         /* built frames waiting */
static volatile uint32_t _due[SLOTS] __uncached;    /* the vblank to show them at */
static volatile int32_t _wait_n __uncached;
static volatile int32_t _delay __uncached;
static volatile int32_t _early_run __uncached;
static volatile uint8_t _plock __uncached;
volatile uint32_t video_late __uncached, video_skipped __uncached;

/* VDP1's two pictures change only when told to (see "From a frame to the screen") */
#define BACK_FIRST    16              /* frames ready early before the delay is 0 again: this many, */
#define BACK_MOST     480             /* then 48, 112, 240, 480 */
#define BACK_GOOD     120             /* on time that long at delay 0: the first number again */
static volatile int32_t _back __uncached;      /* the picture (0, 1) that VDP1 draws into */
static volatile int32_t _swap __uncached;      /* a change was asked for: nothing can be drawn yet (vblanks) */
static volatile int32_t _wiping __uncached;    /* VDP1 was started, only to wipe */
static volatile int32_t _shown_now __uncached;  /* in this vblank: a new picture came */
static volatile int32_t _back_need __uncached, _on_time __uncached, _stuck __uncached;
static struct { int16_t x0, y0, x1, y1; } _dirty[2] __uncached;   /* where sprites are in them (y1 < 0: nowhere) */

static inline void
_lock(void)
{
        int r;
        do {
                __asm__ volatile ("tas.b @%1\n\tmovt %0" : "=r" (r) : "r" (&_plock) : "t", "memory");
        } while (!r);
}

static inline void
_unlock(void)
{
        _plock = 0;
}

/* The vblank's lock, given up after some 3 ms instead of waiting for ever: a
 * slave that stopped while holding it froze the master inside its vblank
 * interrupt (nothing else can run there, not even the crash report). */
volatile uint32_t video_lock_lost;
static int
_lock_vblank(void)
{
        int r, n = 0;
        do {
                __asm__ volatile ("tas.b @%1\n\tmovt %0" : "=r" (r) : "r" (&_plock) : "t", "memory");
        } while (!r && ++n < 20000);
        if (!r)
                video_lock_lost = video_lock_lost + 1;
        return r;
}

/* the back screen: one colour at addr, or a table of 240 */
static void
_back_from(uint32_t addr, int table)
{
        VDP2_REG16(0x0AC) = (uint16_t)((table ? 0x8000u : 0u) | ((addr >> 17) & 7u));    /* BKTAU */
        VDP2_REG16(0x0AE) = (uint16_t)((addr >> 1) & 0xFFFFu);
}

/* the crash report's colour: the back screen, and the vblank leaves it */
static volatile uint8_t _alarm;
void
video_alarm(uint16_t rgb)
{
        _alarm = 1;
        *(volatile uint16_t *)VDP2_VRAM_ADDR(3, 0x1FFFE) = rgb;
        _back_from(BACK_SCREEN, 0);
}

uint32_t
video_field(void)
{
        return _field;
}

static volatile int32_t _game __uncached;
static volatile int32_t _clip_shown __uncached = -1;
volatile uint32_t video_flips __uncached;

static const uint16_t *_rgb;
static ppu_page_t *_pool;
static const uint8_t *_pool_mem;

/* 640 dots: a page of cells written while the picture is drawn is written once more in the
 * vertical blank (_pages_again), in case a word was lost. Written by the drawing CPU
 * (_again_in) and the vblank interrupt (_again_out). */
static volatile uint8_t _again[64] __uncached;
static volatile uint32_t _again_in __uncached, _again_out __uncached;

/* drawing CPU only */
static int32_t _building = -1;
static uint32_t _uploaded_bg[64];            /* pool page version in VDP2 VRAM */
static uint32_t _uploaded_spr[64];           /* pool page version in VDP1 VRAM */
static uint16_t _map_buf[64 * 64] __aligned(16);
static uint32_t _ls_buf[240 * 2] __aligned(16);
static uint16_t _list_buf[66 * 16] __aligned(16);
static struct {
        uint32_t cver[PPU_NT_PAGES * 32] __attribute__((aligned(4)));   /* version of each
                                     * 32-byte nametable piece (see _build_map) */
        uint32_t ciram_ver;
        uint8_t  phys[4];
        uint16_t rowp[4][30][4] __attribute__((aligned(4)));
        uint32_t mrows[4];                           /* rows drawn with a column mask */
        uint8_t  valid;
        uint8_t  ntmix;                              /* drawn with per-row nametables */
} _map_sig[SLOTS];
/* _map_buf holds the last map built whole: the slot it was for (-1: not to be
 * used again; its _map_sig has the pages) and the version of the nametables */
static int32_t _buf_slot = -1;
static uint32_t _buf_ver;

/* ------------------------------------------------------------------------ */
/* Text layer                                                               */

COLD_CODE
static uint16_t
_text_pnd(int c)
{
        if (c == 1)
                return PND(TEXT_PAL, BLACK_CHAR);
        if (c < 32 || c > 127)
                c = '?';
        return PND(TEXT_PAL, FONT_CHAR + (c - 32));
}

void
video_text_line(int row, int col, const char *s)
{
        volatile uint16_t *map = (volatile uint16_t *)TEXT_MAP;

        for (; *s && col < TEXT_COLS; s++, col++) {
                int c = (uint8_t)*s;
                if (c < 32 || c > 127)
                        c = '?';
                map[row * 64 + col] = PND(TEXT_PAL, BOXED_CHAR + (c - 32));
        }
}

/* Is this column black (16:15: the borders, and the picture's first column if the game hides it)? */
static int
_text_black(int col)
{
        return !_wide && (col < 4 || col >= 36 || (col == 4 && _clip_shown > 0));
}

/* Boxes over the game, made by ui_panel. Both begin at other places in 4:3 (statistics 136, message 8) and in
 * 16:15 (104, and 24: a little in the border). A message is level with the statistics, and above them only
 * if it is too long to stand beside them. */
void
video_panel(int which, const uint32_t *cells, int w, int stats)
{
        static int old_at, old_w;                    /* the message on the screen */
        const uint32_t c = PANEL_CHAR + (which ? UI_PANEL_W * UI_PANEL_H : 0);
        volatile uint32_t *d = (volatile uint32_t *)(FONT + (c - FONT_CHAR) * 32u);
        volatile uint16_t *const map = (volatile uint16_t *)TEXT_MAP;
        const int col = which ? (_wide ? 1 : 3) : (_wide ? 39 : 35) - w;
        const int at = (which && stats && w > (_wide ? 15 : 9) ? 25 : 27) * 64 + col;
        int i, x;

        if (which) {
                for (i = 0; i < old_w * UI_PANEL_H; i++) {
                        x = i % old_w;
                        map[old_at + i / old_w * 64 + x] = _text_pnd(_text_black(col + x) ? 1 : ' ');
                }
                old_at = at;
                old_w = w;
        }
        for (i = 0; i < (w ? UI_PANEL_W * UI_PANEL_H * 8 : 0); i++) {
                uint32_t v = cells[i];
                if (which && _text_black(col + i / 8 % UI_PANEL_W)) {
                        /* over the black nothing may show at its corners: colour 0 -> 4 */
                        uint32_t k;
                        for (k = 0; k < 32; k += 4)
                                if ((v >> k & 15u) == 0)
                                        v |= 4u << k;
                }
                d[i] = v;
        }
        for (i = 0; i < UI_PANEL_W * UI_PANEL_H; i++) {
                x = i % UI_PANEL_W;
                if (x < w)
                        map[at + i / UI_PANEL_W * 64 + x] = PND(PANEL_PAL, c + (uint32_t)i);
        }
}

static void
_text_column(int col, int c)
{
        volatile uint16_t *map = (volatile uint16_t *)TEXT_MAP;
        int r;

        for (r = 0; r < TEXT_ROWS; r++)
                map[r * 64 + col] = _text_pnd(c);
}

/* ------------------------------------------------------------------------ */
/* Set-up                                                                   */

static void
_vdp1_cmd(uint32_t addr, const uint16_t w[16])
{
        volatile uint16_t *d = (volatile uint16_t *)VDP1_VRAM(addr);
        int i;
        for (i = 0; i < 16; i++)
                d[i] = w[i];
}

/* VDP1's picture: 320 dots of 16 bits (sprite type 0), or 640 of 8 (type 8) */
static void
_vdp1_format(int hi)
{
        const vdp1_env_t env = {
                .bpp          = hi ? VDP1_ENV_BPP_8 : VDP1_ENV_BPP_16,
                .rotation     = VDP1_ENV_ROTATION_0,
                .hdtv         = VDP1_ENV_HDTV_OFF,
                .color_mode   = VDP1_ENV_COLOR_MODE_PALETTE,
                .sprite_type  = hi ? 8 : 0,
                .erase_color  = RGB1555(0, 0, 0, 0),
                .erase_points = { { 0, 0 }, { hi ? 639 : 319, 239 } }
        };
        vdp1_env_set(&env);
}

void
video_init(const uint16_t *nes_rgb555, ppu_page_t *pool, const uint8_t *pool_mem)
{
        int i, j, r;

        _rgb = nes_rgb555;
        _pool = pool;
        _pool_mem = pool_mem;
        for (i = 0; i < 64; i++) {
                _uploaded_bg[i] = 0xFFFFFFFFu;
                _uploaded_spr[i] = 0xFFFFFFFFu;
        }

        const vdp2_vram_ctl_t vram_ctl = {
                .coeff_table = VDP2_VRAM_CTL_COEFF_TABLE_VRAM,
                .vram_mode   = VDP2_VRAM_CTL_MODE_PART_BANK_BOTH
        };
        vdp2_vram_control_set(&vram_ctl);

#define C_ VDP2_VRAM_CYCP_CPU_RW
#define X4(v) .t0 = (v), .t1 = (v), .t2 = (v), .t3 = (v)
        const vdp2_vram_cycp_bank_t a0 = { X4(VDP2_VRAM_CYCP_CHPNDR_NBG0), .t4 = C_, .t5 = C_, .t6 = C_, .t7 = C_ };
        const vdp2_vram_cycp_bank_t b0 = { X4(VDP2_VRAM_CYCP_PNDR_NBG0),   .t4 = C_, .t5 = C_, .t6 = C_, .t7 = C_ };
        const vdp2_vram_cycp_bank_t a1 = { X4(VDP2_VRAM_CYCP_PNDR_NBG1),   .t4 = C_, .t5 = C_, .t6 = C_, .t7 = C_ };
        const vdp2_vram_cycp_bank_t b1 = { X4(VDP2_VRAM_CYCP_CHPNDR_NBG1), .t4 = C_, .t5 = C_, .t6 = C_, .t7 = C_ };
#undef X4
#undef C_
        vdp2_vram_cycp_bank_set(0, &a0);
        vdp2_vram_cycp_bank_set(1, &a1);
        vdp2_vram_cycp_bank_set(2, &b0);
        vdp2_vram_cycp_bank_set(3, &b1);

        const vdp2_scrn_cell_format_t nbg0 = {
                .scroll_screen = VDP2_SCRN_NBG0,
                .ccc           = VDP2_SCRN_CCC_PALETTE_16,
                .char_size     = VDP2_SCRN_CHAR_SIZE_1X1,
                .pnd_size      = 1,
                .aux_mode      = VDP2_SCRN_AUX_MODE_1,
                .plane_size    = VDP2_SCRN_PLANE_SIZE_1X1,
                .cpd_base      = CELLS,
                .palette_base  = VDP2_CRAM_MODE_0_OFFSET(0, 0, 0)
        };
        const vdp2_scrn_normal_map_t nbg0_map = {
                .plane_a = MAP(0), .plane_b = MAP(0), .plane_c = MAP(0), .plane_d = MAP(0)
        };
        vdp2_scrn_cell_format_set(&nbg0, &nbg0_map);

        const vdp2_scrn_cell_format_t nbg1 = {
                .scroll_screen = VDP2_SCRN_NBG1,
                .ccc           = VDP2_SCRN_CCC_PALETTE_16,
                .char_size     = VDP2_SCRN_CHAR_SIZE_1X1,
                .pnd_size      = 1,
                .aux_mode      = VDP2_SCRN_AUX_MODE_1,
                .plane_size    = VDP2_SCRN_PLANE_SIZE_1X1,
                .cpd_base      = FONT,
                .palette_base  = VDP2_CRAM_MODE_0_OFFSET(1, TEXT_PAL, 0)
        };
        const vdp2_scrn_normal_map_t nbg1_map = {
                .plane_a = TEXT_MAP, .plane_b = TEXT_MAP, .plane_c = TEXT_MAP, .plane_d = TEXT_MAP
        };
        vdp2_scrn_cell_format_set(&nbg1, &nbg1_map);

        const vdp2_scrn_ls_format_t ls = {
                .scroll_screen = VDP2_SCRN_NBG0,
                .table_base    = LSTAB(0),
                .interval      = 0,
                .type          = VDP2_SCRN_LS_TYPE_HORZ | VDP2_SCRN_LS_TYPE_VERT
        };
        vdp2_scrn_ls_set(&ls);

        vdp2_scrn_priority_set(VDP2_SCRN_NBG0, 4);
        vdp2_scrn_priority_set(VDP2_SCRN_NBG1, 7);
        vdp2_sprite_priority_set(0, 5);              /* NES sprites in front */
        vdp2_sprite_priority_set(1, 3);              /* NES sprites behind the BG */
        vdp2_sprite_priority_set(2, 0);
        vdp2_sprite_priority_set(3, 0);
        vdp2_scrn_display_set(VDP2_SCRN_DISPTP_NBG1);
        vdp2_scrn_back_color_set(BACK_SCREEN, RGB1555(1, 0, 0, 0));

        /* Font cells: 96 characters (colour 1 where set), then a solid
         * black cell (colour 2). Glyph bits are LSB = leftmost pixel. */
        {
                volatile uint32_t *d = (volatile uint32_t *)FONT;
                for (i = 0; i < 96; i++) {
                        for (r = 0; r < 8; r++) {
                                const uint8_t bits = font8[i][r];
                                uint32_t w = 0;
                                for (j = 0; j < 8; j++)
                                        w = (w << 4) | (((bits >> j) & 1) ? 1u : 0u);
                                *d++ = w;
                        }
                }
                for (r = 0; r < 8; r++)
                        *d++ = 0x22222222u;
                /* the same font on black, for text over the game picture */
                for (i = 0; i < 96; i++) {
                        for (r = 0; r < 8; r++) {
                                const uint8_t bits = font8[i][r];
                                uint32_t w = 0;
                                for (j = 0; j < 8; j++)
                                        w = (w << 4) | (((bits >> j) & 1) ? 1u : 2u);
                                *d++ = w;
                        }
                }
        }
        {
                volatile uint32_t *b = (volatile uint32_t *)(CELLS + BLANK_CHAR * 32);
                for (i = 0; i < 8; i++)
                        b[i] = 0;
        }
        *(volatile uint16_t *)VDP2_CRAM_MODE_0_OFFSET(1, TEXT_PAL, 1) = RGB1555(0, 31, 31, 31).raw;
        *(volatile uint16_t *)VDP2_CRAM_MODE_0_OFFSET(1, TEXT_PAL, 2) = RGB1555(0, 0, 0, 0).raw;
        for (i = 0; i < 16; i++)
                ((volatile uint16_t *)VDP2_CRAM_MODE_0_OFFSET(1, PANEL_PAL, 0))[i] = ui_panel_colours[i];

        /* Empty text map and NBG0 maps */
        {
                volatile uint16_t *t = (volatile uint16_t *)TEXT_MAP;
                for (i = 0; i < 64 * 64; i++)
                        t[i] = _text_pnd(' ');
                for (j = 0; j < SLOTS; j++) {
                        volatile uint16_t *m = (volatile uint16_t *)MAP(j);
                        for (i = 0; i < 64 * 64; i++)
                                m[i] = BLANK_PND;
                }
        }

        /* VDP1: 16-bit frame buffer, sprite type 0 (2 priority bits, 11-bit
         * colour), erased every frame; draws the command table from the top
         * at every frame change. */
        _vdp1_format(0);
        {
                const uint16_t sysclip[16] = { 0x0009, 0, 0, 0, 0, 0, 0, 0, 0, 0, 351, 239, 0, 0, 0, 0 };
                const uint16_t local[16]   = { 0x000A, 0, 0, 0, 0, 0, X_OFFSET, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
                const uint16_t jump[16]    = { 0x5000, V1_EMPTY >> 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
                const uint16_t end[16]     = { 0x8000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
                /* polygon of colour 0 (drawn, not transparent), then jump */
                const uint16_t wipe[16]    = { 0x1004, V1_EMPTY >> 3, 0x00C0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
                _vdp1_cmd(V1_HEADER, sysclip);
                _vdp1_cmd(V1_HEADER + 0x20, local);
                _vdp1_cmd(V1_JUMP, jump);
                _vdp1_cmd(V1_EMPTY, end);
                _vdp1_cmd(V1_WIPE, wipe);
                for (i = 0; i < SLOTS; i++)
                        _vdp1_cmd(V1_LIST(i), end);
        }
        VDP1_REG16(0x02) = 0x0000;                   /* FBCR: automatic change + erase */
        VDP1_REG16(0x04) = 0x0002;                   /* PTMR: draw at each frame change */
}

/* ------------------------------------------------------------------------ */
/* Game mode                                                                */

void
video_set_wide(int on)
{
        uint32_t x, k, t, used = 0;
        uint8_t ways = 0;
        uint32_t made[WT_MAX];

        for (x = 0; x < sizeof _wx / sizeof _wx[0]; x++)
                _wx[x] = (uint16_t)((x * 256u + WIDE_STEP - 1u) / WIDE_STEP);   /* the first dot that shows it */
        for (x = 0; x < 256u; x++) {
                for (k = 0; k < 4u; k++) {
                        const uint32_t p = x + 2u * k, at = _wx[p] - _wx[x];
                        const uint32_t w0 = _wx[p + 1u] - _wx[p], w1 = _wx[p + 2u] - _wx[p + 1u];
                        const uint32_t id = (k << 16) | (at << 8) | (w0 << 4) | w1;
                        for (t = 0; t < used && made[t] != id; t++) {
                        }
                        if (t == used && used < WT_MAX) {        /* (15 of them) */
                                uint32_t v, i;
                                made[used++] = id;
                                for (v = 0; v < 16u; v++) {
                                        uint32_t *const o = _wt[t][v];
                                        o[0] = o[1] = 0;
                                        for (i = 0; i < w0 + w1; i++) {
                                                const uint32_t d = at + i - (k >= 2u ? 8u : 0u);
                                                o[d >> 3] |= (i < w0 ? v >> 2 : v & 3u) << (28u - 4u * (d & 7u));
                                        }
                                }
                        }
                        _wi[x][k] = (uint8_t)t;
                }
                for (k = 0; *(const uint32_t *)_wi[k] != *(const uint32_t *)_wi[x]; k++) {
                }
                _wp[x] = (k < x) ? _wp[k] : ways++;
        }
        _wide = on != 0;
}

/* the scan line being shown: 0-239, or more in the vertical blank */
static uint32_t
_scan_line(void)
{
        (void)VDP2_REG16(0x002);                     /* EXTEN: reading it latches the counters */
        return VDP2_REG16(0x00A) & 0x1FFu;           /* VCNT */
}

static void
_next_field(void)
{
        const uint32_t f = _field;
        while (_field == f) {
        }
}

/* 640 dots a line (VDP1 with 8 bits a pixel) or 320 (16 bits): dark for four fields, until
 * both of VDP1's pictures were wiped in the new format. No game runs meanwhile. */
static void
_res_set(int hi)
{
        int n;

        if (hi == _hires)
                return;
        _hires = hi;
        VDP2_REG16(0x000) = (uint16_t)(0x0010 | (hi ? 2 : 0));     /* TVMD: off, 240 lines */
        for (n = 0; n < 4; n++) {
                _next_field();
                if (n != 0)
                        continue;
                _vdp1_format(hi);
                VDP2_REG16(0x0E0) = hi ? 8 : 0;              /* SPCTL: type 8: bit 7 behind the background, 7 of colour */
                VDP2_REG16(0x0E6) = hi ? (SPR_CRAM >> 8) << 4 : 0;   /* CRAOFB: type 0 has the whole number itself */
                /* the picture is read in four slots, not eight. The three for the CPU are next to
                 * each other: with the cells read between them (0xE4EE) some of the CPU's words
                 * never got into VRAM on a real Saturn (light dashes in the background). */
                VDP2_REG16(0x010) = hi ? 0x4EEE : 0x4444;    /* A0: NBG0 cells */
                VDP2_REG16(0x014) = hi ? 0x1EEE : 0x1111;    /* A1: NBG1 map */
                VDP2_REG16(0x018) = hi ? 0x0EEE : 0x0000;    /* B0: NBG0 maps */
                VDP2_REG16(0x01C) = hi ? 0x5EEE : 0x5555;    /* B1: NBG1 cells */
                VDP2_REG16(0x088) = hi ? 0 : 1;              /* ZMXIN1, ZMXDN1: the text twice as wide */
                VDP2_REG16(0x08A) = hi ? 0x8000 : 0;
                *(volatile uint16_t *)VDP1_VRAM(V1_HEADER + 20) = hi ? 639 : 351;    /* system clip */
        }
        VDP2_REG16(0x000) = (uint16_t)(0x8010 | (hi ? 2 : 0));
}

/* The menus' picture on NBG0, instead of the game's cells. Its registers are written here only
 * (Yaul's copies of them are not sent again); what a game needs is put back at its start. */
static uint8_t _menu;
void
video_menu_on(const uint16_t colours[256])
{
        volatile uint16_t *const cram = (volatile uint16_t *)VDP2_CRAM_MODE_0_OFFSET(3, 0, 0);
        int i;

        if (_menu)
                return;
        _menu = 1;
        for (i = 0; i < TEXT_COLS; i++)
                _text_column(i, ' ');
        for (i = 0; i < 256; i++)
                cram[i] = colours[i];
        _next_field();                               /* (or only the lower part is seen at first) */
        VDP2_REG16(0x028) = 0x0012;                  /* CHCTLA: NBG0 a bitmap, 512 x 256, 256 colours */
        VDP2_REG16(0x02C) = 0;                       /* BMPNA */
        VDP2_REG16(0x03C) = 0;                       /* MPOFN: from bank A0 on */
        for (i = 0x070; i < 0x078; i += 2)
                VDP2_REG16((uint32_t)i) = 0;         /* no scrolling, */
        VDP2_REG16(0x078) = 1;                       /* not stretched, */
        VDP2_REG16(0x07A) = 0;
        VDP2_REG16(0x09A) = 0;                       /* SCRCTL: no tables for the lines, */
        VDP2_REG16(0x0D0) = 0;                       /* and no windows */
        VDP2_REG16(0x0D4) = 0;
        VDP2_REG16(0x0E4) = 0x0003;                  /* CRAOFA: NBG0's colours from 768 on */
        VDP2_REG16(0x020) = 0x0003;                  /* BGON */
}

/* A part of it, from a picture with 320 dots a row. A large one takes most of a field: it is
 * written right behind the lines that the TV is being sent, and so never seen half done. */
void
video_menu_copy(const uint8_t *from, int x, int y, int w, int h)
{
        const int x0 = x & ~15, x1 = (x + w + 15) & ~15;
        const bool behind = _menu && h > 40;
        uint32_t f;

        if (behind)
                while (_scan_line() >= 240u) {       /* (the vblank) */
                }
        f = _field;
        for (; h > 0; h--, y++) {
                const uint32_t *s = (const uint32_t *)(const void *)(from + y * 320 + x0);
                volatile uint32_t *d = (volatile uint32_t *)(CELLS + (uint32_t)(y * 512 + x0));
                if (behind)
                        while (_field == f && _scan_line() <= (uint32_t)y) {
                        }
                for (x = x0; x < x1; x += 16, s += 4, d += 4) {
                        d[0] = s[0];
                        d[1] = s[1];
                        d[2] = s[2];
                        d[3] = s[3];
                }
        }
        while (behind && _field == f) {              /* what is copied next belongs to it */
        }
}

static void
_menu_off(void)
{
        if (!_menu)
                return;
        _menu = 0;
        _next_field();
        VDP2_REG16(0x020) = 0x0002;                  /* BGON: NBG1 only */
        VDP2_REG16(0x028) = 0;                       /* CHCTLA: cells of 16 colours */
        VDP2_REG16(0x09A) = 0x0006;                  /* SCRCTL: NBG0: X and Y for each line */
        VDP2_REG16(0x0E4) = 0;                       /* CRAOFA */
}

void
video_game_begin(void)
{
        int c;

        _alarm = 0;
        _menu_off();
        _res_set(_wide);
        for (c = 0; c < TEXT_COLS; c++)
                _text_column(c, (!_wide && (c < 4 || c >= 36)) ? 1 : ' ');
        /* NBG0 X coordinate increment: 1.0 if not stretched */
        VDP2_REG16(0x078) = _wide ? 0 : 1;           /* ZMXIN0 */
        VDP2_REG16(0x07A) = _wide ? WIDE_STEP << 8 : 0;      /* ZMXDN0 */
        /* window 0: NES x 0-7 at full width. Inside it NBG0 and sprites can be hidden. */
        VDP2_REG16(0x0C0) = 0;                       /* WPSX0 */
        VDP2_REG16(0x0C2) = 0;                       /* WPSY0 */
        VDP2_REG16(0x0C4) = (uint16_t)(_wx[8] - 1u); /* WPEX0 */
        VDP2_REG16(0x0C6) = 239;                     /* WPEY0 */
        VDP2_REG16(0x0D0) = 0;                       /* WCTLA: NBG0 */
        VDP2_REG16(0x0D4) = 0;                       /* WCTLC: sprites */
        /* VDP1 local coordinates: NES x 0 at screen x 32, or 0 */
        *(volatile uint16_t *)VDP1_VRAM(V1_HEADER + 0x20 + 12) = _wide ? 0 : X_OFFSET;
        /* A new game reuses pool pages and slots: forget what VRAM holds. */
        for (c = 0; c < 64; c++) {
                _uploaded_bg[c] = 0xFFFFFFFFu;
                _uploaded_spr[c] = 0xFFFFFFFFu;
        }
        _again_out = _again_in;
        for (c = 0; c < (int)WS_N; c++)
                _ws[c].what = 0;
        for (c = 0; c < SLOTS; c++)
                _map_sig[c].valid = 0;
        _buf_slot = -1;
        _pending = _shown = -1;
        _wait_n = 0;
        _delay = 0;
        _early_run = 0;
        _plock = 0;
        video_late = video_skipped = 0;
        _building = -1;
        _clip_shown = 0;
        for (c = 0; c < 2; c++) {
                _dirty[c].x0 = _dirty[c].y0 = 0;
                _dirty[c].x1 = _wide ? 639 : 263;
                _dirty[c].y1 = 239;
        }
        _back = _wiping = _shown_now = _on_time = _stuck = 0;
        _back_need = BACK_FIRST;
        VDP1_REG16(0x04) = 0x0000;      /* PTMR: draw when told to */
        VDP1_REG16(0x02) = 0x0003;      /* FBCR: change when told to: once now */
        _swap = 2;
        _game = 1;
        /* (NBG0 stays off until there is a frame of this game: _show_pending. What is in VRAM now
         * is the last game's map and the menu's picture) */
        VDP2_REG16(0x020) = 0x0002;                  /* BGON: NBG1 only */
}

void
video_game_end(void)
{
        _game = 0;
        *(volatile uint16_t *)VDP1_VRAM(V1_JUMP + 2) = V1_EMPTY >> 3;
        VDP1_REG16(0x02) = 0x0000;              /* FBCR: automatic change + erase */
        VDP1_REG16(0x04) = 0x0002;              /* PTMR: draw at each frame change */
        VDP2_REG16(0x020) = 0x0002;                  /* BGON: NBG1 only */
        *(volatile uint16_t *)BACK_SCREEN = 0;
        _back_from(BACK_SCREEN, 0);
        _res_set(0);                    /* (the menus have 320 dots) */
}
COLD_END

/* ------------------------------------------------------------------------ */
/* Drawing CPU                                                              */

static inline uint32_t
_page_index(const uint8_t *dp)
{
        return (uint32_t)(dp - _pool_mem) / PPU_PAGE_BYTES;
}

/* Copy a pool page (64 tiles, already 4 bpp cells) into VDP2 or VDP1 VRAM
 * (by the CPU: copying it by SCU DMA gave a green screen on a real Saturn). */
static void
_upload_vram(volatile uint32_t *dst, uint32_t idx)
{
        const uint32_t *src = (const uint32_t *)((uintptr_t)(_pool_mem + idx * PPU_PAGE_BYTES) | 0x20000000UL);
        int i;

        for (i = 0; i < 512; i += 8) {
                dst[i]     = src[i];
                dst[i + 1] = src[i + 1];
                dst[i + 2] = src[i + 2];
                dst[i + 3] = src[i + 3];
                dst[i + 4] = src[i + 4];
                dst[i + 5] = src[i + 5];
                dst[i + 6] = src[i + 6];
                dst[i + 7] = src[i + 7];
        }
}

static uint32_t
_page_ver(uint32_t idx)
{
        return _pool[idx].created ^ ((uint32_t)_pool[idx].key << 8);
}

static void
_pages_again(void)
{
        int n;

        for (n = 0; n < 2 && _again_out != _again_in; n++) {
                const uint32_t idx = _again[_again_out & 63u];
                const volatile uint32_t *const up =
                    (const volatile uint32_t *)((uintptr_t)&_uploaded_bg[idx] | 0x20000000UL);
                /* (not if the page has become another one: that is uploaded and comes here too) */
                if (*up == _page_ver(idx))
                        _upload_vram((volatile uint32_t *)(CELLS + idx * 2048), idx);
                _again_out = _again_out + 1;
        }
}

static uint32_t
_need_page_bg(const uint8_t *dp)
{
        const uint32_t idx = _page_index(dp);
        const uint32_t ver = _pool[idx].created ^ ((uint32_t)_pool[idx].key << 8);
        if (_uploaded_bg[idx] != ver) {
                _upload_vram((volatile uint32_t *)(CELLS + idx * 2048), idx);
                _uploaded_bg[idx] = ver;
                if (_hires && _again_in - _again_out < 64u) {
                        _again[_again_in & 63u] = (uint8_t)idx;
                        _again_in = _again_in + 1;
                }
        }
        return idx;
}

static uint32_t
_need_page_spr(const uint8_t *dp)
{
        const uint32_t idx = _page_index(dp);
        const uint32_t ver = _pool[idx].created ^ ((uint32_t)_pool[idx].key << 8);
        if (_uploaded_spr[idx] != ver) {
                _upload_vram((volatile uint32_t *)VDP1_VRAM(V1_CHARS + idx * 2048), idx);
                _uploaded_spr[idx] = ver;
        }
        return idx;
}

static int32_t _pick_slot(void);

int
video_slot_free(void)
{
        return _wait_n < 4 && _pick_slot() >= 0;
}

static int32_t
_pick_slot(void)
{
        int32_t p, s, i, k, found = -1;
        _lock();
        p = _pending; s = _shown;
        for (i = 0; i < SLOTS; i++) {
                if (i == p || i == s)
                        continue;
                for (k = 0; k < _wait_n; k++)
                        if (_wait[k] == i)
                                break;
                if (k == _wait_n) {
                        found = i;
                        break;
                }
        }
        _unlock();
        return found;
}

/* Pattern pages of the background, per nametable row of each of the map's
 * four quadrants: a game may switch banks partway down the screen (a
 * status bar, or a split that moves). A row takes the pages of the first
 * line showing it. A later line that shows the same row with other pages
 * is drawn from the slot's second map (planes C and D), whose rows are
 * drawn with such lines' pages: the line scrolls 512 further down. */
static uint16_t _rowp[4][30][4] __aligned(4), _rowp2[4][30][4] __aligned(4);
/* MMC2/4: a row's columns drawn from the background's other bank: those
 * pages (_rowa, _rowa2), and the columns (bit per column). Every page here is a pool
 * page | colour set << 8. */
static uint32_t _rowm[4][30], _rowm2[4][30];
static int _m2frame;                    /* some row has such columns */
static uint8_t _rowseen2[4][30];
/* lines drawn from the second map's row (a run of lines that fits neither
 * map takes the row over from a single line: a row shown three ways in one
 * frame, Esper Dream 2's status bar) */
static uint8_t _alt_n[4][30];
static uint8_t _linealt[240];
static uint8_t _line_src[240];          /* recorded line index for each scanline */
static uint16_t _line_v[240];           /* loopy v for each scanline */
static uint8_t _has_alt;                /* 1 if any row uses the second map */
/* The nametable page (0-1 CIRAM, 2-3 ROM, J.Y.) each row is drawn from: the
 * first line showing it decides, like the pattern pages. A frame with rows
 * from other pages than the reference line's (a ROM nametable for the
 * playfield under a CIRAM status bar: Power Rangers III) is built whole. */
static uint8_t _rown[4][30], _rown2[4][30];
static uint8_t _ntmix;

static inline int
_eq4(const uint16_t *a, const uint16_t *b)
{
        const uint32_t *x = (const uint32_t *)a;
        const uint32_t *y = (const uint32_t *)b;
        return x[0] == y[0] && x[1] == y[1];
}

static inline void
_cp4(uint16_t *d, const uint16_t *s)
{
        uint32_t *x = (uint32_t *)d;
        const uint32_t *y = (const uint32_t *)s;
        x[0] = y[0];
        x[1] = y[1];
}

static void
_draw_row(uint16_t *d, const uint8_t *nt, int row, const uint16_t *pages,
          const uint16_t *alt, uint32_t m)
{
        const uint8_t *t = nt + row * 32;
        const uint8_t *at = nt + 0x3C0 + (row >> 2) * 8;
        if (m) {
                const int ash = (row & 2) << 1;
                int col;
                for (col = 0; col < 32; col++) {
                        const uint32_t tile = t[col];
                        const uint32_t pal = (at[col >> 2] >> (ash | (col & 2))) & 3;
                        const uint16_t *pg = ((m >> col) & 1) ? alt : pages;
                        d[col] = PNDS(pal, pg[tile >> 6], tile & 63);
                }
                return;
        }
        {
                /* a tile's cell = its number + where its quarter of the table is, less
                 * the quarter's own 64 k: one look-up and one addition a tile */
                const uint32_t pt[4] = {
                        (uint32_t)pages[0] << 6, ((uint32_t)pages[1] << 6) - 64u,
                        ((uint32_t)pages[2] << 6) - 128u, ((uint32_t)pages[3] << 6) - 192u
                };
                const int bot = row & 2;
                int g;
                (void)alt; (void)m;
#define CELL(k, pal) do { \
                const uint32_t t_ = t[k]; \
                d[k] = (uint16_t)(t_ + *(const uint32_t *)((const char *)pt + ((t_ >> 4) & 12u)) + (pal)); \
        } while (0)
                for (g = 0; g < 8; g++, t += 4, d += 4) {
                        const uint32_t a = bot ? (uint32_t)(at[g] >> 4) : (uint32_t)at[g];
                        const uint32_t pal0 = (a & 3u) << 12;
                        const uint32_t pal1 = (a & 12u) << 10;
                        CELL(0, pal0);
                        CELL(1, pal0);
                        CELL(2, pal1);
                        CELL(3, pal1);
                }
#undef CELL
        }
}

static void
_draw_row_v(volatile uint16_t *d, const uint8_t *nt, int row, const uint16_t *pages,
            const uint16_t *alt, uint32_t m)
{
        const uint8_t *t = nt + row * 32;
        const uint8_t *at = nt + 0x3C0 + (row >> 2) * 8;
        const int ash = (row & 2) << 1;
        int col;
        for (col = 0; col < 32; col++) {
                const uint32_t tile = t[col];
                const uint32_t pal = (at[col >> 2] >> (ash | (col & 2))) & 3;
                const uint16_t *pg = ((m >> col) & 1) ? alt : pages;
                d[col] = PNDS(pal, pg[tile >> 6], tile & 63);
        }
}

/* Record which rows of the slot's map were drawn with a column mask (MMC2/4:
 * some columns from the other bank); the next frame redraws those rows whole. */
static void
_sig_rows(int32_t s)
{
        int q, row;
        for (q = 0; q < 4; q++) {
                uint32_t b = 0;
                for (row = 0; row < 30; row++)
                        if (_rowm[q][row])
                                b |= 1u << row;
                _map_sig[s].mrows[q] = b;
        }
}

/* A game that scrolls writes a column every few frames, and then every slot's
 * map is built whole. Still in _map_buf from the build before, with the same pages
 * everywhere: draw only the rows written since (the next slots': none). 0: not so.
 * (One look at the whole map, not one at each row: a game whose pages change is
 * out at the first that differs, and pays nothing.) */
static __noinline int
_buf_again(const ppu_frame_t *f, const ppu_line_state_t *ls)
{
        const uint32_t *a, *b, *const end = (const uint32_t *)&_rowp[4];
        uint32_t rows[PPU_NT_PAGES];
        int q, e, i;

        if (_buf_slot < 0 || _ntmix || _m2frame)
                return 0;
        for (i = 0; i < 4; i++)
                if (_map_sig[_buf_slot].phys[i] != ls->nt_phys[i])
                        return 0;
        a = (const uint32_t *)_rowp;
        b = (const uint32_t *)_map_sig[_buf_slot].rowp;
        while (a < end)
                if (*a++ != *b++)
                        return 0;
        for (i = 0; i < PPU_NT_PAGES; i++) {
                const uint32_t *const cv = &f->cver[i * 32];
                uint32_t m = 0;
                if (_buf_ver != f->ciram_ver) {
                        for (q = 29; q >= 0; q--)
                                m = (m << 1) | (cv[q] > _buf_ver);
                        if (cv[30] > _buf_ver)          /* attributes: rows 0-15, 16-29 */
                                m |= 0x0000FFFFu;
                        if (cv[31] > _buf_ver)
                                m |= 0x3FFF0000u;
                }
                rows[i] = m;
        }
        for (q = 0; q < 4; q++) {
                uint16_t *d = _map_buf + (q >> 1) * 32 * 64 + (q & 1) * 32;
                uint32_t m = rows[ls->nt_phys[q]];
                int row;
                for (e = 0; e < q && ls->nt_phys[e] != ls->nt_phys[q]; e++) {
                }
                for (row = 0; m; row++, m >>= 1, d += 64) {
                        if (!(m & 1))
                                continue;
                        if (e < q && _eq4(_rowp[e][row], _rowp[q][row]))
                                memcpy(d, _map_buf + (e >> 1) * 32 * 64 + (e & 1) * 32 + row * 64, 64);
                        else
                                _draw_row(d, f->ciram + ls->nt_phys[q] * 0x400, row, _rowp[q][row], _rowa[q][row], 0);
                }
        }
        return 1;
}

static __noinline void
_build_map(int32_t s, const ppu_frame_t *f, const ppu_line_state_t *ls)
{
        int q, row, col, i;
        uint16_t *m = _map_buf;
        int same = _map_sig[s].valid;
        uint8_t diff_q[4], diff_r[4];
        uint8_t chg[16];                        /* written 32-byte ciram pieces */
        int changed = 0, nchg = 0, nmask = 0;

        if (_ntmix || _map_sig[s].ntmix)
                same = 0;
        for (i = 0; i < 4 && same; i++)
                if (_map_sig[s].phys[i] != ls->nt_phys[i])
                        same = 0;
        if (same) {
                /* Many rows with other pages (a game animating its tiles
                 * by switching banks): build the whole map in RAM and DMA
                 * it, which is far quicker than writing VRAM entry by entry
                 * (the CPU waits for VDP2's access slots on every write). */
                for (q = 0; q < 4 && changed <= 4; q++) {
                        for (row = 0; row < 30; row++) {
                                if (_rowm[q][row] || ((_map_sig[s].mrows[q] >> row) & 1u)) {
                                        /* mixed banks: this row is redrawn whole
                                         * below, so its cells are covered */
                                        if (++nmask > 8) {
                                                changed = 5;    /* rebuild all instead */
                                                break;
                                        }
                                        continue;
                                }
                                if (!_eq4(_map_sig[s].rowp[q][row], _rowp[q][row])) {
                                        if (changed < 4) {
                                                diff_q[changed] = (uint8_t)q;
                                                diff_r[changed] = (uint8_t)row;
                                        }
                                        changed++;
                                        if (changed > 4)
                                                break;
                                }
                        }
                }
                if (changed > 4)
                        same = 0;
        }
        if (same && _map_sig[s].ciram_ver != f->ciram_ver) {
                /* Which 32-byte pieces of the nametables were written since
                 * this slot's map was built? Each write raises the version of
                 * its piece, so this is exact and needs 32 bytes per piece
                 * instead of a whole ciram copy per slot. */
                const uint32_t cv = _map_sig[s].ciram_ver;
                int c;
                for (c = 0; c < PPU_NT_PAGES * 32; c++) {
                        if (f->cver[c] <= cv)
                                continue;
                        if (nchg >= 16) {
                                same = 0;               /* new screen: rebuild */
                                break;
                        }
                        chg[nchg++] = (uint8_t)c;
                }
        }
        if (same) {
                /* Rows to write straight into VRAM, each entry waiting for VDP2:
                 * a piece of attribute bytes is 15 rows of each quadrant showing
                 * its page. A game that scrolls writes them every few frames (all
                 * 120 rows with one nametable on four quadrants); built in RAM
                 * and sent by DMA, the whole map costs less than that. */
                int w = changed, k;
                for (i = 0; i < nchg; i++) {
                        k = (chg[i] & 31) >= 30 ? 15 : 1;
                        for (q = 0; q < 4; q++)
                                if (ls->nt_phys[q] == chg[i] >> 5)
                                        w += k;
                }
                if (w > 24)
                        same = 0;
        }
        if (same) {
                /* Same layout: rewrite only the recorded changed rows and
                 * the written nametable rows straight into the slot's map. */
                volatile uint16_t *vm = (volatile uint16_t *)MAP(s);
                for (i = 0; i < changed; i++) {
                        q = diff_q[i];
                        row = diff_r[i];
                        _draw_row_v(vm + (q >> 1) * 32 * 64 + (q & 1) * 32 + row * 64,
                                    f->ciram + ls->nt_phys[q] * 0x400, row,
                                    _rowp[q][row], _rowa[q][row], 0);
                        _cp4(_map_sig[s].rowp[q][row], _rowp[q][row]);
                }
                for (i = 0; i < nchg; i++) {
                        const int page = chg[i] >> 5;   /* nametable page */
                        const int c = chg[i] & 31;      /* one 32-byte piece */
                        int r0, r1, r;
                        /* pieces 30-31 hold the attribute bytes: they cover
                         * rows 0-15 and 16-29 of that nametable page */
                        if (c == 30) {
                                r0 = 0; r1 = 15;
                        } else if (c == 31) {
                                r0 = 16; r1 = 29;
                        } else {
                                r0 = r1 = c;
                        }
                        for (q = 0; q < 4; q++) {
                                if (ls->nt_phys[q] != page)
                                        continue;
                                for (r = r0; r <= r1; r++) {
                                        if (_rowm[q][r] || ((_map_sig[s].mrows[q] >> r) & 1u))
                                                continue;       /* whole row below */
                                        _draw_row_v(vm + (q >> 1) * 32 * 64 + (q & 1) * 32 + r * 64,
                                                    f->ciram + page * 0x400, r,
                                                    _rowp[q][r], _rowa[q][r], 0);
                                        _cp4(_map_sig[s].rowp[q][r], _rowp[q][r]);
                                }
                        }
                }
                /* rows with mixed banks (and rows that had them last frame,
                 * whose mask is now 0) are written again as whole rows */
                for (q = 0; q < 4; q++)
                        for (row = 0; row < 30; row++)
                                if (_rowm[q][row] || ((_map_sig[s].mrows[q] >> row) & 1u)) {
                                        _draw_row_v(vm + (q >> 1) * 32 * 64 + (q & 1) * 32 + row * 64,
                                                    f->ciram + ls->nt_phys[q] * 0x400, row,
                                                    _rowp[q][row], _rowa[q][row], _rowm[q][row]);
                                        _cp4(_map_sig[s].rowp[q][row], _rowp[q][row]);
                                }
                if ((changed || nmask) && s == _buf_slot)
                        _buf_slot = -1;                 /* (its rowp is not _map_buf's any more) */
                _sig_rows(s);
                _map_sig[s].ciram_ver = f->ciram_ver;
                memcpy(_map_sig[s].cver, f->cver, sizeof _map_sig[s].cver);
                return;
        }

        if (!_buf_again(f, ls)) for (q = 0; q < 4; q++) {
                uint16_t *base = m + (q >> 1) * 32 * 64 + (q & 1) * 32;
                for (row = 0; row < 30; row++) {
                        /* A quadrant showing the same nametable as one drawn before
                         * (mirroring: two of four, one screen: three of four), with
                         * the same pages in this row: the same 32 entries, copied. */
                        int e;
                        for (e = 0; e < q; e++)
                                if (_rown[e][row] == _rown[q][row] && _rowm[e][row] == _rowm[q][row] &&
                                    _eq4(_rowp[e][row], _rowp[q][row]) &&
                                    (!_rowm[q][row] || _eq4(_rowa[e][row], _rowa[q][row])))
                                        break;
                        if (e < q) {
                                uint32_t *d = (uint32_t *)(base + row * 64);
                                const uint32_t *c = (const uint32_t *)(m + (e >> 1) * 32 * 64 + (e & 1) * 32 + row * 64);
                                for (col = 0; col < 16; col += 4) {
                                        d[col] = c[col];
                                        d[col + 1] = c[col + 1];
                                        d[col + 2] = c[col + 2];
                                        d[col + 3] = c[col + 3];
                                }
                                continue;
                        }
                        _draw_row(base + row * 64, f->ciram + _rown[q][row] * 0x400, row,
                                  _rowp[q][row], _rowa[q][row], _rowm[q][row]);
                }
                for (row = 30; row < 32; row++)
                        for (col = 0; col < 32; col++)
                                base[row * 64 + col] = BLANK_PND;
        }
        /* SCU DMA levels 1 and 2 move at most 4 KB per transfer; overlap
         * the second 4 KB transfer with updating _map_sig[s]. */
        scu_dma_transfer(1, (void *)MAP(s), (const uint8_t *)m, 4096);
        memcpy(_map_sig[s].cver, f->cver, sizeof _map_sig[s].cver);
        _map_sig[s].ciram_ver = f->ciram_ver;
        scu_dma_transfer_wait(1);
        scu_dma_transfer(1, (void *)(MAP(s) + 4096), (const uint8_t *)m + 4096, 4096);
        memcpy(_map_sig[s].rowp, _rowp, sizeof _rowp);
        _sig_rows(s);
        for (i = 0; i < 4; i++)
                _map_sig[s].phys[i] = ls->nt_phys[i];
        _map_sig[s].valid = 1;
        _map_sig[s].ntmix = _ntmix;
        _buf_slot = (_ntmix || _m2frame) ? -1 : s;
        _buf_ver = f->ciram_ver;
        scu_dma_transfer_wait(1);
}

/* Which pages each nametable row is drawn with, and which lines use the
 * other copy of their rows. */
static uint8_t _rowseen[4][30];

/* The frame's colour sets: a palette (ppu_pals_t) with $2001's grey and emphasis bits. A
 * game can turn rendering off for some lines and change the palette there, or switch grey
 * on for a strip (Micro Machines: a title with other colours above and below its bar;
 * four sets on the character screens). Set k is the background palettes
 * 4k to 4k + 3 and the sprites' at SPR_CRAM + 64k. */
static uint8_t _nsets;
static struct { uint8_t pal, mode; } _sets[SETS];

static uint8_t
_set_find(uint32_t pal, uint32_t mode)
{
        uint32_t k;
        for (k = 0; k < _nsets; k++)
                if (_sets[k].pal == pal && _sets[k].mode == mode)
                        return (uint8_t)k;
        if (k == SETS) {                        /* no more room: the same palette, or the last */
                for (k = 0; k < SETS - 1u && _sets[k].pal != pal; k++) {
                }
                return (uint8_t)k;
        }
        _sets[k].pal = (uint8_t)pal;
        _sets[k].mode = (uint8_t)mode;
        _nsets++;
        return (uint8_t)k;
}

static const uint8_t *
_set_pal(const ppu_frame_t *f, uint32_t k)
{
        return f->pals && f->pals->n ? f->pals->pal[_sets[k].pal] : f->palette;
}

/* Every set's colours, and the back screen: one colour, or one for each line. */
static void
_colours(int32_t s, const ppu_frame_t *f, slot_state_t *st)
{
        uint16_t back[SETS] = { 0 };
        uint32_t k, i;
        int line, tab = 0;
        for (k = 0; k < _nsets; k++) {
                /* $2001 bits 5-7 (emphasis) pick one of 8 palettes, each decoded from the
                 * 2C02's attenuated signal; bit 0: grey */
                const uint8_t mode = _sets[k].mode, *const p = _set_pal(f, k);
                const uint8_t cmask = (mode & 0x01) ? 0x30u : 0x3Fu;
                const uint16_t *const rgb = _rgb + (uint32_t)(mode >> 5) * 64u;
                volatile uint16_t *const c = SLOT_COL(s) + k * 32u;
                for (i = 0; i < 32; i++)
                        c[i] = rgb[p[i] & cmask];
                back[k] = rgb[p[0] & cmask];
                tab |= back[k] != back[0];
        }
        st->sets = _nsets;
        st->back = back[0];
        for (line = 0; line < 240 && !tab; line++)
                tab = f->rec[line] && !f->line[line].mask && _rgb[f->line[line].x & 0x3Fu] != back[0];
        if (tab) {
                volatile uint16_t *const t = (volatile uint16_t *)BACK_TAB(s);
                for (line = 0; line < 240; line++) {
                        const ppu_line_state_t *const l = &f->line[_line_src[line]];
                        t[line] = l->mask ? back[_set_of[_line_src[line]]] : _rgb[l->x & 0x3Fu];
                }
        }
        st->back_tab = (uint8_t)tab;
}

static inline int
_row_fits(int q, int row, const uint16_t *p, const uint16_t *a, uint32_t m)
{
        return !_rowseen[q][row] || (_eq4(_rowp[q][row], p) &&
            _rowm[q][row] == m && (!m || _eq4(_rowa[q][row], a)));
}

static inline void
_row_take(int q, int row, const uint16_t *p, const uint16_t *a, uint32_t m)
{
        if (!_rowseen[q][row]) {
                _rowseen[q][row] = 1;
                _cp4(_rowp[q][row], p);
                if (m)
                        _cp4(_rowa[q][row], a);
                _rowm[q][row] = m;
        }
}

static inline int
_row_fits2(int q, int row, const uint16_t *p, const uint16_t *a, uint32_t m)
{
        return !_rowseen2[q][row] || (_eq4(_rowp2[q][row], p) &&
            _rowm2[q][row] == m && (!m || _eq4(_rowa2[q][row], a)));
}

static inline void
_row_take2(int q, int row, const uint16_t *p, const uint16_t *a, uint32_t m)
{
        if (!_rowseen2[q][row]) {
                _rowseen2[q][row] = 1;
                _cp4(_rowp2[q][row], p);
                if (m)
                        _cp4(_rowa2[q][row], a);
                _rowm2[q][row] = m;
                _has_alt = 1;
        }
}

static void
_row_pages(const ppu_frame_t *f, const ppu_line_state_t *bg)
{
        const uint8_t *last[4] = { 0, 0, 0, 0 };
        uint16_t p[4] __aligned(4) = { 0, 0, 0, 0 };
        const ppu_line_state_t *prev_l = NULL;
        int line, i, q, row;
        int prev_q = -1, prev_row = -1, prev_nb = -1;
        uint8_t prev_alt = 0;
        uint32_t set = 0, last_set = 0;
        int left = 0;                   /* lines still to come of the last row seen */

        memset(_rowseen, 0, sizeof _rowseen);
        memset(_rowseen2, 0, sizeof _rowseen2);
        memset(_alt_n, 0, sizeof _alt_n);
        for (q = 0; q < 4; q++)
                for (row = 0; row < 30; row++)
                        _rown[q][row] = _rown2[q][row] = bg->nt_phys[q];
        _ntmix = 0;
        if (f->m2_count || _m2frame) {
                memset(_rowm, 0, sizeof _rowm);
                memset(_rowm2, 0, sizeof _rowm2);
        }
        _m2frame = 0;
        _has_alt = 0;
        for (line = 0; line < 240; line++) {
                const ppu_line_state_t *l = &f->line[_line_src[line]];
                const uint16_t v = _line_v[line];
                int nb;
                /* the next line of the same row, from the same record: as the one
                 * before (what the test below row == prev_row does, sooner) */
                if (left > 0 && !f->rec[line]) {
                        left--;
                        _linealt[line] = prev_alt;
                        if (prev_alt && _alt_n[prev_q][prev_row] < 255)
                                _alt_n[prev_q][prev_row]++;
                        continue;
                }
                left = 0;
                _linealt[line] = 0;
                if (!(l->mask & 0x08) && l != bg)
                        continue;
                if (l != prev_l) {
                        const int bs = (l->ctrl & 0x10) ? 4 : 0;
                        prev_l = l;
                        prev_row = -1;
                        if (_nsets > 1)
                                set = (uint32_t)_set_of[_line_src[line]] << 8;
                        if (l->dp[bs] != last[0] || l->dp[bs + 1] != last[1] ||
                            l->dp[bs + 2] != last[2] || l->dp[bs + 3] != last[3] || set != last_set) {
                                last_set = set;
                                for (i = 0; i < 4; i++) {
                                        last[i] = l->dp[bs + i];
                                        p[i] = (uint16_t)(_need_page_bg(last[i]) | set);
                                }
                                if (l == bg) {
                                        /* rows no line shows: the first pages */
                                        for (q = 0; q < 4; q++)
                                                for (row = 0; row < 30; row++)
                                                        _cp4(_rowp[q][row], p);
                                }
                        }
                }
                if (!(l->mask & 0x08))
                        continue;
                q = (int)((v >> 10) & 3);
                row = (int)((v >> 5) & 31);
                if (row >= 30)
                        continue;
                /* the line also shows the next quadrant when scrolled */
                nb = ((v & 31) | l->x) != 0;
                /* the lines after it show the same row, unless this is the
                 * first line of a record whose v and t differ horizontally
                 * (a $2006 write: the next lines take t's nametable and
                 * column, Battletoads' planet) */
                left = ((v ^ l->t) & 0x041F) ? 0 : 7 - (int)((v >> 12) & 7);
                if (row == prev_row && q == prev_q && nb == prev_nb) {
                        _linealt[line] = prev_alt;
                        if (prev_alt && _alt_n[q][row] < 255)
                                _alt_n[q][row]++;
                        continue;
                }
                prev_q = q;
                prev_row = row;
                prev_nb = nb;
                prev_alt = 0;
                {
                        uint16_t a[4] __aligned(4) = { 0, 0, 0, 0 };
                        const uint32_t m0 = f->m2_count ? LS_FE(l, 0) : 0u;
                        const uint32_t m1 = f->m2_count ? LS_FE(l, 1) : 0u;
                        if (m0 | m1) {          /* MMC2/4 */
                                const int bs = (l->ctrl & 0x10) ? 4 : 0;
                                const uint8_t *const *alt = f->m2[l->mset & 7][bs >> 2][l->mset >> 7];
                                for (i = 0; i < 4; i++)
                                        a[i] = (uint16_t)(_need_page_bg(alt[i]) | set);
                                _m2frame = 1;
                        }
                        const uint8_t ph = l->nt_phys[q], ph1 = l->nt_phys[q ^ 1];
                        const int fit1 = _row_fits(q, row, p, a, m0) &&
                                         (!_rowseen[q][row] || _rown[q][row] == ph) &&
                                         (!nb || (_row_fits(q ^ 1, row, p, a, m1) &&
                                                  (!_rowseen[q ^ 1][row] || _rown[q ^ 1][row] == ph1)));
                        int fit2 = _row_fits2(q, row, p, a, m0) &&
                                         (!_rowseen2[q][row] || _rown2[q][row] == ph) &&
                                         (!nb || (_row_fits2(q ^ 1, row, p, a, m1) &&
                                                  (!_rowseen2[q ^ 1][row] || _rown2[q ^ 1][row] == ph1)));
                        if (ph != bg->nt_phys[q] || (nb && ph1 != bg->nt_phys[q ^ 1]))
                                _ntmix = 1;
                        if (!fit1 && !fit2 && _alt_n[q][row] < 2 &&
                            (!nb || _alt_n[q ^ 1][row] < 2)) {
                                /* both maps taken: the second map's single
                                 * line gives the row up to this run */
                                _rowseen2[q][row] = 0;
                                if (nb)
                                        _rowseen2[q ^ 1][row] = 0;
                                fit2 = 1;
                        }
                        if (!fit1 && fit2) {
                                if (_alt_n[q][row] < 255)
                                        _alt_n[q][row]++;
                                if (!_rowseen2[q][row])
                                        _rown2[q][row] = ph;
                                _row_take2(q, row, p, a, m0);
                                if (nb) {
                                        if (!_rowseen2[q ^ 1][row])
                                                _rown2[q ^ 1][row] = ph1;
                                        _row_take2(q ^ 1, row, p, a, m1);
                                }
                                _linealt[line] = 1;
                                prev_alt = 1;
                                continue;
                        }
                        if (!_rowseen[q][row])
                                _rown[q][row] = ph;
                        _row_take(q, row, p, a, m0);
                        if (nb) {
                                if (!_rowseen[q ^ 1][row])
                                        _rown[q ^ 1][row] = ph1;
                                _row_take(q ^ 1, row, p, a, m1);
                        }
                }
        }
}

void
video_build(const ppu_frame_t *f)
{
        const int32_t s = _pick_slot();
        const ppu_line_state_t *bg = NULL;
        slot_state_t *st;
        uint16_t *cmd = _list_buf;
        int i, line, n = 0;

        if (s < 0) {                            /* (the caller saw one free) */
                video_no_slot = video_no_slot + 1;
                _building = -1;
                return;
        }
        st = &_slot[s];
        _building = s;
        _ws_now++;

        /* Resolve each scanline's recorded state and loopy v without copying
         * full 44-byte ppu_line_state_t structs (keeps the slave cache hot). */
        {
                const ppu_line_state_t *cur = &f->line[0];
                uint16_t cur_v = cur->v;
                int cur_idx = 0;
                _nsets = 0;
                for (line = 0; line < 240; line++) {
                        if (f->rec[line]) {
                                cur = &f->line[line];
                                cur_v = cur->v;
                                cur_idx = line;
                                if (cur->mask)
                                        _set_of[line] = _set_find(f->rec[line] - 1u, cur->mask & 0xE1u);
                        } else if (cur->mask) {
                                uint16_t v = incr_y_v(cur_v);
                                cur_v = (uint16_t)((v & ~0x041F) | (cur->t & 0x041F));
                        }
                        _line_src[line] = (uint8_t)cur_idx;
                        _line_v[line] = cur_v;
                        if (bg == NULL && (cur->mask & 0x08))
                                bg = cur;
                        /* the rest of a tile row without a record: only fine Y counts up */
                        if (!f->rec[line] && cur->mask) {
                                while (line < 239 && !f->rec[line + 1] && (cur_v & 0x7000) != 0x7000) {
                                        line++;
                                        cur_v = (uint16_t)(cur_v + 0x1000);
                                        _line_src[line] = (uint8_t)cur_idx;
                                        _line_v[line] = cur_v;
                                }
                        }
                }
        }
        if (bg == NULL)
                bg = &f->line[0];
        if (!_nsets)
                (void)_set_find(0, 0);
        _row_pages(f, bg);
        _build_map(s, f, bg);
        if (_has_alt) {
                /* the second map: only the rows lines take from it */
                volatile uint16_t *am = (volatile uint16_t *)ALT(s);
                int q, row;
                for (q = 0; q < 4; q++)
                        for (row = 0; row < 30; row++)
                                if (_rowseen2[q][row]) {
                                        _draw_row_v(am + (q >> 1) * 32 * 64 + (q & 1) * 32 + row * 64,
                                                    f->ciram + _rown2[q][row] * 0x400, row,
                                                    _rowp2[q][row], _rowa2[q][row], _rowm2[q][row]);
                                }
        }

        /* Per-line scroll: X and Y of every line in the 512x512 map. */
        {
                const uint32_t xoff = _wide ? 0u : X_OFFSET;
                uint32_t py = 0, px = 0;
                int run = 0;
                for (line = 0; line < 240; line++) {
                        const ppu_line_state_t *l = &f->line[_line_src[line]];
                        uint32_t x, y;
                        if (l->mask & 0x08) {
                                /* a line that goes on from the one before: one row
                                 * further down, the same x (v was only counted up),
                                 * except where v wraps (rows 29 and 31), and after
                                 * the first line of a record whose v differs from
                                 * t horizontally (the next lines take t's) */
                                if (run && !f->rec[line] && (py & 255u) != 239u && (py & 255u) != 255u) {
                                        x = px;
                                        y = py + 1;
                                } else {
                                        const uint32_t v = _line_v[line];
                                        x = ((v >> 10) & 1) * 256 + (v & 31) * 8 + l->x;
                                        y = ((v >> 11) & 1) * 256 + ((v >> 5) & 31) * 8 + ((v >> 12) & 7);
                                        run = !((v ^ l->t) & 0x041F);
                                }
                                px = x;
                                py = y;
                                if (_linealt[line])
                                        y += 512;           /* the second map */
                        } else {
                                run = 0;
                                x = 0;
                                y = 240 + (line & 15);                /* blank rows */
                        }
                        x = ((x - xoff) & 0x7FF) << 16;
                        y = (y & 0x7FF) << 16;
                        _ls_buf[line * 2] = x;
                        _ls_buf[line * 2 + 1] = y;
                        /* the lines that go on from this one, as above */
                        if (run) {
                                const uint8_t alt = _linealt[line];
                                uint32_t *o = &_ls_buf[line * 2 + 2];
                                while (line < 239 && !f->rec[line + 1] && _linealt[line + 1] == alt &&
                                       (py & 255u) != 239u && (py & 255u) != 255u) {
                                        line++;
                                        py++;
                                        y += 1u << 16;
                                        *o++ = x;
                                        *o++ = y;
                                }
                        }
                }
        }
        scu_dma_transfer(1, (void *)LSTAB(s), _ls_buf, sizeof(_ls_buf));

        /* Sprites, lowest priority (highest index) first. */
        {
                const int h = (f->spr_ctrl & 0x20) ? 16 : 8;
                int x0 = 999, y0 = 999, x1 = -1, y1 = -1;
                for (i = 63; i >= 0; i--) {
                        const uint8_t *o = f->oam + i * 4;
                        const int top = o[0] + 1;
                        int y = top;
                        const ppu_line_state_t *l;
                        uint32_t tile, slot, idx;
                        uint16_t *c;
                        /* its first line with sprites on (Micro Machines turns the picture
                         * on again in the middle of its box) */
                        while (y < 240 && y < top + h && !(f->line[_line_src[y]].mask & 0x10))
                                y++;
                        if (y >= 240 || y == top + h)
                                continue;
                        l = &f->line[_line_src[y]];
                        {
                                int sy, sh = top + h - y;
                                uint32_t r0;            /* the first of its rows to draw */
                                if (h == 16) {
                                        tile = o[1] & 0xFE;
                                        slot = (o[1] & 1) * 4 + (tile >> 6);
                                } else {
                                        tile = o[1];
                                        slot = ((l->ctrl & 0x08) ? 4 : 0) + (tile >> 6);   /* (the table at the sprite's line: Mito Koumon switches it below the map) */
                                }
                                {
                                        const uint8_t *const dp0 = ppu_line_spr(f, l)[slot];
                                        const int ye = top + h - 1 < 240 ? top + h - 1 : 239;
                                        /* no line record inside the sprite: the same state on all its lines */
                                        for (sy = _line_src[ye] == _line_src[y] ? 240 : y + 1; sy < top + h && sy < 240; sy++) {
                                                const ppu_line_state_t *ls = &f->line[_line_src[sy]];
                                                if (!(ls->mask & 0x10) || ppu_line_spr(f, ls)[slot] != dp0) {
                                                        sh = sy - y;
                                                        break;
                                                }
                                        }
                                }
                                r0 = (uint32_t)((o[2] & 0x80) ? top + h - y - sh : y - top);
                                c = cmd + n * 16;
                                c[1] = 0;
                                c[2] = 0x0080;                       /* 4 bpp bank, no end codes */
                                c[3] = (uint16_t)(((o[2] & 0x20) ? 0x4000 : 0) | (SPR_CRAM + (uint32_t)_set_of[_line_src[y]] * 64 + (o[2] & 3) * 16));
                                if (_wide) {
                                        const uint32_t sx = o[3];
                                        const uint32_t set = _set_of[_line_src[y]];
                                        const uint8_t *const wi = _wi[sx];
                                        const uint8_t *const t0 = (const uint8_t *)_wt[wi[0]], *const t1 = (const uint8_t *)_wt[wi[1]];
                                        const uint8_t *const t2 = (const uint8_t *)_wt[wi[2]], *const t3 = (const uint8_t *)_wt[wi[3]];
                                        const uint32_t pidx = _page_index(ppu_line_spr(f, l)[slot]);
                                        const uint32_t *src = (const uint32_t *)((uintptr_t)(_pool_mem + pidx * PPU_PAGE_BYTES + (tile & 63u) * 32u) | 0x20000000UL);
                                        uint32_t waddr = V1_WIDE(s) + (uint32_t)n * WIDE_CHAR;
                                        volatile uint32_t *dst;
                                        const int hflip = (o[2] & 0x40) != 0;
                                        int r;
                                        int make = 1;
                                        if (r0 == 0 && (sh & 7) == 0) {
                                                /* (a frame's list may still be drawn four frames later: an entry
                                                 * is only given away when it was not used for longer) */
                                                const uint32_t what = 0x80000000u | (uint32_t)_wp[sx] << 15 | (set >> 1) << 14 |
                                                    (uint32_t)(sh >> 4) << 13 | (uint32_t)hflip << 12 | (tile & 63u) << 6 | pidx;
                                                const uint32_t ver = _page_ver(pidx);
                                                uint32_t e = ((tile + (pidx << 3) + ((uint32_t)_wp[sx] << 5) + ((uint32_t)hflip << 7)) & (WS_N / 2 - 1)) * 2;
                                                if (_ws[e].what != what || _ws[e].ver != ver) {
                                                        e++;
                                                        if (_ws[e].what != what || _ws[e].ver != ver) {
                                                                if ((uint8_t)(_ws_now - _ws_used[e - 1]) > (uint8_t)(_ws_now - _ws_used[e]))
                                                                        e--;
                                                                if (_ws[e].what != 0 && (uint8_t)(_ws_now - _ws_used[e]) < 8u)
                                                                        e = WS_N;       /* (both in use: not kept) */
                                                        } else {
                                                                make = 0;
                                                        }
                                                } else {
                                                        make = 0;
                                                }
                                                if (e < WS_N) {
                                                        _ws[e].what = what;
                                                        _ws[e].ver = ver;
                                                        _ws_used[e] = _ws_now;
                                                        waddr = V1_KEPT + e * WIDE_CHAR;
                                                }
                                        }
                                        dst = (volatile uint32_t *)VDP1_VRAM(waddr);
                                        src += r0;
                                        for (r = 0; make && r < sh; r++) {
                                                uint32_t row = src[r];
                                                if (row == 0u) {
                                                        dst[0] = 0u;
                                                        dst[1] = 0u;
                                                        dst[2] = 0u;
                                                } else {
                                                        const uint32_t *p0, *p1, *p2, *p3;
                                                        uint32_t w0, w1, w2;
                                                        if (hflip) {    /* nibble order reversed */
                                                                row = ((row >> 4) & 0x0F0F0F0Fu) | ((row & 0x0F0F0F0Fu) << 4);
                                                                row = __builtin_bswap32(row);
                                                        }
                                                        row |= row >> 2;        /* each byte's low 4 bits: its two pixels */
                                                        p0 = (const uint32_t *)(t0 + ((row >> 21) & 0x78u));
                                                        p1 = (const uint32_t *)(t1 + ((row >> 13) & 0x78u));
                                                        p2 = (const uint32_t *)(t2 + ((row >> 5) & 0x78u));
                                                        p3 = (const uint32_t *)(t3 + ((row << 3) & 0x78u));
                                                        w0 = p0[0] | p1[0];
                                                        w1 = p1[1] | p2[0] | p3[0];
                                                        w2 = p2[1] | p3[1];
                                                        if (set & 2u) { /* (rare) colour sets 2, 3: colours 5-7 */
                                                                w0 |= ((w0 | (w0 >> 1)) & 0x11111111u) << 2;
                                                                w1 |= ((w1 | (w1 >> 1)) & 0x11111111u) << 2;
                                                                w2 |= ((w2 | (w2 >> 1)) & 0x11111111u) << 2;
                                                        }
                                                        dst[0] = w0;
                                                        dst[1] = w1;
                                                        dst[2] = w2;
                                                }
                                                dst += 3;
                                        }
                                        c[0] = (uint16_t)((o[2] & 0x80) ? 0x20 : 0); /* normal unscaled sprite, H-flip baked in */
                                        c[3] = (uint16_t)(((o[2] & 0x20) ? 0x80 : 0) | ((set & 1u) << 6) | (o[2] & 3) * 16);
                                        c[4] = (uint16_t)(waddr >> 3);
                                        c[5] = (uint16_t)((3 << 8) | sh);            /* 24 dots wide (20-21 used) */
                                        c[6] = _wx[sx];
                                        c[7] = (uint16_t)y;
                                } else {
                                        idx = _need_page_spr(ppu_line_spr(f, l)[slot]);
                                        c[0] = (uint16_t)(((o[2] & 0x40) ? 0x10 : 0) | ((o[2] & 0x80) ? 0x20 : 0));
                                        {
                                                uint32_t caddr = V1_CHARS + idx * 2048 + (tile & 63) * 32 + r0 * 4u;
                                                if (r0 & 1u) {
                                                        /* VDP1 starts at 8 bytes, two rows: a copy */
                                                        const uint32_t *src = (const uint32_t *)((uintptr_t)(_pool_mem + _page_index(ppu_line_spr(f, l)[slot]) * PPU_PAGE_BYTES + (tile & 63u) * 32u) | 0x20000000UL) + r0;
                                                        volatile uint32_t *dst;
                                                        caddr = V1_WIDE(s) + (uint32_t)n * WIDE_CHAR;
                                                        dst = (volatile uint32_t *)VDP1_VRAM(caddr);
                                                        for (sy = 0; sy < sh; sy++)
                                                                dst[sy] = src[sy];
                                                }
                                                c[4] = (uint16_t)(caddr >> 3);
                                        }
                                        c[5] = (uint16_t)((1 << 8) | sh);
                                        c[6] = o[3];
                                        c[7] = (uint16_t)y;
                                }
                                {
                                        const int x = (int16_t)c[6];
                                        if (x < x0) x0 = x;
                                        if (x > x1) x1 = x;
                                        if (y < y0) y0 = y;
                                        if (y + sh > y1) y1 = y + sh;
                                }
                                n++;
                        }
                }
                st->x0 = (int16_t)x0;
                st->y0 = (int16_t)y0;
                st->x1 = (int16_t)(x1 + (_wide ? 23 : 7));
                st->y1 = (int16_t)(y1 - 1);
                /* about 1,700 pixels a line; a sprite is at most 8 x 16 (24 x 16 at full
                 * width) and some 70 clocks to set up */
                st->lines = (uint16_t)(n / (_wide ? 3 : 4) + 2);
                cmd[n * 16] = 0x8000;
                scu_dma_transfer_wait(1);

                scu_dma_transfer(1, (void *)VDP1_VRAM(V1_LIST(s)), cmd, (uint32_t)(n + 1) * 32);
        }

        _colours(s, f, st);
        st->left_clip = (uint8_t)((~bg->mask >> 1) & 3u);
        scu_dma_transfer_wait(1);
}

/* VDP1: wipe this rectangle, then the list at `to` */
static void
_wipe_then(int x0, int y0, int x1, int y1, uint32_t to)
{
        volatile uint16_t *c = (volatile uint16_t *)VDP1_VRAM(V1_WIPE);
        c[1] = (uint16_t)(to >> 3);
        c[6] = c[12] = (uint16_t)x0;                 /* A, D: left */
        c[8] = c[10] = (uint16_t)x1;                 /* B, C: right */
        c[7] = c[9] = (uint16_t)y0;                  /* A, B: top */
        c[11] = c[13] = (uint16_t)y1;                /* C, D: bottom */
}

/* ------------------------------------------------------------------------ */
/* From a frame to the screen                                               */
/* VDP1's two pictures change only when they are told to, so a list is drawn once, into the
 * one that is not on the screen, and stays there until it is shown:
 *   vblank starts      is the frame drawn (_show_if_done)? Then VDP2 gets its map, scroll table and
 *                      colours, and VDP1's pictures change as the vblank ends. If not, it is
 *                      asked once more near the vblank's end (video_vblank_end).
 *   two lines later    (video_draw_next) the old sprites are wiped from the picture that is free now,
 *                      so that this costs no time later; or a frame that waits is drawn at once.
 *   frame built        its list is drawn (video_publish_at).
 * One frame is drawn ahead at most. _due: the vblank a frame is for: the one after the field it
 * started in, + _delay, 0 or 1. If one comes too late the delay is 1 from then on: that
 * picture stays for one field more, and nothing else happens. When BACK_FIRST frames in a row were
 * ready a field early it gets 0 again (one frame is left out); each time that did not
 * last, more of them are asked for. */

/* start VDP1 in the picture that is not shown: what is there goes, then the list (lock held) */
static void
_v1_go(uint32_t to)
{
        const int32_t b = _back;
        int k;

        if (_dirty[b].y1 >= 0) {
                _wipe_then(_dirty[b].x0, _dirty[b].y0, _dirty[b].x1, _dirty[b].y1, to);
                _dirty[b].y1 = -1;
                to = V1_WIPE;
        }
        *(volatile uint16_t *)VDP1_VRAM(V1_JUMP + 2) = (uint16_t)(to >> 3);
        (void)*(volatile uint16_t *)VDP1_VRAM(V1_JUMP + 2);  /* (written before VDP1 starts) */
        VDP1_REG16(0x04) = 0x0001;                   /* PTMR: draw now */
        for (k = 0; k < 8; k++)                      /* (EDSR still says "done" for a moment) */
                (void)VDP1_REG16(0x10);
}

/* the next thing for VDP1, which is idle: draw a frame, or wipe (lock held) */
static void
_v1_next(void)
{
        if (_swap || _pending >= 0)
                return;
        if (_wait_n > 0) {
                int32_t h, k;
                for (;;) {
                        h = _wait[0];
                        for (k = 1; k < _wait_n; k++)
                                _wait[k - 1] = _wait[k];
                        _wait_n = _wait_n - 1;
                        /* (the one after it is for the next vblank too, or was: this one is left out) */
                        if (_wait_n == 0 || (int32_t)(_due[_wait[0]] - (_field + 1u)) > 0)
                                break;
                        video_skipped = video_skipped + 1;
                }
                _v1_go(V1_LIST(h));
                _dirty[_back].x0 = _slot[h].x0;
                _dirty[_back].y0 = _slot[h].y0;
                _dirty[_back].x1 = _slot[h].x1;
                _dirty[_back].y1 = _slot[h].y1;
                _pending = h;
                _wiping = 0;
        } else if (_dirty[_back].y1 >= 0) {
                _v1_go(V1_EMPTY);
                _wiping = 1;
        }
}

volatile uint32_t video_no_slot;
void
video_publish_at(uint32_t field)
{
        const int32_t b = _building;
        const uint32_t at = _scan_line();
        uint32_t k;
        int prompt;

        if (b < 0)
                return;
        for (k = 0; ; k++) {
                int n;
                _lock();
                if (_swap || _pending >= 0 || !_wiping || (VDP1_REG16(0x10) & 2) || k > 4000u)
                        break;                       /* (a wipe under way: its end first) */
                _unlock();
                for (n = 0; n < 40; n++)
                        __asm__ volatile ("nop");
        }
        /* in time for a delay of 0? */
        prompt = _field == field && (at >= 240u || at + _slot[b].lines < 238u);
        _building = -1;
        if (_delay > 0) {
                _early_run = prompt ? _early_run + 1 : 0;
                if (_early_run >= _back_need) {
                        /* back to 0: the frame before is for the next vblank, the one after this one for the vblank after */
                        _delay = 0;
                        _early_run = 0;
                        _on_time = 0;
                        _back_need = _back_need * 2 + 16 < BACK_MOST ? _back_need * 2 + 16 : BACK_MOST;
                        video_skipped = video_skipped + 1;
                        _unlock();
                        return;
                }
        }
        _due[b] = field + 1u + (uint32_t)_delay;
        _wait[_wait_n] = b;
        _wait_n = _wait_n + 1;
        _v1_next();
        _unlock();
}

/* ------------------------------------------------------------------------ */
/* VBLANK-IN                                                                */

/* VDP2 (and the colours) to the frame that VDP1's picture on the screen is of */
static void
_show_pending(void)
{
        const int32_t s = _pending;
        const slot_state_t *st = &_slot[s];
        volatile uint16_t *cram = (volatile uint16_t *)VDP2_CRAM_MODE_0_OFFSET(0, 0, 0);
        const uint32_t ls = LSTAB(s);
        const uint16_t mp = (uint16_t)(MAP_REG(s) | (MAP_REG(s) << 8));
        const uint16_t ap = (uint16_t)(ALT_REG(s) | (ALT_REG(s) << 8));
        int p, i;

        {
                const volatile uint16_t *c = SLOT_COL(s);
                for (p = 0; p < st->sets * 4; p++) {
                        /* (full width: 7 bits of colour, so sets 2 and 3 are behind 0 and 1) */
                        const int sp = SPR_CRAM + (_hires ? (p & 7) * 16 + (p >> 3) * 4 : p * 16);
                        for (i = 1; i < 4; i++) {
                                cram[p * 16 + i] = c[i];
                                cram[sp + i] = c[16 + i];
                        }
                        c += (p & 3) == 3 ? 20 : 4;     /* (the next palette, set) */
                }
        }
        if (!_alarm) {
                *(volatile uint16_t *)BACK_SCREEN = st->back;
                _back_from(st->back_tab ? BACK_TAB(s) : BACK_SCREEN, st->back_tab);
        }
        VDP2_REG16(0x040) = mp;                       /* MPABN0 */
        VDP2_REG16(0x042) = ap;                       /* MPCDN0: second map */
        VDP2_REG16(0x0A0) = (uint16_t)((ls >> 17) & 7);   /* LSTA0U */
        VDP2_REG16(0x0A2) = (uint16_t)((ls >> 1) & 0xFFFF);
        if (st->left_clip != _clip_shown) {
                if (_wide) {
                        /* window 0 grows over NES x 0-7: NBG0 and
                         * sprites hidden there (the back screen,
                         * the NES backdrop colour, shows) */
                        /* (window 0) */
                        VDP2_REG16(0x0D0) = (st->left_clip & 1) ? 0x0002 : 0; /* WCTLA: NBG0 W0 */
                        VDP2_REG16(0x0D4) = (st->left_clip & 2) ? 0x0200 : 0; /* WCTLC: sprite W0 */
                } else {
                        _text_column(4, st->left_clip ? 1 : ' ');
                }
                _clip_shown = st->left_clip;
        }
        if (_shown < 0)
                VDP2_REG16(0x020) = 0x0003;          /* BGON: NBG0 too: the game's first frame */
        _shown = s;
        _pending = -1;
        video_flips++;
}

/* The frame that VDP1 has drawn, on the screen as this vblank ends, if it is due and done (lock held) */
static void
_show_if_done(void)
{
        const int32_t s = _pending;
        int32_t k;

        if (s < 0 || (int32_t)(_due[s] - _field) > 0)
                return;
        if (!(VDP1_REG16(0x10) & 2) && _stuck < 6)       /* EDSR: CEF, the list's end was read */
                return;
        _stuck = 0;
        if (_due[s] != _field) {                     /* late */
                video_late = video_late + 1;
                _early_run = 0;
                if (_delay == 0) {
                        _delay = 1;
                        for (k = 0; k < _wait_n; k++)
                                _due[_wait[k]] = _due[_wait[k]] + 1u;
                }
        } else if (_delay == 0 && ++_on_time >= BACK_GOOD) {
                _back_need = BACK_FIRST;
        }
        _show_pending();
        VDP1_REG16(0x02) = 0x0003;                   /* FBCR: change, once, as the vblank ends */
        _back = _back ^ 1;
        _swap = 1;
        _shown_now = 1;
}

/* Master, near the end of the vblank (and early enough for the change): a frame that was not
 * quite done as it started may be now. */
void
video_vblank_end(void)
{
        if (!_game || _shown_now || !_lock_vblank())
                return;
        _show_if_done();
        _unlock();
}

/* Master, some lines into the vblank's end and after it. 0: still in the vblank, call again. */
int
video_draw_next(void)
{
        uint32_t n;
        if (!_game)
                return 1;
        if (VDP2_REG16(0x004) & 8)                   /* TVSTAT: VBLANK */
                return 0;
        /* VDP1's pictures change at the first horizontal blank after the flag goes out, not with it:
         * a list started before that would be drawn into the picture on the screen */
        for (n = 0; n < 400u && _scan_line() < 2u; n++) {
        }
        if (!_lock_vblank())
                return 1;
        if (_swap) {
                _swap = 0;
                _v1_next();
        }
        _unlock();
        return 1;
}

void
video_vblank(void)
{
        _field = _field + 1;
        if (!_game)
                return;
        if (!_lock_vblank())
                return;

        /* (video_draw_next did not come since the last vblank: never, but for a long
         * interrupt. At a game's start the first change is still to come: 2) */
        if (_swap) {
                _swap = _swap - 1;
                _v1_next();
        }
        _shown_now = 0;
        if (_pending >= 0 && !(VDP1_REG16(0x10) & 2))
                _stuck = _stuck + 1;
        _show_if_done();
        _unlock();
        if (_hires)
                _pages_again();
}
