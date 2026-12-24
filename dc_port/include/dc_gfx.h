/* Render sobre el PVR: dc_naboo.c interpreta las listas del juego (microcodigo Naboo +
 * RDP) y dc_tex.c guarda las texturas en VRAM. Semantica: pc_port/patches/rt64_render.patch. */
#ifndef DC_GFX_H
#define DC_GFX_H
#include <stdint.h>

void dc_gfx_init(void); /* despues de dc_data_init */

/* Dibuja y presenta un fotograma. dl = OSTask.data_ptr de una tarea grafica (type 1): la
 * direccion de la cabecera del primer trozo. Llamar en osSpTaskStartGo, cuando el juego ya
 * ha puesto las direcciones de framebuffer; al volver, la tarea ha terminado (SP y DP). */
void dc_gfx_submit(uint32_t dl);

/* Copia la ultima imagen presentada a dst en RGBA5551 (little-endian). */
void dc_gfx_snapshot(uint16_t *dst, int w, int h);

typedef struct {
    uint32_t cmds, verts, tris, clipped, dropped; /* dropped: no caben en los buffers TR/PT */
    uint32_t tex_missing, tex_uploads, unhandled;
    uint32_t us_walk;                             /* CPU: recorrer la lista y emitir */
    uint32_t us_wait;                             /* espera al PVR */
} DcGfxStats;
extern DcGfxStats dc_gfx_stats;            /* del ultimo fotograma */
extern int dc_gfx_low;                     /* modo N64: 320x240 y texturas sin suavizar a lo lejos */
extern int dc_gfx_w, dc_gfx_h;             /* lo que mide la imagen */
extern uint32_t dc_gfx_us;                 /* CPU del dibujo del cuadro anterior */
extern volatile uint32_t dc_gfx_frames;    /* cuadros presentados */
extern uint32_t dc_gfx_unhandled[8]; /* primeros comandos sin tratar (w0) desde el arranque */

/* El juego (re)escribio la lista de un material: dl = primera orden escrita. */
void dc_mat_touch(uint32_t dl);

/* --- entre dc_naboo.c y dc_tex.c -------------------------------------------------- */
/* paged_tex_record_load (patches/10_dc_gfx.patch) escribe esto en vez de los texeles. */
#define DC_TEX_TAG 0x58544A49u
static inline int dc_tex_tag_id(const uint32_t *p)
{
    return p[0] == DC_TEX_TAG && (p[1] >> 16) == (~p[1] & 0xFFFF) ? (int)(p[1] & 0xFFFF) : -1;
}

typedef struct {
    uint32_t bump;     /* lo mismo para su relieve; 0 = no tiene */
    uint32_t mode3;    /* palabra de control del PVR con la direccion */
    uint8_t us, vs;    /* tamano para la cabecera (0 = 8 ... 7 = 1024) */
    uint8_t alpha;     /* 0 opaca, 1 recorte, 2 alfa de la textura */
    float su, sv;      /* texeles de N64 -> 0..1 */
    float u0, v0;      /* esquina del rectangulo, si comparte textura */
    uint32_t wrap;     /* bits de espejo y tope del azulejo (dc_naboo.c) */
    uint8_t seam;      /* 1 S, 2 T: los bordes opuestos no encajan (dc_st.h) */
} DcTex;

/* Un azulejo del RDP con sus texeles en RAM. */
typedef struct {
    const uint8_t *texels, *pal;
    uint16_t w, h, row; /* row: bytes por fila */
    uint8_t fmt, siz;
    uint8_t swap;       /* filas impares con las mitades cambiadas (LOADBLOCK con dxt 0) */
    uint8_t ia16;       /* paleta IA16 */
} DcTile;

extern uint32_t dc_tex_gen; /* cambia cuando se sueltan texturas de nivel */
int dc_tex_level(int id, DcTex *out); /* 0 = no esta en VRAM */
/* alpha: azulejo del que sale el alfa (T1), o NULL. */
int dc_tex_runtime(const DcTile *t, const DcTile *alpha, DcTex *out);
void dc_tex_frame(void);
/* Interfaz ya convertida (UI.DIR): f5jpeg.c deja etiquetas en lugar de texeles. */
uint32_t dc_ui_open(const char *name, int tw, int th, uint16_t *w, uint16_t *h); /* clave, o 0 */
void dc_ui_tile(uint32_t key, int n, int tw, int th, uint32_t *dst);
int dc_ui_is_tag(const uint32_t *p);
int dc_tex_ui(const uint32_t *p, const uint32_t *alpha, DcTex *out);
#endif
