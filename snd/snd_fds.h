/*
 * snd_fds.h - the Famicom Disk System's sound channel on SCSP slot X0,
 * included by snd_logic.c.
 *
 * One channel plays a wave of 64 6-bit samples that the game writes. Two
 * envelopes move its volume and the depth of its modulator, a table of 32
 * steps that bends the pitch (vibrato, slides, effects).
 *
 * The unit's output goes through a low pass of about 2 kHz. It is worked into
 * the wave (256 samples a period: each step 4 times, filtered for the pitch it
 * will play at), which also keeps the steps' overtones from folding over. Waves
 * go to places in sound RAM in turn, so what is still queued or playing is not
 * written over.
 * The modulator runs at its own speed. A slow one (vibrato, slides): the slot's
 * pitch follows its mean over each update (0.7 ms). A fast one changes the
 * timbre, too fast for that: then a second slot, not heard, plays how far the
 * bend has moved the wave (the sum of its steps, less its mean) and moves X0's
 * place in the wave by it (MDL, as the VRC7's FM). That needs a table that comes
 * back to where it began and a move of at most 3 periods; else as a slow one.
 *
 * Written from the nesdev wiki (FDS audio).
 */
#ifndef SND_FDS_H
#define SND_FDS_H

#define FDS_WAVES   SND_V6PULSE          /* to 0x5000 */
#define FDS_PLACE   516u                 /* bytes: 256 samples and the first again: the SCSP mixes a
                                          * sample with the next one in memory, at the loop's end too
                                          * (it was the next place's wave: a tick every period) */
#define FDS_PLACES  31
#define FDS_LONG    0x05000              /* 2 places of 8 periods, for the fast modulator */
#define FDS_FM_MIN  128u                 /* modulator frequency from which it is fast (55 Hz) */
#define FDS_MOD     FM0                  /* the slot that is not heard (the VRC7's) */

static uint8_t  fd_wave[64];
static uint8_t  fd_r[11];                /* $4080-$408A */
static uint8_t  fd_tab[32];              /* the modulator's steps */
static uint8_t  fd_vol, fd_depth;        /* the envelopes' gains */
static uint8_t  fd_ph;                   /* place in fd_tab x 2 */
static uint8_t  fd_new, fd_at;           /* wave changed; the last place used */
static uint8_t  fd_fm, fd_x0, fd_long;   /* fast modulator: on; X0's place; the same, a long one */
static uint32_t fd_p, fd_when;           /* pitch the wave was filtered for, and when */
static uint32_t fd_key;                  /* 1: the fast modulator's slot is set up */
/* The fast modulator, worked out only when something changed (at every update it
 * took a whole field: Zelda II's text): the counter after each half step of a
 * round, whether it comes back to where it began, where the slot's round begins,
 * and what the last result was for */
static int8_t   fd_e[64];
static uint8_t  fd_ok, fd_rot, fd_d, fd_rd;     /* 0: look again, 1: yes, 2: never; ...; depth; depth drawn */
static uint32_t fd_msum, fd_peak, fd_mp, fd_mm;
static uint16_t fd_mdl;                  /* X0's MDL word as set */
static int32_t  fd_ctr;                  /* the modulator's counter, -64 to 63 */
static uint32_t fd_acc, fd_vt, fd_dt;    /* modulator; envelopes: cycles since a step */
static uint32_t fd_last;                 /* now_abs, up to where it has run */
static uint32_t fd_sum, fd_n;            /* pitch factors since the last update */

/* (for size: work RAM is nearly full, and all but the filter is little work) */
#pragma GCC push_options
#pragma GCC optimize ("Os")

static void fds_snd_reset(void)
{
    uint32_t k;
    for (k = 0; k < 64; k++)
        fd_wave[k] = 0;
    for (k = 0; k < 11; k++)
        fd_r[k] = 0;
    for (k = 0; k < 32; k++)
        fd_tab[k] = 0;
    fd_r[3] = 0x80;
    fd_r[10] = 0xE8;
    fd_vol = fd_depth = fd_ph = fd_at = fd_fm = fd_x0 = fd_long = 0;
    fd_new = 1;
    fd_ctr = 0;
    fd_acc = fd_vt = fd_dt = fd_sum = fd_n = 0;
    fd_last = fd_p = fd_when = fd_key = 0;
    fd_ok = 0;
    fd_mdl = 0;                          /* (slot_init) */
}

/* the pitch's factor, x 64, with the counter at ctr */
static uint32_t fds_bend(int32_t ctr)
{
    int32_t t = ctr * (int32_t)fd_depth;
    if ((t & 0x0F) && !(t & 0x800))
        t += 0x20;
    return ((uint32_t)(t + 0x400) >> 4) & 0xFF;
}

static void fds_env(uint32_t cycles, uint32_t *t, uint8_t r, uint8_t *gain)
{
    const uint32_t per = 8u * ((r & 63u) + 1u) * (fd_r[10] + 1u);
    if ((r & 0x80) || (fd_r[3] & 0x40) || !fd_r[10])
        return;
    for (*t += cycles; *t >= per; *t -= per) {
        if (r & 0x40) {
            if (*gain < 32)
                (*gain)++;
        } else if (*gain) {
            (*gain)--;
        }
    }
}

/* the counter after step s of the table */
static int32_t fds_count(int32_t ctr, uint32_t s)
{
    static const int8_t step[8] = { 0, 1, 2, 4, 0, -4, -2, -1 };
    return s == 4 ? 0 : ((ctr + step[s] + 64) & 127) - 64;
}

#pragma GCC push_options
#pragma GCC optimize ("O2")
static void fds_snd_run(void)
{
    const uint32_t c = now_abs - fd_last;
    /* (the bends' mean is for a slow modulator that is heard) */
    const int want = !fd_fm && fd_vol && !(fd_r[3] & 0x80);
    fd_last = now_abs;
    fds_env(c, &fd_vt, fd_r[0], &fd_vol);
    fds_env(c, &fd_dt, fd_r[4], &fd_depth);
    if (fd_r[7] & 0x80)
        return;
    fd_acc += (fd_r[6] | (fd_r[7] & 15u) << 8) * c;
    if (fd_acc >= 65536u) {
        uint32_t n = fd_acc >> 16, ph = fd_ph;
        int32_t ctr = fd_ctr;
        fd_acc &= 0xFFFFu;
        if (!want && fd_ok == 1 && fd_e[ph] == ctr) {
            fd_ph = (uint8_t)((ph + n) & 63);        /* (known already) */
            fd_ctr = fd_e[fd_ph];
            return;
        }
        if (want)
            fd_n += n;
        do {
            ctr = fds_count(ctr, fd_tab[ph >> 1]);
            ph = (ph + 1) & 63;
            if (want)
                fd_sum += fds_bend(ctr);
        } while (--n);
        fd_ctr = ctr;
        fd_ph = (uint8_t)ph;
    }
}
#pragma GCC pop_options

/* r: $4040 + r */
static void fds_snd_write(uint8_t r, uint8_t v)
{
    if (r < 0x40) {
        if (fd_wave[r] != (v & 63)) {
            fd_wave[r] = v & 63;
            fd_new = 1;
        }
        return;
    }
    r -= 0x40;
    if (r > 10)
        return;
    fds_snd_run();
    if (r == 0) {
        fd_vt = 0;
        if (v & 0x80)
            fd_vol = v & 63;
    } else if (r == 4) {
        fd_dt = 0;
        if (v & 0x80)
            fd_depth = v & 63;
    } else if (r == 3) {
        if (!(v & 0x80) && (fd_r[3] & 0x80))
            retrig[X0] = 1;              /* the wave starts over */
        if (v & 0x40)
            fd_vt = fd_dt = 0;
    } else if (r == 5) {
        fd_ctr = ((v + 64) & 127) - 64;
    } else if (r == 7) {
        if (v & 0x80)
            fd_acc = 0;
    } else if (r == 8 && (fd_r[7] & 0x80)) {
        fd_tab[fd_ph >> 1] = v & 7;
        fd_ok = 0;
        fd_ph = (fd_ph + 2) & 63;
    }
    fd_r[r] = v;
}

#pragma GCC pop_options

/* the wave, filtered for pitch p, to sound RAM at `at`, `times` times.
 * Two filters: the unit's own low pass, and the mean over what the slot skips (twice). It
 * takes a sample of p / 404 (at 1,700 Hz: ten), and overtones above
 * 22 kHz would fold back as tones that do not belong to the note. */
static void fds_render(uint32_t p, uint32_t at, uint32_t times)
{
    /* the low pass: 1 - exp(-x), near enough, x = 2 kHz x 2 pi / (109 p samples a second) */
    const int32_t a = p > 58 ? (int32_t)(115u * 4096u / (p + 57u)) : 4096;
    const uint32_t n1 = 1u + p / 300u, n2 = 1u + p / 250u, rec = 65536u / (n1 * n2);
    int16_t d1[32];                      /* the last samples, and their sums */
    int32_t d2[32];
    int32_t mean = 0, y = 0, s1 = 0, s2 = 0;
    uint32_t i, k;
    uint16_t v = 0, first = 0;
    for (i = 0; i < 64; i++)
        mean += fd_wave[i];
    for (i = 0; i < 32; i++)
        d1[i] = 0, d2[i] = 0;
    for (i = 0; i < 512; i++) {          /* once round to settle, once to keep */
        const int32_t x = ((int32_t)fd_wave[(i >> 2) & 63] * 64 - mean) * 4;     /* (a step: 256) */
        y += ((x * 8 - y) * a) >> 12;    /* (x 8) */
        s1 += (y >> 3) - d1[(i - n1) & 31];
        d1[i & 31] = (int16_t)(y >> 3);
        s2 += s1 - d2[(i - n2) & 31];
        d2[i & 31] = s1;
        if (i & 256) {
            v = (uint16_t)((s2 * (int32_t)rec) >> 16);
            if (i == 256)
                first = v;
            for (k = 0; k < times; k++)
                PCM_PUT(at + k * 512u + (i & 255) * 2u, v);
        }
    }
    if (times == 1)                      /* (a long one loops inside itself) */
        PCM_PUT(at + 512u, first);
    fd_p = p;
    fd_when = now_abs;
    fd_new = 0;
}

#pragma GCC push_options
#pragma GCC optimize ("Os")

/* slot s: 256 samples q / 256 x 1789773 / 2^22 times a second */
static void fds_pitch(int s, uint32_t q)
{
    int o = 31;
    /* q x 256 x 1789773 / (2^22 x 256 x 44100) = q x 41558 / 2^32 */
    for (; q >= 65536u; o++)
        q >>= 1;
    for (; q < 32768u; o--)
        q <<= 1;
    q *= 41558u;
    if (!(q & 0x80000000u)) {
        q <<= 1;
        o--;
    }
    o -= 32;
    if (o >= -8)
        set_pitch(s, (uint16_t)(((uint32_t)(o > 7 ? 7 : o) & 15u) << 11 | ((q >> 21) & 0x3FFu)));
}

/* slot s plays the 256 samples at `at` (place k), from the start or going on */
static void fds_source(int s, uint32_t at, uint16_t k, int again)
{
    if (again || !kon[s])
        restart(s, at, 0, 255, 0);
    else if (s_sa[s] != k)
        slot_source(s, at, 0, 255, 0, 1);
    s_sa[s] = k;
}

static uint32_t fds_next(void)
{
    fd_at = (uint8_t)((fd_at + 1) % FDS_PLACES);
    return FDS_WAVES + fd_at * FDS_PLACE;
}

/* How far each half step of a round has moved the wave (c[0]-c[64]), from fd_rot
 * at the depth there is now; fd_msum, fd_peak. Returns the middle. */
static int32_t fds_shape(int32_t *c)
{
    int32_t lo = 0, hi = 0;
    uint32_t i, k;
    fd_d = fd_depth;
    fd_mp = 0;
    for (k = 0; k < 2; k++) {                /* (the mean, then the sums) */
        if (!k)
            fd_msum = 0;
        for (c[0] = 0, i = 0; i < 64; i++) {
            const uint32_t t = fds_bend(fd_e[(fd_rot + i + 1) & 63]);
            if (!k) {
                fd_msum += t;
                continue;
            }
            c[i + 1] = c[i] + (int32_t)t * 64 - (int32_t)fd_msum;
            if (c[i + 1] < lo)
                lo = c[i + 1];
            if (c[i + 1] > hi)
                hi = c[i + 1];
        }
    }
    fd_peak = (uint32_t)(hi - (lo + hi) / 2);
    return (lo + hi) / 2;
}

/* The fast modulator at pitch p: sets FDS_MOD and X0's MDL; returns the sum of
 * the 64 bends, or 0 if it cannot be done so. */
static uint32_t fds_fm(uint32_t p)
{
    const uint32_t m = fd_r[6] | (fd_r[7] & 15u) << 8;
    uint32_t i, k, w, mdl, tl, scale;
    int32_t c[65], mid = 0;
    int have = 0;
    if ((fd_r[7] & 0x80) || m < FDS_FM_MIN || !fd_depth || fd_ok == 2)
        return 0;
    if (!fd_ok || fd_e[fd_ph] != fd_ctr) {
        /* once round the table from here */
        int32_t ctr = fd_ctr;
        fd_ok = 2;
        for (i = 0; i < 64; i++) {
            k = (fd_ph + i) & 63;
            if (fd_tab[k >> 1] == 4)
                fd_ok = 0;                   /* (back to 0 there: closed from the next round on) */
            ctr = fds_count(ctr, fd_tab[k >> 1]);
            fd_e[(k + 1) & 63] = (int8_t)ctr;
        }
        if (ctr != fd_ctr)
            return 0;
        fd_ok = 1;
        fd_d = fd_rd = 0;
    }
    if (!fd_key)
        fd_rd = 0;
    if (fd_d != fd_depth) {
        mid = fds_shape(c);
        have = 1;
    }
    if (!fd_msum)
        return 0;
    if (fd_key && fd_fm && fd_rd && fd_mp == p && fd_mm == m)
        return fd_msum;
    w = p * (fd_peak >> 2) / (m * 256u);     /* how far it moves the wave, in samples */
    if (w < 2 || w > 768)
        return 0;
    /* Another depth has the same shape, but for its rounding, and only needs
     * another level: drawn again when it is a quarter off. */
    if (!fd_fm || fd_depth * 4u < fd_rd * 3u || fd_depth * 4u > fd_rd * 5u) {
        const uint32_t at = fds_next();
        if (!fd_fm) {
            fd_rot = fd_ph;                  /* the slot starts with this half step */
            have = 0;
        }
        if (!have)
            mid = fds_shape(c);
        fd_rd = fd_depth;
        scale = (32767u << 13) / fd_peak;
        for (i = 0; i < 64; i++) {
            int32_t v = (c[i] - mid) * (int32_t)scale;
            const int32_t d = (c[i + 1] - c[i]) * (int32_t)(scale >> 2);
            for (k = 0; k < 4; k++, v += d)
                PCM_PUT(at + (i * 4u + k) * 2u, (uint16_t)(v >> 13));
        }
        PCM_PUT(at + 512u, (uint16_t)((c[0] - mid) * (int32_t)scale >> 13));
        fds_source(FDS_MOD, at, fd_at, !fd_fm);
    }
    fd_key = 1;
    fd_mp = p;
    fd_mm = m;
    /* full level moves it 2^MDL samples; TL for the rest (0.375 dB a step) */
    for (mdl = 5; (1u << mdl) < w; mdl++)
        ;
    for (tl = 0, scale = 1u << (mdl + 16); scale > (w << 16) + (w << 11); tl++)
        scale -= scale / 24u;
    fds_pitch(FDS_MOD, m * 256u);
    set_tl(FDS_MOD, (uint16_t)tl);
    mdl = (mdl + fm_mdl_adj) << 12 | 0x05u << 6 | 0x25u;    /* (5 slots on; its last two samples) */
    if (fd_mdl != mdl) {
        fd_mdl = (uint16_t)mdl;
        emit((uint16_t)(X0 * 0x20 + 0x0E), fd_mdl);
    }
    return fd_msum;
}

static void fds_snd_update(void)
{
    static const uint8_t master[4] = { 0, 9, 16, 21 };   /* 1, 2/3, 2/4, 2/5 */
    const uint32_t p = fd_r[2] | (fd_r[3] & 15u) << 8;
    uint32_t q, off;
    fds_snd_run();
    if (!fd_n) {
        fd_sum = fds_bend(fd_ctr);
        fd_n = 1;
    }
    q = p * 4u * fd_sum / fd_n;          /* the bent pitch x 256 */
    fd_sum = fd_n = 0;
    if (!q || !fd_vol || (fd_r[3] & 0x80) || (fd_r[9] & 0x80)) {
        set_tl(X0, 0xFF);
        return;
    }
    {
        const uint32_t sum = fds_fm(p);
        const uint8_t was = fd_fm;
        fd_fm = sum != 0;
        if (sum)
            q = p * sum / 16u;
        if (was && !fd_fm) {
            fd_mdl = 0;
            fd_key = 0;
            emit(X0 * 0x20 + 0x0E, 0);
            set_tl(FDS_MOD, 0xFF);
        }
        if (was != fd_fm)
            fd_new = 1;                  /* (to a place of the other kind) */
    }
    fds_pitch(X0, q);
    /* filtered again when the pitch has moved a semitone (not too often: places) */
    off = p > fd_p ? p - fd_p : fd_p - p;
    if (fd_new || (off * 16u > fd_p && now_abs - fd_when > (fd_fm ? 120000u : 3000u))) {
        if (fd_fm) {
            fd_long ^= 1;
            fds_render(p, FDS_LONG + fd_long * 0x1000u, 8);
        } else {
            fds_render(p, fds_next(), 1);
            fd_x0 = fd_at;
        }
        s_sa[X0] = 0xFFFF;
    }
    if (retrig[X0] || s_sa[X0] == 0xFFFF) {
        const uint32_t at = fd_fm ? FDS_LONG + fd_long * 0x1000u + 3u * 512u : FDS_WAVES + fd_x0 * FDS_PLACE;
        if (retrig[X0])                  /* AR 28: a note comes up in 0.9 ms. At once it is a click;
                                          * the unit's low pass rounds it off */
            emit(X0 * 0x20 + 0x08, 0x001C);
        fds_source(X0, at, 0, retrig[X0]);
        retrig[X0] = 0;
    }
    set_tl(X0, (uint16_t)(fds_tl[fd_vol > 32 ? 32 : fd_vol] + master[fd_r[9] & 3]));
}
#pragma GCC pop_options
#endif
