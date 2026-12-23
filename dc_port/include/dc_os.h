#pragma once
#include <stdint.h>

void dc_os_init(void);
void dc_os_poll(void);
uint32_t dc_vblank_count(void);
void dc_os_selftest(void); /* no vuelve */
