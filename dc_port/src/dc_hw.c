/* El hardware de la N64 que usa el juego (cartucho, video, RSP, audio y mandos), en vez de
 * libultra/io. Todo termina "por interrupcion": un mensaje a la cola que el juego registro. */
#include <kos.h>
#include <string.h>

#include "dc_data.h"
#include "dc_gfx.h"
#include "dc_os.h"
#include "dc_shadow.h"
#include "dc_ui.h"
#include "pc_worldsnap.h"

enum { EV_SP = 4, EV_SI = 5, EV_AI = 6, EV_DP = 9 };

/* Matriz a punto fijo 16.16 en el formato del RSP. El redondeo al par sale de sumar 1,5 * 2^23. */
static inline uint32_t fix(float f)
{
    union { float f; uint32_t u; } m;
    if (__builtin_fabsf(f) >= 4194304.0f) return (uint32_t)(int32_t)f; /* de ahi en adelante casi siempre es entero */
    m.f = f + 12582912.0f;
    return m.u - 0x4B400000u;
}

void rsp_matrix_pack(uint32_t *w, const float *s)
{
    float k = 65536.0f;
    for (int j = 0; j < 4; j++, s++, w += 2) {
        uint32_t a, b, c, d;
        if (j == 3) k = 16777216.0f;
        a = fix(s[0] * k); b = fix(s[4] * k); c = fix(s[8] * k); d = fix(s[12] * k);
        w[0] = (a & 0xFFFF0000u) | b >> 16; w[1] = (c & 0xFFFF0000u) | d >> 16;
        w[8] = a << 16 | (b & 0xFFFF); w[9] = c << 16 | (d & 0xFFFF);
    }
}

/* El juego lo compara con 4 MB para saber si hay Expansion Pak. */
uint32_t get_dslot_dev_base_offset(void) { return 0x400000; }

void assert_fail_format_copy_and_halt(const char *file, const char *expr, int32_t line)
{
    printf("[ijim] ASSERT %s:%ld %s\n", file, (long)line, expr);
    dc_os_dump();
    arch_panic("assert del juego");
}

extern int32_t osSendMesg(void *mq, uint32_t msg, int32_t flags);
extern struct { uint32_t mq, msg; } __osEventStateTab[15];

void dc_event(int ev)
{
    if (__osEventStateTab[ev].mq)
        osSendMesg((void *)__osEventStateTab[ev].mq, __osEventStateTab[ev].msg, 0);
}

/* --- Tiempo: 46,875 MHz ------------------------------------------------------------------ */
static uint64_t g_time_base;
static uint64_t ticks(void) { return timer_ns_gettime64() * 3 >> 6; }
uint64_t osGetTime(void) { return ticks() - g_time_base; }
void osSetTime(uint64_t t) { g_time_base = ticks() - t; }

/* --- Cartucho ---------------------------------------------------------------------------- */
#define BLOB_ADDR 0xb010c290u /* g_drive_blob_data_rom_addr = principio de CART.BIN */
#define DIR_ADDR 0xb010c250u  /* la tabla raiz va en CART.BIN + 0x20 */

typedef struct { uint32_t off, size; void *dst, *mq, *mb; } PiRead;
static PiRead g_pi[16]; /* lecturas que esperan al disco */
static int g_pi_n;

static int pi_try(const PiRead *p)
{
    const uint8_t *src = dc_cart(p->off, p->size);
    if (src) {
        memcpy(p->dst, src, p->size);
        return 1;
    }
    if (dc_data_want(p->off))
        return 0;
    /* Texeles, muestras y voces de la ROM: en el disco van convertidos y no pasan por aqui. */
    memset(p->dst, 0, p->size);
    return 1;
}

int32_t osPiStartDma(void *mb, int32_t pri, int32_t dir, uint32_t dev, void *dst, uint32_t size, void *mq)
{
    PiRead p = { dev - BLOB_ADDR, size, dst, mq, mb };
    (void)pri;
    (void)dir;
    if (dev - DIR_ADDR < 0x40)
        p.off = dev - DIR_ADDR + 0x20;
    if (!g_pi_n && pi_try(&p))
        return osSendMesg(mq, (uint32_t)mb, 0);
    if (g_pi_n == 16)
        arch_panic("demasiadas lecturas pendientes");
    g_pi[g_pi_n++] = p;
    return 0;
}

void osCreatePiManager(int32_t pri, void *mq, void *buf, int32_t n) { (void)pri; (void)mq; (void)buf; (void)n; }

/* --- Video ------------------------------------------------------------------------------- */
static void *g_vi_mq;
static uint32_t g_vi_msg, g_vi_every = 1, g_vi_count;
void osCreateViManager(int32_t pri) { (void)pri; }
void osViSetEvent(void *mq, uint32_t msg, uint32_t every) { g_vi_mq = mq; g_vi_msg = msg; g_vi_every = every; }
void osViSetMode(void *m) { (void)m; }
void osViSetSpecialFeatures(uint32_t f) { (void)f; }
void osViBlack(uint8_t on) { (void)on; }
void osViSwapBuffer(void *fb) { (void)fb; } /* el PVR cambia solo al terminar la escena */
uint32_t osViGetCurrentField(void) { return 0; }

/* --- RSP --------------------------------------------------------------------------------- */
typedef struct {
    uint32_t type, flags, ucode_boot, ucode_boot_size, ucode, ucode_size, ucode_data, ucode_data_size;
    uint32_t dram_stack, dram_stack_size, output_buff, output_buff_size, data_ptr, data_size;
} Task;
/* El juego espera aqui dentro: se vuelve a dibujar su ultimo cuadro con el menu encima. */
static void menu(uint32_t dl)
{
    volatile uint32_t *vol = (volatile uint32_t *)(MEM_AREA_P2_BASE | 0x00702800);
    uint64_t from = ticks();
    uint32_t was = *vol;
    *vol = was & ~15u; /* sin nadie que atienda la musica, mejor callada */
    while (dc_ui_menu_step()) dc_gfx_submit(dl);
    *vol = was;
    g_time_base += ticks() - from; /* para el juego no paso el tiempo */
}
void osSpTaskLoad(void *t) { (void)t; }
void osSpTaskStartGo(Task *t)
{
    if (t->type == 1) {
        dc_gfx_submit(t->data_ptr | 0x80000000u);
        if (dc_ui_menu_open) menu(t->data_ptr | 0x80000000u);
        dc_shadow_next();
        dc_event(EV_DP);
    } /* el audio (tipo 2) lo mezcla el AICA */
    dc_event(EV_SP);
}
void osSpTaskYield(void) {}

/* Antes de entregar un cuadro: si el PVR sigue con el anterior, se duerme solo el hilo principal. Esperar en
 * dc_gfx_submit pararia a todos, y los de fondo (los fondos del titulo) no correrian nunca. */
extern void osCreateMesgQueue(void *mq, void *buf, int32_t n);
extern int32_t osRecvMesg(void *mq, void *msg, int32_t flags);
static uint32_t g_pvr_mq[8], g_pvr_buf[1]; /* OSMesgQueue: 24 bytes */
static uint64_t g_pvr_limit; /* 0: nadie espera */
int dc_hw_waiting(void) { return g_pvr_limit != 0; }
void dc_frame_wait(void)
{
    if (!pvr_check_ready() || g_pvr_limit) return;
    osCreateMesgQueue(g_pvr_mq, g_pvr_buf, 1);
    g_pvr_limit = ticks() + 4687500; /* 100 ms, como pvr_wait_ready */
    osRecvMesg(g_pvr_mq, 0, 1);
}
int32_t osSpTaskYielded(void *t) { (void)t; return 0; }
int32_t __osSpDeviceBusy(void) { return 0; }
int32_t __osSpRawStartDma(int32_t dir, uint32_t dev, uint32_t addr, uint32_t size)
{
    (void)dir; (void)dev; (void)addr; (void)size;
    return 0;
}

/* --- Audio: el demonio de MusyX vive del aviso de fin de bufer ---------------------------- */
static uint32_t g_ai_rate = 32000;
static uint64_t g_ai_end[2]; /* como el AI: el que suena y uno en espera */
int32_t osAiSetFrequency(uint32_t hz) { g_ai_rate = hz; return hz; }
int32_t osAiSetNextBuffer(void *buf, uint32_t len)
{
    uint64_t now = ticks(), from = g_ai_end[0] > now ? g_ai_end[0] : now;
    (void)buf;
    if (g_ai_end[1])
        return -1;
    from += (uint64_t)(len / 4) * 46875000u / g_ai_rate;
    g_ai_end[g_ai_end[0] ? 1 : 0] = from;
    return 0;
}

extern int32_t scene_mode_progress_latch; /* 0 jugando, 1 y 2 menu de pausa */

/* --- Mandos ------------------------------------------------------------------------------ */
typedef struct { uint16_t type; uint8_t status, err; } PadStatus;
typedef struct { uint16_t button; int8_t x, y; uint8_t err, pad; } PadData;

static cont_state_t *pad_state(int port)
{
    maple_device_t *d = maple_enum_type(port, MAPLE_FUNC_CONTROLLER);
    return d ? maple_dev_status(d) : NULL;
}

static uint16_t pad_buttons(const cont_state_t *s)
{
    static const struct { uint32_t dc; uint16_t n64; } map[] = {
        { CONT_A, 0x8000 }, { CONT_B, 0x4000 }, { CONT_START, 0x1000 },
        { CONT_X, 0x0002 }, { CONT_Y, 0x0008 },               /* C izquierda y C arriba */
        { CONT_DPAD_RIGHT, 0x0001 }, { CONT_DPAD_DOWN, 0x0004 }, /* C derecha y C abajo */
        { CONT_DPAD_LEFT, 0x0020 }, { CONT_DPAD_UP, 0x0800 },
    };
    uint16_t b = 0;
    unsigned i;
    for (i = 0; i < sizeof map / sizeof *map; i++)
        if (s->buttons & map[i].dc)
            b |= map[i].n64;
    if (s->ltrig > 64)
        b |= 0x2000; /* Z */
    if (s->rtrig > 64)
        b |= 0x0010;
    /* L+R+Start, Abajo y Arriba: guardado rapido y menu de imagen (dc_save.c) */
    if (s->ltrig > 128 && s->rtrig > 128)
        b &= ~(0x1000 | 0x0004 | 0x0800);
    return b;
}

void osContGetQuery(PadStatus *st)
{
    int i;
    for (i = 0; i < 4; i++) {
        int on = pad_state(i) != NULL;
        st[i] = (PadStatus){ on ? 5 : 0, 0, on ? 0 : 8 };
    }
}
int32_t osContInit(void *mq, uint8_t *bits, PadStatus *st)
{
    int i;
    (void)mq;
    osContGetQuery(st);
    for (*bits = i = 0; i < 4; i++)
        *bits |= !st[i].err << i;
    return 0;
}
int32_t osContStartQuery(void *mq) { (void)mq; dc_event(EV_SI); return 0; }
int32_t osContStartReadData(void *mq) { (void)mq; dc_event(EV_SI); return 0; }
void osContGetReadData(PadData *d)
{
    int i;
    for (i = 0; i < 4; i++) {
        cont_state_t *s = pad_state(i);
        d[i].err = s ? 0 : 8;
        if (!s)
            continue;
        d[i].button = pad_buttons(s);
        d[i].x = s->joyx * 80 / 128; /* el palo de la N64 llega a unos 80 */
        d[i].y = -s->joyy * 80 / 128;
        if (!pc_worldsnap_in_gameplay() || scene_mode_progress_latch) { /* en los menus la cruceta tambien es el palo */
            if (s->buttons & CONT_DPAD_LEFT) d[i].x = -80;
            if (s->buttons & CONT_DPAD_RIGHT) d[i].x = 80;
            if (s->buttons & CONT_DPAD_DOWN) d[i].y = -80;
            if (s->buttons & CONT_DPAD_UP) d[i].y = 80;
        }
    }
}

/* Vibracion: el juego enciende y apaga el motor por tramos, como con el Rumble Pak. */
static void *g_motor_pfs[4];
static int motor(void *pfs, int on)
{
    static const purupuru_effect_t kOn = { .cont = true, .motor = 1, .fpow = 6, .freq = 26, .inc = 0 },
                                   kOff = { .motor = 1 };
    int i;
    for (i = 0; i < 4 && g_motor_pfs[i] != pfs; i++) ;
    maple_device_t *d = i < 4 ? maple_enum_type(i, MAPLE_FUNC_PURUPURU) : NULL;
    return d && purupuru_rumble(d, on ? &kOn : &kOff) == MAPLE_EOK ? 0 : -1;
}
int32_t osMotorInit(void *mq, void *pfs, int32_t ch)
{
    (void)mq;
    if (ch < 0 || ch > 3 || !maple_enum_type(ch, MAPLE_FUNC_PURUPURU)) return -1;
    g_motor_pfs[ch] = pfs;
    return 0;
}
int32_t osMotorStart(void *pfs) { return motor(pfs, 1); }
int32_t osMotorStop(void *pfs) { return motor(pfs, 0); }

/* --- Lo que en la N64 llegaria por interrupcion --------------------------------------------- */
void dc_hw_vblank(void)
{
    if (g_vi_mq && ++g_vi_count >= g_vi_every) {
        g_vi_count = 0;
        osSendMesg(g_vi_mq, g_vi_msg, 0);
    }
}

void dc_hw_poll(void)
{
    dc_data_poll();
    if (g_pvr_limit && (!pvr_check_ready() || ticks() > g_pvr_limit)) {
        g_pvr_limit = 0;
        osSendMesg(g_pvr_mq, 0, 0);
    }
    while (g_pi_n && pi_try(&g_pi[0])) {
        PiRead p = g_pi[0];
        memmove(g_pi, g_pi + 1, --g_pi_n * sizeof *g_pi);
        osSendMesg(p.mq, (uint32_t)p.mb, 0);
    }
    if (g_ai_end[0] && ticks() >= g_ai_end[0]) {
        g_ai_end[0] = g_ai_end[1];
        g_ai_end[1] = 0;
        dc_event(EV_AI);
    }
}
