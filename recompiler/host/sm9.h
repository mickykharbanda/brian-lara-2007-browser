/* Direct3D 9 shader pairs as WGSL (see sm9.c). */
#ifndef RC_SM9_H
#define RC_SM9_H

#include <stddef.h>
#include <stdint.h>

#define SM9_SAMPLERS 8          /* pixel samplers s0-s7 */
#define SM9_VS_CONSTS 256
#define SM9_PS_CONSTS 224

/* one element of a vertex declaration (D3DVERTEXELEMENT9: usage, index, stream, D3DDECLTYPE, offset) */
typedef struct { uint8_t usage, usage_index, stream, type; uint16_t offset; } Sm9Elem;

typedef struct {
    uint32_t nattr;                                  /* vertex attributes the module reads */
    struct { uint8_t loc, stream, type; uint16_t offset; } attr[16];
    uint32_t nsamp;                                  /* highest sampler used + 1 */
    uint8_t samp_dim[16];                            /* 0 unused, 2 2D, 3 cube, 4 volume */
    uint32_t vs_consts, ps_consts;                   /* constant registers each stage can read */
} Sm9Info;

/* The module (entry points `vs` and `fs`), or NULL with a reason. The caller frees it. */
char *sm9_to_wgsl(const uint32_t *vs_code, uint32_t vs_n, const uint32_t *ps_code, uint32_t ps_n,
                  const Sm9Elem *decl, uint32_t ndecl, Sm9Info *info, char *why, size_t why_n);

int sm9_shader_ok(const uint32_t *code, uint32_t n, char *why, size_t why_n);

#endif
