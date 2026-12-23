/* Relieve de las paredes y el suelo cercanos (dc_bump.c): el poligono otra vez con la textura de
 * normales, que oscurece lo que mira a otro lado que la luz. */
#ifndef DC_BUMP_H
#define DC_BUMP_H
#include <stdint.h>
#include "dc_geom.h"
#include "dc_gfx.h"

extern int dc_bump_on, dc_bump_live;
void dc_bump_begin(void);
void dc_bump_tag(uint32_t w1, const float vp[8], float rx, float ry);
/* xyw: x*w, y*w, w en pixeles; uv ya de la textura; lit, el color de luz; orden de tira */
void dc_bump_poly(const float (*xyw)[3], const float (*uv)[2], const uint32_t *lit, int n, float zk, const DcTex *t);
int dc_bump_end(void **cells, void **shine, int *nshine);
#endif
