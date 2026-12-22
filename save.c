/*
 * save.c - battery RAM saves.
 *
 * Packed format: "ns" 02 00, u32 checksum of the 8 KB (big-endian), then
 * tokens:
 *   00-7F  c + 1 literal bytes follow
 *   80-BF  the next byte, repeated c - 0x80 + 3 times (3-66)
 *   C0-FF  copy c - 0xC0 + 5 bytes (5-68) from the ROM at the 24-bit
 *          offset that follows (big-endian)
 * The checksum also catches a save being loaded with a different ROM.
 */
#include "save.h"

/* Runs in menus, at load and in save jobs only: compiled for size */
#pragma GCC optimize ("Os")

#define KEY       8                      /* bytes hashed to find ROM matches */
#define HASH_BITS 14
#define NONE      0xFFFF
#define MAX_CHAIN 16

static const uint8_t *_rom;
static uint32_t _rom_size;
static int _have_matches;                /* _best_* hold the last pack's matches */

/* work tables (SAVE_WORK_BYTES, placed by the caller) */
static uint32_t *_best_at;               /* [SAVE_RAM_BYTES] */
static uint16_t *_head;                  /* [1 << HASH_BITS] */
static uint16_t *_next;                  /* [SAVE_RAM_BYTES] */
static uint8_t  *_best_len;              /* [SAVE_RAM_BYTES] */

void save_work(void *mem)
{
    uint8_t *p = (uint8_t *)mem;
    _best_at = (uint32_t *)p;   p += 4 * SAVE_RAM_BYTES;
    _head = (uint16_t *)p;      p += 2 * (1 << HASH_BITS);
    _next = (uint16_t *)p;      p += 2 * SAVE_RAM_BYTES;
    _best_len = p;
}

static uint32_t checksum(const uint8_t *p, uint32_t n)
{
    uint32_t h = 2166136261u;            /* FNV-1a */
    while (n--)
        h = (h ^ *p++) * 16777619u;
    return h;
}

static inline uint32_t mix(uint32_t a, uint32_t b)
{
    return ((a ^ (b >> 5) ^ (b << 7)) * 2654435761u) >> (32 - HASH_BITS);
}

static uint32_t hash8(const uint8_t *p)
{
    const uint32_t a = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                       ((uint32_t)p[2] << 8) | p[3];
    const uint32_t b = ((uint32_t)p[4] << 24) | ((uint32_t)p[5] << 16) |
                       ((uint32_t)p[6] << 8) | p[7];
    return mix(a, b);
}

void save_file_name(char *out, const char *game_name)
{
    static const char hex[] = "0123456789ABCDEF";
    const char *s;
    uint32_t h = 0;
    int n = 0, k = 0;

    for (s = game_name; *s; s++)
        h = h * 31u + (uint8_t)*s;
    while (SAVE_PREFIX[n]) {
        out[n] = SAVE_PREFIX[n];
        n++;
    }
    s = game_name;
    if (s[0] == 't' && s[1] == 'h' && s[2] == 'e' && s[3] == ' ')
        s += 4;                          /* "the legend of zelda" -> LEGEND */
    for (; *s && k < 6; s++) {
        char c = *s;
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 32);
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            out[n++] = c;
            k++;
        }
    }
    out[n++] = hex[(h >> 4) & 15];
    out[n++] = hex[h & 15];
    out[n] = 0;
}

void save_index(const uint8_t *rom, uint32_t rom_size)
{
    if (rom_size > 0x1000000)
        rom_size = 0x1000000;            /* 24-bit offsets */
    _rom = rom;
    _rom_size = rom_size;
    _have_matches = 0;
}

/*
 * For every RAM position, find the longest run of ROM bytes (5-68) that it
 * starts with: hash the RAM in 8-byte windows, then slide over the ROM once
 * and extend every window that hits. Windows of one repeated byte are left
 * out (run-length codes handle those, and they would make long chains).
 */
static void find_rom_matches(const uint8_t *ram)
{
    uint32_t i, p;

    for (i = 0; i < (1u << HASH_BITS); i++)
        _head[i] = NONE;
    for (i = 0; i < SAVE_RAM_BYTES; i++) {
        _best_len[i] = 0;
        _next[i] = NONE;
    }
    if (!_rom || _rom_size < KEY)
        return;
    for (i = SAVE_RAM_BYTES - KEY + 1; i-- > 0; ) {
        uint32_t k, h;
        for (k = 1; k < KEY && ram[i + k] == ram[i]; k++)
            ;
        if (k == KEY)
            continue;
        h = hash8(ram + i);
        _next[i] = _head[h];
        _head[h] = (uint16_t)i;
    }
    {
    uint32_t a = 0, b = 0;
    for (p = 0; p < KEY - 1; p++) {
        a = (a << 8) | (b >> 24);
        b = (b << 8) | _rom[p];
    }
    for (p = 0; p + KEY <= _rom_size; p++) {
        uint32_t s, chain = 0;
        a = (a << 8) | (b >> 24);
        b = (b << 8) | _rom[p + KEY - 1];
        s = _head[mix(a, b)];
        for (; s != NONE && chain < MAX_CHAIN; s = _next[s], chain++) {
            uint32_t n = 0, limit = SAVE_RAM_BYTES - s;
            if (limit > 68)
                limit = 68;
            if (limit > _rom_size - p)
                limit = _rom_size - p;
            if (limit <= _best_len[s])
                continue;
            while (n < limit && _rom[p + n] == ram[s + n])
                n++;
            if (n > _best_len[s]) {
                _best_len[s] = (uint8_t)n;
                _best_at[s] = p;
            }
        }
    }
    }
    _have_matches = 1;
}

/* A match at s also covers s+1.. (shorter by one): fill those in, so
 * positions inside runs of one byte still find their match. */
static void spread_matches(void)
{
    uint32_t i;
    for (i = 1; i < SAVE_RAM_BYTES; i++) {
        if (_best_len[i - 1] > _best_len[i] + 1) {
            _best_len[i] = (uint8_t)(_best_len[i - 1] - 1);
            _best_at[i] = _best_at[i - 1] + 1;
        }
    }
}

/* Quick update: keep the matches of the last pack where they still hold
 * (battery RAM changes little between saves). Takes ~1% of a full search. */
static void recheck_matches(const uint8_t *ram)
{
    uint32_t i = SAVE_RAM_BYTES, next_ok = 0, next_at = 0, next_len = 0;

    /* From the end: where position i+1 continues i's match (ROM offset one
     * further), i's verified length follows from i+1's. */
    while (i-- > 0) {
        const uint32_t len = _best_len[i], at = _best_at[i];
        uint32_t n = 0;
        if (len) {
            if (i + 1 < SAVE_RAM_BYTES && next_at == at + 1 && next_len) {
                n = (ram[i] == _rom[at]) ? next_ok + 1 : 0;
                if (n > len)
                    n = len;
            } else {
                const uint8_t *r = _rom + at;
                while (n < len && r[n] == ram[i + n])
                    n++;
            }
        }
        next_ok = n;
        next_at = at;
        next_len = len;
        _best_len[i] = (uint8_t)(n >= 5 ? n : 0);
    }
}

static uint32_t run_length(const uint8_t *ram, uint32_t i)
{
    uint32_t run = 1;
    while (i + run < SAVE_RAM_BYTES && run < 66 && ram[i + run] == ram[i])
        run++;
    return run;
}

uint32_t save_pack(const uint8_t *ram, uint8_t *out, int thorough)
{
    const uint32_t sum = checksum(ram, SAVE_RAM_BYTES);
    uint32_t i = 0, o = 8, lit_at = 0, lit_n = 0;

    if (thorough || !_have_matches)
        find_rom_matches(ram);
    else
        recheck_matches(ram);
    spread_matches();
    out[0] = 'n'; out[1] = 's'; out[2] = 2; out[3] = 0;
    out[4] = (uint8_t)(sum >> 24); out[5] = (uint8_t)(sum >> 16);
    out[6] = (uint8_t)(sum >> 8);  out[7] = (uint8_t)sum;

    while (i < SAVE_RAM_BYTES) {
        const uint32_t run = run_length(ram, i);
        const uint32_t at = _best_at[i];
        const uint32_t m = _best_len[i];
        int token = 0;                   /* 1 run, 2 rom copy */

        if (m >= 5 && m > run)
            token = 2;
        else if (run >= 3)
            token = 1;

        if (token == 0) {
            if (lit_n == 0) {
                lit_at = o++;            /* reserve the count byte */
            }
            out[o++] = ram[i++];
            if (++lit_n == 128) {
                out[lit_at] = 127;
                lit_n = 0;
            }
            continue;
        }
        if (lit_n) {
            out[lit_at] = (uint8_t)(lit_n - 1);
            lit_n = 0;
        }
        if (token == 1) {
            out[o++] = (uint8_t)(0x80 + run - 3);
            out[o++] = ram[i];
            i += run;
        } else {
            out[o++] = (uint8_t)(0xC0 + m - 5);
            out[o++] = (uint8_t)(at >> 16);
            out[o++] = (uint8_t)(at >> 8);
            out[o++] = (uint8_t)at;
            i += m;
        }
    }
    if (lit_n)
        out[lit_at] = (uint8_t)(lit_n - 1);
    return o;
}

int save_unpack(const uint8_t *in, uint32_t len, uint8_t *ram)
{
    uint32_t i = 8, o = 0, sum;

    if (len < 8 || in[0] != 'n' || in[1] != 's' || in[2] != 2)
        return -1;
    sum = ((uint32_t)in[4] << 24) | ((uint32_t)in[5] << 16) | ((uint32_t)in[6] << 8) | in[7];
    while (i < len && o < SAVE_RAM_BYTES) {
        const uint8_t c = in[i++];
        uint32_t n;
        if (c < 0x80) {
            n = (uint32_t)c + 1;
            if (i + n > len || o + n > SAVE_RAM_BYTES)
                return -1;
            while (n--)
                ram[o++] = in[i++];
        } else if (c < 0xC0) {
            n = (uint32_t)c - 0x80 + 3;
            if (i >= len || o + n > SAVE_RAM_BYTES)
                return -1;
            while (n--)
                ram[o++] = in[i];
            i++;
        } else {
            uint32_t at;
            n = (uint32_t)c - 0xC0 + 5;
            if (i + 3 > len || o + n > SAVE_RAM_BYTES || !_rom)
                return -1;
            at = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
            i += 3;
            if (at + n > _rom_size)
                return -1;
            while (n--)
                ram[o++] = _rom[at++];
        }
    }
    if (o != SAVE_RAM_BYTES || checksum(ram, SAVE_RAM_BYTES) != sum)
        return -1;
    return 0;
}

/* ------------------------------------------------------------------------ */
/* The header: "SaroSave", u32 size, u16 block size, u16 free blocks, .. $3E: the
 * first save's block, $40: used blocks (a bit each). A save's first block: name (11),
 * $0C size, $10 comment, $3E the next save, $40 its blocks. (From the
 * firmware's source, Firm_Saturn/game_save.c.) */
static uint32_t be16(volatile uint8_t *p) { return ((uint32_t)p[0] << 8) | p[1]; }

/* A save's first block? Its blocks must be as many as its size needs. */
static int saroo_save(volatile uint8_t *p)
{
    const uint32_t size = be16(p + 0x0E);
    uint32_t i, n = 0;
    for (i = 0; i < 512; i++)
        n += (p[0x40 + (i >> 3)] >> (i & 7)) & 1;
    return p[0] >= 0x20 && p[0] <= 0x7E && be16(p + 0x0C) == 0 && size != 0 &&
           n == (size + 127) / 128 && !(p[0x40] & 1);
}

int saroo_repair(volatile uint8_t *mem)
{
    static const char magic[] = "SaroSave\0\1\0\0\0\200";
    uint8_t used[64], seen[64];
    uint32_t at = 0, k, i, n;
    int changed = 0, cut = 0;

    for (i = 0; i < 14; i++)
        if (mem[i] != (uint8_t)magic[i])
            return 0;
    for (i = 0; i < 64; i++)
        used[i] = seen[i] = 0;
    used[0] = seen[0] = 1;                   /* the header itself */
    while ((k = be16(mem + at * 128 + 0x3E)) != 0) {
        volatile uint8_t *const p = mem + k * 128;
        volatile uint8_t *const link = mem + at * 128 + 0x3E;
        if (k >= 512 || (seen[k >> 3] & (1u << (k & 7))) || !saroo_save(p)) {
            link[0] = link[1] = 0;
            changed = cut = 1;
            break;
        }
        seen[k >> 3] |= (uint8_t)(1u << (k & 7));
        used[k >> 3] |= (uint8_t)(1u << (k & 7));
        for (i = 0; i < 64; i++)
            used[i] |= p[0x40 + i];
        at = k;
    }
    /* The chain was cut: the saves that came after it are put at its end. Theirs are
     * the blocks still marked as used (a deleted save's are not). */
    for (k = 1; cut && k < 512; k++) {
        volatile uint8_t *const p = mem + k * 128;
        const uint8_t bit = (uint8_t)(1u << (k & 7));
        if (!(mem[0x40 + (k >> 3)] & bit) || (used[k >> 3] & bit) || !saroo_save(p))
            continue;
        for (i = 0; i < 64 && !(p[0x40 + i] & (uint8_t)(used[i] | ~mem[0x40 + i])); i++)
            ;
        if (i < 64 || (p[0x40 + (k >> 3)] & bit))
            continue;
        mem[at * 128 + 0x3E] = (uint8_t)(k >> 8);
        mem[at * 128 + 0x3F] = (uint8_t)k;
        p[0x3E] = p[0x3F] = 0;
        used[k >> 3] |= bit;
        for (i = 0; i < 64; i++)
            used[i] |= p[0x40 + i];
        at = k;
    }
    for (n = 512, i = 0; i < 512; i++)
        n -= (used[i >> 3] >> (i & 7)) & 1;
    for (i = 0; i < 64; i++)
        if (mem[0x40 + i] != used[i]) {
            mem[0x40 + i] = used[i];
            changed = 1;
        }
    if (be16(mem + 0x0E) != n) {
        mem[0x0E] = (uint8_t)(n >> 8);
        mem[0x0F] = (uint8_t)n;
        changed = 1;
    }
    return changed;
}

/* ------------------------------------------------------------------------ */
/* Save states: LZ77. Groups of 8 items after a flag byte (bit set = match);
 * a literal is one byte, a match two: offset - 1 (12 bits), length - 3
 * (4 bits). Header: "LZ", then the unpacked length (2 bytes, big end). */

#define LZ_HASH(p) ((uint32_t)(((p)[0] << 4) ^ ((p)[1] << 2) ^ (p)[2]) & 4095u)

uint32_t state_pack(const uint8_t *in, uint32_t len, uint8_t *out, void *work)
{
    uint16_t *head = work;                   /* last position + 1 per hash */
    uint32_t i = 0, o = 4, k;
    uint32_t flag_at = 0;
    int bit = 8;
    for (k = 0; k < 4096; k++)
        head[k] = 0;
    out[0] = 'L';
    out[1] = 'Z';
    out[2] = (uint8_t)(len >> 8);
    out[3] = (uint8_t)len;
    while (i < len) {
        uint32_t best = 0, dist = 0;
        if (bit == 8) {
            flag_at = o++;
            out[flag_at] = 0;
            bit = 0;
        }
        if (i + 3 <= len) {
            const uint32_t h = LZ_HASH(in + i);
            const uint32_t cand = head[h];
            head[h] = (uint16_t)(i + 1);
            if (cand && i - (cand - 1) <= 4096) {
                const uint32_t c = cand - 1;
                uint32_t m = 0, lim = len - i;
                if (lim > 18)
                    lim = 18;
                while (m < lim && in[c + m] == in[i + m])
                    m++;
                if (m >= 3) {
                    best = m;
                    dist = i - c;
                }
            }
        }
        if (best) {
            out[flag_at] |= (uint8_t)(1u << bit);
            out[o++] = (uint8_t)(((dist - 1) >> 4) & 0xFF);
            out[o++] = (uint8_t)((((dist - 1) & 15) << 4) | (best - 3));
            /* index the skipped positions too */
            for (k = 1; k < best && i + k + 3 <= len; k++)
                head[LZ_HASH(in + i + k)] = (uint16_t)(i + k + 1);
            i += best;
        } else {
            out[o++] = in[i++];
        }
        bit++;
    }
    return o;
}

uint32_t state_unpack(const uint8_t *in, uint32_t len, uint8_t *out, uint32_t max)
{
    uint32_t i = 4, o = 0, total;
    if (len < 4 || in[0] != 'L' || in[1] != 'Z')
        return 0;
    total = ((uint32_t)in[2] << 8) | in[3];
    if (total > max)
        return 0;
    while (o < total) {
        uint8_t flags;
        int bit;
        if (i >= len)
            return 0;
        flags = in[i++];
        for (bit = 0; bit < 8 && o < total; bit++) {
            if (flags & (1u << bit)) {
                uint32_t dist, n, k;
                if (i + 2 > len)
                    return 0;
                dist = (((uint32_t)in[i] << 4) | (in[i + 1] >> 4)) + 1;
                n = (in[i + 1] & 15u) + 3;
                i += 2;
                if (dist > o || o + n > total)
                    return 0;
                for (k = 0; k < n; k++, o++)
                    out[o] = out[o - dist];
            } else {
                if (i >= len)
                    return 0;
                out[o++] = in[i++];
            }
        }
    }
    return total;
}

