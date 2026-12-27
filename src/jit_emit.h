/*
 * jit_emit.h - the code generator of cpu6502_jit.c (included there).
 *
 * The common opcodes are turned into SH-2 code made for the place they are
 * in; everything else still copies its template. What it does better than
 * the templates, with exactly the same results and cycle counts:
 *  - r11 holds NES RAM + 128 inside a block (the PC is not needed there:
 *    every exit loads it), so a zero page byte is mov #,r0 / mov.b @(r0,r11);
 *  - cycles are added up here (g.pend) and taken off r13 only where
 *    something can look: before a call into C, a template, an exit;
 *  - N/Z, C and V are not made when the block makes them again before
 *    anything can see them;
 *  - addresses known now are worked out now;
 *  - slow paths (I/O, mapper writes) sit behind the block, with the check
 *    for "the write ended the run".
 * (Tried, no gain: blocks that go on past branches and through JMPs.)
 * Every function that makes code gets the place of the next word (p) and returns
 * the new one, so that the compiler keeps it in a register.
 * Registers as in the core: r6 rmap, r7 C, r8 A, r9 X, r10 Y, r12 code
 * base, r13 budget, r14 N/Z (N = bit 31, Z = low byte 0); r0-r5 scratch.
 */

/* what an opcode reads and writes (liveness) */
#define F_NZW 1u                         /* writes N and Z */
#define F_CW  4u
#define F_CR  8u
#define F_VW  16u
#define F_ALL 64u                        /* anything may look: all live before it */
#define F_END 128u                       /* a store that can end the run: the same (not if it is to RAM) */

/* operand kinds */
enum { M_IMP, M_IMM, M_ZP, M_ZPX, M_ZPY, M_ABS, M_ABX, M_ABY, M_IZX, M_IZY };
/* operations */
enum { O_NONE, O_LDA, O_LDX, O_LDY, O_STA, O_STX, O_STY, O_AND, O_ORA, O_EOR,
       O_ADC, O_SBC, O_CMP, O_CPX, O_CPY, O_BIT, O_INC, O_DEC, O_ASL, O_LSR,
       O_ROL, O_ROR, O_INX, O_INY, O_DEX, O_DEY, O_TAX, O_TAY, O_TXA, O_TYA,
       O_TXS, O_CLC, O_SEC, O_CLV, O_NOP, O_PHA, O_PLA, O_JSR, O_JMP, O_BRA };
#define D(o, m, c) (uint16_t)((o) | ((m) << 6) | ((c) << 10))
#define OP_O(d) ((d) & 63u)
#define OP_M(d) (((d) >> 6) & 15u)
#define OP_C(d) ((d) >> 10)
static const uint16_t op_desc[256] = {
    [0xA9] = D(O_LDA, M_IMM, 2), [0xA5] = D(O_LDA, M_ZP, 3), [0xB5] = D(O_LDA, M_ZPX, 4),
    [0xAD] = D(O_LDA, M_ABS, 4), [0xBD] = D(O_LDA, M_ABX, 4), [0xB9] = D(O_LDA, M_ABY, 4),
    [0xA1] = D(O_LDA, M_IZX, 6), [0xB1] = D(O_LDA, M_IZY, 5),
    [0xA2] = D(O_LDX, M_IMM, 2), [0xA6] = D(O_LDX, M_ZP, 3), [0xB6] = D(O_LDX, M_ZPY, 4),
    [0xAE] = D(O_LDX, M_ABS, 4), [0xBE] = D(O_LDX, M_ABY, 4),
    [0xA0] = D(O_LDY, M_IMM, 2), [0xA4] = D(O_LDY, M_ZP, 3), [0xB4] = D(O_LDY, M_ZPX, 4),
    [0xAC] = D(O_LDY, M_ABS, 4), [0xBC] = D(O_LDY, M_ABX, 4),
    [0x85] = D(O_STA, M_ZP, 3), [0x95] = D(O_STA, M_ZPX, 4), [0x8D] = D(O_STA, M_ABS, 4),
    [0x9D] = D(O_STA, M_ABX, 5), [0x99] = D(O_STA, M_ABY, 5), [0x81] = D(O_STA, M_IZX, 6),
    [0x91] = D(O_STA, M_IZY, 6),
    [0x86] = D(O_STX, M_ZP, 3), [0x96] = D(O_STX, M_ZPY, 4), [0x8E] = D(O_STX, M_ABS, 4),
    [0x84] = D(O_STY, M_ZP, 3), [0x94] = D(O_STY, M_ZPX, 4), [0x8C] = D(O_STY, M_ABS, 4),
#define ALU(b, o) [b + 9] = D(o, M_IMM, 2), [b + 5] = D(o, M_ZP, 3), [b + 0x15] = D(o, M_ZPX, 4), \
    [b + 0xD] = D(o, M_ABS, 4), [b + 0x1D] = D(o, M_ABX, 4), [b + 0x19] = D(o, M_ABY, 4), \
    [b + 1] = D(o, M_IZX, 6), [b + 0x11] = D(o, M_IZY, 5)
    ALU(0x00, O_ORA), ALU(0x20, O_AND), ALU(0x40, O_EOR), ALU(0x60, O_ADC),
    ALU(0xC0, O_CMP), ALU(0xE0, O_SBC),
#undef ALU
    [0xE4] = D(O_CPX, M_ZP, 3), [0xE0] = D(O_CPX, M_IMM, 2), [0xEC] = D(O_CPX, M_ABS, 4),
    [0xC4] = D(O_CPY, M_ZP, 3), [0xC0] = D(O_CPY, M_IMM, 2), [0xCC] = D(O_CPY, M_ABS, 4),
    [0x24] = D(O_BIT, M_ZP, 3), [0x2C] = D(O_BIT, M_ABS, 4),
#define RMW(b, o) [b + 6] = D(o, M_ZP, 5), [b + 0x16] = D(o, M_ZPX, 6), \
    [b + 0xE] = D(o, M_ABS, 6), [b + 0x1E] = D(o, M_ABX, 7)
    RMW(0x00, O_ASL), RMW(0x20, O_ROL), RMW(0x40, O_LSR), RMW(0x60, O_ROR),
    RMW(0xC0, O_DEC), RMW(0xE0, O_INC),
#undef RMW
    [0x0A] = D(O_ASL, M_IMP, 2), [0x2A] = D(O_ROL, M_IMP, 2), [0x4A] = D(O_LSR, M_IMP, 2),
    [0x6A] = D(O_ROR, M_IMP, 2),
    [0xE8] = D(O_INX, M_IMP, 2), [0xC8] = D(O_INY, M_IMP, 2), [0xCA] = D(O_DEX, M_IMP, 2),
    [0x88] = D(O_DEY, M_IMP, 2), [0xAA] = D(O_TAX, M_IMP, 2), [0xA8] = D(O_TAY, M_IMP, 2),
    [0x8A] = D(O_TXA, M_IMP, 2), [0x98] = D(O_TYA, M_IMP, 2), [0x9A] = D(O_TXS, M_IMP, 2),
    [0x18] = D(O_CLC, M_IMP, 2), [0x38] = D(O_SEC, M_IMP, 2), [0xB8] = D(O_CLV, M_IMP, 2),
    [0xEA] = D(O_NOP, M_IMP, 2),
    /* (two-byte no-ops: their templates would step r11) */
    [0x80] = D(O_NOP, M_IMM, 2), [0x82] = D(O_NOP, M_IMM, 2), [0x89] = D(O_NOP, M_IMM, 2),
    [0xC2] = D(O_NOP, M_IMM, 2), [0xE2] = D(O_NOP, M_IMM, 2),
    [0x48] = D(O_PHA, M_IMP, 3), [0x68] = D(O_PLA, M_IMP, 4),
    [0x20] = D(O_JSR, M_IMP, 6), [0x4C] = D(O_JMP, M_IMP, 3),
    [0x10] = D(O_BRA, M_IMP, 2), [0x30] = D(O_BRA, M_IMP, 2), [0x50] = D(O_BRA, M_IMP, 2),
    [0x70] = D(O_BRA, M_IMP, 2), [0x90] = D(O_BRA, M_IMP, 2), [0xB0] = D(O_BRA, M_IMP, 2),
    [0xD0] = D(O_BRA, M_IMP, 2), [0xF0] = D(O_BRA, M_IMP, 2),
};

static const uint8_t op_flags[] = {
    [O_NONE] = F_ALL,
    [O_LDA] = F_NZW, [O_LDX] = F_NZW, [O_LDY] = F_NZW, [O_STA] = 0, [O_STX] = 0, [O_STY] = 0,
    [O_AND] = F_NZW, [O_ORA] = F_NZW, [O_EOR] = F_NZW,
    [O_ADC] = F_NZW | F_CW | F_CR | F_VW, [O_SBC] = F_NZW | F_CW | F_CR | F_VW,
    [O_CMP] = F_NZW | F_CW, [O_CPX] = F_NZW | F_CW, [O_CPY] = F_NZW | F_CW,
    [O_BIT] = F_NZW | F_VW, [O_INC] = F_NZW, [O_DEC] = F_NZW,
    [O_ASL] = F_NZW | F_CW, [O_LSR] = F_NZW | F_CW,
    [O_ROL] = F_NZW | F_CW | F_CR, [O_ROR] = F_NZW | F_CW | F_CR,
    [O_INX] = F_NZW, [O_INY] = F_NZW, [O_DEX] = F_NZW, [O_DEY] = F_NZW,
    [O_TAX] = F_NZW, [O_TAY] = F_NZW, [O_TXA] = F_NZW, [O_TYA] = F_NZW,
    [O_TXS] = 0, [O_CLC] = F_CW, [O_SEC] = F_CW, [O_CLV] = F_VW, [O_NOP] = 0,
    [O_PHA] = 0, [O_PLA] = F_NZW, [O_JSR] = F_ALL, [O_JMP] = F_ALL, [O_BRA] = F_ALL,
};

/* All of that (and the template's cycles and length) in one word per opcode,
 * made once: translating looks at one table, not four (cache misses). Packed
 * so that each field is a byte and at most an `and` or a shift by 4. */
typedef struct {
    uint8_t ol;                          /* 0-5 O_* (0: use the template), 6 ends a block, 7 can be made */
    uint8_t mc;                          /* 4-7 M_*, 0-3 cycles */
    uint8_t flags;                       /* F_* */
    uint8_t lm;                          /* 0-3 bytes, 4-7 worst cycles */
} opinfo_t;
#define INF_LAST 0x40u
#define INF_OK   0x80u
static opinfo_t op_info[256] __attribute__((aligned(16)));

static void op_info_init(void)
{
    uint32_t i;
    for (i = 0; i < 256; i++) {
        const tpl_t *t = &cpu_sh2_jit_tpl[i];
        const uint32_t d = op_desc[i], o = OP_O(d), m = OP_M(d);
        op_info[i].ol = (uint8_t)(o | ((t->flags & 1) ? INF_LAST : 0) | (t->code ? INF_OK : 0));
        op_info[i].mc = (uint8_t)((m << 4) | OP_C(d));
        op_info[i].flags = (uint8_t)(op_flags[o] | ((o >= O_STA && o <= O_STY && m >= M_ABS) ? F_END : 0));
        op_info[i].lm = (uint8_t)(op_len[i] | (t->maxc << 4));
    }
}

typedef struct {
    const uint8_t *h;
    opinfo_t t;                          /* (changed where this place allows or needs it) */
    uint16_t pc;
    uint8_t live;                        /* flags wanted after it (F_*W bits) */
    uint8_t k;                           /* 0-1 carry before it: 0, 1, 2 = not known; K_* */
} ins_t;
#define K_CK    3u
#define K_RAM   4u                       /* address surely in RAM */
#define K_TIGHT 8u                       /* closes a loop short enough to be a wait loop */
#define IN_O(in)    ((in)->t.ol & 63u)
#define IN_M(in)    ((uint32_t)(in)->t.mc >> 4)
#define IN_C(in)    ((in)->t.mc & 15u)
#define IN_CK(in)   ((in)->k & K_CK)
#define IN_NEXT(in) ((uint16_t)((in)->pc + ((in)->t.lm & 15u)))   /* PC of what follows */

/* cold code to be put behind the block */
enum { S_READ, S_WRITE, S_BAIL };
typedef struct {
    uint16_t *site, *back;               /* the branch to it; where it returns */
    uint8_t kind, reg, pend, own, rem;
    uint8_t areg;                        /* address: 0 = `a`, 2 = in r2 */
    uint16_t a;                          /* constant address, or the exit's PC */
} stub_t;
typedef struct { uint16_t *site; uint32_t v; uint8_t size; } lit_t;
#define MAX_STUB 12
#define MAX_LIT  16

static struct {
    const cpu6502_t *c;
    uint32_t pend;                       /* cycles not yet taken off r13 */
    uint32_t nstub, nlit;
    const uint16_t *first;               /* the oldest branch or literal load waiting (0: none) */
    uint16_t pc0;                        /* the block's first PC */
    uint8_t bad;                         /* a branch does not reach: no block */
    uint8_t nzext;                       /* r14 is a sign-extended result */
    stub_t stub[MAX_STUB];
    lit_t lit[MAX_LIT];
} g;

#define W(x) (*p++ = (uint16_t)(x))
#define RR(op, m, n) W((op) | ((n) << 8) | ((m) << 4))
#define MOV(m, n)    RR(0x6003, m, n)
#define EXTUB(m, n)  RR(0x600C, m, n)
#define EXTUW(m, n)  RR(0x600D, m, n)
#define EXTSB(m, n)  RR(0x600E, m, n)
#define ADD(m, n)    RR(0x300C, m, n)
#define SUB(m, n)    RR(0x3008, m, n)
#define MOVI(i, n)   W(0xE000 | ((n) << 8) | ((i) & 0xFF))
#define ADDI(i, n)   W(0x7000 | ((n) << 8) | ((i) & 0xFF))
#define LDB0(m, n)   RR(0x000C, m, n)    /* mov.b @(r0,m),n */
#define LDL0(m, n)   RR(0x000E, m, n)    /* mov.l @(r0,m),n */
#define STB0(m, n)   RR(0x0004, m, n)    /* mov.b m,@(r0,n) */
#define LDGL(d)      W(0xC600 | ((d) / 4))   /* mov.l @(d,GBR),r0 */
#define LDGB(d)      W(0xC400 | (d))
#define STGB(d)      W(0xC000 | (d))
#define SHLL(n)      W(0x4000 | ((n) << 8))
#define SHLR(n)      W(0x4001 | ((n) << 8))
#define SHLL2(n)     W(0x4008 | ((n) << 8))
#define SHLL8(n)     W(0x4018 | ((n) << 8))
#define SHLR8(n)     W(0x4019 | ((n) << 8))
#define MOVT(n)      W(0x0029 | ((n) << 8))
#define TST(m, n)    RR(0x2008, m, n)
#define JSR0()       W(0x400B)
#define NOP()        W(0x0009)
#define RAMB 128                         /* r11 = NES RAM + this */

static uint16_t *emit_pool(uint16_t *p, int over);

/* Keep every branch to cold code and every literal in reach: if the oldest
 * would be too far back after the next `need` words, put what is waiting
 * here, jumped over. (Only called if g.first: something is waiting.) */
static uint16_t *reach(uint16_t *p, uint32_t need)
{
    if ((uint32_t)(p - g.first) + 18u * g.nstub + 2u * g.nlit + 2u + need > 127u ||
        g.nstub > MAX_STUB - 3 || g.nlit > MAX_LIT - 4)
        p = emit_pool(p, 1);
    return p;
}

static void waiting(const uint16_t *site)
{
    if (!g.first)
        g.first = site;
}

static uint16_t *flush_pend(uint16_t *p)
{
    if (g.pend)
        ADDI(-(int)g.pend, 13);
    g.pend = 0;
    return p;
}

static uint16_t *lit_w(uint16_t *p, uint32_t v, int n)   /* mov.w @(lit,PC),n (sign-extended) */
{
    if (v < 0x80 || v >= 0xFF80) {
        MOVI(v, n);
        return p;
    }
    waiting(p);
    g.lit[g.nlit].site = p;
    g.lit[g.nlit].v = v;
    g.lit[g.nlit++].size = 2;
    W(0x9000 | (n << 8));
    return p;
}

static uint16_t *lit_l(uint16_t *p, uint32_t v, int n)
{
    waiting(p);
    g.lit[g.nlit].site = p;
    g.lit[g.nlit].v = v;
    g.lit[g.nlit++].size = 4;
    W(0xD000 | (n << 8));
    return p;
}

static uint16_t *imm8(uint16_t *p, uint32_t v, int n)     /* 0-255 */
{
    MOVI(v, n);
    if (v & 0x80)
        EXTUB(n, n);
    return p;
}

static stub_t *stub(int kind, uint16_t *site)
{
    stub_t *s;
    waiting(site);
    s = &g.stub[g.nstub++];
    s->kind = (uint8_t)kind;
    s->site = site;
    s->back = 0;
    s->pend = (uint8_t)g.pend;
    return s;
}

static void patch8(uint16_t *site, const uint16_t *to)       /* bt/bf */
{
    const int32_t d = (int32_t)(to - site) - 2;
    if (d > 127)
        g.bad = 1;                           /* (reach() should not let it) */
    *site = (uint16_t)((*site & 0xFF00) | (d & 0xFF));
}

static uint16_t *bra_to(uint16_t *p, const uint16_t *to)
{
    const int32_t d = (int32_t)(to - p) - 2;
    W(0xA000 | (d & 0xFFF));
    return p;
}

static uint16_t *plain_exit(uint16_t *p, uint16_t pc)
{
    LDGL(88);
    ADDI(-8, 0);
    JSR0();
    NOP();
    W(pc);
    return p;
}

/* An exit to a known PC: link area + plain exit. Links only go to targets in
 * the same 8 KB of 6502 space (one piece of ROM for every mapper here, so a
 * link stays valid as long as this code runs) or within the fixed PRG. */
static int can_link(const cpu6502_t *c, uint16_t to)
{
    return (to >> 13) == (g.pc0 >> 13) ||
           (g.pc0 >= jfixed_lo && to >= jfixed_lo && to >= c->sh2_start && to < c->sh2_lim);
}

static uint16_t *link_exit(uint16_t *p, const cpu6502_t *c, uint16_t to)
{
    if (can_link(c, to)) {
        LDGL(96);
        JSR0();
        NOP();
        p += LINK_WORDS - 3;                 /* (never run before link fills them) */
    }
    p = plain_exit(p, to);
    return p;
}

static uint16_t *emit_pool(uint16_t *p, int over)
{
    uint16_t *skip = 0;
    uint32_t i, j;
    if (!g.first)
        return p;
    g.first = 0;
    if (over) {
        skip = p;
        W(0);
        NOP();
    }
    /* the literals first (after a jump nothing falls into them) */
    for (j = 4; j >= 2; j -= 2)
        for (i = 0; i < g.nlit; i++) {
            lit_t *l = &g.lit[i];
            uint32_t k;
            uint16_t *at;
            if (l->size != j)
                continue;
            if (j == 4 && ((uintptr_t)p & 2))
                NOP();
            at = p;
            for (k = 0; k < i; k++)          /* the same one already there? */
                if (g.lit[k].size == 0x80 + j && g.lit[k].v == l->v) {
                    at = g.lit[k].site;
                    break;
                }
            if (at == p) {
                if (j == 4)
                    W(l->v >> 16);
                W(l->v);
            }
            if (j == 4)
                *l->site |= (uint16_t)(((uintptr_t)at - (((uintptr_t)l->site + 4) & ~(uintptr_t)3)) / 4);
            else
                *l->site |= (uint16_t)(at - l->site - 2);
            l->site = at;
            l->size = (uint8_t)(0x80 + j);
        }
    g.nlit = 0;
    for (i = 0; i < g.nstub; i++) {
        const stub_t *s = &g.stub[i];
        patch8(s->site, p);
        switch (s->kind) {
        case S_READ:
            if (s->pend)
                ADDI(-(int)s->pend, 13);
            LDGL(44);
            JSR0();
            MOV(2, 1);
            if (s->pend)
                ADDI(s->pend, 13);
            p = bra_to(p, s->back);
            EXTSB(0, s->reg);
            break;
        case S_WRITE:
            MOV(s->reg, 0);
            STGB(15);
            if (s->pend)
                ADDI(-(int)s->pend, 13);
            LDGL(48);
            JSR0();
            MOV(2, 1);
            ADDI(-(int)s->own, 13);
            MOVI(s->rem, 0);
            RR(0x3007, 0, 13);               /* cmp/gt r0,r13 */
            W(0x8B01);                       /* bf: end the run */
            p = bra_to(p, s->back);
            ADDI(s->pend + s->own, 13);
            p = plain_exit(p, s->a);
            break;
        default:                             /* S_BAIL */
            p = plain_exit(p, s->a);
            break;
        }
    }
    g.nstub = 0;
    if (skip) {
        const uint16_t *here = p;
        *skip = (uint16_t)(0xA000 | ((here - skip - 2) & 0xFFF));
    }
    return p;
}

/* ---- operands ---------------------------------------------------------- */

static uint16_t *zp_index(uint16_t *p, const ins_t *in, int m)   /* r0 = offset from r11 */
{
    const uint8_t z = in->h[1];
    MOVI(z ^ 0x80, 0);                       /* z - 128, as a signed byte */
    if (m == M_ZPX || m == M_IZX) {
        ADD(9, 0);
        EXTSB(0, 0);
    } else if (m == M_ZPY) {
        ADD(10, 0);
        EXTSB(0, 0);
    }
    return p;
}

/* r13 -= 1 if lo + index register `x` crosses a page */
static uint16_t *cross(uint16_t *p, uint32_t lo, int x)
{
    if (lo == 0)
        return p;
    if (lo < 0x80) {
        MOVI(lo, 1);
        ADD(x, 1);
        SHLR8(1);
    } else if (lo > 0x80) {
        MOVI(0x100 - lo, 1);
        RR(0x3002, 1, x);                    /* cmp/hs r1,x */
        MOVT(1);
    } else {
        MOV(x, 1);                           /* lo = 128: bit 7 of x */
        SHLL(1);
        SHLR8(1);
    }
    SUB(1, 13);
    return p;
}

/* the pointer at a zero page address -> r2 low, r4 high (both 0-255) */
static uint16_t *zp_pointer(uint16_t *p, const ins_t *in, int m)
{
    p = zp_index(p, in, m);
    LDB0(11, 2);
    if (m == M_IZX) {
        ADDI(1, 0);
        EXTSB(0, 0);
    } else if (in->h[1] == 0x7F) {
        MOVI(0, 0);
    } else {
        MOVI((in->h[1] + 1) ^ 0x80, 0);
    }
    LDB0(11, 4);
    EXTUB(2, 2);
    EXTUB(4, 4);
    return p;
}

/* r2 = address, r0 = its low byte, r1 = page pointer from rmap; the last word
 * is a branch to the slow read if there is none */
static uint16_t *page_read(uint16_t *p)
{
    MOV(2, 0);
    SHLR8(0);
    SHLL2(0);
    LDL0(6, 1);
    EXTUB(2, 0);
    TST(1, 1);
    W(0x8900);                               /* bt slow */
    return p;
}

/* PPU registers without C where the PPU state allows it (cpu6502_sh2.sx) */
extern const uint16_t cpu_sh2_pw0[], cpu_sh2_pw1[], cpu_sh2_pw3[], cpu_sh2_pw5[],
                      cpu_sh2_pw6[], cpu_sh2_pw7[], cpu_sh2_pr2[], cpu_sh2_pr7[];
extern const uint16_t cpu_sh2_mwsel[], cpu_sh2_mw1[], cpu_sh2_mw81[];
extern const uint16_t cpu_sh2_rdl[], cpu_sh2_wrl[];                   /* any register */
extern const uint16_t cpu_sh2_rp0[], cpu_sh2_rp1[], cpu_sh2_wp[];     /* $4016, $4017 */
uint8_t *cpu_sh2_sel, *cpu_sh2_m1, *cpu_sh2_pads, cpu_sh2_same81;     /* (cpu6502.h) */
const uint16_t *const cpu_sh2_pw[8] = {      /* (.Lslow_write uses it too) */
    cpu_sh2_pw0, cpu_sh2_pw1, 0, cpu_sh2_pw3, 0, cpu_sh2_pw5, cpu_sh2_pw6, cpu_sh2_pw7 };
static const uint16_t *const ppu_r[8] = { 0, 0, cpu_sh2_pr2, 0, 0, 0, 0, cpu_sh2_pr7 };

/* Call a routine at a known address; `slot`: its delay slot */
static uint16_t *call_to(uint16_t *p, const uint16_t *fn, uint16_t slot)
{
    p = lit_l(p, (uint32_t)fn, 1);
    p = flush_pend(p);
    W(0x410B);                               /* jsr @r1 */
    W(slot);
    return p;
}

/* The operand's byte, sign-extended, in register `to`. */
static uint16_t *read_op(uint16_t *p, const ins_t *in, int to)
{
    const uint32_t m = IN_M(in);
    const uint16_t a = (uint16_t)(in->h[1] | (in->h[2] << 8));
    const int x = (m == M_ABY || m == M_IZY) ? 10 : 9;
    uint16_t *site;
    stub_t *s;

    switch (m) {
    case M_ZP: case M_ZPX: case M_ZPY:
        p = zp_index(p, in, (int)m);
        LDB0(11, to);
        return p;
    case M_IZX:
        p = zp_pointer(p, in, M_IZX);
        SHLL8(4);
        ADD(4, 2);
        break;
    case M_IZY:
        p = zp_pointer(p, in, M_IZY);
        ADD(10, 2);
        MOV(2, 0);
        SHLR8(0);
        SUB(0, 13);                          /* the page crossing */
        SHLL8(4);
        ADD(4, 2);
        EXTUW(2, 2);
        break;
    default:
        if (in->k & K_RAM) {
            const uint32_t r = a & 0x7FFu;
            if (m != M_ABS)
                p = cross(p, a & 0xFFu, x);
            p = lit_w(p, (r - RAMB) & 0xFFFFu, 0);
            if (m != M_ABS)
                ADD(x, 0);
            LDB0(11, to);
            return p;
        }
        if (a >= 0x8000 && (((a ^ in->pc) < 0x2000 && (m == M_ABS || (a & 0x1FFF) <= 0x1F00)) ||
                            (in->pc >= jfixed_lo && a >= jfixed_lo && (m == M_ABS || a <= 0xFF00)))) {
            /* the same piece of ROM as this code: its place is known */
            p = lit_l(p, (uint32_t)(in->h + ((int32_t)a - (int32_t)in->pc)), 2);
            if (m == M_ABS) {
                RR(0x6000, 2, to);           /* mov.b @r2,to */
                return p;
            }
            p = cross(p, a & 0xFFu, x);
            MOV(x, 0);
            LDB0(2, to);
            return p;
        }
        if (m == M_ABS) {
            if (a >= 0x2000 && a < 0x4000 && ppu_r[a & 7u]) {
                p = call_to(p, ppu_r[a & 7u], 0x0009);
                EXTSB(0, to);
                return p;
            }
            if (a >= 0x2000 && a < 0x4100) { /* a register: always slow */
                if (a == 0x4016 || a == 0x4017) {
                    p = call_to(p, a & 1u ? cpu_sh2_rp1 : cpu_sh2_rp0, 0x0009);
                    EXTSB(0, to);
                    return p;
                }
                p = flush_pend(p);
                p = lit_w(p, a, 1);
                p = lit_l(p, (uint32_t)cpu_sh2_rdl, 0);
                JSR0();
                NOP();
                EXTSB(0, to);
                return p;
            }
            p = lit_w(p, a, 2);
            if (a & 0x8000)
                EXTUW(2, 2);
            break;
        }
        p = cross(p, a & 0xFFu, x);
        p = lit_w(p, a, 2);
        ADD(x, 2);
        EXTUW(2, 2);
        break;
    }
    p = page_read(p);
    site = p - 1;
    LDB0(1, to);
    s = stub(S_READ, site);
    s->reg = (uint8_t)to;
    s->back = p;
    return p;
}

/* Register `reg` to the operand. */
static uint16_t *write_op(uint16_t *p, const ins_t *in, int reg, uint32_t rem)
{
    const uint32_t m = IN_M(in), own = IN_C(in);
    const uint16_t a = (uint16_t)(in->h[1] | (in->h[2] << 8));
    const int x = (m == M_ABY) ? 10 : 9;
    uint16_t *site;
    stub_t *s;

    switch (m) {
    case M_ZP: case M_ZPX: case M_ZPY:
        p = zp_index(p, in, (int)m);
        STB0(reg, 11);
        return p;
    case M_IZX: case M_IZY:
        p = zp_pointer(p, in, (int)m);
        SHLL8(4);
        ADD(4, 2);
        if (m == M_IZY) {
            ADD(10, 2);
            EXTUW(2, 2);
        }
        break;
    default:
        if (in->k & K_RAM) {
            p = lit_w(p, ((a & 0x7FFu) - RAMB) & 0xFFFFu, 0);
            if (m != M_ABS)
                ADD(x, 0);
            STB0(reg, 11);
            return p;
        }
        if (m == M_ABS && ((a >= 0x8000 && !(jram && a < 0xE000)) || (a >= 0x2000 && a < 0x4100))) {
            /* a register or a mapper write: always slow */
            if (cpu_sh2_sel && (a & 0xE001) == 0x8000) {
                p = call_to(p, cpu_sh2_mwsel, (uint16_t)(0x6003 | (reg << 4)));
            } else if (cpu_sh2_same81 && (a & 0xE001) == 0x8001) {
                p = call_to(p, cpu_sh2_mw81, (uint16_t)(0x6003 | (reg << 4)));
            } else if (a == 0x4016) {
                p = call_to(p, cpu_sh2_wp, (uint16_t)(0x6003 | (reg << 4)));
            } else if (cpu_sh2_m1 && a >= 0x8000) {
                p = call_to(p, cpu_sh2_mw1 + ((a >> 13) & 3) * 2, (uint16_t)(0x6003 | (reg << 4)));
            } else if (a < 0x4000 && cpu_sh2_pw[a & 7u]) {
                p = call_to(p, cpu_sh2_pw[a & 7u], (uint16_t)(0x6003 | (reg << 4)));   /* mov reg,r0 */
            } else {
                MOV(reg, 0);
                STGB(15);
                p = flush_pend(p);
                p = lit_w(p, a, 1);
                if (a & 0x8000)
                    EXTUW(1, 1);
                p = lit_l(p, (uint32_t)cpu_sh2_wrl, 0);
                JSR0();
                NOP();
            }
            ADDI(-(int)own, 13);
            MOVI(rem, 0);
            RR(0x3007, 0, 13);
            site = p;
            W(0x8B00);                       /* bf: end the run */
            s = stub(S_BAIL, site);
            s->a = IN_NEXT(in);
            g.pend = (uint32_t)-(int32_t)own; /* (the caller adds it) */
            return p;
        }
        p = lit_w(p, a, 2);
        if (m != M_ABS)
            ADD(x, 2);
        if (m != M_ABS || (a & 0x8000))
            EXTUW(2, 2);
        break;
    }
    MOV(2, 1);
    SHLR8(1);
    SHLL2(1);
    LDGL(32);
    LDL0(1, 1);
    EXTUB(2, 0);
    TST(1, 1);
    site = p;
    W(0x8900);
    STB0(reg, 1);
    s = stub(S_WRITE, site);
    s->reg = (uint8_t)reg;
    s->own = (uint8_t)own;
    s->rem = (uint8_t)rem;
    s->a = IN_NEXT(in);
    s->back = p;
    return p;
}

/* ---- operations -------------------------------------------------------- */

static uint16_t *set_nz(uint16_t *p, const ins_t *in, int r)
{
    if (in->live & F_NZW) {
        EXTSB(r, 14);
        g.nzext = 1;
    }
    return p;
}

/* A shift of register r (0-255); result 0-255 and C */
static uint16_t *shift(uint16_t *p, const ins_t *in, int o, int r)
{
    if (o == O_ASL || o == O_ROL) {
        SHLL(r);
        if (o == O_ROL)
            ADD(7, r);
        if (in->live & F_CW) {
            MOV(r, 7);
            SHLR8(7);
        }
        EXTUB(r, r);
    } else {
        if (o == O_ROR) {
            MOV(7, 0);
            SHLL8(0);
            RR(0x200B, 0, r);                /* or r0,r */
        }
        SHLR(r);
        if (in->live & F_CW)
            MOVT(7);
    }
    return p;
}

/* r8 = r8 + r3 + carry, r3 0-255 */
static uint16_t *add_op(uint16_t *p, const ins_t *in)
{
    if (!(in->live & (F_CW | F_VW))) {
        ADD(3, 8);
        if (IN_CK(in) == 1)
            ADDI(1, 8);
        else if (IN_CK(in) == 2)
            ADD(7, 8);
        EXTUB(8, 8);
    } else {
        MOV(8, 1);
        ADD(3, 1);
        if (IN_CK(in) == 1)
            ADDI(1, 1);
        else if (IN_CK(in) == 2)
            ADD(7, 1);
        if (in->live & F_VW) {
            RR(0x200A, 1, 3);                /* (m ^ sum) & (a ^ sum), bit 7 */
            MOV(8, 0);
            RR(0x200A, 1, 0);
            RR(0x2009, 3, 0);
            W(0xC880);                       /* tst #128,r0 */
            MOVT(0);
            W(0xCA01);                       /* xor #1,r0 */
            STGB(9);
        }
        if (in->live & F_CW) {
            MOV(1, 7);
            SHLR8(7);
        }
        EXTUB(1, 8);
    }
    p = set_nz(p, in, 8);
    return p;
}

/* The test of a branch: taken on T = 1 if taken_on_t(op) */
static inline int taken_on_t(uint8_t op)
{
    return (op >> 6) == 3 ? (op >> 5) & 1 : !((op >> 5) & 1);   /* bit 5: taken if the flag is set */
}

static uint16_t *branch_test(uint16_t *p, uint8_t op)
{
    switch (op >> 6) {
    case 0:                                  /* N */
        W(0x4E11);                           /* cmp/pz r14 */
        break;
    case 1:                                  /* V */
        LDGB(9);
        TST(0, 0);
        break;
    case 2:                                  /* C */
        TST(7, 7);
        break;
    default:                                 /* Z */
        if (g.nzext) {
            TST(14, 14);
        } else {
            EXTUB(14, 0);
            TST(0, 0);
        }
        break;
    }
    return p;
}

/* Jump to `to`, closing a tight loop: the run stops there for nes.c's
 * loop_stop(), unless the loop is known not to be a wait loop. */
static uint16_t *loop_exit(uint16_t *p, const cpu6502_t *c, uint16_t to)
{
    uint16_t *site;
    p = imm8(p, to & 0xFF, 1);                   /* (noidle_map[low] = high byte) */
    LDGL(80);
    LDB0(1, 0);
    W(0x8800 | (to >> 8));                   /* cmp/eq #high,r0 */
    site = p;
    W(0x8B00);                               /* bf: stop */
    p = link_exit(p, c, to);
    patch8(site, p);
    p = lit_w(p, to, 11);
    LDGL(100);
    W(0x402B);                               /* jmp @r0 */
    EXTUW(11, 11);
    return p;
}

/* A delay loop (DEX / DEY / INX / INY, then BNE back to it): all rounds but
 * the last at once, if the budget covers the whole loop; the block's own
 * code then does the last round (or, near the budget's end, each of them). */
static uint16_t *delay_loop(uint16_t *p, uint8_t op, uint32_t round, uint32_t max)
{
    const int x = (op == 0xCA || op == 0xE8) ? 9 : 10;
    const int down = op == 0xCA || op == 0x88;
    uint16_t *site;
    if (down) {
        MOV(x, 1);
        ADDI(-1, 1);
    } else {
        RR(0x6007, x, 1);                    /* not */
    }
    EXTUB(1, 1);                             /* r1 = rounds before the last */
    MOV(1, 0);
    SHLL2(0);
    ADD(1, 0);
    if (round == 6)
        ADD(1, 0);
    MOV(13, 3);
    SUB(0, 3);
    MOVI(max, 0);
    RR(0x3007, 0, 3);                        /* cmp/gt r0,r3 */
    site = p;
    W(0x8B00);                               /* bf */
    MOV(3, 13);
    MOVI(down ? 1 : -1, x);
    if (!down)
        EXTUB(x, x);
    patch8(site, p);
    return p;
}

/* ---- Loops that fill or copy to $2007 ----
 * Nearly every game draws its screens with one of
 *      STA $2007 / DEY / BNE            (also DEX, INX, INY; CPX # or CPY #)
 *      LDA (zp),Y / STA $2007 / INY / BNE       (also LDA abs,X; INY / DEX)
 * (the first also with several stores a round).
 * All rounds but the last are done at once, as far as the budget, the
 * source's page and the PPU's page go, if the core could do the writes itself
 * (ppu_fastw_on). The block's own code does the last round, and any round
 * that is not possible this way. */
extern const uint16_t cpu_sh2_ppl[];

uint32_t cpu_sh2_ppu_loop(uint32_t n, uint32_t x, uint32_t parm, int32_t budget);
uint32_t cpu_sh2_ppu_loop(uint32_t n, uint32_t x, uint32_t parm, int32_t budget)
{
    const ppu_fastw_t *f = ppu_fastw_on;
    const uint8_t *src = 0;
    uint32_t cyc = parm & 31u, a = parm >> 16, reps = 1;
    const int32_t room = budget - (int32_t)((parm >> 5) & 127u) - 1;
    if (!f || n < 4u)
        return 0;
    if (parm & 0x1000u) {                    /* a copy: x is the index */
        uint8_t *const *map = f->ppu->cpu->rmap;
        const uint8_t *m;
        uint32_t lim;
        if (parm & 0x2000u)                  /* (zp),Y */
            a = map[0][a] | (uint32_t)map[0][(a + 1u) & 0xFFu] << 8;
        if ((a & 0xFFu) + x > 0xFFu)
            cyc++;                           /* (the read crosses a page) */
        a = (a + x) & 0xFFFFu;
        m = map[a >> 8];
        if (!m)
            return 0;
        src = m + (a & 0xFFu);
        lim = 0x100u - ((a & 0xFFu) > x ? (a & 0xFFu) : x);
        if (n > lim)
            n = lim;
    } else if (a) {                          /* a + 1 stores a round: whole rounds only */
        const uint32_t v = f->ppu->v;
        reps = a + 1u;
        cyc += a * 4u;
        if ((v & 0x3000u) == 0x3000u || (f->ppu->ctrl & 0x04))
            return 0;
        for (a = 0x400u - (v & 0x3FFu); n * reps > a; )
            n = (n * reps >= a + reps * 16u) ? n - 16u : n - 1u;
        if (n < 2u)
            return 0;
    }
    if (room < (int32_t)(n * cyc)) {
        if (room < (int32_t)(4u * cyc))
            return 0;
        n = (uint32_t)room / cyc;
    }
    if (reps > 1) {
        if (!ppu_fastw_run(0, (uint8_t)x, n * reps))
            return 0;
    } else {
        n = ppu_fastw_run(src, (uint8_t)x, n);
    }
    return (n * cyc) << 16 | n;
}

static uint16_t *ppu_loop(uint16_t *p, const ins_t *in, uint32_t n, uint32_t after, uint32_t max)
{
    const ins_t *const last = in + n - 1;    /* the BNE */
    uint32_t parm = 0, cyc, o, k;
    int val, cnt = 0, down = 0, up = 0, idx = 0, cmp = -1;   /* registers; up, down: bits */
    uint16_t *site;

    cyc = ((after ^ g.pc0) & 0xFF00) ? 4 : 3;
    o = IN_O(in);
    if (o == O_LDA) {
        const uint32_t m = IN_M(in);
        if (m != M_IZY && m != M_ABX && m != M_ABY)
            return p;
        idx = m == M_ABX ? 9 : 10;
        parm = m == M_IZY ? 0x3000u | (uint32_t)in->h[1] << 16
                          : 0x1000u | ((uint32_t)in->h[1] | (uint32_t)in->h[2] << 8) << 16;
        cyc += IN_C(in);
        in++;
        o = IN_O(in);
        if (o != O_STA)
            return p;
    } else if (o != O_STA && o != O_STX && o != O_STY) {
        return p;
    }
    if (IN_M(in) != M_ABS || in->h[1] != 0x07 || in->h[2] != 0x20)
        return p;
    val = 8 + (int)(o - O_STA);
    cyc += 4;
    if (!idx) {                              /* (several stores: Senjou no Ookami) */
        uint32_t more = 0;
        while (in[1].h[0] == in->h[0] && in[1].h[1] == 0x07 && in[1].h[2] == 0x20) {
            in++;
            more++;
        }
        parm = more << 16;
    }
    for (in++; in != last; in++) {
        o = IN_O(in);
        if (cmp >= 0)
            return p;
        if (o == O_INX || o == O_INY || o == O_DEX || o == O_DEY) {
            cnt = (o == O_INX || o == O_DEX) ? 9 : 10;
            if ((up | down) & (1 << cnt))
                return p;
            if (o == O_INX || o == O_INY)
                up |= 1 << cnt;
            else
                down |= 1 << cnt;
        } else if ((o == O_CPX || o == O_CPY) && IN_M(in) == M_IMM && cnt == 9 + (int)(o - O_CPX) && (up & (1 << cnt))) {
            cmp = in->h[1];
        } else {
            return p;
        }
        cyc += 2;
    }
    if (!cnt || (idx ? !(up & (1 << idx)) : ((up | down) & (1 << val))))
        return p;
    /* r4 = rounds before the last */
    if (cmp >= 0) {
        MOVI(cmp - 1, 4);
        SUB(cnt, 4);
    } else if (down & (1 << cnt)) {
        MOV(cnt, 4);
        ADDI(-1, 4);
    } else {
        RR(0x6007, cnt, 4);                  /* not */
    }
    EXTUB(4, 4);
    p = lit_l(p, parm | max << 5 | cyc, 3);
    p = call_to(p, cpu_sh2_ppl, (uint16_t)(0x6503 | ((idx ? idx : val) << 4)));   /* mov reg,r5 */
    TST(0, 0);
    site = p;
    W(0x8900);                               /* bt */
    EXTUB(0, 2);
    W(0x4029);                               /* shlr16 r0 */
    SUB(0, 13);
    for (k = 9; k <= 10; k++)
        if ((up | down) & (1 << k)) {
            if (up & (1 << k))
                ADD(2, (int)k);
            else
                SUB(2, (int)k);
            EXTUB((int)k, (int)k);
        }
    /* the flags as the round before leaves them (the store may end the run) */
    if (cmp >= 0) {
        p = imm8(p, (uint32_t)cmp, 3);
        RR(0x3002, 3, cnt);                  /* cmp/hs r3,cnt */
        MOVT(7);
        MOV(cnt, 14);
        SUB(3, 14);
        EXTSB(14, 14);
    } else {
        EXTSB(cnt, 14);
    }
    patch8(site, p);
    return p;
}

/* One instruction that has a descriptor */
static uint16_t *emit_op(uint16_t *p, const cpu6502_t *c, const ins_t *in, uint32_t rem)
{
    const int o = (int)IN_O(in), m = (int)IN_M(in);
    const uint8_t imm = in->h[1];
    int r;

    switch (o) {
    case O_LDA: case O_LDX: case O_LDY:
        r = 8 + (o - O_LDA);
        if (m == M_IMM) {
            if ((in->live & F_NZW) && (imm & 0x80)) {
                MOVI(imm, 14);
                EXTUB(14, r);
                g.nzext = 1;
            } else {
                p = imm8(p, imm, r);
                if (in->live & F_NZW) {
                    MOVI(imm, 14);
                    g.nzext = 1;
                }
            }
        } else if (in->live & F_NZW) {
            p = read_op(p, in, 14);
            EXTUB(14, r);
            g.nzext = 1;
        } else {
            p = read_op(p, in, r);
            EXTUB(r, r);
        }
        break;
    case O_STA: case O_STX: case O_STY:
        p = write_op(p, in, 8 + (o - O_STA), rem);
        break;
    case O_AND: case O_ORA: case O_EOR:
        if (m == M_IMM)
            p = imm8(p, imm, 3);
        else {
            p = read_op(p, in, 3);
            if (o != O_AND)
                EXTUB(3, 3);
        }
        RR(o == O_AND ? 0x2009 : o == O_ORA ? 0x200B : 0x200A, 3, 8);
        p = set_nz(p, in, 8);
        break;
    case O_ADC: case O_SBC:
        if (m == M_IMM)
            p = imm8(p, o == O_SBC ? (uint8_t)~imm : imm, 3);
        else {
            p = read_op(p, in, 3);
            if (o == O_SBC)
                RR(0x6007, 3, 3);            /* not */
            EXTUB(3, 3);
        }
        p = add_op(p, in);
        break;
    case O_CMP: case O_CPX: case O_CPY:
        r = 8 + (o - O_CMP);
        if (m == M_IMM)
            p = imm8(p, imm, 3);
        else {
            p = read_op(p, in, 3);
            EXTUB(3, 3);
        }
        if (in->live & F_CW) {
            RR(0x3002, 3, r);                /* cmp/hs r3,r */
            MOVT(7);
        }
        if (in->live & F_NZW) {
            MOV(r, 14);
            SUB(3, 14);
            EXTSB(14, 14);
            g.nzext = 1;
        }
        break;
    case O_BIT:
        p = read_op(p, in, 14);
        if (in->live & F_VW) {
            EXTUB(14, 0);
            W(0x4009); W(0x4009); W(0x4009); /* shlr2 r0 x 3 */
            W(0xC901);                       /* and #1,r0 */
            STGB(9);
        }
        TST(8, 14);
        W(0x8B02);                           /* bf: to the mov below */
        SHLR8(14);
        W(0xA002);                           /* bra: past the or (slot: shll8) */
        SHLL8(14);
        MOVI(1, 0);
        RR(0x200B, 0, 14);
        g.nzext = 0;
        break;
    case O_INC: case O_DEC: case O_ASL: case O_LSR: case O_ROL: case O_ROR:
        if (m == M_IMP) {
            p = shift(p, in, o, 8);
            p = set_nz(p, in, 8);
            break;
        }
        /* RAM only (see decode): r0 stays the index */
        if (m == M_ZP || m == M_ZPX)
            p = zp_index(p, in, m);
        else {
            const uint16_t a = (uint16_t)(in->h[1] | (in->h[2] << 8));
            p = lit_w(p, ((a & 0x7FFu) - RAMB) & 0xFFFFu, 0);
            if (m == M_ABX)
                ADD(9, 0);
        }
        if (o == O_ROR) {                    /* (shift uses r0) */
            MOV(0, 2);
            ADD(11, 2);
            RR(0x6000, 2, 3);
            EXTUB(3, 3);
            p = shift(p, in, o, 3);
            RR(0x2000, 3, 2);
        } else {
            LDB0(11, 3);
            if (o == O_INC || o == O_DEC)
                ADDI(o == O_INC ? 1 : -1, 3);
            else {
                EXTUB(3, 3);
                p = shift(p, in, o, 3);
            }
            STB0(3, 11);
        }
        p = set_nz(p, in, 3);
        break;
    case O_INX: case O_INY: case O_DEX: case O_DEY:
        r = (o == O_INX || o == O_DEX) ? 9 : 10;
        ADDI((o == O_INX || o == O_INY) ? 1 : -1, r);
        EXTUB(r, r);
        p = set_nz(p, in, r);
        break;
    case O_TAX: MOV(8, 9);  p = set_nz(p, in, 8); break;
    case O_TAY: MOV(8, 10); p = set_nz(p, in, 8); break;
    case O_TXA: MOV(9, 8);  p = set_nz(p, in, 8); break;
    case O_TYA: MOV(10, 8); p = set_nz(p, in, 8); break;
    case O_TXS:
        MOV(9, 0);
        STGB(5);
        break;
    case O_CLC: case O_SEC:
        if (in->live & F_CW)
            MOVI(o == O_SEC, 7);
        break;
    case O_CLV:
        if (in->live & F_VW) {
            MOVI(0, 0);
            STGB(9);
        }
        break;
    case O_PHA:
        LDGB(5);
        EXTUB(0, 0);
        W(0x5161);                           /* mov.l @(4,r6),r1: the stack page */
        STB0(8, 1);
        ADDI(-1, 0);
        STGB(5);
        break;
    case O_PLA:
        LDGB(5);
        ADDI(1, 0);
        STGB(5);
        EXTUB(0, 0);
        W(0x5161);
        LDB0(1, 8);
        p = set_nz(p, in, 8);
        EXTUB(8, 8);
        break;
    case O_JSR: {
        const uint16_t ret = (uint16_t)(in->pc + 2);
        LDGB(5);
        EXTUB(0, 0);
        W(0x5161);
        MOVI(ret >> 8, 3);
        STB0(3, 1);
        ADDI(-1, 0);
        EXTUB(0, 0);
        MOVI(ret & 0xFF, 4);
        STB0(4, 1);
        ADDI(-1, 0);
        STGB(5);
        g.pend += 6;
        p = flush_pend(p);
        p = link_exit(p, c, (uint16_t)(in->h[1] | (in->h[2] << 8)));
        return p;
    }
    case O_JMP:
        g.pend += 3;
        p = flush_pend(p);
        p = ((in->k & K_TIGHT) ? loop_exit : link_exit)(p, c, (uint16_t)(in->h[1] | (in->h[2] << 8)));
        return p;
    case O_BRA: {
        const uint16_t nt = (uint16_t)(in->pc + 2);
        const uint16_t to = (uint16_t)(nt + (int8_t)imm);
        const uint32_t tc = ((nt ^ to) & 0xFF00) ? 4 : 3;
        uint16_t *site = p = branch_test(p, in->h[0]);
        const uint32_t p0 = g.pend;
        W(taken_on_t(in->h[0]) ? 0x8B00 : 0x8900);           /* not taken: over */
        g.pend += tc;
        p = flush_pend(p);
        p = ((in->k & K_TIGHT) ? loop_exit : link_exit)(p, c, to);
        patch8(site, p);
        g.pend = p0 + 2;
        p = flush_pend(p);
        p = link_exit(p, c, nt);
        return p;
    }
    default:                                 /* O_NOP */
        break;
    }
    g.pend += IN_C(in);
    return p;
}
