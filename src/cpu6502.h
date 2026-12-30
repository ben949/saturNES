/*
 * cpu6502.h - Ricoh 2A03 (NES 6502) CPU core
 *
 * Two implementations share this interface and this state struct:
 *   cpu6502.c        portable C reference core (host and Saturn)
 *   cpu6502_sh2.sx   SH-2 assembly core (Saturn only), edited by hand
 *
 * Memory model: a 256-entry page table per direction. A non-NULL entry points
 * at the start of a 256-byte page that can be accessed directly (RAM, PRG-ROM).
 * A NULL entry falls back to the read/write callback (PPU/APU registers,
 * mapper registers, open bus).
 *
 * Requirement of the SH-2 core: pages $00 and $01 (zero page, stack) must be
 * direct-mapped, with rmap[n] == wmap[n]. This is always true on the NES.
 */
#ifndef CPU6502_H
#define CPU6502_H

#include <stdint.h>

typedef uint8_t (*cpu_read_fn)(void *ctx, uint16_t addr);
typedef void    (*cpu_write_fn)(void *ctx, uint16_t addr, uint8_t value);

/*
 * Field order matters: the SH-2 core addresses these fields with short
 * displacements from GBR (bytes: 0..15, longs: 0..76). Offsets on the SH-2 are checked
 * at compile time in cpu6502.c. Do not reorder.
 */
typedef struct cpu6502 {
    uint16_t pc;              /*  0 */
    uint8_t  a, x, y, s;      /*  2  3  4  5 */

    /* N and Z are lazy: N = n_val & 0x80, Z = (z_val == 0). Two bytes let
     * PLP/RTI restore any N/Z combination (including N=1, Z=1). */
    uint8_t  n_val, z_val;    /*  6  7 */
    uint8_t  c, v, i, d;      /*  8  9 10 11   each 0 or 1 (D stored, unused: no BCD) */

    uint8_t  nmi_pending;     /* 12  edge-triggered, set by cpu_nmi(); 2: after one more instruction */
    uint8_t  irq_line;        /* 13  level-triggered bitmask of IRQ sources */
    uint8_t  jammed;          /* 14  set by a KIL/JAM opcode */
    uint8_t  scratch;         /* 15  used internally by the SH-2 core */

    uint32_t cycles;          /* 16  total CPU cycles executed */

    cpu_read_fn   read;       /* 20 */
    cpu_write_fn  write;      /* 24 */
    void         *ctx;        /* 28 */

    /* Filled in by the SH-2 core on entry; unused by the C core. */
    uint8_t     **wmap_ptr;   /* 32 */
    void         *sh2_jt;     /* 36 */
    void         *sh2_exit;   /* 40 */
    void         *sh2_rd;     /* 44 */
    void         *sh2_wr;     /* 48 */
    void         *sh2_pack;   /* 52 */
    void         *sh2_unpack; /* 56 */
    void         *sh2_spare;  /* 60 */
    /* Code region of the SH-2 core: PC in [sh2_start, sh2_lim) is fetched
     * straight from host memory. sh2_regions[page] = first | last << 8
     * (pages with contiguous host memory); rebuilt when sh2_rdirty is set,
     * which must happen whenever rmap changes. */
    uint32_t      sh2_start;  /* 64 */
    uint32_t      sh2_lim;    /* 68 */
    uint16_t     *sh2_regions;/* 72 */
    uint8_t       sh2_rdirty; /* 76 */
    uint8_t       sh2_loop;   /* 77  set when the core stopped at a tight loop */
    uint16_t      sh2_pad;    /* 78  counts interrupts taken by cpu_run_sh2 */
    uint8_t      *sh2_nomap;  /* 80  -> noidle_map */
    uint32_t      sh2_defer;  /* 84  budget held back near a region end */
    void         *sh2_jnext;  /* 88  core: look up a translated block for PC */
    void         *sh2_jtab;   /* 92  translated block table (cpu6502_jit.c) */
    void         *sh2_jxfer;  /* 96  core: translated jump done, PC in r11 */
    void         *sh2_jloop;  /* 100 core: same, closing a tight loop */

    uint8_t      *rmap[256];  /* 104 */
    uint8_t      *wmap[256];  /* 104 + 1024 */
    uint16_t      region_tab[256];
    /* Tight loops known not to be wait loops: the SH-2 core does not stop at
     * them. [low byte of the start address] = high byte (0: none). Cleared
     * every 32 frames. */
    uint8_t       noidle_map[256];
} cpu6502_t;

/* Status register bits */
#define P_C 0x01
#define P_Z 0x02
#define P_I 0x04
#define P_D 0x08
#define P_B 0x10
#define P_U 0x20
#define P_V 0x40
#define P_N 0x80

void     cpu_init(cpu6502_t *c, cpu_read_fn rd, cpu_write_fn wr, void *ctx);
void     cpu_reset(cpu6502_t *c);           /* loads PC from $FFFC, 7 cycles */
int      cpu_step(cpu6502_t *c);            /* one instruction (or interrupt); returns cycles used */
uint32_t cpu_run(cpu6502_t *c, uint32_t n); /* run until at least n more cycles have elapsed */
void     cpu_nmi(cpu6502_t *c);
void     cpu_nmi_late(cpu6502_t *c);          /* the same, after one more instruction */
void     cpu_set_irq(cpu6502_t *c, uint8_t source_mask, int asserted);

uint8_t  cpu_get_p(const cpu6502_t *c);     /* packed P as seen by a debugger (B clear, U set) */
void     cpu_set_p(cpu6502_t *c, uint8_t p);

uint8_t  cpu_peek(cpu6502_t *c, uint16_t addr);

/* Call after changing rmap (the SH-2 core caches code regions). */
/* FDS games (cpu6502_jit.c, "code in RAM"): stores to RAM that has translated
 * code; RAM that was filled past the CPU */
void cpu_sh2_ram_write(uint32_t off, uint8_t v);
void cpu_sh2_ram_frame(void);
int cpu_sh2_ram_ahead(void);
void cpu_sh2_ram_loaded(uint32_t off, uint32_t len);
static inline void cpu_map_changed(cpu6502_t *c) { c->sh2_rdirty = 1; c->sh2_lim = 0; }

#ifdef __sh__
/* SH-2 assembly core. Same contract as cpu_run(): runs until at least n
 * cycles have elapsed and returns the number used. Interrupts are checked
 * before every instruction, exactly as cpu_run() does, but the check happens
 * in C only when one is actually possible, so it costs nothing per opcode. */
uint32_t cpu_run_sh2(cpu6502_t *c, uint32_t n);

/* Translation of ROM code to SH-2 code (cpu6502_jit.c). Call after the
 * PRG ROM is in place (and again whenever it moves). */
void cpu_sh2_jit_init(cpu6502_t *c, const uint8_t *rom, uint32_t size);
void cpu_sh2_jit_extra(int i, void *mem, uint32_t bytes);
void cpu_sh2_jit_rom2(const void *mem, uint32_t size);   /* more code to translate (bank cache) */
void cpu_sh2_jit_flush(void);
int cpu_sh2_jit_ahead(const uint8_t *host, uint32_t pc, uint32_t room, uint32_t *last);
#define JIT_SIDE_BYTES 8192u                 /* of what cpu_sh2_jit_side takes (NULL: none) */
void cpu_sh2_jit_side(void *mem);
/* slow memory for blocks made ahead, two pieces (or 0); after init, before nes_translate_ahead */
void cpu_sh2_jit_store(void *mem, uint32_t bytes, void *more, uint32_t more_bytes);
int cpu_sh2_jit_plausible(const uint8_t *h, const uint8_t *end);
uint32_t cpu_sh2_jit_oplen(uint8_t op);
void cpu_sh2_jit_forget(const void *lo, const void *hi);   /* code arena 1 or 2 (or NULL) */
extern void (*cpu_sh2_jit_purge)(void);   /* full cache purge after flush */
extern void (*cpu_sh2_jit_purge_range)(const void *addr, uint32_t bytes); /* line purge */
/* statistics: blocks translated, how often all were thrown away, the most translated in a frame */
extern uint32_t cpu_sh2_jit_blocks, cpu_sh2_jit_flushes, cpu_sh2_jit_frame_max;
/* FDS games, before cpu_sh2_jit_init: where the notes about code in RAM are (NULL: a cartridge
 * game); after it: code from address lo on never changes */
void cpu_sh2_jit_ram_code(uint8_t *mem);
void cpu_sh2_jit_fixed(uint16_t lo);
void cpu_sh2_jit_frame(uint32_t budget);  /* a new frame: so many blocks at most */
/* MMC3: where the bank select register is kept (0: another board). Set before
 * anything is translated. */
extern uint8_t *cpu_sh2_sel;
/* MMC1: where its shift register and count are (0: another board) */
extern uint8_t *cpu_sh2_m1;
/* 1: writing the bank that a $8001 register holds already does nothing (mapper 4) */
extern uint8_t cpu_sh2_same81;
/* The controllers' bytes in nes_t, from pad[0] on (nes.h) */
extern uint8_t *cpu_sh2_pads;
void nes_mmc1_prg(uint32_t v);            /* (nes.c) the fifth write to $E000 */
#endif

#endif
