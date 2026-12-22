/*
 * ppu.c - NES 2C02 PPU: registers, VRAM, frame snapshots, and a scanline
 * renderer that works from a snapshot.
 *
 * Accuracy level: scanline. Scroll registers (loopy v/t/x) are emulated
 * exactly and applied once per line, so mid-frame scroll splits work at line
 * granularity. Sprite 0 hit is computed from real pixel overlap on the CPU
 * side, at the right point in the line.
 *
 * The SH-2 has no variable-distance shift instruction, so the hot paths only
 * use constant shifts.
 */
#include "ppu.h"

#include <stddef.h>


static void copy_bytes(void *dst, const void *src, size_t n)
{
    uint32_t *d = dst;
    const uint32_t *s = src;
    size_t i;
    for (i = 0; i < n / 4; i++)
        d[i] = s[i];
}

/* ------------------------------------------------------------------------ */
/* Pattern decoding: bit planes -> one byte per pixel, 4 pixels per word.   */

static uint32_t spread_a[256], spread_b[256];   /* pixels 0-3, 4-7 of a plane byte */
ppu_fastw_t *volatile ppu_fastw_on;
ppu_fastw_t ppu_fastw;
/* offsets the SH-2 core's $2007 fast path uses */
#ifdef __sh__
typedef char fw_chk1[(offsetof(ppu_t, ctrl) == 0 && offsetof(ppu_t, v) == 4 &&
                      offsetof(ppu_t, open_bus) == 11) ? 1 : -1];
typedef char fw_chk2[(offsetof(ppu_fastw_t, until) == 4 && offsetof(ppu_fastw_t, ppu) == 8 &&
                      offsetof(ppu_fastw_t, spread) == 12 && offsetof(ppu_fastw_t, dirty) == 16 &&
                      offsetof(ppu_fastw_t, raw) == 24 && offsetof(ppu_fastw_t, dec) == 56 &&
                      offsetof(ppu_fastw_t, nt) == 88 && offsetof(ppu_fastw_t, nt_ver) == 104 &&
                      offsetof(ppu_t, palette) == 268 && offsetof(ppu_t, read_buf) == 10 &&
                      offsetof(ppu_t, w) == 9 && offsetof(ppu_t, t) == 6 &&
                      offsetof(ppu_t, status) == 2 && offsetof(ppu_fastw_t, ver) == 124 &&
                      offsetof(ppu_fastw_t, chr_c) == 128) ? 1 : -1];
/* ppu_record_line's words (ppu.h) */
typedef char rec_chk[(offsetof(ppu_line_state_t, v) == 32 && offsetof(ppu_line_state_t, t) == 34 &&
                      offsetof(ppu_line_state_t, x) == 36 && offsetof(ppu_line_state_t, ctrl) == 37 &&
                      offsetof(ppu_line_state_t, mask) == 38 && offsetof(ppu_line_state_t, nt_phys) == 39 &&
                      offsetof(ppu_line_state_t, mset) == 43 &&
#ifndef PPU_NO_M2
                      offsetof(ppu_line_state_t, fe) == 44 && sizeof(ppu_line_state_t) == 52 &&
#else
                      sizeof(ppu_line_state_t) == 44 &&
#endif
                      (offsetof(ppu_t, nt_phys) & 3) == 0 && (offsetof(ppu_t, dpage) & 3) == 0 &&
                      sizeof(void *) == 4) ? 1 : -1];
#endif

#ifdef PPU_PAGE_4BPP
static uint32_t spread4[256];             /* plane bit b -> 4-bit pixel 7-b */
#endif
static int spread_ready;

static void init_spread(void)
{
    int v, i;
    for (v = 0; v < 256; v++) {
        /* native byte order, so a word store writes pixels left to right */
        union { uint8_t b[4]; uint32_t w; } a, b;
        for (i = 0; i < 4; i++) {
            a.b[i] = (uint8_t)((v >> (7 - i)) & 1);
            b.b[i] = (uint8_t)((v >> (3 - i)) & 1);
        }
        spread_a[v] = a.w;
        spread_b[v] = b.w;
#ifdef PPU_PAGE_4BPP
        {
            uint32_t w = 0;
            for (i = 0; i < 8; i++)
                w |= (uint32_t)((v >> i) & 1) << (i * 4);
            spread4[v] = w;
        }
#endif
    }
    spread_ready = 1;
}

#ifdef PPU_PAGE_4BPP
#define ROW_BYTES 4

static inline void decode_row(uint8_t *dst, uint8_t lo, uint8_t hi)
{
    *(uint32_t *)dst = spread4[lo] | (spread4[hi] << 1);
}
#else
#define ROW_BYTES 8
static inline void decode_row(uint8_t *dst, uint8_t lo, uint8_t hi)
{
    uint32_t *d = (uint32_t *)dst;
    d[0] = spread_a[lo] | (spread_a[hi] << 1);
    d[1] = spread_b[lo] | (spread_b[hi] << 1);
}
#endif

static void decode_page(uint8_t *dst, const uint8_t *raw)
{
    int t, r;
    if (((uintptr_t)raw & 3u) == 0u) {
        const uint32_t *w = (const uint32_t *)raw;
        for (t = 0; t < 64; t++, w += 4, dst += 8 * ROW_BYTES) {
            const uint32_t lo0 = w[0], lo1 = w[1];
            const uint32_t hi0 = w[2], hi1 = w[3];
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            decode_row(dst + 0 * ROW_BYTES, (uint8_t)(lo0 >> 24), (uint8_t)(hi0 >> 24));
            decode_row(dst + 1 * ROW_BYTES, (uint8_t)(lo0 >> 16), (uint8_t)(hi0 >> 16));
            decode_row(dst + 2 * ROW_BYTES, (uint8_t)(lo0 >> 8),  (uint8_t)(hi0 >> 8));
            decode_row(dst + 3 * ROW_BYTES, (uint8_t)lo0,         (uint8_t)hi0);
            decode_row(dst + 4 * ROW_BYTES, (uint8_t)(lo1 >> 24), (uint8_t)(hi1 >> 24));
            decode_row(dst + 5 * ROW_BYTES, (uint8_t)(lo1 >> 16), (uint8_t)(hi1 >> 16));
            decode_row(dst + 6 * ROW_BYTES, (uint8_t)(lo1 >> 8),  (uint8_t)(hi1 >> 8));
            decode_row(dst + 7 * ROW_BYTES, (uint8_t)lo1,         (uint8_t)hi1);
#else
            decode_row(dst + 0 * ROW_BYTES, (uint8_t)lo0,         (uint8_t)hi0);
            decode_row(dst + 1 * ROW_BYTES, (uint8_t)(lo0 >> 8),  (uint8_t)(hi0 >> 8));
            decode_row(dst + 2 * ROW_BYTES, (uint8_t)(lo0 >> 16), (uint8_t)(hi0 >> 16));
            decode_row(dst + 3 * ROW_BYTES, (uint8_t)(lo0 >> 24), (uint8_t)(hi0 >> 24));
            decode_row(dst + 4 * ROW_BYTES, (uint8_t)lo1,         (uint8_t)hi1);
            decode_row(dst + 5 * ROW_BYTES, (uint8_t)(lo1 >> 8),  (uint8_t)(hi1 >> 8));
            decode_row(dst + 6 * ROW_BYTES, (uint8_t)(lo1 >> 16), (uint8_t)(hi1 >> 16));
            decode_row(dst + 7 * ROW_BYTES, (uint8_t)(lo1 >> 24), (uint8_t)(hi1 >> 24));
#endif
        }
        return;
    }
    for (t = 0; t < 64; t++, raw += 16)
        for (r = 0; r < 8; r++, dst += ROW_BYTES)
            decode_row(dst, raw[r], raw[r + 8]);
}

/* ------------------------------------------------------------------------ */
/* Decoded page pool                                                        */

static int16_t *lookup_slot(ppu_t *p, int32_t key)
{
    if (key >= PPU_KEY_RAM)
        return &p->ram_lookup[(key - PPU_KEY_RAM) & 7];
    return &p->rom_lookup[key & (PPU_MAX_ROM_PAGES - 1)];
}

/* A page can be reused once no snapshot can still reference it (snapshots
 * can wait a few frames to be drawn): not mapped
 * this epoch, and not in the frame the drawing CPU may still be drawing. */
static int32_t pool_alloc(ppu_t *p)
{
    int32_t i, best = -1;
    uint32_t best_age = 0;
    for (i = 0; i < p->pool_count; i++)
        if (p->pool[i].key == PPU_KEY_FREE)
            return i;
    for (i = 0; i < p->pool_count; i++) {
        uint32_t age = p->epoch - p->pool[i].last_used;
        if (age >= 8 && age > best_age) {
            best = i;
            best_age = age;
        }
    }
    if (best < 0) {
        /* Everything is recent: take the oldest page not mapped right now. */
        for (i = 0; i < p->pool_count; i++) {
            uint32_t age = p->epoch - p->pool[i].last_used;
            if (age >= 1 && (best < 0 || age > best_age)) {
                best = i;
                best_age = age;
            }
        }
        p->pool_overflows++;
        if (best < 0)
            best = 0;
    }
    if (p->pool[best].key >= 0) {
        int16_t *l = lookup_slot(p, p->pool[best].key);
        if (*l == best)
            *l = -1;
    }
    p->pool[best].key = PPU_KEY_FREE;
    p->pool_evictions++;
    return best;
}

static int32_t page_index(ppu_t *p, uint8_t *raw, int32_t key)
{
    int16_t *l = lookup_slot(p, key);
    int32_t idx = *l;
    if (idx < 0) {
        idx = pool_alloc(p);
        p->pool[idx].key = key;
        p->pool[idx].created = p->epoch;
        /* pre-decoded pages: low work RAM first (the faster bus), then
         * the cartridge RAM for the pages after those */
        if (key >= 0 && (uint32_t)key < p->chr_predec_lwram_pages)
            copy_bytes(p->pool[idx].data,
                       p->chr_predec_lwram + (uint32_t)key * PPU_PAGE_BYTES,
                       PPU_PAGE_BYTES);
        else if (key >= 0 && (uint32_t)key < p->chr_predec_pages)
            copy_bytes(p->pool[idx].data,
                       p->chr_predec + (uint32_t)key * PPU_PAGE_BYTES,
                       PPU_PAGE_BYTES);
        else
            decode_page(p->pool[idx].data, raw);
        *l = (int16_t)idx;
    }
    p->pool[idx].last_used = p->epoch;
    return idx;
}

const uint8_t *ppu_page(ppu_t *p, uint8_t *raw, int32_t key)
{
    return p->pool[page_index(p, raw, key)].data;
}

void ppu_map_spr(ppu_t *p, int slot, uint8_t *raw, int32_t key)
{
    const int32_t idx = page_index(p, raw, key);
    p->spr_key[slot] = key;
    p->sdpage[slot] = p->pool[idx].data;
    p->line_dirty = 1;
}

void ppu_map_chr(ppu_t *p, int slot, uint8_t *raw, int32_t key)
{
    ppu_fastw_on = 0;
    p->chr_gen++;
    const int32_t idx = page_index(p, raw, key);
    p->chr[slot] = raw;
    p->chr_key[slot] = key;
    p->dpage[slot] = p->pool[idx].data;
    p->line_dirty = 1;
}

/* CHR-RAM write: copy-on-write if the page may be in a captured frame. */
static void chr_ram_write(ppu_t *p, uint16_t a, uint8_t v)
{
    const int slot = a >> 10;
    const int32_t key = p->chr_key[slot];
    int16_t *l = lookup_slot(p, key);
    int32_t idx = *l;
    const int tile = (a & 0x3FF) >> 4, r = a & 7;
    uint8_t *raw = p->chr[slot];
    int s;

    raw[a & 0x3FF] = v;
    if (idx < 0) {
        ppu_map_chr(p, slot, raw, key);
        return;
    }
    if (p->pool[idx].created != p->epoch) {
        const int32_t old = idx;
        p->pool[old].last_used = p->epoch;        /* keep it for the old frame */
        idx = pool_alloc(p);
        copy_bytes(p->pool[idx].data, p->pool[old].data, PPU_PAGE_BYTES);
        p->pool[idx].key = key;
        p->pool[idx].created = p->epoch;
        p->pool[idx].last_used = p->epoch;
        p->pool[old].key = -2;                    /* orphan: freed by age */
        *l = (int16_t)idx;
        for (s = 0; s < 8; s++)
            if (p->chr_key[s] == key)
                p->dpage[s] = p->pool[idx].data;
        p->line_dirty = 1;
    }
    p->cw_key = key;
    p->cw_epoch = p->epoch;
    p->cw_data = p->pool[idx].data;
    p->chr_gen++;
    decode_row(p->cw_data + tile * (8 * ROW_BYTES) + r * ROW_BYTES,
               raw[(tile << 4) + r], raw[(tile << 4) + r + 8]);
}

/* ------------------------------------------------------------------------ */

static void update_attr(ppu_t *p, int page, int offset)
{
#ifdef PPU_NO_SW_RENDER
    (void)p; (void)page; (void)offset;
#else
    /* offset: 0-63 within the attribute table */
    uint8_t a = p->ciram[page * 0x400 + 0x3C0 + offset];
    int qy = (offset >> 3) * 2, qx = (offset & 7) * 2;
    p->attr_rep[page][qy][qx]         = (uint32_t)(32 + ((a & 3) << 2)) * 0x01010101u;
    p->attr_rep[page][qy][qx + 1]     = (uint32_t)(32 + (a & 0x0C)) * 0x01010101u;
    p->attr_rep[page][qy + 1][qx]     = (uint32_t)(32 + ((a >> 2) & 0x0C)) * 0x01010101u;
    p->attr_rep[page][qy + 1][qx + 1] = (uint32_t)(32 + ((a >> 4) & 0x0C)) * 0x01010101u;
#endif
}

#ifdef PPU_TRACE
/* Host tracing only (tests/host_run.c): what the CPU writes to the PPU
 * registers, and what it reads back from $2002, with the line number. */
uint16_t ppu_trace_line;
uint16_t ppu_trace[4096][3];   /* line, register (0x300 + mode: mirroring), value */
int      ppu_trace_n;
static void ppu_trace_add(uint16_t what, uint16_t v)
{
    if (ppu_trace_n < 4096) {
        ppu_trace[ppu_trace_n][0] = ppu_trace_line;
        ppu_trace[ppu_trace_n][1] = what;
        ppu_trace[ppu_trace_n][2] = v;
        ppu_trace_n++;
    }
}
#endif

void ppu_set_mirroring(ppu_t *p, int mode)
{
#ifdef PPU_TRACE
    ppu_trace_add(0x300, (uint16_t)mode);
#endif
    static const uint8_t map[4][4] = {
        { 0, 0, 0, 0 }, { 1, 1, 1, 1 }, { 0, 1, 0, 1 }, { 0, 0, 1, 1 }
    };
    int i;
    for (i = 0; i < 4; i++) {
        p->nt_phys[i] = map[mode & 3][i];
        p->nt[i] = p->ciram + p->nt_phys[i] * 0x400;
    }
    p->line_dirty = 1;
    ppu_fastw_on = 0;
    p->chr_gen++;                            /* (ppu_fastw has the pages) */
}

void ppu_set_nt(ppu_t *p, int a, int b, int c, int d)
{
    const int v[4] = { a & 3, b & 3, c & 3, d & 3 };
    int i;
    for (i = 0; i < 4; i++) {
        p->nt_phys[i] = (uint8_t)v[i];
        p->nt[i] = p->ciram + v[i] * 0x400;
    }
    p->line_dirty = 1;
    ppu_fastw_on = 0;
    p->chr_gen++;
}

/* Fill extra nametable page 2 or 3 (a 1 KB nametable the mapper takes from
 * CHR ROM). Only a change counts as a write. */
/* One byte of a nametable page written from outside the PPU (MMC5 ExRAM). */
void ppu_nt_poke(ppu_t *p, int page, uint32_t off, uint8_t v)
{
    uint8_t *d = p->ciram + page * 0x400 + (off & 0x3FF);
    if (*d == v)
        return;
    *d = v;
    p->ciram_ver++;
    p->chunk_ver[(page * 0x400 + (off & 0x3FF)) >> 5] = p->ciram_ver;
    if (!p->no_attr_rep && (off & 0x3FF) >= 0x3C0)
        update_attr(p, page, (off & 0x3FF) - 0x3C0);
}

void ppu_load_nt(ppu_t *p, int page, const uint8_t *src)
{
    uint8_t *d = p->ciram + page * 0x400;
    int i;
    for (i = 0; i < 0x400; i++)
        if (d[i] != src[i])
            break;
    if (i == 0x400)
        return;
    for (i = 0; i < 0x400; i++)
        d[i] = src[i];
    p->ciram_ver++;
    for (i = 0; i < 32; i++)
        p->chunk_ver[page * 32 + i] = p->ciram_ver;
    for (i = 0; i < 64; i++)
        update_attr(p, page, i);
    p->line_dirty = 1;
}

void ppu_state_restored(ppu_t *p)
{
    int i;
    for (i = 0; i < 4; i++)
        p->nt[i] = p->ciram + (p->nt_phys[i] & 3) * 0x400;
    ppu_fastw_on = 0;
    ppu_fastw.ppu = 0;                       /* (fill it again) */
    p->ciram_ver++;
    for (i = 0; i < 64; i++) {
        int k;
        for (k = 0; k < PPU_NT_PAGES; k++)
            update_attr(p, k, i);
    }
    for (i = 0; i < PPU_NT_PAGES * 32; i++)
        p->chunk_ver[i] = p->ciram_ver;
    /* CHR-RAM pages decoded from the old contents: orphaned (freed by age,
     * as a frame still waiting to be drawn may use them) */
    for (i = 0; i < p->pool_count; i++)
        if (p->pool[i].key >= PPU_KEY_RAM)
            p->pool[i].key = -2;
    for (i = 0; i < 8; i++)
        p->ram_lookup[i] = -1;
    p->oam_dirty = 1;
    p->line_dirty = 1;
}

/* The CHR-ROM pages after those already in low work RAM
 * (ppu_predecode_chr_lwram first), into dst (the cartridge RAM). */
void ppu_predecode_chr(ppu_t *p, const uint8_t *chr_rom, uint32_t chr_size,
                       uint8_t *dst, uint32_t dst_bytes)
{
    const uint32_t first = p->chr_predec_lwram_pages;
    uint32_t pages, max_pages, i;
    p->chr_predec = 0;
    p->chr_predec_pages = 0;
    if (!chr_rom || !dst || chr_size < 1024u || dst_bytes < PPU_PAGE_BYTES)
        return;
    pages = chr_size >> 10;
    if (pages > PPU_MAX_ROM_PAGES)
        pages = PPU_MAX_ROM_PAGES;
    if (pages <= first)
        return;
    max_pages = dst_bytes / PPU_PAGE_BYTES;
    if (pages - first > max_pages)
        pages = first + max_pages;
    for (i = first; i < pages; i++)
        decode_page(dst + (i - first) * PPU_PAGE_BYTES, chr_rom + (i << 10));
    /* indexed by page number: the base is `first` pages before dst */
    p->chr_predec = dst - first * PPU_PAGE_BYTES;
    p->chr_predec_pages = pages;
}

void ppu_predecode_chr_lwram(ppu_t *p, const uint8_t *chr_rom, uint32_t chr_size,
                             uint8_t *dst, uint32_t dst_bytes)
{
    uint32_t pages, max_pages, i;
    p->chr_predec_lwram = 0;
    p->chr_predec_lwram_pages = 0;
    if (!chr_rom || !dst || chr_size < 1024u || dst_bytes < PPU_PAGE_BYTES)
        return;
    pages = chr_size >> 10;
    if (pages > PPU_MAX_ROM_PAGES)
        pages = PPU_MAX_ROM_PAGES;
    max_pages = dst_bytes / PPU_PAGE_BYTES;
    if (pages > max_pages)
        pages = max_pages;
    for (i = 0; i < pages; i++)
        decode_page(dst + i * PPU_PAGE_BYTES, chr_rom + (i << 10));
    p->chr_predec_lwram = dst;
    p->chr_predec_lwram_pages = pages;
}

void ppu_init(ppu_t *p, cpu6502_t *cpu, ppu_page_t *pool, int32_t count)
{
    size_t i;
    uint8_t *raw = (uint8_t *)p;
    const uint32_t ver = p->ciram_ver;       /* (nes_load keeps it) */
    ppu_fastw_on = 0;
    ppu_fastw.ppu = 0;                       /* (another game: fill it again) */
    for (i = 0; i < sizeof *p; i++)
        raw[i] = 0;
    p->ciram_ver = ver;
    if (!spread_ready)
        init_spread();
    p->cpu = cpu;
    p->oam_dirty = 1;
    p->pool = pool;
    p->pool_count = count;
    p->epoch = 1;
    p->cw_epoch = 0;                         /* (no CHR-RAM page cached) */
    p->ciram_ver++;
    for (i = 0; i < PPU_NT_PAGES * 32; i++)
        p->chunk_ver[i] = p->ciram_ver;
    for (i = 0; i < (size_t)count; i++) {
        pool[i].key = PPU_KEY_FREE;
        pool[i].last_used = 0;
        pool[i].created = 0;
    }
    for (i = 0; i < PPU_MAX_ROM_PAGES; i++)
        p->rom_lookup[i] = -1;
    for (i = 0; i < 8; i++)
        p->ram_lookup[i] = -1;
    for (i = 0; i < 64; i++) {
        update_attr(p, 0, (int)i);
        update_attr(p, 1, (int)i);
    }
    ppu_set_mirroring(p, PPU_MIRROR_HORIZONTAL);
}



/* ------------------------------------------------------------------------ */
/* VRAM access                                                              */

static inline uint8_t pal_index(uint16_t addr)
{
    uint8_t i = addr & 0x1F;
    if ((i & 0x13) == 0x10)
        i &= 0x0F;
    return i;
}

static uint8_t vram_read(ppu_t *p, uint16_t a)
{
    a &= 0x3FFF;
    if (a < 0x2000)
        return p->chr[a >> 10][a & 0x3FF];
    return p->nt[(a >> 10) & 3][a & 0x3FF];
}

static void vram_write(ppu_t *p, uint16_t a, uint8_t v)
{
    a &= 0x3FFF;
    if (a < 0x2000) {
        if (p->chr_writable && p->chr_key[a >> 10] >= PPU_KEY_RAM)
            chr_ram_write(p, a, v);
    } else if (a < 0x3F00) {
        int slot = (a >> 10) & 3;
        if (p->nt_phys[slot] >= 2u + p->nt2_ram)
            return;                          /* a nametable in ROM */
        p->nt[slot][a & 0x3FF] = v;
        p->ciram_ver++;
        p->chunk_ver[(p->nt_phys[slot] * 0x400 + (a & 0x3FF)) >> 5] = p->ciram_ver;
        if (!p->no_attr_rep && (a & 0x3FF) >= 0x3C0)
            update_attr(p, p->nt_phys[slot], (a & 0x3FF) - 0x3C0);
    } else {
        p->palette[pal_index(a)] = v & 0x3F;
    }
}

uint8_t ppu_read(ppu_t *p, uint16_t addr)
{
#ifdef PPU_TRACE
    if ((addr & 0xE007) == 0x2002)
        ppu_trace_add(0x2002, p->status);
#endif
    uint8_t r = p->open_bus;
    switch (addr & 7) {
    case 2:
        r = (uint8_t)((p->status & 0xE0) | (p->open_bus & 0x1F));
        p->status &= 0x7F;
        p->w = 0;
        break;
    case 4:
        r = p->oam[p->oam_addr];
        break;
    case 7: {
        uint16_t a = p->v & 0x3FFF;
        if (a >= 0x3F00) {
            r = (uint8_t)((p->palette[pal_index(a)] & 0x3F) | (p->open_bus & 0xC0));
            p->read_buf = vram_read(p, (uint16_t)(a - 0x1000));
        } else {
            r = p->read_buf;
            p->read_buf = vram_read(p, a);
        }
        p->v = (uint16_t)((p->v + ((p->ctrl & 0x04) ? 32 : 1)) & 0x7FFF);
        p->line_dirty = 1;
        break;
    }
    default:
        break;
    }
    p->open_bus = r;
    return r;
}

static __attribute__((noinline)) void ppu_write_slow(ppu_t *p, uint16_t addr, uint8_t v);

/* (see ppu.h) the core may do PPU register accesses itself until cycle
 * `until`, while this frame's copies of the written pages stay as they are */
void ppu_fastw_arm(ppu_t *p, uint32_t until)
{
#if defined(PPU_PAGE_4BPP) && defined(PPU_NO_SW_RENDER) && !defined(PPU_TRACE)
    ppu_fastw_t *f = &ppu_fastw;
    /* CHR-RAM: only the page written last, already this frame's copy */
    const uint32_t cw_ok = !p->chr_writable ? 2u : p->cw_epoch == p->epoch;
    int s;
    f->until = until;
    if (f->ppu == p && f->gen == p->chr_gen && f->cw_ok == cw_ok) {
        ppu_fastw_on = f;                   /* (the same pages as last time) */
        return;
    }
    f->cw_ok = cw_ok;
    f->gen = p->chr_gen;
    f->ppu = p;
    f->spread = spread4;
    f->dirty = &p->line_dirty;
    f->ver = &p->ciram_ver;
    for (s = 0; s < 8; s++) {
        f->raw[s] = p->chr[s];
        f->dec[s] = (cw_ok == 1 && p->chr_key[s] == p->cw_key) ? p->cw_data : 0;
    }
    for (s = 0; s < 4; s++) {
        const int ph = p->nt_phys[s];
        f->nt[s] = (ph < 2 + p->nt2_ram) ? p->nt[s] : 0;
        f->nt_ver[s] = p->chunk_ver + ph * 32;
    }
    ppu_fastw_on = f;
#else
    (void)p; (void)until;
#endif
}

int ppu_fastw_tile(const uint8_t *src, int first, int end)
{
#if defined(PPU_PAGE_4BPP) && !defined(PPU_TRACE)
    const ppu_fastw_t *f = ppu_fastw_on;
    ppu_t *p;
    uint32_t v, o;
    uint8_t *raw, *dec;
    int i;
    if (!f)
        return 0;
    p = f->ppu;
    v = p->v;
    if ((v & 0x6000u) || (int)(v & 15u) != first || (p->ctrl & 0x04))
        return 0;
    dec = f->dec[v >> 10];
    if (!dec)
        return 0;
    o = v & 0x3F0u;
    raw = f->raw[v >> 10] + o;
    for (i = first; i < end; i++)
        raw[i] = src[i];
    dec += (o >> 4) * (8 * ROW_BYTES);
    if (end - first > 8)
        for (i = 0; i < 8; i++)
            decode_row(dec + i * ROW_BYTES, raw[i], raw[i + 8]);
    else
        for (i = first; i < end; i++)
            decode_row(dec + (i & 7) * ROW_BYTES, raw[i & 7], raw[(i & 7) + 8]);
    p->open_bus = src[end - 1];
    p->line_dirty = 1;
    p->v = (uint16_t)((v + (uint32_t)(end - first)) & 0x7FFFu);
    return 1;
#else
    (void)src; (void)first; (void)end;
    return 0;
#endif
}

uint32_t ppu_fastw_run(const uint8_t *src, uint8_t val, uint32_t n)
{
#if defined(PPU_PAGE_4BPP) && !defined(PPU_TRACE)
    const ppu_fastw_t *f = ppu_fastw_on;
    ppu_t *p;
    uint32_t v, o, i, step;
    if (!f)
        return 0;
    p = f->ppu;
    v = p->v;
    o = v & 0x3FFu;
    step = (p->ctrl & 0x04) ? 32u : 1u;
    if (!(v & 0x6000u)) {                    /* CHR-RAM */
        uint8_t *raw = f->raw[v >> 10], *dec = f->dec[v >> 10];
        uint32_t t, e;
        if (!dec || step != 1u)
            return 0;
        if (n > 0x400u - o)
            n = 0x400u - o;
        if (src)
            for (i = 0; i < n; i++)
                raw[o + i] = src[i];
        else
            for (i = 0; i < n; i++)
                raw[o + i] = val;
        e = o + n;
        for (t = o & 0x3F0u; t < e; t += 16u) {  /* (whole tiles: the rest stays as it is) */
            const uint8_t *r = raw + t;
            uint8_t *d = dec + t * (8u * ROW_BYTES / 16u);
            for (i = 0; i < 8; i++, r++, d += ROW_BYTES)
                decode_row(d, r[0], r[8]);
        }
    } else if ((v & 0x6000u) == 0x2000u) {
        if ((v & 0x3F00u) == 0x3F00u) {      /* palette */
            if (step != 1u)
                return 0;
            if (n > 0x100u - (v & 0xFFu))
                n = 0x100u - (v & 0xFFu);
            for (i = 0; i < n; i++) {
                uint32_t k = (v + i) & 0x1Fu;
                if ((k & 0x13u) == 0x10u)
                    k &= 0x0Fu;
                p->palette[k] = (src ? src[i] : val) & 0x3Fu;
            }
        } else {                             /* nametables */
            const uint32_t q = (v >> 10) & 3u, end = (v & 0x3000u) == 0x3000u && q == 3u ? 0x300u : 0x400u;
            uint8_t *nt = f->nt[q];
            uint32_t ver = p->ciram_ver, *cv = f->nt_ver[q];
            if (!nt)
                return 0;
            if (step == 1u) {
                if (n > end - o)
                    n = end - o;
                if (src)
                    for (i = 0; i < n; i++)
                        nt[o + i] = src[i];
                else
                    for (i = 0; i < n; i++)
                        nt[o + i] = val;
                /* each write takes a version number; its 32 bytes keep the last */
                for (i = 32u - (o & 31u); i < n; i += 32u)
                    cv[(o + i - 1u) >> 5] = ver + i;
            } else {
                for (i = 0; i < n && o + i * 32u < end; i++) {
                    nt[o + i * 32u] = src ? src[i] : val;
                    cv[(o >> 5) + i] = ver + i + 1u;
                }
                n = i;
            }
            cv[(o + (n - 1u) * step) >> 5] = ver + n;
            p->ciram_ver = ver + n;
        }
    } else {
        return 0;
    }
    p->open_bus = src ? src[n - 1u] : val;
    p->line_dirty = 1;
    p->v = (uint16_t)((v + n * step) & 0x7FFFu);
    return n;
#else
    (void)src; (void)val; (void)n;
    return 0;
#endif
}

/* $2007 into CHR-RAM, to the page written last (already this frame's
 * copy): done here without the full register write's register saves
 * (Battletoads streams ~320 bytes of CHR a frame) */
void ppu_write(ppu_t *p, uint16_t addr, uint8_t v)
{
#ifndef PPU_TRACE
    if ((addr & 7) == 7) {
        const uint32_t a = p->v & 0x3FFFu;
        if (a < 0x2000u && p->chr_writable && p->cw_epoch == p->epoch &&
            p->chr_key[a >> 10] == p->cw_key) {
            uint8_t *raw = p->chr[a >> 10];
            const uint32_t tile = (a & 0x3FFu) >> 4, r = a & 7u;
            p->open_bus = v;
            p->line_dirty = 1;
            raw[a & 0x3FFu] = v;
            decode_row(p->cw_data + tile * (8 * ROW_BYTES) + r * ROW_BYTES,
                       raw[(tile << 4) + r], raw[(tile << 4) + r + 8]);
            p->v = (uint16_t)((p->v + ((p->ctrl & 0x04) ? 32 : 1)) & 0x7FFF);
            return;
        }
    }
#endif
    ppu_write_slow(p, addr, v);
}

static __attribute__((noinline)) void ppu_write_slow(ppu_t *p, uint16_t addr, uint8_t v)
{
    ppu_fastw_on = 0;
#ifdef PPU_TRACE
    if (addr <= 0x3FFF)
        ppu_trace_add(addr, v);
#endif
    p->open_bus = v;
    p->line_dirty = 1;
    switch (addr & 7) {
    case 0: {
        uint8_t old = p->ctrl;
        p->ctrl = v;
        p->t = (uint16_t)((p->t & 0xF3FF) | ((v & 3) << 10));
        if (!(old & 0x80) && (v & 0x80) && (p->status & 0x80))
            cpu_nmi_late(p->cpu);            /* NMI enabled during vblank: after the
                                              * next instruction (DKC4 saves its
                                              * copy of $2000 with it) */
        if ((old ^ v) & 0x20)
            p->oam_dirty = 1;                /* sprite size changed */
        break;
    }
    case 1:
        p->mask = v;
        break;
    case 3:
        p->oam_addr = v;
        break;
    case 4:
        p->oam[p->oam_addr++] = v;
        p->oam_dirty = 1;
        break;
    case 5:
        if (!p->w) {
            p->t = (uint16_t)((p->t & 0xFFE0) | (v >> 3));
            p->x = v & 7;
            p->w = 1;
        } else {
            p->t = (uint16_t)((p->t & 0x8C1F) | ((v & 7) << 12) | ((v & 0xF8) << 2));
            p->w = 0;
        }
        break;
    case 6:
        if (!p->w) {
            p->t = (uint16_t)((p->t & 0x00FF) | ((v & 0x3F) << 8));
            p->w = 1;
        } else {
            p->t = (uint16_t)((p->t & 0xFF00) | v);
            p->v = p->t;
            p->w = 0;
        }
        break;
    case 7:
        vram_write(p, p->v, v);
        p->v = (uint16_t)((p->v + ((p->ctrl & 0x04) ? 32 : 1)) & 0x7FFF);
        break;
    default:
        break;
    }
}

void ppu_oam_dma(ppu_t *p, const uint8_t *src)
{
    int i;
    if (p->oam_addr == 0 && !((uintptr_t)src & 3)) {
        /* the usual case: whole words */
        uint32_t *d = (uint32_t *)p->oam;
        const uint32_t *s = (const uint32_t *)src;
        for (i = 0; i < 64; i += 4) {
            d[i] = s[i];
            d[i + 1] = s[i + 1];
            d[i + 2] = s[i + 2];
            d[i + 3] = s[i + 3];
        }
    } else {
        for (i = 0; i < 256; i++)
            p->oam[(uint8_t)(p->oam_addr + i)] = src[i];
    }
    p->oam_dirty = 1;
}

/* ------------------------------------------------------------------------ */
/* Scroll increments (loopy)                                                */

static void incr_y(ppu_t *p)
{
    p->v = incr_y_v(p->v);
}

void ppu_end_visible_line(ppu_t *p)
{
    incr_y(p);
    p->v = (uint16_t)((p->v & ~0x041F) | (p->t & 0x041F));
}

void ppu_end_prerender_line(ppu_t *p)
{
    incr_y(p);
    p->v = (uint16_t)((p->v & ~0x041F) | (p->t & 0x041F));
    p->v = (uint16_t)((p->v & ~0x7BE0) | (p->t & 0x7BE0));
}

/* ------------------------------------------------------------------------ */
/* CPU side: sprite lists, sprite 0 hit, snapshots                          */

/* Master side: only how many sprites touch each line (overflow flag). */
static void count_sprites(ppu_t *p)
{
    /* sprites starting (+1) and ending (-1) at each line, then running sums
     * (mod 256: the counts never exceed 64) */
    uint32_t d32[65];
    uint8_t *d = (uint8_t *)d32;
    uint32_t i, line, c = 0, on = 0, ovf = 0;
    const uint32_t h = (p->ctrl & 0x20) ? 16 : 8;
    const uint8_t *o = p->oam;

    p->oam_dirty = 0;
    for (i = 0; i < 64; i++)
        if (o[i * 4] < 239)
            on++;
    if (on <= 8) {
        p->any_ovf = 0;                  /* line_cnt is not used then */
        return;
    }
    for (i = 0; i < 65; i++)
        d32[i] = 0;
    for (i = 0; i < 64; i++) {
        const uint32_t y = (uint32_t)o[i * 4] + 1;
        if (y < 240) {
            d[y]++;
            d[y + h > 240 ? 240 : y + h]--;
        }
    }
    for (line = 0; line < 240; line += 4) {
        if (d32[line / 4] == 0) {            /* none starts or ends here: four alike */
            *(uint32_t *)(void *)&p->line_cnt[line] = c * 0x01010101u;
            continue;                        /* (more than 8: seen where it got so) */
        }
        for (i = line; i < line + 4; i++) {
            c = (c + d[i]) & 255;
            p->line_cnt[i] = (uint8_t)c;
            ovf |= c > 8;
        }
    }
    p->any_ovf = (uint8_t)ovf;
}

/* Drawing side: the first 8 sprites on each line, in OAM order. */
void ppu_frame_expand(ppu_frame_t *f)
{
    int line;
    for (line = 1; line < 240; line++) {
        if (!f->rec[line]) {
            const ppu_line_state_t *pv = &f->line[line - 1];
            ppu_line_state_t *ls = &f->line[line];
            *ls = *pv;
            if (pv->mask) {                  /* rendering: end of line pv */
                uint16_t v = incr_y_v(pv->v);
                ls->v = (uint16_t)((v & ~0x041F) | (pv->t & 0x041F));
            }
            f->rec[line] = 1;
        }
    }
}

void ppu_frame_prepare(ppu_frame_t *f)
{
    ppu_frame_expand(f);
#ifndef PPU_NO_SW_RENDER
    uint32_t *c32 = (uint32_t *)f->spr_count;
    int i, line;
    const int h = (f->spr_ctrl & 0x20) ? 16 : 8;
    for (line = 0; line < 60; line++)
        c32[line] = 0;
    for (i = 0; i < 64; i++) {
        int y = f->oam[i * 4] + 1, end = y + h, l;
        if (end > 240)
            end = 240;
        for (l = y; l < end; l++)
            if (f->spr_count[l] < 8)
                f->spr[l][f->spr_count[l]++] = (uint8_t)i;
    }
#endif
}

#if !defined(PPU_NO_SW_RENDER) || !defined(PPU_PAGE_4BPP)
/* Sprite pattern row (8 bytes, values 0-3) for sprite s on a line. */
static const uint8_t *sprite_row(const uint8_t *const *dp, const uint8_t *o, int line, uint8_t ctrl)
{
    int h = (ctrl & 0x20) ? 16 : 8;
    int row = line - (o[0] + 1);
    int tile;
    if (o[2] & 0x80)
        row = h - 1 - row;
    if (h == 16) {
        tile = ((o[1] & 1) << 8) | (o[1] & 0xFE);
        if (row >= 8) {
            tile++;
            row -= 8;
        }
    } else {
        tile = ((ctrl & 0x08) << 5) | o[1];
    }
    return dp[tile >> 6] + ((tile & 63) << 6) + row * 8;
}
#endif

#ifdef PPU_PAGE_4BPP
#pragma GCC push_options
#pragma GCC optimize ("Os")
/* The background's row (8 pixels, 4 bits each) at tile column tx of the line with address v */
static inline uint32_t bg_row(const ppu_t *p, uint32_t v, uint32_t tx)
{
    const uint32_t tile = p->nt[((v >> 10) & 3u) ^ ((tx >> 5) & 1u)][(v & 0x3E0u) + (tx & 31u)];
    return ((const uint32_t *)p->dpage[((p->ctrl & 0x10) >> 2) + (tile >> 6)])[(tile & 63u) * 8u + ((v >> 12) & 7u)];
}

static __attribute__((noinline)) int sprite0_hit(const ppu_t *p, int line)
{
    const uint8_t *o = p->oam;
    const uint32_t v = p->v;
    const int cx = v & 31;
    int k, x, h = (p->ctrl & 0x20) ? 16 : 8, row = line - (o[0] + 1), stile;
    uint32_t sw, bg, pos, tx;

    if (o[2] & 0x80)
        row = h - 1 - row;
    if (h == 16) {
        stile = ((o[1] & 1) << 8) | (o[1] & 0xFE);
        if (row >= 8) {
            stile++;
            row -= 8;
        }
    } else {
        stile = ((p->ctrl & 0x08) << 5) | o[1];
    }
    sw = ((const uint32_t *)(p->spr_sep ? p->sdpage : p->dpage)[stile >> 6])[(stile & 63) * 8 + row];
    if (!sw)
        return -1;                           /* (nothing of the sprite on this line) */

    /* the background's 8 pixels there, from at most two tiles */
    x = o[3];
    pos = (uint32_t)(p->x + x);
    tx = (uint32_t)cx + (pos >> 3);
    bg = bg_row(p, v, tx);
    pos &= 7u;
    if (pos) {
        uint32_t w = bg_row(p, v, tx + 1u);
        do {
            bg = (bg << 4) | (w >> 28);
            w <<= 4;
        } while (--pos);
    }
    if (o[2] & 0x40)                         /* flipped */
        for (tx = sw, k = 0; k < 8; k++, tx >>= 4)
            sw = (sw << 4) | (tx & 15u);
    /* one bit for each pixel that is not transparent, in both */
    bg |= bg >> 1;
    bg |= bg >> 2;
    sw |= sw >> 1;
    sw |= sw >> 2;
    for (sw &= bg & 0x11111111u; sw && x < 255; x++, sw <<= 4)       /* (no hit at x = 255) */
        if ((sw >> 28) && (x >= 8 || (p->mask & 0x06) == 0x06))      /* (left-edge clipping) */
            return x;
    return -1;
}
#pragma GCC pop_options
#else
static int sprite0_hit(const ppu_t *p, int line)
{
    const uint8_t *o = p->oam;
    const uint8_t *px;
    uint16_t v = p->v;
    int fine_y = (v >> 12) & 7, cx = v & 31, cy = (v >> 5) & 31, ns = (v >> 10) & 3;
    int bg_slot = (p->ctrl & 0x10) ? 4 : 0;
    int k;

    px = sprite_row(p->spr_sep ? p->sdpage : p->dpage, o, line, p->ctrl);

    for (k = 0; k < 8; k++) {
        int x = o[3] + k;
        int c, pos, tx, nsx, tile;
        if (x > 254)
            break;                           /* no hit at x = 255 */
        if (x < 8 && (p->mask & 0x06) != 0x06)
            continue;                        /* left-edge clipping */
        c = (o[2] & 0x40) ? px[7 - k] : px[k];
        if (!c)
            continue;
        pos = p->x + x;
        tx = cx + (pos >> 3);
        nsx = ns;
        if (tx >= 32) {
            tx -= 32;
            nsx ^= 1;
        }
        tile = p->nt[nsx][cy * 32 + tx];
        if (p->dpage[bg_slot + (tile >> 6)][((tile & 63) << 6) + fine_y * 8 + (pos & 7)])
            return x;
    }
    return -1;
}
#endif

/* MMC5, sprites with their own banks: the frame's set that holds the
 * sprite pages now (added if new), as a line's mset (bit 6 + index) */
__attribute__((noinline)) uint8_t ppu_spr_set_index(ppu_t *p, int line)
{
    ppu_frame_t *f = p->snap;
    uint32_t k, n;
    if (line == 0)
        f->spr_n = 0;
    n = f->spr_n;
    for (k = 0; n && k < 8; k++)
        if (f->spr_set[n - 1][k] != p->sdpage[k])
            break;
    if (n == 0 || k < 8) {
        if (n < 8)
            f->spr_n = (uint8_t)++n;         /* (full: the last set changes) */
        for (k = 0; k < 8; k++)
            f->spr_set[n - 1][k] = p->sdpage[k];
    }
    return (uint8_t)(0x40 | (n - 1));
}

/* Record `line` again from the registers and banks now, with v as the
 * address its tiles come from (a $2006 write early in the line: nes.c). */
void ppu_rerecord_line(ppu_t *p, int line, uint16_t v)
{
    ppu_line_state_t *ls = &p->snap->line[line];
    int k;
    for (k = 0; k < 8; k++)
        ls->dp[k] = p->dpage[k];
    ls->v = v;
    ls->t = p->t;
    ls->x = p->x;
    ls->ctrl = p->ctrl;
    ls->mask = (p->mask & 0x18) ? p->mask : 0;
    for (k = 0; k < 4; k++)
        ls->nt_phys[k] = p->nt_phys[k];
#ifndef PPU_NO_M2
    ls->fe[0] = 0;
    ls->fe[1] = 0;
#endif
    ls->mset = p->spr_sep ? ppu_spr_set_index(p, line) : 0;
    p->snap->rec[line] = (uint8_t)(1u + p->pal_cur);
    p->line_dirty = 1;                        /* (the next line is recorded too) */
}

#pragma GCC push_options
#pragma GCC optimize ("Os")
/* The colour of a line with rendering off: the backdrop, or, with v in the palette, the
 * entry it points at (nesdev wiki, "PPU palettes": the background palette hack). */
uint8_t ppu_off_colour(const ppu_t *p)
{
    const uint8_t c = p->palette[(p->v & 0x3F00u) == 0x3F00u ? pal_index(p->v) : 0];
    return c & ((p->mask & 1) ? 0x30 : 0x3F);
}

void ppu_pal_split(ppu_t *p)
{
    ppu_pals_t *const q = p->snap ? p->snap->pals : 0;
    uint32_t k, i;
    if (!q)
        return;
    for (k = 0; k < q->n; k++) {
        for (i = 0; i < 32u && q->pal[k][i] == p->palette[i]; i++) {
        }
        if (i == 32u)
            break;
    }
    if (k == PPU_PALS)
        k = PPU_PALS - 1u;                   /* (more than are kept: the last) */
    else if (k == q->n) {
        copy_bytes(q->pal[k], p->palette, 32);
        q->n++;
    }
    p->pal_cur = (uint8_t)k;
}
#pragma GCC pop_options

int ppu_begin_line(ppu_t *p, int line)
{
#ifdef PPU_TRACE
    ppu_trace_line = (uint16_t)line;
#endif
    const uint8_t mask = p->mask;
    int y0;

    if (p->oam_dirty)
        count_sprites(p);

    /* Record the line only if something changed since the line before;
     * otherwise it follows from it (ppu_frame_expand). */
    if (p->line_dirty || line == 0) {
        ppu_line_state_t *ls = &p->snap->line[line];
        const uint8_t *const *src = p->dpage;
        const uint8_t **dst = ls->dp;
        dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = src[3];
        dst[4] = src[4]; dst[5] = src[5]; dst[6] = src[6]; dst[7] = src[7];
        ls->v = p->v;
        ls->t = p->t;
        ls->x = p->x;
        ls->ctrl = p->ctrl;
        ls->mask = (mask & 0x18) ? mask : 0;
        ls->nt_phys[0] = p->nt_phys[0];
        ls->nt_phys[1] = p->nt_phys[1];
        ls->nt_phys[2] = p->nt_phys[2];
        ls->nt_phys[3] = p->nt_phys[3];
#ifndef PPU_NO_M2
        ls->fe[0] = 0;
        ls->fe[1] = 0;
#endif
        ls->mset = p->spr_sep ? ppu_spr_set_index(p, line) : 0;
        p->snap->rec[line] = (uint8_t)(1u + p->pal_cur);
        p->line_dirty = 0;
        if (!(mask & 0x18))
            ls->x = ppu_off_colour(p);
    } else {
        p->snap->rec[line] = 0;
    }

    if (!(mask & 0x18))
        return -1;
    if ((mask & 0x10) && p->any_ovf && !(p->status & 0x20) && p->line_cnt[line] > 8)
        p->status |= 0x20;
    if ((mask & 0x18) != 0x18 || (p->status & 0x40))
        return -1;                            /* (a hit happens once a frame) */
    y0 = p->oam[0] + 1;                       /* is sprite 0 on this line? */
    if (line < y0 || line >= y0 + ((p->ctrl & 0x20) ? 16 : 8))
        return -1;
    return sprite0_hit(p, line);
}

uint8_t ppu_s0_row;                          /* the row of sprite 0 the look ahead last ended at */
#pragma GCC push_options
#pragma GCC optimize ("Os")
uint32_t ppu_status_change_line(ppu_t *p, uint32_t from, uint32_t ahead)
{
    uint32_t line = 240;
    const int show_spr = (p->mask & 0x10) != 0;

#ifdef IDLE_OLD
    return from;
#endif
    if (from >= 240)
        return from;
    if (p->oam_dirty)
        return from;                          /* sprite counts not known yet */
    if ((p->mask & 0x18) == 0x18 && !(p->status & 0x40)) {
        const uint32_t y0 = (uint32_t)p->oam[0] + 1;
        const uint32_t h = (p->ctrl & 0x20) ? 16 : 8;
        if (y0 + h > from) {
            line = (y0 > from) ? y0 : from;
            if (ahead && line == from) {
                /* On sprite 0's lines. Nothing is written while the CPU waits, so look
                 * now where the hit will be (it was woken at each of these lines: Zelda
                 * II's status bar, 19 a frame). v: as at the end of each line. */
                const uint16_t v = p->v;
                uint32_t l;
                for (l = from; l < 240 && l < y0 + h && l < from + ahead; l++) {
                    p->v = (uint16_t)((incr_y_v(p->v) & ~0x041Fu) | (p->t & 0x041Fu));
                    if (sprite0_hit(p, (int)l) >= 0)
                        break;
                }
                p->v = v;
                line = l < y0 + h ? l : 240;
                ppu_s0_row = (uint8_t)(l - y0);
            }
        }
    }
    if (show_spr && p->any_ovf && !(p->status & 0x20)) {
        uint32_t l;
        for (l = from; l < line; l++) {
            if (p->line_cnt[l] > 8) {
                line = l;
                break;
            }
        }
    }
    return line;
}
#pragma GCC pop_options

void ppu_capture_frame(ppu_t *p)
{
    ppu_fastw_on = 0;
    ppu_frame_t *f = p->snap;
    p->pal_multi = f->pals && f->pals->n > 1u;
    if (f->ciram_ver != p->ciram_ver) {      /* (most frames: no change) */
        /* only the 32-byte pieces written since this snapshot was filled
         * (versions only grow, so older pieces are already in it) */
        const uint32_t have = f->ciram_ver;
        int c;
        for (c = 0; c < PPU_NT_PAGES * 32; c++)
            if (p->chunk_ver[c] > have) {
                copy_bytes(f->ciram + c * 32, p->ciram + c * 32, 32);
                f->cver[c] = p->chunk_ver[c];
            }
        f->ciram_ver = p->ciram_ver;
    }
#ifndef PPU_NO_SW_RENDER
    if (!p->no_attr_rep)
        copy_bytes(f->attr_rep, p->attr_rep, sizeof f->attr_rep);
#endif
    copy_bytes(f->oam, p->oam, sizeof f->oam);
    copy_bytes(f->palette, p->palette, sizeof f->palette);
    f->spr_ctrl = p->ctrl;
    {
        /* pages mapped now stay alive while this frame is being drawn */
        int i;
        for (i = 0; i < 8; i++) {
            int16_t idx = *lookup_slot(p, p->chr_key[i]);
            if (idx >= 0)
                p->pool[idx].last_used = p->epoch;
            if (p->spr_sep) {
                idx = *lookup_slot(p, p->spr_key[i]);
                if (idx >= 0)
                    p->pool[idx].last_used = p->epoch;
            }
        }
    }
    p->epoch++;
}

/* ------------------------------------------------------------------------ */
/* Drawing (pure: reads only the snapshot)                                  */

int ppu_frame_fx(const ppu_frame_t *f, int line)
{
    return f->line[line].mask ? f->line[line].x : 0;
}

#ifndef PPU_NO_SW_RENDER
static void clear_edges(uint8_t *dst, int fx)
{
    int i;
    for (i = 0; i < fx; i++)
        dst[i] = 0;
    for (i = 256 + fx; i < PPU_LINE_BYTES; i++)
        dst[i] = 0;
}
#endif

void ppu_render_line(const ppu_frame_t *f, int line, uint8_t *dst)
{
#ifdef PPU_NO_SW_RENDER
    (void)f; (void)line; (void)dst;
#else
    const ppu_line_state_t *ls = &f->line[line];
    const uint8_t mask = ls->mask;
    const int fx = mask ? ls->x : 0;
    uint32_t *d = (uint32_t *)dst;
    int i;

    /* ---- Background ---- */
    if (mask & 0x08) {
        uint16_t v = ls->v;
        int fine_y = (v >> 12) & 7;
        int cx = v & 31, cy = (v >> 5) & 31, ns = (v >> 10) & 3;
        /* Address of every tile of the BG pattern table, rebuilt only when
         * this line's pages differ from the last line drawn (normally once
         * a frame). Only the drawing CPU uses this. */
        static const uint8_t *tile_addr[256];
        static const uint8_t *cached_dp[4];
        const int bs = (ls->ctrl & 0x10) ? 4 : 0;
        const uint32_t fy8 = (uint32_t)fine_y * 8;
        uint32_t *out = d;
        int remaining = 33;
        if (cached_dp[0] != ls->dp[bs] || cached_dp[1] != ls->dp[bs + 1] ||
            cached_dp[2] != ls->dp[bs + 2] || cached_dp[3] != ls->dp[bs + 3]) {
            int t;
            for (i = 0; i < 4; i++)
                cached_dp[i] = ls->dp[bs + i];
            for (t = 0; t < 256; t++)
                tile_addr[t] = cached_dp[t >> 6] + ((t & 63) << 6);
        }

#define TILE(t_)    do { const uint32_t *s_ = (const uint32_t *)(tile_addr[(t_)] + fy8); \
                         out[0] = s_[0] | rep; out[1] = s_[1] | rep; out += 2; } while (0)

        while (remaining > 0) {
            const int phys = ls->nt_phys[ns];
            const uint8_t *tp = f->ciram + phys * 0x400 + cy * 32 + cx;
            const uint32_t *rp = f->attr_rep[phys][cy >> 1] + (cx >> 1);
            int n = 32 - cx;
            uint32_t rep;
            if (n > remaining)
                n = remaining;
            remaining -= n;

            if (cx & 1) {                    /* odd start: single tile */
                rep = *rp++;
                TILE(*tp++);
                n--;
            }
            while (n >= 2) {                 /* tile pairs share a palette */
                rep = *rp++;
                TILE(tp[0]);
                TILE(tp[1]);
                tp += 2;
                n -= 2;
            }
            if (n) {
                rep = *rp;
                TILE(*tp);
            }
            cx = 0;
            ns ^= 1;
        }
#undef TILE
#ifndef PPU_PAGE_4BPP
        if (ls->fe[0] | ls->fe[1]) {
            /* MMC2/4: tiles drawn from the other bank */
            const int half = bs >> 2;
            const uint8_t *const *alt = f->m2[ls->mset & 7][half][ls->mset >> 7];
            const int cx0 = v & 31, ns0 = (v >> 10) & 3;
            int k;
            for (k = 0; k < 33; k++) {
                const int x = cx0 + k, side = (x >> 5) & 1, col = x & 31;
                if ((ls->fe[side] >> col) & 1) {
                    const int phys = ls->nt_phys[ns0 ^ side];
                    const uint32_t t = f->ciram[phys * 0x400 + cy * 32 + col];
                    const uint32_t rep = f->attr_rep[phys][cy >> 1][col >> 1];
                    const uint32_t *s = (const uint32_t *)(alt[t >> 6] + ((t & 63) << 6) + fy8);
                    d[k * 2] = s[0] | rep;
                    d[k * 2 + 1] = s[1] | rep;
                }
            }
        }
#endif
        if (!(mask & 0x02))                  /* hide BG in leftmost 8 pixels */
            for (i = 0; i < 8; i++)
                dst[fx + i] = PPU_BG_BASE;
    } else {
        for (i = 0; i < 66; i++)
            d[i] = 0x20202020u;
    }

    /* ---- Sprites ---- */
    if (mask & 0x10) {
        /* taken[x] == tag marks a pixel already claimed by an earlier
         * (higher-priority) sprite on this line; bumping the tag clears it.
         * Only the drawing CPU uses these. */
        static uint8_t taken[PPU_LINE_BYTES];
        static uint8_t tag;
        const int n = f->spr_count[line];
        const int left_clip = !(mask & 0x04);

        if (n && ++tag == 0) {
            for (i = 0; i < PPU_LINE_BYTES; i++)
                taken[i] = 0;
            tag = 1;
        }
        for (i = 0; i < n; i++) {
            const uint8_t *o = f->oam + f->spr[line][i] * 4;
            const uint8_t *px = sprite_row(ppu_line_spr(f, ls), o, line, ls->ctrl);
            const uint32_t *w = (const uint32_t *)px;
            const uint8_t attr = o[2];
            const uint8_t base = (uint8_t)(PPU_SPR_BASE + ((attr & 3) << 2));
            const int sx = o[3];
            uint8_t row[8];
            uint8_t *dp, *tk;
            int k, k0 = 0, k1 = 8;

            if ((w[0] | w[1]) == 0)
                continue;                    /* fully transparent row */
            if (attr & 0x40) {
                for (k = 0; k < 8; k++)
                    row[k] = px[7 - k];
            } else {
                for (k = 0; k < 8; k++)
                    row[k] = px[k];
            }
            if (sx > 248)
                k1 = 256 - sx;
            if (left_clip && sx < 8)
                k0 = 8 - sx;
            dp = dst + sx + fx;
            tk = taken + sx + fx;
            if (attr & 0x20) {               /* behind the background */
                for (k = k0; k < k1; k++) {
                    const uint8_t c = row[k];
                    if (c && tk[k] != tag) {
                        tk[k] = tag;
                        if (!(dp[k] & 3))
                            dp[k] = (uint8_t)(base | c);
                    }
                }
            } else {
                for (k = k0; k < k1; k++) {
                    const uint8_t c = row[k];
                    if (c && tk[k] != tag) {
                        tk[k] = tag;
                        dp[k] = (uint8_t)(base | c);
                    }
                }
            }
        }
    }

    clear_edges(dst, fx);
#endif
}

int ppu_palette_index(const ppu_frame_t *f, uint8_t b)
{
    int k;
    if (b < PPU_BG_BASE)
        return -1;
    k = b - PPU_BG_BASE;
    return ((k & 3) == 0 ? f->palette[0] : f->palette[k]) & 0x3F;
}
