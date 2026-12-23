#pragma once
#include <stdint.h>

void dc_os_init(void);
void dc_os_poll(void);
void dc_os_dump(void); /* por serie, donde esta parado cada hilo */
uint32_t dc_vblank_count(void);
void dc_event(int ev);    /* avisa a la cola registrada con osSetEventMesg */
void dc_hw_vblank(void);
void dc_hw_poll(void);
int dc_hw_waiting(void); /* el juego espera al PVR */
void dc_os_selftest(void); /* no vuelve */
