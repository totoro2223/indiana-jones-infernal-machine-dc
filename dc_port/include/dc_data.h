/* Datos del disco (dc_data.c) y lo que piden a cambio el renderizador y el sonido.
 * Formatos: docstring de tools/make_disc.py. Un solo hilo de KOS (el lector) toca el disco. */
#ifndef DC_DATA_H
#define DC_DATA_H
#include <stdint.h>

/* --- dc_data.c ------------------------------------------------------------------ */
int dc_data_init(void); /* lee COMMON.BIN; 0 = sin disco o datos incorrectos */
/* Bytes [off, off+len) de CART.BIN en RAM, o NULL si ese tramo no esta residente. */
const uint8_t *dc_cart(uint32_t off, uint32_t len);
/* Tablas (claves de COMMON.BIN y MENU.BIN): 0 TEX.DIR, 1 SAMP.DIR, 2 VOICE.DIR, 3 SAMP.LVL, 4 muestras
 * comunes, 5 SONGS.DIR, 6 UI.DIR, 7 UI.BIN residente, 8 no es un puntero: posicion en MENU.BIN del resto
 * de UI.BIN, 9 tramos por nivel, 10 muestras de los menus. */
const uint8_t *dc_data_table(int n, uint32_t *size);

/* Las tablas 4 y 7 solo viven hasta dc_data_start: hay que pasarlas antes al AICA y a VRAM. */
void dc_data_start(void);
/* Trae el nivel que contiene ese punto de CART.BIN, sin bloquear: insistir hasta que
 * dc_cart lo tenga. 0 = no va en el disco tal cual (texeles, muestras y voces). */
int dc_data_want(uint32_t off);
/* Con dc_peek != 0, el tramo de un nivel va directo del disco a dst: 1 listo, 0 insistir, -1 no le toca. */
extern int dc_peek;
int dc_data_peek(uint32_t off, uint32_t len, void *dst);
void dc_data_refeed(void);       /* el sonido solto las muestras del nivel: entregarlas otra vez */
void dc_data_poll(void);         /* desde el hilo del juego: entrega texturas y muestras */

/* Lectura en segundo plano. Sectores enteros por dentro; off y len pueden ser cualquiera.
 * Las de prioridad alta (voz, cancion) pasan por delante de la precarga. dst alineado a 32. */
typedef struct DcRead {
    const char *file; /* "VOICE.BIN" */
    uint32_t off, len;
    void *dst;
    int urgent;
    volatile int done; /* 0 pendiente, 1 bien, -1 error; lo escribe el lector */
    struct DcRead *next;
    uint32_t got; /* interno */
} DcRead;
void dc_read_async(DcRead *r);

/* --- dc_tex.c: texturas de nivel en VRAM (ids de TEX.DIR) ------------------------- */
void dc_tex_level_begin(const uint16_t *ids, int n); /* suelta de VRAM lo que no este en ids */
int dc_tex_need(int id);                             /* 1 si falta subirla */
void dc_tex_put(int id, const void *data, uint32_t size);

/* --- dc_snd.c: muestras de efectos en la RAM del AICA (ids de SAMP.DIR) ------------ */
void dc_snd_level_begin(const uint16_t *ids, int n); /* conserva las comunes (tabla 4) */
int dc_snd_need(int id);
void dc_snd_put(int id, const void *data, uint32_t size);
#endif
