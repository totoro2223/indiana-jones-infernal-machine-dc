#include <kos.h>
#ifdef IJIM_STRICT
#include <arch/mmu.h>
#endif

#include "dc_data.h"
#include "dc_gfx.h"
#include "dc_os.h"
#include "dc_save.h"
#include "dc_ui.h"
#include "dc_snd.h"

KOS_INIT_FLAGS(INIT_DEFAULT & ~INIT_FS_ROMDISK);
const void *__kos_romdisk; /* sin --gc-sections, libkallisti lo pide igual */

extern int dc_asm_selftest(void);
extern void boot_config_zero_and_aux_pump_spawn(void);
extern uint32_t boot_type_flag_w, osTvType; /* osMemSize y region que deja el cargador de la N64 */
extern uint8_t dc_arena[]; /* 0x80081d50 .. 4 MB en la N64 */

#ifndef IJIM_LEVEL
#define IJIM_LEVEL -1
#endif
int dc_start_level = IJIM_LEVEL; /* -1: juego normal; si no, entra directo a ese nivel (30_nivel.patch) */

/* Avisa si el juego deja de presentar cuadros. */
static void *dc_watch(void *arg)
{
    uint32_t last = 0;
    (void)arg;
    for (;;) {
        thd_sleep(6000);
        if (dc_gfx_frames == last)
            dc_os_dump();
        last = dc_gfx_frames;
    }
}

int main(void)
{
    extern uint8_t end[];
    dbgio_dev_select("scif");
    printf("[ijim] enlazado hasta %p, %lu KB libres\n", end,
           (unsigned long)(0x8d000000u - (uint32_t)end) / 1024);
#ifdef DC_GFX_TEST
    extern void dc_gfx_test(void);
    dc_gfx_test();
    return 0;
#endif
    dc_ui_init();
    dc_os_init();
#ifdef DC_SND_TEST
    extern void dc_sndtest(void);
    dc_sndtest(); /* no vuelve */
#endif
    dc_save_init();
#ifdef IJIM_SELFTEST
    if (!dc_save_selftest())
        return 1;
    printf("[selftest] VMU OK\n");
    if (!dc_asm_selftest())
        return 1;
    printf("[selftest] ASM OK\n");
    dc_os_selftest();
#endif
    if (!dc_data_init()) {
        printf("[ijim] FALLO: no se pudieron leer los datos del disco\n");
        return 1;
    }
    printf("[ijim] datos comunes listos a los %lu ms\n", (unsigned long)timer_ms_gettime64());
    dc_gfx_init(); /* sube la interfaz residente: antes de dc_data_start */
    if (!dc_snd_init())
        printf("[ijim] FALLO: sin sonido\n");
    dc_data_start();
    boot_type_flag_w = ((uint32_t)dc_arena + 0x400000 - 0x81d50) & 0x7fffffc0;
    osTvType = 1; /* NTSC */
    thd_create(1, dc_watch, NULL);
#ifdef IJIM_STRICT
    mmu_init_basic(); /* nada en P0: el juego vive en P1 */
    printf("[ijim] MMU encendida\n");
#endif
#ifdef IJIM_PROF
    extern void dc_prof_start(void);
    dc_prof_start();
#endif
    boot_config_zero_and_aux_pump_spawn(); /* no vuelve */
    return 0;
}
