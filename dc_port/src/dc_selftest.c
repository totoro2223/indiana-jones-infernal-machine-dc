/* Prueba el planificador original sobre dc_switch: prioridades, colas, registros
 * conservados, vblank y contador. Escribe "[selftest] OK" o el fallo por serie. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "dc_os.h"

extern void osCreateThread(void *t, int32_t id, void (*fn)(void *), void *arg, void *sp, int32_t pri);
extern void osStartThread(void *t);
extern void osCreateMesgQueue(void *mq, void *buf, int32_t n);
extern int32_t osSendMesg(void *mq, uint32_t msg, int32_t flags);
extern int32_t osRecvMesg(void *mq, uint32_t *msg, int32_t flags);
extern void osSetEventMesg(int32_t ev, void *mq, uint32_t msg);
extern int osGetCount(void);
extern void __osSetCompare(uint32_t v);

typedef struct { uint32_t w[6]; } Queue;
#define STACK 0x2000
static uint8_t th[3][0x1b0] __attribute__((aligned(8)));
static uint8_t st[3][STACK] __attribute__((aligned(8)));
static Queue q, ack, ev;
static uint32_t qb[2], ackb[1], evb[4];
static char trace[32];
static int ntrace;
static volatile float vf = 1.5f;
static volatile double vd = 3.0;

#define CHECK(c) do { if (!(c)) { printf("[selftest] FALLO %s:%d %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

/* sin expandir: en el limite de una llamada la ABI exige precision simple */
static __attribute__((noinline)) uint32_t fpscr(void)
{
    uint32_t v;
    __asm__ volatile("sts fpscr,%0" : "=r"(v));
    return v;
}

static void high(void *arg)
{
    uint32_t m;
    CHECK(arg == (void *)0x1234);
    for (;;) {
        osRecvMesg(&q, &m, 1);
        trace[ntrace++] = 'h';
        if (m == 99)
            break;
    }
    osSendMesg(&ack, 7, 1);
    /* al volver, el hilo se destruye solo */
}

static void low(void *arg)
{
    uint32_t m, t0, v0, i;
    float a = vf * 2, b = vf * 3; /* vivos a traves de los cambios de hilo */
    (void)arg;
    osStartThread(th[1]); /* mas prioritario: corre hasta esperar en q */
    for (i = 0; i < 3; i++) {
        trace[ntrace++] = 'l';
        osSendMesg(&q, i == 2 ? 99 : i, 1); /* despierta a high, que se adelanta */
    }
    osRecvMesg(&ack, &m, 1);
    CHECK(m == 7);
    CHECK(a == 3.0f && b == 4.5f);
    trace[ntrace] = 0;
    CHECK(!__builtin_strcmp(trace, "lhlhlh"));

    CHECK((fpscr() & 0x80003) == 0);
    vd = vd / 7.0; /* pasa a doble precision y vuelve */
    CHECK((fpscr() & 0x80000) == 0);
    printf("[selftest] fpscr tras usar double: %08lx\n", (unsigned long)fpscr());

    osSetEventMesg(7, &ev, 70);
    v0 = dc_vblank_count();
    for (i = 0; i < 10; i++) {
        osRecvMesg(&ev, &m, 1); /* sin nadie listo: espera en dispatch */
        CHECK(m == 70);
    }
    CHECK(dc_vblank_count() - v0 >= 9);
    osSetEventMesg(7, 0, 0);
    while (osRecvMesg(&ev, &m, 0) == 0) {}

    osSetEventMesg(3, &ev, 30);
    t0 = osGetCount();
    __osSetCompare(t0 + 468750); /* 10 ms */
    osRecvMesg(&ev, &m, 1);
    t0 = osGetCount() - t0;
    CHECK(m == 30 && t0 >= 468750 && t0 < 468750 * 2);
    printf("[selftest] OK\n");
    for (;;) /* salir reiniciaria la consola en bucle */
        osRecvMesg(&ack, &m, 1);
}

void dc_os_selftest(void)
{
    osCreateMesgQueue(&q, qb, 2);
    osCreateMesgQueue(&ack, ackb, 1);
    osCreateMesgQueue(&ev, evb, 4);
    osCreateThread(th[0], 1, low, 0, st[0] + STACK, 5);
    osCreateThread(th[1], 2, high, (void *)0x1234, st[1] + STACK, 10);
    osStartThread(th[0]); /* sin hilo en marcha: salta a el y no vuelve */
}
