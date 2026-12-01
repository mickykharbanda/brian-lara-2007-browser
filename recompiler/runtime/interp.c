/* A small x86 interpreter for code that only exists at run time.
 *
 * Some games load x86 code from their data files at run time: the case study's sound engine ships
 * "modules" as code inside its sound banks, relocates them into heap memory and calls them through
 * function pointers. Such code is typically short glue (mov/push/call/add/imul/ret) that calls back
 * into the executable, so an interpreter is plenty fast. It works on the same CPU struct as the recompiled code, and calls
 * out of the dynamic region go through the normal native dispatch.
 *
 * Regions are registered when the game marks memory executable (VirtualProtect); an indirect
 * call to an unknown address outside every region still traps. */
#include "runtime.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define MAX_REGIONS 1024
static struct { uint32_t lo, hi; } g_regions[MAX_REGIONS];
static volatile int g_nregions;

void dyncode_register(uint32_t addr, uint32_t len) {
    for (int i = 0; i < g_nregions; i++)
        if (g_regions[i].lo == addr) { g_regions[i].hi = addr + len; return; }
    if (g_nregions >= MAX_REGIONS) return;
    g_regions[g_nregions].lo = addr;
    g_regions[g_nregions].hi = addr + len;
    __atomic_add_fetch(&g_nregions, 1, __ATOMIC_RELEASE);
}

int dyncode_contains(uint32_t addr) {
#ifdef RC_BRIAN_LARA
    extern int brian_state_loaded; extern int brian_dyn_contains(uint32_t);
    if (brian_state_loaded) {
        if (brian_dyn_contains(addr)) return 1;
        if (addr < g_image_hi) return 0;
    } else
    if (addr >= 0x01e80000u && addr < 0x01ea0000u && addr < g_image_hi) return 1;
    if (addr == 0x020109d8u) return addr + 7 <= g_image_hi;
    if (addr >= 0x02011000u && addr < 0x02012000u && addr < g_image_hi) return 1;
    if (addr >= 0x00cc7000u && addr < 0x01615000u && addr < g_image_hi) return 1;
#endif
    if (addr < g_image_hi) return 0;  /* never the image itself (or below it) */
    int n = __atomic_load_n(&g_nregions, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++)
        if (addr >= g_regions[i].lo && addr < g_regions[i].hi) return 1;
    return 0;
}

#ifdef RC_BRIAN_LARA
/* The last addresses interpreted on this thread. A trap inside the protection code is almost always a
   decode that drifted some instructions earlier, so the trap prints the trail that led into it. */
#define RING 192
static __thread uint32_t g_ring[RING]; static __thread uint32_t g_ringn;
static void ring_dump(void) {
    uint32_t n = g_ringn < RING ? g_ringn : RING;
    fprintf(stderr, "[interp] last %u addresses:", n);
    for (uint32_t i = n; i; i--) fprintf(stderr, " %08x", g_ring[(g_ringn - i) % RING]);
    fprintf(stderr, "\n");
}
#endif

static void bad(CPU *c, uint32_t eip, const char *why) {
    char msg[160];
    snprintf(msg, sizeof msg, "interpreter: %s (bytes %02x %02x %02x %02x %02x %02x)", why, R8(eip), R8(eip + 1),
             R8(eip + 2), R8(eip + 3), R8(eip + 4), R8(eip + 5));
#ifdef RC_BRIAN_LARA
    fprintf(stderr, "[interp] trap at %08x: %s\n", eip, msg);
    fprintf(stderr, "[interp] eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x\n",
            c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi);
    fprintf(stderr, "[interp] stack:");
    for (int i = 0; i < 12; i++) fprintf(stderr, " %08x", R32(c->esp + 4 * i));
    fprintf(stderr, "\n");
    ring_dump();
#endif
    guest_trap(c, eip, msg);
}

static int cond(CPU *c, int cc) {
    int r;
    switch (cc >> 1) {
    case 0: r = c->of; break;
    case 1: r = c->cf; break;
    case 2: r = c->zf; break;
    case 3: r = c->cf || c->zf; break;
    case 4: r = c->sf; break;
    case 5: r = PF(c); break;
    case 6: r = c->sf != c->of; break;
    default: r = c->zf || c->sf != c->of; break;
    }
    return (cc & 1) ? !r : r;
}

static __thread uint32_t g_seg;   /* base of the segment override on the current instruction (fs), else 0 */

/* Decoded ModRM operand: either a register number or a memory address. */
typedef struct { int is_reg, reg, rm; uint32_t addr; } ModRM;

static uint32_t *REG(CPU *c, int r) { return &c->eax + r; }

static uint32_t decode_modrm(CPU *c, uint32_t p, ModRM *m) {
    uint8_t b = R8(p++);
    int mod = b >> 6;
    m->reg = (b >> 3) & 7;
    m->rm = b & 7;
    m->is_reg = mod == 3;
    if (m->is_reg) return p;
    uint32_t a = 0;
    if (m->rm == 4) {
        uint8_t sib = R8(p++);
        int scale = sib >> 6, idx = (sib >> 3) & 7, base = sib & 7;
        if (base == 5 && mod == 0) { a = R32(p); p += 4; }
        else a = *REG(c, base);
        if (idx != 4) a += *REG(c, idx) << scale;
    } else if (m->rm == 5 && mod == 0) {
        a = R32(p); p += 4;
    } else {
        a = *REG(c, m->rm);
    }
    if (mod == 1) { a += (uint32_t)(int32_t)(int8_t)R8(p); p += 1; }
    else if (mod == 2) { a += R32(p); p += 4; }
    m->addr = a + g_seg;
    return p;
}

static uint32_t rd32(CPU *c, const ModRM *m) { return m->is_reg ? *REG(c, m->rm) : R32(m->addr); }
static void wr32(CPU *c, const ModRM *m, uint32_t v) { if (m->is_reg) *REG(c, m->rm) = v; else W32(m->addr, v); }
static uint8_t rd8(CPU *c, const ModRM *m) {
    if (!m->is_reg) return R8(m->addr);
    uint32_t r = *REG(c, m->rm & 3);
    return (uint8_t)(m->rm & 4 ? r >> 8 : r);
}
static uint8_t reg8(CPU *c, int r) { uint32_t v = *REG(c, r & 3); return (uint8_t)(r & 4 ? v >> 8 : v); }
static void setreg8(CPU *c, int r, uint8_t v) {
    uint32_t *p = REG(c, r & 3);
    *p = r & 4 ? (*p & 0xffff00ffu) | (uint32_t)v << 8 : (*p & 0xffffff00u) | v;
}
static void wr8(CPU *c, const ModRM *m, uint8_t v) { if (m->is_reg) setreg8(c, m->rm, v); else W8(m->addr, v); }

static uint32_t alu32(CPU *c, int op, uint32_t a, uint32_t b) {
    switch (op) {
    case 0: return add32(c, a, b);
    case 1: return logic32(c, a | b);
    case 2: return adc32(c, a, b);
    case 3: return sbb32(c, a, b);
    case 4: return logic32(c, a & b);
    case 5: return sub32(c, a, b);
    case 6: return logic32(c, a ^ b);
    default: sub32(c, a, b); return a;  /* cmp */
    }
}
static uint8_t alu8(CPU *c, int op, uint8_t a, uint8_t b) {
    switch (op) {
    case 0: return add8(c, a, b);
    case 1: return logic8(c, a | b);
    case 2: return adc8(c, a, b);
    case 3: return sbb8(c, a, b);
    case 4: return logic8(c, a & b);
    case 5: return sub8(c, a, b);
    case 6: return logic8(c, a ^ b);
    default: sub8(c, a, b); return a;
    }
}
static uint32_t imul_flags(CPU *c, int32_t a, int32_t b) {
    int64_t r = (int64_t)a * b;
    c->cf = c->of = r != (int32_t)r;
    return (uint32_t)r;
}
static uint32_t shift32(CPU *c, int op, uint32_t a, unsigned n, uint32_t eip) {
    n &= 31;
    if (!n) return a;
    switch (op) {
    case 0: return rol32(c, a, n);
    case 1: return ror32(c, a, n);
    case 4: case 6: return shl32(c, a, n);
    case 5: return shr32(c, a, n);
    case 7: return sar32(c, a, n);
    default: bad(c, eip, "unsupported shift"); return a;
    }
}

/* x87 for dynamic code, on the same stack model as recompiled code (host doubles). Returns the address after
 * the instruction, or 0 for a form that is not handled. */
static double x87_arith(CPU *c, int op, double a, double b) {
    switch (op) {
    case 0: return FPRES(c, a + b);
    case 1: return FPRES(c, a * b);
    case 4: return FPRES(c, a - b);
    case 5: return FPRES(c, b - a);
    case 6: return FPRES(c, FDIV(c, a, b));
    default: return FPRES(c, FDIV(c, b, a));
    }
}
static uint32_t x87(CPU *c, uint8_t op, uint32_t eip) {
    uint8_t b = R8(eip);
    ModRM m;
    if (b < 0xc0) {
        eip = decode_modrm(c, eip, &m);
        uint32_t a = m.addr; int r = m.reg;
        switch (op) {
        case 0xd8: case 0xda: case 0xdc: case 0xde: {
            double v = op == 0xd8 ? (double)RF32(a) : op == 0xdc ? RF64(a) : op == 0xda ? (double)(int32_t)R32(a) : (double)(int16_t)R16(a);
            if (r == 2) FCOM(c, ST(0), v);
            else if (r == 3) { FCOM(c, ST(0), v); FPOP(c); }
            else ST(0) = x87_arith(c, r, ST(0), v);
            return eip;
        }
        case 0xd9:
            if (r == 0) FPUSH(c, (double)RF32(a));
            else if (r == 2) WF32(a, (float)ST(0));
            else if (r == 3) { WF32(a, (float)ST(0)); FPOP(c); }
            else if (r == 5) { c->fpu_cw = R16(a); fpu_sync_rounding(c); }
            else if (r == 7) W16(a, c->fpu_cw);
            else return 0;
            return eip;
        case 0xdb:
            if (r == 0) FPUSH(c, (double)(int32_t)R32(a));
            else if (r == 2) W32(a, (uint32_t)fpu_to_int32(c, ST(0)));
            else if (r == 3) { W32(a, (uint32_t)fpu_to_int32(c, ST(0))); FPOP(c); }
            else if (r == 5) FPUSH(c, RF80(a));
            else if (r == 7) { WF80(a, ST(0)); FPOP(c); }
            else return 0;
            return eip;
        case 0xdd:
            if (r == 0) FPUSH(c, RF64(a));
            else if (r == 2) WF64(a, ST(0));
            else if (r == 3) { WF64(a, ST(0)); FPOP(c); }
            else if (r == 7) W16(a, FNSTSW(c));
            else return 0;
            return eip;
        case 0xdf:
            if (r == 0) FPUSH(c, (double)(int16_t)R16(a));
            else if (r == 2) W16(a, (uint16_t)fpu_to_int32(c, ST(0)));
            else if (r == 3) { W16(a, (uint16_t)fpu_to_int32(c, ST(0))); FPOP(c); }
            else if (r == 5) { int64_t v; memcpy(&v, HP(a), 8); FPUSH(c, (double)v); }
            else if (r == 7) { int64_t v = fpu_to_int64(c, ST(0)); W32(a, (uint32_t)v); W32(a + 4, (uint32_t)((uint64_t)v >> 32)); FPOP(c); }
            else return 0;
            return eip;
        }
        return 0;
    }
    eip++;
    int i = b & 7, r = (b >> 3) & 7;
    switch (op) {
    case 0xd8:
        if (r == 2) FCOM(c, ST(0), ST(i));
        else if (r == 3) { FCOM(c, ST(0), ST(i)); FPOP(c); }
        else ST(0) = x87_arith(c, r, ST(0), ST(i));
        return eip;
    case 0xd9:
        if (r == 0) { double v = ST(i); FPUSH(c, v); return eip; }
        if (r == 1) { double v = ST(0); ST(0) = ST(i); ST(i) = v; return eip; }
        switch (b) {
        case 0xd0: break;
        case 0xe0: ST(0) = -ST(0); break;
        case 0xe1: ST(0) = fabs(ST(0)); break;
        case 0xe4: FCOM(c, ST(0), 0.0); break;
        case 0xe8: FPUSH(c, 1.0); break;
        case 0xe9: FPUSH(c, 3.321928094887362347870319429489390175864831393); break;
        case 0xea: FPUSH(c, 1.442695040888963407359924681001892137426645954); break;
        case 0xeb: FPUSH(c, 3.141592653589793238462643383279502884197169399); break;
        case 0xec: FPUSH(c, 0.301029995663981195213738894724493026768189881); break;
        case 0xed: FPUSH(c, 0.693147180559945309417232121458176568075500134); break;
        case 0xee: FPUSH(c, 0.0); break;
        case 0xf1: { double x = FPOP(c); ST(0) = ST(0) * log2(x); break; }
        case 0xf2: ST(0) = FTRIG(c, ST(0), tan); FPUSH(c, 1.0); break;
        case 0xf3: { double x = FPOP(c); ST(0) = atan2(ST(0), x); break; }
        case 0xfa: ST(0) = FPRES(c, sqrt(ST(0))); break;
        case 0xfb: { double v = ST(0); ST(0) = sin(v); FPUSH(c, cos(v)); break; }
        case 0xfc: ST(0) = fpu_round(c, ST(0)); break;
        case 0xfd: ST(0) = ldexp(ST(0), (int)trunc(ST(1))); break;
        case 0xfe: ST(0) = FTRIG(c, ST(0), sin); break;
        case 0xff: ST(0) = FTRIG(c, ST(0), cos); break;
        case 0xf8: case 0xf5: ST(0) = fmod(ST(0), ST(1)); c->fpu_sw &= ~0x0400; break;
        default: return 0;
        }
        return eip;
    case 0xda:
        if (b == 0xe9) { FCOM(c, ST(0), ST(1)); FPOP(c); FPOP(c); return eip; }
        return 0;
    case 0xdb:
        if (b == 0xe2) { c->fpu_sw &= 0x7f00; return eip; }
        if (b == 0xe3) { c->fpu_cw = 0x037f; c->fpu_sw = 0; c->top = 0; fpu_sync_rounding(c); return eip; }
        if (r == 5 || r == 6) { FCOMI(c, ST(0), ST(i)); return eip; }
        return 0;
    case 0xdc:
        if (r == 0) ST(i) = FPRES(c, ST(i) + ST(0)); else if (r == 1) ST(i) = FPRES(c, ST(i) * ST(0));
        else if (r == 4) ST(i) = FPRES(c, ST(0) - ST(i)); else if (r == 5) ST(i) = FPRES(c, ST(i) - ST(0));
        else if (r == 6) ST(i) = FPRES(c, FDIV(c, ST(0), ST(i))); else if (r == 7) ST(i) = FPRES(c, FDIV(c, ST(i), ST(0)));
        else return 0;
        return eip;
    case 0xdd:
        if (r == 0) return eip;
        if (r == 2) { ST(i) = ST(0); return eip; }
        if (r == 3) { ST(i) = ST(0); FPOP(c); return eip; }
        if (r == 4) { FCOM(c, ST(0), ST(i)); return eip; }
        if (r == 5) { FCOM(c, ST(0), ST(i)); FPOP(c); return eip; }
        return 0;
    case 0xde:
        if (b == 0xd9) { FCOM(c, ST(0), ST(1)); FPOP(c); FPOP(c); return eip; }
        if (r == 0) ST(i) = FPRES(c, ST(i) + ST(0)); else if (r == 1) ST(i) = FPRES(c, ST(i) * ST(0));
        else if (r == 4) ST(i) = FPRES(c, ST(0) - ST(i)); else if (r == 5) ST(i) = FPRES(c, ST(i) - ST(0));
        else if (r == 6) ST(i) = FPRES(c, FDIV(c, ST(0), ST(i))); else if (r == 7) ST(i) = FPRES(c, FDIV(c, ST(i), ST(0)));
        else return 0;
        FPOP(c);
        return eip;
    case 0xdf:
        if (b == 0xe0) { c->eax = (c->eax & 0xffff0000u) | FNSTSW(c); return eip; }
        if (r == 5 || r == 6) { FCOMI(c, ST(0), ST(i)); FPOP(c); return eip; }
        return 0;
    }
    return 0;
}

#ifdef RC_BRIAN_LARA
/* Leaves dynamic code for `target` by a jump (or a return used as one). The native function pops the return
 * address that is on top of the stack; if that address is dynamic code inside this frame, interpretation
 * resumes there. Returns the address to resume at, or 0 when interp_call itself should return. */
static uint32_t leave_by_jump(CPU *c, uint32_t target, uint32_t from, uint32_t esp0) {
    uint32_t resume = R32(c->esp);
    jump_indirect(c, target, from);
    (void)esp0;
    if (dyncode_contains(resume)) return resume;
    return 0;
}
#endif


extern uint32_t g_text_lo, g_text_hi;
#define INTEXT(a) ((a) >= g_text_lo && (a) < g_text_hi)
#define DYN(a) (dyncode_contains(a) || (text && INTEXT(a)))

/* Whether `a` is the address after a call instruction in the executable's code, i.e. a return address. */
static int follows_call(uint32_t a) {
    if (!INTEXT(a) || a < g_text_lo + 7) return 0;
    if (R8(a - 5) == 0xe8) return 1;
    for (int n = 2; n <= 7; n++)
        if (R8(a - n) == 0xff && ((R8(a - n + 1) >> 3) & 7) == 2) return 1;
    return 0;
}

static void interp_run(CPU *c, uint32_t eip, const int text) {
    int depth = 0;   /* text mode: calls being interpreted inline */
    (void)depth;
    const uint32_t esp0 = c->esp;
    const uint32_t ret0 = R32(esp0);
    (void)ret0;
    for (;;) {
        PREEMPT_POLL(c);
#ifdef RC_BRIAN_LARA
        g_ring[g_ringn++ % RING] = eip;
#endif
        uint32_t start = eip;
        uint8_t op;
        g_seg = 0;
        for (;;) {   /* segment overrides: only fs has a base */
            op = R8(eip++);
            if (op == 0x26 || op == 0x2e || op == 0x36 || op == 0x3e) continue;
            if (op == 0x64) { g_seg = c->fs_base; continue; }
            break;
        }
        ModRM m;
        if (op == 0xf0) {
            uint8_t locked = R8(eip + 1);
            if (R8(eip) != 0x0f || (locked != 0xb1 && locked != 0xc1)) {
                bad(c, start, "unsupported lock prefix");
                return;
            }
            eip = decode_modrm(c, eip + 2, &m);
            if (m.is_reg) {
                bad(c, start, "invalid locked compare-exchange");
                return;
            }
            guest_lock();
            uint32_t old = rd32(c, &m);
            if (locked == 0xb1) {
                sub32(c, c->eax, old);
                if (c->zf) wr32(c, &m, *REG(c, m.reg)); else c->eax = old;
            } else {
                wr32(c, &m, add32(c, old, *REG(c, m.reg)));
                *REG(c, m.reg) = old;
            }
            guest_unlock();
            continue;
        }
        if (op < 0x40 && (op & 7) < 6) {  /* add/or/adc/sbb/and/sub/xor/cmp */
            int alu = op >> 3;
            switch (op & 7) {
            case 0: eip = decode_modrm(c, eip, &m); { uint8_t r = alu8(c, alu, rd8(c, &m), reg8(c, m.reg)); if (alu != 7) wr8(c, &m, r); } break;
            case 1: eip = decode_modrm(c, eip, &m); { uint32_t r = alu32(c, alu, rd32(c, &m), *REG(c, m.reg)); if (alu != 7) wr32(c, &m, r); } break;
            case 2: eip = decode_modrm(c, eip, &m); setreg8(c, m.reg, alu8(c, alu, reg8(c, m.reg), rd8(c, &m))); break;
            case 3: eip = decode_modrm(c, eip, &m); *REG(c, m.reg) = alu32(c, alu, *REG(c, m.reg), rd32(c, &m)); break;
            case 4: setreg8(c, 0, alu8(c, alu, (uint8_t)c->eax, R8(eip))); eip += 1; break;
            case 5: c->eax = alu32(c, alu, c->eax, R32(eip)); eip += 4; break;
            }
            continue;
        }
        if (op >= 0x40 && op < 0x48) { *REG(c, op & 7) = inc32(c, *REG(c, op & 7)); continue; }
        if (op >= 0x48 && op < 0x50) { *REG(c, op & 7) = dec32(c, *REG(c, op & 7)); continue; }
        if (op >= 0x50 && op < 0x58) { PUSH32(c, *REG(c, op & 7)); continue; }
        if (op >= 0x58 && op < 0x60) { uint32_t v = POP32(c); *REG(c, op & 7) = v; continue; }
        if (op >= 0x70 && op < 0x80) {
            int8_t d = (int8_t)R8(eip++);
            if (cond(c, op & 15)) eip += (uint32_t)(int32_t)d;
            continue;
        }
        if (op >= 0xb0 && op < 0xb8) { setreg8(c, op & 7, R8(eip)); eip += 1; continue; }
        if (op >= 0xb8 && op < 0xc0) { *REG(c, op & 7) = R32(eip); eip += 4; continue; }
        switch (op) {
        case 0x0f: {
            uint8_t op2 = R8(eip++);
            if (op2 >= 0x80 && op2 < 0x90) {
                uint32_t d = R32(eip); eip += 4;
                if (cond(c, op2 & 15)) eip += d;
            } else if (op2 == 0xa2) {
                cpuid(c);
            } else if (op2 == 0x31) {
                rdtsc(c);
            } else if (op2 == 0xbc || op2 == 0xbd) {
                eip = decode_modrm(c, eip, &m);
                uint32_t value = rd32(c, &m);
                c->zf = value == 0;
                if (value) *REG(c, m.reg) = op2 == 0xbc ? __builtin_ctz(value) : 31 - __builtin_clz(value);
            } else if (op2 == 0xaf) {
                eip = decode_modrm(c, eip, &m);
                *REG(c, m.reg) = imul_flags(c, (int32_t)*REG(c, m.reg), (int32_t)rd32(c, &m));
            } else if (op2 == 0xb6 || op2 == 0xbe) {
                eip = decode_modrm(c, eip, &m);
                uint8_t v = rd8(c, &m);
                *REG(c, m.reg) = op2 == 0xb6 ? v : (uint32_t)(int32_t)(int8_t)v;
            } else if (op2 == 0xb7 || op2 == 0xbf) {
                eip = decode_modrm(c, eip, &m);
                uint16_t v = m.is_reg ? (uint16_t)*REG(c, m.rm) : R16(m.addr);
                *REG(c, m.reg) = op2 == 0xb7 ? v : (uint32_t)(int32_t)(int16_t)v;
            } else if (op2 >= 0x90 && op2 < 0xa0) {
                eip = decode_modrm(c, eip, &m);
                wr8(c, &m, (uint8_t)cond(c, op2 & 15));
            } else if (op2 >= 0x40 && op2 < 0x50) {
                eip = decode_modrm(c, eip, &m);
                uint32_t v = rd32(c, &m);
                if (cond(c, op2 & 15)) *REG(c, m.reg) = v;
            } else if (op2 >= 0xc8 && op2 < 0xd0) {
                *REG(c, op2 & 7) = __builtin_bswap32(*REG(c, op2 & 7));
            } else if (op2 == 0xa3 || op2 == 0xab || op2 == 0xb3 || op2 == 0xbb || op2 == 0xba) {
                eip = decode_modrm(c, eip, &m);
                unsigned kind; uint32_t bit;
                if (op2 == 0xba) { kind = m.reg & 3; bit = R8(eip++); } else { kind = (op2 >> 3) & 3; bit = *REG(c, m.reg); }
                if (!m.is_reg && op2 != 0xba) m.addr += (uint32_t)(((int32_t)bit >> 5) * 4);
                uint32_t v = rd32(c, &m), mask = 1u << (bit & 31);
                c->cf = (v & mask) != 0;
                if (kind == 1) wr32(c, &m, v | mask); else if (kind == 2) wr32(c, &m, v & ~mask); else if (kind == 3) wr32(c, &m, v ^ mask);
            } else if (op2 == 0xa4 || op2 == 0xa5 || op2 == 0xac || op2 == 0xad) {
                eip = decode_modrm(c, eip, &m);
                unsigned n = (op2 & 1 ? c->ecx : R8(eip)) & 31; if (!(op2 & 1)) eip++;
                uint32_t a = rd32(c, &m), b = *REG(c, m.reg);
                if (n) {
                    uint32_t r = op2 < 0xa8 ? (a << n) | (b >> (32 - n)) : (a >> n) | (b << (32 - n));
                    c->cf = op2 < 0xa8 ? (a >> (32 - n)) & 1 : (a >> (n - 1)) & 1;
                    c->zf = r == 0; c->sf = r >> 31; c->pf_byte = (uint8_t)r; c->of = ((a ^ r) >> 31) & 1;
                    wr32(c, &m, r);
                }
            } else if (op2 == 0xb0 || op2 == 0xb1) {
                eip = decode_modrm(c, eip, &m);
                if (op2 == 0xb1) { uint32_t old = rd32(c, &m); sub32(c, c->eax, old); if (c->zf) wr32(c, &m, *REG(c, m.reg)); else c->eax = old; }
                else { uint8_t old = rd8(c, &m); sub8(c, (uint8_t)c->eax, old); if (c->zf) wr8(c, &m, reg8(c, m.reg)); else setreg8(c, 0, old); }
            } else if (op2 == 0xc0 || op2 == 0xc1) {
                eip = decode_modrm(c, eip, &m);
                if (op2 == 0xc1) { uint32_t old = rd32(c, &m); wr32(c, &m, add32(c, old, *REG(c, m.reg))); *REG(c, m.reg) = old; }
                else { uint8_t old = rd8(c, &m); wr8(c, &m, add8(c, old, reg8(c, m.reg))); setreg8(c, m.reg, old); }
            } else if (op2 == 0x1f) {
                eip = decode_modrm(c, eip, &m);
            } else bad(c, start, "unsupported 0f opcode");
            break;
        }
        case 0x64: {
            uint8_t next = R8(eip++);
            uint32_t address;
            if (next == 0xa1 || next == 0xa3) {
                address = c->fs_base + R32(eip);
                eip += 4;
                if (next == 0xa1) c->eax = R32(address); else W32(address, c->eax);
            } else if (next == 0x8b || next == 0x89) {
                eip = decode_modrm(c, eip, &m);
                if (!m.is_reg) m.addr += c->fs_base;
                if (next == 0x8b) *REG(c, m.reg) = rd32(c, &m);
                else wr32(c, &m, *REG(c, m.reg));
            } else bad(c, start, "unsupported fs override");
            break;
        }

        case 0x60: {   /* pushal */
            uint32_t sp = c->esp;
            PUSH32(c, c->eax); PUSH32(c, c->ecx); PUSH32(c, c->edx); PUSH32(c, c->ebx);
            PUSH32(c, sp); PUSH32(c, c->ebp); PUSH32(c, c->esi); PUSH32(c, c->edi);
            break;
        }
        case 0x61: {   /* popal */
            c->edi = POP32(c); c->esi = POP32(c); c->ebp = POP32(c); (void)POP32(c);
            c->ebx = POP32(c); c->edx = POP32(c); c->ecx = POP32(c); c->eax = POP32(c);
            break;
        }
        case 0x9d: {   /* popfd */
            uint32_t f = POP32(c);
            c->cf = f & 1; c->pf_byte = (f >> 2) & 1 ? 0 : 1; c->zf = (f >> 6) & 1; c->sf = (f >> 7) & 1;
            c->df = (f >> 10) & 1; c->of = (f >> 11) & 1; c->idf = (f >> 21) & 1;
            break;
        }
        case 0x9e: {   /* sahf */
            uint32_t f = c->eax >> 8;
            c->cf = f & 1; c->pf_byte = (f >> 2) & 1 ? 0 : 1; c->zf = (f >> 6) & 1; c->sf = (f >> 7) & 1;
            break;
        }
        case 0x9f: setreg8(c, 4, (uint8_t)(c->cf | 2 | (PF(c) << 2) | (c->zf << 6) | (c->sf << 7))); break;   /* lahf */
        case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: {
            uint32_t t = c->eax; c->eax = *REG(c, op & 7); *REG(c, op & 7) = t; break;
        }
        case 0x98: c->eax = (uint32_t)(int32_t)(int16_t)c->eax; break;
        case 0xa0: setreg8(c, 0, R8(R32(eip) + g_seg)); eip += 4; break;
        case 0xa1: c->eax = R32(R32(eip) + g_seg); eip += 4; break;
        case 0xa2: W8(R32(eip) + g_seg, (uint8_t)c->eax); eip += 4; break;
        case 0xa3: W32(R32(eip) + g_seg, c->eax); eip += 4; break;
        case 0xa4: W8(c->edi, R8(c->esi)); c->esi += c->df ? -1 : 1; c->edi += c->df ? -1 : 1; break;
        case 0xa5: W32(c->edi, R32(c->esi)); c->esi += c->df ? -4 : 4; c->edi += c->df ? -4 : 4; break;
        case 0xaa: W8(c->edi, (uint8_t)c->eax); c->edi += c->df ? -1 : 1; break;
        case 0xab: W32(c->edi, c->eax); c->edi += c->df ? -4 : 4; break;
        case 0xac: setreg8(c, 0, R8(c->esi)); c->esi += c->df ? -1 : 1; break;
        case 0xad: c->eax = R32(c->esi); c->esi += c->df ? -4 : 4; break;
        case 0xa8: logic8(c, (uint8_t)c->eax & R8(eip)); eip += 1; break;
        case 0xa9: logic32(c, c->eax & R32(eip)); eip += 4; break;
        case 0xc9: c->esp = c->ebp; c->ebp = POP32(c); break;   /* leave */
        case 0xf5: c->cf = !c->cf; break;
        case 0xf8: c->cf = 0; break;
        case 0xf9: c->cf = 1; break;
        case 0xfc: c->df = 0; break;
        case 0xfd: c->df = 1; break;
        case 0x86: {
            eip = decode_modrm(c, eip, &m);
            uint8_t old = rd8(c, &m); wr8(c, &m, reg8(c, m.reg)); setreg8(c, m.reg, old);
            break;
        }
        case 0xc0: case 0xd0: case 0xd2: {
            eip = decode_modrm(c, eip, &m);
            unsigned n = op == 0xd0 ? 1 : op == 0xd2 ? (c->ecx & 31) : (R8(eip++) & 31);
            uint8_t v = rd8(c, &m);
            if (n) {
                switch (m.reg) {
                case 0: v = rol8(c, v, n & 7 ? n & 7 : 8); break;
                case 1: v = ror8(c, v, n & 7 ? n & 7 : 8); break;
                case 4: case 6: v = shl8(c, v, n); break;
                case 5: v = shr8(c, v, n); break;
                case 7: v = sar8(c, v, n); break;
                default: bad(c, start, "unsupported 8-bit shift");
                }
                wr8(c, &m, v);
            }
            break;
        }
        case 0xf6: {
            eip = decode_modrm(c, eip, &m);
            uint8_t v = rd8(c, &m);
            if (m.reg == 0 || m.reg == 1) { logic8(c, v & R8(eip)); eip += 1; }
            else if (m.reg == 2) wr8(c, &m, (uint8_t)~v);
            else if (m.reg == 3) wr8(c, &m, sub8(c, 0, v));
            else if (m.reg == 4) { uint16_t r = (uint16_t)((uint8_t)c->eax * v); c->eax = (c->eax & 0xffff0000u) | r; c->cf = c->of = r >> 8 != 0; }
            else bad(c, start, "unsupported f6 group op");
            break;
        }
        case 0xfe: {
            eip = decode_modrm(c, eip, &m);
            uint8_t v = rd8(c, &m); uint8_t cf = c->cf;
            if (m.reg == 0) v = add8(c, v, 1); else if (m.reg == 1) v = sub8(c, v, 1); else bad(c, start, "unsupported fe group op");
            c->cf = cf; wr8(c, &m, v);
            break;
        }
        case 0xcc: bad(c, start, "breakpoint in dynamic code"); break;
        case 0x9b: break;   /* fwait */
        case 0xd8: case 0xd9: case 0xda: case 0xdb: case 0xdc: case 0xdd: case 0xde: case 0xdf: {
            uint32_t next = x87(c, op, eip);
            if (!next) bad(c, start, "unsupported x87 instruction"); else eip = next;
            break;
        }
        case 0x68: PUSH32(c, R32(eip)); eip += 4; break;
        case 0x6a: PUSH32(c, (uint32_t)(int32_t)(int8_t)R8(eip)); eip += 1; break;
        case 0x69: case 0x6b: {
            eip = decode_modrm(c, eip, &m);
            int32_t imm;
            if (op == 0x69) { imm = (int32_t)R32(eip); eip += 4; } else { imm = (int8_t)R8(eip); eip += 1; }
            *REG(c, m.reg) = imul_flags(c, (int32_t)rd32(c, &m), imm);
            break;
        }
        case 0x80: case 0x81: case 0x83: {
            eip = decode_modrm(c, eip, &m);
            if (op == 0x80) { uint8_t imm = R8(eip); eip += 1; uint8_t r = alu8(c, m.reg, rd8(c, &m), imm); if (m.reg != 7) wr8(c, &m, r); break; }
            uint32_t imm;
            if (op == 0x81) { imm = R32(eip); eip += 4; } else { imm = (uint32_t)(int32_t)(int8_t)R8(eip); eip += 1; }
            uint32_t r = alu32(c, m.reg, rd32(c, &m), imm);
            if (m.reg != 7) wr32(c, &m, r);
            break;
        }
        case 0x84: eip = decode_modrm(c, eip, &m); logic8(c, rd8(c, &m) & reg8(c, m.reg)); break;
        case 0x85: eip = decode_modrm(c, eip, &m); logic32(c, rd32(c, &m) & *REG(c, m.reg)); break;
        case 0x87: {
            eip = decode_modrm(c, eip, &m);
            if (!m.is_reg) guest_lock();
            uint32_t old = rd32(c, &m);
            wr32(c, &m, *REG(c, m.reg));
            *REG(c, m.reg) = old;
            if (!m.is_reg) guest_unlock();
            break;
        }
        case 0x88: eip = decode_modrm(c, eip, &m); wr8(c, &m, reg8(c, m.reg)); break;
        case 0x89: eip = decode_modrm(c, eip, &m); wr32(c, &m, *REG(c, m.reg)); break;
        case 0x8a: eip = decode_modrm(c, eip, &m); setreg8(c, m.reg, rd8(c, &m)); break;
        case 0x8b: eip = decode_modrm(c, eip, &m); *REG(c, m.reg) = rd32(c, &m); break;
        case 0x8d: eip = decode_modrm(c, eip, &m); if (m.is_reg) bad(c, start, "lea with register"); *REG(c, m.reg) = m.addr - g_seg; break;
        case 0x66: {
            uint8_t op16 = R8(eip++);
            while (op16 == 0x26 || op16 == 0x2e || op16 == 0x36 || op16 == 0x3e || op16 == 0x64) { if (op16 == 0x64) g_seg = c->fs_base; op16 = R8(eip++); }
#define R16REG(n) ((uint16_t)*REG(c, (n)))
#define SET16(n, v) (*REG(c, (n)) = (*REG(c, (n)) & 0xffff0000u) | (uint16_t)(v))
#define RM16() (m.is_reg ? R16REG(m.rm) : R16(m.addr))
#define WRM16(v) do { uint16_t v16_ = (uint16_t)(v); if (m.is_reg) SET16(m.rm, v16_); else W16(m.addr, v16_); } while (0)
            if (op16 >= 0x50 && op16 < 0x58) { c->esp -= 2; W16(c->esp, R16REG(op16 & 7)); break; }
            if (op16 >= 0x58 && op16 < 0x60) { uint16_t v = R16(c->esp); c->esp += 2; SET16(op16 & 7, v); break; }
            if (op16 >= 0x40 && op16 < 0x50) {
                uint8_t cf = c->cf; uint16_t v = R16REG(op16 & 7);
                v = op16 < 0x48 ? add16(c, v, 1) : sub16(c, v, 1); c->cf = cf; SET16(op16 & 7, v); break;
            }
            if (op16 >= 0xb8 && op16 < 0xc0) { SET16(op16 & 7, R16(eip)); eip += 2; break; }
            if (op16 >= 0x91 && op16 < 0x98) { uint16_t t = (uint16_t)c->eax; SET16(0, R16REG(op16 & 7)); SET16(op16 & 7, t); break; }
            if (op16 < 0x40 && (op16 & 7) < 6 && (op16 & 7) != 0 && (op16 & 7) != 2 && (op16 & 7) != 4) {
                int alu = op16 >> 3; uint16_t x, y;
                if ((op16 & 7) == 5) { x = (uint16_t)c->eax; y = R16(eip); eip += 2; }
                else { eip = decode_modrm(c, eip, &m); if ((op16 & 7) == 1) { x = RM16(); y = R16REG(m.reg); } else { x = R16REG(m.reg); y = RM16(); } }
                uint16_t r;
                switch (alu) {
                case 0: r = add16(c, x, y); break; case 1: r = logic16(c, x | y); break;
                case 2: r = adc16(c, x, y); break; case 3: r = sbb16(c, x, y); break;
                case 4: r = logic16(c, x & y); break; case 5: r = sub16(c, x, y); break;
                case 6: r = logic16(c, x ^ y); break; default: sub16(c, x, y); r = x; break;
                }
                if (alu != 7) { if ((op16 & 7) == 5) SET16(0, r); else if ((op16 & 7) == 1) WRM16(r); else SET16(m.reg, r); }
                break;
            }
            switch (op16) {
            case 0x90: break;
            case 0x98: SET16(0, (int16_t)(int8_t)c->eax); break;
            case 0x99: SET16(2, (int16_t)c->eax < 0 ? 0xffff : 0); break;
            case 0x68: c->esp -= 2; W16(c->esp, R16(eip)); eip += 2; break;
            case 0x9c: c->esp -= 2; W16(c->esp, (uint16_t)(c->cf | (PF(c) << 2) | (c->zf << 6) | (c->sf << 7) | (c->df << 10) | (c->of << 11) | 0x202u)); break;
            case 0x9d: { uint16_t f = R16(c->esp); c->esp += 2; c->cf = f & 1; c->pf_byte = (f >> 2) & 1 ? 0 : 1; c->zf = (f >> 6) & 1; c->sf = (f >> 7) & 1; c->df = (f >> 10) & 1; c->of = (f >> 11) & 1; break; }
            case 0xa1: SET16(0, R16(R32(eip))); eip += 4; break;
            case 0xa3: W16(R32(eip), (uint16_t)c->eax); eip += 4; break;
            case 0xa5: W16(c->edi, R16(c->esi)); c->esi += c->df ? -2 : 2; c->edi += c->df ? -2 : 2; break;
            case 0xab: W16(c->edi, (uint16_t)c->eax); c->edi += c->df ? -2 : 2; break;
            case 0xad: SET16(0, R16(c->esi)); c->esi += c->df ? -2 : 2; break;
            case 0xa9: logic16(c, (uint16_t)c->eax & R16(eip)); eip += 2; break;
            case 0x85: eip = decode_modrm(c, eip, &m); logic16(c, RM16() & R16REG(m.reg)); break;
            case 0x87: { eip = decode_modrm(c, eip, &m); uint16_t t = RM16(); WRM16(R16REG(m.reg)); SET16(m.reg, t); break; }
            case 0x89: eip = decode_modrm(c, eip, &m); WRM16(R16REG(m.reg)); break;
            case 0x8b: eip = decode_modrm(c, eip, &m); SET16(m.reg, RM16()); break;
            case 0x8d: eip = decode_modrm(c, eip, &m); SET16(m.reg, m.addr); break;
            case 0x8f: { eip = decode_modrm(c, eip, &m); uint16_t v = R16(c->esp); c->esp += 2; WRM16(v); break; }
            case 0xc7: eip = decode_modrm(c, eip, &m); WRM16(R16(eip)); eip += 2; break;
            case 0x81: case 0x83: {
                eip = decode_modrm(c, eip, &m);
                uint16_t y; if (op16 == 0x81) { y = R16(eip); eip += 2; } else { y = (uint16_t)(int16_t)(int8_t)R8(eip); eip += 1; }
                uint16_t x = RM16(), r;
                switch (m.reg) {
                case 0: r = add16(c, x, y); break; case 1: r = logic16(c, x | y); break;
                case 2: r = adc16(c, x, y); break; case 3: r = sbb16(c, x, y); break;
                case 4: r = logic16(c, x & y); break; case 5: r = sub16(c, x, y); break;
                case 6: r = logic16(c, x ^ y); break; default: sub16(c, x, y); r = x; break;
                }
                if (m.reg != 7) WRM16(r);
                break;
            }
            case 0xc1: case 0xd1: case 0xd3: {
                eip = decode_modrm(c, eip, &m);
                unsigned n = (op16 == 0xd1 ? 1 : op16 == 0xd3 ? c->ecx : R8(eip)) & 31; if (op16 == 0xc1) eip++;
                uint16_t v = RM16();
                if (n) {
                    switch (m.reg) {
                    case 0: v = rol16(c, v, n & 15 ? n & 15 : 16); break;
                    case 1: v = ror16(c, v, n & 15 ? n & 15 : 16); break;
                    case 4: case 6: v = shl16(c, v, n); break;
                    case 5: v = shr16(c, v, n); break;
                    case 7: v = sar16(c, v, n); break;
                    default: bad(c, start, "unsupported 16-bit shift");
                    }
                    WRM16(v);
                }
                break;
            }
            case 0xf7: {
                eip = decode_modrm(c, eip, &m);
                uint16_t v = RM16();
                if (m.reg == 0 || m.reg == 1) { logic16(c, v & R16(eip)); eip += 2; }
                else if (m.reg == 2) WRM16(~v);
                else if (m.reg == 3) WRM16(sub16(c, 0, v));
                else bad(c, start, "unsupported 16-bit f7 group op");
                break;
            }
            case 0xff: {
                eip = decode_modrm(c, eip, &m);
                uint16_t v = RM16(); uint8_t cf = c->cf;
                if (m.reg == 0) { v = add16(c, v, 1); c->cf = cf; WRM16(v); }
                else if (m.reg == 1) { v = sub16(c, v, 1); c->cf = cf; WRM16(v); }
                else if (m.reg == 6) { c->esp -= 2; W16(c->esp, v); }
                else bad(c, start, "unsupported 16-bit ff group op");
                break;
            }
            case 0x0f: {
                uint8_t op2 = R8(eip++);
                eip = decode_modrm(c, eip, &m);
                if (op2 == 0xb6) SET16(m.reg, rd8(c, &m));
                else if (op2 == 0xbe) SET16(m.reg, (int16_t)(int8_t)rd8(c, &m));
                else if (op2 == 0xaf) { int32_t r = (int16_t)R16REG(m.reg) * (int16_t)RM16(); c->cf = c->of = r != (int16_t)r; SET16(m.reg, r); }
                else if (op2 == 0xa4 || op2 == 0xac) { unsigned n = R8(eip++) & 31; uint16_t a = RM16(), b = R16REG(m.reg);
                    if (n && n < 16) { uint16_t r = op2 == 0xa4 ? (uint16_t)((a << n) | (b >> (16 - n))) : (uint16_t)((a >> n) | (b << (16 - n)));
                        c->cf = op2 == 0xa4 ? (a >> (16 - n)) & 1 : (a >> (n - 1)) & 1; c->zf = r == 0; c->sf = r >> 15; c->pf_byte = (uint8_t)r; WRM16(r); } }
                else if (op2 == 0xa5 || op2 == 0xad) { unsigned n = c->ecx & 31; uint16_t a = RM16(), b = R16REG(m.reg);
                    if (n && n < 16) { uint16_t r = op2 == 0xa5 ? (uint16_t)((a << n) | (b >> (16 - n))) : (uint16_t)((a >> n) | (b << (16 - n)));
                        c->cf = op2 == 0xa5 ? (a >> (16 - n)) & 1 : (a >> (n - 1)) & 1; c->zf = r == 0; c->sf = r >> 15; c->pf_byte = (uint8_t)r; WRM16(r); } }
                else if (op2 >= 0x40 && op2 < 0x50) { uint16_t v = RM16(); if (cond(c, op2 & 15)) SET16(m.reg, v); }
                else if (op2 == 0xc1) { uint16_t old = RM16(); WRM16(add16(c, old, R16REG(m.reg))); SET16(m.reg, old); }
                else if (op2 == 0xa3 || op2 == 0xab || op2 == 0xb3 || op2 == 0xbb) { uint16_t v = RM16(), mask = (uint16_t)(1u << (R16REG(m.reg) & 15)); unsigned kind = (op2 >> 3) & 3;
                    c->cf = (v & mask) != 0; if (kind == 1) WRM16(v | mask); else if (kind == 2) WRM16(v & ~mask); else if (kind == 3) WRM16(v ^ mask); }
                else if (op2 == 0xba) { unsigned kind = m.reg & 3; uint16_t v = RM16(), mask = (uint16_t)(1u << (R8(eip++) & 15));
                    c->cf = (v & mask) != 0; if (kind == 1) WRM16(v | mask); else if (kind == 2) WRM16(v & ~mask); else if (kind == 3) WRM16(v ^ mask); }
                else bad(c, start, "unsupported 16-bit 0f opcode");
                break;
            }
            default: bad(c, start, "unsupported 16-bit opcode");
            }
            break;
        }
        case 0x8f: {
            uint32_t value = POP32(c);
            eip = decode_modrm(c, eip, &m);
            if (m.reg) bad(c, start, "unsupported 8f group op");
            wr32(c, &m, value);
            break;
        }
        case 0x90: break;
        case 0x9c:
            PUSH32(c, c->cf | (PF(c) << 2) | (c->zf << 6) | (c->sf << 7) |
                      (c->df << 10) | (c->of << 11) | ((uint32_t)c->idf << 21) | 0x202u);
            break;
        case 0x99: c->edx = (int32_t)c->eax < 0 ? 0xffffffffu : 0; break;
        case 0xc1: case 0xd1: case 0xd3: {
            eip = decode_modrm(c, eip, &m);
            unsigned n = op == 0xd1 ? 1 : op == 0xd3 ? (c->ecx & 0xff) : R8(eip++);
            wr32(c, &m, shift32(c, m.reg, rd32(c, &m), n, start));
            break;
        }
        case 0xc6: eip = decode_modrm(c, eip, &m); wr8(c, &m, R8(eip)); eip += 1; break;
        case 0xc7: eip = decode_modrm(c, eip, &m); wr32(c, &m, R32(eip)); eip += 4; break;
        case 0xc2: case 0xc3: {
            uint32_t ret = POP32(c);
#ifdef RC_BRIAN_LARA
            const char *legacy = NULL;
            if (start == 0x0201185cu && ret == 0x7c802520u) legacy = "KERNEL32.DLL!WaitForSingleObject";
            if (start == 0x020112d6u && ret == 0x7c8024a7u) legacy = "KERNEL32.DLL!ReleaseMutex";
            /* Windows XP forwards GetLastError to ntdll!RtlGetLastWin32Error. */
            if (start == 0x020109deu && ret == 0x7c910331u) legacy = "KERNEL32.DLL!GetLastError";
            if (legacy) {
                GuestFn handler = find_import_handler(legacy);
                uint32_t resume = R32(c->esp);
                handler(c);
                /* A callee can restore the caller's stack before calling an import.
                 * Resume only within this interpreter frame. */
                if (c->esp <= esp0 && DYN(resume)) { eip = resume; break; }
                return;
            }
#endif
            if (op == 0xc2) { c->esp += R16(eip); }
            if (text) {   /* the frame this code belongs to returns to recompiled code */
                if (depth > 0) { depth--; eip = ret; break; }
                return;
            }
#ifdef RC_BRIAN_LARA
            {
                extern int brian_state_loaded;
                if (brian_state_loaded) {
                    /* The protection runs on its own stack and leaves by `ret` both to return and to enter
                     * game code, so the stack pointer says nothing. A return address is not a function entry;
                     * anything that is one is entered as a jump. */
                    if (DYN(ret)) { eip = ret; break; }
                    if (ret == ret0 || (!lookup_function(ret) && follows_call(ret))) return;
                    if ((eip = leave_by_jump(c, ret, start, esp0))) break;
                    return;
                }
            }
#endif
            if (c->esp > esp0) {
#ifdef RC_BRIAN_LARA
                if (DYN(ret)) { eip = ret; break; }
#endif
                return;
            }
            eip = ret;
            if (!DYN(eip)) bad(c, start, "internal return to non-dynamic code");
            break;
        }
        case 0xe8: {
            uint32_t target = eip + 4 + R32(eip);
            eip += 4;
            PUSH32(c, eip);
            if (text && INTEXT(target)) {
                if (lookup_function(target)) call_indirect(c, target); else { depth++; eip = target; }
            } else if (DYN(target)) eip = target;    /* stay in the interpreter */
            else call_indirect(c, target);                 /* native code pops the return address */
            break;
        }
        case 0xe9:
            eip = eip + 4 + R32(eip);
            if (!DYN(eip)) {
#ifdef RC_BRIAN_LARA
                if ((eip = leave_by_jump(c, eip, start, esp0))) break;
                return;
#else
                bad(c, start, "jmp out of dynamic code");
#endif
            }
            break;
        case 0xeb: eip = eip + 1 + (uint32_t)(int32_t)(int8_t)R8(eip); break;
        case 0xf3: {
            uint8_t string_op = R8(eip++);
            if (string_op != 0xa4 && string_op != 0xa5 &&
                string_op != 0xaa && string_op != 0xab) {
                bad(c, start, "unsupported repeat opcode");
                break;
            }
            int move = string_op == 0xa4 || string_op == 0xa5;
            uint32_t width = string_op & 1 ? 4u : 1u;
            uint32_t step = c->df ? 0u - width : width;
            while (c->ecx) {
                uint32_t value = c->eax;
                if (move) {
                    value = width == 4 ? R32(c->esi) : R8(c->esi);
                    c->esi += step;
                }
                if (width == 4) W32(c->edi, value); else W8(c->edi, value);
                c->edi += step;
                c->ecx--;
            }
            break;
        }
        case 0xf7: {
            eip = decode_modrm(c, eip, &m);
            uint32_t value = rd32(c, &m);
            if (m.reg == 0) { logic32(c, value & R32(eip)); eip += 4; }
            else if (m.reg == 2) wr32(c, &m, ~value);
            else if (m.reg == 3) wr32(c, &m, sub32(c, 0, value));
            else if (m.reg == 4 || m.reg == 5) {
                uint64_t product = m.reg == 4 ? (uint64_t)c->eax * value
                    : (uint64_t)((int64_t)(int32_t)c->eax * (int32_t)value);
                c->eax = (uint32_t)product;
                c->edx = (uint32_t)(product >> 32);
                c->cf = c->of = m.reg == 4 ? c->edx != 0
                    : (int64_t)product != (int32_t)c->eax;
            } else if (m.reg == 6) {
                uint64_t numerator = ((uint64_t)c->edx << 32) | c->eax;
                if (!value || numerator / value > UINT32_MAX) bad(c, start, "division error");
                else { c->eax = numerator / value; c->edx = numerator % value; }
            } else if (m.reg == 7) {
                int64_t numerator = (int64_t)(((uint64_t)c->edx << 32) | c->eax);
                int32_t divisor = (int32_t)value;
                if (!divisor || (numerator == INT64_MIN && divisor == -1)) bad(c, start, "division error");
                else {
                    int64_t quotient = numerator / divisor;
                    if (quotient < INT32_MIN || quotient > INT32_MAX) bad(c, start, "division error");
                    else { c->eax = (uint32_t)quotient; c->edx = (uint32_t)(numerator % divisor); }
                }
            } else bad(c, start, "unsupported f7 group op");
            break;
        }
        case 0xff: {
            eip = decode_modrm(c, eip, &m);
            switch (m.reg) {
            case 0: wr32(c, &m, inc32(c, rd32(c, &m))); break;
            case 1: wr32(c, &m, dec32(c, rd32(c, &m))); break;
            case 2: {
                uint32_t target = rd32(c, &m);
                PUSH32(c, eip);
                if (text && INTEXT(target)) {
                    if (lookup_function(target)) call_indirect(c, target); else { depth++; eip = target; }
                } else if (DYN(target)) eip = target;
                else call_indirect(c, target);
                break;
            }
            case 4: {
                uint32_t target = rd32(c, &m);
                if (DYN(target)) eip = target;
                else {
#ifdef RC_BRIAN_LARA
                    if ((eip = leave_by_jump(c, target, start, esp0))) break;
#else
                    jump_indirect(c, target, start);
#endif
                    return;
                }
                break;
            }
            case 6: PUSH32(c, rd32(c, &m)); break;
            default: bad(c, start, "unsupported ff group op");
            }
            break;
        }
        default: bad(c, start, "unsupported opcode");
        }
    }
}

/* Runs guest code at `eip`; the caller has already pushed the return address (as for every
 * recompiled function). Returns once that frame's `ret` executes. */
void interp_call(CPU *c, uint32_t eip) { interp_run(c, eip, 0); }

/* Continues inside one of the executable's own functions at an address the translator produced no entry for
 * (a jump-table case it did not find). Runs until that function returns; calls to translated functions run
 * as translated code. */
void interp_text(CPU *c, uint32_t eip) {
    static int told;
    if (told < 20) { told++; fprintf(stderr, "[interp] untranslated code at %08x: interpreting\n", eip); }
    interp_run(c, eip, 1);
}
