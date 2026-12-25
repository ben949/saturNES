/*
 * snd_logic.c - NES sound to SCSP register writes (included by the SH-2
 * program, saturn/main.c, and by the host tests).
 *
 * Replays one NES frame's APU register writes through the emulator's own
 * APU control logic (src/apu.c: envelopes, sweeps, length and linear
 * counters, frame sequencer) every TICK output samples of the frame, and
 * turns its state into SCSP slot settings:
 *   slot 0, 1  pulse   - looped waveform per duty, pitch, volume
 *   slot 2     triangle
 *   slot 3     noise   - the NES noise generator's bit sequence
 *   slots 4-7  DMC     - sample decoded to PCM by the SH-2; each new sample
 *                        starts on the next slot (no key off to wait for),
 *                        so the decay tail of the one before can finish
 *   slots 13-24 VRC7     - six FM channels, see snd_fm.h
 * The result is a list of time-stamped register writes (snd_shared.h) that
 * the 68000 (driver.c) plays at the right moments.
 */
#include <stdint.h>
#include "src/apu.h"
#include "snd_shared.h"
#include "snd_tables.h"

#define LOGIC_TICK  32u                  /* output samples per update */
#define CPS_8       10362u               /* NES cycles per output sample x 256 */
/* The pulses' loop, a sample before the wave's second copy: the SCSP mixes a
 * loop's last sample with the one behind it in memory, and this way that is
 * still this wave (the next duty's was a tick every loop). */
#define PULSE_LSA   (SND_WAVE_N - 1)
#define PULSE_LEA   (2 * SND_WAVE_N - 2)

static uint16_t cur_t;                   /* time stamp of what is emitted now */
static uint16_t *out_p;
static uint32_t out_n, out_max;
static int out_lost;

/* (not inlined: some 60 calls, and the boot image is nearly full) */
#define SND_CALL __attribute__((noinline))
static SND_CALL void emit(uint16_t code, uint16_t val)
{
    if (out_n >= out_max) {
        out_lost = 1;
        return;
    }
    out_p[0] = cur_t;
    out_p[1] = code;
    out_p[2] = val;
    out_p += 3;
    out_n++;
}

/* X0-X2: expansion sound, by the codes the log brings: VRC6 pulse 1, 2 and
 * saw, or MMC5 pulse 1, 2 (no game has both chips) */
enum { P0, P1, TRI, NOISE, DMC, DMC2, DMC3, DMC4, X0, X1, X2, PCM0, PCM1, FM0, NCH = FM0 + 12 };
#define DMC_N 4                          /* slots a sample can rotate through */
#define DMC_END (DMC + DMC_N)


/* what the sound driver found out about the SCSP's FM depth at start-up */
#ifdef SND_HOST_TEST
static int snd_fmadj_test;
#define SND_FMADJ ((uint8_t)snd_fmadj_test)
#else
#define SND_FMADJ ((uint8_t)(*(volatile uint16_t *)(0x25A00000UL + SND_CTRL + SC_FMADJ) == 1))
#endif

static apu_t lg;
static uint16_t w0[NCH];                 /* slot word 0 without KYONB/KYONEX */
static uint16_t kon[NCH];                /* KYONB as last set */
static uint16_t s_pitch[NCH], s_tl[NCH], s_sa[NCH];
static uint16_t s_tl_tri;                /* the triangle's TL when it last ran */
static uint8_t retrig[NCH];
/* Pulse phase. The NES restarts a pulse's sequencer on a $4003/$4007
 * write; the slot is restarted up to a tick later, so it starts that much
 * further into the wave (start_k samples), which keeps the two pulses (often
 * playing together) in the right phase with each other. */
static uint32_t now_abs;                 /* NES cycles played, all frames */
static uint32_t ev_abs;                  /* time of the event being applied */
static uint32_t retrig_at[2];
static uint16_t start_k[2];
static uint8_t dmc_on, dmc_b[3];
static uint8_t pcm_s = PCM0, pcm_k;      /* raw PCM: slot playing, next chunk */
static uint8_t pcm_level = 64, pcm_on;
static int pcm_x, pcm_y;

/* NES cycles per DMC output bit, by rate (NTSC): the same list the master
 * uses to decode the samples (snd_shared.h) */
static const uint16_t dmc_cycles[16] = { SND_DMC_CYCLES };
static uint8_t dmc_looping;              /* bit for each slot playing a loop */
/* NCH must match the driver's slot count, or writes to the last slots are
 * dropped there */
typedef char _nch_check[(NCH == SND_NSLOT) ? 1 : -1];
typedef char _dmc_n_check[(DMC_END == X0) ? 1 : -1];
static uint16_t dmc_at, dmc_n;
static uint8_t dmc_s = DMC;              /* the DMC slot playing now */
static uint32_t dmc_end;                 /* now_abs when its sample is over */
static uint32_t dmc_data_end;            /* and when its last bits are out (the level's decay follows) */
/* stopping a slot: TL is raised in 8 steps (about 6 ms) before the key off,
 * because an instant cut of a level that is not zero yet is a click. One
 * countdown per DMC slot, so two can stop at the same time. */
static uint8_t touched;                  /* a register was written since the last update */
static uint8_t dmc_after = 0xFF;         /* the DAC level when the sample is over (0xFF: it is) */
static uint8_t tri_halt = 255;           /* TL of the stopped triangle, 0: it runs */
static uint8_t dmc_fade[DMC_N];          /* steps left */
static uint16_t dmc_fade_tl[DMC_N];


/* expansion sound (slots X0-X2) */
static uint8_t xkind;                    /* 0 none, 1 VRC6, 2 MMC5, 3 VRC7, 4 N163, 5 FDS (from the codes seen) */
static uint8_t v6r[11];                  /* VRC6 registers, by code - APU_EXP_VRC6 */
static apu_t lg5;                        /* MMC5 pulses: the 2A03 pulse logic */
static uint32_t x_retrig_at[2];
static uint16_t x_start_k[2];

static void slot_init(int s)
{
    kon[s] = 0;
    emit((uint16_t)((s) * 0x20 + 0x00), (uint16_t)(0));
    emit((uint16_t)((s) * 0x20 + 0x08), (uint16_t)(0x001F));              /* AR 31 */
    emit((uint16_t)((s) * 0x20 + 0x0A), (uint16_t)(0x3C1F));              /* KRS off, RR 31 */
    emit((uint16_t)((s) * 0x20 + 0x0C), (uint16_t)(0x00FF));              /* TL 255 (silent) */
    emit((uint16_t)((s) * 0x20 + 0x0E), (uint16_t)(0));
    emit((uint16_t)((s) * 0x20 + 0x10), (uint16_t)(0));
    emit((uint16_t)((s) * 0x20 + 0x12), (uint16_t)(0));
    emit((uint16_t)((s) * 0x20 + 0x14), (uint16_t)(0));
    emit((uint16_t)((s) * 0x20 + 0x16), (uint16_t)(0xE000));              /* direct out 0 dB, centre */
    s_tl[s] = 0xFF;
    s_pitch[s] = 0xFFFF;
    s_sa[s] = 0xFFFF;
}

/* source: start address, loop start, loop end (the last sample, played),
 * 8-bit?, loop? (0 = SCSP one-shot, 1 = forward loop) */
static SND_CALL void slot_source(int s, uint32_t sa, uint16_t lsa, uint16_t lea, int pcm8, int loop)
{
    lea++;                               /* the SCSP loops/stops before LEA */
    w0[s] = (uint16_t)((loop ? (1 << 5) : 0) | (pcm8 ? (1 << 4) : 0) | ((sa >> 16) & 0xF));
    emit((uint16_t)((s) * 0x20 + 0x00), (uint16_t)((uint16_t)(w0[s] | kon[s])));
    emit((uint16_t)((s) * 0x20 + 0x02), (uint16_t)((uint16_t)sa));
    emit((uint16_t)((s) * 0x20 + 0x04), (uint16_t)(lsa));
    emit((uint16_t)((s) * 0x20 + 0x06), (uint16_t)(lea));
}

/* KYONB on or off for slot s, then KYONEX (applies every slot's KYONB) */
static SND_CALL void keys(int s, int on)
{
    kon[s] = on ? 0x0800 : 0;
    emit((uint16_t)((s) * 0x20 + 0x00), (uint16_t)((uint16_t)(w0[s] | kon[s] | 0x1000)));
}

/* Start slot s again from its (new) start address. The SCSP acts on
 * KYONEX at its next sample, so a key off straight followed by a key on is
 * just a key on, and a slot that is playing plays on: the key off has to be
 * seen for a sample before the key on. */
static SND_CALL int restart(int s, uint32_t sa, uint16_t lsa, uint16_t lea, int pcm8)
{
    keys(s, 0);
    emit(SND_CMD_WAIT, (uint16_t)s);     /* the 68000 waits for the key off */
    slot_source(s, sa, lsa, lea, pcm8, 1);
    keys(s, 1);
    return 1;
}

/* Fade slot s out, then key it off. */
static void
dmc_fade_out(int s)
{
    const int i = s - DMC;
    if (dmc_fade[i])
        return;
    dmc_fade[i] = 8;
    dmc_fade_tl[i] = 0;
}

static SND_CALL void set_tl(int s, uint16_t tl)
{
    if (tl != s_tl[s]) {
        emit((uint16_t)((s) * 0x20 + 0x0C), (uint16_t)(tl));
        s_tl[s] = tl;
    }
}

static SND_CALL void set_pitch(int s, uint16_t p)
{
    if (p != s_pitch[s]) {
        emit((uint16_t)((s) * 0x20 + 0x10), (uint16_t)(p));
        s_pitch[s] = p;
    }
}

static void all_silent(void)
{
    int s;
    for (s = 0; s < NCH; s++) {
        set_tl(s, 0xFF);
        keys(s, 0);
    }
    dmc_on = 0;
}

static void sources_init(void)
{
    int s;
    for (s = 0; s < NCH; s++)
        slot_init(s);
    slot_source(P0, SND_PULSE, PULSE_LSA, PULSE_LEA, 0, 1);
    slot_source(P1, SND_PULSE, PULSE_LSA, PULSE_LEA, 0, 1);
    start_k[0] = start_k[1] = 0;
    slot_source(TRI, SND_TRI, 0, SND_WAVE_N - 1, 0, 1);
    slot_source(NOISE, SND_NOISE_L, 0, SND_NOISE_L_N - 1, 0, 1);
    s_sa[P0] = s_sa[P1] = 0;
    s_sa[TRI] = 0;
    s_sa[NOISE] = 0;
    for (s = X0; s <= X2; s++) {
        slot_source(s, SND_V6PULSE, 0, SND_WAVE_N - 1, 0, 1);
        s_sa[s] = 0xFFFF;                /* (set again at first use) */
    }
    tri_halt = 255;
    for (s = FM0; s < FM0 + 6; s++)      /* VRC7 modulators: only their carrier hears them */
        emit((uint16_t)(s * 0x20 + 0x16), 0);
    /* tonal channels run all the time; silence is TL 255 */
    keys(P0, 1);
    keys(P1, 1);
    keys(TRI, 1);
    keys(NOISE, 1);
    for (s = X0; s <= X2; s++)
        keys(s, 1);
}

#include "snd_fm.h"

#ifdef SND_HOST_TEST
extern void snd_ram_put16(uint32_t off, uint16_t v);
#define PCM_PUT(off, v) snd_ram_put16((off), (v))
#else
#define PCM_PUT(off, v) (*(volatile uint16_t *)(0x25A00000UL + (off)) = (uint16_t)(v))
#endif

#include "snd_n163.h"
#include "snd_fds.h"

static void apply(uint8_t reg, uint8_t val)
{
    if (reg == APU_EXP_N163) {
        int s;
        for (s = 0; s < 6 && xkind != 4; s++)   /* (muted for the VRC7) */
            emit((uint16_t)((FM0 + s) * 0x20 + 0x16), 0xE000);
        xkind = 4;
        n163_mode = val;
        return;
    }
    if (reg == APU_EXP_FDS) {
        xkind = 5;
        return;
    }
    if (reg >= 0x80 && xkind == 5) {
        fds_snd_write(reg & 0x7F, val);
        return;
    }
    if (reg >= 0x80 && xkind == 4) {
        n163_write(reg & 0x7F, val);
        return;
    }
    if (reg >= APU_EXP_VRC7) {
        xkind = 3;
        if (reg == APU_EXP_VRC7_RST)
            fm_reset();
        else if (reg < APU_EXP_VRC7 + 0x40)
            fm_write((uint8_t)(reg - APU_EXP_VRC7), val);
        return;
    }
    if (reg >= APU_EXP_VRC6 && reg < APU_EXP_VRC6 + 11) {
        const uint8_t i = (uint8_t)(reg - APU_EXP_VRC6);
        /* enable 0 -> 1 starts the pulse's duty step (or the saw) at 0 */
        if ((i == 2 || i == 6 || i == 10) && (val & 0x80) && !(v6r[i] & 0x80))
            retrig[X0 + i / 4] = 1;
        v6r[i] = val;
        xkind = 1;
        return;
    }
    if (reg >= APU_EXP_MMC5 && reg < APU_EXP_MMC5 + 11) {
        const uint8_t i = (uint8_t)(reg - APU_EXP_MMC5);
        xkind = 2;
        if (i < 8 && (i & 3) != 1) {     /* (no sweep units) */
            apu_write(&lg5, i, val);
            if ((i & 3) == 3) {          /* the sequencer starts over */
                /* (its length counters run at 240 Hz, twice the 2A03's: half the length) */
                lg5.pulse[i >> 2].length >>= 1;
                retrig[X0 + (i >> 2)] = 1;
                x_retrig_at[i >> 2] = ev_abs;
            }
        } else if (i == 10) {
            apu_write(&lg5, 0x15, (uint8_t)(val & 3));
        }
        return;                          /* (PCM, $5010/$5011: not played) */
    }
    if (reg >= SND_PSEUDO_DMC && reg < SND_PSEUDO_DMC + 4) {
        if (reg < SND_PSEUDO_DMC + 3) {
            dmc_b[reg - SND_PSEUDO_DMC] = val;
        } else {                         /* the master started a sample */
            dmc_at = (uint16_t)((dmc_b[0] << 8) | dmc_b[1]);
            dmc_n = (uint16_t)((dmc_b[2] << 8) | val);
            retrig[DMC] = 1;
        }
        return;
    }
    if (reg == SND_PSEUDO_LVL) {
        lg.dmc.output = val & 0x7F;
        return;
    }
    if (reg == SND_PSEUDO_LVL + 1) {
        dmc_after = val & 0x7F;
        return;
    }
    if (reg == 0x11)
        dmc_after = 0xFF;                /* (the game sets the level itself) */
    if (reg == 0x15 && !(val & 0x10)) {
        dmc_on = 0;                      /* (keyed off at the next update) */
        retrig[DMC] = 0;
    }
    if (reg == 0x03)
        retrig[P0] = 1, retrig_at[0] = ev_abs; /* the sequencer starts over */
    else if (reg == 0x07)
        retrig[P1] = 1, retrig_at[1] = ev_abs;
    apu_write(&lg, reg, val);
}

static uint8_t noise_index(uint16_t period)
{
    uint8_t i;
    for (i = 0; i < 16; i++)
        if (noise_period_tab[i] == period)
            return i;
    return 0;
}

static uint16_t tl_add(uint16_t tl, uint8_t more)
{
    return (uint16_t)(tl + more > 0xFF ? 0xFF : tl + more);
}

/* SCSP pitch, OCT (signed, bits 14-11) moved by d octaves */
static uint16_t oct_add(uint16_t p, int d)
{
    int o = (p >> 11) & 15;
    if (o & 8)
        o -= 16;
    o += d;
    if (o > 7)
        o = 7;
    if (o < -8)
        o = -8;
    return (uint16_t)(((o & 15) << 11) | (p & 0x3FF));
}

/* Pitch and wave set for a 12-bit period at 256 samples per 16 (p + 1)
 * cycles (the 2A03 pulse's tables, which go to 2047: a longer period is
 * an octave lower), with at most maxset as the set. */
static uint16_t v6_pitch(uint32_t p, uint16_t maxset, uint16_t *set)
{
    uint16_t pt, st;
    int d = 0;
    if (p >= 2048u) {
        p >>= 1;
        d = -1;
    }
    st = pulse_set[p];
    pt = pulse_pitch[p];
    if (st > maxset) {
        d += st - maxset;
        st = maxset;
    }
    *set = st;
    return d ? oct_add(pt, d) : pt;
}

/* the saw's pitch: 7 steps of 2 clocks, 14 (p + 1) cycles a period: 8/7
 * of the pulse's frequency for the same p */
static uint16_t saw_pitch(uint32_t p, uint16_t *set)
{
    const uint16_t pt = v6_pitch(p, SND_V6SAW_SETS - 1, set);
    int o = (pt >> 11) & 15;
    uint32_t m = ((1024u + (pt & 0x3FFu)) * 8u + 3u) / 7u;
    if (o & 8)
        o -= 16;
    if (m >= 2048u) {
        m >>= 1;
        o++;
    }
    if (o > 0 && *set < SND_V6SAW_SETS - 1) {
        o--;
        (*set)++;
    }
    if (o > 7)
        o = 7;
    return (uint16_t)(((o & 15) << 11) | ((m - 1024u) & 0x3FFu));
}

static void vrc6_update(void)
{
    const uint8_t fc = v6r[3];           /* $9003: halt, x16, x256 */
    const uint32_t sh = (fc & 4) ? 8u : (fc & 2) ? 4u : 0u;
    int c;
    for (c = 0; c < 2; c++) {
        const uint8_t *r = &v6r[c * 4];
        const int s = X0 + c;
        const uint32_t p = ((uint32_t)r[1] | ((uint32_t)(r[2] & 15) << 8)) >> sh;
        /* bit 7 of $9000 (constant output) is a level, not a tone: silent here */
        const int on = (r[2] & 0x80) && !(fc & 1) && !(r[0] & 0x80) && (r[0] & 15);
        uint16_t set, key;
        const uint16_t pt = v6_pitch(p, SND_V6P_SETS - 1, &set);
        key = (uint16_t)(set * 8u + ((r[0] >> 4) & 7));
        if (!on)
            set_tl(s, 0xFF);
        set_pitch(s, pt);
        if (retrig[s]) {
            restart(s, SND_V6PULSE + (uint32_t)key * (SND_WAVE_N * 2u), 0, SND_WAVE_N - 1, 0);
            s_sa[s] = key;
            retrig[s] = 0;
        } else if (s_sa[s] != key) {
            slot_source(s, SND_V6PULSE + (uint32_t)key * (SND_WAVE_N * 2u), 0, SND_WAVE_N - 1, 0, 1);
            s_sa[s] = key;
        }
        if (on)
            set_tl(s, vrc6_tl[r[0] & 15]);
    }
    {
        const uint8_t *r = &v6r[8];
        const uint8_t a = r[0] & 63;
        const uint32_t p = ((uint32_t)r[1] | ((uint32_t)(r[2] & 15) << 8)) >> sh;
        const int on = (r[2] & 0x80) && !(fc & 1) && a;
        uint16_t set;
        const uint16_t pt = saw_pitch(p, &set);
        if (!on)
            set_tl(X2, 0xFF);
        set_pitch(X2, pt);
        if (retrig[X2]) {
            restart(X2, SND_V6SAW + (uint32_t)set * (SND_WAVE_N * 2u), 0, SND_WAVE_N - 1, 0);
            s_sa[X2] = set;
            retrig[X2] = 0;
        } else if (s_sa[X2] != set) {
            slot_source(X2, SND_V6SAW + (uint32_t)set * (SND_WAVE_N * 2u), 0, SND_WAVE_N - 1, 0, 1);
            s_sa[X2] = set;
        }
        if (on)
            set_tl(X2, saw_tl[a]);
    }
}

/* MMC5 pulses: as the 2A03's (same waves and tables), without the sweep
 * and without the 2A03's mixer between the two */
static void mmc5_update(void)
{
    int c;
    for (c = 0; c < 2; c++) {
        const int s = X0 + c;
        const int on = lg5.pulse[c].length && lg5.pulse[c].enabled;
        const uint8_t v = lg5.pulse[c].env.constant ? lg5.pulse[c].env.param : lg5.pulse[c].env.decay;
        const uint16_t p = lg5.pulse[c].period & 0x7FF;
        const uint16_t set = pulse_set[p];
        const uint16_t key = (uint16_t)((set << 2) | lg5.pulse[c].duty);
        if (!on || !v)
            set_tl(s, 0xFF);
        set_pitch(s, pulse_pitch[p]);
        if (retrig[s]) {
            uint32_t late = now_abs - x_retrig_at[c];
            if (late > 0x7FFF)
                late = 0x7FFF;
            const uint16_t k = (uint16_t)(((late * (SND_WAVE_N >> set)) / (16u * (p + 1u))) & (SND_WAVE_N - 1));
            restart(s, SND_PULSE + ((uint32_t)key * SND_PULSE_N + k) * 2u,
                    (uint16_t)(PULSE_LSA - k), (uint16_t)(PULSE_LEA - k), 0);
            x_start_k[c] = k;
            s_sa[s] = key;
            retrig[s] = 0;
        } else if (s_sa[s] != key) {
            slot_source(s, SND_PULSE + ((uint32_t)key * SND_PULSE_N + x_start_k[c]) * 2u,
                        (uint16_t)(PULSE_LSA - x_start_k[c]), (uint16_t)(PULSE_LEA - x_start_k[c]), 0, 1);
            s_sa[s] = key;
        }
        if (on && v)
            set_tl(s, pulse_tl[(v & 15) * 16]);
    }
}

static void update(void)
{
    int c;
    /* each pulse's mean level (its volume for the part of the time that it is high): two
     * together are compressed by the NES's mixer (pulse_tl) */
    uint8_t pv[2];
    if (dmc_after != 0xFF && !retrig[DMC] && (!dmc_on || (int32_t)(dmc_data_end - now_abs) <= 0)) {
        lg.dmc.output = dmc_after;
        dmc_after = 0xFF;
    }
    /* the DMC's DAC level turns the triangle and noise down, and they do so to each other */
    const uint32_t dl = lg.dmc.output & 0x7Fu;
    const uint8_t nv = lg.noise.env.constant ? lg.noise.env.param : lg.noise.env.decay;

    for (c = 0; c < 2; c++) {
        static const uint8_t high[4] = { 1, 2, 4, 6 };   /* steps of 8 */
        const uint8_t v = lg.pulse[c].env.constant ? lg.pulse[c].env.param : lg.pulse[c].env.decay;
        pv[c] = (lg.pulse[c].length && !lg.pulse[c].muted) ? (uint8_t)((v * high[lg.pulse[c].duty & 3] + 4u) >> 3) : 0;
    }

    for (c = 0; c < 2; c++) {
        const int on = lg.pulse[c].length && !lg.pulse[c].muted;
        const uint8_t v = lg.pulse[c].env.constant ? lg.pulse[c].env.param : lg.pulse[c].env.decay;
        const uint16_t p = lg.pulse[c].period & 0x7FF;
        const uint16_t set = pulse_set[p];
        const uint16_t key = (uint16_t)((set << 2) | lg.pulse[c].duty);
        if (!on)
            set_tl(c, 0xFF);
        set_pitch(c, pulse_pitch[p]);
        if (retrig[c]) {
            uint32_t late = now_abs - retrig_at[c];
            if (late > 0x7FFF)
                late = 0x7FFF;
            const uint16_t k = (uint16_t)(((late * (SND_WAVE_N >> set)) / (16u * (p + 1u))) & (SND_WAVE_N - 1));
            if (restart(c, SND_PULSE + ((uint32_t)key * SND_PULSE_N + k) * 2u,
                        (uint16_t)(PULSE_LSA - k), (uint16_t)(PULSE_LEA - k), 0)) {
                start_k[c] = k;
                s_sa[c] = key;
            }
            retrig[c] = 0;
        } else if (s_sa[c] != key) {
            /* same loop, other waveform: the slot plays on */
            slot_source(c, SND_PULSE + ((uint32_t)key * SND_PULSE_N + start_k[c]) * 2u,
                        (uint16_t)(PULSE_LSA - start_k[c]), (uint16_t)(PULSE_LEA - start_k[c]), 0, 1);
            s_sa[c] = key;
        }
        if (on)
            set_tl(c, pulse_tl[(v & 15) * 16 + pv[c ^ 1]]);
    }

    {
        const int tri_on = lg.tri.length && lg.tri.lin_counter && lg.tri.period >= 2;
        const uint16_t p = lg.tri.period & 0x7FF;
        /* the pulse's pitch and wave set an octave down (there are 4 sets) */
        static const uint8_t sets[SND_PULSE_SETS] = { 0, 0, 1, 2, 3, 3 };
        const uint8_t ps = pulse_set[p];
        const uint16_t set = sets[ps];
        /* The NES's triangle is not cut when it is silenced: it stops where it is, and the output's
         * high pass lets that level go in a few ms. So here: the slowest pitch there is, and TL up
         * by 3 dB a tick. After that it starts in the middle of its wave, without a step. */
        if (!tri_on) {
            if (tri_halt != 255) {
                tri_halt = tri_halt < 88 ? (uint8_t)(tri_halt + 8) : 255;
                set_pitch(TRI, 0x4000);
                set_tl(TRI, tl_add(s_tl_tri, tri_halt));
            }
        } else if (tri_halt == 255) {
            restart(TRI, SND_TRI + (uint32_t)set * (SND_WAVE_N * 2u), 0, SND_WAVE_N - 1, 0);
            s_sa[TRI] = set;
        }
        if (tri_on && s_sa[TRI] != set) {
            slot_source(TRI, SND_TRI + (uint32_t)set * (SND_WAVE_N * 2u), 0, SND_WAVE_N - 1, 0, 1);
            s_sa[TRI] = set;
        }
        if (tri_on) {
            /* (noise of volume v is worth 0.92 v DMC levels) */
            const uint32_t with = dl + (lg.noise.length ? nv : 0u);
            tri_halt = 0;
            set_pitch(TRI, oct_add(pulse_pitch[p], ps - 1 - set));
            s_tl_tri = tl_add(tri_tl[with >> 2], tri_low_tl[p >> 6]);
            set_tl(TRI, s_tl_tri);
        }
    }

    {
        const uint8_t i = noise_index(lg.noise.period);
        const uint16_t key = (uint16_t)((lg.noise.mode ? 3 : 0) + noise_zoh[i]);
        if (s_sa[NOISE] != key) {
            static const uint32_t src[6] = {
                SND_NOISE_L, SND_NOISE_L8, SND_NOISE_L64,
                SND_NOISE_S, SND_NOISE_S8, SND_NOISE_S64,
            };
            static const uint16_t lea_tab[6] = {
                SND_NOISE_L_N - 1, SND_NOISE_L8_N - 1, SND_NOISE_L64_N - 1,
                SND_NOISE_S_N - 1, SND_NOISE_S8_N - 1, SND_NOISE_S64_N - 1,
            };
            if (restart(NOISE, src[key], 0, lea_tab[key], 0))
                s_sa[NOISE] = key;
        }
        set_pitch(NOISE, noise_pitch[i]);
        /* (21: the triangle's mean, in DMC levels) */
        set_tl(NOISE, lg.noise.length ? tl_add(noise_vol_tl[nv & 15], (uint8_t)(noise_tl[(dl + 21u) >> 2] +
                                                   noise_rate_tl[(lg.noise.mode ? 16 : 0) + i])) : 0xFF);
    }

    if (xkind == 1)
        vrc6_update();
    else if (xkind == 2)
        mmc5_update();
    else if (xkind == 3)
        fm_update();
    else if (xkind == 4)
        n163_update();
    else if (xkind == 5)
        fds_snd_update();

    if (retrig[DMC]) {
        const uint32_t addr = (uint32_t)dmc_at << 4;
        const uint16_t n = (uint16_t)(dmc_n & 0x7FFFu);
        const int pcm8 = (dmc_n & 0x8000u) ? 1 : 0;   /* bit 15 = 8-bit */
        retrig[DMC] = 0;
        if (n) {
            /* Start it on the next slot: the sample before keeps playing
             * its decay tail. Silencing that slot would cut a level that is
             * not zero yet, which is a click. A looping sample is different:
             * it never ends by itself, so it must be stopped now. The key on
             * after a key off in the same batch starts the slot again from
             * its new source, so no wait is needed here. */
            {
                int s;
                dmc_s = (uint8_t)(DMC + (((dmc_s - DMC) + 1) & (DMC_N - 1)));
                /* The game stopped the sample before its end ($4015) and starts the next at once: the
                 * NES has one DMC, so what was left of it is not heard. */
                s = DMC + (((dmc_s - DMC) - 1) & (DMC_N - 1));
                if (kon[s] && (int32_t)(dmc_data_end - now_abs) > 0)
                    dmc_fade_out(s);
                for (s = DMC; s < DMC_END; s++)
                    if (dmc_looping & (1u << (s - DMC))) {
                        if (kon[s])
                            dmc_fade_out(s);
                        dmc_looping &= (uint8_t)~(1u << (s - DMC));
                    }
            }
            dmc_fade[dmc_s - DMC] = 0;   /* started again now */
            if (kon[dmc_s])
                keys(dmc_s, 0);          /* (only right after a reset) */
            dmc_looping &= (uint8_t)~(1u << (dmc_s - DMC));
            /* The sample is exactly its own data: no lead-in, no pad. A
             * looping one wraps to its own first sample, as the NES's DMC
             * does, and the level carries on across the wrap. */
            slot_source(dmc_s, addr, 0,
                        (uint16_t)(n - 1 + (lg.dmc.loop ? 0u : SND_DMC_PAD)),
                        pcm8, lg.dmc.loop ? 1 : 0);
            if (lg.dmc.loop)
                dmc_looping |= (uint8_t)(1u << (dmc_s - DMC));
            set_pitch(dmc_s, dmc_pitch[lg.dmc.rate & 15]);
            set_tl(dmc_s, 0);
            keys(dmc_s, 1);
            dmc_on = 1;
            /* when it is over (NES time, at its starting rate, plus a
             * quarter for rate changes and playing speed) */
            dmc_data_end = now_abs + (uint32_t)(n > 24u ? n - 24u : 0u) * dmc_cycles[lg.dmc.rate & 15];
            dmc_end = now_abs + (uint32_t)(n + (lg.dmc.loop ? 0u : SND_DMC_PAD)) * dmc_cycles[lg.dmc.rate & 15] * 5u / 4u;
        }
    }
    if (dmc_on && !lg.dmc.loop && (int32_t)(now_abs - dmc_end) > 0)
        dmc_on = 0;
    set_pitch(dmc_s, dmc_pitch[lg.dmc.rate & 15]);
    if (dmc_on)
        set_tl(dmc_s, 0);
    /* A sample that must stop (the game cleared $4015, or the slot was keyed
     * off) fades out instead of being cut: its level is usually not zero. */
    if (!dmc_on && kon[dmc_s] && !dmc_fade[dmc_s - DMC])
        dmc_fade_out(dmc_s);
    for (c = DMC; c < DMC_END; c++) {
        const int i = c - DMC;
        if (!dmc_fade[i])
            continue;
        dmc_fade_tl[i] = (uint16_t)(dmc_fade_tl[i] + 32u);
        set_tl(c, dmc_fade_tl[i] > 0xFFu ? 0xFFu : dmc_fade_tl[i]);
        if (--dmc_fade[i] == 0) {
            keys(c, 0);
            dmc_looping &= (uint8_t)~(1u << i);
        }
    }
    /* diagnostics for the master's stats overlay: the current DMC slot, the
     * volume it was given, whether it is keyed on, and whether the logic
     * thinks a sample is playing */
}


/* ------------------------------------------------------------------------ */

static uint32_t pos8;                    /* x256: next update, cycles into the frame */
static int started;

/* A save state was loaded: carry on from its APU (every slot set again). */
void snd_logic_load(const apu_t *a)
{
    int s;
    lg = *a;
    lg.mem = 0;
    for (s = 0; s < NCH; s++) {
        s_tl[s] = 0xFFFF;
        s_pitch[s] = 0xFFFF;
        s_sa[s] = 0xFFFF;
        retrig[s] = 0;
    }
    for (s = 0; s < FM_CH * 2; s++)
        s_mdl[s] = 0xFFFF;
    fd_mdl = 0xFFFF;
    fd_key = 0;
    dmc_on = 0;
    dmc_after = 0xFF;
    touched = 1;
    dmc_looping = 0;
    for (s = DMC; s < DMC_END; s++)
        dmc_fade[s - DMC] = 0;
}

void snd_logic_reset(void)
{
    int s;
    apu_init(&lg);
    lg.mem = 0;
    apu_init(&lg5);
    lg5.mem = 0;
    xkind = 0;
    for (s = 0; s < 11; s++)
        v6r[s] = 0;
    fm_reset();
    n163_reset();
    fds_snd_reset();
    for (s = 0; s < FM_CH * 2; s++)
        s_mdl[s] = 0xFFFF;               /* (slot_init clears the registers) */
    fm_last = fm_am_t = fm_vib_t = 0;
    fm_vib = 0;
    fm_mdl_adj = SND_FMADJ;
    pos8 = 0;
    touched = 1;
    now_abs = 0;
    started = 0;
    dmc_on = 0;
    dmc_looping = 0;
    for (s = DMC; s < DMC_END; s++)
        dmc_fade[s - DMC] = 0;
    dmc_s = DMC;
    dmc_after = 0xFF;
    pcm_on = 0;
    pcm_level = 64;
}

/* Raw PCM: a frame with many $4011 writes becomes a chunk of 16-bit
 * samples SND_PCM_P cycles apart (the DAC level held between writes,
 * through the DMC's DAC curve and the NES output's 37 Hz high pass, carried
 * from frame to frame; 8-bit), the tail holding the last level; the chunk starts
 * at the frame's start on the other PCM slot. Returns 1 if it did. */
#define PCM_MIN_WRITES 24
static int pcm_frame(const apu_log_t *log)
{
    const uint32_t cyc = log->cycles;
    const int ahp = 4096 - ((SND_PCM_P * 136) >> 8);
    const uint32_t at = SND_PCM + (uint32_t)(pcm_k & (SND_PCM_CHUNKS - 1)) * SND_PCM_BYTES;
    uint32_t e, w = 0, j;
    int level, x, y, xs = 0, ys = 0;
    uint16_t pair = 0;

    for (e = 0; e < log->count; e++)
        if (log->e[e].reg == 0x11)
            w++;
    if (w < PCM_MIN_WRITES) {
        pcm_on = 0;
        for (e = log->count; e > 0; e--)
            if (log->e[e - 1].reg == 0x11) {
                pcm_level = (uint8_t)(log->e[e - 1].val & 0x7F);
                break;
            }
        return 0;
    }
    if (!pcm_on) {                       /* the stream starts: no step */
        pcm_x = snd_dac_tab[pcm_level];
        pcm_y = 0;
        pcm_on = 1;
    }
    level = pcm_level;
    x = pcm_x;
    y = pcm_y;
    for (j = 0, e = 0; j < SND_PCM_N; j++) {
        const uint32_t t = j * SND_PCM_P;
        int t2, xn;
        while (e < log->count && log->e[e].t <= t) {
            if (log->e[e].reg == 0x11)
                level = log->e[e].val & 0x7F;
            e++;
        }
        xn = snd_dac_tab[level];
        t2 = (y + xn - x) * ahp;
        y = (t2 >= 0) ? (t2 >> 12) : -((-t2) >> 12);
        if (y > 32767)
            y = 32767;
        if (y < -32767)
            y = -32767;
        x = xn;
        /* 8-bit, two to a word (sound RAM is slow to write: half the
         * writes; the DAC has 7 bits anyway) */
        if (j & 1)
            PCM_PUT(at + (j - 1), (uint16_t)(pair | (uint8_t)(int8_t)(y >> 8)));
        else
            pair = (uint16_t)((uint8_t)(int8_t)(y >> 8) << 8);
        if (t < cyc) {                   /* (the next chunk goes on from here) */
            xs = x;
            ys = y;
            pcm_level = (uint8_t)level;
        }
    }
    pcm_x = xs;
    pcm_y = ys;
    for (; e < log->count; e++)          /* (writes past the last sample) */
        if (log->e[e].reg == 0x11)
            pcm_level = (uint8_t)(log->e[e].val & 0x7F);
    pcm_k++;
    {
        /* the other slot, keyed on with the one playing keyed off (one
         * KYONEX: no gap) */
        const int s = (pcm_s == PCM0) ? PCM1 : PCM0;
        slot_source(s, at, 0, SND_PCM_N - 1, 1, 0);
        set_pitch(s, SND_PCM_PITCH);
        set_tl(s, 0);
        kon[pcm_s] = 0;
        emit((uint16_t)(pcm_s * 0x20), (uint16_t)w0[pcm_s]);
        keys(s, 1);
        pcm_s = (uint8_t)s;
    }
    return 1;
}

/* Can update() find anything to do? What it sends depends on the registers, on the frame
 * counter's clocks, and on what goes on by itself: fades, a sample's end, and the chips with
 * envelopes of their own. Most ticks have none of these. */
static uint32_t seen_fc, seen_fc5;
static int quiet(void)
{
    const uint32_t fc = lg.fc_next_at, fc5 = lg5.fc_next_at;
    const int same = !touched && fc == seen_fc && fc5 == seen_fc5;
    touched = 0;
    seen_fc = fc;
    seen_fc5 = fc5;
    if (!same || xkind >= 3 || (tri_halt != 0 && tri_halt != 255) ||
        (dmc_fade[0] | dmc_fade[1] | dmc_fade[2] | dmc_fade[3]))
        return 0;
    if (dmc_after != 0xFF && (!dmc_on || (int32_t)(dmc_data_end - now_abs) <= 0))
        return 0;
    return dmc_on ? lg.dmc.loop || (int32_t)(now_abs - dmc_end) <= 0 : !kon[dmc_s];
}

/* The APU's control logic, n cycles on. Between two clocks of the frame counter nothing in it
 * changes that is used here (the DMC's own timing is not: the master starts the samples). */
static inline void lg_run(uint32_t n)
{
    now_abs += n;
    if (lg.fc_cycle + n < lg.fc_next_at)
        lg.fc_cycle += n;
    else
        apu_run(&lg, n);
    if (xkind == 2)
        apu_run(&lg5, n);
}

/* Turn one frame's APU writes into SCSP register writes at out (3 words
 * each: time in NES cycles from the frame's start, register, value; at
 * most max). Returns how many. */
uint32_t snd_logic_frame(const apu_log_t *log, uint16_t *out, uint32_t max)
{
    const uint32_t cycles = log->cycles;
    uint32_t ev = 0;
    uint16_t t_apu = 0;

    out_p = out;
    out_n = 0;
    out_max = max;
    cur_t = 0;
    if (!started) {
        all_silent();
        sources_init();
        started = 1;
    }
    (void)pcm_frame(log);                /* (at t = 0) */
    for (;;) {
        const uint32_t pos = pos8 >> 8;
        const uint32_t until = pos < cycles ? pos : cycles;
        while (ev < log->count && log->e[ev].t <= until) {
            const uint16_t t = log->e[ev].t;
            if (t > t_apu) {
                lg_run((uint32_t)(t - t_apu));
                t_apu = t;
            }
            ev_abs = now_abs;
            apply(log->e[ev].reg, log->e[ev].val);
            touched = 1;
            ev++;
        }
        if (until > t_apu) {
            lg_run(until - t_apu);
            t_apu = (uint16_t)until;
        }
        if (pos >= cycles) {
            cur_t = (uint16_t)until;
            if (!quiet())
                update();
            break;
        }
        cur_t = (uint16_t)pos;
        if (!quiet())
            update();
        pos8 += LOGIC_TICK * CPS_8;
    }
    pos8 -= cycles << 8;
    if (out_lost) {
        /* some writes did not fit: write everything again next time */
        int s;
        for (s = 0; s < NCH; s++) {
            s_tl[s] = 0xFFFF;
            s_pitch[s] = 0xFFFF;
        }
        for (s = 0; s < FM_CH * 2; s++)
            s_mdl[s] = 0xFFFF;
        for (s = 0; s < FM_CH; s++)
            fm[s].dirty = 1;
        fd_mdl = 0xFFFF;
        fd_key = 0;
        s_sa[X0] = 0xFFFF;
        out_lost = 0;
        touched = 1;
    }
    return out_n;
}
