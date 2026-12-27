/*
 * apu.h - NES 2A03 APU (sound): pulse x2, triangle, noise, DMC.
 *
 * Used twice:
 *   - On the emulating CPU, for what the game can observe ($4015 status, length
 *     counters, frame and DMC IRQs), which is exact. Every register write is also
 *     recorded, with its cycle time, in an apu_log_t for the current frame.
 *   - On the other CPU a second apu_t gets each frame's log, and its state becomes
 *     the sound chip's settings (snd/snd_logic.c).
 */
#ifndef APU_H
#define APU_H

#include <stdint.h>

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
} apu_t;

void    apu_init(apu_t *a);
void    apu_write(apu_t *a, uint8_t reg, uint8_t val);   /* reg = addr - $4000 */
uint8_t apu_read_status(apu_t *a);                       /* $4015 read (clears frame IRQ) */
int     apu_irq(const apu_t *a);
/* CPU cycles until the APU could next raise an IRQ by itself (0 = could be
 * any time, e.g. DMC active; 0xFFFFFFFF = never). */
uint32_t apu_cycles_to_irq(const apu_t *a);

/* Advance by this many cycles. */
void    apu_run(apu_t *a, uint32_t cycles);

#endif
