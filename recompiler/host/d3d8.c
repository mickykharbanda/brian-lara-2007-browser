/* Direct3D 8: IDirect3D8, IDirect3DDevice8 and resources, with complete state tracking.
 * Drawing goes to g_render (headless by default). */
#include "d3d8.h"
#include "render.h"

#include <math.h>
#include <pthread.h>
#include <unistd.h>
#ifdef __EMSCRIPTEN__
#include <malloc.h>
#endif

#define W(name) static void name(CPU *c)
#define D3DERR_NOTAVAILABLE 0x8876086Au
#define D3DERR_INVALIDCALL 0x8876086Cu

RenderBackend *g_render = &g_render_headless;
uint8_t g_palettes[1024][1024];   /* PALETTEENTRY r, g, b, flags (alpha) x 256 per palette */

/* ------------------------------------------------------------------ formats */

int format_is_dxt(uint32_t f) { return f >= FMT_DXT1 && f <= FMT_DXT5; }

uint32_t format_bpp(uint32_t f) {
    switch (f) {
    case FMT_A8R8G8B8: case FMT_X8R8G8B8: case FMT_D32: case FMT_D24S8: case FMT_D24X8: case FMT_INDEX32: return 32;
    case FMT_R8G8B8: return 24;
    case FMT_R5G6B5: case FMT_X1R5G5B5: case FMT_A1R5G5B5: case FMT_A4R4G4B4: case FMT_A8L8: case FMT_V8U8:
    case FMT_D16: case FMT_INDEX16: return 16;
    case FMT_A8: case FMT_P8: case FMT_L8: return 8;
    case FMT_DXT1: return 4;
    case FMT_DXT2: case FMT_DXT3: case FMT_DXT4: case FMT_DXT5: return 8;
    default: return 32;
    }
}

static uint32_t level_pitch(uint32_t f, uint32_t w) {
    if (format_is_dxt(f)) return ((w + 3) / 4) * (f == FMT_DXT1 ? 8 : 16);
    return (w * format_bpp(f) / 8 + 3) & ~3u;
}

static uint32_t level_rows(uint32_t f, uint32_t h) { return format_is_dxt(f) ? (h + 3) / 4 : h; }

static int supported_format(uint32_t f) {
    switch (f) {
    case FMT_A8R8G8B8: case FMT_X8R8G8B8: case FMT_R5G6B5: case FMT_X1R5G5B5: case FMT_A1R5G5B5:
    case FMT_A4R4G4B4: case FMT_A8: case FMT_L8: case FMT_A8L8: case FMT_P8:
    case FMT_DXT1: case FMT_DXT2: case FMT_DXT3: case FMT_DXT4: case FMT_DXT5:
    /* no D32: GeForce cards never offered it, and the game would pick it over D24S8 and lose the stencil bits
       its shadows rely on (the renderer always has a stencil buffer anyway) */
    case FMT_D16: case FMT_D24S8: case FMT_D24X8: return 1;
    default: return 0;
    }
}

/* ------------------------------------------------------------------ interfaces (defined below) */

static ComInterface IDirect3D8_i, IDirect3DDevice8_i, IDirect3DTexture8_i, IDirect3DCubeTexture8_i,
    IDirect3DSurface8_i, IDirect3DVertexBuffer8_i, IDirect3DIndexBuffer8_i, IDirect3DSwapChain8_i,
    IDirect3DVolumeTexture8_i;

#ifdef RC_BRIAN_LARA
static ComInterface d3d9_surface, d3d9_texture, d3d9_cube;
static int g_d3d9_device;
#endif
static uint32_t g_d3d_object;
static uint32_t g_device_object;  /* the most recently created device: what resources report as their device */
Device *g_device;                 /* ...and its state */

/* ------------------------------------------------------------------ IDirect3D8 */

/* Display modes reported to the game (each in 32- and 16-bit). RC_MODES="1920x1080,2560x1440" replaces the list. */
static struct { uint32_t w, h; } g_modes[64] = {
    { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1152, 864 }, { 1280, 720 }, { 1280, 960 }, { 1280, 1024 },
    { 1600, 1200 },
};
static uint32_t g_nmodes;
static uint32_t nmodes(void) {
    if (g_nmodes) return g_nmodes;
    const char *e = getenv("RC_MODES");
    if (e) {
        for (const char *p = e; *p && g_nmodes < 64;) {
            char *q;
            uint32_t w = (uint32_t)strtoul(p, &q, 10), h = *q == 'x' ? (uint32_t)strtoul(q + 1, &q, 10) : 0;
            if (w && h) { g_modes[g_nmodes].w = w; g_modes[g_nmodes].h = h; g_nmodes++; }
            p = q + strspn(q, ", ");
            if (q == p && *p) p++;
        }
    }
#if defined(__ANDROID__) && defined(RC_BRIAN_LARA)
    /* Offer the phone's own screen as a mode too. The game checks the size it is asked for against
       this list before it uses it, so without this entry it would fall back to a 4:3 one and the
       picture would sit in black bars again. */
    if (!g_nmodes) {
        extern int render_window_size(int *, int *);
        int ww, wh;
        if (render_window_size(&ww, &wh)) { g_modes[8].w = (uint32_t)ww; g_modes[8].h = (uint32_t)wh; g_nmodes = 9; }
    }
#endif
    if (!g_nmodes) g_nmodes = 8;
    return g_nmodes;
}
#define NMODES nmodes()

W(d3d_GetAdapterCount) { RET(1, 1); }
W(d3d_RegisterSoftwareDevice) { RET(2, E_FAIL); }

W(d3d_GetAdapterIdentifier) {
    uint32_t p = ARG(3);
    memset(HP(p), 0, 1068);
    strcpy((char *)HP(p), "nv4_disp.dll");
    strcpy((char *)HP(p + 512), "NVIDIA GeForce 6800 GT");
    W64(p + 1024, 0x0006000E000A1700ull);  /* driver version 6.14.10.5888 */
    W32(p + 1032, 0x10DE);                 /* vendor: NVIDIA */
    W32(p + 1036, 0x0045);                 /* GeForce 6800 GT: games of this era match vendor/device IDs against their own lists */
    W32(p + 1040, 0);
    W32(p + 1044, 0xA2);
    W32(p + 1064, 1);                      /* WHQL */
    RET(4, S_OK);
}

static int mode_format_ok(uint32_t f) { return f == FMT_X8R8G8B8 || f == FMT_R5G6B5 || f == 0; }
W(d3d_GetAdapterModeCount) { RET(2, NMODES * 2); }
W(d3d_EnumAdapterModes) {
    uint32_t i = ARG(2), p = ARG(3);
    if (i >= NMODES * 2) RET(4, D3DERR_INVALIDCALL);
    W32(p, g_modes[i % NMODES].w); W32(p + 4, g_modes[i % NMODES].h); W32(p + 8, (uint32_t)refresh_hz());
    W32(p + 12, i < NMODES ? FMT_X8R8G8B8 : FMT_R5G6B5);
    RET(4, S_OK);
}
W(d3d_GetAdapterDisplayMode) {
    uint32_t p = ARG(2);
    W32(p, (uint32_t)g_screen_w); W32(p + 4, (uint32_t)g_screen_h); W32(p + 8, 60); W32(p + 12, FMT_X8R8G8B8);
    RET(3, S_OK);
}
W(d3d_CheckDeviceType) { RET(6, mode_format_ok(ARG(3)) ? S_OK : D3DERR_NOTAVAILABLE); }
W(d3d_CheckDeviceFormat) {
    uint32_t r = supported_format(ARG(6)) ? S_OK : D3DERR_NOTAVAILABLE;
    if (g_log_d3d) fprintf(stderr, "[d3d] CheckDeviceFormat(usage %x, rtype %u, fmt %u) = %s\n", ARG(4), ARG(5),
                           ARG(6), r ? "no" : "ok");
    RET(7, r);
}
/* Anti-aliasing: the game's menu offers 2x, 4x and 8x and drops a level the device rejects. WebGPU only
   guarantees 4x, so all three are accepted and rendered at 4x. */
W(d3d_CheckDeviceMultiSampleType) { uint32_t t = ARG(5);
    if (getenv("RC_LOG_MSAA")) fprintf(stderr, "[d3d] CheckDeviceMultiSampleType(fmt %u, windowed %u, type %u)\n", ARG(3), ARG(4), t);
    RET(6, t <= 1 || t == 2 || t == 4 || t == 8 ? S_OK : D3DERR_NOTAVAILABLE); }
/* D3DPRESENT_PARAMETERS.MultiSampleType -> back buffer samples; RC_MSAA=0|4 overrides the game's choice */
static uint32_t msaa_samples(uint32_t type) {
    const char *e = getenv("RC_MSAA");
    if (e) type = (uint32_t)atoi(e);
    return type >= 2 ? 4 : 1;
}
W(d3d_CheckDepthStencilMatch) { RET(6, S_OK); }

static void fill_caps(uint32_t p) {
    memset(HP(p), 0, 212);
    W32(p + 0, 1);                         /* D3DDEVTYPE_HAL */
    W32(p + 8, 0x00020000);                /* Caps: READ_SCANLINE */
    W32(p + 12, 0x20000000 | 0x00080000 | 0x00020000);  /* DYNAMICTEXTURES | CANRENDERWINDOWED | FULLSCREENGAMMA */
    W32(p + 16, 0x20);                     /* Caps3 */
    W32(p + 20, 0x80000001u);              /* presentation intervals: IMMEDIATE | ONE */
    W32(p + 24, 1);                        /* CursorCaps */
    W32(p + 28, 0x001BBEF0);               /* DevCaps: HW T&L, HW raster, pure device, ... */
    W32(p + 32, 0x0000FFF2);               /* PrimitiveMiscCaps */
    W32(p + 36, 0x00732191);               /* RasterCaps: dither, ztest, fog, mip LOD bias, aniso, w/z fog */
    W32(p + 40, 0xFF); W32(p + 44, 0x1FFF); W32(p + 48, 0x1FFF); W32(p + 52, 0xFF);
    W32(p + 56, 0x00084208);               /* ShadeCaps */
    W32(p + 60, 0x0001EC45);               /* TextureCaps (no POW2/SQUAREONLY restrictions) */
    W32(p + 64, 0x07030700); W32(p + 68, 0x07030700); W32(p + 72, 0x07030700);
    W32(p + 76, 0x3F); W32(p + 80, 0x3F); W32(p + 84, 0x1F);
    W32(p + 88, 4096); W32(p + 92, 4096); W32(p + 96, 256); W32(p + 100, 8192); W32(p + 104, 4096);
    W32(p + 108, 16);
    WF32(p + 112, 1e10f);
    WF32(p + 116, -8192.f); WF32(p + 120, -8192.f); WF32(p + 124, 8192.f); WF32(p + 128, 8192.f);
    W32(p + 136, 0xFF);                    /* StencilCaps */
    W32(p + 140, 8 | 0x00100000);          /* FVFCaps: 8 texcoord sets, PSIZE */
    W32(p + 144, 0x03FFFFFF);              /* TextureOpCaps */
    W32(p + 148, 8); W32(p + 152, 4);      /* blend stages, simultaneous textures */
    W32(p + 156, 0x7B);                    /* VertexProcessingCaps */
    W32(p + 160, 8); W32(p + 164, 6); W32(p + 168, 4); W32(p + 172, 0);
    WF32(p + 176, 64.f);
    W32(p + 180, 0xFFFFF); W32(p + 184, 0xFFFFF); W32(p + 188, 16); W32(p + 192, 255);
    W32(p + 196, 0xFFFE0101);              /* vs_1_1 */
    W32(p + 200, 96);
    W32(p + 204, 0xFFFF0101);              /* ps_1_1 */
    WF32(p + 208, 1.f);
}
W(d3d_GetDeviceCaps) { fill_caps(ARG(3)); RET(4, S_OK); }
W(d3d_GetAdapterMonitor) { RET(2, 0x00070001u); }

static uint32_t new_surface(uint32_t fmt, uint32_t w, uint32_t h, int rt, int depth, int with_mem);
#ifndef __EMSCRIPTEN__
void settings_apply_to_game(uint32_t pp, const uint32_t regs[4]);   /* settings.c: saved display settings */
void settings_poll(uint32_t frame);
#endif
void widescreen_frame(void);   /* widescreen.c */
static void create_device(CPU *c, int d3d9) {
    uint32_t pp = ARG(5), out = ARG(6);
#ifndef __EMSCRIPTEN__
    {   /* before anything reads the parameters; the caller's callee-saved registers lead to the game's settings */
        const uint32_t regs[4] = { c->esi, c->edi, c->ebx, c->ebp };
        settings_apply_to_game(pp, regs);
    }
#endif
    Device *d = calloc(1, sizeof *d);
    d->width = R32(pp) ? R32(pp) : (uint32_t)g_screen_w;
    d->height = R32(pp + 4) ? R32(pp + 4) : (uint32_t)g_screen_h;
    d->backbuffer_format = R32(pp + 8) ? R32(pp + 8) : FMT_X8R8G8B8;
    uint32_t window_offset = d3d9 ? 28u : 24u;
    d->windowed = R32(pp + window_offset + 4);
    d->depth_format = R32(pp + window_offset + 8) ? R32(pp + window_offset + 12) : 0;
    d->hwnd = R32(pp + window_offset) ? R32(pp + window_offset) : ARG(3);
    d->msaa = msaa_samples(R32(pp + 16));
    d->d3d = THIS;
    fprintf(stderr, "[d3d] CreateDevice: %ux%u fmt %u, %s, backbuffers %u, multisample %u, swap %u, depth %u, "
            "behavior %x, flags %x (params at %08x)\n", d->width, d->height, d->backbuffer_format, d->windowed ? "windowed" : "fullscreen",
            R32(pp + 12), R32(pp + 16), R32(pp + 20), d->depth_format, ARG(4), R32(pp + 40), pp);
    if (R32(pp) == 0) { W32(pp, d->width); W32(pp + 4, d->height); }
#ifdef RC_BRIAN_LARA
    g_d3d9_device = d3d9;
#endif
    d->backbuffer = new_surface(d->backbuffer_format, d->width, d->height, 1, 0, 0);
    if (d->depth_format) d->depth = new_surface(d->depth_format, d->width, d->height, 0, 1, 0);
    d->st.render_target = d->backbuffer;
    d->st.depth_stencil = d->depth;
    /* Direct3D 8's documented default states (D3DRENDERSTATETYPE / D3DTEXTURESTAGESTATETYPE numbering) */
    uint32_t *rs = d->st.rs;
    rs[7] = d->depth ? 1 : 0;            /* ZENABLE */
    rs[8] = 3;                           /* FILLMODE: solid */
    rs[9] = 2;                           /* SHADEMODE: gouraud */
    rs[14] = 1;                          /* ZWRITEENABLE */
    rs[19] = 2; rs[20] = 1;              /* SRCBLEND one, DESTBLEND zero */
    rs[22] = 3;                          /* CULLMODE: ccw */
    rs[23] = 4;                          /* ZFUNC: lessequal */
    rs[25] = 8;                          /* ALPHAFUNC: always */
    rs[53] = rs[54] = rs[55] = 1;        /* STENCILFAIL / ZFAIL / PASS: keep */
    rs[56] = 8;                          /* STENCILFUNC: always */
    rs[58] = rs[59] = 0xFFFFFFFFu;       /* STENCILMASK / STENCILWRITEMASK */
    rs[60] = 0xFFFFFFFFu;                /* TEXTUREFACTOR */
    rs[136] = 1;                         /* CLIPPING */
    rs[137] = 1;                         /* LIGHTING */
    rs[141] = 1;                         /* COLORVERTEX */
    rs[145] = 1; rs[146] = 2;            /* DIFFUSE/SPECULARMATERIALSOURCE: color1 / color2 */
    rs[154] = 0x3F800000;                /* POINTSIZE 1.0 */
    rs[155] = 0x3F800000;                /* POINTSIZE_MIN 1.0 */
    rs[161] = 1;                         /* MULTISAMPLEANTIALIAS */
    rs[162] = 0xFFFFFFFFu;               /* MULTISAMPLEMASK */
    rs[168] = 0xF;                       /* COLORWRITEENABLE */
    rs[171] = 1;                         /* BLENDOP: add */
    for (int s = 0; s < 8; s++) {
        uint32_t *t = d->st.tss[s];
        t[1] = s == 0 ? 4 : 1;           /* COLOROP: modulate / disable */
        t[2] = 2; t[3] = 1;              /* COLORARG1 texture, COLORARG2 current */
        t[4] = s == 0 ? 2 : 1;           /* ALPHAOP: selectarg1 / disable */
        t[5] = 2; t[6] = 1;              /* ALPHAARG1 texture, ALPHAARG2 current */
        t[11] = (uint32_t)s;             /* TEXCOORDINDEX */
        t[13] = t[14] = t[25] = 1;       /* ADDRESSU/V/W: wrap */
        t[16] = t[17] = 1; t[18] = 0;    /* MAG/MINFILTER point, MIPFILTER none */
        t[26] = 1;                       /* COLORARG0 current */
    }
    for (int i = 0; i < MAX_TS; i++)
        for (int k = 0; k < 4; k++) d->st.transform[i][k * 5] = 1.f;
    d->st.viewport.w = d->width; d->st.viewport.h = d->height; d->st.viewport.maxz = 1.f;
    if (g_render->init) g_render->init(d);
#ifdef RC_BRIAN_LARA
    extern ComInterface brian_d3d9_device;
    ComInterface *iface = d3d9 ? &brian_d3d9_device : &IDirect3DDevice8_i;
#else
    ComInterface *iface = &IDirect3DDevice8_i;
#endif
    g_device_object = com_new(iface, RT_DEVICE, d);
    g_device = d;
    W32(out, g_device_object);
    RET(7, S_OK);
}

W(d3d_CreateDevice) { create_device(c, 0); }

static const ComMethod d3d_methods[] = {
    { "QueryInterface", 2, com_QueryInterface }, { "AddRef", 0, com_AddRef }, { "Release", 0, com_Release },
    { "RegisterSoftwareDevice", 1, d3d_RegisterSoftwareDevice }, { "GetAdapterCount", 0, d3d_GetAdapterCount },
    { "GetAdapterIdentifier", 3, d3d_GetAdapterIdentifier }, { "GetAdapterModeCount", 1, d3d_GetAdapterModeCount },
    { "EnumAdapterModes", 3, d3d_EnumAdapterModes }, { "GetAdapterDisplayMode", 2, d3d_GetAdapterDisplayMode },
    { "CheckDeviceType", 5, d3d_CheckDeviceType }, { "CheckDeviceFormat", 6, d3d_CheckDeviceFormat },
    { "CheckDeviceMultiSampleType", 5, d3d_CheckDeviceMultiSampleType },
    { "CheckDepthStencilMatch", 5, d3d_CheckDepthStencilMatch }, { "GetDeviceCaps", 3, d3d_GetDeviceCaps },
    { "GetAdapterMonitor", 1, d3d_GetAdapterMonitor }, { "CreateDevice", 6, d3d_CreateDevice },
};
static ComInterface IDirect3D8_i = { "IDirect3D8", d3d_methods, 16, 0 };

void w_Direct3DCreate8(CPU *c) {
    fprintf(stderr, "[d3d] Direct3DCreate8(%u) -> headless Direct3D 8 (%s backend)\n", ARG(0), g_render->name);
    g_d3d_object = com_new(&IDirect3D8_i, RT_D3D, NULL);  /* the game creates one, releases it, creates another */
    RET(1, g_d3d_object);
}

#ifdef RC_BRIAN_LARA
/* D3D9 adapter discovery shares the host's mode list, but has its own ABI. */
W(d3d9_GetAdapterIdentifier) {
    if (ARG(1) != 0 || !ARG(3)) RET(4, D3DERR_INVALIDCALL);
    uint32_t p = ARG(3);
    memset(HP(p), 0, 1100);
    strcpy((char *)HP(p), "WebGPU");
    strcpy((char *)HP(p + 512), "Browser graphics adapter");
    strcpy((char *)HP(p + 1024), "\\.\\DISPLAY1");
    RET(4, S_OK);
}
W(d3d9_GetAdapterModeCount) {
    RET(3, ARG(1) == 0 && mode_format_ok(ARG(2)) ? NMODES : 0);
}
W(d3d9_EnumAdapterModes) {
    uint32_t i = ARG(3), p = ARG(4);
    if (ARG(1) || !mode_format_ok(ARG(2)) || i >= NMODES || !p) RET(5, D3DERR_INVALIDCALL);
    W32(p, g_modes[i].w); W32(p + 4, g_modes[i].h);
    W32(p + 8, (uint32_t)refresh_hz()); W32(p + 12, ARG(2));
    RET(5, S_OK);
}
static void fill_caps9(uint32_t p) {
    memset(HP(p), 0, 304);
    fill_caps(p);
    W32(p + 32, R32(p + 32) & ~0x1000u); /* D3DPMISCCAPS_NULLREFERENCE */
}
W(d3d9_GetDeviceCaps) {
    uint32_t p = ARG(3);
    if (ARG(1) || !p) RET(4, D3DERR_INVALIDCALL);
    fill_caps9(p);
    RET(4, S_OK);
}
W(d3d9_CheckDeviceMultiSampleType) {
    if (ARG(6)) W32(ARG(6), 1);
    RET(7, ARG(5) == 0 ? S_OK : D3DERR_NOTAVAILABLE);
}
W(d3d9_CheckDeviceFormatConversion) {
    RET(5, ARG(3) == ARG(4) ? S_OK : D3DERR_NOTAVAILABLE);
}
W(d3d9_CreateDevice) {
    if (ARG(1) || !ARG(5) || !ARG(6)) RET(7, D3DERR_INVALIDCALL);
    create_device(c, 1);
}
static const ComMethod d3d9_methods[] = {
    { "QueryInterface", 2, com_QueryInterface }, { "AddRef", 0, com_AddRef }, { "Release", 0, com_Release },
    { "RegisterSoftwareDevice", 1, d3d_RegisterSoftwareDevice }, { "GetAdapterCount", 0, d3d_GetAdapterCount },
    { "GetAdapterIdentifier", 3, d3d9_GetAdapterIdentifier }, { "GetAdapterModeCount", 2, d3d9_GetAdapterModeCount },
    { "EnumAdapterModes", 4, d3d9_EnumAdapterModes }, { "GetAdapterDisplayMode", 2, d3d_GetAdapterDisplayMode },
    { "CheckDeviceType", 5, d3d_CheckDeviceType }, { "CheckDeviceFormat", 6, d3d_CheckDeviceFormat },
    { "CheckDeviceMultiSampleType", 6, d3d9_CheckDeviceMultiSampleType },
    { "CheckDepthStencilMatch", 5, d3d_CheckDepthStencilMatch },
    { "CheckDeviceFormatConversion", 4, d3d9_CheckDeviceFormatConversion },
    { "GetDeviceCaps", 3, d3d9_GetDeviceCaps }, { "GetAdapterMonitor", 1, d3d_GetAdapterMonitor },
    { "CreateDevice", 6, d3d9_CreateDevice },
};
static ComInterface d3d9_interface = {
    "IDirect3D9", d3d9_methods, sizeof d3d9_methods / sizeof d3d9_methods[0], 0
};

void w_Direct3DCreate9(CPU *c) {
    fprintf(stderr, "[d3d9] Direct3DCreate9(%u)\n", ARG(0));
    RET(1, com_new(&d3d9_interface, RT_D3D, NULL));
}
#endif

/* ------------------------------------------------------------------ resources */

static Device *dev(CPU *c) { return com_data(THIS); }

uint32_t gpu_new_id(void) {
    static uint32_t next = 1;
    return __atomic_fetch_add(&next, 1, __ATOMIC_SEQ_CST);
}

static uint32_t new_surface(uint32_t fmt, uint32_t w, uint32_t h, int rt, int depth, int with_mem) {
    Surface *s = calloc(1, sizeof *s);
    s->gpu_id = gpu_new_id();
    s->format = fmt; s->width = w; s->height = h;
    s->pitch = level_pitch(fmt, w);
    s->is_rt = rt; s->is_depth = depth;
    if (with_mem || rt || depth) s->mem = heap_alloc(s->pitch * level_rows(fmt, h) + 16, 1);
#ifdef RC_BRIAN_LARA
    if (g_d3d9_device) return com_new(&d3d9_surface, RT_SURFACE, s);
#endif
    return com_new(&IDirect3DSurface8_i, RT_SURFACE, s);
}

static uint32_t create_texture(uint32_t w, uint32_t h, uint32_t levels, uint32_t usage, uint32_t fmt,
                               uint32_t pool, int cube) {
    Texture *t = calloc(1, sizeof *t);
    t->gpu_id = gpu_new_id();
    t->sent_version = 0xFFFFFFFFu;
    t->type = cube ? RT_CUBETEXTURE : RT_TEXTURE;
    t->format = fmt; t->usage = usage; t->pool = pool; t->width = w; t->height = h;
    t->faces = cube ? 6 : 1;
    uint32_t maxlev = 1;
    for (uint32_t x = w > h ? w : h; x > 1; x >>= 1) maxlev++;
    t->levels = (levels == 0 || levels > maxlev) ? maxlev : levels;
    for (uint32_t l = 0; l < t->levels; l++) {
        uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
        t->lw[l] = lw; t->lh[l] = lh;
        t->pitch[l] = level_pitch(fmt, lw);
        t->size[l] = t->pitch[l] * level_rows(fmt, lh);
        for (uint32_t f = 0; f < t->faces; f++) t->mem[f][l] = heap_alloc(t->size[l] + 16, 1);
    }
    ComInterface *iface = cube ? &IDirect3DCubeTexture8_i : &IDirect3DTexture8_i;
#ifdef RC_BRIAN_LARA
    if (g_d3d9_device) iface = cube ? &d3d9_cube : &d3d9_texture;
#endif
    uint32_t g = com_new(iface, t->type, t);
    if (g_log_d3d) fprintf(stderr, "[d3d] Create%sTexture %ux%u levels %u fmt %x usage %x pool %u -> %08x\n",
                           cube ? "Cube" : "", w, h, t->levels, fmt, usage, pool, g);
    return g;
}

/* ------------------------------------------------------------------ IDirect3DDevice8 */

W(dev_TestCooperativeLevel) { RET(1, S_OK); }
W(dev_GetAvailableTextureMem) { RET(1, 256u << 20); }
W(dev_ResourceManagerDiscardBytes) { RET(2, S_OK); }
W(dev_GetDirect3D) { W32(ARG(1), dev(c)->d3d); RET(2, S_OK); }
W(dev_GetDeviceCaps) { fill_caps(ARG(1)); RET(2, S_OK); }
W(dev_GetDisplayMode) {
    Device *d = dev(c);
    uint32_t p = ARG(1);
    W32(p, d->width); W32(p + 4, d->height); W32(p + 8, 60); W32(p + 12, d->backbuffer_format);
    RET(2, S_OK);
}
W(dev_GetCreationParameters) {
    uint32_t p = ARG(1);
    W32(p, 0); W32(p + 4, 1); W32(p + 8, dev(c)->hwnd); W32(p + 12, 0x40);
    RET(2, S_OK);
}
W(dev_Reset) {
    Device *d = dev(c);
    uint32_t pp = ARG(1);
    fprintf(stderr, "[d3d] Reset to %ux%u, multisample %u (params at %08x)\n", R32(pp), R32(pp + 4), R32(pp + 16), pp);
    if (R32(pp)) { d->width = R32(pp); d->height = R32(pp + 4); }
    d->msaa = msaa_samples(R32(pp + 16));
    RET(2, S_OK);
}
/* Determinism checks: RC_HASH_LOG=<file> writes a hash of the game's global data (the executable's
   writable sections, g_state_lo-g_state_hi) every frame; RC_SNAPSHOT=<frame>,... writes that memory raw to
   <RC_SNAPSHOT_DIR or /tmp>/rc_state_<frame>.bin, to diff two runs at their first differing frame. */
static uint64_t state_hash_globals(void) {
    uint64_t h = 1469598103934665603ull;   /* FNV-1a over 8-byte words */
    for (uint32_t a = g_state_lo; a + 8 <= g_state_hi; a += 8) { h ^= R64(a); h *= 1099511628211ull; }
    return h;
}
static void state_hash_tick(uint32_t frame) {
    static FILE *log = (FILE *)1;
    static const char *snap = (const char *)1;
    if (log == (FILE *)1) { const char *p = getenv("RC_HASH_LOG"); log = p ? fopen(p, "w") : NULL; }
    if (snap == (const char *)1) snap = getenv("RC_SNAPSHOT");
    if (log) {
        uint64_t h = state_hash_globals();
        extern uint32_t g_det_sleeps, g_det_waits, g_det_reads;
        fprintf(log, "%u %016llx sleeps=%u waits=%u reads=%u t=%.6f\n", frame, (unsigned long long)h, g_det_sleeps,
                g_det_waits, g_det_reads, guest_peek_seconds());
        /* RC_HASH_ALL=N: every N frames also the heap and VirtualAlloc'd memory (thread stacks, game pools) */
        static int every = -1;
        if (every < 0) every = getenv("RC_HASH_ALL") ? atoi(getenv("RC_HASH_ALL")) : 0;
        if (every > 0 && frame % (uint32_t)every == 0) {
            extern void guest_mem_ranges(uint32_t r[4]);
            uint32_t r[4];
            guest_mem_ranges(r);
            uint64_t hh = 1469598103934665603ull, hv = hh;
            for (uint32_t a = r[0]; a + 8 <= r[1]; a += 8) { hh ^= R64(a); hh *= 1099511628211ull; }
            for (uint32_t a = r[2]; a + 8 <= r[3]; a += 8) {
                uint32_t skip = (a & 0xffff) ? 0 : guest_view_end(a);   /* views start on 64 KB boundaries */
                if (skip) { a = skip - 8; continue; }
                hv ^= R64(a); hv *= 1099511628211ull;
            }
            fprintf(log, "%u heap %016llx %u MB valloc %016llx %u MB\n", frame, (unsigned long long)hh, (r[1] - r[0]) >> 20,
                    (unsigned long long)hv, (r[3] - r[2]) >> 20);
        }
        fflush(log);
    }
    if (snap) {
        char tmp[16];
        snprintf(tmp, sizeof tmp, "%u", frame);
        for (const char *p = strstr(snap, tmp); p; p = strstr(p + 1, tmp)) {
            size_t n = strlen(tmp);
            if ((p != snap && p[-1] != ',') || (p[n] && p[n] != ',')) continue;
            char path[512];
            snprintf(path, sizeof path, "%s/rc_state_%u.bin", getenv("RC_SNAPSHOT_DIR") ? getenv("RC_SNAPSHOT_DIR") : "/tmp", frame);
            FILE *f = fopen(path, "wb");
            if (f) { fwrite(HP(g_state_lo), 1, g_state_hi - g_state_lo, f); fclose(f); }
            if (getenv("RC_SNAPSHOT_HEAP")) {   /* also the heap, as rc_heap_<frame>.bin */
                extern void guest_mem_ranges(uint32_t r[4]);
                uint32_t r[4];
                guest_mem_ranges(r);
                snprintf(path, sizeof path, "%s/rc_heap_%u.bin", getenv("RC_SNAPSHOT_DIR") ? getenv("RC_SNAPSHOT_DIR") : "/tmp", frame);
                if ((f = fopen(path, "wb"))) { fwrite(HP(r[0]), 1, r[1] - r[0], f); fclose(f); }
            }
            break;
        }
    }
}

W(dev_Present) {
    Device *d = dev(c);
    d->frame++;
    extern void input_script_tick(uint32_t frame);
    extern void dump_tick(uint32_t frame);
    input_script_tick(d->frame);
    dump_tick(d->frame);
    extern void netplay_frame(uint32_t frame, uint64_t (*state_hash)(void));
    netplay_frame(d->frame, state_hash_globals);   /* lockstep: exchange and apply pad inputs */
    {   /* debugging: RC_WATCH="frame:addr" (hex addr) arms a write watchpoint (watch.c) from that frame */
        static const char *w = (const char *)1;
        if (w == (const char *)1) w = getenv("RC_WATCH");
        if (w && d->frame >= (uint32_t)atoi(w) && d->frame < (uint32_t)atoi(w) + 60) {   /* re-armed each frame for 60 */
            extern void watch_arm(uint32_t addr);
            const char *colon = strchr(w, ':');
            if (colon) watch_arm((uint32_t)strtoul(colon + 1, NULL, 16));
        }
    }
    vclock_frame();
#ifndef __EMSCRIPTEN__
    settings_poll(d->frame);   /* remember Display Options changes */
#endif
    widescreen_frame();        /* the cameras' aspect ratio */
    state_hash_tick(d->frame);
    static int exit_frame = -1;   /* RC_EXIT_FRAME=N: quit after frame N (benchmarks, determinism checks) */
    if (exit_frame < 0) exit_frame = getenv("RC_EXIT_FRAME") ? atoi(getenv("RC_EXIT_FRAME")) : 0;
    if (exit_frame && d->frame >= (uint32_t)exit_frame) {
        fprintf(stderr, "[exit] frame %u after %.2f s\n", d->frame, host_seconds() - 60.0);
        exit(0);
    }
    static double last_t;
    static uint32_t last_f;
    static int fps_log = -1;
    if (fps_log < 0) fps_log = getenv("RC_LOG_FPS") != NULL;
    double now = host_seconds();
    if (fps_log && now - last_t >= 2.0) {
        if (last_t) fprintf(stderr, "[fps] %.1f  (frame %u, %u draws in the last frame)\n",
                            (d->frame - last_f) / (now - last_t), d->frame, d->draws_this_frame);
        extern void guest_mem_stats(uint32_t *, uint32_t *);
        uint32_t hu, vu;
        guest_mem_stats(&hu, &vu);
        extern size_t g_gpu_tex_bytes;
        extern uint32_t g_gpu_bind_groups_made, g_gpu_pipelines_made;
        size_t host_used = 0, host_arena = 0;
#ifdef __EMSCRIPTEN__
        struct mallinfo mi = mallinfo();   /* the guest space is one block in here, so it counts in both */
        host_used = mi.uordblks; host_arena = mi.arena;
#endif
        fprintf(stderr, "[mem] guest heap %u MB, virtual allocations %u MB, host malloc %zu MB (arena %zu MB), GPU textures %zu MB, "
                "bind groups made %u, pipelines made %u, live COM objects %d\n", hu >> 20, vu >> 20, host_used >> 20,
                host_arena >> 20, g_gpu_tex_bytes >> 20, g_gpu_bind_groups_made, g_gpu_pipelines_made, com_live_count());
        last_t = now; last_f = d->frame;
    }
    if (g_render->present) g_render->present(d);
    if (g_log_d3d && (d->frame <= 3 || d->frame % 300 == 0))
        fprintf(stderr, "[d3d] Present: frame %u, %u draws\n", d->frame, d->draws_this_frame);
    d->draws_this_frame = 0;
    RET(5, S_OK);
}
W(dev_GetBackBuffer) {
    Device *d = dev(c);
    ComObj *o = com_get(d->backbuffer);
    if (o) o->refs++;
    W32(ARG(3), d->backbuffer);
    RET(4, S_OK);
}
W(dev_GetRasterStatus) { W32(ARG(1), 1); W32(ARG(1) + 4, 0); RET(2, S_OK); }
W(dev_SetGammaRamp) { RET(3, S_OK); }
W(dev_GetGammaRamp) {
    for (int i = 0; i < 256; i++) for (int k = 0; k < 3; k++) W16(ARG(1) + 512u * k + 2u * i, (uint16_t)(i * 257));
    RET(2, S_OK);
}
W(dev_CreateTexture) {
    W32(ARG(7), create_texture(ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), 0));
    RET(8, S_OK);
}
W(dev_CreateCubeTexture) {
    W32(ARG(6), create_texture(ARG(1), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), 1));
    RET(7, S_OK);
}
W(dev_CreateVolumeTexture) {
    fprintf(stderr, "[d3d] CreateVolumeTexture is not supported\n");
    RET(9, D3DERR_NOTAVAILABLE);
}
static uint32_t create_buffer(int index, uint32_t len, uint32_t usage, uint32_t fvf_fmt, uint32_t pool) {
    Buffer *b = calloc(1, sizeof *b);
    b->index = index; b->size = len; b->usage = usage; b->fvf_or_format = fvf_fmt; b->pool = pool;
    b->mem = heap_alloc(len + 16, 1);
    return com_new(index ? &IDirect3DIndexBuffer8_i : &IDirect3DVertexBuffer8_i,
                   index ? RT_INDEXBUFFER : RT_VERTEXBUFFER, b);
}
W(dev_CreateVertexBuffer) { W32(ARG(5), create_buffer(0, ARG(1), ARG(2), ARG(3), ARG(4))); RET(6, S_OK); }
W(dev_CreateIndexBuffer) { W32(ARG(5), create_buffer(1, ARG(1), ARG(2), ARG(3), ARG(4))); RET(6, S_OK); }
W(dev_CreateRenderTarget) { W32(ARG(6), new_surface(ARG(3), ARG(1), ARG(2), 1, 0, 1)); RET(7, S_OK); }
W(dev_CreateDepthStencilSurface) { W32(ARG(5), new_surface(ARG(3), ARG(1), ARG(2), 0, 1, 0)); RET(6, S_OK); }
W(dev_CreateImageSurface) { W32(ARG(4), new_surface(ARG(3), ARG(1), ARG(2), 0, 0, 1)); RET(5, S_OK); }
W(dev_CreateAdditionalSwapChain) { RET(3, D3DERR_NOTAVAILABLE); }

static void touch_container(Surface *s) {
    Texture *t = s->container ? com_data(s->container) : NULL;
    if (t) t->version++;
}
static int is_gpu_surface(Device *d, Surface *s) { return s && (s->is_rt || com_data(d->backbuffer) == s); }

#ifdef RC_BRIAN_LARA
void w_D3DXLoadSurfaceFromSurface(CPU *c) {
    ComObj *dst_obj = com_get(ARG(0)), *src_obj = com_get(ARG(3));
    if (!dst_obj || !src_obj || dst_obj->type != RT_SURFACE || src_obj->type != RT_SURFACE ||
        ARG(1) || ARG(2) || ARG(4) || ARG(5))
        RET(8, D3DERR_INVALIDCALL);
    Surface *dst = com_data(ARG(0)), *src = com_data(ARG(3));
    if (!src || !dst || src->is_depth || dst->is_depth ||
        src->width != dst->width || src->height != dst->height)
        RET(8, D3DERR_INVALIDCALL);

    if (g_device && is_gpu_surface(g_device, src) && g_render->readback)
        g_render->readback(g_device, src);
    if (!src->mem) RET(8, D3DERR_INVALIDCALL);
    if (!dst->mem)
        dst->mem = heap_alloc(dst->pitch * level_rows(dst->format, dst->height) + 16, 1);
    uint32_t key = ARG(7);
    if (src->format == dst->format && !key) {
        uint32_t row_bytes = level_pitch(src->format, src->width);
        for (uint32_t y = 0; y < level_rows(src->format, src->height); ++y)
            memmove(HP(dst->mem + y * dst->pitch), HP(src->mem + y * src->pitch), row_bytes);
    } else if (dst->format == FMT_A8R8G8B8 || dst->format == FMT_X8R8G8B8) {
        uint8_t *rgba = malloc((size_t)src->width * src->height * 4);
        if (!rgba) RET(8, 0x8007000eu);
        if (!texture_to_rgba8(src->format, HP(src->mem), src->pitch, src->width, src->height, rgba, NULL)) {
            free(rgba);
            RET(8, D3DERR_INVALIDCALL);
        }
        for (uint32_t y = 0; y < dst->height; ++y) {
            uint8_t *out = HP(dst->mem + y * dst->pitch);
            const uint8_t *pixel = rgba + (size_t)y * dst->width * 4;
            for (uint32_t x = 0; x < dst->width; ++x, pixel += 4, out += 4) {
                uint32_t argb = ((uint32_t)pixel[3] << 24) | ((uint32_t)pixel[0] << 16) |
                    ((uint32_t)pixel[1] << 8) | pixel[2];
                if (key && argb == key) argb = 0;
                if (dst->format == FMT_X8R8G8B8) argb |= 0xff000000u;
                memcpy(out, &argb, sizeof argb);
            }
        }
        free(rgba);
    } else {
        RET(8, D3DERR_INVALIDCALL);
    }
    touch_container(dst);
    if (dst->is_rt && g_device && g_render->upload_surface) g_render->upload_surface(g_device, dst);
    RET(8, S_OK);
}
#endif

W(dev_CopyRects) {
    Device *dv = dev(c);
    Surface *src = com_data(ARG(1)), *dst = com_data(ARG(4));
    uint32_t n = ARG(3);
    if (is_gpu_surface(dv, src) && g_render->readback) g_render->readback(dv, src);   /* GPU contents -> memory */
    if (dst && !dst->mem) dst->mem = heap_alloc(dst->pitch * level_rows(dst->format, dst->height) + 16, 1);
    if (!src || !dst || !src->mem || !dst->mem ||
        (src->format != dst->format && format_bpp(src->format) != format_bpp(dst->format)))
        RET(6, S_OK);
    uint32_t bpp = format_bpp(src->format);
    int dxt = format_is_dxt(src->format);
    for (uint32_t i = 0; i < (n ? n : 1); i++) {
        uint32_t x0 = 0, y0 = 0, x1 = src->width, y1 = src->height, dx = 0, dy = 0;
        if (ARG(2)) { uint32_t r = ARG(2) + 16 * i; x0 = R32(r); y0 = R32(r + 4); x1 = R32(r + 8); y1 = R32(r + 12); }
        if (ARG(5)) { dx = R32(ARG(5) + 8 * i); dy = R32(ARG(5) + 8 * i + 4); } else { dx = x0; dy = y0; }
        if (dxt) { x0 /= 4; x1 = (x1 + 3) / 4; y0 /= 4; y1 = (y1 + 3) / 4; dx /= 4; dy /= 4; bpp *= 16; }
        uint32_t row = (x1 - x0) * bpp / 8;
        for (uint32_t y = y0; y < y1; y++)
            memcpy(HP(dst->mem + (dy + y - y0) * dst->pitch + dx * bpp / 8), HP(src->mem + y * src->pitch + x0 * bpp / 8), row);
    }
    touch_container(dst);
    if (dst->is_rt && g_render->upload_surface) g_render->upload_surface(dv, dst);
    RET(6, S_OK);
}
W(dev_UpdateTexture) {
    Texture *s = com_data(ARG(1)), *d = com_data(ARG(2));
    if (s && d && s->format == d->format)
        for (uint32_t f = 0; f < d->faces; f++)
            for (uint32_t l = 0; l < d->levels && l < s->levels; l++)
                memcpy(HP(d->mem[f][l]), HP(s->mem[f][l]), d->size[l] < s->size[l] ? d->size[l] : s->size[l]);
    if (d) d->version++;
    RET(3, S_OK);
}
W(dev_GetFrontBuffer) { RET(2, S_OK); }
W(dev_SetRenderTarget) {
    Device *d = dev(c);
    if (ARG(1)) {
        d->st.render_target = ARG(1);
        Surface *rt = com_data(ARG(1));   /* Direct3D resets the viewport to the whole new target */
        if (rt) { d->st.viewport.x = d->st.viewport.y = 0; d->st.viewport.w = rt->width; d->st.viewport.h = rt->height;
                  d->st.viewport.minz = 0.f; d->st.viewport.maxz = 1.f; }
    }
    d->st.depth_stencil = ARG(2);
    RET(3, S_OK);
}
static void out_addref(uint32_t out, uint32_t obj) {
    ComObj *o = com_get(obj);
    if (o) o->refs++;
    W32(out, obj);
}
W(dev_GetRenderTarget) { out_addref(ARG(1), dev(c)->st.render_target); RET(2, S_OK); }
W(dev_GetDepthStencilSurface) {
    uint32_t ds = dev(c)->st.depth_stencil;
    out_addref(ARG(1), ds);
    RET(2, ds ? S_OK : 0x8876086Au);
}
W(dev_BeginScene) { RET(1, S_OK); }
W(dev_EndScene) { RET(1, S_OK); }
W(dev_Clear) {
    if (g_render->clear) {
        float z;
        uint32_t zbits = ARG(5);
        memcpy(&z, &zbits, 4);
        g_render->clear(dev(c), ARG(1), ARG(2), ARG(3), ARG(4), z, ARG(6));
    }
    RET(7, S_OK);
}
static uint32_t ts_index(uint32_t t) { return t < MAX_TS ? t : MAX_TS - 1; }
W(dev_SetTransform) { memcpy(dev(c)->st.transform[ts_index(ARG(1))], HP(ARG(2)), 64); RET(3, S_OK); }
W(dev_GetTransform) { memcpy(HP(ARG(2)), dev(c)->st.transform[ts_index(ARG(1))], 64); RET(3, S_OK); }
W(dev_MultiplyTransform) {
    float *m = dev(c)->st.transform[ts_index(ARG(1))], r[16], b[16];
    memcpy(b, HP(ARG(2)), 64);
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) {
        float s = 0; for (int k = 0; k < 4; k++) s += m[i * 4 + k] * b[k * 4 + j]; r[i * 4 + j] = s;
    }
    memcpy(m, r, 64);
    RET(3, S_OK);
}
W(dev_SetViewport) { memcpy(&dev(c)->st.viewport, HP(ARG(1)), 24); RET(2, S_OK); }
W(dev_GetViewport) { memcpy(HP(ARG(1)), &dev(c)->st.viewport, 24); RET(2, S_OK); }
W(dev_SetMaterial) { memcpy(dev(c)->st.material, HP(ARG(1)), 68); RET(2, S_OK); }
W(dev_GetMaterial) { memcpy(HP(ARG(1)), dev(c)->st.material, 68); RET(2, S_OK); }
W(dev_SetLight) { if (ARG(1) < 8) memcpy(dev(c)->st.light[ARG(1)], HP(ARG(2)), 104); RET(3, S_OK); }
W(dev_GetLight) { if (ARG(1) < 8) memcpy(HP(ARG(2)), dev(c)->st.light[ARG(1)], 104); RET(3, S_OK); }
W(dev_LightEnable) { if (ARG(1) < 8) dev(c)->st.light_enabled[ARG(1)] = ARG(2); RET(3, S_OK); }
W(dev_GetLightEnable) { W32(ARG(2), ARG(1) < 8 ? dev(c)->st.light_enabled[ARG(1)] : 0); RET(3, S_OK); }
W(dev_SetClipPlane) { if (ARG(1) < 6) memcpy(dev(c)->st.clip_plane[ARG(1)], HP(ARG(2)), 16); RET(3, S_OK); }
W(dev_GetClipPlane) { if (ARG(1) < 6) memcpy(HP(ARG(2)), dev(c)->st.clip_plane[ARG(1)], 16); RET(3, S_OK); }
W(dev_SetRenderState) {
    if (ARG(1) == 161 && getenv("RC_LOG_MSAA") && dev(c)->st.rs[161] != ARG(2))   /* D3DRS_MULTISAMPLEANTIALIAS */
        fprintf(stderr, "[d3d] MULTISAMPLEANTIALIAS = %u\n", ARG(2));
    if (ARG(1) < 256) dev(c)->st.rs[ARG(1)] = ARG(2);
    RET(3, S_OK);
}
W(dev_GetRenderState) { W32(ARG(2), ARG(1) < 256 ? dev(c)->st.rs[ARG(1)] : 0); RET(3, S_OK); }

/* State blocks: recorded blocks capture a full snapshot; good enough until a game relies on partial blocks. */
#define MAX_BLOCKS 1024
static DevState *g_blocks[MAX_BLOCKS];
static uint32_t new_block(Device *d) {
    for (uint32_t i = 1; i < MAX_BLOCKS; i++) if (!g_blocks[i]) {
        g_blocks[i] = malloc(sizeof(DevState));
        *g_blocks[i] = d->st;
        return i;
    }
    return 0;
}
W(dev_BeginStateBlock) { dev(c)->recording_block = 1; RET(1, S_OK); }
W(dev_EndStateBlock) { Device *d = dev(c); d->recording_block = 0; W32(ARG(1), new_block(d)); RET(2, S_OK); }
W(dev_ApplyStateBlock) {
    Device *d = dev(c);
    uint32_t i = ARG(1);
    if (i < MAX_BLOCKS && g_blocks[i]) {
        uint32_t rt = d->st.render_target, ds = d->st.depth_stencil;
        d->st = *g_blocks[i];
        d->st.render_target = rt; d->st.depth_stencil = ds;
    }
    RET(2, S_OK);
}
W(dev_CaptureStateBlock) { uint32_t i = ARG(1); if (i < MAX_BLOCKS && g_blocks[i]) *g_blocks[i] = dev(c)->st; RET(2, S_OK); }
W(dev_DeleteStateBlock) { uint32_t i = ARG(1); if (i < MAX_BLOCKS) { free(g_blocks[i]); g_blocks[i] = NULL; } RET(2, S_OK); }
W(dev_CreateStateBlock) { W32(ARG(2), new_block(dev(c))); RET(3, S_OK); }
W(dev_SetClipStatus) { RET(2, S_OK); }
W(dev_GetClipStatus) { memset(HP(ARG(1)), 0, 8); RET(2, S_OK); }
W(dev_GetTexture) { out_addref(ARG(2), ARG(1) < 8 ? dev(c)->st.texture[ARG(1)] : 0); RET(3, S_OK); }
W(dev_SetTexture) { if (ARG(1) < 8) dev(c)->st.texture[ARG(1)] = ARG(2); RET(3, S_OK); }
W(dev_GetTextureStageState) { W32(ARG(3), ARG(1) < 8 && ARG(2) < 32 ? dev(c)->st.tss[ARG(1)][ARG(2)] : 0); RET(4, S_OK); }
W(dev_SetTextureStageState) { if (ARG(1) < 8 && ARG(2) < 32) dev(c)->st.tss[ARG(1)][ARG(2)] = ARG(3); RET(4, S_OK); }
W(dev_ValidateDevice) { if (ARG(1)) W32(ARG(1), 1); RET(2, S_OK); }
W(dev_GetInfo) { RET(4, 1 /* S_FALSE */); }
W(dev_SetPaletteEntries) { if (ARG(1) < 1024) memcpy(g_palettes[ARG(1)], HP(ARG(2)), 1024); RET(3, S_OK); }
W(dev_GetPaletteEntries) { if (ARG(1) < 1024) memcpy(HP(ARG(2)), g_palettes[ARG(1)], 1024); RET(3, S_OK); }
W(dev_SetCurrentTexturePalette) { dev(c)->st.palette_current = ARG(1); RET(2, S_OK); }
W(dev_GetCurrentTexturePalette) { W32(ARG(1), dev(c)->st.palette_current); RET(2, S_OK); }

/* primitive count -> vertex count */
static uint32_t prim_vertices(uint32_t prim, uint32_t n) {
    switch (prim) {
    case 1: return n;          /* point list */
    case 2: return n * 2;      /* line list */
    case 3: return n + 1;      /* line strip */
    case 4: return n * 3;      /* triangle list */
    case 5: case 6: return n + 2;  /* strip / fan */
    default: return 0;
    }
}

W(dev_DrawPrimitive) {
    Device *d = dev(c);
    d->draws_this_frame++;
    if (g_render->draw) g_render->draw(d, ARG(1), ARG(3), ARG(2), prim_vertices(ARG(1), ARG(3)), NULL, 0, NULL, 0, 0);
    RET(4, S_OK);
}
W(dev_DrawIndexedPrimitive) {
    Device *d = dev(c);
    d->draws_this_frame++;
    Buffer *ib = com_data(d->st.ib);
    if (g_render->draw && ib) {
        int i32 = ib->fvf_or_format == FMT_INDEX32;
        g_render->draw(d, ARG(1), ARG(5), ARG(2), ARG(3), NULL, 0, HP(ib->mem), i32, ARG(4));
    }
    RET(6, S_OK);
}
W(dev_DrawPrimitiveUP) {
    Device *d = dev(c);
    d->draws_this_frame++;
    if (g_render->draw)
        g_render->draw(d, ARG(1), ARG(2), 0, prim_vertices(ARG(1), ARG(2)), HP(ARG(3)), ARG(4), NULL, 0, 0);
    RET(5, S_OK);
}
W(dev_DrawIndexedPrimitiveUP) {
    Device *d = dev(c);
    d->draws_this_frame++;
    if (g_render->draw)
        g_render->draw(d, ARG(1), ARG(4), ARG(2), ARG(3), HP(ARG(7)), ARG(8), HP(ARG(5)), ARG(6) == FMT_INDEX32, 0);
    RET(9, S_OK);
}
W(dev_ProcessVertices) { RET(6, S_OK); }

/* Shaders */
#define MAX_SHADERS 4096
static Shader *g_shaders[MAX_SHADERS];
Shader *shader_get(uint32_t h) {
    uint32_t i = (h - 0x10001u) / 2;
    return (h & 1) && h >= 0x10001u && i < MAX_SHADERS ? g_shaders[i] : NULL;
}
static uint32_t copy_tokens(uint32_t p, uint32_t end_token, uint32_t **out) {
    if (!p) { *out = NULL; return 0; }
    uint32_t n = 0;
    *out = NULL;
    uint32_t version = R32(p);
    if (end_token == 0xffffu && ((version >> 16) == 0xfffeu || (version >> 16) == 0xffffu)) {
        /* a shader: comments (CTAB, a preshader with its own end token...) are skipped whole, and from shader
           model 2 on each instruction gives its length */
        n = 1;
        while (n < 65536) {
            uint32_t tok = R32(p + 4 * n);
            if (tok == 0xffffu) break;
            if ((tok & 0xffff) == 0xfffe) n += 1 + ((tok >> 16) & 0x7fff);
            else if (((version >> 8) & 0xff) >= 2) n += 1 + ((tok >> 24) & 0xf);
            else n++;
        }
    } else
        while (n < 65536 && R32(p + 4 * n) != end_token) n++;
    if (n >= 65536) return 0;
    n++;
    *out = malloc(4 * n);
    if (!*out) return 0;
    memcpy(*out, HP(p), 4 * n);
    return n;
}
static uint32_t new_shader(Shader *s) {
    static uint32_t serial;
    s->serial = ++serial;
    for (uint32_t i = 0; i < MAX_SHADERS; i++) if (!g_shaders[i]) { g_shaders[i] = s; return 0x10001u + 2 * i; }
    return 0;
}
W(dev_CreateVertexShader) {
    Shader *s = calloc(1, sizeof *s);
    s->decl_len = copy_tokens(ARG(1), 0xFFFFFFFFu, &s->decl);
    s->code_len = copy_tokens(ARG(2), 0x0000FFFFu, &s->code);
    uint32_t h = new_shader(s);
    if (g_log_d3d) fprintf(stderr, "[d3d] CreateVertexShader: %u decl tokens, %u code tokens (version %08x) -> %x\n",
                           s->decl_len, s->code_len, s->code ? s->code[0] : 0, h);
    W32(ARG(3), h);
    RET(5, S_OK);
}
W(dev_SetVertexShader) { dev(c)->st.vs = ARG(1); RET(2, S_OK); }
W(dev_GetVertexShader) { W32(ARG(1), dev(c)->st.vs); RET(2, S_OK); }
W(dev_DeleteVertexShader) { RET(2, S_OK); }
W(dev_SetVertexShaderConstant) {
    uint32_t r = ARG(1), n = ARG(3);
    static int watch = -2;
    if (watch == -2) watch = getenv("RC_WATCH_VSC") ? atoi(getenv("RC_WATCH_VSC")) : -1;
    if (watch >= 0 && (uint32_t)watch >= r && (uint32_t)watch < r + n) {
        const float *f = (const float *)HP(ARG(2) + 16 * ((uint32_t)watch - r));
        fprintf(stderr, "[vsc] frame %u: c%d = %g %g %g %g (data %08x, call c%u x%u from %08x; stack", dev(c)->frame, watch, f[0], f[1],
                f[2], f[3], ARG(2) + 16 * ((uint32_t)watch - r), r, n, R32(c->esp));
        for (int k = 1; k < 24; k++) { uint32_t v = R32(c->esp + 4 * k); if (v >= 0x401000 && v < 0x800000) fprintf(stderr, " %08x", v); }
        fprintf(stderr, ")\n");
        extern void watch_arm(uint32_t addr);
        if (getenv("RC_WATCH_ARM") && f[0] == 0 && f[1] == 0 && f[2] == 0 && f[3] == 0)
            watch_arm(ARG(2) + 16 * ((uint32_t)watch - r));
    }
    if (r < 256) memcpy(dev(c)->st.vs_const[r], HP(ARG(2)), 16 * (r + n > 256 ? 256 - r : n));
    RET(4, S_OK);
}
W(dev_GetVertexShaderConstant) {
    uint32_t r = ARG(1), n = ARG(3);
    if (r < 256) memcpy(HP(ARG(2)), dev(c)->st.vs_const[r], 16 * (r + n > 256 ? 256 - r : n));
    RET(4, S_OK);
}
W(dev_GetVertexShaderDeclaration) { RET(4, D3DERR_INVALIDCALL); }
W(dev_GetVertexShaderFunction) { RET(4, D3DERR_INVALIDCALL); }
W(dev_SetStreamSource) {
    if (ARG(1) < 16) { dev(c)->st.stream_vb[ARG(1)] = ARG(2); dev(c)->st.stream_stride[ARG(1)] = ARG(3); }
    RET(4, S_OK);
}
W(dev_GetStreamSource) {
    if (ARG(1) < 16) { out_addref(ARG(2), dev(c)->st.stream_vb[ARG(1)]); W32(ARG(3), dev(c)->st.stream_stride[ARG(1)]); }
    RET(4, S_OK);
}
W(dev_SetIndices) { dev(c)->st.ib = ARG(1); dev(c)->st.base_vertex = ARG(2); RET(3, S_OK); }
W(dev_GetIndices) { out_addref(ARG(1), dev(c)->st.ib); W32(ARG(2), dev(c)->st.base_vertex); RET(3, S_OK); }
W(dev_CreatePixelShader) {
    Shader *s = calloc(1, sizeof *s);
    s->pixel = 1;
    s->code_len = copy_tokens(ARG(1), 0x0000FFFFu, &s->code);
    uint32_t h = new_shader(s);
    if (g_log_d3d) fprintf(stderr, "[d3d] CreatePixelShader: %u tokens (version %08x) -> %x\n", s->code_len,
                           s->code ? s->code[0] : 0, h);
    W32(ARG(2), h);
    RET(3, S_OK);
}
W(dev_SetPixelShader) { dev(c)->st.ps = ARG(1); RET(2, S_OK); }
W(dev_GetPixelShader) { W32(ARG(1), dev(c)->st.ps); RET(2, S_OK); }
W(dev_DeletePixelShader) { RET(2, S_OK); }
W(dev_SetPixelShaderConstant) {
    uint32_t r = ARG(1), n = ARG(3);
    if (r < 224) memcpy(dev(c)->st.ps_const[r], HP(ARG(2)), 16 * (r + n > 224 ? 224 - r : n));
    RET(4, S_OK);
}
W(dev_GetPixelShaderConstant) {
    uint32_t r = ARG(1), n = ARG(3);
    if (r < 224) memcpy(HP(ARG(2)), dev(c)->st.ps_const[r], 16 * (r + n > 224 ? 224 - r : n));
    RET(4, S_OK);
}
W(dev_GetPixelShaderFunction) { RET(4, D3DERR_INVALIDCALL); }
W(dev_SetCursorProperties) { RET(4, S_OK); }
W(dev_SetCursorPosition) { RET(4, S_OK); }
W(dev_ShowCursor) { RET(2, 0); }

static const ComMethod dev_methods[] = {
    { "QueryInterface", 2, com_QueryInterface }, { "AddRef", 0, com_AddRef }, { "Release", 0, com_Release },
    { "TestCooperativeLevel", 0, dev_TestCooperativeLevel }, { "GetAvailableTextureMem", 0, dev_GetAvailableTextureMem },
    { "ResourceManagerDiscardBytes", 1, dev_ResourceManagerDiscardBytes }, { "GetDirect3D", 1, dev_GetDirect3D },
    { "GetDeviceCaps", 1, dev_GetDeviceCaps }, { "GetDisplayMode", 1, dev_GetDisplayMode },
    { "GetCreationParameters", 1, dev_GetCreationParameters }, { "SetCursorProperties", 3, dev_SetCursorProperties },
    { "SetCursorPosition", 3, dev_SetCursorPosition }, { "ShowCursor", 1, dev_ShowCursor },
    { "CreateAdditionalSwapChain", 2, dev_CreateAdditionalSwapChain }, { "Reset", 1, dev_Reset },
    { "Present", 4, dev_Present }, { "GetBackBuffer", 3, dev_GetBackBuffer },
    { "GetRasterStatus", 1, dev_GetRasterStatus }, { "SetGammaRamp", 2, dev_SetGammaRamp },
    { "GetGammaRamp", 1, dev_GetGammaRamp }, { "CreateTexture", 7, dev_CreateTexture },
    { "CreateVolumeTexture", 8, dev_CreateVolumeTexture }, { "CreateCubeTexture", 6, dev_CreateCubeTexture },
    { "CreateVertexBuffer", 5, dev_CreateVertexBuffer }, { "CreateIndexBuffer", 5, dev_CreateIndexBuffer },
    { "CreateRenderTarget", 6, dev_CreateRenderTarget }, { "CreateDepthStencilSurface", 5, dev_CreateDepthStencilSurface },
    { "CreateImageSurface", 4, dev_CreateImageSurface }, { "CopyRects", 5, dev_CopyRects },
    { "UpdateTexture", 2, dev_UpdateTexture }, { "GetFrontBuffer", 1, dev_GetFrontBuffer },
    { "SetRenderTarget", 2, dev_SetRenderTarget }, { "GetRenderTarget", 1, dev_GetRenderTarget },
    { "GetDepthStencilSurface", 1, dev_GetDepthStencilSurface }, { "BeginScene", 0, dev_BeginScene },
    { "EndScene", 0, dev_EndScene }, { "Clear", 6, dev_Clear }, { "SetTransform", 2, dev_SetTransform },
    { "GetTransform", 2, dev_GetTransform }, { "MultiplyTransform", 2, dev_MultiplyTransform },
    { "SetViewport", 1, dev_SetViewport }, { "GetViewport", 1, dev_GetViewport },
    { "SetMaterial", 1, dev_SetMaterial }, { "GetMaterial", 1, dev_GetMaterial }, { "SetLight", 2, dev_SetLight },
    { "GetLight", 2, dev_GetLight }, { "LightEnable", 2, dev_LightEnable }, { "GetLightEnable", 2, dev_GetLightEnable },
    { "SetClipPlane", 2, dev_SetClipPlane }, { "GetClipPlane", 2, dev_GetClipPlane },
    { "SetRenderState", 2, dev_SetRenderState }, { "GetRenderState", 2, dev_GetRenderState },
    { "BeginStateBlock", 0, dev_BeginStateBlock }, { "EndStateBlock", 1, dev_EndStateBlock },
    { "ApplyStateBlock", 1, dev_ApplyStateBlock }, { "CaptureStateBlock", 1, dev_CaptureStateBlock },
    { "DeleteStateBlock", 1, dev_DeleteStateBlock }, { "CreateStateBlock", 2, dev_CreateStateBlock },
    { "SetClipStatus", 1, dev_SetClipStatus }, { "GetClipStatus", 1, dev_GetClipStatus },
    { "GetTexture", 2, dev_GetTexture }, { "SetTexture", 2, dev_SetTexture },
    { "GetTextureStageState", 3, dev_GetTextureStageState }, { "SetTextureStageState", 3, dev_SetTextureStageState },
    { "ValidateDevice", 1, dev_ValidateDevice }, { "GetInfo", 3, dev_GetInfo },
    { "SetPaletteEntries", 2, dev_SetPaletteEntries }, { "GetPaletteEntries", 2, dev_GetPaletteEntries },
    { "SetCurrentTexturePalette", 1, dev_SetCurrentTexturePalette },
    { "GetCurrentTexturePalette", 1, dev_GetCurrentTexturePalette }, { "DrawPrimitive", 3, dev_DrawPrimitive },
    { "DrawIndexedPrimitive", 5, dev_DrawIndexedPrimitive }, { "DrawPrimitiveUP", 4, dev_DrawPrimitiveUP },
    { "DrawIndexedPrimitiveUP", 8, dev_DrawIndexedPrimitiveUP }, { "ProcessVertices", 5, dev_ProcessVertices },
    { "CreateVertexShader", 4, dev_CreateVertexShader }, { "SetVertexShader", 1, dev_SetVertexShader },
    { "GetVertexShader", 1, dev_GetVertexShader }, { "DeleteVertexShader", 1, dev_DeleteVertexShader },
    { "SetVertexShaderConstant", 3, dev_SetVertexShaderConstant },
    { "GetVertexShaderConstant", 3, dev_GetVertexShaderConstant },
    { "GetVertexShaderDeclaration", 3, dev_GetVertexShaderDeclaration },
    { "GetVertexShaderFunction", 3, dev_GetVertexShaderFunction }, { "SetStreamSource", 3, dev_SetStreamSource },
    { "GetStreamSource", 3, dev_GetStreamSource }, { "SetIndices", 2, dev_SetIndices },
    { "GetIndices", 2, dev_GetIndices }, { "CreatePixelShader", 2, dev_CreatePixelShader },
    { "SetPixelShader", 1, dev_SetPixelShader }, { "GetPixelShader", 1, dev_GetPixelShader },
    { "DeletePixelShader", 1, dev_DeletePixelShader }, { "SetPixelShaderConstant", 3, dev_SetPixelShaderConstant },
    { "GetPixelShaderConstant", 3, dev_GetPixelShaderConstant },
    { "GetPixelShaderFunction", 3, dev_GetPixelShaderFunction }, { "DrawRectPatch", 3, NULL },
    { "DrawTriPatch", 3, NULL }, { "DeletePatch", 1, NULL },
};
static ComInterface IDirect3DDevice8_i = { "IDirect3DDevice8", dev_methods, 97, 0 };

#ifdef RC_BRIAN_LARA
W(dev9_GetDeviceCaps) {
    if (!ARG(1)) RET(2, D3DERR_INVALIDCALL);
    fill_caps9(ARG(1));
    RET(2, S_OK);
}
W(dev9_GetDisplayMode) {
    Device *d = dev(c);
    if (ARG(1) || !ARG(2)) RET(3, D3DERR_INVALIDCALL);
    W32(ARG(2), d->width); W32(ARG(2) + 4, d->height);
    W32(ARG(2) + 8, (uint32_t)refresh_hz()); W32(ARG(2) + 12, d->backbuffer_format);
    RET(3, S_OK);
}
W(dev9_GetBackBuffer) {
    if (ARG(1) || ARG(2) || ARG(3) || !ARG(4)) RET(5, D3DERR_INVALIDCALL);
    uint32_t buffer = dev(c)->backbuffer;
    ComObj *object = com_get(buffer);
    if (object) object->refs++;
    W32(ARG(4), buffer);
    RET(5, S_OK);
}
W(dev9_CreateTexture) {
    if (!ARG(7) || ARG(8)) RET(9, D3DERR_INVALIDCALL);
    W32(ARG(7), create_texture(ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), 0));
    RET(9, S_OK);
}
W(dev9_CreateCubeTexture) {
    if (!ARG(6) || ARG(7)) RET(8, D3DERR_INVALIDCALL);
    W32(ARG(6), create_texture(ARG(1), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), 1));
    RET(8, S_OK);
}
W(dev9_CreateVertexBuffer) {
    if (!ARG(5) || ARG(6)) RET(7, D3DERR_INVALIDCALL);
    W32(ARG(5), create_buffer(0, ARG(1), ARG(2), ARG(3), ARG(4)));
    RET(7, S_OK);
}
W(dev9_CreateIndexBuffer) {
    if (!ARG(5) || ARG(6)) RET(7, D3DERR_INVALIDCALL);
    W32(ARG(5), create_buffer(1, ARG(1), ARG(2), ARG(3), ARG(4)));
    RET(7, S_OK);
}
W(dev9_SetFVF) {
    Device *d = dev(c);
    d->d3d9_fvf = ARG(1);
    com_release(d->d3d9_decl);
    d->d3d9_decl = 0;
    if (!d->d3d9_vertex_shader) d->st.vs = d->d3d9_fvf;
    RET(2, S_OK);
}
W(dev9_GetFVF) { W32(ARG(1), dev(c)->d3d9_fvf); RET(2, S_OK); }
W(dev9_SetStreamSource) {
    uint32_t stream = ARG(1);
    if (stream >= 16 || ARG(3)) RET(5, D3DERR_INVALIDCALL);
    dev(c)->st.stream_vb[stream] = ARG(2);
    dev(c)->st.stream_stride[stream] = ARG(4);
    RET(5, S_OK);
}
W(dev9_SetIndices) { dev(c)->st.ib = ARG(1); RET(2, S_OK); }
W(dev9_GetIndices) { out_addref(ARG(1), dev(c)->st.ib); RET(2, S_OK); }
W(dev9_DrawIndexedPrimitive) {
    Device *d = dev(c);
    Buffer *ib = com_data(d->st.ib);
    if (!ib) RET(7, D3DERR_INVALIDCALL);
    d->st.base_vertex = ARG(2);
    d->draws_this_frame++;
    if (g_render->draw)
        g_render->draw(d, ARG(1), ARG(6), ARG(3), ARG(4), NULL, 0, HP(ib->mem),
                       ib->fvf_or_format == FMT_INDEX32, ARG(5));
    RET(7, S_OK);
}
W(dev9_CreateRenderTarget) {
    if (!ARG(7) || ARG(8)) RET(9, D3DERR_INVALIDCALL);
    W32(ARG(7), new_surface(ARG(3), ARG(1), ARG(2), 1, 0, ARG(6) != 0));
    RET(9, S_OK);
}
W(dev9_CreateDepthStencilSurface) {
    if (!ARG(7) || ARG(8)) RET(9, D3DERR_INVALIDCALL);
    W32(ARG(7), new_surface(ARG(3), ARG(1), ARG(2), 0, 1, 0));
    RET(9, S_OK);
}
W(dev9_CreateOffscreenPlainSurface) {
    if (!ARG(5) || ARG(6)) RET(7, D3DERR_INVALIDCALL);
    uint32_t surface = new_surface(ARG(3), ARG(1), ARG(2), 0, 0, 1);
    Surface *data = com_data(surface);
    data->pool = ARG(4);
    W32(ARG(5), surface);
    RET(7, S_OK);
}
static void bind_surface9(uint32_t *slot, uint32_t owned, uint32_t next) {
    if (*slot == next) return;
    ComObj *object = com_get(next);
    if (object && next != owned) object->refs++;
    if (*slot != owned) com_release(*slot);
    *slot = next;
}

W(dev9_SetDepthStencilSurface) {
    Device *d = dev(c);
    ComObj *object = com_get(ARG(1));
    if (ARG(1) && (!object || object->type != RT_SURFACE ||
                   !((Surface *)object->data)->is_depth))
        RET(2, D3DERR_INVALIDCALL);
    bind_surface9(&d->st.depth_stencil, d->depth, ARG(1));
    RET(2, S_OK);
}
W(dev9_SetRenderTarget) {
    if (ARG(1)) RET(3, D3DERR_INVALIDCALL);
    Device *d = dev(c);
    ComObj *object = com_get(ARG(2));
    if (!object || object->type != RT_SURFACE) RET(3, D3DERR_INVALIDCALL);
    Surface *surface = object->data;
    if (surface->is_depth || !surface->is_rt) RET(3, D3DERR_INVALIDCALL);
    bind_surface9(&d->st.render_target, d->backbuffer, ARG(2));
    d->st.viewport.x = d->st.viewport.y = 0;
    d->st.viewport.w = surface->width; d->st.viewport.h = surface->height;
    d->st.viewport.minz = 0.f; d->st.viewport.maxz = 1.f;
    RET(3, S_OK);
}
W(dev9_GetRenderTarget) {
    if (ARG(1) || !ARG(2)) RET(3, D3DERR_INVALIDCALL);
    out_addref(ARG(2), dev(c)->st.render_target);
    RET(3, S_OK);
}
typedef struct {
    uint32_t count;
    uint8_t elements[65][8];
    uint32_t serial;
} D3D9Declaration;

W(decl9_GetDevice) { out_addref(ARG(1), g_device_object); RET(2, S_OK); }
W(decl9_GetDeclaration) {
    D3D9Declaration *decl = com_data(THIS);
    if (!decl || !ARG(2)) RET(3, D3DERR_INVALIDCALL);
    uint32_t capacity = R32(ARG(2));
    W32(ARG(2), decl->count);
    if (!ARG(1)) RET(3, S_OK);
    if (capacity < decl->count) RET(3, 0x88760867u /* D3DERR_MOREDATA */);
    memcpy(HP(ARG(1)), decl->elements, decl->count * sizeof decl->elements[0]);
    RET(3, S_OK);
}
static const ComMethod d3d9_decl_methods[] = {
    { "QueryInterface", 2, com_QueryInterface }, { "AddRef", 0, com_AddRef }, { "Release", 0, com_Release },
    { "GetDevice", 1, decl9_GetDevice }, { "GetDeclaration", 2, decl9_GetDeclaration },
};
static ComInterface d3d9_decl = { "IDirect3DVertexDeclaration9", d3d9_decl_methods, 5, 0, free };
W(dev9_CreateVertexDeclaration) {
    if (!ARG(1) || !ARG(2)) RET(3, D3DERR_INVALIDCALL);
    uint32_t count = 0;
    while (count < 65 && R16(ARG(1) + count * 8) != 0xff) count++;
    if (count >= 65) RET(3, D3DERR_INVALIDCALL);
    D3D9Declaration *decl = calloc(1, sizeof *decl);
    if (!decl) RET(3, 0x8007000eu);
    decl->count = count + 1;
    memcpy(decl->elements, HP(ARG(1)), decl->count * sizeof decl->elements[0]);
    static uint32_t serial;
    decl->serial = ++serial;
    W32(ARG(2), com_new(&d3d9_decl, 0, decl));
    RET(3, S_OK);
}
W(dev9_SetVertexDeclaration) {
    Device *d = dev(c);
    ComObj *next = com_get(ARG(1));
    if (ARG(1) && (!next || next->iface != &d3d9_decl)) RET(2, D3DERR_INVALIDCALL);
    if (next) next->refs++;
    com_release(d->d3d9_decl);
    d->d3d9_decl = ARG(1);
    RET(2, S_OK);
}
W(dev9_GetVertexDeclaration) {
    if (!ARG(1)) RET(2, D3DERR_INVALIDCALL);
    out_addref(ARG(1), dev(c)->d3d9_decl);
    RET(2, S_OK);
}
typedef struct {
    uint32_t handle;
    Shader shader;
} D3D9Shader;

static void destroy_shader9(void *data) {
    D3D9Shader *object = data;
    g_shaders[(object->handle - 0x10001u) / 2u] = NULL;
    free(object->shader.code);
    free(object);
}
W(shader9_GetFunction) {
    D3D9Shader *object = com_data(THIS);
    if (!object || !ARG(2)) RET(3, D3DERR_INVALIDCALL);
    uint32_t size = object->shader.code_len * 4, capacity = R32(ARG(2));
    W32(ARG(2), size);
    if (ARG(1) && capacity < size) RET(3, 0x88760867u);
    if (ARG(1)) memcpy(HP(ARG(1)), object->shader.code, size);
    RET(3, S_OK);
}
static const ComMethod shader9_methods[] = {
    { "QueryInterface", 2, com_QueryInterface }, { "AddRef", 0, com_AddRef }, { "Release", 0, com_Release },
    { "GetDevice", 1, decl9_GetDevice }, { "GetFunction", 2, shader9_GetFunction },
};
static ComInterface vertex_shader9 = { "IDirect3DVertexShader9", shader9_methods, 5, 0, destroy_shader9 };
static ComInterface pixel_shader9 = { "IDirect3DPixelShader9", shader9_methods, 5, 0, destroy_shader9 };

static void create_shader9(CPU *c, int pixel) {
    uint32_t code = ARG(1), out = ARG(2);
    if (!code || !out || (R32(code) >> 16) != (pixel ? 0xffffu : 0xfffeu))
        RET(3, D3DERR_INVALIDCALL);
    D3D9Shader *object = calloc(1, sizeof *object);
    if (!object) RET(3, 0x8007000eu);
    object->shader.pixel = pixel;
    object->shader.code_len = copy_tokens(code, 0xffffu, &object->shader.code);
    if (!object->shader.code_len) {
        free(object);
        RET(3, D3DERR_INVALIDCALL);
    }
    object->handle = new_shader(&object->shader);
    if (!object->handle) {
        free(object->shader.code);
        free(object);
        RET(3, 0x8007000eu);
    }
    if (g_log_d3d) fprintf(stderr, "[d3d9] %s shader version %08x (%u tokens)\n",
                           pixel ? "pixel" : "vertex", R32(code), object->shader.code_len);
    W32(out, com_new(pixel ? &pixel_shader9 : &vertex_shader9, 0, object));
    RET(3, S_OK);
}

Shader *d3d9_shader(uint32_t object) {
    ComObj *o = com_get(object);
    if (!o || (o->iface != &vertex_shader9 && o->iface != &pixel_shader9)) return NULL;
    return &((D3D9Shader *)o->data)->shader;
}
uint32_t d3d9_vertex_elements(Device *d, Sm9Elem out[16], uint32_t *key) {
    uint32_t n = 0;
    D3D9Declaration *decl = d->d3d9_decl ? com_data(d->d3d9_decl) : NULL;
    if (decl) {
        for (uint32_t i = 0; i + 1 < decl->count && n < 16; i++) {
            const uint8_t *e = decl->elements[i];
            uint16_t stream, offset;
            memcpy(&stream, e, 2); memcpy(&offset, e + 2, 2);
            out[n].stream = (uint8_t)stream; out[n].offset = offset; out[n].type = e[4];
            out[n].usage = e[6]; out[n].usage_index = e[7];
            n++;
        }
        *key = decl->serial;
        return n;
    }
    /* FVF: position, blend weights, normal, point size, colours, texture coordinates, in that order */
    uint32_t fvf = d->d3d9_fvf, off = 0;
    uint32_t pos = fvf & 0xE;
    if (pos == 2) { out[n++] = (Sm9Elem){ 0, 0, 0, 2, (uint16_t)off }; off += 12; }
    else if (pos == 4) { out[n++] = (Sm9Elem){ 9, 0, 0, 3, (uint16_t)off }; off += 16; }
    else if (pos >= 6 && pos <= 0xE) {
        out[n++] = (Sm9Elem){ 0, 0, 0, 2, (uint16_t)off }; off += 12;
        uint32_t weights = (pos - 4) / 2;
        if (weights) { out[n++] = (Sm9Elem){ 1, 0, 0, (uint8_t)(weights - 1), (uint16_t)off }; off += 4 * weights; }
    }
    if (fvf & 0x10) { out[n++] = (Sm9Elem){ 3, 0, 0, 2, (uint16_t)off }; off += 12; }
    if (fvf & 0x20) { out[n++] = (Sm9Elem){ 4, 0, 0, 0, (uint16_t)off }; off += 4; }
    if (fvf & 0x40) { out[n++] = (Sm9Elem){ 10, 0, 0, 4, (uint16_t)off }; off += 4; }
    if (fvf & 0x80) { out[n++] = (Sm9Elem){ 10, 1, 0, 4, (uint16_t)off }; off += 4; }
    uint32_t tex = (fvf >> 8) & 0xF;
    for (uint32_t i = 0; i < tex && n < 16; i++) {
        static const uint8_t type[4] = { 1, 2, 3, 0 }, size[4] = { 8, 12, 16, 4 };
        uint32_t f = (fvf >> (16 + 2 * i)) & 3;
        out[n++] = (Sm9Elem){ 5, (uint8_t)i, 0, type[f], (uint16_t)off };
        off += size[f];
    }
    *key = 0x80000000u | fvf;
    return n;
}
W(dev9_CreateVertexShader) { create_shader9(c, 0); }
W(dev9_CreatePixelShader) { create_shader9(c, 1); }
static void set_shader9(CPU *c, int pixel) {
    Device *d = dev(c);
    ComObj *next = com_get(ARG(1));
    if (ARG(1) && (!next || next->iface != (pixel ? &pixel_shader9 : &vertex_shader9)))
        RET(2, D3DERR_INVALIDCALL);
    uint32_t *bound = pixel ? &d->d3d9_pixel_shader : &d->d3d9_vertex_shader;
    if (next) next->refs++;
    com_release(*bound);
    *bound = ARG(1);
    uint32_t handle = next ? ((D3D9Shader *)next->data)->handle : 0;
    if (pixel) d->st.ps = handle; else d->st.vs = handle ? handle : d->d3d9_fvf;
    RET(2, S_OK);
}
W(dev9_SetVertexShader) { set_shader9(c, 0); }
W(dev9_SetPixelShader) { set_shader9(c, 1); }
W(dev9_GetVertexShader) { out_addref(ARG(1), dev(c)->d3d9_vertex_shader); RET(2, S_OK); }
W(dev9_GetPixelShader) { out_addref(ARG(1), dev(c)->d3d9_pixel_shader); RET(2, S_OK); }
static uint32_t sampler9_stage(uint32_t state) {
    static const uint8_t map[] = { 0, 13, 14, 25, 15, 16, 17, 18, 19, 20, 21 };
    return state < sizeof map ? map[state] : 0;
}
W(dev9_SetSamplerState) {
    uint32_t sampler = ARG(1), stage = sampler9_stage(ARG(2));
    if (sampler >= 8 || !stage) RET(4, D3DERR_INVALIDCALL);
    dev(c)->st.tss[sampler][stage] = ARG(3);
    RET(4, S_OK);
}
W(dev9_GetSamplerState) {
    uint32_t sampler = ARG(1), stage = sampler9_stage(ARG(2));
    if (sampler >= 8 || !stage || !ARG(3)) RET(4, D3DERR_INVALIDCALL);
    W32(ARG(3), dev(c)->st.tss[sampler][stage]);
    RET(4, S_OK);
}
W(dev9_SetNPatchMode) {
    RET(2, (ARG(1) & 0x7fffffffu) == 0 ? S_OK : D3DERR_NOTAVAILABLE);
}
static uint32_t dds_texture(uint32_t source, uint32_t size, int cube) {
    if (!source || size < 128 || R32(source) != 0x20534444u || R32(source + 4) != 124 ||
        R32(source + 76) != 32) return 0;
    uint32_t height = R32(source + 12), width = R32(source + 16);
    uint32_t levels = R32(source + 28), flags = R32(source + 80);
    uint32_t caps = R32(source + 112);
    if (!levels) levels = 1;
    if (!width || !height || width > 4096 || height > 4096 || levels > 13) return 0;
    if (cube && (width != height || (caps & 0xfe00u) != 0xfe00u)) return 0;
    if (!cube && (caps & 0x200u)) return 0;
    uint32_t format = R32(source + 84);
    if (flags & 4) {
        if (!format_is_dxt(format)) return 0;
    } else {
        if (R32(source + 88) != 32 || R32(source + 92) != 0x00ff0000 ||
            R32(source + 96) != 0x0000ff00 || R32(source + 100) != 0x000000ff) return 0;
        format = R32(source + 104) ? FMT_A8R8G8B8 : FMT_X8R8G8B8;
    }
    uint32_t max_levels = 1;
    for (uint32_t dim = width > height ? width : height; dim > 1; dim >>= 1) max_levels++;
    if (levels > max_levels) return 0;
    uint32_t face_size = 0;
    for (uint32_t level = 0; level < levels; level++) {
        uint32_t w = width >> level ? width >> level : 1;
        uint32_t h = height >> level ? height >> level : 1;
        face_size += level_pitch(format, w) * level_rows(format, h);
    }
    uint32_t faces = cube ? 6u : 1u;
    if (face_size > (size - 128) / faces) return 0;
    uint32_t object = create_texture(width, height, levels, 0, format, 1, cube);
    Texture *texture = com_data(object);
    uint32_t offset = 128;
    for (uint32_t face = 0; face < faces; face++)
        for (uint32_t level = 0; level < levels; level++) {
            memcpy(HP(texture->mem[face][level]), HP(source + offset), texture->size[level]);
            offset += texture->size[level];
        }
    return object;
}
void w_D3DXCreateCubeTextureFromFileInMemory(CPU *c) {
    if (!ARG(3)) RET(4, D3DERR_INVALIDCALL);
    uint32_t object = dds_texture(ARG(1), ARG(2), 1);
    W32(ARG(3), object);
    RET(4, object ? S_OK : 0x88760b59u);
}
typedef struct {
    uint32_t vertices, faces, stride, options, device;
    uint32_t vb, ib;
} D3DXMesh;

static void destroy_mesh(void *data) {
    D3DXMesh *mesh = data;
    com_release(mesh->vb);
    com_release(mesh->ib);
    com_release(mesh->device);
    free(mesh);
}

W(mesh_GetNumFaces) { D3DXMesh *m = com_data(THIS); RET(1, m->faces); }
W(mesh_GetNumVertices) { D3DXMesh *m = com_data(THIS); RET(1, m->vertices); }
W(mesh_GetStride) { D3DXMesh *m = com_data(THIS); RET(1, m->stride); }
W(mesh_GetOptions) { D3DXMesh *m = com_data(THIS); RET(1, m->options); }
W(mesh_GetDevice) { D3DXMesh *m = com_data(THIS); out_addref(ARG(1), m->device); RET(2, S_OK); }
W(mesh_GetVertexBuffer) { D3DXMesh *m = com_data(THIS); out_addref(ARG(1), m->vb); RET(2, S_OK); }
W(mesh_GetIndexBuffer) { D3DXMesh *m = com_data(THIS); out_addref(ARG(1), m->ib); RET(2, S_OK); }
W(mesh_LockVertexBuffer) { D3DXMesh *m = com_data(THIS); Buffer *b = com_data(m->vb); W32(ARG(2), b->mem); RET(3, S_OK); }
W(mesh_LockIndexBuffer) { D3DXMesh *m = com_data(THIS); Buffer *b = com_data(m->ib); W32(ARG(2), b->mem); RET(3, S_OK); }
W(mesh_UnlockVertexBuffer) { D3DXMesh *m = com_data(THIS); Buffer *b = com_data(m->vb); b->version++; RET(1, S_OK); }
W(mesh_UnlockIndexBuffer) { D3DXMesh *m = com_data(THIS); Buffer *b = com_data(m->ib); b->version++; RET(1, S_OK); }
W(mesh_OptimizeInplace) {
    /* Keep the original face/vertex order. The caller can use the buffers as supplied. */
    if (ARG(3) || ARG(4) || ARG(5)) RET(6, D3DERR_NOTAVAILABLE);
    RET(6, S_OK);
}

static const ComMethod mesh_methods[29] = {
    [0] = {"QueryInterface", 2, com_QueryInterface},
    [1] = {"AddRef", 0, com_AddRef},
    [2] = {"Release", 0, com_Release},
    [4] = {"GetNumFaces", 0, mesh_GetNumFaces},
    [5] = {"GetNumVertices", 0, mesh_GetNumVertices},
    [8] = {"GetNumBytesPerVertex", 0, mesh_GetStride},
    [9] = {"GetOptions", 0, mesh_GetOptions},
    [10] = {"GetDevice", 1, mesh_GetDevice},
    [13] = {"GetVertexBuffer", 1, mesh_GetVertexBuffer},
    [14] = {"GetIndexBuffer", 1, mesh_GetIndexBuffer},
    [15] = {"LockVertexBuffer", 2, mesh_LockVertexBuffer},
    [16] = {"UnlockVertexBuffer", 0, mesh_UnlockVertexBuffer},
    [17] = {"LockIndexBuffer", 2, mesh_LockIndexBuffer},
    [18] = {"UnlockIndexBuffer", 0, mesh_UnlockIndexBuffer},
    [22] = {"GenerateAdjacency", 2, NULL},
    [27] = {"OptimizeInplace", 5, mesh_OptimizeInplace},
};
static ComInterface mesh_interface = {"ID3DXMesh", mesh_methods, 29, 0, destroy_mesh};

void w_D3DXCreateMesh(CPU *c) {
    static const uint8_t element_size[] = {4, 8, 12, 16, 4, 4, 4, 8, 4, 4, 8, 4, 8, 4, 4, 4, 8};
    ComObj *device = com_get(ARG(4));
    if (!device || device->type != RT_DEVICE || !ARG(3) || !ARG(5))
        RET(6, D3DERR_INVALIDCALL);
    W32(ARG(5), 0);
    uint32_t stride = 0;
    for (uint32_t i = 0;; i++) {
        if (i == 65) RET(6, D3DERR_INVALIDCALL);
        uint32_t element = ARG(3) + i * 8;
        uint32_t stream = R16(element), type = R8(element + 4);
        if (stream == 255) break;
        if (stream || type >= sizeof element_size) RET(6, D3DERR_INVALIDCALL);
        uint32_t end = R16(element + 2) + element_size[type];
        if (end > stride) stride = end;
    }
    uint32_t index_size = (ARG(2) & 1) ? 4 : 2;
    if (!stride || ARG(1) > UINT32_MAX / stride || ARG(0) > UINT32_MAX / (3 * index_size))
        RET(6, D3DERR_INVALIDCALL);
    D3DXMesh *mesh = calloc(1, sizeof *mesh);
    if (!mesh) RET(6, 0x8007000eu);
    mesh->faces = ARG(0);
    mesh->vertices = ARG(1);
    mesh->options = ARG(2);
    mesh->stride = stride;
    mesh->device = ARG(4);
    device->refs++;
    mesh->vb = create_buffer(0, mesh->vertices * stride, 0, 0, 1);
    mesh->ib = create_buffer(1, mesh->faces * 3 * index_size, 0,
                             index_size == 4 ? FMT_INDEX32 : FMT_INDEX16, 1);
    W32(ARG(5), com_new(&mesh_interface, 0, mesh));
    RET(6, S_OK);
}

void brian_insert_effect(CPU *c) {
    uint32_t list = R32(c->esp + 4), node = R32(c->esp + 8);
    uint32_t first = R32(list);
    W32(node + 0x10, 0);
    W32(node + 0x14, first);
    if (first) W32(first + 0x10, node);
    W32(list, node);
}

void w_D3DXFilterTexture(CPU *c) {
    ComObj *object = com_get(ARG(0));
    if (!object || (object->type != RT_TEXTURE && object->type != RT_CUBETEXTURE))
        RET(4, D3DERR_INVALIDCALL);
    Texture *texture = object->data;
    uint32_t source = ARG(2) == 0xffffffffu ? 0 : ARG(2);
    if (source >= texture->levels) RET(4, D3DERR_INVALIDCALL);
    if (source + 1 == texture->levels) RET(4, S_OK);
    if (texture->format != FMT_A8R8G8B8 && texture->format != FMT_X8R8G8B8)
        RET(4, D3DERR_NOTAVAILABLE);
    for (uint32_t face = 0; face < texture->faces; face++) {
        for (uint32_t level = source + 1; level < texture->levels; level++) {
            uint32_t previous = level - 1;
            if (!texture->mem[face][previous] || !texture->mem[face][level])
                RET(4, D3DERR_INVALIDCALL);
            const uint8_t *src = HP(texture->mem[face][previous]);
            uint8_t *dst = HP(texture->mem[face][level]);
            for (uint32_t y = 0; y < texture->lh[level]; y++) {
                uint32_t y0 = y * 2, y1 = y0 + (y0 + 1 < texture->lh[previous]);
                for (uint32_t x = 0; x < texture->lw[level]; x++) {
                    uint32_t x0 = x * 2, x1 = x0 + (x0 + 1 < texture->lw[previous]);
                    const uint8_t *a = src + y0 * texture->pitch[previous];
                    const uint8_t *b = src + y1 * texture->pitch[previous];
                    for (uint32_t channel = 0; channel < 4; channel++) {
                        uint32_t sum = a[4*x0 + channel] + a[4*x1 + channel]
                                     + b[4*x0 + channel] + b[4*x1 + channel];
                        dst[y * texture->pitch[level] + 4*x + channel] = (sum + 2) / 4;
                    }
                }
            }
        }
    }
    texture->version++;
    RET(4, S_OK);
}

void w_D3DXCreateTextureFromFileInMemoryEx(CPU *c) {
    uint32_t out = ARG(14), info = ARG(12);
    if (!out) RET(15, D3DERR_INVALIDCALL);
    uint32_t object = dds_texture(ARG(1), ARG(2), 0);
    W32(out, object);
    if (!object) RET(15, 0x88760b59u);
    Texture *texture = com_data(object);
    if (info) {
        W32(info, texture->width); W32(info + 4, texture->height); W32(info + 8, 1);
        W32(info + 12, texture->levels); W32(info + 16, texture->format);
        W32(info + 20, RT_TEXTURE); W32(info + 24, 4 /* D3DXIFF_DDS */);
    }
    RET(15, S_OK);
}
static const ComMethod effect_pool_methods[] = {
    { "QueryInterface", 2, com_QueryInterface }, { "AddRef", 0, com_AddRef }, { "Release", 0, com_Release },
};
static ComInterface effect_pool = { "ID3DXEffectPool", effect_pool_methods, 3, 0, free };
void w_D3DXCreateEffectPool(CPU *c) {
    if (!ARG(0)) RET(1, D3DERR_INVALIDCALL);
    W32(ARG(0), com_new(&effect_pool, 0, NULL));
    RET(1, S_OK);
}
W(dev9_CreateQuery) {
    if (ARG(2)) W32(ARG(2), 0);
    RET(3, D3DERR_NOTAVAILABLE);
}
#define D9(slot, method, nargs, handler) [slot] = { #method, nargs, handler }
static const ComMethod d3d9_device_methods[119] = {
    D9(0, QueryInterface, 2, com_QueryInterface), D9(1, AddRef, 0, com_AddRef),
    D9(2, Release, 0, com_Release), D9(3, TestCooperativeLevel, 0, dev_TestCooperativeLevel),
    D9(4, GetAvailableTextureMem, 0, dev_GetAvailableTextureMem),
    D9(5, EvictManagedResources, 0, dev_TestCooperativeLevel),
    D9(6, GetDirect3D, 1, dev_GetDirect3D), D9(7, GetDeviceCaps, 1, dev9_GetDeviceCaps),
    D9(8, GetDisplayMode, 2, dev9_GetDisplayMode),
    D9(9, GetCreationParameters, 1, dev_GetCreationParameters),
    D9(10, SetCursorProperties, 3, dev_SetCursorProperties),
    D9(11, SetCursorPosition, 3, dev_SetCursorPosition), D9(12, ShowCursor, 1, dev_ShowCursor),
    D9(16, Reset, 1, dev_Reset), D9(17, Present, 4, dev_Present), D9(18, GetBackBuffer, 4, dev9_GetBackBuffer),
    D9(23, CreateTexture, 8, dev9_CreateTexture),
    D9(25, CreateCubeTexture, 7, dev9_CreateCubeTexture),
    D9(26, CreateVertexBuffer, 6, dev9_CreateVertexBuffer),
    D9(27, CreateIndexBuffer, 6, dev9_CreateIndexBuffer),
    D9(28, CreateRenderTarget, 8, dev9_CreateRenderTarget),
    D9(29, CreateDepthStencilSurface, 8, dev9_CreateDepthStencilSurface),
    D9(31, UpdateTexture, 2, dev_UpdateTexture),
    D9(36, CreateOffscreenPlainSurface, 6, dev9_CreateOffscreenPlainSurface),
    D9(37, SetRenderTarget, 2, dev9_SetRenderTarget), D9(38, GetRenderTarget, 2, dev9_GetRenderTarget),
    D9(39, SetDepthStencilSurface, 1, dev9_SetDepthStencilSurface),
    D9(40, GetDepthStencilSurface, 1, dev_GetDepthStencilSurface),
    D9(41, BeginScene, 0, dev_BeginScene), D9(42, EndScene, 0, dev_EndScene), D9(43, Clear, 6, dev_Clear),
    D9(44, SetTransform, 2, dev_SetTransform), D9(45, GetTransform, 2, dev_GetTransform),
    D9(46, MultiplyTransform, 2, dev_MultiplyTransform), D9(47, SetViewport, 1, dev_SetViewport),
    D9(48, GetViewport, 1, dev_GetViewport), D9(49, SetMaterial, 1, dev_SetMaterial),
    D9(50, GetMaterial, 1, dev_GetMaterial), D9(51, SetLight, 2, dev_SetLight),
    D9(52, GetLight, 2, dev_GetLight), D9(53, LightEnable, 2, dev_LightEnable),
    D9(54, GetLightEnable, 2, dev_GetLightEnable), D9(55, SetClipPlane, 2, dev_SetClipPlane),
    D9(56, GetClipPlane, 2, dev_GetClipPlane), D9(57, SetRenderState, 2, dev_SetRenderState),
    D9(58, GetRenderState, 2, dev_GetRenderState), D9(64, GetTexture, 2, dev_GetTexture),
    D9(65, SetTexture, 2, dev_SetTexture), D9(66, GetTextureStageState, 3, dev_GetTextureStageState),
    D9(67, SetTextureStageState, 3, dev_SetTextureStageState), D9(68, GetSamplerState, 3, dev9_GetSamplerState), D9(69, SetSamplerState, 3, dev9_SetSamplerState),
    D9(70, ValidateDevice, 1, dev_ValidateDevice),
    D9(79, SetNPatchMode, 1, dev9_SetNPatchMode),
    D9(81, DrawPrimitive, 3, dev_DrawPrimitive), D9(82, DrawIndexedPrimitive, 6, dev9_DrawIndexedPrimitive), D9(83, DrawPrimitiveUP, 4, dev_DrawPrimitiveUP),
    D9(84, DrawIndexedPrimitiveUP, 8, dev_DrawIndexedPrimitiveUP),
    D9(86, CreateVertexDeclaration, 2, dev9_CreateVertexDeclaration),
    D9(87, SetVertexDeclaration, 1, dev9_SetVertexDeclaration),
    D9(88, GetVertexDeclaration, 1, dev9_GetVertexDeclaration),
    D9(89, SetFVF, 1, dev9_SetFVF), D9(90, GetFVF, 1, dev9_GetFVF),
    D9(100, SetStreamSource, 4, dev9_SetStreamSource),
    D9(104, SetIndices, 1, dev9_SetIndices), D9(105, GetIndices, 1, dev9_GetIndices),
    D9(91, CreateVertexShader, 2, dev9_CreateVertexShader),
    D9(92, SetVertexShader, 1, dev9_SetVertexShader), D9(93, GetVertexShader, 1, dev9_GetVertexShader),
    D9(106, CreatePixelShader, 2, dev9_CreatePixelShader),
    D9(107, SetPixelShader, 1, dev9_SetPixelShader), D9(108, GetPixelShader, 1, dev9_GetPixelShader),
    D9(94, SetVertexShaderConstantF, 3, dev_SetVertexShaderConstant),
    D9(95, GetVertexShaderConstantF, 3, dev_GetVertexShaderConstant),
    D9(109, SetPixelShaderConstantF, 3, dev_SetPixelShaderConstant),
    D9(110, GetPixelShaderConstantF, 3, dev_GetPixelShaderConstant),
    D9(118, CreateQuery, 2, dev9_CreateQuery),
};
#undef D9
ComInterface brian_d3d9_device = { "IDirect3DDevice9", d3d9_device_methods, 119, 0 };
#endif

/* ------------------------------------------------------------------ common resource methods */

static void out_addref(uint32_t out, uint32_t obj);
W(res_GetDevice) { out_addref(ARG(1), g_device_object); RET(2, g_device_object ? S_OK : D3DERR_INVALIDCALL); }
W(res_SetPrivateData) { RET(5, S_OK); }
W(res_GetPrivateData) { RET(4, 0x88760866u /* D3DERR_NOTFOUND */); }
W(res_FreePrivateData) { RET(2, S_OK); }
W(res_SetPriority) { RET(2, 0); }
W(res_GetPriority) { RET(1, 0); }
W(res_PreLoad) { RET(1, 0); }
W(res_GetType) { ComObj *o = com_get(THIS); RET(1, o ? (uint32_t)o->type : 0); }
W(tex_SetLOD) { RET(2, 0); }
W(tex_GetLOD) { RET(1, 0); }
W(tex_GetLevelCount) { Texture *t = com_data(THIS); RET(1, t ? t->levels : 1); }

#define RESOURCE_METHODS \
    { "QueryInterface", 2, com_QueryInterface }, { "AddRef", 0, com_AddRef }, { "Release", 0, com_Release }, \
    { "GetDevice", 1, res_GetDevice }, { "SetPrivateData", 4, res_SetPrivateData }, \
    { "GetPrivateData", 3, res_GetPrivateData }, { "FreePrivateData", 1, res_FreePrivateData }, \
    { "SetPriority", 1, res_SetPriority }, { "GetPriority", 0, res_GetPriority }, { "PreLoad", 0, res_PreLoad }, \
    { "GetType", 0, res_GetType }
#define BASETEXTURE_METHODS RESOURCE_METHODS, { "SetLOD", 1, tex_SetLOD }, { "GetLOD", 0, tex_GetLOD }, \
    { "GetLevelCount", 0, tex_GetLevelCount }

static void write_desc(uint32_t p, uint32_t fmt, uint32_t type, uint32_t usage, uint32_t pool, uint32_t size,
                       uint32_t w, uint32_t h) {
    W32(p, fmt); W32(p + 4, type); W32(p + 8, usage); W32(p + 12, pool); W32(p + 16, size); W32(p + 20, 0);
    W32(p + 24, w); W32(p + 28, h);
}

static uint32_t texture_surface(uint32_t tex_obj, Texture *t, uint32_t face, uint32_t level) {
    if (!t->surfaces[face][level]) {
        Surface *s = calloc(1, sizeof *s);
        s->gpu_id = gpu_new_id();
        s->format = t->format; s->width = t->lw[level]; s->height = t->lh[level]; s->pitch = t->pitch[level];
        s->mem = t->mem[face][level]; s->container = tex_obj; s->face = (int)face; s->level = (int)level;
        s->is_rt = (t->usage & 1) != 0; s->is_depth = (t->usage & 2) != 0;
        ComInterface *iface = &IDirect3DSurface8_i;
#ifdef RC_BRIAN_LARA
        if (g_d3d9_device) iface = &d3d9_surface;
#endif
        t->surfaces[face][level] = com_new(iface, RT_SURFACE, s);
    }
    ComObj *o = com_get(t->surfaces[face][level]);
    if (o) o->refs++;
    return t->surfaces[face][level];
}

static void destroy_texture(void *p) {
    Texture *t = p;
    if (g_render->destroy_texture) g_render->destroy_texture(t);
    for (uint32_t f = 0; f < t->faces; f++)
        for (uint32_t l = 0; l < t->levels; l++) {
            heap_free(t->mem[f][l]);
            /* level surfaces handed out earlier point into this memory: detach them, then drop the reference the
               texture holds on each (texture_surface). Without that a surface outlived its texture even after the
               game released it: one COM slot (of 65,536), its memory and any render target behind it per level
               surface ever handed out, until the slots ran out ("too many live COM objects") in the fifth match. */
            uint32_t sg = t->surfaces[f][l];
            Surface *s = sg ? com_data(sg) : NULL;
            if (s) { s->mem = 0; s->container = 0; }
            if (sg) com_release(sg);
        }
    free(t);
}
static void destroy_surface(void *p) {
    Surface *s = p;
    if (g_render->destroy_surface) g_render->destroy_surface(s);
    if (!s->container && s->mem) heap_free(s->mem);  /* level surfaces don't own their memory */
    if (s->container) {
        Texture *t = com_data(s->container);
        if (t) t->surfaces[s->face][s->level] = 0;
    }
    free(s);
}
static void destroy_buffer(void *p) { Buffer *b = p; heap_free(b->mem); free(b); }

/* IDirect3DTexture8 */
W(tx_GetLevelDesc) {
    Texture *t = com_data(THIS);
    uint32_t l = ARG(1);
    if (!t || l >= t->levels) RET(3, D3DERR_INVALIDCALL);
    write_desc(ARG(2), t->format, RT_SURFACE, t->usage, t->pool, t->size[l], t->lw[l], t->lh[l]);
    RET(3, S_OK);
}
W(tx_GetSurfaceLevel) {
    Texture *t = com_data(THIS);
    if (!t || ARG(1) >= t->levels) RET(3, D3DERR_INVALIDCALL);
    W32(ARG(2), texture_surface(THIS, t, 0, ARG(1)));
    RET(3, S_OK);
}
static void lock_rect(uint32_t out, uint32_t mem, uint32_t pitch, uint32_t fmt, uint32_t rect) {
    uint32_t off = 0;
    if (rect) {
        uint32_t x = R32(rect), y = R32(rect + 4);
        if (format_is_dxt(fmt)) off = (y / 4) * pitch + (x / 4) * (fmt == FMT_DXT1 ? 8 : 16);
        else off = y * pitch + x * format_bpp(fmt) / 8;
    }
    W32(out, pitch);
    W32(out + 4, mem + off);
}
W(tx_LockRect) {
    Texture *t = com_data(THIS);
    uint32_t l = ARG(1);
    if (!t || l >= t->levels) RET(5, D3DERR_INVALIDCALL);
    lock_rect(ARG(2), t->mem[0][l], t->pitch[l], t->format, ARG(3));
    RET(5, S_OK);
}
W(tx_UnlockRect) { Texture *t = com_data(THIS); if (t) t->version++; RET(2, S_OK); }
W(tx_AddDirtyRect) { RET(2, S_OK); }

static const ComMethod tex_methods[] = {
    BASETEXTURE_METHODS, { "GetLevelDesc", 2, tx_GetLevelDesc }, { "GetSurfaceLevel", 2, tx_GetSurfaceLevel },
    { "LockRect", 4, tx_LockRect }, { "UnlockRect", 1, tx_UnlockRect }, { "AddDirtyRect", 1, tx_AddDirtyRect },
};
static ComInterface IDirect3DTexture8_i = { "IDirect3DTexture8", tex_methods, 19, 0, destroy_texture };

/* IDirect3DCubeTexture8 */
W(cube_GetCubeMapSurface) {
    Texture *t = com_data(THIS);
    if (!t || ARG(1) > 5 || ARG(2) >= t->levels) RET(4, D3DERR_INVALIDCALL);
    W32(ARG(3), texture_surface(THIS, t, ARG(1), ARG(2)));
    RET(4, S_OK);
}
W(cube_LockRect) {
    Texture *t = com_data(THIS);
    uint32_t f = ARG(1), l = ARG(2);
    if (!t || f > 5 || l >= t->levels) RET(6, D3DERR_INVALIDCALL);
    lock_rect(ARG(3), t->mem[f][l], t->pitch[l], t->format, ARG(4));
    RET(6, S_OK);
}
W(cube_UnlockRect) { Texture *t = com_data(THIS); if (t) t->version++; RET(3, S_OK); }
W(cube_AddDirtyRect) { RET(3, S_OK); }
static const ComMethod cube_methods[] = {
    BASETEXTURE_METHODS, { "GetLevelDesc", 2, tx_GetLevelDesc }, { "GetCubeMapSurface", 3, cube_GetCubeMapSurface },
    { "LockRect", 5, cube_LockRect }, { "UnlockRect", 2, cube_UnlockRect }, { "AddDirtyRect", 2, cube_AddDirtyRect },
};
static ComInterface IDirect3DCubeTexture8_i = { "IDirect3DCubeTexture8", cube_methods, 19, 0, destroy_texture };

#ifdef RC_BRIAN_LARA
W(tex9_SetAutoGenFilterType) { RET(2, D3DERR_NOTAVAILABLE); }
W(tex9_GetAutoGenFilterType) { RET(1, 0); }
W(tex9_GenerateMipSubLevels) { RET(1, 0); }
W(tex9_GetLevelDesc) {
    Texture *texture = com_data(THIS);
    uint32_t level = ARG(1), out = ARG(2);
    if (!texture || level >= texture->levels || !out) RET(3, D3DERR_INVALIDCALL);
    write_desc(out, texture->format, RT_SURFACE, texture->usage, texture->pool, 0,
               texture->lw[level], texture->lh[level]);
    RET(3, S_OK);
}
#define TEXTURE9_METHODS BASETEXTURE_METHODS, \
    { "SetAutoGenFilterType", 1, tex9_SetAutoGenFilterType }, \
    { "GetAutoGenFilterType", 0, tex9_GetAutoGenFilterType }, \
    { "GenerateMipSubLevels", 0, tex9_GenerateMipSubLevels }, \
    { "GetLevelDesc", 2, tex9_GetLevelDesc }
static const ComMethod texture9_methods[] = {
    TEXTURE9_METHODS, { "GetSurfaceLevel", 2, tx_GetSurfaceLevel },
    { "LockRect", 4, tx_LockRect }, { "UnlockRect", 1, tx_UnlockRect }, { "AddDirtyRect", 1, tx_AddDirtyRect },
};
static const ComMethod cube9_methods[] = {
    TEXTURE9_METHODS, { "GetCubeMapSurface", 3, cube_GetCubeMapSurface },
    { "LockRect", 5, cube_LockRect }, { "UnlockRect", 2, cube_UnlockRect }, { "AddDirtyRect", 2, cube_AddDirtyRect },
};
#undef TEXTURE9_METHODS
static ComInterface d3d9_texture = { "IDirect3DTexture9", texture9_methods, 22, 0, destroy_texture };
static ComInterface d3d9_cube = { "IDirect3DCubeTexture9", cube9_methods, 22, 0, destroy_texture };
#endif

static const ComMethod vol_methods[] = {
    BASETEXTURE_METHODS, { "GetLevelDesc", 2, NULL }, { "GetVolumeLevel", 2, NULL }, { "LockBox", 4, NULL },
    { "UnlockBox", 1, NULL }, { "AddDirtyBox", 1, NULL },
};
static ComInterface IDirect3DVolumeTexture8_i __attribute__((unused)) = { "IDirect3DVolumeTexture8", vol_methods, 19, 0 };

/* IDirect3DSurface8 */
W(surf_GetDevice) { out_addref(ARG(1), g_device_object); RET(2, g_device_object ? S_OK : D3DERR_INVALIDCALL); }
W(surf_GetContainer) {
    Surface *s = com_data(THIS);
    if (!s || !s->container) RET(3, D3DERR_INVALIDCALL);
    out_addref(ARG(2), s->container);
    RET(3, S_OK);
}
W(surf_GetDesc) {
    Surface *s = com_data(THIS);
    if (!s) RET(2, D3DERR_INVALIDCALL);
    write_desc(ARG(1), s->format, RT_SURFACE, s->is_rt ? 1 : s->is_depth ? 2 : 0, 0,
               s->pitch * level_rows(s->format, s->height), s->width, s->height);
    RET(2, S_OK);
}
W(surf_LockRect) {
    Surface *s = com_data(THIS);
    if (!s) RET(4, D3DERR_INVALIDCALL);
    if (g_device && is_gpu_surface(g_device, s) && g_render->readback) g_render->readback(g_device, s);
    if (!s->mem) s->mem = heap_alloc(s->pitch * level_rows(s->format, s->height) + 16, 1);
    lock_rect(ARG(1), s->mem, s->pitch, s->format, ARG(2));
    RET(4, S_OK);
}
W(surf_UnlockRect) {
    Surface *s = com_data(THIS);
    if (s) touch_container(s);
    if (s && s->is_rt && g_device && g_render->upload_surface) g_render->upload_surface(g_device, s);
    RET(1, S_OK);
}
static const ComMethod surf_methods[] = {
    { "QueryInterface", 2, com_QueryInterface }, { "AddRef", 0, com_AddRef }, { "Release", 0, com_Release },
    { "GetDevice", 1, surf_GetDevice }, { "SetPrivateData", 4, res_SetPrivateData },
    { "GetPrivateData", 3, res_GetPrivateData }, { "FreePrivateData", 1, res_FreePrivateData },
    { "GetContainer", 2, surf_GetContainer }, { "GetDesc", 1, surf_GetDesc }, { "LockRect", 3, surf_LockRect },
    { "UnlockRect", 0, surf_UnlockRect },
};
static ComInterface IDirect3DSurface8_i = { "IDirect3DSurface8", surf_methods, 11, 0, destroy_surface };

#ifdef RC_BRIAN_LARA
W(surf9_GetDesc) {
    Surface *s = com_data(THIS);
    uint32_t desc = ARG(1);
    if (!s || !desc) RET(2, D3DERR_INVALIDCALL);
    W32(desc, s->format); W32(desc + 4, RT_SURFACE);
    W32(desc + 8, s->is_rt ? 1 : s->is_depth ? 2 : s->usage);
    W32(desc + 12, s->pool); W32(desc + 16, 0); W32(desc + 20, 0);
    W32(desc + 24, s->width); W32(desc + 28, s->height);
    RET(2, S_OK);
}
static const ComMethod d3d9_surface_methods[17] = {
    RESOURCE_METHODS,
    { "GetContainer", 2, surf_GetContainer }, { "GetDesc", 1, surf9_GetDesc },
    { "LockRect", 3, surf_LockRect }, { "UnlockRect", 0, surf_UnlockRect },
};
static ComInterface d3d9_surface = {
    "IDirect3DSurface9", d3d9_surface_methods, 17, 0, destroy_surface
};
#endif

/* Vertex / index buffers */
W(buf_Lock) {
    Buffer *b = com_data(THIS);
    if (!b) RET(5, D3DERR_INVALIDCALL);
    W32(ARG(3), b->mem + ARG(1));
    RET(5, S_OK);
}
W(buf_Unlock) { Buffer *b = com_data(THIS); if (b) b->version++; RET(1, S_OK); }
W(buf_GetDesc) {
    Buffer *b = com_data(THIS);
    uint32_t p = ARG(1);
    if (!b) RET(2, D3DERR_INVALIDCALL);
    W32(p, b->index ? b->fvf_or_format : 100 /* D3DFMT_VERTEXDATA */);
    W32(p + 4, b->index ? RT_INDEXBUFFER : RT_VERTEXBUFFER);
    W32(p + 8, b->usage); W32(p + 12, b->pool); W32(p + 16, b->size);
    if (!b->index) W32(p + 20, b->fvf_or_format);
    RET(2, S_OK);
}
static const ComMethod vb_methods[] = {
    RESOURCE_METHODS, { "Lock", 4, buf_Lock }, { "Unlock", 0, buf_Unlock }, { "GetDesc", 1, buf_GetDesc },
};
static ComInterface IDirect3DVertexBuffer8_i = { "IDirect3DVertexBuffer8", vb_methods, 14, 0, destroy_buffer };
static ComInterface IDirect3DIndexBuffer8_i = { "IDirect3DIndexBuffer8", vb_methods, 14, 0, destroy_buffer };

static const ComMethod sc_methods[] = {
    { "QueryInterface", 2, com_QueryInterface }, { "AddRef", 0, com_AddRef }, { "Release", 0, com_Release },
    { "Present", 4, NULL }, { "GetBackBuffer", 3, NULL },
};
static ComInterface IDirect3DSwapChain8_i __attribute__((unused)) = { "IDirect3DSwapChain8", sc_methods, 5, 0 };

/* ------------------------------------------------------------------ headless backend */

/* Headless "vsync": pace Present to refresh_hz() (60 by default) like a real display would. RC_NO_PACE=1 skips the wait, so a
   deterministic run (virtual clock) goes as fast as the host allows: a benchmark of the CPU-side work. */
static void hl_present(Device *d) {
    (void)d;
    static double next;
    static int nopace = -1;
    if (nopace < 0) nopace = getenv("RC_NO_PACE") != NULL;
    if (nopace) return;
    double now = host_seconds();
    if (next == 0 || now - next > 0.1) next = now;
    next += 1.0 / refresh_hz();
    if (next > now) usleep((useconds_t)((next - now) * 1e6));
}
RenderBackend g_render_headless = { "headless", NULL, NULL, NULL, hl_present, NULL };
