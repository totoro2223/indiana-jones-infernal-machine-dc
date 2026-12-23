/* Sonido vacio, hasta integrar dc_snd, y el vigilante de cuadros. */
#include <kos.h>
#include <stdio.h>
#include <string.h>

#include "dc_data.h"
#include "dc_gfx.h"
#include "dc_os.h"

static uint8_t have[1][8192];
static void begin(int k, const uint16_t *ids, int n)
{
    static uint8_t old[8192];
    memcpy(old, have[k], sizeof old);
    memset(have[k], 0, sizeof old);
    while (n--)
        have[k][ids[n]] = old[ids[n]];
}
void dc_snd_level_begin(const uint16_t *ids, int n) { begin(0, ids, n); }
int dc_snd_need(int id) { return !have[0][id]; }
void dc_snd_put(int id, const void *d, uint32_t n) { (void)d; (void)n; have[0][id] = 1; }

void *dc_watch(void *arg)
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
