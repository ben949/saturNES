/*
 * main.c - Saturn frontend for the NES emulator (Yaul).
 *
 * CPU split:
 *   master SH-2  6502 emulation, PPU bookkeeping, input, display control
 *   slave SH-2   draws each finished frame from its snapshot (src/ppu.h)
 *
 * Frame pipeline (driven by hardware events, so frames reach the screen at
 * an even rate regardless of what the master is doing):
 *   1. At the start of NES vblank the master has a complete snapshot of the
 *      frame; it hands the snapshot to the slave and keeps emulating.
 *   2. The slave draws the frame into a work-RAM framebuffer (one byte per
 *      pixel), then starts an SCU DMA that copies it and its fine-X table into
 *      a free VDP2 bitmap bank (3 banks: shown, ready, being filled).
 *   3. The DMA-end interrupt marks that bank ready.
 *   4. The vblank-in interrupt switches NBG0 to the newest ready bank by
 *      writing the VDP2 registers directly, and loads that frame's colours
 *      into CRAM 32-63. The line scroll table applies fine X and centres the
 *      256-pixel picture in the 320-pixel screen.
 *
 * Sound: the master logs APU register writes per frame (src/apu.h) and
 * queues each frame's log in sound RAM. The Saturn's sound CPU (68000) runs
 * snd/driver.c, which replays the logs in real time and plays the NES
 * channels on the sound chip's own voices (see snd/snd_shared.h). Neither
 * SH-2 computes any sound samples.
 *
 * Boot shows a game list read from GAMES.PAK on the disc (tools/mkpack.py), with
 * the folders of roms/.
 * Battery RAM is saved to the Saturn's internal backup memory (so saves also
 * show in the system's own save manager) when the game is left, if it changed.
 * The same for what a disk game wrote to its disk.
 *
 * Controls (Saturn -> NES): B, C = A   A, X = B   Y, Z = Select
 *                           Start = Start
 *                           A+B+C+Start = save, back to the list
 *                           Reset button = save, restart the console
 *                           L + R = show/hide the frame-rate counter
 */
#include <yaul.h>

#include <stdbool.h>
#include <stdint.h>

#include <string.h>

#include "nes.h"
#include "nes_palette.h"
#include "ui.h"
#include "save.h"
/* Code that runs rarely (start-up, menus, files, saves): compiled for size.
 * Not around anything a frame runs. */
#define COLD_CODE _Pragma("GCC push_options") _Pragma("GCC optimize (\"Os\")")
#define COLD_END  _Pragma("GCC pop_options")
#include "video.h"

#define SCREEN_W        320
#define NES_COLS        256
#define NES_LINES       240
#define X_OFFSET        ((SCREEN_W - NES_COLS) / 2)


#include "snd/snd_shared.h"
#include "snd/snd_driver.h"
#define SND_RAM(o)      ((volatile uint16_t *)(0x25A00000UL + (o)))
#define SND_CTRL16(o)   (*SND_RAM(SND_CTRL + (o)))

#define POOL_PAGES      63     /* video.c reserves the 64th cell block */
#define ROM_BUFFER      ((uint8_t *)LWRAM(0))        /* low work RAM: the ROM file */
#define SAVE_WORK       ((void *)LWRAM(0xE0000))       /* packer tables, 88 KB */
#define ROM_MAX         0xC0000
#define CART_RAM_CACHED   0x02400000UL
#define CART_RAM_UNCACHED 0x22400000UL
#define CART_RAM_MAX_MB   12u
/* A Sega 1 MB (ID 0x5A) cart is two 512 KB banks that are not next to each
 * other: this is the second one, used for the pre-decoded CHR. */
#define CART_RAM2_CACHED  0x02600000UL
#define CART_RAM2_UNCACHED 0x22600000UL
#define CART_ID_ADDR      0x24FFFFFFUL
#define SCU_ABUS_SET0     (*(volatile uint32_t *)0x25FE00B0UL)
#define SCU_ABUS_REF      (*(volatile uint32_t *)0x25FE00B8UL)
static uint32_t _cart_ram_mb;      /* total detected MB (0, 1, 4, 8, 12) */
static uint32_t _cart_ram_contig;  /* contiguous bytes from 0x02400000 */
static uint32_t _cart_ram2;        /* bytes in the second bank (split 1 MB) */
static uint8_t  _cart_ram_id;

COLD_CODE
/* Universal Saturn RAM cart probe:
 *   - Saroo 4 MB (active at boot without touching SCU A-Bus)
 *   - Official Sega 4 MB (0x5C) & Action Replay / PSK 4-in-1
 *   - Official Sega 1 MB (0x5A, split 512 KB @ 0x22400000 + 512 KB @ 0x22600000) */
static void
_cart_ram_init(void)
{
        volatile uint32_t *const base = (volatile uint32_t *)CART_RAM_UNCACHED;
        const uint32_t pat0 = 0x5A1234A5u;
        uint32_t saved0, mb;

        _cart_ram_id = *(volatile uint8_t *)CART_ID_ADDR;
        _cart_ram_mb = 0;
        _cart_ram_contig = 0;
        _cart_ram2 = 0;

        /* 1. Try non-invasive probe first (Saroo & already-initialized carts). */
        saved0 = base[0];
        base[0] = pat0;
        if (base[0] != pat0) {
                base[0] = saved0;
                /* 2. Not active yet: if a 1 MB (0x5A) or 4 MB (0x5C) DRAM cart
                 *    is present, initialize SCU A-Bus CS0 timing & refresh. */
                if (_cart_ram_id != 0x5Au && _cart_ram_id != 0x5Cu)
                        return;
                SCU_ABUS_SET0 = 0x23301FF0UL;
                SCU_ABUS_REF  = 0x00000013UL;
                for (mb = 0; mb < 256u; mb++)
                        __asm__ volatile ("nop");
                saved0 = base[0];
                base[0] = pat0;
                if (base[0] != pat0) {
                        base[0] = saved0;
                        return;
                }
        }

        /* 3. Check if upper half of MB 0 (0x22480000) is contiguous or split-bank 1 MB. */
        {
                volatile uint32_t *const mid = (volatile uint32_t *)(CART_RAM_UNCACHED + 0x80000UL);
                const uint32_t smid = mid[0];
                const uint32_t pmid = 0x3C9966C3u;
                mid[0] = pmid;
                if (mid[0] != pmid || base[0] != pat0) {
                        mid[0] = smid;
                        /* Official 1 MB split-bank: 512 KB at 0x22400000 + 512 KB at 0x22600000 */
                        volatile uint32_t *const b1 = (volatile uint32_t *)CART_RAM2_UNCACHED;
                        const uint32_t sb1 = b1[0];
                        b1[0] = pmid;
                        if (b1[0] == pmid && base[0] == pat0) {
                                _cart_ram_mb = 1;
                                _cart_ram_contig = 0x80000UL;
                                _cart_ram2 = 0x80000UL;    /* second 512 KB bank */
                        }
                        b1[0] = sb1;
                        base[0] = saved0;
                        return;
                }
                mid[0] = smid;
        }

        /* 4. Contiguous RAM: probe 1 MB banks up to 4 MB with anti-aliasing.
         *    The banks above 4 MB are checked later, by _cart_ram_probe_high:
         *    while a flash cart is serving disc reads, a test write up in that
         *    window can break its own controller (the boot then fails). */
        _cart_ram_mb = 1;
        for (mb = 1; mb < 4u; mb++) {
                volatile uint32_t *const p = (volatile uint32_t *)(CART_RAM_UNCACHED + (mb << 20));
                const uint32_t saved = p[0];
                const uint32_t pat = 0xA5005A00u ^ (mb * 0x01010101u);
                p[0] = pat;
                if (p[0] != pat || base[0] != pat0) {
                        p[0] = saved;
                        break;
                }
                p[0] = saved;
                _cart_ram_mb = mb + 1u;
        }
        _cart_ram_contig = _cart_ram_mb << 20;
        _cart_ram2 = 0;                            /* one contiguous run */
        base[0] = saved0;
}

/* The rest of the cartridge RAM window, 4 to 12 MB (0x02400000-0x02FFFFFF).
 * Not further: from 0x03000000 on a SAROO shows 0x02000000 again, the 4 MB
 * that its own firmware works in. Called once the disc is
 * idle (after the ROM file is read and checked), so a test write here cannot
 * disturb a flash cart while it reads. Each bank is checked at two offsets,
 * which a device register space or open bus does not pass. Everything the
 * probe writes is put back. */
static void
_cart_ram_probe_high(void)
{
        uint32_t mb;

        if (_cart_ram_contig < (4u << 20) || _cart_ram_mb >= CART_RAM_MAX_MB)
                return;
        for (mb = _cart_ram_mb; mb < CART_RAM_MAX_MB; mb++) {
                volatile uint32_t *const p = (volatile uint32_t *)(CART_RAM_UNCACHED + (mb << 20));
                volatile uint32_t *const q = (volatile uint32_t *)((uintptr_t)p + 0x4000UL);
                const uint32_t s0 = p[0], s1 = q[0];
                const uint32_t pat = 0xA5005A00u ^ (mb * 0x01010101u);
                uint32_t low[CART_RAM_MAX_MB], k;
                int ok;
                /* A cart that decodes fewer address lines repeats its RAM
                 * up here: the write would land in a lower bank (holding the
                 * ROM file) and pass. Tag each lower bank's first word and
                 * check that none of them changed. */
                for (k = 0; k < mb; k++) {
                        volatile uint32_t *const b = (volatile uint32_t *)(CART_RAM_UNCACHED + (k << 20));
                        low[k] = b[0];
                        b[0] = 0x3C000000u | k;
                }
                p[0] = pat;
                q[0] = ~pat;
                ok = p[0] == pat && q[0] == ~pat;
                for (k = 0; k < mb; k++) {
                        volatile uint32_t *const b = (volatile uint32_t *)(CART_RAM_UNCACHED + (k << 20));
                        if (b[0] != (0x3C000000u | k))
                                ok = 0;
                }
                p[0] = s0;
                q[0] = s1;
                for (k = mb; k-- > 0;) {        /* (a mirror of p: restored last) */
                        volatile uint32_t *const b = (volatile uint32_t *)(CART_RAM_UNCACHED + (k << 20));
                        b[0] = low[k];
                }
                if (!ok)
                        break;
                _cart_ram_mb = mb + 1u;
                _cart_ram_contig = _cart_ram_mb << 20;
        }
}
COLD_END
/* save states: the state, packed, the packer's table */
#define STATE_RAW       ((uint8_t *)LWRAM(0xC0000))
#define STATE_PACK      ((uint8_t *)LWRAM(0xC8000))
#define STATE_PACK_MAX  0x8000
/* The buffers of the game that runs: those, or (disk games, whose states are
 * bigger) three after the disk in low work RAM: _load_fds */
static uint8_t *_st_raw = STATE_RAW, *_st_pack = STATE_PACK;
static uint32_t _st_pack_max = STATE_PACK_MAX;
static uint8_t *_fds_diff;               /* what the game changed on its disk */
#define FDS_RAW_BYTES   0x10000u
#define FDS_PACK_BYTES  0x12400u         /* (state_pack: len + len / 8 + 8) */
#define STATE_WORK      ((void *)LWRAM(0xD0000))
#define MAX_SAVES       448       /* shown in the menu: all that fit in a SAROO's 8 MB */
#define PAK_NAME        "GAMES.PAK"

#define VDP2_REG16(off) (*(volatile uint16_t *)VDP2(off))

/* ---- Shared between the CPUs and interrupts (uncached) ---- */
/* Video: the master publishes a finished snapshot in _vjob only when the
 * slot is empty; when the slave is still busy the newer frame is simply not
 * shown (the game keeps running at full speed). */
#define NSNAP 3
static volatile int32_t _vjob __uncached = -1;     /* snapshot waiting to be drawn */
static volatile int32_t _vworking __uncached = -1; /* snapshot being drawn */
static volatile int32_t _slave_active __uncached;
/* statistics (frame counter overlay) */
static volatile uint32_t _s_busy __uncached;       /* slave FRT ticks spent working */

/* Crash report. An exception on the slave went to Yaul's handler, which
 * resets VDP2 from the slave and then stops halfway (it needs the master):
 * only the back screen colour, no message, the sound held, the master
 * waiting for the slave at A+B+C+Start. Now the slave notes what happened
 * (vector, pc, sr, pr, sp) and stops; the master's vblank shows it, and
 * also a slave or a master that stands still for three seconds. */
volatile uint32_t saturnes_sexc[5] __uncached __attribute__((used));
static volatile uint32_t _s_beat __uncached;     /* slave: one more each loop */
static volatile uint8_t _s_where __uncached;     /* 1 slot wait, 2 build, 3 publish, 4 sound, 5 save */
static volatile uint32_t _m_beat;                /* master: one more each frame */
static volatile uint8_t _m_where;                /* 1 pads, 2 frame, 3 pace */
static uint32_t _s_vec[128] __aligned(4);        /* the slave's vector table */
extern void saturnes_sexc4(void), saturnes_sexc6(void), saturnes_sexc9(void), saturnes_sexc10(void);
__asm__(
"       .text\n"
"       .align 2\n"
"       .global _saturnes_sexc4, _saturnes_sexc6, _saturnes_sexc9, _saturnes_sexc10\n"
"_saturnes_sexc4:  bra 1f\n        mov #4,r0\n"
"_saturnes_sexc6:  bra 1f\n        mov #6,r0\n"
"_saturnes_sexc9:  bra 1f\n        mov #9,r0\n"
"_saturnes_sexc10: bra 1f\n        mov #10,r0\n"
"1:     mov.l 2f,r1\n"
"       mov.l @r15,r2\n"
"       mov.l r2,@(4,r1)\n"          /* pc */
"       mov.l @(4,r15),r2\n"
"       mov.l r2,@(8,r1)\n"          /* sr */
"       sts pr,r2\n"
"       mov.l r2,@(12,r1)\n"         /* pr */
"       mov.l r15,@(16,r1)\n"        /* sp */
"       mov.l r0,@r1\n"              /* the vector last: the master looks at it */
"3:     bra 3b\n"
"       nop\n"
"       .align 2\n"
"2:     .long _saturnes_sexc\n");

/* The master's errors too: Yaul's handler resets VDP2 and then waits for an
 * SCU DMA's end, which never comes inside an interrupt handler (all layers
 * off, the back screen only, no message). Ours writes the report straight
 * into the text layer and stops there. */
volatile uint32_t saturnes_mexc[5] __uncached __attribute__((used));
extern void saturnes_mexc4(void), saturnes_mexc6(void), saturnes_mexc9(void), saturnes_mexc10(void);
void saturnes_mreport(void) __attribute__((used, noreturn));
__asm__(
"       .text\n"
"       .align 2\n"
"       .global _saturnes_mexc4, _saturnes_mexc6, _saturnes_mexc9, _saturnes_mexc10\n"
"_saturnes_mexc4:  bra 4f\n        mov #4,r0\n"
"_saturnes_mexc6:  bra 4f\n        mov #6,r0\n"
"_saturnes_mexc9:  bra 4f\n        mov #9,r0\n"
"_saturnes_mexc10: bra 4f\n        mov #10,r0\n"
"4:     mov.l 5f,r1\n"
"       mov.l @r15,r2\n"
"       mov.l r2,@(4,r1)\n"
"       mov.l @(4,r15),r2\n"
"       mov.l r2,@(8,r1)\n"
"       sts pr,r2\n"
"       mov.l r2,@(12,r1)\n"
"       mov.l r15,@(16,r1)\n"
"       mov.l r0,@r1\n"
"       mov.l 6f,r1\n"
"       jsr @r1\n"
"       nop\n"
"7:     bra 7b\n"
"       nop\n"
"       .align 2\n"
"5:     .long _saturnes_mexc\n"
"6:     .long _saturnes_mreport\n");
static uint16_t _snd_max;                        /* longest sound render, FRT ticks */
static volatile uint32_t _st_master __uncached, _st_slave __uncached; /* % of a frame */
static volatile uint32_t _st_dropped __uncached, _dropped __uncached;
/* longest frame of the last second (FRT ticks): master's emulation, slave's
 * drawing; shown as % of a field */
static volatile uint32_t _m_max __uncached, _s_max __uncached;
static volatile uint32_t _dbg_stall __uncached;
static uint32_t _m_wait;                  /* master time spent waiting for the slave */
static uint16_t _frame_t0;                /* FRT ticks when this frame started */
static volatile uint32_t _st_mmax __uncached, _st_smax __uncached;
static uint32_t _m_wmax;                  /* longest wait for the slave, last second */
static uint32_t _st_wmax;                 /* the same, as % of a field */
static volatile uint32_t _st_tr __uncached;       /* most code translated in a frame */
/* slave-side work of the last built frame: pattern pages uploaded to VRAM
 * (bg, sprite), rows drawn into the second map, and 1 if the whole map was
 * rebuilt (see video.c: video_c_*) */
extern volatile uint32_t video_c_bg, video_c_spr, video_c_alt, video_c_full;
static uint32_t _st_bg, _st_spr, _st_alt, _st_full, _st_snd;

static volatile uint32_t _vblank_count __uncached;
static volatile uint32_t _fps __uncached;          /* NES frames emulated per second */
static volatile uint32_t _fps_shown __uncached;    /* new frames displayed per second */
#if defined(AUTOTEST) && !defined(AUTO_NOSTATS)
static volatile bool _show_fps __uncached = true;
#else
static volatile bool _show_fps __uncached = false;
#endif
static volatile bool _in_game __uncached = false;

/* ---- Frame data ---- */
static ppu_frame_t _snap[NSNAP];
static apu_log_t _alog;                    /* this frame's APU writes (master) */
/* Sound: the master copies each frame's APU writes into a ring; the slave
 * turns them into SCSP register writes (snd/snd_logic.c) for the sound
 * CPU's queue. The ring is used through cache-through addresses. */
#define SND_RING 4                      /* frames: the slave empties it every frame (and a full ring carries its writes over); 4 KB each in fast RAM */
static apu_log_t _snd_ring[SND_RING];
#define _CT(p) ((__typeof__(p))((uintptr_t)(p) | 0x20000000UL))
static volatile uint32_t _ring_head __uncached, _ring_tail __uncached;
static volatile int32_t _snd_logic_reset __uncached;
/* A loaded save state's APU, for the sound logic from ring frame _snd_apu_at */
static apu_t _snd_apu_load;
static volatile uint32_t _snd_apu_at __uncached;
static volatile int32_t _snd_apu_pending __uncached;
/* Who runs the sound logic: 0 the slave; 1 the master (while the slave
 * writes a save, which can take a while); 2 the slave wants it back (the
 * master says yes when it is not in the middle of it). */
static volatile int32_t _snd_owner __uncached;
static volatile uint16_t _snd_head __uncached; /* frames queued for the sound CPU (slave) */
static uint32_t _snd_waits_mark;
static ppu_page_t _pool[POOL_PAGES];
/* PRG ROMs up to 128 KB run from high work RAM (faster than low work RAM,
 * where the whole file is read) */
#define PRG_FAST_MAX    0x20000
#define PIN_BYTES       0x4000                  /* of a bigger PRG, kept here */
static uint8_t _prg_fast[PRG_FAST_MAX] __aligned(16);

/* ---- Yaul's memory, in place of its kernel/mm/internal.c ----
 * Yaul keeps 40 KB of work RAM for itself (_private_pool) and starts an
 * allocator there, and a second one from ___end up (3 KB more, at least). It
 * uses 400 bytes of that: at the start a table for its DMA queue and a list of
 * callbacks. The rest is for the text screen of its error report. All of that
 * file's functions are here, so the linker leaves it, and tlsf.c, out.
 * Nothing is ever given back. What does not fit in _yaul_mem is asked for only
 * when the program has stopped (an error report: some 5 KB): that is taken from
 * _prg_fast, which no game needs any more then. (It has to be high work RAM: the
 * report goes to VDP2 by SCU DMA.) */
void __mm_init(void);
void *__malloc(size_t n);
void *__realloc(void *old, size_t n);
void *__memalign(size_t align, size_t n);
void __free(void *p);
void *__user_malloc(size_t n);
void *__user_realloc(void *old, size_t n);
void *__user_memalign(size_t align, size_t n);
void __user_free(void *p);
void __mm_stats_walk(void *walker, void *work);
void __mm_stats_private_walk(void *walker, void *work);

static uint8_t _yaul_mem[512] __aligned(256);
static uint32_t _yaul_at, _yaul_late;    /* bytes used: of _yaul_mem, of _prg_fast */

COLD_CODE
void
__mm_init(void)
{
        _yaul_at = _yaul_late = 0;
}

void *
__memalign(size_t align, size_t n)
{
        uint32_t at;
        if (align < 16)
                align = 16;
        /* (the DMA table: Yaul asks for 16 x 8 bytes, its 16 entries take 12 each) */
        n = align >= 256 && n < 256 ? 256 : (n + 15) & ~15u;
        at = (_yaul_at + align - 1) & ~(align - 1);
        if (align <= 256 && at + n <= sizeof _yaul_mem) {
                _yaul_at = at + n;
                return _yaul_mem + at;
        }
        at = (((uint32_t)_prg_fast + _yaul_late + align - 1) & ~(align - 1)) - (uint32_t)_prg_fast;
        if (n > sizeof _prg_fast || at > sizeof _prg_fast - n)
                return NULL;
        _yaul_late = at + n;
        return memset(_prg_fast + at, 0, n);     /* (a game was in there) */
}

void *
__malloc(size_t n)
{
        return __memalign(16, n);
}

/* (nobody asks for this) */
void *
__realloc(void *old, size_t n)
{
        (void)old;
        (void)n;
        return NULL;
}

void
__free(void *p)
{
        (void)p;
}

void *
__user_malloc(size_t n)
{
        return __memalign(16, n);
}

void *
__user_realloc(void *old, size_t n)
{
        return __realloc(old, n);
}

void *
__user_memalign(size_t align, size_t n)
{
        return __memalign(align, n);
}

void
__user_free(void *p)
{
        (void)p;
}

void
__mm_stats_walk(void *walker, void *work)
{
        (void)walker;
        (void)work;
}

void
__mm_stats_private_walk(void *walker, void *work)
{
        (void)walker;
        (void)work;
}
COLD_END
/* Decoded tile pages (2 KB each), then room for translated code: the
 * pool and the code share this (the tile-pages setting moves the line). */
#define POOL_AREA       (POOL_PAGES * 2)
static uint8_t _pool_mem[POOL_AREA][PPU_PAGE_BYTES] __aligned(16);

/* ---- Master-only ---- */
static nes_t _nes;
static int32_t _snap_w;            /* snapshot the master is filling */
/* the display field each snapshot's emulation started in (even pacing) */
static volatile uint32_t _snap_field[NSNAP] __uncached;
static uint32_t _frame_field;
static smpc_peripheral_digital_t _pad[2];
static uint32_t _frames_this_second, _fps_vblank_mark;

static void _vblank_in_handler(void *work);
static void _vblank_out_handler(void *work);

/* ------------------------------------------------------------------------ */
/* Slave SH-2: drawing                                                      */

/* FRT: both CPUs run theirs at phi/32. */
#define FRT_TCR      (*(volatile uint8_t *)0xFFFFFE16UL)
#define FRT_FRCH     (*(volatile uint8_t *)0xFFFFFE12UL)
#define FRT_FRCL     (*(volatile uint8_t *)0xFFFFFE13UL)
#define FRT_PER_SEC  839816u     /* 26.8741 MHz / 32 (320-pixel modes) */

static inline uint16_t
_frt(void)
{
        const uint8_t h = FRT_FRCH;          /* reading H latches L */
        return (uint16_t)((h << 8) | FRT_FRCL);
}


/* Battery RAM and disks are written to backup memory when the game is left
 * (A+B+C+Start or Reset), never while it runs: a write stops the picture, for
 * seconds with some cartridges. Only a save state is written at once, by the
 * slave, so the game itself goes on. */
static volatile int32_t _save_state __uncached;     /* 0 idle, 1 asked, 2 ok, 3 failed */
static bool _save_job_run(void);
static void _snd_render(void);

static void
_slave_entry(void)
{
        static bool frt_set;
        static bool snd_away, snd_due;

        if (!frt_set) {
                FRT_TCR = (uint8_t)((FRT_TCR & ~3) | 1);
                {
                        /* our own handlers for the errors (see saturnes_sexc) */
                        const uint32_t *vbr;
                        int v;
                        __asm__ volatile ("stc vbr,%0" : "=r" (vbr));
                        for (v = 0; v < 128; v++)
                                _s_vec[v] = vbr[v];
                        _s_vec[4] = (uint32_t)saturnes_sexc4;
                        _s_vec[6] = (uint32_t)saturnes_sexc6;
                        _s_vec[9] = (uint32_t)saturnes_sexc9;
                        _s_vec[10] = (uint32_t)saturnes_sexc10;
                        __asm__ volatile ("ldc %0,vbr" : : "r" (_s_vec) : "memory");
                }
                frt_set = true;
        }
        _slave_active = 1;
        while (true) {
                const uint16_t t0 = _frt();
                int32_t k;

                _s_beat = _s_beat + 1;

                /* The picture first: every moment before it is input lag. The
                 * sound waits one picture at most (the sound CPU has frames
                 * in store). */
                if (_vjob >= 0 && !snd_due && video_slot_free()) {
                        snd_due = true;
                } else if (_snd_owner == 0) {
                        const uint16_t s0 = _frt();
                        snd_due = false;
                        if (snd_away) {
                                cpu_cache_purge();   /* the master ran the sound */
                                snd_away = false;
                        }
                        _s_where = 4;
                        _snd_render();
                        {
                                const uint16_t d = (uint16_t)(_frt() - s0);
                                if (d > _snd_max)
                                        _snd_max = d;
                        }
                } else {
                        snd_due = false;
                        snd_away = true;
                }
                k = _vjob;
                if (k < 0) {
                        if (snd_due)
                                continue;
                        if (_save_state == 1) {
                                cpu_cache_purge();
                                _snd_owner = 1;
                                _s_where = 5;
                                _save_state = _save_job_run() ? 2 : 3;
                                _snd_owner = 2;
                                _s_busy += (uint16_t)(_frt() - t0);
                                continue;
                        }
                        break;
                }
                if (!video_slot_free()) {
                        _dbg_stall = _dbg_stall + 1;
                        /* the last frame has not been taken yet (at most
                         * one field) */
                        _s_busy += (uint16_t)(_frt() - t0);
                        _s_where = 1;
                        while (!video_slot_free()) {
                        }
                        continue;
                }
                _vworking = k;
                _vjob = -1;
                /* The master wrote the snapshot; drop anything stale. */
                cpu_cache_purge();
                {
                        const uint16_t b0 = _frt();
                        uint16_t d;
                        _s_where = 2;
                        video_build(&_snap[k]);
                        _vworking = -1;
                        _s_where = 3;
                        video_publish_at(_snap_field[k]);
                        d = (uint16_t)(_frt() - b0);
                        if (d > _s_max)
                                _s_max = d;
                }
                _s_busy += (uint16_t)(_frt() - t0);
        }
        _slave_active = 0;
}

/* ------------------------------------------------------------------------ */
/* Master SH-2: interrupts and frame hand-off                               */


/* ---- When the pads are read ----
 * The SMPC reads the pads once a field, after an INTBACK command. Sent in the
 * vertical blank, 300 us or more after its start (SMPC manual, 2.2 and 3.1), the
 * SMPC puts the reading off to just before the next vblank; sent as the vblank
 * ends, as here before, it may read them at once, and the buttons are nearly a
 * field old when the game sees them. Both are tried for half a second after the
 * start, and the one with the fresher buttons stays. If no buttons come for half
 * a second, the other one is tried. */
#define PAD_WAIT   288                  /* FRT ticks after the vblank's start: 343 us */
static volatile uint16_t _pad_at;       /* when the SMPC was last done with them */
static volatile uint8_t _pad_got;
static uint8_t _pad_early;              /* 1: sent in the vblank */
static uint8_t _pad_count, _pad_none;
static uint16_t _pad_age, _pad_worst[2];   /* FRT ticks from the reading to the vblank */
static scu_ic_ihr_t _pad_ihr;           /* Yaul's SMPC interrupt */

/* An INTBACK under way, from the moment it is sent to its last block.
 * Yaul's handler drops a block that comes while the reading before it has
 * not been processed yet (a frame longer than a field), and then sends the
 * SMPC neither CONTINUE nor BREAK: the SMPC stays busy (SF = 1) for good.
 * A new INTBACK sent then waited for SF inside an interrupt, for ever: the
 * whole machine stood still (Rad Racer II, at random). So: the reading
 * before is processed here first, and nothing is sent while one is under
 * way or the SMPC is busy. */
#define SMPC_SF8     (*(volatile uint8_t *)0x20100063UL)
#define SMPC_SR8     (*(volatile uint8_t *)0x20100061UL)
#define SMPC_IREG0   (*(volatile uint8_t *)0x20100001UL)
static volatile uint8_t _pad_busy;
static uint8_t _pad_busy_fields;

static void
_pad_interrupt(void)
{
        const uint8_t sr = SMPC_SR8;
        smpc_peripheral_process();           /* (nothing, unless one is waiting) */
        if ((sr & 0x80) && !(sr & 0x20))
                _pad_busy = 0;               /* its last block: Yaul ends it */
        _pad_ihr();
        _pad_at = _frt();
        _pad_got = 1;
}

/* send INTBACK, once a field, never waiting (called from interrupts) */
static void
_pad_issue(void)
{
        if (_pad_busy || (SMPC_SF8 & 1)) {
                /* still busy after half a second: a block was lost; end it */
                if (++_pad_busy_fields >= 30) {
                        _pad_busy_fields = 0;
                        _pad_busy = 0;
                        SMPC_IREG0 = 0x40;   /* BREAK */
                }
                return;
        }
        _pad_busy_fields = 0;
        _pad_busy = 1;
        smpc_peripheral_intback_issue();
}

/* (the timer's own interrupt, not through Yaul's handler: that switches it on
 * again by itself and would call whatever is left in its table) */
#define FRT_TIER     (*(volatile uint8_t *)0xFFFFFE10UL)
#define FRT_FTCSR    (*(volatile uint8_t *)0xFFFFFE11UL)
#define FRT_OCRH     (*(volatile uint8_t *)0xFFFFFE14UL)
#define FRT_OCRL     (*(volatile uint8_t *)0xFFFFFE15UL)
#define FRT_TOCR     (*(volatile uint8_t *)0xFFFFFE17UL)
#define FRT_OCA      0x08                    /* compare A: enable (TIER), flag (FTCSR) */

static void __interrupt_handler
_pad_send(void)
{
        FRT_TIER = (uint8_t)(FRT_TIER & ~FRT_OCA);           /* once a field */
        FRT_FTCSR = (uint8_t)(FRT_FTCSR & ~FRT_OCA);
        _pad_issue();
}

/* at each vblank's start */
static void
_pad_vblank(void)
{
        const uint16_t now = _frt();
        _pad_age = _pad_got ? (uint16_t)(now - _pad_at) : 0xFFFF;
        _pad_none = _pad_got ? 0 : (uint8_t)(_pad_none + 1);
        _pad_got = 0;
        if (_pad_count < 60) {               /* the two ways, 30 fields each */
                const int way = _pad_count >= 30;
                if (_pad_count % 30 >= 10 && _pad_age > _pad_worst[way])
                        _pad_worst[way] = _pad_age;
                _pad_count++;
                _pad_early = _pad_count < 30 ? 0 : _pad_count < 60 ? 1
                    : _pad_worst[1] < _pad_worst[0];
                _pad_none = 0;
        } else if (_pad_none >= 30) {
                _pad_early ^= 1;
                _pad_none = 0;
        }
        if (_pad_early) {
                const uint16_t at = (uint16_t)(now + PAD_WAIT);
                FRT_TOCR = (uint8_t)(FRT_TOCR & ~0x10);      /* OCRA */
                FRT_OCRH = (uint8_t)(at >> 8);
                FRT_OCRL = (uint8_t)at;
                FRT_FTCSR = (uint8_t)(FRT_FTCSR & ~FRT_OCA);
                FRT_TIER = (uint8_t)(FRT_TIER | FRT_OCA);
        }
}

/* VBLANK-IN */
static void
_hex(char *d, uint32_t v, int n)
{
        while (n--)
                *d++ = "0123456789ABCDEF"[(v >> (n * 4)) & 15];
}

/* the crash report (see saturnes_sexc): at most once a game */
static uint32_t _wd_s_last, _wd_m_last;
static uint16_t _wd_s_n, _wd_m_n;
static uint8_t _wd_shown;
static void
_watchdog(void)
{
        static char a[40], b[40];
        if (!_in_game) {
                _wd_shown = 0;
                _wd_s_n = _wd_m_n = 0;
                return;
        }
        if (_s_beat != _wd_s_last || _vjob < 0) {
                _wd_s_last = _s_beat;
                _wd_s_n = 0;
        } else if (_wd_s_n < 0xFFFF) {
                _wd_s_n++;
        }
        if (_m_beat != _wd_m_last) {
                _wd_m_last = _m_beat;
                _wd_m_n = 0;
        } else if (_wd_m_n < 0xFFFF) {
                _wd_m_n++;
        }
        if (_wd_shown)
                return;
        if (video_lock_lost || video_no_slot) {
                memcpy(a, "VIDEO LOCK -- NO SLOT --", 25);
                _hex(a + 11, video_lock_lost, 2);
                _hex(a + 22, video_no_slot, 2);
                memcpy(b, "SLAVE AT - MASTER AT -", 23);
                _hex(b + 9, _s_where, 1);
                _hex(b + 21, _m_where, 1);
                video_alarm(0x83FF);         /* yellow */
        } else if (saturnes_sexc[0]) {
                /* "SLAVE ERR vv PC pppppppp PR pppppppp" */
                memcpy(a, "SLAVE ERR -- PC -------- PR --------", 37);
                _hex(a + 10, saturnes_sexc[0], 2);
                _hex(a + 16, saturnes_sexc[1], 8);
                _hex(a + 28, saturnes_sexc[3], 8);
                memcpy(b, "SR -------- SP -------- AT -", 29);
                _hex(b + 3, saturnes_sexc[2], 8);
                _hex(b + 15, saturnes_sexc[4], 8);
                _hex(b + 27, _s_where, 1);
                video_alarm(0x801F);         /* red */
        } else if (_wd_s_n >= (_s_where == 5 ? 1800 : 180)) {     /* (a save can take seconds) */
                memcpy(a, "SLAVE STUCK AT - JOB --", 24);
                _hex(a + 15, _s_where, 1);
                _hex(a + 21, (uint32_t)_vjob, 2);
                memcpy(b, "MASTER AT - 6502 PC ----", 25);
                _hex(b + 10, _m_where, 1);
                _hex(b + 20, _nes.cpu.pc, 4);
                video_alarm(0xFC00);         /* blue */
        } else if (_wd_m_n >= 180) {
                memcpy(a, "MASTER STUCK AT - 6502 PC ----", 31);
                _hex(a + 16, _m_where, 1);
                _hex(a + 26, _nes.cpu.pc, 4);
                memcpy(b, "SLAVE AT -", 11);
                _hex(b + 9, _s_where, 1);
                video_alarm(0xFC1F);         /* magenta */
        } else {
                return;
        }
        _wd_shown = 1;
        video_text_line(2, 2, a);
        video_text_line(3, 2, b);
}

void
saturnes_mreport(void)
{
        static char a[40], b[40];
        cpu_intc_mask_set(15);
        memcpy(a, "MASTER ERR -- PC -------- PR --------", 38);
        _hex(a + 11, saturnes_mexc[0], 2);
        _hex(a + 17, saturnes_mexc[1], 8);
        _hex(a + 29, saturnes_mexc[3], 8);
        memcpy(b, "SR -------- SP -------- AT - ----", 34);
        _hex(b + 3, saturnes_mexc[2], 8);
        _hex(b + 15, saturnes_mexc[4], 8);
        _hex(b + 27, _m_where, 1);
        _hex(b + 29, _nes.cpu.pc, 4);
        video_text_line(2, 2, a);
        video_text_line(3, 2, b);
        video_alarm(0xFFE0);                 /* cyan */
        for (;;) {
        }
}

static void
_vblank_in_handler(void *work __unused)
{
        const uint8_t w = _m_where;
        _m_where = (uint8_t)(w | 8);         /* (8: in the vblank interrupt) */
        _vblank_count++;
        video_vblank();
        _pad_vblank();
        _watchdog();
        _m_where = w;
}

/* Hand a frame's APU writes to the sound CPU. */
static uint32_t _snd_full;                /* frames the queue had no room for */
static uint32_t _snd_ncarry;              /* writes held back meanwhile */
static void
_snd_queue(const apu_log_t *log)
{
        /* When the ring is full the frame's writes are kept and put at
         * the start of the next frame that fits: dropping them would leave
         * the sound logic's copy of the APU wrong (stuck or wrong notes). */
        static struct { uint8_t reg, val; } carry[APU_LOG_MAX];
        apu_log_t *r;
        uint32_t i, n, count = log->count;

        if (_ring_head - _ring_tail >= SND_RING) {
                if (SND_CTRL16(SC_TAIL) != 0)
                        _snd_full++;    /* (not while the sound CPU starts) */
                for (i = 0; i < count && _snd_ncarry < APU_LOG_MAX; i++) {
                        carry[_snd_ncarry].reg = log->e[i].reg;
                        carry[_snd_ncarry].val = log->e[i].val;
                        _snd_ncarry++;
                }
                return;
        }
        r = _CT(&_snd_ring[_ring_head % SND_RING]);
        r->cycles = log->cycles;
        n = 0;
        for (i = 0; i < _snd_ncarry; i++, n++) {
                r->e[n].t = 0;
                r->e[n].reg = carry[i].reg;
                r->e[n].val = carry[i].val;
        }
        _snd_ncarry = 0;
        for (i = 0; i < count && n < APU_LOG_MAX; i++, n++)
                r->e[n] = log->e[i];
        r->count = n;
        _ring_head = _ring_head + 1;
}

/* Master, once a frame: run the sound logic while the slave saves. */
static void
_snd_master_turn(void)
{
        static bool mine;

        if (_snd_owner == 2) {
                _snd_owner = 0;
                mine = false;
        } else if (_snd_owner == 1) {
                if (!mine) {
                        cpu_cache_purge();      /* the slave ran it last */
                        mine = true;
                }
                _snd_render();
        } else {
                mine = false;
        }
}

/* Slave: turn the queued frames into the sound CPU's register writes. */
#include "snd/snd_logic.c"

static void
_snd_render(void)
{
        static uint16_t cmd[SND_QCMD_MAX * 3];

        if (_snd_logic_reset) {
                snd_logic_reset();
                _snd_logic_reset = 0;
        }
        uint32_t done = 0;

        /* (the next picture is waiting: no more than two frames of sound before it,
         * or sound that takes too long would hold up the picture for ever) */
        while (_ring_tail != _ring_head && !(_vjob >= 0 && done >= 2)) {
                const apu_log_t *l = _CT(&_snd_ring[_ring_tail % SND_RING]);
                if (_snd_apu_pending && _ring_tail == _snd_apu_at) {
                        snd_logic_load(_CT(&_snd_apu_load));
                        _snd_apu_pending = 0;
                }
                volatile uint16_t *q;
                uint32_t i, n;

                if ((uint16_t)(_snd_head - SND_CTRL16(SC_TAIL)) >= SND_QSLOTS - 1)
                        break;                  /* the sound CPU is behind */
                n = snd_logic_frame(l, cmd, SND_QCMD_MAX);
                q = SND_RAM(SND_QUEUE + (_snd_head % SND_QSLOTS) * SND_QSLOT_BYTES);
                q[0] = (uint16_t)l->cycles;
                q[1] = (uint16_t)n;
                for (i = 0; i < n * 3; i++)
                        q[2 + i] = cmd[i];
                _snd_head = (uint16_t)(_snd_head + 1);
                SND_CTRL16(SC_HEAD) = _snd_head;
                _ring_tail = _ring_tail + 1;
                done++;
        }
}

static void _snd_waves_exp(int kind);

/* Reset the sound CPU's state: silence, empty queue. */
static void
_snd_reset(void)
{
        uint32_t i;

        SND_CTRL16(SC_CMD) = 1;
        for (i = 0; i < 2000000 && SND_CTRL16(SC_CMD) != 2; i++) {
        }
        _snd_head = 0;
        _snd_ncarry = 0;
        _ring_head = 0;
        _ring_tail = 0;
        _snd_full = 0;
        _snd_owner = 0;
        _snd_logic_reset = 1;
        _snd_apu_pending = 0;
        SND_CTRL16(SC_HEAD) = 0;
        SND_CTRL16(SC_CMD) = 0;
}

/* The DMC's DAC level as a 16-bit sample value: the NES mixer's own curve,
 * tnd(0, 0, level) = 159.79 / (22638 / level + 100), centred on level 64
 * and scaled like the other channels here (one unit of NES output = 34891,
 * the mean of what the pulse, triangle and noise waves use at volume 15).
 * The curve flattens towards the top, and the DMC is no louder against
 * the others than on the NES: a straight 300 per level was about twice
 * that (a full swing 38100, now 20037). */
#define _dmc_dac snd_dac_tab           /* (snd_shared.h: the slave renders raw PCM with it too) */

/* DMC sample cache in sound RAM: decoded to 16-bit PCM by the master the
 * first time a sample (ROM address + length) is played. */
static struct {
        const uint8_t *src;
        uint32_t at, samples;
        uint32_t used;
        uint16_t len;
        uint8_t init_level, rate;     /* the tail's decay follows the rate */
        uint8_t loop;                 /* played as a loop: no filter */
        uint8_t prev;                 /* the DAC level before the start's $4011 write */
        uint8_t mean;                 /* and its mean while it plays */
        uint8_t end;                  /* the level its last bit leaves the DAC at */
} _dmc_cache[SND_DMC_SLOTS];
static uint32_t _dmc_next_at = SND_DMC, _dmc_uses;
/* The DAC level the last sample left (its last bit), and the $4011 write
 * count seen at the last start: a game that sets the level with $4011 just
 * before a start makes the DAC jump from where it was, and that jump is part
 * of the sound (Esper Dream 2's drums: $4011 = $7F, then a sample). */
static uint8_t _dmc_end_level;
static uint8_t _dmc_dac_seen;
/* the sample started last: where a $4015 write that cut it short left the level */
static struct {
        const uint8_t *page[18];
        uint16_t pos, len;
        uint8_t  level;
} _dmc_last;
static const uint16_t _dmc_cycles[16] = { SND_DMC_CYCLES };
/* bytes one cached sample takes: 16-bit up to SND_DMC_16B samples, 8-bit
 * above that (same rule as the format the driver is told) */
#define _dmc_bytes(n) \
        (((((n) + SND_DMC_PAD) * (((n) > SND_DMC_16B) ? 1u : 2u)) + 1u) & ~1u)

/* The sample being decoded. A long one took several frames when it was done
 * at once (Punch-Out!!'s crowd: 24,584 values, twice over), so it is written
 * a piece a frame while it already plays: DMC_PIECE bytes are 1536 values,
 * and the DMC's fastest rate plays 552 in a frame. The PRG pages are noted at
 * the start: a game may map other banks in while the sample plays.
 *
 * Written 16-bit signed, big endian like the SCSP's 16-bit PCM, or 8-bit
 * signed two to a word for a long sample (pcm8). 16 bits where it fits: the
 * NES's DMC is its loudest channel, and an 8-bit sample can only reach half
 * of the SCSP's level. */
#define DMC_PIECE 192
static struct {
        const uint8_t *page[18];        /* from the first byte's page on */
        volatile uint16_t *out;
        uint16_t pos;                   /* next byte, counted from page[0] */
        uint16_t left;                  /* bytes to go */
        uint16_t hold;                  /* values of the last level after them */
        uint8_t  on, slot, pcm8, level;
        int32_t  x, y, ahp;             /* the high pass: last in, last out */
} _dmc_job;

/* One value through the output stage's high pass:
 * y = (y + x - last x) * ahp / 4096, towards zero: the decay must reach 0,
 * and a rounded small value would stick there for ever. (|y| stays under
 * 2 * 13153 and ahp under 4096, so t * 16 fits 32 bits and the SH-2, which
 * has no shift by 12, takes the upper half.) */
#define _DMC_HP(x) do { \
                const int32_t x_ = (x); \
                int32_t t_ = (y + x_ - xl) * ahp; \
                xl = x_; \
                if (t_ >= 0) \
                        y = (int16_t)((uint32_t)(t_ << 4) >> 16); \
                else \
                        y = -(int32_t)(int16_t)((uint32_t)((-t_) << 4) >> 16); \
        } while (0)

/* the level after one bit of the data */
#define _DMC_BIT(m) do { \
                if (b & (m)) { \
                        if (level <= 125) \
                                level += 2; \
                } else if (level >= 2) { \
                        level -= 2; \
                } \
        } while (0)

/* Long samples (8-bit: pcm8), four bits at a time. The high pass is taken as
 * "the value minus a slow average", and the average (low) is worked out once
 * for four values instead of for each: it moves by a hundredth or so of what
 * the sample does in that time, less than 8 bits of output show. (_DMC_HP for
 * every value made the first play of Punch-Out!!'s crowd add 13 % of a field
 * to a dozen frames, and 45 % to the first.) */
#define _S4(a, b, c, d) { 2 * (a), 2 * (b), 2 * (c), 2 * (d) }
static const int8_t _dmc_step[16][4] = {        /* levels after 1-4 bits: bytes in _dmc_dac */
        _S4(-2, -4, -6, -8), _S4( 2,  0, -2, -4), _S4(-2,  0, -2, -4), _S4( 2,  4,  2,  0),
        _S4(-2, -4, -2, -4), _S4( 2,  0,  2,  0), _S4(-2,  0,  2,  0), _S4( 2,  4,  6,  4),
        _S4(-2, -4, -6, -4), _S4( 2,  0, -2,  0), _S4(-2,  0, -2,  0), _S4( 2,  4,  2,  4),
        _S4(-2, -4, -2,  0), _S4( 2,  0,  2,  4), _S4(-2,  0,  2,  4), _S4( 2,  4,  6,  8) };
#define _DMC_AT(d, o) (*(const int16_t *)((const char *)(d) + (o)))
#define _DMC_PAIR(hi, lo) \
        (uint16_t)(((uint32_t)(hi) & 0xFF00u) | (uint8_t)((uint32_t)(lo) >> 8))

/* what a whole byte does to the level away from the ends: 2 x its 1 bits - its
 * 0 bits = 4 x the 1 bits - 16 */
#define _B2(n) (n), (n) + 4, (n) + 4, (n) + 8
#define _B4(n) _B2(n), _B2((n) + 4), _B2((n) + 4), _B2((n) + 8)
#define _B6(n) _B4(n), _B4((n) + 4), _B4((n) + 4), _B4((n) + 8)
static const int8_t _dmc_byte[256] = { _B6(-16), _B6(-12), _B6(-12), _B6(-8) };

/* The DAC level after `bytes` bytes from pos on (nothing written); _dmc_mean: its mean. */
static uint8_t _dmc_mean;
static __attribute__((noinline)) uint8_t
_dmc_follow(const uint8_t *const *page, uint32_t pos, uint32_t bytes, int level)
{
        const uint32_t all = bytes;
        uint32_t sum = 0;
        while (bytes) {
                const uint8_t *pg = page[pos >> 8];
                uint32_t n = 256u - (pos & 0xFFu);
                if (n > bytes)
                        n = bytes;
                bytes -= n;
                if (!pg) {                      /* (nothing mapped: reads as 0) */
                        level = (level > (int)(n * 16u)) ? level - (int)(n * 16u) : (level & 1);
                        pos += n;
                        continue;
                }
                pg += pos & 0xFFu;
                pos += n;
                do {
                        const uint32_t b = *pg++;
                        uint32_t m;
                        if ((uint32_t)(level - 16) <= 95u)      /* no end reached */
                                level += _dmc_byte[b];
                        else
                                for (m = 1; m < 256; m <<= 1)
                                        _DMC_BIT(m);
                        sum += (uint32_t)level;
                } while (--n);
        }
        _dmc_mean = (uint8_t)(all ? sum / all : (uint32_t)level);
        return (uint8_t)level;
}

/* wr = 0: only run the average */
static __attribute__((noinline)) void
_dmc_long_run(uint32_t bytes, int wr)
{
        volatile uint16_t *out = _dmc_job.out;
        int32_t low = _dmc_job.x - _dmc_job.y;
        uint32_t pos = _dmc_job.pos;
        const int16_t *d = &_dmc_dac[_dmc_job.level];
        int32_t k = 4096;
        uint32_t i;

        for (i = 0; i < 4; i++)                 /* 1 - (filter factor)^4 */
                k = (k * _dmc_job.ahp) >> 12;
        k = (4096 - k) << 4;                    /* (so that a shift by 16 does) */
        for (; bytes; bytes--, pos++) {
                const uint8_t *pg = _dmc_job.page[pos >> 8];
                uint32_t b = pg ? pg[pos & 0xFFu] : 0;
                for (i = 2; i; i--) {
                        int32_t v0, v1, v2, v3, mid;
                        if ((uint32_t)(d - _dmc_dac - 8) <= 111u) {
                                const int8_t *st = _dmc_step[b & 15u];
                                v0 = _DMC_AT(d, st[0]);
                                v1 = _DMC_AT(d, st[1]);
                                v2 = _DMC_AT(d, st[2]);
                                d = &_DMC_AT(d, st[3]);
                                v3 = *d;
                        } else {                /* near an end of the range */
                                int level = (int)(d - _dmc_dac);
                                _DMC_BIT(1);
                                v0 = _dmc_dac[level];
                                _DMC_BIT(2);
                                v1 = _dmc_dac[level];
                                _DMC_BIT(4);
                                v2 = _dmc_dac[level];
                                _DMC_BIT(8);
                                d = &_dmc_dac[level];
                                v3 = *d;
                        }
                        b >>= 4;
                        /* the average in the middle of the four (the step is
                         * under 2^15, k under 2^15: see the rates) */
                        mid = low;
                        low += ((((v1 + v2) >> 1) - low) * k) >> 16;
                        mid = (mid + low) >> 1;
                        if (wr) {
                                v0 -= mid;
                                v1 -= mid;
                                out[0] = _DMC_PAIR(v0, v1);
                                v2 -= mid;
                                v3 -= mid;
                                out[1] = _DMC_PAIR(v2, v3);
                                out += 2;
                        }
                }
        }
        _dmc_job.out = out;
        _dmc_job.x = *d;
        _dmc_job.y = *d - low;
        _dmc_job.level = (uint8_t)(d - _dmc_dac);
        _dmc_job.pos = (uint16_t)pos;
}

/* Write up to `bytes` bytes of the sample (wr = 0: only run the filter). */
static __attribute__((noinline)) void
_dmc_decode_run(uint32_t bytes, int wr)
{
        if (_dmc_job.pcm8) {
                _dmc_long_run(bytes, wr);
                return;
        }
        volatile uint16_t *out = _dmc_job.out;
        int32_t xl = _dmc_job.x, y = _dmc_job.y;
        const int32_t ahp = _dmc_job.ahp;
        int level = _dmc_job.level;
        uint32_t pos = _dmc_job.pos;
        for (; bytes; bytes--, pos++) {
                const uint8_t *pg = _dmc_job.page[pos >> 8];
                const uint32_t b = pg ? pg[pos & 0xFF] : 0;
                uint32_t m;
                if (!wr) {
                        for (m = 1; m < 256; m <<= 1) {
                                _DMC_BIT(m);
                                _DMC_HP(_dmc_dac[level]);
                        }
                } else {
                        for (m = 1; m < 256; m <<= 1) {
                                _DMC_BIT(m);
                                _DMC_HP(_dmc_dac[level]);
                                *out++ = (uint16_t)y;
                        }
                }
        }
        _dmc_job.out = out;
        _dmc_job.x = xl;
        _dmc_job.y = y;
        _dmc_job.level = (uint8_t)level;
        _dmc_job.pos = (uint16_t)pos;
}

/* The next `bytes` bytes of the waiting sample; after the last one the held
 * level, and the slot's end level. */
static void
_dmc_job_step(uint32_t bytes)
{
        if (!_dmc_job.on)
                return;
        if (bytes > _dmc_job.left)
                bytes = _dmc_job.left;
        _dmc_decode_run(bytes, 1);
        _dmc_job.left = (uint16_t)(_dmc_job.left - bytes);
        if (_dmc_job.left)
                return;
        {
                volatile uint16_t *out = _dmc_job.out;
                const int32_t ahp = _dmc_job.ahp;
                int32_t xl = _dmc_job.x, y = _dmc_job.y;
                uint32_t k;
                for (k = 0; k < _dmc_job.hold; k += 2) {
                        uint32_t w;
                        _DMC_HP(xl);
                        w = (uint32_t)y;
                        _DMC_HP(xl);
                        if (_dmc_job.pcm8) {
                                *out++ = (uint16_t)((w & 0xFF00u) | (((uint32_t)y >> 8) & 0xFFu));
                        } else {
                                *out++ = (uint16_t)w;
                                *out++ = (uint16_t)y;
                        }
                }
        }
        _dmc_job.on = 0;
}

/* A DMC start, decoded later (_dmc_flush): the DMC reads its bytes through
 * the CPU's memory map while it plays, and games map the sample's bank in
 * for the playback, not always at the $4015 write. SMB3's sound code (in
 * PRG mode 1) has its own bank at $C000 when it writes $4015, and puts the
 * sample bank (10) back 76 cycles later, for the rest of the frame: read at
 * the write, World 6's $DB80 drum came from bank 29 (all $FF: a pop) and
 * the $D800 drums from code. */
typedef struct {
        uint16_t addr, len, t;
        uint8_t  level, loop, rate, on;
        uint8_t  prev;                  /* level before ($4011 jump), else = level */
} dmc_req_t;
static dmc_req_t _dmc_req;

static void _dmc_decode(nes_t *n, const dmc_req_t *r);

/* decode the waiting start with the memory map now (the frame's end, or
 * before another start) */
static void
_dmc_flush(nes_t *n)
{
        if (_dmc_req.on) {
                _dmc_req.on = 0;
                _dmc_decode(n, &_dmc_req);
        }
}

static void
_on_dmc_start(nes_t *n)
{
        const bool jump = n->dac_writes != _dmc_dac_seen;       /* $4011 since the last start */

        _dmc_flush(n);
        /* The DMC goes on from the level that the sample before left (nesdev wiki, APU DMC):
         * at its end, or where $4015 cut it. (apu.dmc.output has the level at its end, unless
         * the game wrote $4011 since.) */
        if (n->dmc_cut) {
                if (n->dmc_cut < _dmc_last.len)
                        _dmc_end_level = _dmc_follow(_dmc_last.page, _dmc_last.pos,
                                                     (uint32_t)_dmc_last.len - n->dmc_cut, _dmc_last.level);
                if (!jump)
                        n->apu.dmc.output = _dmc_end_level;
                n->dmc_cut = 0;
        }
        _dmc_req.addr = n->apu.dmc.addr;
        _dmc_req.len = n->apu.dmc.length;
        _dmc_req.level = (uint8_t)(n->apu.dmc.output & 0x7Fu);
        _dmc_req.prev = jump ? _dmc_end_level : _dmc_req.level;
        _dmc_dac_seen = n->dac_writes;
        _dmc_req.loop = (uint8_t)(n->apu.dmc.loop ? 1 : 0);
        if (_dmc_req.loop)
                _dmc_req.prev = _dmc_req.level; /* (a loop's decode does not use it:
                                                 * one decode for every start) */
        _dmc_req.rate = (uint8_t)(n->apu.dmc.rate & 15);
        _dmc_req.t = (uint16_t)(n->cpu.cycles - n->audio_start);
        _dmc_req.on = 1;
}

static void
_dmc_decode(nes_t *n, const dmc_req_t *r)
{
        const uint16_t addr = r->addr, len = r->len;
        /* the DAC level the DMC held at the start. A later $4011 write moves
         * the real DAC mid-sample; this decode cannot follow that (it would
         * need a write into the playing buffer). */
        const uint8_t init_level = r->level;
        const uint8_t *page[18];
        int end, mean;
        const uint8_t *src = n->cpu.rmap[addr >> 8];
        const uint32_t samples = (uint32_t)len * 8;
        const int pcm8 = samples > SND_DMC_16B;
        const uint32_t hold = r->loop ? 0u : SND_DMC_PAD;
        const uint32_t bytes = ((samples + hold) * (pcm8 ? 1u : 2u) + 1u) & ~1u;
        uint32_t k, i, at;

        if (!src || !n->alog || n->alog->count + 6 > APU_LOG_MAX)
                return;
        src += addr & 0xFF;
        {
                uint32_t a = addr & 0xFF00u;
                for (i = 0; i < 18; i++) {
                        page[i] = n->cpu.rmap[a >> 8];
                        a = (a == 0xFF00u) ? 0x8000u : a + 0x100u;
                }
        }
        for (k = 0; k < SND_DMC_SLOTS; k++)
                if (_dmc_cache[k].src == src && _dmc_cache[k].len == len &&
                    _dmc_cache[k].init_level == init_level &&
                    _dmc_cache[k].prev == r->prev &&
                    _dmc_cache[k].loop == r->loop &&
                    _dmc_cache[k].rate == r->rate)
                        goto found;
        /* From a level next to it (without a jump) it sounds the same: the curve is within
         * 0.3 dB. Saves decoding a drum again for every level that a tune leaves. */
        if (r->prev == init_level && !r->loop)
                for (k = 0; k < SND_DMC_SLOTS; k++)
                        if (_dmc_cache[k].src == src && _dmc_cache[k].len == len &&
                            _dmc_cache[k].prev == _dmc_cache[k].init_level && !_dmc_cache[k].loop &&
                            _dmc_cache[k].init_level + 4u >= init_level && init_level + 4u >= _dmc_cache[k].init_level &&
                            _dmc_cache[k].rate == r->rate)
                                goto found;
        _dmc_job_step(0xFFFF);          /* the one before, if not done yet */
        /* new: place after the last one (wrapping), dropping any it covers */
        at = _dmc_next_at;
        /* a sample never crosses a 64 KB line of sound RAM (the slot's
         * address arithmetic is not trusted past one) */
        if (bytes <= 0xF000u && (at & 0xFFFFu) + bytes + 1 > 0x10000u)
                at = (at + 0xFFFFu) & ~0xFFFFu;
        if (at + bytes > SND_DMC_END)
                at = SND_DMC;
        /* The SCSP reads this RAM live, so decoding over a sample that is
         * still playing would garble it: step past the one started last.
         * The NES has one DMC, so only that one can be playing, and a long
         * sample fills more than a third of this area: asking for more room
         * than fits made this guard give up and overwrite it. */
        {
                int tries;
                for (tries = 0; tries < 8; tries++) {
                        int moved = 0;
                        for (k = 0; k < SND_DMC_SLOTS; k++)
                                if (_dmc_cache[k].samples &&
                                    _dmc_uses - _dmc_cache[k].used < 1u &&
                                    _dmc_cache[k].at < at + bytes &&
                                    at < _dmc_cache[k].at +
                                         _dmc_bytes(_dmc_cache[k].samples)) {
                                        at = (_dmc_cache[k].at +
                                              _dmc_bytes(_dmc_cache[k].samples)
                                              + 15u) & ~15u;
                                        moved = 1;
                                }
                        if (!moved)
                                break;
                        if (at + bytes > SND_DMC_END ||
                            (at & 0xFFFFu) + bytes + 1 > 0x10000u) {
                                if (at == SND_DMC)
                                        break;          /* no room: take it anyway */
                                at = SND_DMC;
                                continue;        /* and look again from there */
                        }
                }
        }
        for (k = 0; k < SND_DMC_SLOTS; k++)
                if (_dmc_cache[k].samples && _dmc_cache[k].at < at + bytes &&
                    at < _dmc_cache[k].at + _dmc_bytes(_dmc_cache[k].samples))
                        _dmc_cache[k].samples = 0, _dmc_cache[k].src = NULL;
        for (k = 0; k < SND_DMC_SLOTS && _dmc_cache[k].samples; k++) {
        }
        if (k == SND_DMC_SLOTS) {               /* full: drop the least recent */
                uint32_t j;
                k = 0;
                for (j = 1; j < SND_DMC_SLOTS; j++)
                        if (_dmc_cache[j].used < _dmc_cache[k].used)
                                k = j;
        }
        /* Write the DAC level, then pass it through the NES output stage's
         * 37 Hz high pass. Both halves are needed:
         * - The level, because a sample such as SMB3's $DB80 is one jump from
         *   0 to full scale, and that jump IS the drum hit. Taking the
         *   sample's mean erased it (it played as digital silence).
         * - The filter, because the jump is followed by a level the DMC
         *   holds, and a held DC is not heard on the NES: its coupling decays
         *   it. Writing the raw level instead left every sample with a DC
         *   offset of up to half of full scale, which ate headroom and
         *   distorted everything.
         * A looping sample is filtered too: SMB3's looped sample sits 45
         * levels below the centre, which would add -40% of full scale to
         * every other channel. The filter first runs over the loop's end
         * without writing, so that what is written starts from the loop's own
         * steady state and wraps without a step: its last 2048 values are
         * enough (at the fastest rate the filter forgets all but a millionth
         * over them).
         * 16-bit for a short sample, 8-bit for a long one so that it stays
         * inside one 64 KB line of sound RAM. */
        memcpy(_dmc_job.page, page, sizeof(_dmc_job.page));
        _dmc_job.on = 1;
        _dmc_job.slot = (uint8_t)k;
        _dmc_job.pcm8 = (uint8_t)pcm8;
        _dmc_job.out = SND_RAM(at);
        _dmc_job.hold = (uint16_t)hold;
        _dmc_job.left = len;
        _dmc_job.pos = (uint16_t)(addr & 0xFF);
        _dmc_job.level = init_level;
        _dmc_job.ahp = 4096 - (int32_t)((_dmc_cycles[r->rate] * 136u) >> 8);
        /* from the level before a $4011 jump: the jump is heard */
        _dmc_job.x = _dmc_dac[(r->loop ? init_level : r->prev) & 127];
        _dmc_job.y = 0;
        if (r->loop) {
                uint32_t warm = len;
                if (warm > 256) {               /* only the level up to there */
                        _dmc_job.level = _dmc_follow(page, _dmc_job.pos, warm - 256u, init_level);
                        _dmc_job.pos = (uint16_t)(_dmc_job.pos + warm - 256u);
                        _dmc_job.x = _dmc_dac[_dmc_job.level];
                        warm = 256;
                }
                _dmc_decode_run(warm, 0);
                _dmc_job.pos = (uint16_t)(addr & 0xFF);
                _dmc_job.level = init_level;
        }
        _dmc_cache[k].end = _dmc_follow(page, addr & 0xFFu, len, init_level);
        _dmc_cache[k].mean = _dmc_mean;
        _dmc_cache[k].src = src;
        _dmc_cache[k].len = len;
        _dmc_cache[k].init_level = init_level;
        _dmc_cache[k].rate = r->rate;
        _dmc_cache[k].loop = r->loop;
        _dmc_cache[k].prev = r->prev;
        _dmc_cache[k].at = at;
        _dmc_cache[k].samples = samples;
        _dmc_next_at = (at + bytes + 15) & ~15u;
found:
        _dmc_cache[k].used = ++_dmc_uses;
        /* the level it leaves behind */
        end = r->loop ? init_level : init_level + _dmc_cache[k].end - _dmc_cache[k].init_level;
        _dmc_end_level = (uint8_t)(end < 0 ? 0 : end > 127 ? 127 : end);
        mean = init_level + _dmc_cache[k].mean - _dmc_cache[k].init_level;
        if (n->dac_writes == _dmc_dac_seen)     /* (no $4011 write since the start) */
                n->apu.dmc.output = _dmc_end_level;
        memcpy(_dmc_last.page, page, sizeof(page));
        _dmc_last.pos = (uint16_t)(addr & 0xFF);
        _dmc_last.len = len;
        _dmc_last.level = init_level;
        {
                const uint16_t a16 = (uint16_t)(_dmc_cache[k].at >> 4);
                /* bit 15 tells the driver the sample is 8-bit */
                const uint16_t n16 = (uint16_t)(_dmc_cache[k].samples |
                        (_dmc_cache[k].samples > SND_DMC_16B ? 0x8000u : 0u));
                /* (first the levels for the mixer, SND_PSEUDO_LVL) */
                const uint8_t v[6] = { (uint8_t)(mean < 0 ? 0 : mean > 127 ? 127 : mean),
                                       _dmc_end_level, (uint8_t)(a16 >> 8), (uint8_t)a16,
                                       (uint8_t)(n16 >> 8), (uint8_t)n16 };
                const uint16_t t = r->t;
                uint32_t e = n->alog->count, j;
                /* in time order: after the entries up to the start */
                while (e > 0 && n->alog->e[e - 1].t > t)
                        e--;
                for (j = n->alog->count; j > e; j--)
                        n->alog->e[j + 5] = n->alog->e[j - 1];
                n->alog->count += 6;
                for (i = 0; i < 6; i++) {
                        n->alog->e[e + i].t = t;
                        n->alog->e[e + i].reg = (uint8_t)(i < 2 ? SND_PSEUDO_LVL + i : SND_PSEUDO_DMC + i - 2);
                        n->alog->e[e + i].val = v[i];
                }
        }
}

/* Called by the emulator at the start of NES vblank. */
static void
_on_frame(nes_t *n)
{
        const int32_t k = _snap_w;
        int32_t w, i;

        _snap_field[k] = _frame_field;
        /* Video: hand the frame over if the slot is free, else drop it.
         * The drawing CPU is usually just finishing the frame before (the
         * master ran two frames back to back, catching up): wait for it
         * rather than lose a frame. But only with the time this frame has
         * left before it is due: a frame that is already long must not
         * wait, or it goes past one field and the game slows down. */
        if (_vjob >= 0 && _save_state != 1) {
                const uint16_t field = (uint16_t)(FRT_PER_SEC / 60);
                const uint16_t wt0 = _frt();
                const uint16_t el = (uint16_t)(wt0 - _frame_t0);
                const uint16_t room = (el < field) ? (uint16_t)(field - el) : 0;
                while (_vjob >= 0 && (uint16_t)(_frt() - wt0) < room) {
                }
                _m_wait += (uint16_t)(_frt() - wt0);   /* (not emulation time) */
        }
        if (_vjob < 0) {
                _vjob = k;
                w = _vworking;               /* read after publishing */
                for (i = 0; i < NSNAP; i++) {
                        if (i != k && i != w)
                                break;
                }
                _snap_w = i;
        } else {
                _dropped = _dropped + 1;     /* keep filling the same snapshot */
        }
        n->ppu.snap = &_snap[_snap_w];
        cpu_dual_slave_notify();

        /* Sound (the slave gets to it after the picture) */
        _dmc_flush(n);                  /* with the map the sample plays with */
        _dmc_job_step(DMC_PIECE);
        _snd_queue(&_alog);
        _snd_master_turn();
        cpu_dual_slave_notify();
}

/* ------------------------------------------------------------------------ */

/* ------------------------------------------------------------------------ */
/* Disc: the game pack                                                      */

typedef struct {
        char     name[48];
        uint32_t offset, size, crc;       /* (offset: also what tells games apart, never 0) */
        char     save_name[12];
        char     state_name[12];          /* "NST..." */
        uint8_t  fds;                     /* a Famicom Disk System disk (GAMES.PAK: kind 1) */
} game_t;

static game_t _game;                    /* the game that was chosen */
static fad_t _pak_fad;
static uint32_t _pak_size;
static uint32_t _pak_bios;              /* the FDS BIOS in GAMES.PAK (0: none) */

/* The list of games stays on the disc, so there may be any number of them: what is
 * shown is read in parts of 8 KB (64 entries), and the last two are kept. (Two:
 * the lines on the screen can be in two parts.) Low work RAM, after SAVE_WORK. */
#define LIST_PARTS      ((uint8_t *)LWRAM(0xF6000))     /* to 0xFA000 */
#define LIST_PART       0x2000u
#define PAK_ENTRY       128u
#define PAK_FOLDER      2u                              /* an entry's kind */
#define ROOT_FOLDER     0xFFFFFFFFu
static uint32_t _part_at[2] = { 1, 1 };  /* where in the pack (1: nothing) */
static uint8_t _part_last;
static bool _pak_error;                  /* a part could not be read: it is all 0 */

static uint32_t _folder = ROOT_FOLDER;   /* the folder shown: its entry */
static uint32_t _folder_first;           /* its first entry, and how many */
static int32_t _folder_count;
static int32_t _cursor;
static char _folder_name[48];
static uint32_t _root_count;
static uint32_t _names_at, _names_count; /* the save names in the pack */
/* (low work RAM: high work RAM is full; used at boot and on game load only) */
#define _sector         ((uint8_t *)LWRAM(0xFE000))      /* CD sector, 2048 */



COLD_CODE
static uint32_t
_be32(const uint8_t *p)
{
        return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t
_crc32(const uint8_t *p, uint32_t n)
{
        static uint32_t *const table = (uint32_t *)LWRAM(0xFF000);   /* CRC table */
        uint32_t c = 0xFFFFFFFFu, i;

        if (table[1] == 0) {
                for (i = 0; i < 256; i++) {
                        uint32_t v = i, k;
                        for (k = 0; k < 8; k++)
                                v = (v & 1) ? (v >> 1) ^ 0xEDB88320u : (v >> 1);
                        table[i] = v;
                }
        }
        while (n--)
                c = table[(c ^ *p++) & 0xFF] ^ (c >> 8);
        return ~c;
}

/* Read whole sectors from the disc; dst must have room for every sector
 * touched. Data comes through the CD block's 32-bit data port at 0x25818000
 * (the address the Sega libraries use, which every emulator supports). */
#define CD_HIRQ   (*(volatile uint16_t *)0x25890008UL)
#define CD_DATA32 (*(volatile uint32_t *)0x25818000UL)
#define CD_DRDY   0x0002

static int
_cd_read(fad_t fad, void *dst, uint32_t length)
{
        const uint32_t sectors = (length + 2047) / 2048;
        uint32_t *out = (uint32_t *)dst;
        uint32_t done = 0;

        if (cd_block_cmd_selector_reset(0, 0) != 0 ||
            cd_block_cmd_cd_dev_connection_set(0) != 0 ||
            cd_block_cmd_disk_play(0, fad, (int32_t)sectors) != 0)
                return -1;
        while (done < sectors) {
                uint32_t n, i, spin;
                int ready;

                for (spin = 0; (ready = cd_block_cmd_sector_number_get(0)) <= 0; spin++) {
                        if (spin > 4000000)
                                return -2;
                }
                n = (uint32_t)ready;
                if (n > sectors - done)
                        n = sectors - done;
                if (cd_block_cmd_sector_data_get_delete(0, 0, (uint16_t)n) != 0)
                        return -3;
                for (spin = 0; (CD_HIRQ & CD_DRDY) == 0; spin++) {
                        if (spin > 4000000)
                                return -4;
                }
                for (i = 0; i < n * 512; i++)
                        *out++ = CD_DATA32;
                if (cd_block_cmd_data_transfer_end() != 0)
                        return -5;
                done += n;
        }
        return 0;
}

/* Find GAMES.PAK in the root directory of the ISO 9660 file system. */
static bool
_find_pak(void)
{
        uint32_t root_lba, root_len, off;

        cd_block_cmd_sector_length_set(SECTOR_LENGTH_2048);
        if (_cd_read(150 + 16, _sector, 2048) != 0 || memcmp(_sector + 1, "CD001", 5) != 0)
                return false;
        root_lba = _be32(_sector + 156 + 6);     /* directory record: extent (BE half) */
        root_len = _be32(_sector + 156 + 14);
        for (off = 0; off < root_len; off += 2048) {
                uint32_t p = 0;
                if (_cd_read(150 + root_lba + off / 2048, _sector, 2048) != 0)
                        return false;
                while (p < 2048 && _sector[p] != 0) {
                        const uint8_t *r = _sector + p;
                        const uint32_t nlen = r[32];
                        if (nlen >= 9 && memcmp(r + 33, PAK_NAME, 9) == 0 &&
                            (nlen == 9 || r[33 + 9] == ';')) {
                                _pak_fad = 150 + _be32(r + 6);
                                _pak_size = _be32(r + 14);
                                return true;
                        }
                        p += r[0];
                }
        }
        return false;
}

/* Read `length` bytes starting `offset` (a multiple of 2048) into the pack. */
static int
_pak_read(uint32_t offset, void *dst, uint32_t length)
{
        return _cd_read(_pak_fad + offset / 2048, dst, length);
}

/* The pack at that offset, from the parts in memory or from the disc. Valid up
 * to the next multiple of 8 KB, and until two other parts were asked for. */
static const uint8_t *
_pak_at(uint32_t offset)
{
        const uint32_t at = offset & ~(LIST_PART - 1u);
        uint32_t k = _part_last, len;
        uint8_t *part;

        if (_part_at[k] != at)
                k ^= 1u;
        part = LIST_PARTS + k * LIST_PART;
        if (_part_at[k] != at) {
                len = (at < _pak_size) ? _pak_size - at : 0;
                if (len > LIST_PART)
                        len = LIST_PART;
                if (len == 0 || (_pak_read(at, part, len) != 0 && _pak_read(at, part, len) != 0)) {
                        memset(part, 0, LIST_PART);
                        _pak_error = true;
                }
                _part_at[k] = at;
        }
        _part_last = (uint8_t)k;
        return part + (offset - at);
}

/* Was there an error? Then what is in memory is forgotten, and read again. */
static bool
_pak_failed(void)
{
        const bool e = _pak_error;

        if (e)
                _part_at[0] = _part_at[1] = 1;
        _pak_error = false;
        return e;
}

static const uint8_t *
_pak_entry(uint32_t e)
{
        return _pak_at(2048u + e * PAK_ENTRY);
}

/* Line k of the folder shown (for ui_draw_menu) */
static const char *
_menu_item(int k, int *is_folder)
{
        const uint8_t *e = _pak_entry(_folder_first + (uint32_t)k);

        *is_folder = _be32(e + 60) == PAK_FOLDER;
        return (const char *)e;                 /* (mkpack.py: ends with a 0) */
}

/* Show that folder. false: it could not be read, nothing changed */
static bool
_folder_open(uint32_t folder)
{
        uint32_t first = 0, count = _root_count;
        char name[48] = "";

        if (folder != ROOT_FOLDER) {
                const uint8_t *e = _pak_entry(folder);
                memcpy(name, e, 47);
                first = _be32(e + 48);
                count = _be32(e + 52);
        }
        if (_pak_failed())
                return false;
        name[47] = 0;
        memcpy(_folder_name, name, 48);
        _folder = folder;
        _folder_first = first;
        _folder_count = (int32_t)count;
        _cursor = 0;
        return true;
}

/* Back to the folder that this one is in, with the cursor on this one */
static bool
_folder_up(void)
{
        const uint32_t was = _folder;
        const uint32_t parent = _be32(_pak_entry(was) + 112);

        if (_pak_failed() || !_folder_open(parent))
                return false;
        _cursor = (int32_t)(was - _folder_first);
        return true;
}

static bool
_game_get(uint32_t entry, game_t *g)
{
        const uint8_t *e = _pak_entry(entry);
        char key[48];

        if (_pak_failed())
                return false;
        memcpy(g->name, e, 47);
        g->name[47] = 0;
        g->offset = _be32(e + 48);
        g->size = _be32(e + 52);
        g->crc = _be32(e + 56);
        g->fds = _be32(e + 60) == 1;
        /* saves are named after the name older versions showed */
        memcpy(key, e + 64, 47);
        key[47] = 0;
        save_file_name(g->save_name, key[0] ? key : g->name);
        memcpy(g->state_name, g->save_name, 12);
        memcpy(g->state_name, "NST", 3);
        return true;
}

static void
_read_game_list(void)
{
        if (!_find_pak())
                return;
        if (_pak_read(0, _sector, 2048) != 0 || memcmp(_sector, "NESPAK3", 8) != 0)
                return;
        _pak_bios = _be32(_sector + 12);
        _root_count = _be32(_sector + 16);
        _names_at = _be32(_sector + 20);
        _names_count = _be32(_sector + 24);
        (void)_folder_open(ROOT_FOLDER);
}

/* ------------------------------------------------------------------------ */
/* Backup memory                                                            */

/* (low work RAM: the state packer uses only 0xD0000-0xD2000; high work RAM
 * is full) */
#define _bup            (*(bup_t *)LWRAM(0xD8000))      /* to 0xDE000 */
static bool _bup_ok;
static bool _bup_has_internal;
static bup_device_t _bup_dev = BUP_DEVICE_INTERNAL;   /* where saves go */
/* With a backup cartridge that is not a SAROO's 8 MB: the internal memory is
 * there for what does not fit into the cartridge. A file is only on one of them. */
static bool _bup_two;
static int32_t _bup_n1;                               /* in the menu's list: those of _bup_dev */
/* menu only: in SAVE_WORK, whose tables are made again for each game. 16 KB */
#define _dir            ((bup_directory_t *)LWRAM(0xE0000))
/* where a SAROO keeps this program's saves (SAVINFO_ADDR in its firmware), and
 * behind them those of all programs (its "cartridge", 8 MB) */
#define SAROO_SAVES     ((volatile uint8_t *)0x220A4000UL)
#define SAROO_MEMS      ((volatile uint8_t *)0x220B4000UL)
#define _mems_work      ((uint8_t *)LWRAM(0xDE000))     /* 2,072 bytes */
#define PACKED_BYTES    (SAVE_MAX_PACKED + 256)
/* (low work RAM, after the game list: high work RAM is full; the packer runs
 * only when a save is written or read) */
#define _packed         ((uint8_t *)LWRAM(0xFB000))     /* PACKED_BYTES, 0x2110 */
/* Kept in the 24 KB Low Work RAM gap between STATE_WORK (0xD0000-0xD2000)
 * and _bup (0xD8000) to free 24 KB of fast High Work RAM for JIT code. */
#define _sram_saved ((uint8_t *)LWRAM(0xD2000))
/* battery RAM that could not be written when its game was left: there again if
 * that game is started next (some room made meanwhile) */
#define _sram_kept  ((uint8_t *)LWRAM(0xD4000))
static uint32_t _kept_game;                          /* (its offset in the pack; 0: none) */
static const game_t *_save_game;

/* a SAROO's save memory put right, before its functions use it (save.h) */
static void
_bup_repair(bup_device_t dev)
{
        char first[12];
        bup_directory_t d;

        if (dev == BUP_DEVICE_INTERNAL)
                (void)saroo_repair(SAROO_SAVES);
        else if (saroo_repair_mems(SAROO_MEMS, _mems_work, first) >= 0 && first[0])
                (void)bup_dir(dev, first, 1, &d);
}

static bool
_bup_is_saroo(void)
{
        return memcmp((const void *)(uintptr_t)SAROO_MEMS, "SaroMems", 8) == 0;
}

static void
_bup_start(void)
{
        /* The BIOS gives two 16-bit words for each device: its number (0: not
         * there) and its partitions. Yaul's structure has 32 + 32 bits for
         * that, so its second entry is the BIOS's third, and the cartridge was
         * never found: its number is the third word. (Yaul subtracts 1 from
         * some of them: 0xFFFF, should it ever do that here too, is a 0.) */
        union {
                bup_devices_t devices;
                uint16_t word[sizeof(bup_devices_t) / 2];
        } u;
        bup_stat_t stat;

        memset(&u, 0, sizeof(u));
        bup_init(&_bup, &u.devices);
        _bup_has_internal = (u.devices.internal.device != (bup_device_t)-1);
        if (_bup_has_internal) {
                _bup_repair(BUP_DEVICE_INTERNAL);
                bup_partition_select(BUP_DEVICE_INTERNAL, 0);
                if (bup_status(BUP_DEVICE_INTERNAL, 0, &stat) == BUP_UNFORMAT)
                        bup_format(BUP_DEVICE_INTERNAL);
        }
        _bup_dev = BUP_DEVICE_INTERNAL;
        _bup_ok = _bup_has_internal && bup_status(BUP_DEVICE_INTERNAL, 0, &stat) == BUP_OK;
        _bup_two = false;
        /* A backup cartridge wins when there is one: on a SAROO that is 8 MB
         * on the SD card for all programs (its "internal" memory: 64 KB for each).
         * One that is not formatted is left alone. */
        if (u.word[2] != 0 && u.word[2] != 0xFFFF) {
                bup_partition_select(BUP_DEVICE_EXTERNAL, 0);
                _bup_repair(BUP_DEVICE_EXTERNAL);
                if (bup_status(BUP_DEVICE_EXTERNAL, 0, &stat) == BUP_OK) {
                        _bup_two = _bup_ok && !_bup_is_saroo();
                        _bup_dev = BUP_DEVICE_EXTERNAL;
                        _bup_ok = true;
                }
        }
}

/* A file of that name there? Its length to *len. (bup_dir() also finds names that
 * only begin like it; those of saturNES all have 10 or 11 characters.) */
static bool
_bup_find(bup_device_t dev, const char *name, uint32_t *len)
{
        bup_directory_t d;

        memset(&d, 0, sizeof(d));
        if (bup_dir(dev, name, 1, &d) == 0 || strncmp(d.filename, name, 11) != 0)
                return false;
        *len = d.data_size;
        return true;
}

/* The device where that file is: its length to *len. false: nowhere */
static bool
_bup_where(const char *name, bup_device_t *dev, uint32_t *len)
{
        if (!_bup_ok)
                return false;
        *dev = _bup_dev;
        if (_bup_find(_bup_dev, name, len))
                return true;
        *dev = BUP_DEVICE_INTERNAL;
        return _bup_two && _bup_find(BUP_DEVICE_INTERNAL, name, len);
}

/* Room for one more name? */
static bool
_bup_name_free(bup_device_t dev)
{
        return dev != BUP_DEVICE_EXTERNAL || !saroo_mems_full(SAROO_MEMS);
}

/* the saves, then the states of dev -> d, room of them at most; how many */
static int32_t
_bup_list_on(bup_device_t dev, bup_directory_t *d, int32_t room)
{
        static const char *const kinds[2] = { SAVE_PREFIX, "NST" };
        int32_t n = 0;
        int k;

        for (k = 0; k < 2 && n < room; k++) {
                const int32_t m = bup_dir(dev, kinds[k], (uint16_t)(room - n), d + n);
                n = (m < 0 || m > room - n) ? room : n + m;    /* (negative: more than fit) */
        }
        return n;
}

static int32_t
_bup_list(void)
{
        int32_t n;

        if (!_bup_ok)
                return 0;
        n = _bup_n1 = _bup_list_on(_bup_dev, _dir, MAX_SAVES);
        if (_bup_two)
                n += _bup_list_on(BUP_DEVICE_INTERNAL, _dir + n, MAX_SAVES - n);
        return n;
}

static uint32_t
_bup_free_blocks(void)
{
        bup_stat_t stat;

        if (!_bup_ok || bup_status(_bup_dev, 0, &stat) != BUP_OK)
                return 0;
        return stat.free_blocks;
}


/* The game's save file, as it is, into buf; returns its length (0: none) */
static uint32_t
_save_read(const game_t *g, uint8_t *buf, uint32_t room)
{
        bup_device_t dev;
        uint32_t len;

        if (!_bup_where(g->save_name, &dev, &len) || len > room ||
            bup_read(dev, g->save_name, buf) != BUP_OK)
                return 0;
        return len;
}

static bool
_save_load(const game_t *g, uint8_t *ram)
{
        const uint32_t len = _save_read(g, _packed, PACKED_BYTES);
        return len != 0 && save_unpack(_packed, len, ram) == 0;
}

static volatile int32_t _last_save_rc __uncached = -1;  /* -1: none yet */

/* Write `len` bytes at data (with room after them for padding up to
 * `room` bytes) as backup memory file `name`. */
static bool
_bup_put_on(bup_device_t dev, const char *name, const char *comment, uint8_t *data, uint32_t len, uint32_t room)
{
        bup_directory_t d, old;
        uint32_t size;
        int32_t n;
        int i;

        /* Write a fixed size where possible: some backup memory drivers (the
         * SAROO's among them) overwrite a save in place using the size of
         * the save already there, which would cut a longer save short. So
         * reuse the existing size when the new data fits (the rest is
         * padding the reader ignores), and otherwise delete and rewrite at
         * a rounded-up size. */
        size = (len + 255) & ~255u;
        memset(&old, 0, sizeof(old));
        n = bup_dir(dev, name, 1, &old);
        if (n != 0 && strncmp(old.filename, name, 11) == 0) {
                if (old.data_size >= len && old.data_size <= room)
                        size = old.data_size;
                else {
                        /* (not if the new one would not fit: then the old one stays) */
                        bup_stat_t st;
                        if (bup_status(dev, 0, &st) == BUP_OK &&
                            st.free_blocks * st.block_size + old.data_size < size + size / 8 + 3 * st.block_size)
                                return false;
                        bup_delete(dev, name);
                        _bup_repair(dev);   /* (a block it shared is still the other's) */
                }
        } else if (!_bup_name_free(dev)) {
                return false;
        }
        if (size > room)
                size = room;
        memset(data + len, 0, size - len);
        len = size;
        memset(&d, 0, sizeof(d));
        strncpy(d.filename, name, 11);
        for (i = 0; i < 10 && comment[i]; i++)
                d.comment[i] = comment[i];
        d.language = BUP_LANG_ENGLISH;
        d.date = 0;
        d.data_size = len;
        _last_save_rc = bup_write(dev, &d, data, BUP_WRITE_MODE_OVERWRITE);
        return _last_save_rc == BUP_OK;
}

/* Where the file is already, or on the cartridge; if there is no room, on the other one */
static bool
_bup_put(const char *name, const char *comment, uint8_t *data, uint32_t len, uint32_t room)
{
        bup_device_t was, dev;
        uint32_t old_len;
        bool there;

        if (!_bup_ok)
                return false;
        there = _bup_where(name, &was, &old_len);
        dev = there ? was : _bup_dev;
        if (_bup_put_on(dev, name, comment, data, len, room))
                return true;
        if (!_bup_two)
                return false;
        dev = (dev == BUP_DEVICE_INTERNAL) ? BUP_DEVICE_EXTERNAL : BUP_DEVICE_INTERNAL;
        if (!_bup_put_on(dev, name, comment, data, len, room))
                return false;
        if (there)
                bup_delete(was, name);           /* (not twice) */
        return true;
}

static bool
_save_write(const game_t *g, const uint8_t *ram, int thorough)
{
        if (!_bup_ok)
                return false;
        return _bup_put(g->save_name, g->name, _packed, save_pack(ram, _packed, thorough),
                        PACKED_BYTES);
}

/* Save states: kept in memory (until another game is started) and written
 * to backup memory by the slave, like battery saves. */
static struct {
        uint32_t offset;                 /* the game (0: there is no state) */
        uint8_t  fds;
        char     name[12];               /* the state's file */
} _state_of;
static uint32_t _state_len, _state_packed;
static uint32_t _fds_packed;             /* a disk's changes, packed: length in _st_pack */

static bool
_state_is(const game_t *g)
{
        return _state_of.offset == g->offset;
}

static void
_state_set(const game_t *g)
{
        _state_of.offset = g->offset;
        _state_of.fds = g->fds;
        memcpy(_state_of.name, g->state_name, 12);
}

static bool
_state_write_job(const game_t *g)
{
        return _bup_put(g->state_name, g->name, _st_pack, _state_packed, _st_pack_max);
}

/* ------------------------------------------------------------------------ */
/* Screens                                                                  */

static ui_target_t _screen;                            /* menu text */

#ifdef AUTOTEST
/* Scripted input for testing in emulators without working pads.
 * phase: 0 first menu, 1 in game, 2 back in the menu; t: vblanks into it. */
static uint32_t _auto_phase, _auto_base;
static uint16_t _auto_now;
static void
_auto_phase_set(uint32_t p)
{
        _auto_phase = p;
        _auto_now = 0;
        _auto_base = _vblank_count;
}
COLD_END
#define BT(x) PERIPHERAL_DIGITAL_##x
static const struct { uint8_t phase; uint16_t t, buttons; } _auto_script[] = {
#ifndef AUTO_QUIT
#define AUTO_QUIT 1100
#endif
#ifndef AUTO_GAME
#define AUTO_GAME 2
#endif
#if AUTO_GAME >= 1
        { 0, 60, BT(DOWN) }, { 0, 68, 0 },
#endif
#ifdef AUTO_SETSCREEN
        { 0, 60, BT(X) }, { 0, 66, 0 }, { 0, 100, BT(DOWN) }, { 0, 104, 0 }, { 0, 3000, 0 },
#endif
#if AUTO_GAME >= 2
        { 0, 90, BT(DOWN) }, { 0, 98, 0 },
#endif
#if AUTO_GAME >= 3
        { 0, 100, BT(DOWN) }, { 0, 104, 0 },
#endif
#if AUTO_GAME >= 4
        { 0, 108, BT(DOWN) }, { 0, 112, 0 },
#endif
#if AUTO_GAME >= 5
        { 0, 114, BT(DOWN) }, { 0, 118, 0 },
#endif
        { 0, 120, BT(A) }, { 0, 128, 0 },
#ifdef AUTO_MARIO1
        { 1, 200, BT(START) }, { 1, 206, 0 }, { 1, 300, BT(RIGHT) }, { 1, 400, BT(RIGHT) | BT(A) },
        { 1, 1500, 0 },
#elif defined(AUTO_MARIO3)
        { 1, 200, BT(START) }, { 1, 206, 0 }, { 1, 400, BT(START) }, { 1, 406, 0 },
        { 1, 900, BT(RIGHT) }, { 1, 910, 0 }, { 1, 960, BT(UP) }, { 1, 970, 0 },
        { 1, 1020, BT(A) }, { 1, 1026, 0 }, { 1, 1100, BT(A) }, { 1, 1106, 0 },
        { 1, 1200, BT(A) }, { 1, 1206, 0 }, { 1, 1300, BT(RIGHT) },
        { 1, 1340, BT(RIGHT) },
#ifdef AUTO_STATE
        { 1, 1400, BT(R) | BT(X) }, { 1, 1406, BT(RIGHT) },
        { 1, 1480, BT(R) | BT(Y) }, { 1, 1486, BT(RIGHT) },
#endif
        { 1, 1500, 0 },
#else
        /* zelda: title, file screen, register a name, start */
        { 1, 120, BT(START) }, { 1, 124, 0 }, { 1, 360, BT(START) }, { 1, 364, 0 },
        { 1, 420, BT(B) }, { 1, 424, 0 }, { 1, 440, BT(B) }, { 1, 444, 0 },
        { 1, 470, BT(Y) }, { 1, 474, 0 }, { 1, 520, BT(Y) }, { 1, 524, 0 },
        { 1, 560, BT(Y) }, { 1, 564, 0 }, { 1, 600, BT(START) }, { 1, 604, 0 },
        { 1, 800, BT(START) }, { 1, 804, 0 },
#endif
        { 1, AUTO_QUIT, BT(A) | BT(B) | BT(C) | BT(START) }, { 1, AUTO_QUIT + 10, 0 },
        { 2, 120, BT(C) }, { 2, 128, 0 },
#ifndef AUTO_NODEL
        { 3, 120, BT(A) }, { 3, 128, 0 }, { 3, 240, BT(A) }, { 3, 248, 0 },
        { 3, 360, BT(B) }, { 3, 368, 0 },
#endif
        { 9, 0, 0 }
};
#endif

static uint16_t
_buttons(void)
{
        /* (the SMPC interrupt processes a waiting reading too: not in between) */
        const uint8_t mask = cpu_intc_mask_get();
        cpu_intc_mask_set(15);
        smpc_peripheral_process();
        smpc_peripheral_digital_port(1, &_pad[0]);
        smpc_peripheral_digital_port(2, &_pad[1]);
        cpu_intc_mask_set(mask);
#ifdef AUTOTEST
        {
                const uint32_t t = _vblank_count - _auto_base;
                int i;
                for (i = 0; _auto_script[i].phase != 9; i++) {
                        if (_auto_script[i].phase == _auto_phase && _auto_script[i].t <= t)
                                _auto_now = _auto_script[i].buttons;
                }
                for (i = 0; _auto_script[i].phase != 9; i++) {
                        if (_auto_script[i].phase == _auto_phase && _auto_script[i].t > t)
                                break;
                }
                _pad[0].previous.pressed.raw = _pad[0].pressed.raw;
                _pad[0].pressed.raw = _auto_now;
        }
#endif
        return _pad[0].pressed.raw;
}

COLD_CODE
static void
_wait_vblank(void)
{
        const uint32_t v = _vblank_count;
        while (_vblank_count == v) {
        }
}

static void
_canvas_show(void)
{
        video_text_grid(_screen.grid);
}

static ui_target_t *
_canvas_clear(void)
{
        memset(_screen.grid, ' ', sizeof(_screen.grid));
        return &_screen;
}

static void
_show_status(const char *title, const char *line)
{
        ui_target_t *t = _canvas_clear();
        ui_draw_status(t, title, line);
        _canvas_show();
}

/* Two opposite buttons with auto-repeat; returns -1 (neg), 0 or +1 (pos). */
static int
_menu_dir(uint16_t now, uint16_t before, uint32_t *held, uint16_t neg, uint16_t pos)
{
        const uint16_t both = neg | pos;
        int dir = 0;

        if (now & neg) dir = -1;
        if (now & pos) dir = 1;
        if (!dir) {
                *held = 0;
                return 0;
        }
        if ((before & both) != (now & both)) {
                *held = 0;
                return dir;
        }
        (*held)++;
        return (*held >= 18 && (*held - 18) % 5 == 0) ? dir : 0;
}

/* Up/down: one line. */
static int
_menu_move(uint16_t now, uint16_t before, uint32_t *held)
{
        return _menu_dir(now, before, held, PERIPHERAL_DIGITAL_UP, PERIPHERAL_DIGITAL_DOWN);
}

/* L/R: the cursor a screenful up or down. Stops at the first and last line
 * (up/down go round). */
static int32_t
_menu_page(uint16_t now, uint16_t before, uint32_t *held, int32_t cursor, int32_t count)
{
        cursor += UI_LIST_ROWS *
            _menu_dir(now, before, held, PERIPHERAL_DIGITAL_L, PERIPHERAL_DIGITAL_R);
        if (cursor >= count)
                cursor = count - 1;
        return cursor < 0 ? 0 : cursor;
}

static void
_saves_screen(void);

/* ------------------------------------------------------------------------ */
/* Settings (kept in backup memory, next to the saves)                      */

#define SETTINGS_FILE   "SATNES_CFG"
#define SETTINGS_BYTES  64

static struct {
        uint8_t wide;                    /* 1 "4:3": stretched to the full width; 0 "16:15": square pixels */
        uint8_t low_lag;                 /* input delay: 0 normal (even pacing), 1 low (video_low_lag) */
        uint8_t small_pool;              /* fewer tile pages, more code space (test) */
        uint8_t moved;                   /* the saves of the internal memory are here too */
} _settings;
#define SMALL_POOL 48

static void
_settings_load(void)
{
        uint8_t *b = _packed;
        bup_device_t dev;
        uint32_t len;

        _settings.wide = 1;
        _settings.low_lag = 0;
        _settings.small_pool = 1;
        if (!_bup_where(SETTINGS_FILE, &dev, &len) || len != SETTINGS_BYTES ||
            bup_read(dev, SETTINGS_FILE, b) != BUP_OK)
                return;
        if (memcmp(b, "SNSET1", 6) != 0 && memcmp(b, "SNSET2", 6) != 0 &&
            memcmp(b, "SNSET3", 6) != 0 && memcmp(b, "SNSET4", 6) != 0)
                return;
        /* Until SNSET3 "not stretched" was the default, and such a file was also written
         * without the player's choice (_bup_move): the new default holds for those. */
        if (b[5] == '4') {
                _settings.wide = b[6] & 1;
                _settings.low_lag = b[10] & 1;
        }
        _settings.moved = b[9] & 1;             /* (0 in files from before that) */
        _settings.small_pool = 1;               /* (no longer a setting) */
}

static bool
_settings_save(void)
{
        bup_directory_t d;
        bup_device_t dev;
        uint32_t len;
        bool there;

        if (!_bup_ok)
                return false;
        memset(_packed, 0, SETTINGS_BYTES);
        memcpy(_packed, "SNSET4", 6);
        _packed[6] = _settings.wide;
        _packed[7] = 1;
        _packed[8] = _settings.small_pool;
        _packed[9] = _settings.moved;
        _packed[10] = _settings.low_lag;
        memset(&d, 0, sizeof(d));
        strncpy(d.filename, SETTINGS_FILE, 11);
        memcpy(d.comment, "saturNES", 8);
        d.language = BUP_LANG_ENGLISH;
        d.data_size = SETTINGS_BYTES;
        /* (fixed size, so overwriting in place keeps it whole) */
        there = _bup_where(SETTINGS_FILE, &dev, &len);
        if (there && len != SETTINGS_BYTES) {
                bup_delete(dev, SETTINGS_FILE);
                there = false;
        }
        if (!there)
                dev = _bup_dev;
        if ((there || _bup_name_free(dev)) &&
            bup_write(dev, &d, _packed, BUP_WRITE_MODE_OVERWRITE) == BUP_OK)
                return true;
        return !there && _bup_two &&
               bup_write(BUP_DEVICE_INTERNAL, &d, _packed, BUP_WRITE_MODE_OVERWRITE) == BUP_OK;
}

/* Once: the saves, states and settings of the internal memory (until 2026-12-22 saturNES
 * used that on a SAROO too) are copied to the cartridge, unless it has its own. The old ones
 * stay where they are. If something did not fit, it is tried again at the next start. */
#define MOVE_BUF        STATE_RAW               /* and STATE_PACK behind it: 64 KB */
#define MOVE_BYTES      0x10000u

static void
_bup_move(void)
{
        static const char *const kinds[3] = { SETTINGS_FILE, SAVE_PREFIX, "NST" };
        bup_stat_t st;
        uint32_t len;
        int32_t n, i;
        bool all = true;
        int k;

        if (!_bup_ok || _bup_dev != BUP_DEVICE_EXTERNAL || !_bup_has_internal || _bup_two ||
            _settings.moved)
                return;                         /* (a real cartridge: both are used, nothing moves) */
        for (k = 0; k < 3; k++) {
                n = bup_dir(BUP_DEVICE_INTERNAL, kinds[k], MAX_SAVES, _dir);
                if (n < 0 || n > MAX_SAVES)
                        n = MAX_SAVES;
                for (i = 0; i < n; i++) {
                        bup_directory_t *const d = &_dir[i];
                        if (_bup_find(BUP_DEVICE_EXTERNAL, d->filename, &len))
                                continue;
                        if (k != 0)
                                _show_status("copying the saves", d->comment);
                        if (d->data_size == 0 || d->data_size > MOVE_BYTES || !_bup_name_free(BUP_DEVICE_EXTERNAL) ||
                            bup_status(BUP_DEVICE_EXTERNAL, 0, &st) != BUP_OK ||
                            st.free_blocks * st.block_size < d->data_size + 3 * st.block_size ||
                            bup_read(BUP_DEVICE_INTERNAL, d->filename, MOVE_BUF) != BUP_OK ||
                            bup_write(BUP_DEVICE_EXTERNAL, d, MOVE_BUF, BUP_WRITE_MODE_PROTECT) != BUP_OK ||
                            bup_verify(BUP_DEVICE_EXTERNAL, d->filename, MOVE_BUF) != BUP_OK)
                                all = false;
                }
        }
        _settings_load();                       /* (perhaps they have just come over) */
        if (all) {
                _settings.moved = 1;
                (void)_settings_save();
        }
}

static uint8_t *
_setting(int k)
{
        return k == 0 ? &_settings.wide : &_settings.low_lag;
}

static void
_settings_screen(void)
{
        static const char *const label[2] = {
                "screen", "input delay"
        };
        static const char *const value[2][2] = {
                { "16:15", "4:3" },
                { "normal", "low" },
        };
        static const uint8_t nvals[2] = { 2, 2 };
        static const char *const help[2][2] = {
                { "", "fills the screen" },
                { "steady picture", "less delay, may stutter" },
        };
        uint16_t before = 0xFFFF;
        uint32_t held = 0;
        bool redraw = true, changed = false;
        const char *message = NULL;
        const int count = 2;
        int cursor = 0, k;

        while (true) {
                uint16_t now, press;
                int mv;

                if (redraw) {
                        ui_target_t *t = _canvas_clear();
                        ui_text(t, 2, 2, "settings");
                        for (k = 0; k < count; k++) {
                                ui_text(t, 2, 4 + k * 2, k == cursor ? ">" : " ");
                                ui_text(t, 4, 4 + k * 2, label[k]);
                                ui_text(t, 16, 4 + k * 2, "<");
                                ui_text(t, 18, 4 + k * 2, value[k][*_setting(k)]);
                                ui_text(t, 18 + (int)strlen(value[k][*_setting(k)]) + 1, 4 + k * 2, ">");
                        }
                        ui_text(t, 4, 9, help[cursor][*_setting(cursor)]);
                        if (message)
                                ui_text(t, 2, 25, message);
                        ui_text(t, 2, 27, "b back");
                        _canvas_show();
                        redraw = false;
                }
                _wait_vblank();
                now = _buttons();
                press = now & ~before;
                if (before == 0xFFFF)
                        press = 0;
                mv = _menu_move(now, before == 0xFFFF ? now : before, &held);
                before = now;
                if (mv) {
                        cursor = (cursor + mv + count) % count;
                        redraw = true;
                }
                if (press & (PERIPHERAL_DIGITAL_LEFT | PERIPHERAL_DIGITAL_RIGHT |
                             PERIPHERAL_DIGITAL_A | PERIPHERAL_DIGITAL_C)) {
                        const int step = (press & PERIPHERAL_DIGITAL_LEFT) ? -1 : 1;
                        uint8_t *v = _setting(cursor);
                        *v = (uint8_t)((*v + step + nvals[cursor]) % nvals[cursor]);
                        video_set_wide(_settings.wide);
                        changed = true;
                        message = NULL;
                        redraw = true;
                }
                if (press & (PERIPHERAL_DIGITAL_B | PERIPHERAL_DIGITAL_START)) {
                        if (changed && !_settings_save()) {
                                message = "could not save the settings";
                                changed = false;
                                redraw = true;
                                continue;
                        }
                        return;
                }
        }
}

static void
_saves_screen(void)
{
        /* (low work RAM, behind _dir: high work RAM is full) */
        typedef struct {
                const char *names[MAX_SAVES];
                uint16_t blocks[MAX_SAVES];
                char other[MAX_SAVES][36];      /* (40 name + " state" + NUL = 33) */
        } lists_t;
        lists_t *const l = (lists_t *)LWRAM(0xE4000);           /* 18.4 KB */
        const char **const names = l->names;
        uint16_t *const blocks = l->blocks;
        char (*const other)[36] = l->other;
        ui_saves_t s;
        uint16_t before = 0xFFFF;
        uint32_t held = 0, page_held = 0;
        bool redraw = true, reread = true;

#ifdef AUTOTEST
        _auto_phase_set(3);
#endif
        memset(&s, 0, sizeof(s));
        s.names = names;
        s.blocks = blocks;

        while (true) {
                uint16_t now, press;
                int mv;
                int32_t page;

                if (reread) {           /* (with many saves that takes a while) */
                        const int32_t n = _bup_list();
                        int32_t i;
                        uint32_t k;
                        for (i = 0; i < n; i++)
                                names[i] = NULL;
                        /* the games' names, from the pack's list of save names */
                        for (k = 0; n > 0 && k < _names_count; k++) {
                                const char *const e = (const char *)_pak_at(_names_at + k * 64u);
                                for (i = 0; i < n; i++) {
                                        const char *const f = _dir[i].filename;
                                        if (f[3] != e[0] || strncmp(f + 3, e, 8) != 0)
                                                continue;
                                        if (f[2] == 'T') {      /* "NST...": a state */
                                                strncpy(other[i], e + 16, 26);
                                                other[i][26] = 0;
                                                strcat(other[i], " state");
                                        } else {
                                                strncpy(other[i], e + 16, 35);
                                                other[i][35] = 0;
                                        }
                                        names[i] = other[i];
                                }
                        }
                        (void)_pak_failed();    /* (then some have their short name) */
                        for (i = 0; i < n; i++) {
                                if (names[i] == NULL) {
                                        memcpy(other[i], _dir[i].comment, 10);
                                        other[i][10] = 0;
                                        names[i] = other[i][0] ? other[i] : _dir[i].filename;
                                }
                                blocks[i] = _dir[i].block_size;
                        }
                        s.count = n;
                        if (s.cursor >= n)
                                s.cursor = n ? n - 1 : 0;
                        s.free_blocks = _bup_free_blocks();
                        s.message = _bup_ok ? NULL : "no backup memory";
                        s.device = (_bup_dev == BUP_DEVICE_EXTERNAL) ? "cartridge" : "internal";
                        reread = false;
                }
                if (redraw) {
                        ui_target_t *t = _canvas_clear();
                        ui_draw_saves(t, &s);
                        _canvas_show();
                        redraw = false;
                }

                _wait_vblank();
                now = _buttons();
                press = now & ~before;
                if (before == 0xFFFF)
                        press = 0;              /* ignore buttons still held */
                mv = _menu_move(now, before == 0xFFFF ? now : before, &held);
                page = _menu_page(now, before == 0xFFFF ? now : before, &page_held,
                                  s.cursor, s.count);
                before = now;

                if (s.confirm) {
                        if (press & PERIPHERAL_DIGITAL_A) {
                                const bup_device_t dev = (s.cursor < _bup_n1) ? _bup_dev : BUP_DEVICE_INTERNAL;
                                bup_delete(dev, _dir[s.cursor].filename);
                                _bup_repair(dev);
                                /* a deleted state is gone from memory too */
                                if (_state_of.offset != 0 &&
                                    strncmp(_dir[s.cursor].filename, _state_of.name, 11) == 0)
                                        _state_of.offset = 0;
                                s.confirm = 0;
                                redraw = reread = true;
                        } else if (press & (PERIPHERAL_DIGITAL_B | PERIPHERAL_DIGITAL_C)) {
                                s.confirm = 0;
                                redraw = true;
                        }
                        continue;
                }
                if (page != s.cursor) {
                        s.cursor = page;
                        redraw = true;
                } else if (mv && s.count) {
                        s.cursor = (s.cursor + mv + s.count) % s.count;
                        redraw = true;
                }
                if ((press & PERIPHERAL_DIGITAL_A) && s.count) {
                        s.confirm = 1;
                        redraw = true;
                }
                if (press & PERIPHERAL_DIGITAL_B)
                        return;
        }
}

/* Game list. Returns with the chosen game in _game. */
static void
_menu(const char *message)
{
        ui_menu_t m;
        uint16_t before = 0xFFFF;
        uint32_t held = 0, page_held = 0;
        bool redraw = true;
#ifdef AUTOTEST
        static int runs;
        _auto_phase_set(runs++ ? 2 : 0);
#endif

        while (true) {
                uint16_t now, press;
                int mv;
                int32_t page;

                if (redraw) {
                        m.item = _menu_item;
                        m.folder = (_folder != ROOT_FOLDER) ? _folder_name : NULL;
                        m.count = _folder_count;
                        m.cursor = _cursor;
                        m.kind = _folder_count
                                ? (int)_be32(_pak_entry(_folder_first + (uint32_t)_cursor) + 60) : 0;
                        m.hint = (m.kind == 1) ? "press X+Z to switch disks" : NULL;
                        m.message = message;
                        ui_target_t *t = _canvas_clear();
                        ui_draw_menu(t, &m);
                        if (_pak_failed())      /* (the next press reads it again) */
                                ui_text(t, 2, 25, "the disc could not be read");
                        _canvas_show();
                        redraw = false;
                }

                _wait_vblank();
                now = _buttons();
                press = now & ~before;
                if (before == 0xFFFF)
                        press = 0;
                mv = _menu_move(now, before == 0xFFFF ? now : before, &held);
                /* Up and down stay on the page and stop at its ends; only L and R
                 * turn it, with the cursor on the same line if there is one. */
                page = _cursor + UI_LIST_ROWS *
                    _menu_dir(now, before == 0xFFFF ? now : before, &page_held,
                              PERIPHERAL_DIGITAL_L, PERIPHERAL_DIGITAL_R);
                if (page < 0 || page / UI_LIST_ROWS > (_folder_count - 1) / UI_LIST_ROWS)
                        page = _cursor;
                else if (page >= _folder_count)
                        page = _folder_count - 1;
                if (page == _cursor && mv) {
                        const int32_t to = _cursor + mv;
                        if (to >= 0 && to < _folder_count && to / UI_LIST_ROWS == _cursor / UI_LIST_ROWS)
                                page = to;
                }
                before = now;

                if (page != _cursor) {
                        _cursor = page;
                        message = NULL;
                        redraw = true;
                }
                if ((press & (PERIPHERAL_DIGITAL_A | PERIPHERAL_DIGITAL_START)) && _folder_count) {
                        const uint32_t e = _folder_first + (uint32_t)_cursor;
                        int is_folder;
                        bool ok;

                        (void)_menu_item(_cursor, &is_folder);
                        if (is_folder)
                                ok = _folder_open(e);
                        else if ((ok = _game_get(e, &_game)))
                                return;
                        message = ok ? NULL : "the disc could not be read";
                        redraw = true;
                } else if ((press & PERIPHERAL_DIGITAL_B) && _folder != ROOT_FOLDER) {
                        message = _folder_up() ? NULL : "the disc could not be read";
                        redraw = true;
                }
                if (press & PERIPHERAL_DIGITAL_C) {
                        _saves_screen();
                        message = NULL;
                        before = 0xFFFF;
                        redraw = true;
                }
                if (press & (PERIPHERAL_DIGITAL_X | PERIPHERAL_DIGITAL_Y | PERIPHERAL_DIGITAL_Z)) {
                        _settings_screen();
                        message = NULL;
                        before = 0xFFFF;
                        redraw = true;
                }
        }
}
COLD_END

/* ------------------------------------------------------------------------ */
/* Running a game                                                           */

static uint8_t
_read_pad(int port)
{
        const uint16_t s = _pad[port].pressed.raw;
        uint8_t b = 0;

        /* L and R are the emulator's own buttons: while one is held the
         * NES sees nothing from this pad (Zelda II pauses on select, which
         * L+R+Z would otherwise also press) */
        if (s & (PERIPHERAL_DIGITAL_L | PERIPHERAL_DIGITAL_R))
                return 0;

        /* (disk games: C is noise at the Famicom's microphone, not A) */
        if (s & PERIPHERAL_DIGITAL_B)     b |= NES_A;
        if (s & PERIPHERAL_DIGITAL_C) {
                if (_nes.mapper == 20)
                        _nes.mic = 1;
                else
                        b |= NES_A;
        }
        /* (X and Z are the emulator's too: X+Z changes a disk's side) */
        if (s & PERIPHERAL_DIGITAL_A)     b |= NES_B;
        if (s & PERIPHERAL_DIGITAL_Y)     b |= NES_SELECT;
        if (s & PERIPHERAL_DIGITAL_START) b |= NES_START;
        if (s & PERIPHERAL_DIGITAL_UP)    b |= NES_UP;
        if (s & PERIPHERAL_DIGITAL_DOWN)  b |= NES_DOWN;
        if (s & PERIPHERAL_DIGITAL_LEFT)  b |= NES_LEFT;
        if (s & PERIPHERAL_DIGITAL_RIGHT) b |= NES_RIGHT;
        return b;
}

static bool _jit_on = true;               /* code translation (cpu6502_jit.c) */
static void *_jit_table;

/* Returns true when the player asked to go back to the list. */
static bool
_handle_system_buttons(void)
{
        const uint16_t now = _pad[0].pressed.raw;
        const uint16_t before = _pad[0].previous.pressed.raw;
        const uint16_t quit = PERIPHERAL_DIGITAL_A | PERIPHERAL_DIGITAL_B |
            PERIPHERAL_DIGITAL_C | PERIPHERAL_DIGITAL_START;
        const uint16_t lr = PERIPHERAL_DIGITAL_L | PERIPHERAL_DIGITAL_R;
        const uint16_t lrz = lr | PERIPHERAL_DIGITAL_Z;

        static bool lr_z;               /* Z was pressed during this L+R */

        /* L+R (let go without Z): stats on/off */
        if ((now & lr) == lr) {
                /* L+R+Z: code translation on/off (to compare; shown in the stats) */
                if ((now & lrz) == lrz && (before & lrz) != lrz) {
                        _jit_on = !_jit_on;
                        _nes.cpu.sh2_jtab = _jit_on ? _jit_table : NULL;
                        lr_z = true;
                }
        } else if ((before & lr) == lr) {
                if (!lr_z)
                        _show_fps = !_show_fps;
                lr_z = false;
        }
#ifdef AUTO_LRZ
        if (_auto_phase == 1 && _vblank_count - _auto_base == AUTO_LRZ) {
                _jit_on = !_jit_on;
                _nes.cpu.sh2_jtab = _jit_on ? _jit_table : NULL;
        }
#endif
        return (now & quit) == quit && (before & quit) != quit;
}

COLD_CODE
/* Wait until the slave has drawn and sent everything, then silence the
 * sound. */
static void
_stop_pipeline(void)
{
        while (_vjob >= 0 || _vworking >= 0 || _slave_active) {
        }
        _wait_vblank();
        _wait_vblank();
        _wait_vblank();
        video_game_end();
        if (_nes.ram_p != _nes.ram) {
                nes_relocate_ram(&_nes, _nes.ram);
                cpu_cache_way_mode_set(CPU_CACHE_MODE_4_WAY);
                cpu_cache_purge();               /* ways 0-1 held the NES RAM */
        }
        _in_game = false;
        _snd_reset();
}


/* A Famicom Disk System disk. Everything stays in work RAM, so it needs no
 * cartridge RAM: the disk file and its sides as the drive sees them (about
 * 75 KB a side) in low work RAM, the 32 KB RAM and the BIOS in _prg_fast
 * (its other 88 KB: translated code, for the BIOS). */
static const char *
_load_fds(const game_t *g)
{
        const uint32_t padded = (g->size + 2047) & ~2047u;
        uint8_t *const mem = _prg_fast;
        uint32_t at;
        int r;

        if (_pak_bios == 0)
                return "no FDS BIOS (bios/disksys.rom)";
        if (padded >= ROM_MAX)
                return "too big";
        if (_pak_read(g->offset, ROM_BUFFER, padded) != 0 ||
            _crc32(ROM_BUFFER, g->size) != g->crc)
                return "read error";
        if (_pak_read(_pak_bios, mem + 0x8000, FDS_BIOS_BYTES) != 0)
                return "read error";
        _cart_ram_probe_high();                 /* (the disc is idle: as _load_game) */
        _dmc_req.on = 0;
        _dmc_job.on = 0;
        r = nes_load_fds(&_nes, ROM_BUFFER, g->size, mem, ROM_BUFFER + padded,
                         ROM_MAX - padded, _pool, POOL_PAGES);
        if (r == -3)
                return "too big";
        if (r != 0)
                return "not a valid disk";
        _nes.fds.id = g->crc;
        /* after the disk: room for states and saves (up to four sides) */
        at = (padded + fds_work_bytes(ROM_BUFFER, g->size) + 3u) & ~3u;
        _fds_diff = NULL;
        if (at + 2u * FDS_RAW_BYTES + FDS_PACK_BYTES <= ROM_MAX) {
                _st_raw = ROM_BUFFER + at;
                _fds_diff = _st_raw + FDS_RAW_BYTES;
                _st_pack = _fds_diff + FDS_RAW_BYTES;
                _st_pack_max = FDS_PACK_BYTES;
        }
        memset(_snap, 0, sizeof _snap);
        _nes.ppu.no_attr_rep = 1;               /* video.c reads ciram */
        _nes.ppu.chr_predec = 0;
        _nes.ppu.chr_predec_pages = 0;
        _nes.ppu.chr_predec_lwram = 0;
        _nes.ppu.chr_predec_lwram_pages = 0;
        cpu_sh2_jit_extra(1, NULL, 0);
        cpu_sh2_jit_extra(2, _pool_mem[POOL_PAGES], (POOL_AREA - POOL_PAGES) * PPU_PAGE_BYTES);
        cpu_sh2_jit_extra(1, mem + FDS_MEM_BYTES, PRG_FAST_MAX - FDS_MEM_BYTES);
        return NULL;
}

static const char *
_load_game(const game_t *g)
{
        static char msg[40];
        const uint32_t padded = (g->size + 2047) & ~2047u;
        int r;

        /* (a disk game's state is where other games are loaded) */
        if (_state_of.fds && !_state_is(g))
                _state_of.offset = 0;
        _st_raw = STATE_RAW;
        _st_pack = STATE_PACK;
        _st_pack_max = STATE_PACK_MAX;
        if (g->fds)
                return _load_fds(g);

        const bool use_cart = (_cart_ram_contig >= padded) && (_cart_ram_contig >= 0x80000UL);
        const uint32_t rom_max = (_cart_ram_contig > ROM_MAX) ? _cart_ram_contig : ROM_MAX;
        /* 768 KB and the file's 16-byte header (Kirby's Adventure, Super Mario
         * World): without room for it in the cartridge its last sector goes over the
         * start of STATE_RAW, and this game's states start after that (they
         * need 25 of its 32 KB) */
        const bool over = !use_cart && padded == ROM_MAX + 2048u;
        uint8_t *const rom_buf = use_cart ? (uint8_t *)CART_RAM_CACHED : ROM_BUFFER;
        if (g->size < 16 || (padded > rom_max && !over))
                return "too big";
        if (over) {
                if (!_state_is(g))
                        _state_of.offset = 0;      /* (another game's state is there) */
                _st_raw = STATE_RAW + 2048;
        }
        if (_pak_read(g->offset, rom_buf, padded) != 0)
                return "read error";
        if (use_cart)
                cpu_cache_purge();
        if (_crc32(rom_buf, g->size) != g->crc)
                return "read error";
        /* the disc is idle now: check the cartridge RAM above 4 MB, which the
         * boot probe leaves alone (see _cart_ram_probe_high) */
        _cart_ram_probe_high();
        /* Big PRG games (>128 KB, e.g. SMB3) use SMALL_POOL (48) to prevent
         * mid-level CHR tile thrashing while still keeping ~396 KB of HWRAM
         * JIT space; <=128 KB PRG games get the full 63-page CHR pool. */
        const uint32_t pool_n = (_settings.small_pool && (uint32_t)rom_buf[4] * 16384u > PRG_FAST_MAX)
                                ? SMALL_POOL : POOL_PAGES;
        _dmc_req.on = 0;
        _dmc_job.on = 0;
        r = nes_load(&_nes, rom_buf, g->size, _pool, (int)pool_n);
        if (r != 0) {
                const int mapper = (rom_buf[6] >> 4) | (rom_buf[7] & 0xF0);
                if (nes_mapper_supported(mapper))
                        return "not a valid rom";
                strcpy(msg, "mapper ");
                ui_format_uint(msg + 7, (uint32_t)mapper);
                strcat(msg, " not supported yet");
                return msg;
        }
        memset(_snap, 0, sizeof _snap);
        _nes.ppu.no_attr_rep = 1;                     /* video.c reads ciram */
        {
                /* fast RAM for more translated code: the rest of _prg_fast,
                 * and the tile pages not used with a small pool */
                const uint32_t used = pool_n;
                uint8_t *spare = _pool_mem[used];
                const uint32_t spare_bytes = (POOL_AREA - used) * PPU_PAGE_BYTES;

                cpu_sh2_jit_extra(1, NULL, 0);
                cpu_sh2_jit_extra(2, spare, spare ? spare_bytes : 0);
                if (_nes.prg_size <= PRG_FAST_MAX) {
                        memcpy(_prg_fast, _nes.prg, _nes.prg_size);
                        nes_relocate_prg(&_nes, _prg_fast);
                        if (_nes.prg_size + 0x4000 <= PRG_FAST_MAX)
                                cpu_sh2_jit_extra(1, _prg_fast + _nes.prg_size, PRG_FAST_MAX - _nes.prg_size);
                } else {
                        /* When Cart RAM holds the ROM file, LWRAM(0) (768 KB)
                         * is free: mirror PRG there so 6502/JIT reads run from
                         * 32-bit onboard LWRAM instead of 16-bit A-Bus Cart RAM. */
                        if (use_cart && _nes.prg_size <= ROM_MAX) {
                                memcpy(ROM_BUFFER, _nes.prg, _nes.prg_size);
                                nes_relocate_prg(&_nes, ROM_BUFFER);
                        }
                        /* too big for fast RAM: the space holds translated
                         * code instead (big games have a lot of it) */
                        const uint32_t pin = nes_pin_useful(&_nes) ? PIN_BYTES : 0u;
                        cpu_sh2_jit_extra(1, _prg_fast + pin, sizeof _prg_fast - pin);
                        /* but the last 16 KB, which most mappers keep
                         * mapped all the time (the code that runs every
                         * frame), stays in fast RAM (not on boards that
                         * switch all 32 KB: pin is 0 there) */
                        if (pin != 0)
                                nes_pin_prg(&_nes, _prg_fast, pin);
                }
                /* Pre-decode the CHR-ROM so that a tile page missing from
                 * the pool is a block copy instead of a decode: into the free
                 * part of low work RAM below the save-state buffers (0xC0000)
                 * first, then into the cartridge RAM after the ROM file. */
                _nes.ppu.chr_predec = 0;
                _nes.ppu.chr_predec_pages = 0;
                _nes.ppu.chr_predec_lwram = 0;
                _nes.ppu.chr_predec_lwram_pages = 0;
                if (!_nes.ppu.chr_writable && _nes.chr_size > 0) {
                        /* what low work RAM holds below 0xC0000: the PRG copy
                         * (cartridge) or the ROM file (no cartridge) */
                        const uint32_t lw_used = !use_cart ? padded
                                : (_nes.prg == ROM_BUFFER) ? _nes.prg_size : 0u;
                        const uint32_t lw_at = (lw_used + PPU_PAGE_BYTES - 1u) & ~(PPU_PAGE_BYTES - 1u);
                        if (lw_at < ROM_MAX)
                                ppu_predecode_chr_lwram(&_nes.ppu, _nes.chr, _nes.chr_size,
                                                        ROM_BUFFER + lw_at, ROM_MAX - lw_at);
                        if (over && _cart_ram_contig != 0) {
                                /* (a 1 MB cartridge in two halves: the first holds nothing yet) */
                                ppu_predecode_chr(&_nes.ppu, _nes.chr, _nes.chr_size,
                                                  (uint8_t *)CART_RAM_CACHED, _cart_ram_contig);
                        } else if (use_cart) {
                                const uint32_t off = (padded + 15u) & ~15u;
                                if (off < _cart_ram_contig)
                                        ppu_predecode_chr(&_nes.ppu, _nes.chr, _nes.chr_size,
                                                          rom_buf + off, _cart_ram_contig - off);
                                else if (_cart_ram2)
                                        /* the ROM file fills the first bank (a split
                                         * 1 MB cart): the rest goes in the second */
                                        ppu_predecode_chr(&_nes.ppu, _nes.chr, _nes.chr_size,
                                                          (uint8_t *)CART_RAM2_CACHED, _cart_ram2);
                        }
                }
                /* (not low work RAM for code: running from there was
                 * slower on a real Saturn than translating again) */
        }
        return NULL;
}
COLD_END

COLD_CODE
/* Frame counter overlay, on the text layer inside the picture. */
static char *
_append(char *p, const char *s)
{
        while (*s)
                *p++ = *s++;
        return p;
}

static char *
_append_num(char *p, uint32_t v)
{
        char t[12];
        ui_format_uint(t, v);
        return _append(p, t);
}

static void
_show_stats(bool *on)
{
        static uint16_t last_waits, last_ticks;
        char a[64], b[64], c[64], d[64], *p;    /* (longest line ~45 chars) */
        const uint16_t waits = SND_CTRL16(SC_WAITS), ticks = SND_CTRL16(SC_TICKS);

        if (!_show_fps) {
                if (*on) {
                        video_text_clear(21, 5, TEXT_COLS - 5);
                        video_text_clear(22, 5, TEXT_COLS - 5);
                        video_text_clear(23, 5, TEXT_COLS - 5);
                        video_text_clear(24, 5, TEXT_COLS - 5);
                        *on = false;
                }
                last_waits = waits;
                last_ticks = ticks;
                return;
        }
        /* code translation first: a JIT flush, and the most blocks translated
         * in one frame, say whether the master is short of translated code */
        {
                extern uint32_t cpu_sh2_jit_flushes;
                p = _append(c, "fl ");
                p = _append_num(p, cpu_sh2_jit_flushes);
                p = _append(p, " tr ");
                p = _append_num(p, _st_tr);
                p = _append(p, " ");
        }
        /* sound: "waits" = times the sound CPU ran out of frames (the
         * sound holds for a moment); "snd off" = it stopped running */
        if (ticks == last_ticks) {
                /* diagnostics: start-up stage, and whether its loop runs */
                static uint16_t last_loops;
                const uint16_t loops = SND_CTRL16(SC_LOOPS);
                p = _append(p, "snd off s");
                p = _append_num(p, SND_CTRL16(SC_STAGE));
                p = _append(p, loops != last_loops ? " run" : " stop");
                last_loops = loops;
        } else {
                p = _append(p, "waits ");
                p = _append_num(p, (uint16_t)(waits - last_waits));
                /* sound cpu: busiest moment of the last second, and key
                 * offs it gave up waiting for */
                p = _append(p, " snd ");
                p = _append_num(p, SND_CTRL16(SC_BUSY));
                p = _append(p, "%");
                if (_snd_full) {
                        p = _append(p, " q");
                        p = _append_num(p, _snd_full);
                }
                if (SND_CTRL16(SC_TMO)) {
                        p = _append(p, " t");
                        p = _append_num(p, SND_CTRL16(SC_TMO));
                }
                p = _append(p, " r");
                p = _append_num(p, _cart_ram_mb);
                p = _append(p, "M");
        }
        if (_last_save_rc == 0) {
                p = _append(p, " save ok");
        } else if (_last_save_rc > 0) {
                p = _append(p, " save e");
                p = _append_num(p, (uint32_t)_last_save_rc);
        }
        p = _append(p, "     ");
        *p = 0;
        last_waits = waits;
        last_ticks = ticks;
        p = _append(a, "fps ");
        p = _append_num(p, _fps);
        p = _append(p, "/");
        p = _append_num(p, _fps_shown);
        /* pacing: delay in fields (0: shown at the next vblank), frames late (total) */
        p = _append(p, " d");
        p = _append_num(p, (uint32_t)video_delay());
        p = _append(p, " late ");
        p = _append_num(p, video_late);
        p = _append(p, " drop ");
        p = _append_num(p, _dropped);
        /* age of the buttons at the vblank, in 0.1 ms */
        p = _append(p, " pad ");
        p = _append_num(p, _pad_age / 84u);
#ifdef AUTOTEST
        p = _append(a, "st ");
        p = _append_num(p, _dbg_stall);
        p = _append(p, " dr ");
        p = _append_num(p, _dropped);
        p = _append(p, " lt ");
        p = _append_num(p, video_late);
        p = _append(p, " sh ");
        p = _append_num(p, _fps_shown);
#endif
        p = _append(p, "     ");
        *p = 0;
        /* average load, then the longest frame (% of a field) */
        p = _append(b, "cpu1 ");
        p = _append_num(p, _st_master);
        p = _append(p, "/");
        p = _append_num(p, _st_mmax);
        p = _append(p, " cpu2 ");
        p = _append_num(p, _st_slave);
        p = _append(p, "/");
        p = _append_num(p, _st_smax);
        p = _append(p, _jit_on ? " jit" : " nojit");
        /* how long the master waited for the slave to take the frame */
        p = _append(p, " w");
        p = _append_num(p, _st_wmax);
        *p = 0;
        /* slave's drawing work of one frame: pages uploaded (bg, sprite),
         * rows of the second map, and whether the whole map was rebuilt */
        p = _append(d, "pg ");
        p = _append_num(p, _st_bg);
        p = _append(p, " sp ");
        p = _append_num(p, _st_spr);
        p = _append(p, " al ");
        p = _append_num(p, _st_alt);
        p = _append(p, " mf ");
        p = _append_num(p, _st_full);
        /* longest sound render on the slave, % of a field (its share of cpu2) */
        p = _append(p, " snd ");
        p = _append_num(p, _st_snd);
        p = _append(p, "  ");
        *p = 0;
        video_text_clear(21, 5, TEXT_COLS - 5);
        video_text_clear(22, 5, TEXT_COLS - 5);
        video_text_clear(23, 5, TEXT_COLS - 5);
        video_text_clear(24, 5, TEXT_COLS - 5);
        video_text_line(21, 5, a);
        video_text_line(22, 5, b);
        video_text_line(23, 5, c);
        video_text_line(24, 5, d);
        *on = true;
}

static bool
_save_job_run(void)
{
        return _state_write_job(_save_game);
}

static bool _reset_off;                      /* the Reset button does not restart the console */

/* A short message over the picture (cleared after a while) */
static uint32_t _msg_until;
static void
_msg(const char *s)
{
        video_text_clear(25, 5, 30);
        video_text_line(25, 5, s);
        _msg_until = _vblank_count + 120;
}

/* Finish a backup memory write the slave is doing (or was asked to do). */
static void
_save_job_finish(void)
{
        _dmc_job_step(0xFFFF);          /* (no frames for a while: the sample plays on) */
        if (_save_state == 1)
                cpu_dual_slave_notify();
        while (_save_state == 1) {
        }
        if (_save_state >= 2) {
                if (_save_state == 3)
                        _msg("state kept until power off: no room");
                _save_state = 0;
                _reset_off = false;             /* (the backup memory calls switch it on) */
        }
}

static void
_state_save(const game_t *g)
{
        uint32_t len;
        if (g->fds && !_fds_diff) {
                _msg("no states: too many disk sides");
                return;
        }
        _save_job_finish();
        len = nes_state_save(&_nes, _st_raw);
        if (len == 0) {
                _state_of.offset = 0;
                _msg("no state: too much on the disk");
                return;
        }
        _state_len = len;
        _state_set(g);
        _state_packed = state_pack(_st_raw, _state_len, _st_pack, STATE_WORK);
        _msg("state saved");
        if (_state_packed + 256 <= _st_pack_max && _bup_ok) {
                _save_game = g;
                _save_state = 1;
                cpu_dual_slave_notify();
        }
}

/* Disk games: X+Z changes the side (nes_fds_switch), and what it did is
 * shown. Once a frame. */
static void
_fds_sides(void)
{
        const uint16_t xz = PERIPHERAL_DIGITAL_X | PERIPHERAL_DIGITAL_Z;
        const uint16_t now = _pad[0].pressed.raw;
        const uint16_t was = _pad[0].previous.pressed.raw;
        int r;

        if ((now & xz) == xz && (was & xz) != xz &&
            !(now & (PERIPHERAL_DIGITAL_L | PERIPHERAL_DIGITAL_R)) &&
            !nes_fds_switch(&_nes))
                _msg("this disk has one side");
        r = nes_fds_frame(&_nes);
        if (r == 1) {
                _msg("disk out");
        } else if (r >= 2) {
                static char line[] = "side A in";
                line[5] = (char)('A' + r - 2);
                _msg(line);
        }
}

/* Disk games: what the game wrote to its disk, packed for backup memory.
 * False: it does not fit. */
static bool
_fds_pack_changes(void)
{
        const uint32_t len = nes_fds_changes(&_nes, _fds_diff, FDS_RAW_BYTES - 1u);
        _nes.fds.written = 0;
        if (len == 0)
                return false;
        _fds_packed = state_pack(_fds_diff, len, _st_pack, STATE_WORK);
        return true;
}

/* The changes of earlier games back on the disk (when it is loaded) */
static void
_fds_restore(const game_t *g)
{
        uint32_t len;
        if (!_fds_diff)
                return;
        len = _save_read(g, _st_pack, _st_pack_max);
        if (len)
                len = state_unpack(_st_pack, len, _fds_diff, FDS_RAW_BYTES - 1u);
        if (len)
                nes_fds_apply(&_nes, _fds_diff, len);
}

static void
_state_load(const game_t *g)
{
        if (g->fds && !_fds_diff) {
                _msg("no states: too many disk sides");
                return;
        }
        _save_job_finish();
        if (!_state_is(g)) {
                /* not saved since the game started: the one in backup memory */
                bup_device_t dev;
                uint32_t size, len = 0;
                if (_bup_where(g->state_name, &dev, &size) && size <= _st_pack_max &&
                    bup_read(dev, g->state_name, _st_pack) == BUP_OK)
                        len = state_unpack(_st_pack, size, _st_raw,
                                           g->fds ? NES_STATE_MAX_FDS : NES_STATE_MAX);
                if (len == 0) {
                        _msg("no saved state");
                        return;
                }
                _state_len = len;
                _state_set(g);
        }
        if (nes_state_load(&_nes, _st_raw, _state_len) != 0) {
                _state_of.offset = 0;
                _msg("saved state does not fit this version");
                return;
        }
        if (g->fds) {
                /* most of its code translated at once (about 0.2 s), the rest in spare time */
                uint32_t k = 1600;
                while (k-- > 0 && cpu_sh2_ram_ahead()) {
                }
        }
        /* the sound carries on from the state's APU from the next frame */
        _snd_apu_load = _nes.apu;
        _snd_apu_at = _ring_head;
        _snd_apu_pending = 1;
        _msg("state loaded");
}
COLD_END

/* ---- The Reset button ----
 * It makes the SMPC restart the console (an NMI), and what was not saved would be
 * lost. In a game that is switched off (RESDISA): the button leaves the game, which
 * saves, and then the console is restarted from here. Its state is bit 4 of the SMPC's status register, new at
 * each vblank (SMPC manual, 3.1). Taken when it is let go: were it still held
 * when the backup memory calls switch it on again, the console could restart
 * before the save is written. */
static bool _reset_go;                       /* the game is left for a restart */
static uint8_t _reset_n;                     /* fields held; 0x80: not let go yet since the start */
static bool
_reset_pressed(void)
{
        if (!_reset_off) {
                /* never waiting: tried again next frame while the pads are being read */
                const uint8_t mask = cpu_intc_mask_get();
                cpu_intc_mask_set(15);
                if (!_pad_busy && !(SMPC_SF8 & 1)) {
                        SMPC_SF8 = 1;
                        *(volatile uint8_t *)0x2010001FUL = 0x1A;    /* COMREG: RESDISA */
                        _reset_off = true;
                }
                cpu_intc_mask_set(mask);
        }
        if (SMPC_SR8 & 0x10) {
                if (_reset_n < 0x40)
                        _reset_n++;
                return false;
        }
        {
                const bool go = _reset_n >= 4 && _reset_n <= 0x40;
                _reset_n = 0;
                return go;
        }
}

/* (not inlined into main(), which is cold: this is the loop that runs every frame) */
static __attribute__((noinline)) const char *
_run_game(const game_t *g)
{
        const char *err;
        uint32_t last_vblank, m_busy = 0, s_mark = 0;
        uint32_t ahead = 0;             /* frames started for a field still to come */
        uint32_t flips_mark = video_flips;
        bool overlay_on = false;
        int i;

        _show_status("loading", g->name);
        if ((err = _load_game(g)) != NULL)
                return err;

        if (g->fds || _nes.battery)
                _show_status("reading the save", g->name);
        if (g->fds)
                _fds_restore(g);
        if (_nes.battery) {
                save_index(_nes.prg, _nes.prg_size);
                (void)_save_load(g, _nes.wram);
                memcpy(_sram_saved, _nes.wram, SAVE_RAM_BYTES);
                if (_kept_game == g->offset)
                        memcpy(_nes.wram, _sram_kept, SAVE_RAM_BYTES);
        }
        _vjob = -1;
        _vworking = -1;
        _snap_w = 0;
        {
                int k;
                for (k = 0; k < NSNAP; k++) {
                        _snap[k].pals = VIDEO_LW_PALS(k);
                        _snap[k].pals->n = 0;
                }
        }
        _nes.ppu.snap = &_snap[0];
        _nes.alog = &_alog;
        _nes.on_frame = _on_frame;
        _nes.on_dmc_start = _on_dmc_start;
        nes_reset(&_nes);
        _jit_table = _nes.cpu.sh2_jtab;
        _nes.cpu.sh2_jtab = _jit_on ? _jit_table : NULL;
        _alog.count = 0;
        for (i = 0; i < SND_DMC_SLOTS; i++)
                _dmc_cache[i].samples = 0, _dmc_cache[i].src = NULL;
        _dmc_next_at = SND_DMC;
        _dmc_end_level = 0;
        _dmc_dac_seen = 0;                      /* (a new game's count starts at 0) */
        _dropped = 0;
        {
                extern uint32_t cpu_sh2_jit_flushes;
                cpu_sh2_jit_flushes = 0;
        }
        _snd_reset();
        _snd_waves_exp(_nes.mapper == 85 ? 1 : _nes.mapper == 19 ? 2 : 0);
        _snd_waits_mark = SND_CTRL16(SC_WAITS);

        /* Always keep NES RAM in work ram and preserve the full SH-2 cache. */
        video_delay_min = g->fds ? 1 : 0;        /* (new code to translate makes more long frames) */
        video_low_lag = _settings.low_lag;
        video_game_begin();
        FRT_TCR = (uint8_t)((FRT_TCR & ~3) | 1);
        s_mark = _s_busy;
        _in_game = true;
        if (!_state_is(g))
                _state_of.offset = 0;              /* (one game's state in memory) */
#ifdef AUTOTEST
        _auto_phase_set(1);
#endif
        /* the first picture (the loop runs each frame's vblank part, then
         * the next picture) */
        _frame_field = video_field();
        nes_run_frame_top(&_nes, NULL, 0);
        last_vblank = _vblank_count;
        _fps_vblank_mark = _vblank_count;
        _frames_this_second = 0;

        _reset_off = _reset_go = false;
        _reset_n = 0x80;
        while (true) {
                _m_beat = _m_beat + 1;
                _m_where = 1;
                _buttons();
                if (_handle_system_buttons() || (_reset_go = _reset_pressed()))
                        break;
                {
                        /* R + X: save state, R + Y: load state */
                        const uint16_t now = _pad[0].pressed.raw;
                        const uint16_t was = _pad[0].previous.pressed.raw;
                        if (now & PERIPHERAL_DIGITAL_R) {
                                if ((now & ~was) & PERIPHERAL_DIGITAL_X)
                                        _state_save(g);
                                else if ((now & ~was) & PERIPHERAL_DIGITAL_Y)
                                        _state_load(g);
                        }
                }
                if (g->fds) {
                        _fds_sides();
                }
                if (_msg_until && (int32_t)(_vblank_count - _msg_until) >= 0) {
                        video_text_clear(25, 5, 30);
                        _msg_until = 0;
                }
                _nes.mic = 0;                   /* (either pad's C sets it) */
                _nes.pad[0] = _read_pad(0);
                _nes.pad[1] = _read_pad(1);

                {
                        /* the vblank part first (the game reads these
                         * buttons there), then the picture: it shows their
                         * effect and goes to the screen straight away */
                        const uint16_t t0 = _frt();
                        _frame_t0 = t0;
                        /* the field this frame starts in; frames run back
                         * to back (catching up) take the following fields */
                        {
                                const uint32_t now = video_field();
                                _frame_field = ((int32_t)(now - (_frame_field + 1)) > 0)
                                        ? now : _frame_field + 1;
                                /* A frame made up for puts all later ones a field
                                 * ahead of the display, and so on the screen a field
                                 * later than need be: after half a second of that,
                                 * back to this field (one frame is not shown).
                                 * With low input delay: at once. */
                                ahead = ((int32_t)(_frame_field - now) > 0) ? ahead + 1 : 0;
                                if (ahead > (_settings.low_lag ? 0 : 30)) {
                                        _frame_field = now;
                                        ahead = 0;
                                }
                        }
                        _m_where = 2;
                        nes_run_frame_bottom(&_nes);
                        nes_run_frame_top(&_nes, NULL, 0);
                        _m_where = 3;
                        {
                                uint16_t d = (uint16_t)(_frt() - t0);
                                if (_m_wait > _m_wmax)
                                        _m_wmax = _m_wait;
                                d = (uint16_t)(d - (uint16_t)_m_wait);
                                _m_wait = 0;
                                m_busy += d;
                                if (d > _m_max)
                                        _m_max = d;
                        }
                }
                _frames_this_second++;

                if (_save_state >= 2)
                        _save_job_finish();

                /* Pace to the display: one NES frame per vblank on average.
                 * A frame that ran long is made up by the next ones (up to
                 * 2 frames behind), so uneven games keep their speed. */
                last_vblank++;
                if ((int32_t)(_vblank_count - last_vblank) > 2)
                        last_vblank = _vblank_count - 2;
                while ((int32_t)(_vblank_count - last_vblank) < 0) {
                        if (g->fds)
                                (void)cpu_sh2_ram_ahead();   /* (a block at a time) */
                }

                if (_vblank_count - _fps_vblank_mark >= 60) {
                        _fps = _frames_this_second;
                        _frames_this_second = 0;
                        _fps_shown = video_flips - flips_mark;
                        flips_mark = video_flips;
                        {
                                const uint32_t span = (_vblank_count - _fps_vblank_mark) * (FRT_PER_SEC / 60);
                                const uint32_t sb = _s_busy;
                                _st_master = m_busy * 100 / span;
                                _st_mmax = _m_max * 100 / (FRT_PER_SEC / 60);
                                _st_smax = _s_max * 100 / (FRT_PER_SEC / 60);
                                _st_wmax = _m_wmax * 100 / (FRT_PER_SEC / 60);
                                _m_max = 0;
                                _s_max = 0;
                                _m_wmax = 0;
                                {
                                        extern uint32_t cpu_sh2_jit_frame_max;
                                        _st_tr = cpu_sh2_jit_frame_max;
                                        cpu_sh2_jit_frame_max = 0;
                                        _st_bg = video_c_bg;
                                        _st_spr = video_c_spr;
                                        _st_alt = video_c_alt;
                                        _st_full = video_c_full;
                                        _st_snd = _snd_max * 100u / (FRT_PER_SEC / 60);
                                        _snd_max = 0;
                                }
                                _st_slave = (sb - s_mark) * 100 / span;
                                s_mark = sb;
                                m_busy = 0;
                        }
                        _fps_vblank_mark = _vblank_count;
                        _show_stats(&overlay_on);
                }
        }

        _save_job_finish();
        _msg_until = 0;
        _stop_pipeline();
        cpu_cache_purge();                   /* the slave used the packer */
        if (_nes.battery && memcmp(_nes.wram, _sram_saved, SAVE_RAM_BYTES) != 0) {
                _show_status("saving", g->name);
                if (_save_write(g, _nes.wram, 1)) {
                        if (_kept_game == g->offset)
                                _kept_game = 0;
                } else {
                        memcpy(_sram_kept, _nes.wram, SAVE_RAM_BYTES);
                        _kept_game = g->offset;
                        err = "NOT SAVED: make room, start it again";
                }
        }
        if (g->fds && _fds_diff && _nes.fds.written) {
                _show_status("saving", g->name);
                if (!_fds_pack_changes())
                        err = "NOT SAVED: too much on the disk";
                else if (!_bup_put(g->save_name, g->name, _st_pack, _fds_packed, _st_pack_max))
                        err = "NOT SAVED: backup memory is full";
        }
        smpc_smc_resenab_call();             /* the Reset button restarts the console again */
        if (_reset_go && err == NULL) {
                /* (what was not saved is not thrown away: then the list, with the message) */
                const uint32_t t = _vblank_count;
                smpc_smc_nmireq_call();          /* as if the button had been pressed */
                while (_vblank_count - t < 60) {
                }
                smpc_smc_sysres_call();          /* (still here: the other way) */
        }
        return err;
}

COLD_CODE
int
main(void)
{
        const char *message = NULL;

        cpu_dual_comm_mode_set(CPU_DUAL_ENTRY_POLLING);
        cpu_dual_slave_set(_slave_entry);

        _show_status("saturNES", NULL);
        save_work(SAVE_WORK);
        _bup_start();
        _settings_load();
        _bup_move();
#ifdef AUTO_WIDE
        _settings.wide = 1;
#endif
#ifdef AUTO_SET
        _settings.small_pool = ((AUTO_SET) >> 1) & 1;
#endif
        video_set_wide(_settings.wide);
        _read_game_list();
        if (_folder_count == 0)
                message = (_pak_fad == 0) ? "games.pak not found" : NULL;

        while (true) {
                _menu(message);
                message = _run_game(&_game);
        }

        return 0;
}
COLD_END

COLD_CODE
/* NES waveforms for the sound driver (see snd/driver.c) */
static void
_snd_put16(unsigned long off, unsigned short v)
{
        *SND_RAM(off) = v;
}

static int _snd_exp = -1;               /* the extra chip's waves in sound RAM: 0 VRC6, 1 VRC7, 2 the N163's (the logic writes them) */

static void
_snd_waves(void)
{
        snd_fill_waves(_snd_put16);
        _snd_exp = -1;
}

/* The extra sound chip's waves for the game that starts (with the sound
 * driver reset: nothing plays) */
static void
_snd_waves_exp(int kind)
{
        if (_snd_exp != kind && kind != 2)
                snd_fill_exp(_snd_put16, kind);
        _snd_exp = kind;
}

static void _snd_clear_regs(void);

/* Load the sound driver into sound RAM and start the 68000. The sound CPU
 * must not be held off for long (Sega's technical bulletin 51 says no more
 * than 0.5 s), so everything slow happens with it running an empty program,
 * and it is off only while the driver is copied in. */
static void
_snd_start(void)
{
        volatile uint16_t *d = SND_RAM(SND_CODE);
        volatile uint16_t *ram = SND_RAM(0);
        uint32_t i;

        smpc_smc_sndon_call();                          /* reset it first */
        for (i = 0; i < 0x80000 / 2; i++)               /* now runs zeros */
                ram[i] = 0;
        _snd_waves();
        smpc_smc_sndoff_call();
        for (i = 0; i < 20000; i++) {
        }
        _snd_clear_regs();
        for (i = 0; i < 0x100 / 2; i++)
                SND_CTRL16(i * 2) = 0;
        SND_CTRL16(SC_FLAGS) = 0;       /* the SCSP loops before LEA (as Ymir has it) */
        for (i = 0; i < sizeof(snd_driver) / 2; i++)
                d[i] = (uint16_t)((snd_driver[i * 2] << 8) | snd_driver[i * 2 + 1]);
        if (sizeof(snd_driver) & 1)
                d[i] = (uint16_t)(snd_driver[i * 2] << 8);
        smpc_smc_sndon_call();
}

/* Is the driver running (its tick counter moving)? ~50 ms at most. */
static bool
_snd_alive(void)
{
        const uint16_t t0 = SND_CTRL16(SC_TICKS);
        uint32_t i;

        for (i = 0; i < 400000; i++)
                if (SND_CTRL16(SC_TICKS) != t0)
                        return true;
        return false;
}

/* Silence every slot and the effects DSP. Whatever ran before (the BIOS,
 * an ODE's menu) may have left them set up; on real hardware the DSP keeps
 * running its program with the sound CPU halted, writing its delay buffer
 * into sound RAM and mixing into the output. */
static void
_snd_clear_regs(void)
{
        uint32_t i;
        int slot;

        scsp_mvol_set(scsp_mvol_pack(true, false, 15));         /* 512 KB */
        for (slot = 0; slot < 32; slot++) {
                int w;
                for (w = 0; w < 12; w++)
                        ((volatile uint16_t *)0x25B00000UL)[slot * 16 + w] = 0;
        }
        scsp_slot_kyonex_execute();
        for (i = 0; i < 0x400 / 2; i++)                       /* MPRO */
                ((volatile uint16_t *)0x25B00800UL)[i] = 0;
        for (i = 0; i < 0xC0 / 2; i++)                        /* COEF, MADRS */
                ((volatile uint16_t *)0x25B00700UL)[i] = 0;
        for (i = 0; i < 0x280 / 2; i++)                       /* TEMP, MEMS */
                ((volatile uint16_t *)0x25B00C00UL)[i] = 0;
        /* RBL = 0 (8K words), RBP (in 8 KB units): unused space */
        *(volatile uint16_t *)0x25B00402UL = (uint16_t)(SND_DSP_BUF >> 13);
}

static void
_sound_init(void)
{
        /* Halt the sound CPU (the BIOS sound driver), take over the SCSP,
         * then start our driver (must precede INTBACK). */
        scsp_init();
        _snd_clear_regs();
        _snd_start();
        if (!_snd_alive()) {                         /* once more */
                smpc_smc_sndoff_call();
                _snd_clear_regs();
                _snd_start();
        }
}
COLD_END

static void
_jit_purge(void)
{
        cpu_cache_purge();
}

static void
_jit_purge_range(const void *addr, uint32_t bytes)
{
        uintptr_t p = (uintptr_t)addr & ~(uintptr_t)15;
        const uintptr_t end = (uintptr_t)addr + bytes;
        for (; p < end; p += 16)
                *(volatile uint32_t *)((p & 0x1FFFFFF0UL) | 0x40000000UL) = 0;
}

/* The BIOS's SCU interrupt dispatcher saves r0-r7, PR and GBR, not MACH and
 * MACL (Yaul's scu/ic.h shows its code), and the handlers are plain C, which
 * uses the multiplier freely. An interrupt between a multiplication and the
 * read of its result (mul.l; sts macl) gave the interrupted code the
 * handler's product: ppu_begin_line stored through such an address, a CPU
 * address error (Rad Racer II, every few minutes; the freeze with the dark
 * green screen). Every SCU handler now runs inside a wrapper that keeps them. */
static scu_ic_ihr_t _ihr_orig[14];
#define MAC_WRAP(i)                                                             \
static void _mac_wrap##i(void)                                                  \
{                                                                               \
        uint32_t h, l;                                                          \
        __asm__ volatile ("sts mach,%0\n\tsts macl,%1" : "=r" (h), "=r" (l)); \
        _ihr_orig[i]();                                                         \
        __asm__ volatile ("lds %0,mach\n\tlds %1,macl" : : "r" (h), "r" (l)    \
                          : "mach", "macl");                                    \
}
MAC_WRAP(0) MAC_WRAP(1) MAC_WRAP(2) MAC_WRAP(3) MAC_WRAP(4) MAC_WRAP(5) MAC_WRAP(6)
MAC_WRAP(7) MAC_WRAP(8) MAC_WRAP(9) MAC_WRAP(10) MAC_WRAP(11) MAC_WRAP(12) MAC_WRAP(13)

COLD_CODE
static void
_mac_wrap_all(void)
{
        static const scu_ic_ihr_t w[14] = {
                _mac_wrap0, _mac_wrap1, _mac_wrap2, _mac_wrap3, _mac_wrap4,
                _mac_wrap5, _mac_wrap6, _mac_wrap7, _mac_wrap8, _mac_wrap9,
                _mac_wrap10, _mac_wrap11, _mac_wrap12, _mac_wrap13
        };
        int i;
        for (i = 0; i < 14; i++) {
                _ihr_orig[i] = scu_ic_ihr_get((scu_ic_interrupt_t)(SCU_IC_INTERRUPT_VBLANK_IN + i));
                scu_ic_ihr_set((scu_ic_interrupt_t)(SCU_IC_INTERRUPT_VBLANK_IN + i), w[i]);
        }
}

void
user_init(void)
{
        int i;

        cpu_sh2_jit_purge = _jit_purge;             /* on full JIT flush */
        cpu_sh2_jit_purge_range = _jit_purge_range; /* per-block/link purge */

        _sound_init();
        _cart_ram_init();
        smpc_peripheral_init();
        _pad_ihr = scu_ic_ihr_get(SCU_IC_INTERRUPT_SYSTEM_MANAGER);
        scu_ic_ihr_set(SCU_IC_INTERRUPT_SYSTEM_MANAGER, _pad_interrupt);
        cpu_intc_ihr_set(CPU_INTC_INTERRUPT_FRT_OCI, _pad_send);
        cpu_intc_ihr_set(CPU_INTC_INTERRUPT_ILLEGAL_INSTRUCTION, saturnes_mexc4);
        cpu_intc_ihr_set(CPU_INTC_INTERRUPT_ILLEGAL_SLOT, saturnes_mexc6);
        cpu_intc_ihr_set(CPU_INTC_INTERRUPT_CPU_ADDRESS_ERROR, saturnes_mexc9);
        cpu_intc_ihr_set(CPU_INTC_INTERRUPT_DMA_ADDRESS_ERROR, saturnes_mexc10);
        FRT_TCR = (uint8_t)((FRT_TCR & ~3) | 1);
        cd_block_init();


        /* Pattern page pool */
        for (i = 0; i < POOL_PAGES; i++)
                _pool[i].data = _pool_mem[i];

        video_init(&nes_palette_555[0][0], _pool, &_pool_mem[0][0]);
        vdp2_tvmd_display_res_set(VDP2_TVMD_INTERLACE_NONE, VDP2_TVMD_HORZ_NORMAL_A,
            VDP2_TVMD_VERT_240);

        vdp_sync_vblank_in_set(_vblank_in_handler, NULL);
        vdp_sync_vblank_out_set(_vblank_out_handler, NULL);

        vdp2_tvmd_display_set();
        vdp2_sync();
        vdp2_sync_wait();
        _mac_wrap_all();                            /* last: after every handler is set */
}
COLD_END

static void
_vblank_out_handler(void *work __unused)
{
        if (!_pad_early)
                _pad_issue();
}
