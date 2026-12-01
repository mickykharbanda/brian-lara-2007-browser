#ifdef RC_BRIAN_LARA
#include "win32.h"
#include <math.h>

void w_D3DXMatrixMultiply(CPU *c) {
    uint32_t out = ARG(0), left = ARG(1), right = ARG(2);
    float result[16];
    for (unsigned row = 0; row < 4; row++)
        for (unsigned col = 0; col < 4; col++) {
            float value = 0.f;
            for (unsigned i = 0; i < 4; i++)
                value += RF32(left + 4 * (row * 4 + i)) * RF32(right + 4 * (i * 4 + col));
            result[row * 4 + col] = value;
        }
    memcpy(HP(out), result, sizeof result);
    RET(3, out);
}

void w_D3DXVec4Transform(CPU *c) {
    uint32_t out = ARG(0), vector = ARG(1), matrix = ARG(2);
    float result[4];
    for (unsigned col = 0; col < 4; col++) {
        float value = 0.f;
        for (unsigned row = 0; row < 4; row++)
            value += RF32(vector + 4 * row) * RF32(matrix + 4 * (row * 4 + col));
        result[col] = value;
    }
    memcpy(HP(out), result, sizeof result);
    RET(3, out);
}

void w_D3DXMatrixInverse(CPU *c) {
    uint32_t out = ARG(0), det_out = ARG(1), matrix = ARG(2);
    double a[4][8] = {{0}};
    for (unsigned r = 0; r < 4; r++) {
        for (unsigned j = 0; j < 4; j++) a[r][j] = RF32(matrix + 4 * (r * 4 + j));
        a[r][r + 4] = 1;
    }
    double det = 1;
    for (unsigned col = 0; col < 4; col++) {
        unsigned pivot = col;
        for (unsigned r = col + 1; r < 4; r++)
            if (fabs(a[r][col]) > fabs(a[pivot][col])) pivot = r;
        if (a[pivot][col] == 0) {
            if (det_out) WF32(det_out, 0);
            RET(3, 0);
        }
        if (pivot != col) {
            for (unsigned j = 0; j < 8; j++) {
                double v = a[pivot][j];
                a[pivot][j] = a[col][j];
                a[col][j] = v;
            }
            det = -det;
        }
        double divisor = a[col][col];
        det *= divisor;
        for (unsigned j = 0; j < 8; j++) a[col][j] /= divisor;
        for (unsigned r = 0; r < 4; r++) {
            if (r == col) continue;
            double factor = a[r][col];
            for (unsigned j = 0; j < 8; j++) a[r][j] -= factor * a[col][j];
        }
    }
    for (unsigned r = 0; r < 4; r++)
        for (unsigned j = 0; j < 4; j++) WF32(out + 4 * (r * 4 + j), (float)a[r][j + 4]);
    if (det_out) WF32(det_out, (float)det);
    RET(3, out);
}

/* rotation by `angle` about `axis` (normalised), row-vector convention like the rest of D3DX */
void w_D3DXMatrixRotationAxis(CPU *c) {
    uint32_t out = ARG(0), axis = ARG(1);
    float angle; uint32_t bits = ARG(2); memcpy(&angle, &bits, 4);
    float x = RF32(axis), y = RF32(axis + 4), z = RF32(axis + 8);
    float len = sqrtf(x * x + y * y + z * z);
    if (len > 0.f) { x /= len; y /= len; z /= len; }
    float s = sinf(angle), co = cosf(angle), t = 1.f - co;
    float m[16] = {
        t * x * x + co,     t * x * y + s * z, t * x * z - s * y, 0.f,
        t * x * y - s * z, t * y * y + co,     t * y * z + s * x, 0.f,
        t * x * z + s * y, t * y * z - s * x, t * z * z + co,     0.f,
        0.f, 0.f, 0.f, 1.f,
    };
    memcpy(HP(out), m, sizeof m);
    RET(3, out);
}

static uint32_t decl_type_size(uint32_t type) {
    static const uint8_t size[17] = { 4, 8, 12, 16, 4, 4, 4, 8, 4, 4, 8, 4, 8, 4, 4, 4, 8 };
    return type < 17 ? size[type] : 0;
}
void w_D3DXGetDeclLength(CPU *c) {
    uint32_t d = ARG(0), n = 0;
    if (d) while (n < 65 && R16(d + 8 * n) != 0xff) n++;
    RET(1, n);
}
void w_D3DXGetDeclVertexSize(CPU *c) {
    uint32_t d = ARG(0), stream = ARG(1), size = 0;
    for (uint32_t i = 0; d && i < 65 && R16(d + 8 * i) != 0xff; i++) {
        if (R16(d + 8 * i) != stream) continue;
        uint32_t end = R16(d + 8 * i + 2) + decl_type_size(R8(d + 8 * i + 4));
        if (end > size) size = end;
    }
    RET(2, size);
}
void w_D3DXGetShaderVersion(CPU *c) { RET(1, ARG(0) ? R32(ARG(0)) : 0); }
void w_D3DXDeclaratorFromFVF(CPU *c) {
    uint32_t fvf = ARG(0), out = ARG(1), n = 0, off = 0;
    if (!out) RET(2, 0x8876086cu);
#define EL(type, usage, index, size) do { W16(out + 8 * n, 0); W16(out + 8 * n + 2, (uint16_t)off); W8(out + 8 * n + 4, type); \
        W8(out + 8 * n + 5, 0); W8(out + 8 * n + 6, usage); W8(out + 8 * n + 7, index); n++; off += size; } while (0)
    uint32_t pos = fvf & 0xE;
    if (pos == 4) EL(3, 9, 0, 16);
    else if (pos) {
        EL(2, 0, 0, 12);
        if (pos >= 6) { uint32_t w = (pos - 4) / 2; EL(w - 1, 1, 0, 4 * w); }
    }
    if (fvf & 0x10) EL(2, 3, 0, 12);
    if (fvf & 0x20) EL(0, 4, 0, 4);
    if (fvf & 0x40) EL(4, 10, 0, 4);
    if (fvf & 0x80) EL(4, 10, 1, 4);
    uint32_t tex = (fvf >> 8) & 0xF;
    for (uint32_t i = 0; i < tex; i++) {
        static const uint8_t type[4] = { 1, 2, 3, 0 }, size[4] = { 8, 12, 16, 4 };
        uint32_t f = (fvf >> (16 + 2 * i)) & 3;
        EL(type[f], 5, i, size[f]);
    }
#undef EL
    W16(out + 8 * n, 0xff); W16(out + 8 * n + 2, 0); W8(out + 8 * n + 4, 17); W8(out + 8 * n + 5, 0); W8(out + 8 * n + 6, 0); W8(out + 8 * n + 7, 0);
    RET(2, 0);
}
/* textures from files on disk and volume textures: not used by the match; report invalid data */
void w_D3DXCreateTextureFromFileExA(CPU *c) { if (ARG(13)) W32(ARG(13), 0); RET(14, 0x88760b59u); }
void w_D3DXCreateVolumeTextureFromFileInMemory(CPU *c) { if (ARG(3)) W32(ARG(3), 0); RET(4, 0x88760b59u); }
#endif
