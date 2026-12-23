#include <kos.h>

#include "dc_os.h"
#include "dc_save.h"

KOS_INIT_FLAGS(INIT_DEFAULT & ~INIT_FS_ROMDISK);
const void *__kos_romdisk; /* sin --gc-sections, libkallisti lo pide igual */

extern int dc_asm_selftest(void);

int main(void)
{
    extern uint8_t end[];
    dbgio_dev_select("scif");
    printf("[ijim] fase 0: enlazado hasta %p, %lu KB libres\n", end,
           (unsigned long)(0x8d000000u - (uint32_t)end) / 1024);
    dc_os_init();
#ifdef DC_SND_TEST
    extern void dc_sndtest(void);
    dc_sndtest(); /* no vuelve */
#endif
    dc_save_init();
    if (!dc_save_selftest())
        return 1;
    printf("[selftest] VMU OK\n");
    if (!dc_asm_selftest())
        return 1;
    printf("[selftest] ASM OK\n");
    dc_os_selftest(); /* el arranque del juego es la fase 2 */
    return 0;
}
