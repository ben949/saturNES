/*
 * nes.h - the NES machine: CPU + PPU + memory map + controllers.
 * Portable C: the same code runs on the host (tests) and on the Saturn.
 */
#ifndef NES_H
#define NES_H

#include <stdint.h>
#include "cpu6502.h"
#include "ppu.h"
#include "apu.h"

/* Controller bits (NES order) */
#define NES_A      0x01
#define NES_B      0x02
#define NES_SELECT 0x04
#define NES_START  0x08
#define NES_UP     0x10
#define NES_DOWN   0x20
#define NES_LEFT   0x40
#define NES_RIGHT  0x80

#define MAPPER_IRQ_SOURCE 0x04       /* bit in cpu6502_t.irq_line (MMC3) */

typedef struct nes nes_t;

/* Famicom Disk System (nes.c / fds.h). The disk sides are kept as the drive
 * sees them: gaps, the $80 mark, each block and its CRC (an .fds file has
 * neither gaps nor CRCs). */
#define FDS_MAX_SIDES   8
#define FDS_BIOS_BYTES  0x2000u
#define FDS_MEM_BYTES   0x10500u        /* 32 KB RAM ($6000-$DFFF), the BIOS ($E000-$FFFF), then the
                                        * translator's notes about the RAM (cpu6502_jit.c) */
#define DISK_IRQ_SOURCE 0x08           /* bit in cpu6502_t.irq_line: the disk's byte IRQ */
typedef struct {
    uint8_t *side[FDS_MAX_SIDES];      /* the sides, as the drive sees them */
    uint32_t side_len[FDS_MAX_SIDES];
    const uint8_t *file;               /* the .fds file's sides (stays in memory: what a game changed) */
    uint32_t id;                       /* the file's CRC (set by the frontend; saved changes name it) */
    uint8_t  dirty[FDS_MAX_SIDES][32]; /* parts of 512 bytes of each side written to (bits) */
    uint32_t env_at;                   /* sound: the envelopes' gains are worked out up to here */
    uint32_t env_t[2];                 /* and cycles since their last step */
    uint32_t pad;                      /* (`pos` stays a multiple of 8 from here on every host) */
    /* from here on: in save states (keep it as it is: older states) */
    uint32_t pos;                      /* the head: byte of the side under it */
    uint32_t next_at;                  /* next byte under the head (starting: when it is ready) */
    uint32_t t_at;                     /* the timer IRQ: when the counter reaches 0 */
    uint16_t reload, crc;
    uint8_t  nsides, cur;              /* cur: the side in the drive (0xFF: none) */
    uint8_t  io, tctrl, ctrl, stat;    /* $4023, $4022, $4025, $4030 */
    uint8_t  rdata, wdata, ext;        /* $4031, $4024, $4026 */
    uint8_t  drive;                    /* FDS_STOP, FDS_SPIN, FDS_RUN, FDS_END */
    uint8_t  sync;                     /* reading: 0 looking for the mark, 1 in a block */
    uint8_t  zrun;                     /* zero bytes just passed (a gap) */
    uint8_t  crc_left;                 /* writing: CRC bytes still to write */
    uint8_t  written;                  /* sides written since the last save (bits) */
    uint8_t  swap, swap_next, swap_left; /* changing sides: 1 asked for, 2 out; the next one; frames */
    uint8_t  next_r;                   /* next_at: thirds of a cycle */
    uint8_t  patched;                  /* the BIOS asks for bytes at once (fds.h, fds_patch) */
    uint8_t  hold;                     /* the drive waits for the BIOS (after a fast byte) */
    uint8_t  more;                     /* $40F2: there is more of the file */
    uint8_t  sreg[0x60];               /* sound: $4040-$408A as written; then the modulator's
                                        * 32 steps, two in a byte, where the next goes, and
                                        * the envelopes' gains now (and FDS_GAINS) */
} fds_t;
struct nes {
    cpu6502_t cpu;
    ppu_t     ppu;
    apu_t     apu;             /* CPU-side APU: status, IRQs; logs writes */
    apu_log_t *alog;           /* this frame's APU write log (set by the frontend) */
    uint32_t  apu_time;        /* CPU cycle the APU has been run up to */
    uint32_t  audio_start;     /* CPU cycle at which this frame's log starts */

    /* What nearly every bus access and run looks at, side by side (a few cache
     * lines instead of a dozen) */
    uint32_t  next_boundary __attribute__((aligned(16)));   /* next line boundary to process, 0-240 */
    uint32_t  next_at;         /* its CPU cycle (far away: none left) */
    uint32_t  b_base;          /* CPU cycle of line boundary b this frame: */
    const int16_t *b_off;      /* b_base + b_off[b], b 0-240 */
    uint32_t  cycle_base;      /* CPU cycle count at the start of this frame */
    uint32_t  dot_rem;         /* leftover PPU dots (0-2) */
    uint32_t  apu_irq_at;      /* CPU cycle at which an APU IRQ could next be due */
    uint32_t  mapper_irq_at;   /* CPU cycle of the next mapper IRQ (if any) */
    void    (*mwrite)(struct nes *n, uint16_t a, uint8_t v);  /* $8000-$FFFF writes */
    uint32_t  hit_at;          /* CPU cycle of a pending sprite 0 hit */
    uint8_t   hit_pending;
    uint8_t   latch_chr;       /* MMC2/4: CHR follows the PPU's tile fetches */
    uint8_t   m3irq;           /* the MMC3 scanline counter runs (mapper 4, or a board in MMC3 mode) */
    uint8_t   irq_timer;       /* the mapper IRQ is a CPU-cycle timer (FME-7, VRC4) */
    uint8_t   eol_done;        /* the line in progress had its end-of-line
                                * scroll update early (a PPU write after dot 256) */
    uint8_t   jy;              /* J.Y. Company ASIC (90, 209, 211) */
    uint8_t   sub_mapper;      /* NES 2.0 submapper (0 otherwise) */
    uint32_t  chr_at;          /* CPU cycle of the last CHR bank switch */
    int       mapper;
    const uint8_t *prg;
    uint32_t  prg16_mask, prg8_mask, chr1k_mask;
    const uint8_t *chr;


    uint8_t   rng_loop;      /* the game may use the $C7E1 random loop (see nes.c) */
    uint8_t   tile_loop;     /* the game may use the $0795 tile loop in RAM (see nes.c) */
    uint8_t   ram[0x800] __attribute__((aligned(16)));   /* (ppu_oam_dma copies whole words) */
    uint8_t  *ram_p;           /* where the 2 KB RAM is in use (ram, or moved) */
    /* PRG bank cache (8 KB banks of a big PRG kept in fast memory) */
    uint8_t  *bank_buf;
    /* pinned PRG: 8 KB banks [pin_first, pin_first + pin_count) copied to
     * pin_buf (fast memory) for good; other banks run from prg */
    uint8_t  *pin_buf;
    uint32_t  pin_first, pin_count;
    uint32_t  bank_slots, bank_tick;
    int8_t    bank_slot_of[64];
    uint8_t   slot_bank[32];
    uint32_t  slot_used[32];
    uint8_t   wram[0x2000];
    uint8_t   chr_ram[0x2000];

    uint32_t  prg_size;
    uint32_t  chr_size;
    int       battery;         /* save RAM at $6000-$7FFF is battery-backed */
    int       mirroring;       /* from the header (PPU_MIRROR_*) */
    uint8_t   nina;            /* mapper 34 is NINA-001 (registers at $7FFD-F) */

    /* mapper state */
    struct {
        uint8_t  shift, count;
        uint8_t  ctrl, chr0, chr1, prg;
        uint32_t last_write;   /* MMC1 ignores writes on consecutive cycles */
    } mmc1;
    struct {
        uint8_t  select, r[8];
        uint8_t  latch, counter, reload, enabled;
        uint8_t  next;         /* next scanline clock of this frame (0-240) */
        uint8_t  four_screen;
    } mmc3;
    /* Sunsoft FME-7, Konami VRC2/VRC4, MMC2/MMC4 (saved with states only
     * for those mappers) */
    struct {
        uint8_t  r[16];        /* FME-7: command values; MMC2: $B000-$E000 banks */
        uint8_t  cmd;          /* FME-7: command selected */
        uint8_t  prg[2];       /* VRC: PRG registers */
        uint8_t  mode;         /* VRC4: $9002 (bit 1: PRG swap) */
        uint8_t  chr_lo[8], chr_hi[8];   /* VRC: CHR bank halves */
        uint8_t  latch[2];     /* MMC2/4: 0xFD / 0xFE, per pattern table */
        uint8_t  irq_ctrl;     /* FME-7: command D; VRC4: $F002 */
        uint8_t  irq_latch, irq_count, irq_pad;   /* VRC4 */
        uint16_t count16;      /* FME-7 counter at t0 */
        int16_t  presc;        /* VRC4 prescaler at t0 */
        uint32_t t0;           /* CPU cycle the counters were brought up to */
    } mx;
    uint8_t   vrc;             /* VRC: 2 or 4 */
    uint16_t  mlast;           /* one-register boards: the last value written (0xFFFF: none) */
    uint8_t   m2pre[2];        /* MMC2/4: bank (0 FD, 1 FE) the next line's tiles 0-1 were fetched with */
    uint8_t   m2set;           /* MMC2/4: current bank set in the snapshot */
    uint8_t   m2remap, m2mset; uint32_t m2fe[2];   /* MMC2/4: this line's results */
    uint8_t   m2spr, m2oam, m2spr_max, m2trig_n, m2steady; /* MMC2/4 state */
    uint8_t   m2trig[64];      /* OAM indices of sprites with tile >= min_tile */
    uint32_t  m2spr_line[8];   /* 240-bit mask of scanlines with $FA/$FC-$FF sprites */
    uint32_t  m2spr_at;        /* the next of those lines (255: none) */
    uint32_t  m2nt_ver, m2phys, m2nt_row[PPU_NT_PAGES]; /* per-row bitmask of $FD/$FE tiles in CIRAM */
    struct m2row { uint32_t key, fe[2]; uint8_t end, pre[2]; } m2row[64]; /* kept line results: [row * 2 + (its last line)] */
    /* MMC3: CPU cycle of scanline clock k this frame: m3_base + m3_off[k] (the
     * lines' lengths, nes.c's line_off_tab), and m3_last for the last (240) */
    uint32_t  m3_base, m3_last;
    const int16_t *m3_off;

    uint8_t   pad[2];          /* current button state, set by the frontend */
    uint8_t   pad_shift[2];
    uint8_t   pad_strobe;
    uint8_t   mic;             /* noise at the second pad's microphone (disk games: set by the frontend) */

    /* Called at the start of vblank, once the frame snapshot (ppu.snap) and
     * the APU log (alog) are complete. The frontend draws it (or hands it to another CPU) and may
     * point ppu.snap at a different buffer for the next frame. */
    void    (*on_frame)(struct nes *n);
    /* Called when a $4015 write starts a DMC sample (before the write is
     * logged); the frontend may add its own entries to alog. */
    void    (*on_dmc_start)(struct nes *n);
    void     *user;

    /* lazy scanline state (see nes.c) */
    uint8_t   dac_writes;      /* $4011 writes (counter, for the frontend) */
    uint16_t  dmc_cut;         /* bytes that a sample had left when $4015 stopped it (0: it was not) */

    uint32_t  frame;
    uint32_t  idle_skipped;    /* statistics: CPU cycles skipped in wait loops */
    int32_t   ntrom[2];        /* J.Y.: CHR bank in nametable page 2 / 3 (-1: none; not saved) */
    uint8_t   huang8k;         /* 116: MMC1 mode PRG value in 8 KB units */
    uint8_t   m3nec;           /* MMC3 by NEC: no IRQ from a latch of 0 */
    uint8_t   firehawk;        /* 71: $9000 picks the one-screen page */
    uint8_t   eeprom;          /* 16, 159: serial EEPROM (1 X24C01, 2 24C02; 0 none) */
    union {
        struct { uint8_t sel, reg[0x40]; } v7;   /* 85: the FM chip's registers (saved with its states only) */
        uint8_t  n163[128];    /* 19: the chip's own RAM (likewise) */
    };
    uint8_t   bd;              /* a board of boards.h */
    uint8_t   n163_bat, n163_told;
    uint16_t  m3_dot;          /* PPU dot m3_at was worked out for (0: not) */
    uint16_t  chr_outer;       /* 1 KB CHR pages added to every bank (116's CHR A18) */
    /* MMC5 and the Famicom Disk System never run together: one place */
    union {
    /* MMC5 (saved with its states only) */
    struct {
        uint8_t  prg_mode, chr_mode, exram_mode, nt, fill_tile, fill_color;
        uint8_t  prg[5];       /* $5113-$5117 */
        uint8_t  upper;        /* $5130 */
        uint16_t chr_a[8], chr_b[4];   /* $5120-$512B, with $5130's bits */
        uint8_t  irq_target, irq_en, irq_pending, mul[2], pad[3];
        uint8_t  exram[1024];  /* $5C00-$5FFF (also nametable page 2) */
    } m5;
    fds_t     fds;             /* the Famicom Disk System (mapper 20; fds.h) */
    };
    /* Hummer Team / J.Y. Company boards (saved with states of these only) */
    struct {
        uint8_t  mode116;      /* 116: $4100 (bits 0-1: 0 VRC2, 1 MMC3, 2-3 MMC1; bit 7: CHR A18) */
        uint8_t  mir116[2];    /* 116: last mirroring written in VRC2 / MMC3 mode */
        uint8_t  jy_prg[4], jy_chr_lo[8], jy_chr_hi[8], jy_nt[8];
        uint8_t  jy_d[4];      /* $D000-$D003 */
        uint8_t  jy_irq_on, jy_irq_mode, jy_pre, jy_cnt, jy_xor, jy_counting;
        uint8_t  jy_mul[2], jy_acc, jy_test, jy_next, jy_pad;
        uint32_t jy_t0;        /* CPU cycle the M2 prescaler was brought up to */
    } x2;
};

/* The 1 KB CHR ROM page a bank number selects. chr1k_mask covers the page
 * count rounded up to a power of two; in a ROM of another size (120 KB in some
 * hacks) the pages past its end are the first ones again. Only for
 * boards with CHR ROM (chr_size not 0). */
static inline uint32_t nes_chr_page(const nes_t *n, uint32_t page)
{
    const uint32_t pages = n->chr_size / 0x400u;
    page &= n->chr1k_mask;
    return page < pages ? page : page - pages;
}

/* Returns 0 on success, or a negative error (bad header, unsupported mapper).
 * pool: decoded pattern pages for the PPU (32+ recommended, 64 for games that
 * switch graphics banks often). */
int  nes_load(nes_t *n, const uint8_t *rom, uint32_t size, ppu_page_t *pool, int32_t pool_count);
/* An FDS disk (an .fds file, with or without its 16-byte header). mem:
 * FDS_MEM_BYTES (fast memory) with the BIOS at + 0x8000 already; work:
 * room for the sides as the drive sees them (fds_work_bytes). Returns 0, or
 * negative: -1 not a disk, -2 too many sides, -3 work too small. */
int  nes_load_fds(nes_t *n, const uint8_t *disk, uint32_t size, uint8_t *mem,
                  uint8_t *work, uint32_t work_size, ppu_page_t *pool, int32_t pool_count);
uint32_t fds_work_bytes(const uint8_t *disk, uint32_t size);   /* 0: not a disk */
int      fds_is_disk(const uint8_t *data, uint32_t size);
/* The next side of the disk (0: it has only one). nes_fds_frame, once a frame
 * of an FDS game, does it: 1 the disk came out, 2 + k side k went in, else 0. */
int      nes_fds_switch(nes_t *n);
int      nes_fds_frame(nes_t *n);
/* What the game wrote to its disk, as the bytes that differ from the .fds
 * file (which must still be where nes_load_fds got it). _changes: returns the
 * length, 0 if more than max. _apply: puts them back; 0 if they are valid and
 * of this disk. _unsaved: written since fds.written was cleared, and the drive
 * has stopped. */
uint32_t nes_fds_changes(const nes_t *n, uint8_t *out, uint32_t max);
int      nes_fds_apply(nes_t *n, const uint8_t *in, uint32_t len);
int      nes_fds_unsaved(const nes_t *n);
int  nes_mapper_supported(int mapper);
/* Right after nes_load: use a copy of the PRG ROM at another address (for
 * example in faster memory). */
void nes_relocate_ram(nes_t *n, uint8_t *mem);
void nes_bank_cache(nes_t *n, uint8_t *buf, uint32_t slots);
/* Keep the last `bytes` of PRG (a multiple of 8 KB: the banks most
 * mappers keep fixed) in `buf` for good. */
int      nes_pin_useful(const nes_t *n);      /* 0: no fixed bank to pin (32 KB boards) */
void nes_pin_prg(nes_t *n, uint8_t *buf, uint32_t bytes);
void nes_relocate_prg(nes_t *n, const uint8_t *prg);
void nes_reset(nes_t *n);
/* nes_run_frame in two halves: lines 0-239 up to the start of line 240 (the
 * frame is complete: on_frame), then vblank and the pre-render line. A
 * frontend can read the pad between them and run bottom then top, so that
 * the game sees the newest buttons at its vblank (NMI) and the frame that
 * shows their effect is finished one frame sooner. */
void nes_run_frame_top(nes_t *n, uint8_t *fb, uint32_t pitch);
void nes_run_frame_bottom(nes_t *n);

/* Save states: the whole machine as plain data (same build, same game).
 * Call between frames. nes_state_load returns 0 if the data was a state
 * and has been put back. Disk games: up to NES_STATE_MAX_FDS bytes (0 returned:
 * the disk has changed too much to fit). */
#define NES_STATE_MAX 0x6400
#define NES_STATE_MAX_FDS 0xFFFF
uint32_t nes_state_save(const nes_t *n, uint8_t *out);
/* $2005 (r = 5) or $2006 (r = 6) written (also called by the SH-2 core) */
void     nes_scroll_write(nes_t *n, uint32_t r, uint8_t v);
int      nes_state_load(nes_t *n, const uint8_t *in, uint32_t len);

/* Emulates one frame. n->ppu.snap must point at a ppu_frame_t.
 * If fb is non-NULL the frame is drawn into it at the start of vblank
 * (240 lines, pitch bytes apart, PPU_LINE_BYTES each; see ppu.h); then
 * n->on_frame, if set, is called. */
void nes_run_frame(nes_t *n, uint8_t *fb, uint32_t pitch);

/* Standard NES palette as 0xRRGGBB. */
extern const uint32_t *const nes_palette_rgb;   /* 0xRRGGBB, emphasis off */

#endif
