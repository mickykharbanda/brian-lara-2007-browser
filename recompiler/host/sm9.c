/* Direct3D 9 shader models 1-3 to WGSL.
 *
 * A vertex shader and a pixel shader are translated together into one WGSL module (entry points `vs` and
 * `fs`), because the values passed between the stages are matched by semantic: shader model 3 names them with
 * dcl, earlier models use the fixed oD/oT (vertex) and v/t (pixel) registers. The game's shaders have no flow
 * control, so every instruction becomes one block that evaluates a vec4 and stores the masked components. */
#include "sm9.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { T_TEMP, T_INPUT, T_CONST, T_ADDR_TEX, T_RASTOUT, T_ATTROUT, T_OUT, T_CONSTINT, T_COLOROUT, T_DEPTHOUT,
       T_SAMPLER, T_CONST2, T_CONST3, T_CONST4, T_CONSTBOOL, T_LOOP, T_TEMPF16, T_MISC, T_LABEL, T_PRED };
enum { U_POSITION, U_BLENDWEIGHT, U_BLENDINDICES, U_NORMAL, U_PSIZE, U_TEXCOORD, U_TANGENT, U_BINORMAL, U_TESSFACTOR,
       U_POSITIONT, U_COLOR, U_FOG, U_DEPTH, U_SAMPLE };

typedef struct { uint8_t type, mod, swz[4], rel, rel_type, rel_comp; uint16_t num, rel_num; } Src;
typedef struct { uint8_t type, mask, sat, shift; uint16_t num; } Dst;
typedef struct { uint16_t op; uint8_t ctrl, nsrc, has_dst; Dst d; Src s[4]; uint32_t dcl; float def[4]; } Ins;

typedef struct {
    int pixel, major, minor;
    Ins *ins; uint32_t n;
    uint8_t has_def[256]; float def[256][4];
    uint8_t samp_dim[16], samp_used[16];
    /* semantics: for a vertex shader, inputs v# and (model 3) outputs o#; for a pixel shader, inputs */
    struct { uint8_t used, usage, index; } in[16], out[16];
    uint8_t used_temp[32], used_tex[8], used_incolor[2], uses_a0, uses_vpos;
    uint32_t max_const;
    int relative_const;
} Prog;

typedef struct { char *s; size_t n, cap; int failed; char why[128]; } Buf;

static void put(Buf *b, const char *fmt, ...) {
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int need = vsnprintf(b->s + b->n, b->cap - b->n, fmt, ap);
        va_end(ap);
        if ((size_t)need < b->cap - b->n) { b->n += (size_t)need; return; }
        b->cap = b->cap * 2 + (size_t)need + 256;
        b->s = realloc(b->s, b->cap);
    }
}
static void fail(Buf *b, const char *fmt, ...) {
    if (b->failed) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b->why, sizeof b->why, fmt, ap);
    va_end(ap);
    b->failed = 1;
}

static uint32_t reg_type(uint32_t t) { return ((t >> 28) & 7) | ((t >> 8) & 0x18); }

/* ------------------------------------------------------------------ decoding */

static int decode(Prog *p, const uint32_t *t, uint32_t n, Buf *b) {
    if (n < 2) { fail(b, "empty shader"); return 0; }
    p->pixel = (t[0] >> 16) == 0xffff;
    p->major = (t[0] >> 8) & 0xff; p->minor = t[0] & 0xff;
    p->ins = calloc(n, sizeof *p->ins);
    uint32_t i = 1;
    while (i < n && t[i] != 0x0000ffffu) {
        uint32_t tok = t[i], op = tok & 0xffff;
        if (op == 0xfffe) { i += 1 + ((tok >> 16) & 0x7fff); continue; }   /* comment */
        if (op == 0xfffd || op == 0) { i++; continue; }                     /* phase, nop */
        uint32_t len;
        if (p->major >= 2) len = (tok >> 24) & 0xf;
        else if (op == 81) len = 5;
        else { len = 0; while (i + 1 + len < n && (t[i + 1 + len] & 0x80000000u)) len++; }
        const uint32_t *a = t + i + 1;
        i += 1 + len;
        if (i > n) { fail(b, "truncated shader"); return 0; }
        Ins *in = &p->ins[p->n];
        memset(in, 0, sizeof *in);
        in->op = (uint16_t)op; in->ctrl = (uint8_t)((tok >> 16) & 0xff);
        if (op == 31) {   /* dcl */
            if (len < 2) continue;
            uint32_t ty = reg_type(a[1]), num = a[1] & 0x7ff;
            if (ty == T_SAMPLER) { if (num < 16) p->samp_dim[num] = (uint8_t)((a[0] >> 27) & 0xf); }
            else if (ty == T_INPUT && num < 16) { p->in[num].used = 1; p->in[num].usage = a[0] & 0x1f; p->in[num].index = (a[0] >> 16) & 0xf; }
            else if (ty == T_OUT && num < 16 && !p->pixel) { p->out[num].used = 1; p->out[num].usage = a[0] & 0x1f; p->out[num].index = (a[0] >> 16) & 0xf; }
            else if (ty == T_ADDR_TEX && p->pixel && num < 8) p->used_tex[num] = 1;
            else if (ty == T_MISC) p->uses_vpos |= num == 0;
            continue;
        }
        if (op == 81) {   /* def */
            uint32_t num = a[0] & 0x7ff;
            if (num < 256) { memcpy(p->def[num], a + 1, 16); p->has_def[num] = 1; }
            continue;
        }
        if (op == 47 || op == 48) continue;   /* defb, defi: only used by flow control */
        if ((op >= 25 && op <= 30) || (op >= 38 && op <= 45) || op == 96) { fail(b, "flow control (opcode %u)", op); return 0; }
        uint32_t k = 0;
        int dst_first = !(op == 65 /* texkill: its one operand is read */);
        if (len && dst_first) {
            uint32_t d = a[k++];
            in->has_dst = 1;
            in->d.type = (uint8_t)reg_type(d); in->d.num = d & 0x7ff;
            in->d.mask = (uint8_t)((d >> 16) & 0xf); in->d.sat = (d >> 20) & 1; in->d.shift = (uint8_t)((d >> 24) & 0xf);
            if (!in->d.mask) in->d.mask = 0xf;
            if (p->major >= 2 && (d & 0x2000)) k++;
        }
        while (k < len && in->nsrc < 4) {
            uint32_t s = a[k++];
            Src *r = &in->s[in->nsrc++];
            r->type = (uint8_t)reg_type(s); r->num = s & 0x7ff; r->mod = (uint8_t)((s >> 24) & 0xf);
            for (int c = 0; c < 4; c++) r->swz[c] = (uint8_t)((s >> (16 + 2 * c)) & 3);
            if (s & 0x2000) {
                r->rel = 1; r->rel_type = T_ADDR_TEX; r->rel_num = 0; r->rel_comp = 0;
                if (p->major >= 2 && k < len) {
                    uint32_t x = a[k++];
                    r->rel_type = (uint8_t)reg_type(x); r->rel_num = x & 0x7ff; r->rel_comp = (uint8_t)((x >> 16) & 3);
                }
                if (r->rel_type != T_ADDR_TEX) { fail(b, "relative addressing by register type %u", r->rel_type); return 0; }
            }
        }
        if (op == 65) {   /* texkill tN: record the register as a source */
            uint32_t d = a[0];
            Src *r = &in->s[0];
            in->nsrc = 1;
            r->type = (uint8_t)reg_type(d); r->num = d & 0x7ff; r->mod = 0;
            for (int c = 0; c < 4; c++) r->swz[c] = (uint8_t)c;
        }
        /* note what the program touches */
        for (int q = -1; q < in->nsrc; q++) {
            uint32_t ty = q < 0 ? in->d.type : in->s[q].type, num = q < 0 ? in->d.num : in->s[q].num;
            if (q < 0 && !in->has_dst) continue;
            if (ty == T_TEMP && num < 32) p->used_temp[num] = 1;
            if (ty == T_ADDR_TEX && p->pixel && num < 8) p->used_tex[num] = 1;
            if (ty == T_ADDR_TEX && !p->pixel) p->uses_a0 = 1;
            if (ty == T_INPUT && p->pixel && p->major < 3 && num < 2) p->used_incolor[num] = 1;
            if (ty == T_INPUT && !p->pixel && num < 16 && !p->in[num].used && p->major < 2) p->in[num].used = 2;   /* no dcl */
            if (ty == T_SAMPLER && num < 16) p->samp_used[num] = 1;
            if (ty == T_MISC && num == 0) p->uses_vpos = 1;
            if (ty == T_CONST && q >= 0) {
                if (in->s[q].rel) { p->relative_const = 1; p->uses_a0 = 1; }
                uint32_t top = num + 1;
                if (op >= 20 && op <= 24 && q == 1) top += op == 20 || op == 22 ? 3 : op == 24 ? 1 : 2;
                if (top > p->max_const) p->max_const = top;
            }
        }
        /* pixel shader 1.x: `tex tN` and friends sample stage N */
        if (p->pixel && p->major < 2 && (op == 66 || op == 64) && in->has_dst) {
            if (op == 66 && in->d.num < 16 && (p->minor < 4 || in->d.type == T_TEMP)) p->samp_used[in->d.num] = 1;
        }
        p->n++;
    }
    return 1;
}

/* ------------------------------------------------------------------ expressions */

static void flt(Buf *b, float v) {
    if (v != v) v = 0;
    if (v > 3.0e38f) v = 3.0e38f;
    if (v < -3.0e38f) v = -3.0e38f;
    char t[40];
    snprintf(t, sizeof t, "%.9g", (double)v);
    if (!strchr(t, '.') && !strchr(t, 'e') && !strchr(t, 'n') && !strchr(t, 'i')) strcat(t, ".0");
    put(b, "%s", t);
}

static const char COMP[] = "xyzw";

/* the register's value, a vec4<f32>, before swizzle and modifier; `add` offsets a constant's number */
static void reg(Buf *b, const Prog *p, const Src *s, uint32_t add) {
    uint32_t num = s->num + add;
    switch (s->type) {
    case T_TEMP: put(b, "r%u", num); break;
    case T_INPUT: put(b, "v%u", num); break;
    case T_CONST:
        if (s->rel) put(b, "%s.c[u32(clamp(a0.%c + %d, 0, %d))]", p->pixel ? "pc" : "vc", COMP[s->rel_comp], (int)num, p->pixel ? 223 : 255);
        else if (num < 256 && p->has_def[num]) {
            put(b, "vec4<f32>(");
            for (int c = 0; c < 4; c++) { flt(b, p->def[num][c]); put(b, c < 3 ? ", " : ")"); }
        } else if (num >= (p->pixel ? 224u : 256u)) { fail(b, "constant c%u out of range", num); put(b, "vec4<f32>()"); }
        else put(b, "%s.c[%u]", p->pixel ? "pc" : "vc", num);
        break;
    case T_ADDR_TEX: if (p->pixel) put(b, "t%u", num); else put(b, "vec4<f32>(a0)"); break;
    case T_RASTOUT: put(b, num == 0 ? "oPos" : num == 1 ? "oFog" : "oPts"); break;
    case T_ATTROUT: put(b, "oD%u", num); break;
    case T_OUT: put(b, p->major >= 3 ? "o%u" : "oT%u", num); break;
    case T_COLOROUT: put(b, "oC%u", num); break;
    case T_DEPTHOUT: put(b, "oDepth"); break;
    case T_MISC: put(b, num == 0 ? "vPos" : "vFace"); break;
    default: fail(b, "register type %u as a source", s->type); put(b, "vec4<f32>()");
    }
}

static void src(Buf *b, const Prog *p, const Src *s, uint32_t add) {
    static const char *pre[] = { "", "-", "(", "-(", "(", "-(", "(vec4<f32>(1.0) - ", "(", "-(", "", "", "abs(", "-abs(", "" };
    static const char *post[] = { "", "", " - vec4<f32>(0.5))", " - vec4<f32>(0.5))", " * 2.0 - vec4<f32>(1.0))", " * 2.0 - vec4<f32>(1.0))",
                                  ")", " * 2.0)", " * 2.0)", "", "", ")", ")", "" };
    int mod = s->mod < 14 ? s->mod : 0;
    if (s->mod >= 13) fail(b, "source modifier %u", s->mod);
    int plain = s->swz[0] == 0 && s->swz[1] == 1 && s->swz[2] == 2 && s->swz[3] == 3;
    put(b, "%s", pre[mod]);
    if (mod == 9 || mod == 10) {   /* _dz, _dw: divide by z or w */
        put(b, "("); reg(b, p, s, add); put(b, " / "); reg(b, p, s, add); put(b, ".%c)", mod == 9 ? 'z' : 'w');
    } else reg(b, p, s, add);
    if (!plain) put(b, ".%c%c%c%c", COMP[s->swz[0]], COMP[s->swz[1]], COMP[s->swz[2]], COMP[s->swz[3]]);
    put(b, "%s", post[mod]);
}

static void dst_name(Buf *b, const Prog *p, const Dst *d) {
    switch (d->type) {
    case T_TEMP: put(b, "r%u", d->num); break;
    case T_ADDR_TEX: if (p->pixel) put(b, "t%u", d->num); else put(b, "a0"); break;
    case T_RASTOUT: put(b, d->num == 0 ? "oPos" : d->num == 1 ? "oFog" : "oPts"); break;
    case T_ATTROUT: put(b, "oD%u", d->num); break;
    case T_OUT: put(b, p->major >= 3 ? "o%u" : "oT%u", d->num); break;
    case T_COLOROUT: put(b, "oC%u", d->num); break;
    case T_DEPTHOUT: put(b, "oDepth"); break;
    default: fail(b, "register type %u as a destination", d->type); put(b, "r0");
    }
}

/* texture lookup for sampler `stage` at the vec4 expression already written to `coord` */
static void sample(Buf *b, const Prog *p, uint32_t stage, const char *coord, int projected, int mode /* 0 plain, 1 bias, 2 lod */) {
    if (stage >= SM9_SAMPLERS) { fail(b, "sampler s%u", stage); put(b, "vec4<f32>()"); return; }
    if (p->samp_dim[stage] == 3) {   /* cube map: its six faces arrive side by side in a 2D texture */
        put(b, "cube9(tex%u, smp%u, %s.xyz)", stage, stage, coord);
        return;
    }
    char uv[160];
    if (projected) snprintf(uv, sizeof uv, "(%s.xy / %s.w)", coord, coord);
    else snprintf(uv, sizeof uv, "%s.xy", coord);
    if (mode == 1) put(b, "textureSampleBias(tex%u, smp%u, %s, %s.w)", stage, stage, uv, coord);
    else if (mode == 2) put(b, "textureSampleLevel(tex%u, smp%u, %s, %s.w)", stage, stage, uv, coord);
    else put(b, "textureSample(tex%u, smp%u, %s)", stage, stage, uv);
}

static void emit(Buf *b, const Prog *p) {
    for (uint32_t i = 0; i < p->n; i++) {
        const Ins *in = &p->ins[i];
        const Src *s = in->s;
        put(b, "  {");
        for (int k = 0; k < in->nsrc && k < 3; k++) {
            if (s[k].type == T_SAMPLER) continue;
            put(b, " let s%d = ", k); src(b, p, &s[k], 0); put(b, ";");
        }
#define NEED(n) if (in->nsrc < (n)) { fail(b, "opcode %u with %u sources", in->op, in->nsrc); put(b, " }\n"); continue; }
        put(b, " let t = ");
        switch (in->op) {
        case 1: NEED(1) put(b, "s0"); break;
        case 46: NEED(1) put(b, "floor(s0 + vec4<f32>(0.5))"); break;
        case 2: NEED(2) put(b, "s0 + s1"); break;
        case 3: NEED(2) put(b, "s0 - s1"); break;
        case 4: NEED(3) put(b, "s0 * s1 + s2"); break;
        case 5: NEED(2) put(b, "s0 * s1"); break;
        case 6: NEED(1) put(b, "dx9_rcp(s0)"); break;
        case 7: NEED(1) put(b, "dx9_rsq(s0)"); break;
        case 8: NEED(2) put(b, "vec4<f32>(dot(s0.xyz, s1.xyz))"); break;
        case 9: NEED(2) put(b, "vec4<f32>(dot(s0, s1))"); break;
        case 10: NEED(2) put(b, "min(s0, s1)"); break;
        case 11: NEED(2) put(b, "max(s0, s1)"); break;
        case 12: NEED(2) put(b, "select(vec4<f32>(0.0), vec4<f32>(1.0), s0 < s1)"); break;
        case 13: NEED(2) put(b, "select(vec4<f32>(0.0), vec4<f32>(1.0), s0 >= s1)"); break;
        case 14: case 78: NEED(1) put(b, "exp2(s0)"); break;
        case 15: case 79: NEED(1) put(b, "max(log2(abs(s0)), vec4<f32>(-3.4e38))"); break;
        case 16: NEED(1) put(b, "vec4<f32>(1.0, max(s0.x, 0.0), select(0.0, pow(max(s0.y, 0.0), clamp(s0.w, -127.9961, 127.9961)), s0.x > 0.0 && s0.y > 0.0), 1.0)"); break;
        case 17: NEED(2) put(b, "vec4<f32>(1.0, s0.y * s1.y, s0.z, s1.w)"); break;
        case 18: NEED(3) put(b, "mix(s2, s1, s0)"); break;
        case 19: NEED(1) put(b, "fract(s0)"); break;
        case 20: case 21: case 22: case 23: case 24: {
            NEED(2)
            int rows = in->op == 20 || in->op == 22 ? 4 : in->op == 24 ? 2 : 3, three = in->op >= 22;
            put(b, "vec4<f32>(");
            for (int r = 0; r < 4; r++) {
                if (r < rows) { put(b, three ? "dot(s0.xyz, (" : "dot(s0, ("); src(b, p, &s[1], (uint32_t)r); put(b, three ? ").xyz)" : "))"); }
                else put(b, "0.0");
                put(b, r < 3 ? ", " : ")");
            }
            break;
        }
        case 32: NEED(2) put(b, "dx9_pow(s0, s1)"); break;
        case 33: NEED(2) put(b, "vec4<f32>(cross(s0.xyz, s1.xyz), 0.0)"); break;
        case 34: NEED(1) put(b, "sign(s0)"); break;
        case 35: NEED(1) put(b, "abs(s0)"); break;
        case 36: NEED(1) put(b, "s0 * inverseSqrt(max(dot(s0.xyz, s0.xyz), 1e-30))"); break;
        case 37: NEED(1) put(b, "vec4<f32>(cos(s0.x), sin(s0.x), 0.0, 0.0)"); break;
        case 80:
            NEED(3)
            if (p->major == 1 && p->minor < 4) put(b, "select(s2, s1, vec4<bool>(r0.w > 0.5))");
            else put(b, "select(s2, s1, s0 > vec4<f32>(0.5))");
            break;
        case 88: NEED(3) put(b, "select(s2, s1, s0 >= vec4<f32>(0.0))"); break;
        case 90: NEED(3) put(b, "vec4<f32>(dot(s0.xy, s1.xy) + s2.x)"); break;
        case 91: NEED(1) put(b, "dpdx(s0)"); break;
        case 92: NEED(1) put(b, "dpdy(s0)"); break;
        case 64:   /* texcoord (1.1-1.3: clamp the coordinate), texcrd (1.4: copy) */
            if (p->major == 1 && p->minor < 4) put(b, "vec4<f32>(clamp(tc%u.xyz, vec3<f32>(0.0), vec3<f32>(1.0)), 1.0)", in->d.num);
            else { NEED(1) put(b, "s0"); }
            break;
        case 66:   /* tex (1.1-1.3), texld (1.4, 2.0+) */
            if (p->major == 1 && p->minor < 4) { char cn[16]; snprintf(cn, sizeof cn, "tc%u", in->d.num); sample(b, p, in->d.num, cn, 0, 0); }
            else if (p->major == 1) { NEED(1) sample(b, p, in->d.num, "s0", 0, 0); }
            else { NEED(2) sample(b, p, s[1].num, "s0", in->ctrl & 1, in->ctrl & 2 ? 1 : 0); }
            break;
        case 95: NEED(2) sample(b, p, s[1].num, "s0", 0, 2); break;
        case 65:
            NEED(1)
            put(b, "s0; kill = kill || any(s0.xyz < vec3<f32>(0.0)); }\n");
            continue;
        default:
            fail(b, "opcode %u", in->op);
            put(b, "vec4<f32>()");
        }
        put(b, ";");
        if (!in->has_dst) { put(b, " }\n"); continue; }
        char pre[40] = "t", post[24] = "";
        int sh = in->d.shift;
        if (sh) { if (sh & 8) snprintf(post, sizeof post, " / %d.0", 1 << (16 - sh)); else snprintf(post, sizeof post, " * %d.0", 1 << sh); }
        if (in->d.type == T_ADDR_TEX && !p->pixel) {   /* a0: integer components */
            for (int c = 0; c < 4; c++)
                if (in->d.mask & (1 << c)) put(b, " a0.%c = i32(floor(t.%c));", COMP[c], COMP[c]);
            put(b, " }\n");
            continue;
        }
        for (int c = 0; c < 4; c++) {
            if (!(in->d.mask & (1 << c))) continue;
            put(b, " ");
            dst_name(b, p, &in->d);
            if (in->d.sat) put(b, ".%c = dx9_sat(%s.%c%s);", COMP[c], pre, COMP[c], post);
            else put(b, ".%c = %s.%c%s;", COMP[c], pre, COMP[c], post);
        }
        put(b, " }\n");
    }
}

/* ------------------------------------------------------------------ linking */

typedef struct { uint8_t usage, index; } Sem;

static int sem_slot(Sem *link, uint32_t *n, uint32_t usage, uint32_t index) {
    for (uint32_t i = 0; i < *n; i++) if (link[i].usage == usage && link[i].index == index) return (int)i;
    if (*n >= 16) return -1;
    link[*n].usage = (uint8_t)usage; link[*n].index = (uint8_t)index;
    return (int)(*n)++;
}

static const char *attr_type(uint32_t decl_type) {
    switch (decl_type) {
    case 5: return "vec4<u32>";             /* UBYTE4 */
    case 6: case 7: return "vec4<i32>";     /* SHORT2, SHORT4 */
    default: return "vec4<f32>";
    }
}

char *sm9_to_wgsl(const uint32_t *vs_code, uint32_t vs_n, const uint32_t *ps_code, uint32_t ps_n,
                  const Sm9Elem *decl, uint32_t ndecl, Sm9Info *info, char *why, size_t why_n) {
    Buf b = { 0 };
    Prog v, f;
    memset(&v, 0, sizeof v); memset(&f, 0, sizeof f); memset(info, 0, sizeof *info);
    put(&b, "");
    if (!decode(&v, vs_code, vs_n, &b) || !decode(&f, ps_code, ps_n, &b) || v.pixel || !f.pixel) {
        if (!b.failed) fail(&b, "not a vertex and pixel shader pair");
        goto done;
    }

    /* values the pixel shader reads, by semantic */
    Sem link[16]; uint32_t nlink = 0;
    int f_color[2] = { -1, -1 }, f_tex[8], f_in[16];
    for (int i = 0; i < 8; i++) f_tex[i] = -1;
    for (int i = 0; i < 16; i++) f_in[i] = -1;
    if (f.major < 3) {
        for (int i = 0; i < 2; i++) if (f.used_incolor[i] || (f.in[i].used && f.major == 2)) f_color[i] = sem_slot(link, &nlink, U_COLOR, (uint32_t)i);
        for (int i = 0; i < 8; i++) if (f.used_tex[i]) f_tex[i] = sem_slot(link, &nlink, U_TEXCOORD, (uint32_t)i);
    } else {
        for (int i = 0; i < 16; i++)
            if (f.in[i].used) f_in[i] = sem_slot(link, &nlink, f.in[i].usage, f.in[i].index);
    }

    /* Direct3D 9 arithmetic: rcp and rsq of 0 give the largest float rather than infinity (so 0 * rcp(0) is 0,
       as games written against Direct3D 9 hardware expect), and saturate turns NaN into 0 */
    put(&b, "fn dx9_rcp(x: vec4<f32>) -> vec4<f32> { return select(vec4<f32>(1.0) / x, vec4<f32>(3.4e38), x == vec4<f32>(0.0)); }\n"
            "fn dx9_rsq(x: vec4<f32>) -> vec4<f32> { let a = abs(x); return select(inverseSqrt(a), vec4<f32>(3.4e38), a == vec4<f32>(0.0)); }\n"
            "fn dx9_sat(x: f32) -> f32 { return select(0.0, clamp(x, 0.0, 1.0), x == x); }\n"
            "fn dx9_pow(x: vec4<f32>, y: vec4<f32>) -> vec4<f32> { let a = abs(x); return select(pow(a, y), select(vec4<f32>(0.0), vec4<f32>(1.0), y == vec4<f32>(0.0)), a == vec4<f32>(0.0)); }\n");
    /* cube lookup in a 6x1 atlas of faces (+X -X +Y -Y +Z -Z), with Direct3D's face orientations */
    put(&b, "fn cube9(t: texture_2d<f32>, s: sampler, d: vec3<f32>) -> vec4<f32> {\n"
            "  let a = abs(d); var face = 0.0; var uv = vec2<f32>(); var ma = 1.0;\n"
            "  if (a.x >= a.y && a.x >= a.z) { ma = a.x; if (d.x > 0.0) { face = 0.0; uv = vec2<f32>(-d.z, -d.y); } else { face = 1.0; uv = vec2<f32>(d.z, -d.y); } }\n"
            "  else if (a.y >= a.z) { ma = a.y; if (d.y > 0.0) { face = 2.0; uv = vec2<f32>(d.x, d.z); } else { face = 3.0; uv = vec2<f32>(d.x, -d.z); } }\n"
            "  else { ma = a.z; if (d.z > 0.0) { face = 4.0; uv = vec2<f32>(d.x, -d.y); } else { face = 5.0; uv = vec2<f32>(-d.x, -d.y); } }\n"
            "  let st = clamp(uv / max(ma, 1e-20) * 0.5 + vec2<f32>(0.5), vec2<f32>(0.004), vec2<f32>(0.996));\n"
            "  return textureSampleLevel(t, s, vec2<f32>((st.x + face) / 6.0, st.y), 0.0);\n}\n");
    put(&b, "struct VC { c: array<vec4<f32>, 256> };\nstruct PC { c: array<vec4<f32>, 224> };\n"
            "struct M { vp: vec4<f32>, misc: vec4<f32> };\n"
            "@group(0) @binding(0) var<uniform> vc: VC;\n@group(0) @binding(1) var<uniform> pc: PC;\n"
            "@group(0) @binding(2) var<uniform> m: M;\n");
    for (uint32_t i = 0; i < SM9_SAMPLERS; i++)
        put(&b, "@group(1) @binding(%u) var tex%u: texture_2d<f32>;\n@group(1) @binding(%u) var smp%u: sampler;\n", 2 * i, i, 2 * i + 1, i);

    /* vertex inputs */
    put(&b, "struct VI {");
    int in_decl[16];
    uint32_t dummy = 1;
    for (uint32_t r = 0; r < 16; r++) {
        in_decl[r] = -1;
        if (!v.in[r].used) continue;
        if (v.in[r].used == 2) { fail(&b, "vertex shader input v%u has no dcl", r); break; }
        for (uint32_t e = 0; e < ndecl; e++)
            if (decl[e].usage == v.in[r].usage && decl[e].usage_index == v.in[r].index && decl[e].stream < 4) { in_decl[r] = (int)e; break; }
        if (in_decl[r] < 0) continue;
        const Sm9Elem *e = &decl[in_decl[r]];
        if (e->type > 16 || e->type == 13 || e->type == 14) { fail(&b, "vertex element type %u", e->type); break; }
        put(&b, " @location(%u) v%u: %s,", r, r, attr_type(e->type));
        info->attr[info->nattr].loc = (uint8_t)r; info->attr[info->nattr].stream = e->stream;
        info->attr[info->nattr].type = e->type; info->attr[info->nattr].offset = e->offset;
        info->nattr++;
        dummy = 0;
    }
    if (dummy) put(&b, " @builtin(vertex_index) vid: u32,");
    put(&b, " };\nstruct VO { @builtin(position) pos: vec4<f32>,");
    for (uint32_t i = 0; i < nlink; i++) put(&b, " @location(%u) l%u: vec4<f32>,", i, i);
    put(&b, " };\n");

    /* ---- vertex stage */
    put(&b, "@vertex fn vs(i: VI) -> VO {\n");
    for (uint32_t r = 0; r < 16; r++) {
        if (!v.in[r].used) continue;
        if (in_decl[r] < 0) { put(&b, "  var v%u = vec4<f32>(0.0, 0.0, 0.0, 1.0);\n", r); continue; }
        uint32_t ty = decl[in_decl[r]].type;
        if (ty == 4) put(&b, "  var v%u = i.v%u.zyxw;\n", r, r);                        /* D3DCOLOR */
        else if (ty == 5 || ty == 6 || ty == 7) put(&b, "  var v%u = vec4<f32>(i.v%u);\n", r, r);
        else put(&b, "  var v%u = i.v%u;\n", r, r);
    }
    for (uint32_t r = 0; r < 32; r++) if (v.used_temp[r]) put(&b, "  var r%u = vec4<f32>();\n", r);
    if (v.uses_a0) put(&b, "  var a0 = vec4<i32>();\n");
    put(&b, "  var oPos = vec4<f32>(0.0, 0.0, 0.0, 1.0); var oFog = vec4<f32>(); var oPts = vec4<f32>();\n");
    if (v.major < 3) {
        put(&b, "  var oD0 = vec4<f32>(1.0); var oD1 = vec4<f32>();\n");
        for (int i = 0; i < 8; i++) put(&b, "  var oT%d = vec4<f32>(0.0, 0.0, 0.0, 1.0);\n", i);
    } else {
        for (int i = 0; i < 16; i++) if (v.out[i].used) put(&b, "  var o%d = vec4<f32>(0.0, 0.0, 0.0, 1.0);\n", i);
    }
    emit(&b, &v);
    put(&b, "  var o: VO;\n");
    int pos_reg = -1;
    if (v.major >= 3) for (int i = 0; i < 16; i++) if (v.out[i].used && (v.out[i].usage == U_POSITION || v.out[i].usage == U_POSITIONT) && v.out[i].index == 0) pos_reg = i;
    if (v.major >= 3 && pos_reg < 0) fail(&b, "vertex shader writes no position");
    if (v.major >= 3) put(&b, "  oPos = o%d;\n", pos_reg < 0 ? 0 : pos_reg);
    /* Direct3D 9 samples pixels at integer coordinates: half a pixel right and down of WebGPU's */
    put(&b, "  o.pos = vec4<f32>(oPos.x + oPos.w / m.vp.z, oPos.y - oPos.w / m.vp.w, oPos.z, oPos.w);\n");
    for (uint32_t i = 0; i < nlink; i++) {
        char from[96] = "";
        if (v.major < 3) {
            if (link[i].usage == U_COLOR && link[i].index < 2) snprintf(from, sizeof from, "clamp(oD%u, vec4<f32>(0.0), vec4<f32>(1.0))", link[i].index);
            else if (link[i].usage == U_TEXCOORD && link[i].index < 8) snprintf(from, sizeof from, "oT%u", link[i].index);
            else if (link[i].usage == U_FOG) snprintf(from, sizeof from, "oFog");
        } else {
            for (int r = 0; r < 16; r++)
                if (v.out[r].used && v.out[r].usage == link[i].usage && v.out[r].index == link[i].index) snprintf(from, sizeof from, "o%d", r);
        }
        if (!from[0]) snprintf(from, sizeof from, link[i].usage == U_COLOR ? "vec4<f32>(1.0)" : "vec4<f32>()");
        put(&b, "  o.l%u = %s;\n", i, from);
    }
    put(&b, "  return o;\n}\n");

    /* ---- pixel stage */
    put(&b, "@fragment fn fs(i: VO) -> @location(0) vec4<f32> {\n  var kill = false;\n");
    for (uint32_t r = 0; r < 32; r++) if (f.used_temp[r]) put(&b, "  var r%u = vec4<f32>();\n", r);
    if (f.major < 3) {
        for (int k = 0; k < 2; k++) if (f_color[k] >= 0) put(&b, "  var v%d = i.l%d;\n", k, f_color[k]);
        for (int k = 0; k < 8; k++)
            if (f_tex[k] >= 0) put(&b, "  let tc%d = i.l%d;\n  var t%d = tc%d;\n", k, f_tex[k], k, k);
    } else {
        for (int k = 0; k < 16; k++) if (f_in[k] >= 0) put(&b, "  var v%d = i.l%d;\n", k, f_in[k]);
    }
    if (f.uses_vpos) put(&b, "  var vPos = vec4<f32>(i.pos.xy, 0.0, 0.0);\n");
    put(&b, "  var oC0 = vec4<f32>(); var oC1 = vec4<f32>(); var oC2 = vec4<f32>(); var oC3 = vec4<f32>(); var oDepth = vec4<f32>();\n");
    emit(&b, &f);
    put(&b, "  let col = %s;\n", f.major < 2 ? "select(vec4<f32>(0.0), clamp(r0, vec4<f32>(0.0), vec4<f32>(1.0)), r0 == r0)" : "select(vec4<f32>(0.0), oC0, oC0 == oC0)");
    if (f.major < 2 && !f.used_temp[0]) fail(&b, "pixel shader writes no colour");
    put(&b, "  let af = u32(m.misc.y); let ar = m.misc.x;\n"
            "  var apass = true;\n"
            "  switch af {\n"
            "    case 1u { apass = false; } case 2u { apass = col.a < ar; } case 3u { apass = col.a == ar; }\n"
            "    case 4u { apass = col.a <= ar; } case 5u { apass = col.a > ar; } case 6u { apass = col.a != ar; }\n"
            "    case 7u { apass = col.a >= ar; } default { }\n"
            "  }\n"
            "  if (kill || !apass) { discard; }\n"
            "  return col;\n}\n");

    for (uint32_t i = 0; i < 16; i++) {
        if (!f.samp_used[i]) continue;
        if (i >= SM9_SAMPLERS) { fail(&b, "pixel shader uses sampler s%u", i); break; }
        info->samp_dim[i] = f.samp_dim[i] ? f.samp_dim[i] : 2;
        info->nsamp = i + 1;
    }
    for (uint32_t i = 0; i < 16; i++) if (v.samp_used[i]) fail(&b, "vertex texture");
    info->vs_consts = v.relative_const ? 256 : v.max_const;
    info->ps_consts = f.relative_const ? 224 : f.max_const;

done:
    free(v.ins); free(f.ins);
    if (b.failed) {
        if (why && why_n) snprintf(why, why_n, "%s", b.why);
        free(b.s);
        return NULL;
    }
    return b.s;
}


/* Whether one shader decodes and translates (its partner and the vertex layout are checked at draw time). */
int sm9_shader_ok(const uint32_t *code, uint32_t n, char *why, size_t why_n) {
    Buf b = { 0 };
    Prog p;
    memset(&p, 0, sizeof p);
    put(&b, "");
    if (decode(&p, code, n, &b)) {
        if (!p.pixel) for (int r = 0; r < 16; r++) if (p.in[r].used == 2) fail(&b, "vertex shader input v%d has no dcl", r);
        emit(&b, &p);
        for (uint32_t i = 0; i < 16; i++) if (p.samp_used[i] && (i >= SM9_SAMPLERS || !p.pixel)) fail(&b, "sampler s%u", i);
    }
    int ok = !b.failed;
    if (!ok && why && why_n) snprintf(why, why_n, "%s", b.why);
    free(p.ins); free(b.s);
    return ok;
}

#ifdef SM9_TEST
/* sm9test VS.bin PS.bin: prints the WGSL for a shader pair, with a declaration made up from the vertex
 * shader's own dcl list (FLOAT4 everywhere). */
static uint32_t *load(const char *path, uint32_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END); long size = ftell(f); fseek(f, 0, SEEK_SET);
    uint32_t *t = malloc((size_t)size + 4);
    *n = (uint32_t)(fread(t, 4, (size_t)size / 4, f));
    fclose(f);
    return t;
}
int main(int argc, char **argv) {
    if (argc < 3) return 2;
    uint32_t nv, np, *v = load(argv[1], &nv), *p = load(argv[2], &np);
    Sm9Elem decl[16]; uint32_t nd = 0;
    Prog tmp; Buf b = { 0 };
    memset(&tmp, 0, sizeof tmp); put(&b, "");
    decode(&tmp, v, nv, &b);
    for (int r = 0; r < 16; r++)
        if (tmp.in[r].used == 1) { decl[nd].usage = tmp.in[r].usage; decl[nd].usage_index = tmp.in[r].index; decl[nd].stream = 0; decl[nd].type = 3; decl[nd].offset = (uint16_t)(16 * nd); nd++; }
    Sm9Info info; char why[128] = "";
    char *w = sm9_to_wgsl(v, nv, p, np, decl, nd, &info, why, sizeof why);
    if (!w) { fprintf(stderr, "FAILED: %s\n", why); return 1; }
    fputs(w, stdout);
    return 0;
}
#endif
