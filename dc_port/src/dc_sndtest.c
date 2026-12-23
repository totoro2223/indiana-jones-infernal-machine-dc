/* Autoprueba del sonido (DC_SND_TEST): datos reales del disco, un hilo de video como el del juego y
 * comprobaciones sobre los registros y la RAM del AICA. Nadie la escucha.
 * Aqui dc_data.h esta implementado a lo bruto, solo para esto. */
#include <dc/g2bus.h>
#include <dc/spu.h>
#include <kos.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#include "dc_data.h"
#include "dc_os.h"
#include "dc_snd.h"

extern void osCreateThread(void *t, int32_t id, void (*fn)(void *), void *arg, void *sp, int32_t pri);
extern void osStartThread(void *t);
extern void osCreateMesgQueue(void *mq, void *buf, int32_t n);
extern int32_t osRecvMesg(void *mq, uint32_t *msg, int32_t flags);
extern void osSetEventMesg(int32_t ev, void *mq, uint32_t msg);
extern int dcz_uncompress(uint8_t *dst, unsigned long *n, const uint8_t *src, unsigned long len);
extern void sndSetHooks(void *), sndInit(int, uint8_t, uint8_t, uint8_t, uint16_t, int, int);
extern int sndPushGroup(void *proj, uint16_t gid, uint32_t samp, void *sdir, void *pool);
extern void sndPopGroup(void), sndMasterVolume(uint8_t, uint16_t, uint8_t, uint8_t), sndVolume(uint8_t, uint16_t, uint8_t);
extern uint32_t sndFXStartEx(uint16_t fid, uint8_t vol, uint8_t pan, uint8_t studio), sndFXCheck(uint32_t);
extern int sndFXKeyOff(uint32_t);
extern uint32_t sndSeqPlayEx(uint16_t gid, uint16_t sid, void *arr, void *para, uint8_t studio);
extern void sndSeqStop(uint32_t), sndSeqVolume(uint8_t, uint16_t, uint32_t, uint8_t), sndSilence(void);
extern uint32_t sndSeqGetValid(uint32_t);
extern uint32_t sndStreamAlloc(uint32_t, uint32_t, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t), sndStreamCheck(uint32_t);
extern void streamInit(uint32_t), streamExit(void), sndStreamFree(uint32_t);
extern int dc_snd_probe(int v, uint32_t *smp, uint32_t *pos, float *hz);
extern uint32_t dc_snd_addr(int id);

static int g_bad;
#define CHECK(c, ...) do { int ok_ = (c); printf("[sonido] %s ", ok_ ? "bien " : "FALLO"); printf(__VA_ARGS__); printf("\n"); g_bad += !ok_; } while (0)

/* --- dc_data.h -------------------------------------------------------------------------------- */
static uint8_t *g_bundle[2];
static mutex_t g_lock = MUTEX_INITIALIZER;
static condvar_t g_cond = COND_INITIALIZER;
static DcRead *g_queue;
static int g_slow; /* ms que tarda de mas cada lectura */

static uint8_t *read_all(const char *path, uint32_t off, uint32_t len)
{
    file_t f = fs_open(path, O_RDONLY);
    uint8_t *p;
    if (!len)
        len = fs_total(f);
    p = memalign(32, len);
    fs_seek(f, off, SEEK_SET);
    fs_read(f, p, len);
    fs_close(f);
    return p;
}

static const uint8_t *section(uint32_t key, uint32_t *size)
{
    int b, i;
    for (b = 0; b < 2; b++) {
        const uint32_t *h = (const uint32_t *)g_bundle[b];
        for (i = 0; i < (int)h[1]; i++)
            if (h[2 + i * 3] == key) {
                if (size)
                    *size = h[4 + i * 3];
                return g_bundle[b] + h[3 + i * 3];
            }
    }
    return NULL;
}
const uint8_t *dc_data_table(int n, uint32_t *size) { return section(0x80000000u | n, size); }

static void *reader(void *arg)
{
    static char name[16];
    file_t f = -1;
    (void)arg;
    for (;;) {
        DcRead *r;
        mutex_lock(&g_lock);
        while (!g_queue)
            cond_wait(&g_cond, &g_lock);
        r = g_queue;
        g_queue = r->next;
        mutex_unlock(&g_lock);
        if (strcmp(name, r->file)) {
            char path[24] = "/cd/";
            fs_close(f);
            strcat(path, strcpy(name, r->file));
            f = fs_open(path, O_RDONLY);
        }
        if (g_slow)
            thd_sleep(g_slow);
        fs_seek(f, r->off, SEEK_SET);
        r->done = fs_read(f, r->dst, r->len) == (ssize_t)r->len ? 1 : -1;
    }
    return NULL;
}
void dc_read_async(DcRead *r)
{
    DcRead **p;
    r->done = 0;
    r->next = NULL;
    mutex_lock(&g_lock);
    for (p = &g_queue; *p; p = &(*p)->next)
        ;
    *p = r;
    cond_signal(&g_cond);
    mutex_unlock(&g_lock);
}

void dc_data_refeed(void) {}

/* --- Entorno del juego ---------------------------------------------------------------------------- */
void *dc_sndtest_alloc(uint32_t size, uint16_t flags) { (void)flags; return memalign(32, size); }
static void *h_malloc(uint32_t size, uint32_t flags) { (void)flags; return memalign(32, size); }
static uint32_t h_trans(uint32_t a) { return a; }
static void (*volatile g_update)(void);
static void h_register(void (*fn)(void)) { g_update = fn; }
static void h_remove(void (*fn)(void)) { (void)fn; g_update = NULL; }
static void h_none(void) {}

static struct { uint32_t w[6]; } g_vi;
static uint32_t g_vi_buf[4];
static volatile int g_hog; /* ms de trabajo sin ceder en cada vblank, como un cuadro pesado */
static void video(void *arg)
{
    osCreateMesgQueue(&g_vi, g_vi_buf, 1);
    osSetEventMesg(7, &g_vi, 0);
    osStartThread(arg);
    for (;;) {
        osRecvMesg(&g_vi, NULL, 1);
        if (g_hog)
            timer_spin_sleep(rand() % g_hog);
        if (g_update)
            g_update();
    }
}
static void wait_ms(int ms)
{
    uint64_t end = timer_ms_gettime64() + ms;
    while (timer_ms_gettime64() < end)
        dc_snd_wait();
}

/* --- Medidas ----------------------------------------------------------------------------------------- */
static uint32_t play_pos(int ch)
{
    uint32_t p;
    g2_fifo_wait();
    g2_write_8(0xa070280d, ch);
    timer_spin_delay_us(100);
    p = g2_read_32(0xa0702814) & 0xffff;
    return p;
}

#define KEYS 256
static struct { uint32_t frame; int smp; } g_keys[KEYS];
static int g_nkeys;
void dc_sndtest_keyon(uint32_t frame, int smp)
{
    if (g_nkeys < KEYS) {
        g_keys[g_nkeys].frame = frame;
        g_keys[g_nkeys++].smp = smp;
    }
}

static int voice_of(uint32_t smp, int *ch, float *hz)
{
    uint32_t s, pos;
    int v;
    for (v = 0; v < 32; v++)
        if ((*ch = dc_snd_probe(v, &s, &pos, hz)) >= 0 && s == smp)
            return v;
    return -1;
}

typedef struct { uint32_t id, off, size, count, hz, loop, end, start; } Dir;
static const Dir *dir(int i) { return (const Dir *)(dc_data_table(1, NULL) + 4) + i; }

/* Velocidad medida en el AICA contra la que pide MusyX. */
static void check_rate(const char *what, int ch, float hz, uint32_t start, uint32_t end)
{
    uint64_t t0 = timer_us_gettime64(), t1;
    uint32_t p0 = play_pos(ch), p1;
    float got, sec;
    wait_ms(250);
    t1 = timer_us_gettime64();
    p1 = play_pos(ch);
    sec = (float)(uint32_t)(t1 - t0) / 1e6f;
    got = p1 >= p0 ? p1 - p0 : p1 + (end - start) - p0;
    got /= sec;
    CHECK(got > hz * 0.98f && got < hz * 1.02f, "%s: canal %d, %.0f Hz, se esperaban %.0f", what, ch, (double)got, (double)hz);
}

static uint8_t g_file[32768] __attribute__((aligned(32))), g_spu[32768] __attribute__((aligned(32)));
static void read_wait(DcRead *r)
{
    dc_read_async(r);
    while (!r->done)
        dc_snd_wait();
}

/* Entrega un nivel como lo hara dc_data.c y compara la RAM del AICA con el disco. */
static void level(const char *file)
{
    uint8_t *head = read_all(file, 0, 8192), *data;
    const uint32_t *h = (const uint32_t *)head;
    const uint16_t *ids = (const uint16_t *)(h + 12);
    uint16_t want[400];
    uint32_t pos = h[4] + ((h[3] + 31) & ~31u), at, wrong = 0, sum = 0, last = 0, tail;
    int n = 0, i, total = h[6] + h[7] + h[8] + h[9];
    uint64_t t;
    for (i = 0; i < total; i++)
        if (i < (int)h[6] || i >= total - (int)h[9])
            want[n++] = ids[i];
    t = timer_us_gettime64();
    dc_snd_level_begin(want, n);
    printf("[sonido] dc_snd_level_begin: %lu us\n", (unsigned long)(timer_us_gettime64() - t));
    /* las muestras estan en dos tramos: nuevas al principio, compartidas al final */
    for (i = 0, tail = 0; i < n; i++)
        if (i >= (int)h[6])
            tail += (dir(want[i])->size + 31) & ~31u;
    data = NULL;
    for (i = 0; i < n; i++) {
        uint32_t size = (dir(want[i])->size + 31) & ~31u;
        if (i == 0 || i == (int)h[6]) {
            file_t f = fs_open(file, O_RDONLY);
            uint32_t len = 0;
            int k;
            last = i ? fs_total(f) - tail : pos;
            fs_close(f);
            for (k = i; k < (i ? n : (int)h[6]); k++)
                len += (dir(want[k])->size + 31) & ~31u;
            free(data);
            data = read_all(file, last, len);
            at = 0;
        }
        if (dc_snd_need(want[i]))
            dc_snd_put(want[i], data + at, dir(want[i])->size);
        spu_memread(g_spu, dc_snd_addr(want[i]), size < sizeof g_spu ? size : sizeof g_spu);
        wrong += !dc_snd_addr(want[i]) || memcmp(g_spu, data + at, size < sizeof g_spu ? size : sizeof g_spu);
        at += size;
        sum += size;
    }
    CHECK(!wrong && !dc_snd_stats.nofit, "%s: %d muestras, %lu KB; %lu distintas del disco, %lu sin sitio", file, n,
          sum / 1024, wrong, dc_snd_stats.nofit);
    free(data);
    free(head);
}

static void load_song(int song, void **seq)
{
    uint64_t t = timer_ms_gettime64();
    *seq = dc_snd_song_load(song, 0);
    printf("[sonido] cancion %d cargada en %lu ms, sin sitio %lu\n", song, (unsigned long)(timer_ms_gettime64() - t), dc_snd_stats.nofit);
}

static void test(void *arg)
{
    static uint32_t hooks[8] = { (uint32_t)h_none, (uint32_t)h_none, (uint32_t)h_register, (uint32_t)h_remove,
                                 (uint32_t)h_none, (uint32_t)h_trans, (uint32_t)h_malloc, (uint32_t)free };
    static const uint32_t file_at[3] = { 0x176fc0, 0x179560, 0x17c7e0 }; /* pool, proj, sdir en CART.TXT */
    static const uint32_t raw[3] = { 63772, 64828, 18708 };
    static struct { uint32_t frame; int smp; } first[KEYS];
    uint8_t *file[3];
    uint32_t fx, seq, st, len, t0, s, pos, i;
    int v, ch, nfirst, pass;
    float hz;
    void *arr;
    (void)arg;
    for (i = 0; i < 3; i++) {
        const uint8_t *src = section(file_at[i], &len);
        unsigned long n = raw[i];
        file[i] = memalign(32, n);
        CHECK(src && dcz_uncompress(file[i], &n, src, len) == 0 && n == raw[i], "archivo de sonido %lu", i);
    }
    CHECK(dc_snd_init(), "dc_snd_init");
    sndSetHooks(hooks);
    sndInit(22050, 16, 16, 10, 0, 0, 1); /* ModeCfg del juego */
    sndPushGroup(file[1], 0, 0x40000000, file[2], file[0]);
    sndMasterVolume(127, 0, 1, 1);
    sndVolume(0x69, 0, 0xfd);
    sndVolume(0x7f, 0, 0xfe);
    streamInit(1);
    wait_ms(100);

    /* 1. un efecto comun: suena, avanza a su velocidad y se apaga solo */
    g_nkeys = 0;
    fx = sndFXStartEx(562, 0xff, 0xff, 0);
    wait_ms(150);
    CHECK(fx != ~0u && g_nkeys == 1, "efecto 562: %d arranque(s), muestra %d", g_nkeys, g_keys[0].smp);
    v = voice_of(g_keys[0].smp, &ch, &hz);
    if (v >= 0)
        check_rate("efecto", ch, hz, 0, dir(g_keys[0].smp)->count);
    wait_ms(1500);
    CHECK(!sndFXCheck(fx) || sndFXCheck(fx) == ~0u, "efecto terminado (sndFXCheck %lx)", sndFXCheck(fx));

    /* 2. bucle: sigue dentro del bucle despues de dar la vuelta y se apaga al soltarlo */
    g_nkeys = 0;
    fx = sndFXStartEx(241, 0xff, 0xff, 0);
    wait_ms(150);
    v = voice_of(241, &ch, &hz);
    CHECK(v >= 0, "efecto con bucle 241: voz %d", v);
    if (v >= 0) {
        uint32_t low = 0, turns = 0, p;
        check_rate("bucle", ch, hz, dir(241)->loop, dir(241)->end);
        for (i = 0; i < 90; i++) { /* 9 s */
            wait_ms(100);
            p = play_pos(ch);
            turns += p < low;
            low = p;
        }
        CHECK(turns >= 1 && low < dir(241)->end, "bucle: %lu vueltas en 9 s, posicion %lu de %lu", turns, low, dir(241)->end);
        dc_snd_probe(v, &s, &pos, &hz);
        CHECK(labs((long)(pos - low)) < 0.12f * hz || labs((long)(pos - low)) > (long)(dir(241)->end - 0.12f * hz),
              "bucle: posicion de MusyX %lu, del AICA %lu", pos, low);
        sndFXKeyOff(fx);
        wait_ms(400);
        CHECK(voice_of(241, &ch, &hz) < 0, "bucle: soltado");
    }

    /* 3. el nivel mas justo con su cancion mayor */
    level("/cd/L11.PAK");
    load_song(113, &arr);
    CHECK(arr && !dc_snd_stats.nofit, "nivel 11 + cancion 113 en RAM");

    /* 4. la cancion: mismas notas en los mismos tramos con video fluido y a tirones */
    for (pass = nfirst = 0; pass < 2; pass++) {
        uint32_t miss = dc_snd_stats.missing, frames, us;
        int same = 0;
        sndPushGroup(file[1], 114, 0x40000000, file[2], file[0]);
        wait_ms(100);
        g_hog = pass ? 100 : 0;
        g_nkeys = 0;
        dc_snd_stats.us = 0;
        frames = dc_snd_stats.frames;
        t0 = timer_ms_gettime64();
        seq = sndSeqPlayEx(114, 113, arr, NULL, 0);
        wait_ms(12000);
        t0 = timer_ms_gettime64() - t0;
        frames = dc_snd_stats.frames - frames;
        us = dc_snd_stats.us;
        g_hog = 0;
        CHECK(labs((long)(frames * 192 * 1000ull / 22047) - (long)t0) < 150, "cancion, pasada %d: %lu tramos en %lu ms, %d notas, %lu mudas, %lu us por cada 1/60 s",
              pass, frames, t0, g_nkeys, dc_snd_stats.missing - miss, us * 1000 / t0 / 60);
        CHECK(dc_snd_stats.missing == miss && g_nkeys > 8 && dc_snd_stats.resyncs < 2, "sin notas mudas, resincronizaciones %lu", dc_snd_stats.resyncs);
        for (i = 0; pass && i < (uint32_t)(g_nkeys < nfirst ? g_nkeys : nfirst); i++)
            same += g_keys[i].smp == first[i].smp && labs((long)(g_keys[i].frame - g_keys[0].frame - first[i].frame + first[0].frame)) <= 0;
        if (pass)
            CHECK(same == (int)i, "a tirones: %d de %lu notas en el mismo tramo", same, i);
        memcpy(first, g_keys, sizeof first);
        nfirst = g_nkeys;
        if (!pass) {
            sndSeqStop(seq);
            wait_ms(1500);
            sndPopGroup();
        }
    }

    /* 5. dos voces a la vez que la cancion: posicion, contenido del bufer y final */
    {
        const uint32_t *vd = (const uint32_t *)dc_data_table(2, NULL);
        uint32_t n = 0, late = 0, wrong = 0, ms;
        int a = -1, b = -1, probes = 0;
        for (i = 0; i < vd[0]; i++) {
            if (vd[2 + i * 2] > 66000 && vd[2 + i * 2] < 90000 && a < 0)
                a = i;
            else if (vd[2 + i * 2] > 100000 && vd[2 + i * 2] < 140000 && b < 0)
                b = i;
        }
        g_slow = 300; /* disco ocupado */
        st = sndStreamAlloc(a, 0x2af8, 0x80, 0x7f, 0x40, 0, 0, 0);
        fx = sndStreamAlloc(b, 0x2af8, 0x80, 0x7f, 0x40, 0, 0, 0);
        CHECK(st != ~0u && fx != ~0u && sndStreamAlloc(a, 0, 0x80, 0, 0, 0, 0, 0) == ~0u, "voces %d y %d, y no una tercera", a, b);
        while (voice_of(0x4001, &ch, &hz) < 0 && ++n < 200)
            wait_ms(16);
        t0 = timer_ms_gettime64();
        check_rate("voz", ch, hz, 0, 8192);
        while (sndStreamCheck(fx) && (ms = timer_ms_gettime64() - t0) < 20000) {
            uint32_t p = play_pos(ch), want, half;
            wait_ms(50);
            ms = timer_ms_gettime64() - t0;
            if (!sndStreamCheck(fx) || ms * 11 + 9000 > vd[2 + b * 2])
                continue;
            p = play_pos(ch);
            want = (timer_ms_gettime64() - t0) * hz / 1000; /* mas lo que tardo en llegar la clave, < 100 ms */
            late += ((p - want) & 8191) > 2200 && ((p - want) & 8191) < 7000;
            /* la mitad que suena tiene que ser la del disco */
            want += (p - want) & 8191;
            half = want / 4096;
            {
                DcRead r = { .file = "VOICE.BIN", .off = vd[1 + b * 2] + half * 2048, .len = 2048, .dst = g_file, .urgent = 1 };
                spu_memread(g_spu, 32 + 4096 + (half & 1) * 2048, 2048);
                read_wait(&r);
                wrong += memcmp(g_spu, g_file, 2048) != 0;
                probes++;
            }
        }
        ms = timer_ms_gettime64() - t0;
        CHECK(!late && !wrong && probes > 10 && !dc_snd_stats.starved, "voz %d: %d medidas, %lu fuera de sitio, %lu con otro contenido, %lu tarde",
              b, probes, late, wrong, dc_snd_stats.starved);
        CHECK(labs((long)ms - (long)(vd[2 + b * 2] / 11)) < 250, "voz %d: termina a los %lu ms, dura %lu", b, ms, vd[2 + b * 2] / 11);
        CHECK(!sndStreamCheck(st), "la otra tambien termino");
        g_slow = 0;
    }

    /* 6. parar todo */
    sndSeqStop(seq);
    sndSilence();
    streamExit();
    sndPopGroup();
    dc_snd_song_unload(-1);
    wait_ms(300);
    for (v = i = 0; i < 32; i++)
        v += dc_snd_probe(i, &s, &pos, &hz) >= 0;
    CHECK(v == 0, "al parar quedan %d canales", v);
    level("/cd/L03.PAK");
    printf("[sonido] escrituras %lu, notas %lu\n", dc_snd_stats.writes, dc_snd_stats.keyons);
    printf("[selftest] %s\n", g_bad ? "FALLO" : "OK");
    for (;;)
        dc_snd_wait();
}

void dc_sndtest(void)
{
    static uint8_t th[2][0x1b0] __attribute__((aligned(8)));
    static uint8_t st[2][0x4000] __attribute__((aligned(8)));
    g_bundle[0] = read_all("/cd/COMMON.BIN", 0, 0);
    g_bundle[1] = read_all("/cd/MENU.BIN", 0, 0);
    thd_create(1, reader, NULL);
    osCreateThread(th[0], 1, test, NULL, st[0] + 0x4000, 10);
    osCreateThread(th[1], 2, video, th[0], st[1] + 0x4000, 0x75);
    osStartThread(th[1]);
}
