#pragma once
#include <stdint.h>
#include <stdio.h>

/* Guardado normal: la EEPROM de 512 bytes del cartucho es un archivo de la VMU.
 * Guardado rapido: la instantanea de pc_worldsnap.c, comprimida, en RAM y en la VMU.
 * Un hilo de KOS escribe en la tarjeta para que el juego no se detenga. */
void dc_save_init(void);
void dc_save_poll(void);  /* un vez por vblank: L+R+Start guarda, L+R+Abajo carga */
int dc_save_busy(void);   /* 1 mientras quede algo por escribir en la tarjeta */
void dc_save_options(void); /* las del menu de imagen, detras de la EEPROM */
void dc_save_forget(void); /* suelta las copias en RAM: lo proximo se lee de la VMU */
int dc_save_selftest(void);

int dc_quicksave_store(const uint8_t *data, uint32_t len); /* se queda con data (malloc) y la libera */
FILE *dc_quicksave_open(void);
