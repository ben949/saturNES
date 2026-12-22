/*
 * snd_n163.h - the Namco 163's sound (Megami Tensei II) on SCSP slots,
 * included by snd_logic.c.
 *
 * Up to eight channels play 4-bit waves of 4 to 256 samples that the game
 * writes into the chip's 128 bytes. Each channel is one slot that loops the
 * wave as 8-bit PCM, every sample repeated (up to 8 times) so that the SCSP's
 * interpolation keeps its steps. A wave gets a place in sound RAM the first
 * time it is seen; places are used in turn, so one that still sounds is never
 * written over.
 *
 * Written from the nesdev wiki (Namco 163 audio: registers, frequency, one
 * channel updated every 15 CPU cycles, measured loudness).
 */
#ifndef SND_N163_H
#define SND_N163_H

#define N163_SLOT(c) (FM0 + (c))         /* (the VRC7's: no game has both) */
#define N163_WAVES   SND_V6PULSE         /* to 0x7000 */
#define N163_PLACE   258u                /* bytes: up to 256 samples and the first again (the SCSP
                                          * mixes a loop's last sample with the one behind it) */
#define N163_PLACES  95

static uint8_t  n163_r[128];             /* the chip's RAM */
static uint8_t  n163_mode;               /* submapper (bits 0-3), bit 7: sound off */
static uint8_t  n163_new;                /* a wave may have changed */
static uint8_t  n163_at;                 /* the next place to use */
static uint16_t n163_last[8];            /* each channel's last sample (its loop's length) */
static uint32_t n163_key[N163_PLACES];   /* what each place holds (0: nothing) */

static void n163_reset(void)
{
    uint32_t k;
    for (k = 0; k < sizeof n163_r; k++)
        n163_r[k] = 0;
    for (k = 0; k < N163_PLACES; k++)
        n163_key[k] = 0;                 /* (other waves may be there now) */
    n163_new = 1;
}

static void n163_write(uint8_t k, uint8_t v)
{
    if (n163_r[k] == v)
        return;
    n163_r[k] = v;
    /* (the registers of a channel in use are no wave, but its address, length) */
    if (k < 0x78 - ((n163_r[0x7F] >> 1) & 0x38) || (k & 7) == 4 || (k & 7) == 6 || k == 0x7F)
        n163_new = 1;
}

/* the place of the wave of `len` samples at sample address `at` (written now if
 * it is new), each repeated `rep` times */
static uint32_t n163_wave(uint32_t at, uint32_t len, uint32_t rep)
{
    uint32_t h = len, k, i, j, n = 0, w = 0, first = 0;
    for (i = 0; i < len; i++) {
        const uint32_t x = (at + i) & 0xFF;
        h = h * 33u + ((x & 1) ? n163_r[x >> 1] >> 4 : n163_r[x >> 1] & 15) + (h >> 27);
    }
    h |= 1;
    for (k = 0; k < N163_PLACES; k++)
        if (n163_key[k] == h)
            return k;
    for (;;) {                           /* the next place no channel plays */
        k = n163_at;
        n163_at = (uint8_t)(k + 1 < N163_PLACES ? k + 1 : 0);
        for (i = 0; i < 8 && s_sa[N163_SLOT(i)] != k; i++)
            ;
        if (i == 8)
            break;
    }
    n163_key[k] = h;
    for (i = 0; i < len; i++) {
        const uint32_t x = (at + i) & 0xFF;
        const uint32_t s = (uint32_t)(((x & 1) ? n163_r[x >> 1] >> 4 : n163_r[x >> 1] & 15) - 8) * 16u & 0xFFu;
        if (!i)
            first = s;
        for (j = 0; j < rep; j++, n++) {
            w = w << 8 | s;
            if (n & 1)
                PCM_PUT(N163_WAVES + k * N163_PLACE + (n & ~1u), (uint16_t)w);
        }
    }
    PCM_PUT(N163_WAVES + k * N163_PLACE + n, (uint16_t)(first << 8));   /* (n is even) */
    return k;
}

static void n163_update(void)
{
    /* TL (0.375 dB a step): volume 1-15; channels sharing the output; how
     * loud the board is (submapper 3: 12 dB above a 2A03 pulse, 4: 16.5, 5: 19) */
    static const uint8_t vol[16] = { 255, 63, 47, 37, 31, 25, 21, 18, 15, 12, 9, 7, 5, 3, 2, 0 };
    static const uint8_t share[8] = { 0, 16, 25, 32, 37, 41, 45, 48 };
    /* 2^16 x frequency step to SCSP pitch, by number of channels: the fraction
     * 1789773 / (15 x 65536 x 44100 x channels) as k / 2^e */
    static const uint16_t pk[8] = { 44330, 44330, 59107, 44330, 35464, 59107, 50663, 44330 };
    static const uint8_t pe[8] = { 30, 31, 32, 32, 32, 33, 33, 33 };
    const uint32_t more = (n163_r[0x7F] >> 4) & 7;
    const uint8_t sub = n163_mode & 15;
    const uint8_t loud = sub == 4 ? 6 : sub == 5 ? 0 : 17;
    uint32_t c;
    for (c = 0; c < 8; c++) {
        const uint8_t *const r = &n163_r[0x78 - c * 8];
        const int s = N163_SLOT((int)c);
        uint32_t q = (uint32_t)r[0] | (uint32_t)r[2] << 8 | (uint32_t)(r[4] & 3) << 16;
        const uint32_t len = 256u - (r[4] & 0xFCu);
        const uint32_t rep = len <= 32 ? 8 : len <= 64 ? 4 : len <= 128 ? 2 : 1;
        int o;
        if (c > more || !q || !(r[7] & 15) || (n163_mode & 0x80)) {
            set_tl(s, 0xFF);
            continue;
        }
        q *= rep;
        for (o = 0; q >= 65536u; o++)
            q >>= 1;
        for (; q < 32768u; o--)
            q <<= 1;
        q *= pk[more];
        o += 31 - pe[more];
        if (!(q & 0x80000000u)) {
            q <<= 1;
            o--;
        }
        if (o >= -8)
            set_pitch(s, (uint16_t)(((uint32_t)(o > 7 ? 7 : o) & 15u) << 11 | ((q >> 21) & 0x3FFu)));
        if (n163_new || s_sa[s] >= N163_PLACES) {
            const uint32_t k = n163_wave(r[6], len, rep);
            if (s_sa[s] != k) {
                const uint32_t a = N163_WAVES + k * N163_PLACE;
                const uint16_t last = (uint16_t)(len * rep - 1u);
                s_sa[s] = (uint16_t)k;
                if (!kon[s] || last != n163_last[c])
                    restart(s, a, 0, last, 1);
                else
                    slot_source(s, a, 0, last, 1, 1);
                n163_last[c] = last;
            }
        }
        set_tl(s, (uint16_t)(vol[r[7] & 15] + share[more] + loud));
    }
    n163_new = 0;
}
#endif
