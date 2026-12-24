/* Datos del disco: lo comun queda en RAM; de los niveles, el actual y el siguiente adelantado.
 *
 * El juego lee "del cartucho" (dc_cart). Al pedir un tramo de otro nivel, dc_data_want lo trae;
 * si es el siguiente, ya estaba en RAM. Las texturas y muestras de cada paquete se entregan a
 * dc_tex/dc_snd desde el hilo del juego (dc_data_poll). Formatos: tools/make_disc.py. */
#include <kos.h>
#include <malloc.h>
#include <string.h>

#include "dc_data.h"

#define LEVELS 17
#define TABLES 11
#define PAD32(n) (((n) + 31) & ~31u)
#define SECTOR(n) (((n) + 2047) & ~2047u)
#define ARENA (4300 * 1024) /* datos de dos niveles mas lo nuevo del siguiente (peor caso: make_disc.py) */
#define SLICE (128 * 1024)  /* tras esto se mira si hay algo mas urgente */
#define CHUNK (256 * 1024)  /* tramo de texturas y muestras que se lee de una vez */

/* --- Lector -------------------------------------------------------------------------- */
static mutex_t g_lock = MUTEX_INITIALIZER;
static condvar_t g_cond = COND_INITIALIZER;
static DcRead *g_queue, *g_reading;

static int read_file(const char *name, uint32_t off, uint32_t len, void *dst)
{
    static struct { char name[16]; file_t fd; } open_files[4];
    static int next;
    int i;
    for (i = 0; i < 4 && strcmp(open_files[i].name, name); i++)
        ;
    if (i == 4) { /* abrir cuesta leer el directorio: se guardan los ultimos */
        char path[24] = "/cd/";
        i = next++ & 3;
        if (open_files[i].name[0])
            fs_close(open_files[i].fd);
        strlcpy(open_files[i].name, name, sizeof open_files[i].name);
        strlcat(path, name, sizeof path);
        open_files[i].fd = fs_open(path, O_RDONLY);
        if (open_files[i].fd < 0) {
            open_files[i].name[0] = 0;
            return -1;
        }
    }
    if (fs_seek(open_files[i].fd, off, SEEK_SET) != (off_t)off || fs_read(open_files[i].fd, dst, len) != (ssize_t)len) {
        fs_close(open_files[i].fd); /* disco cambiado o tapa abierta: volver a abrir */
        open_files[i].name[0] = 0;
        return -1;
    }
    return 1;
}

/* Por tramos: una voz o una cancion se cuela entre dos tramos de la precarga. */
static void *reader(void *arg)
{
    (void)arg;
    mutex_lock(&g_lock);
    for (;;) {
        DcRead *r = g_queue, **p;
        uint32_t n;
        int ok;
        if (!r) {
            cond_wait(&g_cond, &g_lock);
            continue;
        }
        g_reading = r;
        mutex_unlock(&g_lock);
        n = r->len - r->got < SLICE ? r->len - r->got : SLICE;
        ok = read_file(r->file, r->off + r->got, n, (uint8_t *)r->dst + r->got);
        mutex_lock(&g_lock);
        g_reading = NULL;
        r->got += n;
        if (ok < 0)
            dbglog(DBG_ERROR, "[disco] fallo %s %lu+%lu\n", r->file, r->off, r->len);
        if (ok < 0 || r->got >= r->len) {
            for (p = &g_queue; *p != r; p = &(*p)->next)
                ;
            *p = r->next;
            r->done = ok; /* desde aqui r puede dejar de existir */
        }
    }
    return NULL;
}

void dc_read_async(DcRead *r)
{
    DcRead **p;
    r->done = r->got = 0;
    mutex_lock(&g_lock);
    for (p = &g_queue; *p && (*p)->urgent >= r->urgent; p = &(*p)->next)
        ;
    r->next = *p;
    *p = r;
    cond_signal(&g_cond);
    mutex_unlock(&g_lock);
}

/* 0 = el lector esta escribiendo en su destino ahora mismo: volver a intentarlo. */
static int read_cancel(DcRead *r)
{
    DcRead **p;
    int busy;
    mutex_lock(&g_lock);
    busy = g_reading == r;
    for (p = &g_queue; !busy && *p; p = &(*p)->next)
        if (*p == r) {
            *p = r->next;
            break;
        }
    mutex_unlock(&g_lock);
    return !busy;
}

/* --- Lo residente ---------------------------------------------------------------------- */
typedef struct { uint32_t cart, off, size; } Item;
typedef struct { uint8_t *base; Item *items; int n; } Bundle;
static Bundle g_common, g_menu;
static const uint8_t *g_table[TABLES];
static uint32_t g_table_size[TABLES];
static uint8_t *g_arena;

/* Lee un paquete IJCM. Lo que cierra COMMON (interfaz y muestras: tablas 7 y 4) va a la arena, y el
 * resto de la interfaz (tabla 8, cierra MENU) no se lee: dc_data_table da su posicion en el archivo. */
static int load_bundle(Bundle *b, const char *file)
{
    static uint8_t head[SECTOR(8 + 512 * 12)] __attribute__((aligned(32)));
    uint32_t n, i, first, keep, last;
    if (read_file(file, 0, sizeof head, head) < 0 || memcmp(head, "IJCM", 4))
        return 0;
    n = ((uint32_t *)head)[1];
    if (!n || n > 512)
        return 0;
    b->items = malloc(n * sizeof(Item));
    memcpy(b->items, head + 8, n * sizeof(Item));
    b->n = n;
    first = b->items[0].off & ~2047u;
    for (i = 0; i < n && b->items[i].cart != 0x80000007u && b->items[i].cart != 0x80000008u; i++)
        ;
    last = b->items[n - 1].off + PAD32(b->items[n - 1].size);
    keep = i < n ? b->items[i].off : last;
    b->base = memalign(32, keep - first);
    if (!b->base || read_file(file, first, keep - first, b->base) < 0)
        return 0;
    b->base -= first;
    if (i < n && b->items[i].cart == 0x80000007u && (last - keep > ARENA || read_file(file, keep, last - keep, g_arena) < 0))
        return 0;
    for (i = 0; i < n; i++) {
        Item *it = &b->items[i];
        uint32_t t = it->cart & 0xff;
        if (it->cart >> 31 && t < TABLES) {
            g_table[t] = t == 8 ? (const uint8_t *)it->off : it->off >= keep ? g_arena + (it->off - keep) : b->base + it->off;
            g_table_size[t] = it->size;
            it->size = 0; /* no es un tramo del cartucho */
        }
    }
    return 1;
}

__attribute__((weak)) const uint8_t *dc_data_table(int n, uint32_t *size) /* la prueba del render pone la suya */
{
    if (size)
        *size = g_table_size[n];
    return g_table[n];
}

/* --- Niveles --------------------------------------------------------------------------- */
typedef struct {
    int level;           /* -1 = vacio */
    int side;            /* extremo de la arena donde estan sus datos */
    uint8_t *data;       /* tramo de CART.BIN */
    uint32_t cart, size;
    uint8_t *assets;     /* principio de sus texturas y muestras, si se adelanto */
    uint32_t assets_len; /* bytes adelantados */
    uint32_t pos, end;   /* de las texturas y muestras en el .PAK */
    uint16_t *ids;
    int count[4], total; /* muestras nuevas, texturas nuevas, texturas y muestras compartidas */
    int state;           /* 1 leyendo cabecera, 2 datos, 3 datos listos */
    int preload;
    DcRead r;
    char file[8];
} Level;
static Level g_cur = { .level = -1 }, g_next = { .level = -1 };
static uint8_t g_head[2][8192] __attribute__((aligned(32)));

/* Entrega de texturas y muestras del nivel actual */
static struct {
    int item;
    uint32_t pos;
    struct { DcRead r; int first, last; uint32_t pos; int busy; } chunk[2];
    int turn, active;
} g_feed;
static int g_started;
static uint64_t g_wanted; /* cuando lo pidio el juego */

static const uint32_t *level_range(int n) { return (const uint32_t *)g_table[9] + n * 2; }

static int is_tex(const Level *l, int i) { return i >= l->count[0] && i < l->count[0] + l->count[1] + l->count[2]; }

/* {posicion, bytes} en TEX.DIR o SAMP.DIR */
static const uint32_t *item_dir(const Level *l, int i)
{
    int tex = is_tex(l, i);
    return (const uint32_t *)(g_table[!tex] + (tex ? 16 : 8) + l->ids[i] * 32);
}

static uint32_t item_size(const Level *l, int i) { return PAD32(item_dir(l, i)[1]); }

static int item_need(const Level *l, int i) { return is_tex(l, i) ? dc_tex_need(l->ids[i]) : dc_snd_need(l->ids[i]); }

static void item_put(const Level *l, int i, const void *data)
{
    (is_tex(l, i) ? dc_tex_put : dc_snd_put)(l->ids[i], data, item_dir(l, i)[1]);
}

static void level_start(int n, int preload, int side)
{
    Level *l = &g_next;
    memset(l, 0, sizeof *l);
    l->level = n;
    l->preload = preload;
    l->side = side;
    l->state = 1;
    snprintf(l->file, sizeof l->file, "L%02d.PAK", n);
    l->r = (DcRead){ .file = l->file, .len = sizeof g_head[0], .dst = g_head[side], .urgent = !preload };
    dc_read_async(&l->r);
}

/* Cabecera leida: repartir la arena y pedir los datos (y lo nuevo, si se adelanta). */
static void level_layout(Level *l)
{
    const uint32_t *h = (const uint32_t *)g_head[l->side];
    uint32_t body = h[4], room, len;
    int i;
    l->cart = h[2];
    l->size = h[3];
    for (i = 0; i < 4; i++)
        l->total += l->count[i] = h[6 + i];
    l->ids = (uint16_t *)(h + 12);
    if (memcmp(h, "IJPK", 4) || 48 + l->total * 2 > (int)sizeof g_head[0])
        arch_panic("paquete de nivel incorrecto");
    l->pos = body + PAD32(l->size);
    room = ARENA - (g_cur.level >= 0 ? PAD32(g_cur.size) : 0);
    len = PAD32(l->size);
    if (l->preload) { /* solo objetos enteros */
        uint32_t end = l->pos;
        /* lo que comparte con el nivel anterior solo hace falta si no se viene de el */
        int n = l->level && g_cur.level == l->level - 1 ? l->count[0] + l->count[1] : l->total;
        for (i = 0; i < n && end + item_size(l, i) - body <= room; i++)
            end += item_size(l, i);
        l->assets_len = end - l->pos;
        len = end - body;
    }
    /* Los datos tocan su extremo; lo adelantado queda hacia el centro y se suelta al empezar el nivel.
     * En el extremo alto el archivo se lee en dos partes. */
    l->data = l->side ? g_arena + ARENA - PAD32(l->size) : g_arena;
    l->assets = l->side ? l->data - l->assets_len : l->data + PAD32(l->size);
    l->r = (DcRead){ .file = l->file, .off = body, .dst = l->data, .len = l->side ? PAD32(l->size) : len, .urgent = !l->preload };
    dc_read_async(&l->r);
    l->state = l->side && l->assets_len ? 2 : 3;
}

static void level_step(Level *l)
{
    if (l->level < 0 || !l->r.done || l->state == 4)
        return;
    if (l->r.done < 0) { /* error de lectura: insistir (disco sucio, tapa abierta) */
        dc_read_async(&l->r);
        return;
    }
    if (l->state == 1) {
        level_layout(l);
    } else if (l->state == 2) {
        l->r = (DcRead){ .file = l->file, .off = l->pos, .len = l->assets_len, .dst = l->assets, .urgent = !l->preload };
        dc_read_async(&l->r);
        l->state = 3;
    } else {
        l->state = 4;
    }
}

static void feed_begin(void)
{
    Level *l = &g_cur;
    int n_snd = l->count[0] + l->count[3], tex = l->count[0], i;
    uint16_t *snd = malloc((n_snd + 1) * 2);
    memcpy(snd, l->ids, l->count[0] * 2);
    for (i = 0; i < l->count[3]; i++)
        snd[l->count[0] + i] = l->ids[l->total - l->count[3] + i];
    dc_tex_level_begin(l->ids + tex, l->count[1] + l->count[2]);
    dc_snd_level_begin(snd, n_snd);
    free(snd);
    memset(&g_feed, 0, sizeof g_feed);
    g_feed.pos = l->pos;
    g_feed.active = 1;
}

/* Entrega lo que haya en RAM y pide lo que falte; 1 al terminar. */
static int feed_step(void)
{
    Level *l = &g_cur;
    int k;
    for (k = 0; k < 2; k++) { /* en orden de lectura */
        int c = (g_feed.turn + k) & 1, i;
        uint32_t pos;
        if (!g_feed.chunk[c].busy)
            continue;
        if (!g_feed.chunk[c].r.done)
            break;
        if (g_feed.chunk[c].r.done < 0) {
            dc_read_async(&g_feed.chunk[c].r);
            break;
        }
        pos = g_feed.chunk[c].pos;
        for (i = g_feed.chunk[c].first; i < g_feed.chunk[c].last; i++) {
            if (item_need(l, i))
                item_put(l, i, (uint8_t *)g_feed.chunk[c].r.dst + (pos - g_feed.chunk[c].pos));
            pos += item_size(l, i);
        }
        g_feed.chunk[c].busy = 0;
    }
    while (g_feed.item < l->total) {
        int c = g_feed.chunk[g_feed.turn].busy ? g_feed.turn ^ 1 : g_feed.turn, last;
        uint32_t size = item_size(l, g_feed.item), end;
        if (g_feed.pos + size <= l->pos + l->assets_len) { /* adelantado */
            if (item_need(l, g_feed.item))
                item_put(l, g_feed.item, l->assets + (g_feed.pos - l->pos));
        } else if (item_need(l, g_feed.item)) {
            uint32_t keep;
            if (g_feed.chunk[c].busy)
                return 0;
            /* seguir mientras quepa; los huecos cortos se leen, son mas baratos que un salto */
            end = keep = g_feed.pos;
            last = g_feed.item;
            for (k = g_feed.item; k < l->total; k++) {
                end += item_size(l, k);
                if (end - g_feed.pos > CHUNK || end - keep > 65536)
                    break;
                if (item_need(l, k)) {
                    keep = end;
                    last = k + 1;
                }
            }
            /* lo adelantado va primero en el orden, asi que su sitio ya esta libre */
            g_feed.chunk[c].r = (DcRead){ .file = l->file, .off = g_feed.pos, .len = keep - g_feed.pos,
                .dst = (l->side ? g_arena : l->assets) + c * CHUNK, .urgent = 1 };
            g_feed.chunk[c].first = g_feed.item;
            g_feed.chunk[c].last = last;
            g_feed.chunk[c].pos = g_feed.pos;
            g_feed.chunk[c].busy = 1;
            if (!g_feed.chunk[c ^ 1].busy)
                g_feed.turn = c;
            dc_read_async(&g_feed.chunk[c].r);
            g_feed.item = last;
            g_feed.pos = keep;
            continue;
        }
        g_feed.item++;
        g_feed.pos += size;
    }
    return !g_feed.chunk[0].busy && !g_feed.chunk[1].busy;
}

const uint8_t *dc_cart(uint32_t off, uint32_t len)
{
    const Bundle *b[2] = { &g_common, &g_menu };
    int k, i;
    if (g_cur.level >= 0 && !g_feed.active && off >= g_cur.cart && off + len <= g_cur.cart + PAD32(g_cur.size))
        return g_cur.data + (off - g_cur.cart);
    for (k = 0; k < 2; k++) {
        const Item *it = b[k]->items;
        for (i = 0; i < b[k]->n; i++) /* las lecturas del juego redondean a 16 */
            if (off - it[i].cart < it[i].size && off + len - it[i].cart <= PAD32(it[i].size))
                return b[k]->base + it[i].off + (off - it[i].cart);
    }
    return NULL;
}

static int level_of(uint32_t off)
{
    int n;
    for (n = 0; n < LEVELS; n++)
        if (off - level_range(n)[0] < PAD32(level_range(n)[1]))
            return n;
    return -1;
}

static void level_want(int n)
{
    if (g_cur.level == n || !g_started)
        return;
    if (!g_wanted)
        g_wanted = timer_ms_gettime64();
    if (g_next.level == n) {
        if (g_next.state != 4)
            return;
        g_cur = g_next;
        g_next.level = -1;
        feed_begin();
        return;
    }
    if (g_feed.active || (g_next.level >= 0 && !read_cancel(&g_next.r)))
        return; /* se reintenta en la proxima vuelta */
    g_cur.level = -1; /* un salto: el nivel anterior ya no hace falta */
    level_start(n, 0, 0);
}

/* El nivel que probablemente se pida despues: el que sigue o, en las demos, la demo siguiente. */
static int next_level(void)
{
    extern uint8_t engine_game_table[9], title_timeout_flag;
    extern uint32_t g_engine_attract_cycle_offset, engine_game_count;
    int n = g_cur.level + 1;
    if (title_timeout_flag)
        n = engine_game_count < 2 ? engine_game_table[(g_engine_attract_cycle_offset + engine_game_count + 1) % 9] : 0;
    return n < LEVELS && n != g_cur.level ? n : -1;
}

int dc_data_want(uint32_t off)
{
    int n = level_of(off);
    if (n < 0)
        return 0;
    level_want(n);
    return 1;
}

/* "Select Level" mira 10 bytes de cada uno de los 17 niveles (92_niveles.patch): con dc_peek se lee del paquete solo
 * el tramo pedido, sin cambiar de nivel (cargarlos enteros eran 22 s). Las lecturas llegan de una en una. */
int dc_peek;

int dc_data_peek(uint32_t off, uint32_t len, void *dst)
{
    static DcRead r;
    static uint32_t head[8] __attribute__((aligned(32)));
    static uint8_t *buf;
    static char file[8];
    static int state;
    int n = dc_peek ? level_of(off) : -1;
    if (n < 0)
        return -1;
    if (!state) { /* la cabecera dice donde esta el tramo: h[2] en CART.BIN, h[4] en el archivo */
        snprintf(file, sizeof file, "L%02d.PAK", n);
        r = (DcRead){ .file = file, .len = sizeof head, .dst = head, .urgent = 1 };
        dc_read_async(&r);
        state = 1;
    }
    if (!r.done)
        return 0;
    if (r.done < 0) {
        dc_read_async(&r);
        return 0;
    }
    if (state == 1) {
        if (!(buf = memalign(32, PAD32(len))))
            arch_panic("sin memoria para mirar un nivel");
        r = (DcRead){ .file = file, .off = head[4] + (off - head[2]), .len = len, .dst = buf, .urgent = 1 };
        dc_read_async(&r);
        state = 2;
        return 0;
    }
    memcpy(dst, buf, len);
    free(buf);
    state = 0;
    return 1;
}

static int g_refeed;
void dc_data_refeed(void) { g_refeed = 1; }

void dc_data_poll(void)
{
    if (!g_started)
        return;
    level_step(&g_next);
    if (g_refeed && g_cur.level >= 0 && !g_feed.active && (g_next.level < 0 || read_cancel(&g_next.r))) {
        g_next.level = -1; /* la entrega usa su sitio en la arena */
        g_refeed = 0;
        g_wanted = timer_ms_gettime64();
        feed_begin();
    }
    if (g_feed.active) {
        if (!feed_step())
            return;
        g_feed.active = 0;
        g_cur.assets_len = 0;
        printf("[disco] nivel %d listo; el juego espero %lu ms\n", g_cur.level, (unsigned long)(timer_ms_gettime64() - g_wanted));
        g_wanted = 0;
    }
    if (g_cur.level >= 0 && g_next.level < 0 && next_level() >= 0)
        level_start(next_level(), 1, !g_cur.side);
}

int dc_data_init(void)
{
    g_arena = memalign(32, ARENA);
    if (!g_arena || !load_bundle(&g_common, "COMMON.BIN") || !load_bundle(&g_menu, "MENU.BIN"))
        return 0;
    thd_create(1, reader, NULL);
    return 1;
}

/* Con sonido y render ya iniciados: las tablas 4 y 7 dejan libre la arena. */
void dc_data_start(void)
{
    g_table[4] = g_table[7] = NULL;
    g_started = 1;
    level_start(0, 1, 0); /* partida nueva */
}

/* --- Lo que el juego descomprime en marcha sigue en big-endian ---------------------------- */
void dc_swap16(void *data, uint32_t bytes)
{
    uint16_t *p = data, *end = p + bytes / 2;
    for (; p < end; p++)
        *p = __builtin_bswap16(*p);
}

static void swap32(uint32_t *p, int n)
{
    for (; n--; p++)
        *p = __builtin_bswap32(*p);
}

/* SithThing: los mismos campos que swap_sith_thing_one (pc_port/src/loader/pc_asset_endian.c). */
void dc_swap_thing(void *thing)
{
    typedef struct { uint16_t off; uint8_t size, n; } Field;
    static const Field all[] = {
        { 0x000, 4, 1 }, { 0x00A, 2, 2 }, { 0x010, 2, 1 }, { 0x014, 4, 1 }, { 0x024, 4, 27 }, { 0x094, 4, 2 },
        { 0x0A0, 4, 3 }, { 0x0B0, 4, 1 }, { 0x0B4, 2, 2 }, { 0x0BC, 2, 2 }, { 0x0C0, 4, 1 }, { 0x0C4, 2, 3 },
        { 0x0CC, 4, 14 }, { 0x174, 4, 30 }, { 0x1F4, 4, 2 }, { 0 } };
    static const Field weapon[] = { { 0x104, 4, 9 }, { 0x128, 2, 1 }, { 0x12C, 4, 3 }, { 0 } };
    static const Field explosion[] = { { 0x104, 2, 2 }, { 0x108, 4, 17 }, { 0x14C, 2, 18 }, { 0 } };
    static const Field particle[] = { { 0x104, 4, 7 }, { 0x124, 4, 5 }, { 0 } };
    static const Field sprite[] = { { 0x104, 4, 1 }, { 0x110, 4, 10 }, { 0 } };
    static const Field other[] = { { 0x104, 4, 13 }, { 0x138, 2, 4 }, { 0x140, 4, 3 }, { 0x14C, 2, 2 },
        { 0x150, 4, 1 }, { 0x156, 2, 1 }, { 0x15C, 4, 5 }, { 0 } };
    uint8_t *t = thing;
    const Field *parts[2] = { all, t[4] == 3 ? weapon : t[4] == 6 ? explosion : t[4] == 11 ? particle : t[4] == 13 ? sprite : other };
    const Field *f;
    int k;
    for (k = 0; k < 2; k++)
        for (f = parts[k]; f->size; f++)
            if (f->size == 4)
                swap32((uint32_t *)(t + f->off), f->n);
            else
                dc_swap16(t + f->off, f->n * 2);
}
