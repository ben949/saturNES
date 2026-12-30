/*
 * nes.c - NES machine: memory map, controllers, OAM DMA, frame timing.
 *
 * Timing: NTSC, 262 lines x 341 PPU dots, 3 dots per CPU cycle.
 * The CPU runs in slices between PPU events (start of line, sprite 0 hit,
 * vblank set/clear), and each visible line's state is recorded at its start.
 */
#include "nes.h"

#include <stddef.h>

#if defined(__sh__) && !defined(NES_USE_C_CORE)
#define CPU_RUN cpu_run_sh2
#else
#define CPU_RUN cpu_run
#endif

/* 2C02 (NTSC) palette: the measured table most emulators use, from the
 * composite decode of a flat area of each colour. Rows are the four
 * brightness levels, columns the twelve hues plus grey/black. */
/* The 2C02's NTSC palette, decoded from its video signal (tools/gen_palette.py) */
#include "nes_palette.h"
const uint32_t *const nes_palette_rgb = nes_palette_888;

static void ppu_sync_slow(nes_t *n);
static void chr_early(nes_t *n, uint32_t line);
/* (at the end of the file) */
static uint32_t lines_ahead(const nes_t *n, uint32_t deadline);
#ifdef __sh__
static uint8_t z2_map_here(const nes_t *n);
static uint8_t z2_map;                       /* Zelda II: z2_map_run */
static void z2_map_run(nes_t *n, uint32_t deadline);
#endif
/* Code that runs at most now and then is made small (the image is nearly full) */
#define COLD_CODE _Pragma("GCC push_options") _Pragma("GCC optimize (\"Os\")")
#define COLD_END  _Pragma("GCC pop_options")
static void mmc5_timer(nes_t *n);
static void exp_log(nes_t *n, uint8_t code, uint8_t v);

/* CPU cycles from the start of line 0 to each line boundary, by leftover dots */
static int16_t line_off_tab[3][241];
static void init_line_off(void);
/* CPU cycle of line boundary b (0-240) of this frame */
static inline uint32_t bcycle(const nes_t *n, uint32_t b)
{
    return n->b_base + (uint32_t)(int32_t)n->b_off[b];
}
static inline void set_boundary(nes_t *n, uint32_t b)
{
    n->next_boundary = b;
    n->next_at = b <= 240u ? bcycle(n, b) : n->b_base + 0x40000000u;
}
/* CPU cycle of MMC3 scanline clock k (0-240) of this frame */
static inline uint32_t m3_at(const nes_t *n, uint32_t k)
{
    return k < 240u ? n->m3_base + (uint32_t)(int32_t)n->m3_off[k] : n->m3_last;
}

/* Bring the PPU up to the current CPU time. Usually there is nothing to do
 * (called before every PPU/mapper access), so check that inline. */
static inline void ppu_sync(nes_t *n)
{
    if ((int32_t)(n->cpu.cycles - n->next_at) >= 0 || n->hit_pending)
        ppu_sync_slow(n);
}
/* The same, where a game changing something on every line comes often
 * ($2002, $2005, $2006, MMC3's CHR banks): one line due after a change is
 * done by a short function (ppu_sync_line) */
static void ppu_sync_line(nes_t *n);
static inline void ppu_sync_hot(nes_t *n)
{
    if ((int32_t)(n->cpu.cycles - n->next_at) >= 0 || n->hit_pending) {
        if (n->ppu.line_dirty)
            ppu_sync_line(n);
        else
            ppu_sync_slow(n);
    }
}

/* ------------------------------------------------------------------------ */
/* Mappers                                                                  */

/* Map 16 KB PRG bank `bank` at $8000 (half 0) or $C000 (half 1). */
/* Host address of 8 KB PRG bank b (already masked), when pinned or not */
static inline const uint8_t *prg8_at(const nes_t *n, uint32_t b)
{
    if (n->pin_buf && b - n->pin_first < n->pin_count)
        return n->pin_buf + (b - n->pin_first) * 0x2000u;
    return n->prg + b * 0x2000u;
}

/* rmap entries [to, end) = the pages up to `b`, from the end down: a store and
 * an addition each (HIDE: GCC would work each address out from a constant in
 * memory instead). A multiple of 8 entries. */
static inline void map_down(uint8_t **end, uint8_t **to, const uint8_t *last)
{
#ifdef __sh__
#define HIDE(x) __asm__("" : "+r"(x))
#else
#define HIDE(x) (void)0
#endif
#define MAP1 *--m = b; b += step; HIDE(b);
    uint8_t **m = end, *b = (uint8_t *)last;
    int32_t step = -0x100;
    HIDE(step);
    do {
        MAP1 MAP1 MAP1 MAP1 MAP1 MAP1 MAP1 MAP1
        HIDE(m);
    } while (m != to);
#undef MAP1
#undef HIDE
}

static void map_prg16(nes_t *n, int half, uint32_t bank)
{
    const uint32_t b8 = (bank & n->prg16_mask) * 2u;
    const uint8_t *base = (n->pin_buf && b8 - n->pin_first < n->pin_count)
        ? prg8_at(n, b8) : n->prg + b8 * 0x2000u;
    uint8_t **map = &n->cpu.rmap[0x80 + half * 64];
    int p;
    const int was_joined = n->cpu.rmap[0xC0] == n->cpu.rmap[0xBF] + 256;
    if (map[0] == base)
        return;                              /* already mapped */
    map_down(map + 64, map, base + 0x3F00);
    /* Code regions of the SH-2 core for $8000-$FFFF: one when the two
     * halves are contiguous in host memory, else one per half. (Cheaper
     * than a full rebuild: games switch banks often.) */
    {
        uint16_t *t = n->cpu.region_tab;
        if (!n->cpu.sh2_rdirty) {
            const int joined = n->cpu.rmap[0xC0] == n->cpu.rmap[0xBF] + 256;
            const uint16_t lo = joined ? (0x80 | (0xFF << 8)) : (0x80 | (0xBF << 8));
            const uint16_t hi = joined ? (0x80 | (0xFF << 8)) : (0xC0 | (0xFF << 8));
            if (t[0x80] != lo || t[0xFF] != hi) {
                for (p = 0; p < 64; p++) {
                    t[0x80 + p] = lo;
                    t[0xC0 + p] = hi;
                }
            }
        }
        /* Re-check the code region the core is in, unless it is the other
         * half and stays apart (code in the fixed bank switching the other
         * one, as games do all the time: no need to leave the block) */
        {
            const uint32_t lo16 = 0x8000u + (uint32_t)half * 0x4000u;
            const int joined = n->cpu.rmap[0xC0] == n->cpu.rmap[0xBF] + 256;
            if (joined || was_joined ||
                (n->cpu.sh2_start < lo16 + 0x4000u && n->cpu.sh2_lim > lo16))
                n->cpu.sh2_lim = 0;
        }
    }
}

/* Map 4 KB CHR bank `bank` at $0000 (half 0) or $1000 (half 1). */
static void map_chr4(nes_t *n, int half, uint32_t bank)
{
    int s;
    if (n->chr_size) {
        for (s = 0; s < 4; s++) {
            uint32_t page = nes_chr_page(n, bank * 4 + (uint32_t)s + n->chr_outer);
            if (n->ppu.chr_key[half * 4 + s] == (int32_t)page && n->ppu.dpage[half * 4 + s])
                continue;                    /* already mapped */
            ppu_map_chr(&n->ppu, half * 4 + s, (uint8_t *)n->chr + page * 0x400u, (int32_t)page);
            n->chr_at = n->cpu.cycles;
        }
    } else {
        for (s = 0; s < 4; s++) {
            uint32_t page = ((bank & 1) * 4 + (uint32_t)s) & 7;
            if (n->ppu.chr_key[half * 4 + s] == PPU_KEY_RAM + (int32_t)page && n->ppu.dpage[half * 4 + s])
                continue;
            ppu_map_chr(&n->ppu, half * 4 + s, n->chr_ram + page * 0x400u, PPU_KEY_RAM + (int32_t)page);
            n->chr_at = n->cpu.cycles;
        }
    }
}

/* Code regions of $8000-$FFFF when it is four 8 KB pieces: runs of
 * pieces. The table is only rewritten when the runs change. */
#define SPAN(a, b) ((uint16_t)((0x80 + (a) * 32) | ((0x80 + (b) * 32 + 31) << 8)))

static void span_set(uint16_t *t, uint16_t v)
{
    int k;
    for (k = 0; k < 32; k++)
        t[k] = v;
}

static void prg_regions8(nes_t *n, int changed)
{
    uint16_t *const t = &n->cpu.region_tab[0x80];
    int moved = 0;
    if (n->cpu.sh2_rdirty)
        return;
    /* $8000 and $A000 are always runs of their own; only $C000-$FFFF (fixed
     * in MMC3 games) may be one run. So switching a piece (games do it all
     * the time) rewrites the table only where a run starts or stops. (Code
     * running across their ends just looks the region up again.) No shifts
     * by a variable here: the SH-2 has none (a library call each). */
    /* (every piece is checked, not only the changed ones: a run set up by
     * cpu_sh2_regions may join all four, and a run over a piece that just
     * changed would carry on into the wrong bank - Power Rangers III) */
    if (t[0] != SPAN(0, 0)) { span_set(t, SPAN(0, 0)); moved = 1; }
    if (t[32] != SPAN(1, 1)) { span_set(t + 32, SPAN(1, 1)); moved = 1; }
    if ((changed & 0xC) || (t[64] != SPAN(2, 2) && t[64] != SPAN(2, 3)) ||
        (t[96] != SPAN(3, 3) && t[96] != SPAN(2, 3))) {
        uint8_t **const m = &n->cpu.rmap[0x80];
        const int one = m[96] == m[64] + 0x2000;
        const uint16_t s2 = one ? SPAN(2, 3) : SPAN(2, 2), s3 = one ? SPAN(2, 3) : SPAN(3, 3);
        if (t[64] != s2) { span_set(t + 64, s2); moved = 1; }
        if (t[96] != s3) { span_set(t + 96, s3); moved = 1; }
    }
    /* re-check the code region if it changed or holds a remapped piece */
    if (!moved) {
        const uint32_t st = n->cpu.sh2_start, lim = n->cpu.sh2_lim;
        uint32_t lo = 0x8000u;
        int bit;
        for (bit = 1; bit < 16; bit <<= 1, lo += 0x2000u)
            if ((changed & bit) && st < lo + 0x2000u && lim > lo) {
                moved = 1;
                break;
            }
    }
    if (moved)
        n->cpu.sh2_lim = 0;
}

/* Map 8 KB PRG bank `bank` at $8000 + slot * $2000 (call prg_regions8 after). */
static int map_prg8(nes_t *n, int slot, uint32_t bank)
{
    const uint8_t *base = prg8_at(n, bank & n->prg8_mask);
    uint8_t **map = &n->cpu.rmap[0x80 + slot * 32];
    int p;
    if (map[0] == base)
        return 0;
    for (p = 0; p < 32; p += 4) {
        uint8_t *b = (uint8_t *)base + (p << 8);
        map[p] = b;
        map[p + 1] = b + 0x100;
        map[p + 2] = b + 0x200;
        map[p + 3] = b + 0x300;
    }
    return 1;
}

/* map_prg8 and prg_regions8 for one piece: what games do all the time
 * (Armadillo: 200 times in a frame that sets up a screen). The region table
 * stays as it is unless $C000/$E000 are involved or pieces were joined. */
static __attribute__((noinline)) void prg_switch(nes_t *n, int slot, uint32_t bank)
{
    const uint16_t *const t = &n->cpu.region_tab[0x80];
    if (!map_prg8(n, slot, bank))
        return;
    if (slot >= 2 || n->cpu.sh2_rdirty || t[0] != SPAN(0, 0) || t[32] != SPAN(1, 1)) {
        static const uint8_t bit[4] = { 1, 2, 4, 8 };
        prg_regions8(n, bit[slot]);
    } else {
        const uint32_t lo = slot ? 0xA000u : 0x8000u;
        if (n->cpu.sh2_start < lo + 0x2000u && n->cpu.sh2_lim > lo)
            n->cpu.sh2_lim = 0;              /* (code running from that piece) */
    }
}

/* Map 1 KB CHR bank `bank` at PPU $0000 + slot * $400. */
static void map_chr1(nes_t *n, int slot, uint32_t bank)
{
    if (n->chr_size) {
        const uint32_t page = nes_chr_page(n, bank + n->chr_outer);
        if (n->ppu.chr_key[slot] == (int32_t)page && n->ppu.dpage[slot])
            return;
        ppu_map_chr(&n->ppu, slot, (uint8_t *)n->chr + page * 0x400u, (int32_t)page);
    } else {
        const uint32_t page = bank & 7;
        if (n->ppu.chr_key[slot] == PPU_KEY_RAM + (int32_t)page && n->ppu.dpage[slot])
            return;
        ppu_map_chr(&n->ppu, slot, n->chr_ram + page * 0x400u, PPU_KEY_RAM + (int32_t)page);
    }
    n->chr_at = n->cpu.cycles;
}

/* ---- MMC3 (mapper 4) ---- */

#define MMC3_EVENTS 241                      /* clocks: lines 0-239 and 261 */

static void mmc3_prg(nes_t *n)
{
    const uint8_t *r = n->mmc3.r;
    const uint32_t last = n->prg8_mask;
    int ch = 0;
    if (n->mmc3.select & 0x40) {
        ch |= map_prg8(n, 0, last - 1);
        ch |= map_prg8(n, 2, r[6]) << 2;
    } else {
        ch |= map_prg8(n, 0, r[6]);
        ch |= map_prg8(n, 2, last - 1) << 2;
    }
    ch |= map_prg8(n, 1, r[7]) << 1;
    ch |= map_prg8(n, 3, last) << 3;
    if (ch)
        prg_regions8(n, ch);
}

static void mmc3_chr(nes_t *n)
{
    const uint8_t *r = n->mmc3.r;
    {
        const int x = (n->mmc3.select & 0x80) ? 4 : 0;   /* CHR A12 inversion */
        map_chr1(n, x + 0, r[0] & 0xFE);
        map_chr1(n, x + 1, r[0] | 1);
        map_chr1(n, x + 2, r[1] & 0xFE);
        map_chr1(n, x + 3, r[1] | 1);
        map_chr1(n, (x ^ 4) + 0, r[2]);
        map_chr1(n, (x ^ 4) + 1, r[3]);
        map_chr1(n, (x ^ 4) + 2, r[4]);
        map_chr1(n, (x ^ 4) + 3, r[5]);
    }
}

static void mmc3_apply(nes_t *n)
{
    mmc3_prg(n);
    mmc3_chr(n);
}

/* CPU cycle of scanline clock k of this frame (PPU dot 260 of the line). */
static uint32_t mmc3_clock_at(const nes_t *n, uint32_t k);

static uint32_t rambo_due(const nes_t *n, uint32_t need);
static uint32_t rambo_clocks(nes_t *n);
/* RAMBO-1 (64) with its counter on CPU cycles ($C001 bit 0) */
#define RAMBO_CYC(n) ((n)->mapper == 64 && ((n)->mx.irq_ctrl & 1))

/* Next IRQ time, if rendering stays as it is. */
static void mmc3_predict(nes_t *n)
{
    uint32_t k, need;
    n->mapper_irq_at = n->cpu.cycles + 0x40000000u;
    if (!n->mmc3.enabled)
        return;
    if (n->mmc3.counter == 0 || n->mmc3.reload) {
        uint32_t l = n->mmc3.latch;
        if (n->mapper == 64 && n->mmc3.reload && l)
            l |= 1u;
        if (!l && n->m3nec)
            return;                          /* (never gets from 1 to 0) */
        need = 1u + l;
    } else {
        need = n->mmc3.counter;
    }
    if (RAMBO_CYC(n)) {
        n->mapper_irq_at = rambo_due(n, need);
        return;
    }
    if (!ppu_rendering(&n->ppu))
        return;
    k = n->mmc3.next + need - 1;
    if (k < MMC3_EVENTS)
        n->mapper_irq_at = mmc3_clock_at(n, k);
}

/* Run the scanline counter up to now (all the clocks due at once: the
 * rendering state is the same for all of them). */
static void mmc3_catch_up(nes_t *n)
{
    const uint32_t now = n->cpu.cycles;
    uint32_t k = n->mmc3.next, r;
    uint8_t c = n->mmc3.counter;
    const uint8_t latch = n->mmc3.latch;
    /* a reload that gives 0 is an IRQ too, but not on the NEC chips
     * (NES 2.0 submapper 4): those want the step from 1 to 0 */
    const int zero = !n->m3nec;
    int irq = 0;

    while (k < MMC3_EVENTS && (int32_t)(now - m3_at(n, k)) >= 0) {
        if (++k < MMC3_EVENTS && (int32_t)(now - m3_at(n, k)) >= 0) {
            k++;                             /* two or more: maybe many lines */
            while (k + 8u < MMC3_EVENTS && (int32_t)(now - m3_at(n, k + 8u)) >= 0)
                k += 8;
        } else
            break;
    }
    r = k - n->mmc3.next;
    n->mmc3.next = (uint8_t)k;
    if (RAMBO_CYC(n))
        r = rambo_clocks(n);
    else if (!ppu_rendering(&n->ppu))
        return;
    if (!r)
        return;
    /* first clock: a pending reload */
    if (c == 0 || n->mmc3.reload) {
        c = latch;
        if (n->mapper == 64 && n->mmc3.reload && c)
            c |= 1;
        n->mmc3.reload = 0;
        if (c == 0)
            irq = zero;
    } else {
        if (--c == 0)
            irq = 1;
    }
    r--;
    while (r) {
        if (c == 0) {
            c = latch;                       /* reload */
            r--;
            if (c == 0) {
                irq |= zero;
                break;                       /* (and so on) */
            }
        } else {
            const uint32_t d = (r < c) ? r : c;
            c = (uint8_t)(c - d);
            r -= d;
            if (c == 0)
                irq = 1;
        }
    }
    n->mmc3.counter = c;
    if (irq && n->mmc3.enabled) {
        cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 1);
    }
}

/* The scanline counter's registers: 0 latch ($C000), 1 reload ($C001),
 * 2 disable + acknowledge ($E000), 3 enable ($E001). Also used by the
 * boards with an MMC3-like counter (48, 64, 118). */
static void mmc3_irq_write(nes_t *n, uint32_t reg, uint8_t v)
{
    mmc3_catch_up(n);                        /* clocks so far used the old values */
    switch (reg) {
    case 0: n->mmc3.latch = v; break;
    case 1: n->mmc3.counter = 0; n->mmc3.reload = 1; break;
    case 2:
        n->mmc3.enabled = 0;
        cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
        break;
    default: n->mmc3.enabled = 1; break;
    }
    {
        const uint32_t was = n->mapper_irq_at;
        mmc3_predict(n);
        /* an IRQ now due sooner than the run in progress was told: stop
         * the run after this write, so that it is taken on time */
        if (n->mapper_irq_at != was && (int32_t)(n->mapper_irq_at - was) < 0)
            n->cpu.sh2_loop = 2;
    }
}

static void mmc3_write(nes_t *n, uint16_t a, uint8_t v)
{
    switch (a & 0xE001) {
    case 0x8000: {
        const uint8_t old = n->mmc3.select;
        n->mmc3.select = v;
        if ((old ^ v) & 0x40)
            mmc3_prg(n);
        if ((old ^ v) & 0x80) {
            ppu_sync(n);
            mmc3_chr(n);
        }
        return;
    }
    case 0x8001: {
        const int k = n->mmc3.select & 7;
        if (n->mmc3.r[k] == v)
            return;                          /* (games rewrite banks a lot) */
        n->mmc3.r[k] = v;
        if (k >= 6) {                        /* only the piece it names */
            const int slot = (k == 7) ? 1 : ((n->mmc3.select & 0x40) ? 2 : 0);
            prg_switch(n, slot, v);
        } else {
            const int x = (n->mmc3.select & 0x80) ? 4 : 0;
            ppu_sync_hot(n);
            if (k < 2) {
                map_chr1(n, x + k * 2, v & 0xFE);
                map_chr1(n, x + k * 2 + 1, v | 1);
            } else {
                map_chr1(n, (x ^ 4) + k - 2, v);
            }
        }
        return;
    }
    case 0xA000:
        n->x2.mir116[1] = v;
        if (!n->mmc3.four_screen) {
            ppu_sync(n);
            ppu_set_mirroring(&n->ppu, (v & 1) ? PPU_MIRROR_HORIZONTAL : PPU_MIRROR_VERTICAL);
        }
        return;
    case 0xA001:
        return;                              /* PRG RAM protect: ignored */
    }
    mmc3_irq_write(n, (uint32_t)(((a >> 13) & 1) << 1 | (a & 1)), v);
}

#define MMC1_PRG 1
#define MMC1_CHR 2
#define MMC1_ALL 3

static void mmc1_apply(nes_t *n, int what)
{
    const uint8_t ctrl = n->mmc1.ctrl;
    const uint32_t outer = (n->prg_size >= 0x80000u) ? (n->mmc1.chr0 & 0x10) : 0;   /* SUROM */
    /* (116 in MMC1 mode: the value counts 8 KB banks, so a 16 KB bank is
     * half of it; Somari's bank-switch code runs on across a mode change
     * only that way) */
    const uint32_t bank = ((n->mapper == 116 && n->huang8k) ? (uint32_t)(n->mmc1.prg >> 1) : (n->mmc1.prg & 0x0Fu)) | outer;

    if (what == MMC1_ALL)
        ppu_set_mirroring(&n->ppu, ctrl & 3);   /* 0/1 single-screen, 2 vertical, 3 horizontal */

    if (n->mapper == 1 && n->sub_mapper == 5) {  /* SEROM, SHROM: 32 KB, no PRG banks */
        map_prg16(n, 0, 0);
        map_prg16(n, 1, 1);
    } else if (what & MMC1_PRG) switch ((ctrl >> 2) & 3) {
    case 0:
    case 1:                                  /* 32 KB */
        map_prg16(n, 0, bank & ~1u);
        map_prg16(n, 1, bank | 1u);
        break;
    case 2:                                  /* first bank fixed at $8000 */
        map_prg16(n, 0, outer);
        map_prg16(n, 1, bank);
        break;
    default:                                 /* last bank fixed at $C000 */
        map_prg16(n, 0, bank);
        map_prg16(n, 1, outer | 0x0F);
        break;
    }

    if (!(what & MMC1_CHR))
        return;
    if (ctrl & 0x10) {                       /* two 4 KB CHR banks */
        map_chr4(n, 0, n->mmc1.chr0);
        map_chr4(n, 1, n->mmc1.chr1);
    } else {                                 /* one 8 KB CHR bank */
        map_chr4(n, 0, n->mmc1.chr0 & 0x1E);
        map_chr4(n, 1, (n->mmc1.chr0 & 0x1E) | 1);
    }
}

#ifdef __sh__
/* The core's (.Lm1_last): the last of the five writes to $E000. No PPU sync and no
 * time needed, as in mmc1_write. */
static nes_t *m1_nes;
void nes_mmc1_prg(uint32_t v)
{
    nes_t *const n = m1_nes;
    const uint8_t bank = (uint8_t)(n->mmc1.shift | (v & 1) << 4);
    n->mmc1.shift = 0;
    n->mmc1.count = 0;
    if (bank == n->mmc1.prg)
        return;
    n->mmc1.prg = bank;
    if ((n->mmc1.ctrl & 0x0C) == 0x0C && n->prg_size < 0x80000u)
        map_prg16(n, 0, bank & 0x0Fu);       /* ($C000 stays) */
    else
        mmc1_apply(n, MMC1_PRG);
}
#endif

static void mmc1_write(nes_t *n, uint16_t a, uint8_t v)
{
    /* Writes on consecutive cycles (the dummy write of a read-modify-write
     * instruction) are ignored. Both CPU cores report the same cycle stamp
     * for every write of one instruction. */
    const uint32_t now = n->cpu.cycles;
    const int consecutive = (now == n->mmc1.last_write);
    n->mmc1.last_write = now;
    if (consecutive && !(v & 0x80))          /* (a reset counts always) */
        return;

    if (v & 0x80) {
        n->mmc1.shift = 0;
        n->mmc1.count = 0;
        n->mmc1.ctrl |= 0x0C;                /* PRG only: the PPU needs no sync */
        mmc1_apply(n, MMC1_PRG);
        return;
    }
    n->mmc1.shift |= (uint8_t)((v & 1) << n->mmc1.count);
    if (++n->mmc1.count < 5)
        return;
    {
        int what;
        const uint32_t r = (a >> 13) & 3;
        const uint8_t old = r == 0 ? n->mmc1.ctrl : r == 1 ? n->mmc1.chr0
                          : r == 2 ? n->mmc1.chr1 : n->mmc1.prg;
        if (n->mmc1.shift == old) {          /* (the same value again) */
            n->mmc1.shift = 0;
            n->mmc1.count = 0;
            return;
        }
        switch (r) {
        case 0: n->mmc1.ctrl = n->mmc1.shift; what = MMC1_ALL; break;
        /* CHR bank 0 also carries the SUROM PRG half select */
        case 1: n->mmc1.chr0 = n->mmc1.shift; what = (n->prg_size >= 0x80000u) ? MMC1_ALL : MMC1_CHR; break;
        case 2: n->mmc1.chr1 = n->mmc1.shift; what = MMC1_CHR; break;
        default: n->mmc1.prg = n->mmc1.shift; what = MMC1_PRG; break;
        }
        n->mmc1.shift = 0;
        n->mmc1.count = 0;
        if (what != MMC1_PRG)                /* PRG banks do not touch the PPU */
            ppu_sync(n);                     /* changes affect lines from now on */
        mmc1_apply(n, what);
    }
}

/* ---- Sunsoft FME-7 (mapper 69) ---- */

#define IRQ_FAR 0x40000000u

/* the 16-bit counter now (it counts down every CPU cycle while on) */
static void fme7_catch_up(nes_t *n)
{
    const uint32_t now = n->cpu.cycles;
    if (n->mx.irq_ctrl & 0x80)
        n->mx.count16 = (uint16_t)(n->mx.count16 - (now - n->mx.t0));
    n->mx.t0 = now;
}

/* When the counter next goes from 0 to $FFFF (an IRQ, if enabled). A
 * change that brings it closer stops the CPU's run (run_to looks again). */
static __attribute__((noinline)) void timer_set(nes_t *n, uint32_t at)
{
    const uint32_t was = n->mapper_irq_at;
    n->mapper_irq_at = at;
    if ((int32_t)(at - was) < 0)
        n->cpu.sh2_loop = 2;
}

static void fme7_schedule(nes_t *n)
{
    if ((n->mx.irq_ctrl & 0x81) == 0x81)
        timer_set(n, n->mx.t0 + (uint32_t)n->mx.count16 + 1u);
    else
        timer_set(n, n->cpu.cycles + IRQ_FAR);
}

static void fme7_prg(nes_t *n)
{
    int ch = 0, k;
    for (k = 0; k < 3; k++)
        ch |= map_prg8(n, k, n->mx.r[9 + k] & 0x3F) << k;
    ch |= map_prg8(n, 3, n->prg8_mask) << 3;
    if (ch)
        prg_regions8(n, ch);
}

/* $6000-$7FFF: a PRG ROM bank, or the save RAM */
static void fme7_low(nes_t *n)
{
    const uint8_t v = n->mx.r[8];
    int p;
    if (v & 0x40) {
        for (p = 0x60; p < 0x80; p++)
            n->cpu.rmap[p] = n->cpu.wmap[p] = n->wram + ((p - 0x60) << 8);
    } else {
        const uint8_t *base = prg8_at(n, v & 0x3F & n->prg8_mask);
        for (p = 0x60; p < 0x80; p++) {
            n->cpu.rmap[p] = (uint8_t *)base + ((p - 0x60) << 8);
            n->cpu.wmap[p] = 0;
        }
    }
    cpu_map_changed(&n->cpu);
}

static void fme7_write(nes_t *n, uint16_t a, uint8_t v)
{
    if (a < 0xA000) {
        n->mx.cmd = v & 15;
        return;
    }
    if (a >= 0xC000)
        return;                              /* (5B sound: not emulated) */
    switch (n->mx.cmd) {
    case 8:
        n->mx.r[8] = v;
        fme7_low(n);
        break;
    case 9: case 10: case 11:
        n->mx.r[n->mx.cmd] = v;
        prg_switch(n, n->mx.cmd - 9, v & 0x3F);
        break;
    case 12: {
        static const uint8_t mir[4] = { PPU_MIRROR_VERTICAL, PPU_MIRROR_HORIZONTAL,
                                        PPU_MIRROR_SINGLE_A, PPU_MIRROR_SINGLE_B };
        ppu_sync(n);
        n->mx.r[12] = v;
        ppu_set_mirroring(&n->ppu, mir[v & 3]);
        break;
    }
    case 13:
        fme7_catch_up(n);
        n->mx.irq_ctrl = v;
        cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);   /* (any write acknowledges) */
        fme7_schedule(n);
        break;
    case 14:
    case 15:
        fme7_catch_up(n);
        if (n->mx.cmd == 14)
            n->mx.count16 = (uint16_t)((n->mx.count16 & 0xFF00) | v);
        else
            n->mx.count16 = (uint16_t)((n->mx.count16 & 0x00FF) | (v << 8));
        fme7_schedule(n);
        break;
    default:                                 /* 0-7: 1 KB CHR banks */
        if (n->mx.r[n->mx.cmd] == v)
            break;                           /* (the same bank again) */
        ppu_sync(n);
        n->mx.r[n->mx.cmd] = v;
        map_chr1(n, n->mx.cmd, v);
        break;
    }
}

/* ---- Konami VRC2 / VRC4 (mappers 21, 22, 23, 25) ---- */

/* Register number 0-3 within $x000: the boards wire the chip's two address
 * inputs to different CPU address lines (each mapper number covers two
 * boards, which never use each other's lines). */
static uint32_t vrc_index(const nes_t *n, uint16_t a)
{
    uint32_t a0, a1;
    switch (n->mapper) {
    case 21: a0 = (a >> 1) | (a >> 6); a1 = (a >> 2) | (a >> 7); break;
    case 22: a0 = a >> 1; a1 = a; break;
    case 25: a0 = (a >> 1) | (a >> 3); a1 = a | (a >> 2); break;
    default: a0 = a | (a >> 2); a1 = (a >> 1) | (a >> 3); break;   /* 23 */
    }
    return (a0 & 1) | ((a1 & 1) << 1);
}

static void vrc_prg(nes_t *n)
{
    const uint32_t last = n->prg8_mask;
    int ch = 0;
    if (n->mx.mode & 2) {
        ch |= map_prg8(n, 0, last - 1);
        ch |= map_prg8(n, 2, n->mx.prg[0]) << 2;
    } else {
        ch |= map_prg8(n, 0, n->mx.prg[0]);
        ch |= map_prg8(n, 2, last - 1) << 2;
    }
    ch |= map_prg8(n, 1, n->mx.prg[1]) << 1;
    ch |= map_prg8(n, 3, last) << 3;
    if (ch)
        prg_regions8(n, ch);
}

static void vrc_chr(nes_t *n, int k)
{
    uint32_t b = n->mx.chr_lo[k] | ((uint32_t)n->mx.chr_hi[k] << 4);
    if (n->mapper == 22)
        b >>= 1;                             /* VRC2a: 1 KB banks in units of 2 KB */
    map_chr1(n, k, b);
}

/* VRC4 IRQ: an 8-bit counter counting up to $FF, then reloading from the
 * latch with an IRQ. Clocked every CPU cycle, or (scanline mode) by a
 * prescaler that takes 3 off 341 a cycle: 113 2/3 cycles a clock. */
static void vrc_clock(nes_t *n, uint32_t k)
{
    const uint32_t to_ff = 0x100u - n->mx.irq_count;
    if (k < to_ff) {
        n->mx.irq_count = (uint8_t)(n->mx.irq_count + k);
        return;
    }
    k -= to_ff;
    n->mx.irq_count = n->mx.irq_latch;
    cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 1);
    k %= 0x100u - n->mx.irq_latch;
    n->mx.irq_count = (uint8_t)(n->mx.irq_count + k);
}

static void vrc_catch_up(nes_t *n)
{
    const uint32_t now = n->cpu.cycles, c = now - n->mx.t0;
    n->mx.t0 = now;
    if (!(n->mx.irq_ctrl & 2) || !c)
        return;
    if (n->mx.irq_ctrl & 4) {
        vrc_clock(n, c);
    } else {
        const uint32_t used = 3u * c, p = (uint32_t)n->mx.presc;
        if (used >= p) {
            const uint32_t k = 1u + (used - p) / 341u;
            n->mx.presc = (int16_t)(p + 341u * k - used);   /* (1-341) */
            vrc_clock(n, k);
        } else {
            n->mx.presc = (int16_t)(p - used);
        }
    }
}

/* A timer IRQ comes this many cycles after the counter says so: the write that
 * starts the counter has the time of its instruction's start here (the 6502
 * writes 3 cycles later), and the 6502 takes an IRQ only after an instruction
 * that ends 2 cycles after it came. Without it every handler that starts the
 * timer for the next split adds 5 cycles, and the third split of Lagrange
 * Point's text screen came 15 too early. The counter itself (t0) is not late. */
#define IRQ_LATE 5u

static void vrc_schedule(nes_t *n)
{
    if (n->mx.irq_ctrl & 2) {
        const uint32_t k = 0x100u - n->mx.irq_count;      /* clocks to the IRQ */
        const uint32_t c = (n->mx.irq_ctrl & 4) ? k
            : ((uint32_t)n->mx.presc + 341u * (k - 1u) + 2u) / 3u;
        timer_set(n, n->mx.t0 + c + IRQ_LATE);
    } else {
        timer_set(n, n->cpu.cycles + IRQ_FAR);
    }
}

static void vrc_write(nes_t *n, uint16_t a, uint8_t v)
{
    const uint32_t i = vrc_index(n, a);
    switch (a & 0xF000) {
    case 0x8000:
        /* (Wai Wai World 2 switches ~350 times a frame: only the one
         * 8 KB piece this register moves is mapped again) */
        n->mx.prg[0] = v & 0x1F;
        prg_switch(n, (n->mx.mode & 2) ? 2 : 0, n->mx.prg[0]);
        break;
    case 0x9000:
        if (n->vrc == 4 && i == 2) {         /* PRG swap mode */
            n->mx.mode = v;
            vrc_prg(n);
        } else if (n->vrc == 2 || i == 0 || i == 1) {
            static const uint8_t mir[4] = { PPU_MIRROR_VERTICAL, PPU_MIRROR_HORIZONTAL,
                                            PPU_MIRROR_SINGLE_A, PPU_MIRROR_SINGLE_B };
            n->x2.mir116[0] = v;
            ppu_sync(n);
            ppu_set_mirroring(&n->ppu, mir[v & (n->vrc == 2 ? 1 : 3)]);
        }
        break;
    case 0xA000:
        n->mx.prg[1] = v & 0x1F;
        prg_switch(n, 1, n->mx.prg[1]);
        break;
    case 0xF000:
        if (n->vrc != 4)
            break;
        if (i < 2) {                         /* latch, a nibble at a time */
            n->mx.irq_latch = (uint8_t)(i ? (n->mx.irq_latch & 0x0F) | (v << 4)
                                          : (n->mx.irq_latch & 0xF0) | (v & 15));
            break;
        }
        vrc_catch_up(n);
        if (i == 2) {
            n->mx.irq_ctrl = v & 7;
            if (v & 2) {
                n->mx.irq_count = n->mx.irq_latch;
                n->mx.presc = 341;
            }
        } else {                             /* acknowledge: E = A */
            n->mx.irq_ctrl = (uint8_t)((n->mx.irq_ctrl & ~2) | ((n->mx.irq_ctrl & 1) << 1));
        }
        cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
        vrc_schedule(n);
        break;
    default: {                               /* $B000-$E003: CHR */
        const int k = (int)(((a >> 12) - 0xB) * 2 + (i >> 1));
        if ((i & 1) ? n->mx.chr_hi[k] == (v & 0x1F) : n->mx.chr_lo[k] == (v & 15))
            break;                           /* (the same bank again) */
        if (i & 1)
            n->mx.chr_hi[k] = v & 0x1F;
        else
            n->mx.chr_lo[k] = v & 15;
        ppu_sync(n);
        vrc_chr(n, k);
        break;
    }
    }
}

/* ---- Konami VRC6 (24: VRC6a, 26: VRC6b, A0/A1 swapped) ----
 * $8000 16 KB PRG, $C000 8 KB PRG, $E000 fixed last; $B003 mirroring (the
 * commercial games' banking mode 0: R0-R7 are the eight 1 KB CHR banks);
 * $D000-$E003 CHR; $F000-$F002 the VRC IRQ; $9000-$B002 sound (logged). */
static void vrc6_prg(nes_t *n)
{
    const uint32_t b = (uint32_t)(n->mx.prg[0] & 15) * 2u;
    int ch = map_prg8(n, 0, b) | map_prg8(n, 1, b + 1) << 1 | map_prg8(n, 2, n->mx.prg[1] & 0x1F) << 2;
    if (ch)
        prg_regions8(n, ch);
}

static __attribute__((noinline)) void vrc6_write(nes_t *n, uint16_t a, uint8_t v)
{
    uint32_t i = a & 3u;
    if (n->mapper == 26)
        i = ((i & 1u) << 1) | (i >> 1);
    switch (a & 0xF000) {
    case 0x8000:
        n->mx.prg[0] = v;
        vrc6_prg(n);
        break;
    case 0xC000:
        n->mx.prg[1] = v;
        prg_switch(n, 2, v & 0x1Fu);
        break;
    case 0x9000: case 0xA000:
        exp_log(n, (uint8_t)(APU_EXP_VRC6 + ((a >> 12) - 9u) * 4u + i), v);
        break;
    case 0xB000:
        if (i < 3) {
            exp_log(n, (uint8_t)(APU_EXP_VRC6 + 8u + i), v);
        } else if (v != n->mx.mode) {
            static const uint8_t mir[4] = { PPU_MIRROR_VERTICAL, PPU_MIRROR_HORIZONTAL,
                                            PPU_MIRROR_SINGLE_A, PPU_MIRROR_SINGLE_B };
            n->mx.mode = v;
            ppu_sync(n);
            ppu_set_mirroring(&n->ppu, mir[(v >> 2) & 3]);
        }
        break;
    case 0xD000: case 0xE000: {
        const uint32_t k = ((a >> 12) - 0xDu) * 4u + i;
        if (n->mx.r[k] == v)
            break;
        n->mx.r[k] = v;
        ppu_sync(n);
        map_chr1(n, (int)k, v);
        break;
    }
    case 0xF000:
        vrc_catch_up(n);
        if (i == 0) {
            n->mx.irq_latch = v;
        } else if (i == 1) {
            n->mx.irq_ctrl = v & 7;
            if (v & 2) {
                n->mx.irq_count = n->mx.irq_latch;
                n->mx.presc = 341;
            }
            cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
        } else if (i == 2) {                 /* acknowledge: E = A */
            n->mx.irq_ctrl = (uint8_t)((n->mx.irq_ctrl & ~2) | ((n->mx.irq_ctrl & 1) << 1));
            cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
        }
        vrc_schedule(n);
        break;
    default: break;
    }
}

/* ---- Konami VRC7 (mapper 85) ----
 * Three switched 8 KB PRG banks, eight 1 KB CHR banks (Lagrange Point: RAM),
 * the VRC IRQ, and an FM sound chip behind two ports. The second register of
 * each pair is at +$10 on VRC7a (Lagrange Point, submapper 2) and at +$08 on
 * VRC7b (Tiny Toon Adventures 2, submapper 1); without a submapper both. */
static void vrc7_init(nes_t *n)
{
    int k;
    n->mx.prg[0] = 0; n->mx.prg[1] = 1; n->mx.latch[0] = 2;
    if (map_prg8(n, 0, 0) | map_prg8(n, 1, 1) | map_prg8(n, 2, 2) | map_prg8(n, 3, n->prg8_mask))
        prg_regions8(n, 15);
    for (k = 0; k < 8; k++) {
        n->mx.r[k] = (uint8_t)k;
        map_chr1(n, k, (uint32_t)k);
    }
    n->mx.mode = 0;
    ppu_set_mirroring(&n->ppu, PPU_MIRROR_VERTICAL);
    n->mx.t0 = n->cpu.cycles;
    vrc_schedule(n);
}

/* A state was loaded: the sound logic is told every register again (the key
 * registers last: they start the notes). */
static void vrc7_sound_again(nes_t *n)
{
    uint32_t r;
    exp_log(n, APU_EXP_VRC7_RST, 0);
    for (r = 0; r < 8; r++)
        exp_log(n, (uint8_t)(APU_EXP_VRC7 + r), n->v7.reg[r]);
    for (r = 0; r < 6; r++) {
        exp_log(n, (uint8_t)(APU_EXP_VRC7 + 0x10 + r), n->v7.reg[0x10 + r]);
        exp_log(n, (uint8_t)(APU_EXP_VRC7 + 0x30 + r), n->v7.reg[0x30 + r]);
        exp_log(n, (uint8_t)(APU_EXP_VRC7 + 0x20 + r), n->v7.reg[0x20 + r]);
    }
}

static __attribute__((noinline)) void vrc7_write(nes_t *n, uint16_t a, uint8_t v)
{
    const uint32_t second = (a & (n->sub_mapper == 1 ? 0x08u : n->sub_mapper == 2 ? 0x10u : 0x18u)) != 0;
    switch (a & 0xF000) {
    case 0x8000:
        n->mx.prg[second] = v;
        prg_switch(n, (int)second, v & 0x3Fu);
        break;
    case 0x9000:
        if (!second) {
            n->mx.latch[0] = v;
            prg_switch(n, 2, v & 0x3Fu);
        } else if (n->mx.mode & 0x40) {
            break;                           /* (sound held in reset) */
        } else if (a & 0x20) {
            const uint8_t r = n->v7.sel;
            n->v7.reg[r] = v;
            exp_log(n, (uint8_t)(APU_EXP_VRC7 + r), v);
        } else {
            n->v7.sel = v & 0x3F;
        }
        break;
    case 0xA000: case 0xB000: case 0xC000: case 0xD000: {
        const uint32_t k = ((a >> 12) - 0xAu) * 2u + second;
        if (n->mx.r[k] == v)
            break;
        n->mx.r[k] = v;
        ppu_sync(n);
        map_chr1(n, (int)k, v);
        break;
    }
    case 0xE000:
        if (second) {
            vrc_catch_up(n);
            n->mx.irq_latch = v;
        } else if (v != n->mx.mode) {
            static const uint8_t mir[4] = { PPU_MIRROR_VERTICAL, PPU_MIRROR_HORIZONTAL,
                                            PPU_MIRROR_SINGLE_A, PPU_MIRROR_SINGLE_B };
            if (v & ~n->mx.mode & 0x40) {    /* sound off, its registers cleared */
                uint32_t r;
                for (r = 0; r < sizeof n->v7.reg; r++)
                    n->v7.reg[r] = 0;
                exp_log(n, APU_EXP_VRC7_RST, 0);
            }
            if ((v ^ n->mx.mode) & 3) {
                ppu_sync(n);
                ppu_set_mirroring(&n->ppu, mir[v & 3]);
            }
            n->mx.mode = v;                  /* (bit 7, RAM enable: always on) */
        }
        break;
    case 0xF000:
        vrc_catch_up(n);
        if (!second) {
            n->mx.irq_ctrl = v & 7;
            if (v & 2) {
                n->mx.irq_count = n->mx.irq_latch;
                n->mx.presc = 341;
            }
        } else {                             /* acknowledge: E = A */
            n->mx.irq_ctrl = (uint8_t)((n->mx.irq_ctrl & ~2) | ((n->mx.irq_ctrl & 1) << 1));
        }
        cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
        vrc_schedule(n);
        break;
    default: break;
    }
}

static void vrc6_init(nes_t *n)
{
    int k;
    n->mx.prg[0] = 0;
    n->mx.prg[1] = 2;
    vrc6_prg(n);
    if (map_prg8(n, 3, n->prg8_mask))
        prg_regions8(n, 8);
    for (k = 0; k < 8; k++) {
        n->mx.r[k] = (uint8_t)k;
        map_chr1(n, k, (uint32_t)k);
    }
    n->mx.mode = 0x20;
    ppu_set_mirroring(&n->ppu, PPU_MIRROR_VERTICAL);
    n->mx.t0 = n->cpu.cycles;
    vrc_schedule(n);
}

/* ---- Nintendo MMC5 (mapper 5) ----
 * PRG in 32/16/8 KB modes ($5100, $5113-$5117; ROM only: a RAM select in
 * $8000-$DFFF is not supported), CHR in 8/4/2/1 KB modes from two register
 * sets ($5101, $5120-$512B, $5130), nametables per quadrant from CIRAM, ExRAM
 * (nametable page 2) or the fill tile (page 3) ($5104-$5107), the scanline
 * IRQ ($5203/$5204, at the start of the target line), the multiplier
 * ($5205/$5206) and the two pulses ($5000-$5015, logged). Not done: extended
 * attributes (ExRAM mode 1), the vertical split ($5200-$5202), PCM. */
static void mmc5_prg(nes_t *n)
{
    const uint8_t *r = n->m5.prg;            /* [0] $5113 .. [4] $5117 */
    uint32_t w[4];
    int ch = 0, k;
    switch (n->m5.prg_mode & 3) {
    case 0:
        for (k = 0; k < 4; k++) w[k] = (r[4] & 0x7Cu) + (uint32_t)k;
        break;
    case 1:
        w[0] = r[2] & 0x7Eu; w[1] = w[0] + 1;
        w[2] = r[4] & 0x7Eu; w[3] = w[2] + 1;
        break;
    case 2:
        w[0] = r[2] & 0x7Eu; w[1] = w[0] + 1;
        w[2] = r[3] & 0x7Fu; w[3] = r[4] & 0x7Fu;
        break;
    default:
        w[0] = r[1] & 0x7Fu; w[1] = r[2] & 0x7Fu;
        w[2] = r[3] & 0x7Fu; w[3] = r[4] & 0x7Fu;
        break;
    }
    for (k = 0; k < 4; k++)
        ch |= map_prg8(n, k, w[k]) << k;
    if (ch)
        prg_regions8(n, ch);
}

/* The 1 KB pages a set of CHR registers gives in the current CHR mode (set
 * B has four registers, the same for both pattern tables) */
static void mmc5_pages(const nes_t *n, const uint16_t *r, uint32_t *pg)
{
    uint32_t k;
    switch (n->m5.chr_mode & 3) {
    case 0:
        for (k = 0; k < 8; k++) pg[k] = (uint32_t)r[7] * 8u + k;
        break;
    case 1:
        for (k = 0; k < 4; k++) {
            pg[k] = (uint32_t)r[3] * 4u + k;
            pg[k + 4] = (uint32_t)r[7] * 4u + k;
        }
        break;
    case 2:
        for (k = 0; k < 8; k += 2) {
            pg[k] = (uint32_t)r[k + 1] * 2u;
            pg[k + 1] = (uint32_t)r[k + 1] * 2u + 1u;
        }
        break;
    default:
        for (k = 0; k < 8; k++) pg[k] = r[k];
        break;
    }
}

/* The CHR banks the PPU uses: set A for everything with 8x8 sprites; with
 * 8x16 sprites set B for the background and set A for the sprites (their
 * own bank table in the PPU then). */
static void mmc5_chr(nes_t *n)
{
    const int tall = (n->ppu.ctrl & 0x20) != 0;
    uint16_t rb[8];
    uint32_t pg[8], k;
    for (k = 0; k < 8; k++)
        rb[k] = n->m5.chr_b[k & 3];
    mmc5_pages(n, tall ? rb : n->m5.chr_a, pg);
    for (k = 0; k < 8; k++)
        map_chr1(n, (int)k, pg[k]);
    if (tall && n->chr_size) {               /* (CHR RAM boards: one table) */
        mmc5_pages(n, n->m5.chr_a, pg);
        for (k = 0; k < 8; k++) {
            const uint32_t page = nes_chr_page(n, pg[k]);
            if (n->ppu.spr_sep && n->ppu.spr_key[k] == (int32_t)page)
                continue;
            ppu_map_spr(&n->ppu, (int)k, (uint8_t *)n->chr + page * 0x400u, (int32_t)page);
        }
    }
    if (n->ppu.spr_sep != (tall && n->chr_size)) {
        n->ppu.spr_sep = (uint8_t)(tall && n->chr_size);
        n->ppu.line_dirty = 1;
    }
}

static void mmc5_fill(nes_t *n)
{
    uint8_t page[0x400];
    const uint8_t at = (uint8_t)((n->m5.fill_color & 3) * 0x55u);
    uint32_t i;
    for (i = 0; i < 0x3C0; i++) page[i] = n->m5.fill_tile;
    for (; i < 0x400; i++) page[i] = at;
    ppu_load_nt(&n->ppu, 3, page);
}

static void mmc5_nt(nes_t *n)
{
    const uint8_t v = n->m5.nt;
    ppu_set_nt(&n->ppu, v & 3, (v >> 2) & 3, (v >> 4) & 3, v >> 6);
}

/* IRQ: the counter reaches $5203 at the start of that line (1-239), while
 * rendering; pending stays until $5204 is read or the frame ends */
static void mmc5_schedule(nes_t *n)
{
    const uint32_t t = n->m5.irq_target;
    if (t >= 1 && t < 240 && (int32_t)(bcycle(n, t) + 1u - n->cpu.cycles) > 0)
        timer_set(n, bcycle(n, t) + 1u);
    else
        timer_set(n, n->cpu.cycles + IRQ_FAR);
}

static void mmc5_timer(nes_t *n)
{
    if (ppu_rendering(&n->ppu)) {
        n->m5.irq_pending = 1;
        if (n->m5.irq_en)
            cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 1);
    }
    timer_set(n, n->cpu.cycles + IRQ_FAR);
}

static void mmc5_frame(nes_t *n)
{
    n->m5.irq_pending = 0;                   /* (acknowledged at vblank) */
    cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
    mmc5_schedule(n);
}

static void mmc5_ex_write(nes_t *n, uint16_t a, uint8_t v)
{
    if (a < 0x5100) {
        if (a <= 0x5007)
            exp_log(n, (uint8_t)(APU_EXP_MMC5 + (a - 0x5000)), v);
        else if (a == 0x5010 || a == 0x5011)
            exp_log(n, (uint8_t)(APU_EXP_MMC5 + 8 + (a - 0x5010)), v);
        else if (a == 0x5015)
            exp_log(n, (uint8_t)(APU_EXP_MMC5 + 10), v);
        return;
    }
    if (a >= 0x5C00) {
        if (n->m5.exram_mode != 3) {
            n->m5.exram[a - 0x5C00] = v;
            ppu_sync(n);
            ppu_nt_poke(&n->ppu, 2, a - 0x5C00u, v);
        }
        return;
    }
    switch (a) {
    case 0x5100: n->m5.prg_mode = v & 3; mmc5_prg(n); break;
    case 0x5101: ppu_sync(n); n->m5.chr_mode = v & 3; mmc5_chr(n); break;
    case 0x5104: n->m5.exram_mode = v & 3; break;
    case 0x5105: ppu_sync(n); n->m5.nt = v; mmc5_nt(n); break;
    case 0x5106: ppu_sync(n); n->m5.fill_tile = v; mmc5_fill(n); break;
    case 0x5107: ppu_sync(n); n->m5.fill_color = v & 3; mmc5_fill(n); break;
    case 0x5113: case 0x5114: case 0x5115: case 0x5116: case 0x5117:
        n->m5.prg[a - 0x5113] = v;
        if (a != 0x5113)
            mmc5_prg(n);
        break;
    case 0x5130: n->m5.upper = v & 3; break;
    case 0x5203:
        n->m5.irq_target = v;
        mmc5_schedule(n);
        break;
    case 0x5204:
        n->m5.irq_en = v >> 7;
        cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, n->m5.irq_en && n->m5.irq_pending);
        break;
    case 0x5205: n->m5.mul[0] = v; break;
    case 0x5206: n->m5.mul[1] = v; break;
    default:
        if (a >= 0x5120 && a <= 0x512B) {
            const uint16_t b = (uint16_t)(v | ((uint16_t)n->m5.upper << 8));
            ppu_sync(n);
            if (a < 0x5128)
                n->m5.chr_a[a - 0x5120] = b;
            else
                n->m5.chr_b[a - 0x5128] = b;
            mmc5_chr(n);
        }
        break;
    }
}

static uint8_t mmc5_ex_read(nes_t *n, uint16_t a)
{
    switch (a) {
    case 0x5204: {
        uint8_t r;
        ppu_sync(n);
        r = (uint8_t)((n->m5.irq_pending << 7) |
                      ((ppu_rendering(&n->ppu) && n->next_boundary - 1u < 240u) ? 0x40 : 0));
        n->m5.irq_pending = 0;
        cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
        return r;
    }
    case 0x5205: return (uint8_t)(n->m5.mul[0] * n->m5.mul[1]);
    case 0x5206: return (uint8_t)((n->m5.mul[0] * n->m5.mul[1]) >> 8);
    case 0x5015: return 0;
    default:
        if (a >= 0x5C00 && n->m5.exram_mode >= 2)
            return n->m5.exram[a - 0x5C00];
        return (uint8_t)(a >> 8);
    }
}

/* everything the registers decide (load, and after a save state) */
static void mmc5_apply(nes_t *n)
{
    uint32_t i;
    mmc5_prg(n);
    mmc5_chr(n);
    for (i = 0; i < 0x400; i++)
        ppu_nt_poke(&n->ppu, 2, i, n->m5.exram[i]);
    mmc5_fill(n);
    mmc5_nt(n);
}

static void mmc5_init(nes_t *n)
{
    uint32_t k;
    n->m5.prg_mode = 3;
    n->m5.chr_mode = 3;
    n->m5.exram_mode = 3;
    for (k = 0; k < 5; k++)
        n->m5.prg[k] = 0xFF;
    for (k = 0; k < 8; k++)
        n->m5.chr_a[k] = (uint16_t)k;
    for (k = 0; k < 4; k++)
        n->m5.chr_b[k] = (uint16_t)k;
    n->m5.nt = n->mirroring == PPU_MIRROR_HORIZONTAL ? 0x50 : 0x44;
    n->ppu.nt2_ram = 1;
    mmc5_apply(n);
    timer_set(n, n->cpu.cycles + IRQ_FAR);
}

/* FME-7 / VRC4: the timer has reached mapper_irq_at */
static void m116_write(nes_t *n, uint16_t a, uint8_t v);
static uint32_t jy_rev7(uint32_t v);
static uint32_t jy_bank8(const nes_t *n, uint32_t b);
static void jy_chr(nes_t *n);
static void jy_mirroring(nes_t *n);
static void jy_steps(nes_t *n, uint32_t k);
static uint32_t jy_steps_to_irq(const nes_t *n);
static void jy_write(nes_t *n, uint16_t a, uint8_t v);
static void mapper_ex_write(nes_t *n, uint16_t a, uint8_t v);
static uint8_t mapper_ex_read(nes_t *n, uint16_t a);
static void jy_catch_up(nes_t *n);
static void jy_schedule(nes_t *n);
static void m116_apply(nes_t *n);
static void m118_nt(nes_t *n);
static void m118_set_nt(nes_t *n);
static void more_init(nes_t *n);
static void timer_due_more(nes_t *n);
static void ee_write(nes_t *n, uint8_t v);
static uint8_t ee_read(const nes_t *n, uint16_t a);
static void m118_write(nes_t *n, uint16_t a, uint8_t v);
static void rambo_write(nes_t *n, uint16_t a, uint8_t v);
static void g101_write(nes_t *n, uint16_t a, uint8_t v);
static void taito_write(nes_t *n, uint16_t a, uint8_t v);
static void h3001_write(nes_t *n, uint16_t a, uint8_t v);
static void fcg_write(nes_t *n, uint16_t a, uint8_t v);
static void jy_init(nes_t *n);
static void jy_prg(nes_t *n);
/* boards.h */
static int bd_board(int m);
#ifdef __sh__
static uint16_t bd_fixed(int m);
#endif
static void bd_load(nes_t *n, const uint8_t *rom);
static void bd_init(nes_t *n);
static void bd_nt(nes_t *n);
static void bd_low_write(nes_t *n, uint16_t a, uint8_t v);
static void bd_ex_write(nes_t *n, uint16_t a, uint8_t v);
static uint8_t bd_ex_read(nes_t *n, uint16_t a);
static void bd_catch_up(nes_t *n);
static void bd_schedule(nes_t *n);
static void n163_sound_again(nes_t *n);
static uint8_t *n163_ram(nes_t *n);
static void nt_select(nes_t *n, const int32_t *want, int *pg);

static void fds_due(nes_t *n);
static void fds_write(nes_t *n, uint16_t a, uint8_t v);
static uint8_t fds_read(nes_t *n, uint16_t a);
static uint8_t *fds_state_save(const nes_t *n, uint8_t *o, const uint8_t *end);
static int fds_state_ok(const nes_t *n, const uint8_t *i, uint32_t len);
static void fds_state_load(nes_t *n, const uint8_t *i, uint32_t len);
static void fds_sound_again(nes_t *n);
static void fds_gains(nes_t *n);

static void timer_due(nes_t *n)
{
    if (n->mapper == 20) {
        fds_due(n);
    } else if (n->mapper == 69) {
        if ((n->mx.irq_ctrl & 0x81) == 0x81) {
            cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 1);
            n->mx.t0 = n->mapper_irq_at;     /* it wrapped then */
            n->mx.count16 = 0xFFFF;
        }
        fme7_catch_up(n);
        fme7_schedule(n);
    } else if (n->jy) {
        jy_catch_up(n);
        jy_schedule(n);
    } else if (n->mapper == 16 || n->mapper == 65 || n->mapper == 153) {
        timer_due_more(n);
    } else if (n->bd) {
        bd_catch_up(n);
        bd_schedule(n);
    } else if (n->mapper == 5) {
        mmc5_timer(n);
    } else {
        vrc_catch_up(n);
        vrc_schedule(n);
    }
    n->cpu.sh2_loop = 0;                     /* (timer_set: only for writes) */
}

/* ---- MMC2 (mapper 9) / MMC4 (mapper 10) ---- */

/* Each 4 KB CHR half has two banks; which one shows is a latch the PPU sets
 * by fetching tile $FD or $FE from that half. */
/* Record the pages of all four banks in the snapshot (drawing picks per
 * tile): at line 0 and whenever a bank register changes. */
static void mmc2_set(nes_t *n)
{
    ppu_frame_t *f = n->ppu.snap;
    uint32_t h, b, i, c;
    if (!f || !n->chr_size)
        return;
    c = f->m2_count < 8 ? f->m2_count++ : 7u;
    for (h = 0; h < 2; h++)
        for (b = 0; b < 2; b++)
            for (i = 0; i < 4; i++) {
                const uint32_t page = nes_chr_page(n, n->mx.r[h * 2 + b] * 4u + i);
                f->m2[c][h][b][i] = ppu_page(&n->ppu, (uint8_t *)n->chr + page * 0x400u, (int32_t)page);
            }
    n->m2set = (uint8_t)c;
}

static void mmc2_set_reg(nes_t *n, uint32_t reg)
{
    ppu_frame_t *f = n->ppu.snap;
    uint32_t prev, c, h, b, i;
    if (!f || !n->chr_size || n->next_boundary >= 240u)
        return;
    if (f->m2_count == 0) {
        mmc2_set(n);
        return;
    }
    prev = n->m2set;
    c = f->m2_count < 8 ? f->m2_count++ : 7u;
    if (c != prev) {
        for (h = 0; h < 2; h++)
            for (b = 0; b < 2; b++)
                for (i = 0; i < 4; i++)
                    f->m2[c][h][b][i] = f->m2[prev][h][b][i];
    }
    h = reg >> 1;
    b = reg & 1u;
    for (i = 0; i < 4; i++) {
        const uint32_t page = nes_chr_page(n, n->mx.r[reg] * 4u + i);
        f->m2[c][h][b][i] = ppu_page(&n->ppu, (uint8_t *)n->chr + page * 0x400u, (int32_t)page);
    }
    n->m2set = (uint8_t)c;
}

static void mmc2_chr(nes_t *n)
{
    map_chr4(n, 0, n->mx.latch[0] == 0xFE ? n->mx.r[1] : n->mx.r[0]);
    map_chr4(n, 1, n->mx.latch[1] == 0xFE ? n->mx.r[3] : n->mx.r[2]);
}

static void mmc2_write(nes_t *n, uint16_t a, uint8_t v)
{
    switch (a & 0xF000) {
    case 0xA000:
        if (n->mapper == 9) {
            prg_switch(n, 0, v & 15);
        } else {
            map_prg16(n, 0, v & 15);
        }
        break;
    case 0xB000: case 0xC000: case 0xD000: case 0xE000: {
        const uint32_t reg = ((a >> 12) - 0xB) & 3;
        const uint8_t val = v & 0x1F;
        if (n->mx.r[reg] == val)
            break;
        ppu_sync(n);
        n->mx.r[reg] = val;
        {
            const int half = (int)(reg >> 1);
            const uint32_t active = (n->mx.latch[half] == 0xFE) ? 1u : 0u;
            if ((reg & 1u) == active)
                map_chr4(n, half, val);
        }
        mmc2_set_reg(n, reg);
        break;
    }
    case 0xF000:
        ppu_sync(n);
        ppu_set_mirroring(&n->ppu, (v & 1) ? PPU_MIRROR_HORIZONTAL : PPU_MIRROR_VERTICAL);
        break;
    default:
        break;
    }
}

/* A tile fetch from pattern table `half`, row `fine` of tile `tile` */
static inline void mmc2_fetch(nes_t *n, uint32_t half, uint32_t tile, uint32_t fine)
{
    /* MMC2 sets latch 0 only on the tile's first row; MMC4 on any */
    if ((tile == 0xFD || tile == 0xFE) && (half || fine == 0 || n->mapper != 9))
        n->mx.latch[half] = (uint8_t)tile;
}

/* The tile fetches during line `line` (its background tiles 2-33, then the
 * sprites of the next line, then the next line's tiles 0-1), in that order. The banks
 * change from the next line on (a change in the middle of a line shows a
 * line late). */
/* The first line from `line` on where a sprite can trigger a latch (255: none) */
static uint32_t m2spr_next(const nes_t *n, uint32_t line)
{
    while (line < 240u) {
        uint32_t w = n->m2spr_line[line >> 5] >> (line & 31u);
        if (w) {
            for (; !(w & 1u); w >>= 1)
                line++;
            return line;
        }
        line = (line | 31u) + 1u;
    }
    return 255u;
}

/* The nametables changed: note again which 32-tile rows hold a $FD or $FE,
 * looking only at the rows written since the last time, and drop the kept
 * line results that came from them. */
static __attribute__((noinline)) void mmc2_rows(nes_t *n)
{
    ppu_t *p = &n->ppu;
    const uint32_t phys = *(const uint32_t *)(const void *)p->nt_phys;
    const uint32_t *ver = p->chunk_ver;
    const uint32_t *w = (const uint32_t *)(const void *)p->ciram;
    uint32_t have = n->m2nt_ver, nt, r, i;
    if (have == 0xFFFFFFFFu)
        have = 0;                            /* (reset: look at all of them) */
    if (!have || n->m2phys != phys) {
        for (i = 0; i < 64; i++)
            n->m2row[i].key = 0;
        n->m2phys = phys;
    }
    for (nt = 0; nt < PPU_NT_PAGES; nt++) {
        uint32_t mask = n->m2nt_row[nt], bit = 1;
        for (r = 0; r < 32; r++, bit <<= 1, w += 8) {
            uint32_t j, hit = 0;
            if (*ver++ <= have)
                continue;
            for (j = 0; j < 8; j++) {
                const uint32_t v1 = w[j] ^ 0xFDFDFDFDu;
                const uint32_t v2 = w[j] ^ 0xFEFEFEFEu;
                if (((v1 - 0x01010101u) & ~v1 & 0x80808080u) ||
                    ((v2 - 0x01010101u) & ~v2 & 0x80808080u)) {
                    hit = bit;
                    break;
                }
            }
            if (!(hit | (mask & bit)))
                continue;                    /* no trigger tile before or now */
            mask = (mask & ~bit) | hit;
            n->m2row[r * 2].key = 0;
            n->m2row[r * 2 + 1].key = 0;
            /* the row above ends with this one's first two tiles */
            n->m2row[((r - 1u) & 31u) * 2 + 1].key = 0;
            if (r == 0)
                n->m2row[29 * 2 + 1].key = 0;
        }
        n->m2nt_row[nt] = mask;
    }
    n->m2nt_ver = p->ciram_ver;
}

/* Which lines have sprites that can trigger a latch */
static __attribute__((noinline)) void mmc2_oam(nes_t *n, uint32_t line)
{
    ppu_t *p = &n->ppu;
    /* Exact scanlines where sprites can trigger an MMC2/4 latch:
     * 8x8: only tiles $FD/$FE; 8x16: only tiles $FC-$FF (and only the half
     *      containing $FD or $FE). On MMC2 half 0, only fine_y == 0 triggers. */
    const uint32_t h = (p->ctrl & 0x20) ? 16u : 8u;
    const uint32_t spr_half8 = (p->ctrl >> 3) & 1u;
    const int is_m2 = (n->mapper == 9);
    uint32_t s, i, tn = 0;
    n->m2spr = 0;
    n->m2spr_max = 0;
    n->m2oam = 0;
    for (i = 0; i < 8; i++)
        n->m2spr_line[i] = 0;
    for (s = 0; s < 64; s++) {
        const uint8_t *o = p->oam + s * 4;
        const uint32_t t = o[1];
        uint32_t y0, y1, half;
        if (o[0] >= 240u)
            continue;
        if (h == 8u) {
            if ((t - 0xFDu) > 1u)
                continue;
            half = spr_half8;
            y0 = o[0];
            y1 = y0 + 8u;
        } else {
            if (t < 0xFCu)
                continue;
            half = t & 1u;
            /* $FC/$FD: bottom half is $FD; $FE/$FF: top half is $FE */
            {
                const uint32_t bot = (t < 0xFEu) ? 1u : 0u;
                const uint32_t vflip = (o[2] >> 7) & 1u;
                y0 = (uint32_t)o[0] + ((bot ^ vflip) ? 8u : 0u);
                y1 = y0 + 8u;
            }
        }
        if (is_m2 && !half) {
            /* MMC2 half 0 triggers only on tile row 0 (fine == 0) */
            const uint32_t yl = (o[2] & 0x80) ? (y1 - 1u) : y0;
            if (yl < 240u) {
                n->m2spr = 1;
                n->m2spr_max = (uint8_t)s;
                n->m2trig[tn++] = (uint8_t)s;
                n->m2spr_line[yl >> 5] |= 1u << (yl & 31u);
            }
        } else if (y0 < 240u) {
            if (y1 > 240u)
                y1 = 240u;
            n->m2spr = 1;
            n->m2spr_max = (uint8_t)s;
            n->m2trig[tn++] = (uint8_t)s;
            for (; y0 < y1; y0++)
                n->m2spr_line[y0 >> 5] |= 1u << (y0 & 31u);
        }
    }
    n->m2trig_n = (uint8_t)tn;
    n->m2spr_at = m2spr_next(n, line);
}

/* Read line `line`'s tiles (and, with had_spr, the sprites fetched at its
 * end) into c; the latches change on the way. */
static __attribute__((noinline)) void mmc2_scan(nes_t *n, uint32_t line, int had_spr, struct m2row *c)
{
    ppu_t *p = &n->ppu;
    const uint32_t bgt = (p->ctrl >> 4) & 1;
    const uint32_t ref = n->mx.latch[bgt] == 0xFE;
    const uint32_t pre0 = n->m2pre[0], pre1 = n->m2pre[1];
    const uint32_t v0 = p->v;
    const uint32_t row = (v0 >> 5) & 31u;
    const uint32_t f0_dep = (!bgt && n->mapper == 9);
    const uint32_t skip = f0_dep && ((v0 >> 12) & 7u) != 0u;
    const uint32_t last = ((v0 >> 12) & 7u) == 7u;
    uint32_t fe0 = 0, fe1 = 0, bank = ref, end = 0;  /* end: the last trigger tile, 0 = none */
    {
        const uint32_t x0 = v0 & 31u;
        const uint32_t q0 = (v0 >> 10) & 3u;
        const uint8_t *const nt0 = p->ciram + p->nt_phys[q0] * 0x400u + row * 32u;
        const uint8_t *const nt1 = p->ciram + p->nt_phys[q0 ^ 1u] * 0x400u + row * 32u;
        uint32_t bit = 1u << x0;
        /* k = 0..1: tiles fetched on the previous line */
        if (pre0 != ref)
            fe0 = bit;
        bit <<= 1;
        if (pre1 != ref) {
            if (bit)
                fe0 |= bit;
            else
                fe1 = 1u;
        }
        /* k = 2..33: this line's fetches, in both nametables (the last one
         * is never shown). One `bit` runs through fe[0], then fe[1]. */
        if (!skip && (((n->m2nt_row[p->nt_phys[q0]] | n->m2nt_row[p->nt_phys[q0 ^ 1u]]) >> row) & 1u)) {
            uint32_t x = x0 + 2u;
            for (bit <<= 1; x < 32u; x++, bit <<= 1) {
                const uint32_t tile = nt0[x];
                if (bank != ref)
                    fe0 |= bit;
                if ((tile - 0xFDu) <= 1u) {
                    end = tile;
                    bank = (tile & 1u) ^ 1u;
                }
            }
            x -= 32u;
            for (bit = 1u << x; x <= x0; x++, bit <<= 1) {
                const uint32_t tile = nt1[x];
                if (bank != ref)
                    fe1 |= bit;
                if ((tile - 0xFDu) <= 1u) {
                    end = tile;
                    bank = (tile & 1u) ^ 1u;
                }
            }
            {
                const uint32_t tile = (x < 32u) ? nt1[x] : nt0[0];
                if ((tile - 0xFDu) <= 1u)
                    end = tile;
            }
        }
        if (end)
            n->mx.latch[bgt] = (uint8_t)end;
    }

    /* k = 34: sprites for the next line */
    if (had_spr) {
        const uint32_t h = (p->ctrl & 0x20) ? 16u : 8u;
        const uint32_t min_tile = (h == 16u) ? 0xFAu : 0xFCu;
        if (!p->oam_dirty && line + 1u < 240u && p->line_cnt[line + 1u] <= 8) {
            /* <= 8 sprites on next line: every overlapping trigger sprite is fetched */
            uint32_t ti, tn = n->m2trig_n;
            for (ti = 0; ti < tn; ti++) {
                const uint8_t *o = p->oam + (uint32_t)n->m2trig[ti] * 4u;
                uint32_t sy = line - o[0], half, tile;   /* sy: row of the sprite */
                if (sy >= h)
                    continue;
                if (o[2] & 0x80)
                    sy = h - 1u - sy;
                if (h == 16u) {
                    half = o[1] & 1u;
                    tile = (o[1] & 0xFEu) + (sy >> 3);
                } else {
                    half = (p->ctrl >> 3) & 1u;
                    tile = o[1];
                }
                if (tile == 0xFDu || tile == 0xFEu)
                    mmc2_fetch(n, half, tile, sy & 7u);
            }
        } else {
            const uint32_t smax = (uint32_t)n->m2spr_max + 1u;
            uint32_t s, found = 0;
            for (s = 0; s < smax && found < 8; s++) {
                const uint8_t *o = p->oam + s * 4;
                uint32_t sy = line - o[0], half, tile;   /* sy: row of the sprite */
                if (sy >= h)
                    continue;
                found++;
                if (o[1] < min_tile)
                    continue;
                if (o[2] & 0x80)
                    sy = h - 1u - sy;
                if (h == 16u) {
                    half = o[1] & 1u;
                    tile = (o[1] & 0xFEu) + (sy >> 3);
                } else {
                    half = (p->ctrl >> 3) & 1u;
                    tile = o[1];
                }
                if (tile == 0xFDu || tile == 0xFEu)
                    mmc2_fetch(n, half, tile, sy & 7u);
            }
        }
    }

    /* k = 35..36: next line's first two tiles */
    {
        const uint32_t w = last
            ? (uint32_t)((incr_y_v((uint16_t)v0) & ~0x041Fu) | (p->t & 0x041Fu))
            : (((v0 + 0x1000u) & ~0x041Fu) | (p->t & 0x041Fu));
        const uint32_t nq = (w >> 10) & 3u;
        const uint32_t nrow = (w >> 5) & 31u;
        const uint8_t *const nnt0 = p->ciram + p->nt_phys[nq] * 0x400u + nrow * 32u;
        const uint8_t *const nnt1 = p->ciram + p->nt_phys[nq ^ 1u] * 0x400u + nrow * 32u;
        uint32_t nx = w & 31u, k;
        for (k = 0; k < 2; k++, nx++) {
            const uint32_t tile = (nx & 32u) ? nnt1[nx & 31u] : nnt0[nx];
            n->m2pre[k] = (uint8_t)(n->mx.latch[bgt] == 0xFEu);
            if ((tile - 0xFDu) <= 1u && (!f0_dep || ((w >> 12) & 7u) == 0u)) {
                end = tile;
                n->mx.latch[bgt] = (uint8_t)tile;
            }
        }
    }
    c->fe[0] = fe0;
    c->fe[1] = fe1;
    c->end = (uint8_t)(had_spr ? 0 : end);   /* (the sprites came after it) */
    c->pre[0] = n->m2pre[0];
    c->pre[1] = n->m2pre[1];
}

/* (before ppu_begin_line: the results go to n->m2fe / m2mset; the banks
 * change after it)
 * A line's result follows from its row of tiles, the latch and the scroll it
 * starts with, and (the row's last line) the next row: kept for each row
 * (m2row), so a picture that stands still is not read again. Only MMC2's
 * half 0 depends on the line within the row (it triggers on a tile's first
 * line alone). */
static void mmc2_line(nes_t *n, uint32_t line)
{
    ppu_t *p = &n->ppu;
    const uint8_t l0 = n->mx.latch[0], l1 = n->mx.latch[1];
    const uint32_t pre0 = n->m2pre[0], pre1 = n->m2pre[1];
    const uint32_t bgt = (p->ctrl >> 4) & 1;
    const uint32_t ref = n->mx.latch[bgt] == 0xFE;   /* the pages this line has */
    const uint32_t v0 = p->v;
    const uint32_t fine = (v0 >> 12) & 7u;
    uint32_t fe0 = 0, fe1 = 0, mset;
    int had_spr = 0, on;
    if (line == 0) {
        p->snap->m2_count = 0;
        mmc2_set(n);
        n->m2spr_at = m2spr_next(n, 0);
    }
    mset = n->m2set | (ref ? 0 : 0x80u);     /* the other bank */
    on = ppu_rendering(p);
    if (!on)
        goto out;
    if (line == 0 || n->m2oam)
        mmc2_oam(n, line);
    if (n->m2nt_ver != p->ciram_ver || n->m2phys != *(const uint32_t *)(const void *)p->nt_phys)
        mmc2_rows(n);
    if (n->m2spr_at <= line) {
        if (n->m2spr_at < line)              /* (rendering was off there) */
            n->m2spr_at = m2spr_next(n, line);
        if (n->m2spr_at == line) {
            had_spr = (p->mask & 0x10) != 0;
            n->m2spr_at = m2spr_next(n, line + 1u);
        }
    }
    {
        const uint32_t last = fine == 7u;
        const uint32_t key = 0x80000000u | (v0 & 0x0FFFu) |
            ((!bgt && fine != 0u && n->mapper == 9) ? 0x1000u : 0u) |
            (ref << 13) | (pre0 << 14) | (pre1 << 15) | (bgt << 16) | (last << 17) |
            ((uint32_t)(p->t & 0x041Fu) << 18);
        struct m2row one, *c = &n->m2row[((v0 >> 5) & 31u) * 2u + last];
        if (had_spr) {
            c = &one;                        /* (not kept: sprites move) */
            mmc2_scan(n, line, 1, c);
        } else if (c->key != key) {
            mmc2_scan(n, line, 0, c);
            c->key = key;
        }
        fe0 = c->fe[0];
        fe1 = c->fe[1];
        if (c->end)
            n->mx.latch[bgt] = c->end;
        n->m2pre[0] = c->pre[0];
        n->m2pre[1] = c->pre[1];
    }
out:
    n->m2remap = (uint8_t)((n->mx.latch[0] != l0) | ((n->mx.latch[1] != l1) << 1));
    /* the line is recorded only if it differs from the one before */
    if (fe0 != n->m2fe[0] || fe1 != n->m2fe[1] || mset != n->m2mset || line == 0) {
        n->m2fe[0] = fe0;
        n->m2fe[1] = fe1;
        n->m2mset = (uint8_t)mset;
        p->line_dirty = 1;
        n->m2steady = 0;
    } else {
        const uint32_t min_fy = (!bgt && n->mapper == 9) ? 1u : 0u;
        n->m2steady = (uint8_t)(on && !had_spr && !n->m2remap &&
                                n->m2pre[0] == pre0 && n->m2pre[1] == pre1 &&
                                fine >= min_fy && fine <= 5u);
    }
}

int nes_mapper_supported(int mapper)
{
    switch (mapper) {
    case 0: case 1: case 2: case 3: case 4: case 7: case 11: case 66:
    case 34: case 70: case 71: case 78: case 87: case 89: case 93: case 94:
    case 140: case 152: case 180: case 184: case 206:
    case 9: case 10: case 21: case 22: case 23: case 25: case 69:
    case 90: case 116: case 209: case 211:
    case 16: case 32: case 33: case 48: case 64: case 65: case 118:
    case 24: case 26: case 5: case 85: case 159:
        return 1;
    default:
        return mapper == 155 || bd_board(mapper);
    }
}

static void map_prg32(nes_t *n, uint32_t bank)
{
    /* Both halves at once: done as two map_prg16 calls, the moment between
     * them (new low half, old high half: not contiguous) rewrote the code
     * region table twice per switch (Bible Adventures: ~80 a frame). */
    const uint32_t b0 = ((bank * 2) & n->prg16_mask) * 2u, b1 = ((bank * 2 + 1) & n->prg16_mask) * 2u;
    const uint8_t *base0 = (n->pin_buf && b0 - n->pin_first < n->pin_count) ? prg8_at(n, b0) : n->prg + b0 * 0x2000u;
    const uint8_t *base1 = (n->pin_buf && b1 - n->pin_first < n->pin_count) ? prg8_at(n, b1) : n->prg + b1 * 0x2000u;
    uint8_t **map = &n->cpu.rmap[0x80];
    int p;
    if (map[0] == base0 && map[64] == base1)
        return;
    map_down(map + 128, map + 64, base1 + 0x3F00);
    map_down(map + 64, map, base0 + 0x3F00);
    {
        uint16_t *t = n->cpu.region_tab;
        const int joined = base1 == base0 + 0x4000;
        if (!n->cpu.sh2_rdirty) {
            const uint16_t lo = joined ? (0x80 | (0xFF << 8)) : (0x80 | (0xBF << 8));
            const uint16_t hi = joined ? (0x80 | (0xFF << 8)) : (0xC0 | (0xFF << 8));
            if (t[0x80] != lo || t[0xFF] != hi) {
                for (p = 0; p < 64; p++) {
                    t[0x80 + p] = lo;
                    t[0xC0 + p] = hi;
                }
            }
        }
        if (n->cpu.sh2_lim > 0x8000u)
            n->cpu.sh2_lim = 0;              /* the core's code region moved */
    }
}

static void map_chr8(nes_t *n, uint32_t bank)
{
    map_chr4(n, 0, bank * 2);
    map_chr4(n, 1, bank * 2 + 1);
}

COLD_CODE
static void mapper_init(nes_t *n)
{
    n->mlast = 0xFFFF;                       /* (no write seen yet) */
    if (n->bd)
        bd_init(n);
    else switch (n->mapper) {
    case 1:
        n->mmc1.ctrl = 0x0C;                 /* power-on: last bank fixed */
        n->mmc1.last_write = 0xFFFFFFFFu;
        mmc1_apply(n, MMC1_ALL);
        break;
    case 4: case 118:
        n->mmc3.four_screen = n->ppu.nt2_ram == 2;
        if (n->mmc3.four_screen)
            ppu_set_nt(&n->ppu, 0, 1, 2, 3);
        else
            ppu_set_mirroring(&n->ppu, n->mirroring);
        n->mmc3.r[6] = 0;
        n->mmc3.r[7] = 1;
        n->mmc3.r[0] = 0; n->mmc3.r[1] = 2;
        n->mmc3.r[2] = 4; n->mmc3.r[3] = 5; n->mmc3.r[4] = 6; n->mmc3.r[5] = 7;
        mmc3_apply(n);
        if (n->mapper == 118)
            m118_set_nt(n);                  /* (no PPU sync: nothing runs yet) */
        n->mapper_irq_at = n->cpu.cycles + 0x40000000u;
        break;
    case 16: case 32: case 33: case 48: case 64: case 65:
        more_init(n);
        break;
    case 24: case 26:
        vrc6_init(n);
        break;
    case 85:
        vrc7_init(n);
        break;
    case 5:
        mmc5_init(n);
        break;
    case 2:                                  /* UxROM: last bank fixed */
    case 70: case 71: case 89: case 93: case 94: case 152:
        map_prg16(n, 0, 0);
        map_prg16(n, 1, n->prg16_mask);
        map_chr4(n, 0, 0);
        map_chr4(n, 1, 1);
        ppu_set_mirroring(&n->ppu, n->mirroring);
        break;
    case 78:                                 /* Irem/Jaleco: last bank fixed */
        map_prg16(n, 0, 0);
        map_prg16(n, 1, n->prg16_mask);
        map_chr8(n, 0);
        ppu_set_mirroring(&n->ppu, n->sub_mapper == 3 ? n->mirroring : PPU_MIRROR_SINGLE_A);
        break;
    case 180:                                /* first bank fixed, $C000 switched */
        map_prg16(n, 0, 0);
        map_prg16(n, 1, 0);
        map_chr8(n, 0);
        ppu_set_mirroring(&n->ppu, n->mirroring);
        break;
    case 116: {                              /* Hummer Team: starts in MMC3 mode */
        int k;
        n->mmc3.r[6] = 0; n->mmc3.r[7] = 1;
        n->mmc3.r[0] = 0; n->mmc3.r[1] = 2;
        n->mmc3.r[2] = 4; n->mmc3.r[3] = 5; n->mmc3.r[4] = 6; n->mmc3.r[5] = 7;
        n->mx.prg[0] = 0; n->mx.prg[1] = 1;
        for (k = 0; k < 8; k++) {            /* VRC2 CHR registers: $FF at power on */
            n->mx.chr_lo[k] = 15;
            n->mx.chr_hi[k] = 0x1F;
        }
        n->mmc1.ctrl = 0x0C;
        n->mmc1.last_write = 0xFFFFFFFFu;
        n->x2.mir116[0] = n->x2.mir116[1] = (n->mirroring == PPU_MIRROR_HORIZONTAL) ? 1 : 0;
        n->x2.mode116 = 1;
        m116_apply(n);
        n->mapper_irq_at = n->cpu.cycles + 0x40000000u;
        break;
    }
    case 90: case 209: case 211:
        jy_init(n);
        break;
    case 206:                                /* Namco 108: MMC3 without IRQ */
        if (n->ppu.nt2_ram == 2)
            ppu_set_nt(&n->ppu, 0, 1, 2, 3); /* (Gauntlet) */
        else
            ppu_set_mirroring(&n->ppu, n->mirroring);
        n->mmc3.r[6] = 0;
        n->mmc3.r[7] = 1;
        n->mmc3.r[0] = 0; n->mmc3.r[1] = 2;
        n->mmc3.r[2] = 4; n->mmc3.r[3] = 5; n->mmc3.r[4] = 6; n->mmc3.r[5] = 7;
        mmc3_apply(n);
        break;
    case 9:                                  /* MMC2: last three 8 KB fixed */
        map_prg8(n, 0, 0);
        map_prg8(n, 1, n->prg8_mask - 2);
        map_prg8(n, 2, n->prg8_mask - 1);
        map_prg8(n, 3, n->prg8_mask);
        prg_regions8(n, 15);
        n->mx.latch[0] = n->mx.latch[1] = 0xFE;
        mmc2_chr(n);
        ppu_set_mirroring(&n->ppu, n->mirroring);
        break;
    case 10:                                 /* MMC4: last 16 KB fixed */
        map_prg16(n, 0, 0);
        map_prg16(n, 1, n->prg16_mask);
        n->mx.latch[0] = n->mx.latch[1] = 0xFE;
        mmc2_chr(n);
        ppu_set_mirroring(&n->ppu, n->mirroring);
        break;
    case 21: case 22: case 23: case 25:
        n->mx.prg[0] = 0;
        n->mx.prg[1] = 1;
        vrc_prg(n);
        {
            int k;
            for (k = 0; k < 8; k++) {
                n->mx.chr_lo[k] = (uint8_t)((n->mapper == 22 ? k * 2 : k) & 15);
                n->mx.chr_hi[k] = (uint8_t)((n->mapper == 22 ? k * 2 : k) >> 4);
                vrc_chr(n, k);
            }
        }
        ppu_set_mirroring(&n->ppu, n->mirroring);
        n->mx.t0 = n->cpu.cycles;
        n->mapper_irq_at = n->cpu.cycles + IRQ_FAR;
        break;
    case 69:                                 /* FME-7 */
        {
            int k;
            for (k = 0; k < 8; k++) {
                n->mx.r[k] = (uint8_t)k;
                map_chr1(n, k, (uint32_t)k);
            }
        }
        n->mx.r[9] = 0; n->mx.r[10] = 1; n->mx.r[11] = 2;
        fme7_prg(n);
        n->mx.r[8] = 0;
        fme7_low(n);
        ppu_set_mirroring(&n->ppu, n->mirroring);
        n->mx.t0 = n->cpu.cycles;
        n->mapper_irq_at = n->cpu.cycles + IRQ_FAR;
        break;
    case 7:                                  /* AxROM: 32 KB, one screen */
        map_prg32(n, 0);
        map_chr4(n, 0, 0);
        map_chr4(n, 1, 1);
        ppu_set_mirroring(&n->ppu, PPU_MIRROR_SINGLE_A);
        break;
    default:                                 /* NROM, CNROM, GxROM, Color Dreams */
        map_prg16(n, 0, 0);
        map_prg16(n, 1, 1);
        map_chr4(n, 0, 0);
        map_chr4(n, 1, 1);
        ppu_set_mirroring(&n->ppu, n->mirroring);
        break;
    }
#ifdef __sh__
    {
        uint16_t flo = 0xFFFFu;
        if (n->prg_size <= 0x8000u)
            flo = 0x8000u;
        else if (n->mapper == 9)             /* MMC2: $A000-$FFFF fixed */
            flo = 0xA000u;
        else if (n->mapper == 2 || n->mapper == 10 || n->mapper == 70 ||
                 n->mapper == 89 || n->mapper == 93 || n->mapper == 94 ||
                 n->mapper == 152)           /* fixed upper 16 KB $C000-$FFFF */
            flo = 0xC000u;
        else if (n->mapper == 4 || n->mapper == 206 ||
                 n->mapper == 24 || n->mapper == 26) /* MMC3, VRC6: $E000-$FFFF */
            flo = 0xE000u;
        else if (n->bd)
            flo = bd_fixed(n->mapper);
        cpu_sh2_jit_fixed(flo);
    }
#endif
}
COLD_END

static void line_again(nes_t *n);

/* AxROM (7): its own write function (Battletoads writes it ~220 times a
 * frame), without mapper_write's two switches. Only what changed is done:
 * a PRG switch needs no PPU sync. */
static __attribute__((noinline)) void axrom_write(nes_t *n, uint16_t a, uint8_t v)
{
    const uint32_t prev = n->mlast, diff = prev ^ v;   /* (0xFFFF: none yet) */
    (void)a;
    if (!diff)
        return;
    n->mlast = v;
    if (prev > 0xFF || (diff & 0x10)) {
        ppu_sync(n);
        ppu_set_mirroring(&n->ppu, (v & 0x10) ? PPU_MIRROR_SINGLE_B : PPU_MIRROR_SINGLE_A);
        line_again(n);                       /* (early in a line: that line, too) */
    }
    if (prev > 0xFF || (diff & 7))
        map_prg32(n, v & 7);
}

/* Boards with PRG, CHR (and mirroring) in one register: do only what changed.
 * Games switch PRG banks tens of times a frame with the rest the same (Holy
 * Diver: ~50), and those need no PPU sync. prg16: 1 = bank at $8000, 0 = 32 KB;
 * mir: PPU_MIRROR_* or -1. The masks say which bits of the register are what. */
static __attribute__((noinline)) void one_reg_write(nes_t *n, uint32_t diff, int prg16,
                                                    uint32_t prg, uint32_t chr, uint32_t chr_mask,
                                                    int mir, uint32_t mir_mask)
{
    if (diff & (chr_mask | mir_mask)) {
        ppu_sync(n);
        if (diff & chr_mask)
            map_chr8(n, chr);
        if (diff & mir_mask)
            ppu_set_mirroring(&n->ppu, mir);
    }
    if (prg16)                               /* (nothing if it is mapped already) */
        map_prg16(n, 0, prg);
    else
        map_prg32(n, prg);
}

static void mapper_write(nes_t *n, uint16_t a, uint8_t v);
/* NES 2.0 submapper 2 of 2, 3 and 7: the ROM drives the bus too, and the
 * register gets the AND of both. (Without a submapper: no conflicts.) */
static void conflict_write(nes_t *n, uint16_t a, uint8_t v)
{
    v &= cpu_peek(&n->cpu, a);
    if (n->mapper == 7)
        axrom_write(n, a, v);
    else
        mapper_write(n, a, v);
}

static __attribute__((noinline)) void mapper_write(nes_t *n, uint16_t a, uint8_t v)
{
    const uint16_t prev = n->mlast;
    const uint32_t diff = prev > 0xFF ? 0xFFu : (uint32_t)(prev ^ v);
    /* Boards whose whole state is the last value written (any address):
     * games write the same bank again and again (every frame, or around
     * every call into it), and each would sync the PPU and remap. */
    switch (n->mapper) {
    case 2: case 3: case 11: case 34: case 66: case 70: case 78:
    case 89: case 93: case 94: case 152: case 180:
        if (v == n->mlast)
            return;
        n->mlast = v;
        break;
    case 71:
        if (a >= 0xC000) {
            if (v == n->mlast)
                return;
            n->mlast = v;
        }
        break;
    default:
        break;
    }
    switch (n->mapper) {
    case 1:
        mmc1_write(n, a, v);                 /* syncs the PPU before a change */
        break;
    case 4:
        mmc3_write(n, a, v);
        break;
    case 2:
        map_prg16(n, 0, v);
        break;
    case 3:
        ppu_sync(n);
        map_chr8(n, v);
        break;
    case 11:
        /* (Bible Adventures switches the PRG bank ~80 times a frame with
         * the CHR bank unchanged: no PPU sync for those) */
        if (diff & 0xF0) {
            ppu_sync(n);
            map_chr8(n, v >> 4);
        }
        if (diff & 3)
            map_prg32(n, v & 3);
        break;
    case 66:
        one_reg_write(n, diff, 0, (v >> 4) & 3, v & 3, 3, 0, 0);
        break;
    case 9: case 10:
        mmc2_write(n, a, v);
        break;
    case 21: case 22: case 23: case 25:
        vrc_write(n, a, v);
        break;
    case 69:
        fme7_write(n, a, v);
        break;
    case 34:                                 /* BNROM (NINA-001 uses $7FFD-F) */
        if (!n->nina)
            map_prg32(n, v);
        break;
    case 70:                                 /* Bandai */
        one_reg_write(n, diff, 1, v >> 4, v & 15, 15, 0, 0);
        break;
    case 71:                                 /* Camerica */
        if (a >= 0xC000) {
            map_prg16(n, 0, v);
        } else if (a >= 0x9000 && a < 0xA000 && n->firehawk) {
            ppu_sync(n);
            ppu_set_mirroring(&n->ppu, (v & 0x10) ? PPU_MIRROR_SINGLE_B : PPU_MIRROR_SINGLE_A);
        }
        break;
    case 78:
        /* Holy Diver (sub-mapper 3): H/V; Cosmo Carrier: one screen */
        one_reg_write(n, diff, 1, v & 7, v >> 4, 0xF0,
                      n->sub_mapper == 3 ? ((v & 8) ? PPU_MIRROR_VERTICAL : PPU_MIRROR_HORIZONTAL)
                                         : ((v & 8) ? PPU_MIRROR_SINGLE_B : PPU_MIRROR_SINGLE_A), 8);
        break;
    case 89:                                 /* Sunsoft-2 (Mito Koumon) */
        one_reg_write(n, diff, 1, (v >> 4) & 7, (v & 7) | ((v >> 4) & 8), 0x87,
                      (v & 8) ? PPU_MIRROR_SINGLE_B : PPU_MIRROR_SINGLE_A, 8);
        break;
    case 93:                                 /* Sunsoft-2 (Fantasy Zone) */
        map_prg16(n, 0, (v >> 4) & 7);
        break;
    case 94:                                 /* UN1ROM */
        map_prg16(n, 0, (v >> 2) & 7);
        break;
    case 152:                                /* Bandai, one screen */
        one_reg_write(n, diff, 1, (v >> 4) & 7, v & 15, 15,
                      (v & 0x80) ? PPU_MIRROR_SINGLE_B : PPU_MIRROR_SINGLE_A, 0x80);
        break;
    case 180:                                /* Crazy Climber */
        map_prg16(n, 1, v & 7);
        break;
    case 116:
        m116_write(n, a, v);
        break;
    case 90: case 209: case 211:
        jy_write(n, a, v);
        break;
    case 118: m118_write(n, a, v); break;
    case 64: rambo_write(n, a, v); break;
    case 32: g101_write(n, a, v); break;
    case 33: case 48: taito_write(n, a, v); break;
    case 65: h3001_write(n, a, v); break;
    case 16:
        if (n->sub_mapper != 4)
            fcg_write(n, a, v);
        break;
    case 206:                                /* Namco 108 */
        if (a < 0xA000) {
            if (!(a & 1)) {
                n->mmc3.select = v & 7;
            } else if (n->sub_mapper == 1 && n->mmc3.select >= 6) {
                break;                       /* (3407, 3417, 3451: PRG not banked) */
            } else if (n->mmc3.r[n->mmc3.select] != (v & 0x3F)) {
                ppu_sync(n);
                n->mmc3.r[n->mmc3.select] = v & 0x3F;
                mmc3_apply(n);
            }
        }
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------------ */
/* Bus callbacks (only for pages that are not direct-mapped)                */

#ifdef __sh__
/* the SH-2 core reads and strobes the controllers itself (_cpu_sh2_rp0, _wp) */
typedef char pad_chk[(offsetof(nes_t, pad_shift) == offsetof(nes_t, pad) + 2 &&
                      offsetof(nes_t, pad_strobe) == offsetof(nes_t, pad) + 4 &&
                      offsetof(nes_t, mic) == offsetof(nes_t, pad) + 5) ? 1 : -1];
#endif
static uint8_t pad_read(nes_t *n, int port)
{
    uint8_t r;
    if (n->pad_strobe)
        r = n->pad[port] & 1;
    else {
        r = n->pad_shift[port] & 1;
        n->pad_shift[port] = (uint8_t)((n->pad_shift[port] >> 1) | 0x80);
    }
    /* The microphone: $4016 bit 2. Games look for a bit that changes, some many times in a
     * row (Zelda: 40), some once a frame, so it is noise: by the time of the read. */
    if (n->mic && !port)
        r |= (uint8_t)(((n->cpu.cycles * 0x9E3779B1u) >> 29) & 4u);
    return (uint8_t)(0x40 | r);
}

/* Bring the CPU-side APU up to the current cycle and update its IRQ. */
static void apu_catch_up(nes_t *n)
{
    uint32_t now = n->cpu.cycles, wait;
    if ((int32_t)(now - n->apu_time) > 0) {
        apu_run(&n->apu, now - n->apu_time);
        n->apu_time = now;
    }
    cpu_set_irq(&n->cpu, APU_IRQ_SOURCE, apu_irq(&n->apu));
    /* when must the frame loop look again? */
    wait = apu_cycles_to_irq(&n->apu);
    n->apu_irq_at = (wait == 0xFFFFFFFFu) ? now + 0x40000000u : now + wait;
}

static void apu_reg_write(nes_t *n, uint16_t a, uint8_t v)
{
    if (a == 0x4011 && n->apu.dmc.silence && !n->apu.dmc.buffer_full && !n->apu.dmc.remaining) {
        /* The DAC level with the DMC idle (it stays idle until a $4015
         * write, which catches up): nothing else in the APU depends on it,
         * so no catching up first (Punch-Out!!'s intro and Battletoads'
         * pause music write it ~250 times a frame) */
        n->dac_writes++;
        n->apu.dmc.output = v & 0x7F;
        if (n->alog && n->alog->count < APU_LOG_MAX) {
            uint32_t i = n->alog->count++;
            n->alog->e[i].t = (uint16_t)(n->cpu.cycles - n->audio_start);
            n->alog->e[i].reg = 0x11;
            n->alog->e[i].val = v;
        }
        return;
    }
    apu_catch_up(n);
    if (a == 0x4011)
        n->dac_writes++;                     /* (the frontend's DMC decode: a DAC jump) */
    if (a == 0x4015) {
        if (!(v & 0x10)) {
            if (n->apu.dmc.remaining)
                n->dmc_cut = n->apu.dmc.remaining;
        } else if (n->apu.dmc.remaining == 0 && n->on_dmc_start) {
            n->on_dmc_start(n);
        }
    }
    apu_write(&n->apu, (uint8_t)(a - 0x4000), v);
    cpu_set_irq(&n->cpu, APU_IRQ_SOURCE, apu_irq(&n->apu));
    if (n->alog && n->alog->count < APU_LOG_MAX) {
        uint32_t i = n->alog->count++;
        n->alog->e[i].t = (uint16_t)(n->cpu.cycles - n->audio_start);
        n->alog->e[i].reg = (uint8_t)(a - 0x4000);
        n->alog->e[i].val = v;
    }
}

/* An expansion sound register write (VRC6, MMC5): into the APU log with
 * its own code (APU_EXP_* in apu.h); the APU ignores the codes,
 * the sound logic plays them. */
static void exp_log(nes_t *n, uint8_t code, uint8_t v)
{
    if (n->alog && n->alog->count < APU_LOG_MAX) {
        uint32_t i = n->alog->count++;
        n->alog->e[i].t = (uint16_t)(n->cpu.cycles - n->audio_start);
        n->alog->e[i].reg = code;
        n->alog->e[i].val = v;
    }
}

static inline uint32_t at_dot(const nes_t *n, uint32_t d);
static void mmc3_retime(nes_t *n);

/* Outside the visible lines or with rendering off: the SH-2 core can do the
 * next PPU accesses alone, in vblank until the frame ends. (Rendering off in
 * the picture: the line boundaries change nothing the writes touch, so up to
 * the end of the picture, where ppu_capture_frame() turns it off; a write that
 * turns rendering on goes through C, which catches up.) */
static void fastw_arm(nes_t *n, uint32_t nb)
{
    if (n->hit_pending || (n->ppu.pal_multi && nb <= 240u))
        return;                              /* (or: each line's colour counts, ppu_off_colour) */
    ppu_fastw.chr_c = n->tile_loop;
    ppu_fastw_arm(&n->ppu, nb > 240 ? at_dot(n, 261u * 341u)       /* (pre-render line) */
                           : !ppu_rendering(&n->ppu) ? bcycle(n, 240) : bcycle(n, nb));
}

static uint8_t oam_busy(nes_t *n);           /* (at the end of the file) */
static uint8_t bus_read(void *ctx, uint16_t a)
{
    nes_t *n = ctx;
    if (a >= 0x2000 && a < 0x4000) {
        uint8_t r;
        ppu_sync_hot(n);
        if (!(a & 4))                        /* ($2002) */
            return ppu_read(&n->ppu, a);
        if ((a & 7) == 4 && n->next_boundary - 1u < 240u && ppu_rendering(&n->ppu))
            return oam_busy(n);
        r = ppu_read(&n->ppu, a);
        /* (a bank switch turned the core's own access off, and a game reading
         * a nametable writes nothing that turns it on again) */
        if ((a & 7) == 7 && !ppu_fastw_on && !n->tile_loop &&
            (n->next_boundary - 1u >= 240u || !ppu_rendering(&n->ppu)))
            fastw_arm(n, n->next_boundary);
        return r;
    }
    if (a == 0x4016)
        return pad_read(n, 0);
    if (a == 0x4017)
        return pad_read(n, 1);
    if (a == 0x4015) {
        uint8_t r;
        apu_catch_up(n);
        r = apu_read_status(&n->apu);
        cpu_set_irq(&n->cpu, APU_IRQ_SOURCE, apu_irq(&n->apu));
        return r;
    }
    if (a >= 0x4020 && a < 0x6000)
        return mapper_ex_read(n, a);
    if (n->eeprom && a >= 0x6000)
        return ee_read(n, a);
    return (uint8_t)(a >> 8);           /* open bus */
}

/* Mappers with registers at $6000-$7FFF (those pages then go through
 * bus_write; reads stay direct). */
static void mapper_low_write(nes_t *n, uint16_t a, uint8_t v)
{
    if (n->bd) {
        bd_low_write(n, a, v);
        return;
    }
    switch (n->mapper) {
    case 34:                                 /* NINA-001 (and its RAM) */
        n->wram[a - 0x6000] = v;
        ppu_sync(n);
        if (a == 0x7FFD) map_prg32(n, v & 1);
        else if (a == 0x7FFE) map_chr4(n, 0, v & 15);
        else if (a == 0x7FFF) map_chr4(n, 1, v & 15);
        break;
    case 87:                                 /* Jaleco/Konami: bits swapped */
        ppu_sync(n);
        map_chr8(n, ((v & 1) << 1) | ((v >> 1) & 1));
        break;
    case 140:                                /* Jaleco JF-11/14 */
        ppu_sync(n);
        map_prg32(n, (v >> 4) & 3);
        map_chr8(n, v & 15);
        break;
    case 16:                                 /* Bandai FCG */
        if (n->sub_mapper != 5)
            fcg_write(n, a, v);
        break;
    case 184:                                /* Sunsoft-1 */
        ppu_sync(n);
        map_chr4(n, 0, v & 7);
        map_chr4(n, 1, 4 | ((v >> 4) & 7));
        break;
    default:
        break;
    }
}

static void bus_write_low(nes_t *n, uint16_t a, uint8_t v);

/* $2007 (bus_write) */
static __attribute__((noinline)) void write_2007(nes_t *n, uint16_t a, uint8_t v)
{
    /* $2007 outside the visible lines (or with rendering off) needs
     * none of bus_write_low's line-timing checks (Battletoads: ~350
     * a frame) */
    ppu_sync(n);
    if (n->next_boundary - 1u >= 240u || !ppu_rendering(&n->ppu)) {
        const uint32_t nb = n->next_boundary;
#if defined(__sh__) && defined(PPU_PAGE_4BPP)
        const int first = n->tile_loop && !ppu_fastw_on && !(n->ppu.v & 0x6000u);
#endif
        ppu_write(&n->ppu, a, v);
        fastw_arm(n, nb);                    /* the core can do the next ones */
#if defined(__sh__) && defined(PPU_PAGE_4BPP)
        /* the first CHR-RAM write after a new address or a new frame:
         * maybe in Battletoads' tile loop. Stop after this instruction,
         * then run_to() looks at PC */
        if (first && ppu_fastw_on)
            n->cpu.sh2_loop = 2;
#endif
    } else
        bus_write_low(n, a, v);
}

/* Kept tiny so a mapper write (games switch banks up to a hundred times a
 * frame) pays no big prologue: the board's own write function is called
 * directly, everything below $8000 goes on to bus_write_low, $2005-$2007 to
 * their own functions. (GCC will not put the prologue after the test in one
 * function, so each path is a call of its own: here none is needed.) */
static void bus_write(void *ctx, uint16_t a, uint8_t v)
{
    nes_t *n = ctx;
    uint32_t r;
    if (a >= 0x8000) {
        n->mwrite(n, a, v);
        return;
    }
    r = (uint32_t)(a & 0xE007) - 0x2005u;    /* $2005, $2006, $2007: 0-2 */
    if (r > 2u)
        bus_write_low(n, a, v);
    else if (r == 2u)
        write_2007(n, a, v);
    else
        nes_scroll_write(n, r + 5u, v);
}

/* The PPU increments v's fine Y at dot 256 of a visible line and copies t's
 * horizontal bits at dot 257. The emulator does both at the next line boundary
 * (dot 0), which is the same unless the CPU writes $2000/$2005/$2006/$2007 in
 * between: then the real PPU has already done them, and the write lands on
 * the result (a split written in hblank starts at fine Y 0, and a nametable
 * bit in $2000 waits for the next line). Do them now in that case; the
 * boundary skips them. (Don Doko Don's status bar: writes at dot ~282.)
 * The second $2006 write sets v itself, so it decides by a whole line which
 * row comes next. Splits made by an IRQ handler do it there, meant for hblank,
 * and land between CPU cycle 76 and 104 of the line as counted here: a store
 * has the time of its instruction's start (the 6502 writes 3 cycles later).
 * Cut at 90, the status bars of Lagrange Point
 * and Dragon Ball Z jumped a line up and down. They, Kirby and others ask for
 * the row that belongs on the next line, so all of these are after the
 * increment: from cycle 76 (writes meant for the middle of a line, Zelda II and
 * Flintstones, end at 71).
 * The others only from dot 270: the write's dot is known to a few CPU cycles, and
 * writes right at dot 256 (Kirby's bar at 249-261, SMB3's title at 258-264)
 * would flip between the two sides from frame to frame (a bar that jitters
 * by a line). */
static __attribute__((noinline)) void eol_early(nes_t *n)
{
    if (n->eol_done || !ppu_rendering(&n->ppu))
        return;
    ppu_end_visible_line(&n->ppu);
    n->eol_done = 1;
    n->ppu.line_dirty = 1;                   /* (keeps ppu_sync_slow's fast path off it) */
}

/* Does a write `at` so many cycles into a visible line come after its end (see eol_early)?
 * sets_v: the second one of $2006. A split that is in time in every frame stays where it is if its
 * interrupt comes late once: Armadillo's status bar is set at cycle 47-53, but in one frame of a hundred up
 * to cycle 90. From 82 on the bar would jump a line on a NES as well. */
static int scroll_late(nes_t *n, int sets_v, uint32_t line, uint32_t at)
{
    if (!sets_v)
        return at >= 90u;
    if (at < 76u) {
        n->split_line = (uint8_t)line;
        n->split_late = 0;
        return 0;
    }
    if (n->split_line != line || at >= 100u || n->split_late >= 4u)
        return 1;
    n->split_late++;
    return 0;
}

/* $2001 late in a visible line (after the dot-256 increment of v): if it
 * turns rendering on, this line's end did not move v (Battletoads: on at
 * dot 273 of line 14, and its sprite 0 hit needs the line it then lands
 * on); if it turns rendering off, the end already happened.
 * The write reaches the PPU 11 dots after the store starts (its 4th cycle), so the limit
 * is a store at dot 245, and it has to be exact: Micro Machines' screens have
 * theirs at 238-244 (v must move) and from 246 (it must not). */
static __attribute__((noinline)) void mask_late(nes_t *n, uint8_t v)
{
    const int was = ppu_rendering(&n->ppu) != 0, now = (v & 0x18) != 0;
    if (was == now || n->eol_done ||
        (n->cpu.cycles - n->cycle_base) * 3u - n->dot_rem - (n->next_boundary - 1u) * 341u < 245u)
        return;
    if (was)
        eol_early(n);
    else
        n->eol_done = 1;
}

/* Rendering turned off in the first part of a visible line (before dot 132): the line is
 * recorded again as one with rendering off, the backdrop's colour. (SMB3 turns it off for
 * the line above its status bar, at dot 337-345 of the line before: in some frames the
 * line had begun already and was drawn with tiles, so it flickered.) */
static __attribute__((noinline)) void off_early(nes_t *n, uint8_t v)
{
    ppu_t *const p = &n->ppu;
    const uint32_t line = n->next_boundary - 1u;
    const uint8_t was = p->mask;
    if (!ppu_rendering(p) || !p->snap)
        return;
    p->mask = v;                             /* (the write itself comes after this) */
    ppu_rerecord_line(p, (int)line, p->v);
    p->snap->line[line].x = ppu_off_colour(p);
    p->mask = was;
}

/* A $2006 write that sets v in the first part of a visible line (before dot
 * 132): the PPU fetches most of the line's tiles from the new address,
 * so the line is recorded again with it (the emulator records a line at its
 * start). (Esper Dream 2's
 * status bar: $2006 at dot 12-42 of the line after the mirroring switch;
 * recorded with the playfield's scroll, that line changed with the scroll.)
 * Its coarse X is taken as if v was set at the line's start (not moved by
 * the tiles fetched before the write: that flickered with the write's dot).
 * Dot 132 is about half the line's fetches, and away from where games
 * write: SMW 51-66 and 150-165, Daiku no Gen-san 2 up to 117, Zelda II and
 * Flintstones from 183 (a game writing at the limit would flip a line). */
static __attribute__((noinline)) void v_early(nes_t *n)
{
    const uint32_t nb = n->next_boundary;
    uint32_t d, k1;
    int x;
    uint16_t v;
    if (nb - 1u >= 240u || !ppu_rendering(&n->ppu) || !n->ppu.snap)
        return;
    d = (n->cpu.cycles - bcycle(n, nb - 1)) * 3u;
    if (d >= 132u)
        return;                              /* (most of the line's tiles: the old v) */
    (void)k1;
    /* as if from the line's start (its first two tiles come from the line
     * before): the tile the write lands on is not used, so a write moving by
     * a few dots between frames (ED2's text box: across a tile boundary) does
     * not shift the line, and with it how the Saturn's maps are shared */
    v = n->ppu.v;
    x = (int)(v & 31u) - 2;
    if (x < 0) {
        x += 32;
        v ^= 0x400;
    }
    v = (uint16_t)((v & ~0x1Fu) | (uint32_t)x);
    ppu_rerecord_line(&n->ppu, (int)nb - 1, v);
}

/* A $2000 write early in a visible line (before dot 132) that switches the
 * background pattern table: most of the line's tiles are fetched with the
 * new table, so the line is recorded again with it (Fantasy Zone's status
 * bar: $2000 lands at dot 0-30 of the bar's first line in some frames and
 * at the end of the line before in others; recorded with the playfield's
 * table, the bar's first row flickered).
 * The same for AxROM's switch to the other screen: Battletoads' "A Rare production"
 * does it at dot 278-296 of line 151, and in one frame of four at dot 0-14 of line 152,
 * which then showed a dash from the old screen. */
static __attribute__((noinline)) void line_again(nes_t *n)
{
    const uint32_t nb = n->next_boundary;
    if (nb - 1u >= 240u || !ppu_rendering(&n->ppu) || !n->ppu.snap)
        return;
    if ((n->cpu.cycles - bcycle(n, nb - 1)) * 3u >= 132u)
        return;
    {
        /* v as the line started, if it was drawing then (if not, v has not
         * moved since: the line starts where v is now) */
        const ppu_line_state_t *ls = &n->ppu.snap->line[nb - 1];
        ppu_rerecord_line(&n->ppu, (int)nb - 1,
                          (n->ppu.snap->rec[nb - 1] && ls->mask) ? ls->v : n->ppu.v);
    }
}

/* $2005 and $2006 (r = 5 or 6): what bus_write_low and ppu_write do for them,
 * in one short function. Games that split the screen write these mid-frame,
 * up to a few hundred times (Rad Racer II's road: every line); with the
 * line work between them, the long general path did not stay in the cache.
 * The SH-2 core calls it too ($2005/$2006 from translated code while the PPU
 * is drawing), without .Lsw_full's checks after a write: it must not change
 * the memory map, raise an interrupt, or add CPU cycles. */
__attribute__((noinline)) void nes_scroll_write(nes_t *n, uint32_t r, uint8_t v)
{
    ppu_t *const p = &n->ppu;
    uint32_t nb;
    ppu_sync_hot(n);
    nb = n->next_boundary;
    if (nb - 1u < 240u &&
        scroll_late(n, r == 6 && p->w, nb - 1u, (uint32_t)(n->cpu.cycles - bcycle(n, nb - 1))))
        eol_early(n);                        /* (see bus_write_low) */
    ppu_fastw_on = 0;
    p->open_bus = v;
    p->line_dirty = 1;
    if (r == 5) {
        if (!p->w) {
            p->t = (uint16_t)((p->t & 0xFFE0) | (v >> 3));
            p->x = v & 7;
            p->w = 1;
        } else {
            p->t = (uint16_t)((p->t & 0x8C1F) | ((v & 7) << 12) | ((v & 0xF8) << 2));
            p->w = 0;
        }
    } else if (!p->w) {
        p->t = (uint16_t)((p->t & 0x00FF) | ((v & 0x3F) << 8));
        p->w = 1;
    } else {
        p->t = (uint16_t)((p->t & 0xFF00) | v);
        p->v = p->t;
        p->w = 0;
        if (nb - 1u < 240u && ppu_rendering(p)) {
            v_early(n);                      /* (v set: maybe early in a line) */
            return;
        }
    }
    if (nb - 1u >= 240u || !ppu_rendering(p)) {
        if ((p->v & 0x6000u) || !n->tile_loop)
            fastw_arm(n, nb);
    }
}

static __attribute__((noinline)) void bus_write_low(nes_t *n, uint16_t a, uint8_t v)
{
    if (a >= 0x6000) {
        mapper_low_write(n, a, v);
        return;
    }
    if (a >= 0x2000 && a < 0x4000) {
        ppu_sync(n);
        {
            const uint32_t nb = n->next_boundary, r = a & 7u;
            if (r == 1 && nb - 1u < 240u && !ppu_rendering(&n->ppu) != !(v & 0x18))
                ppu_pal_split(&n->ppu);
            if (nb - 1u < 240u && (r == 0 || r >= 5) &&
                scroll_late(n, r == 6 && n->ppu.w, nb - 1u, (uint32_t)(n->cpu.cycles - bcycle(n, nb - 1))))
                eol_early(n);                /* $2000, $2005-$2007 after dot 270 (v set: see eol_early) */
            else if (r == 1 && nb - 1u < 240u) {
                const uint32_t c = (uint32_t)(n->cpu.cycles - bcycle(n, nb - 1));
                if (c >= 80u)
                    mask_late(n, v);         /* rendering switched after dot 256? */
                else if (c < 44u && !(v & 0x18))
                    off_early(n, v);
            }
        }
        if (n->m3irq && (a & 7) == 1) {
            mmc3_catch_up(n);                /* clocks only while rendering */
            ppu_write(&n->ppu, a, v);
            mmc3_retime(n);
            mmc3_predict(n);
        } else if (n->jy && (a & 7) == 1) {
            jy_catch_up(n);
            ppu_write(&n->ppu, a, v);
            jy_schedule(n);
        } else if (n->mapper == 5 && (a & 7) == 0) {
            const uint8_t was = n->ppu.ctrl;
            ppu_write(&n->ppu, a, v);
            if ((was ^ v) & 0x20)
                mmc5_chr(n);                 /* 8x16 sprites: the other CHR set */
        } else {
            const uint8_t was = n->ppu.ctrl;
            ppu_write(&n->ppu, a, v);
            const uint32_t nb = n->next_boundary;
            if (n->m3irq && (a & 7) == 0 && ((was ^ v) & 0x38))
                mmc3_retime(n);
            if (nb - 1u < 240u && ppu_rendering(&n->ppu)) {
                if ((a & 7) == 6 && !n->ppu.w)
                    v_early(n);              /* (v set: maybe early in a line) */
                else if ((a & 7) == 0 && ((was ^ v) & 0x10))
                    line_again(n);           /* (background table: the same) */
            } else if ((n->ppu.v & 0x6000u) || !n->tile_loop) {
                fastw_arm(n, nb);            /* (tile loop: its first $2007 does it) */
            }
        }
    } else if (a == 0x4014) {
        ppu_sync(n);
        uint16_t src = (uint16_t)(v << 8);
        uint8_t buf[256];
        int i;
        if (n->cpu.rmap[v]) {
            ppu_oam_dma(&n->ppu, n->cpu.rmap[v]);
        } else {
            for (i = 0; i < 256; i++)
                buf[i] = bus_read(n, (uint16_t)(src + i));
            ppu_oam_dma(&n->ppu, buf);
        }
        /* The CPU is halted for 513 cycles (514 on an odd cycle). */
        n->cpu.cycles += 513 + (n->cpu.cycles & 1);
    } else if (a == 0x4016) {
        n->pad_strobe = v & 1;
        if (n->pad_strobe) {
            n->pad_shift[0] = n->pad[0];
            n->pad_shift[1] = n->pad[1];
        }
    } else if (a <= 0x4013 || a == 0x4015 || a == 0x4017) {
        apu_reg_write(n, a, v);
    } else if (a >= 0x4020) {
        mapper_ex_write(n, a, v);            /* (116, J.Y.: $4020-$5FFF) */
    }
}

/* ------------------------------------------------------------------------ */

COLD_CODE
int nes_load(nes_t *n, const uint8_t *rom, uint32_t size, ppu_page_t *pool, int32_t pool_count)
{
    uint32_t prg_size, chr_size, off = 16;
    int mapper, p;
    size_t i;
    uint8_t *raw = (uint8_t *)n;

    if (size < 16 || rom[0] != 'N' || rom[1] != 'E' || rom[2] != 'S' || rom[3] != 0x1A)
        return -1;
    prg_size = (uint32_t)rom[4] * 0x4000u;
    chr_size = (uint32_t)rom[5] * 0x2000u;
    mapper = (rom[6] >> 4) | (rom[7] & 0xF0);
    if ((rom[7] & 0x0C) == 0x08)             /* NES 2.0: only the low byte matters here */
        mapper |= (rom[8] & 0x0F) << 8;
    if (mapper == 70 && (rom[7] & 0x0C) != 0x08 && (rom[6] & 0x08))
        mapper = 152;                        /* (plain iNES: marked by the four-screen bit) */
    if (mapper == 155)
        mapper = 1;                          /* (MMC1A: its RAM is always on, as here) */
    if (rom[6] & 0x04)
        off += 512;                          /* trainer */
    if (prg_size == 0 || off + prg_size + chr_size > size)
        return -2;
    if (!nes_mapper_supported(mapper))
        return -3;
    if (chr_size > PPU_MAX_ROM_PAGES * 0x400u)
        return -2;

    {
        const uint32_t ver = n->ppu.ciram_ver;   /* (goes on counting: the frontend
                                                  * still has the last game's) */
        for (i = 0; i < sizeof *n; i++)
            raw[i] = 0;
        n->ppu.ciram_ver = ver;
    }
    init_line_off();
    n->b_off = n->m3_off = line_off_tab[0];  /* (boards may look before the first frame) */

    n->prg = rom + off;
    n->prg_size = prg_size;
    n->chr = chr_size ? rom + off + prg_size : NULL;
    n->chr_size = chr_size;
    n->mapper = mapper;
    n->bd = (uint8_t)bd_board(mapper);
    n->rng_loop = (mapper == 0);
    n->tile_loop = (mapper == 7);
#ifdef __sh__
    z2_map = z2_map_here(n);
#endif
    n->battery = (rom[6] & 0x02) != 0;
    n->mirroring = (rom[6] & 1) ? PPU_MIRROR_VERTICAL : PPU_MIRROR_HORIZONTAL;

    cpu_init(&n->cpu, bus_read, bus_write, n);
    ppu_init(&n->ppu, &n->cpu, pool, pool_count);
    n->ppu.nt2_ram = ((rom[6] & 0x08) && (mapper == 4 || mapper == 206)) ? 2 : 0;   /* 4 KB of nametables */
    apu_init(&n->apu);

    /* CPU memory map: RAM and save RAM are direct; PRG pages are set by the
     * mapper; everything else goes through the callbacks. */
    n->ram_p = n->ram;
    n->pin_buf = 0;
    n->pin_count = 0;
    for (p = 0; p < 0x20; p++)
        n->cpu.rmap[p] = n->cpu.wmap[p] = n->ram + ((p & 7) << 8);
    for (p = 0x60; p < 0x80; p++)
        n->cpu.rmap[p] = n->cpu.wmap[p] = n->wram + ((p - 0x60) << 8);
    n->sub_mapper = ((rom[7] & 0x0C) == 0x08) ? rom[8] >> 4 : 0;   /* NES 2.0 */
    if (mapper == 78 && n->sub_mapper == 0 && (rom[6] & 0x08))
        n->sub_mapper = 3;                   /* (plain iNES Holy Diver: the same bit) */
    /* LZ93D50 with a serial EEPROM: 159 is mapper 16 submapper 5 with the
     * small one (X24C01); on 16 itself it is a 24C02, named by the NES 2.0
     * header's 256 bytes of NVRAM or a plain iNES header's battery bit */
    if (mapper == 159) {
        n->eeprom = 1;
        n->mapper = mapper = 16;
        n->sub_mapper = 5;
    } else if (mapper == 16 && n->sub_mapper != 4) {
        n->eeprom = ((rom[7] & 0x0C) == 0x08 ? (rom[10] >> 4) == 2 : n->battery) ? 2 : 0;
    }
    n->nina = mapper == 34 && (n->sub_mapper ? n->sub_mapper == 1 : chr_size > 0x2000u);
    n->m3nec = mapper == 4 && n->sub_mapper == 4;
    /* Camerica's $9000 mirroring is on Fire Hawk's board only; a plain iNES
     * header does not say which it is */
    n->firehawk = mapper == 71 && (n->sub_mapper == 1 || (rom[7] & 0x0C) != 0x08);
    /* VRC2 (no IRQ) or VRC4: mapper 22 and submapper 3 of 23/25 are VRC2;
     * otherwise VRC4, which does everything VRC2 games ask */
    n->vrc = (mapper == 22 || ((mapper == 23 || mapper == 25) && n->sub_mapper == 3)) ? 2
           : (mapper == 21 || mapper == 23 || mapper == 25) ? 4 : 0;
    n->jy = mapper == 90 || mapper == 209 || mapper == 211;
    if (mapper == 116)
        n->vrc = 2;                          /* (its VRC2 mode: VRC2b wiring) */
    n->irq_timer = mapper == 69 || n->vrc == 4 || n->jy || mapper == 16 || mapper == 65 ||
                   mapper == 24 || mapper == 26 || mapper == 5 || mapper == 85;
    n->m3irq = mapper == 4 || mapper == 48 || mapper == 64 || mapper == 118;
    n->mwrite = (mapper == 2 || mapper == 3 || mapper == 7) && n->sub_mapper == 2 ? conflict_write
              : mapper == 4 ? mmc3_write
              : (mapper == 90 || mapper == 209 || mapper == 211) ? jy_write
              : mapper == 118 ? m118_write
              : mapper == 7 ? axrom_write
              : mapper == 64 ? rambo_write
              : (mapper == 24 || mapper == 26) ? vrc6_write
              : mapper == 85 ? vrc7_write
              : (mapper == 16 && n->sub_mapper == 5) ? fcg_write
              : mapper_write;
#ifdef __sh__
    /* the core stores a $8000 write that only picks a register by itself */
    cpu_sh2_sel = (mapper == 4 || mapper == 118) ? &n->mmc3.select : 0;
    /* ... and MMC1's writes that only shift a bit in, or change the PRG bank */
    cpu_sh2_m1 = (mapper == 1 && n->sub_mapper != 5) ? &n->mmc1.shift : 0;
    m1_nes = n;
    cpu_sh2_same81 = mapper == 4;            /* (118 sets its nametables there) */
    cpu_sh2_pads = n->pad;
#endif
    n->chr_outer = 0;
    n->huang8k = mapper == 116 && n->sub_mapper == 2;
    n->latch_chr = mapper == 9 || mapper == 10;
    if (mapper == 87 || mapper == 140 || mapper == 184 || (mapper == 16 && n->sub_mapper != 5))
        for (p = 0x60; p < 0x80; p++)        /* registers, no RAM */
            n->cpu.wmap[p] = 0;
    if (n->bd)
        bd_load(n, rom);
    if (n->eeprom)
        for (p = 0x60; p < 0x80; p++)        /* reads give the EEPROM's data line */
            n->cpu.rmap[p] = n->cpu.wmap[p] = 0;
    if (n->nina)
        n->cpu.wmap[0x7F] = 0;
    cpu_map_changed(&n->cpu);

    n->prg16_mask = prg_size / 0x4000u - 1;      /* sizes are powers of two */
    n->prg8_mask = prg_size / 0x2000u - 1;
    n->mapper_irq_at = 0x40000000u;
    n->chr1k_mask = 7;                       /* (CHR may be another size: nes_chr_page) */
    while (n->chr1k_mask + 1u < chr_size / 0x400u)
        n->chr1k_mask = n->chr1k_mask * 2u + 1u;
    n->ppu.chr_writable = chr_size == 0 || mapper == 74 || mapper == 119;   /* (pages of CHR ROM never are) */
    mapper_init(n);
#ifdef __sh__
    cpu_sh2_jit_ram_code(0);
    cpu_sh2_jit_init(&n->cpu, n->prg, n->prg_size);
#endif
    return 0;
}
COLD_END

/* Is the end of the PRG worth pinning? Not on boards that switch all 32 KB
 * at once: nothing is fixed there, and pinning half of the last bank splits
 * it in host memory (the code region table was then rewritten on every switch
 * into or out of it). */
int nes_pin_useful(const nes_t *n)
{
    return !(n->mapper == 7 || n->mapper == 11 || n->mapper == 34 ||
             n->mapper == 66 || n->mapper == 140 || n->mapper == 79 || n->mapper == 86 ||
             n->mapper == 113 || n->mapper == 146);
}

void nes_pin_prg(nes_t *n, uint8_t *buf, uint32_t bytes)
{
    uint32_t i;
    bytes &= ~0x1FFFu;
    if (bytes > n->prg_size)
        bytes = n->prg_size;
    n->pin_buf = bytes ? buf : 0;
    n->pin_count = bytes / 0x2000u;
    n->pin_first = (n->prg_size - bytes) / 0x2000u;
    for (i = 0; i < bytes; i++)
        buf[i] = n->prg[n->prg_size - bytes + i];
#ifdef __sh__
    cpu_sh2_jit_rom2(n->pin_buf, bytes);
#endif
    mapper_init(n);                          /* map the pinned banks */
}

void nes_relocate_prg(nes_t *n, const uint8_t *prg)
{
    n->prg = prg;
    mapper_init(n);
#ifdef __sh__
    cpu_sh2_jit_init(&n->cpu, n->prg, n->prg_size);
#endif
}

void nes_reset(nes_t *n)
{
    n->cpu.s = 0;
    cpu_reset(&n->cpu);
    apu_init(&n->apu);
    n->apu_time = n->audio_start = n->cpu.cycles;
    n->apu_irq_at = n->cpu.cycles;
    if (n->alog) {
        n->alog->count = 0;
        n->alog->cycles = 0;
    }
    n->cycle_base = n->cpu.cycles;
    n->dot_rem = 0;
    n->m2nt_ver = 0xFFFFFFFFu;
    n->m2steady = 0;
}

/* ------------------------------------------------------------------------ */
/* Idle-loop skipping                                                       */

/* 6502 opcodes that may appear in a skippable wait loop: reads of memory
 * (non-indexed), compares, logic, shifts of A (Fantasy Zone: LDA $2002 /
 * ASL / BPL), branches, JMP, flag and register-transfer ops. Nothing that writes memory or touches the stack. 1 = allowed. */
static const uint8_t idle_ok[256] = {
    /* 0 */ 0,0,0,0,0,1,0,0,0,1,1,0,0,1,0,0,
    /* 1 */ 1,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0,
    /* 2 */ 0,0,0,0,1,1,0,0,0,1,1,0,1,1,0,0,
    /* 3 */ 1,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0,
    /* 4 */ 0,0,0,0,0,1,0,0,0,1,1,0,1,1,0,0,
    /* 5 */ 1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    /* 6 */ 0,0,0,0,0,0,0,0,0,0,1,0,0,0,0,0,
    /* 7 */ 1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    /* 8 */ 0,0,0,0,0,0,0,0,0,0,1,0,0,0,0,0,
    /* 9 */ 1,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0,
    /* A */ 1,0,1,0,1,1,1,0,1,1,1,0,1,1,1,0,
    /* B */ 1,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0,
    /* C */ 1,0,0,0,1,1,0,0,0,1,0,0,1,1,0,0,
    /* D */ 1,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0,
    /* E */ 1,0,0,0,1,1,0,0,0,0,1,0,1,1,0,0,
    /* F */ 1,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0,
};
static const uint8_t op_len[256] = {
    1,2,1,2,2,2,2,2,1,2,1,2,3,3,3,3, 2,2,1,2,2,2,2,2,1,3,1,3,3,3,3,3,
    3,2,1,2,2,2,2,2,1,2,1,2,3,3,3,3, 2,2,1,2,2,2,2,2,1,3,1,3,3,3,3,3,
    1,2,1,2,2,2,2,2,1,2,1,2,3,3,3,3, 2,2,1,2,2,2,2,2,1,3,1,3,3,3,3,3,
    1,2,1,2,2,2,2,2,1,2,1,2,3,3,3,3, 2,2,1,2,2,2,2,2,1,3,1,3,3,3,3,3,
    2,2,2,2,2,2,2,2,1,2,1,2,3,3,3,3, 2,2,1,2,2,2,2,2,1,3,1,3,3,3,3,3,
    2,2,2,2,2,2,2,2,1,2,1,2,3,3,3,3, 2,2,1,2,2,2,2,2,1,3,1,3,3,3,3,3,
    2,2,2,2,2,2,2,2,1,2,1,2,3,3,3,3, 2,2,1,2,2,2,2,2,1,3,1,3,3,3,3,3,
    2,2,2,2,2,2,2,2,1,2,1,2,3,3,3,3, 2,2,1,2,2,2,2,2,1,3,1,3,3,3,3,3,
};

static int is_branch(uint8_t op) { return (op & 0x1F) == 0x10; }

/*
 * Is the CPU sitting in a short loop that only reads memory? Scans from the
 * current PC for a backward branch/JMP to at or before it (loop of at most
 * 24 bytes), and checks every instruction of the loop. Reads must hit RAM or
 * ROM, or $2002 (*reads_ppu is then set).
 */
static uint16_t idle_loop_start;      /* first address of the loop found */
/* Counters a wait loop may count up while it waits (INC zp / INC abs of
 * RAM, e.g. a random seed: SMW's map screen spends most of its time so).
 * Skipping k times round adds k to each. */
static uint16_t idle_inc[2];
static uint16_t idle_dec;             /* a counter it counts down (0xFFFF: none): TwinBee 3's wait for sprite 0 */
static uint8_t  idle_inc_n;

/* operand address of a zp or abs instruction (else -1) */
static int32_t idle_ea(cpu6502_t *c, uint16_t a, uint8_t op)
{
    const uint8_t lo = op & 0x0F;
    if (op_len[op] == 2 && (lo == 4 || lo == 5 || lo == 6))
        return cpu_peek(c, (uint16_t)(a + 1));
    if (op_len[op] == 3 && op != 0x4C && op != 0x20)
        return cpu_peek(c, (uint16_t)(a + 1)) | (cpu_peek(c, (uint16_t)(a + 2)) << 8);
    return -1;
}

static int idle_loop_static(nes_t *n, uint16_t pc, int *reads_ppu)
{
    cpu6502_t *c = &n->cpu;
    uint16_t a = pc, start = 0;
    int i, found = 0;
    for (i = 0; i < 12 && !found; i++) {
        uint8_t op = cpu_peek(c, a);
        uint16_t next = (uint16_t)(a + op_len[op]);
        if (!idle_ok[op] && op != 0xE6 && op != 0xEE && op != 0xC6 && op != 0xCE)
            return 0;
        if (is_branch(op)) {
            uint16_t t = (uint16_t)(next + (int8_t)cpu_peek(c, (uint16_t)(a + 1)));
            if (t <= pc && pc - t < 24) {
                start = t;
                found = 1;
            }
        } else if (op == 0x4C) {
            uint16_t t = (uint16_t)(cpu_peek(c, (uint16_t)(a + 1)) | (cpu_peek(c, (uint16_t)(a + 2)) << 8));
            if (t > pc || pc - t >= 24)
                return 0;                    /* jumps elsewhere */
            start = t;
            found = 1;
        }
        a = next;
    }
    if (!found)
        return 0;
    idle_loop_start = start;
    /* check the whole loop body, from its start to the closing branch */
    *reads_ppu = 0;
    idle_inc_n = 0;
    idle_dec = 0xFFFF;
    for (a = start; a < pc + 24; ) {
        uint8_t op = cpu_peek(c, a);
        int mode_abs = (op_len[op] == 3) && op != 0x4C;
        if (op == 0xC6 || op == 0xCE) {
            /* a time-out: DEC of a counter in RAM, then BNE forward to a load
             * (what it jumps over runs only when the counter gets to 0, and
             * the skipping stops before that) */
            const uint16_t ea = (uint16_t)idle_ea(c, a, op), b = (uint16_t)(a + op_len[op]);
            const uint8_t d = cpu_peek(c, (uint16_t)(b + 1));
            const uint16_t t = (uint16_t)(b + 2 + d);
            const uint8_t nx = cpu_peek(c, t);
            if (ea >= 0x2000 || idle_dec != 0xFFFF || idle_inc_n || cpu_peek(c, b) != 0xD0 || d >= 16 ||
                !(nx == 0xA5 || nx == 0xAD || nx == 0xA9))
                return 0;
            idle_dec = ea & 0x7FF;
            a = t;
            continue;
        }
        if (idle_dec != 0xFFFF && op != 0x4C) {
            const int32_t e = idle_ea(c, a, op);
            if (op == 0xE6 || op == 0xEE || (e >= 0 && e < 0x2000 && ((uint32_t)e & 0x7FF) == idle_dec))
                return 0;                    /* (nothing else may look at it) */
        }
        if (op == 0xE6 || op == 0xEE) {
            /* a counter in RAM; the next instruction must load a register
             * (so that nothing tests what the INC left in N and Z) */
            const uint16_t ea = (uint16_t)idle_ea(c, a, op);
            const uint8_t nx = cpu_peek(c, (uint16_t)(a + op_len[op]));
            if (ea >= 0x2000 || idle_inc_n >= 2 ||
                !(nx == 0xA5 || nx == 0xAD || nx == 0xA9 || nx == 0xA6 || nx == 0xAE ||
                  nx == 0xA2 || nx == 0xA4 || nx == 0xAC || nx == 0xA0))
                return 0;
            idle_inc[idle_inc_n++] = ea & 0x7FF;
            a = (uint16_t)(a + op_len[op]);
            continue;
        }
        if (!idle_ok[op])
            return 0;
        if (mode_abs) {
            uint16_t ea = (uint16_t)(cpu_peek(c, (uint16_t)(a + 1)) | (cpu_peek(c, (uint16_t)(a + 2)) << 8));
            if (ea == 0x2002 || (ea & 0xE007) == 0x2002)
                *reads_ppu = 1;
            else if (!c->rmap[ea >> 8])
                return 0;                    /* other I/O: not idle */
        }
        if (is_branch(op) || op == 0x4C) {
            uint16_t t = (op == 0x4C)
                ? (uint16_t)(cpu_peek(c, (uint16_t)(a + 1)) | (cpu_peek(c, (uint16_t)(a + 2)) << 8))
                : (uint16_t)(a + 2 + (int8_t)cpu_peek(c, (uint16_t)(a + 1)));
            if (t == start) {                /* reached the closing branch */
                uint16_t b;
                if (!idle_inc_n)
                    return 1;
                /* nothing in the loop may read a counter */
                for (b = start; b <= a; b = (uint16_t)(b + op_len[cpu_peek(c, b)])) {
                    const uint8_t o = cpu_peek(c, b);
                    const int32_t e = idle_ea(c, b, o);
                    uint32_t q;
                    if (o == 0xE6 || o == 0xEE || e < 0 || e >= 0x2000)
                        continue;
                    for (q = 0; q < idle_inc_n; q++)
                        if (((uint32_t)e & 0x7FF) == idle_inc[q])
                            return 0;
                }
                return 1;
            }
        }
        a = (uint16_t)(a + op_len[op]);
    }
    return 0;
}

/* k rounds of a loop that counts RAM byte z down by d, but none in which it
 * gets to 0: returns how many, and counts them */
static uint32_t idle_dec_skip(nes_t *n, uint32_t z, uint32_t d, uint32_t k)
{
    const uint32_t most = d ? (uint8_t)(n->ram_p[z] - 1u) / d : 0;
    if (k > most)
        k = most;
    n->ram_p[z] = (uint8_t)(n->ram_p[z] - k * d);
    return k;
}

/* Step the C core until PC returns to `pc` (one loop iteration). */
static int step_iteration(cpu6502_t *c, uint16_t pc, uint32_t *len)
{
    uint32_t start = c->cycles;
    int i;
    for (i = 0; i < 16; i++) {
        cpu_step(c);
        if (c->pc == pc) {
            *len = c->cycles - start;
            return 1;
        }
    }
    return 0;
}

/*
 * If the CPU is in a pure wait loop, skip whole iterations up to just before
 * `deadline` (the next event that could change what the loop reads). The
 * loop's state is verified to repeat exactly over two iterations first, so
 * the result is identical to running it.
 */
static int try_idle_skip(nes_t *n, uint32_t deadline)
{
    cpu6502_t *c = &n->cpu;
    const uint16_t pc = c->pc;
    int reads_ppu;
    uint32_t len1, len2, room, k;
    uint8_t a, x, y, s, p, status0 = 0;

    if (c->jammed || c->nmi_pending || (c->irq_line && !c->i))
        return 0;
    if (!idle_loop_static(n, pc, &reads_ppu))
        return 0;
    if (reads_ppu) {
        ppu_sync(n);
        status0 = n->ppu.status;
    }
    if (!step_iteration(c, pc, &len1))
        return 0;
    a = c->a; x = c->x; y = c->y; s = c->s; p = cpu_get_p(c);
    if (!step_iteration(c, pc, &len2) || len1 != len2 ||
        a != c->a || x != c->x || y != c->y || s != c->s || p != cpu_get_p(c))
        return 0;
    if (reads_ppu) {
        /* (Worked out after the two iterations above, which may have
         * passed a line boundary.) $2002 can change at a known sprite 0 hit, or at the start of the
         * first line that could find a hit or a sprite overflow (both are
         * discovered lazily when that line starts). */
        uint32_t line;
        ppu_sync(n);
        if (n->ppu.status != status0)
            return -1;                       /* changed after the loop read it */
        if (n->hit_pending && (int32_t)(n->hit_at - deadline) < 0)
            deadline = n->hit_at;
        line = ppu_status_change_line(&n->ppu, n->next_boundary, lines_ahead(n, deadline));
        if (line <= 240 && (int32_t)(bcycle(n, line) - deadline) < 0)
            deadline = bcycle(n, line);
    }
    if ((int32_t)(deadline - c->cycles) <= (int32_t)(2 * len2))
        return -1;                           /* a wait loop, but too close */
    room = deadline - c->cycles;
    k = room / len2 - 1;                     /* leave the last iteration to run */
    if (idle_dec != 0xFFFF)
        k = idle_dec_skip(n, idle_dec, 1, k);
    {
        uint32_t q;
        for (q = 0; q < idle_inc_n; q++)
            n->ram_p[idle_inc[q]] = (uint8_t)(n->ram_p[idle_inc[q]] + k);
    }
    c->cycles += k * len2;
    n->idle_skipped += k * len2;
    return 1;
}

#define RUN_CHUNK 8192u

#ifdef __sh__
/*
 * The SH-2 core stops whenever a short backward branch closes a loop (unless
 * the loop is in cpu.noidle_map). The first stop checks the loop's code and
 * takes a snapshot of the registers; the next stop at the same place, right
 * after one more time round, compares: the same state means a pure wait loop
 * that will go round identically until something it reads can change, so
 * whole iterations are skipped up to that point (exactly as running them
 * would end). Loops that are not wait loops go into noidle_map and are never
 * stopped at again this frame.
 */
static struct {
    uint32_t cycles, len;          /* len: cycles of the last time round (0: none yet) */
    uint16_t pc, irqs;
    uint8_t a, x, y, s, p, reads_ppu, armed, status;
    uint8_t inc_n, tries;          /* (inc_n + 4: it counts one down) */
    uint16_t inc[2];               /* counters the loop counts up (idle_inc) */
    uint16_t dec;                  /* and down (idle_dec) */
    uint8_t inc_v[2], dec_v;       /* what they were at the last stop: the core may go
                                    * round more than once from stop to stop (part of the
                                    * loop not translated), and counts them each time */
} arm;

/* The loop has counters: note them at a stop (k = 0), or count k of the last times
 * round, but only as many as keep the one that goes down from 0. Returns how many. */
static __attribute__((noinline)) uint32_t arm_count(nes_t *n, uint32_t k)
{
    uint8_t *const dn = &n->ram_p[arm.dec & 0x7FFu];
    uint32_t q;
    if (k) {
        if (arm.inc_n & 4u)
            k = idle_dec_skip(n, arm.dec, (uint8_t)(arm.dec_v - *dn), k);
        for (q = 0; q < (arm.inc_n & 3u); q++) {
            uint8_t *const up = &n->ram_p[arm.inc[q]];
            *up = (uint8_t)(*up + k * (uint8_t)(*up - arm.inc_v[q]));
        }
    }
    arm.dec_v = *dn;
    for (q = 0; q < 2; q++)
        arm.inc_v[q] = n->ram_p[arm.inc[q]];
    return k;
}
#define ARM_MARK(n) do { if (arm.inc_n) (void)arm_count(n, 0); } while (0)

/*
 * Donkey Kong (and other early Nintendo games) spend most of each frame in
 * "JSR random; JMP back", stepping a 64-bit shift-register random number
 * generator at $18-$1F until the NMI. That is real work - how far the
 * generator gets decides the randomness - but it is a pure function of
 * those 8 bytes, so whole iterations can be run here at native speed with
 * exactly the same result and timing.
 */
static const uint8_t rng_loop[] = { 0x20, 0xED, 0xF4, 0x4C, 0xE1, 0xC7 };     /* $C7E1 */
static const uint8_t rng_body[] = {                                          /* $F4ED */
    0xA5, 0x18, 0x29, 0x02, 0x85, 0x00, 0xA5, 0x19, 0x29, 0x02, 0x45, 0x00,
    0x18, 0xF0, 0x01, 0x38, 0x66, 0x18, 0x66, 0x19, 0x66, 0x1A, 0x66, 0x1B,
    0x66, 0x1C, 0x66, 0x1D, 0x66, 0x1E, 0x66, 0x1F, 0x60 };

static int rng_loop_here(nes_t *n, uint16_t pc)
{
    cpu6502_t *c = &n->cpu;
    uint32_t i;
    if (pc != 0xC7E1 || !c->rmap[0xC7] || !c->rmap[0xF4] || !c->rmap[0xF5])
        return 0;
    for (i = 0; i < sizeof rng_loop; i++)
        if (cpu_peek(c, (uint16_t)(0xC7E1 + i)) != rng_loop[i])
            return 0;
    for (i = 0; i < sizeof rng_body; i++)
        if (cpu_peek(c, (uint16_t)(0xF4ED + i)) != rng_body[i])
            return 0;
    return 1;
}

static void rng_loop_run(nes_t *n, uint32_t deadline)
{
    cpu6502_t *c = &n->cpu;
    uint8_t *r = n->ram_p + 0x18, t0 = 0, t1 = 0, carry = c->c;
    uint32_t cyc = c->cycles, done = 0;

    if (c->jammed || c->nmi_pending || (c->irq_line && !c->i))
        return;
    /* one time round: JSR 6, 18, BEQ taken 3 (or 2 + SEC 2), 8 x ROR zp 5,
     * RTS 6, JMP 3 = 76 or 77 cycles; leave the last two to the core */
    while ((int32_t)(deadline - cyc) > 3 * 77) {
        int i;
        t0 = r[0] & 2;
        t1 = (uint8_t)((r[1] & 2) ^ t0);
        carry = t1 ? 1 : 0;
        cyc += t1 ? 77 : 76;
        for (i = 0; i < 8; i++) {
            const uint8_t out = r[i] & 1;
            r[i] = (uint8_t)((r[i] >> 1) | (carry << 7));
            carry = out;
        }
        done++;
    }
    if (!done)
        return;
    n->ram_p[0x00] = t0;
    c->a = t1;
    c->c = carry;
    c->n_val = r[7];
    c->z_val = r[7];
    n->idle_skipped += cyc - c->cycles;
    c->cycles = cyc;
}

/*
 * Battletoads draws its moving tiles with a loop in RAM: 16 times
 * LDY base+i,X / STY $2007, then ADC #$10 / TAX / BNE, ~350 bytes a frame.
 * A time round is one tile and depends on nothing but the bytes copied, so
 * it is done here a tile (or the part of one that fits before `deadline`) at
 * a time, with the same result and cycle count. Only while the PPU allows
 * $2007 writes without a look at the rest (ppu_fastw_t, armed by the first
 * write, which C handles). Started after that write (tile_loop: the core is
 * asked to stop there) and whenever a run starts inside the loop.
 */
#define TL_PC    0x0795u
#define TL_PAIRS 16u
#define TL_INSIDE(c) ((uint32_t)(c)->pc - TL_PC < 6u * TL_PAIRS)

static void tile_loop_run(nes_t *n, uint32_t deadline)
{
    static const uint8_t tail[] = { 0x69, 0x10, 0xAA, 0xD0, 0x9B };
    cpu6502_t *c = &n->cpu;
    const uint8_t *r = n->ram_p + TL_PC;
    const uint32_t base = r[1] | ((uint32_t)r[2] << 8);
    uint32_t k = (uint32_t)c->pc - TL_PC, i, loaded;

    if (!ppu_fastw_on || k >= 6 * TL_PAIRS || k % 3 != 0)
        return;
    loaded = k % 6;                          /* at the STY: its LDY is done */
    k /= 6;
    if (c->jammed || c->nmi_pending || (c->irq_line && !c->i) || c->c)
        return;
    for (i = 0; i < TL_PAIRS; i++) {
        const uint8_t *q = r + 6 * i;
        if (q[0] != 0xBC || (q[1] | ((uint32_t)q[2] << 8)) != base + i ||
            q[3] != 0x8C || q[4] != 0x07 || q[5] != 0x20)
            return;
    }
    for (i = 0; i < sizeof tail; i++)
        if (r[6 * TL_PAIRS + i] != tail[i])
            return;
    if ((int32_t)(ppu_fastw.until - deadline) < 0)
        deadline = ppu_fastw.until;

    for (;;) {
        const uint32_t from = base + c->x, sum = (uint32_t)c->a + 0x10u;
        const int32_t room = (int32_t)(deadline - c->cycles);
        const uint8_t *page = c->rmap[(from >> 8) & 0xFF];
        uint32_t cyc = 0, end = TL_PAIRS;
        uint8_t buf[TL_PAIRS];
        const uint8_t *src;
        if (from < 0x8000u || from + TL_PAIRS > 0x10000u || !page)
            return;
        /* the pairs that end before the deadline. LDY abs,X takes a cycle
         * more when it crosses a page; worst case here, exact below */
        if (room <= (int32_t)((TL_PAIRS - k) * 9u + 7u)) {
            if (room <= 9)
                return;
            end = k + ((uint32_t)room - 1u) / 9u;
            if (end > TL_PAIRS)
                end = TL_PAIRS;
        }
        if ((from & 0xFFu) <= 0x100u - TL_PAIRS) {
            src = page + (from & 0xFFu);
        } else {
            for (i = 0; i < TL_PAIRS; i++)
                buf[i] = cpu_peek(c, (uint16_t)(from + i));
            src = buf;
        }
        cyc = (end - k) * 8u;
        if (((from + TL_PAIRS - 1) >> 8) != (base >> 8))
            for (i = k; i < end; i++)
                cyc += ((base + i) >> 8) != ((from + i) >> 8);
        if (loaded) {
            cyc -= 4u + (((base + k) >> 8) != ((from + k) >> 8));
            loaded = 0;
        }
        if (!ppu_fastw_tile(src, (int)k, (int)end))
            return;
        c->y = src[end - 1];
        c->n_val = c->z_val = c->y;
        c->cycles += cyc;
        c->pc = (uint16_t)(TL_PC + 6u * end);
        if (end < TL_PAIRS || (int32_t)(deadline - c->cycles) <= 7)
            return;                          /* (the rest: the core) */
        c->v = ((~(c->a ^ 0x10u) & (c->a ^ sum)) & 0x80u) != 0;
        c->c = sum > 0xFFu;
        c->a = c->x = c->n_val = c->z_val = (uint8_t)sum;
        k = 0;
        if (!c->a) {
            c->cycles += 2u + 2u + 2u;
            c->pc = (uint16_t)(TL_PC + 6u * TL_PAIRS + sizeof tail);
            return;
        }
        c->cycles += 2u + 2u + 3u;
        c->pc = TL_PC;
        if (c->c)
            return;
    }
}

/*
 * Metroid's title (FDS) waits for the NMI in two loops, one in the other:
 *   top:  TAY / in: LDA zp / BNE out / INY / CPY #k / BNE in / INC count / JMP top
 * (with A = the flag, 0, at the top). The flag does not change by itself, so all this
 * does is count, 12 k + 10 cycles a time round. The core stops at the BNE back to
 * `in`: from there, the rounds up to the deadline are done here. Any flag, k and
 * counter in RAM. Returns 0 if the code at pc is something else.
 */
COLD_CODE
static __attribute__((noinline)) int count_loop_run(nes_t *n, uint16_t pc, uint32_t deadline)
{
    static const uint8_t code[16] = {
        0xA8, 0xA5, 0, 0xD0, 0, 0xC8, 0xC0, 0, 0xD0, 0xF7, 0xEE, 0, 0, 0x4C, 0, 0 };
    cpu6502_t *c = &n->cpu;
    const uint16_t top = (uint16_t)(pc - 1);
    uint8_t b[16];
    uint32_t i, k, at, first, len;
    int32_t room;
    if (cpu_peek(c, pc) != 0xA5 || (top & 0xFF) > 0xF0)
        return 0;                            /* (in one page: no cycles more for branches) */
    for (i = 0; i < 16; i++) {
        b[i] = cpu_peek(c, (uint16_t)(top + i));
        if (code[i] && b[i] != code[i])
            return 0;
    }
    at = (uint32_t)b[11] | (uint32_t)b[12] << 8;
    if ((b[14] | (uint32_t)b[15] << 8) != top || at >= 0x2000u || (at & 0x7FFu) == b[2])
        return 0;
    if (c->a || n->ram_p[b[2]] || c->y >= b[7] || c->jammed || c->nmi_pending || (c->irq_line && !c->i))
        return 1;                            /* (not now: about to end) */
    first = 12u * (b[7] - c->y) + 8u;        /* to the top, with one more counted */
    len = 12u * b[7] + 10u;
    room = (int32_t)(deadline - c->cycles) - (int32_t)first;
    if (room > 0) {
        k = ((uint32_t)room - 1u) / len;
        at &= 0x7FFu;
        n->ram_p[at] = (uint8_t)(n->ram_p[at] + k + 1u);
        c->n_val = c->z_val = n->ram_p[at];
        c->y = b[7];
        c->c = 1;
        c->pc = top;
        c->cycles += first + k * len;
        n->idle_skipped += first + k * len;
    }
    return 1;
}
COLD_END

/*
 * A wait loop that calls a routine to look: "top: JSR look / JMP top", where look only
 * reads and compares (Bible Adventures' main loop waits so for its next frame, some
 * 40 % of the time). What is run is not known from the loop's own bytes, so
 * the way it goes now is followed, one instruction at a time and each looked at before it
 * is run: only what idle_ok allows, JSR and RTS, and reads of RAM or ROM. If it comes
 * back to the top with every register as it was there, the next times round are the same (all that
 * is written are the return addresses, always the same ones), and they are skipped up to
 * the deadline. All that runs here is what the game would run, so it can stop anywhere.
 */
static struct { uint16_t pc; uint8_t n; } call_no[8];    /* loops seen: how often each led to real work since it last was a wait */

COLD_CODE
static __attribute__((noinline)) void call_loop_run(nes_t *n, uint16_t pc, uint32_t deadline)
{
    cpu6502_t *c = &n->cpu;
    uint8_t *no;
    uint32_t i, k, round;

    i = (pc ^ ((uint32_t)pc >> 3)) & 7u;
    no = &call_no[i].n;
    if (call_no[i].pc != pc) {
        call_no[i].pc = pc;
        *no = 0;
    }
    if (*no >= 8 && (n->frame & 31u)) {    /* never was one: seldom tried */
        c->noidle_map[pc & 0xFF] = (uint8_t)(pc >> 8);
        return;
    }
    if (c->jammed || c->nmi_pending || (c->irq_line && !c->i))
        return;                              /* (not now) */
    for (round = 0; round < 3; round++) {
        const uint8_t a = c->a, x = c->x, y = c->y, s = c->s, p = cpu_get_p(c);
        const uint32_t from = c->cycles;
        uint32_t calls = 0, len;
        if (s < 8)
            goto work;
        for (i = 0; i < 32; i++) {
            const uint8_t op = cpu_peek(c, c->pc);
            if ((int32_t)(deadline - c->cycles) <= 8)
                return;                      /* (no instruction may end behind it) */
            if (op == 0x20) {
                calls++;
            } else if (op == 0x60) {
                if (calls-- == 0)
                    goto work;
            } else if (!idle_ok[op]) {
                goto work;
            } else if (op_len[op] == 3 && op != 0x4C) {
                const uint32_t hi = cpu_peek(c, (uint16_t)(c->pc + 2));
                if (!c->rmap[hi] || (hi < 0x20u && (hi & 7u) == 1u))
                    goto work;               /* (registers; the stack) */
            }
            cpu_step(c);
            if (c->pc == pc && calls == 0)
                break;
        }
        if (i == 32)
            goto work;
        len = c->cycles - from;
        if (a != c->a || x != c->x || y != c->y || s != c->s || p != cpu_get_p(c))
            continue;                        /* (the first time: from the code before it) */
        if ((int32_t)(deadline - c->cycles) > (int32_t)(2 * len)) {
            k = (deadline - c->cycles) / len - 1;
            c->cycles += k * len;
            n->idle_skipped += k * len;
        }
        *no = 0;
        return;
    }
work:
    /* Its work for a frame may just be due: look again next time, but not for ever */
    if (*no < 8)
        (*no)++;
    if (*no >= 3)
        c->noidle_map[pc & 0xFF] = (uint8_t)(pc >> 8);
}
COLD_END

static void loop_stop(nes_t *n, uint32_t target)
{
    cpu6502_t *c = &n->cpu;
    const uint16_t pc = c->pc;
    const uint8_t p = cpu_get_p(c);
    int reads_ppu;

    if (n->rng_loop == 1)                    /* NROM: check the code once */
        n->rng_loop = rng_loop_here(n, 0xC7E1) ? 2 : 0;
    if (n->rng_loop == 2 && pc == 0xC7E1) {
        rng_loop_run(n, target);
        return;
    }

    if (arm.armed && arm.pc == pc && arm.irqs == c->sh2_pad) {
        const uint32_t len = c->cycles - arm.cycles;
        if (arm.a == c->a && arm.x == c->x && arm.y == c->y && arm.s == c->s && arm.p == p &&
            len > 0 && len < 64) {
            uint32_t deadline = target;
            if (len != arm.len) {
                /* Only once two times round took the same: the program may
                 * have left the loop and come back (two waits for vblank in a
                 * row: Flintstones, Kart Fighter), and that detour is not the
                 * loop's length. */
                arm.len = len;
                arm.cycles = c->cycles;
                ARM_MARK(n);
                return;
            }
            if (!(c->jammed || c->nmi_pending || (c->irq_line && !c->i))) {
                if (arm.reads_ppu) {
                    uint32_t line;
                    ppu_sync(n);
                    if (n->ppu.status != arm.status) {
                        /* $2002 changed during the last time round, maybe
                         * after the loop read it: let it run */
                        arm.status = n->ppu.status;
                        arm.cycles = c->cycles;
                        ARM_MARK(n);
                        return;
                    }
                    if (n->hit_pending && (int32_t)(n->hit_at - deadline) < 0)
                        deadline = n->hit_at;
                    line = ppu_status_change_line(&n->ppu, n->next_boundary, lines_ahead(n, deadline));
                    if (line <= 240 && (int32_t)(bcycle(n, line) - deadline) < 0)
                        deadline = bcycle(n, line);
                }
                if ((int32_t)(deadline - c->cycles) > (int32_t)(2 * len)) {
                    uint32_t k = (deadline - c->cycles) / len - 1;
                    if (arm.inc_n)
                        k = arm_count(n, k);
                    c->cycles += k * len;
                    n->idle_skipped += k * len;
                }
            }
            arm.cycles = c->cycles;            /* stays armed */
            ARM_MARK(n);
            return;
        }
        if (len > 0 && len < 64 && arm.reads_ppu && arm.tries &&
            arm.x == c->x && arm.y == c->y && arm.s == c->s) {
            /* Only what it read is different: $2002 changes while a game waits
             * for vblank (the sprite flags go at the end of the last one).
             * Look again, a few times; giving up here made Kart Fighter read
             * $2002 2,000 times in a frame. */
            ppu_sync(n);
            arm.status = n->ppu.status;
            arm.a = c->a;
            arm.p = p;
            arm.len = 0;
            arm.cycles = c->cycles;
            ARM_MARK(n);
            arm.tries--;
            return;
        }
        if (len > 0 && len < 64 && arm.len == 0) {
            /* The first time round: the registers when the loop was found
             * may be from the code before it (SMB2 (J)'s LDA $00 / JMP: A was
             * still the value from before the LDA). Look again from here. */
            arm.a = c->a; arm.x = c->x; arm.y = c->y; arm.s = c->s; arm.p = p;
            arm.len = len;
            arm.cycles = c->cycles;
            ARM_MARK(n);
            return;
        }
        if (len > 0 && len < 64) {
            /* went round, but changed something: not a wait loop */
            c->noidle_map[pc & 0xFF] = (uint8_t)(pc >> 8);
            arm.armed = 0;
            return;
        }
    }
    /* FDS: JMP to itself: nothing changes until an interrupt, so no need to
     * see it go round first (the BIOS waits so for every byte from the disk:
     * three stops a byte made loading frames three times too long). Only
     * there, and only here, before the loop is armed: the look cost cartridge
     * games up to 1.4 % at the top of loop_stop. */
    if (n->mapper == 20 && cpu_peek(c, pc) == 0x4C && cpu_peek(c, (uint16_t)(pc + 1)) == (uint8_t)pc &&
        cpu_peek(c, (uint16_t)(pc + 2)) == (uint8_t)(pc >> 8) &&
        !(c->jammed || c->nmi_pending || (c->irq_line && !c->i))) {
        if ((int32_t)(target - c->cycles) > 6) {
            const uint32_t k = (target - c->cycles) / 3u - 1u;
            c->cycles += k * 3u;
            n->idle_skipped += k * 3u;
        }
        arm.armed = 0;
        return;
    }
    if (n->mapper == 20 && count_loop_run(n, pc, target)) {
        arm.armed = 0;
        return;
    }
    if (z2_map && (pc == 0x892D || pc == 0x8C39) && n->mmc1.prg == 0) {
        z2_map_run(n, target);
        arm.armed = 0;
        return;
    }
    if (!idle_loop_static(n, pc, &reads_ppu) || idle_loop_start != pc) {
        if (cpu_peek(c, pc) == 0x20 || cpu_peek(c, (uint16_t)(pc + 2)) == 0x20)
            call_loop_run(n, pc, target);
        else
            c->noidle_map[pc & 0xFF] = (uint8_t)(pc >> 8);
        arm.armed = 0;
        return;
    }
    arm.pc = pc;
    arm.irqs = c->sh2_pad;
    arm.len = 0;
    arm.a = c->a; arm.x = c->x; arm.y = c->y; arm.s = c->s; arm.p = p;
    arm.reads_ppu = (uint8_t)reads_ppu;
    arm.tries = 6;
    arm.inc_n = (uint8_t)(idle_inc_n + (idle_dec != 0xFFFF ? 4u : 0u));
    arm.inc[0] = idle_inc[0];
    arm.inc[1] = idle_inc[1];
    arm.dec = idle_dec;
    arm.cycles = c->cycles;
    ARM_MARK(n);
    if (reads_ppu) {
        ppu_sync(n);
        arm.status = n->ppu.status;
    }
    arm.armed = 1;
}
#endif

static void run_to(nes_t *n, uint32_t target)
{
    while ((int32_t)(target - n->cpu.cycles) > 0) {
        uint32_t lim = target, left;
        if (n->m3irq) {
            /* the scanline IRQ, exactly (also one set up while running,
             * e.g. by the IRQ handler for a second split) */
            if ((int32_t)(n->cpu.cycles - n->mapper_irq_at) >= 0) {
                mmc3_catch_up(n);
                mmc3_predict(n);
            }
            if ((int32_t)(n->mapper_irq_at - n->cpu.cycles) > 0 &&
                (int32_t)(n->mapper_irq_at - lim) < 0)
                lim = n->mapper_irq_at;
        } else if (n->irq_timer) {
            if ((int32_t)(n->cpu.cycles - n->mapper_irq_at) >= 0)
                timer_due(n);
            if ((int32_t)(n->mapper_irq_at - lim) < 0)
                lim = n->mapper_irq_at;
        }
#ifdef __sh__
        if (n->tile_loop && TL_INSIDE(&n->cpu))
            tile_loop_run(n, lim);
#endif
        left = lim - n->cpu.cycles;
        CPU_RUN(&n->cpu, left > RUN_CHUNK ? RUN_CHUNK : left);
        if (n->cpu.sh2_loop == 2) {          /* stopped by a write: look again */
            n->cpu.sh2_loop = 0;
            continue;
        }
#ifdef __sh__
        if (n->cpu.sh2_loop) {
            n->cpu.sh2_loop = 0;
            if ((int32_t)(lim - n->cpu.cycles) > 0)
                loop_stop(n, lim);
            continue;
        }
        arm.armed = 0;
#endif
        if ((int32_t)(lim - n->cpu.cycles) > (int32_t)RUN_CHUNK)
            try_idle_skip(n, lim);
    }
}

#define DOTS_PER_LINE  341u
#define LINES          262u

/* CPU cycle at which PPU dot d of this frame begins. */
static inline uint32_t at_dot(const nes_t *n, uint32_t d)
{
    return n->cycle_base + (n->dot_rem + d) / 3u;
}

static uint32_t mmc3_clock_at(const nes_t *n, uint32_t k)
{
    return m3_at(n, k);
}

static void init_line_off(void)
{
    uint32_t p, b;
    for (p = 0; p < 3; p++) {
        uint32_t c = 0, r = p;
        for (b = 0; b <= 240; b++) {
            line_off_tab[p][b] = (int16_t)c;
            c += 113u;
            r += 2u;
            if (r >= 3u) {
                c++;
                r -= 3u;
            }
        }
    }
}

/* The PPU dot at which A12 rises in a line: at the sprite fetches (260), or
 * with the background at $1000 and 8x8 sprites at $0000 as the next line's
 * tiles are fetched (324). (8x16 sprites: by their tiles; taken as 260.) */
static uint32_t mmc3_dot(const nes_t *n)
{
    return (n->ppu.ctrl & 0x38) == 0x10 ? 324u : 260u;
}

static void mmc3_frame_times(nes_t *n)
{
    const uint32_t dot = n->m3irq ? mmc3_dot(n) : 260u;
    /* the TC0690's IRQ comes 4 CPU cycles after the MMC3's, RAMBO-1's 2 */
    const uint32_t late = n->mapper == 48 ? 4u : n->mapper == 64 ? 2u : 0u;
    uint32_t c = n->cycle_base + late, r = n->dot_rem + dot;
    n->m3_dot = (uint16_t)dot;
    c += r / 3u;
    r %= 3u;
    n->m3_base = c;
    n->m3_off = line_off_tab[r];
    n->m3_last = at_dot(n, 261u * DOTS_PER_LINE + dot) + late;
}

/* After a $2000 or $2001 write: the pattern tables may have changed places
 * (also in writes the core did alone), and with them the clock's dot. */
static __attribute__((noinline)) void mmc3_retime(nes_t *n)
{
    const uint32_t was = n->mapper_irq_at;
    if (n->m3_dot == mmc3_dot(n))
        return;
    mmc3_catch_up(n);                        /* the clocks so far: at the old dot */
    mmc3_frame_times(n);
    mmc3_predict(n);
    if ((int32_t)(n->mapper_irq_at - was) < 0)
        n->cpu.sh2_loop = 2;
}

/*
 * Lazy scanlines. The CPU is not stopped at every line; instead, before any
 * access that could affect or observe drawing (PPU registers, OAM DMA, mapper
 * writes), every line boundary that has passed is processed: the end-of-line
 * scroll update of the previous line, then the start of the next line, which
 * records that line's state and finds its sprite 0 hit. This gives exactly the
 * same result as stopping at each boundary, because nothing else can change
 * what a line records.
 */
/* The last CHR bank switch (n->chr_at) came in the first 8 CPU cycles (24
 * dots) of `line`: the real PPU fetches all but the line's first 3 or 4 tiles
 * after it, so the line takes the banks it ended with (the emulator records
 * a line's banks at its start). Don Doko Don switches the status bar's banks
 * right after the line starts. Not the MMC2/4 latch boards (mmc2_line banks
 * their lines), nor a line that was not recorded. */
static __attribute__((noinline)) void chr_early(nes_t *n, uint32_t line)
{
    ppu_t *p = &n->ppu;
    const uint8_t **d = p->snap->line[line].dp;
    int k;
    if (n->latch_chr || !p->snap->rec[line])
        return;
    for (k = 0; k < 8; k++)
        d[k] = p->dpage[k];
}

static inline __attribute__((always_inline)) void begin_boundary(nes_t *n, uint32_t b);
static void process_boundary(nes_t *n, uint32_t b)
{
    if (b > 0 && ppu_rendering(&n->ppu))
        ppu_end_visible_line(&n->ppu);       /* end of line b-1 */
    begin_boundary(n, b);
}

static inline __attribute__((always_inline)) void begin_boundary(nes_t *n, uint32_t b)
{
    ppu_t *p = &n->ppu;
    if (b < 240) {
        int hit;
        if (n->latch_chr) {
            if (p->oam_dirty)
                n->m2oam = 1;
            mmc2_line(n, b);
        }
        if (p->line_dirty && b > 0 && (uint32_t)(n->chr_at - bcycle(n, b - 1)) < 8u)
            chr_early(n, b - 1);
        hit = ppu_begin_line(p, (int)b);
        if (n->latch_chr) {
            if (p->snap->rec[b]) {
                ppu_line_state_t *ls = &p->snap->line[b];
                ls->fe[0] = n->m2fe[0];
                ls->fe[1] = n->m2fe[1];
                ls->mset = n->m2mset;
            }
            if (n->m2remap) {
                if (n->m2remap & 1u)
                    map_chr4(n, 0, n->mx.latch[0] == 0xFE ? n->mx.r[1] : n->mx.r[0]);
                if (n->m2remap & 2u)
                    map_chr4(n, 1, n->mx.latch[1] == 0xFE ? n->mx.r[3] : n->mx.r[2]);
            }
        }
        if (hit >= 0) {
            n->hit_at = at_dot(n, b * DOTS_PER_LINE + (uint32_t)hit + 1);
            n->hit_pending = 1;
        }

    }
}

#define STAT(x)
static __attribute__((noinline)) void ppu_sync_slow(nes_t *n)
{
    const uint32_t now = n->cpu.cycles;
    ppu_t *p = &n->ppu;
    const uint32_t base = n->b_base;
    const int16_t *off = n->b_off;
    uint32_t nb = n->next_boundary;

    uint32_t end = nb;                       /* first boundary still ahead */
#define BC(b) (base + (uint32_t)(int32_t)off[b])

    STAT(g_sync_calls);
    if (end <= 240) {
        const int32_t d = (int32_t)(now - base);
        if (d >= off[240]) {
            end = 241;
        } else if (d > 0) {
            /* boundary b is at about 113.67 b: the ones before d / 113.78 are
             * surely over, and at most two more to look at */
            const uint32_t k = ((uint32_t)(uint16_t)d * 576u) >> 16;
            if (k > end)
                end = k;
        }
        while (end <= 240 && d >= off[end])
            end++;
    }
    if (n->eol_done && nb < end) {
        /* the end of line nb-1 was done at a write (eol_early) */
        n->eol_done = 0;
        if (n->hit_pending && (int32_t)(BC(nb) - n->hit_at) > 0) {
            p->status |= 0x40;
            n->hit_pending = 0;
        }
        set_boundary(n, nb + 1);
        begin_boundary(n, nb);
        nb++;
    }
    while (nb < end) {
        if (n->hit_pending && (int32_t)(BC(nb) - n->hit_at) > 0) {
            p->status |= 0x40;               /* hit happened before this boundary */
            n->hit_pending = 0;
        }
        /* Fast path for runs of ordinary lines: nothing changed, no sprite 0
         * and no possible overflow on them. Same effect as process_boundary.
         * (Locals: the byte stores below would otherwise force reloads.) */
        if (nb > 0 && nb < 240 && !p->line_dirty && !p->oam_dirty &&
            (!n->latch_chr ||
             (n->m2steady && !n->m2remap && (p->mask & 0x18) &&
              n->m2nt_ver == p->ciram_ver && !n->m2oam &&
              ((p->v >> 12) & 7u) <= 5u &&
              n->m2spr_at > nb))) {
            const uint8_t mask = p->mask;
            uint32_t lim = end < 240 ? end : 240, k;
            if (n->latch_chr) {
                const uint32_t fy0 = (p->v >> 12) & 7u;
                uint32_t m2_lim = nb + (6u - fy0);
                /* If this band has no mid-line latch splits (m2fe == 0) and no
                 * horizontal scroll jump, extend across consecutive clean tile
                 * rows that contain no $FD/$FE tiles in either nametable. */
                if (!(n->m2fe[0] | n->m2fe[1]) && ((p->v ^ p->t) & 0x041Fu) == 0u) {
                    const uint32_t q0 = (p->v >> 10) & 3u;
                    const uint32_t nt_mask = n->m2nt_row[p->nt_phys[q0]]
                                           | n->m2nt_row[p->nt_phys[q0 ^ 1u]];
                    uint32_t r = (p->v >> 5) & 31u;
                    uint32_t m = nt_mask >> r;
                    if (r < 30u && !(m & 1u)) {
                        while (m2_lim < lim && r < 29u && !((m >>= 1) & 1u)) {
                            r++;
                            m2_lim += 8u;
                        }
                    }
                }
                if (m2_lim < lim)
                    lim = m2_lim;
                if (n->m2spr_at < lim)       /* a sprite trigger there */
                    lim = n->m2spr_at;
            }
            /* stop at a line that needs the full treatment */
            if ((mask & 0x18) == 0x18 && !(p->status & 0x40)) {   /* sprite 0 lines */
                const uint32_t y0 = (uint32_t)p->oam[0] + 1;
                const uint32_t y1 = y0 + ((p->ctrl & 0x20) ? 16 : 8);
                if (nb >= y0 && nb < y1)
                    lim = nb;
                else if (y0 > nb && y0 < lim)
                    lim = y0;
            }
            if ((mask & 0x10) && p->any_ovf && !(p->status & 0x20)) {   /* overflow to flag */
                uint32_t l;
                for (l = nb; l < lim; l++)
                    if (p->line_cnt[l] > 8)
                        break;
                lim = l;
            }
            if (n->hit_pending) {
                uint32_t l;
                for (l = nb; l < lim; l++)
                    if ((int32_t)(BC(l) - n->hit_at) > 0)
                        break;
                lim = l;
            }
            k = lim - nb;
            if (k) {
                uint8_t *rec = p->snap->rec;
                uint32_t l;
                if (mask & 0x18) {
                    /* k ends of line: fine Y steps, a tile at a time */
                    uint16_t v = p->v;
                    uint32_t left = k;
                    while (left) {
                        const uint32_t room = 7u - ((v >> 12) & 7u);
                        if (left <= room) {
                            v = (uint16_t)(v + (left << 12));
                            break;
                        }
                        v = (uint16_t)(v + (room << 12));
                        v = incr_y_v(v);         /* to the next tile row */
                        left -= room + 1;
                    }
                    p->v = (uint16_t)((v & ~0x041F) | (p->t & 0x041F));
                }
                for (l = nb; l < lim && (l & 3u); l++)
                    rec[l] = 0;
                for (; l + 4u <= lim; l += 4)        /* (rec is aligned) */
                    *(uint32_t *)(void *)&rec[l] = 0;
                for (; l < lim; l++)
                    rec[l] = 0;
                nb = lim;
                continue;
            }
        }
        STAT(g_sync_lines);
        set_boundary(n, nb + 1);
        process_boundary(n, nb);
        nb++;
    }
    set_boundary(n, nb);
#undef BC
    if (n->hit_pending && (int32_t)(now - n->hit_at) >= 0) {
        p->status |= 0x40;
        n->hit_pending = 0;
    }
}

/* ppu_sync for the usual case of a game that changes something on every
 * line (Rad Racer II's road: scroll and banks on each of 54 lines): one line
 * boundary is due and the line that starts is to be recorded. The same as
 * ppu_sync_slow's loop does for it, in a short function, so that the per-line
 * work stays in the cache; anything else goes on to ppu_sync_slow. */
static __attribute__((noinline)) void sync_one_line(nes_t *n)
{
    ppu_t *const p = &n->ppu;
    const uint32_t nb = n->next_boundary;
    const uint8_t mask = p->mask;
    set_boundary(n, nb + 1);
    if (mask & 0x18) {                       /* end of line nb-1 (ppu_end_visible_line) */
        const uint16_t v = incr_y_v(p->v);
        p->v = (uint16_t)((v & ~0x041Fu) | (p->t & 0x041Fu));
    }
    if ((uint32_t)(n->chr_at - bcycle(n, nb - 1)) < 8u)
        chr_early(n, nb - 1);
    ppu_record_line(p, (int)nb);
    if (!(mask & 0x18))
        p->snap->line[nb].x = ppu_off_colour(p);
    if ((mask & 0x10) && p->any_ovf && !(p->status & 0x20) && p->line_cnt[nb] > 8)
        p->status |= 0x20;
}

/* (ppu_sync_hot, with line_dirty set) */
static __attribute__((noinline)) void ppu_sync_line(nes_t *n)
{
    const ppu_t *const p = &n->ppu;
    const uint32_t nb = n->next_boundary;
    const int32_t d = (int32_t)(n->cpu.cycles - n->b_base);
    if (nb - 1u < 239u && d < n->b_off[nb + 1] && d >= n->b_off[nb] &&
        !(p->oam_dirty | n->hit_pending | n->eol_done | n->latch_chr)) {
        /* not a line with sprite 0 on it (its hit is ppu_sync_slow's) */
        if ((p->mask & 0x18) != 0x18 || (p->status & 0x40) ||
            nb - ((uint32_t)p->oam[0] + 1) >= ((p->ctrl & 0x20) ? 16u : 8u)) {
            sync_one_line(n);
            return;
        }
    }
    ppu_sync_slow(n);
}

/* Run the CPU up to `target`, stopping early (at a line end, as before) when
 * the APU could raise an IRQ on its own. */
static __attribute__((noinline)) void run_until(nes_t *n, uint32_t target)
{
    for (;;) {
        uint32_t stop = target;
        if ((int32_t)(n->apu_irq_at - n->cpu.cycles) < 0 ||
            (int32_t)(n->apu_irq_at - target) < 0) {
            /* first line end at or after the IRQ time */
            uint32_t c = n->apu_irq_at, dots, k, line_end;
            if ((int32_t)(c - n->cpu.cycles) < 0)
                c = n->cpu.cycles;
            dots = (c - n->cycle_base) * 3u;
            dots = (dots > n->dot_rem) ? dots - n->dot_rem : 0;
            k = dots / DOTS_PER_LINE + 1;
            line_end = at_dot(n, k * DOTS_PER_LINE);
            while ((int32_t)(line_end - c) <= 0 || (int32_t)(line_end - n->cpu.cycles) <= 0)
                line_end = at_dot(n, ++k * DOTS_PER_LINE);   /* strictly ahead */
            if ((int32_t)(line_end - target) < 0)
                stop = line_end;
        }
        if ((n->m3irq || n->irq_timer) && (int32_t)(n->mapper_irq_at - n->cpu.cycles) > 0 &&
            (int32_t)(n->mapper_irq_at - stop) < 0)
            stop = n->mapper_irq_at;         /* the mapper IRQ, exactly */
        run_to(n, stop);
        if ((int32_t)(n->cpu.cycles - n->apu_irq_at) >= 0)
            apu_catch_up(n);
        if (n->m3irq && (int32_t)(n->cpu.cycles - n->mapper_irq_at) >= 0) {
            mmc3_catch_up(n);
            mmc3_predict(n);
        } else if (n->irq_timer && (int32_t)(n->cpu.cycles - n->mapper_irq_at) >= 0) {
            timer_due(n);
        }
        if ((int32_t)(stop - target) >= 0)
            return;
    }
}

#if defined(__sh__) && defined(JIT_FRAME_BUDGET)
static const void *jtab_now;                 /* the table the core's quick look-up was filled with */
#endif
void nes_run_frame_top(nes_t *n, uint8_t *fb, uint32_t pitch)
{
    ppu_fastw_on = 0;                        /* (a new frame: armed again by a write) */
    ppu_t *p = &n->ppu;
#if defined(__sh__) && defined(JIT_FRAME_BUDGET)
    {
        if (jtab_now != n->cpu.sh2_jtab) {   /* translation switched on or off (L+R+Z): */
            jtab_now = n->cpu.sh2_jtab;      /* the core's quick look-up does not check */
            cpu_sh2_jit_flush();
        }
        cpu_sh2_jit_frame(JIT_FRAME_BUDGET);    /* (top + the next bottom) */
    }
#endif

    n->hit_pending = 0;
    n->eol_done = 0;
    if (n->m3irq || n->mapper == 116 || n->jy)
        mmc3_frame_times(n);                 /* (the scanline clock times) */
    if (n->m3irq) {
        n->mmc3.next = 0;
        mmc3_predict(n);
    } else if (n->jy) {
        n->x2.jy_next = 0;
        jy_schedule(n);
    }
#ifdef __sh__
    if (!(n->frame & 31)) {
        /* forget the loops found not to be wait loops now and then (banks
         * change) */
        uint32_t *m = (uint32_t *)n->cpu.noidle_map, i;
        for (i = 0; i < 256 / 4; i++)
            m[i] = 0;
    }
#endif
    n->b_base = n->cycle_base;
    n->b_off = line_off_tab[n->dot_rem];
    set_boundary(n, 0);
    if (n->mapper == 5)
        mmc5_frame(n);

    p->pal_cur = 0;
    if (p->snap && p->snap->pals)
        p->snap->pals->n = 0;
    /* Lines 0-239 (visible), then the start of line 240 */
    ppu_sync(n);
    run_until(n, at_dot(n, 240 * DOTS_PER_LINE));
    ppu_sync(n);                             /* processes boundaries up to 240 */
    if (n->hit_pending) {
        p->status |= 0x40;
        n->hit_pending = 0;
    }

    ppu_capture_frame(p);
    apu_catch_up(n);
    if (n->alog)
        n->alog->cycles = n->cpu.cycles - n->audio_start;
    n->audio_start = n->cpu.cycles;
    if (fb) {
        int l;
        ppu_frame_prepare(p->snap);
        for (l = 0; l < 240; l++)
            ppu_render_line(p->snap, l, fb + (uint32_t)l * pitch);
    }
    if (n->on_frame)
        n->on_frame(n);                      /* may switch ppu.snap / alog */
    if (n->alog)
        n->alog->count = 0;                  /* next frame's log starts empty */
}

/* Is the instruction at pc an absolute read of $2002 (or a mirror)? */
static int reads_2002(nes_t *n, uint16_t pc)
{
    const uint8_t op = cpu_peek(&n->cpu, pc);
    if (op == 0xAD || op == 0xAE || op == 0xAC || op == 0x2C)
        return ((cpu_peek(&n->cpu, (uint16_t)(pc + 1)) |
                 (cpu_peek(&n->cpu, (uint16_t)(pc + 2)) << 8)) & 0xE007) == 0x2002;
    return 0;
}

/* The CPU has just run past the vblank flag's set (cycle t) with NMI on.
 * If it is in a "read $2002, branch while bit 7 is clear" loop whose last
 * read came at or after t, that read saw the flag (the NMI is only taken
 * after the instruction): patch the read's result in, and if the loop
 * already branched back, make it fall through instead. Games that wait on
 * $2002 with NMI on (Kart Fighter) need this. Returns 1 if the read took
 * the flag (it is then clear). */
static int vbl_race(nes_t *n, uint32_t t)
{
    cpu6502_t *c = &n->cpu;
    uint16_t rd, br;
    uint32_t at;
    int fall = 0;
    uint8_t op, pf;
    if (reads_2002(n, (uint16_t)(c->pc - 3)) && cpu_peek(c, c->pc) == 0x10 &&
        (uint16_t)(c->pc + 2 + (int8_t)cpu_peek(c, (uint16_t)(c->pc + 1))) == (uint16_t)(c->pc - 3)) {
        rd = (uint16_t)(c->pc - 3);          /* stopped between the read and the BPL */
        at = c->cycles - 1u;
    } else if (reads_2002(n, c->pc) && cpu_peek(c, (uint16_t)(c->pc + 3)) == 0x10 &&
               (uint16_t)(c->pc + 5 + (int8_t)cpu_peek(c, (uint16_t)(c->pc + 4))) == c->pc) {
        rd = c->pc;                          /* stopped after the BPL went back */
        at = c->cycles - 4u;
        fall = 1;
    } else {
        return 0;
    }
    if ((int32_t)(at - t) < 0)
        return 0;
    ppu_sync(n);
    op = cpu_peek(c, rd);
    pf = cpu_get_p(c);
    if (op == 0xAD)      { c->a |= 0x80; pf &= (uint8_t)~0x02; }
    else if (op == 0xAE) { c->x |= 0x80; pf &= (uint8_t)~0x02; }
    else if (op == 0xAC) { c->y |= 0x80; pf &= (uint8_t)~0x02; }
    else if (c->a & 0x80) pf &= (uint8_t)~0x02;   /* BIT: Z = !(A & M) */
    cpu_set_p(c, (uint8_t)(pf | 0x80));
    if (fall) {
        br = (uint16_t)(rd + 3);
        c->pc = (uint16_t)(br + 2);          /* not taken: 2 cycles, not 3 */
        c->cycles -= 1u;
    }
    return 1;
}

void nes_run_frame_bottom(nes_t *n)
{
    ppu_t *p = &n->ppu;
    uint32_t base = n->cycle_base, rem = n->dot_rem;

    /* Line 241: vblank */
    {
        const uint32_t t = at_dot(n, 241 * DOTS_PER_LINE + 1);
        run_until(n, t);
        if (!((p->ctrl & 0x80) && vbl_race(n, t)))
            p->status |= 0x80;
    }
    if (p->ctrl & 0x80)
        cpu_nmi(&n->cpu);

    /* Line 261 (pre-render): flags clear */
    run_until(n, at_dot(n, 261 * DOTS_PER_LINE + 1));
    p->status &= 0x1F;

    run_until(n, at_dot(n, LINES * DOTS_PER_LINE));
    if (ppu_rendering(p))
        ppu_end_prerender_line(p);

    if (n->m3irq)
        mmc3_catch_up(n);                    /* the pre-render line's clock */
    else if (n->jy)
        jy_catch_up(n);
    rem += LINES * DOTS_PER_LINE;
    n->cycle_base = base + rem / 3u;
    n->dot_rem = rem % 3u;
    n->frame++;
}

void nes_run_frame(nes_t *n, uint8_t *fb, uint32_t pitch)
{
    nes_run_frame_top(n, fb, pitch);
    nes_run_frame_bottom(n);
}

/* ------------------------------------------------------------------------ */
/* Save states                                                              */

#define STATE_MAGIC 0x4E535332u              /* "NSS2": saved between top and bottom */

/* A frame's line times, 241 words in the state (as when they were kept that
 * way: older states still load): base + off[0-239], then the last. */
#define STATE_TIMES (241u * 4u)
static void state_copy(uint8_t *d, const uint8_t *s, uint32_t len);
COLD_CODE
static void state_times_save(uint8_t *o, uint32_t base, const int16_t *off, uint32_t last)
{
    uint32_t k;
    for (k = 0; k <= 240u; k++) {
        const uint32_t t = k == 240u ? last : off ? base + (uint32_t)(int32_t)off[k] : 0u;
        state_copy(o + k * 4u, (const uint8_t *)&t, 4);
    }
}

static const int16_t *state_times_load(const uint8_t *i, uint32_t *base, uint32_t *last)
{
    uint32_t t[3], p;
    state_copy((uint8_t *)t, i, sizeof t);
    state_copy((uint8_t *)last, i + 240u * 4u, 4);
    *base = t[0];
    for (p = 0; p < 3; p++)
        if (t[1] - t[0] == (uint32_t)line_off_tab[p][1] && t[2] - t[0] == (uint32_t)line_off_tab[p][2])
            return line_off_tab[p];
    return line_off_tab[0];                  /* (not used by this game) */
}

/* Every piece, in order: the same list saves and loads (T: line times). */
#define STATE_FIELDS(X, T) \
    X(&n->cpu, 20)                           /* pc .. cycles */ \
    X(n->ram_p, 0x800) \
    X(&n->ppu.ctrl, 12)                      /* ctrl .. open_bus */ \
    X(n->ppu.oam, sizeof n->ppu.oam) \
    X(n->ppu.palette, sizeof n->ppu.palette) \
    X(n->ppu.ciram, 2048)                    /* CIRAM (ROM nametables: remapped) */ \
    X(n->ppu.nt_phys, sizeof n->ppu.nt_phys) \
    X(n->ppu.chr_key, sizeof n->ppu.chr_key) \
    X(&n->ppu.chr_writable, 1) \
    X(&n->apu, sizeof n->apu) X(state_pad, sizeof state_pad) \
    X(&n->apu_time, 4) X(&n->audio_start, 4) X(&n->apu_irq_at, 4) \
    X(&n->rng_loop, 1) \
    X(n->wram, n->mapper == 20 ? 0u : sizeof n->wram)   /* (FDS: fds_state_save) */ \
    X(n->chr_ram, n->mapper == 20 ? 0u : sizeof n->chr_ram) \
    X(&n->mmc1, sizeof n->mmc1) \
    X(&n->mmc3, sizeof n->mmc3) \
    X(&n->mapper_irq_at, 4) \
    T(m3_base, m3_off, n->m3_last, n->m3_last) \
    X(n->pad_shift, 2) X(&n->pad_strobe, 1) \
    X(&n->next_boundary, 4) \
    T(b_base, b_off, bcycle(n, 240), n->next_at) \
    X(&n->hit_at, 4) X(&n->hit_pending, 1) \
    X(&n->cycle_base, 4) X(&n->dot_rem, 4) X(&n->frame, 4)

/* (the APU had more fields once: their place, so that older states still load) */
static uint8_t state_pad[24];

static void state_copy(uint8_t *d, const uint8_t *s, uint32_t len)
{
    while (len--)
        *d++ = *s++;
}

/* PRG offset of what is mapped at $8000 + k * $2000 */
static uint32_t prg_offset(const nes_t *n, int k)
{
    const uint8_t *p = n->cpu.rmap[0x80 + k * 32];
    if (n->pin_buf && p >= n->pin_buf && p < n->pin_buf + n->pin_count * 0x2000u)
        return n->pin_first * 0x2000u + (uint32_t)(p - n->pin_buf);
    return (uint32_t)(p - n->prg);
}

/* the extra mapper state goes with states of these mappers only (so states
 * of other games stay as they were) */
static int state_has_mx(const nes_t *n)
{
    return (n->latch_chr && !n->jy) || n->vrc || n->mapper == 69 || n->mapper == 16 || n->mapper == 32 ||
           n->mapper == 64 || n->mapper == 65 || n->mapper == 24 || n->mapper == 26 || n->mapper == 85 || n->bd;
}

static int state_has_m5(const nes_t *n)
{
    return n->mapper == 5;
}

static int state_has_x2(const nes_t *n)
{
    return n->mapper == 116 || n->jy;
}

static uint32_t nes_state_save_size(const nes_t *n)
{
    uint32_t len = 8 + 16 + (state_has_mx(n) ? (uint32_t)sizeof n->mx : 0u)
                 + (state_has_x2(n) ? (uint32_t)sizeof n->x2 : 0u)
                 + (state_has_m5(n) ? (uint32_t)sizeof n->m5 : 0u)
                 + (n->mapper == 85 ? (uint32_t)sizeof n->v7 : n->mapper == 19 ? 128u : 0u)
                 + (n->ppu.nt2_ram == 2 ? 2048u : 0u);
#define SIZE_PIECE(ptr, size) len += (uint32_t)(size); (void)(ptr);
#define SIZE_TIMES(b, f, l, d) len += STATE_TIMES;
    STATE_FIELDS(SIZE_PIECE, SIZE_TIMES)
#undef SIZE_PIECE
#undef SIZE_TIMES
    return len;
}

uint32_t nes_state_save(const nes_t *n, uint8_t *out)
{
    uint8_t *o = out + 8;
    uint32_t len;
    int k;
#define SAVE_PIECE(ptr, size) state_copy(o, (const uint8_t *)(ptr), (uint32_t)(size)); o += (size);
#define SAVE_TIMES(b, f, l, d) state_times_save(o, n->b, n->f, l); o += STATE_TIMES;
    STATE_FIELDS(SAVE_PIECE, SAVE_TIMES)
#undef SAVE_PIECE
#undef SAVE_TIMES
    for (k = 0; k < 4; k++) {
        const uint32_t off = prg_offset(n, k);
        state_copy(o, (const uint8_t *)&off, 4);
        o += 4;
    }
    if (state_has_mx(n)) {
        state_copy(o, (const uint8_t *)&n->mx, sizeof n->mx);
        o += sizeof n->mx;
    }
    if (state_has_x2(n)) {
        state_copy(o, (const uint8_t *)&n->x2, sizeof n->x2);
        o += sizeof n->x2;
    }
    if (state_has_m5(n)) {
        state_copy(o, (const uint8_t *)&n->m5, sizeof n->m5);
        o += sizeof n->m5;
    }
    if (n->mapper == 85) {
        state_copy(o, (const uint8_t *)&n->v7, sizeof n->v7);
        o += sizeof n->v7;
    } else if (n->mapper == 19) {
        state_copy(o, n->n163, 128);
        o += 128;
    }
    if (n->ppu.nt2_ram == 2) {
        state_copy(o, n->ppu.ciram + 2048, 2048);
        o += 2048;
    }
    if (n->mapper == 20) {
        o = fds_state_save(n, o, out + NES_STATE_MAX_FDS);
        if (!o)
            return 0;
    }
    len = (uint32_t)(o - out);
    {
        const uint32_t magic = STATE_MAGIC;
        state_copy(out, (const uint8_t *)&magic, 4);
        state_copy(out + 4, (const uint8_t *)&len, 4);
    }
    return len;
}

int nes_state_load(nes_t *n, const uint8_t *in, uint32_t len)
{
    ppu_fastw_on = 0;
    uint32_t magic, size, k;
    const uint8_t *i = in + 8;
    uint32_t off[4];
    nes_t *const src = n;
    (void)src;
    if (len < 8)
        return -1;
    state_copy((uint8_t *)&magic, in, 4);
    state_copy((uint8_t *)&size, in + 4, 4);
    k = nes_state_save_size(n);
    if (magic != STATE_MAGIC || size != len ||
        (n->mapper == 20 ? size < k || !fds_state_ok(n, in + k, size - k) : size != k))
        return -1;
#define LOAD_PIECE(ptr, sz) state_copy((uint8_t *)(ptr), i, (uint32_t)(sz)); i += (sz);
#define LOAD_TIMES(b, f, l, d) n->f = state_times_load(i, &n->b, &d); i += STATE_TIMES;
    STATE_FIELDS(LOAD_PIECE, LOAD_TIMES)
#undef LOAD_PIECE
#undef LOAD_TIMES
    set_boundary(n, n->next_boundary);
    for (k = 0; k < 4; k++) {
        state_copy((uint8_t *)&off[k], i, 4);
        i += 4;
    }
    if (state_has_mx(n)) {
        state_copy((uint8_t *)&n->mx, i, sizeof n->mx);
        i += sizeof n->mx;
    }
    if (state_has_x2(n)) {
        state_copy((uint8_t *)&n->x2, i, sizeof n->x2);
        i += sizeof n->x2;
    }
    if (state_has_m5(n)) {
        state_copy((uint8_t *)&n->m5, i, sizeof n->m5);
        i += sizeof n->m5;
    }
    if (n->mapper == 85) {
        state_copy((uint8_t *)&n->v7, i, sizeof n->v7);
        i += sizeof n->v7;
        vrc7_sound_again(n);
    } else if (n->mapper == 19) {
        state_copy(n->n163, i, 128);
        i += 128;
        n163_sound_again(n);
    }
    if (n->ppu.nt2_ram == 2) {
        state_copy(n->ppu.ciram + 2048, i, 2048);
        i += 2048;
    }
    if (n->mapper == 20)
        fds_state_load(n, i, (uint32_t)(in + len - i));
    /* PRG: put the four 8 KB pieces back where they were (FDS: RAM, always there) */
    for (k = n->mapper == 20 ? 4 : 0; k < 4; k++) {
        const uint32_t o = off[k] % n->prg_size;
        const uint8_t *base = prg8_at(n, o / 0x2000u) + (o & 0x1FFFu);
        uint8_t **map = &n->cpu.rmap[0x80 + k * 32];
        int p;
        for (p = 0; p < 32; p++)
            map[p] = (uint8_t *)base + p * 0x100;
    }
    if (n->mapper == 69)
        fme7_low(n);                         /* $6000-$7FFF */
    if (n->jy)
        jy_prg(n);                           /* ($6000-$7FFF too) */
    if (n->mapper == 116) {
        n->chr_outer = (n->x2.mode116 & 4) ? 256u : 0u;
        n->m3irq = (n->x2.mode116 & 3) == 1;
    }
    n->m3_dot = 0;                           /* (worked out again) */
    n->mlast = 0xFFFF;                       /* (the next write is applied) */
    n->cpu.sh2_rdirty = 1;                   /* code regions: rebuilt */
    n->cpu.sh2_lim = 0;
    /* PPU: everything that follows from the plain state, then the CHR */
    ppu_state_restored(&n->ppu);
    for (k = 0; k < 8; k++) {
        const int32_t key = n->ppu.chr_key[k];
        if (key >= PPU_KEY_RAM)
            ppu_map_chr(&n->ppu, (int)k, n->chr_ram + ((key - PPU_KEY_RAM) & 7) * 0x400u, key);
        else if (key >= 0 && n->chr_size)
            ppu_map_chr(&n->ppu, (int)k, (uint8_t *)n->chr + ((uint32_t)key * 0x400u) % n->chr_size, key);
    }
    if (n->mapper == 5)
        mmc5_apply(n);                       /* (ExRAM and fill pages too) */
    if (n->mapper == 19 || n->mapper == 68) {
        n->ntrom[0] = n->ntrom[1] = -1;
        bd_nt(n);
    }
    if (n->jy) {
        /* ROM nametables are not in the state: fetch them again (and the
         * 209 latch's banks) from the registers */
        n->ntrom[0] = n->ntrom[1] = -1;
        n->mx.latch[0] = n->mx.latch[1] = 0xFE;
        jy_chr(n);
        jy_mirroring(n);
    }
    return 0;
}
COLD_END

/* ==== cold: Hummer Team / J.Y. boards (kept at the end of the file so the
 * hot code keeps its layout in the SH-2 cache) ==== */
/* ---- Hummer Team SOMARI-P (mapper 116): one board, three mapper modes ----
 * $4100 picks VRC2 (0), MMC3 (1) or MMC1 (2, 3); each mode keeps its own
 * registers, and switching maps that mode's banks (nesdev wiki, "INES
 * Mapper 116"). Bit 7: CHR A18 (an outer 256 KB of CHR). */
static __attribute__((noinline)) void m116_apply(nes_t *n)
{
    const int mode = n->x2.mode116 & 3;
    n->chr_outer = (n->x2.mode116 & 4) ? 256u : 0u;
    n->m3irq = mode == 1;
    if (mode != 1)
        cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
    if (mode == 0) {
        static const uint8_t mir[2] = { PPU_MIRROR_VERTICAL, PPU_MIRROR_HORIZONTAL };
        int k;
        vrc_prg(n);
        for (k = 0; k < 8; k++)
            vrc_chr(n, k);
        ppu_set_mirroring(&n->ppu, mir[n->x2.mir116[0] & 1]);
    } else if (mode == 1) {
        uint32_t k = 0;
        while (k < MMC3_EVENTS && (int32_t)(n->cpu.cycles - m3_at(n, k)) >= 0)
            k++;
        n->mmc3.next = (uint8_t)k;
        mmc3_apply(n);
        ppu_set_mirroring(&n->ppu, (n->x2.mir116[1] & 1) ? PPU_MIRROR_HORIZONTAL : PPU_MIRROR_VERTICAL);
    } else {
        mmc1_apply(n, MMC1_ALL);
    }
}

static __attribute__((noinline)) void m116_write(nes_t *n, uint16_t a, uint8_t v)
{
    switch (n->x2.mode116 & 3) {
    case 0: vrc_write(n, a, v); break;
    case 1: mmc3_write(n, a, v); break;
    default: mmc1_write(n, a, v); break;
    }
}

/* ---- J.Y. Company ASIC (mappers 90, 209, 211) ----
 * Registers as described on the nesdev wiki ("J.Y. Company ASIC"). Not
 * done: the $C007 IRQ mode (no known use), the CPU-write IRQ source. IRQ
 * sources: CPU cycles, PPU A12 rises (counted as the 8 sprite pattern
 * fetches of each rendered line, which is what the games set the 3-bit
 * prescaler for) and PPU reads (170 a line, counted a line at a time). */
static __attribute__((noinline)) uint32_t jy_rev7(uint32_t v)
{
    uint32_t r = 0, k;
    for (k = 0; k < 7; k++)
        if (v & (1u << k))
            r |= 1u << (6 - k);
    return (v & 0x80u) | r;
}

static __attribute__((noinline)) uint32_t jy_bank8(const nes_t *n, uint32_t b)
{
    if ((n->x2.jy_d[0] & 3) == 3)
        b = jy_rev7(b);
    return ((b & 0x3Fu) | ((uint32_t)((n->x2.jy_d[3] >> 1) & 3) << 6)) & n->prg8_mask;
}

static __attribute__((noinline)) void jy_prg(nes_t *n)
{
    const uint8_t *r = n->x2.jy_prg, d0 = n->x2.jy_d[0];
    const uint32_t last = (d0 & 4) ? r[3] : 0xFFu;
    uint32_t b[4], low = 0;
    int k, ch = 0;
    switch (d0 & 3) {
    case 0:                                  /* 32 KB */
        for (k = 0; k < 4; k++)
            b[k] = last * 4u + (uint32_t)k;
        low = r[3] * 4u + 3u;
        break;
    case 1:                                  /* 16 KB + 16 KB */
        b[0] = r[1] * 2u; b[1] = r[1] * 2u + 1u;
        b[2] = last * 2u; b[3] = last * 2u + 1u;
        low = r[3] * 2u + 1u;
        break;
    default:                                 /* 8 KB x 4 */
        b[0] = r[0]; b[1] = r[1]; b[2] = r[2]; b[3] = last;
        low = r[3];
        break;
    }
    ch = map_prg8(n, 0, jy_bank8(n, b[0])) | map_prg8(n, 1, jy_bank8(n, b[1])) << 1 |
         map_prg8(n, 2, jy_bank8(n, b[2])) << 2 | map_prg8(n, 3, jy_bank8(n, b[3])) << 3;
    if (ch)
        prg_regions8(n, ch);
    {
        /* $6000-$7FFF: ROM or the RAM. Only a change is mapped: games switch
         * the other banks all the time, and a map change stops the CPU's
         * run and rebuilds its code regions. */
        const uint8_t *base = (d0 & 0x80) ? prg8_at(n, jy_bank8(n, low)) : n->wram;
        int p;
        if (n->cpu.rmap[0x60] != base || (n->cpu.wmap[0x60] != 0) != !(d0 & 0x80)) {
            for (p = 0x60; p < 0x80; p++) {
                n->cpu.rmap[p] = (uint8_t *)base + ((p - 0x60) << 8);
                n->cpu.wmap[p] = (d0 & 0x80) ? 0 : n->cpu.rmap[p];
            }
            cpu_map_changed(&n->cpu);
        }
    }
}

static __attribute__((noinline)) void jy_chr(nes_t *n)
{
    const uint8_t d3 = n->x2.jy_d[3];
    /* outer bank: 256 KB with bit 0 as CHR A18, or 512 KB; bits 3-4 above */
    const uint32_t inner = (d3 & 0x20) ? 0x1FFu : 0xFFu;
    const uint32_t outer = ((d3 & 0x20) ? 0u : (uint32_t)(d3 & 1) << 8) | ((uint32_t)((d3 >> 3) & 3) << 9);
    uint32_t c[8], k;
    for (k = 0; k < 8; k++)
        c[k] = n->x2.jy_chr_lo[k] | ((uint32_t)n->x2.jy_chr_hi[k] << 8);
    /* 209: MMC4-like latch in 4 KB mode ($D003 bit 7): $0000 from $x000 or
     * $x002, $1000 from $x004 or $x006, as the PPU fetches tile $FD / $FE
     * (the MMC2/MMC4 engine, with the four 4 KB banks in mx.r) */
    n->latch_chr = n->mapper == 209 && (d3 & 0x80) && ((n->x2.jy_d[0] >> 3) & 3) == 1;
    if (n->latch_chr) {
        n->mx.r[0] = (uint8_t)((((c[0] * 4u) & inner) | outer) >> 2);
        n->mx.r[1] = (uint8_t)((((c[2] * 4u) & inner) | outer) >> 2);
        n->mx.r[2] = (uint8_t)((((c[4] * 4u) & inner) | outer) >> 2);
        n->mx.r[3] = (uint8_t)((((c[6] * 4u) & inner) | outer) >> 2);
        map_chr4(n, 0, n->mx.latch[0] == 0xFE ? n->mx.r[1] : n->mx.r[0]);
        map_chr4(n, 1, n->mx.latch[1] == 0xFE ? n->mx.r[3] : n->mx.r[2]);
        return;
    }
    for (k = 0; k < 8; k++) {
        uint32_t page;
        switch ((n->x2.jy_d[0] >> 3) & 3) {
        case 0: page = c[0] * 8u + k; break;                         /* 8 KB */
        case 1: page = c[k & 4] * 4u + (k & 3); break;               /* 4 KB */
        case 2: page = c[k & 6] * 2u + (k & 1); break;               /* 2 KB */
        default: page = c[k]; break;                                 /* 1 KB */
        }
        map_chr1(n, (int)k, (page & inner) | outer);
    }
}

static __attribute__((noinline)) void jy_mirroring(nes_t *n)
{
    /* Each nametable: CIRAM (by $D001, or with $D001 bit 3 / mapper 211 by
     * $B00x bit 0), or a 1 KB CHR ROM bank ($B00x / $B00x+4) when ROM
     * nametables are on ($D000 bit 5; for all with bit 6, else where $B00x
     * bit 7 differs from $D002 bit 7). Mapper 90 boards have them off. A
     * ROM nametable is copied into extra page 2 or 3 of the PPU's nametable
     * memory (at most two different ones at a time). */
    static const uint8_t mm[4][4] = {
        { 0, 1, 0, 1 }, { 0, 0, 1, 1 }, { 0, 0, 0, 0 }, { 1, 1, 1, 1 }   /* V, H, A, B */
    };
    const uint8_t d0 = n->x2.jy_d[0], d1 = n->x2.jy_d[1], d2 = n->x2.jy_d[2];
    const int ext = n->mapper == 211 || (n->mapper == 209 && (d1 & 8));
    const int romnt = n->mapper != 90 && (d0 & 0x20) && n->chr_size;
    int32_t want[4];
    int pg[4], k;
    for (k = 0; k < 4; k++) {
        const uint8_t r = n->x2.jy_nt[k];
        want[k] = -1;
        if (romnt && ((d0 & 0x40) || ((r ^ d2) & 0x80)))
            want[k] = (int32_t)nes_chr_page(n, r | ((uint32_t)n->x2.jy_nt[k + 4] << 8));
        pg[k] = ext ? (r & 1) : mm[d1 & 3][k];
    }
    nt_select(n, want, pg);
}

/* IRQ: k prescaler steps in the counting direction. The counter steps when
 * the masked prescaler wraps; an IRQ when the counter wraps. */
static __attribute__((noinline)) void jy_steps(nes_t *n, uint32_t k)
{
    const uint32_t m = (n->x2.jy_irq_mode & 4) ? 7u : 0xFFu;
    const uint32_t dir = n->x2.jy_irq_mode >> 6;
    uint32_t p = n->x2.jy_pre & m, w;
    if (!k || !n->x2.jy_counting || dir == 0 || dir == 3)
        return;
    if (dir == 1) {                          /* up */
        w = (p + k) / (m + 1u);
        n->x2.jy_pre = (uint8_t)((n->x2.jy_pre & ~m) | ((p + k) & m));
        if (w) {
            if (n->x2.jy_cnt + w > 0xFFu && n->x2.jy_irq_on)
                cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 1);
            n->x2.jy_cnt = (uint8_t)(n->x2.jy_cnt + w);
        }
    } else {                                 /* down */
        w = (k > p) ? 1u + (k - p - 1u) / (m + 1u) : 0u;
        n->x2.jy_pre = (uint8_t)((n->x2.jy_pre & ~m) | ((p + (m + 1u) * 256u - k) & m));
        if (w) {
            if (w > n->x2.jy_cnt && n->x2.jy_irq_on)
                cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 1);
            n->x2.jy_cnt = (uint8_t)(n->x2.jy_cnt - w);
        }
    }
}

/* prescaler steps to the next IRQ (0: none) */
static __attribute__((noinline)) uint32_t jy_steps_to_irq(const nes_t *n)
{
    const uint32_t m = (n->x2.jy_irq_mode & 4) ? 7u : 0xFFu;
    const uint32_t dir = n->x2.jy_irq_mode >> 6;
    const uint32_t p = n->x2.jy_pre & m;
    if (!n->x2.jy_counting || !n->x2.jy_irq_on || dir == 0 || dir == 3)
        return 0;
    if (dir == 1)
        return (m + 1u - p) + (0xFFu - n->x2.jy_cnt) * (m + 1u);
    return (p + 1u) + (uint32_t)n->x2.jy_cnt * (m + 1u);
}

/* steps in a rendered line: A12 rises (1), or all PPU reads (2) */
#define JY_PER_LINE(src) ((src) == 2u ? 170u : 8u)

static __attribute__((noinline)) void jy_catch_up(nes_t *n)
{
    const uint32_t now = n->cpu.cycles;
    const uint32_t src = n->x2.jy_irq_mode & 3;
    if (src == 0) {                          /* CPU cycles */
        jy_steps(n, now - n->x2.jy_t0);
    } else if (src == 1 || src == 2) {       /* the PPU, a line at a time */
        uint32_t k = n->x2.jy_next, r;
        while (k < 240u && (int32_t)(now - m3_at(n, k)) >= 0)
            k++;
        r = k - n->x2.jy_next;
        n->x2.jy_next = (uint8_t)k;
        if (r && ppu_rendering(&n->ppu))
            jy_steps(n, r * JY_PER_LINE(src));
    }
    n->x2.jy_t0 = now;
}

static __attribute__((noinline)) void jy_schedule(nes_t *n)
{
    const uint32_t s = jy_steps_to_irq(n);
    const uint32_t src = n->x2.jy_irq_mode & 3;
    uint32_t at = n->cpu.cycles + 0x40000000u;
    if (s && src == 0) {
        at = n->x2.jy_t0 + s;
    } else if (s && (src == 1 || src == 2) && ppu_rendering(&n->ppu)) {
        const uint32_t per = JY_PER_LINE(src);
        const uint32_t k = n->x2.jy_next + (s + per - 1u) / per - 1u;
        if (k < 240u)
            at = m3_at(n, k);
    }
    timer_set(n, at);
}

static __attribute__((noinline)) void jy_write(nes_t *n, uint16_t a, uint8_t v)
{
    const uint32_t i = a & 7;
    switch (a & 0xF000) {
    case 0x8000:
        if (n->x2.jy_prg[i & 3] == v)
            break;                           /* (the same bank again) */
        n->x2.jy_prg[i & 3] = v;
        if ((n->x2.jy_d[0] & 2) && (i & 3) < 3) {
            /* 8 KB mode, $8000-$DFFF: only that slot changes */
            prg_switch(n, (int)(i & 3), jy_bank8(n, v));
            break;
        }
        jy_prg(n);
        break;
    case 0x9000:
    case 0xA000:
        if ((a & 0xF000) == 0x9000) {
            if (n->x2.jy_chr_lo[i] == v)
                break;
            n->x2.jy_chr_lo[i] = v;
        } else {
            if (n->x2.jy_chr_hi[i] == v)
                break;
            n->x2.jy_chr_hi[i] = v;
        }
        ppu_sync(n);
        jy_chr(n);
        break;
    case 0xB000:
        if (a & 0x0800)
            break;                           /* (decoded with $F807) */
        ppu_sync(n);
        n->x2.jy_nt[i] = v;
        jy_mirroring(n);
        break;
    case 0xC000:
        jy_catch_up(n);
        switch (i) {
        case 0:
            n->x2.jy_irq_on = n->x2.jy_counting = v & 1;
            if (!(v & 1)) {
                n->x2.jy_pre = 0;
                cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
            }
            break;
        case 1: n->x2.jy_irq_mode = v; break;
        case 2:                              /* off: no counting either */
            n->x2.jy_irq_on = n->x2.jy_counting = 0;
            n->x2.jy_pre = 0;
            cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
            break;
        case 3: n->x2.jy_irq_on = 1; n->x2.jy_counting = 1; break;
        case 4: n->x2.jy_pre = v ^ n->x2.jy_xor; break;
        case 5: n->x2.jy_cnt = v ^ n->x2.jy_xor; break;
        case 6: n->x2.jy_xor = v; break;
        default: break;
        }
        jy_schedule(n);
        break;
    case 0xD000: {
        const uint32_t r = a & 3;
        ppu_sync(n);
        n->x2.jy_d[r] = v;
        if (r == 0 || r == 3) {
            jy_prg(n);
            jy_chr(n);
        }
        jy_mirroring(n);
        break;
    }
    default:
        break;
    }
}

static __attribute__((noinline)) void jy_init(nes_t *n)
{
    int k;
    for (k = 0; k < 4; k++)
        n->x2.jy_prg[k] = (uint8_t)(0xFC + k);   /* (the last 32 KB) */
    for (k = 0; k < 8; k++)
        n->x2.jy_chr_lo[k] = (uint8_t)k;
    n->x2.jy_d[0] = 0x1A;                    /* 8 KB PRG, 1 KB CHR */
    n->x2.jy_d[1] = (n->mirroring == PPU_MIRROR_HORIZONTAL) ? 1 : 0;
    n->x2.jy_t0 = n->cpu.cycles;
    n->ntrom[0] = n->ntrom[1] = -1;
    jy_prg(n);
    jy_chr(n);
    jy_mirroring(n);
    n->mapper_irq_at = n->cpu.cycles + 0x40000000u;
}

/* $4020-$5FFF writes / reads of these boards */
static __attribute__((noinline)) void mapper_ex_write(nes_t *n, uint16_t a, uint8_t v)
{
    if (n->mapper == 20) {
        fds_write(n, a, v);
    } else if (n->bd) {
        bd_ex_write(n, a, v);
    } else if (n->mapper == 5) {
        if (a >= 0x5000)
            mmc5_ex_write(n, a, v);
    } else if (n->mapper == 116) {
        if ((a & 0xE100) == 0x4100 && v != n->x2.mode116) {
            ppu_sync(n);
            if ((v & 3) >= 2 && (n->x2.mode116 & 3) < 2 && n->sub_mapper != 1) {
                n->mmc1.shift = 0;           /* entering MMC1 acts like a write with */
                n->mmc1.count = 0;           /* bit 7 set (all but submapper 1)      */
                n->mmc1.ctrl |= 0x0C;
            }
            n->x2.mode116 = v;
            m116_apply(n);
        }
    } else if (n->jy && (a & 0xF800) == 0x5800) {
        switch (a & 3) {
        case 0: n->x2.jy_mul[0] = v; break;
        case 1: n->x2.jy_mul[1] = v; break;
        case 2: n->x2.jy_acc = (uint8_t)(n->x2.jy_acc + v); break;
        default: n->x2.jy_acc = 0; n->x2.jy_test = v; break;
        }
    }
}

/* (returns the open-bus value where the board has nothing) */
static __attribute__((noinline)) uint8_t mapper_ex_read(nes_t *n, uint16_t a)
{
    if (n->mapper == 20)
        return fds_read(n, a);
    if (n->bd)
        return bd_ex_read(n, a);
    if (n->mapper == 5 && a >= 0x5000)
        return mmc5_ex_read(n, a);
    if (n->jy && a >= 0x5000) {
        if ((a & 0xF800) == 0x5800) {
            const uint32_t prod = (uint32_t)n->x2.jy_mul[0] * n->x2.jy_mul[1];
            switch (a & 3) {
            case 0: return (uint8_t)prod;
            case 1: return (uint8_t)(prod >> 8);
            case 2: return n->x2.jy_acc;
            default: return n->x2.jy_test;
            }
        }
        return (uint8_t)(a >> 8) & 0x3F;     /* $5000/$5400/$5C00: jumpers 0 */
    }
    return (uint8_t)(a >> 8);
}

/* ==== more boards, from the nesdev wiki register descriptions ==== */

/* ---- Irem G-101 (mapper 32) ---- */
static __attribute__((noinline)) void g101_prg(nes_t *n)
{
    const int swap = (n->mx.mode & 2) && n->sub_mapper != 1;
    int ch = 0;
    ch |= map_prg8(n, swap ? 2 : 0, n->mx.prg[0] & 0x1F) << (swap ? 2 : 0);
    ch |= map_prg8(n, swap ? 0 : 2, n->prg8_mask - 1) << (swap ? 0 : 2);
    ch |= map_prg8(n, 1, n->mx.prg[1] & 0x1F) << 1;
    ch |= map_prg8(n, 3, n->prg8_mask) << 3;
    if (ch)
        prg_regions8(n, ch);
}

static __attribute__((noinline)) void g101_write(nes_t *n, uint16_t a, uint8_t v)
{
    switch (a & 0xF000) {
    case 0x8000:
        n->mx.prg[0] = v;
        prg_switch(n, ((n->mx.mode & 2) && n->sub_mapper != 1) ? 2 : 0, v & 0x1F);
        break;
    case 0x9000:
        if (n->sub_mapper == 1)
            break;                           /* (Major League: one screen, fixed) */
        n->mx.mode = v;
        ppu_sync(n);
        ppu_set_mirroring(&n->ppu, (v & 1) ? PPU_MIRROR_HORIZONTAL : PPU_MIRROR_VERTICAL);
        g101_prg(n);
        break;
    case 0xA000: n->mx.prg[1] = v; prg_switch(n, 1, v & 0x1F); break;
    case 0xB000:
        if (n->mx.r[a & 7] == v)
            break;
        n->mx.r[a & 7] = v;
        ppu_sync(n);
        map_chr1(n, a & 7, v);
        break;
    default: break;
    }
}

/* ---- Taito TC0190 (33) / TC0690 (48) ---- */
static __attribute__((noinline)) void taito_write(nes_t *n, uint16_t a, uint8_t v)
{
    switch (a & 0xE003) {
    case 0x8000:
        if (n->mapper == 33) {
            ppu_sync(n);
            ppu_set_mirroring(&n->ppu, (v & 0x40) ? PPU_MIRROR_HORIZONTAL : PPU_MIRROR_VERTICAL);
        }
        prg_switch(n, 0, v & 0x3F);
        break;
    case 0x8001:
        prg_switch(n, 1, v & 0x3F);
        break;
    case 0x8002: case 0x8003: {
        const int k = (a & 1) * 2;
        ppu_sync(n);
        map_chr1(n, k, (uint32_t)v * 2u);
        map_chr1(n, k + 1, (uint32_t)v * 2u + 1u);
        break;
    }
    case 0xA000: case 0xA001: case 0xA002: case 0xA003:
        ppu_sync(n);
        map_chr1(n, 4 + (a & 3), v);
        break;
    case 0xC000:
        if (n->mapper == 48)
            mmc3_irq_write(n, 0, (uint8_t)(v ^ 0xFF));   /* (counts up to $FF) */
        break;
    case 0xC001:
        if (n->mapper == 48)
            mmc3_irq_write(n, 1, v);
        break;
    case 0xC002:
        if (n->mapper == 48)
            mmc3_irq_write(n, 3, v);
        break;
    case 0xC003:
        if (n->mapper == 48)
            mmc3_irq_write(n, 2, v);
        break;
    case 0xE000:
        if (n->mapper == 48) {
            ppu_sync(n);
            ppu_set_mirroring(&n->ppu, (v & 0x40) ? PPU_MIRROR_HORIZONTAL : PPU_MIRROR_VERTICAL);
        }
        break;
    default: break;
    }
}

/* ---- TxSROM (mapper 118): MMC3 whose CHR bank bit 7 picks the CIRAM
 * page of the matching nametable ---- */
/* the CIRAM pages the CHR registers pick, as 4 bits per nametable */
static uint32_t m118_pages(const nes_t *n)
{
    const uint8_t *r = n->mmc3.r;
    if (n->mmc3.select & 0x80)
        return (uint32_t)(r[2] >> 7) | (uint32_t)(r[3] >> 7) << 1 |
               (uint32_t)(r[4] >> 7) << 2 | (uint32_t)(r[5] >> 7) << 3;
    return (uint32_t)(r[0] >> 7) * 3u | (uint32_t)(r[1] >> 7) * 12u;
}

static void m118_set_nt(nes_t *n)
{
    const uint32_t k = m118_pages(n);
    ppu_set_nt(&n->ppu, (int)(k & 1), (int)((k >> 1) & 1), (int)((k >> 2) & 1), (int)(k >> 3));
}

/* Only a change of pages touches the PPU: the game writes $8000/$8001 for
 * every PRG switch too (Armadillo: many a frame). */
static __attribute__((noinline)) void m118_nt(nes_t *n)
{
    const uint8_t *ph = n->ppu.nt_phys;
    const uint32_t k = m118_pages(n);
    if (k == ((uint32_t)ph[0] | (uint32_t)ph[1] << 1 | (uint32_t)ph[2] << 2 | (uint32_t)ph[3] << 3))
        return;
    ppu_sync(n);
    m118_set_nt(n);
}

static __attribute__((noinline)) void m118_write(nes_t *n, uint16_t a, uint8_t v)
{
    const uint8_t was = n->mmc3.select;
    if ((a & 0xE001) == 0x8001 && (was & 7) >= 6) {     /* (the usual one) */
        mmc3_write(n, a, v);
        return;
    }
    if ((a & 0xE001) == 0xA000)
        return;                              /* no mirroring register */
    mmc3_write(n, a, v);
    if (a < 0xA000 && ((a & 1) ? (was & 7) < 6 : ((was ^ v) & 0x80) != 0))
        m118_nt(n);                          /* a CHR register, or the CHR mode */
}

/* ---- Tengen RAMBO-1 (mapper 64): MMC3-like, three PRG registers, 1 KB
 * CHR mode. IRQ: the MMC3's counter, on scanlines or ($C001 bit 0) every
 * 4th CPU cycle. mx.irq_ctrl: bit 0 = that mode; mx.t0: its last clock ---- */
/* cycle of the `need`th clock from now on (the IRQ: a cycle later) */
static uint32_t rambo_due(const nes_t *n, uint32_t need)
{
    return n->mx.t0 + need * 4u + 1u;
}

static uint32_t rambo_clocks(nes_t *n)
{
    /* (a clock counts from the cycle after it on, when its IRQ shows) */
    const uint32_t d = n->cpu.cycles - n->mx.t0, k = d ? (d - 1u) / 4u : 0u;
    n->mx.t0 += k * 4u;
    return k;
}

static void rambo_mode(nes_t *n, uint8_t v)
{
    mmc3_catch_up(n);                        /* the clocks so far, in the old mode */
    n->mx.irq_ctrl = v & 1;
    n->mx.t0 = n->cpu.cycles;                /* (the next clock: 4 cycles from now) */
    mmc3_irq_write(n, 1, v);
}
static __attribute__((noinline)) void rambo_apply(nes_t *n)
{
    const uint8_t sel = n->mmc3.select;
    const uint8_t *r = n->mmc3.r, *e = n->mx.r;   /* e[0] R8, e[1] R9, e[2] RF */
    const int x = (sel & 0x80) ? 4 : 0;
    int ch = 0;
    if (sel & 0x40) {
        ch |= map_prg8(n, 0, e[2]); ch |= map_prg8(n, 1, r[7]) << 1; ch |= map_prg8(n, 2, r[6]) << 2;
    } else {
        ch |= map_prg8(n, 0, r[6]); ch |= map_prg8(n, 1, r[7]) << 1; ch |= map_prg8(n, 2, e[2]) << 2;
    }
    ch |= map_prg8(n, 3, n->prg8_mask) << 3;
    if (ch)
        prg_regions8(n, ch);
    if (sel & 0x20) {                        /* K: four 1 KB banks */
        map_chr1(n, x + 0, r[0]); map_chr1(n, x + 1, e[0]);
        map_chr1(n, x + 2, r[1]); map_chr1(n, x + 3, e[1]);
    } else {
        map_chr1(n, x + 0, r[0] & 0xFE); map_chr1(n, x + 1, r[0] | 1);
        map_chr1(n, x + 2, r[1] & 0xFE); map_chr1(n, x + 3, r[1] | 1);
    }
    map_chr1(n, (x ^ 4) + 0, r[2]); map_chr1(n, (x ^ 4) + 1, r[3]);
    map_chr1(n, (x ^ 4) + 2, r[4]); map_chr1(n, (x ^ 4) + 3, r[5]);
}

static __attribute__((noinline)) void rambo_write(nes_t *n, uint16_t a, uint8_t v)
{
    switch (a & 0xE001) {
    case 0x8000:
        if (n->mmc3.select != v) {
            n->mmc3.select = v;
            ppu_sync(n);
            rambo_apply(n);
        }
        break;
    case 0x8001: {
        const int k = n->mmc3.select & 15;
        uint8_t *dst = (k < 8) ? &n->mmc3.r[k] : (k == 8) ? &n->mx.r[0]
                     : (k == 9) ? &n->mx.r[1] : (k == 15) ? &n->mx.r[2] : 0;
        if (dst && *dst != v) {
            *dst = v;
            ppu_sync(n);
            rambo_apply(n);
        }
        break;
    }
    case 0xA000:
        ppu_sync(n);
        ppu_set_mirroring(&n->ppu, (v & 1) ? PPU_MIRROR_HORIZONTAL : PPU_MIRROR_VERTICAL);
        break;
    case 0xC000: mmc3_irq_write(n, 0, v); break;
    case 0xC001: rambo_mode(n, v); break;
    case 0xE000: mmc3_irq_write(n, 2, v); break;
    case 0xE001: mmc3_irq_write(n, 3, v); break;
    default: break;
    }
}

/* ---- Irem H3001 (mapper 65): the IRQ counter counts CPU cycles down and
 * stops at 0 ---- */
static void h3001_catch_up(nes_t *n)
{
    const uint32_t now = n->cpu.cycles, d = now - n->mx.t0;
    if (n->mx.irq_ctrl & 0x80)
        n->mx.count16 = (d >= n->mx.count16) ? 0 : (uint16_t)(n->mx.count16 - d);
    n->mx.t0 = now;
}

static void h3001_schedule(nes_t *n)
{
    if ((n->mx.irq_ctrl & 0x80) && n->mx.count16)
        timer_set(n, n->mx.t0 + n->mx.count16);
    else
        timer_set(n, n->cpu.cycles + IRQ_FAR);
}

static __attribute__((noinline)) void h3001_prg(nes_t *n)
{
    const int swap = n->mx.mode & 0x80;
    int ch = 0;
    ch |= map_prg8(n, swap ? 2 : 0, n->mx.prg[0]) << (swap ? 2 : 0);
    ch |= map_prg8(n, 1, n->mx.prg[1]) << 1;
    ch |= map_prg8(n, swap ? 0 : 2, n->prg8_mask - 1) << (swap ? 0 : 2);
    ch |= map_prg8(n, 3, n->prg8_mask) << 3;
    if (ch)
        prg_regions8(n, ch);
}

static __attribute__((noinline)) void h3001_write(nes_t *n, uint16_t a, uint8_t v)
{
    switch (a & 0xF007) {
    case 0x8000: case 0x8001: case 0x8002: case 0x8003:
    case 0x8004: case 0x8005: case 0x8006: case 0x8007:
        n->mx.prg[0] = v;
        prg_switch(n, (n->mx.mode & 0x80) ? 2 : 0, v);
        break;
    case 0xA000: case 0xA001: case 0xA002: case 0xA003:
    case 0xA004: case 0xA005: case 0xA006: case 0xA007:
        n->mx.prg[1] = v; prg_switch(n, 1, v); break;
    case 0x9000:
        n->mx.mode = v; h3001_prg(n); break;
    case 0x9001:
        ppu_sync(n);
        ppu_set_mirroring(&n->ppu, (v & 0x40) ? PPU_MIRROR_SINGLE_A :
                          (v & 0x80) ? PPU_MIRROR_HORIZONTAL : PPU_MIRROR_VERTICAL);
        break;
    case 0x9003:
        h3001_catch_up(n);
        n->mx.irq_ctrl = v & 0x80;
        cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
        h3001_schedule(n);
        break;
    case 0x9004:
        h3001_catch_up(n);
        n->mx.count16 = (uint16_t)(n->mx.irq_latch << 8 | n->mx.irq_count);
        cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
        h3001_schedule(n);
        break;
    case 0x9005: n->mx.irq_latch = v; break;   /* reload, high byte */
    case 0x9006: n->mx.irq_count = v; break;   /* reload, low byte */
    default:
        if ((a & 0xF000) == 0xB000 && n->mx.r[a & 7] != v) {
            n->mx.r[a & 7] = v;
            ppu_sync(n);
            map_chr1(n, a & 7, v);
        }
        break;
    }
}

/* ---- Bandai FCG-1/2 (registers at $6000) and LZ93D50 ($8000), mapper 16.
 * Submapper 4 / 5 name one; 0 takes both places. The IRQ counter counts
 * CPU cycles down while on and fires as it reaches 0. ---- */
static void fcg_catch_up(nes_t *n)
{
    const uint32_t now = n->cpu.cycles;
    if (n->mx.irq_ctrl & 1)
        n->mx.count16 = (uint16_t)(n->mx.count16 - (now - n->mx.t0));
    n->mx.t0 = now;
}

static void fcg_schedule(nes_t *n)
{
    if (n->mx.irq_ctrl & 1)
        timer_set(n, n->mx.t0 + (n->mx.count16 ? n->mx.count16 : 0x10000u) + IRQ_LATE);
    else
        timer_set(n, n->cpu.cycles + IRQ_FAR);
}

static __attribute__((noinline)) void fcg_write(nes_t *n, uint16_t a, uint8_t v)
{
    const uint32_t k = a & 15;
    if (k < 8) {
        if (n->mx.r[k] != v) {
            n->mx.r[k] = v;
            ppu_sync(n);
            map_chr1(n, (int)k, v);
        }
        return;
    }
    switch (k) {
    case 8:
        map_prg16(n, 0, v & 15);
        break;
    case 9: {
        static const uint8_t mir[4] = { PPU_MIRROR_VERTICAL, PPU_MIRROR_HORIZONTAL,
                                        PPU_MIRROR_SINGLE_A, PPU_MIRROR_SINGLE_B };
        ppu_sync(n);
        ppu_set_mirroring(&n->ppu, mir[v & 3]);
        break;
    }
    case 10:
        fcg_catch_up(n);
        n->mx.irq_ctrl = v & 1;
        cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
        if (n->sub_mapper != 4)              /* LZ93D50: the latch is loaded */
            n->mx.count16 = (uint16_t)(n->mx.irq_latch | n->mx.irq_count << 8);
        if ((v & 1) && n->mx.count16 == 0)   /* on with the counter at 0: at once */
            cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 1);
        fcg_schedule(n);
        break;
    case 11: case 12:
        fcg_catch_up(n);
        if (k == 11) n->mx.irq_latch = v; else n->mx.irq_count = v;   /* latch lo / hi */
        if (n->sub_mapper != 5)              /* FCG: the counter itself */
            n->mx.count16 = (uint16_t)(k == 11 ? (n->mx.count16 & 0xFF00) | v
                                               : (n->mx.count16 & 0x00FF) | v << 8);
        fcg_schedule(n);
        break;
    case 13:
        if (n->eeprom)
            ee_write(n, v);
        break;
    default:
        break;
    }
}

/* ---- The serial EEPROM of the LZ93D50 boards ----
 * $800D: bit 5 the clock line, bit 6 the data line, bit 7 the ASIC lets go of
 * the data line; $6000-$7FFF reads the data line in bit 4. Two chips, after
 * their data sheets:
 *   X24C01 (159), 128 bytes: start, 7-bit address + R/W, then data;
 *   24C02 (16), 256 bytes: start, 1010xxx + R/W, (write: the address), data.
 * Every byte goes high bit first and is acknowledged with a 0 by the side that
 * got it. A start is the data line falling while the clock is high, a stop is
 * it rising. (The bytes a game sends low bit first lie mirrored in the chip:
 * it reads them back the same way.) The write cycle takes no time here.
 * The bytes are kept in wram[], so the front end saves them like battery RAM;
 * the state of a transfer is in mx (fields this board does not use). */
#define ee_mode mx.prg[0]                    /* EE_* */
#define ee_bits mx.prg[1]                    /* clocks seen of the byte in progress (the 9th: acknowledge) */
#define ee_sh   mx.latch[0]                  /* shift register */
#define ee_addr mx.latch[1]
#define ee_line mx.mode                      /* $800D as last written */
#define ee_low  mx.cmd                       /* the chip pulls the data line low */
enum { EE_IDLE, EE_SELECT, EE_ADDR, EE_WRITE, EE_READ };

static __attribute__((noinline)) uint8_t ee_read(const nes_t *n, uint16_t a)
{
    const int high = !n->ee_low && (n->ee_line & 0xC0) != 0;
    return (uint8_t)(((a >> 8) & 0xEF) | (high ? 0x10 : 0));
}

/* A byte has come in: what is it? Returns 0 for no acknowledge. */
static int ee_byte(nes_t *n)
{
    const uint8_t b = n->ee_sh;
    switch (n->ee_mode) {
    case EE_SELECT:
        if (n->eeprom == 1) {
            n->ee_addr = b >> 1;
            n->ee_mode = (b & 1) ? EE_READ : EE_WRITE;
        } else {
            if ((b & 0xF0) != 0xA0) {
                n->ee_mode = EE_IDLE;
                return 0;
            }
            n->ee_mode = (b & 1) ? EE_READ : EE_ADDR;
        }
        break;
    case EE_ADDR:
        n->ee_addr = b;
        n->ee_mode = EE_WRITE;
        break;
    default: {                               /* (a page wraps in itself) */
        const uint8_t page = n->eeprom == 1 ? 3 : 7;
        n->wram[n->ee_addr] = b;
        n->ee_addr = (uint8_t)((n->ee_addr & ~page) | ((n->ee_addr + 1) & page));
        break;
    }
    }
    return 1;
}

COLD_CODE
static __attribute__((noinline)) void ee_write(nes_t *n, uint8_t v)
{
    const uint8_t was = n->ee_line;
    /* the data line as the ASIC drives it (let go: pulled up) */
    const int d0 = !n->ee_low && (was & 0xC0), d1 = !n->ee_low && (v & 0xC0);
    n->ee_line = v;
    if (was & v & 0x20) {                    /* clock high all along: start, stop */
        if (d0 && !d1) {
            n->ee_mode = EE_SELECT;
            n->ee_bits = 0;
            n->ee_low = 0;
        } else if (!d0 && d1) {
            n->ee_mode = EE_IDLE;
        }
        return;
    }
    if (n->ee_mode == EE_IDLE)
        return;
    if (v & ~was & 0x20) {                   /* clock rises: a bit is taken */
        if (n->ee_mode != EE_READ) {
            if (n->ee_bits < 8)
                n->ee_sh = (uint8_t)(n->ee_sh << 1 | (d1 ? 1 : 0));
        } else if (n->ee_bits == 8 && d1) {
            n->ee_mode = EE_IDLE;            /* not acknowledged: the reading ends */
        }
        n->ee_bits++;
    } else if (was & ~v & 0x20) {            /* clock falls: the next bit's turn */
        if (n->ee_mode != EE_READ) {
            if (n->ee_bits == 8) {
                n->ee_low = (uint8_t)ee_byte(n);
            } else if (n->ee_bits == 9) {
                n->ee_low = 0;
                n->ee_bits = 0;
            }
            return;
        }
        if (n->ee_bits == 9) {               /* a new byte */
            n->ee_bits = 0;
            n->ee_sh = n->wram[n->ee_addr];
            n->ee_addr = (uint8_t)((n->ee_addr + 1) & (n->eeprom == 1 ? 127 : 255));
        } else if (n->ee_bits == 8) {
            n->ee_low = 0;                   /* the reader acknowledges */
            return;
        }
        n->ee_low = !(n->ee_sh & 0x80);
        n->ee_sh = (uint8_t)(n->ee_sh << 1);
    }
}
COLD_END

static __attribute__((noinline)) void timer_due_more(nes_t *n)
{
    if (n->mapper == 65) {
        h3001_catch_up(n);
        if ((n->mx.irq_ctrl & 0x80) && n->mx.count16 == 0)
            cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 1);
        h3001_schedule(n);
    } else {                                 /* 16 */
        if (n->mx.irq_ctrl & 1) {
            cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 1);
            n->mx.t0 = n->mapper_irq_at - IRQ_LATE;  /* it reached 0 then */
            n->mx.count16 = 0;
        }
        fcg_catch_up(n);
        fcg_schedule(n);
    }
}

/* Banks 0-7 to start with, in the registers too: a write of the value a
 * register holds is skipped (Dragon Ball Z's first bank 0 was, and its sky had
 * three wrong pieces). */
static void chr_start(nes_t *n)
{
    int k;
    for (k = 0; k < 8; k++) {
        n->mx.r[k] = (uint8_t)k;
        map_chr1(n, k, (uint32_t)k);
    }
}

static __attribute__((noinline)) void more_init(nes_t *n)
{
    switch (n->mapper) {
    case 32:
        n->mx.prg[0] = 0; n->mx.prg[1] = 1;
        g101_prg(n);
        chr_start(n);
        ppu_set_mirroring(&n->ppu, n->sub_mapper == 1 ? PPU_MIRROR_SINGLE_B : n->mirroring);
        break;
    case 33: case 48:
        if (map_prg8(n, 0, 0) | map_prg8(n, 1, 1) | map_prg8(n, 2, n->prg8_mask - 1) |
            map_prg8(n, 3, n->prg8_mask))
            prg_regions8(n, 15);
        chr_start(n);
        ppu_set_mirroring(&n->ppu, n->mirroring);
        n->mapper_irq_at = n->cpu.cycles + IRQ_FAR;
        break;
    case 64:
        n->mmc3.r[0] = 0; n->mmc3.r[1] = 2; n->mmc3.r[2] = 4; n->mmc3.r[3] = 5;
        n->mmc3.r[4] = 6; n->mmc3.r[5] = 7; n->mmc3.r[6] = 0; n->mmc3.r[7] = 1;
        n->mx.r[0] = 1; n->mx.r[1] = 3; n->mx.r[2] = (uint8_t)(n->prg8_mask - 1);
        rambo_apply(n);
        ppu_set_mirroring(&n->ppu, n->mirroring);
        n->mapper_irq_at = n->cpu.cycles + IRQ_FAR;
        break;
    case 65:
        n->mx.prg[0] = 0; n->mx.prg[1] = 1;
        h3001_prg(n);
        chr_start(n);
        ppu_set_mirroring(&n->ppu, n->mirroring);
        n->mx.t0 = n->cpu.cycles;
        h3001_schedule(n);
        break;
    case 16:
        map_prg16(n, 0, 0);
        map_prg16(n, 1, n->prg16_mask);
        chr_start(n);
        ppu_set_mirroring(&n->ppu, n->mirroring);
        n->mx.t0 = n->cpu.cycles;
        fcg_schedule(n);
        break;
    default: break;
    }
}

COLD_CODE
#include "boards.h"
#include "fds.h"

/* How many lines from the next one start before `deadline` (or fewer): as far as sprite
 * 0's hit is worth looking for. 0: not at all (the banks or v are not what they seem). */
static __attribute__((noinline)) uint32_t lines_ahead(const nes_t *n, uint32_t deadline)
{
    const uint32_t b = n->next_boundary;
    int32_t d;
    /* The hit is mostly on the same row of the sprite as before: then this line is the one,
     * and looking would only do its work twice (many games: always the first row). If
     * it is not, the CPU just wakes up here. */
    if (b - ((uint32_t)n->ppu.oam[0] + 1u) == ppu_s0_row)
        return 0;
    if (n->latch_chr || n->eol_done || b - 1u >= 239u)
        return 0;
    d = (int32_t)(deadline - bcycle(n, b));
    return d < 256 ? 0u : ((uint32_t)d >> 7) + 1u;   /* (one line: not worth it) */
}

/*
 * Zelda II's map: it is kept packed, a byte for a run of up to 16 tiles, and for each byte
 * the game maps the bank of the map, reads it, and maps bank 0 again (ten writes to $E000):
 *   $E001: the bank in $0769 / LDA ($0E),Y / AND #$0F / STA $02 / LDA ($0E),Y / 4 x LSR /
 *          SEC / ADC $03 / STA $03 / PHA / bank 0 / PLA / RTS            (139 cycles with the JSR)
 * Two loops call it. A new column (each step sideways: some 170 bytes in a frame):
 *   $892D: JSR $E001 / INY / CMP $76 / BCC $892D
 * and a row (or all of them, coming back to the map):
 *   $8C30: JSR $E001 / CMP #$41 / BPL $8C45 / LDA $02
 *   $8C39: STA $0480,X / INX / CPX $03 / BNE $8C39 / INY / JMP $8C30
 * That was most of a frame. Whole times round are done here, with the same result: RAM,
 * what is left on the stack, flags, cycles. The banks end as they were. pc: $892D or $8C39,
 * where the core stops. The code is looked at once, when the game is loaded (z2_map_here).
 */
#ifdef __sh__
static __attribute__((noinline)) void z2_map_run(nes_t *n, uint32_t deadline)
{
    cpu6502_t *const c = &n->cpu;
    uint8_t *const r = n->ram_p;
    const uint32_t base = r[0x0E] | (uint32_t)r[0x0F] << 8, end = r[0x76], row = c->pc != 0x892D;
    /* (the map was copied to $7C00: the banks do not even matter there) */
    const uint8_t *const b = base < 0x8000u ? n->wram + (base & 0x1FFFu)
                                            : n->prg + (r[0x769] & 7u) * 0x4000u + (base & 0x3FFFu);
    uint32_t y = c->y, x = c->x, sum = r[0x03], v = 0, op = 0, cyc = c->cycles, s = c->s, k = 0;

    if (n->mmc1.count || (n->mmc1.ctrl & 0x0C) != 0x0C || base < 0x6000u || base > 0xBF00u ||
        (base > 0x7F00u && base < 0x8000u) || (row && c->a != r[0x02]) ||
        c->jammed || c->nmi_pending || (c->irq_line && !c->i))
        return;
    for (; (int32_t)(deadline - cyc) > (row ? (int32_t)((sum - x - 1u) & 0xFFu) * 13 + 165 : 149); k = 1) {
        if (row) {
            const uint8_t t = r[0x02];
            do {
                r[0x480u + x] = t;
                x = (x + 1u) & 0xFFu;
                cyc += 13;
            } while (x != sum);
            y = (y + 1u) & 0xFFu;
            cyc += 4;                        /* (the branch not taken, INY, JMP) */
        }
        op = b[y];
        v = sum;
        sum = (sum + (op >> 4) + 1u) & 0xFFu;
        r[0x02] = op & 0x0F;
        cyc += (base & 0xFFu) + y > 0xFFu ? 141u : 139u;
        if (row) {
            cyc += 5;
            if (!((sum - 0x41u) & 0x80u)) {
                k = 2;
                break;
            }
            cyc += 2;
        } else {
            y = (y + 1u) & 0xFFu;
            cyc += 7;
            if (sum >= end) {
                k = 2;
                break;
            }
            cyc++;
        }
    }
    if (!k)
        return;
    r[0x03] = (uint8_t)sum;
    for (op = 0; op < 5u; op++) {
        static const uint8_t left[5] = { 0x89, 0x2F, 0, 0xE0, 0x18 };
        r[0x100u + ((s - op) & 0xFFu)] = op == 2 ? (uint8_t)sum : row && op < 2 ? (op ? 0x32 : 0x8C) : left[op];
    }
    c->v = (uint8_t)((~v & sum & 0x80u) >> 7);   /* (the nibble's bit 7 is 0) */
    c->a = (uint8_t)sum;
    c->x = (uint8_t)x;
    c->y = (uint8_t)y;
    c->c = sum >= (row ? 0x41u : end);
    c->n_val = c->z_val = (uint8_t)(sum - (row ? 0x41u : end));
    if (k == 2)
        c->pc = row ? 0x8C45 : 0x8935;
    else if (row)
        c->a = c->n_val = c->z_val = r[0x02];
    c->cycles = cyc;
}
#endif

#ifdef __sh__
/* Is it the game whose map z2_map_run unpacks? A hash of the four pieces of code
 * ($892D, $8C30 in bank 0, $E001, $FFC5). */
static __attribute__((noinline)) uint8_t z2_map_here(const nes_t *n)
{
    static const uint32_t piece[4] = {       /* where, and how long << 24 */
        0x0800092Du, 0x15000C30u, 0x1A01E001u, 0x1B01FFC5u };
    uint32_t i, k, h = 0;
    if (n->mapper != 1 || n->prg_size != 0x20000u)
        return 0;
    for (k = 0; k < 4u; k++)
        for (i = 0; i < piece[k] >> 24; i++)
            h = (h << 5) - h + n->prg[(piece[k] & 0xFFFFFFu) + i];
    return h == 0xEE1A5E3Fu;
}
#endif

/* $2004 while the picture is drawn: not the byte at $2003, but what the PPU itself reads from
 * its sprite memory at that dot (nesdev wiki, "PPU sprite evaluation"): $FF in dots 1-64;
 * 65-256: the search for the next line's sprites; 257-320: those it found, 8 dots each (empty:
 * $FF); then the first of them. Micro Machines locks itself to the picture with it:
 * eight times, a line apart, BIT $2004 / BMI takes a cycle more if bit 7 is set, until the
 * read is at dot 320. Without it all that follows moved with its wait for
 * sprite 0, by up to 21 dots, and its splits jumped up and down. */
#define OAM_READ_DOT 10u                     /* BIT abs reads in its 4th cycle */
static __attribute__((noinline)) uint8_t oam_busy(nes_t *n)
{
    const uint8_t *const o = n->ppu.oam;
    const uint32_t h = (n->ppu.ctrl & 0x20) ? 16 : 8;
    uint32_t line = n->next_boundary - 1u, d, i, k = 0, found[8], t = 65;
    uint8_t r = 0xFF;
    d = (n->cpu.cycles - n->cycle_base) * 3u - n->dot_rem - line * 341u + OAM_READ_DOT;
    if (d > 341u) {
        d -= 341u;
        line++;
    }
    if (d == 0 || d > 64u) {
        for (i = 0; i < 64u; i++) {
            const uint32_t in = line - o[i * 4] < h && k < 8u;
            if (d >= t && d < t + (in ? 8u : 2u))
                r = o[i * 4 + (d - t) / 2u];
            t += in ? 8u : 2u;
            if (in)
                found[k++] = i * 4;
        }
        if (d > 256u || d == 0) {
            const uint32_t slot = d > 256u && d < 321u ? (d - 257u) / 8u : 0, b = d > 256u && d < 321u ? (d - 257u) & 7u : 0;
            r = slot < k ? o[found[slot] + (b < 3u ? b : 3u)] : slot == k && b == 0 ? o[252] : 0xFF;
        }
    }
    n->ppu.open_bus = r;
    return r;
}

#if defined(__sh__) && defined(JIT_FRAME_BUDGET)
/* ---- Code translated before the game starts ----
 * Most long frames are code that runs for the first time: interpreted for a while, then
 * translated. Here the program is followed from its vectors over jumps, branches and calls,
 * and all that is translated while "loading" is on the screen. First what surely is code; then
 * what follows a routine's end and looks like code (routines that are only reached through
 * tables). Where a jump leads into a part whose bank is not known, the banks in which a
 * routine may start there. A wrong guess costs some code space, no more: a block belongs to its
 * place in the ROM and its address, and is the one that would be made later on. */
#define TA_SURE  9u                          /* 16ths of the code space for the first kind, */
#define TA_MAYBE 7u                          /* and up to where the second kind is tried; the rest goes to the store */
#define TA_CALLS 4u
#define TA_MOST  6000u                       /* blocks (some 3,000 cycles each) */
typedef struct {
    nes_t *n;
    uint32_t *seen, *q, *m;                  /* a bit for each byte of PRG; the two lists */
    uint32_t qmask, mmask, qin, qout, min, mout;
    uint32_t size, unit, flo;                /* 8 KB pieces that are switched together; lowest fixed address */
    uint32_t low16;                          /* 1: $8000-$BFFF is one piece, the rest is not (VRC6) */
    uint32_t bank[4];                        /* mapped after the reset */
    uint32_t at, slot;                       /* ta_scan: how far; the bank's address */
} ta_t;
#define TA_ITEM(off, pc) ((off) | (((pc) >> 13) & 3u) << 24)

static const uint8_t *ta_host(const ta_t *t, uint32_t off)
{
    return prg8_at(t->n, off >> 13) + (off & 0x1FFFu);
}
static void ta_want(ta_t *t, uint32_t off, uint32_t pc)
{
    uint32_t *const w = &t->seen[off >> 5], bit = 1u << (off & 31u);
    if ((*w & bit) || t->qin - t->qout > t->qmask)
        return;
    *w |= bit;
    t->q[t->qin++ & t->qmask] = TA_ITEM(off, pc);
}
/* where address `to` is, seen from code at off / pc (~0: not known) */
static uint32_t ta_find(const ta_t *t, uint32_t off, uint32_t pc, uint32_t to)
{
    const uint32_t s = (pc >> 13) & 3u, d = (to >> 13) & 3u, b = off >> 13;
    uint32_t k;
    if (s == d)
        k = b;
    else if (to >= t->flo)
        k = t->bank[d];
    else if (t->unit == 4u || (t->unit == 2u && !((s ^ d) & 2u)) || (t->low16 && !((s | d) & 2u)))
        k = b - s + d;
    else
        return ~0u;
    k = k * 0x2000u + (to & 0x1FFFu);
    return k < t->size ? k : ~0u;
}
static void ta_jump(ta_t *t, uint32_t off, uint32_t pc, uint32_t to)
{
    uint32_t k, b;
    if (to < 0x8000u || to >= 0xFFFAu)
        return;
    k = ta_find(t, off, pc, to);
    if (k != ~0u) {
        ta_want(t, k, to);
        return;
    }
    {
    const uint32_t unit = t->low16 && to < 0xC000u ? 2u : t->unit;
    for (b = (to >> 13) & (unit - 1u); b * 0x2000u < t->size; b += unit) {
        const uint8_t *h;
        k = b * 0x2000u + (to & 0x1FFFu);
        h = ta_host(t, k);
        if ((!(k & 0x1FFFu) || h[-1] == 0x60 || h[-1] == 0x40 || ((k & 0x1FFFu) > 2u && h[-3] == 0x4C)) &&
            cpu_sh2_jit_plausible(h, ta_host(t, k | 0x1FFFu)))
            ta_want(t, k, to);
    }
    }
}
/* a routine that pulls its return address and jumps through (n): a table is behind the call */
static int ta_table(const ta_t *t, uint32_t off)
{
    const uint8_t *h = ta_host(t, off);
    uint32_t left = 0x1FFDu - (off & 0x1FFFu), k, pla = 0;
    if ((off & 0x1FFFu) > 0x1FFDu)
        return 0;
    for (k = 0; k < 24u; k++) {
        const uint32_t len = cpu_sh2_jit_oplen(h[0]);
        if (h[0] == 0x68)
            pla = 1;
        else if (h[0] == 0x6C)
            return (int)pla;
        else if (h[0] == 0x20 || h[0] == 0x4C || h[0] == 0x60 || h[0] == 0x40)
            break;
        if (len > left)
            break;
        left -= len;
        h += len;
    }
    return 0;
}

/* Straight code from off / pc up to the jump at `end`: does it take an address from a table and
 * jump there? LDA table,X twice, then JMP (n), or two PHA and an RTS (one less then). */
static void ta_tables(ta_t *t, uint32_t off, uint32_t pc, uint32_t end)
{
    const uint8_t *h = ta_host(t, off);
    uint32_t a0 = 0, a1 = 0, pha = 0, lo, hi, step, i, p = pc, stop;
    while (p < end) {
        const uint32_t len = cpu_sh2_jit_oplen(h[0]);
        if ((h[0] == 0xBD || h[0] == 0xB9) && h[2] >= 0x80) {
            a0 = a1;
            a1 = h[1] | ((uint32_t)h[2] << 8);
        } else if (h[0] == 0x48) {
            pha++;
        }
        p += len;
        h += len;
    }
    if (p != end || !a0 || a0 == a1 || (h[0] == 0x60 ? pha != 2u : h[0] != 0x6C))
        return;
    lo = a0;
    hi = a1;
    if (h[0] == 0x60) {                      /* (the high byte is pushed first) */
        lo = a1;
        hi = a0;
    } else if (a0 == a1 + 1u) {              /* (or taken first) */
        lo = a1;
        hi = a0;
    }
    step = hi == lo + 1u ? 2u : 1u;
    stop = step == 1u && hi > lo ? hi : 0x10000u;        /* (the low bytes end where the high ones begin) */
    for (i = 0; i < 256u && lo + i < stop; i += step) {
        const uint32_t kl = ta_find(t, off, pc, lo + i), kh = ta_find(t, off, pc, hi + i);
        uint32_t to, k;
        if (kl == ~0u || kh == ~0u)
            break;
        to = ((*ta_host(t, kl) | ((uint32_t)*ta_host(t, kh) << 8)) + (h[0] == 0x60 ? 1u : 0u)) & 0xFFFFu;
        if (to < 0x8000u) {
            if (i > 4u)
                break;
            continue;
        }
        k = ta_find(t, off, pc, to);
        if (k == ~0u) {
            ta_jump(t, off, pc, to);
            continue;
        }
        if (!cpu_sh2_jit_plausible(ta_host(t, k), ta_host(t, k | 0x1FFFu))) {
            if (i > 4u)
                break;
            continue;
        }
        if (to > lo + i && to < stop)
            stop = to;
        ta_want(t, k, to);
    }
}

/* does code start at o in bank b, as far as the bytes before it tell? */
static int ta_begins(const uint8_t *b, uint32_t o)
{
    return (o >= 1u && (b[o - 1u] == 0x60 || b[o - 1u] == 0x40)) ||
           (o >= 3u && (b[o - 3u] == 0x4C || b[o - 3u] == 0x6C) && b[o - 1u] >= 0x80);
}
/* A bank: at which address does its code run (0-3: $8000 ... $E000)? From its own calls and jumps to
 * places in it where a routine begins. 4: it has no code */
static uint32_t ta_slot(const uint8_t *b)
{
    uint32_t count[4] = { 0, 0, 0, 0 }, i, best = 0;
    for (i = 0; i < 0x1FFDu; i++)
        if ((b[i] == 0x20 || b[i] == 0x4C) && b[i + 2u] >= 0x80 &&
            ta_begins(b, (b[i + 1u] | (uint32_t)b[i + 2u] << 8) & 0x1FFFu))
            count[(b[i + 2u] >> 5) & 3u]++;
    for (i = 1; i < 4u; i++)
        if (count[i] > count[best])
            best = i;
    return count[best] >= TA_CALLS ? best : 4u;
}
/* the next routine that nothing leads to -> into the list. 0: there is none */
static int ta_scan(ta_t *t)
{
    for (; t->at < t->size; t->at = (t->at & ~0x1FFFu) + 0x2000u) {
        const uint8_t *const b = ta_host(t, t->at & ~0x1FFFu);
        uint32_t o = t->at & 0x1FFFu;
        if (o == 0)
            t->slot = ta_slot(b);
        if (t->slot == 4u)
            continue;
        for (; o < 0x1FF0u; o++) {
            const uint32_t k = (t->at & ~0x1FFFu) + o;
            if (ta_begins(b, o) && !(t->seen[k >> 5] & (1u << (k & 31u))) && cpu_sh2_jit_plausible(b + o, b + 0x1FFF)) {
                t->at = k + 1u;
                ta_want(t, k, 0x8000u + t->slot * 0x2000u);
                return 1;
            }
        }
    }
    return 0;
}

void nes_translate_ahead(nes_t *n, void *work, uint32_t bytes)
{
    ta_t t;
    uint32_t i, words, room = TA_SURE, count = 0;
    if (n->prg_size > 0x80000u || n->prg_size < 0x4000u || !n->cpu.sh2_jtab)
        return;
    cpu_sh2_jit_flush();
    jtab_now = n->cpu.sh2_jtab;              /* (or the first frame would throw it all away) */
    t.n = n;
    t.size = n->prg_size;
    words = t.size / 32u;
    if (bytes < words * 4u + 0x5000u)
        return;
    t.seen = work;
    for (i = 0; i < words; i++)
        t.seen[i] = 0;
    t.q = t.seen + words;                    /* 4,096 and 1,024 places */
    t.qmask = 4095u;
    t.m = t.q + 4096;
    t.mmask = 1023u;
    t.qin = t.qout = t.min = t.mout = 0;
    t.at = t.slot = 0;
    for (i = 0; i < 4; i++) {
        const uint8_t *const p = n->cpu.rmap[0x80 + i * 32];
        if (!p)
            return;
        t.bank[i] = n->pin_buf && (uint32_t)(p - n->pin_buf) < n->pin_count * 0x2000u
                    ? n->pin_first + (uint32_t)(p - n->pin_buf) / 0x2000u : (uint32_t)(p - n->prg) / 0x2000u;
        if (t.bank[i] * 0x2000u >= t.size)
            return;
    }
    t.unit = t.size <= 0x8000u || !nes_pin_useful(n) ? 4u : 1u;
    t.flo = 0xE000u;
    t.low16 = 0;
    switch (n->mapper) {
    case 1: case 2: case 10: case 16: case 68: case 70: case 71: case 78: case 89: case 93: case 94:
    case 152: case 153: case 155: case 159: case 232:
        t.unit = 2u;
        t.flo = 0xC000u;
        break;
    case 9:
        t.flo = 0xA000u;
        break;
    case 24: case 26:
        t.low16 = 1;
        break;
    case 4: case 118: case 119: case 206: case 21: case 22: case 23: case 25: case 33: case 48: case 74:
    case 76: case 80: case 88: case 95: case 116: case 154: case 207:
        t.flo = 0xC000u;
        break;
    default:
        break;
    }
    if (t.unit == 4u)
        t.flo = 0x10000u;
    /* the vectors; of boards that switch everything, each bank has its own */
    for (i = (t.unit == 4u && t.size > 0x8000u) ? 3u : t.bank[3]; i * 0x2000u < t.size; i += 4u) {
        const uint8_t *const v = prg8_at(n, i) + 0x1FFA;
        const uint32_t off = i * 0x2000u;
        ta_jump(&t, off, 0xE000u, v[0] | ((uint32_t)v[1] << 8));
        ta_jump(&t, off, 0xE000u, v[4] | ((uint32_t)v[5] << 8));
        ta_jump(&t, off, 0xE000u, v[2] | ((uint32_t)v[3] << 8));
        if (t.unit != 4u)
            break;
    }
    for (;;) {
        uint32_t it, off, pc, last, to, next;
        const uint8_t *h;
        int r;
        if (t.qin == t.qout) {
            if (t.min != t.mout) {           /* nothing sure left: the next that looks like code */
                room = TA_MAYBE;
                it = t.m[t.mout++ & t.mmask];
                off = it & 0xFFFFFFu;
                h = ta_host(&t, off);
                if ((t.seen[off >> 5] & (1u << (off & 31u))) || !cpu_sh2_jit_plausible(h, ta_host(&t, off | 0x1FFFu)))
                    continue;
                t.seen[off >> 5] |= 1u << (off & 31u);
            } else {                         /* nothing of that either: what looks like it anywhere */
                if (!ta_scan(&t))
                    return;
                continue;
            }
        } else {
            it = t.q[t.qout++ & t.qmask];
        }
        off = it & 0xFFFFFFu;
        pc = 0x8000u + (it >> 24) * 0x2000u + (off & 0x1FFFu);
        h = ta_host(&t, off);
        r = cpu_sh2_jit_ahead(h, pc, room, &last);
        if (r < 0 || ++count >= TA_MOST)
            return;
        if (!r)
            last = pc;                       /* (one for the interpreter) */
        else
            ta_tables(&t, off, pc, last);
        off += last - pc;
        pc = last;
        if ((off & 0x1FFFu) > 0x1FFDu)
            continue;
        h = ta_host(&t, off);
        to = h[1] | ((uint32_t)h[2] << 8);
        next = cpu_sh2_jit_oplen(h[0]);
        if ((h[0] & 0x1F) == 0x10) {
            ta_jump(&t, off, pc, (uint16_t)(pc + 2u + (uint32_t)(int8_t)h[1]));
            ta_jump(&t, off, pc, pc + next);
        } else if (h[0] == 0x20) {
            const uint32_t k = to >= 0x8000u ? ta_find(&t, off, pc, to) : ~0u;
            ta_jump(&t, off, pc, to);
            if (k != ~0u && ta_table(&t, k)) {
                uint32_t e = 0x1FFEu, a = (off & 0x1FFFu) + next;
                for (h += next; a < e; a += 2u, h += 2) {   /* up to the first routine after it */
                    to = h[0] | ((uint32_t)h[1] << 8);
                    if (to < 0x8000u)
                        break;
                    if (((to ^ pc) & 0xE000u) == 0 && (to & 0x1FFFu) > a && (to & 0x1FFFu) < e)
                        e = to & 0x1FFFu;
                    ta_jump(&t, off, pc, to);
                }
            } else {
                ta_jump(&t, off, pc, pc + next);
            }
        } else if (h[0] == 0x4C || h[0] == 0x60 || h[0] == 0x40 || h[0] == 0x6C) {
            if (h[0] == 0x4C)
                ta_jump(&t, off, pc, to);
            if ((off & 0x1FFFu) + next < 0x1FF0u && t.min - t.mout <= t.mmask)
                t.m[t.min++ & t.mmask] = TA_ITEM(off + next, pc);
        } else if (h[0] != 0x00) {
            ta_jump(&t, off, pc, pc + next);
        }
    }
}
#endif
