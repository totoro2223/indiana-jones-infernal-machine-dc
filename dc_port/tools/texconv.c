// Compresor VQ del PowerVR para convert_tex.py, que lo compila como DLL y lo llama con ctypes.
// Metodo de trx2-dc/tools/dreamcast/texvq.c (semillas lejanas + Lloyd), aqui con texturas de
// cualquier tamano y con los mipmaps dentro del entrenamiento.
#include <stdint.h>
#include <string.h>

#define CODES 256
#define DIMS 16
#define MAXV 6000  // bloques de 128x128 con todos sus mipmaps: 5461
#define ITER 12

// Distancia de un bloque a los 256 codigos; los codigos van por dimension para que el compilador lo haga en SIMD.
static int nearest(const float *v, float code[DIMS][CODES], int n, float *dist)
{
    float d[CODES] = {0};
    for (int k = 0; k < DIMS; k++)
        for (int c = 0; c < CODES; c++) {
            float e = code[k][c] - v[k];
            d[c] += e * e;
        }
    int best = 0;
    for (int c = 1; c < n; c++)
        if (d[c] < d[best]) best = c;
    *dist = d[best];
    return best;
}

// blocks: n bloques de 4 texeles RGBA8, ya en el orden del PowerVR; los n0 primeros son del nivel grande.
// bits: niveles-1 de cada canal en el formato final. book: 256 x 4 x RGBA ya cuantizado a esos niveles.
// Devuelve cuantos codigos usa, o 0 si no cabe.
__declspec(dllexport) int vq(const uint8_t *blocks, int n, int n0, const uint8_t *bits, float alpha_weight,
                             uint8_t *book, uint8_t *index)
{
    static float vec[MAXV][DIMS], weight[MAXV], near[MAXV], code[DIMS][CODES], total[CODES], sum[CODES][DIMS];
    static uint8_t uniq[MAXV][DIMS];
    int m = 0, m0 = 0, codes, fixed;
    if (n > MAXV) return 0;
    for (int i = 0; i < n; i++) {  // bloques distintos con su peso
        int j = 0;
        while (j < m && memcmp(uniq[j], blocks + i * DIMS, DIMS)) j++;
        if (j == m) {
            memcpy(uniq[m], blocks + i * DIMS, DIMS);
            for (int k = 0; k < DIMS; k++) vec[m][k] = uniq[m][k] * (k % 4 == 3 ? alpha_weight : 1.0f);
            weight[m++] = 0;
        }
        weight[j] += i < n0 ? 1.0f : 0.5f;  // el nivel grande manda
        if (i == n0 - 1) m0 = m;
    }
    fixed = m0 <= CODES ? m0 : 0;  // si el nivel grande cabe entero, sale sin perdida
    codes = m < CODES ? m : CODES;
    memset(code, 0, sizeof code);
    for (int i = 0; i < m; i++) near[i] = 1e30f;
    for (int c = 0; c < codes; c++) {
        int pick = 0;
        if (c < fixed) pick = c;
        else
            for (int i = 1; i < m; i++)
                if (near[i] * weight[i] > near[pick] * weight[pick]) pick = i;
        for (int k = 0; k < DIMS; k++) code[k][c] = vec[pick][k];
        for (int i = 0; i < m; i++) {
            float d = 0;
            for (int k = 0; k < DIMS; k++) d += (vec[i][k] - vec[pick][k]) * (vec[i][k] - vec[pick][k]);
            if (d < near[i]) near[i] = d;
        }
    }
    for (int it = 0; it < ITER && m > CODES && !fixed; it++) {
        int worst = 0;
        memset(total, 0, sizeof total);
        memset(sum, 0, sizeof sum);
        for (int i = 0; i < m; i++) {
            int c = nearest(vec[i], code, codes, &near[i]);
            if (near[i] * weight[i] > near[worst] * weight[worst]) worst = i;
            total[c] += weight[i];
            for (int k = 0; k < DIMS; k++) sum[c][k] += vec[i][k] * weight[i];
        }
        for (int c = 0; c < codes; c++) {
            for (int k = 0; k < DIMS; k++) code[k][c] = total[c] ? sum[c][k] / total[c] : vec[worst][k];
            if (!total[c]) near[worst] = 0;
        }
    }
    for (int c = 0; c < codes; c++)
        for (int k = 0; k < DIMS; k++) {
            float scale = k % 4 == 3 ? alpha_weight : 1.0f, max = bits[k % 4];
            int q = (int)(code[k][c] / scale * max / 255.0f + 0.5f);
            book[c * DIMS + k] = q;
            // igual que expande el decodificador: replica de bits
            int full = max == 31 ? q << 3 | q >> 2 : max == 63 ? q << 2 | q >> 4 : q * (255 / (int)max);
            code[k][c] = full * scale;
        }
    for (int i = 0; i < n; i++) {
        float v[DIMS], d;
        for (int k = 0; k < DIMS; k++) v[k] = blocks[i * DIMS + k] * (k % 4 == 3 ? alpha_weight : 1.0f);
        index[i] = nearest(v, code, codes, &d);
    }
    return codes;
}
