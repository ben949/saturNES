/*
 * apu.c - NES 2A03 APU.
 *
 * Timers are kept in CPU cycles. Synthesis integrates each channel's output
 * level over every output sample (a box filter), which removes most of the
 * aliasing that point sampling would give, then mixes with the usual linear
 * approximation of the NES mixer and removes DC.
 *
 * Output rate: APU_SAMPLE_RATE samples per second of the *displayed* frame
 * rate. One NES frame is played in one Saturn frame (59.94 Hz), so each NES
 * frame yields 22050 / 59.94 = 367.87 samples.
 */
#include "apu.h"

#include <stddef.h>

static const uint8_t length_table[32] = {
    10, 254, 20, 2, 40, 4, 80, 6, 160, 8, 60, 10, 14, 12, 26, 14,
    12, 16, 24, 18, 48, 20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30
};
static const uint8_t duty_seq[4][8] = {
    { 0, 1, 0, 0, 0, 0, 0, 0 },
    { 0, 1, 1, 0, 0, 0, 0, 0 },
    { 0, 1, 1, 1, 1, 0, 0, 0 },
    { 1, 0, 0, 1, 1, 1, 1, 1 },
};
static const uint16_t noise_period[16] = {
    4, 8, 16, 32, 64, 96, 128, 160, 202, 254, 380, 508, 762, 1016, 2034, 4068
};
static const uint16_t dmc_period[16] = {
    428, 380, 340, 320, 286, 254, 226, 214, 190, 160, 142, 128, 106, 84, 72, 54
};
static const uint16_t dmc_recip[16] = {
    153, 172, 192, 204, 229, 258, 289, 306, 344, 409, 461, 512, 618, 780, 910, 1213
};
static const uint8_t tri_table[32] = {
    15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0,
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
};

/* Mixer weights (linear approximation) scaled for a 16-bit result. */
#define W_PULSE 482
#define W_TRI   544
#define W_NOISE 316
#define W_DMC   214

/* Cycles per output sample, 16.16: (89342 / 3) cycles per frame,
 * 22050 / 59.94 samples per frame. */
#define CYCLES_PER_SAMPLE_FX 5305453u

static void fc_schedule(apu_t *a);

void apu_init(apu_t *a)
{
    size_t i;
    uint8_t *raw = (uint8_t *)a;
    for (i = 0; i < sizeof *a; i++)
        raw[i] = 0;
    a->noise.shift = 1;
    a->noise.period = noise_period[0];
    a->dmc.timer = dmc_period[0];
    a->dmc.bits = 8;
    a->dmc.silence = 1;
    a->pulse[0].timer = a->pulse[1].timer = 2;
    a->pulse[0].muted = a->pulse[1].muted = 1;
    a->tri.timer = 1;
    a->noise.timer = noise_period[0];
    a->fc_cycle = 1;
    fc_schedule(a);
}

/* ------------------------------------------------------------------------ */
/* Frame sequencer units                                                    */

static void env_clock(apu_env_t *e)
{
    if (e->start) {
        e->start = 0;
        e->decay = 15;
        e->divider = e->param;
    } else if (e->divider == 0) {
        e->divider = e->param;
        if (e->decay)
            e->decay--;
        else if (e->loop)
            e->decay = 15;
    } else {
        e->divider--;
    }
}

static int sweep_target(const apu_t *a, int ch)
{
    int p = a->pulse[ch].period;
    int change = p >> a->pulse[ch].sweep_shift;
    if (a->pulse[ch].sweep_neg)
        return p - change - (ch == 0 ? 1 : 0);
    return p + change;
}

static void update_mute(apu_t *a, int ch)
{
    a->pulse[ch].muted = (uint8_t)(a->pulse[ch].period < 8 || sweep_target(a, ch) > 0x7FF);
}

static void quarter_frame(apu_t *a)
{
    env_clock(&a->pulse[0].env);
    env_clock(&a->pulse[1].env);
    env_clock(&a->noise.env);
    if (a->tri.lin_flag)
        a->tri.lin_counter = a->tri.lin_reload;
    else if (a->tri.lin_counter)
        a->tri.lin_counter--;
    if (!a->tri.control)
        a->tri.lin_flag = 0;
}

static void half_frame(apu_t *a)
{
    int ch;
    for (ch = 0; ch < 2; ch++) {
        if (!a->pulse[ch].halt && a->pulse[ch].length)
            a->pulse[ch].length--;
        if (a->pulse[ch].sweep_div == 0 && a->pulse[ch].sweep_en &&
            a->pulse[ch].sweep_shift && !a->pulse[ch].muted) {
            a->pulse[ch].period = (uint16_t)sweep_target(a, ch);
            update_mute(a, ch);
        }
        if (a->pulse[ch].sweep_div == 0 || a->pulse[ch].sweep_reload) {
            a->pulse[ch].sweep_div = a->pulse[ch].sweep_period;
            a->pulse[ch].sweep_reload = 0;
        } else {
            a->pulse[ch].sweep_div--;
        }
    }
    if (!a->tri.control && a->tri.length)
        a->tri.length--;
    if (!a->noise.halt && a->noise.length)
        a->noise.length--;
}

/* Recompute the next sequencer event after fc_cycle changes. fc_cycle is the hardware's count plus 1:
 * the last step comes a cycle before the count is 0 again (a sequence is 29830 or 37282 cycles). */
static void fc_schedule(apu_t *a)
{
    static const uint32_t ev4[4] = { 7458, 14914, 22372, 29830 };
    static const uint32_t ev5[5] = { 7458, 14914, 22372, 29830, 37282 };
    const uint32_t *ev = a->fc_mode5 ? ev5 : ev4;
    int n = a->fc_mode5 ? 5 : 4, i;
    for (i = 0; i < n; i++)
        if (a->fc_cycle < ev[i]) {
            a->fc_next_at = ev[i];
            return;
        }
    a->fc_next_at = a->fc_cycle + 1;
}

static inline uint32_t fc_next(const apu_t *a) { return a->fc_next_at - a->fc_cycle; }

static void fc_event(apu_t *a)
{
    if (a->fc_cycle != a->fc_next_at)
        return;
    switch (a->fc_cycle) {
    case 7458:
    case 22372:
        quarter_frame(a);
        break;
    case 14914:
        quarter_frame(a);
        half_frame(a);
        break;
    case 29830:
        if (!a->fc_mode5) {
            quarter_frame(a);
            half_frame(a);
            if (!a->fc_inhibit)
                a->irq_frame = 1;
            a->fc_cycle = 0;
        }
        break;
    case 37282:
        quarter_frame(a);
        half_frame(a);
        a->fc_cycle = 0;
        break;
    default:
        break;
    }
    fc_schedule(a);
}

/* ------------------------------------------------------------------------ */
/* Registers                                                                */

void apu_write(apu_t *a, uint8_t reg, uint8_t v)
{
    int ch = (reg >> 2) & 1;
    switch (reg) {
    case 0x00: case 0x04:
        a->pulse[ch].duty = v >> 6;
        a->pulse[ch].halt = a->pulse[ch].env.loop = (v >> 5) & 1;
        a->pulse[ch].env.constant = (v >> 4) & 1;
        a->pulse[ch].env.param = v & 15;
        break;
    case 0x01: case 0x05:
        a->pulse[ch].sweep_en = v >> 7;
        a->pulse[ch].sweep_period = (v >> 4) & 7;
        a->pulse[ch].sweep_neg = (v >> 3) & 1;
        a->pulse[ch].sweep_shift = v & 7;
        a->pulse[ch].sweep_reload = 1;
        update_mute(a, ch);
        break;
    case 0x02: case 0x06:
        a->pulse[ch].period = (uint16_t)((a->pulse[ch].period & 0x700) | v);
        update_mute(a, ch);
        break;
    case 0x03: case 0x07:
        a->pulse[ch].period = (uint16_t)((a->pulse[ch].period & 0xFF) | ((v & 7) << 8));
        update_mute(a, ch);
        if (a->pulse[ch].enabled)
            a->pulse[ch].length = length_table[v >> 3];
        a->pulse[ch].seq = 0;
        a->pulse[ch].env.start = 1;
        break;
    case 0x08:
        a->tri.control = v >> 7;
        a->tri.lin_reload = v & 0x7F;
        break;
    case 0x0A:
        a->tri.period = (uint16_t)((a->tri.period & 0x700) | v);
        break;
    case 0x0B:
        a->tri.period = (uint16_t)((a->tri.period & 0xFF) | ((v & 7) << 8));
        if (a->tri.enabled)
            a->tri.length = length_table[v >> 3];
        a->tri.lin_flag = 1;
        break;
    case 0x0C:
        a->noise.halt = a->noise.env.loop = (v >> 5) & 1;
        a->noise.env.constant = (v >> 4) & 1;
        a->noise.env.param = v & 15;
        break;
    case 0x0E:
        a->noise.mode = v >> 7;
        a->noise.period = noise_period[v & 15];
        break;
    case 0x0F:
        if (a->noise.enabled)
            a->noise.length = length_table[v >> 3];
        a->noise.env.start = 1;
        break;
    case 0x10:
        a->dmc.irq_en = v >> 7;
        a->dmc.loop = (v >> 6) & 1;
        a->dmc.rate = v & 15;
        if (!a->dmc.irq_en)
            a->irq_dmc = 0;
        break;
    case 0x11:
        a->dmc.output = v & 0x7F;
        break;
    case 0x12:
        a->dmc.addr = (uint16_t)(0xC000 + v * 64);
        break;
    case 0x13:
        a->dmc.length = (uint16_t)(v * 16 + 1);
        break;
    case 0x15:
        a->pulse[0].enabled = v & 1;
        a->pulse[1].enabled = (v >> 1) & 1;
        a->tri.enabled = (v >> 2) & 1;
        a->noise.enabled = (v >> 3) & 1;
        if (!a->pulse[0].enabled) a->pulse[0].length = 0;
        if (!a->pulse[1].enabled) a->pulse[1].length = 0;
        if (!a->tri.enabled) a->tri.length = 0;
        if (!a->noise.enabled) a->noise.length = 0;
        if (v & 0x10) {
            if (a->dmc.remaining == 0) {
                a->dmc.cur_addr = a->dmc.addr;
                a->dmc.remaining = a->dmc.length;
            }
        } else {
            a->dmc.remaining = 0;
        }
        a->irq_dmc = 0;
        break;
    case 0x17:
        a->fc_mode5 = v >> 7;
        a->fc_inhibit = (v >> 6) & 1;
        if (a->fc_inhibit)
            a->irq_frame = 0;
        a->fc_cycle = 1;
        fc_schedule(a);
        if (a->fc_mode5) {
            quarter_frame(a);
            half_frame(a);
        }
        break;
    default:
        break;
    }
}

uint8_t apu_read_status(apu_t *a)
{
    uint8_t r = 0;
    if (a->pulse[0].length) r |= 0x01;
    if (a->pulse[1].length) r |= 0x02;
    if (a->tri.length)      r |= 0x04;
    if (a->noise.length)    r |= 0x08;
    if (a->dmc.remaining)   r |= 0x10;
    if (a->irq_frame)       r |= 0x40;
    if (a->irq_dmc)         r |= 0x80;
    a->irq_frame = 0;
    return r;
}

int apu_irq(const apu_t *a) { return a->irq_frame || a->irq_dmc; }

uint32_t apu_cycles_to_irq(const apu_t *a)
{
    if (a->dmc.irq_en && a->dmc.remaining)
        return 0;
    if (a->fc_mode5 || a->fc_inhibit || a->irq_frame)
        return 0xFFFFFFFFu;
    return 29830u - a->fc_cycle;
}

int apu_irq_possible(const apu_t *a)
{
    return (!a->fc_mode5 && !a->fc_inhibit) || (a->dmc.irq_en && a->dmc.remaining);
}

/* ------------------------------------------------------------------------ */
/* DMC                                                                      */

static void dmc_fill(apu_t *a)
{
    if (a->dmc.buffer_full || a->dmc.remaining == 0)
        return;
    if (a->mem) {
        const uint8_t *page = a->mem[a->dmc.cur_addr >> 8];
        a->dmc.buffer = page ? page[a->dmc.cur_addr & 0xFF] : 0;
    }
    a->dmc.buffer_full = 1;
    a->dmc.cur_addr = (uint16_t)(a->dmc.cur_addr == 0xFFFF ? 0x8000 : a->dmc.cur_addr + 1);
    if (--a->dmc.remaining == 0) {
        if (a->dmc.loop) {
            a->dmc.cur_addr = a->dmc.addr;
            a->dmc.remaining = a->dmc.length;
        } else if (a->dmc.irq_en) {
            a->irq_dmc = 1;
        }
    }
}

static void dmc_clock(apu_t *a)
{
    if (!a->dmc.silence) {
        if (a->dmc.shift & 1) {
            if (a->dmc.output <= 125)
                a->dmc.output += 2;
        } else if (a->dmc.output >= 2) {
            a->dmc.output -= 2;
        }
    }
    a->dmc.shift >>= 1;
    if (--a->dmc.bits == 0) {
        a->dmc.bits = 8;
        if (a->dmc.buffer_full) {
            a->dmc.shift = a->dmc.buffer;
            a->dmc.buffer_full = 0;
            a->dmc.silence = 0;
        } else {
            a->dmc.silence = 1;
        }
    }
    dmc_fill(a);
}

/* ------------------------------------------------------------------------ */
/* Channel integration: advance by n cycles, return sum(level x cycles).    */

static inline uint32_t pulse_level(const apu_t *a, int ch)
{
    if (!a->pulse[ch].length || a->pulse[ch].muted)
        return 0;
    if (!duty_seq[a->pulse[ch].duty][a->pulse[ch].seq])
        return 0;
    return a->pulse[ch].env.constant ? a->pulse[ch].env.param : a->pulse[ch].env.decay;
}

static inline __attribute__((always_inline)) uint32_t pulse_run(apu_t *a, int ch, uint32_t n)
{
    uint32_t sum = 0, level;
    if (!a->pulse[ch].length || a->pulse[ch].muted)
        return 0;                        /* silent: phase does not matter */
    level = pulse_level(a, ch);
    while (n >= a->pulse[ch].timer) {
        sum += level * a->pulse[ch].timer;
        n -= a->pulse[ch].timer;
        a->pulse[ch].timer = (uint32_t)(a->pulse[ch].period + 1) * 2;
        a->pulse[ch].seq = (a->pulse[ch].seq + 1) & 7;
        level = pulse_level(a, ch);
    }
    a->pulse[ch].timer -= n;
    return sum + level * n;
}

static inline __attribute__((always_inline)) uint32_t tri_run(apu_t *a, uint32_t n)
{
    uint32_t sum = 0, level = tri_table[a->tri.step];
    /* Ultrasonic periods are not clocked (avoids a high-pitched whine). */
    int active = a->tri.length && a->tri.lin_counter && a->tri.period >= 2;
    if (!active)
        return level * n;
    while (n >= a->tri.timer) {
        sum += level * a->tri.timer;
        n -= a->tri.timer;
        a->tri.timer = a->tri.period + 1u;
        a->tri.step = (a->tri.step + 1) & 31;
        level = tri_table[a->tri.step];
    }
    a->tri.timer -= n;
    return sum + level * n;
}

static inline uint32_t noise_level(const apu_t *a)
{
    if (!a->noise.length || (a->noise.shift & 1))
        return 0;
    return a->noise.env.constant ? a->noise.env.param : a->noise.env.decay;
}

static inline __attribute__((always_inline)) uint32_t noise_run(apu_t *a, uint32_t n)
{
    uint32_t sum = 0, level;
    if (!a->noise.length)
        return 0;
    level = noise_level(a);
    while (n >= a->noise.timer) {
        uint16_t s = a->noise.shift;
        uint16_t fb = (uint16_t)((s ^ (a->noise.mode ? (s >> 6) : (s >> 1))) & 1);
        sum += level * a->noise.timer;
        n -= a->noise.timer;
        a->noise.timer = a->noise.period;
        a->noise.shift = (uint16_t)((s >> 1) | (fb << 14));
        level = noise_level(a);
    }
    a->noise.timer -= n;
    return sum + level * n;
}

static inline __attribute__((always_inline)) uint32_t dmc_run(apu_t *a, uint32_t n)
{
    const uint32_t total = n;
    uint32_t sum = 0;

    if (a->dmc.silence && !a->dmc.buffer_full && !a->dmc.remaining) {
        /* Idle: the output level holds. Keep the timer and bit counter in
         * step (cheap) so a sample started later begins at the same point. */
        if (n >= a->dmc.timer) {
            /* whole periods at once (reciprocal multiply, no divide) */
            const uint32_t period = dmc_period[a->dmc.rate];
            uint32_t count;
            n -= a->dmc.timer;
            if (n < period) {
                count = 1;
            } else if (n < 40000u) {
                uint32_t q = (n * dmc_recip[a->dmc.rate]) >> 16;
                n -= q * period;
                if (n >= period) {
                    n -= period;
                    q++;
                }
                count = 1 + q;
            } else {
                count = 1 + n / period;
                n -= (count - 1) * period;
            }
            a->dmc.timer = period;
            a->dmc.bits = (uint8_t)(((a->dmc.bits - 1u - count) & 7u) + 1u);
        }
        a->dmc.timer -= n;
        return (uint32_t)a->dmc.output * total;
    }

    dmc_fill(a);
    while (n >= a->dmc.timer) {
        sum += (uint32_t)a->dmc.output * a->dmc.timer;
        n -= a->dmc.timer;
        a->dmc.timer = dmc_period[a->dmc.rate];
        dmc_clock(a);
    }
    a->dmc.timer -= n;
    return sum + (uint32_t)a->dmc.output * n;
}

/* ------------------------------------------------------------------------ */

/* Fast DMC timing-only advance for apu_run() when audio output is not synthesized:
 * advances timer/bits/remaining/irq_dmc without computing per-bit PCM sums. */
static inline void dmc_advance_only(apu_t *a, uint32_t n)
{
    const uint32_t period = dmc_period[a->dmc.rate];
    uint32_t clocks;

    if (a->dmc.silence && !a->dmc.buffer_full && !a->dmc.remaining) {
        if (n >= a->dmc.timer) {
            n -= a->dmc.timer;
            if (n < period) {
                clocks = 1;
            } else if (n < 40000u) {
                uint32_t q = (n * dmc_recip[a->dmc.rate]) >> 16;
                n -= q * period;
                if (n >= period) {
                    n -= period;
                    q++;
                }
                clocks = 1 + q;
            } else {
                clocks = 1 + n / period;
                n -= (clocks - 1) * period;
            }
            a->dmc.timer = period;
            a->dmc.bits = (uint8_t)(((a->dmc.bits - 1u - clocks) & 7u) + 1u);
        }
        a->dmc.timer -= n;
        return;
    }

    dmc_fill(a);
    if (n < a->dmc.timer) {
        a->dmc.timer -= n;
        return;
    }
    n -= a->dmc.timer;
    if (n < period) {
        clocks = 1;
    } else if (n < 40000u) {
        uint32_t q = (n * dmc_recip[a->dmc.rate]) >> 16;
        n -= q * period;
        if (n >= period) {
            n -= period;
            q++;
        }
        clocks = 1 + q;
    } else {
        clocks = 1 + n / period;
        n -= (clocks - 1) * period;
    }
    a->dmc.timer = period - n;

    while (clocks >= a->dmc.bits) {
        clocks -= a->dmc.bits;
        a->dmc.bits = 8;
        if (a->dmc.buffer_full) {
            a->dmc.buffer_full = 0;
            a->dmc.silence = 0;
        } else {
            a->dmc.silence = 1;
        }
        dmc_fill(a);
        if (a->dmc.silence && !a->dmc.buffer_full && !a->dmc.remaining) {
            a->dmc.bits = (uint8_t)(((8u - 1u - clocks) & 7u) + 1u);
            return;
        }
    }
    a->dmc.bits = (uint8_t)(a->dmc.bits - clocks);
}

void apu_run(apu_t *a, uint32_t cycles)
{
    while (cycles) {
        uint32_t step = fc_next(a);
        if (step > cycles)
            step = cycles;
        dmc_advance_only(a, step);       /* DMC timing affects $4015 and IRQs */
        a->fc_cycle += step;
        cycles -= step;
        fc_event(a);
    }
}

/* Run all channels for n cycles, adding their weighted output to acc. */
static void synth_run(apu_t *a, uint32_t n)
{
    a->acc += (int32_t)((pulse_run(a, 0, n) + pulse_run(a, 1, n)) * W_PULSE
                      + tri_run(a, n) * W_TRI
                      + noise_run(a, n) * W_NOISE
                      + dmc_run(a, n) * W_DMC);
    a->acc_cycles += n;
}

/* 65536 / n for n = 0..127 (a sample spans ~81 cycles); avoids a divide. */
static uint32_t recip[128];
static int recip_ready;

static int16_t finish_sample(apu_t *a)
{
    int32_t x = (int32_t)(((int64_t)a->acc * recip[a->acc_cycles & 127]) >> 16);
    int32_t y;
    /* One-pole high-pass, ~10 Hz, state kept with 8 fractional bits so it
     * settles to zero: y = x - x_prev + 0.997 y_prev */
    a->hp_y = ((x - a->hp_x) << 8) + (int32_t)(((int64_t)a->hp_y * 1021) >> 10);
    a->hp_x = x;
    y = a->hp_y >> 8;
    a->acc = 0;
    a->acc_cycles = 0;
    if (y > 32767) y = 32767;
    if (y < -32768) y = -32768;
    return (int16_t)y;
}

/* Advance n cycles (frame-sequencer events and sample boundaries inside). */
static uint32_t synth_advance(apu_t *a, uint32_t n, int16_t *out, uint32_t count, uint32_t max)
{
    while (n) {
        uint32_t to_fc = fc_next(a);
        /* cycles left in the current output sample */
        uint32_t to_sample = ((CYCLES_PER_SAMPLE_FX - a->frac) + 0xFFFFu) >> 16;
        uint32_t step = n;
        if (step > to_fc) step = to_fc;
        if (step > to_sample) step = to_sample;
        if (step == 0) step = 1;

        synth_run(a, step);
        a->fc_cycle += step;
        n -= step;
        fc_event(a);

        a->frac += step << 16;
        if (a->frac >= CYCLES_PER_SAMPLE_FX) {
            a->frac -= CYCLES_PER_SAMPLE_FX;
            if (count < max)
                out[count++] = finish_sample(a);
            else
                (void)finish_sample(a);
        }
    }
    return count;
}

uint32_t apu_synth_frame(apu_t *a, const apu_log_t *log, int16_t *out, uint32_t max)
{
    uint32_t t = 0, i, count = 0;
    if (!recip_ready) {
        recip[0] = 0;
        for (i = 1; i < 128; i++)
            recip[i] = 65536u / i;
        recip_ready = 1;
    }
    for (i = 0; i < log->count; i++) {
        uint32_t at = log->e[i].t;
        if (at > t) {
            count = synth_advance(a, at - t, out, count, max);
            t = at;
        }
        apu_write(a, log->e[i].reg, log->e[i].val);
    }
    if (log->cycles > t)
        count = synth_advance(a, log->cycles - t, out, count, max);
    return count;
}
