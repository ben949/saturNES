/* boards.h - the rest of the boards released games use (part of nes.c, which
 * includes it at its end: cold code, and the Makefile stays as it is).
 * From the register descriptions on the nesdev wiki (one page per mapper):
 *   18 Jaleco SS88006        19 Namco 163 (sound: snd/snd_n163.h)
 *   37, 47 MMC3 multicarts   67 Sunsoft-3      68 Sunsoft-4
 *   72, 92 Jaleco JF-17, 19  73 VRC3           74, 119, 245 MMC3 with CHR RAM
 *   75 VRC1                  76, 88, 95, 154 Namco 108 with other wiring
 *   79, 113, 146 NINA-03/06  80, 207 Taito X1-005   82 Taito X1-017
 *   86 Jaleco JF-13          97 Irem TAM-S1    153 LZ93D50 with RAM
 *   185 CNROM with a lock    210 Namco 175, 340     232 Camerica Quattro
 * Registers are kept in mx (saved with states): r[0-7] CHR, r[8-10] PRG. */

static void bd_mir(nes_t *n, int mode)
{
    ppu_sync(n);
    ppu_set_mirroring(&n->ppu, mode);
}

/* CHR register k holds v: k1 1 KB pages from `slot` on, starting at `bank` */
static void bd_chr(nes_t *n, int k, uint8_t v, int slot, int count, uint32_t bank)
{
    if (n->mx.r[k] == v && n->mx.chr_lo[k])  /* (chr_lo: written since the start) */
        return;
    n->mx.r[k] = v;
    n->mx.chr_lo[k] = 1;
    ppu_sync(n);
    while (count--)
        map_chr1(n, slot++, bank++);
}

/* vertical, horizontal, one screen A, B: the order most chips have */
static const uint8_t bd_mirs[4] = { PPU_MIRROR_VERTICAL, PPU_MIRROR_HORIZONTAL,
                                    PPU_MIRROR_SINGLE_A, PPU_MIRROR_SINGLE_B };

/* ---- nametables from CIRAM (want < 0: page pg) or CHR ROM (want: 1 KB bank) ---- */
static __attribute__((noinline)) void nt_select(nes_t *n, const int32_t *want, int *pg)
{
    /* A ROM nametable is copied into extra page 2 or 3 of the PPU's nametable
     * memory (at most two different ones at a time). Pages that already hold
     * a wanted bank stay; the others are refilled. */
    int k, e, keep = 0;
    for (k = 0; k < 4; k++)
        for (e = 0; e < 2; e++)
            if (want[k] >= 0 && n->ntrom[e] == want[k])
                keep |= 1 << e;
    for (k = 0; k < 4; k++) {
        if (want[k] < 0)
            continue;
        for (e = 0; e < 2 && n->ntrom[e] != want[k]; e++)
            ;
        if (e == 2) {
            e = (keep & 1) ? 1 : 0;          /* a page not needed now */
            ppu_sync(n);
            ppu_load_nt(&n->ppu, 2 + e, (const uint8_t *)n->chr + (uint32_t)want[k] * 0x400u);
            n->ntrom[e] = want[k];
            keep |= 1 << e;
        }
        pg[k] = 2 + e;
    }
    ppu_set_nt(&n->ppu, pg[0], pg[1], pg[2], pg[3]);
}

/* 19: registers $C000-$DFFF; 68: $C000, $D000 and the mode in $E000 */
static void bd_nt(nes_t *n)
{
    int32_t want[4];
    int pg[4], k;
    for (k = 0; k < 4; k++) {
        want[k] = -1;
        if (n->mapper == 19) {
            const uint8_t v = n->mx.r[11 + k];
            pg[k] = v & 1;
            if (v < 0xE0 && n->chr_size)
                want[k] = (int32_t)(v & n->chr1k_mask);
        } else {
            static const uint8_t mm[4] = { 0xA, 0xC, 0x0, 0xF };   /* V, H, A, B: page of each */
            pg[k] = (mm[n->mx.mode & 3] >> k) & 1;
            if ((n->mx.mode & 0x10) && n->chr_size)
                want[k] = (int32_t)((n->mx.r[4 + pg[k]] | 0x80u) & n->chr1k_mask);
        }
    }
    ppu_sync(n);
    nt_select(n, want, pg);
}

/* ---- the CPU-cycle IRQ counters of 18, 19, 67 and 73 ----
 * count16 at t0, counting while irq_pad is set:
 *   18: down, 4 to 16 bits wide ($F001), IRQ as it wraps, goes on
 *   19: up, 15 bits, IRQ as it gets to $7FFF, stays there
 *   67: down, IRQ as it wraps, stops
 *   73: up, 16 or 8 bits ($C000 bit 2), IRQ as it wraps, starts again at the latch
 * The latch is irq_latch (low), irq_count (high). */
#define BD_LATCH(n) ((uint32_t)(n)->mx.irq_latch | (uint32_t)(n)->mx.irq_count << 8)

static uint32_t bd_mask(const nes_t *n)
{
    const uint8_t c = n->mx.irq_ctrl;
    if (n->mapper == 18)
        return (c & 8) ? 15u : (c & 4) ? 0xFFu : (c & 2) ? 0xFFFu : 0xFFFFu;
    return (n->mapper == 73 && (c & 4)) ? 0xFFu : 0xFFFFu;
}

/* cycles from t0 to the IRQ (0: none) */
static uint32_t bd_left(const nes_t *n)
{
    const uint32_t c = n->mx.count16, m = bd_mask(n);
    if (!n->mx.irq_pad)
        return 0;
    if (n->mapper == 19)
        return 0x7FFFu - c;
    if (n->mapper == 73)
        return m + 1u - (c & m);
    return (c & m) + 1u;
}

static void bd_catch_up(nes_t *n)
{
    const uint32_t now = n->cpu.cycles, m = bd_mask(n), left = bd_left(n);
    uint32_t d = now - n->mx.t0, c = n->mx.count16;
    n->mx.t0 = now;
    if (!left)
        return;
    if (d >= left) {
        cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 1);
        d -= left;
        if (n->mapper == 18) {
            c |= m;
        } else if (n->mapper == 73) {
            const uint32_t l = BD_LATCH(n) & m;
            c = (c & ~m) | l;
            d %= m + 1u - l;
        } else {                             /* 19, 67: it stops */
            n->mx.count16 = (n->mapper == 19) ? 0x7FFF : 0xFFFF;
            n->mx.irq_pad = 0;
            return;
        }
    }
    c = (c & ~m) | ((n->mapper == 18 || n->mapper == 67 ? c - d : c + d) & m);
    n->mx.count16 = (uint16_t)c;
}

static void bd_schedule(nes_t *n)
{
    const uint32_t left = bd_left(n);
    if (left && !(n->cpu.irq_line & MAPPER_IRQ_SOURCE))
        timer_set(n, n->mx.t0 + left + IRQ_LATE);
    else
        timer_set(n, n->cpu.cycles + IRQ_FAR);
}

/* ---- MMC3 and Namco 108 boards with other wiring: the banks are worked out
 * again from the registers (the map functions skip what is the same).
 * what: BD3_PRG, or the CHR slots (bits 0-7) to look at ---- */
#define BD3_PRG 0x100
#define BD3_ALL 0x1FF
static __attribute__((noinline)) void bd3_apply(nes_t *n, int what)
{
    const uint8_t *const r = n->mmc3.r;
    const uint8_t sel = n->mmc3.select;
    const uint32_t o = n->mx.r[0];           /* 37, 47: the outer register */
    const int m = n->mapper, x = (sel & 0x80) ? 4 : 0;
    uint32_t pm = 0xFF, pb = 0, cm = 0xFF, cb = 0, b[8];
    int k, ch = 0;
    if (m == 37) {
        pm = (o & 3) == 3 ? 7u : (o & 4) ? 15u : 7u;
        pb = (o & 4) * 4u + ((o & 3) == 3 ? 8u : 0u);
        cm = 127;
        cb = (o & 4) * 32u;
    } else if (m == 47) {
        pm = 15;
        pb = (o & 1) * 16u;
        cm = 127;
        cb = (o & 1) * 128u;
    } else if (m == 245) {                   /* CHR A11 is PRG A19 */
        pm = 63;
        pb = (r[x ? 2 : 0] & 2) * 32u;
    }
    for (k = 0; k < 4 && (what & BD3_PRG); k++) {
        const int swap = (sel & 0x40) != 0;
        const uint32_t p = k == 3 ? 0xFFu : k == 1 ? r[7] : (k == 2) == swap ? r[6] : 0xFEu;
        ch |= map_prg8(n, k, (p & pm) | pb) << k;
    }
    if (ch)
        prg_regions8(n, ch);
    if (!(what & 0xFF))
        return;
    for (k = 0; k < 4; k++) {
        if (m == 76) {
            b[k] = (uint32_t)r[2 + (k >> 1)] * 2u + (uint32_t)(k & 1);
            b[4 + k] = (uint32_t)r[4 + (k >> 1)] * 2u + (uint32_t)(k & 1);
        } else {
            b[x + k] = (uint32_t)(r[k >> 1] & 0xFE) | (uint32_t)(k & 1);
            b[(x ^ 4) + k] = r[2 + k];
            if (m == 88 || m == 154) {       /* PPU A12 is CHR A16 */
                b[k] &= 0x3F;
                b[4 + k] |= 0x40;
            }
        }
    }
    for (k = 0; k < 8; k++, what >>= 1) {
        uint32_t c = b[k];
        if (!(what & 1))
            continue;
        if ((m == 119 && (c & 0x40)) || (m == 74 && (c & 0xFE) == 8)) {
            c &= (m == 74) ? 1u : 7u;
            if (n->ppu.chr_key[k] != PPU_KEY_RAM + (int32_t)c) {
                ppu_sync(n);
                ppu_map_chr(&n->ppu, k, n->chr_ram + c * 0x400u, PPU_KEY_RAM + (int32_t)c);
            }
            continue;
        }
        if (m == 245)
            c = (uint32_t)k;
        else
            c = (c & cm) | cb;
        if (n->ppu.chr_key[k] != (int32_t)(c & n->chr1k_mask))
            ppu_sync(n);
        map_chr1(n, k, c);
    }
    if (m == 95) {                           /* CHR A15 is the CIRAM's A10 */
        const int a = (r[0] >> 5) & 1, c = (r[1] >> 5) & 1;
        if (n->ppu.nt_phys[0] != a || n->ppu.nt_phys[2] != c) {
            ppu_sync(n);
            ppu_set_nt(&n->ppu, a, a, c, c);
        }
    }
}

static void bd3_write(nes_t *n, uint16_t a, uint8_t v)
{
    const int n108 = n->mapper == 76 || n->mapper == 88 || n->mapper == 95 || n->mapper == 154;
    if (n->mapper == 154 && ((v >> 6) & 1) != n->ppu.nt_phys[0])
        bd_mir(n, (v & 0x40) ? PPU_MIRROR_SINGLE_B : PPU_MIRROR_SINGLE_A);
    if (a >= 0xA000) {
        if (n108)
            return;
        if ((a & 0xE001) == 0xA001)
            n->mx.mode = v;                  /* 37, 47: RAM enable */
        mmc3_write(n, a, v);
        return;
    }
    if (!(a & 1)) {
        const uint8_t was = n->mmc3.select;
        n->mmc3.select = n108 ? v & 7 : v;
        if (((was ^ n->mmc3.select) & 0xC0) == 0)
            return;
    } else {
        const uint32_t k = n->mmc3.select & 7u;
        if (n108)
            v &= 0x3F;
        if (n->mmc3.r[k] == v)
            return;
        n->mmc3.r[k] = v;
        if (k >= 6) {                        /* (Pin-Bot: 60 bank writes a frame) */
            if (n->mapper == 119 || n->mapper == 74)
                prg_switch(n, k == 7 ? 1 : (n->mmc3.select & 0x40) ? 2 : 0, v);
            else
                bd3_apply(n, BD3_PRG);
            return;
        }
        if (n->mapper == 119 || n->mapper == 74) {   /* the slots of this register */
            const uint32_t x = (n->mmc3.select & 0x80) ? 4u : 0u;
            static const uint8_t bits[6] = { 0x03, 0x0C, 0x10, 0x20, 0x40, 0x80 };
            const int w = bits[k];
            bd3_apply(n, x ? ((w >> 4) | (w << 4)) & 0xFF : w);
            return;
        }
    }
    bd3_apply(n, BD3_ALL);
}

/* ---- 19: the 163's own 128 bytes ($4800 at the address from $F800; bit 7:
 * the address goes up by itself). The sound logic has a copy. */
static uint8_t *n163_ram(nes_t *n)
{
    return n->n163_bat ? n->wram : n->n163;  /* (battery and no RAM at $6000: it is the save) */
}

static void n163_next(nes_t *n)
{
    if ((n->mx.cmd & 0x80) && n->mx.cmd != 0xFF)
        n->mx.cmd++;
}

static void n163_log_on(nes_t *n)
{
    exp_log(n, APU_EXP_N163, (uint8_t)((n->mx.mode & 1) << 7 | n->sub_mapper));
}

static void n163_sound_again(nes_t *n)
{
    uint32_t k;
    n163_log_on(n);
    for (k = 0; k < 128; k++)
        exp_log(n, (uint8_t)(0x80 + k), n163_ram(n)[k]);
}

static void n163_data(nes_t *n, uint8_t v)
{
    const uint32_t k = n->mx.cmd & 0x7F;
    n163_ram(n)[k] = v;
    /* (once a frame the logic is told which chip it is) */
    if (n->sub_mapper != 2) {
        if (n->n163_told != (uint8_t)(n->frame | 1)) {
            n->n163_told = (uint8_t)(n->frame | 1);
            n163_log_on(n);
        }
        if ((k < 0x40) || !(k & 1) || (k & 7) == 7)     /* (not the phases) */
            exp_log(n, (uint8_t)(0x80 + k), v);
    }
    n163_next(n);
}

static __attribute__((noinline)) void bd_ex_write(nes_t *n, uint16_t a, uint8_t v)
{
    if (n->mapper == 19) {
        if ((a & 0xF800) == 0x4800) {
            n163_data(n, v);
        } else if (a >= 0x5000) {
            bd_catch_up(n);
            if (a < 0x5800) {
                n->mx.count16 = (uint16_t)((n->mx.count16 & 0x7F00) | v);
            } else {
                n->mx.count16 = (uint16_t)((n->mx.count16 & 0xFF) | (v & 0x7F) << 8);
                n->mx.irq_ctrl = v & 0x80;
            }
            n->mx.irq_pad = n->mx.irq_ctrl;
            cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
            bd_schedule(n);
        }
    } else if ((a & 0xE100) == 0x4100 && (n->mapper == 79 || n->mapper == 113 || n->mapper == 146)) {
        uint32_t c = v & 7u;
        if (n->mapper == 113)
            c |= (v >> 3) & 8u;
        one_reg_write(n, 0xFF, 0, (v >> 3) & (n->mapper == 113 ? 7u : 1u), c, 1,
                      (v & 0x80) ? PPU_MIRROR_VERTICAL : PPU_MIRROR_HORIZONTAL, n->mapper == 113);
    }
}

static __attribute__((noinline)) uint8_t bd_ex_read(nes_t *n, uint16_t a)
{
    if (n->mapper == 19 && a >= 0x4800) {
        if (a < 0x5000) {
            const uint8_t v = n163_ram(n)[n->mx.cmd & 0x7F];
            n163_next(n);
            return v;
        }
        bd_catch_up(n);
        return (uint8_t)(a < 0x5800 ? n->mx.count16 : n->mx.count16 >> 8);
    }
    return (uint8_t)(a >> 8);
}

/* ---- registers at $6000-$7FFF ---- */
static __attribute__((noinline)) void bd_low_write(nes_t *n, uint16_t a, uint8_t v)
{
    const uint32_t k = a & 15;
    switch (n->mapper) {
    case 37: case 47:                        /* (the register sits where the RAM would be) */
        if ((n->mx.mode & 0xC0) == 0x80) {
            n->mx.r[0] = v;
            bd3_apply(n, BD3_ALL);
        }
        break;
    case 86:
        if (a < 0x7000)
            one_reg_write(n, 0xFF, 0, (v >> 4) & 3, (v & 3) | ((v >> 4) & 4), 1, 0, 0);
        break;
    case 80: case 207: case 82: {
        const int x = (n->mapper == 82 && (n->mx.mode & 2)) ? 4 : 0;
        n->wram[a - 0x6000] = v;
        if ((a & 0xFF70) != 0x7E70)
            break;
        if (k < 2) {
            bd_chr(n, (int)k, v, x + (int)k * 2, 2, v & 0xFEu);
            if (n->mapper == 207) {          /* bit 7: the CIRAM page of that half */
                const int p0 = n->mx.r[0] >> 7, p1 = n->mx.r[1] >> 7;
                if (n->ppu.nt_phys[0] != p0 || n->ppu.nt_phys[2] != p1) {
                    ppu_sync(n);
                    ppu_set_nt(&n->ppu, p0, p0, p1, p1);
                }
            }
        } else if (k < 6) {
            bd_chr(n, (int)k, v, (x ^ 4) + (int)k - 2, 1, v);
        } else if (k == 6) {
            if (n->mapper != 207)
                bd_mir(n, (v & 1) ? PPU_MIRROR_VERTICAL : PPU_MIRROR_HORIZONTAL);
            if (n->mapper == 82 && ((v ^ n->mx.mode) & 2)) {
                int i;
                n->mx.mode = v;
                for (i = 0; i < 6; i++) {    /* (the two halves change places) */
                    n->mx.chr_lo[i] = 0;
                    bd_low_write(n, (uint16_t)(0x7EF0 + i), n->mx.r[i]);
                }
            }
        } else if (k >= 10) {
            if (n->mapper == 82) {           /* the bank from bit 2 up */
                if (k < 13)
                    prg_switch(n, (int)k - 10, v >> 2);
            } else {
                prg_switch(n, (int)(k - 10) >> 1, v & 0x3Fu);
            }
        }
        break;
    }
    default: break;
    }
}

/* ---- $8000-$FFFF ---- */
static void bd_write(nes_t *n, uint16_t a, uint8_t v)
{
    const uint32_t hi = (a >> 11) & 15;      /* which 2 KB of $8000-$FFFF */
    switch (n->mapper) {
    case 37: case 47: case 74: case 119: case 245:
    case 76: case 88: case 95: case 154:
        bd3_write(n, a, v);
        break;

    case 18: {                               /* a nibble a register */
        const uint32_t i = ((a >> 10) & 0x1C) | (a & 3);
        const int up = (i & 1) != 0;
        if (i < 6 || (i >= 8 && i < 24)) {
            const uint32_t k = i < 6 ? 8 + (i >> 1) : (i - 8) >> 1;
            const uint8_t w = up ? (uint8_t)((n->mx.r[k] & 15) | v << 4)
                                 : (uint8_t)((n->mx.r[k] & 0xF0) | (v & 15));
            if (k < 8) {
                bd_chr(n, (int)k, w, (int)k, 1, w);
            } else {
                n->mx.r[k] = w;
                prg_switch(n, (int)k - 8, w);
            }
        } else if (i >= 24 && i < 28) {
            uint8_t *const l = (i & 2) ? &n->mx.irq_count : &n->mx.irq_latch;
            *l = up ? (uint8_t)((*l & 15) | v << 4) : (uint8_t)((*l & 0xF0) | (v & 15));
        } else if (i == 28 || i == 29) {
            bd_catch_up(n);
            if (i == 28)
                n->mx.count16 = (uint16_t)BD_LATCH(n);
            else
                n->mx.irq_ctrl = v, n->mx.irq_pad = v & 1;
            cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
            bd_schedule(n);
        } else if (i == 30) {
            bd_mir(n, bd_mirs[(v & 2) ? v & 3 : (v & 3) ^ 1]);   /* (0 horizontal) */
        }
        break;                               /* ($9002: RAM protect, $F003: speech) */
    }

    case 19: case 210:
        if (hi < 8) {
            bd_chr(n, (int)hi, v, (int)hi, 1, v);
        } else if (hi < 12) {
            if (n->mapper == 19 && n->mx.r[11 + hi - 8] != v) {
                n->mx.r[11 + hi - 8] = v;
                bd_nt(n);
            }
        } else if (hi < 15) {
            prg_switch(n, (int)hi - 12, v & 0x3Fu);
            if (n->mapper == 210) {
                /* 340: mirroring here; a 175's is wired. A plain iNES header: a 175
                 * if it has the battery, else a 340 (the wiki's rule for all games) */
                if (hi == 12 && n->sub_mapper != 1 && !(n->sub_mapper == 0 && n->battery)) {
                    static const uint8_t mir[4] = { PPU_MIRROR_SINGLE_A, PPU_MIRROR_VERTICAL,
                                                    PPU_MIRROR_SINGLE_B, PPU_MIRROR_HORIZONTAL };
                    bd_mir(n, mir[v >> 6]);
                }
            } else if (hi == 12 && ((v >> 6) & 1) != n->mx.mode) {
                n->mx.mode = (v >> 6) & 1;   /* sound off */
                n163_log_on(n);
            }
        } else if (n->mapper == 19) {
            n->mx.cmd = v;                   /* (and the RAM protect: not done) */
        }
        break;

    case 67:
        if (!(hi & 1)) {                     /* any address with A11 low (mask $8800): acknowledge */
            cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
            bd_catch_up(n);
            cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
            bd_schedule(n);
        } else if (hi < 8) {
            bd_chr(n, (int)hi >> 1, v, (int)hi - 1, 2, v * 2u);
        } else if (hi == 9 || hi == 11) {
            bd_catch_up(n);
            if (hi == 11) {
                n->mx.cmd = 0;               /* (next: the high byte) */
                n->mx.irq_pad = v & 0x10;
            } else {
                n->mx.count16 = (uint16_t)(n->mx.cmd ? (n->mx.count16 & 0xFF00) | v
                                                     : (n->mx.count16 & 0xFF) | v << 8);
                n->mx.cmd ^= 1;
            }
            bd_schedule(n);
        } else if (hi == 13) {
            bd_mir(n, bd_mirs[v & 3]);
        } else if (hi == 15) {
            map_prg16(n, 0, v & 15);
        }
        break;

    case 68: {
        const uint32_t k = hi >> 1;
        if (k < 4) {
            bd_chr(n, (int)k, v, (int)k * 2, 2, v * 2u);
        } else if (k == 7) {
            map_prg16(n, 0, v & 15);
        } else {
            uint8_t *const r = k == 6 ? &n->mx.mode : &n->mx.r[k];
            if (*r != v) {
                *r = v;
                bd_nt(n);
            }
        }
        break;
    }

    case 72: case 92: {                      /* a bit that goes to 1 takes the bank */
        const uint8_t up = v & (uint8_t)~n->mx.cmd;
        n->mx.cmd = v;
        if (up & 0x80)
            map_prg16(n, n->mapper == 92, v & (n->mapper == 92 ? 31u : 15u));
        if (up & 0x40) {
            ppu_sync(n);
            map_chr8(n, v & 15u);
        }
        break;
    }

    case 73: {
        const uint32_t k = hi >> 1;
        if (k < 4) {
            uint8_t *const l = (k & 2) ? &n->mx.irq_count : &n->mx.irq_latch;
            bd_catch_up(n);
            *l = (k & 1) ? (uint8_t)((*l & 15) | v << 4) : (uint8_t)((*l & 0xF0) | (v & 15));
        } else if (k < 6) {
            bd_catch_up(n);
            if (k == 4) {
                n->mx.irq_ctrl = v;
                n->mx.irq_pad = v & 2;
                if (v & 2)
                    n->mx.count16 = (uint16_t)BD_LATCH(n);
            } else {
                n->mx.irq_pad = n->mx.irq_ctrl & 1;
            }
            cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
            bd_schedule(n);
        } else if (k == 7) {
            map_prg16(n, 0, v & 7);
        }
        break;
    }

    case 75:
        switch (hi >> 1) {
        case 0: case 2: case 4:
            prg_switch(n, (int)hi >> 2, v & 15u);
            break;
        case 1:
            bd_mir(n, (v & 1) ? PPU_MIRROR_HORIZONTAL : PPU_MIRROR_VERTICAL);
            n->mx.mode = v;
            map_chr4(n, 0, n->mx.r[0] | (v & 2u) << 3);
            map_chr4(n, 1, n->mx.r[1] | (v & 4u) << 2);
            break;
        case 6: case 7: {
            const int k = (int)(hi >> 1) - 6;
            n->mx.r[k] = v & 15;
            ppu_sync(n);
            map_chr4(n, k, (v & 15u) | (((uint32_t)n->mx.mode >> (k + 1)) & 1u) << 4);
            break;
        }
        default: break;
        }
        break;

    case 97:                                 /* the last bank is the low one */
        if (a < 0xC000) {
            map_prg16(n, 1, v & 31u);
            bd_mir(n, (v & 0x80) ? PPU_MIRROR_VERTICAL : PPU_MIRROR_HORIZONTAL);
        }
        break;

    case 153:                                /* Famicom Jump II */
        if ((a & 15) >= 9) {
            fcg_write(n, a, v);              /* mirroring, IRQ ($800D: RAM enable, not done) */
            break;
        }
        if ((a & 15) < 8)
            n->mx.r[0] = (v & 1) << 4;       /* 256 KB half */
        else
            n->mx.r[8] = v & 15;
        map_prg16(n, 0, (uint32_t)n->mx.r[0] | n->mx.r[8]);
        map_prg16(n, 1, (uint32_t)n->mx.r[0] | 15u);
        break;

    case 185: {                              /* the wrong value: no CHR ROM (blank here) */
        const int on = n->sub_mapper >= 4 ? (v & 3) == n->sub_mapper - 4
                                          : (v & 15) != 0 && v != 0x13;
        int k;
        ppu_sync(n);
        for (k = 0; k < 8; k++)
            if (on)
                map_chr1(n, k, (uint32_t)k);
            else
                ppu_map_chr(&n->ppu, k, n->chr_ram, PPU_KEY_RAM);
        break;
    }

    case 232: {                              /* four 64 KB games */
        uint32_t b;
        if (a < 0xC000)
            n->mx.r[0] = n->sub_mapper == 1 ? (uint8_t)((v >> 4 & 1) | (v >> 2 & 2)) : (v >> 3) & 3;
        else
            n->mx.r[1] = v & 3;
        b = n->mx.r[0] * 4u;
        map_prg16(n, 0, b | n->mx.r[1]);
        map_prg16(n, 1, b | 3u);
        break;
    }
    default: break;
    }
}

static __attribute__((noinline)) void bd_init(nes_t *n)
{
    static const uint8_t r3[8] = { 0, 2, 4, 5, 6, 7, 0, 1 };
    int k;
    n->next_at = n->cpu.cycles + IRQ_FAR;    /* (no line to bring up to date yet: ppu_sync does nothing) */
    for (k = 0; k < 8; k++) {
        n->mmc3.r[k] = r3[k];
        map_chr1(n, k, (uint32_t)k);
    }
    ppu_set_mirroring(&n->ppu, n->mirroring);
    n->ntrom[0] = n->ntrom[1] = -1;
    n->mx.t0 = n->cpu.cycles;
    n->mapper_irq_at = n->cpu.cycles + IRQ_FAR;
    switch (n->mapper) {
    case 37: case 47: case 74: case 119: case 245:
    case 76: case 88: case 95: case 154:
        bd3_apply(n, BD3_ALL);
        break;
    case 67: case 68: case 72: case 73: case 153:
        map_prg16(n, 0, 0);
        map_prg16(n, 1, n->mapper == 153 ? 15u : n->prg16_mask);
        break;
    case 92:
        map_prg16(n, 0, 0);
        map_prg16(n, 1, n->prg16_mask);
        break;
    case 97:
        map_prg16(n, 0, n->prg16_mask);
        map_prg16(n, 1, 0);
        break;
    case 232:
        map_prg16(n, 0, 0);
        map_prg16(n, 1, 3);
        break;
    case 79: case 86: case 113: case 146: case 185:
        map_prg32(n, 0);
        break;
    default:                                 /* three 8 KB banks, the last one fixed */
        if (map_prg8(n, 0, 0) | map_prg8(n, 1, 1) | map_prg8(n, 2, n->prg8_mask - 1) |
            map_prg8(n, 3, n->prg8_mask))
            prg_regions8(n, 15);
        if (n->mapper == 19) {
            for (k = 0; k < 4; k++)          /* the CIRAM pages of the header's mirroring */
                n->mx.r[11 + k] = (uint8_t)(0xE0 | n->ppu.nt_phys[k]);
        }
        break;
    }
}

/* what the boards need from the CPU's map and nes_load */
static int bd_board(int m)
{
    static const uint8_t list[] = { 18, 19, 37, 47, 67, 68, 72, 73, 74, 75, 76, 79, 80, 82, 86, 88, 92, 95,
                                    97, 113, 119, 146, 153, 154, 185, 207, 210, 232, 245 };
    uint32_t k;
    for (k = 0; k < sizeof list; k++)
        if (list[k] == m)
            return 1;
    return 0;
}

/* from here on up it is always the same PRG (0xFFFF: nothing) */
#ifdef __sh__
static uint16_t bd_fixed(int m)
{
    switch (m) {
    case 67: case 68: case 72: case 73:
        return 0xC000u;
    case 18: case 19: case 210: case 74: case 75: case 76: case 80: case 82:
    case 88: case 95: case 119: case 154: case 207:
        return 0xE000u;
    default:
        return 0xFFFFu;
    }
}
#endif

static void bd_load(nes_t *n, const uint8_t *rom)
{
    const int m = n->mapper;
    int p;
    n->irq_timer = m == 18 || m == 19 || m == 67 || m == 73 || m == 153;
    n->m3irq = m == 37 || m == 47 || m == 74 || m == 119 || m == 245;
    n->mwrite = bd_write;
    for (p = 0x60; p < 0x80; p++)
        if (m == 37 || m == 47 || m == 86 || (p == 0x7E && (m == 80 || m == 82 || m == 207)))
            n->cpu.wmap[p] = 0;
    /* Famicom Jump II plays its sound once before it sets the RAM up: with zeros there
     * all channels are on, read a tune from nowhere, and the game hangs. With $FF
     * (RAM never written) they are off. A save, if there is one, is loaded after this.
     * The board is an LZ93D50: $800B/$800C only set the IRQ latch (fcg_write, as on
     * submapper 5). Written to the counter, the game's split jumped by up to 18 lines. */
    if (m == 153) {
        n->sub_mapper = 5;
        for (p = 0; p < (int)sizeof n->wram; p++)
            n->wram[p] = 0xFF;
    }
    /* 19: a battery and (NES 2.0) no RAM at $6000: the chip's own RAM is the save */
    n->n163_bat = m == 19 && n->battery && (rom[7] & 0x0C) == 0x08 && rom[10] == 0;
}
