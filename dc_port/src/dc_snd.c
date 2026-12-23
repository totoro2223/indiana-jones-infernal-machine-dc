/* Capa de hardware de MusyX para el AICA: sustituye a hardware_{cache,dsp,studio}.c, stream*.c y
 * stream_dma.c. Secuenciador y sintetizador son los originales; cada HW_VOICE suena en un canal del
 * AICA con la muestra en ADPCM en su RAM. No hay programa de ARM: se escriben los registros.
 *
 * Tiempo: como el mezclador de la N64, se avanza en tramos de 192 muestras (8,7 ms) y se va LEAD
 * tramos por delante. Los registros de cada tramo se guardan con su hora y un hilo de KOS los
 * escribe a su tiempo, asi que el ritmo no depende de cuando dibuje el juego.
 *
 * Dos bancos de canales (v y v + 32) que se turnan: el AICA no admite reiniciar un canal que suena.
 * Sin hacer: reverberacion (envio auxiliar). El panorama va en pasos de 3 dB. */
#include <kos.h>
#include <dc/g2bus.h>
#include <dc/spu.h>
#include <stdlib.h>
#include <string.h>

#include "dc_data.h"
#include "dc_snd.h"

typedef struct { /* HW_VOICE de musyx_types.h */
    double pos;
    uint8_t active, keyOn;
    uint16_t flags;
    uint32_t curOff, startOff;
    int16_t old[4];
    uint16_t atime, dtime;
    float slevel;
    uint16_t rtime, pitch;
    uint32_t addr, length, loopStart, loopLength, loopMode;
    int16_t vol[4]; /* izquierda, derecha, envolvente, auxiliar */
    float curLevel;
    uint8_t env[15], compType, channel, mask_studio, studio, next, prev, pad[3];
} HwVoice;
_Static_assert(sizeof(HwVoice) == 0x60 && __builtin_offsetof(HwVoice, addr) == 0x28 &&
               __builtin_offsetof(HwVoice, studio) == 0x5a, "HW_VOICE");
typedef struct { uint32_t info, addr, offset, length, loop, loopLength; uint8_t type, pad[0x27]; } SampleInfo;
typedef struct { uint16_t id, refs; uint32_t offset, addr, info, length, loop, loopLength; } SDir;
typedef struct { uint32_t id, off, size, count, hz, loop, end, start; } SampDir;

extern HwVoice *obj_rec_tbl_pp;
extern uint32_t msx_daem_frq, msx_hw_hooks[8], mix_tscale_num_w, mix_tscale_den_w;
extern uint32_t voice_cycle_count_w, voice_disp_countdown_w;
extern uint8_t cast_walk_enable_latch, msx_synthInfo_voiceNum;
extern struct { SDir *data; uint32_t base; uint16_t num, res; } dataSmpSDirs[128];
extern void hwIRQEnterCritical(void), hwIRQLeaveCritical(void), hwDisableIrq(void), hwEnableIrq(void);
extern void seqHandle(void), synthHandle(void);
extern void hwStepVoiceAdsr(HwVoice *v, uint16_t samples, uint8_t *active), hwInitVoiceAdsr(HwVoice *v);
extern float hwPitchLookup(uint32_t x);
extern void hwInitSamplePlayback(uint32_t v, uint8_t studio, SampleInfo *smp, uint8_t adsr);
extern void hwSetPitch(int v, uint16_t p), hwStart(uint32_t v), hwBreak(uint32_t v);
extern void hwSetVolume(int v, uint32_t vol, uint32_t pan, uint32_t span, uint32_t fx);
extern uint32_t voiceBlock(uint8_t prio);
extern void voiceUnblock(uint32_t v);
extern void osCreateMesgQueue(void *mq, void *buf, int32_t n);
extern int32_t osSendMesg(void *mq, uint32_t msg, int32_t flags);
extern int32_t osRecvMesg(void *mq, uint32_t *msg, int32_t flags);
extern void *heap_alloc(uint32_t size, uint16_t flags);

#define FRAME 192
#define LEAD 6          /* 52 ms; el original mezclaba 7 buferes por delante */
#define LOST 29         /* 250 ms de retraso: no se intenta recuperar */
#define SPU_TOP 0x200000u
#define RING 4096       /* bytes por voz hablada, en dos mitades */
#define RING_AT(s) (32u + (s) * RING)
#define SPU_LOW RING_AT(2)
#define PAD32(n) (((n) + 31) & ~31u)

DcSndStats dc_snd_stats;

/* --- Registros con hora --------------------------------------------------------------------- */
#define NEV 2048
static struct { uint16_t frame, reg, val; } g_ev[NEV];
static volatile uint32_t g_ev_in, g_ev_out;
static volatile int g_ev_now; /* aplicar todo ya */
static uint64_t g_base;       /* hora (us) del tramo 0 */
static uint32_t g_frame;      /* proximo tramo que se calcula */

static uint32_t frame_now(void) { return (timer_us_gettime64() - g_base) * msx_daem_frq / (FRAME * 1000000u); }

static void put_reg(int ch, int reg, uint32_t val)
{
    while (g_ev_in - g_ev_out >= NEV) /* el hilo de escritura va por detras: esperar */
        thd_sleep(1);
    g_ev[g_ev_in % NEV].frame = g_frame;
    g_ev[g_ev_in % NEV].reg = ch * 0x80 + reg;
    g_ev[g_ev_in % NEV].val = val;
    g_ev_in++;
    dc_snd_stats.writes++;
}

static void apply_due(void)
{
    uint32_t now = msx_daem_frq ? frame_now() : 0;
    while (g_ev_out != g_ev_in) {
        g2_ctx_t ctx = g2_lock();
        int i;
        g2_fifo_wait();
        for (i = 0; i < 8 && g_ev_out != g_ev_in; i++) { /* la cola del G2 admite 8 */
            if (!g_ev_now && (int16_t)(g_ev[g_ev_out % NEV].frame - now) > 0) {
                g2_unlock(ctx);
                return;
            }
            g2_write_32_raw(0xa0700000 + g_ev[g_ev_out % NEV].reg, g_ev[g_ev_out % NEV].val);
            g_ev_out++;
        }
        g2_unlock(ctx);
    }
}

static void drain(void)
{
    g_ev_now = 1;
    while (g_ev_out != g_ev_in)
        thd_sleep(1);
    g_ev_now = 0;
}

/* --- RAM del AICA ---------------------------------------------------------------------------- */
#define MAX_SMP 800
#define GROUPS 158
#define MENU 18  /* grupo de SAMP.LVL; las canciones van detras */
#define SONG 19
#define NSONG 139
static const SampDir *g_dir;
static int g_ndir, g_nbase; /* desde g_nbase, variantes que empiezan a mitad */
static const uint16_t *g_lvl;
static struct { uint32_t addr; uint8_t common, level, songs, loaded; } g_smp[MAX_SMP];
static uint16_t g_order[MAX_SMP]; /* las que tienen sitio, por direccion */
static int g_norder;
static uint8_t g_song_on[NSONG + 1]; /* la ultima: muestras de los menus */
static int g_world, g_lost;

static uint32_t smp_size(int id) { return PAD32(g_dir[id].size); }
static const uint16_t *group(int g, int *n)
{
    *n = g_lvl[g * 2 + 1];
    return g_lvl + GROUPS * 2 + g_lvl[g * 2];
}

/* Primer hueco desde abajo (nivel) o desde arriba (canciones): asi no se parten el uno al otro. */
static int place(int id, int top)
{
    uint32_t size = smp_size(id), at = 0, lo;
    int i, k = -1;
    for (i = top ? g_norder : 0; i >= 0 && i <= g_norder; i += top ? -1 : 1) {
        uint32_t hi = i < g_norder ? g_smp[g_order[i]].addr : SPU_TOP;
        lo = i ? g_smp[g_order[i - 1]].addr + smp_size(g_order[i - 1]) : SPU_LOW;
        if (hi - lo >= size) {
            at = top ? hi - size : lo;
            k = i;
            break;
        }
    }
    if (k < 0)
        return 0;
    memmove(g_order + k + 1, g_order + k, (g_norder - k) * sizeof *g_order);
    g_order[k] = id;
    g_norder++;
    g_smp[id].addr = at;
    g_smp[id].loaded = 0;
    return 1;
}

static void unplace(int id)
{
    int i;
    for (i = 0; g_order[i] != id; i++)
        ;
    memmove(g_order + i, g_order + i + 1, (--g_norder - i) * sizeof *g_order);
    g_smp[id].addr = 0;
    g_smp[id].loaded = 0;
}

static void quiet_unloaded(void);

/* Suelta lo que ya no pide nadie. */
static void sweep(void)
{
    int i, n = 0;
    for (i = 0; i < g_ndir; i++)
        if (g_smp[i].addr && !g_smp[i].common && !g_smp[i].level && !g_smp[i].songs) {
            unplace(i);
            n++;
        }
    if (n)
        quiet_unloaded();
}

static int place_all(const uint16_t *ids, int n, int top)
{
    int i, ok = 1;
    for (i = 0; i < n; i++)
        if (!g_smp[ids[i]].addr && !place(ids[i], top))
            ok = 0;
    return ok;
}

/* Toda cancion que quepa por tamano tiene que caber tambien por huecos. */
static int songs_fit(void)
{
    uint32_t room = SPU_TOP - SPU_LOW;
    int s, i, n, ok = 1;
    for (i = 0; i < g_norder; i++)
        room -= smp_size(g_order[i]);
    for (s = 0; s < NSONG && ok; s++) {
        const uint16_t *ids = group(SONG + s, &n);
        uint16_t mine[128];
        uint32_t sum = 0;
        int k = 0;
        for (i = 0; i < n; i++)
            if (!g_smp[ids[i]].addr && k < 128) {
                sum += smp_size(ids[i]);
                mine[k++] = ids[i];
            }
        if (sum > room)
            continue;
        ok = place_all(mine, k, 1);
        for (i = 0; i < k; i++)
            if (g_smp[mine[i]].addr)
                unplace(mine[i]);
    }
    return ok;
}

void dc_snd_level_begin(const uint16_t *ids, int n)
{
    int i, any = 0;
    for (i = 0; i < g_ndir; i++)
        g_smp[i].level = 0;
    for (i = 0; i < n; i++)
        g_smp[ids[i]].level = 1;
    for (i = 0; i <= NSONG; i++)
        any |= g_song_on[i];
    sweep();
    if (!place_all(ids, n, 0) || (!any && !songs_fit())) { /* huecos mal repartidos: empezar de cero */
        for (i = 0; i < n; i++)
            g_smp[ids[i]].level = 0;
        sweep();
        for (i = 0; i < n; i++)
            g_smp[ids[i]].level = 1;
        place_all(ids, n, 0);
    }
    for (i = 0; i < n; i++)
        dc_snd_stats.nofit += !g_smp[ids[i]].addr;
    g_lost = 0;
}

int dc_snd_need(int id) { return g_smp[id].addr && !g_smp[id].loaded; }

void dc_snd_put(int id, const void *data, uint32_t size)
{
    if (!dc_snd_need(id))
        return;
    spu_memload_sq(g_smp[id].addr, data, size);
    g_smp[id].loaded = 1;
}

/* --- Voces de MusyX a canales ---------------------------------------------------------------- */
#define STREAM_ADDR 0x5d000000u /* HW_VOICE.addr de una voz hablada: + ranura */
#define SMP_STREAM 0x4000
static HwVoice g_voices[32] __attribute__((aligned(8)));
static struct {
    uint8_t start, on, bank, loop;
    int smp;          /* indice en SAMP.DIR, o SMP_STREAM + ranura */
    uint32_t pos;     /* en muestras de la N64, 20.12 */
    float rate;       /* Hz del AICA por unidad de pitch / 44100 */
    uint32_t pitch, tl, pan, reg0; /* ultimo valor escrito */
} g_ch[32];
static float g_studio[16];
static uint8_t g_studio_on[16];
static int g_nvoices;
static uint32_t g_stream_len[2];

static int channel(int v) { return v + 32 * g_ch[v].bank; }

static void key_off(int v)
{
    put_reg(channel(v), 0, g_ch[v].reg0 & ~0x4000);
    g_ch[v].on = 0;
}

/* Muestra cargada que empieza mas cerca de donde pide la macro. */
static int find_sample(const HwVoice *h, uint32_t *hz)
{
    const SDir *d = dataSmpSDirs[0].data;
    uint32_t off = h->addr - dataSmpSDirs[0].base, best = ~0u;
    int lo = 0, hi = dataSmpSDirs[0].num - 1, i, id = -1;
    while (lo < hi) { /* los desplazamientos van en orden */
        int m = (lo + hi + 1) / 2;
        if (d[m].offset <= off)
            lo = m;
        else
            hi = m - 1;
    }
    *hz = d[lo].info & 0xffffff;
    for (i = d[lo].id; i < g_ndir; i = i < g_nbase ? g_nbase : i + 1)
        if ((g_dir[i].id & 0xffff) == d[lo].id && g_smp[i].loaded) {
            uint32_t dist = abs((int)(g_dir[i].start - h->startOff));
            if (dist < best) {
                best = dist;
                id = i;
            }
        }
    return id;
}

static void key_on(int v, HwVoice *h)
{
    int ch, s;
    uint32_t addr, end, loop = 0, fmt, hz;
    if (g_ch[v].on)
        key_off(v);
    g_ch[v].bank ^= 1;
    g_ch[v].pos = h->startOff << 12;
    ch = channel(v);
    if ((h->addr & ~1u) == STREAM_ADDR) {
        s = h->addr & 1;
        g_ch[v].smp = SMP_STREAM + s;
        g_ch[v].rate = msx_daem_frq / (4096.0f * 44100.0f);
        addr = RING_AT(s);
        end = RING * 2;
        g_ch[v].loop = 1;
        fmt = 3; /* ADPCM continuo: al dar la vuelta no reinicia el decodificador */
    } else {
        s = find_sample(h, &hz);
        if (s < 0) {
            dc_snd_stats.missing++;
            return;
        }
        g_ch[v].smp = s;
        g_ch[v].rate = msx_daem_frq * (float)g_dir[s].hz / ((float)hz * 4096.0f * 44100.0f);
        g_ch[v].pos = g_dir[s].start << 12;
        addr = g_smp[s].addr;
        loop = g_dir[s].loop;
        end = g_dir[s].end ? g_dir[s].end : g_dir[s].count;
        g_ch[v].loop = g_dir[s].end != 0;
        fmt = 2;
    }
    g_ch[v].on = 1;
    g_ch[v].pitch = g_ch[v].tl = g_ch[v].pan = ~0u;
    g_ch[v].reg0 = 0xc000 | g_ch[v].loop << 9 | fmt << 7 | addr >> 16;
    put_reg(ch, 4, addr & 0xffff);
    put_reg(ch, 8, loop);
    put_reg(ch, 0xc, end);
    dc_snd_stats.keyons++;
#ifdef DC_SND_TEST
    extern void dc_sndtest_keyon(uint32_t frame, int smp);
    dc_sndtest_keyon(g_frame, g_ch[v].smp);
#endif
}

/* -16 * log2(x), con x en (0, 1]: pasos de 0,376 dB, los de TL. */
static uint32_t atten(float x)
{
    union { float f; int32_t i; } u = { x };
    float e, m;
    if (x < 1.0f / 65536)
        return 255;
    e = (u.i - 0x3f800000) * (1.0f / 8388608);
    m = (u.i & 0x7fffff) * (1.0f / 8388608);
    e = -16.0f * (e + 0.344f * m * (1 - m)) + 0.5f;
    return e < 0 ? 0 : e > 255 ? 255 : (uint32_t)e;
}

/* Hz / 44100, a la precision del registro (10 bits de mantisa) */
static float quantize(float x)
{
    union { float f; int32_t i; } u = { x };
    u.i = (u.i + 0x1000) & ~0x1fff;
    return u.f;
}

static void set_pitch(int v, uint32_t pitch)
{
    union { float f; int32_t i; } u = { quantize(g_ch[v].rate * pitch) };
    int oct = (u.i >> 23) - 127;
    uint32_t reg = pitch && oct >= -8 ? (oct > 7 ? 7 : oct & 15) << 11 | (u.i >> 13 & 0x3ff) : 8 << 11;
    if (reg != g_ch[v].pitch)
        put_reg(channel(v), 0x18, g_ch[v].pitch = reg);
}

static void set_volume(int v, const HwVoice *h)
{
    float k = g_studio_on[h->studio & 15] == 2 ? h->curLevel * g_studio[h->studio & 15] * (1.0f / 32767) : 0;
    float l = h->vol[0] * k, r = h->vol[1] * k, s = h->vol[2] * k;
    uint32_t al, ar, tl, pan;
    if (h->vol[2]) { /* la envolvente suena en los dos lados en contrafase: solo cuenta su energia */
        l = __builtin_sqrtf(l * l + s * s);
        r = __builtin_sqrtf(r * r + s * s);
    }
    al = atten(__builtin_fabsf(l));
    ar = atten(__builtin_fabsf(r));
    tl = al < ar ? al : ar;
    pan = ((al < ar ? ar - al : al - ar) + 4) / 8;
    if (pan > 15 || (tl < 255 && al + ar - tl == 255))
        pan = 15;
    pan |= al < ar ? 0x10 : 0;
    if (tl != g_ch[v].tl)
        put_reg(channel(v), 0x28, (g_ch[v].tl = tl) << 8 | 0x24);
    if (pan != g_ch[v].pan && tl < 255)
        put_reg(channel(v), 0x24, 0xf00 | (g_ch[v].pan = pan));
}

/* Un tramo de una voz: hwBuildVoiceSubRec + hwAdvanceVoicePos del original. */
static void voice_frame(int v, HwVoice *h)
{
    uint32_t adv = h->pitch * FRAME, pos, loop_end = h->loopStart + h->loopLength;
    uint8_t active = 2;
    int looping, begin = g_ch[v].start;
    if (!h->active || h->studio == 0xff) {
        g_ch[v].start = 0;
        if (g_ch[v].on)
            key_off(v);
        return;
    }
    if (begin) {
        g_ch[v].start = 0;
        key_on(v, h);
    }
    pos = g_ch[v].pos;
    looping = h->loopLength && (h->keyOn || !h->loopMode) && pos >> 12 <= loop_end;
    if (!looping && (pos >> 12) + ((adv + 0xfff) >> 12) + 6 >= h->length)
        active = 0;
    hwStepVoiceAdsr(h, FRAME, &active);
    if (g_ch[v].on) {
        if (g_ch[v].loop && g_ch[v].smp < SMP_STREAM && !looping && h->loopLength) { /* soltada: sigue hasta el final */
            g_ch[v].loop = 0;
            g_ch[v].reg0 &= ~0x200;
            put_reg(channel(v), 0xc, g_dir[g_ch[v].smp].count);
            if (!begin)
                put_reg(channel(v), 0, g_ch[v].reg0 & ~0x8000);
        }
        set_pitch(v, h->pitch);
        set_volume(v, h);
        if (begin) {
            if (g_ch[v].pan == ~0u)
                put_reg(channel(v), 0x24, 0xf00);
            put_reg(channel(v), 0, g_ch[v].reg0);
        }
    }
    pos += adv;
    if (looping && pos >> 12 >= loop_end)
        pos = (h->loopStart << 12) + (pos - (loop_end << 12)) % (h->loopLength << 12);
    g_ch[v].pos = pos;
    h->active = active;
    if (!active)
        h->studio = 0xff; /* el canal se apaga en el tramo siguiente */
}

/* Antes de reutilizar su sitio: nada puede seguir leyendo una muestra que ya no esta. */
static void quiet_unloaded(void)
{
    int v, n = 0;
    for (v = 0; v < g_nvoices; v++)
        if (g_ch[v].on && g_ch[v].smp < SMP_STREAM && !g_smp[g_ch[v].smp].addr) {
            key_off(v);
            g_voices[v].active = 0;
            g_voices[v].studio = 0xff;
            n++;
        }
    if (n)
        drain();
}

/* --- Voces habladas: VOICE.BIN en streaming ---------------------------------------------------- */
#define BLOCK 16384 /* 3 s */
#define HALF (RING / 2)
enum { FREE, STARTING, PLAYING, STOPPING };
static struct {
    volatile uint8_t state;
    uint8_t count, prio, vol, pan, span, fx, studio, asked, live, due; /* due: toca subir y el disco no llego */
    int voice;
    uint32_t id, frq, pos, total; /* total: muestras */
    uint64_t t0;                  /* us en los que empieza a sonar */
    float rate;                   /* muestras por us, las del registro */
    int half;                     /* proxima mitad que hay que subir */
    DcRead r[2];                  /* bloque n en r[n & 1] */
} g_st[2];
static uint8_t g_st_buf[2][2][BLOCK] __attribute__((aligned(32)));
static uint8_t g_silence[HALF] __attribute__((aligned(32)));
static mutex_t g_st_lock = MUTEX_INITIALIZER;
static uint32_t g_st_id;
static int g_st_on;

static void st_request(int s, int block)
{
    uint32_t size = (g_st[s].total + 1) / 2, off = block * BLOCK;
    uint8_t *buf = g_st_buf[s][block & 1];
    if (off >= size)
        return;
    size = size - off < BLOCK ? size - off : BLOCK;
    memset(buf + size, 0x80, BLOCK - size); /* +1, -1: silencio en ADPCM */
    g_st[s].r[block & 1] = (DcRead){ .file = "VOICE.BIN", .off = g_st[s].pos + off, .len = size, .dst = buf, .urgent = 1 };
    dc_read_async(&g_st[s].r[block & 1]);
}

/* Sube la proxima mitad; 0 si el disco aun no la trajo. */
static int st_upload(int s)
{
    int n = g_st[s].half, block = n / (BLOCK / HALF);
    const uint8_t *src = g_silence;
    if (n * HALF * 2u < g_st[s].total) {
        if (g_st[s].r[block & 1].done <= 0)
            return 0;
        src = g_st_buf[s][block & 1] + n % (BLOCK / HALF) * HALF;
    }
    spu_memload_sq(RING_AT(s) + (n & 1) * HALF, src, HALF);
    g_st[s].half++;
    if (src != g_silence && g_st[s].half % (BLOCK / HALF) == 0)
        st_request(s, block + 2);
    return 1;
}

/* Muestra que esta leyendo un canal, segun el propio AICA. */
uint32_t dc_snd_play_pos(int ch)
{
    static mutex_t lock = MUTEX_INITIALIZER;
    uint32_t p;
    mutex_lock(&lock);
    g2_write_8(0xa070280d, ch);
    timer_spin_delay_us(50); /* el AICA refresca el registro en cada muestra (23 us) */
    p = g2_read_32(0xa0702814) & 0xffff;
    mutex_unlock(&lock);
    return p;
}

/* Desde el hilo de escritura: cada mitad que termina de sonar se sustituye por la siguiente. La hora
 * solo dice cuando mirar: el canal se va separando de ella (un 0,4 % en Flycast). */
static void st_feed(int s)
{
    uint64_t t = timer_us_gettime64();
    uint32_t pos;
    int playing_old;
    if (!g_st[s].live || t < g_st[s].t0 + 100000)
        return;
    if (!g_st[s].due && (uint32_t)(t - g_st[s].t0) * g_st[s].rate < (g_st[s].half - 1) * HALF * 2)
        return;
    pos = dc_snd_play_pos(channel(g_st[s].voice));
    playing_old = (pos / (HALF * 2) & 1) == (g_st[s].half & 1);
    if (!g_st[s].due && (playing_old || pos % (HALF * 2) < 64)) /* 64: lo que el AICA lee por adelantado */
        return;
    if (g_st[s].r[0].done < 0 || g_st[s].r[1].done < 0) { /* disco sucio: insistir */
        int k = g_st[s].r[0].done < 0 ? 0 : 1;
        dc_read_async(&g_st[s].r[k]);
    }
    if (!st_upload(s))
        g_st[s].due = 1;
    else {
        dc_snd_stats.starved += g_st[s].due && playing_old;
        g_st[s].due = 0;
    }
}

static void st_start(int s)
{
    SampleInfo smp = { .info = g_st[s].frq | 0x400000, .addr = STREAM_ADDR + s, .length = g_st[s].total + 256 };
    int v;
    if (g_st[s].r[0].done < 0)
        g_st[s].asked = 0;
    if (g_st[s].r[0].done <= 0)
        return;
    v = voiceBlock(g_st[s].prio);
    if (v == -1) {
        g_st[s].state = FREE;
        return;
    }
    g_st[s].half = g_st[s].due = 0;
    st_upload(s);
    st_upload(s);
    hwInitSamplePlayback(v, g_st[s].studio, &smp, 1);
    hwSetPitch(v, (uint16_t)((float)g_st[s].frq / (float)mix_tscale_den_w * 4096.0f));
    hwSetVolume(v, g_st[s].vol << 16, g_st[s].pan << 16, g_st[s].span << 16, g_st[s].fx << 16);
    hwStart(v);
    g_st[s].voice = v;
    g_st[s].t0 = g_base + (uint64_t)g_frame * (FRAME * 1000000u) / msx_daem_frq;
    g_st[s].rate = quantize(g_voices[v].pitch * (float)msx_daem_frq / (4096.0f * 44100.0f)) * 0.0441f;
    g_st[s].live = 1;
    g_st[s].state = PLAYING;
}

static void st_stop(int s)
{
    if (g_voices[g_st[s].voice].addr == STREAM_ADDR + s)
        hwBreak(g_st[s].voice);
    g_st[s].live = 0;
    g_st[s].state = STOPPING;
    g_st[s].count = 4;
}

static void streamHandle(void)
{
    int s;
    if (!g_st_on)
        return;
    hwDisableIrq();
    mutex_lock(&g_st_lock);
    for (s = 0; s < 2; s++)
        switch (g_st[s].state) {
        case STARTING:
            if (g_st[s].asked) {
                st_start(s);
            } else if (g_st[s].r[0].done && g_st[s].r[1].done) { /* las lecturas de la voz anterior */
                g_st[s].asked = 1;
                st_request(s, 0);
                st_request(s, 1);
            }
            break;
        case PLAYING:
            if (!g_voices[g_st[s].voice].active)
                st_stop(s);
            break;
        case STOPPING: /* mismo numero de pasos que el original: el juego espera a sndStreamCheck */
            if (g_st[s].count == 2)
                voiceUnblock(g_st[s].voice);
            if (g_st[s].count-- == 0)
                g_st[s].state = FREE;
            break;
        }
    mutex_unlock(&g_st_lock);
    hwEnableIrq();
}

static int st_find(uint32_t id)
{
    int s;
    for (s = 0; s < 2; s++)
        if (g_st_on && g_st[s].state != FREE && g_st[s].id == id)
            return s;
    return -1;
}

uint32_t sndStreamAlloc(uint32_t sid, uint32_t frq, uint8_t prio, uint8_t vol, uint8_t pan, uint8_t span, uint8_t fx, uint8_t studio)
{
    const uint32_t *dir = (const uint32_t *)dc_data_table(2, NULL);
    int s = g_st[0].state == FREE ? 0 : 1;
    if (!g_st_on || g_st[s].state != FREE || !dir || sid >= dir[0])
        return ~0u;
    g_st[s].frq = frq ? frq : 11000;
    g_st[s].prio = prio;
    g_st[s].vol = vol;
    g_st[s].pan = pan;
    g_st[s].span = span;
    g_st[s].fx = fx;
    g_st[s].studio = studio;
    g_st[s].pos = dir[1 + sid * 2];
    g_st[s].total = dir[2 + sid * 2];
    g_st[s].asked = g_st[s].live = 0;
    g_st[s].id = g_st_id;
    g_st_id = (g_st_id + 1) & 0x7fffffff;
    g_st[s].state = STARTING;
    return g_st[s].id;
}

void sndStreamFree(uint32_t id)
{
    int s = st_find(id);
    if (s < 0)
        return;
    mutex_lock(&g_st_lock);
    if (g_st[s].state == STARTING)
        g_st[s].state = FREE;
    else if (g_st[s].state == PLAYING)
        st_stop(s);
    mutex_unlock(&g_st_lock);
}

void sndStreamMixParameter(uint32_t id, uint8_t vol, uint8_t pan, uint8_t span, uint8_t fx)
{
    int s = st_find(id);
    if (s < 0)
        return;
    g_st[s].vol = vol;
    g_st[s].pan = pan;
    g_st[s].span = span;
    if (g_st[s].state == PLAYING)
        hwSetVolume(g_st[s].voice, vol << 16, pan << 16, span << 16, fx << 16);
}

float sndStreamGetPos(uint32_t id, float *total)
{
    int s = st_find(id);
    if (s < 0)
        return 0;
    *total = (float)g_st[s].total / g_st[s].frq;
    return g_st[s].state == PLAYING ? (float)(g_ch[g_st[s].voice].pos >> 12) / g_st[s].frq : 0;
}

uint32_t sndStreamCheck(uint32_t id) { return st_find(id) >= 0; }
uint32_t streamSetTable(void *dir, void *samples) { (void)dir; (void)samples; return 1; }

void streamInit(uint32_t flags)
{
    (void)flags;
    g_st_on = 1;
}

void _streamWaitAllIdle(void)
{
    while (g_st[0].state != FREE || g_st[1].state != FREE)
        dc_snd_wait();
}

void streamExit(void)
{
    int s;
    for (s = 0; s < 2; s++)
        sndStreamFree(g_st[s].id);
    _streamWaitAllIdle();
    g_st_on = 0;
}

/* --- Reloj ------------------------------------------------------------------------------------- */
static struct { uint32_t w[6]; } g_vbl_mq, g_song_mq;
static uint32_t g_vbl_msg, g_song_msg;

#ifdef DC_SND_LOG
/* Cada 2 s: canales que avanzan de verdad en el AICA, muestras en su RAM, canciones, voces y faltas. */
static void report(void)
{
    static uint64_t next;
    uint32_t p[32], on = 0, moving = 0, level = 0, song = 0, v;
    if (timer_ms_gettime64() < next)
        return;
    next = timer_ms_gettime64() + 2000;
    for (v = 0; v < 32; v++)
        if (g_ch[v].on)
            p[v] = dc_snd_play_pos(channel(v));
    thd_sleep(5);
    for (v = 0; v < 32; v++)
        if (g_ch[v].on) {
            on++;
            moving += p[v] != dc_snd_play_pos(channel(v));
        }
    for (v = 0; v < (uint32_t)g_ndir; v++) {
        level += g_smp[v].loaded && (g_smp[v].level || g_smp[v].common);
        song += g_smp[v].loaded && g_smp[v].songs;
    }
    printf("[snd] %lu ms: voces %lu de %d, avanzan %lu; muestras nivel %lu cancion %lu; canciones", (unsigned long)timer_ms_gettime64(), on, g_nvoices, moving, level, song);
    for (v = 0; v <= NSONG; v++)
        if (g_song_on[v])
            printf(" %lu", v);
    printf("; habladas %d; notas %lu, mudas %lu, sin sitio %lu, tarde %lu, resinc %lu, us/cuadro %lu\n", (g_st[0].state != FREE) + (g_st[1].state != FREE),
           dc_snd_stats.keyons, dc_snd_stats.missing, dc_snd_stats.nofit, dc_snd_stats.starved, dc_snd_stats.resyncs, dc_snd_stats.us / 120);
    dc_snd_stats.us = 0;
}
#endif

static void *writer(void *arg)
{
    int s;
    (void)arg;
    for (;;) {
        apply_due();
        if (g_st[0].live || g_st[1].live) {
            mutex_lock(&g_st_lock);
            for (s = 0; s < 2; s++)
                st_feed(s);
            mutex_unlock(&g_st_lock);
        }
#ifdef DC_SND_LOG
        report();
#endif
        thd_sleep(5);
    }
    return NULL;
}

void hwMixerUpdate(void)
{
    uint64_t t = timer_us_gettime64();
    uint32_t until = frame_now() + LEAD, v;
    if (until - g_frame > LOST && (int32_t)(until - g_frame) > 0) { /* una parada larga: seguir desde aqui */
        g_base += (uint64_t)(until - g_frame - LEAD) * (FRAME * 1000000u) / msx_daem_frq;
        until = g_frame + LEAD;
        dc_snd_stats.resyncs++;
    }
    streamHandle();
    hwIRQEnterCritical();
    for (; (int32_t)(until - g_frame) > 0; g_frame++) {
        if (cast_walk_enable_latch && --voice_disp_countdown_w == 0) {
            voice_disp_countdown_w = voice_cycle_count_w;
            seqHandle();
            synthHandle();
        }
        for (v = 0; v < (uint32_t)g_nvoices; v++)
            voice_frame(v, &g_voices[v]);
        dc_snd_stats.frames++;
    }
    hwIRQLeaveCritical();
    dc_snd_stats.us += timer_us_gettime64() - t;
    osSendMesg(&g_vbl_mq, 0, 0);
}

void dc_snd_wait(void) { osRecvMesg(&g_vbl_mq, NULL, 1); }

/* --- Lo que pide hw_init.c ----------------------------------------------------------------------- */
void hwSetAiFrequency(uint32_t *hz)
{
    uint32_t div = (48681812 + *hz / 2) / *hz; /* osAiSetFrequency en NTSC: 22050 -> 22047 */
    *hz = 48681812 / div;
    if (msx_daem_frq) /* conservar el tramo actual */
        g_base = timer_us_gettime64() - (uint64_t)g_frame * (FRAME * 1000000u) / *hz;
    msx_daem_frq = *hz;
}
void hwSpawnDaemon(uint32_t *hz) { hwSetAiFrequency(hz); }
void hwInitMixerBufs(uint32_t hz) { (void)hz; }
void hwFreeMixerBufs(void) {}
void hwInitCaches(uint16_t n, uint32_t hz, uint8_t mode) { (void)n; (void)hz; (void)mode; }
void hwInitStudioRates(uint32_t hz, uint16_t *rates) { (void)hz; (void)rates; }
void hwFreeSampleCache(void) {}
void hwFreeStreamCache(void) {}
void hwFreeVoiceTable(void) {}
void hwFreeAllStudios(void) {}
void hwFreeObjTables(void) {}
void hwYieldWait(void) {}
void hwStreamClearVoices(void) {}
void hwAllocStudioBuf(uint8_t studio, void *in) { (void)studio; (void)in; } /* reverberacion */
void hwFreeStudioBuf(uint8_t studio) { (void)studio; }
uint32_t hwAddStudioCallback(uint8_t studio, void *cb) { (void)studio; (void)cb; return 1; }
uint32_t hwRemoveStudioCallback(uint8_t studio, void *cb) { (void)studio; (void)cb; return 1; }

void hwSetStudioVolume(uint8_t studio, uint8_t val)
{
    g_studio_on[studio & 15] = val ? 2 : 1;
    g_studio[studio & 15] = hwPitchLookup(val << 16);
}
void hwInitStudioVolume(uint8_t studio, uint8_t val) { hwSetStudioVolume(studio, val); }
void hwDeactivateStudio(uint32_t studio) { g_studio_on[studio & 15] = 0; }

void hwInitObjTables(uint16_t count, uint32_t hz)
{
    int v;
    for (v = 0; v < 32; v++)
        if (g_ch[v].on)
            key_off(v);
    memset(g_voices, 0, sizeof g_voices);
    obj_rec_tbl_pp = g_voices;
    g_nvoices = count;
    for (v = 0; v < count; v++)
        g_voices[v].studio = g_voices[v].mask_studio = g_voices[v].channel = 0xff;
    voice_cycle_count_w = voice_disp_countdown_w = (hz + 60 * FRAME / 2) / (60 * FRAME);
    mix_tscale_num_w = voice_cycle_count_w * FRAME;
    memset(g_studio_on, 0, sizeof g_studio_on);
    hwInitStudioVolume(0, 0x7f);
}

void hwRegisterMixerUpdate(void) { ((void (*)(void (*)(void)))msx_hw_hooks[2])(hwMixerUpdate); }
void hwFrameDone(void)
{
    int v;
    ((void (*)(void (*)(void)))msx_hw_hooks[3])(hwMixerUpdate);
    for (v = 0; v < g_nvoices; v++)
        if (g_ch[v].on)
            key_off(v);
}

void hwAddVoiceToStudio(uint8_t v, uint8_t studio)
{
    if (g_voices[v].studio == 0xff)
        g_voices[v].studio = studio;
}
void hwRemoveVoiceFromStudio(uint8_t v) { g_voices[v].studio = 0xff; }

void hwResetVoice(uint16_t v, uint16_t flags)
{
    HwVoice *h = &g_voices[v];
    if (h->active)
        h->studio = 0xff;
    h->flags = flags;
    h->active = 0;
    h->pitch = 0x1000;
    h->keyOn = 1;
    memset(h->vol, 0, sizeof h->vol);
}

void hwActivateVoice(uint32_t v)
{
    v &= 0xffff;
    hwInitVoiceAdsr(&g_voices[v]);
    g_voices[v].active = 1;
    g_ch[v].start = 1;
}

/* --- Canciones ------------------------------------------------------------------------------------- */
#define PIECE 16384
static uint8_t g_piece[2][PIECE] __attribute__((aligned(32)));
static DcRead g_piece_r[2] = { { .done = 1 }, { .done = 1 } };

static int song_place(const uint16_t *ids, int n)
{
    int i;
    if (place_all(ids, n, 1))
        return 1;
    if (g_world)
        return 0;
    /* En los menus sobran las del nivel; dc_snd_ctx las vuelve a pedir. */
    for (i = 0; i < g_ndir; i++)
        g_smp[i].level = 0;
    g_lost = 1;
    sweep();
    return place_all(ids, n, 1);
}

static void song_ref(int song, int on)
{
    int n, i;
    const uint16_t *ids = group(song == NSONG ? MENU : SONG + song, &n);
    if (g_song_on[song] == on)
        return;
    g_song_on[song] = on;
    for (i = 0; i < n; i++)
        g_smp[ids[i]].songs += on ? 1 : -1;
}

/* Reparte [pos, pos + len) de la cancion entre la secuencia y las muestras que falten. */
static void song_piece(const uint8_t *src, uint32_t pos, uint32_t len, uint8_t *seq, uint32_t seq_len, const uint16_t *ids, int n)
{
    uint32_t at = PAD32(seq_len);
    int i;
    if (pos < seq_len)
        memcpy(seq + pos, src, seq_len - pos < len ? seq_len - pos : len);
    for (i = 0; i < n; i++) {
        uint32_t size, a, b;
        if (g_smp[ids[i]].common)
            continue;
        size = smp_size(ids[i]);
        a = at > pos ? at : pos;
        b = at + size < pos + len ? at + size : pos + len;
        if (a < b && dc_snd_need(ids[i])) {
            spu_memload_sq(g_smp[ids[i]].addr + (a - at), src + (a - pos), b - a);
            if (b == at + size)
                g_smp[ids[i]].loaded = 1;
        }
        at += size;
    }
}

void *dc_snd_song_load(int song, int wait)
{
    const uint32_t *d = (const uint32_t *)dc_data_table(5, NULL) + song * 4; /* -, posicion, secuencia, total */
    int n, i, turn = 0;
    const uint16_t *ids = group(SONG + song, &n);
    uint32_t asked = 0, got = 0, at[2] = { 0, 0 };
    uint8_t *seq;
    if (!d[2])
        return NULL;
    seq = heap_alloc(d[2], 0);
    if (!seq)
        return NULL;
    osRecvMesg(&g_song_mq, NULL, 1); /* una cancion cada vez */
    song_ref(song, 1);
    /* La anterior puede estar apagandose todavia: hasta 3 s para que deje sitio. */
    for (i = wait ? 180 : 0; !song_place(ids, n) && i > 0; i--)
        dc_snd_wait();
    for (i = 0; i < n; i++)
        dc_snd_stats.nofit += !g_smp[ids[i]].addr;
    while (got < d[3]) {
        for (i = 0; i < 2; i++) { /* dos lecturas en marcha: el disco no se para */
            int k = (turn + i) & 1;
            if (!at[k] && g_piece_r[k].done && asked < d[3]) {
                uint32_t len = d[3] - asked < PIECE ? d[3] - asked : PIECE;
                g_piece_r[k] = (DcRead){ .file = "SONGS.BIN", .off = d[1] + asked, .len = len, .dst = g_piece[k], .urgent = 1 };
                asked += len;
                at[k] = asked;
                dc_read_async(&g_piece_r[k]);
            }
        }
        if (at[turn] && g_piece_r[turn].done > 0) {
            song_piece(g_piece[turn], got, g_piece_r[turn].len, seq, d[2], ids, n);
            got = at[turn];
            at[turn] = 0;
            turn ^= 1;
        } else {
            if (at[turn] && g_piece_r[turn].done < 0)
                dc_read_async(&g_piece_r[turn]);
            dc_snd_wait();
        }
    }
    osSendMesg(&g_song_mq, 0, 0);
    return seq;
}

void dc_snd_song_unload(int song)
{
    int i;
    for (i = 0; i <= NSONG; i++)
        if (i == song || song < 0)
            song_ref(i, 0);
    sweep();
    if (song < 0) { /* el hilo que cargaba pudo morir con el turno cogido */
        osCreateMesgQueue(&g_song_mq, &g_song_msg, 1);
        osSendMesg(&g_song_mq, 0, 0);
    }
}

void dc_snd_ctx(int world)
{
    g_world = world;
    if (world) {
        if (g_lost)
            dc_data_refeed();
    } else {
        const uint8_t *data = dc_data_table(10, NULL); /* de MENU.BIN: siempre en RAM */
        int n, i;
        const uint16_t *ids = group(MENU, &n);
        if (!data)
            return;
        song_ref(NSONG, 1);
        song_place(ids, n);
        for (i = 0; i < n; data += smp_size(ids[i++]))
            dc_snd_put(ids[i], data, smp_size(ids[i]));
    }
}

int dc_snd_init(void)
{
    const uint8_t *dir = dc_data_table(1, NULL), *data = dc_data_table(4, NULL);
    kthread_attr_t attr = { .stack_size = 8192, .prio = PRIO_DEFAULT / 2, .label = "sonido" };
    const uint16_t *ids;
    int n, i;
    g_lvl = (const uint16_t *)dc_data_table(3, NULL);
    if (!dir || !data || !g_lvl)
        return 0;
    g_ndir = *(const uint32_t *)dir;
    g_dir = (const SampDir *)(dir + 4);
    if (g_ndir > MAX_SMP)
        return 0;
    for (g_nbase = 0; g_nbase < g_ndir && (g_dir[g_nbase].id & 0xffff) == (uint32_t)g_nbase; g_nbase++)
        ;
    ids = group(0, &n);
    for (i = 0; i < n; data += smp_size(ids[i++])) {
        g_smp[ids[i]].common = 1;
        place(ids[i], 0);
        dc_snd_put(ids[i], data, smp_size(ids[i]));
    }
    memset(g_silence, 0x80, sizeof g_silence);
    for (i = 0; i < 2; i++)
        g_st[i].r[0].done = g_st[i].r[1].done = 1;
    osCreateMesgQueue(&g_vbl_mq, &g_vbl_msg, 1);
    osCreateMesgQueue(&g_song_mq, &g_song_msg, 1);
    osSendMesg(&g_song_mq, 0, 0);
    g_base = timer_us_gettime64();
    spu_master_mixer(15, 1);
    thd_create_ex(&attr, writer, NULL);
    return 1;
}

#ifdef DC_SND_TEST
int dc_snd_probe(int v, uint32_t *smp, uint32_t *pos, float *hz)
{
    *smp = g_ch[v].smp;
    *pos = g_ch[v].pos >> 12;
    *hz = quantize(g_ch[v].rate * g_voices[v].pitch) * 44100;
    return g_ch[v].on ? channel(v) : -1;
}
uint32_t dc_snd_addr(int id) { return g_smp[id].loaded ? g_smp[id].addr : 0; }
int dc_snd_lost(void) { return g_lost; }
#endif
