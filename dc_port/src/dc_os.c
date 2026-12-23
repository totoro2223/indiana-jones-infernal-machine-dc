/* Base de sistema para el planificador original (libultra en C).
 *
 * Los hilos del juego son corrutinas dentro de un solo hilo de KOS: solo se cambia de
 * hilo donde libultra lo pide (dc_switch.S). Las interrupciones de la N64 se entregan al
 * rehabilitarlas (dc_os_poll), que es donde la N64 atenderia las pendientes. */
#include <arch/timer.h>
#include <dc/vblank.h>
#include <kos/sem.h>
#include <kos/thread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dc_os.h"
#include "dc_save.h"

extern void arch_panic(const char *msg) __attribute__((noreturn));

typedef struct GuestThread { /* OSThread, createthread.c */
    struct GuestThread *next;
    int32_t priority;
    struct GuestThread *queue, *tlnext;
    uint16_t state, flags;
    uint8_t pad14[56 - 20];
    uint32_t a0; /* 56 */
    uint8_t pad60[240 - 60];
    uint32_t sp;     /* 240 */
    uint8_t pad244[280 - 244];
    uint32_t sr, pc; /* 280 */
    uint8_t pad288[300 - 288];
    uint32_t fpcsr;  /* 300 */
} GuestThread;
_Static_assert(__builtin_offsetof(GuestThread, sp) == 240, "OSThread.sp");
_Static_assert(__builtin_offsetof(GuestThread, sr) == 0x118, "OSThread.sr");
_Static_assert(__builtin_offsetof(GuestThread, fpcsr) == 300, "OSThread.fpcsr");

#define FPCSR_NEW 0x01000800u /* lo escribe osCreateThread: el hilo aun no corrio */
#define FPCSR_RUN 0xdcu
#define FPSCR_GAME 0x00040000u /* precision simple, redondeo al mas cercano (como la N64) */

extern GuestThread *os_run_queue, *os_running_thread;
extern uint32_t msgq_ptr_slot[2]; /* __osThreadTail {next, priority} */
extern void osDestroyThread(void *t);
extern void dc_switch(uint32_t *save_sp, uint32_t new_sp);

GuestThread *os_created_thread_list;

static uint32_t g_sr = 1, g_compare, g_dead_sp;
static int g_compare_on;
static volatile uint32_t g_vblanks;
static uint32_t g_vblanks_seen;
static kthread_t *g_kos_thread;
static semaphore_t g_vblank_sem = SEM_INITIALIZER(0);

static void on_vblank(uint32_t code, void *data)
{
    (void)code;
    (void)data;
    g_vblanks++;
    sem_signal(&g_vblank_sem);
}

void dc_os_init(void)
{
    msgq_ptr_slot[0] = 0;
    msgq_ptr_slot[1] = 0xffffffffu;
    os_run_queue = os_created_thread_list = (GuestThread *)msgq_ptr_slot;
    os_running_thread = 0;
    /* las corrutinas usan sus propias pilas: sin esto KOS cree que esta se desbordo */
    g_kos_thread = thd_get_current();
    g_kos_thread->stack = NULL;
    vblank_handler_add(on_vblank, 0);
}

uint32_t dc_vblank_count(void) { return g_vblanks; }

/* 46,875 MHz: el contador Count de la N64. */
int os_get_count(void) { return (int)(uint32_t)((timer_ns_gettime64() * 3) >> 6); }
int osGetCount(void) __attribute__((alias("os_get_count")));

void __osSetCompare(uint32_t v)
{
    g_compare = v;
    g_compare_on = v != 0;
}

void dc_os_poll(void)
{
    if (g_compare_on && (int32_t)((uint32_t)os_get_count() - g_compare) >= 0) {
        g_compare_on = 0;
        dc_event(3); /* OS_EVENT_COUNTER */
    }
    if (g_vblanks_seen != g_vblanks) { /* de a uno, sin acumular mas de 4 */
        if (g_vblanks - g_vblanks_seen > 4)
            g_vblanks_seen = g_vblanks - 4;
        g_vblanks_seen++;
        dc_save_poll();
        dc_event(7); /* OS_EVENT_VI */
        dc_hw_vblank();
    }
    dc_hw_poll();
}

uint32_t os_disable_interrupts(void)
{
    uint32_t old = g_sr;
    g_sr = 0;
    return old;
}

/* Sin hilos del juego listos: ceder la CPU (disco, VMU) hasta el proximo evento. */
static void wait_event(void)
{
    int32_t ms = 20;
    dc_os_poll();
    if (g_compare_on)
        ms = (int32_t)(g_compare - (uint32_t)os_get_count()) / 46875;
    if (dc_hw_waiting() && ms > 1) ms = 1;
    if (ms > 0 && os_run_queue->priority < 0)
        sem_wait_timed(&g_vblank_sem, ms < 20 ? ms : 20);
}

/* Bucles del original que esperan a una interrupcion. */
void dc_spin(void)
{
    dc_os_poll();
    thd_pass();
}

void os_enable_interrupts(uint32_t mask)
{
    g_sr |= mask & 1;
    if (g_sr)
        dc_os_poll();
}

uint32_t __osGetSR(void) { return g_sr; }
void __osSetSR(uint32_t v) { g_sr = v & 1; }

void os_thread_enqueue(GuestThread *list, GuestThread *t)
{
    GuestThread *pred = list; /* la cabeza de la lista es su campo next */
    while (pred->next->priority >= t->priority)
        pred = pred->next;
    t->next = pred->next;
    pred->next = t;
    t->queue = list;
}

GuestThread *os_thread_pop(GuestThread *list)
{
    GuestThread *t = list->next;
    list->next = t->next;
    return t;
}

uint32_t os_thread_cleanup(void)
{
    osDestroyThread(0);
    return 0;
}

static void thread_start(void)
{
    GuestThread *t = os_running_thread;
    ((void (*)(uint32_t))t->pc)(t->a0);
    os_thread_cleanup();
}

/* Las pilas del juego (desde 512 bytes) estan medidas para la N64; sobre ellas corren tambien
 * dc_os_poll y KOS. Cada hilo recibe una de estas. */
#define STACKS 16
#define STACK_WORDS 2048
#define STACK_MARK 0x50494c41u
static uint32_t g_stacks[STACKS][STACK_WORDS] __attribute__((aligned(32)));
static GuestThread *g_stack_of[STACKS];

static int thread_alive(const GuestThread *t)
{
    const GuestThread *p;
    for (p = os_created_thread_list; p && p->priority >= 0; p = p->tlnext)
        if (p == t)
            return 1;
    return 0;
}

static uint32_t *stack_top(GuestThread *t)
{
    int i, k = -1;
    for (i = 0; i < STACKS && g_stack_of[i] != t; i++)
        if (k < 0 && !thread_alive(g_stack_of[i]))
            k = i;
    if (i < STACKS)
        k = i;
    if (k < 0)
        arch_panic("faltan pilas para los hilos del juego");
    g_stack_of[k] = t;
    g_stacks[k][0] = STACK_MARK;
    return g_stacks[k] + STACK_WORDS;
}

static void stack_check(void)
{
    int i;
    for (i = 0; i < STACKS; i++)
        if (g_stack_of[i] && g_stacks[i][0] != STACK_MARK)
            arch_panic("un hilo del juego desbordo su pila");
}

static void dispatch(uint32_t *save_sp)
{
    static GuestThread waiting = { .priority = 0x7fffffff };
    GuestThread *t;
    while (os_run_queue->priority < 0) { /* nadie listo: esperar un evento */
        os_running_thread = &waiting; /* asi osStartThread solo encola */
        wait_event();
    }
    t = os_thread_pop((GuestThread *)&os_run_queue);
    t->state = 4; /* OS_STATE_RUNNING */
    os_running_thread = t;
    if (t->fpcsr == FPCSR_NEW) {
        uint32_t *f = stack_top(t) - 15; /* marco de dc_switch.S; la pila queda alineada a 8 */
        memset(f, 0, 15 * 4);
        f[4] = FPSCR_GAME;
        f[7] = (uint32_t)thread_start;
        t->sp = (uint32_t)f;
        t->sr = 1;
        t->fpcsr = FPCSR_RUN;
    }
    stack_check();
    g_sr = t->sr & 1;
    if (save_sp != &t->sp) /* si despierta el mismo que espera, su sp aun no se guardo */
        dc_switch(save_sp, t->sp);
}

/* __osEnqueueAndYield */
void os_thread_suspend_park(GuestThread *queue)
{
    GuestThread *cur = os_running_thread;
    if (cur->priority == 0 && queue == (GuestThread *)&os_run_queue && os_run_queue->priority < 0) {
        cur->state = 4; /* el hilo de reposo del juego gira cediendo: dormir hasta el proximo evento */
        wait_event();
        return;
    }
    cur->sr = g_sr;
    if (queue)
        os_thread_enqueue(queue, cur);
    dispatch(&cur->sp);
}

/* __osDispatchThread: el que llama no vuelve (hilo destruido o arranque). */
void os_dispatch_next_thread(void) { dispatch(&g_dead_sp); }

/* Bucle vacio en la N64; en corrutinas no soltaria nunca la CPU. */
extern void osStopThread(void *t);
void pc_hle_idle_forever(void) { for (;;) osStopThread(0); }

uint32_t pc_hle_running_thread(void) { return (uint32_t)os_running_thread; }

/* Cuelgues: donde esta parado cada hilo. Direcciones de codigo de su pila, de dentro a fuera
 * (tools/hilos.py las pasa a nombres). */
static void dump(const char *name, int pri, int state, const uint32_t *sp)
{
    extern uint8_t _executable_start, _etext;
    int n = 0, i;
    printf("[hilo] %s pri %d estado %d:", name, pri, state);
    for (i = 0; i < 400 && n < 12; i++)
        if (sp[i] > (uint32_t)&_executable_start && sp[i] < (uint32_t)&_etext && !(sp[i] & 1)) {
            printf(" %08lx", (unsigned long)sp[i]);
            n++;
        }
    printf("\n");
}

void dc_os_dump(void)
{
    GuestThread *t;
    for (t = os_created_thread_list; t && t->priority >= 0; t = t->tlnext)
        if (t != os_running_thread)
            dump("-", t->priority, t->state, (uint32_t *)t->sp);
    if (g_kos_thread->context.pc) { /* el que corre: lo guardo KOS al pasar a este hilo */
        printf("[pila] pc %08lx pr %08lx\n", (unsigned long)g_kos_thread->context.pc, (unsigned long)g_kos_thread->context.pr);
        dump("en marcha", os_running_thread->priority, 4, (uint32_t *)g_kos_thread->context.r[15]);
    }
}

/* --- Cache, TLB y FPU: el SH4 no necesita equivalente ----------------------------- */
void os_inval_dcache(void *a, int32_t n) { (void)a; (void)n; }
void os_writeback_dcache(void *a, int32_t n) { (void)a; (void)n; }
void osInvalDCache(void *a, int32_t n) { (void)a; (void)n; }
void osInvalICache(void *a, int32_t n) { (void)a; (void)n; }
void osMapTLB(int32_t i, int32_t m, void *va, uint32_t e, uint32_t o, int32_t asid)
{
    (void)i; (void)m; (void)va; (void)e; (void)o; (void)asid;
}
void osMapTLBRdb(void) {}
int32_t __osProbeTLB(void *va) { return (int32_t)(uintptr_t)va; }
int32_t exception_vector_install_entry(void) { return 0; }
uint32_t __osSetFpcCsr(uint32_t v) { (void)v; return 0; }

/* --- libc del juego sobre newlib --------------------------------------------------- */
void boot_bss_clear(void *dst, int32_t n) { if (n > 0) memset(dst, 0, n); }
void mem_fill_byte_fast(void *dst, int32_t byte, int32_t n) { if (n > 0) memset(dst, byte, n); }
char *str_char_search(const char *s, int c) { return strchr(s, c); }
uint32_t get_string_length(const char *s) { return strlen(s); }
int32_t fmt_snprintf(char *s, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = vsprintf(s, fmt, ap);
    va_end(ap);
    return r;
}
