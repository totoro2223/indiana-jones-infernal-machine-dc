/* Sustituye al pc_guestmem.h del pc_port: en Dreamcast no hay espejo de memoria.
 * Los datos del juego viven en bloques de gamedata.S con la misma disposicion
 * interna, y pc_guest_ptr traduce una direccion N64 literal a su sitio real. */
#pragma once
#ifndef __ASSEMBLER__
extern unsigned char dc_low[], dc_main[], dc_ovl[];
static __inline__ __attribute__((always_inline)) void *pc_guest_ptr(unsigned long va)
{
    if (va >= 0x410b49a0ul) return dc_ovl + (va - 0x410b49a0ul);
    if (va >= 0x40044c00ul) return dc_main + (va - 0x40044c00ul);
    return dc_low + (va - 0x40000440ul);
}
#define pc_guest_cptr(va) ((const void *)pc_guest_ptr(va))
#endif
