/* Renderizador y sonido vacios, hasta integrar dc_naboo/dc_tex y dc_snd. */
#include <kos.h>
#include <stdio.h>
#include <string.h>

#include "dc_data.h"
#include "dc_gfx.h"
#include "dc_os.h"

static uint8_t have[2][8192];
static void begin(int k, const uint16_t *ids, int n)
{
    static uint8_t old[8192];
    memcpy(old, have[k], sizeof old);
    memset(have[k], 0, sizeof old);
    while (n--)
        have[k][ids[n]] = old[ids[n]];
}
void dc_tex_level_begin(const uint16_t *ids, int n) { begin(0, ids, n); }
int dc_tex_need(int id) { return !have[0][id]; }
void dc_tex_put(int id, const void *d, uint32_t n) { (void)d; (void)n; have[0][id] = 1; }
void dc_snd_level_begin(const uint16_t *ids, int n) { begin(1, ids, n); }
int dc_snd_need(int id) { return !have[1][id]; }
void dc_snd_put(int id, const void *d, uint32_t n) { (void)d; (void)n; have[1][id] = 1; }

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
