/*
 * snd_shared.h - sound RAM layout shared by the SH-2 program and the 68000
 * sound driver (driver.c). Addresses are offsets into sound RAM: the 68000
 * sees them as they are, the SH-2 at 0x25A00000 + offset.
 *
 * The emulator (master SH-2) records every APU register write of an NES
 * frame with its CPU cycle (apu_log_t). At the end of the frame it copies
 * the log into the queue below. The 68000 replays the queued frames in real
 * time through its own copy of the APU's control logic (envelopes, sweeps,
 * length counters, frame sequencer) and sets the SCSP's slots: pulse 1/2 and
 * triangle play looped one-period waveforms, noise plays the NES noise
 * generator's bit sequence, and DMC samples are decoded to PCM by the SH-2.
 */
#ifndef SND_SHARED_H
#define SND_SHARED_H

#define SND_CODE        0x00000         /* driver, < 0x7000 */
#define SND_STACK_TOP   0x07FF0
#define SND_CTRL        0x08000
#define SND_QUEUE       0x08100
#define SND_QSLOTS      16
#define SND_QSLOT_BYTES 0x1010          /* header + 1024 x 4-byte entries */
#define SND_QSLOT_MAX   1020
#define SND_WAVE_N      256             /* samples per loop, pulse and triangle */
/* Wave sets: set j holds 2^j periods in the same 256 samples, so a high
 * note plays a lower SCSP pitch (OCT stays small) and switching sets never
 * moves the loop end. */
#define SND_PULSE_SETS  6
#define SND_TRI_SETS    4
/* VRC6 waves, in the space between the driver's code (< 0x1000) and its
 * stack: 16-step pulse duties 1/16..8/16 (sets 0-3: set j holds 2^j
 * periods) and the saw's 7-step staircase (sets 0-5) */
#define SND_V6PULSE     0x01000         /* 4 sets x 8 duties x 256 x 16-bit */
#define SND_V6P_SETS    4
#define SND_V6SAW       0x05002         /* 6 sets x 256 x 16-bit (and one, see SND_NOISE_S) */
#define SND_V6SAW_SETS  6
/* The VRC7's sine waves, in the same space (snd_fill_exp: no game has both
 * chips): 1024 samples a period, as the manual's MDL table counts them. The
 * modulation moves the read address up to 4 periods either way and may leave
 * the loop, so there are periods before and after the one that loops. */
#define SND_FM_N        1024
#define SND_FM_SINE     0x02800         /* 0x1000-0x47FF: 3 before, 3 after */
#define SND_FM_HALF     0x05800         /* 0x4800-0x6FFF: the sine's upper half only, 2 + 2 */
#define SND_PULSE       0x18800         /* sets x 4 duties x 2 x 256 x 16-bit */
#define SND_PULSE_N     512             /* each pulse wave twice: a slot can start
                                         * anywhere in the first and loop the second */
#define SND_TRI         0x1E800         /* sets x 256 x 16-bit */
/* The SCSP mixes a loop's last sample with the one behind it in memory, so
 * every table is followed by its first sample again. (Sets that lie one after
 * the other all begin alike: only the last one needs it.) */
#define SND_NOISE_S     0x1F002         /* 93 x 16-bit, short mode */
#define SND_NOISE_S8    0x1F100         /* 93 x 8 x 16-bit, 8x ZOH short mode */
#define SND_NOISE_L     0x20000         /* 32767 x 16-bit, long mode */
#define SND_NOISE_L8    0x30000         /* 4095 x 8 x 16-bit, 8x ZOH long mode */
#define SND_NOISE_L64   0x40000         /* 511 x 64 x 16-bit, 64x ZOH long mode */
#define SND_NOISE_S64   0x50000         /* 93 x 64 x 16-bit, 64x ZOH short mode */
#define SND_NOISE_L_N   32767
#define SND_NOISE_L8_N  (4095 * 8)
#define SND_NOISE_L64_N (511 * 64)
#define SND_NOISE_S_N   93
#define SND_NOISE_S8_N  (93 * 8)
#define SND_NOISE_S64_N (93 * 64)
#define SND_DMC         0x53000         /* decoded DMC samples, 16-bit */
#define SND_DMC_END     0x77000
/* Raw PCM ($4011 written many times a frame: Battletoads' pause music,
 * Punch-Out!!'s intro): the slave SH-2 (snd_logic.c) renders each such
 * frame's DAC levels into one chunk, played from the frame's start by two
 * slots in turn (no key-off gap) */
#define SND_PCM         0x77000         /* 16 chunks x SND_PCM_BYTES */
#define SND_PCM_CHUNKS  16
#define SND_PCM_BYTES   0x200           /* 8-bit samples */
#define SND_PCM_P       112             /* NES cycles per sample (15.98 kHz) */
#define SND_PCM_N       352             /* samples per chunk: a frame (266) + held tail */
#define SND_PCM_PITCH   0x71CC          /* SCSP pitch for 1789773 / 112 Hz */
#define SND_DSP_BUF     0x7C000         /* where the (idle) effects DSP may write */
#define SND_DMC_PAD     768             /* samples of the last level after a
                                         * one-shot: the NES's DMC holds its
                                         * level, and its 37 Hz output high pass
                                         * is what turns that hold into sound */
#define SND_DMC_SLOTS   24              /* cached decoded samples (master side);
                                         * SMB3 uses 15, and the boot margin is
                                         * small */
#define SND_DMC_16B    24000            /* samples up to this are 16-bit (the
                                         * level needs the range); longer ones
                                         * are 8-bit so every cached sample stays
                                         * well inside one 64 KB line */
/* SCSP slots the logic sets (pulse x2, triangle, noise, 4 DMC). The 68000
 * driver checks writes against the same number. */
#define SND_NSLOT       25              /* + VRC6 / MMC5 (slots 8-10), raw PCM (11-12),
                                         * VRC7 (13-18 modulators, 19-24 carriers) */
/* NES cycles per DMC output bit, by rate (NTSC). One list: the master uses
 * it for the sample decode, the 68000 logic for timing. */
#define SND_DMC_CYCLES  428, 380, 340, 320, 286, 254, 226, 214, \
                        190, 160, 142, 128, 106, 84, 72, 54

/* control block at SND_CTRL (16-bit words) */
#define SC_HEAD         0x00            /* SH-2: frames queued (counter) */
#define SC_TAIL         0x02            /* 68000: frames taken (counter) */
#define SC_CMD          0x04            /* SH-2 1 = reset; 68000 2 = done; SH-2 0 = go */
#define SC_WAITS        0x06            /* 68000: times it ran out of frames */
#define SC_TICKS        0x08            /* 68000: alive counter */
#define SC_FLAGS        0x0A            /* SH-2: bit 0 = the sample at LEA is played (0 on a real SCSP) */
#define SC_STAGE        0x0C            /* 68000: how far start-up got (diagnostics) */
#define SC_LOOPS        0x0E            /* 68000: main loop counter (diagnostics) */
#define SC_BUSY         0x30            /* 68000: busiest share of time in the last second, % */
#define SC_TMO          0x32            /* 68000: key offs not seen in time (counter) */
#define SC_FMADJ        0x34            /* 68000: added to MDL (FM depth), 0 or 1: measured at start-up */
#define SC_FMRAW        0x36            /* 68000: what it measured (words at MDL 9: 512 as in the manual) */

/* One queued frame (made by snd_logic.c on the slave SH-2): u16 cycles,
 * u16 count, then count x { u16 t (NES cycles into the frame), u16 code,
 * u16 value }: code < 0x400 = SCSP register (slot * 0x20 + offset) to
 * write, SND_CMD_WAIT = wait until slot <value> has seen its key off (if it
 * does not, the slot's writes up to its next key on are skipped). */
#define SND_CMD_WAIT    0xFFFE
#define SND_QCMD_MAX    ((SND_QSLOT_BYTES - 4) / 6)
/* Log "registers" that start a DMC sample, written by the master just
 * before the $4015 write that starts it: the decoded sample's sound RAM
 * address >> 4 (high, low byte) and its length in samples (high, low
 * byte); the last one starts it. The sample travels with the log, so it
 * stays right however long the log waits to be played. */
#define SND_PSEUDO_DMC  0x18            /* 0x18..0x1B */
/* and the DAC level: its mean while the sample plays, and what it leaves behind (the
 * DMC's level turns the triangle and noise down) */
#define SND_PSEUDO_LVL  0x1C            /* 0x1C, 0x1D */


/* The DMC's DAC level as a 16-bit sample value (the NES mixer's curve with the
 * triangle at its mean, centred on level 64; its scale: gen_tables.py's U): the
 * master's DMC decode and the slave's raw PCM */
static const short snd_dac_tab[128] = {
        -13153, -12896, -12640, -12386, -12135, -11885, -11638, -11392,
        -11148, -10906, -10666, -10428, -10192,  -9958,  -9725,  -9494,
         -9265,  -9038,  -8812,  -8588,  -8366,  -8145,  -7926,  -7709,
         -7493,  -7279,  -7066,  -6855,  -6646,  -6438,  -6231,  -6026,
         -5822,  -5620,  -5420,  -5220,  -5023,  -4826,  -4631,  -4437,
         -4245,  -4054,  -3864,  -3676,  -3489,  -3303,  -3119,  -2935,
         -2753,  -2573,  -2393,  -2215,  -2037,  -1861,  -1687,  -1513,
         -1340,  -1169,   -999,   -829,   -661,   -494,   -329,   -164,
             0,    163,    324,    485,    645,    803,    961,   1117,
          1273,   1428,   1581,   1734,   1886,   2037,   2187,   2336,
          2484,   2631,   2777,   2923,   3067,   3211,   3354,   3496,
          3637,   3777,   3917,   4055,   4193,   4330,   4466,   4602,
          4736,   4870,   5003,   5135,   5267,   5397,   5527,   5657,
          5785,   5913,   6040,   6166,   6292,   6417,   6541,   6665,
          6788,   6910,   7031,   7152,   7272,   7392,   7510,   7629,
          7746,   7863,   7979,   8095,   8210,   8324,   8438,   8551,
};

/* Fill the wave tables; put(offset, value) writes one 16-bit word. */
static void snd_fill_waves(void (*put)(unsigned long, unsigned short))
{
    static const unsigned char duty[4][8] = {
        { 0, 1, 0, 0, 0, 0, 0, 0 }, { 0, 1, 1, 0, 0, 0, 0, 0 },
        { 0, 1, 1, 1, 1, 0, 0, 0 }, { 1, 0, 0, 1, 1, 1, 1, 1 },
    };
    static const short tri[16] = { -5378, -4540, -3723, -2924, -2144, -1382, -637, 91,
                                   803, 1500, 2181, 2848, 3501, 4140, 4765, 5378 };
    unsigned long i, j, d, s, k, at;
    /* pulse: 8 steps (level: pulse_tl). As on the NES the output goes from 0 to the volume,
     * so a note's start, end and envelope move its mean too (heard as a soft thump). The
     * noise does the same downwards, which leaves room for both. */
    for (j = 0; j < SND_PULSE_SETS; j++)
        for (d = 0; d < 4; d++)
            for (i = 0; i < SND_PULSE_N; i++)
                put(SND_PULSE + ((j * 4 + d) * SND_PULSE_N + i) * 2,
                    (unsigned short)(duty[d][((i << j) & 255) >> 5] ? 7230 : 0));
    /* triangle: 32 steps (15..0..15) on the mixer's curve. It starts in the middle (7, 6 .. 0, 0 .. 15,
     * 15 .. 8): a note starts there after a silence (snd_logic.c), so it starts without a step. */
    for (j = 0; j < SND_TRI_SETS; j++)
        for (i = 0; i <= SND_WAVE_N; i++) {
            int v;
            k = ((i << j) & 255) >> 3;
            k = (k + 8) & 31;
            v = (k < 16) ? (int)(15 - k) : (int)(k - 16);
            put(SND_TRI + (j * SND_WAVE_N + i) * 2, (unsigned short)tri[v]);
        }
    /* noise: the 15-bit generator's output, long and short mode.
     * The 8x ZOH tables repeat each LFSR step 8 times so SCSP linear
     * interpolation does not low-pass medium/low noise rates (idx 5..15). */
    for (k = 0; k < 2; k++) {
        const unsigned long n = k ? SND_NOISE_S_N : SND_NOISE_L_N;
        const unsigned long n8 = k ? SND_NOISE_S_N : 4095u;
        const unsigned long n64 = k ? SND_NOISE_S_N : 511u;
        const unsigned long tap = k ? 6 : 1;
        /* The short mode's 93 steps depend on where the generator was: of the 352 cycles 320
         * have 48 ones, and 0x2CC is one with their mean spectrum. (From 1, the power-on
         * value, it is the only one with 16.) */
        for (s = k ? 0x2CCu : 1u, i = 0; i < n; i++) {
            const unsigned short v = (unsigned short)((s & 1) ? 0 : -7000);
            put((k ? SND_NOISE_S : SND_NOISE_L) + i * 2, v);
            if (i < n8) {
                unsigned long r;
                at = (k ? SND_NOISE_S8 : SND_NOISE_L8) + i * 16;
                for (r = 0; r < 8; r++)
                    put(at + r * 2, v);
            }
            if (i < n64) {
                unsigned long r;
                at = (k ? SND_NOISE_S64 : SND_NOISE_L64) + i * 128;
                for (r = 0; r < 64; r++)
                    put(at + r * 2, v);
            }
            s = (s >> 1) | ((((s >> 0) ^ (s >> tap)) & 1) << 14);
        }
        s = k ? (0x2CCu & 1u) : 1u;       /* (the first step again) */
        s = (unsigned short)(s ? 0 : -7000);
        put((k ? SND_NOISE_S : SND_NOISE_L) + n * 2, (unsigned short)s);
        put((k ? SND_NOISE_S8 : SND_NOISE_L8) + n8 * 16, (unsigned short)s);
        put((k ? SND_NOISE_S64 : SND_NOISE_L64) + n64 * 128, (unsigned short)s);
    }
}

/* The waves of the game's extra sound chip (they share one place): the
 * VRC7's sines, or the VRC6's pulses and saw. Done when a game starts. */
static void snd_fill_exp(void (*put)(unsigned long, unsigned short), int vrc7)
{
    /* a quarter of a sine, between the steps as in the chip */
    static const short quarter[256] = {
          101,   302,   503,   704,   905,  1106,  1307,  1507,  1708,  1909,  2110,  2310,
         2511,  2711,  2911,  3112,  3312,  3512,  3712,  3911,  4111,  4310,  4509,  4708,
         4907,  5106,  5305,  5503,  5701,  5899,  6096,  6294,  6491,  6688,  6885,  7081,
         7277,  7473,  7669,  7864,  8059,  8254,  8448,  8642,  8836,  9030,  9223,  9416,
         9608,  9800,  9992, 10183, 10374, 10564, 10754, 10944, 11133, 11322, 11511, 11699,
        11886, 12074, 12260, 12446, 12632, 12817, 13002, 13187, 13370, 13554, 13736, 13919,
        14101, 14282, 14462, 14643, 14822, 15001, 15180, 15358, 15535, 15712, 15888, 16063,
        16238, 16413, 16586, 16759, 16932, 17104, 17275, 17445, 17615, 17784, 17953, 18121,
        18288, 18454, 18620, 18785, 18950, 19113, 19276, 19438, 19600, 19761, 19921, 20080,
        20238, 20396, 20553, 20709, 20865, 21019, 21173, 21326, 21479, 21630, 21781, 21930,
        22079, 22227, 22375, 22521, 22667, 22812, 22956, 23099, 23241, 23382, 23522, 23662,
        23801, 23938, 24075, 24211, 24346, 24480, 24613, 24746, 24877, 25007, 25137, 25265,
        25393, 25519, 25645, 25770, 25893, 26016, 26138, 26259, 26378, 26497, 26615, 26732,
        26848, 26962, 27076, 27189, 27300, 27411, 27521, 27629, 27737, 27843, 27949, 28053,
        28157, 28259, 28360, 28460, 28560, 28658, 28755, 28850, 28945, 29039, 29131, 29223,
        29313, 29403, 29491, 29578, 29664, 29749, 29832, 29915, 29997, 30077, 30156, 30234,
        30311, 30387, 30462, 30535, 30607, 30679, 30749, 30818, 30885, 30952, 31017, 31082,
        31145, 31206, 31267, 31327, 31385, 31442, 31498, 31553, 31607, 31659, 31710, 31760,
        31809, 31857, 31903, 31949, 31993, 32036, 32077, 32118, 32157, 32195, 32232, 32267,
        32302, 32335, 32367, 32397, 32427, 32455, 32482, 32508, 32533, 32556, 32578, 32599,
        32619, 32637, 32655, 32671, 32685, 32699, 32711, 32722, 32732, 32741, 32748, 32755,
        32759, 32763, 32766, 32767,
    };
    unsigned long i, j, d, k;
    if (vrc7) {
        for (i = 0; i < SND_FM_N; i++) {
            const int v = quarter[(i & 256) ? 255 - (i & 255) : (i & 255)];
            for (j = 0; j < 7; j++)
                put(SND_FM_SINE + (i + j * SND_FM_N) * 2 - 3 * SND_FM_N * 2, (unsigned short)(short)((i & 512) ? -v : v));
            for (j = 0; j < 5; j++)
                put(SND_FM_HALF + (i + j * SND_FM_N) * 2 - 2 * SND_FM_N * 2, (unsigned short)(short)((i & 512) ? 0 : v));
        }
        return;
    }
    /* VRC6 pulse: 16 steps counting 15 down to 0, high while the step is
     * <= D (duty D+1 of 16); same level per volume step as the 2A03's, upside down (nesdev
     * wiki), so this and the saw go from 0 down */
    for (j = 0; j < SND_V6P_SETS; j++)
        for (d = 0; d < 8; d++)
            for (i = 0; i <= SND_WAVE_N; i++)
                put(SND_V6PULSE + ((j * 8 + d) * SND_WAVE_N + i) * 2,
                    (unsigned short)((15 - (((i << j) & 255) >> 4)) <= d ? -7230 : 0));
    /* VRC6 saw: the accumulator after k of its 7 steps holds k x A (output
     * its top 5 bits): a staircase of 7 steps; full scale here is A = 42
     * (6 x 42 / 8 = 31.5 volume steps, 15183 peak to peak at 482 a step) */
    for (j = 0; j < SND_V6SAW_SETS; j++)
        for (i = 0; i <= SND_WAVE_N; i++) {
            k = ((((i << j) & 255) * 7) >> 8);
            put(SND_V6SAW + (j * SND_WAVE_N + i) * 2,
                (unsigned short)(short)(-(long)k * 7591 / 3));
        }
}

#endif
