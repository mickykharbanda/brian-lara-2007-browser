/* Render recorder: the game-thread half of the renderer (see render_cmd.h).
 *
 * Implements the Direct3D backend interface by doing all CPU work here - expanding primitives to
 * lists, running vertex shaders, converting changed textures to RGBA, building uniforms and pipeline
 * keys - and emitting self-contained commands for the executor (render_wgpu.c). Natively every
 * command runs immediately; in the browser commands are queued per frame for the page's thread. */
#include "render.h"
#include "render_cmd.h"
#include "vshader.h"

#include <math.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

int texture_to_rgba8(uint32_t fmt, const uint8_t *src, uint32_t pitch, uint32_t w, uint32_t h, uint8_t *dst,
                     const uint8_t *palette);
extern uint8_t g_palettes[][1024];

/* WGPUPrimitiveTopology values (kept numeric so this file doesn't need webgpu.h) */
enum { TOPO_POINTS = 1, TOPO_LINES = 2, TOPO_TRIANGLES = 4 };

/* ------------------------------------------------------------------ command buffer
 * One recorder for the whole process: Direct3D calls come from the game thread, but objects can be
 * released from others, so every entry point holds g_rec_lock (recursive). */

#include <pthread.h>
static pthread_mutex_t g_rec_lock;
static pthread_once_t g_rec_once = PTHREAD_ONCE_INIT;
static void rec_lock_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_rec_lock, &a);
}
static void rec_enter(void) { pthread_once(&g_rec_once, rec_lock_init); pthread_mutex_lock(&g_rec_lock); }
static void rec_leave(void) { pthread_mutex_unlock(&g_rec_lock); }

static uint8_t *g_cb;
static size_t g_cb_len, g_cb_cap;

static void *cmd_alloc(uint32_t type, size_t size) {
    size = (size + 7) & ~(size_t)7;
    if (g_cb_len + size > g_cb_cap) {
        g_cb_cap = (g_cb_len + size) * 2 + (1u << 20);
        g_cb = realloc(g_cb, g_cb_cap);
    }
    CmdHdr *h = (CmdHdr *)(g_cb + g_cb_len);
    memset(h, 0, size);
    h->type = type;
    h->size = (uint32_t)size;
    g_cb_len += size;
    return h;
}

#ifdef __EMSCRIPTEN__
/* browser: completed command chunks go to the page's thread (web_gpu.c) */
void web_queue_chunk(uint8_t *buf, size_t len, int ends_frame);
int web_queued_frames(void);
int web_gpu_ready(void);

static void cmd_end(void) {}

static void cmd_flush(int ends_frame) {
    if (!g_cb_len && !ends_frame) return;
    web_queue_chunk(g_cb, g_cb_len, ends_frame);   /* takes ownership */
    g_cb = NULL; g_cb_len = g_cb_cap = 0;
}
#else
/* native: run each command as soon as it is recorded */
static void cmd_end(void) {
    size_t off = 0;
    while (off < g_cb_len) {
        const CmdHdr *h = (const CmdHdr *)(g_cb + off);
        gpu_exec(h);
        off += h->size;
    }
    g_cb_len = 0;
}
static void cmd_flush(int ends_frame) { (void)ends_frame; }
#endif

/* ------------------------------------------------------------------ debugging aids
 * RC_SCREENSHOTS="120,600" saves /tmp/rc_frame_N.png; `touch /tmp/rc_snap` or RC_CAPTURE=N logs
 * every draw of a frame and saves the back buffer after each one (native only). */

static int g_snap_detail;
static uint32_t g_f_drawn;
static uint32_t g_trace_vs;

static int want_screenshot(uint32_t frame) {
    static uint32_t last_check;
    static int cap_frame = -1;
    if (cap_frame < 0) {
        cap_frame = getenv("RC_CAPTURE") ? atoi(getenv("RC_CAPTURE")) : 0;
        g_trace_vs = getenv("RC_TRACE_VS") ? (uint32_t)strtoul(getenv("RC_TRACE_VS"), NULL, 16) : 0;
    }
    if (cap_frame && frame + 1 == (uint32_t)cap_frame) { g_snap_detail = 1; return 0; }
    if (frame - last_check >= 15) {
        last_check = frame;
        if (!access("/tmp/rc_snap", F_OK)) {
            unlink("/tmp/rc_snap");
            g_snap_detail = 1;
            return 0;
        }
    }
    if (g_snap_detail) {
        g_snap_detail = 0;
        fprintf(stderr, "[snap] frame %u: %u draws\n", frame, g_f_drawn);
        return 1;
    }
    static const char *list = (const char *)1;
    if (list == (const char *)1) list = getenv("RC_SCREENSHOTS");
    if (!list) return 0;
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%u", frame);
    for (const char *p = list; *p;) {
        size_t n = strcspn(p, ",");
        if (n == strlen(tmp) && !strncmp(p, tmp, n)) return 1;
        p += n + (p[n] == ',');
    }
    return 0;
}

/* ------------------------------------------------------------------ render target tracking */

static CmdTarget g_last_target;   /* zero: back buffer, not yet sent */
static int g_target_sent;
static uint32_t g_tgt_lw, g_tgt_lh;
static int g_tgt_bb;   /* drawing into the back buffer */

static void select_target(Device *d) {
    const DevState *st = &d->st;
    Surface *rt = st->render_target && st->render_target != d->backbuffer ? com_data(st->render_target) : NULL;
    Surface *ds = st->depth_stencil && st->depth_stencil != d->depth ? com_data(st->depth_stencil) : NULL;
    CmdTarget t;
    memset(&t, 0, sizeof t);
    if (rt) { t.color_id = rt->gpu_id; t.color_w = rt->width; t.color_h = rt->height; t.lw = rt->width; t.lh = rt->height; }
    else { t.lw = d->width; t.lh = d->height; t.msaa = d->msaa ? d->msaa : 1; }
    if (ds) { t.depth_id = ds->gpu_id; t.depth_w = ds->width; t.depth_h = ds->height; }
    g_tgt_lw = t.lw; g_tgt_lh = t.lh; g_tgt_bb = !rt;
    if (g_target_sent && !memcmp(&t.color_id, &g_last_target.color_id, sizeof t - sizeof t.h)) return;
    if (g_snap_detail)
        fprintf(stderr, "[target] color %u (%ux%u, logical %ux%u) depth %u\n", t.color_id, t.color_w, t.color_h, t.lw, t.lh,
                t.depth_id);
    CmdTarget *c = cmd_alloc(CMD_TARGET, sizeof *c);
    memcpy(&c->color_id, &t.color_id, sizeof t - sizeof t.h);
    cmd_end();
    g_last_target = t;
    g_target_sent = 1;
}

/* ------------------------------------------------------------------ vertices */

typedef struct { uint32_t stride, pos_type, has_normal, has_psize, has_diffuse, has_specular, ntex,
                 off_normal, off_diffuse, off_specular, off_tex[8]; } FvfLayout;

static void fvf_layout(uint32_t fvf, FvfLayout *L) {
    memset(L, 0, sizeof *L);
    uint32_t off = 0;
    L->pos_type = fvf & 0xE;
    switch (L->pos_type) {
    case 0x2: off = 12; break;              /* XYZ */
    case 0x4: off = 16; break;              /* XYZRHW */
    case 0x6: off = 16; break; case 0x8: off = 20; break; case 0xA: off = 24; break;   /* XYZB1-3 */
    case 0xC: off = 28; break; case 0xE: off = 32; break;
    }
    if (fvf & 0x10) { L->has_normal = 1; L->off_normal = off; off += 12; }
    if (fvf & 0x20) { L->has_psize = 1; off += 4; }
    if (fvf & 0x40) { L->has_diffuse = 1; L->off_diffuse = off; off += 4; }
    if (fvf & 0x80) { L->has_specular = 1; L->off_specular = off; off += 4; }
    L->ntex = (fvf >> 8) & 0xF;
    for (uint32_t i = 0; i < L->ntex && i < 8; i++) {
        L->off_tex[i] = off;
        uint32_t f = (fvf >> (16 + 2 * i)) & 3;
        off += f == 0 ? 8 : f == 1 ? 12 : f == 2 ? 16 : 4;
    }
    L->stride = off;
}

static void convert_vertex(const uint8_t *v, const FvfLayout *L, CVert *o) {
    float f[4] = { 0, 0, 0, 1 };
    memcpy(f, v, L->pos_type == 0x4 ? 16 : 12);
    o->x = f[0]; o->y = f[1]; o->z = f[2]; o->w = L->pos_type == 0x4 ? f[3] : 1.f;
    o->diffuse = 0xFFFFFFFFu; o->specular = 0;
    if (L->has_diffuse) memcpy(&o->diffuse, v + L->off_diffuse, 4);
    if (L->has_specular) memcpy(&o->specular, v + L->off_specular, 4);
    memset(o->tc, 0, sizeof o->tc);
    for (uint32_t t = 0; t < 4; t++) {
        o->tc[t][3] = 1.f;
        if (t < L->ntex) memcpy(o->tc[t], v + L->off_tex[t], 8);
    }
}

static void mat_mul(const float *a, const float *b, float *r) {
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            float s = 0;
            for (int k = 0; k < 4; k++) s += a[i * 4 + k] * b[k * 4 + j];
            r[i * 4 + j] = s;
        }
}

static uint32_t pack_color(const float *f) {   /* RGBA floats -> D3DCOLOR (ARGB) */
    uint32_t b[4];
    for (int i = 0; i < 4; i++) { float v = f[i] < 0 ? 0 : f[i] > 1 ? 1 : f[i]; b[i] = (uint32_t)(v * 255.f + 0.5f); }
    return b[2] | b[1] << 8 | b[0] << 16 | b[3] << 24;
}

static void unpack_color(uint32_t c, float *o) {
    o[0] = ((c >> 16) & 255) / 255.f; o[1] = ((c >> 8) & 255) / 255.f; o[2] = (c & 255) / 255.f; o[3] = (c >> 24) / 255.f;
}

/* ------------------------------------------------------------------ textures */

static uint32_t sampler_key(const uint32_t *tss) {
    uint32_t mag = tss[16] >= 2, min = tss[17] >= 2, mip = tss[18];
    uint32_t au = tss[13] & 7, av = tss[14] & 7;
    return mag | min << 1 | (mip & 3) << 2 | au << 4 | av << 7;   /* < 1024 */
}

/* send a texture's contents if they changed since the last upload */
/* DXT textures go to the GPU as BC blocks when it can sample them: 4-8x less GPU memory than RGBA8 (a match
   needs hundreds of MB uncompressed, more than some GPUs/browsers give a page). WebGPU wants whole blocks,
   so the base level must be a multiple of 4; other textures are converted. */
static uint32_t bc_format(const Texture *t) {
    if (!g_gpu_bc || !format_is_dxt(t->format) || t->lw[0] % 4 || t->lh[0] % 4) return TEXFMT_RGBA8;
    return t->format == FMT_DXT1 ? TEXFMT_BC1 : t->format <= FMT_DXT3 ? TEXFMT_BC2 : TEXFMT_BC3;
}

/* Mip levels after the first that hold nothing (all zero bytes) were never filled: the game relied on the
   runtime generating them. They are left out, so the GPU samples the levels that have data instead of black. */
static uint32_t filled_levels(const Texture *t) {
    uint32_t n = t->levels < 14 ? t->levels : 14;
    for (uint32_t l = 1; l < n; l++) {
        const uint8_t *m = HP(t->mem[0][l]);
        uint32_t bytes = t->size[l] ? t->size[l] : t->pitch[l];
        int any = 0;
        for (uint32_t i = 0; i < bytes && !any; i++) any = m[i] != 0;
        if (!any) return l;
    }
    return n;
}

static void sync_texture(Device *d, Texture *t) {
    if (t->sent_version == t->version) return;
    uint32_t fmt = bc_format(t), bs = fmt == TEXFMT_BC1 ? 8 : 16;
    uint32_t full = t->levels < 14 ? t->levels : 14;
    uint32_t levels = t->mem[0][0] ? filled_levels(t) : full;
    if (levels < full) {
        /* The game asked for a full mip chain and filled only the top: Direct3D (D3DX) builds the rest by
           filtering. Without it distant surfaces alias into noise. Sent as RGBA8, each level a 2x2 box filter. */
        size_t bytes = 0;
        for (uint32_t l = 0; l < full; l++) bytes += (size_t)t->lw[l] * t->lh[l] * 4;
        CmdUploadTex *c = cmd_alloc(CMD_UPLOAD_TEX, sizeof *c + bytes);
        c->id = t->gpu_id; c->levels = full; c->fmt = TEXFMT_RGBA8;
        uint8_t *out = (uint8_t *)(c + 1);
        const uint8_t *pal = d->st.palette_current < 1024 ? g_palettes[d->st.palette_current] : NULL;
        c->w[0] = t->lw[0]; c->h_[0] = t->lh[0];
        if (!texture_to_rgba8(t->format, HP(t->mem[0][0]), t->pitch[0], t->lw[0], t->lh[0], out, pal))
            memset(out, 255, (size_t)t->lw[0] * t->lh[0] * 4);
        const uint8_t *prev = out;
        uint32_t pw = t->lw[0], ph = t->lh[0];
        out += (size_t)pw * ph * 4;
        for (uint32_t l = 1; l < full; l++) {
            uint32_t w = t->lw[l], h = t->lh[l];
            c->w[l] = w; c->h_[l] = h;
            for (uint32_t y = 0; y < h; y++) {
                uint32_t y0 = 2 * y < ph ? 2 * y : ph - 1, y1 = 2 * y + 1 < ph ? 2 * y + 1 : ph - 1;
                for (uint32_t x = 0; x < w; x++) {
                    uint32_t x0 = 2 * x < pw ? 2 * x : pw - 1, x1 = 2 * x + 1 < pw ? 2 * x + 1 : pw - 1;
                    const uint8_t *a = prev + ((size_t)y0 * pw + x0) * 4, *b = prev + ((size_t)y0 * pw + x1) * 4;
                    const uint8_t *e = prev + ((size_t)y1 * pw + x0) * 4, *f = prev + ((size_t)y1 * pw + x1) * 4;
                    uint8_t *o = out + ((size_t)y * w + x) * 4;
                    for (int k = 0; k < 4; k++) o[k] = (uint8_t)((a[k] + b[k] + e[k] + f[k] + 2) / 4);
                }
            }
            prev = out; pw = w; ph = h;
            out += (size_t)w * h * 4;
        }
        cmd_end();
        t->sent_version = t->version;
        return;
    }
    size_t total = 0;
    for (uint32_t l = 0; l < levels; l++)
        total += fmt ? (size_t)((t->lw[l] + 3) / 4) * ((t->lh[l] + 3) / 4) * bs : (size_t)t->lw[l] * t->lh[l] * 4;
    CmdUploadTex *c = cmd_alloc(CMD_UPLOAD_TEX, sizeof *c + total);
    c->id = t->gpu_id;
    c->levels = levels;
    c->fmt = fmt;
    if (fmt) {
        uint8_t *out = (uint8_t *)(c + 1);
        for (uint32_t l = 0; l < c->levels; l++) {
            uint32_t bw = (t->lw[l] + 3) / 4, bh = (t->lh[l] + 3) / 4;
            c->w[l] = t->lw[l]; c->h_[l] = t->lh[l];
            for (uint32_t by = 0; by < bh; by++) memcpy(out + (size_t)by * bw * bs, HP(t->mem[0][l] + by * t->pitch[l]), (size_t)bw * bs);
            out += (size_t)bw * bh * bs;
        }
        cmd_end();
        t->sent_version = t->version;
        return;
    }
    uint8_t *out = (uint8_t *)(c + 1);
    const uint8_t *pal = d->st.palette_current < 1024 ? g_palettes[d->st.palette_current] : NULL;
    for (uint32_t l = 0; l < c->levels; l++) {
        uint32_t w = t->lw[l], h = t->lh[l];
        c->w[l] = w; c->h_[l] = h;
        if (!texture_to_rgba8(t->format, HP(t->mem[0][l]), t->pitch[l], w, h, out, pal)) {
            static int warned;
            if (!warned++) fprintf(stderr, "[render] unsupported texture format %x\n", t->format);
            memset(out, 255, (size_t)w * h * 4);
        }
        out += (size_t)w * h * 4;
    }
    cmd_end();
    t->sent_version = t->version;
}

/* ------------------------------------------------------------------ widescreen layout */

/* Where a draw goes on a back buffer wider than 4:3 (render_cmd.h). 2D is pre-transformed vertices or an
   orthographic projection (the game's HUD panels); a plain (untextured) fill across the whole width, such as the
   cut-scene bars and fades, stretches like the scene behind it.
   HUD: in a frame that shows a 3D scene (the front end has none, so menus stay centred), a small graphic at a side
   of the screen (in its outer tenth, at most a quarter of its width; not text, not a menu's highlight bar) is moved
   to the window's side, and so are the small pieces drawn over or next to it later in the frame: the power meter
   and the balls below it, the radar and its dots, the replay picture-in-picture and its frame. Anything larger
   (score bar, menus over the match, the coin toss panel) stays centred and whole, and so does what is drawn on such
   a panel (the coin toss screen's pitch icon at its left edge). */
typedef struct { float x1, y1, x2, y2; int side; } Anchored;
static Anchored g_anchored[512], g_panels[64];   /* panels: large 2D drawn centred this frame */
static int g_nanchored, g_npanels, g_scene_3d;

static int overlaps(const Anchored *a, float x1, float y1, float x2, float y2, float margin) {
    return x1 < a->x2 + margin && x2 > a->x1 - margin && y1 < a->y2 + margin && y2 > a->y1 - margin;
}

static int anchor_for(float x1, float y1, float x2, float y2, int can_root) {
    if (!g_scene_3d) return 0;
    float w = (float)g_tgt_lw, mid = w / 2.f;
    int side = x2 <= mid + 1.f ? -1 : x1 >= mid - 1.f ? 1 : 0;
    if (x2 - x1 > w * 0.25f) {
        if (g_npanels < 64) g_panels[g_npanels++] = (Anchored){ x1, y1, x2, y2, 0 };
        return 0;
    }
    if (!side) return 0;
    int root = can_root && y2 - y1 <= (float)g_tgt_lh * 0.4f && (side < 0 ? x1 < w * 0.1f : x2 > w * 0.9f), over = 0;
    for (int i = 0; i < g_npanels && root; i++) root = !overlaps(&g_panels[i], x1, y1, x2, y2, 0.f);
    for (int i = 0; i < g_nanchored && !root && !over; i++)   /* over it or next to it */
        over = g_anchored[i].side == side && overlaps(&g_anchored[i], x1, y1, x2, y2, 8.f);
    if (!root && !over) return 0;
    if (g_nanchored < 512) g_anchored[g_nanchored++] = (Anchored){ x1, y1, x2, y2, side };
    return side;
}

static void draw_layout(const DevState *st, const FvfLayout *L, const void *sh, CmdDraw *c) {
    if (!g_tgt_bb) return;
    const float *P = st->transform[3], *vp = c->u.vp;
    int rhw = !sh && L->pos_type == 0x4;
    if (sh || (!rhw && !(P[11] == 0.f && P[15] == 1.f))) {   /* perspective */
        if (vp[0] <= 0.f && vp[2] >= (float)g_tgt_lw) { g_scene_3d = 1; return; }
        c->layout = LAYOUT_43_3D;
        c->anchor = anchor_for(vp[0], vp[1], vp[0] + vp[2], vp[1] + vp[3], 1);
        return;
    }
    const CVert *v = (const CVert *)(c + 1);
    const float *m = c->u.mvp;
    float x1 = 1e30f, x2 = -1e30f, y1 = 1e30f, y2 = -1e30f;
    for (uint32_t i = 0; i < c->nverts; i++) {
        float x = v[i].x, y = v[i].y;
        if (!rhw) {
            x = vp[0] + (v[i].x * m[0] + v[i].y * m[4] + v[i].z * m[8] + m[12] + 1.f) * 0.5f * vp[2];
            y = vp[1] + (1.f - (v[i].x * m[1] + v[i].y * m[5] + v[i].z * m[9] + m[13])) * 0.5f * vp[3];
        }
        if (x < x1) x1 = x;
        if (x > x2) x2 = x;
        if (y < y1) y1 = y;
        if (y > y2) y2 = y;
    }
    int plain = c->slot_kind[0] == TS_NONE || st->tss[0][1] == 1;
    if (plain && x1 <= 1.f && x2 >= (float)g_tgt_lw - 1.f) return;
    c->layout = LAYOUT_43;
    c->anchor = anchor_for(x1, y1, x2, y2, !rhw);   /* text (pre-transformed) only follows */
    if (g_snap_detail) fprintf(stderr, "[layout] 2D x %g..%g y %g..%g anchor %d\n", x1, x2, y1, y2, c->anchor);
}

/* ------------------------------------------------------------------ clears */

static void clear_quad(Device *d, float x1, float y1, float x2, float y2, uint32_t flags, uint32_t color, float z,
                       uint32_t stencil) {
    if (x2 <= x1 || y2 <= y1 || !(flags & 7)) return;
    CmdDraw *c = cmd_alloc(CMD_DRAW, sizeof *c + 6 * sizeof(CVert));
    c->key = (PKey){ 0, 2, 1, 1, 1, (flags & 2) ? 1u : 0u, 8, 1, (flags & 1) ? 0xFu : 0u, TOPO_TRIANGLES, 0 };
    if (flags & 4) {   /* stencil: replace every covered pixel with the clear value */
        c->key.sten = 1; c->key.sfunc = 8; c->key.sfail = c->key.szfail = c->key.spass = 3;
        c->key.smask = c->key.swmask = 0xFF;
        c->stencil_ref = stencil & 0xFF;
    }
    c->full_viewport = 1;
    c->minz = 0.f; c->maxz = 1.f;
    c->capture_index = -1;
    for (int i = 0; i < 4; i++) c->samp_key[i] = sampler_key(d->st.tss[i]);
    c->u.vp[2] = (float)g_tgt_lw; c->u.vp[3] = (float)g_tgt_lh;
    c->u.flags[0] = 1;   /* pre-transformed */
    if (g_tgt_bb && (x1 > 0.f || x2 < (float)g_tgt_lw)) {   /* part of the screen: placed like 2D (draw_layout) */
        c->layout = LAYOUT_43;
        c->anchor = anchor_for(x1, y1, x2, y2, 1);
    }
    c->u.st0[0] = 1;     /* stage disabled: output = diffuse */
    c->nverts = 6;
    CVert *v = (CVert *)(c + 1);
    const float px[6] = { x1, x2, x1, x1, x2, x2 }, py[6] = { y1, y1, y2, y2, y1, y2 };
    for (int i = 0; i < 6; i++) { v[i].x = px[i] - 0.5f; v[i].y = py[i] - 0.5f; v[i].z = z; v[i].w = 1.f; v[i].diffuse = color; }
    cmd_end();
}

static void rec_clear_impl(Device *d, uint32_t count, uint32_t rects, uint32_t flags, uint32_t color, float z,
                      uint32_t stencil) {
    select_target(d);
    const DevState *st = &d->st;
    float vx1 = (float)st->viewport.x, vy1 = (float)st->viewport.y;
    float vx2 = vx1 + (float)(st->viewport.w ? st->viewport.w : g_tgt_lw);
    float vy2 = vy1 + (float)(st->viewport.h ? st->viewport.h : g_tgt_lh);
    int full = !count && vx1 <= 0 && vy1 <= 0 && vx2 >= (float)g_tgt_lw && vy2 >= (float)g_tgt_lh;
    if (full) {
        CmdClear *c = cmd_alloc(CMD_CLEAR, sizeof *c);
        c->flags = flags & 7; c->color = color; c->z = z; c->stencil = stencil;
        cmd_end();
        return;
    }
    /* Direct3D clears only the viewport (or the given rects): draw quads instead of a pass clear */
    for (uint32_t i = 0; i < (count ? count : 1); i++) {
        float x1 = vx1, y1 = vy1, x2 = vx2, y2 = vy2;
        if (count && rects) {
            int32_t r[4];
            memcpy(r, HP(rects + 16 * i), 16);
            if (r[0] > x1) x1 = (float)r[0];
            if (r[1] > y1) y1 = (float)r[1];
            if (r[2] < x2) x2 = (float)r[2];
            if (r[3] < y2) y2 = (float)r[3];
        }
        clear_quad(d, x1, y1, x2, y2, flags, color, z, stencil);
    }
}

/* ------------------------------------------------------------------ GPU vertex programs
 * Vertex shaders run on the GPU: each distinct program (declaration + code) is translated to WGSL once and
 * sent to the executor under a small id. The game creates its shaders afresh every match, so programs are
 * matched by content. RC_CPU_VS=1 runs vertex shaders on the CPU instead (vs_run), for comparison. */

typedef struct { uint32_t *decl, decl_len, *code, code_len, id; int ok; VsGpuInput in[16]; int nin; } RecVs;
static RecVs **g_rvs;
static uint32_t g_nrvs, g_caprvs;

static int gpu_vs_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("RC_CPU_VS");
    return on;
}

static RecVs *rec_vs_program(Shader *sh) {
    if (sh->gpu) return sh->gpu;
    uint32_t clen = sh->code ? sh->code_len : 0;
    for (uint32_t i = 0; i < g_nrvs; i++) {
        RecVs *r = g_rvs[i];
        if (r->decl_len == sh->decl_len && r->code_len == clen && !memcmp(r->decl, sh->decl, sh->decl_len * 4) &&
            (!clen || !memcmp(r->code, sh->code, clen * 4))) { sh->gpu = r; return r; }
    }
    RecVs *r = calloc(1, sizeof *r);
    r->decl = malloc(sh->decl_len * 4 + 4); memcpy(r->decl, sh->decl, sh->decl_len * 4); r->decl_len = sh->decl_len;
    r->code = malloc(clen * 4 + 4); if (clen) memcpy(r->code, sh->code, clen * 4); r->code_len = clen;
    char why[96] = "";
    r->nin = vs_gpu_inputs(sh, r->in);
    for (int k = 0; k < r->nin; k++) if (r->in[k].stream >= 4) { snprintf(why, sizeof why, "uses stream %u", r->in[k].stream); r->nin = -1; }
    char *wgsl = r->nin >= 0 ? vs_to_wgsl(sh, why, sizeof why) : NULL;
    if (wgsl) {
        r->ok = 1;
        r->id = g_nrvs + 1;
        size_t len = strlen(wgsl) + 1;
        CmdVsProgram *c = cmd_alloc(CMD_VS_PROGRAM, sizeof *c + len);
        c->id = r->id;
        c->ninputs = (uint32_t)r->nin;
        for (int k = 0; k < r->nin; k++) {
            c->in_reg[k] = r->in[k].reg; c->in_stream[k] = r->in[k].stream; c->in_type[k] = r->in[k].type; c->in_offset[k] = r->in[k].offset;
        }
        memcpy(c + 1, wgsl, len);
        cmd_end();
        if (getenv("RC_DUMP_VS_WGSL")) fprintf(stderr, "[vs %u]\n%s", r->id, wgsl);
        free(wgsl);
    } else fprintf(stderr, "[render] vertex shader runs on the CPU: %s\n", why);
    if (g_nrvs == g_caprvs) { g_caprvs = g_caprvs ? g_caprvs * 2 : 32; g_rvs = realloc(g_rvs, g_caprvs * sizeof *g_rvs); }
    g_rvs[g_nrvs++] = r;
    sh->gpu = r;
    return r;
}


#ifdef RC_BRIAN_LARA
/* ------------------------------------------------------------------ Direct3D 9 shader pairs
 * Draws with a shader-model 1-3 vertex shader (and its pixel shader, or a stand-in for the fixed-function
 * pixel stage) run entirely on the GPU: each (vertex shader, pixel shader, vertex layout) is translated to
 * one WGSL module once (sm9.c), and every draw sends the constants, the indices and the referenced vertices. */
typedef struct { uint32_t vs, ps, layout, id; int ok; Sm9Info info; } Prog9;
static Prog9 *g_p9;
static uint32_t g_np9, g_cap9;

/* ps_1_1 "tex t0; mul r0, t0, v0": the fixed-function stage the game's no-pixel-shader passes set up */
static uint32_t g_ff_ps[] = { 0xffff0101u, 0x42u, 0xb00f0000u, 0x5u, 0x800f0000u, 0xb0e40000u, 0x90e40000u, 0xffffu };
static Shader g_ff_shader = { 1, NULL, 0, g_ff_ps, 8, NULL, NULL, 0xffffffffu };

static Prog9 *prog9(Shader *vs, Shader *ps, const Sm9Elem *el, uint32_t nel, uint32_t layout) {
    uint32_t h = vs->serial * 2654435761u ^ ps->serial * 40503u ^ layout;
    for (uint32_t i = 0; i < g_np9; i++) {
        Prog9 *p = &g_p9[(h + i) % (g_cap9 ? g_cap9 : 1)];
        if (!p->vs) break;
        if (p->vs == vs->serial && p->ps == ps->serial && p->layout == layout) return p;
    }
    if (2 * (g_np9 + 1) > g_cap9) {   /* grow the open-addressed table */
        uint32_t cap = g_cap9 ? g_cap9 * 2 : 256;
        Prog9 *t = calloc(cap, sizeof *t);
        for (uint32_t i = 0; i < g_cap9; i++) if (g_p9[i].vs) {
            uint32_t k = g_p9[i].vs * 2654435761u ^ g_p9[i].ps * 40503u ^ g_p9[i].layout;
            while (t[k % cap].vs) k++;
            t[k % cap] = g_p9[i];
        }
        free(g_p9); g_p9 = t; g_cap9 = cap;
    }
    uint32_t k = h;
    while (g_p9[k % g_cap9].vs) k++;
    Prog9 *p = &g_p9[k % g_cap9];
    p->vs = vs->serial; p->ps = ps->serial; p->layout = layout;
    g_np9++;
    char why[128] = "";
    char *w = sm9_to_wgsl(vs->code, vs->code_len, ps->code, ps->code_len, el, nel, &p->info, why, sizeof why);
    if (!w) {
        fprintf(stderr, "[render] D3D9 shader pair not translated (vs %08x ps %08x): %s\n", vs->code[0], ps->code[0], why);
        if (getenv("RC_DUMP_SM9_FAIL")) {
            fprintf(stderr, "[sm9fail vs %u]", vs->code_len);
            for (uint32_t i = 0; i < vs->code_len; i++) fprintf(stderr, " %08x", vs->code[i]);
            fprintf(stderr, "\n[sm9fail decl %u]", nel);
            for (uint32_t i = 0; i < nel; i++) fprintf(stderr, " %u.%u@%u:%u+%u", el[i].usage, el[i].usage_index, el[i].stream, el[i].type, el[i].offset);
            fprintf(stderr, "\n");
        }
        return p;
    }
    static uint32_t next_id;
    p->id = ++next_id;
    const char *dbg = getenv("RC_SM9_DBG");   /* debugging: "id:expr" shows a WGSL expression as program id's colour */
    if (dbg && (uint32_t)atoi(dbg) == p->id && strchr(dbg, ':')) {
        char *at = strstr(w, "  let col = ");
        char *eol = at ? strchr(at, '\n') : NULL;
        if (eol) {
            char repl[512];
            snprintf(repl, sizeof repl, "  let col = vec4<f32>(vec4<f32>(%s).xyz, 1.0);", strchr(dbg, ':') + 1);
            size_t head = (size_t)(at - w), tail = strlen(eol);
            char *nw = malloc(head + strlen(repl) + tail + 1);
            memcpy(nw, w, head); strcpy(nw + head, repl); strcat(nw, eol);
            free(w); w = nw;
            fprintf(stderr, "[sm9 dbg] prog %u shows %s\n", p->id, strchr(dbg, ':') + 1);
        }
    }
    if (getenv("RC_SM9_TINT")) {   /* debugging: each program tints what it draws with a colour of its own */
        char *at = strstr(w, "  return col;\n}");
        if (at) {
            float r = (float)((p->id * 97) % 7) / 6.f, g = (float)((p->id * 57) % 5) / 4.f, b = (float)((p->id * 31) % 3) / 2.f;
            char tail[160];
            snprintf(tail, sizeof tail, "  return vec4<f32>(mix(col.rgb, vec3<f32>(%.3f, %.3f, %.3f), 0.6), col.a);\n}\n", r, g, b);
            size_t keep = (size_t)(at - w);
            w = realloc(w, keep + strlen(tail) + 1);
            strcpy(w + keep, tail);
            fprintf(stderr, "[sm9 tint] prog %u vs %08x ps %08x = %.2f %.2f %.2f\n", p->id, vs->code[0], ps->code[0], r, g, b);
        }
    }
    p->ok = 1;
    size_t len = strlen(w) + 1;
    CmdSm9Program *c = cmd_alloc(CMD_SM9_PROGRAM, sizeof *c + len);
    c->id = p->id; c->nattr = p->info.nattr; c->nsamp = p->info.nsamp;
    for (uint32_t i = 0; i < p->info.nattr; i++) {
        c->loc[i] = p->info.attr[i].loc; c->stream[i] = p->info.attr[i].stream;
        c->type[i] = p->info.attr[i].type; c->offset[i] = p->info.attr[i].offset;
    }
    memcpy(c + 1, w, len);
    cmd_end();
    if (getenv("RC_DUMP_SM9")) fprintf(stderr, "[sm9 %u]\n%s", p->id, w);
    free(w);
    return p;
}

/* a cube texture as a 6x1 atlas of its top-level faces (what cube9 in the generated WGSL samples) */
static void sync_cube(Device *d, Texture *t) {
    (void)d;
    if (t->sent_version == t->version) return;
    uint32_t w = t->lw[0], h = t->lh[0];
    if (!w || !h || w > 2048) return;
    CmdUploadTex *c = cmd_alloc(CMD_UPLOAD_TEX, sizeof *c + (size_t)w * 6 * h * 4);
    c->id = t->gpu_id; c->levels = 1; c->fmt = TEXFMT_RGBA8; c->w[0] = w * 6; c->h_[0] = h;
    uint8_t *out = (uint8_t *)(c + 1), *face = malloc((size_t)w * h * 4);
    for (uint32_t f = 0; f < 6; f++) {
        if (!t->mem[f][0] || !texture_to_rgba8(t->format, HP(t->mem[f][0]), t->pitch[0], w, h, face, NULL)) memset(face, 128, (size_t)w * h * 4);
        for (uint32_t y = 0; y < h; y++) memcpy(out + ((size_t)y * w * 6 + (size_t)f * w) * 4, face + (size_t)y * w * 4, (size_t)w * 4);
    }
    free(face);
    cmd_end();
    t->sent_version = t->version;
}

/* returns 1 when the draw was handled (sent, or dropped as untranslatable) */
static int rec_draw9(Device *d, uint32_t topo, const uint32_t *idx, uint32_t n, const uint8_t *vertices_up, uint32_t up_stride) {
    DevState *st = &d->st;
    Shader *vs = d3d9_shader(d->d3d9_vertex_shader);
    Shader *ps = d->d3d9_pixel_shader ? d3d9_shader(d->d3d9_pixel_shader) : &g_ff_shader;
    if (!vs || !ps || !vs->code || !ps->code || (vs->code[0] & 0xffff) < 0x0101) return 0;
    if ((vs->code[0] >> 8 & 0xff) < 2 && (ps->code[0] >> 8 & 0xff) >= 3) return 0;
    Sm9Elem el[16];
    uint32_t layout = 0, nel = d3d9_vertex_elements(d, el, &layout);
    for (uint32_t i = 0; i < nel; i++) if (el[i].usage == 9) return 0;   /* POSITIONT: transformed vertices bypass the vertex shader */
    Prog9 *p = prog9(vs, ps, el, nel, layout);
    if (!p->ok) return 1;
    static const char *skip = (const char *)-1;
    if (skip == (const char *)-1) skip = getenv("RC_SM9_SKIP");
    if (skip) {   /* debugging: drop the listed programs' draws (comma-separated ids) */
        char key[16];
        snprintf(key, sizeof key, ",%u,", p->id);
        char list[256];
        snprintf(list, sizeof list, ",%s,", skip);
        if (strstr(list, key)) return 1;
    }
    /* the referenced vertex range of each stream the program reads */
    uint32_t lo = 0xFFFFFFFFu, hi = 0;
    for (uint32_t i = 0; i < n; i++) { if (idx[i] < lo) lo = idx[i]; if (idx[i] > hi) hi = idx[i]; }
    if (!n) return 1;
    const uint8_t *sdata[4] = { 0 };
    uint32_t sstride[4] = { 0 };
    size_t total = 0;
    uint32_t range = hi - lo + 1;
    for (uint32_t a = 0; a < p->info.nattr; a++) {
        uint32_t s = p->info.attr[a].stream;
        if (s >= 4 || sdata[s]) continue;
        if (vertices_up) { if (s == 0) { sdata[0] = vertices_up; sstride[0] = up_stride; } }
        else {
            Buffer *sb = com_data(st->stream_vb[s]);
            if (sb) {
                sdata[s] = HP(sb->mem); sstride[s] = st->stream_stride[s];
                if ((size_t)(hi + 1) * sstride[s] > sb->size + 64) {   /* indices past the buffer: clamp the range */
                    static int told;
                    if (told++ < 5) fprintf(stderr, "[render] draw reads past vertex buffer %u (%u vertices of %u bytes, buffer %u)\n", s, hi + 1, sstride[s], sb->size);
                    return 1;
                }
            }
        }
        if (!sdata[s] || !sstride[s] || sstride[s] % 4 || sstride[s] > 0xFFFF) return 1;
        total += (size_t)range * sstride[s];
    }
    if (total > (24u << 20)) return 1;

    /* textures first: an upload is its own command and must precede the draw */
    for (int s = 0; s < 8; s++) {
        Texture *t = com_data(st->texture[s]);
        if (t && t->type == RT_TEXTURE && !(t->usage & 1)) sync_texture(d, t);
        else if (t && t->type != RT_TEXTURE && p->info.samp_dim[s] == 3) sync_cube(d, t);
    }
    g_f_drawn++;
    select_target(d);
    uint32_t i32 = range > 0xFFFF;
    size_t off = SM9_VC_BYTES + SM9_PC_BYTES;
    size_t idx_off = off;
    off = (off + (size_t)n * (i32 ? 4 : 2) + 15) & ~(size_t)15;
    uint32_t soff[4] = { 0 };
    for (int s = 0; s < 4; s++) if (sdata[s]) { soff[s] = (uint32_t)off; off += ((size_t)range * sstride[s] + 15) & ~(size_t)15; }
    CmdDraw9 *c = cmd_alloc(CMD_DRAW9, sizeof *c + off);
    uint8_t *pl = (uint8_t *)(c + 1);
    memcpy(pl, st->vs_const, SM9_VC_BYTES);
    memcpy(pl + SM9_VC_BYTES, st->ps_const, SM9_PC_BYTES);
    if (i32) { uint32_t *o = (uint32_t *)(pl + idx_off); for (uint32_t i = 0; i < n; i++) o[i] = idx[i] - lo; }
    else { uint16_t *o = (uint16_t *)(pl + idx_off); for (uint32_t i = 0; i < n; i++) o[i] = (uint16_t)(idx[i] - lo); }
    for (int s = 0; s < 4; s++) if (sdata[s]) memcpy(pl + soff[s], sdata[s] + (size_t)lo * sstride[s], (size_t)range * sstride[s]);
    c->index32 = i32; c->nidx = n; c->idx_off = (uint32_t)idx_off;
    memcpy(c->stream_off, soff, sizeof soff);
    for (int s = 0; s < 8; s++) {
        Texture *t = com_data(st->texture[s]);
        c->samp_key[s] = sampler_key(st->tss[s]);
        c->slot_kind[s] = TS_NONE; c->slot_id[s] = 0;
        if (t && t->type == RT_TEXTURE && (t->usage & 1)) {
            Surface *s0 = t->surfaces[0][0] ? com_data(t->surfaces[0][0]) : NULL;
            if (s0) { c->slot_kind[s] = TS_RTSURF; c->slot_id[s] = s0->gpu_id; }
        } else if (t && t->type == RT_TEXTURE) { c->slot_kind[s] = TS_TEX; c->slot_id[s] = t->gpu_id; }
        else if (t && p->info.samp_dim[s] == 3) { c->slot_kind[s] = TS_TEX; c->slot_id[s] = t->gpu_id; }
    }
    c->white_empty = ps == &g_ff_shader;
    c->misc[0] = (st->rs[24] & 255) / 255.f;
    c->misc[1] = st->rs[15] ? (float)st->rs[25] : 0.f;
    PKey k = { st->rs[27] != 0, st->rs[19], st->rs[20], st->rs[171] ? st->rs[171] : 1, st->rs[7] != 0 && st->depth_stencil,
               st->rs[14], st->rs[23], st->rs[22], st->rs[168] & 0xF, topo, 0 };
    /* the pipeline's front face is clockwise: D3DCULL_CW (2) culls front faces, D3DCULL_CCW (3) back faces,
       which is what the executor does with 2 and 3 as they are */
    if (getenv("RC_SM9_SWAPCULL")) { if (k.cull == 2) k.cull = 3; else if (k.cull == 3) k.cull = 2; }
    if (st->rs[52] && st->depth_stencil) {
        k.sten = 1;
        k.sfunc = st->rs[56]; k.sfail = st->rs[53]; k.szfail = st->rs[54]; k.spass = st->rs[55];
        k.smask = st->rs[58] & 0xFF; k.swmask = st->rs[59] & 0xFF;
        c->stencil_ref = st->rs[57] & 0xFF;
    }
    k.vs = p->id;
    k.strides[0] = sstride[0] | sstride[1] << 16;
    k.strides[1] = sstride[2] | sstride[3] << 16;
    c->key = k;
    c->vp[0] = (float)st->viewport.x; c->vp[1] = (float)st->viewport.y;
    c->vp[2] = (float)(st->viewport.w ? st->viewport.w : g_tgt_lw);
    c->vp[3] = (float)(st->viewport.h ? st->viewport.h : g_tgt_lh);
    c->minz = st->viewport.minz;
    c->maxz = st->viewport.maxz > st->viewport.minz ? st->viewport.maxz : 1.f;
    if (c->vp[0] <= 0.f && c->vp[2] >= (float)g_tgt_lw) g_scene_3d = 1;
    static int log9 = -1, logged;
    if (log9 < 0) log9 = getenv("RC_LOG_DRAW9") ? atoi(getenv("RC_LOG_DRAW9")) : 0;
    static int logsm3 = -1, loggedsm3;
    if (logsm3 < 0) logsm3 = getenv("RC_LOG_SM3") ? atoi(getenv("RC_LOG_SM3")) : 0;
    static int logps = -1;
    if (logps < 0) logps = getenv("RC_LOG_PS") ? (int)strtoul(getenv("RC_LOG_PS"), NULL, 16) : 0;
    if (loggedsm3 < logsm3 && (logps ? (int)(ps->code[0] & 0xffff) == logps : (vs->code[0] & 0xff00) == 0x0300)) {
        loggedsm3++;
        int nzv = 0, nzp = 0;
        for (int r = 0; r < 256; r++) if (st->vs_const[r][0] || st->vs_const[r][1] || st->vs_const[r][2] || st->vs_const[r][3]) nzv++;
        for (int r = 0; r < 224; r++) if (st->ps_const[r][0] || st->ps_const[r][1] || st->ps_const[r][2] || st->ps_const[r][3]) nzp++;
        fprintf(stderr, "[sm3] frame %u prog %u vs %u ps %08x/%u n %u vc nz %d pc nz %d tex", d->frame, p->id, vs->code_len, ps->code[0], ps->code_len, n, nzv, nzp);
        for (int s = 0; s < 8; s++) {
            Texture *t = com_data(st->texture[s]);
            if (!st->texture[s]) continue;
            if (!t) { fprintf(stderr, " s%d:?%08x", s, st->texture[s]); continue; }
            fprintf(stderr, " s%d:%s%ux%u/f%x/u%x/k%u", s, t->type == RT_TEXTURE ? "" : "cube", t->width, t->height, t->format, t->usage, c->slot_kind[s]);
        }
        fprintf(stderr, " pc:");
        for (int r = 0; r < 12; r++) fprintf(stderr, " [%d]%.3g,%.3g,%.3g,%.3g", r, st->ps_const[r][0], st->ps_const[r][1], st->ps_const[r][2], st->ps_const[r][3]);
        fprintf(stderr, "\n");
    }
    static int logmul = -1, loggedmul;
    if (logmul < 0) logmul = getenv("RC_LOG_MUL") ? atoi(getenv("RC_LOG_MUL")) : 0;
    if (loggedmul < logmul && k.blend && (k.src == 9 || k.dst == 3 || k.src == 1)) {
        loggedmul++;
        fprintf(stderr, "[mul] prog %u vs %08x ps %08x blend %u/%u op %u z %u/%u/%u n %u pc0 %g %g %g %g pc1 %g %g %g %g tex",
                p->id, vs->code[0], ps->code[0], k.src, k.dst, k.op, k.zen, k.zwrite, k.zfunc, n,
                st->ps_const[0][0], st->ps_const[0][1], st->ps_const[0][2], st->ps_const[0][3],
                st->ps_const[1][0], st->ps_const[1][1], st->ps_const[1][2], st->ps_const[1][3]);
        for (int s = 0; s < 8; s++) if (st->texture[s]) {
            Texture *t = com_data(st->texture[s]);
            fprintf(stderr, " s%d:%ux%u/f%u/l%u/k%u/addr%u,%u", s, t ? t->width : 0, t ? t->height : 0, t ? t->format : 0, t ? t->levels : 0, c->slot_kind[s], st->tss[s][13], st->tss[s][14]);
            if (t && t->mem[0][0] && t->format == 21) {
                uint64_t sum[4] = { 0 };
                uint32_t np = t->width * t->height;
                const uint8_t *px = HP(t->mem[0][0]);
                for (uint32_t i = 0; i < np; i++) for (int k = 0; k < 4; k++) sum[k] += px[4 * i + k];
                fprintf(stderr, " avgBGRA %u,%u,%u,%u v%u/%u", (unsigned)(sum[0] / np), (unsigned)(sum[1] / np), (unsigned)(sum[2] / np), (unsigned)(sum[3] / np), t->version, t->sent_version);
            }
        }
        fprintf(stderr, "\n");
    }
    static int onlyprog = -1;
    if (onlyprog < 0) onlyprog = getenv("RC_LOG_PROGID") ? atoi(getenv("RC_LOG_PROGID")) : 0;
    if (logged < log9 && (!onlyprog || (uint32_t)onlyprog == p->id)) {
        logged++;
        fprintf(stderr, "[draw9] frame %u prog %u vs %08x ps %08x n %u tgt %u/%u vp %g,%g %gx%g z %u/%u/f%u blend %u %u/%u atest %u/%u ref %u cull %u cmask %x sten %u tex",
                d->frame, p->id, vs->code[0], ps->code[0], n, g_last_target.color_id, g_last_target.depth_id, c->vp[0], c->vp[1], c->vp[2], c->vp[3], k.zen, k.zwrite, k.zfunc,
                k.blend, k.src, k.dst, st->rs[15], st->rs[25], st->rs[24], k.cull, k.cmask, k.sten);
        for (int s = 0; s < 8; s++) if (c->slot_kind[s]) fprintf(stderr, " s%d:%u/%u", s, c->slot_kind[s], c->slot_id[s]);
        fprintf(stderr, " vc0 %g %g %g %g\n", st->vs_const[0][0], st->vs_const[0][1], st->vs_const[0][2], st->vs_const[0][3]);
    }
    cmd_end();
    return 1;
}
#endif

/* ------------------------------------------------------------------ draw */

static void rec_draw_impl(Device *d, uint32_t prim, uint32_t prim_count, uint32_t start_vertex, uint32_t num_vertices,
                     const uint8_t *vertices_up, uint32_t up_stride, const void *indices, int index32,
                     uint32_t start_index) {
    DevState *st = &d->st;
    (void)num_vertices;
    if (!prim_count) return;
    Shader *sh = (st->vs & 1) ? shader_get(st->vs) : NULL;   /* vertex shader handle (FVFs have bit 0 clear) */
    if ((st->vs & 1) && !sh) return;
    g_f_drawn++;
    select_target(d);
    if (g_snap_detail) {
        Texture *t0 = com_data(st->texture[0]), *t1 = com_data(st->texture[1]);
        fprintf(stderr, "[draw] #%04u vs %x ps %x prim %u n %u | tex0 %s fmt %x tex1 %s fmt %x | tss0 op %u a %u,%u aop %u | "
                "tss1 op %u | blend %u %u/%u atest %u\n", g_f_drawn - 1, st->vs, st->ps, prim, prim_count,
                t0 ? (t0->type == RT_TEXTURE ? "2d" : "cube") : "-", t0 ? t0->format : 0,
                t1 ? (t1->type == RT_TEXTURE ? "2d" : "cube") : "-", t1 ? t1->format : 0,
                st->tss[0][1], st->tss[0][2], st->tss[0][3], st->tss[0][4], st->tss[1][1], st->rs[27], st->rs[19],
                st->rs[20], st->rs[15]);
    }

    int screen_space_shader = 0;
#ifdef RC_BRIAN_LARA
    screen_space_shader = sh && d->d3d9_vertex_shader && !d->d3d9_decl && (d->d3d9_fvf & 0xE) == 4;
#endif
    FvfLayout L;
    fvf_layout(sh ? 0x2 /* XYZ: transformed by the shader */ : st->vs, &L);
    const uint8_t *vb = NULL;
    uint32_t stride;
    if (vertices_up) { vb = vertices_up; stride = up_stride; }
    else {
        Buffer *b = com_data(st->stream_vb[0]);
        if (!b && !sh) return;
        if (b) vb = HP(b->mem);
        stride = st->stream_stride[0];
    }
    if (!stride && !sh) stride = L.stride;
    uint32_t base = indices && !vertices_up ? st->base_vertex : 0;

    /* expand to a list topology */
    uint32_t topo, n = 0;
    uint32_t cap = prim_count * 3 + 4;
    uint32_t *idx = malloc(4 * cap);
#define IDX(i) (indices ? (index32 ? ((const uint32_t *)indices)[start_index + (i)] : ((const uint16_t *)indices)[start_index + (i)]) + base : start_vertex + (i))
    switch (prim) {
    case 1: topo = TOPO_POINTS; for (uint32_t i = 0; i < prim_count; i++) idx[n++] = IDX(i); break;
    case 2: topo = TOPO_LINES; for (uint32_t i = 0; i < 2 * prim_count; i++) idx[n++] = IDX(i); break;
    case 3: topo = TOPO_LINES;
        for (uint32_t i = 0; i < prim_count; i++) { idx[n++] = IDX(i); idx[n++] = IDX(i + 1); } break;
    case 4: topo = TOPO_TRIANGLES; for (uint32_t i = 0; i < 3 * prim_count; i++) idx[n++] = IDX(i); break;
    case 5: topo = TOPO_TRIANGLES;
        for (uint32_t i = 0; i < prim_count; i++) {
            if (i & 1) { idx[n++] = IDX(i + 1); idx[n++] = IDX(i); idx[n++] = IDX(i + 2); }
            else { idx[n++] = IDX(i); idx[n++] = IDX(i + 1); idx[n++] = IDX(i + 2); }
        }
        break;
    case 6: topo = TOPO_TRIANGLES;
        for (uint32_t i = 0; i < prim_count; i++) { idx[n++] = IDX(0); idx[n++] = IDX(i + 1); idx[n++] = IDX(i + 2); }
        break;
    default: free(idx); return;
    }
#undef IDX

#ifdef RC_BRIAN_LARA
    if (d->d3d9_vertex_shader && rec_draw9(d, topo, idx, n, vertices_up, up_stride)) { free(idx); return; }
#endif
    /* textures first: an upload is its own command and must precede the draw */
    for (int s = 0; s < 4; s++) {
        Texture *t = com_data(st->texture[s]);
        if (t && t->type == RT_TEXTURE && !(t->usage & 1)) sync_texture(d, t);
    }

    /* GPU vertex program: send the referenced vertex range of each stream as stored, plus rebased indices */
    int gpu_vs = gpu_vs_on();
#ifdef RC_BRIAN_LARA
    if (d->d3d9_vertex_shader) gpu_vs = 0;   /* D3D9 inputs can change independently of the shader */
#endif
    RecVs *rv = sh && gpu_vs ? rec_vs_program(sh) : NULL;
    if (rv && !rv->ok) rv = NULL;
    const uint8_t *sdata[4] = { 0 };
    uint32_t sstride[4] = { 0 }, lo = 0xFFFFFFFFu, hi = 0;
    if (rv) {
        for (uint32_t i = 0; i < n; i++) { if (idx[i] < lo) lo = idx[i]; if (idx[i] > hi) hi = idx[i]; }
        size_t total = 0;
        for (int k = 0; k < rv->nin && rv; k++) {
            uint32_t s = rv->in[k].stream;
            if (sdata[s]) continue;
            if (vertices_up) { if (s == 0) { sdata[0] = vertices_up; sstride[0] = up_stride; } }
            else {
                Buffer *sb = com_data(st->stream_vb[s]);
                if (sb) { sdata[s] = HP(sb->mem); sstride[s] = st->stream_stride[s]; }
            }
            if (!sdata[s] || !sstride[s] || sstride[s] % 4 || sstride[s] > 0xFFFF) { rv = NULL; break; }
            total += (size_t)(hi - lo + 1) * sstride[s];
        }
        if (rv && (!n || total > (8u << 20))) rv = NULL;   /* a sparse or huge range: CPU path */
    }
    CmdDraw *c;
    if (rv) {
        uint32_t range = hi - lo + 1, i32 = range > 0xFFFF;
        size_t off = (VS_CONST_BYTES + (size_t)n * (i32 ? 4 : 2) + 15) & ~(size_t)15;
        uint32_t soff[4] = { 0 };
        for (int s = 0; s < 4; s++) if (sdata[s]) { soff[s] = (uint32_t)off; off += ((size_t)range * sstride[s] + 15) & ~(size_t)15; }
        c = cmd_alloc(CMD_DRAW, sizeof *c + off);
        uint8_t *pl = (uint8_t *)(c + 1);
        float (*vc)[4] = (float (*)[4])pl;
        memcpy(vc, st->vs_const, VS_CONST_BYTES);
        vs_merge_defs(sh, vc);
        if (i32) { uint32_t *o = (uint32_t *)(pl + VS_CONST_BYTES); for (uint32_t i = 0; i < n; i++) o[i] = idx[i] - lo; }
        else { uint16_t *o = (uint16_t *)(pl + VS_CONST_BYTES); for (uint32_t i = 0; i < n; i++) o[i] = (uint16_t)(idx[i] - lo); }
        for (int s = 0; s < 4; s++) if (sdata[s]) memcpy(pl + soff[s], sdata[s] + (size_t)lo * sstride[s], (size_t)range * sstride[s]);
        c->vs_index32 = i32;
        c->vs_idx_off = VS_CONST_BYTES;
        memcpy(c->vs_stream_off, soff, sizeof soff);
        c->nverts = n;
        c->capture_index = g_snap_detail ? (int32_t)(g_f_drawn - 1) : -1;
    } else {
    c = cmd_alloc(CMD_DRAW, sizeof *c + (size_t)n * sizeof(CVert));
    CVert *cv = (CVert *)(c + 1);
    c->nverts = n;
    c->capture_index = g_snap_detail ? (int32_t)(g_f_drawn - 1) : -1;
    if (sh) {
        VsStreams vss;
        memset(&vss, 0, sizeof vss);
#ifdef RC_BRIAN_LARA
        if (d->d3d9_vertex_shader && !d->d3d9_decl) vss.fvf = d->d3d9_fvf;
#endif
        if (vertices_up) { vss.data[0] = vertices_up; vss.stride[0] = up_stride; }
        else
            for (int s = 0; s < 16; s++) {
                Buffer *sb = com_data(st->stream_vb[s]);
                if (sb) { vss.data[s] = HP(sb->mem); vss.stride[s] = st->stream_stride[s]; }
            }
        float wv[16], ff_mvp[16];
        mat_mul(st->transform[256], st->transform[2], wv);
        mat_mul(wv, st->transform[3], ff_mvp);
        vss.ff_mvp = ff_mvp;
        /* run the shader once per distinct vertex: over the referenced range when it is compact */
        uint32_t lo = 0xFFFFFFFFu, hi = 0;
        for (uint32_t i = 0; i < n; i++) { if (idx[i] < lo) lo = idx[i]; if (idx[i] > hi) hi = idx[i]; }
        uint32_t range = n ? hi - lo + 1 : 0;
        int use_range = range <= 2 * n + 64;
        CVert *tmp = use_range ? malloc(sizeof(CVert) * (range ? range : 1)) : NULL;
        for (uint32_t i = 0; i < (use_range ? range : n); i++) {
            VsOut o;
            extern int vs_trace;
            vs_trace = g_snap_detail && i == 0 && st->vs == g_trace_vs;
            vs_run(sh, (const float (*)[4])st->vs_const, &vss, use_range ? lo + i : idx[i], &o);
            vs_trace = 0;
            CVert *v = use_range ? &tmp[i] : &cv[i];
            v->x = o.pos[0]; v->y = o.pos[1]; v->z = o.pos[2]; v->w = o.pos[3];
            v->diffuse = pack_color(o.d0); v->specular = pack_color(o.d1);
            memcpy(v->tc, o.tex, sizeof v->tc);
        }
        if (use_range) { for (uint32_t i = 0; i < n; i++) cv[i] = tmp[idx[i] - lo]; free(tmp); }
    } else {
        for (uint32_t i = 0; i < n; i++) convert_vertex(vb + (size_t)idx[i] * stride, &L, &cv[i]);
    }
    }   /* CPU vertices */
    free(idx);

    for (int s = 0; s < 4; s++) {
        Texture *t = com_data(st->texture[s]);
        c->samp_key[s] = sampler_key(st->tss[s]);
        if (t && t->type == RT_TEXTURE && (t->usage & 1)) {
            Surface *s0 = t->surfaces[0][0] ? com_data(t->surfaces[0][0]) : NULL;
            if (s0) { c->slot_kind[s] = TS_RTSURF; c->slot_id[s] = s0->gpu_id; }
        } else if (t && t->type == RT_TEXTURE) {
            c->slot_kind[s] = TS_TEX; c->slot_id[s] = t->gpu_id;
        }
    }
    c->pixel_shader = st->ps;

    Uniforms *u = &c->u;
    if ((!sh && L.pos_type != 0x4) || (rv && vs_is_fixed_function(sh))) {
        float wv[16];
        mat_mul(st->transform[256], st->transform[2], wv);    /* WORLD * VIEW */
        mat_mul(wv, st->transform[3], u->mvp);                /* * PROJECTION */
    }
    u->vp[0] = (float)st->viewport.x; u->vp[1] = (float)st->viewport.y;
    u->vp[2] = (float)(st->viewport.w ? st->viewport.w : g_tgt_lw);
    u->vp[3] = (float)(st->viewport.h ? st->viewport.h : g_tgt_lh);
    u->flags[0] = sh && !screen_space_shader ? 2 : screen_space_shader || L.pos_type == 0x4;
    u->flags[1] = st->rs[15] ? st->rs[25] : 0;                 /* ALPHATESTENABLE ? ALPHAFUNC */
    u->flags[2] = st->rs[29] != 0;                             /* SPECULARENABLE */
    u->flags[3] = !sh && L.pos_type != 0x4 && st->rs[137] && !L.has_normal;  /* LIGHTING without normals: ambient */
    for (int s = 0; s < 2; s++) {
        const uint32_t *t = st->tss[s];
        uint32_t *a = s ? u->st1 : u->st0, *b = s ? u->st1b : u->st0b;
        a[0] = t[1]; a[1] = t[2]; a[2] = t[3]; a[3] = t[4];
        b[0] = t[5]; b[1] = t[6]; b[2] = sh ? (uint32_t)s : t[11] & 7; b[3] = (t[26] & 255) | (t[27] & 255) << 8;
    }
    unpack_color(st->rs[60], u->tfactor);
    u->misc[0] = (st->rs[24] & 255) / 255.f;
    for (int i = 0; i < 4; i++) u->mat_diffuse[i] = 1.f;
    if (u->flags[3]) {
        /* no normals: lit color is emissive + ambient * material ambient (diffuse lighting needs a normal) */
        float amb[4];
        unpack_color(st->rs[139], amb);
        for (int i = 0; i < 3; i++) { u->mat_diffuse[i] = 0.f; u->ambient[i] = amb[i] * st->material[8 + i] + st->material[12 + i]; }
        u->mat_diffuse[3] = 1.f;
        if (st->rs[141] && L.has_diffuse && st->rs[147] == 1) {  /* COLORVERTEX + AMBIENTMATERIALSOURCE=COLOR1 */
            for (int i = 0; i < 3; i++) { u->mat_diffuse[i] = amb[i]; u->ambient[i] = st->material[12 + i]; }
        }
    }
    memcpy(u->psc, st->ps_const, sizeof u->psc);
    for (int s = 0; s < 4; s++) {
        memcpy(u->bem[s], &st->tss[s][7], 16);        /* BUMPENVMAT00, 01, 10, 11 (float bits) */
        memcpy(&u->bel[s][0], &st->tss[s][22], 4);    /* BUMPENVLSCALE */
        memcpy(&u->bel[s][1], &st->tss[s][23], 4);    /* BUMPENVLOFFSET */
    }

    PKey k = { st->rs[27] != 0, st->rs[19], st->rs[20], st->rs[171] ? st->rs[171] : 1, st->rs[7] != 0 && st->depth_stencil,
               st->rs[14], st->rs[23], st->rs[22], st->rs[168] & 0xF, topo, st->ps };
    if (screen_space_shader || L.pos_type == 0x4) k.cull = 1;  /* keep 2D simple: no culling for pre-transformed vertices */
    else if (k.cull == 2) k.cull = 3; else if (k.cull == 3) k.cull = 2;  /* D3D CW/CCW culls back/front with CW front */
    if (st->rs[52] && st->depth_stencil) {   /* STENCILENABLE (the renderer's depth buffers all have stencil) */
        k.sten = 1;
        k.sfunc = st->rs[56]; k.sfail = st->rs[53]; k.szfail = st->rs[54]; k.spass = st->rs[55];
        k.smask = st->rs[58] & 0xFF; k.swmask = st->rs[59] & 0xFF;
        c->stencil_ref = st->rs[57] & 0xFF;
    }
    if (rv) {
        k.vs = rv->id;
        k.strides[0] = sstride[0] | sstride[1] << 16;
        k.strides[1] = sstride[2] | sstride[3] << 16;
    }
    c->key = k;
    draw_layout(st, &L, sh, c);
    c->vp[0] = (float)st->viewport.x; c->vp[1] = (float)st->viewport.y;
    c->vp[2] = (float)(st->viewport.w ? st->viewport.w : g_tgt_lw);
    c->vp[3] = (float)(st->viewport.h ? st->viewport.h : g_tgt_lh);
    c->minz = st->viewport.minz;
    c->maxz = st->viewport.maxz > st->viewport.minz ? st->viewport.maxz : 1.f;
    cmd_end();
}

/* ------------------------------------------------------------------ frames, readback, resources */

static int rec_init(Device *d) {
    (void)d;
#ifdef __EMSCRIPTEN__
    while (!web_gpu_ready()) usleep(1000);   /* the page creates the WebGPU device before starting the game */
    return 1;
#else
    return gpu_init_native();
#endif
}

/* Menus, for the page's on-screen controls (web/loader.js shows a d-pad in menus and a stick in play): a frame
   with no 3D scene behind it (the front end), or with a large 2D panel drawn centred over the scene (the pause
   menu, the coin toss). The score bar is wide but thin, so play doesn't count. */
static volatile int g_menu_frame = 1;
#ifdef __EMSCRIPTEN__
EMSCRIPTEN_KEEPALIVE
#endif
int rc_in_menu(void) { return g_menu_frame; }

static void rec_present_impl(Device *d) {
    int menu = !g_scene_3d;
    for (int i = 0; i < g_npanels && !menu; i++)
        menu = g_panels[i].x2 - g_panels[i].x1 > (float)g_tgt_lw * 0.4f && g_panels[i].y2 - g_panels[i].y1 > (float)g_tgt_lh * 0.3f;
    g_menu_frame = menu;
    CmdPresent *c = cmd_alloc(CMD_PRESENT, sizeof *c);
    c->frame = d->frame;
    c->screenshot = (uint32_t)want_screenshot(d->frame);
    c->drawn = g_f_drawn;
    c->color_id = 0;
#ifdef RC_BRIAN_LARA
    if (d->d3d9_vertex_shader && g_f_drawn && g_last_target.color_id)
        c->color_id = g_last_target.color_id;
#endif
    cmd_end();
    cmd_flush(1);
    g_target_sent = 0;   /* the executor ends every frame on the back buffer */
    g_scene_3d = g_nanchored = g_npanels = 0;
    g_f_drawn = 0;
#ifdef __EMSCRIPTEN__
    /* Don't run ahead of the display: two frames queued (a slow frame doesn't skip a vsync). Online every
       queued frame is a frame of input latency on top of the lockstep delay, so RC_QUEUE=1 (?queue=1 on
       the page) allows one there, for a machine that simulates a frame well within 16 ms. */
    static int depth = -1;
    if (depth < 0) {
        const char *q = getenv("RC_QUEUE");
        depth = q ? atoi(q) : 2;
        if (depth < 1) depth = 1;
    }
    while (web_queued_frames() >= depth) usleep(1000);
#endif
}

static void rec_readback_impl(Device *d, Surface *s) {
    int is_bb = com_data(d->backbuffer) == s;
    if (!is_bb && !s->is_rt) return;
    if (!s->mem) s->mem = heap_alloc(s->pitch * s->height + 16, 1);
    volatile int done = 0;
    CmdReadback *c = cmd_alloc(CMD_READBACK, sizeof *c);
    c->id = is_bb ? 0 : s->gpu_id;
    c->w = s->width; c->h_ = s->height; c->fmt = s->format; c->pitch = s->pitch; c->guest_mem = s->mem;
    c->done_ptr = (uint64_t)(uintptr_t)&done;
    cmd_end();
    cmd_flush(0);
    while (!__atomic_load_n(&done, __ATOMIC_ACQUIRE)) usleep(200);   /* natively it already ran */
}

static void rec_upload_surface_impl(Device *d, Surface *s) {
    if (!s->mem || s->is_depth || com_data(d->backbuffer) == s) return;
    CmdUploadSurf *c = cmd_alloc(CMD_UPLOAD_SURF, sizeof *c + (size_t)s->width * s->height * 4);
    c->id = s->gpu_id; c->w = s->width; c->h_ = s->height;
    if (!texture_to_rgba8(s->format, HP(s->mem), s->pitch, s->width, s->height, (uint8_t *)(c + 1), NULL))
        memset(c + 1, 0, (size_t)s->width * s->height * 4);
    cmd_end();
}

static void rec_destroy_texture_impl(Texture *t) {
    if (t->sent_version == 0xFFFFFFFFu) return;   /* never reached the GPU */
    CmdDestroy *c = cmd_alloc(CMD_DESTROY_TEX, sizeof *c);
    c->id = t->gpu_id;
    cmd_end();
}

static void rec_destroy_surface_impl(Surface *s) {
    CmdDestroy *c = cmd_alloc(CMD_DESTROY_SURF, sizeof *c);
    c->id = s->gpu_id;
    cmd_end();
}

/* ------------------------------------------------------------------ locked entry points */

static void rec_clear(Device *d, uint32_t count, uint32_t rects, uint32_t flags, uint32_t color, float z, uint32_t stencil) {
    rec_enter(); rec_clear_impl(d, count, rects, flags, color, z, stencil); rec_leave();
}
static void rec_draw(Device *d, uint32_t prim, uint32_t prim_count, uint32_t start_vertex, uint32_t num_vertices,
                     const uint8_t *vertices_up, uint32_t up_stride, const void *indices, int index32, uint32_t start_index) {
    rec_enter();
    rec_draw_impl(d, prim, prim_count, start_vertex, num_vertices, vertices_up, up_stride, indices, index32, start_index);
    rec_leave();
}
static void rec_present(Device *d) { rec_enter(); rec_present_impl(d); rec_leave(); }
static void rec_readback(Device *d, Surface *s) { rec_enter(); rec_readback_impl(d, s); rec_leave(); }
static void rec_upload_surface(Device *d, Surface *s) { rec_enter(); rec_upload_surface_impl(d, s); rec_leave(); }
static void rec_destroy_texture(Texture *t) { rec_enter(); rec_destroy_texture_impl(t); rec_leave(); }
static void rec_destroy_surface(Surface *s) { rec_enter(); rec_destroy_surface_impl(s); rec_leave(); }

RenderBackend g_render_gpu = { "webgpu", rec_init, rec_clear, rec_draw, rec_present, rec_destroy_texture,
                               rec_readback, rec_upload_surface, rec_destroy_surface };
