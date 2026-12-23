#include "dc_save.h"

#include <dc/maple.h>
#include <dc/maple/controller.h>
#include <dc/vmu_fb.h>
#include <dc/vmu_pkg.h>
#include <dc/vmufs.h>
#include <kos/mutex.h>
#include <kos/sem.h>
#include <kos/thread.h>
#include <stdlib.h>
#include <string.h>

/* La zlib de KOS, con prefijo: el juego trae la suya, vieja y con otra memoria (CMakeLists.txt). */
#define deflateInit2_ dcz_deflateInit2_
#define deflate dcz_deflate
#define deflateEnd dcz_deflateEnd
#define inflateInit_ dcz_inflateInit_
#define inflate dcz_inflate
#define inflateEnd dcz_inflateEnd
#include <zlib/zlib.h>

#include "dc_ui.h"
#include "pc_worldsnap.h"

#define EEP_SIZE 512
#define FILE_SIZE (EEP_SIZE + 4) /* detras, las opciones de imagen (dc_ui.c) */
#define EEP_SETTLE_MS 250 /* el juego escribe dos copias seguidas: una sola pasada a la tarjeta */

static const char *g_eep_name = "INDY_SAVE", *g_quick_name = "INDY_QUICK";
static mutex_t g_mu = MUTEX_INITIALIZER; /* protege lo que comparten el juego y el hilo */
static semaphore_t g_work = SEM_INITIALIZER(0);

static uint8_t g_eep[FILE_SIZE] __attribute__((aligned(4)));
static int g_eep_loaded, g_eep_dirty;
static uint8_t *g_raw; /* instantanea a la espera de comprimirse */
static uint32_t g_raw_len;
static uint8_t *g_quick; /* la ultima, comprimida (zlib) */
static uint32_t g_quick_len;
static volatile int g_writing;

/* Sombrero, 8x8, ampliado a los 32x32 del icono. */
static const uint8_t kHat[8] = { 0x00, 0x18, 0x3c, 0x3c, 0x3c, 0xff, 0x7e, 0x00 };

static maple_device_t *card(void) { return maple_enum_type(0, MAPLE_FUNC_MEMCARD); }

/* 0 = escrito, 1 = sin tarjeta, 2 = no entra o fallo */
static int card_write(const char *name, const char *what, const void *data, int len)
{
    maple_device_t *dev = card();
    vmu_pkg_t pkg = { .icon_cnt = 1 };
    uint8_t icon[512], *file = NULL;
    int size = 0, x, y, rc = 2;

    if (!dev)
        return 1;
    snprintf(pkg.desc_short, sizeof(pkg.desc_short), "%s", what);
    snprintf(pkg.desc_long, sizeof(pkg.desc_long), "Infernal Machine");
    snprintf(pkg.app_id, sizeof(pkg.app_id), "IJIM");
    pkg.icon_pal[0] = 0xf320;
    pkg.icon_pal[1] = 0xfa62;
    pkg.icon_pal[2] = 0xf100; /* la cinta */
    for (y = 0; y < 32; y++)
        for (x = 0; x < 32; x += 2) {
            uint8_t on = (kHat[y / 4] >> (7 - x / 4)) & 1;
            if (on && y / 4 == 4)
                on = 2;
            icon[y * 16 + x / 2] = on * 0x11;
        }
    pkg.icon_data = icon;
    pkg.eyecatch_type = VMUPKG_EC_NONE;
    pkg.data = data;
    pkg.data_len = len;
    if (vmu_pkg_build(&pkg, &file, &size) == 0) {
        vmu_printf("SAVING...\nDO NOT\nREMOVE");
        if (vmufs_write(dev, name, file, size, VMUFS_OVERWRITE) == 0)
            rc = 0;
        vmu_printf(rc ? "NOT SAVED" : "GAME SAVED");
        printf("[vmu] %s: %d bloques, %s (libres %d)\n", name, (size + 511) / 512,
               rc ? "FALLO" : "bien", vmufs_free_blocks(dev));
    }
    free(file);
    return rc;
}

/* Contenido del archivo en memoria nueva, o NULL. */
static uint8_t *card_read(const char *name, uint32_t *len)
{
    maple_device_t *dev = card();
    void *file = NULL;
    int size = 0;
    vmu_pkg_t pkg;
    uint8_t *out = NULL;

    if (!dev || vmufs_read(dev, name, &file, &size) < 0)
        return NULL;
    if (vmu_pkg_parse(file, size, &pkg) == 0 && pkg.data_len > 0 && (out = malloc(pkg.data_len))) {
        memcpy(out, pkg.data, pkg.data_len);
        *len = pkg.data_len;
    }
    free(file);
    return out;
}

static void write_quick(void)
{
    uint8_t *raw, *z;
    uint32_t raw_len;
    uint32_t z_len = 0;
    int rc = Z_MEM_ERROR;
    z_stream s = { 0 };

    mutex_lock(&g_mu);
    raw = g_raw;
    raw_len = g_raw_len;
    g_raw = NULL;
    mutex_unlock(&g_mu);
    if (!raw)
        return;
    /* Memoria justa: ventana de 8 KB, y se comprime sobre la propia instantanea. Lo escrito nunca pasa de lo
     * ya leido (avail_out); si no comprimiera, falla en vez de pisar lo que falta. */
    z = realloc(raw, raw_len); /* crecia al doble: se devuelve lo que sobra */
    if (z) raw = z;
    z = raw;
    if (deflateInit2(&s, 6, Z_DEFLATED, 13, 6, Z_DEFAULT_STRATEGY) == Z_OK) {
        uint8_t head[2048]; /* el principio se lee de una copia: hace el primer hueco */
        uint8_t *in = raw, *end = raw + raw_len;
        uint32_t n = raw_len < sizeof head ? raw_len : sizeof head;
        memcpy(head, raw, n);
        s.next_in = head; s.next_out = z;
        do {
            in += n;
            s.avail_in = n; s.avail_out = in - s.next_out;
            if (n && s.next_in != head) s.avail_out -= n; /* lo que se va a leer aun no es hueco */
            rc = deflate(&s, n ? Z_NO_FLUSH : Z_FINISH);
            in -= s.avail_in;
            s.next_in = in;
            n = end - in < 4096 ? end - in : 4096;
        } while (rc == Z_OK);
        z_len = s.total_out;
        deflateEnd(&s);
    }
    if (rc != Z_STREAM_END) {
        printf("[quick] zlib %d con %lu bytes, monton %lu KB\n", rc, (unsigned long)raw_len,
               (0x8cff0000u - (unsigned long)sbrk(0)) / 1024);
        free(raw);
        pc_savestate_post_result(1, "Quick save failed: out of memory");
        return;
    }
    raw = realloc(z, z_len);
    if (raw) z = raw;
    printf("[quick] %lu bytes, comprimido %lu\n", (unsigned long)raw_len, (unsigned long)z_len);
    /* z solo la libera este hilo o dc_save_forget, que espera a que termine */
    mutex_lock(&g_mu);
    free(g_quick);
    g_quick = z;
    g_quick_len = z_len;
    mutex_unlock(&g_mu);
    rc = card_write(g_quick_name, "INDY QUICK SAVE", z, z_len);
    if (rc)
        pc_savestate_post_result(1, rc == 1 ? "Quick save kept until power off: no VMU"
                                            : "Quick save kept until power off: VMU full");
}

static void *writer(void *arg)
{
    uint8_t copy[FILE_SIZE];
    (void)arg;
    for (;;) {
        sem_wait(&g_work);
        g_writing = 1;
        write_quick();
        if (g_eep_dirty) {
            thd_sleep(EEP_SETTLE_MS);
            mutex_lock(&g_mu);
            g_eep_dirty = 0;
            memcpy(copy, g_eep, FILE_SIZE);
            mutex_unlock(&g_mu);
            card_write(g_eep_name, "INDY SAVE", copy, FILE_SIZE);
        }
        g_writing = 0;
    }
    return NULL;
}

void dc_save_init(void) { thd_create(1, writer, NULL); }

int dc_save_busy(void)
{
    int busy;
    mutex_lock(&g_mu);
    busy = g_raw || g_eep_dirty || g_writing || sem_count(&g_work) > 0;
    mutex_unlock(&g_mu);
    return busy;
}

void dc_save_forget(void)
{
    while (dc_save_busy())
        thd_sleep(10);
    mutex_lock(&g_mu);
    free(g_quick);
    g_quick = NULL;
    g_eep_loaded = 0;
    mutex_unlock(&g_mu);
}

/* --- EEPROM: sustituye a libultra/io/conteep{probe,longread,longwrite}.c ------------ */

static void eep_load(void)
{
    uint32_t len = 0;
    uint8_t *data;
    if (g_eep_loaded)
        return;
    g_eep_loaded = 1;
    memset(g_eep, 0, FILE_SIZE); /* el juego la ve sin formato y la formatea */
    data = card_read(g_eep_name, &len);
    if (data && (len == EEP_SIZE || len == FILE_SIZE))
        memcpy(g_eep, data, len);
    free(data);
    dc_opt_load(*(uint32_t *)(g_eep + EEP_SIZE));
}

void dc_save_options(void)
{
    uint32_t v = dc_opt_value();
    mutex_lock(&g_mu);
    if (*(uint32_t *)(g_eep + EEP_SIZE) == v) { mutex_unlock(&g_mu); return; }
    *(uint32_t *)(g_eep + EEP_SIZE) = v;
    g_eep_dirty = 1;
    mutex_unlock(&g_mu);
    sem_signal(&g_work);
}

int32_t osEepromProbe(void *mq) { (void)mq; return 1; /* 4 Kbit */ }

int32_t osEepromLongRead(void *mq, uint8_t block, uint8_t *dst, int len)
{
    (void)mq;
    if (len < 0 || block * 8 + len > EEP_SIZE)
        return -1;
    eep_load();
    memcpy(dst, g_eep + block * 8, len);
    return 0;
}

int32_t osEepromLongWrite(void *mq, uint8_t block, const uint8_t *src, int len)
{
    int changed;
    (void)mq;
    if (len < 0 || block * 8 + len > EEP_SIZE)
        return -1;
    eep_load();
    mutex_lock(&g_mu);
    changed = memcmp(g_eep + block * 8, src, len) != 0;
    if (changed) {
        memcpy(g_eep + block * 8, src, len);
        g_eep_dirty = 1;
    }
    mutex_unlock(&g_mu);
    if (changed)
        sem_signal(&g_work);
    return 0;
}

/* --- Guardado rapido ---------------------------------------------------------------- */

int dc_quicksave_store(const uint8_t *data, uint32_t len)
{
    uint8_t *old;
    mutex_lock(&g_mu);
    old = g_raw;
    g_raw = (uint8_t *)data;
    g_raw_len = len;
    mutex_unlock(&g_mu);
    free(old);
    sem_signal(&g_work);
    return 0;
}

static int inflate_read(void *cookie, char *buf, int n)
{
    z_stream *z = cookie;
    int rc;
    z->next_out = (Bytef *)buf;
    z->avail_out = n;
    rc = inflate(z, Z_NO_FLUSH);
    if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR)
        return -1;
    return n - z->avail_out;
}

static int inflate_close(void *cookie)
{
    inflateEnd(cookie);
    free(cookie);
    return 0;
}

/* Lee la instantanea descomprimiendola al vuelo. */
FILE *dc_quicksave_open(void)
{
    z_stream *z;
    FILE *f;
    while (dc_save_busy()) /* una recien pedida primero termina de guardarse */
        thd_sleep(5);
    if (!g_quick)
        g_quick = card_read(g_quick_name, &g_quick_len);
    if (!g_quick || !(z = calloc(1, sizeof(*z))))
        return NULL;
    z->next_in = g_quick;
    z->avail_in = g_quick_len;
    if (inflateInit(z) != Z_OK) {
        free(z);
        return NULL;
    }
    f = funopen(z, inflate_read, NULL, NULL, inflate_close);
    if (!f)
        inflate_close(z);
    return f;
}

extern int dc_start_level;
void dc_next_level(void);

void dc_save_poll(void)
{
    static uint32_t was;
    maple_device_t *dev = maple_enum_type(0, MAPLE_FUNC_CONTROLLER);
    cont_state_t *st = dev ? maple_dev_status(dev) : NULL;
    uint32_t now = 0, hit;
    char err[96] = "";
    int rc = 0;

    if (st && st->ltrig > 128 && st->rtrig > 128)
        now = st->buttons & (CONT_START | CONT_DPAD_DOWN | CONT_DPAD_RIGHT | CONT_DPAD_UP);
    hit = now & ~was;
    was = now;
    if (hit & CONT_START)
        rc = pc_worldsnap_request_save("vmu", 0, err, sizeof(err));
    else if (hit & CONT_DPAD_DOWN)
        rc = pc_worldsnap_request_load("vmu", 0, err, sizeof(err));
    else if (hit & CONT_DPAD_UP)
        dc_ui_menu_open = 1;
    else if ((hit & CONT_DPAD_RIGHT) && dc_start_level >= 0 && pc_worldsnap_in_gameplay())
        dc_next_level(); /* solo en pruebas */
    if (rc)
        pc_savestate_post_result(1, err);
}

/* Avisos de pc_worldsnap.c */
void pc_savestate_post_result(int is_error, const char *msg)
{
    printf("[quick] %s%s\n", is_error ? "error: " : "", msg);
    dc_ui_notice(!is_error ? (strncmp(msg, "Saved", 5) ? "QUICK LOAD OK" : "QUICK SAVE OK")
                 : pc_worldsnap_in_gameplay() ? "QUICK SAVE/LOAD FAILED" : "ONLY WHILE PLAYING");
    if (is_error)
        vmu_printf("%.40s", msg);
}
void pc_savestate_notify_post_load(void) {}

const char *pc_worldsnap_level_name(uint32_t level)
{
    static char name[12];
    snprintf(name, sizeof(name), "Level %lu", (unsigned long)level + 1);
    return name;
}

/* --- Prueba: con nombres propios, para no tocar partidas ----------------------------- */

#define CHECK(c) do { if (!(c)) { printf("[selftest] FALLO %s:%d %s\n", __FILE__, __LINE__, #c); goto out; } } while (0)

int dc_save_selftest(void)
{
    enum { N = 60000 };
    const char *eep_name = g_eep_name, *quick_name = g_quick_name;
    uint8_t *a = malloc(N), *b = malloc(N), eep[248], back[248];
    FILE *f = NULL;
    int i, pass, ok = 0;
    uint8_t *dup;

    g_eep_name = "INDY_TEST_E";
    g_quick_name = "INDY_TEST_Q";
    CHECK(a && b);
    CHECK(card());
    for (i = 0; i < N; i++)
        a[i] = (i % 508) < 40 ? rand() : i / 508;
    for (i = 0; i < 248; i++)
        eep[i] = i ^ 0x5a;
    CHECK(osEepromLongWrite(0, 1, eep, 248) == 0);
    CHECK(osEepromLongWrite(0, 32, eep, 248) == 0);
    CHECK(osEepromLongWrite(0, 60, eep, 248) == -1); /* se sale del chip */
    CHECK((dup = malloc(N)));
    memcpy(dup, a, N);
    CHECK(dc_quicksave_store(dup, N) == 0);
    for (pass = 0; pass < 2; pass++) { /* 0: desde la RAM; 1: desde la tarjeta */
        CHECK((f = dc_quicksave_open()));
        memset(b, 0, N);
        CHECK(fread(b, 1, N, f) == N && fgetc(f) == EOF && !memcmp(a, b, N));
        fclose(f);
        f = NULL;
        CHECK(osEepromLongRead(0, 32, back, 248) == 0 && !memcmp(eep, back, 248));
        dc_save_forget();
    }
    ok = 1;
out:
    if (f)
        fclose(f);
    dc_save_forget();
    if (card()) {
        vmufs_delete(card(), g_eep_name);
        vmufs_delete(card(), g_quick_name);
    }
    g_eep_name = eep_name;
    g_quick_name = quick_name;
    free(a);
    free(b);
    return ok;
}
