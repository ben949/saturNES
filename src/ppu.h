/*
 * ppu.h - NES 2C02 PPU.
 *
 * Split into two halves so drawing can run on a second CPU:
 *
 *  - ppu_t (live state, CPU-side): registers, VRAM, OAM, loopy scroll
 *    registers, sprite 0 hit / overflow detection. At the start of each
 *    visible line it records that line's scroll/control state into a
 *    ppu_frame_t snapshot; at the start of vblank it copies VRAM, OAM, palette
 *    and the per-line sprite lists into the same snapshot.
 *
 *  - ppu_render_line(): a pure function that draws one line from a finished
 *    snapshot. On the Saturn it runs on the slave SH-2 while the master SH-2
 *    emulates the next frame.
 *
 * Output format (one line = PPU_LINE_BYTES bytes, 4-byte aligned):
 *   each byte is 32 + (palette << 2 | pixel) for the background (palettes
 *   0-3) and 48 + (palette << 2 | pixel) for sprites, i.e. an index into the
 *   frame's 32-entry NES palette offset by 32. The line holds 33 tiles from
 *   the coarse scroll position; the visible 256 pixels start at
 *   ppu_frame_fx(frame, line) (fine X), so the display applies fine X (VDP2
 *   line scroll on the Saturn). Bytes outside the visible window are 0.
 */
#ifndef PPU_H
#define PPU_H

#include <stdint.h>
#include "cpu6502.h"

#define PPU_LINE_BYTES 264
#define PPU_BG_BASE    32
#define PPU_SPR_BASE   48

#ifdef PPU_PAGE_4BPP
/* one decoded 1 KB pattern page: 64 tiles x 8 rows x 4 bytes, 4 bits a
 * pixel, leftmost pixel in the top bits (the Saturn's own cell format) */
#define PPU_PAGE_BYTES 2048
#else
#define PPU_PAGE_BYTES 4096            /* one decoded 1 KB pattern page */
#endif

typedef struct ppu_line_state {
    const uint8_t *dp[8];              /* decoded pattern pages for $0000-$1FFF */
    uint16_t v, t;
    uint8_t  x, ctrl, mask;
    uint8_t  nt_phys[4];
    uint8_t  mset;                     /* MMC2/4: bank set (ppu_frame_t.m2) of the
                                        * background's other bank (bit 7: FE) */
#ifndef PPU_NO_M2
    uint32_t fe[2];                    /* MMC2/4: nametable columns of this line's
                                        * quadrant (q of v) and the next (q ^ 1)
                                        * drawn with that other bank */
#endif
} ppu_line_state_t;
#ifdef PPU_NO_M2
#define LS_FE(ls, i) 0u
#else
#define LS_FE(ls, i) ((ls)->fe[i])
#endif

/* A decoded pattern page: 64 tiles x 8 rows x 8 pixels, one byte per pixel
 * (0-3). Pages live in a pool; the snapshot references them per line, so a
 * bank switch or CHR-RAM write never changes a frame already captured. */
typedef struct ppu_page {
    uint8_t *data;
    int32_t  key;                      /* CHR source page, or PPU_KEY_FREE */
    uint32_t last_used;                /* epoch it was last mapped */
    uint32_t created;                  /* epoch it was (re)made */
} ppu_page_t;

#define PPU_KEY_FREE  (-1)
#define PPU_KEY_RAM   0x10000          /* + page: CHR-RAM page */
#define PPU_MAX_ROM_PAGES 1024         /* 1 MB of CHR-ROM */

enum { PPU_MIRROR_SINGLE_A, PPU_MIRROR_SINGLE_B, PPU_MIRROR_VERTICAL, PPU_MIRROR_HORIZONTAL };

/* nametable memory: the 2 KB of CIRAM, then 1 KB pages a mapper may fill
 * from CHR ROM (J.Y. ROM nametables): nt_phys 0-1 CIRAM, 2-3 these */
#define PPU_NT_PAGES 4

/* Palettes of one frame: a game that turns rendering off on the way down the screen can
 * change them there (Micro Machines). n = 0: only ppu_frame_t.palette. Else a line
 * recorded with rendering on has pal[rec[line] - 1]. */
#define PPU_PALS 4
typedef struct ppu_pals {
    uint8_t n;
    uint8_t pal[PPU_PALS][32] __attribute__((aligned(4)));   /* (copied by words) */
} ppu_pals_t;

typedef struct ppu_frame {
    /* Line states are only recorded when something changed since the line
     * before (rec[line] = 1 + its palette, ppu_pals_t); ppu_frame_expand() fills in the others.
     * With rendering off (mask 0) x is the colour the line shows. */
    ppu_line_state_t line[240];
    uint8_t  rec[240] __attribute__((aligned(4)));
    uint8_t  ciram[PPU_NT_PAGES * 0x400] __attribute__((aligned(4)));
    uint32_t ciram_ver;        /* version of the nametables copied in */
    uint32_t cver[PPU_NT_PAGES * 32];   /* version of each 32-byte piece of ciram */
#ifndef PPU_NO_SW_RENDER
    uint32_t attr_rep[PPU_NT_PAGES][16][16];
#endif
    uint8_t  oam[256] __attribute__((aligned(4)));
    uint8_t  palette[32] __attribute__((aligned(4)));
    uint8_t  spr_ctrl;         /* $2000 at capture (sprite size for the lists) */
    struct ppu_pals *pals;     /* the palettes of a frame that changes them on the way down (0: not kept) */
#ifndef PPU_NO_SW_RENDER
    /* per-line sprite lists, built by the drawing side (ppu_frame_prepare) */
    uint8_t  spr_count[240] __attribute__((aligned(4)));
    uint8_t  spr[240][8] __attribute__((aligned(4)));
#endif
    /* MMC2/4: pattern pages of both banks of both halves, [set][half][FD/FE] */
    const uint8_t *m2[8][2][2][4];
    uint8_t  m2_count;
    /* MMC5: sprite pattern pages when sprites have their own banks; a line
     * whose mset has bit 6 set draws its sprites from spr_set[mset & 7] */
    uint8_t  spr_n;
    const uint8_t *spr_set[8][8];
} ppu_frame_t;

/* the pattern pages a line's sprites are drawn from */
static inline const uint8_t *const *ppu_line_spr(const ppu_frame_t *f, const ppu_line_state_t *ls)
{
    return (ls->mset & 0x40) ? f->spr_set[ls->mset & 7] : ls->dp;
}

typedef struct ppu {
    uint8_t  ctrl, mask, status, oam_addr;
    uint16_t v, t;
    uint8_t  x, w, read_buf, open_bus;

    uint8_t  oam[256] __attribute__((aligned(4)));
    uint8_t  palette[32] __attribute__((aligned(4)));
    uint8_t  ciram[PPU_NT_PAGES * 0x400] __attribute__((aligned(4)));
    uint32_t ciram_ver;        /* +1 on every nametable write; never goes back, across games too */
    uint32_t chunk_ver[PPU_NT_PAGES * 32]; /* ciram_ver of the last write to each 32 bytes */
    uint8_t *nt[4];            /* nametable pages (mirroring) */
    uint8_t  nt_phys[4];       /* which physical 1 KB page each slot maps to */
    uint8_t *chr[8];           /* raw 1 KB pattern pages (mapper-controlled) */
    int32_t  chr_key[8];       /* their source keys */
    const uint8_t *dpage[8];   /* decoded versions */
    uint8_t  chr_writable;
    uint8_t  oam_dirty;
    uint8_t  line_dirty;       /* state changed since the last recorded line */
    uint8_t  no_attr_rep;      /* frontend draws from ciram: skip copying attr_rep */
    uint8_t  nt2_ram;          /* nametable pages from 2 on that are RAM: 1 (MMC5 ExRAM), 2 (four screens) */
    /* MMC5 with 8x16 sprites: sprites have their own banks (spr_sep) */
    uint8_t  spr_sep;
    const uint8_t *sdpage[8];
    int32_t  spr_key[8];
    uint8_t  any_ovf;          /* some line has more than 8 sprites */

    /* decoded page pool (memory supplied by the frontend) */
    ppu_page_t *pool;
    int32_t  pool_count;
    uint32_t epoch;            /* advances at every frame capture */
    /* CHR-RAM writes: the page last written, while it stays this epoch's */
    uint8_t *cw_data;
    int32_t  cw_key;
    uint32_t cw_epoch;
    uint32_t chr_gen;          /* +1 whenever CHR mapping or decoded pages move */
    int16_t  rom_lookup[PPU_MAX_ROM_PAGES];   /* CHR-ROM page -> pool index */
    int16_t  ram_lookup[8];                   /* CHR-RAM page -> pool index */
    uint32_t pool_evictions, pool_overflows;  /* statistics */
    const uint8_t *chr_predec;                /* optional pre-decoded 4bpp CHR-ROM in Cart RAM */
    uint32_t chr_predec_pages;
    const uint8_t *chr_predec_lwram;          /* optional pre-decoded 4bpp CHR-ROM in LWRAM (r0M) */
    uint32_t chr_predec_lwram_pages;

    cpu6502_t *cpu;            /* for NMI */
    ppu_frame_t *snap;         /* snapshot being filled for this frame */

    /* Sprites per line (for the overflow flag), recounted when OAM changes */
    uint8_t  line_cnt[240] __attribute__((aligned(4)));
    uint8_t  pal_cur;          /* the palette in use, of snap->pals */
    uint8_t  pal_multi;        /* the frame before had more than one */

#ifndef PPU_NO_SW_RENDER
    /* Palette of every 16x16 block of each physical nametable as the
     * replicated output byte (32 + pal * 4) x 4; updated on attribute writes.
     * [page][block row 0-15][block column 0-15] */
    uint32_t attr_rep[PPU_NT_PAGES][16][16];
#endif

} ppu_t;

/* pool: count pages, each with data pointing at PPU_PAGE_BYTES of memory */
void    ppu_init(ppu_t *p, cpu6502_t *cpu, ppu_page_t *pool, int32_t count);
void    ppu_predecode_chr(ppu_t *p, const uint8_t *chr_rom, uint32_t chr_size,
                          uint8_t *dst, uint32_t dst_bytes);
void    ppu_predecode_chr_lwram(ppu_t *p, const uint8_t *chr_rom, uint32_t chr_size,
                                uint8_t *dst, uint32_t dst_bytes);
void    ppu_set_mirroring(ppu_t *p, int mode);       /* PPU_MIRROR_* */

/* PPU registers in the SH-2 core, without C (cpu6502_sh2.sx, _cpu_sh2_pw0 and
 * on): while ppu_fastw_on points here - vertical blank, or rendering off - the
 * core does these itself:
 *  - $2007 writes: CHR-RAM: raw[slot][v & $3FF] = value, the tile row decoded
 *    into dec[slot] (0: not this slot, C does it); nametables (games draw a
 *    whole new screen this way with rendering off, 1-2 KB a frame): nt[slot]
 *    and a new version number for its 32 bytes; palette; ROM: nothing. Then
 *    v += 1 or 32, open bus and *dirty set;
 *  - $2000, $2001, $2003, $2005, $2006 where they only change registers;
 *  - $2002 and $2007 reads.
 * nes.c arms it after a write it handled itself; anything that maps CHR or
 * nametables, ends the window or starts a frame turns it off. Offsets are
 * fixed: the core hard-codes them. */
typedef struct ppu_fastw {
    uint32_t cw_ok;                /*  0  1: dec[] filled, 2: CHR-ROM (writes do nothing) */
    uint32_t until;                /*  4  (C only) CPU cycle the window ends */
    ppu_t   *ppu;                  /*  8 */
    const uint32_t *spread;        /* 12  decode table (4 bpp rows) */
    uint8_t *dirty;                /* 16  &ppu->line_dirty */
    uint32_t gen;                  /* 20  (C only: ppu chr_gen when filled) */
    uint8_t *raw[8];               /* 24 */
    uint8_t *dec[8];               /* 56 */
    uint8_t *nt[4];                /* 88  0: not writable */
    uint32_t *nt_ver[4];           /* 104 chunk_ver of that page */
    uint32_t unused;               /* 120 */
    uint32_t *ver;                 /* 124 &ppu->ciram_ver */
    uint32_t chr_c;                /* 128 1: off when $2006 points v at CHR */
} ppu_fastw_t;
extern ppu_fastw_t *volatile ppu_fastw_on;
extern ppu_fastw_t ppu_fastw;
void ppu_fastw_arm(ppu_t *p, uint32_t until);
/* src[first] to src[end - 1] into the tile at v, as $2007 writes, while armed:
 * 0 if it cannot be done that way (nothing is changed then) */
int  ppu_fastw_tile(const uint8_t *src, int first, int end);
/* Up to n $2007 writes at once, while armed: src[0..] or (src 0) n times val.
 * Returns how many were done (0: not possible here; fewer than n: the end of
 * a page). The state is the same as after that many single writes. */
uint32_t ppu_fastw_run(const uint8_t *src, uint8_t val, uint32_t n);
/* Each of the 4 nametables to CIRAM page a, b, c, d (0 or 1) */
void    ppu_set_nt(ppu_t *p, int a, int b, int c, int d);  /* pages 0-3 */
void    ppu_map_spr(ppu_t *p, int slot, uint8_t *raw, int32_t key);   /* MMC5 sprite banks */
/* Rendering is about to be turned on or off within the picture: is there a new palette? */
void    ppu_pal_split(ppu_t *p);
uint8_t ppu_off_colour(const ppu_t *p);
void    ppu_rerecord_line(ppu_t *p, int line, uint16_t v);
void    ppu_nt_poke(ppu_t *p, int page, uint32_t off, uint8_t v);
void    ppu_load_nt(ppu_t *p, int page, const uint8_t *src);   /* fill page 2-3 (ROM) */
/* After a save state put back the PPU's registers, OAM, palette, nametables,
 * nt_phys and chr_key: rebuild what follows from them. CHR-RAM pages are
 * decoded again from raw (chr_ram) as they are mapped; the caller then maps
 * every slot again (ppu_map_chr with the restored keys). */
void    ppu_state_restored(ppu_t *p);
/* Map a raw 1 KB pattern page into slot 0-7. key: CHR-ROM page index, or
 * PPU_KEY_RAM + n for CHR-RAM page n. */
void    ppu_map_chr(ppu_t *p, int slot, uint8_t *raw, int32_t key);
/* The decoded page of a raw 1 KB pattern page (made if needed), kept alive
 * this frame, without mapping it */
const uint8_t *ppu_page(ppu_t *p, uint8_t *raw, int32_t key);

uint8_t ppu_read(ppu_t *p, uint16_t addr);           /* $2000-$3FFF */
void    ppu_write(ppu_t *p, uint16_t addr, uint8_t v);
void    ppu_oam_dma(ppu_t *p, const uint8_t *src256);

static inline int ppu_rendering(const ppu_t *p) { return (p->mask & 0x18) != 0; }
/* loopy fine/coarse Y step */
static inline uint16_t incr_y_v(uint16_t v)
{
    if ((v & 0x7000) != 0x7000)
        return (uint16_t)(v + 0x1000);
    {
        uint32_t y;
        v &= 0x0FFF;
        y = (v & 0x03E0) >> 5;
        if (y == 29) {
            y = 0;
            v ^= 0x0800;
        } else if (y == 31) {
            y = 0;
        } else {
            y++;
        }
        return (uint16_t)((v & ~0x03E0) | (y << 5));
    }
}

uint8_t ppu_spr_set_index(ppu_t *p, int line);   /* (MMC5 sprite banks: ppu_record_line) */
/* Record `line` from the registers and banks now (a line where something
 * changed), as ppu_begin_line does: for nes.c's one-line sync. On the SH-2
 * (big-endian) in whole words: v and t, then x, ctrl, mask, nt_phys[0], then
 * nt_phys[1-3], mset lie as in ppu_t (checked in ppu.c). */
static inline void ppu_record_line(ppu_t *p, int line)
{
    ppu_line_state_t *ls = &p->snap->line[line];
    const uint8_t mask = p->mask;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    uint32_t *d = (uint32_t *)(void *)ls;
    const uint32_t *s = (const uint32_t *)(const void *)p->dpage;
    const uint32_t np = *(const uint32_t *)(const void *)p->nt_phys;
    d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
    d[4] = s[4]; d[5] = s[5]; d[6] = s[6]; d[7] = s[7];
    d[8] = *(const uint32_t *)(const void *)&p->v;
    d[9] = ((uint32_t)p->x << 24) | ((uint32_t)p->ctrl << 16) |
           ((uint32_t)((mask & 0x18) ? mask : 0) << 8) | (np >> 24);
    d[10] = (np << 8) | (p->spr_sep ? ppu_spr_set_index(p, line) : 0u);
#ifndef PPU_NO_M2
    d[11] = 0;
    d[12] = 0;
#endif
#else
    int k;
    for (k = 0; k < 8; k++)
        ls->dp[k] = p->dpage[k];
    ls->v = p->v;
    ls->t = p->t;
    ls->x = p->x;
    ls->ctrl = p->ctrl;
    ls->mask = (mask & 0x18) ? mask : 0;
    for (k = 0; k < 4; k++)
        ls->nt_phys[k] = p->nt_phys[k];
#ifndef PPU_NO_M2
    ls->fe[0] = 0;
    ls->fe[1] = 0;
#endif
    ls->mset = p->spr_sep ? ppu_spr_set_index(p, line) : 0;
#endif
    p->snap->rec[line] = (uint8_t)(1u + p->pal_cur);
    p->line_dirty = 0;
}

/* CPU side, called by the frame loop. */
int     ppu_begin_line(ppu_t *p, int line);          /* records the line; returns sprite 0 hit X or -1 */
void    ppu_capture_frame(ppu_t *p);
/* First line >= from whose start could change $2002 (sprite 0 hit or
 * overflow found there); 240 if none before vblank. ahead: nothing that decides
 * where sprite 0 hits changes in that many lines (the CPU waits), so look there for it. */
uint32_t ppu_status_change_line(ppu_t *p, uint32_t from, uint32_t ahead);
extern uint8_t ppu_s0_row;
void    ppu_end_visible_line(ppu_t *p);
void    ppu_end_prerender_line(ppu_t *p);

/* Drawing side: call ppu_frame_prepare() once per captured frame, then
 * ppu_render_line() for each line. */
void    ppu_frame_prepare(ppu_frame_t *f);
/* Fill in the line states that were not recorded (ppu_frame_prepare does
 * this too). */
void    ppu_frame_expand(ppu_frame_t *f);
void    ppu_render_line(const ppu_frame_t *f, int line, uint8_t *dst);
int     ppu_frame_fx(const ppu_frame_t *f, int line);
int     ppu_palette_index(const ppu_frame_t *f, uint8_t out_byte);   /* NES colour, or -1 */

#endif
