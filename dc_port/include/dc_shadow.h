/* Sombras proyectadas suaves (dc_shadow.c).
 * El juego elige los personajes y marca sus piezas en la lista de dibujo (orden 03). El dibujador
 * pasa los vertices que ya transformo: los de un personaje pintan su silueta en una mascara de
 * 64x64 bits y los del resto reciben el poligono con la silueta encima. Ni segunda pasada del PVR
 * ni volver a transformar nada: de la pantalla a la luz se va con una sola matriz. */
#ifndef DC_SHADOW_H
#define DC_SHADOW_H
#include <stdint.h>
#include "dc_geom.h"

extern int dc_shadow_on;   /* opcion del menu */
extern struct DcGlow { float rad, pos[3]; uint8_t rgb[4]; } dc_glow[24]; /* las luces del juego en este cuadro */
extern int dc_nglow;
extern struct DcView { float v[12], p0, p5; int seg; } dc_view; /* la camara del mundo */
extern int dc_shadow_live; /* en este tramo de la lista hay sombras que recibir o pintar */
extern int dc_shadow_kind; /* 0 recibe; 1..n pinta la silueta de ese personaje */

/* lado del juego */
int dc_shadow_thing(const float pos[3], float half, const float room[4], int max, float alpha, uint32_t parts, int nparts);
void dc_shadow_view(int seg, const float *view, const float *proj);
int dc_shadow_of(uint32_t desc);

/* lado del dibujador */
void dc_shadow_vram(void); /* tras pvr_init */
void dc_shadow_begin(void);
void dc_shadow_tag(uint32_t w1, const float vp[8], float rx, float ry);
void dc_shadow_dirty(void);
int dc_shadow_batch(const DcVtx *v); /* 0: ninguna cara de estos 32 vertices recibe sombra */
void dc_shadow_tri(const DcVtx *v, const uint8_t k[4], int n, float zk);
void dc_shadow_poly(const float (*xyw)[3], int n, float zk);
int dc_shadow_end(void **cells); /* celdas de 32 bytes que van al principio de TR */
void dc_shadow_next(void);       /* el juego empieza a juntar el cuadro siguiente */
#endif
