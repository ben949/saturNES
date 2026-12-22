/*
 * snd_fm.h - the VRC7's FM sound (Lagrange Point) on SCSP slots, included by
 * snd_logic.c.
 *
 * The chip is a small YM2413 (OPLL): six channels of two operators, a
 * modulator that bends the phase of a carrier. The SCSP does the same between
 * slots, so each channel is two slots playing a sine wave: the modulator
 * feeds itself (feedback) and the carrier through MDL, and is not heard.
 * What is left for the CPU is what changes slowly: envelopes, key scaling,
 * tremolo (all added up as TL: both chips count level in steps of 0.375 dB)
 * and pitch with vibrato.
 *
 * Written from the nesdev wiki (VRC7 audio: registers, the 15 fixed
 * instruments), Disch's VRC7 notes, the measurements of a real YM2413 at
 * smspower.org ("Reverse Engineering Notes": envelope rates and attack curve,
 * key-on damping, tremolo, vibrato) and Sega's SCSP User's Manual (MDL).
 */
#ifndef SND_FM_H
#define SND_FM_H

#define FM_CH       6
/* Slots: the six modulators, then the six carriers. The SCSP puts a slot's
 * output on its sound stack about three slots later (manual, 4.2): six apart,
 * a carrier always hears this sample and the one before. */
#define FM_M(c)     (FM0 + (c))
#define FM_C(c)     (FM0 + FM_CH + (c))
#define FM_LEVEL    13u                  /* carrier TL at volume 0: one channel at most 11.3 dB
                                          * above a full 2A03 pulse (measured on Famicoms) */
#define FM_SILENT   124u                 /* envelope levels from here on give no output */
#define FM_ONE      (1u << 24)           /* an envelope level */
#define FM_STEP     (1u << 22)           /* a step of the attack curve, in the same count */

/* the 15 fixed instruments (registers $00-$07 of each) */
static const uint8_t fm_rom[15][8] = {
    { 0x03, 0x21, 0x05, 0x06, 0xE8, 0x81, 0x42, 0x27 },
    { 0x13, 0x41, 0x14, 0x0D, 0xD8, 0xF6, 0x23, 0x12 },
    { 0x11, 0x11, 0x08, 0x08, 0xFA, 0xB2, 0x20, 0x12 },
    { 0x31, 0x61, 0x0C, 0x07, 0xA8, 0x64, 0x61, 0x27 },
    { 0x32, 0x21, 0x1E, 0x06, 0xE1, 0x76, 0x01, 0x28 },
    { 0x02, 0x01, 0x06, 0x00, 0xA3, 0xE2, 0xF4, 0xF4 },
    { 0x21, 0x61, 0x1D, 0x07, 0x82, 0x81, 0x11, 0x07 },
    { 0x23, 0x21, 0x22, 0x17, 0xA2, 0x72, 0x01, 0x17 },
    { 0x35, 0x11, 0x25, 0x00, 0x40, 0x73, 0x72, 0x01 },
    { 0xB5, 0x01, 0x0F, 0x0F, 0xA8, 0xA5, 0x51, 0x02 },
    { 0x17, 0xC1, 0x24, 0x07, 0xF8, 0xF8, 0x22, 0x12 },
    { 0x71, 0x23, 0x11, 0x06, 0x65, 0x74, 0x18, 0x16 },
    { 0x01, 0x02, 0xD3, 0x05, 0xC9, 0x95, 0x03, 0x02 },
    { 0x61, 0x63, 0x0C, 0x00, 0x94, 0xC0, 0x33, 0xF6 },
    { 0x21, 0x72, 0x0D, 0x00, 0xC1, 0xD5, 0x56, 0x06 },
};

/* envelope speed by rate (4 x the rate register + key scaling): levels per
 * chip sample x 65536 */
static const uint32_t fm_rate[64] = {
         0,      0,      0,      0,      8,     10,     12,     14,
        16,     20,     24,     28,     32,     40,     48,     56,
        64,     80,     96,    112,    128,    160,    192,    224,
       256,    320,    384,    448,    512,    640,    768,    896,
      1024,   1280,   1536,   1792,   2048,   2560,   3072,   3584,
      4096,   5120,   6144,   7168,   8192,  10240,  12288,  14336,
     16384,  20480,  24576,  28672,  32768,  40960,  49152,  57344,
     65536,  81920,  98304, 114688, 131072, 131072, 131072, 131072,
};

/* key scaling of the level, by the top 4 bits of the frequency, for octave 7
 * at 6 dB an octave */
static const uint8_t fm_ksl[16] = { 0, 48, 64, 74, 80, 86, 90, 94, 96, 100, 102, 104, 106, 108, 110, 112 };

static const uint8_t fm_mult[16] = {     /* frequency multiple x 2 */
    1, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 20, 24, 24, 30, 30
};

enum { FM_OFF, FM_DAMP, FM_ATTACK, FM_DECAY, FM_SUSTAIN, FM_RELEASE };

typedef struct {
    uint32_t env;                        /* level x 2^24, 0 loudest, 127 silent */
    uint32_t acc;                        /* attack: part of a step */
    uint32_t ar, dr, rr, dp;             /* speeds (fm_rate) */
    uint8_t  st;                         /* FM_* */
    uint8_t  base;                       /* level without envelope and tremolo */
    uint8_t  sl, am, hold;               /* sustain level, tremolo on, level held */
} fm_op_t;

static struct fm_chan {
    fm_op_t  op[2];                      /* modulator, carrier */
    uint32_t rel;                        /* the carrier's speed after the key */
    uint8_t  key, dirty, vib;            /* vib: operators with vibrato (bits) */
} fm[FM_CH];
static uint8_t  fm_r[0x40];              /* the chip's registers */
static uint32_t fm_last;                 /* now_abs of the last update */
static uint32_t fm_am_t, fm_vib_t;       /* chip samples x 256 */
static uint8_t  fm_am, fm_vib;           /* tremolo level 0-13, vibrato step 0-7 */
static uint16_t s_mdl[FM_CH * 2];
static uint8_t  fm_mdl_adj;              /* (see SC_FMADJ in snd_shared.h) */

static void fm_reset(void)
{
    int c;
    for (c = 0; c < 0x40; c++)
        fm_r[c] = 0;
    for (c = 0; c < FM_CH; c++) {
        fm[c].op[0].st = fm[c].op[1].st = FM_OFF;
        fm[c].op[0].env = fm[c].op[1].env = 127u * FM_ONE;
        fm[c].key = 0;
        fm[c].dirty = 1;
    }
}

static void fm_write(uint8_t r, uint8_t v)
{
    const uint8_t was = fm_r[r];
    int c;
    if (r >= 0x20 && r < 0x20 + FM_CH) {
        struct fm_chan *f = &fm[r - 0x20];
        if (v & ~was & 0x10) {           /* key on: what still sounds is damped first */
            f->op[0].st = f->op[1].st = FM_DAMP;
            f->key = 1;
        } else if (was & ~v & 0x10) {    /* key off: the carrier; the modulator plays on */
            f->key = 0;
            if (f->op[1].st != FM_OFF)
                f->op[1].st = FM_RELEASE;
        }
    }
    if (v == was)
        return;
    fm_r[r] = v;
    if (r < 8) {                         /* the instrument the game can set */
        for (c = 0; c < FM_CH; c++)
            if (!(fm_r[0x30 + c] >> 4))
                fm[c].dirty = 1;
    } else if (r >= 0x10 && (r & 15) < FM_CH) {
        fm[r & 15].dirty = 1;
    }
}

/* SCSP pitch for v x 2^e table samples an output sample */
static uint16_t fm_scsp_pitch(uint32_t v, int e)
{
    while (v < 1024u) {
        v <<= 1;
        e--;
    }
    while (v >= 2048u) {
        v = (v + 1u) >> 1;
        e++;
    }
    e += 10;
    if (e > 7)
        e = 7;
    if (e < -8)
        e = -8;
    return (uint16_t)(((e & 15) << 11) | (v & 0x3FFu));
}

/* The frequency in 1/4 table samples x 2^26 (multiple 1/2, octave 0) */
static uint32_t fm_freq(uint32_t fnum, int vib)
{
    static const int8_t wave[8] = { 0, 1, 2, 1, 0, -1, -2, -1 };
    int f2 = (int)(fnum * 2u);
    if (vib) {
        const int r = (int)(fnum >> 6), w = wave[fm_vib];
        f2 += (w == 2) ? r : (w == 1) ? r >> 1 : (w == -2) ? -r : (w == -1) ? -(r >> 1) : 0;
    }
    return (uint32_t)f2 * 36940u;        /* 49716 / 44100 x 1024 / 2^19 / 4 x 2^26 */
}

static void fm_pitch(int c)
{
    const uint8_t *p = (fm_r[0x30 + c] >> 4) ? fm_rom[(fm_r[0x30 + c] >> 4) - 1] : fm_r;
    const uint8_t hi = fm_r[0x20 + c];
    const uint32_t fnum = fm_r[0x10 + c] | (uint32_t)(hi & 1) << 8;
    const int blk = (hi >> 1) & 7;
    uint32_t odd[2], x;
    int e[2], i;
    if (!fnum)
        return;
    for (i = 0; i < 2; i++) {
        odd[i] = fm_mult[p[i] & 15];
        e[i] = blk - 26;
        while (!(odd[i] & 1)) {
            odd[i] >>= 1;
            e[i]++;
        }
    }
    x = fm_freq(fnum, p[1] & 0x40);
    if (((p[0] ^ p[1]) & 0x40) == 0 && odd[0] <= 3 && odd[1] <= 3) {
        /* The two must keep step exactly, or the tone changes slowly by
         * itself: take a common frequency with so few bits that both
         * multiples of it are SCSP pitches. (For the odd multiples from 5 on
         * that would put notes out of tune by up to 6 cents: those are
         * rounded one by one.) */
        const uint32_t most = odd[0] > odd[1] ? odd[0] : odd[1];
        int s = 0;
        while (x * most >= 8192u) {
            x = (x + 2u) >> 2;
            s += 2;
        }
        while (x * most >= 2048u) {
            x = (x + 1u) >> 1;
            s++;
        }
        for (i = 0; i < 2; i++)
            set_pitch(FM0 + c + i * FM_CH, fm_scsp_pitch(x * odd[i], e[i] + s));
    } else {
        set_pitch(FM_C(c), fm_scsp_pitch(x * odd[1], e[1]));
        x = fm_freq(fnum, p[0] & 0x40);
        set_pitch(FM_M(c), fm_scsp_pitch(x * odd[0], e[0]));
    }
}

static void fm_mdl(int i, uint16_t v)
{
    if (s_mdl[i] != v) {
        emit((uint16_t)((FM0 + i) * 0x20 + 0x0E), v);
        s_mdl[i] = v;
    }
}

/* The channel's registers changed: work everything out again that does not
 * move by itself */
static void fm_setup(int c)
{
    struct fm_chan *f = &fm[c];
    const uint8_t iv = fm_r[0x30 + c], hi = fm_r[0x20 + c];
    const uint8_t *p = (iv >> 4) ? fm_rom[(iv >> 4) - 1] : fm_r;
    const uint32_t blk = (hi >> 1) & 7u, f8 = hi & 1u;
    const uint32_t top = (fm_r[0x10 + c] >> 5) | f8 << 3;
    const int k = (int)fm_ksl[top] - 16 * (7 - (int)blk);
    uint32_t i;
    for (i = 0; i < 2; i++) {
        fm_op_t *o = &f->op[i];
        const uint8_t a = p[i], ad = p[4 + i], sr = p[6 + i], kl = p[2 + i] >> 6;
        const uint32_t rks = (a & 0x10) ? blk * 2u + f8 : blk >> 1;
        uint32_t l = i ? (iv & 15u) * 8u + FM_LEVEL : (p[2] & 63u) * 2u;
        if (k > 0 && kl)
            l += (uint32_t)k >> (3u - kl);
        o->base = (uint8_t)l;
#define FM_RATE(r) ((r) ? fm_rate[(r) * 4u + rks > 63u ? 63u : (r) * 4u + rks] : 0u)
        o->ar = FM_RATE(ad >> 4);
        o->dr = FM_RATE(ad & 15u);
        o->rr = FM_RATE(sr & 15u);
        o->dp = FM_RATE(12u);
        o->sl = (uint8_t)((sr >> 4) * 8u);
        o->am = a >> 7;
        o->hold = (a >> 5) & 1;
        if (i)
            f->rel = (hi & 0x20) ? FM_RATE(5u) : o->hold ? o->rr : FM_RATE(7u);
#undef FM_RATE
    }
    f->vib = (uint8_t)((p[0] | p[1]) & 0x40);
    fm_pitch(c);
    /* feedback 1-7 is pi/16 to 4 pi: MDL 5 to 11, from the slot's own last two
     * samples; the carrier hears the modulator at 8 pi */
    fm_mdl(c, (p[3] & 7) ? (uint16_t)(((4u + (p[3] & 7u) + fm_mdl_adj) << 12) | 0x20u) : 0);
    fm_mdl(FM_CH + c, (uint16_t)(((12u + fm_mdl_adj) << 12) | 0x3Au << 6 | 0x1Au));
    for (i = 0; i < 2; i++) {
        const int s = FM0 + c + (int)i * FM_CH;
        const uint16_t w = (p[3] >> (3u + i)) & 1u;       /* half sine? */
        if (s_sa[s] != w) {
            slot_source(s, w ? SND_FM_HALF : SND_FM_SINE, 0, SND_FM_N - 1, 0, 1);
            s_sa[s] = w;
        }
    }
    f->dirty = 0;
}

/* A note starts: both waves from their beginning, at the same sample */
static void fm_start(int c)
{
    const int m = FM_M(c), k = FM_C(c);
    kon[m] = 0;
    emit((uint16_t)(m * 0x20), w0[m]);
    keys(k, 0);
    emit(SND_CMD_WAIT, (uint16_t)m);
    emit(SND_CMD_WAIT, (uint16_t)k);
    kon[m] = 0x0800;
    emit((uint16_t)(m * 0x20), (uint16_t)(w0[m] | 0x0800));
    keys(k, 1);
}

/* An envelope, n chip samples x 256 later */
static void fm_env(fm_op_t *o, uint32_t n, uint32_t rel)
{
    uint32_t e = o->env;
    switch (o->st) {
    case FM_ATTACK:
        if (o->ar >= (4u << 12)) {       /* (rate 48 on: over within a millisecond) */
            e = 0;
        } else {
            uint32_t l = e >> 24;
            o->acc += n * o->ar;
            while (o->acc >= FM_STEP && l) {
                o->acc -= FM_STEP;
                l -= (l >> 4) + 1u;
            }
            e = l << 24;
        }
        if (!e)
            o->st = FM_DECAY;
        break;
    case FM_DECAY:
        e += n * o->dr;
        if (e >= (uint32_t)o->sl << 24) {
            if (e > (uint32_t)(o->sl + 1u) << 24)
                e = (uint32_t)o->sl << 24;
            o->st = FM_SUSTAIN;
        }
        break;
    case FM_SUSTAIN:
        if (!o->hold)
            e += n * o->rr;
        break;
    case FM_RELEASE:
        e += n * rel;
        break;
    case FM_DAMP:
        e += n * o->dp;
        break;
    default:
        break;
    }
    if (e >= 127u * FM_ONE) {
        e = 127u * FM_ONE;
        if (o->st == FM_RELEASE || (o->st == FM_SUSTAIN && !o->hold))
            o->st = FM_OFF;
    }
    o->env = e;
}

static void fm_update(void)
{
    const uint32_t n = ((now_abs - fm_last) * 1820u) >> 8;   /* 49716 / 1789773 */
    int c, i, vib_step = 0;
    fm_last = now_abs;
    /* tremolo: a step every 64 samples, 210 of them up and down (3.7 Hz,
     * 4.8 dB); vibrato: 8 steps of 1024 samples (6.1 Hz, 14 cents) */
    fm_am_t += n;
    while (fm_am_t >= 210u * 64u * 256u)
        fm_am_t -= 210u * 64u * 256u;
    {
        const uint32_t k = (fm_am_t >> 8) >> 6;
        fm_am = (uint8_t)((k < 105u ? k : 210u - k) >> 3);
    }
    fm_vib_t += n;
    if (fm_vib_t >= 1024u * 256u) {
        fm_vib_t -= 1024u * 256u;
        fm_vib = (fm_vib + 1) & 7;
        vib_step = 1;
    }
    for (c = 0; c < FM_CH; c++) {
        struct fm_chan *f = &fm[c];
        if (f->op[1].st == FM_OFF) {     /* (nothing to hear) */
            set_tl(FM_C(c), 0xFF);
            f->op[0].st = FM_OFF;
            continue;
        }
        if (f->dirty)
            fm_setup(c);
        else if (vib_step && f->vib)
            fm_pitch(c);
        fm_env(&f->op[0], n, 0);
        fm_env(&f->op[1], n, f->rel);
        if (f->op[1].st == FM_DAMP && f->op[1].env >= FM_SILENT * FM_ONE) {
            set_tl(FM_C(c), 0xFF);
            fm_start(c);
            f->op[1].st = FM_ATTACK;
            f->op[1].acc = 0;
            if (f->op[1].ar >= (4u << 12))
                fm_env(&f->op[1], 0, 0);
        }
        if (f->op[0].st == FM_DAMP && f->op[0].env >= FM_SILENT * FM_ONE) {
            f->op[0].st = FM_ATTACK;
            f->op[0].acc = 0;
            if (f->op[0].ar >= (4u << 12))
                fm_env(&f->op[0], 0, 0);
        }
        for (i = 0; i < 2; i++) {
            const fm_op_t *o = &f->op[i];
            const uint32_t l = o->env >> 24, t = l + o->base + (o->am ? fm_am : 0u);
            set_tl(FM0 + c + i * FM_CH, l >= FM_SILENT || t >= 128u + (i ? FM_LEVEL : 0u) ? 0xFF : (uint16_t)t);
        }
    }
}

#endif
