/*
 * driver.c - the 68000's part of the NES sound: plays the SCSP register
 * writes the slave SH-2 prepares for each NES frame (snd_logic.c), at the
 * right moments.
 *
 * Time: SCSP timer A every TICK output samples; timer B every 2048 samples
 * makes up for any timer A periods missed. Frames are played at the
 * Saturn's frame rate; if frames pile up (or run out) they are played a
 * little faster (slower). Pitch never changes: only timing does.
 */
#include <stdint.h>
#include "snd_shared.h"

#define SCSP16(o)   (*(volatile uint16_t *)(0x100000UL + (o)))
#define SREG(o)     (*(volatile uint16_t *)(0x100400UL + (o)))
#define CTRL(o)     (*(volatile uint16_t *)(SND_CTRL + (o)))
#define RAM16(a)    (*(volatile uint16_t *)(a))

/* the compiler may call these; libgcc's are built for 68020+ */
void *memset(void *d, int c, unsigned long n)
{
    uint8_t *p = d;
    while (n--) *p++ = (uint8_t)c;
    return d;
}
void *memcpy(void *d, const void *s, unsigned long n)
{
    uint8_t *p = d; const uint8_t *q = s;
    while (n--) *p++ = *q++;
    return d;
}

unsigned long __mulsi3(unsigned long a, unsigned long b)
{
    unsigned long r = 0;
    while (b) { if (b & 1) r += a; a <<= 1; b >>= 1; }
    return r;
}

/* 32/16 -> 16 divide (the quotient must fit) */
static uint16_t divu16(uint32_t n, uint16_t d)
{
    __asm__("divu.w %1,%0" : "+d"(n) : "dm"(d) : "cc");
    return (uint16_t)n;
}

#define CPS_8   10362u                   /* NES cycles per output sample x 256 */
#define TICK    32u                      /* samples per timer period */
#define NSLOT   SND_NSLOT

static uint16_t w0[NSLOT];               /* last word 0 written, per slot */
static uint8_t skip[NSLOT];              /* key off not seen: skip to the key on */

static void silence(void)
{
    uint16_t s;
    for (s = 0; s < NSLOT; s++) {
        SCSP16(s * 0x20 + 0x0C) = 0x00FF;            /* TL 255 */
        w0[s] = (uint16_t)(w0[s] & ~0x0800);
        SCSP16(s * 0x20) = (uint16_t)(w0[s] | 0x1000); /* key off */
        skip[s] = 0;
    }
}

static int wait_released(uint16_t s)
{
    uint16_t n;
    SREG(0x08) = (uint16_t)(s << 11);
    for (n = 0; n < 4000; n++)
        if (((SREG(0x08) >> 5) & 3) == 3)
            return 1;
    CTRL(SC_TMO) = (uint16_t)(CTRL(SC_TMO) + 1);
    return 0;
}

static void exec(uint16_t code, uint16_t v)
{
    uint16_t s;
    if (code == SND_CMD_WAIT) {
        if (v < NSLOT && !wait_released(v))
            skip[v] = 1;
        return;
    }
    s = (uint16_t)(code >> 5);
    if (s < NSLOT) {
        if ((code & 0x1F) == 0) {
            if (skip[s]) {
                /* the slot may still be playing its old loop: keep that
                 * (moving the loop could leave it past the end) */
                if (v & 0x0800) {        /* (KYONEX may follow with another slot's) */
                    skip[s] = 0;
                    SCSP16(code) = (uint16_t)(w0[s] | 0x0800 | (v & 0x1000));
                    w0[s] |= 0x0800;
                }
                return;
            }
            w0[s] = (uint16_t)(v & ~0x1000);
        } else if (skip[s] && (code & 0x1F) <= 0x06) {
            return;                      /* source address and loop */
        }
    }
    SCSP16(code) = v;
}

static uint32_t pos8;                    /* x256 cycles into the current frame */
#define RATE_ONE   16384u                 /* playing speed x 16384 */
#define RATE_MIN   12288u                 /* 75% */
#define RATE_MAX   17408u                 /* 106% */
#define RATE_STEP  4u
static uint16_t rate = RATE_ONE;
static uint16_t tail, ce, count, fcycles, ticks;
static uint32_t frame;                   /* address of the current queue slot */
static int playing;

static void load_frame(void)
{
    frame = SND_QUEUE + (tail % SND_QSLOTS) * (uint32_t)SND_QSLOT_BYTES;
    fcycles = RAM16(frame);
    count = RAM16(frame + 2);
    ce = 0;
}

static void drv_reset(void)
{
    silence();
    rate = RATE_ONE;
    playing = 0;
    tail = 0;
    CTRL(SC_TAIL) = 0;
}

/* n timer periods (TICK samples each) of playing time. */
static void drv_tick(uint16_t n)
{
    uint16_t head, depth;
    uint32_t step;

    CTRL(SC_TICKS) = ++ticks;
    head = CTRL(SC_HEAD);
    depth = (uint16_t)(head - tail);
    if (!playing) {
        if (depth < 2)
            return;                      /* (re)start with a frame in hand */
        load_frame();
        pos8 = 0;
        playing = 1;
    }

    /* Playing speed follows the frames coming in: when the emulator runs
     * slow (lag), the sound slows down smoothly with it instead of running
     * out of frames and stopping mid-note (which held notes and noise
     * drums on for a moment, between bursts). About two frames are kept in
     * hand; the speed moves a little every timer period. Far behind (a
     * pile-up), it catches up quickly. */
    if (depth < 2) {
        if (rate > RATE_MIN)
            rate -= RATE_STEP;
    } else if (depth > 2) {
        if (rate < (depth > 3 ? RATE_MAX : RATE_ONE))
            rate += RATE_STEP;
        else if (depth <= 3 && rate > RATE_ONE)
            rate -= RATE_STEP;
    }
    step = 0;
    while (n--)
        step += (uint32_t)(uint16_t)(TICK * CPS_8 >> 8) * (uint16_t)(rate >> 6);
    if (depth > 6)
        step <<= 1;
    pos8 += step;

    for (;;) {
        const uint16_t pos = (uint16_t)((pos8 >> 8) < fcycles ? (pos8 >> 8) : fcycles);
        while (ce < count) {
            const uint32_t e = frame + 4 + (uint32_t)ce * 6u;
            if (RAM16(e) > pos)
                break;
            exec(RAM16(e + 2), RAM16(e + 4));
            ce++;
        }
        if ((pos8 >> 8) < fcycles)
            break;
        /* frame done: on to the next, carrying the extra time */
        pos8 -= (uint32_t)fcycles << 8;
        tail++;
        CTRL(SC_TAIL) = tail;
        if ((uint16_t)(CTRL(SC_HEAD) - tail) == 0) {
            CTRL(SC_WAITS) = (uint16_t)(CTRL(SC_WAITS) + 1);
            playing = 0;                 /* hold the sound until more come */
            break;
        }
        load_frame();
    }
}

/* How far does MDL move a slot's read address? Sega's manual says 512 words
 * for MDL 9 at full level; some descriptions of the chip come to half of that,
 * and the VRC7's FM sound depends on it. So try it: slot 30 puts out a
 * constant, slot 31 reads a ramp with it as modulation, and the sound stack
 * shows where in the ramp it was. Neither is heard (no direct output).
 * SC_FMADJ = 1: half, MDL has to be one more. Anything unclear: the manual. */
static void fm_measure(void)
{
    const uint16_t m = 30 * 0x20, c = 31 * 0x20;
    uint16_t i, a, b;
    volatile uint16_t n;
    for (i = 0; i < 16; i++)
        RAM16(SND_DMC + i * 2u) = 0x7FFF;
    for (i = 0; i < 640; i++)
        RAM16(SND_DMC + 0x100 + i * 2u) = (uint16_t)(i << 5);
    for (i = 0; i < 2; i++) {
        const uint16_t s = i ? c : m;
        SCSP16(s + 0x02) = (uint16_t)(SND_DMC + (i ? 0x100 : 0));
        SCSP16(s + 0x04) = 0;
        SCSP16(s + 0x06) = 8;
        SCSP16(s + 0x08) = 0x001F;
        SCSP16(s + 0x0A) = 0x3C1F;
        SCSP16(s + 0x0C) = 0;
        SCSP16(s + 0x0E) = i ? (uint16_t)(0x9000 | 0x3F << 6 | 0x1F) : 0;
        SCSP16(s + 0x10) = 8 << 11;      /* (the slowest) */
        SCSP16(s + 0x12) = 0;
        SCSP16(s + 0x14) = 0;
        SCSP16(s + 0x16) = 0;
        SCSP16(s) = (uint16_t)((i ? 0x1800 : 0x0800) | 0x20 | (SND_DMC >> 16));
    }
    for (n = 0; n < 2000; n++) {         /* some 8 ms (main.c waits for us) */
    }
    a = (uint16_t)(SCSP16(0x600 + 31 * 2) >> 5);
    b = (uint16_t)(SCSP16(0x600 + 63 * 2) >> 5);
    CTRL(SC_FMRAW) = a;
    if (a >= 240 && a < 290 && b >= 240 && b < 290)
        CTRL(SC_FMADJ) = 1;
    SCSP16(m + 0x0C) = 0x00FF;
    SCSP16(c + 0x0C) = 0x00FF;
    SCSP16(c + 0x0E) = 0;
    SCSP16(m) = 0;
    SCSP16(c) = 0x1000;
    for (i = 0; i < 640 + 0x80; i++)
        RAM16(SND_DMC + i * 2u) = 0;
}

int main(void)
{
    uint16_t loops = 0, fine = 0;
    uint16_t idle = 0, idle_max = 1, busy_peak = 0, windows = 0;

    CTRL(SC_STAGE) = 1;
    SREG(0x00) = 0x020F;                 /* 512 KB sound RAM, master volume 15 */
    silence();
    CTRL(SC_TAIL) = 0;
    CTRL(SC_STAGE) = 2;
    fm_measure();
    /* Timer pending bits are polled; they are enabled in SCIEB (some SCSPs
     * may only latch enabled ones), but the 68000 masks all interrupts
     * (SR = $2700), so none is ever taken. */
    SREG(0x22) = 0x07FF;
    SREG(0x18) = (uint16_t)(256 - TICK); /* timer A: one count per sample */
    SREG(0x1A) = 0x0300;                 /* timer B: per 8 samples, 2048 per overflow */
    SREG(0x1E) = 0x00C0;
    CTRL(SC_STAGE) = 3;

    for (;;) {
        if (!++loops)
            CTRL(SC_LOOPS) = (uint16_t)(CTRL(SC_LOOPS) + 1);
        if (CTRL(SC_CMD) == 1) {         /* reset: new game or leaving one */
            drv_reset();
            CTRL(SC_CMD) = 2;
            while (CTRL(SC_CMD) != 0) {
            }
            continue;
        }
        {
            const uint16_t pend = SREG(0x20);
            uint16_t n = 0;
            if (!(pend & 0xC0)) {
                idle++;
                continue;
            }
            if (pend & 0x40) {
                SREG(0x22) = 0x0040;
                SREG(0x18) = (uint16_t)(256 - TICK);
                fine++;
                n = 1;
            }
            if (pend & 0x80) {
                /* Timer B: exactly 2048 samples since the last one. Timer A
                 * periods missed meanwhile (a long tick) are made up here,
                 * so the playing speed stays exact. */
                uint16_t busy;
                SREG(0x22) = 0x0080;
                /* load: idle polls against the most seen in one period */
                if (idle > idle_max)
                    idle_max = idle;
                busy = (uint16_t)(100 - divu16((uint32_t)idle * 100u, idle_max));
                if (busy > busy_peak)
                    busy_peak = busy;
                if (++windows >= 22) {
                    CTRL(SC_BUSY) = busy_peak;
                    busy_peak = 0;
                    windows = 0;
                }
                idle = 0;
                if (fine < 2048 / TICK)
                    n = (uint16_t)(n + 2048 / TICK - fine);
                fine = 0;
            }
            if (n)
                drv_tick(n);
        }
    }
}
