/* Renderizador vacio, hasta integrar dc_naboo/dc_tex. */
#include <kos.h>
#include <stdio.h>
#include <string.h>

#include "dc_data.h"
#include "dc_gfx.h"
#include "dc_os.h"

static uint8_t have[8192];
void dc_tex_level_begin(const uint16_t *ids, int n)
{
    static uint8_t old[8192];
    memcpy(old, have, sizeof old);
    memset(have, 0, sizeof old);
    while (n--)
        have[ids[n]] = old[ids[n]];
}
int dc_tex_need(int id) { return !have[id]; }
void dc_tex_put(int id, const void *d, uint32_t n) { (void)d; (void)n; have[id] = 1; }

static volatile uint32_t g_frames;
void dc_gfx_submit(uint32_t dl)
{
    if (++g_frames % 600 == 1)
        printf("[gfx] cuadro %lu, lista %08lx\n", (unsigned long)g_frames, (unsigned long)dl);
}

void *dc_watch(void *arg)
{
    uint32_t last = 0;
    (void)arg;
    for (;;) {
        thd_sleep(6000);
        if (g_frames == last)
            dc_os_dump();
        last = g_frames;
    }
}
