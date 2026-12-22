/*
 * cpu6502.c - Ricoh 2A03 (NES 6502) CPU core, reference implementation.
 *
 * Covers all 256 opcodes, including the unofficial ones games and test ROMs
 * use. Cycle counts include page-crossing and branch penalties.
 * Read-modify-write instructions perform the 6502's dummy write of the old
 * value, which some mappers (MMC1) depend on.
 */
#include "cpu6502.h"

#include <stddef.h>

#ifdef __sh__
/* The SH-2 assembly core hard-codes these offsets. */
#define CHECK_OFF(f, o) typedef char check_##f[(offsetof(cpu6502_t, f) == (o)) ? 1 : -1]
CHECK_OFF(pc, 0);  CHECK_OFF(a, 2);  CHECK_OFF(x, 3);  CHECK_OFF(y, 4);  CHECK_OFF(s, 5);
CHECK_OFF(n_val, 6); CHECK_OFF(z_val, 7); CHECK_OFF(c, 8); CHECK_OFF(v, 9);
CHECK_OFF(i, 10); CHECK_OFF(d, 11); CHECK_OFF(nmi_pending, 12); CHECK_OFF(irq_line, 13);
CHECK_OFF(jammed, 14); CHECK_OFF(scratch, 15); CHECK_OFF(cycles, 16);
CHECK_OFF(read, 20); CHECK_OFF(write, 24); CHECK_OFF(ctx, 28); CHECK_OFF(wmap_ptr, 32);
CHECK_OFF(sh2_jt, 36); CHECK_OFF(sh2_exit, 40); CHECK_OFF(sh2_rd, 44); CHECK_OFF(sh2_wr, 48);
CHECK_OFF(sh2_pack, 52); CHECK_OFF(sh2_unpack, 56); CHECK_OFF(sh2_spare, 60);
CHECK_OFF(sh2_start, 64); CHECK_OFF(sh2_lim, 68); CHECK_OFF(sh2_regions, 72);
CHECK_OFF(sh2_rdirty, 76); CHECK_OFF(sh2_nomap, 80); CHECK_OFF(sh2_defer, 84); CHECK_OFF(sh2_jnext, 88); CHECK_OFF(sh2_jtab, 92);
CHECK_OFF(sh2_jxfer, 96); CHECK_OFF(sh2_jloop, 100); CHECK_OFF(rmap, 104); CHECK_OFF(wmap, 1128);
#endif

/* Base cycle counts. Page-cross and branch penalties are added at runtime. */
static const uint8_t cycle_table[256] = {
/*        0 1 2 3 4 5 6 7 8 9 A B C D E F */
/* 0 */   7,6,2,8,3,3,5,5,3,2,2,2,4,4,6,6,
/* 1 */   2,5,2,8,4,4,6,6,2,4,2,7,4,4,7,7,
/* 2 */   6,6,2,8,3,3,5,5,4,2,2,2,4,4,6,6,
/* 3 */   2,5,2,8,4,4,6,6,2,4,2,7,4,4,7,7,
/* 4 */   6,6,2,8,3,3,5,5,3,2,2,2,3,4,6,6,
/* 5 */   2,5,2,8,4,4,6,6,2,4,2,7,4,4,7,7,
/* 6 */   6,6,2,8,3,3,5,5,4,2,2,2,5,4,6,6,
/* 7 */   2,5,2,8,4,4,6,6,2,4,2,7,4,4,7,7,
/* 8 */   2,6,2,6,3,3,3,3,2,2,2,2,4,4,4,4,
/* 9 */   2,6,2,6,4,4,4,4,2,5,2,5,5,5,5,5,
/* A */   2,6,2,6,3,3,3,3,2,2,2,2,4,4,4,4,
/* B */   2,5,2,5,4,4,4,4,2,4,2,4,4,4,4,4,
/* C */   2,6,2,8,3,3,5,5,2,2,2,2,4,4,6,6,
/* D */   2,5,2,8,4,4,6,6,2,4,2,7,4,4,7,7,
/* E */   2,6,2,8,3,3,5,5,2,2,2,2,4,4,6,6,
/* F */   2,5,2,8,4,4,6,6,2,4,2,7,4,4,7,7,
};

/* ------------------------------------------------------------------------ */
/* Memory access                                                            */

static inline uint8_t rd(cpu6502_t *c, uint16_t a)
{
    uint8_t *p = c->rmap[a >> 8];
    return p ? p[a & 0xFF] : c->read(c->ctx, a);
}

static inline void wr(cpu6502_t *c, uint16_t a, uint8_t v)
{
    uint8_t *p = c->wmap[a >> 8];
    if (p)
        p[a & 0xFF] = v;
    else
        c->write(c->ctx, a, v);
}

static inline void push(cpu6502_t *c, uint8_t v)
{
    wr(c, 0x100 | c->s, v);
    c->s--;
}

static inline uint8_t pop(cpu6502_t *c)
{
    c->s++;
    return rd(c, 0x100 | c->s);
}

/* ------------------------------------------------------------------------ */
/* Flags                                                                    */

#define SET_NZ(val) do { c->n_val = c->z_val = (uint8_t)(val); } while (0)

uint8_t cpu_get_p(const cpu6502_t *c)
{
    return (uint8_t)((c->n_val & 0x80)
                   | (c->v << 6)
                   | P_U
                   | (c->d << 3)
                   | (c->i << 2)
                   | ((c->z_val == 0) << 1)
                   | c->c);
}

void cpu_set_p(cpu6502_t *c, uint8_t p)
{
    c->n_val = p & 0x80;
    c->z_val = (p & P_Z) ? 0 : 1;
    c->v = (p >> 6) & 1;
    c->d = (p >> 3) & 1;
    c->i = (p >> 2) & 1;
    c->c = p & 1;
}

/* ------------------------------------------------------------------------ */
/* Interrupts                                                               */

static void interrupt(cpu6502_t *c, uint16_t vector, uint8_t pushed_b)
{
    push(c, c->pc >> 8);
    push(c, c->pc & 0xFF);
    push(c, (uint8_t)(cpu_get_p(c) | pushed_b));
    c->i = 1;
    c->pc = (uint16_t)(rd(c, vector) | (rd(c, vector + 1) << 8));
}

void cpu_nmi(cpu6502_t *c) { c->nmi_pending = 1; }

/* An NMI raised by the last cycle of the instruction now running (a write
 * that enables it): the CPU polls for interrupts before that cycle, so one
 * more instruction runs first. 2 = that one is still to run. */
void cpu_nmi_late(cpu6502_t *c)
{
    if (!c->nmi_pending)
        c->nmi_pending = 2;
}

void cpu_set_irq(cpu6502_t *c, uint8_t source_mask, int asserted)
{
    if (asserted)
        c->irq_line |= source_mask;
    else
        c->irq_line &= (uint8_t)~source_mask;
}

/* ------------------------------------------------------------------------ */
/* Setup                                                                    */

void cpu_init(cpu6502_t *c, cpu_read_fn rd_fn, cpu_write_fn wr_fn, void *ctx)
{
    int i;
    for (i = 0; i < 256; i++) {
        c->rmap[i] = NULL;
        c->wmap[i] = NULL;
    }
    c->read = rd_fn;
    c->write = wr_fn;
    c->ctx = ctx;
    c->wmap_ptr = c->wmap;
    c->sh2_nomap = c->noidle_map;
    c->sh2_jt = c->sh2_exit = c->sh2_rd = c->sh2_wr = NULL;
    c->sh2_pack = c->sh2_unpack = c->sh2_spare = NULL;
    c->sh2_start = c->sh2_lim = 0;
    c->sh2_regions = c->region_tab;
    c->sh2_rdirty = 1;
    c->scratch = 0;
    c->a = c->x = c->y = 0;
    c->s = 0;
    c->pc = 0;
    c->nmi_pending = 0;
    c->irq_line = 0;
    c->jammed = 0;
    c->cycles = 0;
    cpu_set_p(c, 0x24);
}

void cpu_reset(cpu6502_t *c)
{
    c->s = (uint8_t)(c->s - 3);   /* reset performs three suppressed pushes */
    c->i = 1;
    c->jammed = 0;
    c->nmi_pending = 0;
    c->pc = (uint16_t)(rd(c, 0xFFFC) | (rd(c, 0xFFFD) << 8));
    c->cycles += 7;
}

uint8_t cpu_peek(cpu6502_t *c, uint16_t addr) { return rd(c, addr); }

/* ------------------------------------------------------------------------ */
/* Execution                                                                */

#define BRANCH(cond)                                                    \
    do {                                                                \
        int8_t off_ = (int8_t)rd_pc(c);                               \
        if (cond) {                                                     \
            uint16_t np_ = (uint16_t)(c->pc + off_);                    \
            extra += 1 + (((np_ ^ c->pc) & 0x100) != 0);                \
            c->pc = np_;                                                \
        }                                                               \
    } while (0)

static int cpu_step_op(cpu6502_t *c);

int cpu_step(cpu6502_t *c)
{
    if (c->jammed) {
        c->cycles += 1;
        return 1;
    }

    if (c->nmi_pending == 2) {
        c->nmi_pending = 1;                  /* after this instruction */
    } else if (c->nmi_pending) {
        c->nmi_pending = 0;
        interrupt(c, 0xFFFA, 0);
        c->cycles += 7;
        return 7;
    }
    if (c->irq_line && !c->i) {
        interrupt(c, 0xFFFE, 0);
        c->cycles += 7;
        return 7;
    }

    return cpu_step_op(c);
}

/* ------------------------------------------------------------------------ */
/* One instruction, compiled for size (with its own copies of the memory
 * helpers: GCC does not inline across optimize settings). The assembly core
 * and the translated blocks run the game; this runs only instructions at
 * the edge of a code region or in an I/O page, and the wait-loop checks.
 * -O2 made it 21 KB of high work RAM, -Os 8 KB. Interrupts (above) stay -O2. */
#pragma GCC push_options
#pragma GCC optimize ("Os")

static inline uint8_t rd_os(cpu6502_t *c, uint16_t a)
{
    uint8_t *p = c->rmap[a >> 8];
    return p ? p[a & 0xFF] : c->read(c->ctx, a);
}

static inline void wr_os(cpu6502_t *c, uint16_t a, uint8_t v)
{
    uint8_t *p = c->wmap[a >> 8];
    if (p)
        p[a & 0xFF] = v;
    else
        c->write(c->ctx, a, v);
}

static inline void push_os(cpu6502_t *c, uint8_t v)
{
    wr_os(c, 0x100 | c->s, v);
    c->s--;
}

static inline uint8_t pop_os(cpu6502_t *c)
{
    c->s++;
    return rd_os(c, 0x100 | c->s);
}

/* the fetches of the instruction itself: inlined (most of the cost) */
static inline __attribute__((always_inline)) uint8_t rd_pc(cpu6502_t *c)
{
    const uint16_t a = c->pc++;
    uint8_t *p = c->rmap[a >> 8];
    return p ? p[a & 0xFF] : c->read(c->ctx, a);
}

#define rd   rd_os
#define wr   wr_os
#define push push_os
#define pop  pop_os

/* ------------------------------------------------------------------------ */
/* Addressing modes. Each returns an effective address and advances PC.     */
/* The *_r variants add the page-crossing cycle used by read instructions.  */

static inline uint16_t am_zp(cpu6502_t *c)  { return rd_pc(c); }
static inline uint16_t am_zpx(cpu6502_t *c) { return (uint8_t)(rd_pc(c) + c->x); }
static inline uint16_t am_zpy(cpu6502_t *c) { return (uint8_t)(rd_pc(c) + c->y); }

static inline uint16_t am_abs(cpu6502_t *c)
{
    uint16_t lo = rd_pc(c);
    uint16_t hi = rd_pc(c);
    return (uint16_t)(lo | (hi << 8));
}

static inline uint16_t am_abx_r(cpu6502_t *c, int *extra)
{
    uint16_t base = am_abs(c);
    uint16_t ea = (uint16_t)(base + c->x);
    *extra += ((base ^ ea) & 0x100) != 0;
    return ea;
}

static inline uint16_t am_aby_r(cpu6502_t *c, int *extra)
{
    uint16_t base = am_abs(c);
    uint16_t ea = (uint16_t)(base + c->y);
    *extra += ((base ^ ea) & 0x100) != 0;
    return ea;
}

static inline uint16_t am_abx(cpu6502_t *c) { return (uint16_t)(am_abs(c) + c->x); }
static inline uint16_t am_aby(cpu6502_t *c) { return (uint16_t)(am_abs(c) + c->y); }

static inline uint16_t am_izx(cpu6502_t *c)
{
    uint8_t zp = (uint8_t)(rd_pc(c) + c->x);
    uint16_t lo = rd(c, zp);
    uint16_t hi = rd(c, (uint8_t)(zp + 1));
    return (uint16_t)(lo | (hi << 8));
}

static inline uint16_t am_izy_base(cpu6502_t *c)
{
    uint8_t zp = rd_pc(c);
    uint16_t lo = rd(c, zp);
    uint16_t hi = rd(c, (uint8_t)(zp + 1));
    return (uint16_t)(lo | (hi << 8));
}

static inline uint16_t am_izy_r(cpu6502_t *c, int *extra)
{
    uint16_t base = am_izy_base(c);
    uint16_t ea = (uint16_t)(base + c->y);
    *extra += ((base ^ ea) & 0x100) != 0;
    return ea;
}

static inline uint16_t am_izy(cpu6502_t *c) { return (uint16_t)(am_izy_base(c) + c->y); }

/* ------------------------------------------------------------------------ */
/* ALU operations                                                           */

static inline void op_adc(cpu6502_t *c, uint8_t m)
{
    unsigned sum = (unsigned)c->a + m + c->c;
    c->v = ((~(c->a ^ m) & (c->a ^ sum)) & 0x80) != 0;
    c->c = sum > 0xFF;
    c->a = (uint8_t)sum;
    SET_NZ(c->a);
}

static inline void op_sbc(cpu6502_t *c, uint8_t m) { op_adc(c, (uint8_t)~m); }

static inline void op_cmp(cpu6502_t *c, uint8_t reg, uint8_t m)
{
    c->c = reg >= m;
    SET_NZ(reg - m);
}

static inline uint8_t op_asl(cpu6502_t *c, uint8_t m)
{
    c->c = m >> 7;
    m <<= 1;
    SET_NZ(m);
    return m;
}

static inline uint8_t op_lsr(cpu6502_t *c, uint8_t m)
{
    c->c = m & 1;
    m >>= 1;
    SET_NZ(m);
    return m;
}

static inline uint8_t op_rol(cpu6502_t *c, uint8_t m)
{
    uint8_t r = (uint8_t)((m << 1) | c->c);
    c->c = m >> 7;
    SET_NZ(r);
    return r;
}

static inline uint8_t op_ror(cpu6502_t *c, uint8_t m)
{
    uint8_t r = (uint8_t)((m >> 1) | (c->c << 7));
    c->c = m & 1;
    SET_NZ(r);
    return r;
}

static inline void op_bit(cpu6502_t *c, uint8_t m)
{
    c->z_val = c->a & m;
    c->n_val = m;
    c->v = (m >> 6) & 1;
}

/* Read-modify-write helper: dummy write of the old value, then the new. */
#define RMW(addr_expr, opfn)                         \
    do {                                             \
        uint16_t ea_ = (addr_expr);                  \
        uint8_t  m_  = rd(c, ea_);                   \
        wr(c, ea_, m_);                              \
        m_ = opfn(c, m_);                            \
        wr(c, ea_, m_);                              \
    } while (0)

/* Unofficial RMW combos */
static inline uint8_t op_slo(cpu6502_t *c, uint8_t m) { m = op_asl(c, m); c->a |= m; SET_NZ(c->a); return m; }
static inline uint8_t op_rla(cpu6502_t *c, uint8_t m) { m = op_rol(c, m); c->a &= m; SET_NZ(c->a); return m; }
static inline uint8_t op_sre(cpu6502_t *c, uint8_t m) { m = op_lsr(c, m); c->a ^= m; SET_NZ(c->a); return m; }
static inline uint8_t op_rra(cpu6502_t *c, uint8_t m) { m = op_ror(c, m); op_adc(c, m); return m; }
static inline uint8_t op_dcp(cpu6502_t *c, uint8_t m) { m--; op_cmp(c, c->a, m); return m; }
static inline uint8_t op_isb(cpu6502_t *c, uint8_t m) { m++; op_sbc(c, m); return m; }
static inline uint8_t op_inc(cpu6502_t *c, uint8_t m) { m++; SET_NZ(m); return m; }
static inline uint8_t op_dec(cpu6502_t *c, uint8_t m) { m--; SET_NZ(m); return m; }


static int cpu_step_op(cpu6502_t *c)
{
    int extra = 0;
    uint8_t op;
    uint16_t ea;
    uint8_t m;

    op = rd_pc(c);
#ifdef OPCOUNT
    { extern unsigned long g_opcount[256]; g_opcount[op]++; }
#endif

    switch (op) {
    /* ---- Loads ---- */
    case 0xA9: c->a = rd_pc(c);                 SET_NZ(c->a); break;
    case 0xA5: c->a = rd(c, am_zp(c));                SET_NZ(c->a); break;
    case 0xB5: c->a = rd(c, am_zpx(c));               SET_NZ(c->a); break;
    case 0xAD: c->a = rd(c, am_abs(c));               SET_NZ(c->a); break;
    case 0xBD: c->a = rd(c, am_abx_r(c, &extra));     SET_NZ(c->a); break;
    case 0xB9: c->a = rd(c, am_aby_r(c, &extra));     SET_NZ(c->a); break;
    case 0xA1: c->a = rd(c, am_izx(c));               SET_NZ(c->a); break;
    case 0xB1: c->a = rd(c, am_izy_r(c, &extra));     SET_NZ(c->a); break;

    case 0xA2: c->x = rd_pc(c);                 SET_NZ(c->x); break;
    case 0xA6: c->x = rd(c, am_zp(c));                SET_NZ(c->x); break;
    case 0xB6: c->x = rd(c, am_zpy(c));               SET_NZ(c->x); break;
    case 0xAE: c->x = rd(c, am_abs(c));               SET_NZ(c->x); break;
    case 0xBE: c->x = rd(c, am_aby_r(c, &extra));     SET_NZ(c->x); break;

    case 0xA0: c->y = rd_pc(c);                 SET_NZ(c->y); break;
    case 0xA4: c->y = rd(c, am_zp(c));                SET_NZ(c->y); break;
    case 0xB4: c->y = rd(c, am_zpx(c));               SET_NZ(c->y); break;
    case 0xAC: c->y = rd(c, am_abs(c));               SET_NZ(c->y); break;
    case 0xBC: c->y = rd(c, am_abx_r(c, &extra));     SET_NZ(c->y); break;

    /* ---- Stores ---- */
    case 0x85: wr(c, am_zp(c),  c->a); break;
    case 0x95: wr(c, am_zpx(c), c->a); break;
    case 0x8D: wr(c, am_abs(c), c->a); break;
    case 0x9D: wr(c, am_abx(c), c->a); break;
    case 0x99: wr(c, am_aby(c), c->a); break;
    case 0x81: wr(c, am_izx(c), c->a); break;
    case 0x91: wr(c, am_izy(c), c->a); break;
    case 0x86: wr(c, am_zp(c),  c->x); break;
    case 0x96: wr(c, am_zpy(c), c->x); break;
    case 0x8E: wr(c, am_abs(c), c->x); break;
    case 0x84: wr(c, am_zp(c),  c->y); break;
    case 0x94: wr(c, am_zpx(c), c->y); break;
    case 0x8C: wr(c, am_abs(c), c->y); break;

    /* ---- Transfers ---- */
    case 0xAA: c->x = c->a; SET_NZ(c->x); break;   /* TAX */
    case 0xA8: c->y = c->a; SET_NZ(c->y); break;   /* TAY */
    case 0x8A: c->a = c->x; SET_NZ(c->a); break;   /* TXA */
    case 0x98: c->a = c->y; SET_NZ(c->a); break;   /* TYA */
    case 0xBA: c->x = c->s; SET_NZ(c->x); break;   /* TSX */
    case 0x9A: c->s = c->x;               break;   /* TXS */

    /* ---- Stack ---- */
    case 0x48: push(c, c->a); break;                                   /* PHA */
    case 0x08: push(c, (uint8_t)(cpu_get_p(c) | P_B)); break;          /* PHP */
    case 0x68: c->a = pop(c); SET_NZ(c->a); break;                     /* PLA */
    case 0x28: cpu_set_p(c, pop(c)); break;                            /* PLP */

    /* ---- ALU: ADC / SBC ---- */
    case 0x69: op_adc(c, rd_pc(c)); break;
    case 0x65: op_adc(c, rd(c, am_zp(c))); break;
    case 0x75: op_adc(c, rd(c, am_zpx(c))); break;
    case 0x6D: op_adc(c, rd(c, am_abs(c))); break;
    case 0x7D: op_adc(c, rd(c, am_abx_r(c, &extra))); break;
    case 0x79: op_adc(c, rd(c, am_aby_r(c, &extra))); break;
    case 0x61: op_adc(c, rd(c, am_izx(c))); break;
    case 0x71: op_adc(c, rd(c, am_izy_r(c, &extra))); break;

    case 0xE9: case 0xEB: op_sbc(c, rd_pc(c)); break;   /* EB: unofficial */
    case 0xE5: op_sbc(c, rd(c, am_zp(c))); break;
    case 0xF5: op_sbc(c, rd(c, am_zpx(c))); break;
    case 0xED: op_sbc(c, rd(c, am_abs(c))); break;
    case 0xFD: op_sbc(c, rd(c, am_abx_r(c, &extra))); break;
    case 0xF9: op_sbc(c, rd(c, am_aby_r(c, &extra))); break;
    case 0xE1: op_sbc(c, rd(c, am_izx(c))); break;
    case 0xF1: op_sbc(c, rd(c, am_izy_r(c, &extra))); break;

    /* ---- ALU: AND / ORA / EOR ---- */
    case 0x29: c->a &= rd_pc(c);                SET_NZ(c->a); break;
    case 0x25: c->a &= rd(c, am_zp(c));               SET_NZ(c->a); break;
    case 0x35: c->a &= rd(c, am_zpx(c));              SET_NZ(c->a); break;
    case 0x2D: c->a &= rd(c, am_abs(c));              SET_NZ(c->a); break;
    case 0x3D: c->a &= rd(c, am_abx_r(c, &extra));    SET_NZ(c->a); break;
    case 0x39: c->a &= rd(c, am_aby_r(c, &extra));    SET_NZ(c->a); break;
    case 0x21: c->a &= rd(c, am_izx(c));              SET_NZ(c->a); break;
    case 0x31: c->a &= rd(c, am_izy_r(c, &extra));    SET_NZ(c->a); break;

    case 0x09: c->a |= rd_pc(c);                SET_NZ(c->a); break;
    case 0x05: c->a |= rd(c, am_zp(c));               SET_NZ(c->a); break;
    case 0x15: c->a |= rd(c, am_zpx(c));              SET_NZ(c->a); break;
    case 0x0D: c->a |= rd(c, am_abs(c));              SET_NZ(c->a); break;
    case 0x1D: c->a |= rd(c, am_abx_r(c, &extra));    SET_NZ(c->a); break;
    case 0x19: c->a |= rd(c, am_aby_r(c, &extra));    SET_NZ(c->a); break;
    case 0x01: c->a |= rd(c, am_izx(c));              SET_NZ(c->a); break;
    case 0x11: c->a |= rd(c, am_izy_r(c, &extra));    SET_NZ(c->a); break;

    case 0x49: c->a ^= rd_pc(c);                SET_NZ(c->a); break;
    case 0x45: c->a ^= rd(c, am_zp(c));               SET_NZ(c->a); break;
    case 0x55: c->a ^= rd(c, am_zpx(c));              SET_NZ(c->a); break;
    case 0x4D: c->a ^= rd(c, am_abs(c));              SET_NZ(c->a); break;
    case 0x5D: c->a ^= rd(c, am_abx_r(c, &extra));    SET_NZ(c->a); break;
    case 0x59: c->a ^= rd(c, am_aby_r(c, &extra));    SET_NZ(c->a); break;
    case 0x41: c->a ^= rd(c, am_izx(c));              SET_NZ(c->a); break;
    case 0x51: c->a ^= rd(c, am_izy_r(c, &extra));    SET_NZ(c->a); break;

    /* ---- Compares ---- */
    case 0xC9: op_cmp(c, c->a, rd_pc(c)); break;
    case 0xC5: op_cmp(c, c->a, rd(c, am_zp(c))); break;
    case 0xD5: op_cmp(c, c->a, rd(c, am_zpx(c))); break;
    case 0xCD: op_cmp(c, c->a, rd(c, am_abs(c))); break;
    case 0xDD: op_cmp(c, c->a, rd(c, am_abx_r(c, &extra))); break;
    case 0xD9: op_cmp(c, c->a, rd(c, am_aby_r(c, &extra))); break;
    case 0xC1: op_cmp(c, c->a, rd(c, am_izx(c))); break;
    case 0xD1: op_cmp(c, c->a, rd(c, am_izy_r(c, &extra))); break;
    case 0xE0: op_cmp(c, c->x, rd_pc(c)); break;
    case 0xE4: op_cmp(c, c->x, rd(c, am_zp(c))); break;
    case 0xEC: op_cmp(c, c->x, rd(c, am_abs(c))); break;
    case 0xC0: op_cmp(c, c->y, rd_pc(c)); break;
    case 0xC4: op_cmp(c, c->y, rd(c, am_zp(c))); break;
    case 0xCC: op_cmp(c, c->y, rd(c, am_abs(c))); break;

    case 0x24: op_bit(c, rd(c, am_zp(c))); break;
    case 0x2C: op_bit(c, rd(c, am_abs(c))); break;

    /* ---- Increments / decrements ---- */
    case 0xE8: c->x++; SET_NZ(c->x); break;   /* INX */
    case 0xC8: c->y++; SET_NZ(c->y); break;   /* INY */
    case 0xCA: c->x--; SET_NZ(c->x); break;   /* DEX */
    case 0x88: c->y--; SET_NZ(c->y); break;   /* DEY */

    case 0xE6: RMW(am_zp(c),  op_inc); break;
    case 0xF6: RMW(am_zpx(c), op_inc); break;
    case 0xEE: RMW(am_abs(c), op_inc); break;
    case 0xFE: RMW(am_abx(c), op_inc); break;
    case 0xC6: RMW(am_zp(c),  op_dec); break;
    case 0xD6: RMW(am_zpx(c), op_dec); break;
    case 0xCE: RMW(am_abs(c), op_dec); break;
    case 0xDE: RMW(am_abx(c), op_dec); break;

    /* ---- Shifts / rotates ---- */
    case 0x0A: c->a = op_asl(c, c->a); break;
    case 0x06: RMW(am_zp(c),  op_asl); break;
    case 0x16: RMW(am_zpx(c), op_asl); break;
    case 0x0E: RMW(am_abs(c), op_asl); break;
    case 0x1E: RMW(am_abx(c), op_asl); break;

    case 0x4A: c->a = op_lsr(c, c->a); break;
    case 0x46: RMW(am_zp(c),  op_lsr); break;
    case 0x56: RMW(am_zpx(c), op_lsr); break;
    case 0x4E: RMW(am_abs(c), op_lsr); break;
    case 0x5E: RMW(am_abx(c), op_lsr); break;

    case 0x2A: c->a = op_rol(c, c->a); break;
    case 0x26: RMW(am_zp(c),  op_rol); break;
    case 0x36: RMW(am_zpx(c), op_rol); break;
    case 0x2E: RMW(am_abs(c), op_rol); break;
    case 0x3E: RMW(am_abx(c), op_rol); break;

    case 0x6A: c->a = op_ror(c, c->a); break;
    case 0x66: RMW(am_zp(c),  op_ror); break;
    case 0x76: RMW(am_zpx(c), op_ror); break;
    case 0x6E: RMW(am_abs(c), op_ror); break;
    case 0x7E: RMW(am_abx(c), op_ror); break;

    /* ---- Jumps / calls ---- */
    case 0x4C: c->pc = am_abs(c); break;                                  /* JMP abs */
    case 0x6C: {                                                          /* JMP (ind), with page-wrap bug */
        uint16_t ptr = am_abs(c);
        uint16_t lo = rd(c, ptr);
        uint16_t hi = rd(c, (uint16_t)((ptr & 0xFF00) | ((ptr + 1) & 0x00FF)));
        c->pc = (uint16_t)(lo | (hi << 8));
        break;
    }
    case 0x20: {                                                          /* JSR */
        uint16_t lo = rd_pc(c);
        push(c, c->pc >> 8);          /* pushes address of the last operand byte */
        push(c, c->pc & 0xFF);
        c->pc = (uint16_t)(lo | (rd(c, c->pc) << 8));
        break;
    }
    case 0x60: {                                                          /* RTS */
        uint16_t lo = pop(c);
        uint16_t hi = pop(c);
        c->pc = (uint16_t)((lo | (hi << 8)) + 1);
        break;
    }
    case 0x40: {                                                          /* RTI */
        uint16_t lo, hi;
        cpu_set_p(c, pop(c));
        lo = pop(c);
        hi = pop(c);
        c->pc = (uint16_t)(lo | (hi << 8));
        break;
    }
    case 0x00:                                                            /* BRK */
        c->pc++;                      /* BRK skips a padding byte */
        interrupt(c, 0xFFFE, P_B);
        break;

    /* ---- Branches ---- */
    case 0x10: BRANCH(!(c->n_val & 0x80)); break;   /* BPL */
    case 0x30: BRANCH(c->n_val & 0x80);    break;   /* BMI */
    case 0x50: BRANCH(!c->v);              break;   /* BVC */
    case 0x70: BRANCH(c->v);               break;   /* BVS */
    case 0x90: BRANCH(!c->c);              break;   /* BCC */
    case 0xB0: BRANCH(c->c);               break;   /* BCS */
    case 0xD0: BRANCH(c->z_val != 0);      break;   /* BNE */
    case 0xF0: BRANCH(c->z_val == 0);      break;   /* BEQ */

    /* ---- Flag instructions ---- */
    case 0x18: c->c = 0; break;   /* CLC */
    case 0x38: c->c = 1; break;   /* SEC */
    case 0x58: c->i = 0; break;   /* CLI */
    case 0x78: c->i = 1; break;   /* SEI */
    case 0xB8: c->v = 0; break;   /* CLV */
    case 0xD8: c->d = 0; break;   /* CLD */
    case 0xF8: c->d = 1; break;   /* SED */

    /* ---- NOPs (official and unofficial) ---- */
    case 0xEA:
    case 0x1A: case 0x3A: case 0x5A: case 0x7A: case 0xDA: case 0xFA:
        break;
    case 0x80: case 0x82: case 0x89: case 0xC2: case 0xE2:    /* NOP #imm */
        c->pc++;
        break;
    case 0x04: case 0x44: case 0x64:                          /* NOP zp */
        (void)rd(c, am_zp(c));
        break;
    case 0x14: case 0x34: case 0x54: case 0x74: case 0xD4: case 0xF4: /* NOP zp,X */
        (void)rd(c, am_zpx(c));
        break;
    case 0x0C:                                                /* NOP abs */
        (void)rd(c, am_abs(c));
        break;
    case 0x1C: case 0x3C: case 0x5C: case 0x7C: case 0xDC: case 0xFC: /* NOP abs,X */
        (void)rd(c, am_abx_r(c, &extra));
        break;

    /* ---- Unofficial: LAX / SAX ---- */
    case 0xA7: c->a = c->x = rd(c, am_zp(c));            SET_NZ(c->a); break;
    case 0xB7: c->a = c->x = rd(c, am_zpy(c));           SET_NZ(c->a); break;
    case 0xAF: c->a = c->x = rd(c, am_abs(c));           SET_NZ(c->a); break;
    case 0xBF: c->a = c->x = rd(c, am_aby_r(c, &extra)); SET_NZ(c->a); break;
    case 0xA3: c->a = c->x = rd(c, am_izx(c));           SET_NZ(c->a); break;
    case 0xB3: c->a = c->x = rd(c, am_izy_r(c, &extra)); SET_NZ(c->a); break;

    case 0x87: wr(c, am_zp(c),  c->a & c->x); break;
    case 0x97: wr(c, am_zpy(c), c->a & c->x); break;
    case 0x8F: wr(c, am_abs(c), c->a & c->x); break;
    case 0x83: wr(c, am_izx(c), c->a & c->x); break;

    /* ---- Unofficial RMW combos: SLO RLA SRE RRA DCP ISB ---- */
#define RMW_GROUP(base, fn)                                   \
    case base + 0x07: RMW(am_zp(c),  fn); break;             \
    case base + 0x17: RMW(am_zpx(c), fn); break;             \
    case base + 0x0F: RMW(am_abs(c), fn); break;             \
    case base + 0x1F: RMW(am_abx(c), fn); break;             \
    case base + 0x1B: RMW(am_aby(c), fn); break;             \
    case base + 0x03: RMW(am_izx(c), fn); break;             \
    case base + 0x13: RMW(am_izy(c), fn); break;
    RMW_GROUP(0x00, op_slo)
    RMW_GROUP(0x20, op_rla)
    RMW_GROUP(0x40, op_sre)
    RMW_GROUP(0x60, op_rra)
    RMW_GROUP(0xC0, op_dcp)
    RMW_GROUP(0xE0, op_isb)
#undef RMW_GROUP

    /* ---- Unofficial immediate ops ---- */
    case 0x0B: case 0x2B:                                      /* ANC */
        c->a &= rd_pc(c); SET_NZ(c->a); c->c = c->a >> 7;
        break;
    case 0x4B:                                                 /* ALR */
        c->a &= rd_pc(c); c->a = op_lsr(c, c->a);
        break;
    case 0x6B:                                                 /* ARR */
        c->a &= rd_pc(c);
        c->a = (uint8_t)((c->a >> 1) | (c->c << 7));
        SET_NZ(c->a);
        c->c = (c->a >> 6) & 1;
        c->v = ((c->a >> 6) ^ (c->a >> 5)) & 1;
        break;
    case 0xCB: {                                               /* AXS / SBX */
        uint8_t ax = c->a & c->x;
        m = rd_pc(c);
        c->c = ax >= m;
        c->x = (uint8_t)(ax - m);
        SET_NZ(c->x);
        break;
    }
    case 0xAB:                                                 /* LXA (unstable; common "magic" = 0xFF) */
        c->a = c->x = rd_pc(c);
        SET_NZ(c->a);
        break;
    case 0x8B:                                                 /* XAA (unstable) */
        c->a = (uint8_t)(c->x & rd_pc(c));
        SET_NZ(c->a);
        break;
    case 0xBB:                                                 /* LAS */
        m = (uint8_t)(rd(c, am_aby_r(c, &extra)) & c->s);
        c->a = c->x = c->s = m;
        SET_NZ(m);
        break;

    /* ---- Unofficial unstable stores (approximate, rarely used) ---- */
    case 0x9C: { uint16_t b = am_abs(c); ea = (uint16_t)(b + c->x);   /* SHY */
        wr(c, ea, (uint8_t)(c->y & ((b >> 8) + 1))); break; }
    case 0x9E: { uint16_t b = am_abs(c); ea = (uint16_t)(b + c->y);   /* SHX */
        wr(c, ea, (uint8_t)(c->x & ((b >> 8) + 1))); break; }
    case 0x9F: { uint16_t b = am_abs(c); ea = (uint16_t)(b + c->y);   /* SHA abs,Y */
        wr(c, ea, (uint8_t)(c->a & c->x & ((b >> 8) + 1))); break; }
    case 0x93: { uint16_t b = am_izy_base(c); ea = (uint16_t)(b + c->y); /* SHA (zp),Y */
        wr(c, ea, (uint8_t)(c->a & c->x & ((b >> 8) + 1))); break; }
    case 0x9B: { uint16_t b = am_abs(c); ea = (uint16_t)(b + c->y);   /* TAS */
        c->s = c->a & c->x;
        wr(c, ea, (uint8_t)(c->s & ((b >> 8) + 1))); break; }

    /* ---- KIL / JAM ---- */
    case 0x02: case 0x12: case 0x22: case 0x32: case 0x42: case 0x52:
    case 0x62: case 0x72: case 0x92: case 0xB2: case 0xD2: case 0xF2:
        c->jammed = 1;
        c->pc--;
        break;
    }

    {
        int n = cycle_table[op] + extra;
        c->cycles += (uint32_t)n;
        return n;
    }
}

#undef rd
#undef wr
#undef push
#undef pop
#pragma GCC pop_options

uint32_t cpu_run(cpu6502_t *c, uint32_t n)
{
    uint32_t start = c->cycles;
    while ((uint32_t)(c->cycles - start) < n) {
        cpu_step(c);
        if (c->sh2_loop == 2)
            break;                           /* the caller asked to stop now */
    }
    return c->cycles - start;
}

#ifdef __sh__
extern uint32_t cpu_sh2_core(cpu6502_t *c, int32_t n);

/* Called by the assembly core. Code regions: runs of pages whose host
 * memory is contiguous (a ROM bank, RAM and its mirrors stop at 2 KB). */
void cpu_sh2_regions(cpu6502_t *c)
{
    int p = 0;
    while (p < 256) {
        int q = p;
        if (c->rmap[p]) {
            while (q < 255 && c->rmap[q + 1] == c->rmap[q] + 256)
                q++;
        }
        {
            int k;
            for (k = p; k <= q; k++)
                c->region_tab[k] = (uint16_t)(p | (q << 8));
        }
        p = q + 1;
    }
    c->sh2_rdirty = 0;
}

/* Called by the assembly core: one instruction with the C core (code at
 * the edge of a region, or in an I/O page). `elapsed` is the run's cycles
 * so far, so callbacks see the right time. Returns the cycles it took. */
uint32_t cpu_sh2_step(cpu6502_t *c, uint32_t elapsed)
{
    const uint32_t c0 = c->cycles;
    uint32_t used;
    c->cycles = c0 + elapsed;
    cpu_step(c);
    used = c->cycles - (c0 + elapsed);
    c->cycles = c0;
    return used;
}

/*
 * The assembly core never checks for interrupts itself. It ends its run
 * early whenever one may have become deliverable (CLI/PLP/RTI, an I/O write,
 * a JAM), and this loop services it with the C core's cpu_step() - exactly
 * the point where cpu_run() would have.
 */
uint32_t cpu_run_sh2(cpu6502_t *c, uint32_t n)
{
    uint32_t used = 0;
    while (used < n) {
        if (c->jammed) {
            c->cycles += n - used;
            used = n;
            break;
        }
        if (c->nmi_pending || (c->irq_line && !c->i)) {
            c->sh2_pad++;                    /* interrupts taken (see nes.c) */
            used += (uint32_t)cpu_step(c);
            if (c->sh2_loop == 2)
                break;                       /* the caller asked to stop now */
            continue;
        }
        {
            uint32_t u;
            c->sh2_loop = 0;
            u = cpu_sh2_core(c, (int32_t)(n - used));
            c->cycles += u;
            used += u;
            if (c->sh2_loop)
                break;                       /* stopped at a tight loop */
        }
    }
    return used;
}
#endif
