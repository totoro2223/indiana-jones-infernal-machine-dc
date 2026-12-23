#include "dc_bump.h"
#include "dc_shadow.h"

#include <dc/fmath.h>
#include <dc/pvr.h>
#include <math.h>
#include <string.h>

#define CELLS 1536
#define DEPTH 0.75f   /* cuanto oscurece una pendiente que no mira a la luz */
#define FLOOR 0.45f   /* lo menos que deja */
#define NEAR_W 0.45f  /* en unidades del mundo: hasta aqui entero... */
#define FAR_W 0.95f   /* ...y desde aqui nada */
#define MIN_SIN 0.342898f
/* El brillo (especular), como el de TRX: suma luz donde la cara mira a medio camino entre la luz y
 * el ojo. Llega menos lejos que el relieve. */
#define SHINES 768
#define GLOW 0.8f       /* fuerza */
#define FLAT 0.2f       /* del brillo, lo que toma un texel plano; las pendientes, hasta entero */
#define SHINE_NEAR 0.30f
#define SHINE_FAR 0.75f

typedef struct { uint32_t cmd; float x, y, z, u, v; uint32_t argb, oargb; } V;

int dc_bump_on = 1, dc_bump_live;

static struct { float p[3], k, r2; } light[4]; /* en el espacio de la camara, unidades de w */
static int nlight;
static float sun[3], kx, ky, tx, ty, near_w, far_w, fade;
static V cells[CELLS] __attribute__((aligned(32)));
static V shine[SHINES] __attribute__((aligned(32)));
static int ncells, nshine;
static uint32_t last, slast;
static float shine_far, shine_fade;

void dc_bump_begin(void) { ncells = nshine = 0; last = slast = 0; dc_bump_live = 0; }

void dc_bump_tag(uint32_t w1, const float vp[8], float rx, float ry)
{
    static const float day[3] = { -0.45f, -0.35f, 0.82f }; /* hacia la luz, cuando no hay otra cerca */
    const float *m = dc_view.v;
    float g, k;
    int i, j;
    if (!(w1 & 0x100)) return;
    dc_bump_live = 0;
    if (!dc_bump_on || (int)(w1 & 255) != dc_view.seg) return;
    g = sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
    if (g < 1e-6f) return;
    k = 1 / g;
    g *= 256; /* unidades del mundo -> de w */
    near_w = NEAR_W * g; far_w = FAR_W * g; fade = 1 / (far_w - near_w);
    shine_far = SHINE_FAR * g; shine_fade = 1 / ((SHINE_FAR - SHINE_NEAR) * g);
    kx = 1 / (vp[0] * rx * dc_view.p0); ky = 1 / (vp[1] * ry * dc_view.p5);
    tx = vp[4] * rx; ty = vp[5] * ry;
    for (i = 0; i < 3; i++) sun[i] = (m[i * 3] * day[0] + m[i * 3 + 1] * day[1] + m[i * 3 + 2] * day[2]) * k;
    for (nlight = j = 0; j < dc_nglow && nlight < 4; j++) {
        const float *p = dc_glow[j].pos;
        float r = dc_glow[j].rad * 1.5f * g;
        for (i = 0; i < 3; i++) light[nlight].p[i] = (m[i * 3] * p[0] + m[i * 3 + 1] * p[1] + m[i * 3 + 2] * p[2] + m[9 + i]) * 256;
        if (r <= 0 || light[nlight].p[2] < -r || light[nlight].p[2] > far_w + r) continue;
        light[nlight].r2 = 1 / (r * r);
        light[nlight++].k = 3;
    }
    dc_bump_live = 1;
}

static inline uint32_t unit(float f) { return f <= 0 ? 0 : f >= 1 ? 255 : (uint32_t)(f * 255); }
static inline float dot(const float *a, const float *b) { return fipr(a[0], a[1], a[2], 0, b[0], b[1], b[2], 0); }

static uint32_t turn(float y, float x) /* angulo en 1/256 de vuelta */
{
    float ax = fabsf(x), ay = fabsf(y), z, a;
    if (ax + ay < 1e-9f) return 0;
    z = ax > ay ? ay / ax : ax / ay;
    a = z * (32 + 11.12f * (1 - z));
    if (ay > ax) a = 64 - a;
    if (x < 0) a = 128 - a;
    if (y < 0) a = 256 - a;
    return (uint32_t)(int)a & 255;
}

static V *header(V *h, uint32_t blend, const DcTex *t) /* a mano: solo cambian la textura y el tamano */
{
    uint32_t *w = (uint32_t *)h;
    w[0] = 0x80840000u | PVR_LIST_TR_POLY << 24 | 8 | 4 | 2;
    w[1] = (uint32_t)PVR_DEPTHCMP_GEQUAL << 29 | 1 << 26 | 1 << 25;
    w[2] = blend | PVR_FOG_DISABLE << 22 | 1 << 20
         | t->wrap | PVR_FILTER_BILINEAR << 13 | 4 << 8 | PVR_TXRENV_REPLACE << 6 | t->us << 3 | t->vs;
    w[3] = t->bump; w[4] = w[5] = w[6] = w[7] = 0;
    return h + 1;
}

/* l y nr unitarios, en el espacio de la camara (el ojo es el origen) */
static void shine_poly(const float (*p)[3], const float (*uv)[2], const uint32_t *lit, int n, float zk,
                       const DcTex *t, const float *l, const float *nr, float steady, uint32_t q)
{
    float spot[6], slope[6], any = 0;
    int i;
    if (nshine > SHINES - 8) return;
    for (i = 0; i < n; i++) {
        float d = (shine_far - p[i][2]) * shine_fade, v[3], h[3], c, hz, hh;
        uint32_t a = lit[i] >> 16 & 255, b = lit[i] >> 8 & 255;
        spot[i] = slope[i] = 0;
        if (d <= 0) continue;
        if (d > 1) d = 1;
        v[0] = (p[i][0] - tx * p[i][2]) * kx; v[1] = (p[i][1] - ty * p[i][2]) * ky; v[2] = p[i][2];
        c = frsqrt(dot(v, v) + 1e-9f);
        h[0] = l[0] - v[0] * c; h[1] = l[1] - v[1] * c; h[2] = l[2] - v[2] * c;
        hz = dot(h, nr); hh = dot(h, h);
        if (hz <= 0 || hh < 1e-4f) continue;
        hz *= frsqrt(hh); hz *= hz; hz *= hz; hz *= hz; /* a la octava: mas fino parpadea al moverse */
        a = a > b ? a : b; b = lit[i] & 255; a = a > b ? a : b;
        spot[i] = hz * d * d * (3 - 2 * d) * a * (GLOW / 255);
        c *= -3 * dot(v, nr); /* de canto los texels parpadean */
        slope[i] = c <= 0 ? 0 : spot[i] * steady * d * (c > 1 ? 1 : c);
        if (spot[i] > any) any = spot[i];
    }
    if (any < 0.02f) return;
    if (t->bump != slast) { slast = t->bump; header(&shine[nshine++], (uint32_t)PVR_BLEND_SRCALPHA << 29 | PVR_BLEND_ONE << 26, t); }
    for (i = 0; i < n; i++) {
        V *o = &shine[nshine++];
        float iw = 1 / p[i][2];
        o->cmd = i == n - 1 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        o->x = p[i][0] * iw; o->y = p[i][1] * iw; o->z = iw * zk * 1.003f; o->u = uv[i][0]; o->v = uv[i][1];
        o->argb = 0xFFFFFFFF;
        o->oargb = unit(spot[i] * FLAT) << 16 | unit(slope[i]) << 8 | q;
    }
}

void dc_bump_poly(const float (*p)[3], const float (*uv)[2], const uint32_t *lit, int n, float zk, const DcTex *t)
{
    float e[3][3], e1[3], e2[3], tg[3], bt[3], nr[3], c[3], l[3], du1, dv1, du2, dv2, det, k, lx, ly, lz, off, st, s = 0;
    uint32_t q;
    int i, j;
    for (i = 0; i < n; i++) if (p[i][2] < far_w) break;
    if (i == n || ncells > CELLS - 8) return;
    for (i = 0; i < 3; i++) {
        e[i][0] = (p[i][0] - tx * p[i][2]) * kx; e[i][1] = (p[i][1] - ty * p[i][2]) * ky; e[i][2] = p[i][2];
    }
    for (i = 0; i < 3; i++) { e1[i] = e[1][i] - e[0][i]; e2[i] = e[2][i] - e[0][i]; c[i] = (e[0][i] + e[1][i] + e[2][i]) * (1 / 3.0f); }
    du1 = uv[1][0] - uv[0][0]; dv1 = uv[1][1] - uv[0][1]; du2 = uv[2][0] - uv[0][0]; dv2 = uv[2][1] - uv[0][1];
    det = du1 * dv2 - du2 * dv1;
    if (fabsf(det) < 1e-9f) return;
    s = det < 0 ? -1 : 1;
    for (i = 0; i < 3; i++) { tg[i] = (e1[i] * dv2 - e2[i] * dv1) * s; bt[i] = (e2[i] * du1 - e1[i] * du2) * s; }
    nr[0] = e1[1] * e2[2] - e1[2] * e2[1]; nr[1] = e1[2] * e2[0] - e1[0] * e2[2]; nr[2] = e1[0] * e2[1] - e1[1] * e2[0];
    s = dot(nr, c) > 0 ? -1 : 1;
    l[0] = sun[0]; l[1] = sun[1]; l[2] = sun[2];
    for (j = 0; j < nlight; j++) {
        float d[3] = { light[j].p[0] - c[0], light[j].p[1] - c[1], light[j].p[2] - c[2] }, d2 = dot(d, d);
        k = 1 - d2 * light[j].r2;
        if (k <= 0 || d2 <= 0) continue;
        k *= light[j].k * frsqrt(d2);
        l[0] += d[0] * k; l[1] += d[1] * k; l[2] += d[2] * k;
    }
    k = dot(l, l);
    lz = dot(nr, nr); lx = dot(tg, tg); ly = dot(bt, bt);
    if (k <= 0 || lz <= 0 || lx <= 0 || ly <= 0) return;
    lx = dot(l, tg) * frsqrt(lx * k); ly = dot(l, bt) * frsqrt(ly * k); lz = dot(l, nr) * s * frsqrt(lz * k);
    q = turn(ly, lx);
    off = 1 - lz * lz; off = off > 0 ? sqrtf(off) : 0;
    st = (off - 0.30f) * (1 / 0.45f); /* con la luz de frente su lado no significa nada: temblaria */
    st = st < 0 ? 0 : st > 1 ? 1 : st;
    st = st * st * (3 - 2 * st);
    for (i = 0; i < n; i++) if (p[i][2] < shine_far) {
        float a = frsqrt(k), b = s * frsqrt(dot(nr, nr)), lu[3] = { l[0] * a, l[1] * a, l[2] * a }, nu[3] = { nr[0] * b, nr[1] * b, nr[2] * b };
        shine_poly(p, uv, lit, n, zk, t, lu, nu, st, q);
        break;
    }
    if (lz < MIN_SIN) lz = MIN_SIN;
    off = sqrtf(1 - lz * lz) * st;
    if (t->bump != last) { last = t->bump; header(&cells[ncells++], (uint32_t)PVR_BLEND_ZERO << 29 | PVR_BLEND_SRCALPHA << 26, t); }
    for (i = 0; i < n; i++) {
        V *o = &cells[ncells++];
        float iw = 1 / p[i][2], d = (far_w - p[i][2]) * fade, k2;
        d = d <= 0 ? 0 : d >= 1 ? DEPTH : d * DEPTH;
        k2 = d * lz;
        o->cmd = i == n - 1 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        o->x = p[i][0] * iw; o->y = p[i][1] * iw; o->z = iw * zk * 1.002f; o->u = uv[i][0]; o->v = uv[i][1];
        o->argb = 0xFFFFFFFF;
        o->oargb = unit(FLOOR + (1 - FLOOR) * (1 - k2)) << 24 | unit((1 - FLOOR) * k2) << 16 | unit((1 - FLOOR) * d * off) << 8 | q;
    }
}

int dc_bump_end(void **out, void **sh, int *nsh) { *out = cells; *sh = shine; *nsh = nshine; return ncells; }
