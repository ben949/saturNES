/*
 * apu.h - NES 2A03 APU (sound): pulse x2, triangle, noise, DMC.
 *
 * One implementation, used twice:
 *   - On the emulating CPU, without sound output, so the parts the game can
 *     observe ($4015 status, length counters, frame and DMC IRQs) are exact.
 *     Every register write is also recorded, with its cycle time, in an
 *     apu_log_t for the current frame.
 *   - On the drawing CPU (Saturn slave SH-2), a second apu_t replays each
 *     frame's log and produces 16-bit PCM samples.
 * Both instances see the same writes at the same cycles, so they stay in step.
 */
#ifndef APU_H
#define APU_H

#include <stdint.h>

#define APU_SAMPLE_RATE  22050
#define APU_LOG_MAX      1024
#define APU_IRQ_SOURCE   0x02          /* bit used in cpu6502_t.irq_line */
/* Expansion sound in the APU log (reg codes the APU itself ignores):
 * VRC6 $9000-$9003, $A000-$A002 at +0-+3, +4-+6; $B000-$B002 at +8-+10;
 * MMC5 $5000-$5007 at +0-+7, $5010 +8, $5011 +9, $5015 +10. */
#define APU_EXP_VRC6     0x20
#define APU_EXP_MMC5     0x30
/* VRC7: its 64 internal registers, and the sound reset ($E000 bit 6) */
#define APU_EXP_VRC7     0x40
#define APU_EXP_VRC7_RST 0x80
/* Namco 163: which submapper (bits 0-3) and sound off (bit 7); while it is the
 * chip in use, codes $80-$FF are writes to its 128 bytes */
#define APU_EXP_N163     0x3F
/* Famicom Disk System: while it is the chip in use, codes $80-$CA are writes to
 * $4040-$408A */
#define APU_EXP_FDS      0x3E

typedef struct apu_log {
    uint32_t cycles;                   /* length of this frame in CPU cycles */
    uint32_t count;
    struct {
        uint16_t t;                    /* CPU cycles from the start of the frame */
        uint8_t  reg;                  /* $4000 + reg */
        uint8_t  val;
    } e[APU_LOG_MAX];
} apu_log_t;

typedef struct apu_env {
    uint8_t start, divider, decay, loop, constant, param;
} apu_env_t;

typedef struct apu {
    struct {
        uint8_t  enabled, duty, seq, length, halt;
        apu_env_t env;
        uint16_t period;
        uint32_t timer;
        uint8_t  sweep_en, sweep_period, sweep_neg, sweep_shift, sweep_div, sweep_reload;
        uint8_t  muted;                /* cached: period < 8 or sweep target > $7FF */
    } pulse[2];
    struct {
        uint8_t  enabled, length, control, lin_reload, lin_counter, lin_flag, step;
        uint16_t period;
        uint32_t timer;
    } tri;
    struct {
        uint8_t  enabled, length, halt, mode;
        apu_env_t env;
        uint16_t period, shift;
        uint32_t timer;
    } noise;
    struct {
        uint8_t  irq_en, loop, rate, output, buffer, buffer_full, shift, bits, silence;
        uint16_t addr, cur_addr, length, remaining;
        uint32_t timer;
    } dmc;

    uint8_t  fc_mode5, fc_inhibit, irq_frame, irq_dmc;
    uint32_t fc_cycle;                 /* cycles since the frame counter was reset */
    uint32_t fc_next_at;               /* fc_cycle of the next sequencer event */

    /* DMC sample reads (synth instance only): CPU page table, NULL = no reads */
    uint8_t *const *mem;

    /* synthesis state */
    uint32_t frac;                     /* 16.16 cycles into the current sample */
    int32_t  acc;                      /* weighted level x cycles for the sample */
    uint32_t acc_cycles;
    int32_t  hp_x, hp_y;               /* DC-removing high-pass filter */
} apu_t;

void    apu_init(apu_t *a);
void    apu_write(apu_t *a, uint8_t reg, uint8_t val);   /* reg = addr - $4000 */
uint8_t apu_read_status(apu_t *a);                       /* $4015 read (clears frame IRQ) */
int     apu_irq(const apu_t *a);
int     apu_irq_possible(const apu_t *a);   /* could an IRQ be raised without a register access? */
/* CPU cycles until the APU could next raise an IRQ by itself (0 = could be
 * any time, e.g. DMC active; 0xFFFFFFFF = never). */
uint32_t apu_cycles_to_irq(const apu_t *a);

/* Advance without producing sound (emulating CPU). */
void    apu_run(apu_t *a, uint32_t cycles);

/* Replay one frame's log, appending samples to out (at most max).
 * Returns the number of samples written. */
uint32_t apu_synth_frame(apu_t *a, const apu_log_t *log, int16_t *out, uint32_t max);

#endif
