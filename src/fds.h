/*
 * fds.h - the Famicom Disk System: RAM adapter and disk drive (included at
 * the end of nes.c, so compiled for size: nothing here runs per scan line).
 *
 * From the nesdev wiki ("Family Computer Disk System", "FDS disk format") and
 * what the BIOS does with the registers (traced in the host build):
 * - CPU $6000-$DFFF: 32 KB RAM; $E000-$FFFF: the 8 KB BIOS; PPU: 8 KB CHR RAM.
 * - $4020/$4021 timer reload; $4022 timer (bit 0 repeat, bit 1 on: loads the
 *   counter); the counter counts CPU cycles; at 0: IRQ, reload, and off
 *   unless repeat. Acknowledged by reading $4030, a $4022 write with bit 1
 *   clear, or $4023 bit 0 clear. $4023 bit 0: the disk registers ($4022 too).
 * - The drive: one spiral track a side. $4025 bit 0 = 1 and bit 1 = 0 runs
 *   it: the head goes back to the start ($4032 bit 1 "not ready" clears) and
 *   a byte passes under it every 1792 master clocks (149 1/3 CPU cycles),
 *   to the end of the side ($4030 bit 6, and "not ready" again).
 * - Reading ($4025 bit 2 = 1): with bit 6 set, the drive waits for the end
 *   of a gap (zero bits, then a 1 bit: the byte $80), then every byte sets
 *   $4030 bit 7 and, with bit 7 of $4025, the IRQ; $4031 gives the byte and
 *   acknowledges. The CRC (CRC-16/KERMIT) runs from the mark over the block
 *   and its two CRC bytes: 0 at the end means no error ($4030 bit 4, looked
 *   at with $4025 bit 4 set).
 * - Writing ($4025 bit 2 = 0): with bit 6 clear the drive writes zeros (a
 *   gap); with it set, $4024's byte each time (the flag and IRQ as above,
 *   $4024 acknowledges); with bit 4 set too, the two CRC bytes.
 * - $4025 bit 3: 1 horizontal mirroring, 0 vertical.
 * - $4032: bit 0 no disk, bit 1 not ready, bit 2 no disk or write protected.
 *   $4033 bit 7: the battery is good.
 *
 * The player changes sides (main.c, X+Z): nes_fds_switch. The disk comes out,
 * and FDS_OUT_FRAMES later the next side goes in (games look at $4032 to see
 * the disk go out and come back: Zelda once a frame).
 *
 * Fast loads. The BIOS waits for each byte in one place ($E7A3: CLI, JMP to
 * itself until the disk's IRQ), and its two loops that load a file's data
 * use it. nes_load_fds changes those places in its copy of the BIOS
 * (fds_patch), so that they ask for the next byte, or for a part of the file,
 * at once: writes to $40F0-$40F3, which no real hardware has. The waits for the
 * motor and for gaps between blocks go too. Everything else (which files,
 * error codes, retries, the stack) stays the BIOS's own work. A game with its
 * own loader uses the drive as it is, byte by byte; only the wait for the
 * motor and the gaps are cut short.
 * $40F0 write: one byte, as one IRQ (A: the byte to write next); $40F1 read:
 *   the byte that was read
 * $40F1 write: 8 bytes passed over; $0101 = 0 (the BIOS's count of them)
 * $40F2 / $40F3 write: a part of a file to RAM / to the PPU, from the BIOS's
 *   $0A (address) and $0C (bytes left - 1); not 0 written: do not store
 * $40F2 read: 1 if there is more of the file
 *
 * A side is kept as the drive sees it: a leading gap, then for each block
 * the mark $80, the block, its CRC and a gap; then the side's unused bytes
 * (zeros: a game can write new files there). The .fds file has the blocks
 * only.
 */

#define FDS_STOP 0                           /* the drive: not running */
#define FDS_SPIN 1                           /* running, the head going back to the start */
#define FDS_RUN  2                           /* reading or writing */
#define FDS_END  3                           /* the head at the end of the side */

#define FDS_SIDE_BYTES 65500u                /* a side in an .fds file */
#define FDS_LEAD  3540u                      /* the gap before the first block (~28,300 bits) */
#define FDS_GAP   122u                       /* between blocks (~976 bits) */
#define FDS_BYTE  149u                       /* a byte: 149 1/3 CPU cycles */
#define FDS_HOLD  2000u                      /* CPU cycles the drive waits after a fast byte */
#define FDS_RAM_CYCLES 4u                    /* CPU cycles a byte of a file takes (all in all: */
#define FDS_PPU_CYCLES 8u                    /*  what the SH-2 can do in a frame) */
#define FDS_CHUNK 256u                       /* bytes of a file loaded at a time */
#define FDS_OUT_FRAMES 45u                   /* a side change: frames with no disk in the drive */

static void fds_zero(uint8_t *d, uint32_t len)
{
    while (len--)
        *d++ = 0;
}

int fds_is_disk(const uint8_t *d, uint32_t size)
{
    static const char id[] = "*NINTENDO-HVC*";
    uint32_t k;
    if (size >= 16 + 56 && d[0] == 'F' && d[1] == 'D' && d[2] == 'S' && d[3] == 0x1A)
        d += 16, size -= 16;
    if (size < FDS_SIDE_BYTES || d[0] != 1)
        return 0;
    for (k = 0; k < 14; k++)
        if (d[1 + k] != (uint8_t)id[k])
            return 0;
    return 1;
}

static const uint8_t *fds_sides(const uint8_t *d, uint32_t *size, uint32_t *nsides)
{
    if (d[0] == 'F' && d[1] == 'D' && d[2] == 'S' && d[3] == 0x1A) {
        d += 16;
        *size -= 16;
    }
    *nsides = *size / FDS_SIDE_BYTES;
    return d;
}

/* CRC-16/KERMIT (reflected 0x1021, starts at 0), a byte at a time */
static uint16_t fds_crc_tab[256];

static void fds_crc_init(void)
{
    uint32_t b, k;
    for (b = 0; b < 256; b++) {
        uint32_t crc = b;
        for (k = 0; k < 8; k++)
            crc = (crc & 1) ? (crc >> 1) ^ 0x8408u : crc >> 1;
        fds_crc_tab[b] = (uint16_t)crc;
    }
}

#define fds_crc_byte(crc, b) \
    ((uint16_t)(((uint32_t)(crc) >> 8) ^ fds_crc_tab[((crc) ^ (b)) & 0xFF]))

/* The length of the block at s[at] in the .fds side s, 0: no more blocks */
static uint32_t fds_block_len(const uint8_t *s, uint32_t at)
{
    uint32_t len = 0;
    if (at >= FDS_SIDE_BYTES)
        return 0;
    switch (s[at]) {
    case 1: len = 56; break;
    case 2: len = 2; break;
    case 3: len = 16; break;
    case 4:
        if (at >= 16 && s[at - 16] == 3)
            len = 1u + (uint32_t)(s[at - 16 + 13] | (s[at - 16 + 14] << 8));
        break;
    default: break;
    }
    return at + len > FDS_SIDE_BYTES ? 0 : len;
}

/* A side as the drive sees it, into o (NULL: only its length, *olen).
 * Returns the bytes of the .fds side its blocks use. */
static uint32_t fds_blocks(const uint8_t *s, uint8_t *o, uint32_t *olen)
{
    uint32_t at = 0, len, w = FDS_LEAD;
    if (o)
        fds_zero(o, FDS_LEAD);
    while ((len = fds_block_len(s, at)) != 0) {
        if (o) {
            uint16_t crc = fds_crc_byte(0, 0x80);
            uint32_t k;
            o[w] = 0x80;
            for (k = 0; k < len; k++)
                crc = fds_crc_byte(crc, o[w + 1 + k] = s[at + k]);
            o[w + 1 + len] = (uint8_t)crc;
            o[w + 2 + len] = (uint8_t)(crc >> 8);
            fds_zero(o + w + 3 + len, FDS_GAP);
        }
        w += 3 + len + FDS_GAP;
        at += len;
    }
    /* the rest of the side: room for files a game writes */
    if (o)
        fds_zero(o + w, FDS_SIDE_BYTES - at);
    w += FDS_SIDE_BYTES - at;
    *olen = w;
    return at;
}

#define FDS_PART 512u

/* bytes lo to lo + FDS_PART - 1 of what fds_blocks makes of side s */
static void fds_part(const uint8_t *s, uint32_t lo, uint8_t *o)
{
    uint32_t at = 0, w = FDS_LEAD, len, k;
    fds_zero(o, FDS_PART);
    for (; w < lo + FDS_PART && (len = fds_block_len(s, at)) != 0; w += 3 + len + FDS_GAP, at += len) {
        if (w + 3 + len <= lo)
            continue;
        if (w >= lo)
            o[w - lo] = 0x80;
        for (k = w + 1 < lo ? lo - w - 1 : 0; k < len && w + 1 + k < lo + FDS_PART; k++)
            o[w + 1 + k - lo] = s[at + k];
        if (w + 1 + len < lo + FDS_PART) {
            uint16_t crc = fds_crc_byte(0, 0x80);
            for (k = 0; k < len; k++)
                crc = fds_crc_byte(crc, s[at + k]);
            if (w + 1 + len >= lo)
                o[w + 1 + len - lo] = (uint8_t)crc;
            if (w + 2 + len - lo < FDS_PART)
                o[w + 2 + len - lo] = (uint8_t)(crc >> 8);
        }
    }
}

static void fds_put32(uint8_t *o, uint32_t v)
{
    o[0] = (uint8_t)(v >> 24);
    o[1] = (uint8_t)(v >> 16);
    o[2] = (uint8_t)(v >> 8);
    o[3] = (uint8_t)v;
}

static uint32_t fds_get32(const uint8_t *i)
{
    return ((uint32_t)i[0] << 24) | ((uint32_t)i[1] << 16) | ((uint32_t)i[2] << 8) | i[3];
}

static uint32_t fds_sum(const uint8_t *p, uint32_t len)
{
    uint32_t h = 2166136261u;                /* FNV-1a */
    while (len--)
        h = (h ^ *p++) * 16777619u;
    return h;
}

/* A disk's changes: "FDC1", the disk's id, a checksum of the rest; then runs of
 * changed bytes: side, position (3 bytes), length (2 bytes), the bytes. */
#define FDS_CH_HEAD 12u
#define FDS_CH_ID   0x46444331u

uint32_t nes_fds_changes(const nes_t *n, uint8_t *out, uint32_t max)
{
    const fds_t *f = &n->fds;
    uint8_t part[FDS_PART];
    uint32_t o = FDS_CH_HEAD, k, p;
    for (k = 0; k < f->nsides; k++) {
        for (p = 0; p < 256; p++) {
            const uint32_t lo = p * FDS_PART;
            const uint8_t *s = f->side[k] + lo;
            uint32_t i = 0, len = FDS_PART;
            if (!(f->dirty[k][p >> 3] & (1u << (p & 7))))
                continue;
            if (len > f->side_len[k] - lo)
                len = f->side_len[k] - lo;
            fds_part(f->file + k * FDS_SIDE_BYTES, lo, part);
            while (i < len) {
                uint32_t e, j;
                if (s[i] == part[i]) {
                    i++;
                    continue;
                }
                /* to the last change with fewer than 6 equal bytes before it */
                for (e = j = i + 1; j < len && j < e + 6; j++)
                    if (s[j] != part[j])
                        e = j + 1;
                if (o + 6 + (e - i) > max)
                    return 0;
                fds_put32(out + o, (k << 24) | (lo + i));
                out[o + 4] = (uint8_t)((e - i) >> 8);
                out[o + 5] = (uint8_t)(e - i);
                o += 6;
                while (i < e)
                    out[o++] = s[i++];
            }
        }
    }
    fds_put32(out, FDS_CH_ID);
    fds_put32(out + 4, f->id);
    fds_put32(out + 8, fds_sum(out + FDS_CH_HEAD, o - FDS_CH_HEAD));
    return o;
}

/* are these changes whole, and of this disk? */
static int fds_changes_ok(const nes_t *n, const uint8_t *in, uint32_t len)
{
    uint32_t i = FDS_CH_HEAD;
    if (len < FDS_CH_HEAD || fds_get32(in) != FDS_CH_ID || fds_get32(in + 4) != n->fds.id ||
        fds_get32(in + 8) != fds_sum(in + FDS_CH_HEAD, len - FDS_CH_HEAD))
        return 0;
    while (i < len) {
        uint32_t m;
        if (i + 6 > len || in[i] >= n->fds.nsides)
            return 0;
        m = ((uint32_t)in[i + 4] << 8) | in[i + 5];
        if (i + 6 + m > len || (fds_get32(in + i) & 0xFFFFFFu) + m > n->fds.side_len[in[i]])
            return 0;
        i += 6 + m;
    }
    return 1;
}

int nes_fds_apply(nes_t *n, const uint8_t *in, uint32_t len)
{
    fds_t *f = &n->fds;
    uint8_t part[FDS_PART];
    uint32_t i, k, p;
    if (!fds_changes_ok(n, in, len))
        return -1;
    /* first back to the file's own bytes */
    for (k = 0; k < f->nsides; k++) {
        for (p = 0; p < 256; p++) {
            const uint32_t lo = p * FDS_PART;
            if (!(f->dirty[k][p >> 3] & (1u << (p & 7))))
                continue;
            fds_part(f->file + k * FDS_SIDE_BYTES, lo, part);
            for (i = 0; i < FDS_PART && lo + i < f->side_len[k]; i++)
                f->side[k][lo + i] = part[i];
        }
        fds_zero(f->dirty[k], sizeof f->dirty[k]);
    }
    for (i = FDS_CH_HEAD; i < len; ) {
        uint32_t m = ((uint32_t)in[i + 4] << 8) | in[i + 5];
        k = in[i];
        p = fds_get32(in + i) & 0xFFFFFFu;
        for (i += 6; m--; p++) {
            f->side[k][p] = in[i++];
            f->dirty[k][p >> 12] |= (uint8_t)(1u << ((p >> 9) & 7));
        }
    }
    return 0;
}

int nes_fds_unsaved(const nes_t *n)
{
    return n->fds.written && n->fds.drive != FDS_SPIN && n->fds.drive != FDS_RUN;
}

/* ---- save states (nes.c): the RAM, the tiles, the drive, the disk's changes ----
 * Most of the RAM is what a file on the disk had (the game's code), so each
 * page of 256 bytes is kept as its difference (XOR) from the file that is most
 * like it: mostly zeros, which pack to a third of the size. A byte per
 * page says which file (1, 2, .. in the order of the disk; 0 none). */

#define FDS_STATE_AT  offsetof(fds_t, pos)
#define FDS_STATE_LEN ((uint32_t)(sizeof(fds_t) - FDS_STATE_AT))
#define FDS_RAM_BYTES 0x8000u
#define FDS_CHR_BYTES 0x2000u
#define FDS_PAGES     ((FDS_RAM_BYTES + FDS_CHR_BYTES) >> 8)
#define FDS_CH_AT     (FDS_PAGES + FDS_RAM_BYTES + FDS_CHR_BYTES + FDS_STATE_LEN)

/* Page p (RAM from $6000, then the tiles) in d, changed to or from its
 * difference from file `want`; want 0: looks for the best file, does nothing,
 * returns it. */
static uint32_t fds_page(const nes_t *n, uint32_t p, uint8_t *d, uint32_t want)
{
    const uint32_t chr = p >= FDS_RAM_BYTES >> 8;
    const uint32_t lo = chr ? (p << 8) - FDS_RAM_BYTES : 0x6000u + (p << 8);
    uint32_t side, no = 0, best = 0, score = 0;
    for (side = 0; side < n->fds.nsides; side++) {
        const uint8_t *s = n->fds.file + side * FDS_SIDE_BYTES;
        uint32_t at = 0, len;
        for (; (len = fds_block_len(s, at)) != 0; at += len) {
            const uint8_t *h = s + at - 16, *b = s + at + 1;
            uint32_t from, to, a, k, same = 0;
            if (s[at] != 4)
                continue;
            if (++no > 255)
                return best;
            if (want && no != want)
                continue;
            a = h[11] | ((uint32_t)h[12] << 8);
            if ((h[15] != 0) != chr || a >= lo + 256u || a + len - 1u <= lo)
                continue;                    /* (loads somewhere else) */
            from = a > lo ? a : lo;
            to = a + len - 1u < lo + 256u ? a + len - 1u : lo + 256u;
            for (k = from; k < to; k++) {
                if (want)
                    d[k - lo] ^= b[k - a];
                else if (b[k - a] && d[k - lo] == b[k - a])
                    same++;
            }
            if (want)
                return want;
            if (same > score) {
                score = same;
                best = no;
            }
        }
    }
    return best;
}

static uint8_t *fds_state_save(const nes_t *n, uint8_t *o, const uint8_t *end)
{
    uint8_t *const which = o;
    uint32_t len, p;
    fds_gains((nes_t *)(uintptr_t)n);        /* (nothing the game could tell) */
    o += FDS_PAGES;
    state_copy(o, n->cpu.rmap[0x60], FDS_RAM_BYTES);
    state_copy(o + FDS_RAM_BYTES, n->chr_ram, FDS_CHR_BYTES);
    for (p = 0; p < FDS_PAGES; p++, o += 256) {
        which[p] = (uint8_t)fds_page(n, p, o, 0);
        if (which[p])
            fds_page(n, p, o, which[p]);
    }
    state_copy(o, (const uint8_t *)&n->fds + FDS_STATE_AT, FDS_STATE_LEN);
    o += FDS_STATE_LEN;
    len = nes_fds_changes(n, o, (uint32_t)(end - o));
    return len ? o + len : NULL;
}

static int fds_state_ok(const nes_t *n, const uint8_t *i, uint32_t len)
{
    return len > FDS_CH_AT && fds_changes_ok(n, i + FDS_CH_AT, len - FDS_CH_AT);
}

static void fds_state_load(nes_t *n, const uint8_t *i, uint32_t len)
{
    const uint8_t patched = n->fds.patched, *const which = i;
    uint8_t *const ram = n->cpu.rmap[0x60];
    uint32_t p;
    i += FDS_PAGES;
    for (p = 0; p < FDS_PAGES; p++, i += 256) {
        uint8_t *const d = p < FDS_RAM_BYTES >> 8 ? ram + (p << 8) : n->chr_ram + (p << 8) - FDS_RAM_BYTES;
        state_copy(d, i, 256);
        if (which[p])
            fds_page(n, p, d, which[p]);
    }
#ifdef __sh__
    cpu_sh2_ram_loaded(0, FDS_RAM_BYTES);
#endif
    state_copy((uint8_t *)&n->fds + FDS_STATE_AT, i, FDS_STATE_LEN);
    n->fds.patched = patched;                /* (the BIOS in memory now) */
    nes_fds_apply(n, which + FDS_CH_AT, len - FDS_CH_AT);
    n->fds.written |= 1;                     /* the disk's save follows the state */
    fds_sound_again(n);
}

uint32_t fds_work_bytes(const uint8_t *disk, uint32_t size)
{
    uint32_t n, k, total = 0, len;
    if (!fds_is_disk(disk, size))
        return 0;
    disk = fds_sides(disk, &size, &n);
    for (k = 0; k < n && k < FDS_MAX_SIDES; k++) {
        fds_blocks(disk + k * FDS_SIDE_BYTES, NULL, &len);
        total += (len + 3u) & ~3u;
    }
    return total;
}

/* What runs for every byte from the disk (about 120 a frame while it
 * loads): not compiled for size, as the rest of nes.c after boards.h is. */
#pragma GCC push_options
#pragma GCC optimize ("O2")

/* ---- events: the timer IRQ, the drive (one time: mapper_irq_at) ---- */

static void fds_schedule(nes_t *n)
{
    fds_t *f = &n->fds;
    uint32_t at = n->cpu.cycles + IRQ_FAR;
    if (f->tctrl & 2)
        at = f->t_at;
    if ((f->drive == FDS_SPIN || f->drive == FDS_RUN) && (int32_t)(f->next_at - at) < 0)
        at = f->next_at;
    timer_set(n, at);
}

static void fds_disk_irq(nes_t *n)
{
    n->fds.stat |= 0x80;
    if (n->fds.ctrl & 0x80)
        cpu_set_irq(&n->cpu, DISK_IRQ_SOURCE, 1);
}

/* the head at the end of the side: not ready until restarted */
static void fds_end(nes_t *n)
{
    n->fds.drive = FDS_END;
    n->fds.stat |= 0x40;
}

/* reading, no block found yet: on to the byte after the next mark */
static int fds_find(nes_t *n)
{
    fds_t *f = &n->fds;
    const uint8_t *s = f->side[f->cur];
    const uint32_t len = f->side_len[f->cur];
    uint32_t pos = f->pos, z = f->zrun;
    while (pos < len) {
        const uint8_t b = s[pos++];
        if (b == 0) {
            z++;
        } else {
            if (b == 0x80 && z >= 8) {
                f->sync = 1;
                f->crc = fds_crc_byte(0, 0x80);
                f->zrun = 0;
                f->pos = pos;
                return 1;
            }
            z = 0;
        }
    }
    f->pos = pos;
    fds_end(n);
    return 0;
}

/* writing: b under the head */
static void fds_put(fds_t *f, uint8_t b)
{
    uint8_t *s = f->side[f->cur];
    if (f->pos < f->side_len[f->cur]) {
        if (s[f->pos] != b) {
            s[f->pos] = b;
            f->written |= (uint8_t)(1u << f->cur);
            f->dirty[f->cur][f->pos >> 12] |= (uint8_t)(1u << ((f->pos >> 9) & 7));
        }
        f->pos++;
    }
    f->zrun = 0;
}

/* the byte under the head goes by */
static void fds_byte(nes_t *n)
{
    fds_t *f = &n->fds;
    if (f->pos >= f->side_len[f->cur]) {
        fds_end(n);
        return;
    }
    if (f->ctrl & 0x04) {                    /* reading */
        const uint8_t b = f->side[f->cur][f->pos];
        if ((f->ctrl & 0x40) && !f->sync) {
            fds_find(n);                     /* (a gap: no time) */
            return;
        }
        if (f->ctrl & 0x40) {
            f->rdata = b;
            f->crc = fds_crc_byte(f->crc, b);
            fds_disk_irq(n);
        }
        f->zrun = b ? 0 : (uint8_t)(f->zrun < 255 ? f->zrun + 1 : 255);
        f->pos++;
    } else {                                 /* writing */
        uint8_t b = 0;
        if (!(f->ctrl & 0x40)) {
            f->crc = 0;
            f->crc_left = 2;
        } else {
            if ((f->ctrl & 0x10) && f->crc_left) {
                b = f->crc_left == 2 ? (uint8_t)f->crc : (uint8_t)(f->crc >> 8);
                f->crc_left--;
            } else {
                b = f->wdata;
                f->crc = fds_crc_byte(f->crc, b);
            }
            fds_disk_irq(n);
        }
        fds_put(f, b);
    }
}

/* the drive and the timer up to now */
static void fds_due(nes_t *n)
{
    fds_t *f = &n->fds;
    const uint32_t now = n->cpu.cycles;
    if ((f->tctrl & 2) && (int32_t)(now - f->t_at) >= 0) {
        f->stat |= 0x01;
        cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 1);
        if (f->tctrl & 1)
            f->t_at += f->reload ? f->reload : 1u;
        else
            f->tctrl &= (uint8_t)~2u;
    }
    if (f->drive == FDS_SPIN && (int32_t)(now - f->next_at) >= 0)
        f->drive = FDS_RUN;
    while (f->drive == FDS_RUN && (int32_t)(now - f->next_at) >= 0) {
        f->next_at += FDS_BYTE;
        if (++f->next_r == 3) {              /* (149 1/3) */
            f->next_r = 0;
            f->next_at++;
        }
        f->hold = 0;
        fds_byte(n);
    }
    fds_schedule(n);
}

/* $4025 (or the disk going in and out): does the drive run? */
static void fds_motor(nes_t *n)
{
    fds_t *f = &n->fds;
    const int on = (f->ctrl & 3) == 1 && f->cur != 0xFF;
#ifdef FDS_DEBUG
    { extern void fds_dbg_motor(nes_t *, int); fds_dbg_motor(n, on); }
#endif
    if (!on) {
        f->drive = FDS_STOP;
        f->hold = 0;
        f->stat &= (uint8_t)~0x40u;
    } else if (f->drive == FDS_STOP) {
        f->drive = FDS_SPIN;                 /* the head goes back to the start: at once */
        f->next_at = n->cpu.cycles + 1u;
        f->pos = 0;
        f->zrun = 0;
        f->sync = 0;
        f->hold = 0;
    }
}

/* ---- the changed BIOS's own registers, $40F0-$40F3 (see the top) ---- */

/* one byte, as the drive's next IRQ would bring it */
static void fds_step(nes_t *n)
{
    fds_t *f = &n->fds;
    if (f->drive == FDS_SPIN)
        f->drive = FDS_RUN;
    if (f->drive == FDS_RUN && (f->ctrl & 0x44) == 0x44 && !f->sync)
        fds_find(n);
    if (f->drive == FDS_RUN)
        fds_byte(n);
    if (f->drive != FDS_RUN) {               /* (the real BIOS would wait forever) */
        f->rdata = 0;
        f->stat |= 0x40;                     /* its error $28 */
    }
}

/* a part of a file's data; returns the bytes done */
static uint32_t fds_load(nes_t *n, int to_ppu, int skip)
{
    fds_t *f = &n->fds;
    uint8_t *z = n->ram_p;
    uint32_t at = z[0x0A] | ((uint32_t)z[0x0B] << 8);
    uint32_t left = (z[0x0C] | ((uint32_t)z[0x0D] << 8)) + 1u, k, len = left;
    const uint8_t *s;
    uint32_t crc;

    f->more = 0;
    if (f->drive != FDS_RUN || !f->sync || (f->ctrl & 0x44) != 0x44) {
        f->stat |= 0x40;
        len = 0;
    } else if (len > f->side_len[f->cur] - f->pos) {
        len = f->side_len[f->cur] - f->pos;  /* (a file cut off) */
        left = len;
    }
    s = len ? f->side[f->cur] + f->pos : NULL;
    if (skip && z[0x09]) {
        /* a file that is not wanted: the BIOS does not look at its CRC */
        f->pos += len;
        left = 0;
        len = 0;
    } else if (len > FDS_CHUNK) {
        len = FDS_CHUNK;
    }
    crc = f->crc;
    for (k = 0; k < len; ) {
        uint32_t m = len - k, q;
        uint8_t *d = NULL;
        if (!skip && !to_ppu) {
            /* RAM: up to the end of its page; registers: the BIOS's store,
             * then back to the CPU (an NMI it switched on comes next) */
            const uint32_t pg = at >> 8;
            d = pg < 0x20 ? z + ((pg & 7) << 8) : pg >= 0x60 && pg < 0xE0 ? n->cpu.rmap[pg] : NULL;
            if (d) {
                d += at & 0xFF;
                if (m > 0x100u - (at & 0xFF))
                    m = 0x100u - (at & 0xFF);
            } else {
                const uint8_t b = s[k++];
                crc = fds_crc_byte(crc, b);
                bus_write(n, (uint16_t)at, b);
                at = (at + 1u) & 0xFFFF;
                len = k;
                break;
            }
        }
        if (d) {
            for (q = 0; q < m; q++) {
                const uint8_t b = s[k + q];
                crc = fds_crc_byte(crc, b);
                d[q] = b;
            }
#ifdef __sh__
            if (at >= 0x6000)
                cpu_sh2_ram_loaded(at - 0x6000u, m);
#endif
            at = (at + m) & 0xFFFF;
        } else {
            /* (the BIOS has switched rendering off: once in sync is enough) */
            int quiet = 0;
            if (!skip) {
                write_2007(n, 0x2007, s[k]);
                quiet = !ppu_rendering(&n->ppu);
            }
            for (q = 0; q < m; q++) {
                const uint8_t b = s[k + q];
                crc = fds_crc_byte(crc, b);
                if (skip || q == 0)
                    continue;
                if (quiet)
                    ppu_write(&n->ppu, 0x2007, b);
                else
                    write_2007(n, 0x2007, b);
            }
        }
        k += m;
    }
    f->crc = (uint16_t)crc;
    f->pos += len;
    if (len) {
        f->rdata = s[len - 1];
        left -= len;
        f->more = left != 0;
    }
    if (!f->more)
        left = 0;
    z[0x0A] = (uint8_t)at;
    z[0x0B] = (uint8_t)(at >> 8);
    z[0x0C] = (uint8_t)(left - 1u);
    z[0x0D] = (uint8_t)((left - 1u) >> 8);
    return len;
}

static void fds_fast(nes_t *n, uint16_t a, uint8_t v)
{
    fds_t *f = &n->fds;
    uint32_t k;
    if (a == 0x40F0) {
        fds_step(n);
        f->wdata = v;
    } else if (a == 0x40F1) {
        for (k = 0; k < 8; k++)
            fds_step(n);
        n->ram_p[0x101] = 0;
    } else {
        /* the CPU stands still meanwhile, so a big file takes some frames */
        k = fds_load(n, a == 0x40F3, v != 0);
        n->cpu.cycles += a == 0x40F3 ? k * FDS_PPU_CYCLES : k * FDS_RAM_CYCLES;
    }
    f->stat &= (uint8_t)~0x80u;
    cpu_set_irq(&n->cpu, DISK_IRQ_SOURCE, 0);
    f->hold = 1;                             /* the drive waits for the BIOS */
    f->next_at = n->cpu.cycles + FDS_HOLD;
    fds_schedule(n);
}

#pragma GCC push_options
#pragma GCC optimize ("Os")
/* ---- sound: the registers go to the sound logic (snd/snd_fds.h) ---- */

static void fds_log(nes_t *n, uint32_t r, uint8_t v)
{
    /* (once a frame the logic is told which chip it is, as with the Namco 163) */
    if (n->n163_told != (uint8_t)(n->frame | 1)) {
        n->n163_told = (uint8_t)(n->frame | 1);
        exp_log(n, APU_EXP_FDS, 0);
    }
    exp_log(n, (uint8_t)(0x80u + r), v);
}

/* The envelopes' gains (volume, modulator) up to now, for $4090 and $4092: the
 * slave plays them, this only counts along when someone looks. */
#define FDS_GAIN  0x5C                       /* in sreg */
#define FDS_GAINS 0xA5                       /* sreg[$5E]: a state that has them */
static void fds_gains(nes_t *n)
{
    fds_t *const f = &n->fds;
    const uint32_t c = n->cpu.cycles - f->env_at;
    uint32_t k;
    f->env_at = n->cpu.cycles;
    f->sreg[0x5E] = FDS_GAINS;
    if ((f->sreg[0x43] & 0x40) || !f->sreg[0x4A])
        return;
    for (k = 0; k < 2; k++) {
        const uint8_t r = f->sreg[0x40 + k * 4];
        const uint32_t per = 8u * ((r & 63u) + 1u) * (f->sreg[0x4A] + 1u);
        uint32_t t = f->env_t[k] + c, steps = t / per, g = f->sreg[FDS_GAIN + k];
        if (r & 0x80)
            continue;
        f->env_t[k] = t % per;
        if (!(r & 0x40))
            g = g > steps ? g - steps : 0;
        else if (g < 32)
            g = 32 - g > steps ? g + steps : 32;
        f->sreg[FDS_GAIN + k] = (uint8_t)g;
    }
}

/* $4040 + r written */
static void fds_sound(nes_t *n, uint32_t r, uint8_t v)
{
    uint8_t *const s = n->fds.sreg;
    if (r < 0x40) {
        if (!(s[0x49] & 0x80) || s[r] == v)
            return;                          /* (protected, or nothing new) */
    } else if (r == 0x48) {
        const uint32_t k = s[0x5B] & 31, sh = (k & 1) * 4;
        if (!(s[0x47] & 0x80))
            return;
        s[0x4B + (k >> 1)] = (uint8_t)((s[0x4B + (k >> 1)] & (0xF0 >> sh)) | (v & 7) << sh);
        s[0x5B] = (uint8_t)(k + 1);
    }
    if (r == 0x40 || r == 0x43 || r == 0x44 || r == 0x4A) {
        const uint32_t k = r == 0x44;
        fds_gains(n);
        if (r == 0x43) {
            if (v & 0x40)
                n->fds.env_t[0] = n->fds.env_t[1] = 0;
        } else if (r != 0x4A) {
            n->fds.env_t[k] = 0;
            if (v & 0x80)
                s[FDS_GAIN + k] = v & 63;
        }
    }
    s[r] = v;
    fds_log(n, r, v);
}

/* a state was loaded: everything again */
static void fds_sound_again(nes_t *n)
{
    static const uint8_t order[] = { 0x46, 0x47, 0x45, 0x4A, 0x49, 0x44, 0x40, 0x42, 0x43 };
    uint8_t *const s = n->fds.sreg;
    uint32_t k;
    if (s[0x5E] != FDS_GAINS) {              /* (a state from before they were kept) */
        s[FDS_GAIN] = s[0x40] & 63;
        s[FDS_GAIN + 1] = s[0x44] & 63;
    }
    n->fds.env_at = n->cpu.cycles;
    n->fds.env_t[0] = n->fds.env_t[1] = 0;
    exp_log(n, APU_EXP_FDS, 0);
    fds_log(n, 0x49, 0x80);
    for (k = 0; k < 64; k++)
        fds_log(n, k, s[k]);
    fds_log(n, 0x43, 0x80);
    fds_log(n, 0x47, 0x80);
    for (k = s[0x5B]; k < s[0x5B] + 32u; k++)
        fds_log(n, 0x48, (s[0x4B + ((k & 31) >> 1)] >> (k & 1) * 4) & 7);
    fds_log(n, 0x40, 0x80 | s[FDS_GAIN]);    /* (the gains, then the envelopes) */
    fds_log(n, 0x44, 0x80 | s[FDS_GAIN + 1]);
    for (k = 0; k < sizeof order; k++)
        fds_log(n, order[k], s[order[k]]);
}

#pragma GCC pop_options

static void fds_write(nes_t *n, uint16_t a, uint8_t v)
{
    fds_t *f = &n->fds;
#ifdef FDS_DEBUG
    { extern unsigned fds_dbg_w[256]; fds_dbg_w[a & 0xFF]++; }
#endif
    if (a >= 0x4040) {
        if (a >= 0x40F0 && a <= 0x40F3 && f->patched)
            fds_fast(n, a, v);
        else if (a <= 0x408A && (f->io & 2))
            fds_sound(n, a - 0x4040u, v);
        return;
    }
    fds_due(n);
    switch (a) {
    case 0x4020:
        f->reload = (uint16_t)((f->reload & 0xFF00) | v);
        break;
    case 0x4021:
        f->reload = (uint16_t)((f->reload & 0x00FF) | (v << 8));
        break;
    case 0x4022:
        if (!(f->io & 1))
            break;
        f->tctrl = v & 3;
        if (v & 2) {
            f->t_at = n->cpu.cycles + (f->reload ? f->reload : 1u);
        } else {
            f->stat &= (uint8_t)~0x01u;
            cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
        }
        break;
    case 0x4023:
        if ((f->io & 2) && !(v & 2)) {       /* the sound's registers off: silent */
            fds_sound(n, 0x40, 0x80);
            fds_sound(n, 0x45, 0);
        }
        f->io = v;
        if (!(v & 1)) {
            f->tctrl = 0;
            f->stat &= (uint8_t)~0x81u;
            f->ctrl = 0x06 | (f->ctrl & 0x08);   /* (the mirroring stays) */
            cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE | DISK_IRQ_SOURCE, 0);
            fds_motor(n);
        }
        break;
    case 0x4024:
        if (!(f->io & 1))
            break;
        f->wdata = v;
        f->stat &= (uint8_t)~0x80u;
        cpu_set_irq(&n->cpu, DISK_IRQ_SOURCE, 0);
        break;
    case 0x4025:
        if (!(f->io & 1))
            break;
        if ((v ^ f->ctrl) & 0x08) {
            ppu_sync(n);
            ppu_set_mirroring(&n->ppu, (v & 8) ? PPU_MIRROR_HORIZONTAL : PPU_MIRROR_VERTICAL);
        }
        if (!(v & 0x40))
            f->sync = 0;
        if ((v & 0x40) && !(f->ctrl & 0x40) && !(v & 4))
            f->crc = 0;                      /* (a block to write) */
        if (f->hold && f->drive == FDS_RUN && !(v & 4)) {
            /* the head stood still for the changed BIOS: the gap before a block
             * (its last byte is the BIOS's first, 0) and the CRC after it, each
             * as long as fds_blocks makes them */
            uint32_t k;
            if ((v & 0x40) && !(f->ctrl & 0x40)) {
                for (k = 0; k < FDS_GAP - 1u; k++)
                    fds_put(f, 0);
            } else if ((v & 0x50) == 0x50 && !(f->ctrl & 0x10)) {
                fds_put(f, (uint8_t)f->crc);
                fds_put(f, (uint8_t)(f->crc >> 8));
                f->crc_left = 0;
            }
        }
        f->ctrl = v;
        cpu_set_irq(&n->cpu, DISK_IRQ_SOURCE, 0);
        fds_motor(n);
        break;
    case 0x4026:
        f->ext = v;
        break;
    default:
        break;
    }
    fds_schedule(n);
}

static uint8_t fds_read(nes_t *n, uint16_t a)
{
    fds_t *f = &n->fds;
    uint8_t r;
#ifdef FDS_DEBUG
    { extern unsigned fds_dbg_r[256]; fds_dbg_r[a & 0xFF]++; }
#endif
    if (a >= 0x4040) {
        if (a == 0x40F1 && f->patched)
            return f->rdata;
        if (a == 0x40F2 && f->patched)
            return f->more;
        if (a < 0x4080)
            return (uint8_t)((f->sreg[a - 0x4040] & 0x3F) | 0x40);   /* the wave RAM */
        if (a == 0x4090 || a == 0x4092) {
            fds_gains(n);
            return f->sreg[FDS_GAIN + (a == 0x4092)] | 0x40;
        }
        return (uint8_t)(a >> 8);
    }
    fds_due(n);
    switch (a) {
    case 0x4030:
        r = (uint8_t)((f->stat & 0xC1) | (f->ctrl & 0x08));
        if ((f->ctrl & 0x10) && f->crc)
            r |= 0x10;                       /* CRC error */
        f->stat &= (uint8_t)~0x01u;          /* (acknowledges the timer IRQ) */
        cpu_set_irq(&n->cpu, MAPPER_IRQ_SOURCE, 0);
        break;
    case 0x4031:
        r = f->rdata;
        f->stat &= (uint8_t)~0x80u;
        cpu_set_irq(&n->cpu, DISK_IRQ_SOURCE, 0);
        break;
    case 0x4032:
#ifdef FDS_DEBUG
        { extern unsigned fds_dbg_4032; fds_dbg_4032++; }
#endif
        r = 0x40;
        if (f->cur == 0xFF)
            r |= 0x05;                       /* no disk (and so "protected") */
        if (f->drive != FDS_RUN)
            r |= 0x02;                       /* not ready */
        break;
    case 0x4033:
        r = (uint8_t)(0x80 | (f->ext & 0x7F));   /* the battery is good */
        break;
    default:
        return (uint8_t)(a >> 8);
    }
    fds_schedule(n);
    return r;
}

#pragma GCC pop_options

/* $6000-$FFFF without an entry in the write map: the BIOS, or RAM with
 * translated code */
static void fds_rom_write(nes_t *n, uint16_t a, uint8_t v)
{
    (void)n;
#ifdef __sh__
    if (a < 0xE000)
        cpu_sh2_ram_write(a - 0x6000u, v);
#else
    (void)a;
    (void)v;
#endif
}

/* the CPU's writes (its own function: cartridge games keep bus_write as it was) */
static void fds_bus_write(void *ctx, uint16_t a, uint8_t v)
{
    if (a >= 0x6000)
        fds_rom_write(ctx, a, v);
    else
        bus_write(ctx, a, v);
}

/* The places in the BIOS that wait for the disk (see the top). Only if every
 * one of them is as in Nintendo's BIOS: otherwise it stays as it is, and
 * loads take the drive's real time. */
static const struct { uint16_t at; uint8_t len, was[11], now[22]; } fds_patches[] = {
    /* a byte: JMP $E53E (was CLI; JMP $E7A4) */
    { 0xE7A3, 3, { 0x58, 0x4C, 0xA4 }, { 0x4C, 0x3E, 0xE5 } },
    /* a file to RAM: STY $40F2; LDA $40F2; BNE back; JMP $E572; and at $E53E, in
     * the room left, the byte: STA $40F0; LDX $40F1; SEI; TXA; RTS */
    { 0xE533, 20, { 0x20, 0xA3, 0xE7, 0xC0, 0x00, 0xD0, 0x08, 0x91, 0x0A, 0xE6, 0x0A },
      { 0x8C, 0xF2, 0x40, 0xAD, 0xF2, 0x40, 0xD0, 0xF8, 0x4C, 0x72, 0xE5,
        0x8D, 0xF0, 0x40, 0xAE, 0xF1, 0x40, 0x78, 0x8A, 0x60 } },
    /* a file to the PPU: STY $40F3; LDA $40F2; BNE back; JMP $E572 */
    { 0xE563, 11, { 0x20, 0xA3, 0xE7, 0xC0, 0x00, 0xD0, 0x03, 0x8D, 0x07, 0x20, 0x20 },
      { 0x8C, 0xF3, 0x40, 0xAD, 0xF2, 0x40, 0xD0, 0xF8, 0x4C, 0x72, 0xE5 } },
    /* a file's name: STA $40F1; CLI (was LDA #8; STA $0101; CLI) */
    { 0xE4A6, 6, { 0xA9, 0x08, 0x8D, 0x01, 0x01, 0x58 }, { 0x8D, 0xF1, 0x40, 0x58, 0xEA, 0xEA } },
    /* JSR $E153 (a wait of Y ms, Y = 0 after it): LDY #0; NOP */
    { 0xE652, 3, { 0x20, 0x53, 0xE1 }, { 0xA0, 0x00, 0xEA } },
    { 0xE655, 3, { 0x20, 0x53, 0xE1 }, { 0xA0, 0x00, 0xEA } },
    { 0xE65D, 3, { 0x20, 0x53, 0xE1 }, { 0xA0, 0x00, 0xEA } },
    { 0xE6E8, 3, { 0x20, 0x53, 0xE1 }, { 0xA0, 0x00, 0xEA } },
    { 0xE6ED, 3, { 0x20, 0x53, 0xE1 }, { 0xA0, 0x00, 0xEA } },
    { 0xE691, 3, { 0x20, 0x53, 0xE1 }, { 0xA0, 0x00, 0xEA } },
    { 0xE6BB, 3, { 0x20, 0x53, 0xE1 }, { 0xA0, 0x00, 0xEA } }
};
#define FDS_NPATCH (sizeof fds_patches / sizeof fds_patches[0])

static int fds_patch(uint8_t *bios)
{
    uint32_t i, k;
    for (i = 0; i < FDS_NPATCH; i++)
        for (k = 0; k < fds_patches[i].len && k < sizeof fds_patches[i].was; k++)
            if (bios[fds_patches[i].at - 0xE000u + k] != fds_patches[i].was[k])
                return 0;
    for (i = 0; i < FDS_NPATCH; i++)
        for (k = 0; k < fds_patches[i].len; k++)
            bios[fds_patches[i].at - 0xE000u + k] = fds_patches[i].now[k];
    return 1;
}

int nes_fds_switch(nes_t *n)
{
    fds_t *f = &n->fds;
    if (f->nsides < 2)
        return 0;
    if (!f->swap)
        f->swap = 1;
    return 1;
}

int nes_fds_frame(nes_t *n)
{
    fds_t *f = &n->fds;
#ifdef __sh__
    cpu_sh2_ram_frame();
#endif
    if (f->swap == 1) {
        /* (not while the drive reads or writes) */
        if (f->drive == FDS_SPIN || f->drive == FDS_RUN)
            return 0;
        f->swap = 2;
        f->swap_left = FDS_OUT_FRAMES;
        f->swap_next = (uint8_t)((f->cur + 1u) % f->nsides);
        f->cur = 0xFF;
        fds_motor(n);
        return 1;
    }
    if (f->swap == 2 && --f->swap_left == 0) {
        f->swap = 0;
        f->cur = f->swap_next;
        fds_motor(n);
        fds_schedule(n);
        return 2 + f->cur;
    }
    return 0;
}

int nes_load_fds(nes_t *n, const uint8_t *disk, uint32_t size, uint8_t *mem,
                 uint8_t *work, uint32_t work_size, ppu_page_t *pool, int32_t pool_count)
{
    uint32_t sides, k, at = 0;
    const uint32_t whole = size;
    int p;
    uint8_t *raw = (uint8_t *)n;
    const uint8_t *d;

    if (!fds_is_disk(disk, size))
        return -1;
    d = fds_sides(disk, &size, &sides);
    if (sides > FDS_MAX_SIDES)
        return -2;
    if (fds_work_bytes(disk, whole) > work_size)
        return -3;
    {
        const uint32_t ver = n->ppu.ciram_ver;   /* (as nes_load) */
        size_t i;
        for (i = 0; i < sizeof *n; i++)
            raw[i] = 0;
        n->ppu.ciram_ver = ver;
    }
    init_line_off();
    n->b_off = n->m3_off = line_off_tab[0];

    n->prg = mem + 0x8000u;                  /* the BIOS */
    n->prg_size = FDS_BIOS_BYTES;
    n->chr = NULL;
    n->chr_size = 0;
    n->mapper = 20;
    n->mirroring = PPU_MIRROR_HORIZONTAL;
    cpu_init(&n->cpu, bus_read, fds_bus_write, n);
    ppu_init(&n->ppu, &n->cpu, pool, pool_count);
    apu_init(&n->apu);
    n->ram_p = n->ram;
    for (p = 0; p < 0x20; p++)
        n->cpu.rmap[p] = n->cpu.wmap[p] = n->ram + ((p & 7) << 8);
    for (p = 0x60; p < 0xE0; p++)
        n->cpu.rmap[p] = n->cpu.wmap[p] = mem + ((uint32_t)(p - 0x60) << 8);
    for (p = 0xE0; p < 0x100; p++)
        n->cpu.rmap[p] = mem + ((uint32_t)(p - 0x60) << 8);
    cpu_map_changed(&n->cpu);
    n->mwrite = fds_rom_write;
    n->irq_timer = 1;
    n->prg16_mask = n->prg8_mask = 0;
    n->chr1k_mask = 7;
    n->ppu.chr_writable = 1;
    map_chr8(n, 0);
    ppu_set_mirroring(&n->ppu, PPU_MIRROR_HORIZONTAL);
    n->mapper_irq_at = n->cpu.cycles + IRQ_FAR;

    /* the sides, as the drive sees them */
    fds_crc_init();
    n->fds.file = d;
    for (k = 0; k < sides; k++) {
        uint32_t len;
        fds_blocks(d + k * FDS_SIDE_BYTES, work + at, &len);
        n->fds.side[k] = work + at;
        n->fds.side_len[k] = len;
        at += (len + 3u) & ~3u;
    }
    n->fds.patched = (uint8_t)fds_patch(mem + 0x8000u);
    n->fds.nsides = (uint8_t)sides;
    n->fds.cur = 0;                          /* side A in the drive */
    n->fds.ctrl = 0x06;
#ifdef __sh__
    {
        extern void cpu_sh2_jit_ram_code(uint8_t *mem);
        cpu_sh2_jit_ram_code(mem);
    }
    cpu_sh2_sel = cpu_sh2_m1 = 0;            /* (no other game's mapper) */
    cpu_sh2_jit_init(&n->cpu, mem, 0x8000u + FDS_BIOS_BYTES);
    {
        extern void cpu_sh2_jit_fixed(uint16_t lo);
        cpu_sh2_jit_fixed(0xE000u);
    }
#endif
    return 0;
}
