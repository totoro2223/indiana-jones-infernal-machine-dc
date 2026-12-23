/* MusyX sobre el AICA (dc_snd.c). El reloj es el del juego: su hilo de video llama a
 * hwMixerUpdate en cada vblank y ahi se procesa el tiempo que haya pasado, no un cuadro. */
#ifndef DC_SND_H
#define DC_SND_H
#include <stdint.h>

/* Tras dc_data_init y antes de dc_data_start: sube las muestras comunes (tabla 4). */
int dc_snd_init(void);

/* Los usa patches/20_sonido.patch (attract_ctx_queue.c), siempre desde un hilo del juego. */
void dc_snd_ctx(int world);                /* contexto de audio nuevo: 0 = menus, 1 = nivel */
void *dc_snd_song_load(int song, int wait); /* secuencia en el heap del juego; wait: esperar sitio */
void dc_snd_song_unload(int song);         /* -1 = todas */
void dc_snd_wait(void);                    /* duerme el hilo del juego hasta el proximo vblank */

/* Lo pone quien lee el disco: volver a entregar (dc_snd_level_begin + put) las muestras del nivel actual. */
void dc_data_refeed(void);

typedef struct {
    uint32_t frames, resyncs; /* tramos de 192 muestras; veces que se perdio el reloj */
    uint32_t writes, keyons;
    uint32_t missing;         /* notas mudas: la muestra no estaba en la RAM del AICA */
    uint32_t starved;         /* medios buferes de voz que llegaron tarde */
    uint32_t nofit;           /* muestras sin sitio */
    uint32_t us;              /* tiempo de SH4 en hwMixerUpdate */
} DcSndStats;
extern DcSndStats dc_snd_stats;
#endif
