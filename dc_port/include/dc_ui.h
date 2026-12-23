#pragma once
#include <stdint.h>
/* Texto propio del port encima del juego, con la letra de la BIOS. */
void dc_ui_vram(void); /* tras pvr_init */
void dc_ui_init(void);
void dc_ui_notice(const char *text);            /* cartel de unos segundos */
extern volatile int dc_ui_menu_open;            /* L+R+Arriba: menu de imagen, con el juego detenido */
int dc_ui_menu_step(void);                      /* un cuadro del menu; 0 = se cerro */
void dc_opt_load(uint32_t v);                   /* opciones guardadas en la VMU (0 = no hay) */
uint32_t dc_opt_value(void);
int dc_ui_cells(void *cells32, int max);        /* anade a la lista translucida; devuelve cuantas de 32 bytes */
