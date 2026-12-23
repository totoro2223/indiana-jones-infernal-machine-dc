#include "dc_shadow.h"
#include <dc/fmath.h>
#include <dc/matrix.h>
#include <dc/pvr.h>
#include <math.h>
#include <string.h>

#define MAXC 6
#define N 64
#define CELLS 1024
/* Las reglas de TRX (batcher.c, M_SetupSoftLight): su caja mide 1024 y aqui 1, asi que valen sus numeros. */
#define FAR_D 3.0f       /* lo mas que llega la sombra; se apaga por el camino */
#define FIXED_FADE 1.125f /* con la luz de la sala, sin una propia cerca */
#define MIN_FADE 0.25f
#define MIN_DIST 1.0f    /* una luz pegada no hincha la sombra mas que esto */
#define BEHIND -0.25f
#define EASE 0.15f       /* cuanto anda por cuadro hacia la luz nueva */
#define MIN_DROP 0.6f    /* ninguna luz la tumba mas */
#define STR_MIN 0.7f     /* luz al final de su alcance ... pegada */
#define STR_MAX 0.95f
#define NO_LIGHT 0.3f
#define GRAZE0 0.25f     /* una pared a lo largo de la luz no la recibe estirada */
#define GRAZE1 0.6f
#define REACH 0.8f       /* alcance de las luces del juego y hasta donde alumbran enteras (entry_light_blend_update) */
#define FULL 0.25f
#define SPLIT 0.7f       /* cara mas honda que esto: se parte, que el PVR no sabe deformar por dentro */

typedef struct { uint32_t cmd; float x, y, z, u, v; uint32_t argb, oargb; } V;

int dc_shadow_on = 1, dc_shadow_live, dc_shadow_kind;

static struct Caster {
    float pos[3], dir[3], half, alpha;
    float dist, idist, fade, ifade;        /* a la luz, y lo que tarda en apagarse; en lados de la caja */
    uint32_t lo, hi;                /* piezas del modelo: direcciones de sus descriptores */
    matrix_t m __attribute__((aligned(32))); /* (x, y, w, 1) de pantalla -> u, v, d */
    float sign;
    uint64_t row[N];
    int used;                       /* se pinto algo */
} cast[MAXC];
static int ncast;
struct DcView dc_view;
#define view dc_view

typedef struct { float u, v, d; uint32_t out; float pu, pv, pad[2]; } S; /* pu, pv: ya abiertas desde la luz */
static S sv[MAXC][32] __attribute__((aligned(32)));
static uint32_t done;               /* por personaje: los 32 vertices ya estan en sv */
#define ALL 0x80000000u             /* y este lote ya se miro con todos */
static uint32_t hit;                /* por personaje: este lote de vertices puede tocar su caja */
static V cells[CELLS] __attribute__((aligned(32)));
static int ncells, hdr_at;
static uint32_t hdr[MAXC][8];

/* --- lado del juego ------------------------------------------------------------------------ */
struct DcGlow dc_glow[24];
int dc_nglow;
void dc_bump_lights(const void *e, int n)
{
    dc_nglow = n < 0 ? 0 : n > 24 ? 24 : n;
    memcpy(dc_glow, e, dc_nglow * sizeof dc_glow[0]);
}

typedef struct { float d[3], str, idist, fade; } Light;
static struct { uint32_t id; int seen; Light l; } memo[MAXC * 2]; /* la luz cambia de a poco, sin saltos */
static int stamp;

static void add(const float pos[3], const Light *g, float half, float alpha, uint32_t parts, int nparts, int slot)
{
    struct Caster *c = &cast[ncast++];
    uint32_t id = parts + slot;
    float l;
    Light *o;
    int i, m = 0, fresh;
    for (i = 0; i < MAXC * 2; i++) {
        if (memo[i].id == id) { m = i; break; }
        if (memo[i].seen < memo[m].seen) m = i;
    }
    fresh = memo[m].id != id || stamp - memo[m].seen > 15;
    memo[m].id = id; memo[m].seen = stamp;
    o = &memo[m].l;
    if (fresh) { *o = *g; o->str *= EASE; } /* la nueva entra apenas */
    else {
        for (i = 0; i < 3; i++) o->d[i] += (g->d[i] - o->d[i]) * EASE;
        o->str += (g->str - o->str) * EASE;
        o->fade += (g->fade - o->fade) * EASE;
        o->idist += (g->idist - o->idist) * EASE;
    }
    l = fipr_magnitude_sqr(o->d[0], o->d[1], o->d[2], 0);
    if (l < 1e-4f) { memcpy(o->d, g->d, sizeof o->d); l = 1; }
    l = frsqrt(l);
    for (i = 0; i < 3; i++) { c->pos[i] = pos[i]; c->dir[i] = o->d[i] * l; }
    c->idist = o->idist + 1e-6f; c->dist = 1 / c->idist;
    c->fade = o->fade; c->ifade = 1 / o->fade;
    c->half = half; c->alpha = alpha * o->str; c->lo = parts; c->hi = parts + nparts * 0x84;
}

/* room: hacia la luz de la sala y su distancia (0 = en paralelo), por si no hay otra cerca; o NULL. max: cuantas luces. */
int dc_shadow_thing(const float pos[3], float half, const float room[4], int max, float alpha, uint32_t parts, int nparts)
{
    struct { Light l; float d2; } g[2];
    float box = 0.5f / half, h, k;
    int i, j, n = 0;
    if (!dc_shadow_on || ncast + max > MAXC || half <= 0 || !nparts) return 0;
    for (i = 0; i < dc_nglow; i++) { /* las mas cercanas */
        const float *p = dc_glow[i].pos;
        float d[3] = { pos[0] - p[0], pos[1] - p[1], pos[2] - p[2] }, d2 = fipr_magnitude_sqr(d[0], d[1], d[2], 0);
        if (d2 < 1e-6f || d2 > REACH * REACH) continue;
        if (n == max) { if (g[n - 1].d2 <= d2) continue; j = n - 1; } else j = n++;
        for (; j > 0 && g[j - 1].d2 > d2; j--) g[j] = g[j - 1];
        k = frsqrt(d2); h = d2 * k;
        g[j].d2 = d2;
        for (int m = 0; m < 3; m++) g[j].l.d[m] = d[m] * k;
        k = (REACH - h) * (1 / (REACH - FULL)); if (k > 1) k = 1;
        g[j].l.str = STR_MIN + (STR_MAX - STR_MIN) * k;
        g[j].l.idist = h * box > MIN_DIST ? 1 / (h * box) : 1 / MIN_DIST;
        k = (REACH - h) * box;
        g[j].l.fade = k < MIN_FADE ? MIN_FADE : k > FAR_D ? FAR_D : k;
    }
    if (!n) {
        float d[3] = { 0.35f, 0.25f, -1 };
        n = 1;
        if (room) for (i = 0; i < 3; i++) d[i] = -room[i];
        k = fipr_magnitude_sqr(d[0], d[1], d[2], 0);
        if (k < 1e-6f) { d[2] = -1; k = 1; }
        k = frsqrt(k);
        for (i = 0; i < 3; i++) g[0].l.d[i] = d[i] * k;
        g[0].l.str = STR_MIN + (STR_MAX - STR_MIN) * NO_LIGHT;
        g[0].l.fade = FIXED_FADE;
        k = room ? room[3] * box : 0;
        g[0].l.idist = k <= 0 ? 0 : k < MIN_DIST ? 1 / MIN_DIST : k > FAR_D ? 1 / FAR_D : 1 / k;
    }
    for (i = 0; i < n; i++) {
        float *d = g[i].l.d;
        if (d[2] > -MIN_DROP) {
            d[2] = -MIN_DROP;
            k = frsqrt(fipr_magnitude_sqr(d[0], d[1], d[2], 0));
            for (j = 0; j < 3; j++) d[j] *= k;
        }
        add(pos, &g[i].l, half, alpha, parts, nparts, i);
    }
    return 1;
}

void dc_shadow_view(int seg, const float *v, const float *proj)
{
    memcpy(view.v, v, sizeof view.v);
    view.p0 = proj[0]; view.p5 = proj[5]; view.seg = seg;
}

int dc_shadow_of(uint32_t desc)
{
    int i;
    for (i = 0; i < ncast; i++) if (desc >= cast[i].lo && desc < cast[i].hi) return i + 1;
    return 0;
}

/* --- lado del dibujador --------------------------------------------------------------------- */
void dc_shadow_begin(void)
{
    int i;
    dc_shadow_live = dc_shadow_kind = 0;
    ncells = 0; hdr_at = -1; done = 0;
    for (i = 0; i < ncast; i++) { memset(cast[i].row, 0, sizeof cast[i].row); cast[i].used = 0; }
}

/* De (x*w, y*w, w, 1) en pixeles a la caja de la luz: u, v de 0 a 1; d = 0 en el centro del personaje. */
static void setup(struct Caster *c, const float vp[8], float rx, float ry)
{
    float ce[3], L[3], U[3], W[3], kx, ky, tx = vp[4] * rx, ty = vp[5] * ry, s, len, g, k;
    const float *m = view.v;
    int i;
    /* la vista del juego lleva una escala; w sale en 1/256 de sus unidades */
    g = sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
    if (g < 1e-6f) return;
    s = 0.5f / (c->half * 256 * g); k = 1 / g;
    for (i = 0; i < 3; i++) {
        ce[i] = m[i * 3] * c->pos[0] + m[i * 3 + 1] * c->pos[1] + m[i * 3 + 2] * c->pos[2] + m[9 + i];
        ce[i] *= 256;
        L[i] = m[i * 3] * c->dir[0] + m[i * 3 + 1] * c->dir[1] + m[i * 3 + 2] * c->dir[2]; L[i] *= k;
        W[i] = m[i * 3] * k; /* el eje x del mundo: fijo, la silueta no gira con la camara */
    }
    len = W[0] * L[0] + W[1] * L[1] + W[2] * L[2];
    for (i = 0; i < 3; i++) U[i] = W[i] - len * L[i];
    len = 1 / sqrtf(U[0] * U[0] + U[1] * U[1] + U[2] * U[2]);
    for (i = 0; i < 3; i++) U[i] *= len;
    kx = 1 / (vp[0] * rx * view.p0); ky = 1 / (vp[1] * ry * view.p5);
    c->sign = kx * ky > 0 ? 1 : -1;
    W[0] = (L[1] * U[2] - L[2] * U[1]) * c->sign;
    W[1] = (L[2] * U[0] - L[0] * U[2]) * c->sign;
    W[2] = (L[0] * U[1] - L[1] * U[0]) * c->sign;
#define ROW(r, A, off) do { \
        c->m[0][r] = A[0] * kx * s; c->m[1][r] = A[1] * ky * s; \
        c->m[2][r] = (A[2] - tx * A[0] * kx - ty * A[1] * ky) * s; \
        c->m[3][r] = off - (A[0] * ce[0] + A[1] * ce[1] + A[2] * ce[2]) * s; } while (0)
    ROW(0, U, 0.5f); ROW(1, W, 0.5f); ROW(2, L, 0);
#undef ROW
    c->m[0][3] = c->m[1][3] = c->m[2][3] = 0; c->m[3][3] = 1;
}

void dc_shadow_tag(uint32_t w1, const float vp[8], float rx, float ry)
{
    int i;
    if (w1 & 0x100) {
        dc_shadow_kind = 0;
        dc_shadow_live = ncast && (int)(w1 & 255) == view.seg;
        if (dc_shadow_live) for (i = 0; i < ncast; i++) setup(&cast[i], vp, rx, ry);
    } else dc_shadow_kind = w1 <= (uint32_t)ncast ? w1 : 0;
}

/* La sombra crece al alejarse de la luz (hasta 3 veces); y que le falta al punto para estar en la caja: 6 bits. */
static inline void open_up(const struct Caster *c, S *o)
{
    float k = c->dist + o->d, l = c->dist * (1 / 3.0f), u, v;
    k = frsqrt(k > l ? k : l);
    k = c->dist * k * k;
    o->pu = u = 0.5f + (o->u - 0.5f) * k; o->pv = v = 0.5f + (o->v - 0.5f) * k;
    o->out = (u < 0) | (u > 1) << 1 | (v < 0) << 2 | (v > 1) << 3 | (o->d < BEHIND) << 4 | (o->d > c->fade) << 5;
}

static void load(int c)
{
    mat_load((const matrix_t *)&cast[c].m);
}

static void verts(int c, const DcVtx *v)
{
    uint32_t all = 63;
    int i;
    load(c);
    for (i = 0; i < 32; i++) {
        float x = v[i].x, y = v[i].y, z = v[i].w, w = 1;
        mat_trans_nodiv(x, y, z, w);
        sv[c][i].u = x; sv[c][i].v = y; sv[c][i].d = z;
        open_up(&cast[c], &sv[c][i]);
        all &= sv[c][i].out;
    }
    done |= 1u << c;
    if (!all) hit |= 1u << c;
}

void dc_shadow_dirty(void) { done = 0; }

/* Casi ningun lote toca la caja: primero sin abrirla desde la luz, contra lo mas ancha que llega a ser. */
static int far_off(int c, const DcVtx *v)
{
    const struct Caster *k = &cast[c];
    float h = 0.5f * (1 + k->fade * k->idist), lo = 0.5f - h, hi = 0.5f + h, f = k->fade;
    uint32_t all = 63;
    int i;
    load(c);
    for (i = 0; i < 32; i++) {
        float x = v[i].x, y = v[i].y, z = v[i].w, w = 1;
        mat_trans_nodiv(x, y, z, w);
        if (x >= lo) { all &= ~1u; if (x <= hi) all &= ~2u; }
        else all &= ~2u;
        if (y >= lo) { all &= ~4u; if (y <= hi) all &= ~8u; }
        else all &= ~8u;
        if (z >= BEHIND) { all &= ~16u; if (z <= f) all &= ~32u; }
        else all &= ~32u;
        if (!all) return 0;
    }
    return 1;
}

int dc_shadow_batch(const DcVtx *v)
{
    int c;
    if (!(done & ALL))
        for (hit = 0, c = 0, done = ALL; c < ncast; c++)
            if (!far_off(c, v)) verts(c, v);
    return hit != 0;
}

/* Silueta: cada fila que toca el triangulo, de borde a borde. Coordenadas en 1/65536 de punto. */
static void fill(struct Caster *c, const float (*e)[2])
{
    static int lft[N], rgt[N];
    float top = e[0][1], bot = top;
    int i, y, a, b;
    for (i = 1; i < 3; i++) { if (e[i][1] < top) top = e[i][1]; if (e[i][1] > bot) bot = e[i][1]; }
    a = (int)top; b = (int)bot;
    for (y = a; y <= b; y++) { lft[y] = N << 16; rgt[y] = 0; }
#define SPAN(y, p, q) do { int p_ = (p), q_ = (q), t_; if (p_ > q_) { t_ = p_; p_ = q_; q_ = t_; } \
        if (p_ < lft[y]) lft[y] = p_; if (q_ > rgt[y]) rgt[y] = q_; } while (0)
    for (i = 0; i < 3; i++) {
        const float *p = e[i], *q = e[i == 2 ? 0 : i + 1], *t;
        int y1, x, k;
        if (p[1] > q[1]) { t = p; p = q; q = t; }
        y = (int)p[1]; y1 = (int)q[1];
        x = (int)(p[0] * 65536);
        if (y < y1) {
            float f = (q[0] - p[0]) / (q[1] - p[1]);
            int n = (int)((p[0] + (y + 1 - p[1]) * f) * 65536);
            k = (int)(f * 65536);
            for (;; n += k) { SPAN(y, x, n); x = n; if (++y >= y1) break; }
        }
        SPAN(y1, x, (int)(q[0] * 65536));
    }
#undef SPAN
    if (a < 1) a = 1;
    if (b > N - 2) b = N - 2;
    for (y = a; y <= b; y++) {
        int l = lft[y] >> 16, r = rgt[y] >> 16;
        if (l < 1) l = 1;
        if (r > N - 2) r = N - 2;
        if (r >= l) c->row[y] |= (~0ull >> (63 - (r - l))) << l;
    }
    c->used = 1;
}

static void header(int c)
{
    if (hdr_at == c) return;
    hdr_at = c;
    cells[ncells].cmd = 0; cells[ncells++].oargb = c; /* la cabecera de verdad, al final */
}

#define BIAS 1.004f /* por delante de la cara, que partida ya no da la misma z; el relieve queda en medio */
static inline void put(const struct Caster *c, float x, float y, float z, const S *s, float str, int last)
{
    V *o = &cells[ncells++];
    float a = 1 - s->d * c->ifade;
    a = a <= 0 ? 0 : a >= 1 ? str : a * str;
    o->cmd = last ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
    o->x = x; o->y = y; o->z = z * BIAS; o->u = s->pu; o->v = s->pv; o->argb = (uint32_t)(int)(a * 255) << 24; o->oargb = 0;
}

/* Cuanta sombra toma una cara segun lo que mira a la luz (en la caja la luz va por d). */
static float graze(const struct Caster *c, const S *a, const S *b, const S *e)
{
    float x1 = b->u - a->u, y1 = b->v - a->v, z1 = b->d - a->d, x2 = e->u - a->u, y2 = e->v - a->v, z2 = e->d - a->d;
    float nx = y1 * z2 - z1 * y2, ny = z1 * x2 - x1 * z2, nz = x1 * y2 - y1 * x2, l = fipr_magnitude_sqr(nx, ny, nz, 0);
    if (l <= 0) return 0;
    l = (fabsf(nz) * frsqrt(l) - GRAZE0) * (1 / (GRAZE1 - GRAZE0));
    return l <= 0 ? 0 : (l > 1 ? 1 : l) * c->alpha;
}

typedef struct { float x, y, w; S s; } P; /* x*w, y*w, w: todo va en linea recta por la cara */

static void split(int c, const P *a, const P *b, const P *d, float str, float zk, int depth)
{
    const P *q[3] = { a, b, d };
    float lo = a->s.d, hi = lo;
    int i;
    if ((a->s.out & b->s.out & d->s.out) || ncells > CELLS - 4) return;
    for (i = 1; i < 3; i++) { if (q[i]->s.d < lo) lo = q[i]->s.d; if (q[i]->s.d > hi) hi = q[i]->s.d; }
    if (depth && hi - lo > SPLIT) {
        P m[3];
        for (i = 0; i < 3; i++) {
            const P *e = q[i], *f = q[i == 2 ? 0 : i + 1];
            m[i].x = (e->x + f->x) * 0.5f; m[i].y = (e->y + f->y) * 0.5f; m[i].w = (e->w + f->w) * 0.5f;
            m[i].s.u = (e->s.u + f->s.u) * 0.5f; m[i].s.v = (e->s.v + f->s.v) * 0.5f; m[i].s.d = (e->s.d + f->s.d) * 0.5f;
            open_up(&cast[c], &m[i].s);
        }
        split(c, a, &m[0], &m[2], str, zk, depth - 1);
        split(c, &m[0], b, &m[1], str, zk, depth - 1);
        split(c, &m[2], &m[1], d, str, zk, depth - 1);
        split(c, &m[0], &m[1], &m[2], str, zk, depth - 1);
        return;
    }
    header(c);
    for (i = 0; i < 3; i++) {
        float iw = 1 / q[i]->w;
        put(&cast[c], q[i]->x * iw, q[i]->y * iw, iw * zk, &q[i]->s, str, i == 2);
    }
}

void dc_shadow_tri(const DcVtx *v, const uint8_t k[4], int n, float zk)
{
    static const uint8_t ord[2][4] = { { 0, 1, 2 }, { 1, 0, 2, 3 } };
    int c, i;
    if (dc_shadow_kind) {
        for (c = dc_shadow_kind - 1; c < ncast && cast[c].lo == cast[dc_shadow_kind - 1].lo; c++) { /* una silueta por luz */
            if (!(done >> c & 1)) verts(c, v);
            for (i = 0; i + 2 < n; i++) {
                const S *a = &sv[c][k[0]], *b = &sv[c][k[i + 1]], *d = &sv[c][k[i + 2]];
                /* la mitad que mira a la luz ya da el contorno; nada sale de la caja (lo asegura half) */
                if ((b->pu - a->pu) * (d->pv - a->pv) - (b->pv - a->pv) * (d->pu - a->pu) >= 0 || ((a->out | b->out | d->out) & 15)) continue;
                float e[3][2] = { { a->pu * N, a->pv * N }, { b->pu * N, b->pv * N }, { d->pu * N, d->pv * N } };
                fill(&cast[c], (const float (*)[2])e);
            }
        }
        return;
    }
    for (c = 0; c < ncast; c++) {
        const S *s = sv[c], *a = &s[k[0]], *b = &s[k[1]], *d = &s[k[2]];
        uint32_t all = 63;
        float area, scr, str, lo, hi;
        if (!(hit >> c & 1)) continue;
        for (i = 0; i < n; i++) all &= s[k[i]].out;
        if (all || ncells > CELLS - 6) continue;
        area = (b->u - a->u) * (d->v - a->v) - (b->v - a->v) * (d->u - a->u);
        scr = (v[k[1]].sx - v[k[0]].sx) * (v[k[2]].sy - v[k[0]].sy) - (v[k[1]].sy - v[k[0]].sy) * (v[k[2]].sx - v[k[0]].sx);
        if (area * scr <= 0 || (str = graze(&cast[c], a, b, d)) <= 0) continue; /* la luz le da por detras o de canto */
        lo = hi = a->d;
        for (i = 1; i < n; i++) { float z = s[k[i]].d; if (z < lo) lo = z; if (z > hi) hi = z; }
        if (hi - lo > SPLIT) {
            P p[4];
            for (i = 0; i < n; i++) { const DcVtx *q = &v[k[i]]; p[i].x = q->x; p[i].y = q->y; p[i].w = q->w; p[i].s = s[k[i]]; }
            for (i = 0; i + 2 < n; i++) split(c, &p[0], &p[i + 1], &p[i + 2], str, zk, 3);
            continue;
        }
        header(c);
        for (i = 0; i < n; i++) {
            int j = k[ord[n - 3][i]];
            put(&cast[c], v[j].sx, v[j].sy, v[j].iw * zk, &s[j], str, i == n - 1);
        }
    }
}

/* Lo mismo con un poligono que ya paso por el recorte cercano. */
void dc_shadow_poly(const float (*p)[3], int n, float zk)
{
    P q[6];
    int c, i;
    if (dc_shadow_kind || n > 6) return; /* ponytail: una pieza de personaje pegada a la camara no hace silueta */
    for (c = 0; c < ncast; c++) {
        uint32_t all = 63;
        float area = 0, scr = 0, str;
        load(c);
        for (i = 0; i < n; i++) {
            float x = p[i][0], y = p[i][1], z = p[i][2], w = 1;
            q[i].x = x; q[i].y = y; q[i].w = z;
            mat_trans_nodiv(x, y, z, w);
            q[i].s.u = x; q[i].s.v = y; q[i].s.d = z;
            open_up(&cast[c], &q[i].s);
            all &= q[i].s.out;
        }
        if (all) continue;
        for (i = 0; i < n; i++) {
            int j = i == n - 1 ? 0 : i + 1;
            area += q[i].s.u * q[j].s.v - q[j].s.u * q[i].s.v;
            scr += (p[i][0] * p[j][1] - p[j][0] * p[i][1]) / (p[i][2] * p[j][2]);
        }
        if (area * scr <= 0 || (str = graze(&cast[c], &q[0].s, &q[1].s, &q[2].s)) <= 0) continue;
        for (i = 0; i + 2 < n; i++) split(c, &q[0], &q[i + 1], &q[i + 2], str, zk, 3);
    }
}

/* --- la textura ------------------------------------------------------------------------------- */
/* Suma de 3x3 bits en cada punto, 64 a la vez: cuatro planos con la cuenta de 0 a 9. */
static void soften(const uint64_t *r, int y, uint64_t pl[4])
{
    uint64_t lo[3], hi[3], a, b, t, t2, c;
    int i;
    for (i = 0; i < 3; i++) { /* cada fila: izquierda + centro + derecha */
        uint64_t m = r[y + i - 1], l = m << 1, q = m >> 1;
        lo[i] = m ^ l ^ q; hi[i] = (m & l) | (q & (m ^ l));
    }
    pl[0] = lo[0] ^ lo[1] ^ lo[2];
    c = (lo[0] & lo[1]) | (lo[2] & (lo[0] ^ lo[1]));
    a = hi[0] ^ hi[1]; b = hi[0] & hi[1];
    t = a ^ hi[2]; t2 = a & hi[2];        /* hi[0]+hi[1]+hi[2] = t + 2*(b|t2) */
    b |= t2;
    pl[1] = t ^ c; c &= t;
    pl[2] = b ^ c; pl[3] = b & c;
}

static void upload(const struct Caster *c, pvr_ptr_t tex)
{
    static const uint16_t lv[16] = { 0x0000, 0x2000, 0x3000, 0x5000, 0x7000, 0x8000, 0xA000, 0xC000, 0xD000, 0xF000,
                                     0xF000, 0xF000, 0xF000, 0xF000, 0xF000, 0xF000 };
    static uint16_t line[N] __attribute__((aligned(32)));
    int x, y;
    for (y = 0; y < N; y++) {
        uint64_t p[4] = { 0, 0, 0, 0 };
        if (y > 0 && y < N - 1) soften(c->row, y, p);
        if (!(p[0] | p[1] | p[2] | p[3])) memset(line, 0, sizeof line);
        else {
            uint32_t w[8];
            memcpy(w, p, sizeof w);
            for (x = 0; x < N; x++) {
                int k = x >> 5, b = x & 31;
                line[x] = lv[(w[k] >> b & 1) | (w[2 + k] >> b & 1) << 1 | (w[4 + k] >> b & 1) << 2 | (w[6 + k] >> b & 1) << 3];
            }
        }
        pvr_txr_load(line, (uint8_t *)tex + y * N * 2, sizeof line);
    }
}

void dc_shadow_next(void) { ncast = 0; stamp++; }

int dc_shadow_end(void **out)
{
    static pvr_ptr_t tex[2]; /* la escena anterior aun puede estar dibujandose con la otra */
    static int flip;
    int i, n = ncells;
    if (n) {
        if (!tex[0]) {
            tex[0] = pvr_mem_malloc(2 * MAXC * N * N * 2);
            tex[1] = (uint8_t *)tex[0] + MAXC * N * N * 2;
        }
        if (!tex[0]) n = 0;
        else {
            flip ^= 1;
            for (i = 0; i < ncast; i++) {
                pvr_poly_cxt_t x;
                pvr_ptr_t t = (uint8_t *)tex[flip] + i * N * N * 2;
                upload(&cast[i], t);
                pvr_poly_cxt_txr(&x, PVR_LIST_TR_POLY, PVR_TXRFMT_ARGB4444 | PVR_TXRFMT_NONTWIDDLED, N, N, t, PVR_FILTER_BILINEAR);
                x.gen.culling = PVR_CULLING_NONE;
                x.depth.comparison = PVR_DEPTHCMP_GEQUAL;
                x.depth.write = PVR_DEPTHWRITE_DISABLE;
                x.txr.uv_clamp = PVR_UVCLAMP_UV;
                pvr_poly_compile((pvr_poly_hdr_t *)hdr[i], &x);
            }
            for (i = 0; i < n; i++) if (!cells[i].cmd) memcpy(&cells[i], hdr[cells[i].oargb], 32);
        }
    }
    *out = cells;
    return n;
}
