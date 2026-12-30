/*
 * cpu6502_jit.c - translation of 6502 code into SH-2 code for the assembly
 * core (cpu6502_sh2.sx). SH-2 builds only.
 *
 * A block is a straight run of instructions starting at a jump target and
 * ending after the first jump, branch, return, CLI/PLP, or before anything
 * that cannot be translated (or at ~120 cycles). For each instruction the
 * opcode's template (generated with the core: the handler body with operand
 * bytes as patched immediates and no dispatch) is copied, so a block runs
 * exactly like the interpreter would, cycle for cycle, minus the fetching,
 * decoding and dispatching. Only code in ROM is translated (it never
 * changes), or in an FDS game's RAM (see "code in RAM"), and only blocks that fit in the current code region. The core
 * enters a block only when the remaining budget covers its worst case, so
 * the run ends at the same instruction as when interpreting.
 */
#include "cpu6502.h"
#include "ppu.h"

#ifdef __sh__

typedef struct {
    const uint16_t *code;
    uint16_t bytes, flags;               /* flags 1: ends a block */
    const uint16_t *rel;                 /* { offset, kind } ..., 0xFFFF */
    uint16_t maxc, pad;
} tpl_t;
/* by opcode. Those jit_emit.h always makes itself have only the cycles and
 * flags here (code: not 0) */
extern const tpl_t cpu_sh2_jit_tpl[256];

typedef struct {                         /* layout used by .Ljit_next */
    uint32_t host;
    uint16_t pc, max;
    const void *code;
    uint16_t hits;
    uint8_t lru, pad;                    /* lru: in the first of a pair */
} jent_t;

#define JTAB_N      2048
#define JCODE_WORDS (116 * 1024 / 2)   /* (more comes from main.c: cpu_sh2_jit_extra) */
#define BLOCK_MAXC  120
#define BLOCK_MAXI  40

#define JFAST_N     512                  /* direct-mapped, after the table: recent hits,
                                          * and addresses known to have no block */
jent_t cpu_sh2_jit_tab[JTAB_N + JFAST_N];
#define jtab cpu_sh2_jit_tab

static jent_t *fast_of(uint32_t host)    /* same index as .Ljit_next */
{
    return &jtab[JTAB_N + ((host ^ (host >> 9)) & (JFAST_N - 1))];
}
static uint16_t jcode[JCODE_WORDS] __attribute__((aligned(16)));
static uint32_t jcode_used;
static const uint8_t op_len[256];
/* Code space: arena 0, then arenas 1 and 2 (the frontend may add them);
 * when all are full everything is flushed. */
static uint16_t *jarena[3] = { jcode, 0, 0 };
static uint32_t jarena_words[3] = { JCODE_WORDS, 0, 0 };
static uint32_t jcur;                     /* arena in use */
#define jbuf  (jarena[jcur])
#define jcap  (jarena_words[jcur])
/* The host memory blocks may be translated from: the PRG ROM, and a second
 * copy (bank cache). */
static const uint8_t *cpu_sh2_jrom[4];
#define rom_lo  cpu_sh2_jrom[0]
#define rom_hi  cpu_sh2_jrom[1]
#define rom2_lo cpu_sh2_jrom[2]
#define rom2_hi cpu_sh2_jrom[3]
static uint16_t jfixed_lo = 0xFFFFu;         /* start of contiguous fixed PRG region */
static void flush_all(void);
static uint32_t jcode_words(void)            /* code space used, of all */
{
    return jcode_used + (jcur > 0 ? jarena_words[0] : 0) + (jcur > 1 ? jarena_words[1] : 0);
}
static uint32_t jcode_all(void)
{
    return jarena_words[0] + jarena_words[1] + jarena_words[2];
}

/* ---- code in RAM (FDS games; the 32 KB at $6000-$DFFF, then the BIOS) ----
 * It is translated too. A page that has translated code gets no entry in the
 * CPU's write map, so every store there comes to cpu_sh2_ram_write:
 *  - to a byte of translated code: the blocks of that 8 KB window are forgotten
 *    (links never leave a window), the running one ends here, and from now on
 *    the instruction with that byte is left to the interpreter (it is one that
 *    the game changes: an operand, mostly);
 *  - to another byte: just stored; a page with many such stores in a frame (its
 *    variables are there) is not translated any more, and stored to directly.
 * New code from the disk starts afresh (cpu_sh2_ram_loaded).
 * After the 40 KB (jram): a bit for each byte of translated code, a bit for each
 * byte that changed, two bytes for each page, and what is needed for:
 *
 * Translating ahead. Where a block's end can go is known: those places are queued,
 * and translated in the time left over in a frame (cpu_sh2_ram_ahead, called while
 * the frame waits for the display) or at once when a state is loaded. So a new part of a
 * game finds most of its code ready, instead of taking a few long frames.
 * The table has two places for an address, too few for so many blocks: one that
 * loses its place is kept aside (JR_SIDE) and put back when it is needed again. */
/* (see "blocks without a place in the table") */
typedef struct { uint32_t key, code; } rside_t;   /* key: offset in the ROM | 8 KB window << 20 | most cycles << 22; 0: free */
static rside_t *rside;
static rside_t *store;                       /* (see "the store") */
static uint32_t store_n;
static uint32_t rside_n;
static uint8_t *jram;                        /* 0: a cartridge game */
static cpu6502_t *jcpu;
static uint32_t jq_in, jq_out;
static uint8_t jq_near;                      /* much code space used: only what is near */
static uint16_t jback = 7;                   /* a JMP back less than this may close a wait loop */
#define JR_CODE  (jram + 0xA000u)
#define JR_VAR   (jram + 0xB000u)
#define JR_COUNT (jram + 0xC000u)            /* stores beside the code this frame */
#define JR_NOT   (jram + 0xC080u)            /* 1: not translated */
#define JR_SEEN  (jram + 0xC100u)            /* a bit for each byte: jumped to, as far as known */
                                             /* (the BIOS too) */
#define JR_QUEUE ((uint16_t *)(void *)(jram + 0xD500u))   /* of those, to translate ahead */
#define JQ_N     2048u
#define JR_SIDE  ((jside_t *)(void *)(jram + 0xE500u))    /* blocks without a place in the table */
#define JS_N     1024u
#define JA_FAR   11u                         /* 16ths of the code space: translate everything known ahead */
#define JA_NEAR  14u                         /* ... and what is next to code that ran */
#define JR_BYTES 0x10500u
typedef struct { uint16_t pc, max; const void *code; } jside_t;
#define JR_STORES 64u

/* Call before cpu_sh2_jit_init. mem: 0 for cartridge games. */
void cpu_sh2_jit_ram_code(uint8_t *mem)
{
    /* The core stops at a JMP back less than 7 bytes; FDS games: 13 (Metroid
     * waits with TAY, LDA $1A, BNE out, JMP). Cartridge games keep the 7 the
     * core was tuned with. */
    extern uint16_t cpu_sh2_jmp_back[];
    uint32_t i;
    jram = mem;
    jback = mem ? 13 : 7;
    jq_in = jq_out = 0;
    jq_near = 0;
    cpu_sh2_jmp_back[0] = (uint16_t)(0xE100u | jback);   /* mov #,r1 */
    if (mem)
        for (i = 0xA000u; i < JR_BYTES; i++)
            mem[i] = 0;
}

/* (all of this small rather than fast: it is not in cartridge games' way) */
#pragma GCC push_options
#pragma GCC optimize ("Os")
/* a place in the RAM that is jumped to */
static __attribute__((noinline)) void ram_want(uint32_t pc)
{
    const uint32_t off = pc - 0x6000u;
    const uint8_t bit = (uint8_t)(1u << (off & 7));
    if (off >= 0xA000u || (JR_SEEN[off >> 3] & bit) || jq_in - jq_out >= JQ_N)
        return;
    JR_SEEN[off >> 3] |= bit;
    JR_QUEUE[jq_in++ & (JQ_N - 1u)] = (uint16_t)pc;
}

static void ram_unwant(uint32_t pc)
{
    pc -= 0x6000u;
    JR_SEEN[pc >> 3] &= (uint8_t)~(1u << (pc & 7));
}

/* a block kept aside for pc (0: none), or a free place there for one */
static __attribute__((noinline)) jside_t *ram_side(uint32_t pc)
{
    jside_t *s = &JR_SIDE[(pc ^ (pc >> 7)) & (JS_N - 1u)];
    uint32_t k;
    for (k = 0; k < 6u; k++) {
        if (s->pc == pc)
            return s;
        if (++s == JR_SIDE + JS_N)
            s = JR_SIDE;
    }
    return 0;
}

static __attribute__((noinline)) void ram_aside(const jent_t *e)
{
    jside_t *s = &JR_SIDE[((uint32_t)e->pc ^ ((uint32_t)e->pc >> 7)) & (JS_N - 1u)];
    uint32_t k;
    for (k = 0; k < 6u; k++) {
        if (s->pc == 0) {
            s->pc = e->pc;
            s->max = e->max;
            s->code = e->code;
            return;
        }
        if (++s == JR_SIDE + JS_N)
            s = JR_SIDE;
    }
}

/* the block for pc put back in the table, at e (whose block goes aside) */
static __attribute__((noinline)) int ram_back(jent_t *e, uint32_t host, uint32_t pc)
{
    jside_t *const s = ram_side(pc);
    jside_t b;
    if (!s)
        return 0;
    b = *s;
    s->pc = 0;
    if (e->host)
        fast_of(e->host)->host = 0;
    fast_of(host)->host = 0;
    if (e->code)
        ram_aside(e);
    e->host = host;
    e->pc = (uint16_t)pc;
    e->max = b.max;
    e->code = b.code;
    e->hits = 0;
    return 1;
}

static __attribute__((noinline)) void ram_side_clear(uint32_t lo, uint32_t hi)
{
    uint32_t i;
    for (i = 0; i < JS_N; i++)
        if (JR_SIDE[i].pc >= lo && JR_SIDE[i].pc < hi)
            JR_SIDE[i].pc = 0;
}

/* no translated code in the window w (0-3) of the RAM: stores go straight there (4: the BIOS) */
static __attribute__((noinline)) void ram_open(uint32_t w)
{
    uint32_t i;
    ram_side_clear(0x6000u + w * 0x2000u, 0x8000u + w * 0x2000u);
    if (w < 4) {
        for (i = 0; i < 0x400u; i++)
            JR_CODE[w * 0x400u + i] = 0;
        for (i = w * 32u; i < w * 32u + 32u; i++)
            jcpu->wmap[0x60u + i] = jram + (i << 8);
    }
    /* the places known there: again */
    for (i = w * 0x2000u; i < w * 0x2000u + 0x2000u; i++) {
        const uint8_t s = JR_SEEN[i >> 3];
        if (!s)
            i |= 7u;
        else if (s & (1u << (i & 7))) {
            JR_SEEN[i >> 3] = (uint8_t)(s & ~(1u << (i & 7)));
            ram_want(0x6000u + i);
        }
    }
}

static void ram_forget(uint32_t w)
{
    cpu_sh2_jit_forget(jram + w * 0x2000u, jram + w * 0x2000u + 0x2000u);
    ram_open(w);
    cpu_map_changed(jcpu);                   /* (ends the running block) */
}

/* a store to $6000 + off, in a page without an entry in the write map */
void cpu_sh2_ram_write(uint32_t off, uint8_t v)
{
    const uint32_t bit = 1u << (off & 7);
    if (jram[off] == v)
        return;
    jram[off] = v;
    if (JR_CODE[off >> 3] & bit) {
        JR_VAR[off >> 3] |= (uint8_t)bit;
        ram_forget(off >> 13);
    } else if (++JR_COUNT[off >> 8] >= JR_STORES) {
        JR_NOT[off >> 8] = 1;
        ram_forget(off >> 13);
    }
}

/* once a frame */
void cpu_sh2_ram_frame(void)
{
    uint32_t i;
    for (i = 0; i < 128; i++)
        JR_COUNT[i] = 0;
}

/* len bytes from $6000 + off were written past the CPU: new code */
void cpu_sh2_ram_loaded(uint32_t off, uint32_t len)
{
    uint32_t p, i, any = 0;
    for (p = off >> 8; p <= (off + len - 1u) >> 8; p++) {
        any |= JR_NOT[p] | (jcpu->wmap[0x60u + p] == 0);
        JR_NOT[p] = 0;
        for (i = p * 32u; i < p * 32u + 32u; i++) {
            any |= JR_VAR[i];
            JR_VAR[i] = 0;
            JR_SEEN[i] = 0;
        }
    }
    if (any && jcode_words() > jcode_all() / 4u) {
        cpu_sh2_jit_flush();                 /* (the old code's space, while the screen waits) */
        cpu_map_changed(jcpu);
    } else if (any)
        for (p = off >> 13; p <= (off + len - 1u) >> 13; p++)
            ram_forget(p);
    if (off + len == 0x8000u)
        for (i = 0x7FF6u; i < 0x8000u; i += 2)       /* the game's NMI, reset, IRQ */
            ram_want(jram[i] | ((uint32_t)jram[i + 1] << 8));
}

#pragma GCC pop_options

/* how much of the code at $6000 + off may be translated: up to a byte that
 * changes, or the end of the pages with code */
static uint32_t ram_room(uint32_t off)
{
    uint32_t k;
    for (k = 0; k < 3u * BLOCK_MAXI; k++) {
        const uint32_t a = off + k;
        if (a >= 0x8000u || JR_NOT[a >> 8] || (JR_VAR[a >> 3] & (1u << (a & 7))))
            break;
    }
    return k;
}

static __attribute__((noinline)) void ram_translated(uint32_t off, uint32_t len)
{
    jcpu->wmap[0x60u + (off >> 8)] = 0;
    jcpu->wmap[0x60u + ((off + len - 1u) >> 8)] = 0;
    for (; len--; off++)
        JR_CODE[off >> 3] |= (uint8_t)(1u << (off & 7));
}

void cpu_sh2_jit_fixed(uint16_t lo)
{
    jfixed_lo = lo;
}

void cpu_sh2_jit_rom2(const void *mem, uint32_t size)
{
    rom2_lo = mem;
    rom2_hi = mem ? (const uint8_t *)mem + size : 0;
    flush_all();
    if (cpu_sh2_jit_purge)
        cpu_sh2_jit_purge();
}

/* Forget the blocks translated from host bytes [lo, hi) (a bank cache slot
 * getting another bank). Links stay inside an 8 KB window, which is one
 * slot, so no other block jumps into them. Their code space is only
 * reclaimed at the next flush. */
void cpu_sh2_jit_forget(const void *lo, const void *hi)
{
    uint32_t i;
    cpu_sh2_jit_side(rside);
    for (i = 0; i < JTAB_N + JFAST_N; i++)
        if (jtab[i].host >= (uint32_t)lo && jtab[i].host < (uint32_t)hi) {
            jtab[i].host = 0;
            jtab[i].code = 0;
            jtab[i].hits = 0;
        }
    if (cpu_sh2_jit_purge)
        cpu_sh2_jit_purge();
}

void cpu_sh2_jit_flush(void)
{
    flush_all();
    if (cpu_sh2_jit_purge)
        cpu_sh2_jit_purge();
}
void (*cpu_sh2_jit_purge)(void);
void (*cpu_sh2_jit_purge_range)(const void *addr, uint32_t bytes);

static inline void purge_range(const void *addr, uint32_t bytes)
{
    if (cpu_sh2_jit_purge_range)
        cpu_sh2_jit_purge_range(addr, bytes);
    else if (cpu_sh2_jit_purge)
        cpu_sh2_jit_purge();
}
uint32_t cpu_sh2_jit_blocks;

static const uint8_t op_len[256] = {
    1,2,1,2,2,2,2,2,1,2,1,2,3,3,3,3, 2,2,1,2,2,2,2,2,1,3,1,3,3,3,3,3,
    3,2,1,2,2,2,2,2,1,2,1,2,3,3,3,3, 2,2,1,2,2,2,2,2,1,3,1,3,3,3,3,3,
    1,2,1,2,2,2,2,2,1,2,1,2,3,3,3,3, 2,2,1,2,2,2,2,2,1,3,1,3,3,3,3,3,
    1,2,1,2,2,2,2,2,1,2,1,2,3,3,3,3, 2,2,1,2,2,2,2,2,1,3,1,3,3,3,3,3,
    2,2,2,2,2,2,2,2,1,2,1,2,3,3,3,3, 2,2,1,2,2,2,2,2,1,3,1,3,3,3,3,3,
    2,2,2,2,2,2,2,2,1,2,1,2,3,3,3,3, 2,2,1,2,2,2,2,2,1,3,1,3,3,3,3,3,
    2,2,2,2,2,2,2,2,1,2,1,2,3,3,3,3, 2,2,1,2,2,2,2,2,1,3,1,3,3,3,3,3,
    2,2,2,2,2,2,2,2,1,2,1,2,3,3,3,3, 2,2,1,2,2,2,2,2,1,3,1,3,3,3,3,3,
};

static void op_info_init(void);
void cpu_sh2_jit_init(cpu6502_t *c, const uint8_t *rom, uint32_t size)
{
    uint32_t i;
    for (i = 0; i < JTAB_N + JFAST_N; i++) {
        jtab[i].host = 0;
        jtab[i].code = 0;
        jtab[i].hits = 0;
    }
    op_info_init();
    store_n = 0;
    store = 0;
    jcpu = c;
    jcode_used = 0;
    jcur = 0;
    rom_lo = rom;
    rom_hi = rom + size;
    rom2_lo = rom2_hi = 0;
    c->sh2_jtab = jtab;
    if (cpu_sh2_jit_purge)
        cpu_sh2_jit_purge();
}

/* Exits left unlinked because a frame's translations were used up: made
 * plain exits for now, and set back to "link me" at the next frame (code
 * is only ever reused after a flush, which forgets them). */
#define DEFER_MAX 256
static uint16_t *deferred[DEFER_MAX];         /* (their first two words are always LINK_W0, W1: link_exit) */
#define LINK_W0 0xC618u                      /* mov.l @(96,GBR),r0 */
#define LINK_W1 0x400Bu                      /* jsr @r0 */
static uint32_t ndefer;

uint32_t cpu_sh2_jit_flushes;
static void flush_all(void)
{
    uint32_t i;
    cpu_sh2_jit_flushes++;
    ndefer = 0;
    cpu_sh2_jit_side(rside);
    if (jram && jcpu) {
        for (i = 0; i < 0x1400u; i++)
            JR_SEEN[i] = 0;
        jq_in = jq_out = 0;
        jq_near = 0;
        for (i = 0; i < 5; i++)
            ram_open(i);
    }
    for (i = 0; i < JTAB_N + JFAST_N; i++) {
        jtab[i].host = 0;
        jtab[i].code = 0;
        jtab[i].hits = 0;
    }
    jcode_used = 0;
    jcur = 0;
}

/* Code arena i (1 or 2; NULL: none). Flushes everything. */
void cpu_sh2_jit_extra(int i, void *mem, uint32_t bytes)
{
    jarena[i] = (uint16_t *)(((uintptr_t)mem + 15) & ~(uintptr_t)15);
    jarena_words[i] = (mem && bytes > 64) ? (bytes - 16) / 2 : 0;
    flush_all();
    if (cpu_sh2_jit_purge)
        cpu_sh2_jit_purge();
}

#define LINK_WORDS 9                     /* link area, then the plain exit */

#include "jit_emit.h"

static int translate(cpu6502_t *c, const uint8_t *host, uint16_t pc0, jent_t *e, int may_flush);
static uint32_t jahead_last;                 /* address of the last block's last instruction */

/* Translations allowed in the current frame (set by the emulator each
 * frame): a burst of new code (a new level, a flush) is spread over a few
 * frames instead of making one frame very long. */
uint32_t cpu_sh2_jit_budget = 0xFFFFFFFFu;
uint32_t cpu_sh2_jit_frame_max;

/* Once a frame, between frames: a new translation budget, deferred links
 * armed again. */
void cpu_sh2_jit_frame(uint32_t budget)
{
    uint32_t i;
    for (i = 0; i < ndefer; i++) {
        deferred[i][0] = LINK_W0;
        deferred[i][1] = LINK_W1;
        purge_range(deferred[i], 4);
    }
    ndefer = 0;
    {
        static uint32_t last;
        const uint32_t used = last - cpu_sh2_jit_budget;
        if (last >= cpu_sh2_jit_budget && used > cpu_sh2_jit_frame_max)
            cpu_sh2_jit_frame_max = used;    /* (stats: the most in a frame) */
        last = budget;
    }
    cpu_sh2_jit_budget = budget;
}

/* Called by the core (.Ljit_next) with the registers stored in c. */
void cpu_sh2_jit_compile(cpu6502_t *c, const uint8_t *host, jent_t *e)
{
    if (cpu_sh2_jit_budget == 0) {
        e->hits = 24;                    /* interpret; try again after 8 more */
        return;
    }
    cpu_sh2_jit_budget--;
    (void)translate(c, host, c->pc, e, 1);
}

/* A template, copied with its operands patched in. rem: worst case cycles of
 * what follows it in the block. */
static uint16_t *emit_tpl(uint16_t *dst, const ins_t *in, uint32_t rem)
{
    const tpl_t *t = &cpu_sh2_jit_tpl[in->h[0]];
    const uint16_t pcnext = IN_NEXT(in);
    const uint16_t pc1 = (uint16_t)(in->pc + 1);
    uint16_t target = (uint16_t)(in->h[1] | (in->h[2] << 8));
    uint8_t tcyc = 0;
    const uint16_t *r;
    uint32_t k;

    if ((in->h[0] & 0x1F) == 0x10) {
        target = (uint16_t)(pcnext + (int8_t)in->h[1]);
        tcyc = (uint8_t)(-(((pcnext ^ target) & 0xFF00) ? 4 : 3));
    }
    for (k = 0; k < t->bytes / 2u; k++)
        dst[k] = t->code[k];
    for (r = t->rel; r[0] != 0xFFFF; r += 2) {
        uint16_t *w = &dst[r[0] / 2];
        uint8_t v = 0;
        switch (r[1]) {
        case 1: v = in->h[1]; break;
        case 2: v = in->h[2]; break;
        case 3: v = (uint8_t)(pc1 >> 8); break;
        case 4: v = (uint8_t)pc1; break;
        case 5: v = (uint8_t)(pcnext >> 8); break;
        case 6: v = (uint8_t)pcnext; break;
        case 7: v = (uint8_t)rem; break;
        case 8: v = (uint8_t)(target >> 8); break;
        case 9: v = (uint8_t)target; break;
        case 10: v = tcyc; break;
        case 11: v = (uint8_t)((pcnext - 1) >> 8); break;     /* JSR pushes PC+2 */
        case 12: v = (uint8_t)(pcnext - 1); break;
        case 13:
            /* link area: the next relocation (the plain exit's PC) tells
             * the target */
            if (!can_link(g.c, (r[3] == 14) ? target : pcnext)) {
                dst[r[0] / 2] = 0xA000 | ((LINK_WORDS * 2 - 4) / 2);   /* bra plain exit */
                dst[r[0] / 2 + 1] = 0x0009;                             /* nop */
            }
            continue;
        case 14: *w = target; continue;                  /* a whole PC */
        case 15: *w = pcnext; continue;
        default: break;
        }
        *w = (uint16_t)((*w & 0xFF00) | v);
    }
    return dst + t->bytes / 2u;
}

static void ram_follow(uint32_t pc);
/* ---- Cartridge games: blocks without a place in the table ----
 * The table has two places for an address. With all of a game's code translated before it
 * starts that is too few for many: a block that has no place, or loses it to another, is kept
 * here and put back when the game comes to it (it was made again before). 1,024 of 8 bytes,
 * wherever the frontend has them (slow memory will do: looked at only where a block is missing). */
#define RS_N     (JIT_SIDE_BYTES / sizeof(rside_t))
#define RS_TRY   24u
#define RS_GONE  0x3FFFFFu                   /* a key that no block has: taken out (0: never used, a search ends) */
#define RS_FIRST(key) (((key) * 0x9E3779B1u) >> 16 & (RS_N - 1u))
void cpu_sh2_jit_side(void *mem)             /* 8 KB, 4-byte aligned, or 0 */
{
    uint32_t i;
    rside = mem;
    rside_n = 0;
    if (rside)
        for (i = 0; i < RS_N; i++)
            rside[i].key = 0;
}
#pragma GCC push_options
#pragma GCC optimize ("Os")
static uint32_t rside_key(uint32_t host, uint32_t pc)
{
    const uint32_t lo = (uint32_t)rom_lo, lo2 = (uint32_t)rom2_lo;
    uint32_t off;
    if (host - lo < (uint32_t)rom_hi - lo && host - lo < 0x80000u)
        off = host - lo;
    else if (lo2 && host - lo2 < (uint32_t)rom2_hi - lo2)
        off = 0x80000u + (host - lo2);
    else
        return 0;
    return pc < 0x8000u ? 0 : off | ((pc >> 13) & 3u) << 20;
}
static __attribute__((noinline)) int rside_put(const jent_t *e)      /* 1: it is there */
{
    const uint32_t key = rside_key(e->host, e->pc);
    uint32_t i = RS_FIRST(key), k;
    if (!rside || !e->code || e->max > 0x3FFu || (e->host == (uint32_t)rom_lo))
        return 0;
    if (!key || rside_n >= RS_N - 64u)
        return 0;
    for (k = 0; k < RS_TRY; k++, i = (i + 1u) & (RS_N - 1u))
        if (!rside[i].key || rside[i].key == RS_GONE) {
            rside[i].key = key | (uint32_t)e->max << 22;
            rside[i].code = (uint32_t)e->code;
            rside_n++;
            return 1;
        }
    return 0;
}
/* the block for host / pc, taken out of there into e (what e had goes there instead) */
static __attribute__((noinline)) int rside_take(jent_t *e, uint32_t host, uint32_t pc, int look)
{
    const uint32_t key = rside_key(host, pc);
    uint32_t i = RS_FIRST(key), k;
    if (!rside_n || !key)
        return 0;
    for (k = 0; k < RS_TRY; k++, i = (i + 1u) & (RS_N - 1u)) {
        const uint32_t v = rside[i].key;
        if (!v)
            return 0;
        if ((v & 0x3FFFFFu) == key) {
            const void *const code = (const void *)rside[i].code;
            if (look)
                return 1;
            rside[i].key = RS_GONE;
            rside_n--;
            if (e->code)
                (void)rside_put(e);
            if (e->host)
                fast_of(e->host)->host = 0;
            fast_of(host)->host = 0;
            e->host = host;
            e->pc = (uint16_t)pc;
            e->hits = 0;
            e->max = (uint16_t)(v >> 22);
            e->code = code;
            return 1;
        }
    }
    return 0;
}
#pragma GCC pop_options

/* ---- Cartridge games: the store ----
 * All code that is found before the game starts does not fit in the code space, and most of it would
 * not be needed there. What does not go there is translated all the same, and kept in slow memory
 * (low work RAM, or a cartridge's), with its size before it. When the game comes to it, it is copied
 * to the code space as if it had just been made: a quarter of the time. It stays in the store, so
 * that after a flush it is there again. (Blocks can be anywhere: they are not linked yet, and all
 * else in them is relative or absolute.) First the index, as rside, then the blocks. */
#define STORE_LEAST 0x18000u                 /* bytes that a piece must have */
#define STORE_BLOCK (BLOCK_MAXI * 32u + 24u) /* longs that the longest block takes */
static uint32_t store_mask;
static uint32_t *store_at, *store_end, *store_at2, *store_end2;
static uint8_t store_quarter;
/* Two pieces of memory, 8-byte aligned (the faster one first), or none */
void cpu_sh2_jit_store(void *mem, uint32_t bytes, void *more, uint32_t more_bytes)
{
    uint32_t n = 1024, i;
    store = 0;
    store_n = 0;
    if (bytes < STORE_LEAST) {
        mem = more;
        bytes = more_bytes;
        more_bytes = 0;
    }
    if (bytes < STORE_LEAST)
        return;
    if (more_bytes < STORE_LEAST)
        more_bytes = 0;
    while (n * 64u < bytes + more_bytes && n < 8192u)
        n <<= 1;
    store = mem;
    store_mask = n - 1u;
    store_at = (uint32_t *)(void *)(store + n);
    store_end = store_at + (bytes - n * sizeof(rside_t)) / 4u;
    store_at2 = more;
    store_end2 = store_at2 + more_bytes / 4u;
    for (i = 0; i < n; i++)
        store[i].key = 0;
}
#pragma GCC push_options
#pragma GCC optimize ("Os")
static int store_full(void)
{
    if (!store || store_n >= (store_mask + 1u) / 4u * 3u)
        return 1;
    if (store_at + STORE_BLOCK > store_end) {        /* on into the second piece */
        store_at = store_at2;
        store_end = store_end2;
        store_end2 = store_at2;
    }
    return store_at + STORE_BLOCK > store_end;
}
/* the block that was just made, `words` long */
static void store_put(const jent_t *e, uint32_t words)
{
    const uint32_t key = rside_key(e->host, e->pc);
    const uint32_t *f = (const uint32_t *)e->code;
    uint32_t i = (key * 0x9E3779B1u) >> 16 & store_mask, n = words / 2u;
    if (!key || e->max > 0x3FFu)
        return;
    while (store[i].key)
        i = (i + 1u) & store_mask;
    store[i].key = key | (uint32_t)e->max << 22;
    store[i].code = (uint32_t)store_at;
    store_n++;
    *store_at++ = n;
    while (n--)
        *store_at++ = *f++;
}
#pragma GCC pop_options

/* Room for so many words in the code space: its place (jcode_used is there), 0: there is none */
static __attribute__((noinline)) uint16_t *code_room(uint32_t words, int may_flush)
{
    if (jcode_used + words > jcap) {
        uint32_t nx = jcur + 1;
        while (nx < 3 && jarena_words[nx] < words)
            nx++;                                /* (an arena may be absent) */
        if (nx < 3) {
            jcur = nx;                           /* on into the next arena */
            jcode_used = 0;
        } else {
            if (!may_flush)
                return 0;
            flush_all();
            if (cpu_sh2_jit_purge)
                cpu_sh2_jit_purge();
        }
    }
    return &jbuf[jcode_used];
}
/* the block for host / pc from the store into the code space */
static __attribute__((noinline)) int store_get(jent_t *e, uint32_t host, uint32_t pc, int may_flush)
{
    const uint32_t key = rside_key(host, pc);
    uint32_t i = (key * 0x9E3779B1u) >> 16 & store_mask, v, n;
    const uint32_t *f;
    uint32_t *t;
    if (!key)
        return 0;
    while (((v = store[i].key) & 0x3FFFFFu) != key) {
        if (!v)
            return 0;
        i = (i + 1u) & store_mask;
    }
    f = (const uint32_t *)store[i].code;
    n = *f++;
    t = (uint32_t *)(void *)code_room(n * 2u, may_flush);
    if (!t)
        return 0;
    e->host = host;                          /* (a flush clears it) */
    e->pc = (uint16_t)pc;
    e->hits = 0;
    e->max = (uint16_t)(v >> 22);
    e->code = t;
    jcode_used += n * 2u;
    if (n & 1u)
        *t++ = *f++;
    for (n >>= 1; n; n--) {
        const uint32_t a = f[0], b = f[1];
        f += 2;
        t[0] = a;
        t[1] = b;
        t += 2;
    }
    purge_range(e->code, (uint32_t)((uint8_t *)t - (const uint8_t *)e->code));
    return 1;
}

static int translate(cpu6502_t *c, const uint8_t *host, uint16_t pc0, jent_t *e, int may_flush)
{
    static ins_t ins[BLOCK_MAXI];
    uint32_t n, total, left = BLOCK_MAXC, i, live;
    ins_t *in = ins;
    uint32_t ck = 2;
    uint32_t pc = pc0, lim, room;
    const uint8_t *h = host;
    uint16_t *out, *p;
    const uint8_t *end;

    if (jram && ram_back(e, (uint32_t)host, pc0)) {
        cpu_sh2_jit_budget++;                /* (not a translation) */
        return 1;
    }
    if (rside_n && !jram && rside_take(e, (uint32_t)host, pc0, 0)) {
        cpu_sh2_jit_budget++;
        return 1;
    }
    if (e->code && e->host != (uint32_t)host) {
        if (jram)
            ram_aside(e);
        else if (rside)
            (void)rside_put(e);
    }
    /* the cache may hold the entry's old block or an old one for host */
    if (e->host)
        fast_of(e->host)->host = 0;
    fast_of((uint32_t)host)->host = 0;
    e->host = (uint32_t)host;
    e->pc = pc0;
    e->hits = 0;
    e->code = 0;
    e->max = 0xFFFF;
    if (store_n && store_quarter < 4u && store_get(e, (uint32_t)host, pc0, may_flush)) {
        if (++store_quarter == 4u)           /* (four of them take as long as a translation) */
            store_quarter = 0;
        else
            cpu_sh2_jit_budget++;
        cpu_sh2_jit_blocks++;
        return 1;
    }
    if (host >= rom_lo && host < rom_hi)
        end = rom_hi;
    else if (rom2_lo && host >= rom2_lo && host < rom2_hi)
        end = rom2_hi;
    else
        return 0;                        /* RAM: not translated */
    if (jram && host < jram + 0x8000u)
        end = host + ram_room((uint32_t)(host - jram));

    /* 1. the instructions. The block stays in pc0's 8 KB (or the fixed PRG:
     * the rest could be another bank next time) and in the ROM */
    lim = pc0 >= jfixed_lo ? 0x10000u : (pc0 & 0xE000u) + 0x2000u;
    if (lim > c->sh2_lim)
        lim = c->sh2_lim;
    room = pc0 + (uint32_t)(end - host);
    if (pc0 < c->sh2_start)
        return 0;
    while (in < &ins[BLOCK_MAXI] && pc < lim) {
        const uint8_t op = h[0];
        opinfo_t t = op_info[op];
        const uint32_t len = t.lm & 15u, maxc = (uint32_t)t.lm >> 4;
        uint32_t k = ck;                     /* the carry where it is known */
        if (!(t.ol & INF_OK) || maxc > left || pc + len > room)
            break;
        if (t.mc >= (M_ABS << 4) && t.mc < (M_IZX << 4)) {
            const uint32_t a = h[1] | ((uint32_t)h[2] << 8);
            if (a < 0x2000 && (t.mc < (M_ABX << 4) || (a & 0x7FF) <= 0x700)) {
                k |= K_RAM;
                t.flags &= (uint8_t)~F_END;
            } else if ((t.ol & 63u) >= O_INC && (t.ol & 63u) <= O_ROR) {
                t.ol &= (uint8_t)~63u;       /* (the template does it) */
                t.flags = F_ALL;
            }
        } else if (t.ol == (O_BRA | INF_LAST | INF_OK)) {
            if (h[1] >= 0xF0 ||              /* back 1-16, or a longer loop that asks $2002 last */
                (h[1] >= 0xE8 && (host[0] == 0xAD || host[0] == 0x2C) && host[1] == 0x02 && host[2] == 0x20))
                k |= K_TIGHT;
        } else if (t.ol == (O_JMP | INF_LAST | INF_OK)) {
            const uint16_t back = (uint16_t)(pc + 3 - (h[1] | ((uint32_t)h[2] << 8)));
            if (back > 0 && back < jback)
                k |= K_TIGHT;
        }
        if (t.flags & (F_CW | F_CR | F_ALL)) {
            /* what reads the carry does not need it where it is known (but the rotates do) */
            if (ck != 2 && (t.flags & F_CR) && (t.ol & 63u) != O_ROL && (t.ol & 63u) != O_ROR)
                t.flags &= (uint8_t)~F_CR;
            if (t.flags & (F_CW | F_ALL))
                ck = op == 0x18 ? 0 : op == 0x38 ? 1 : 2;   /* CLC, SEC */
        }
        in->h = h;
        in->t = t;
        in->pc = (uint16_t)pc;
        in->k = (uint8_t)k;
        in++;
        left -= maxc;
        h += len;
        pc += len;
        if (t.ol & INF_LAST)
            break;
    }
    n = (uint32_t)(in - ins);
    if (n == 0)
        return 0;
    total = BLOCK_MAXC - left;

    /* 2. what is read later (from the end back) */
    live = F_NZW | F_CW | F_VW;
    do {
        const uint32_t f = (--in)->t.flags;
        in->live = (uint8_t)live;
        if (f & (F_ALL | F_END))
            live = F_NZW | F_CW | F_VW;
        else
            live = (live & ~f) | ((f & F_CR) >> 1);   /* F_CR -> F_CW */
    } while (in != ins);

    if (jcode_used + 40u + 100u * n > jcap) {    /* (near the end: exactly) */
        uint32_t words = 40;
        for (i = 0; i < n; i++)
            words += IN_O(&ins[i]) ? 64u : cpu_sh2_jit_tpl[ins[i].h[0]].bytes / 2u + 4u;
        if (!code_room(words, may_flush))
            return 0;
        e->host = (uint32_t)host;            /* (a flush clears it) */
        e->pc = pc0;
    }
    out = &jbuf[jcode_used];

    /* 3. the code */
    g.c = c;
    p = out;
    g.pend = 0;
    g.nstub = g.nlit = 0;
    g.first = 0;
    g.pc0 = pc0;
    g.nzext = 0;
    g.bad = 0;
    if (n == 2 && ins[1].h[0] == 0xD0 && (uint16_t)(pc + (int8_t)ins[1].h[1]) == pc0 &&
        (ins[0].h[0] == 0xCA || ins[0].h[0] == 0x88 || ins[0].h[0] == 0xE8 || ins[0].h[0] == 0xC8))
        p = delay_loop(p, ins[0].h[0], ((pc ^ pc0) & 0xFF00) ? 6 : 5, total);
    else if (n >= 3 && ins[n - 1].h[0] == 0xD0 && (uint16_t)(pc + (int8_t)ins[n - 1].h[1]) == pc0)
        p = ppu_loop(p, ins, n, pc, total);
    left = total;
    do {
        left -= (uint32_t)in->t.lm >> 4;     /* (worst case of what follows) */
        if (IN_O(in)) {
            if (g.first)
                p = reach(p, 54);
            p = emit_op(p, c, in, left);
        } else {
            if (g.first)
                p = reach(p, cpu_sh2_jit_tpl[in->h[0]].bytes / 2u + 2u);
            p = flush_pend(p);
            p = emit_tpl(p, in, left);
            g.nzext = 0;
        }
    } while (++in != &ins[n]);
    if (!(in[-1].t.ol & INF_LAST)) {
        p = flush_pend(p);
        p = link_exit(p, c, (uint16_t)pc);
    }
    p = emit_pool(p, 0);
    if (g.bad)
        return 0;
    jahead_last = in[-1].pc;
    jcode_used = (uint32_t)(p - jbuf);
    jcode_used = (jcode_used + 1) & ~1u;     /* keep blocks 4-byte aligned */
    purge_range(out, (uint32_t)(&jbuf[jcode_used] - out) * 2u);
#ifdef JIT_DUMP
    { extern void jit_dump(const void *, uint32_t, uint16_t, uint32_t); jit_dump(out, (uint32_t)(p - out) * 2u, pc0, n); }
#endif
    if (jram) {
        if (host < jram + 0x8000u)
            ram_translated((uint32_t)(host - jram), pc - pc0);
        if (!(in[-1].t.ol & INF_LAST) && (op_info[jram[pc - 0x6000u]].ol & INF_OK))
            ram_want(pc);
        ram_follow(in[-1].pc);
    }
    e->code = out;
    e->max = (uint16_t)total;
    cpu_sh2_jit_blocks++;
    return 1;
}

static jent_t *pair_of(uint32_t host)
{
    return &jtab[((host ^ (host >> 11)) & 1023) * 2];
}

#pragma GCC push_options
#pragma GCC optimize ("Os")
/* A jump table after a JSR (the return address is pulled, then JMP (n))? */
static int ram_table(uint32_t to)
{
    uint32_t k, pla = 0;
    for (k = 0; k < 24u && to >= 0x6000u && to < 0xFFF0u; k++) {
        const uint8_t op = jram[to - 0x6000u];
        if (op == 0x68)
            pla = 1;
        else if (op == 0x6C)
            return (int)pla;
        else if (op == 0x20 || op == 0x4C || op == 0x60 || op == 0x40)
            break;
        to += op_len[op];
    }
    return 0;
}

/* Where the code at pc goes at its next jump. (A place that is not code after all
 * costs some code space, no more.) */
static __attribute__((noinline)) void ram_follow(uint32_t pc)
{
    uint32_t k, to, end;
    for (k = 0; k < BLOCK_MAXI && pc >= 0x6000u && pc < 0xFFFAu; k++) {
        const uint8_t *h = jram + (pc - 0x6000u);
        const uint8_t op = h[0];
        pc += op_len[op];
        to = h[1] | ((uint32_t)h[2] << 8);
        if ((op & 0x1F) == 0x10) {                   /* a branch */
            ram_want(pc);
            ram_want((uint16_t)(pc + (uint32_t)(int8_t)h[1]));
            return;
        }
        if (op == 0x4C) {
            ram_want(to);
            return;
        }
        if (op == 0x20) {
            ram_want(to);
            if (!ram_table(to)) {
                ram_want(pc);
                return;
            }
            for (end = 0xDFFEu; pc < end; pc += 2) { /* up to the first routine after it */
                h = jram + (pc - 0x6000u);
                to = h[0] | ((uint32_t)h[1] << 8);
                if (to < 0x6000u || to >= 0xE000u)
                    break;
                if (to > pc && to < end)
                    end = to;
                ram_want(to);
            }
            return;
        }
        if (op == 0x60 || op == 0x40 || op == 0x6C || op == 0x00 || !(op_info[op].ol & INF_OK))
            return;
    }
}

/* Translate one place ahead, between two frames. 0: nothing left to do. */
int cpu_sh2_ram_ahead(void)
{
    cpu6502_t *const c = jcpu;
    const uint32_t start = c->sh2_start, slim = c->sh2_lim;
    const uint8_t *host;
    uint32_t pc, used, all, mark;
    jent_t *e, aside;
    if (!jram || !c->sh2_jtab)
        return 0;
    used = jcode_words();
    all = jcode_all();
    if (used > all / 16u * JA_FAR && !jq_near) {
        /* the rest of the space is for what the game comes to (and one step on) */
        jq_near = 1;
        while (jq_in != jq_out)
            ram_unwant(JR_QUEUE[jq_out++ & (JQ_N - 1u)]);
    }
    if (jq_in == jq_out && !jq_near)
        ram_want(c->pc);
    if (jq_in == jq_out || used > all / 16u * JA_NEAR)
        return 0;
    pc = JR_QUEUE[jq_out++ & (JQ_N - 1u)];
    host = jram + (pc - 0x6000u);
    e = pair_of((uint32_t)host);
    if ((e[0].host == (uint32_t)host && e[0].code) || (e[1].host == (uint32_t)host && e[1].code))
        return 1;                            /* (the game was there already) */
    if (ram_side(pc))
        return 1;
    if (e[0].code && e[0].host != (uint32_t)host)
        e++;
    if (e->code) {                           /* (not in place of another) */
        aside.host = 0;
        aside.code = 0;
        e = &aside;
    }
    c->sh2_start = 0x6000u;
    c->sh2_lim = 0x10000u;
    mark = jq_in;
    if (!translate(c, host, (uint16_t)pc, e, 0))
        ram_follow(pc);
    else if (e == &aside)
        ram_aside(e);
    if (jq_near)
        while (jq_in != mark)
            ram_unwant(JR_QUEUE[--jq_in & (JQ_N - 1u)]);
    c->sh2_start = start;
    c->sh2_lim = slim;
    return 1;
}
/* A cartridge game's code at host (address pc), before the game starts (nes.c,
 * nes_translate_ahead): the same block that the game would get when it comes there.
 * room: 16ths of the code space that may be used. *last: address of the block's last
 * instruction. 1 translated, 0 not (cannot be, or no place in the table), -1 no more room. */
int cpu_sh2_jit_ahead(const uint8_t *host, uint32_t pc, uint32_t room, uint32_t *last)
{
    cpu6502_t *const c = jcpu;
    const uint32_t start = c->sh2_start, slim = c->sh2_lim, used = jcode_used, cur = jcur;
    jent_t *e = pair_of((uint32_t)host), none;
    int r, away = 0;
    if (!c->sh2_jtab)
        return -1;
    if (e[0].code)
        e++;
    if (e->code) {                           /* (not in place of another) */
        none.host = 0;
        none.code = 0;
        e = &none;
        away = !rside || rside_n >= RS_N - 128u;
    }
    if (jcode_words() + 1024u > jcode_all() / 16u * room)
        away = 1;
    if (away) {
        if (store_full())
            return -1;
        none.host = 0;
        none.code = 0;
        e = &none;
    }
    c->sh2_start = 0x8000u;
    c->sh2_lim = 0x10000u;
    store_quarter = 4;                       /* (not from the store) */
    r = translate(c, host, (uint16_t)pc, e, 0);
    store_quarter = 0;
    *last = jahead_last;
    if (away) {                              /* to the store: its place in the code space is free again */
        if (r)
            store_put(e, jcur == cur ? jcode_used - used : jcode_used);
        jcode_used = used;
        jcur = cur;
    } else if (r && e == &none) {
        (void)rside_put(e);
    }
    c->sh2_start = start;
    c->sh2_lim = slim;
    return r;
}
/* Can code start here? A few instructions that make sense, up to a jump. */
int cpu_sh2_jit_plausible(const uint8_t *h, const uint8_t *end)
{
    uint32_t k;
    for (k = 0; k < 24u && h + 3 <= end; k++) {
        const uint8_t op = h[0];
        const uint32_t o = op_info[op].ol & 63u, len = op_len[op], a = h[1] | ((uint32_t)h[2] << 8);
        if (op == 0x60 || op == 0x40 || op == 0x6C)
            return k > 0;
        if (op == 0x00 || (op & 3) == 3 || (o == O_NOP && op != 0xEA) ||
            (o == O_NONE && op != 0x08 && op != 0x28 && op != 0x58 && op != 0x78 && op != 0xD8 && op != 0xF8 && op != 0xBA &&
             !(op_info[op].ol & INF_OK)))
            return 0;
        if (len == 3u) {
            if ((a >= 0x800u && a < 0x2000u) || (a >= 0x2008u && a < 0x4000u) || (a >= 0x4020u && a < 0x6000u))
                return 0;
            if (op == 0x20 || op == 0x4C) {
                if (a < 0x6000u)
                    return 0;
                if (op == 0x4C)
                    return 1;
            }
        }
        h += len;
    }
    return k == 24u;
}
uint32_t cpu_sh2_jit_oplen(uint8_t op) { return op_len[op]; }
#pragma GCC pop_options

/* Called by the core (.Ljit_link): a block's exit at `a` (its link area)
 * ran for the first time. */
void cpu_sh2_jit_link(cpu6502_t *c, uint16_t *a, const uint8_t *base)
{
    const uint16_t *b = a + LINK_WORDS;  /* plain exit: mov.l; add; jsr; nop; .word PC */
    const uint16_t to = b[4];
    const uint8_t *host = base + to;
    jent_t *p = pair_of((uint32_t)host), *e = 0;
    uint32_t addr;

    if (to >= c->sh2_start && to < c->sh2_lim) {
        if (p[0].host == (uint32_t)host && p[0].pc == to)
            e = &p[0];
        else if (p[1].host == (uint32_t)host && p[1].pc == to)
            e = &p[1];
        else if (cpu_sh2_jit_budget == 0) {
            /* none left this frame: a plain exit until the next one */
            if (ndefer < DEFER_MAX)
                deferred[ndefer++] = a;
        } else {
            cpu_sh2_jit_budget--;
            e = &p[p[0].lru ? 0 : 1];
            if (!translate(c, host, to, e, 0))
                e = 0;
        }
    }
    if (!e || !e->code || e->max > 127) {
        a[0] = 0xA000 | ((LINK_WORDS * 2 - 4) / 2);       /* bra plain exit */
        a[1] = 0x0009;
    } else {
        /* mov #max,r0; cmp/gt r0,r13; bf plain; mov.l @(lit,PC),r0;
         * jmp @r0; nop; (pad); .long code */
        const uint32_t at3 = (uint32_t)&a[3];
        const uint32_t lit = ((uint32_t)&a[6] + 3) & ~3u;   /* a[6] or a[7] */
        addr = (uint32_t)e->code;
        a[0] = (uint16_t)(0xE000 | (e->max & 0xFF));       /* mov #max,r0 */
        a[1] = 0x3D07;                                      /* cmp/gt r0,r13 */
        a[2] = (uint16_t)(0x8B00 | ((LINK_WORDS * 2 - 2 * 2 - 4) / 2)); /* bf plain exit */
        if (addr - (at3 + 4) + 4096u < 8190u) {             /* near: bra, nop */
            a[3] = (uint16_t)(0xA000 | (((addr - (at3 + 4)) / 2) & 0xFFF));
            a[4] = 0x0009;
        } else {
            a[3] = (uint16_t)(0xD000 | ((lit - ((at3 & ~3u) + 4)) / 4));   /* mov.l @(d,PC),r0 */
            a[4] = 0x402B;                                  /* jmp @r0 */
            a[5] = 0x0009;                                  /* nop */
            a[6] = 0x0009;
            *(volatile uint16_t *)lit = (uint16_t)(addr >> 16);
            *(volatile uint16_t *)(lit + 2) = (uint16_t)addr;
        }
    }
    purge_range(a, 18);
}

#endif
