/* ID3DXEffect (d3dx9_27) for compiled effects: parameters, techniques and passes, and applying a pass.
 *
 * A pass is a list of states. Applying it sets render, texture-stage and sampler states, creates and binds the
 * pass's shaders, and loads the shaders' constants from the effect's parameters: directly, through each
 * shader's constant table (CTAB), and through its preshader (PRES: a small program the compiler hoists out of
 * the shader that computes constants from parameters on the CPU). State values can be expressions too, stored
 * as the same preshader bytecode. Everything is sent to the game's state manager when it set one (the game
 * caches device state behind it), otherwise to the device, by calling their methods like D3DX does.
 *
 * Parameters marked shared live in the effect pool: one value per name for every effect created with it. */
#ifdef RC_BRIAN_LARA
#include "com.h"

#include <math.h>

#define EFFECT_TAG 0xfeff0901u
#define S_FALSE 1u
#define INVALID_DATA 0x88760b59u
#define INVALIDCALL 0x8876086cu
#define MAX_PARAMS 192
#define MAX_TECHS 32

static int g_fx_log = -1;
#define FXLOG(...) do { if (g_fx_log) fprintf(stderr, __VA_ARGS__); } while (0)

/* ------------------------------------------------------------------ preshaders */

enum { TAB_LIT = 1, TAB_IN = 2, TAB_OUT = 4, TAB_TEMP = 7 };
typedef struct { uint8_t indexed; uint8_t table, itable; uint32_t offset, ioffset; } POpnd;
typedef struct { uint16_t op, n; uint8_t scalar, nin; POpnd o[4]; } PIns;
/* one constant-table entry: which parameter fills which registers, and how */
typedef struct { int param; uint16_t regset, reg, count, cls, rows, cols, elements; } CEntry;
typedef struct {
    CEntry *in; uint32_t nin;
    float *lit; uint32_t nlit;
    PIns *ins; uint32_t nins;
    uint32_t in_size, temp_size, out_size;   /* floats */
    uint32_t out_base, out_count;            /* PRSI: output register k goes to shader constant out_base + k */
} Pres;

typedef struct Effect Effect;
static int param_by_name(Effect *e, const char *name);

/* the comment chunks of a token stream (shader or preshader): returns the data of the chunk with `tag` */
static const uint32_t *find_comment(const uint32_t *t, uint32_t n, uint32_t tag, uint32_t *len) {
    for (uint32_t i = 1; i < n;) {
        uint32_t tok = t[i];
        if ((tok & 0xffff) != 0xfffe) return NULL;
        uint32_t size = (tok >> 16) & 0x7fff;
        if (i + 1 + size > n || !size) return NULL;
        if (t[i + 1] == tag) { *len = size - 1; return t + i + 2; }
        i += 1 + size;
    }
    return NULL;
}

static int parse_ctab(Effect *e, const uint32_t *ct, uint32_t words, CEntry **out, uint32_t *nout) {
    const uint8_t *base = (const uint8_t *)ct;
    uint32_t bytes = words * 4;
    if (bytes < 28 || ct[0] != 28) return 0;
    uint32_t count = ct[3], info = ct[4];
    if (info > bytes || count > (bytes - info) / 20) return 0;
    CEntry *list = calloc(count ? count : 1, sizeof *list);
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *ci = base + info + 20 * i;
        uint32_t name, typeinfo;
        uint16_t regset, reg, regcount;
        memcpy(&name, ci, 4); memcpy(&regset, ci + 4, 2); memcpy(&reg, ci + 6, 2); memcpy(&regcount, ci + 8, 2);
        memcpy(&typeinfo, ci + 12, 4);
        CEntry *c = &list[i];
        c->regset = regset; c->reg = reg; c->count = regcount;
        c->param = name < bytes ? param_by_name(e, (const char *)base + name) : -1;
        if (c->param < 0 && name < bytes) FXLOG("[d3dx9] constant %s has no parameter\n", (const char *)base + name);
        if (typeinfo + 16 <= bytes) {
            uint16_t v[6];
            memcpy(v, base + typeinfo, 12);
            c->cls = v[0]; c->rows = v[2]; c->cols = v[3]; c->elements = v[4];
        }
    }
    *out = list; *nout = count;
    return 1;
}

static Pres *parse_pres(Effect *e, const uint32_t *t, uint32_t n) {
    if (n < 2 || (t[0] >> 16) != 0x4658) return NULL;
    uint32_t len;
    Pres *p = calloc(1, sizeof *p);
    const uint32_t *ct = find_comment(t, n, 0x42415443u /* CTAB */, &len);
    if (ct && !parse_ctab(e, ct, len, &p->in, &p->nin)) { free(p); return NULL; }
    for (uint32_t i = 0; i < p->nin; i++) {
        uint32_t top = 4u * (p->in[i].reg + p->in[i].count);
        if (top > p->in_size) p->in_size = top;
    }
    const uint32_t *lit = find_comment(t, n, 0x54494c43u /* CLIT */, &len);
    if (lit && len >= 1 && lit[0] <= (len - 1) / 2) {
        p->nlit = lit[0];
        p->lit = calloc(p->nlit + 1, sizeof *p->lit);
        for (uint32_t i = 0; i < p->nlit; i++) { double d; memcpy(&d, lit + 1 + 2 * i, 8); p->lit[i] = (float)d; }
    }
    const uint32_t *fx = find_comment(t, n, 0x434c5846u /* FXLC */, &len);
    if (!fx || !len) { free(p->in); free(p->lit); free(p); return NULL; }
    uint32_t count = fx[0], k = 1;
    p->ins = calloc(count ? count : 1, sizeof *p->ins);
    for (uint32_t i = 0; i < count; i++) {
        if (k + 2 > len) goto bad;
        PIns *in = &p->ins[p->nins++];
        uint32_t tok = fx[k++];
        in->op = (uint16_t)((tok >> 20) & 0x7ff); in->n = (uint16_t)(tok & 0xffff); in->scalar = tok >> 31;
        in->nin = (uint8_t)fx[k++];
        if (in->nin > 3) goto bad;
        for (uint32_t q = 0; q <= in->nin; q++) {
            POpnd *o = &in->o[q];
            if (k + 3 > len) goto bad;
            o->indexed = (uint8_t)fx[k++];
            if (o->indexed) { if (k + 4 > len) goto bad; o->itable = (uint8_t)fx[k++]; o->ioffset = fx[k++]; }
            o->table = (uint8_t)fx[k++]; o->offset = fx[k++];
            uint32_t top = o->offset + (in->scalar && q == 0 ? 1 : in->n);
            if (o->table == TAB_TEMP && top > p->temp_size) p->temp_size = top;
            if (o->table == TAB_OUT && top > p->out_size) p->out_size = top;
            if (o->table == TAB_IN && top > p->in_size) p->in_size = top;
        }
    }
    const uint32_t *prsi = find_comment(t, n, 0x49535250u /* PRSI */, &len);
    if (prsi && len >= 4) { p->out_base = prsi[0]; p->out_count = prsi[3]; }
    else p->out_count = (p->out_size + 3) / 4;
    return p;
bad:
    FXLOG("[d3dx9] preshader instruction stream is malformed\n");
    free(p->in); free(p->lit); free(p->ins); free(p);
    return NULL;
}

/* ------------------------------------------------------------------ effect data */

typedef struct { uint32_t op, idx, type, value; int res; } FxState;   /* res: resource index or -1 */
typedef struct {
    uint32_t record;                 /* guest address of the parameter record: the handle */
    const char *name, *semantic;
    uint32_t type, cls, rows, cols, elements, flags;
    uint32_t size;                   /* numeric: bytes of the value */
    uint8_t *value;                  /* numeric: the value (shared parameters point into the pool) */
    uint32_t *texture;               /* texture parameters: the bound texture (guest object) */
    uint32_t object;                 /* shader / string parameters: object id */
    FxState *states; uint32_t nstates;   /* sampler parameters */
    uint32_t index;
} Param;
typedef struct { uint32_t record; const char *name; FxState *states; uint32_t nstates; uint32_t tech, index; } Pass;
typedef struct { uint32_t record; const char *name; Pass *passes; uint32_t npasses; int valid; } Tech;
typedef struct { uint32_t tech, pass, elem, state, usage; uint32_t data, size; void *parsed; } Res;
typedef struct { uint32_t data, size; } Obj;

/* a shader the effect created: its device object, constant table and preshader */
typedef struct {
    uint32_t object;                 /* IDirect3D(Vertex|Pixel)Shader9 */
    int pixel;
    CEntry *ct; uint32_t nct;
    Pres *pres;
} FxShader;

struct Effect {
    uint32_t blob, size, device, pool, state_manager;
    Param params[MAX_PARAMS]; uint32_t nparams;
    Tech techs[MAX_TECHS]; uint32_t ntechs;
    Res *res; uint32_t nres;
    Obj *objs; uint32_t nobjs;
    FxShader **shaders;              /* by object id */
    uint32_t active_technique;
    int in_pass; uint32_t cur_pass;  /* pass record during BeginPass..EndPass */
    FxShader *cur_vs, *cur_ps;
};

/* shared parameters, by name */
typedef struct SharedValue { char *name; uint32_t size; uint8_t *value; uint32_t texture; struct SharedValue *next; } SharedValue;
static SharedValue *g_shared;
static SharedValue *shared_value(const char *name, uint32_t size, const uint8_t *init) {
    for (SharedValue *s = g_shared; s; s = s->next)
        if (!strcmp(s->name, name)) {
            if (s->size < size) { s->value = realloc(s->value, size); memset(s->value + s->size, 0, size - s->size); s->size = size; }
            return s;
        }
    SharedValue *s = calloc(1, sizeof *s);
    s->name = strdup(name); s->size = size; s->value = calloc(1, size ? size : 4);
    if (init && size) memcpy(s->value, init, size);
    s->next = g_shared; g_shared = s;
    return s;
}

static const char *fx_string(Effect *e, uint32_t offset) {
    if (offset > e->size - 4) return "";
    uint32_t n = R32(e->blob + offset);
    if (!n || n > e->size - offset - 4) return "";
    return (const char *)HP(e->blob + offset + 4);
}

static int param_by_name(Effect *e, const char *name) {
    for (uint32_t i = 0; i < e->nparams; i++) if (!strcmp(e->params[i].name, name)) return (int)i;
    return -1;
}

/* a D3DXHANDLE: a parameter record, an element handle made by GetParameterElement, or a name */
#define ELEMENT_HANDLE 0xe0000000u
static Param *param_of(Effect *e, uint32_t handle, uint32_t *element) {
    if (element) *element = 0xffffffffu;
    if (!handle) return NULL;
    if ((handle & 0xf0000000u) == ELEMENT_HANDLE) {
        uint32_t i = (handle >> 16) & 0xfff, el = handle & 0xffff;
        if (i < e->nparams) { if (element) *element = el; return &e->params[i]; }
        return NULL;
    }
    for (uint32_t i = 0; i < e->nparams; i++) if (e->params[i].record == handle) return &e->params[i];
    if (handle < 0x10000 || handle >= (uint32_t)GUEST_VALLOC_HI) return NULL;
    const char *name = GSTR(handle);
    for (uint32_t i = 0; i < e->nparams; i++) if (!strcmp(e->params[i].name, name)) return &e->params[i];
    return NULL;
}
static Tech *tech_of(Effect *e, uint32_t handle) {
    for (uint32_t i = 0; i < e->ntechs; i++) if (e->techs[i].record == handle) return &e->techs[i];
    if (handle < 0x10000 || handle >= (uint32_t)GUEST_VALLOC_HI) return NULL;
    const char *name = GSTR(handle);
    for (uint32_t i = 0; i < e->ntechs; i++) if (!strcmp(e->techs[i].name, name)) return &e->techs[i];
    return NULL;
}
static Pass *pass_of(Effect *e, uint32_t handle) {
    for (uint32_t i = 0; i < e->ntechs; i++)
        for (uint32_t k = 0; k < e->techs[i].npasses; k++) if (e->techs[i].passes[k].record == handle) return &e->techs[i].passes[k];
    return NULL;
}

/* ------------------------------------------------------------------ parsing */

static int take(uint32_t *cursor, uint32_t size, uint32_t bytes) {
    if (*cursor > size || bytes > size - *cursor) return 0;
    *cursor += bytes;
    return 1;
}

static FxState *read_states(Effect *e, uint32_t at, uint32_t n) {
    FxState *s = calloc(n ? n : 1, sizeof *s);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t a = e->blob + at + 16 * i;
        s[i].op = R32(a); s[i].idx = R32(a + 4);
        uint32_t td = R32(a + 8), val = R32(a + 12);
        s[i].type = td <= e->size - 4 ? R32(e->blob + td) : 0;
        s[i].value = val <= e->size - 4 ? R32(e->blob + val) : 0;
        s[i].res = -1;
    }
    return s;
}

static int parse_effect(Effect *e) {
    uint32_t size = e->size, cur = R32(e->blob - 4);
    if (!take(&cur, size, 16)) return 0;
    uint32_t h = e->blob + cur - 16;
    uint32_t np = R32(h), nt = R32(h + 4);
    if (np > MAX_PARAMS || nt > MAX_TECHS) return 0;
    for (uint32_t i = 0; i < np; i++) {
        if (!take(&cur, size, 16)) return 0;
        uint32_t r = e->blob + cur - 16, td = R32(r), val = R32(r + 4), ann = R32(r + 12);
        Param *p = &e->params[e->nparams++];
        p->record = r; p->flags = R32(r + 8); p->index = i;
        if (td > size - 28) return 0;
        uint32_t t = e->blob + td;
        p->type = R32(t); p->cls = R32(t + 4);
        p->name = fx_string(e, R32(t + 8)); p->semantic = fx_string(e, R32(t + 12));
        p->elements = R32(t + 16);
        uint32_t count = p->elements ? p->elements : 1;
        if (p->cls <= 3) {
            uint32_t a = R32(t + 20), b = R32(t + 24);
            if (p->cls <= 1) { p->cols = a; p->rows = b; } else { p->rows = a; p->cols = b; }
            if (!p->rows || p->rows > 4 || !p->cols || p->cols > 4 || count > 4096) return 0;
            p->size = 4 * p->rows * p->cols * count;
            if (val > size || p->size > size - val) return 0;
            uint8_t *v = HP(e->blob + val);
            if ((p->flags & 1) && e->pool) p->value = shared_value(p->name, p->size, v)->value;
            else { p->value = malloc(p->size); memcpy(p->value, v, p->size); }
        } else if (p->cls == 4) {
            if (val > size - 4) return 0;
            if (p->type >= 10 && p->type <= 14) {   /* samplers: a state list */
                uint32_t n = R32(e->blob + val);
                if (n > 64 || 16 * n > size - val - 4) return 0;
                p->states = read_states(e, val + 4, n); p->nstates = n;
            } else {
                p->object = R32(e->blob + val);
                if (p->type >= 5 && p->type <= 9) {   /* textures */
                    if ((p->flags & 1) && e->pool) p->texture = &shared_value(p->name, 4, NULL)->texture;
                    else p->texture = calloc(1, 4);
                }
            }
        }
        if (!take(&cur, size, 8 * ann)) return 0;
    }
    for (uint32_t i = 0; i < nt; i++) {
        if (!take(&cur, size, 12)) return 0;
        uint32_t r = e->blob + cur - 12;
        Tech *t = &e->techs[e->ntechs++];
        t->record = r; t->name = fx_string(e, R32(r));
        uint32_t ann = R32(r + 4), passes = R32(r + 8);
        if (!take(&cur, size, 8 * ann) || passes > 16) return 0;
        t->passes = calloc(passes ? passes : 1, sizeof *t->passes); t->npasses = passes;
        for (uint32_t k = 0; k < passes; k++) {
            if (!take(&cur, size, 12)) return 0;
            uint32_t pr = e->blob + cur - 12;
            Pass *p = &t->passes[k];
            p->record = pr; p->name = fx_string(e, R32(pr)); p->tech = i; p->index = k;
            uint32_t pann = R32(pr + 4), ns = R32(pr + 8);
            if (!take(&cur, size, 8 * pann)) return 0;
            uint32_t at = cur;
            if (ns > 256 || !take(&cur, size, 16 * ns)) return 0;
            p->states = read_states(e, at, ns); p->nstates = ns;
        }
    }
    if (!take(&cur, size, 8)) return 0;
    uint32_t nstr = R32(e->blob + cur - 8), nres = R32(e->blob + cur - 4);
    e->nobjs = 1024;
    e->objs = calloc(e->nobjs, sizeof *e->objs);
    e->shaders = calloc(e->nobjs, sizeof *e->shaders);
    for (uint32_t i = 0; i < nstr; i++) {
        if (!take(&cur, size, 8)) return 0;
        uint32_t id = R32(e->blob + cur - 8), len = R32(e->blob + cur - 4);
        uint32_t at = cur;
        if (!take(&cur, size, (len + 3) & ~3u)) return 0;
        if (id < e->nobjs) { e->objs[id].data = e->blob + at; e->objs[id].size = len; }
    }
    e->res = calloc(nres ? nres : 1, sizeof *e->res);
    for (uint32_t i = 0; i < nres; i++) {
        if (!take(&cur, size, 24)) return 0;
        uint32_t r = e->blob + cur - 24;
        Res *x = &e->res[e->nres++];
        x->tech = R32(r); x->pass = R32(r + 4); x->elem = R32(r + 8); x->state = R32(r + 12); x->usage = R32(r + 16);
        x->size = R32(r + 20); x->data = e->blob + cur;
        if (!take(&cur, size, (x->size + 3) & ~3u)) return 0;
        /* attach to its state */
        FxState *s = NULL;
        if (x->tech == 0xffffffffu) {
            if (x->pass < e->nparams && x->state < e->params[x->pass].nstates) s = &e->params[x->pass].states[x->state];
        } else if (x->tech < e->ntechs && x->pass < e->techs[x->tech].npasses && x->state < e->techs[x->tech].passes[x->pass].nstates)
            s = &e->techs[x->tech].passes[x->pass].states[x->state];
        if (s) s->res = (int)i;
    }
    return 1;
}

/* ------------------------------------------------------------------ calling the state manager / device */

/* ID3DXEffectStateManager and IDirect3DDevice9 vtable slots */
enum { M_RS, M_TEX, M_TSS, M_SAMP, M_VS, M_VSC, M_PS, M_PSC, M_COUNT };
static const uint8_t SM_SLOT[M_COUNT] = { 7, 8, 9, 10, 13, 14, 17, 18 };
static const uint8_t DEV_SLOT[M_COUNT] = { 57, 65, 67, 69, 92, 94, 107, 109 };
static uint32_t g_scratch;   /* guest buffer for constant data and out-pointers */

static void target_call(CPU *c, Effect *e, int method, int nargs, uint32_t a1, uint32_t a2, uint32_t a3) {
    uint32_t obj = e->state_manager ? e->state_manager : e->device;
    uint32_t slot = e->state_manager ? SM_SLOT[method] : DEV_SLOT[method];
    uint32_t args[4] = { obj, a1, a2, a3 };
    guest_stdcall(c, R32(R32(obj) + 4 * slot), nargs + 1, args);
}

static uint32_t device_call(CPU *c, Effect *e, uint32_t slot, uint32_t a1, uint32_t a2) {
    uint32_t args[3] = { e->device, a1, a2 };
    return guest_stdcall(c, R32(R32(e->device) + 4 * slot), 3, args);
}

/* ------------------------------------------------------------------ preshader evaluation */

static float reg_read(const Pres *p, float *tab[8], const POpnd *o, uint32_t k) {
    uint32_t off = o->offset + k;
    if (o->indexed && tab[o->itable]) off += 4u * (uint32_t)(int32_t)floorf(tab[o->itable][o->ioffset]);
    switch (o->table) {
    case TAB_LIT: return off < p->nlit ? p->lit[off] : 0.f;
    case TAB_IN: return off < p->in_size ? tab[TAB_IN][off] : 0.f;
    case TAB_TEMP: return off < p->temp_size ? tab[TAB_TEMP][off] : 0.f;
    case TAB_OUT: return off < p->out_size ? tab[TAB_OUT][off] : 0.f;
    }
    return 0.f;
}

/* the value of parameter `pi` as floats for constant entry `ce`, register by register (4 floats each) */
static void fill_registers(Effect *e, const CEntry *ce, float *dst, uint32_t nregs) {
    memset(dst, 0, 16 * nregs);
    if (ce->param < 0) return;
    Param *p = &e->params[ce->param];
    if (!p->value || ce->regset == 3) return;
    uint32_t rows = p->rows, cols = p->cols, count = p->elements ? p->elements : 1;
    int as_int = p->type == 1 || p->type == 2;
    uint32_t r = 0;
    for (uint32_t el = 0; el < count && r < nregs; el++) {
        const uint8_t *v = p->value + 4 * rows * cols * el;
#define VAL(i) (as_int ? (float)(int32_t)(v[4 * (i)] | v[4 * (i) + 1] << 8 | v[4 * (i) + 2] << 16 | (uint32_t)v[4 * (i) + 3] << 24) \
                       : ((const float *)(const void *)v)[i])
        if (ce->cls == 3 && p->cls >= 2) {          /* column-major: one register per column */
            for (uint32_t col = 0; col < cols && r < nregs; col++, r++)
                for (uint32_t row = 0; row < rows; row++) dst[4 * r + row] = VAL(row * cols + col);
        } else if (p->cls >= 2) {                    /* row-major: one register per row */
            for (uint32_t row = 0; row < rows && r < nregs; row++, r++)
                for (uint32_t col = 0; col < cols; col++) dst[4 * r + col] = VAL(row * cols + col);
        } else {
            for (uint32_t col = 0; col < cols; col++) dst[4 * r + col] = VAL(col);
            r++;
        }
#undef VAL
    }
}

/* runs a preshader; returns its output table (out_count registers), owned by the caller */
static float *run_pres(Effect *e, const Pres *p) {
    float *tab[8] = { 0 };
    tab[TAB_IN] = calloc(p->in_size + 4, 4);
    tab[TAB_TEMP] = calloc(p->temp_size + 4, 4);
    /* output offsets are shader constant registers (component offsets), not positions within PRSI's range */
    uint32_t regs_needed = p->out_base + p->out_count, by_size = (p->out_size + 3) / 4;
    uint32_t out_floats = 4 * (regs_needed > by_size ? regs_needed : by_size);
    tab[TAB_OUT] = calloc(out_floats + 4, 4);
    for (uint32_t i = 0; i < p->nin; i++) {
        const CEntry *ce = &p->in[i];
        if (ce->regset > 2) continue;
        fill_registers(e, ce, tab[TAB_IN] + 4 * ce->reg, ce->count);
    }
    static uint32_t told[0x800 / 32];
    for (uint32_t i = 0; i < p->nins; i++) {
        const PIns *in = &p->ins[i];
        float r[4] = { 0 };
        uint32_t n = in->n > 4 ? 4 : in->n;
        float a[3][4];
        for (uint32_t q = 0; q < in->nin; q++)
            for (uint32_t k = 0; k < n; k++) a[q][k] = reg_read(p, tab, &in->o[q], in->scalar && q == 0 ? 0 : k);
        int dot = 0;
        for (uint32_t k = 0; k < n; k++) {
            float x = a[0][k], y = in->nin > 1 ? a[1][k] : 0.f, z = in->nin > 2 ? a[2][k] : 0.f;
            switch (in->op) {
            case 0x100: r[k] = x; break;
            case 0x101: r[k] = -x; break;
            case 0x103: r[k] = x == 0.f ? 3.4e38f : 1.f / x; break;
            case 0x104: r[k] = x - floorf(x); break;
            case 0x105: r[k] = exp2f(x); break;
            case 0x106: r[k] = x == 0.f ? -INFINITY : log2f(fabsf(x)); break;
            case 0x107: r[k] = x == 0.f ? 3.4e38f : 1.f / sqrtf(fabsf(x)); break;
            case 0x108: r[k] = sinf(x); break;
            case 0x109: r[k] = cosf(x); break;
            case 0x10a: r[k] = asinf(x); break;
            case 0x10b: r[k] = acosf(x); break;
            case 0x10c: r[k] = atanf(x); break;
            case 0x200: r[k] = x < y ? x : y; break;
            case 0x201: r[k] = x > y ? x : y; break;
            case 0x202: r[k] = x < y ? 1.f : 0.f; break;
            case 0x203: r[k] = x >= y ? 1.f : 0.f; break;
            case 0x204: r[k] = x + y; break;
            case 0x205: r[k] = x * y; break;
            case 0x206: r[k] = atan2f(x, y); break;
            case 0x208: r[k] = y == 0.f ? INFINITY : x / y; break;
            case 0x300: r[k] = x >= 0.f ? y : z; break;
            case 0x301: r[k] = x != 0.f ? y : z; break;
            case 0x500: dot = 1; r[0] += x * y; break;
            default:
                if (!(told[in->op / 32] & (1u << (in->op % 32)))) {
                    told[in->op / 32] |= 1u << (in->op % 32);
                    fprintf(stderr, "[d3dx9] preshader opcode %#x is not implemented\n", in->op);
                }
            }
        }
        const POpnd *o = &in->o[in->nin];
        float *t = tab[o->table];
        uint32_t lim = o->table == TAB_OUT ? out_floats : o->table == TAB_TEMP ? p->temp_size : 0;
        for (uint32_t k = 0; k < (dot ? 1u : n); k++)
            if (t && o->offset + k < lim) t[o->offset + k] = r[k];
    }
    free(tab[TAB_IN]); free(tab[TAB_TEMP]);
    return tab[TAB_OUT];
}

/* a state's value: its literal, or its expression's result */
static uint32_t state_value(Effect *e, FxState *s) {
    if (s->res < 0) return s->value;
    Res *r = &e->res[s->res];
    if (r->usage != 0) return s->value;
    if (!r->parsed) {
        r->parsed = parse_pres(e, (const uint32_t *)HP(r->data), r->size / 4);
        if (!r->parsed) { fprintf(stderr, "[d3dx9] state %u expression not understood\n", s->op); r->usage = 99; return s->value; }
    }
    float *out = run_pres(e, r->parsed);
    float f = out[0];
    free(out);
    if (s->type == 3) { uint32_t bits; memcpy(&bits, &f, 4); return bits; }   /* float state */
    return (uint32_t)(int32_t)f;
}

/* ------------------------------------------------------------------ shaders */

static FxShader *shader_object(CPU *c, Effect *e, uint32_t id, int pixel) {
    if (!id || id >= e->nobjs || !e->objs[id].data) return NULL;
    if (e->shaders[id]) return e->shaders[id];
    Obj *o = &e->objs[id];
    const uint32_t *t = (const uint32_t *)HP(o->data);
    uint32_t n = o->size / 4;
    if (n < 2 || (t[0] >> 16) != (pixel ? 0xffffu : 0xfffeu)) return NULL;
    FxShader *s = calloc(1, sizeof *s);
    s->pixel = pixel;
    uint32_t len;
    const uint32_t *ct = find_comment(t, n, 0x42415443u, &len);
    if (ct) parse_ctab(e, ct, len, &s->ct, &s->nct);
    const uint32_t *pres = find_comment(t, n, 0x53455250u /* PRES */, &len);
    if (pres && len > 1) {   /* a bare PRES tag marks a shader without one */
        s->pres = parse_pres(e, pres, len);
        if (!s->pres) fprintf(stderr, "[d3dx9] a shader's preshader was not understood\n");
    }
    W32(g_scratch, 0);
    uint32_t hr = device_call(c, e, pixel ? 106 : 91, o->data, g_scratch);   /* Create(Pixel|Vertex)Shader */
    s->object = hr == 0 ? R32(g_scratch) : 0;
    if (!s->object) fprintf(stderr, "[d3dx9] the device refused an effect shader (%08x)\n", hr);
    e->shaders[id] = s;
    return s;
}

/* the object id a shader or texture state refers to: its literal, or the parameter its name resource names */
static uint32_t state_object(Effect *e, FxState *s, Param **param) {
    if (param) *param = NULL;
    if (s->res >= 0) {
        Res *r = &e->res[s->res];
        if (r->usage == 1) {
            int pi = param_by_name(e, (const char *)HP(r->data));
            if (pi < 0) return 0;
            if (param) *param = &e->params[pi];
            return e->params[pi].object;
        }
        if (r->usage == 0) return 0x80000000u | (uint32_t)s->res;   /* code stored in the resource itself */
    }
    return s->value;
}

static FxShader *state_shader(CPU *c, Effect *e, FxState *s, int pixel) {
    uint32_t id = state_object(e, s, NULL);
    if (id & 0x80000000u) {   /* code in a resource: give it an object slot of its own */
        Res *r = &e->res[id & 0x7fffffffu];
        uint32_t slot = 512 + (id & 0x1ff);
        if (slot < e->nobjs && !e->objs[slot].data) { e->objs[slot].data = r->data; e->objs[slot].size = r->size; }
        id = slot;
    }
    return shader_object(c, e, id, pixel);
}

static void apply_sampler(CPU *c, Effect *e, Param *p, uint32_t stage) {
    if (!p || stage >= 16) return;
    for (uint32_t i = 0; i < p->nstates; i++) {
        FxState *s = &p->states[i];
        if (s->op == 164) {   /* Texture */
            Param *tp = NULL;
            uint32_t id = state_object(e, s, &tp);
            if (!tp) for (uint32_t k = 0; k < e->nparams; k++)
                if (e->params[k].texture && e->params[k].object == id) { tp = &e->params[k]; break; }
            target_call(c, e, M_TEX, 2, stage, tp && tp->texture ? *tp->texture : 0, 0);
        } else if (s->op >= 165 && s->op <= 177) {
            target_call(c, e, M_SAMP, 3, stage, s->op - 164, state_value(e, s));
        }
    }
}

static void load_constants(CPU *c, Effect *e, FxShader *s) {
    if (!s) return;
    float *regs = (float *)HP(g_scratch);
    for (uint32_t i = 0; i < s->nct; i++) {
        CEntry *ce = &s->ct[i];
        if (ce->regset == 3) {   /* sampler: the parameter's states go to the sampler register's stage */
            if (ce->param >= 0) {
                uint32_t stage = s->pixel ? ce->reg : 256 + ce->reg;
                if (stage < 16) apply_sampler(c, e, &e->params[ce->param], stage);
            }
            continue;
        }
        if (ce->regset != 2 || !ce->count) continue;   /* bool and int registers only drive flow control */
        uint32_t n = ce->count > 256 ? 256 : ce->count;
        fill_registers(e, ce, regs, n);
        target_call(c, e, s->pixel ? M_PSC : M_VSC, 3, ce->reg, g_scratch, n);
    }
    if (s->pres && s->pres->out_count) {
        float *out = run_pres(e, s->pres);
        uint32_t n = s->pres->out_count > 256 ? 256 : s->pres->out_count;
        memcpy(regs, out + 4 * s->pres->out_base, 16 * n);
        free(out);
        target_call(c, e, s->pixel ? M_PSC : M_VSC, 3, s->pres->out_base, g_scratch, n);
    }
}

/* render states by effect state index (D3DX's state table) */
static const uint8_t RS_OF[103] = {
    7, 8, 9, 14, 15, 16, 19, 20, 22, 23, 24, 25, 26, 27, 28, 29, 34, 35, 36, 37, 38, 48, 52, 53, 54, 55, 56, 57, 58, 59, 60,
    128, 129, 130, 131, 132, 133, 134, 135, 198, 199, 200, 201, 202, 203, 204, 205,
    136, 137, 139, 140, 141, 142, 143, 145, 146, 147, 148, 151, 152, 154, 155, 166, 156, 157, 158, 159, 160, 161, 162, 163, 165,
    167, 168, 170, 171, 172, 173, 174, 175, 176, 178, 179, 180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190, 191, 192, 193,
    194, 195, 206, 207, 208, 209,
};
static const uint8_t TSS_OF[18] = { 1, 26, 2, 3, 4, 27, 5, 6, 28, 7, 8, 9, 10, 11, 22, 23, 24, 32 };

static void apply_pass(CPU *c, Effect *e, Pass *p) {
    e->cur_vs = e->cur_ps = NULL;
    int set_vs = 0, set_ps = 0;
    static uint8_t told[256];
    for (uint32_t i = 0; i < p->nstates; i++) {
        FxState *s = &p->states[i];
        if (s->op < 103) target_call(c, e, M_RS, 2, RS_OF[s->op], state_value(e, s), 0);
        else if (s->op < 121) target_call(c, e, M_TSS, 3, s->idx, TSS_OF[s->op - 103], state_value(e, s));
        else if (s->op == 146 || s->op == 147) {
            int pixel = s->op == 147;
            FxShader *sh = state_shader(c, e, s, pixel);
            if (pixel) { e->cur_ps = sh; set_ps = 1; } else { e->cur_vs = sh; set_vs = 1; }
            target_call(c, e, pixel ? M_PS : M_VS, 1, sh ? sh->object : 0, 0, 0);
        } else if (s->op == 178) {
            Param *sp = NULL;
            state_object(e, s, &sp);
            apply_sampler(c, e, sp, s->idx);
        } else if (!told[s->op & 255]) {
            told[s->op & 255] = 1;
            fprintf(stderr, "[d3dx9] pass state %u is not applied\n", s->op);
        }
    }
    (void)set_vs; (void)set_ps;
    load_constants(c, e, e->cur_vs);
    load_constants(c, e, e->cur_ps);
}

/* ------------------------------------------------------------------ methods */

static void fx_GetDesc(CPU *c) {
    Effect *e = com_data(THIS);
    uint32_t out = ARG(1);
    if (!out) RET(2, INVALIDCALL);
    W32(out, 0); W32(out + 4, e->nparams); W32(out + 8, e->ntechs); W32(out + 12, 0);
    RET(2, S_OK);
}
static void fx_GetParameterDesc(CPU *c) {
    Effect *e = com_data(THIS);
    Param *p = param_of(e, ARG(1), NULL);
    uint32_t out = ARG(2);
    if (!p || !out) RET(3, INVALIDCALL);
    uint32_t name = p->record ? R32(e->blob + R32(p->record) + 8) : 0, sem = p->record ? R32(e->blob + R32(p->record) + 12) : 0;
    W32(out, name ? e->blob + name + 4 : 0);
    W32(out + 4, sem && R32(e->blob + sem) ? e->blob + sem + 4 : 0);
    W32(out + 8, p->cls); W32(out + 12, p->type);
    W32(out + 16, p->rows); W32(out + 20, p->cols); W32(out + 24, p->elements);
    W32(out + 28, R32(p->record + 12)); W32(out + 32, 0);
    W32(out + 36, p->flags); W32(out + 40, p->cls <= 3 ? p->size : 4);
    RET(3, S_OK);
}
static void fx_GetTechniqueDesc(CPU *c) {
    Effect *e = com_data(THIS);
    Tech *t = tech_of(e, ARG(1));
    if (!t || !ARG(2)) RET(3, INVALIDCALL);
    W32(ARG(2), e->blob + R32(t->record) + 4); W32(ARG(2) + 4, t->npasses); W32(ARG(2) + 8, R32(t->record + 4));
    RET(3, S_OK);
}
static void fx_GetPassDesc(CPU *c) {
    Effect *e = com_data(THIS);
    Pass *p = pass_of(e, ARG(1));
    uint32_t out = ARG(2);
    if (!p || !out) RET(3, INVALIDCALL);
    W32(out, e->blob + R32(p->record) + 4); W32(out + 4, R32(p->record + 4));
    uint32_t vs = 0, ps = 0;
    for (uint32_t i = 0; i < p->nstates; i++) {
        FxState *s = &p->states[i];
        if (s->op != 146 && s->op != 147) continue;
        uint32_t id = state_object(e, s, NULL);
        uint32_t code = (id & 0x80000000u) ? e->res[id & 0x7fffffffu].data : id < e->nobjs ? e->objs[id].data : 0;
        if (s->op == 146) vs = code; else ps = code;
    }
    W32(out + 8, vs); W32(out + 12, ps);
    RET(3, S_OK);
}
static void fx_GetParameter(CPU *c) {
    Effect *e = com_data(THIS);
    if (ARG(1)) RET(3, 0);   /* struct members: none in these effects */
    RET(3, ARG(2) < e->nparams ? e->params[ARG(2)].record : 0);
}
static void fx_GetParameterByName(CPU *c) {
    Effect *e = com_data(THIS);
    if (ARG(1) || !ARG(2)) RET(3, 0);
    int i = param_by_name(e, GSTR(ARG(2)));
    RET(3, i >= 0 ? e->params[i].record : 0);
}
static void fx_GetParameterBySemantic(CPU *c) {
    Effect *e = com_data(THIS);
    if (ARG(1) || !ARG(2)) RET(3, 0);
    for (uint32_t i = 0; i < e->nparams; i++) if (!strcasecmp(e->params[i].semantic, GSTR(ARG(2)))) RET(3, e->params[i].record);
    RET(3, 0);
}
static void fx_GetParameterElement(CPU *c) {
    Effect *e = com_data(THIS);
    Param *p = param_of(e, ARG(1), NULL);
    if (!p || ARG(2) >= (p->elements ? p->elements : 0) || ARG(2) > 0xffff) RET(3, 0);
    RET(3, ELEMENT_HANDLE | p->index << 16 | ARG(2));
}
static void fx_GetTechnique(CPU *c) {
    Effect *e = com_data(THIS);
    RET(2, ARG(1) < e->ntechs ? e->techs[ARG(1)].record : 0);
}
static void fx_GetTechniqueByName(CPU *c) {
    Effect *e = com_data(THIS);
    Tech *t = ARG(1) ? tech_of(e, ARG(1)) : NULL;
    RET(2, t ? t->record : 0);
}
static void fx_GetPass(CPU *c) {
    Effect *e = com_data(THIS);
    Tech *t = tech_of(e, ARG(1));
    RET(3, t && ARG(2) < t->npasses ? t->passes[ARG(2)].record : 0);
}
static void fx_GetPassByName(CPU *c) {
    Effect *e = com_data(THIS);
    Tech *t = tech_of(e, ARG(1));
    if (t && ARG(2)) for (uint32_t i = 0; i < t->npasses; i++) if (!strcmp(t->passes[i].name, GSTR(ARG(2)))) RET(3, t->passes[i].record);
    RET(3, 0);
}
static void fx_GetAnnotation(CPU *c) { RET(3, 0); }
static void fx_Null1(CPU *c) { RET(2, 0); }

/* values: `bytes` from guest memory at `src` into the parameter (or one element of it), as SetValue */
static uint32_t param_write(Effect *e, uint32_t handle, uint32_t src, uint32_t bytes, int from_host, const void *host) {
    uint32_t el;
    Param *p = param_of(e, handle, &el);
    if (!p) return INVALIDCALL;
    if (p->texture && bytes == 4) {   /* SetValue on a texture parameter */
        uint32_t t = from_host ? *(const uint32_t *)host : R32(src);
        ComObj *o = com_get(t);
        if (o) o->refs++;
        com_release(*p->texture);
        *p->texture = t;
        return S_OK;
    }
    if (!p->value) return INVALIDCALL;
    uint32_t start = el == 0xffffffffu ? 0 : 4 * p->rows * p->cols * el;
    uint32_t room = el == 0xffffffffu ? p->size : 4 * p->rows * p->cols;
    if (start >= p->size) return INVALIDCALL;
    if (bytes > room) bytes = room;
    if (from_host) memcpy(p->value + start, host, bytes); else memcpy(p->value + start, HP(src), bytes);
    return S_OK;
}
static uint32_t param_read(Effect *e, uint32_t handle, uint32_t dst, uint32_t bytes) {
    uint32_t el;
    Param *p = param_of(e, handle, &el);
    if (!p) return INVALIDCALL;
    if (p->texture) { if (bytes >= 4) { W32(dst, *p->texture); ComObj *o = com_get(*p->texture); if (o) o->refs++; } return S_OK; }
    if (!p->value) return INVALIDCALL;
    uint32_t start = el == 0xffffffffu ? 0 : 4 * p->rows * p->cols * el;
    uint32_t room = el == 0xffffffffu ? p->size : 4 * p->rows * p->cols;
    if (bytes > room) { memset(HP(dst), 0, bytes); bytes = room; }
    memcpy(HP(dst), p->value + start, bytes);
    return S_OK;
}
static void fx_SetValue(CPU *c) { RET(4, param_write(com_data(THIS), ARG(1), ARG(2), ARG(3), 0, NULL)); }
static void fx_GetValue(CPU *c) { RET(4, param_read(com_data(THIS), ARG(1), ARG(2), ARG(3))); }
static void fx_SetScalar(CPU *c) { uint32_t v = ARG(2); RET(3, param_write(com_data(THIS), ARG(1), 0, 4, 1, &v)); }
static void fx_GetScalar(CPU *c) { RET(3, param_read(com_data(THIS), ARG(1), ARG(2), 4)); }
static void fx_SetArray(CPU *c) { RET(4, param_write(com_data(THIS), ARG(1), ARG(2), 4 * ARG(3), 0, NULL)); }
static void fx_GetArray(CPU *c) { RET(4, param_read(com_data(THIS), ARG(1), ARG(2), 4 * ARG(3))); }
static void fx_SetVector(CPU *c) {
    Effect *e = com_data(THIS);
    Param *p = param_of(e, ARG(1), NULL);
    uint32_t n = p && p->cls <= 1 ? 4 * p->cols : 16;
    RET(3, param_write(e, ARG(1), ARG(2), n > 16 ? 16 : n, 0, NULL));
}
static void fx_GetVector(CPU *c) {
    Effect *e = com_data(THIS);
    Param *p = param_of(e, ARG(1), NULL);
    memset(HP(ARG(2)), 0, 16);
    uint32_t n = p && p->cls <= 1 ? 4 * p->cols : 16;
    RET(3, param_read(e, ARG(1), ARG(2), n > 16 ? 16 : n));
}
static void fx_SetVectorArray(CPU *c) {
    Effect *e = com_data(THIS);
    uint32_t el;
    Param *p = param_of(e, ARG(1), &el);
    if (!p || !p->value) RET(4, INVALIDCALL);
    uint32_t stride = 4 * p->rows * p->cols, cols = p->cols;
    for (uint32_t i = 0; i < ARG(3) && (i + 1) * stride <= p->size; i++) memcpy(p->value + i * stride, HP(ARG(2) + 16 * i), 4 * cols);
    RET(4, S_OK);
}
static void fx_GetVectorArray(CPU *c) {
    Effect *e = com_data(THIS);
    Param *p = param_of(e, ARG(1), NULL);
    if (!p || !p->value) RET(4, INVALIDCALL);
    uint32_t stride = 4 * p->rows * p->cols;
    for (uint32_t i = 0; i < ARG(3); i++) {
        memset(HP(ARG(2) + 16 * i), 0, 16);
        if ((i + 1) * stride <= p->size) memcpy(HP(ARG(2) + 16 * i), p->value + i * stride, 4 * p->cols);
    }
    RET(4, S_OK);
}
/* matrices: the guest passes D3DXMATRIX (4x4, row-major); the parameter keeps rows x cols */
static uint32_t matrix_set(Effect *e, uint32_t handle, const float *m, uint32_t index, int transpose) {
    uint32_t el;
    Param *p = param_of(e, handle, &el);
    if (!p || !p->value || p->cls < 2) return p && p->value ? param_write(e, handle, 0, 64 < p->size ? 64 : p->size, 1, m) : INVALIDCALL;
    uint32_t stride = 4 * p->rows * p->cols, at = (el == 0xffffffffu ? 0 : el) + index;
    if ((at + 1) * stride > p->size) return INVALIDCALL;
    float *v = (float *)(void *)(p->value + at * stride);
    for (uint32_t r = 0; r < p->rows; r++)
        for (uint32_t col = 0; col < p->cols; col++) v[r * p->cols + col] = transpose ? m[col * 4 + r] : m[r * 4 + col];
    return S_OK;
}
static uint32_t matrix_get(Effect *e, uint32_t handle, float *m, uint32_t index, int transpose) {
    uint32_t el;
    Param *p = param_of(e, handle, &el);
    memset(m, 0, 64);
    if (!p || !p->value || p->cls < 2) return INVALIDCALL;
    uint32_t stride = 4 * p->rows * p->cols, at = (el == 0xffffffffu ? 0 : el) + index;
    if ((at + 1) * stride > p->size) return INVALIDCALL;
    const float *v = (const float *)(const void *)(p->value + at * stride);
    for (uint32_t r = 0; r < p->rows; r++)
        for (uint32_t col = 0; col < p->cols; col++) { if (transpose) m[col * 4 + r] = v[r * p->cols + col]; else m[r * 4 + col] = v[r * p->cols + col]; }
    return S_OK;
}
static void fx_SetMatrix(CPU *c) { float m[16]; memcpy(m, HP(ARG(2)), 64); RET(3, matrix_set(com_data(THIS), ARG(1), m, 0, 0)); }
static void fx_GetMatrix(CPU *c) { float m[16]; uint32_t r = matrix_get(com_data(THIS), ARG(1), m, 0, 0); memcpy(HP(ARG(2)), m, 64); RET(3, r); }
static void fx_SetMatrixT(CPU *c) { float m[16]; memcpy(m, HP(ARG(2)), 64); RET(3, matrix_set(com_data(THIS), ARG(1), m, 0, 1)); }
static void fx_GetMatrixT(CPU *c) { float m[16]; uint32_t r = matrix_get(com_data(THIS), ARG(1), m, 0, 1); memcpy(HP(ARG(2)), m, 64); RET(3, r); }
static void matrix_array(CPU *c, int transpose, int pointers, int get) {
    Effect *e = com_data(THIS);
    uint32_t r = S_OK;
    for (uint32_t i = 0; i < ARG(3) && r == S_OK; i++) {
        uint32_t at = pointers ? R32(ARG(2) + 4 * i) : ARG(2) + 64 * i;
        float m[16];
        if (get) { r = matrix_get(e, ARG(1), m, i, transpose); memcpy(HP(at), m, 64); }
        else { memcpy(m, HP(at), 64); r = matrix_set(e, ARG(1), m, i, transpose); }
    }
    RET(4, r);
}
static void fx_SetMatrixArray(CPU *c) { matrix_array(c, 0, 0, 0); }
static void fx_GetMatrixArray(CPU *c) { matrix_array(c, 0, 0, 1); }
static void fx_SetMatrixPointerArray(CPU *c) { matrix_array(c, 0, 1, 0); }
static void fx_GetMatrixPointerArray(CPU *c) { matrix_array(c, 0, 1, 1); }
static void fx_SetMatrixTArray(CPU *c) { matrix_array(c, 1, 0, 0); }
static void fx_GetMatrixTArray(CPU *c) { matrix_array(c, 1, 0, 1); }
static void fx_SetMatrixTPointerArray(CPU *c) { matrix_array(c, 1, 1, 0); }
static void fx_GetMatrixTPointerArray(CPU *c) { matrix_array(c, 1, 1, 1); }
static void fx_SetString(CPU *c) { RET(3, S_OK); }
static void fx_GetString(CPU *c) { Effect *e = com_data(THIS); Param *p = param_of(e, ARG(1), NULL);
    uint32_t id = p ? p->object : 0;
    W32(ARG(2), id && id < e->nobjs ? e->objs[id].data : 0); RET(3, p ? S_OK : INVALIDCALL); }
static void fx_SetTexture(CPU *c) {
    Effect *e = com_data(THIS);
    Param *p = param_of(e, ARG(1), NULL);
    if (!p || !p->texture) RET(3, INVALIDCALL);
    ComObj *o = com_get(ARG(2));
    if (ARG(2) && !o) RET(3, INVALIDCALL);
    if (o) o->refs++;
    com_release(*p->texture);
    *p->texture = ARG(2);
    RET(3, S_OK);
}
static void fx_GetTexture(CPU *c) { RET(3, param_read(com_data(THIS), ARG(1), ARG(2), 4)); }
static void fx_GetShader(CPU *c) { W32(ARG(2), 0); RET(3, INVALIDCALL); }
static void fx_SetArrayRange(CPU *c) { RET(4, S_OK); }
static void fx_GetPool(CPU *c) { Effect *e = com_data(THIS); W32(ARG(1), e->pool); if (e->pool) { ComObj *o = com_get(e->pool); if (o) o->refs++; } RET(2, S_OK); }

/* A technique is usable when every pass's shaders translate for the browser and draw to one target. */
static int technique_valid(CPU *c, Effect *e, Tech *t) {
    if (t->valid) return t->valid > 0;
    t->valid = 1;
    if (strstr(t->name, "_MRT") || strstr(t->name, "DEBUG")) t->valid = -1;
    extern int sm9_shader_ok(const uint32_t *code, uint32_t n, char *why, size_t why_n);
    for (uint32_t k = 0; k < t->npasses && t->valid > 0; k++) {
        Pass *p = &t->passes[k];
        for (uint32_t i = 0; i < p->nstates; i++) {
            FxState *s = &p->states[i];
            if (s->op != 146 && s->op != 147) continue;
            FxShader *sh = state_shader(c, e, s, s->op == 147);
            uint32_t id = state_object(e, s, NULL);
            if (id & 0x80000000u) id = 512 + (id & 0x1ff);
            if (!id) continue;                     /* NULL shader: fixed function */
            char why[128] = "";
            if (!sh || !sm9_shader_ok((const uint32_t *)HP(e->objs[id].data), e->objs[id].size / 4, why, sizeof why)) {
                FXLOG("[d3dx9] technique %s is not usable: %s\n", t->name, sh ? why : "shader not created");
                t->valid = -1;
                break;
            }
        }
    }
    return t->valid > 0;
}
static void fx_SetTechnique(CPU *c) {
    Effect *e = com_data(THIS);
    Tech *t = tech_of(e, ARG(1));
    if (!t) RET(2, INVALIDCALL);
    if (e->active_technique != t->record) FXLOG("[d3dx9] technique %s\n", t->name);
    e->active_technique = t->record;
    RET(2, S_OK);
}
static void fx_GetCurrentTechnique(CPU *c) { RET(1, ((Effect *)com_data(THIS))->active_technique); }
static void fx_ValidateTechnique(CPU *c) {
    Effect *e = com_data(THIS);
    Tech *t = tech_of(e, ARG(1));
    RET(2, t && technique_valid(c, e, t) ? S_OK : INVALID_DATA);
}
static void fx_FindNextValidTechnique(CPU *c) {
    Effect *e = com_data(THIS);
    uint32_t i = 0;
    if (ARG(1)) { Tech *t = tech_of(e, ARG(1)); i = t ? (uint32_t)(t - e->techs) + 1 : e->ntechs; }
    for (; i < e->ntechs; i++) if (technique_valid(c, e, &e->techs[i])) { if (ARG(2)) W32(ARG(2), e->techs[i].record); RET(3, S_OK); }
    if (ARG(2)) W32(ARG(2), 0);
    RET(3, S_FALSE);
}
static void fx_IsParameterUsed(CPU *c) { RET(3, 1); }
static void fx_Begin(CPU *c) {
    Effect *e = com_data(THIS);
    Tech *t = tech_of(e, e->active_technique);
    if (ARG(1)) W32(ARG(1), t ? t->npasses : 0);
    RET(3, t ? S_OK : INVALIDCALL);
}
static void fx_BeginPass(CPU *c) {
    Effect *e = com_data(THIS);
    Tech *t = tech_of(e, e->active_technique);
    if (!t || ARG(1) >= t->npasses) RET(2, INVALIDCALL);
    e->in_pass = 1; e->cur_pass = ARG(1);
    apply_pass(c, e, &t->passes[ARG(1)]);
    RET(2, S_OK);
}
static void fx_CommitChanges(CPU *c) {
    Effect *e = com_data(THIS);
    if (e->in_pass) { load_constants(c, e, e->cur_vs); load_constants(c, e, e->cur_ps); }
    RET(1, S_OK);
}
static void fx_EndPass(CPU *c) { Effect *e = com_data(THIS); e->in_pass = 0; RET(1, S_OK); }
static void fx_End(CPU *c) { Effect *e = com_data(THIS); e->in_pass = 0; RET(1, S_OK); }
static void fx_GetDevice(CPU *c) {
    Effect *e = com_data(THIS);
    if (!ARG(1)) RET(2, INVALIDCALL);
    W32(ARG(1), e->device);
    ComObj *o = com_get(e->device);
    if (o) o->refs++;
    RET(2, S_OK);
}
static void fx_DeviceLifecycle(CPU *c) { RET(1, S_OK); }
static void fx_SetStateManager(CPU *c) {
    Effect *e = com_data(THIS);
    uint32_t args[1] = { ARG(1) };
    if (ARG(1)) guest_stdcall(c, R32(R32(ARG(1)) + 4), 1, args);   /* AddRef */
    uint32_t old = e->state_manager;
    e->state_manager = ARG(1);
    if (old) { uint32_t a[1] = { old }; guest_stdcall(c, R32(R32(old) + 8), 1, a); }   /* Release */
    RET(2, S_OK);
}
static void fx_GetStateManager(CPU *c) {
    Effect *e = com_data(THIS);
    if (!ARG(1)) RET(2, INVALIDCALL);
    W32(ARG(1), e->state_manager);
    if (e->state_manager) { uint32_t a[1] = { e->state_manager }; guest_stdcall(c, R32(R32(e->state_manager) + 4), 1, a); }
    RET(2, S_OK);
}
static void fx_BeginParameterBlock(CPU *c) { RET(1, S_OK); }
static void fx_EndParameterBlock(CPU *c) { RET(1, 0); }
static void fx_ApplyParameterBlock(CPU *c) { RET(2, S_OK); }

static void destroy_effect(void *data) {
    Effect *e = data;
    for (uint32_t i = 0; i < e->nparams; i++) {
        Param *p = &e->params[i];
        int shared = (p->flags & 1) && e->pool;
        if (!shared) { free(p->value); if (p->texture) { com_release(*p->texture); free(p->texture); } }
        free(p->states);
    }
    for (uint32_t i = 0; i < e->ntechs; i++) {
        for (uint32_t k = 0; k < e->techs[i].npasses; k++) free(e->techs[i].passes[k].states);
        free(e->techs[i].passes);
    }
    for (uint32_t i = 0; i < e->nobjs; i++)
        if (e->shaders && e->shaders[i]) {
            com_release(e->shaders[i]->object);
            free(e->shaders[i]->ct);
            if (e->shaders[i]->pres) { free(e->shaders[i]->pres->in); free(e->shaders[i]->pres->lit); free(e->shaders[i]->pres->ins); free(e->shaders[i]->pres); }
            free(e->shaders[i]);
        }
    free(e->shaders); free(e->objs); free(e->res);
    heap_free(e->blob - 8);
    free(e);
}

#define FX(slot, name, nargs, fn) [slot] = { #name, nargs, fn }
static const ComMethod effect_methods[80] = {
    FX(0, QueryInterface, 2, com_QueryInterface), FX(1, AddRef, 0, com_AddRef), FX(2, Release, 0, com_Release),
    FX(3, GetDesc, 1, fx_GetDesc), FX(4, GetParameterDesc, 2, fx_GetParameterDesc),
    FX(5, GetTechniqueDesc, 2, fx_GetTechniqueDesc), FX(6, GetPassDesc, 2, fx_GetPassDesc),
    FX(7, GetFunctionDesc, 2, fx_GetAnnotation), FX(8, GetParameter, 2, fx_GetParameter),
    FX(9, GetParameterByName, 2, fx_GetParameterByName), FX(10, GetParameterBySemantic, 2, fx_GetParameterBySemantic),
    FX(11, GetParameterElement, 2, fx_GetParameterElement), FX(12, GetTechnique, 1, fx_GetTechnique),
    FX(13, GetTechniqueByName, 1, fx_GetTechniqueByName), FX(14, GetPass, 2, fx_GetPass),
    FX(15, GetPassByName, 2, fx_GetPassByName), FX(16, GetFunction, 1, fx_Null1), FX(17, GetFunctionByName, 1, fx_Null1),
    FX(18, GetAnnotation, 2, fx_GetAnnotation), FX(19, GetAnnotationByName, 2, fx_GetAnnotation),
    FX(20, SetValue, 3, fx_SetValue), FX(21, GetValue, 3, fx_GetValue),
    FX(22, SetBool, 2, fx_SetScalar), FX(23, GetBool, 2, fx_GetScalar),
    FX(24, SetBoolArray, 3, fx_SetArray), FX(25, GetBoolArray, 3, fx_GetArray),
    FX(26, SetInt, 2, fx_SetScalar), FX(27, GetInt, 2, fx_GetScalar),
    FX(28, SetIntArray, 3, fx_SetArray), FX(29, GetIntArray, 3, fx_GetArray),
    FX(30, SetFloat, 2, fx_SetScalar), FX(31, GetFloat, 2, fx_GetScalar),
    FX(32, SetFloatArray, 3, fx_SetArray), FX(33, GetFloatArray, 3, fx_GetArray),
    FX(34, SetVector, 2, fx_SetVector), FX(35, GetVector, 2, fx_GetVector),
    FX(36, SetVectorArray, 3, fx_SetVectorArray), FX(37, GetVectorArray, 3, fx_GetVectorArray),
    FX(38, SetMatrix, 2, fx_SetMatrix), FX(39, GetMatrix, 2, fx_GetMatrix),
    FX(40, SetMatrixArray, 3, fx_SetMatrixArray), FX(41, GetMatrixArray, 3, fx_GetMatrixArray),
    FX(42, SetMatrixPointerArray, 3, fx_SetMatrixPointerArray), FX(43, GetMatrixPointerArray, 3, fx_GetMatrixPointerArray),
    FX(44, SetMatrixTranspose, 2, fx_SetMatrixT), FX(45, GetMatrixTranspose, 2, fx_GetMatrixT),
    FX(46, SetMatrixTransposeArray, 3, fx_SetMatrixTArray), FX(47, GetMatrixTransposeArray, 3, fx_GetMatrixTArray),
    FX(48, SetMatrixTransposePointerArray, 3, fx_SetMatrixTPointerArray),
    FX(49, GetMatrixTransposePointerArray, 3, fx_GetMatrixTPointerArray),
    FX(50, SetString, 2, fx_SetString), FX(51, GetString, 2, fx_GetString),
    FX(52, SetTexture, 2, fx_SetTexture), FX(53, GetTexture, 2, fx_GetTexture),
    FX(54, GetPixelShader, 2, fx_GetShader), FX(55, GetVertexShader, 2, fx_GetShader),
    FX(56, SetArrayRange, 3, fx_SetArrayRange), FX(57, GetPool, 1, fx_GetPool),
    FX(58, SetTechnique, 1, fx_SetTechnique), FX(59, GetCurrentTechnique, 0, fx_GetCurrentTechnique),
    FX(60, ValidateTechnique, 1, fx_ValidateTechnique), FX(61, FindNextValidTechnique, 2, fx_FindNextValidTechnique),
    FX(62, IsParameterUsed, 2, fx_IsParameterUsed), FX(63, Begin, 2, fx_Begin), FX(64, BeginPass, 1, fx_BeginPass),
    FX(65, CommitChanges, 0, fx_CommitChanges), FX(66, EndPass, 0, fx_EndPass), FX(67, End, 0, fx_End),
    FX(68, GetDevice, 1, fx_GetDevice), FX(69, OnLostDevice, 0, fx_DeviceLifecycle), FX(70, OnResetDevice, 0, fx_DeviceLifecycle),
    FX(71, SetStateManager, 1, fx_SetStateManager), FX(72, GetStateManager, 1, fx_GetStateManager),
    FX(73, BeginParameterBlock, 0, fx_BeginParameterBlock), FX(74, EndParameterBlock, 0, fx_EndParameterBlock),
    FX(75, ApplyParameterBlock, 1, fx_ApplyParameterBlock),
};
static ComInterface effect_interface = { "ID3DXEffect", effect_methods, 80, 0, destroy_effect };

void w_D3DXCreateEffect(CPU *c) {
    uint32_t device = ARG(0), source = ARG(1), size = ARG(2), pool = ARG(6), out = ARG(7);
    if (g_fx_log < 0) g_fx_log = getenv("RC_LOG_FX") != NULL;
    if (!g_scratch) g_scratch = heap_alloc(256 * 16 + 64, 1);
    if (!out) RET(9, INVALIDCALL);
    W32(out, 0);
    if (ARG(8)) W32(ARG(8), 0);
    if (!source || size < 24 || size > 4u * 1024u * 1024u || R32(source) != EFFECT_TAG) RET(9, INVALID_DATA);
    Effect *e = calloc(1, sizeof *e);
    if (!e) RET(9, 0x8007000eu);
    uint32_t copy = heap_alloc(size, 0);
    memcpy(HP(copy), HP(source), size);
    e->blob = copy + 8; e->size = size - 8; e->device = device; e->pool = pool;
    if (!parse_effect(e)) {
        fprintf(stderr, "[d3dx9] effect not understood\n");
        destroy_effect(e);
        RET(9, INVALID_DATA);
    }
    if (e->ntechs) e->active_technique = e->techs[0].record;
    LOG("[d3dx9] parsed effect: %u parameters, %u techniques\n", e->nparams, e->ntechs);
    W32(out, com_new(&effect_interface, 0, e));
    RET(9, S_OK);
}
#endif
