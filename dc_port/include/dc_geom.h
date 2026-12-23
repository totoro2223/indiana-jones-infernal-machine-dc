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
void dc_copy8(void *dst, const void *src, int n); /* n grupos de 8 bytes; dst y src alineados a 8 */
#endif
