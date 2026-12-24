/* Uniones entre texturas que se repiten: en la ultima franja el filtro mezcla con el borde OPUESTO (la N64 tambien,
 * pero a 320x240 casi no se ve) y sale una linea. Si un poligono cabe entero en una repeticion, sus coordenadas
 * no pasan del centro del ultimo texel. Todo en las unidades de la N64 (1/32 de texel, s en los 16 bits altos). */
#pragma once
#include <stdint.h>

typedef struct { int bits, ofs, margin, tol; } DcWrap; /* bits = log2 del periodo; 0 = no tocar ese eje */

static inline const uint32_t *dc_st_inset(const DcWrap w[2], const uint32_t *st, int n, uint32_t out[4])
{
    if (!(w[0].bits | w[1].bits)) return st;
    for (int i = 0; i < n; i++) out[i] = st[i];
    for (int a = 0; a < 2; a++) {
        int sh = a ? 0 : 16, lo = 32767 * 2, hi = -32768 * 2, v[4];
        if (!w[a].bits) continue;
        for (int i = 0; i < n; i++) {
            v[i] = (int16_t)(st[i] >> sh) - w[a].ofs;
            if (v[i] < lo) lo = v[i];
            if (v[i] > hi) hi = v[i];
        }
        int per = 1 << w[a].bits, base = (lo + w[a].tol) & -per, max = base + per - w[a].margin;
        if (hi > base + per + w[a].tol) continue; /* abarca varias repeticiones */
        for (int i = 0; i < n; i++) {
            int c = v[i] < base ? base : v[i] > max ? max : v[i];
            out[i] = (out[i] & ~(0xFFFFu << sh)) | (uint32_t)(uint16_t)(c + w[a].ofs) << sh;
        }
    }
    return out;
}
