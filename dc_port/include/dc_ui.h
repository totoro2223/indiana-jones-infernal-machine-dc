#pragma once
/* Texto propio del port encima del juego, con la letra de la BIOS. */
void dc_ui_init(void);
void dc_ui_notice(const char *text);            /* cartel de unos segundos */
int dc_ui_cells(void *cells32, int max);        /* anade a la lista translucida; devuelve cuantas de 32 bytes */
