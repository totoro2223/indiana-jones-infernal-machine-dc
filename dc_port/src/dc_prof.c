/* Opcion IJIM_PROF: perfil por muestreo. TMU1 interrumpe 2000 veces por segundo y cuenta el PC;
 * cada 10 s vuelca los contadores por serie y tools/perfil.py les pone nombre. */
#include <kos.h>
#include <malloc.h>

#define SHIFT 4 /* casillas de 16 bytes */
extern uint8_t etext[];
#define BASE 0x8c010000u
static uint16_t *g_n;
static uint32_t g_top, g_total;

static void tick(irq_t src, irq_context_t *c, void *arg)
{
    uint32_t i = (c->pc - BASE) >> SHIFT;
    (void)src; (void)arg;
    timer_clear(TMU1);
    if (i < g_top && g_n[i] != 0xffff) g_n[i]++;
    g_total++;
}

static void *report(void *arg)
{
    (void)arg;
    for (;;) {
        extern uint32_t dc_gfx_frames;
        static uint32_t f0;
        uint32_t i, k = 0;
        thd_sleep(10000);
        timer_stop(TMU1);
        printf("\n[perfil] %lu muestras, %lu cuadros", (unsigned long)g_total, (unsigned long)(dc_gfx_frames - f0));
        for (i = 0; i < g_top; i++)
            if (g_n[i] > 1) {
                if (k++ % 24 == 0) printf("\n[p]");
                printf(" %lx:%u", (unsigned long)i, g_n[i]);
            }
        printf("\n[perfil] fin\n");
        memset(g_n, 0, g_top * 2);
        g_total = 0;
        f0 = dc_gfx_frames;
        timer_enable_ints(TMU1); /* timer_stop las quita */
        timer_start(TMU1);
    }
}

void dc_prof_start(void)
{
    g_top = ((uint32_t)etext - BASE) >> SHIFT;
    if (!(g_n = calloc(g_top, 2))) return;
    irq_set_handler(EXC_TMU1_TUNI1, tick, NULL);
    timer_prime(TMU1, 2000, 1);
    timer_start(TMU1);
    thd_create(1, report, NULL);
}
