/* Vertices y luces del microcodigo Naboo en SH4 (dc_geom.S). Todos piden n >= 1.
 * Semantica de referencia: adjustVtx y lightingOverlay1/2 de pc_port/patches/rt64_render.patch. */
#ifndef DC_GEOM_H
#define DC_GEOM_H
#include <stdint.h>

/* XMTRX debe llevar MVP con el origen de los vertices, el viewport y el plano cercano ya
 * incluidos: x/w, y/w salen en pixeles y nd > 0 es delante del plano. Para recortar se
 * interpolan x, y, nd, w. */
typedef struct {
    float x, y, nd, w;
    float sx, sy, iw; /* solo validos con nd > 0 */
    uint32_t out;     /* fuera de 640x480: 1 izq 2 der 4 arriba 8 abajo, 16 delante del plano cercano */
} DcVtx;

/* Luz ya multiplicada por el factor de color del material (DMEM 0x158/0x15C). El tipo 4,
 * que suma sin modular, no pasa por aqui. */
typedef struct {
    float x, y, z, zero;    /* direccion o posicion */
    float r, g, b;          /* direccional: luz * factor / 2^38; puntual: / 2^16 */
    float slope;            /* puntual: -(2^32 - atenuacion) / 2^32 */
    const int16_t (*pos)[4]; /* puntual: posiciones que indexa idx (indice * 8) */
    uint32_t stride;        /* puntual: bytes entre indices (1 en overlay 1, 4 en overlay 2) */
} DcLight;

void dc_vtx_xform(DcVtx *out, const int16_t (*in)[4], int n);
/* acc empieza en la luz ambiente * factor / 2^16; acc[3] en factor alfa / 2^8 */
void dc_light_dir(float (*acc)[4], const int8_t (*nrm)[4], int n, const DcLight *l);
void dc_light_point(float (*acc)[4], const uint8_t *idx, int n, const DcLight *l);
void dc_light_end(uint32_t *argb, const float (*acc)[4], const uint8_t (*rgba)[4], int n);
/* Silueta de las sombras (dc_shadow.c): bordes por fila y relleno de la fila de 64 puntos. */
void dc_span_edge(int32_t (*lr)[2], int32_t x, int32_t n, int32_t k, int rows);
void dc_span_or(uint32_t (*row)[2], const int32_t (*lr)[2], int rows, int max);
/* Sombras: 32 vertices a la caja de la luz (XMTRX). out = {u, v, d, marcas, pu, pv, -, -}, alineado a 32. */
uint32_t dc_shadow_xform(float (*out)[8], const DcVtx *v, const float p[5]); /* p = dist, dist/3, fade, BEHIND, 0.5 */
int dc_shadow_far(const DcVtx *v, const float p[4]);                         /* p = lo, hi, BEHIND, fade */
/* Un vertice con textura de la orden de triangulos, en ASM: escribe sus 8 palabras en o (cola o RAM, alineado a 32).
 * sh = {marca, argb, oargb}; st = s10.5 (s arriba, t abajo); z = iw * mk, u = s * su + ou, v = t * sv + ov.
 * Son las de dc_naboo.c, sin los "mov; add; fmov" por palabra que genera el compilador. */
static inline __attribute__((always_inline)) void dc_vertex(void *o, const DcVtx *q, const void *sh, uint32_t st,
    float mk, float su, float ou, float sv, float ov, uint32_t cmd)
{
    float x, y, z, u, v;
    uint32_t t;
    __asm__ volatile(
        "mov     %[q],%[t]\n\t"
        "add     #16,%[t]\n\t"
        "fmov.s  @%[t]+,%[x]\n\t"
        "fmov.s  @%[t]+,%[y]\n\t"
        "fmov.s  @%[t],%[z]\n\t"
        "exts.w  %[st],%[t]\n\t"
        "lds     %[t],fpul\n\t"
        "fmul    %[mk],%[z]\n\t"
        "float   fpul,fr0\n\t"
        "fmov    %[ov],%[v]\n\t"
        "mov     %[st],%[t]\n\t"
        "shlr16  %[t]\n\t"
        "fmac    fr0,%[sv],%[v]\n\t"
        "exts.w  %[t],%[t]\n\t"
        "lds     %[t],fpul\n\t"
        "float   fpul,fr0\n\t"
        "fmov    %[ou],%[u]\n\t"
        "add     #32,%[o]\n\t"
        "fmac    fr0,%[su],%[u]\n\t"
        "mov.l   @(8,%[sh]),%[t]\n\t"
        "mov.l   %[t],@-%[o]\n\t"
        "mov.l   @(4,%[sh]),%[t]\n\t"
        "mov.l   %[t],@-%[o]\n\t"
        "fmov.s  %[v],@-%[o]\n\t"
        "fmov.s  %[u],@-%[o]\n\t"
        "fmov.s  %[z],@-%[o]\n\t"
        "fmov.s  %[y],@-%[o]\n\t"
        "fmov.s  %[x],@-%[o]\n\t"
        "mov.l   %[cmd],@-%[o]"
        : [o] "+r"(o), [t] "=&r"(t), [x] "=&f"(x), [y] "=&f"(y), [z] "=&f"(z), [u] "=&f"(u), [v] "=&f"(v)
        : [q] "r"(q), [sh] "r"(sh), [st] "r"(st), [mk] "f"(mk), [su] "f"(su), [ou] "f"(ou), [sv] "f"(sv),
          [ov] "f"(ov), [cmd] "r"(cmd)
        : "fr0", "fpul", "memory");
}
void dc_copy8(void *dst, const void *src, int n); /* n grupos de 8 bytes; dst y src alineados a 8 */
#endif
