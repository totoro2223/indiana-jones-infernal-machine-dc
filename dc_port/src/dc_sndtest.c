/* Autoprueba del sonido (DC_SND_TEST): datos reales del disco, un hilo de video como el del juego y
 * comprobaciones sobre los registros y la RAM del AICA. Nadie la escucha. */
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
extern uint32_t dc_snd_addr(int id), dc_snd_play_pos(int ch);

extern uint32_t last_rnd;
static int g_bad;
#define CHECK(c, ...) do { int ok_ = (c); printf("[sonido] %s ", ok_ ? "bien " : "FALLO"); printf(__VA_ARGS__); printf("\n"); g_bad += !ok_; } while (0)

/* --- Entorno del juego ---------------------------------------------------------------------------- */
static void *g_seq_buf; /* sitio fijo para las secuencias: con la arena reservada quedan pocos KB */
void *dc_sndtest_alloc(uint32_t size, uint16_t flags) { (void)flags; return g_seq_buf ? g_seq_buf : memalign(32, size); }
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
    uint64_t busy;
    osCreateMesgQueue(&g_vi, g_vi_buf, 1);
    osSetEventMesg(7, &g_vi, 0);
    osStartThread(arg);
    for (;;) {
        osRecvMesg(&g_vi, NULL, 1);
        for (busy = timer_ms_gettime64() + (g_hog ? rand() % g_hog : 0); timer_ms_gettime64() < busy;)
            ;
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

static int by_frame(const void *a, const void *b)
{
    const uint32_t *x = a, *y = b;
    return x[0] != y[0] ? (x[0] > y[0]) - (x[0] < y[0]) : (int)x[1] - (int)y[1];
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
    uint32_t p0 = dc_snd_play_pos(ch), p1;
    float got, sec;
    wait_ms(250);
    t1 = timer_us_gettime64();
    p1 = dc_snd_play_pos(ch);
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

static uint32_t sum_of(const uint8_t *p, uint32_t len)
{
    uint32_t h = 2166136261u;
    while (len--)
        h = (h ^ *p++) * 16777619u;
    return h;
}

static uint8_t g_smp[70000] __attribute__((aligned(32)));
/* Entrega un nivel como dc_data.c y, con todo ya puesto, compara la RAM del AICA con el disco. */
static void level(const char *file)
{
    static uint8_t head[8192] __attribute__((aligned(32)));
    static uint16_t want[400];
    static uint32_t sum[400];
    const uint32_t *h = (const uint32_t *)head;
    const uint16_t *ids = (const uint16_t *)(h + 12);
    uint32_t pos, wrong = 0, bytes = 0, tail = 0, big = 0, k;
    int n = 0, i, total;
    uint64_t t;
    file_t f = fs_open(file, O_RDONLY);
    fs_read(f, head, sizeof head);
    total = h[6] + h[7] + h[8] + h[9];
    for (i = 0; i < total; i++)
        if (i < (int)h[6] || i >= total - (int)h[9])
            want[n++] = ids[i];
    t = timer_us_gettime64();
    dc_snd_level_begin(want, n);
    printf("[sonido] dc_snd_level_begin: %lu us\n", (unsigned long)(timer_us_gettime64() - t));
    /* dos tramos: nuevas al principio, compartidas al final */
    for (i = h[6]; i < n; i++)
        tail += (dir(want[i])->size + 31) & ~31u;
    pos = h[4] + ((h[3] + 31) & ~31u);
    for (i = 0; i < n; i++) {
        uint32_t size = dir(want[i])->size;
        if (i == (int)h[6])
            pos = fs_total(f) - tail;
        if (size > sizeof g_smp) {
            CHECK(0, "muestra %d de %lu bytes", want[i], size);
            break;
        }
        fs_seek(f, pos, SEEK_SET);
        wrong += fs_read(f, g_smp, size) != (ssize_t)size;
        sum[i] = sum_of(g_smp, size);
        if (dc_snd_need(want[i]))
            dc_snd_put(want[i], g_smp, size);
        pos += (size + 31) & ~31u;
        bytes += size;
    }
    fs_close(f);
    for (i = 0; i < n; i++) {
        uint32_t size = dir(want[i])->size, at = dc_snd_addr(want[i]);
        if (at)
            spu_memread(g_smp, at, (size + 3) & ~3u);
        wrong += !at || sum_of(g_smp, size) != sum[i];
        for (k = i + 1; k < (uint32_t)n; k++) /* mismas sumas en todas: datos de mentira */
            big += sum[k] == sum[i];
    }
    CHECK(!wrong && !dc_snd_stats.nofit && big < 20, "%s: %d muestras, %lu KB; %lu distintas del disco, %lu iguales entre si, %lu sin sitio",
          file, n, bytes / 1024, wrong, big, dc_snd_stats.nofit);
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
    static const uint32_t raw[3] = { 63772, 64828, 18708 }, packed[3] = { 9613, 12916, 7310 };
    static struct { uint32_t frame; int smp; } first[KEYS];
    uint8_t *file[3];
    uint32_t fx, seq, st, len, t0, s, pos, i;
    int v, ch, nfirst, pass;
    float hz;
    void *arr;
    (void)arg;
    for (i = 0; i < 3; i++) {
        const uint8_t *src = dc_cart(file_at[i], len = packed[i]);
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
    fx = sndFXStartEx(762, 0xff, 0xff, 0);
    wait_ms(150);
    CHECK(fx != ~0u && g_nkeys == 1 && g_keys[0].smp == 562, "efecto 762: %d arranque(s), muestra %d", g_nkeys, g_keys[0].smp);
    v = voice_of(g_keys[0].smp, &ch, &hz);
    if (v >= 0)
        check_rate("efecto", ch, hz, 0, dir(g_keys[0].smp)->count);
    wait_ms(1500);
    CHECK(!sndFXCheck(fx) || sndFXCheck(fx) == ~0u, "efecto terminado (sndFXCheck %lx)", sndFXCheck(fx));

    /* 2. bucle: sigue dentro del bucle despues de dar la vuelta y se apaga al soltarlo */
    g_nkeys = 0;
    fx = sndFXStartEx(316, 0xff, 0xff, 0);
    wait_ms(150);
    v = voice_of(241, &ch, &hz);
    CHECK(v >= 0, "efecto con bucle 241: voz %d", v);
    if (v >= 0) {
        uint32_t low = 0, turns = 0, p;
        check_rate("bucle", ch, hz, dir(241)->loop, dir(241)->end);
        for (i = 0; i < 90; i++) { /* 9 s */
            wait_ms(100);
            p = dc_snd_play_pos(ch);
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

    /* las 139 canciones: ninguna se atasca ni pide muestras que no estan */
    {
        extern uint8_t g_audio_seq_group_map[139][2]; /* cancion, grupo */
        uint32_t miss = dc_snd_stats.missing, silent = 0, slow = 0, bad = 0;
        g_seq_buf = (void *)dc_data_table(7, &len); /* interfaz: aqui no se usa */
        for (i = 0; i < 139; i++) {
            const uint32_t *d = (const uint32_t *)dc_data_table(5, NULL) + i * 4;
            int song = g_audio_seq_group_map[i][0], group = g_audio_seq_group_map[i][1];
            uint32_t us;
            arr = d[2] <= len ? dc_snd_song_load(song, 0) : NULL;
            if (!arr) {
                bad++;
                continue;
            }
            sndPushGroup(file[1], group, 0x40000000, file[2], file[0]);
            g_nkeys = 0;
            dc_snd_stats.us = 0;
            seq = sndSeqPlayEx(group, song, arr, NULL, 0);
            wait_ms(400);
            us = dc_snd_stats.us;
            if (seq == ~0u || !g_nkeys || us > 60000)
                printf("DIAG cancion %d grupo %d: seq %lx, %d notas, %lu us\n", song, group, seq, g_nkeys, us);
            bad += seq == ~0u;
            silent += !g_nkeys;
            slow += us > 60000;
            sndSeqStop(seq);
            sndSilence();
            wait_ms(50);
            sndPopGroup();
            dc_snd_song_unload(song);
        }
        g_seq_buf = NULL;
        CHECK(!bad && !slow && dc_snd_stats.missing == miss && !dc_snd_stats.nofit, "139 canciones: %lu no arrancan, %lu atascadas, %lu notas mudas, %lu sin notas en 0,4 s",
              bad, slow, dc_snd_stats.missing - miss, silent);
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
        last_rnd = 1; /* hay macros con esperas y afinacion al azar */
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
        qsort(g_keys, g_nkeys, sizeof g_keys[0], by_frame); /* las de un acorde salen por numero de voz */
        for (i = 0; pass && i < (uint32_t)(g_nkeys < nfirst ? g_nkeys : nfirst); i++)
            same += g_keys[i].smp == first[i].smp && g_keys[i].frame - g_keys[0].frame == first[i].frame - first[0].frame;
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
        static DcRead load[16]; /* disco ocupado con una precarga de 1 MB */
        for (i = 0; i < 16; i++) {
            load[i] = (DcRead){ .file = "L05.PAK", .off = i * 65536, .len = 65536, .dst = g_smp };
            dc_read_async(&load[i]);
        }
        st = sndStreamAlloc(a, 0x2af8, 0x80, 0x7f, 0x40, 0, 0, 0);
        fx = sndStreamAlloc(b, 0x2af8, 0x80, 0x7f, 0x40, 0, 0, 0);
        CHECK(st != ~0u && fx != ~0u && sndStreamAlloc(a, 0, 0x80, 0, 0, 0, 0, 0) == ~0u, "voces %d y %d, y no una tercera", a, b);
        while (voice_of(0x4001, &ch, &hz) < 0 && ++n < 200)
            wait_ms(16);
        t0 = timer_ms_gettime64();
        wait_ms(100); /* la clave se calcula LEAD tramos antes de sonar */
        check_rate("voz", ch, hz, 0, 8192);
        while (sndStreamCheck(fx) && (ms = timer_ms_gettime64() - t0) < 20000) {
            uint32_t want, half;
            int32_t lag;
            wait_ms(50);
            ms = timer_ms_gettime64() - t0;
            if (!sndStreamCheck(fx) || ms * 11 + 9000 > vd[2 + b * 2])
                continue;
            want = (timer_ms_gettime64() - t0) * hz / 1000;
            lag = (want - dc_snd_play_pos(ch)) & 8191; /* suena algo despues de t0: LEAD tramos mas el sondeo */
            late += lag > 2000;
            /* la mitad que suena tiene que ser la del disco */
            half = (want - lag) / 4096;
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
        CHECK(load[0].done == 1 && load[15].done == 1, "la precarga termino");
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
    /* 7. del nivel mas justo al menu: las canciones del titulo desalojan el nivel, y al volver se pide otra vez */
    {
        extern int dc_snd_lost(void);
        void *b;
        free(arr);
        dc_snd_ctx(0);
        arr = dc_snd_song_load(0, 0);
        b = dc_snd_song_load(1, 0);
        CHECK(arr && b && dc_snd_lost() && !dc_snd_stats.nofit, "menu tras el nivel 11: secuencias %p %p, desalojado %d, %lu sin sitio", arr, b, dc_snd_lost(), dc_snd_stats.nofit);
        free(arr);
        free(b);
        dc_snd_song_unload(-1);
        dc_snd_ctx(1);
        level("/cd/L11.PAK");
        CHECK(!dc_snd_lost(), "de vuelta en el nivel");
    }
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
    CHECK(dc_data_init(), "dc_data_init");
    osCreateThread(th[0], 1, test, NULL, st[0] + 0x4000, 10);
    osCreateThread(th[1], 2, video, th[0], st[1] + 0x4000, 0x75);
    osStartThread(th[1]);
}
