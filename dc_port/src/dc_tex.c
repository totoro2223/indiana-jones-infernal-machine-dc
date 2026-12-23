/* Texturas en VRAM: las de nivel llegan hechas de TEX.BIN; las demas (HUD, letras, fondos
 * JPEG, capturas) se convierten de su formato de N64 y viven en una cache. */
#include <kos.h>
#include <string.h>

#include "dc_data.h"
#include "dc_gfx.h"

#pragma weak dc_data_table /* hasta que este dc_data.c */

typedef struct { uint32_t off, size, pvr, flags; uint16_t w, h, nw, nh; uint32_t w0, w1; } Dir;

static const Dir *g_dir;
static uint32_t g_ndir;
static pvr_ptr_t *g_lvl; /* por id */

#define WAYS 4
#define SETS 64
static struct Rt { uint32_t hash; pvr_ptr_t ptr; uint32_t frame; DcTex t; } g_rt[SETS][WAYS];
static uint32_t g_frame = 4;

static int log2sz(uint32_t n) { int l = 0; while ((8u << l) < n) l++; return l; }

static int dir_ready(void)
{
    if (!g_dir) {
        uint32_t size;
        if (!dc_data_table) return 0;
        const uint32_t *h = (const uint32_t *)dc_data_table(0, &size);
        if (!h || h[0] != DC_TEX_TAG || 16 + h[1] * sizeof(Dir) > size) return 0;
        g_lvl = calloc(h[1], sizeof *g_lvl);
        if (!g_lvl) return 0;
        g_ndir = h[1];
        g_dir = (const Dir *)(h + 4);
    }
    return 1;
}

void dc_tex_level_begin(const uint16_t *ids, int n)
{
    static uint8_t keep[8192 / 8];
    if (!dir_ready()) return;
    memset(keep, 0, sizeof keep);
    for (int i = 0; i < n; i++) keep[(ids[i] & 8191) >> 3] |= 1 << (ids[i] & 7);
    pvr_wait_render_done();
    for (uint32_t i = 0; i < g_ndir; i++)
        if (g_lvl[i] && !(keep[i >> 3] & (1 << (i & 7)))) {
            pvr_mem_free(g_lvl[i]);
            g_lvl[i] = NULL;
        }
}

int dc_tex_need(int id)
{
    return dir_ready() && (uint32_t)id < g_ndir && g_dir[id].size && !g_lvl[id];
}

/* Suelta la textura de cache que lleva mas tiempo sin usarse; nunca las del fotograma que
 * se esta dibujando ni las del que se esta viendo. */
static int evict(void)
{
    struct Rt *old = NULL;
    for (int i = 0; i < SETS * WAYS; i++) {
        struct Rt *r = &g_rt[i / WAYS][i % WAYS];
        if (r->ptr && g_frame - r->frame > 2 && (!old || r->frame < old->frame)) old = r;
    }
    if (!old) return 0;
    pvr_mem_free(old->ptr);
    old->ptr = NULL;
    old->hash = 0;
    return 1;
}

static pvr_ptr_t vram(uint32_t size)
{
    pvr_ptr_t p;
    while (!(p = pvr_mem_malloc(size)))
        if (!evict()) return NULL;
    return p;
}

void dc_tex_put(int id, const void *data, uint32_t size)
{
    if (!dc_tex_need(id)) return;
    if (!(g_lvl[id] = vram((size + 31) & ~31))) {
        printf("[tex] sin VRAM para %d (%lu)\n", id, (unsigned long)size);
        return;
    }
    pvr_txr_load(data, g_lvl[id], (size + 31) & ~31);
}

int dc_tex_level(int id, DcTex *out)
{
    const Dir *d;
    if (!g_dir || (uint32_t)id >= g_ndir || !g_lvl[id]) return 0;
    d = &g_dir[id];
    out->mode3 = d->pvr | to_pvr_txr_ptr(g_lvl[id]);
    out->us = log2sz(d->w);
    out->vs = log2sz(d->h);
    out->alpha = d->flags & 3;
    out->su = 1.0f / d->nw;
    out->sv = 1.0f / d->nh;
    return 1;
}

/* --- cache de texturas convertidas ------------------------------------------------- */
void dc_tex_frame(void) { g_frame++; }

static uint32_t mix(uint32_t h, uint32_t v) { h = (h ^ v) * 0x9E3779B1u; return h ^ (h >> 15); }

/* Las direcciones se reutilizan: hay que mirar el contenido. En las grandes, una palabra por
 * linea de cache.
 * ponytail: un cambio que esquive esas palabras no se ve; si pasa, mirar todas. */
static uint32_t hash_mem(uint32_t h, const uint8_t *p, uint32_t n)
{
    const uint32_t *w = (const uint32_t *)((uint32_t)p & ~3), *e = w + (n + 3) / 4;
    int step = n > 512 ? 8 : 1;
    for (; w < e; w += step) h = mix(h, *w);
    return h;
}

static uint32_t hash_tile(uint32_t h, const DcTile *t)
{
    h = mix(h, t->w | t->h << 16);
    h = mix(h, t->row | t->fmt << 16 | t->siz << 20 | t->swap << 24 | t->ia16 << 25);
    h = hash_mem(mix(h, (uint32_t)t->texels), t->texels, t->row * t->h);
    return t->pal ? hash_mem(h, t->pal, t->siz ? 512 : 32) : h;
}

/* Una fila a ARGB8888. */
static void decode_row(const DcTile *t, int y, uint32_t *out)
{
    const uint8_t *p = t->texels + y * t->row;
    int x, sw = t->swap && (y & 1) ? (t->siz == 3 ? 8 : 4) : 0;
#define GREY(i, a) ((uint32_t)(a) << 24 | (i) * 0x010101u)
    for (x = 0; x < t->w; x++) {
        uint32_t v, c;
        switch (t->siz) {
        case 0: v = p[(x >> 1) ^ sw]; v = x & 1 ? v & 15 : v >> 4; break;
        case 1: v = p[x ^ sw]; break;
        case 2: v = p[(x * 2) ^ sw] << 8 | p[(x * 2 + 1) ^ sw]; break;
        default: { const uint8_t *q = p + ((x * 4) ^ sw); v = q[3] << 24 | q[0] << 16 | q[1] << 8 | q[2]; }
        }
        if (t->siz == 3) { out[x] = v; continue; }
        if (t->fmt == 2) { /* CI */
            v = t->pal[v * 2] << 8 | t->pal[v * 2 + 1];
            if (t->ia16) { out[x] = GREY(v >> 8, v & 255); continue; }
        }
        if (t->fmt == 2 || t->fmt == 0) {
            c = (v & 0xF800) << 8 | (v & 0x07C0) << 5 | (v & 0x003E) << 2;
            out[x] = c | (c >> 5 & 0x070707) | (v & 1 ? 0xFF000000u : 0);
        } else if (t->fmt == 3) { /* IA */
            if (t->siz == 0) { c = (v >> 1) * 0x49 >> 1; out[x] = GREY(c, v & 1 ? 255 : 0); }
            else if (t->siz == 1) out[x] = GREY((v >> 4) * 17, (v & 15) * 17);
            else out[x] = GREY(v >> 8, v & 255);
        } else { /* I */
            if (t->siz == 0) v *= 17;
            out[x] = GREY(v, v);
        }
    }
}

static uint32_t spread(uint32_t v) /* intercala ceros entre los bits */
{
    v = (v | v << 4) & 0x0F0F;
    v = (v | v << 2) & 0x3333;
    return (v | v << 1) & 0x5555;
}

int dc_tex_runtime(const DcTile *t, const DcTile *alpha, DcTex *out)
{
    static uint32_t row[1024], arow[1024];
    uint32_t h = hash_tile(0x1234, t), bin;
    struct Rt *set, *r, *v;
    int us, vs, pw, ph, x, y, sq;
    volatile uint16_t *dst;

    if (alpha) h = hash_tile(h, alpha);
    if (!h) h = 1;
    set = g_rt[h % SETS];
    for (r = set; r < set + WAYS; r++)
        if (r->hash == h) {
            r->frame = g_frame;
            *out = r->t;
            return 1;
        }
    us = log2sz(t->w); vs = log2sz(t->h);
    if (us > 7 || vs > 7) return 0;
    pw = 8 << us; ph = 8 << vs;
    for (v = set, r = set + 1; r < set + WAYS; r++) /* via libre o la mas vieja */
        if (v->ptr && (!r->ptr || r->frame < v->frame)) v = r;
    if (v->ptr) {
        if (g_frame - v->frame <= 2) return 0;
        pvr_mem_free(v->ptr);
        v->ptr = NULL;
        v->hash = 0;
    }
    if (!(v->ptr = vram(pw * ph * 2))) return 0;

    /* 1555 si el alfa es de un bit; si no, 4444 */
    bin = !alpha && ((t->fmt == 0 && t->siz == 2) || (t->fmt == 2 && !t->ia16));
    /* Por el area de 32 bits no: las texturas van en la de 64. Escritura directa sin cache,
     * porque las colas de almacenamiento estan ocupadas con la lista opaca. */
    dst = (volatile uint16_t *)((uint32_t)v->ptr | 0xA0000000u);
    sq = us < vs ? us + 3 : vs + 3;
    for (y = 0; y < ph; y++) {
        uint32_t ty = spread(y & ((1 << sq) - 1)) | (uint32_t)(y >> sq) << (2 * sq);
        if (y < t->h) { /* el relleno repite el ultimo texel */
            decode_row(t, y, row);
            if (alpha) {
                decode_row(alpha, y < alpha->h ? y : alpha->h - 1, arow);
                for (x = 0; x < t->w; x++)
                    row[x] = (row[x] & 0xFFFFFF) | (arow[x < alpha->w ? x : alpha->w - 1] & 0xFF000000u);
            }
            for (x = 0; x < pw; x++) {
                uint32_t c = row[x < t->w ? x : t->w - 1];
                arow[x] = bin ? (c >> 16 & 0x8000) | (c >> 9 & 0x7C00) | (c >> 6 & 0x3E0) | (c >> 3 & 0x1F)
                              : (c >> 16 & 0xF000) | (c >> 12 & 0xF00) | (c >> 8 & 0xF0) | (c >> 4 & 0xF);
            }
        }
        for (x = 0; x < pw; x++)
            dst[ty | spread(x & ((1 << sq) - 1)) << 1 | (uint32_t)(x >> sq) << (2 * sq)] = arow[x];
    }
    dc_gfx_stats.tex_uploads++;
    v->hash = h;
    v->frame = g_frame;
    v->t.mode3 = to_pvr_txr_ptr(v->ptr) | (bin ? PVR_PIXEL_MODE_ARGB1555 : PVR_PIXEL_MODE_ARGB4444) << 27;
    v->t.us = us; v->t.vs = vs;
    v->t.alpha = bin ? 1 : 2;
    v->t.su = 1.0f / pw;
    v->t.sv = 1.0f / ph;
    *out = v->t;
    return 1;
}
