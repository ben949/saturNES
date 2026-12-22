/* scsp_render.c - host test: a game's sound through the Saturn path.
 *
 * Runs the emulator, passes every frame's APU log through snd/snd_logic.c
 * (as the slave SH-2 does), and plays the SCSP register writes it makes on
 * a small model of the SCSP slots (source, loop, pitch, TL, key on/off),
 * reading the wave tables snd_fill_waves puts in sound RAM. DMC samples are
 * not decoded here (their slots play silence).
 *
 * Also renders the VRC6 channels straight from their register writes (the
 * chip as the nesdev wiki describes it), to compare with what the slots play.
 *
 *   gcc -O2 -DSND_HOST_TEST -I. -Isrc tools/scsp_render.c src/nes.c src/ppu.c \
 *       src/apu.c src/cpu6502.c -lm -o /tmp/scsp_render
 *   /tmp/scsp_render rom.nes out frames "script" [first_frame]
 * FM=1 $: the reference is the VRC7 instead (a YM2413 sample by sample, after
 * the same documents as snd/snd_fm.h), and out_x.wav has its slots (13-24).
 * N163=1 $: the reference is the Namco 163 (one channel every 15 cycles, as
 * the nesdev wiki describes it), out_x.wav has its slots; CH=n: one channel.
 * PATCH="instrument fnum block volume [on off]" : no game, one FM note (frames).
 * REGS="00 01 .. 07" (hex) sets the free instrument for it.
 * writes out_all.wav (every slot), out_x.wav (slots 8-10 only) and
 * out_ref.wav (the VRC6 reference), 44100 Hz mono, from first_frame on.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "nes.h"
#include "snd/snd_logic.c"

static nes_t nes;
static ppu_page_t pool[64];
static uint8_t pool_mem[64][PPU_PAGE_BYTES] __attribute__((aligned(4)));
static ppu_frame_t snap;
static apu_log_t alog, flog;
static void on_frame(nes_t *n) { flog = *n->alog; }
static uint8_t sram[0x80000];
static uint16_t cmd[SND_QCMD_MAX * 3];

void snd_ram_put16(uint32_t off, uint16_t v);
static void put16(unsigned long off, unsigned short v)
{
    sram[off] = (uint8_t)(v >> 8);       /* big-endian, as the SCSP */
    sram[off + 1] = (uint8_t)v;
}


void snd_ram_put16(uint32_t off, uint16_t v) { put16(off, v); }

/* ---- SCSP slot model ---- */
static struct {
    uint16_t r[16];                      /* registers 0x00-0x1E */
    int on;
    double pos;
} sl[32];

static void scsp_write(uint16_t code, uint16_t v)
{
    const int s = code >> 5, w = (code & 0x1F) >> 1;
    if (s >= 32)
        return;
    sl[s].r[w] = v;
    if (w == 0 && (v & 0x1000)) {        /* KYONEX: every slot's KYONB */
        int k;
        for (k = 0; k < 32; k++) {
            const int kb = (sl[k].r[0] >> 11) & 1;
            if (kb && !sl[k].on) {
                sl[k].on = 1;
                sl[k].pos = 0;
            } else if (!kb) {
                sl[k].on = 0;
            }
        }
    }
}

/* the sound stack: every slot's last two samples */
static int stack_[2][32], gen;
static int scsp_depth = 1;               /* 1: MDL as in Sega's manual, 0: half as much */

static double slot_sample(int s)
{
    const uint16_t *r = sl[s].r;
    const uint32_t sa = ((uint32_t)(r[0] & 15) << 16) | r[1];
    const uint32_t lsa = r[2], lea = r[3];
    const int pcm8 = (r[0] >> 4) & 1, loop = (r[0] >> 5) & 3;
    const int tl = r[6] & 0xFF, mdl = r[7] >> 12;
    int oct = (r[8] >> 11) & 15, i, md = 0;
    const double fns = r[8] & 0x3FF;
    double v, fr, w[2];
    if (!sl[s].on) {
        stack_[gen][s] = 0;
        return 0;
    }
    if (oct & 8)
        oct -= 16;
    if (mdl >= 5) {
        /* a stack place relative to this slot: bit 5 picks the other sample */
        const int x = (s + (r[7] >> 6)) & 63, y = (s + r[7]) & 63;
        const int px = stack_[(x >> 5) ^ gen][x & 31], py = stack_[(y >> 5) ^ gen][y & 31];
        md = (int)floor((px + py) / 2.0 / 65536.0 * (double)(1 << (mdl + (scsp_depth ? 1 : 0))));
        md = md % 1024;                  /* (10 bits) */
    }
    i = (int)floor(sl[s].pos);
    fr = sl[s].pos - i;
    for (int k = 0; k < 2; k++) {
        const uint32_t at = pcm8 ? sa + (uint32_t)(i + md + k) : sa + (uint32_t)(i + md + k) * 2u;
        w[k] = pcm8 ? (int8_t)sram[at & 0x7FFFF] * 256.0
                    : (int16_t)((sram[at & 0x7FFFF] << 8) | sram[(at + 1) & 0x7FFFF]);
        if (mdl < 5 && !k)
            fr = 0;                      /* (as before: no interpolation) */
    }
    v = w[0] + (w[1] - w[0]) * fr;
    sl[s].pos += pow(2.0, oct) * (1024.0 + fns) / 1024.0;
    if (sl[s].pos >= lea) {
        if (loop && lea > lsa)
            while (sl[s].pos >= lea)
                sl[s].pos -= lea - lsa;
        else
            sl[s].on = 0;
    }
    v *= pow(10.0, -tl * 0.375 / 20.0);
    stack_[gen][s] = (int)v;
    return ((r[11] >> 13) & 7) ? v : 0;  /* (DISDL 0: not heard) */
}

/* ---- VRC7 reference: a YM2413 sample by sample (49716 Hz) ---- */
static uint8_t f7[0x40];
static struct { int st, env; double ph, o0, o1; } fo[6][2];
static int f_key[6], fm_ref;
static uint32_t f_cnt;
enum { F_OFF, F_DAMP, F_ATT, F_DEC, F_SUS, F_REL };

static void fref_write(uint8_t r, uint8_t v)
{
    if (r >= 0x20 && r < 0x26) {
        const int c = r - 0x20;
        if ((v & 0x10) && !f_key[c]) {
            fo[c][0].st = fo[c][1].st = F_DAMP;
            f_key[c] = 1;
        } else if (!(v & 0x10) && f_key[c]) {
            fo[c][1].st = F_REL;
            f_key[c] = 0;
        }
    }
    f7[r] = v;
}

/* does the envelope step at this sample? how many levels */
static int fstep(int rate, int att)
{
    static const uint8_t pat[4][8] = {
        { 0, 1, 0, 1, 0, 1, 0, 1 }, { 0, 1, 0, 1, 1, 1, 0, 1 }, { 0, 1, 1, 1, 0, 1, 1, 1 }, { 0, 1, 1, 1, 1, 1, 1, 1 } };
    const int sh = 13 - (rate >> 2);
    if (rate < 4)
        return 0;
    if (rate >= 60)
        return 2;
    if (sh <= 0)
        return 1 + pat[rate & 3][f_cnt & 7];
    if (att) {
        if (f_cnt & ((1u << sh) - 1) & ~3u)
            return 0;
    } else if (f_cnt & ((1u << sh) - 1)) {
        return 0;
    }
    return pat[rate & 3][(f_cnt >> sh) & 7];
}

static double fref_sample(void)
{
    static const double ksl[16] = { 0, 18, 24, 27.75, 30, 32.25, 33.75, 35.25, 36, 37.5, 38.25, 39, 39.75, 40.5, 41.25, 42 };
    static const double mul[16] = { .5, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 10, 12, 12, 15, 15 };
    double sum = 0;
    int c, i;
    f_cnt++;
    for (c = 0; c < 6; c++) {
        const int iv = f7[0x30 + c], hi = f7[0x20 + c], blk = (hi >> 1) & 7, fn = f7[0x10 + c] | (hi & 1) << 8;
        const uint8_t *p = (iv >> 4) ? fm_rom[(iv >> 4) - 1] : f7;
        double mod = 0;
        for (i = 0; i < 2; i++) {
            const int a = p[i], ad = p[4 + i], sr = p[6 + i], rks = (a & 16) ? blk * 2 + (fn >> 8) : blk >> 1;
            const int am = (int)((f_cnt / 64) % 210), amv = (am < 105 ? am : 210 - am) / 8;
            static const double vb[8] = { 0, .5, 1, .5, 0, -.5, -1, -.5 };
            int rr = 0;
            double att, ph, o;
            if (fo[c][i].st == F_DAMP && fo[c][i].env >= 124) {
                fo[c][i].st = F_ATT;
                if (i) fo[c][0].ph = fo[c][1].ph = 0;
                if ((ad >> 4) * 4 + rks >= 60 && (ad >> 4)) { fo[c][i].env = 0; fo[c][i].st = F_DEC; }
            }
            switch (fo[c][i].st) {
            case F_DAMP: rr = 12; break;
            case F_DEC: rr = ad & 15; break;
            case F_SUS: rr = (a & 32) ? 0 : sr & 15; break;
            case F_REL: rr = (hi & 32) ? 5 : (a & 32) ? sr & 15 : 7; break;
            default: break;
            }
            if (fo[c][i].st == F_ATT) {
                int q = ad >> 4 ? (ad >> 4) * 4 + rks : 0;
                if (q >= 48) {
                    const int m = 16 - (q >> 2) - ((q & 3) && ((f_cnt >> 2) & 3) < (uint32_t)(q & 3));
                    fo[c][i].env -= (fo[c][i].env >> m) + 1;
                } else if (fstep(q, 1)) {
                    fo[c][i].env -= (fo[c][i].env >> 4) + 1;
                }
                if (fo[c][i].env <= 0) { fo[c][i].env = 0; fo[c][i].st = F_DEC; }
            } else if (rr) {
                int q = rr * 4 + rks;
                fo[c][i].env += fstep(q > 63 ? 63 : q, 0);
                if (fo[c][i].env > 127) fo[c][i].env = 127;
            }
            if (fo[c][i].st == F_DEC && fo[c][i].env >= (sr >> 4) * 8)
                fo[c][i].st = F_SUS;
            {
                const double ks = ksl[fn >> 5] - 6.0 * (7 - blk);
                const int kl = p[2 + i] >> 6;
                att = (i ? (iv & 15) * 3.0 : (p[2] & 63) * .75) + (kl && ks > 0 ? ks / (1 << (3 - kl)) : 0)
                    + fo[c][i].env * .375 + ((a & 128) ? amv * .375 : 0);
            }
            fo[c][i].ph += (fn + ((a & 64) ? vb[(f_cnt >> 10) & 7] * (fn >> 6) / 2.0 : 0)) * pow(2, blk) * mul[a & 15] / 524288.0;
            ph = fo[c][i].ph;
            if (i) ph += mod * 4.0;                      /* 8 pi */
            else if (p[3] & 7) ph += (fo[c][0].o0 + fo[c][0].o1) / 2 * pow(2, (p[3] & 7) - 6);
            o = sin(2 * M_PI * ph);
            if (((p[3] >> (3 + i)) & 1) && o < 0) o = 0;
            o = att >= 48 || fo[c][i].env >= 124 ? 0 : o * pow(10, -att / 20);
            fo[c][i].o1 = fo[c][i].o0;
            fo[c][i].o0 = o;
            mod = (fo[c][i].o0 + fo[c][i].o1) / 2;
            if (i) sum += o;
        }
    }
    return sum;
}

/* ---- VRC6 reference, from the register writes ---- */
static uint8_t vr[11];
static struct { uint32_t div; uint8_t step; } vp[2];
static uint32_t sdiv; static uint8_t sacc, sstep;
static int ref_on;

static void vref_write(uint8_t i, uint8_t v)
{
    if ((i == 2 || i == 6) && !(v & 0x80))
        vp[i / 4].step = 15;             /* halted, reset */
    if (i == 10 && !(v & 0x80)) {
        sacc = 0;
        sstep = 0;
    }
    vr[i] = v;
    ref_on = 1;
}

static void vref_cycle(void)
{
    int c;
    if (vr[3] & 1)
        return;
    for (c = 0; c < 2; c++) {
        const uint32_t p = vr[c * 4 + 1] | ((uint32_t)(vr[c * 4 + 2] & 15) << 8);
        if (!(vr[c * 4 + 2] & 0x80))
            continue;
        if (vp[c].div == 0) {
            vp[c].div = p;
            vp[c].step = (uint8_t)((vp[c].step - 1) & 15);
        } else {
            vp[c].div--;
        }
    }
    if (vr[10] & 0x80) {
        const uint32_t p = vr[9] | ((uint32_t)(vr[10] & 15) << 8);
        if (sdiv == 0) {
            sdiv = p;
            if (++sstep & 1) {           /* (every second clock) */
            } else if (sstep >= 14) {
                sstep = 0;
                sacc = 0;
            } else {
                sacc = (uint8_t)(sacc + (vr[8] & 63));
            }
        } else {
            sdiv--;
        }
    }
}

static int only = -1;                    /* $CH: one channel (0, 1: pulses, 2: saw) */
/* ---- Namco 163 reference ---- */
static uint8_t nr_r[128];
static uint32_t nr_ph[8];
static int nr_c, nr_wait, nr_held[8], nr_n, nr_only = -1;
static double nr_sum;
static void nr_cycle(void)
{
    if (++nr_wait >= 15) {
        uint8_t *r;
        uint32_t len, x;
        nr_wait = 0;
        nr_c = nr_c >= ((nr_r[0x7F] >> 4) & 7) ? 0 : nr_c + 1;
        r = &nr_r[0x78 - nr_c * 8];
        len = (256u - (r[4] & 0xFCu)) << 16;
        nr_ph[nr_c] = (nr_ph[nr_c] + (r[0] | r[2] << 8 | (r[4] & 3) << 16)) % len;
        x = ((nr_ph[nr_c] >> 16) + r[6]) & 255;
        nr_held[nr_c] = (((x & 1) ? nr_r[x >> 1] >> 4 : nr_r[x >> 1] & 15) - 8) * (r[7] & 15);
    }
    /* (the channels take turns at the output; their mean over one round: the
     * switching itself is far above what one hears) */
    {
        const int more = (nr_r[0x7F] >> 4) & 7;
        int c, sum = 0;
        for (c = 0; c <= more; c++)
            if (nr_only < 0 || c == nr_only)
                sum += nr_held[c];
        nr_sum += (double)sum / (more + 1);
    }
    nr_n++;
}

static int vref_out(void)
{
    int c, o = 0;
    for (c = 0; c < 2; c++) {
        const uint8_t r0 = vr[c * 4];
        if (!(vr[c * 4 + 2] & 0x80) || (only >= 0 && only != c))
            continue;
        if ((r0 & 0x80) || vp[c].step <= ((r0 >> 4) & 7))
            o += r0 & 15;
    }
    if ((vr[10] & 0x80) && (only < 0 || only == 2))
        o += sacc >> 3;
    return o;
}

static void wav_header(FILE *f, uint32_t n)
{
    uint32_t h[11];
    memcpy(&h[0], "RIFF", 4); h[1] = 36 + n * 2; memcpy(&h[2], "WAVE", 4);
    memcpy(&h[3], "fmt ", 4); h[4] = 16; h[5] = 1 | (1 << 16); h[6] = 44100;
    h[7] = 88200; h[8] = 2 | (16 << 16); memcpy(&h[9], "data", 4); h[10] = n * 2;
    fseek(f, 0, SEEK_SET);
    fwrite(h, 4, 11, f);
}

static int16_t clip(double v)
{
    return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}

int main(int argc, char **argv)
{
    static uint8_t rom[1 << 21];
    static uint8_t fb[240 * PPU_LINE_BYTES];
    FILE *f, *wa, *wx, *wr;
    char name[256];
    uint32_t size, frames, first, fr, ns = 0, i, most = 0, total = 0;
    const char *script;
    FILE *logf = NULL;
    double carry = 0, hp_r = 0, hp_rx = 0;
    if (argc < 4)
        return 2;
    f = fopen(argv[1], "rb");
    if (!f) return 1;
    size = (uint32_t)fread(rom, 1, sizeof rom, f);
    fclose(f);
    for (i = 0; i < 64; i++) pool[i].data = pool_mem[i];
    if (nes_load(&nes, rom, size, pool, 64) != 0) { fprintf(stderr, "load failed\n"); return 1; }
    nes.alog = &alog;
    nes.ppu.snap = &snap;
    nes.on_frame = on_frame;
    nes_reset(&nes);
    snd_fill_waves(put16);
    for (i = 0; i < 12; i++)
        fo[i / 2][i & 1].env = 127;
    if (getenv("STATE")) {
        static uint8_t st[1 << 16];
        FILE *sf = fopen(getenv("STATE"), "rb");
        uint32_t sl2 = (uint32_t)fread(st, 1, sizeof st, sf);
        fclose(sf);
        if (nes_state_load(&nes, st, sl2) != 0) { fprintf(stderr, "state load failed\n"); return 1; }
    }
    if (getenv("FM")) {
        fm_ref = 1;
        snd_fill_exp(put16, 1);
    } else {
        snd_fill_exp(put16, 0);
    }
    if (getenv("DEPTH")) {               /* an SCSP with half the depth; ADJ: the driver says so */
        scsp_depth = atoi(getenv("DEPTH"));
        snd_fmadj_test = getenv("ADJ") ? atoi(getenv("ADJ")) : 0;
    }
    snd_logic_reset();
    frames = (uint32_t)atoi(argv[3]);
    if (getenv("N163"))
        fm_ref = 2;
    if (getenv("CH"))
        nr_only = only = atoi(getenv("CH"));
    script = argc > 4 ? argv[4] : "";
    first = argc > 5 ? (uint32_t)atoi(argv[5]) : 0;
    if (getenv("LOG"))
        logf = fopen(getenv("LOG"), "r");
    snprintf(name, sizeof name, "%s_all.wav", argv[2]); wa = fopen(name, "wb");
    snprintf(name, sizeof name, "%s_x.wav", argv[2]); wx = fopen(name, "wb");
    snprintf(name, sizeof name, "%s_ref.wav", argv[2]); wr = fopen(name, "wb");
    wav_header(wa, 0); wav_header(wx, 0); wav_header(wr, 0);
    for (fr = 0; fr < frames; fr++) {
        const char *p = script;
        uint32_t n, e, ev, cyc, t;
        while (*p) {                     /* "frame:buttons," (ABsSUDLR, - none) */
            unsigned at = (unsigned)strtoul(p, (char **)&p, 10);
            uint8_t b = 0;
            if (*p == ':') p++;
            for (; *p && *p != ','; p++)
                b |= (uint8_t)(*p == 'A' ? 1 : *p == 'B' ? 2 : *p == 's' ? 4 : *p == 'S' ? 8 :
                               *p == 'U' ? 16 : *p == 'D' ? 32 : *p == 'L' ? 64 : *p == 'R' ? 128 : 0);
            if (at == fr) nes.pad[0] = b;
            if (*p == ',') p++;
        }
        if (logf) {                      /* $LOG: logs from the SH-2 simulator */
            static char line[1 << 16];
            char *q;
            uint32_t k;
            do {
                if (!fgets(line, sizeof line, logf)) { frames = fr; goto done; }
            } while (strncmp(line, "A ", 2) != 0);
            q = line + 2;
            flog.cycles = (uint32_t)strtoul(q, &q, 10);
            flog.count = (uint32_t)strtoul(q, &q, 10);
            for (k = 0; k < flog.count; k++) {
                const unsigned long w = strtoul(q, &q, 16);
                flog.e[k].t = (uint16_t)(w >> 16);
                flog.e[k].reg = (uint8_t)(w >> 8);
                flog.e[k].val = (uint8_t)w;
            }
        } else if (getenv("PATCH")) {    /* one note */
            static int in, fn, bl, vo, on = 2, off = 60, first7 = 1;
            uint32_t k = 0;
#define FW(r, v) (flog.e[k].t = (uint16_t)(k * 50), flog.e[k].reg = (uint8_t)(APU_EXP_VRC7 + (r)), flog.e[k].val = (uint8_t)(v), k++)
            if (first7) {
                sscanf(getenv("PATCH"), "%d %d %d %d %d %d", &in, &fn, &bl, &vo, &on, &off);
                first7 = 0;
            }
            flog.cycles = 29781;
            if (fr == 0 && getenv("REGS")) {
                unsigned g[8], q;
                sscanf(getenv("REGS"), "%x %x %x %x %x %x %x %x", g, g+1, g+2, g+3, g+4, g+5, g+6, g+7);
                for (q = 0; q < 8; q++) FW(q, g[q]);
            }
            if ((int)fr == on) { FW(0x10, fn & 255); FW(0x30, in << 4 | vo); FW(0x20, 0x10 | bl << 1 | fn >> 8); }
            if ((int)fr == off) FW(0x20, bl << 1 | fn >> 8);
            flog.count = k;
        } else
            nes_run_frame(&nes, fb, PPU_LINE_BYTES);
        /* (the log was handed over at vblank: flog holds this frame) */
        n = snd_logic_frame(&flog, cmd, SND_QCMD_MAX);
        if (n > most)
            most = n;
        total += n;
        cyc = flog.cycles;
        e = 0; ev = 0;
        /* play the frame: output samples at 44100 Hz against NES cycles */
        for (t = 0; ; ) {
            const double cps = 1789773.0 / 44100.0;
            double tc = carry;
            for (; tc < cyc; tc += cps) {
                const uint32_t at = (uint32_t)tc;
                int s;
                double all = 0, x = 0;
                while (e < n && cmd[e * 3] <= at) {
                    if (cmd[e * 3 + 1] < 0x400)
                        scsp_write(cmd[e * 3 + 1], cmd[e * 3 + 2]);
                    e++;
                }
                while (ev < flog.count && flog.e[ev].t <= at) {
                    const uint8_t rg = flog.e[ev].reg;
                    if (rg >= APU_EXP_VRC6 && rg < APU_EXP_VRC6 + 11)
                        vref_write((uint8_t)(rg - APU_EXP_VRC6), flog.e[ev].val);
                    if (fm_ref == 2) {
                        if (rg >= 0x80)
                            nr_r[rg & 0x7F] = flog.e[ev].val;
                    } else if (rg == APU_EXP_VRC7_RST) {
                        memset(f7, 0, sizeof f7); memset(fo, 0, sizeof fo); memset(f_key, 0, sizeof f_key);
                        for (s = 0; s < 12; s++) fo[s / 2][s & 1].env = 127;
                    } else if (rg >= APU_EXP_VRC7)
                        fref_write((uint8_t)(rg - APU_EXP_VRC7), flog.e[ev].val);
                    ev++;
                }
                for (; t < at; t++) {
                    vref_cycle();
                    nr_cycle();
                }
                gen ^= 1;
                for (s = 0; s < SND_NSLOT; s++) {
                    const double v = slot_sample(s);
                    all += v;
                    if (fm_ref == 2 ? s >= FM0 && s < FM0 + 8 && (only < 0 || s == FM0 + only)
                        : fm_ref ? s >= FM0 && (only < 0 || (s - FM0) % 6 == only) : s >= X0 && s <= X2 && (only < 0 || s == X0 + only))
                        x += v;
                }
                if (fr >= first) {
                    /* reference: 482 per DAC step (the slots' scale), with a
                     * DC-removing high pass as the slots' centred waves have */
                    double r = vref_out() * 482.0;
                    int16_t o;
                    if (fm_ref == 2) {
                        r = nr_n ? nr_sum / nr_n * 28900.0 / 225.0 : 0;
                        nr_sum = nr_n = 0;
                    } else if (fm_ref) { /* 49716 Hz to 44100: linear */
                        static double fp, fa, fb_;
                        for (fp += 49716.0 / 44100.0; fp >= 1; fp -= 1) { fa = fb_; fb_ = fref_sample(); }
                        r = (fa + (fb_ - fa) * fp) * 32767.0 * pow(10, -(double)FM_LEVEL * .375 / 20);
                    }
                    hp_r += (r - hp_r) * 0.002;
                    hp_rx = r - hp_r;
                    o = clip(all * 0.5); fwrite(&o, 2, 1, wa);
                    o = clip(x * 0.5); fwrite(&o, 2, 1, wx);
                    o = clip(fm_ref == 2 ? hp_rx * 0.5 : fm_ref ? r * 0.5 : ref_on ? hp_rx * 0.5 : 0); fwrite(&o, 2, 1, wr);
                    ns++;
                }
            }
            carry = tc - cyc;
            for (; t < cyc; t++)
                vref_cycle();
            while (e < n) {
                if (cmd[e * 3 + 1] < 0x400)
                    scsp_write(cmd[e * 3 + 1], cmd[e * 3 + 2]);
                e++;
            }
            while (ev < flog.count) {
                const uint8_t rg = flog.e[ev].reg;
                if (rg >= APU_EXP_VRC6 && rg < APU_EXP_VRC6 + 11)
                    vref_write((uint8_t)(rg - APU_EXP_VRC6), flog.e[ev].val);
                if (rg >= APU_EXP_VRC7 && rg < APU_EXP_VRC7 + 0x40)
                    fref_write((uint8_t)(rg - APU_EXP_VRC7), flog.e[ev].val);
                ev++;
            }
            break;
        }
    }
done:
    wav_header(wa, ns); wav_header(wx, ns); wav_header(wr, ns);
    fclose(wa); fclose(wx); fclose(wr);
    printf("%u samples, SCSP writes a frame: at most %u, mean %u\n", ns, most, total / frames);
    return 0;
}
