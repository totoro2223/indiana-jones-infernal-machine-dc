/* Interprete de las listas de dibujo del juego: microcodigo Naboo de Factor 5 mas ordenes del
 * RDP, directo a las listas del PVR. La semantica es la de pc_port/patches/rt64_render.patch
 * y rt64_naboo.patch; aqui solo se comenta lo que cambia por ser un PVR.
 *
 * Profundidad: el PVR quiere 1/w creciente hacia la camara y tambien la usa para la
 * perspectiva, asi que solo se puede multiplicar. Cada borrado del bufer Z de la N64 pasa a
 * una franja 2^16 veces mas cercana. Con w de 2 a 32767 y DEPTH_K = 2^16:
 *   cielo sin Z: < 1 | 2D de fondo: [1, 2) | 3D: [2, 2^15] | 2D de delante: 2^15.. | siguiente
 * El 2D crece un poco en cada dibujo, de modo que el orden de la lista se conserva aunque
 * los opacos vayan a OP y los transparentes a TR. */
#include <kos.h>
#include <malloc.h>
#include <unistd.h>
#include <dc/sq.h>
#include <stdlib.h>
#include <string.h>

#include "dc_geom.h"
#include "dc_gfx.h"
#include "dc_st.h"
#include "dc_ui.h"
#include "dc_shadow.h"
#include "dc_bump.h"

DcGfxStats dc_gfx_stats;
uint32_t dc_gfx_unhandled[8];

extern int16_t coldtbl_ptr[]; /* ancho y alto del framebuffer del juego */

#ifdef IJIM_PROF /* que el perfil distinga cada pieza */
#define PIECE __attribute__((noinline))
#else
#define PIECE
#endif
#define RAM(a) ((void *)(0x8C000000u | ((a) & 0xFFFFFF)))
#define NEAR_EPS 1e-4f
#define DEPTH_K 65536.0f

/* --- DMEM -------------------------------------------------------------------------- */
static uint8_t dmem[0x1000] __attribute__((aligned(32)));
#define D32(a) (*(uint32_t *)(dmem + ((a) & 0xFFC)))
#define DP16(a) ((int16_t *)(dmem + (a)))
static uint16_t cell16(uint32_t a) { return *(uint16_t *)(dmem + (a ^ 2)); } /* mitad de una celda de MOVEWORD */

static DcVtx vtx[32] __attribute__((aligned(32)));
/* Color ya calculado de cada vertice; vale mientras no cambien el material, las luces ni el vertice. */
static struct Shaded { uint32_t tag, argb, oargb, pad; } shaded[32] __attribute__((aligned(32)));
static uint32_t shade_gen; /* de 256 en 256: el byte bajo de la marca es el indice de color */
#define RESHADE() (shade_gen += 256)
static uint32_t lit[64 + 8]; /* DMEM 0xD40: colores iluminados, ARGB */
static float mvp[4][4], mtx2[4][4];
static float vp[8]; /* escala x y z 0, traslacion x y z 0; en pixeles del juego */
static uint32_t geom, om_h, om_l, light_n, fmt37e;
static int xm_which; /* que hay en XMTRX: 0 nada, 1 mvp con origen, 2 mtx2 */

static struct { const uint32_t *ret, *end; uint32_t next; } stk[16];
static int depth;
static uint32_t pending;

/* --- RDP --------------------------------------------------------------------------- */
static struct { uint32_t addr, tmem; uint8_t swap; } tload[16]; /* que hay en cada zona de TMEM */
static int ntload;
static struct Tile { uint8_t fmt, siz, pal, cms, cmt, masks, maskt, shs, sht; uint16_t line, tmem, sl, tl, sh, th; } tiles[8];
static uint32_t timg, cc0, cc1, prim, env, fogc, blendc, fillc, primz, primlod, cimg;
static int cur_tile;
static float sc_x0, sc_y0, sc_x1, sc_y1; /* tijera, en pixeles del juego */
int dc_gfx_w = 640, dc_gfx_h = 480;
static float RX, RY;                     /* pixeles del juego -> 640x480 */

/* --- salida ------------------------------------------------------------------------ */
typedef struct { uint32_t cmd; float x, y, z, u, v; uint32_t argb, oargb; } V;
enum { L_OP, L_PT, L_TR, L_N };
#define TR_MAX 6144
#define PT_MAX 2048
static V tr_buf[TR_MAX] __attribute__((aligned(32)));
static V pt_buf[PT_MAX] __attribute__((aligned(32)));
static struct Out { V *base; uint32_t n, max; uint32_t hdr[4], clip; } out[L_N] = {
    [L_PT] = { pt_buf, 0, PT_MAX }, [L_TR] = { tr_buf, 0, TR_MAX } };
static const uint8_t list_id[L_N] = { PVR_LIST_OP_POLY, PVR_LIST_PT_POLY, PVR_LIST_TR_POLY };

static float z_epoch, z_2d; /* escala de la franja actual y profundidad del proximo 2D */
static int seen3d;

/* --- material ya compilado ---------------------------------------------------------- */
#define DIRTY_COEF 1
#define DIRTY_TEX 2
static int dirty, mode_dirty; /* mode_dirty: cambia la cabecera, no el color */
typedef struct {
    int tex;            /* con textura */
    int plain;          /* color = luz tal cual, y nada que sumar */
    float m0[3], m1[3]; /* base = m0 + m1 * luz (0..255) */
    float o0[3], o1[3]; /* se suma despues de la textura */
    float a0, a1;       /* alfa = a0 + a1 * alfa de la luz */
    int off;            /* necesita color de desplazamiento */
} Coef;
static Coef own1, own2;
static Coef *pc1 = &own1, *pc2 = &own2; /* apuntan a la memoria de compile_coef */
#define c1 (*pc1)
#define c2 (*pc2) /* segunda pasada con T1 */
static int two, want_two; /* 0 no, 1 suma, 2 multiplica */
static int need_t1a, uses_t0a;
static int have_tex, fog_mode; /* fog_mode: 0 no, 1 por vertice, 2 constante */
static int blended, additive;
static DcTex t0, t1;
static float uv0[4], uv1[4]; /* u = s * [0] + [1]; v = t * [2] + [3] */
static int mat_tile = -1, mat_textured = -1;

static void unhandled(uint32_t w)
{
    int i;
    dc_gfx_stats.unhandled++;
    for (i = 0; i < 8 && dc_gfx_unhandled[i]; i++)
        if (dc_gfx_unhandled[i] >> 24 == w >> 24 && (w >> 24 != 5 || dc_gfx_unhandled[i] == w)) return;
    if (i < 8) dc_gfx_unhandled[i] = w;
}

/* --- combinador: se evalua en las esquinas y queda T0 * (m0 + m1*luz) + o0 + o1*luz --- */
static float chan(uint32_t c, int i) { return ((c >> (24 - 8 * i)) & 255) * (1 / 255.0f); }

/* Entrada comun a todos los selectores (0..5): combinado, T0, T1, PRIM, luz, ENV. */
#define SEL(k, six) ((k) < 6 ? in[k] : (k) == 6 ? (six) : 0.0f)

/* Alfa con los texeles a t0a, t1a y la luz a s. */
static float cc_alpha(float ta, float tb, float s, int cyc2, float *first)
{
    float in[6] = { 0, ta, tb, chan(prim, 3), s, chan(env, 3) }, lod = primlod * (1 / 255.0f), r;
    uint32_t a = cc0 >> 12 & 7, b = cc1 >> 12 & 7, c = cc0 >> 9 & 7, d = cc1 >> 9 & 7;
    r = (SEL(a, 1) - SEL(b, 1)) * (c ? SEL(c, lod) : 0) + SEL(d, 1);
    if (first) *first = r;
    if (cyc2) { /* en el segundo ciclo TEXEL0 es el texel del azulejo siguiente */
        in[0] = r; in[1] = tb; in[2] = ta;
        a = cc1 >> 21 & 7; b = cc1 >> 3 & 7; c = cc1 >> 18 & 7; d = cc1 & 7;
        r = (SEL(a, 1) - SEL(b, 1)) * (c ? SEL(c, lod) : 0) + SEL(d, 1);
    }
    return r;
}

static float cc_mul(const float *in, uint32_t k, float first) /* el multiplicador tiene 32 entradas */
{
    if (k < 6) return in[k];
    switch (k) {
    case 7: return first;
    case 8: case 9: case 11: return 1;
    case 10: return chan(prim, 3);
    case 12: return chan(env, 3);
    case 14: return primlod * (1 / 255.0f);
    }
    return 0;
}

static float cc_color(int i, float ta, float tb, float s, int cyc2)
{
    float in[6] = { 0, ta, tb, chan(prim, i), s, chan(env, i) }, first, r;
    r = (SEL(cc0 >> 20 & 15, 1) - SEL(cc1 >> 28 & 15, 0)) * cc_mul(in, cc0 >> 15 & 31, 0) + SEL(cc1 >> 15 & 7, 1);
    if (cyc2) {
        cc_alpha(1, 1, 1, 0, &first);
        in[0] = r; in[1] = tb; in[2] = ta;
        r = (SEL(cc0 >> 5 & 15, 1) - SEL(cc1 >> 24 & 15, 0)) * cc_mul(in, cc0 & 31, first) + SEL(cc1 >> 6 & 7, 1);
    }
    return r;
}

/* Un ciclo sin TEXEL1 en ningun selector: lo normal. */
static int no_t1(int cyc2)
{
    return !cyc2 && (cc0 >> 20 & 15) != 2 && (cc1 >> 28 & 15) != 2 && (cc0 >> 15 & 31) != 2 && (cc1 >> 15 & 7) != 2
        && (cc0 >> 12 & 7) != 2 && (cc1 >> 12 & 7) != 2 && (cc0 >> 9 & 7) != 2 && (cc1 >> 9 & 7) != 2;
}

static int tiny(float f) { return fabsf(f) < 0.004f; }

static void compile_coef_now(int textured)
{
    int cyc2 = (om_h >> 20 & 3) == 1, i, add = 0, mul = 0, fast, one = no_t1(cyc2);
    uint32_t p, a, b;
    memset(&c1, 0, sizeof c1);
    memset(&c2, 0, sizeof c2);
    want_two = need_t1a = uses_t0a = 0;
    c1.tex = textured;
    fast = 1;
    for (i = 0; i < 3; i++) {
        float o0 = cc_color(i, 0, 0, 0, cyc2), o1 = cc_color(i, 0, 0, 1, cyc2) - o0;
        if (!textured) { c1.m0[i] = o0 * 255; c1.m1[i] = o1; }
        else {
            float m0 = cc_color(i, 1, 0, 0, cyc2) - o0, m1 = cc_color(i, 1, 0, 1, cyc2) - o1 - o0 - m0;
            float n0 = 0, n1 = 0, x0 = 0, x1 = 0;
            if (!one) {
                n0 = cc_color(i, 0, 1, 0, cyc2) - o0; n1 = cc_color(i, 0, 1, 1, cyc2) - o1 - o0 - n0;
                x0 = cc_color(i, 1, 1, 0, cyc2) - o0 - m0 - n0;
                x1 = cc_color(i, 1, 1, 1, cyc2) - o0 - o1 - m0 - m1 - n0 - n1 - x0;
            }
            c1.o0[i] = o0 * 255; c1.o1[i] = o1;
            if (!tiny(o0) || !tiny(o1)) c1.off = 1;
            if (!tiny(x0) || !tiny(x1)) { /* T0 * (M + X*T1) = T0*(M+X) * (T1*X/(M+X) + M/(M+X)) */
                float k = m0 + m1 + x0 + x1, x = tiny(k) ? 0 : (x0 + x1) / k;
                mul = 1;
                m0 += x0; m1 += x1;
                c2.m0[i] = x * 255; c2.o0[i] = (1 - x) * 255;
                if (!tiny(1 - x)) c2.off = 1;
            } else {
                c2.m0[i] = n0 * 255; c2.m1[i] = n1;
                if (!tiny(n0) || !tiny(n1)) add = 1;
            }
            c1.m0[i] = m0 * 255; c1.m1[i] = m1;
        }
        if (!tiny(c1.m0[i] / 255) || !tiny(c1.m1[i] - 1)) fast = 0;
    }
    if (textured) want_two = mul ? 2 : add;
    c2.tex = 1;

    { /* alfa */
        float o0 = cc_alpha(0, 0, 0, cyc2, 0), o1 = cc_alpha(0, 0, 1, cyc2, 0) - o0;
        float m0 = cc_alpha(1, 0, 0, cyc2, 0) - o0, m1 = cc_alpha(1, 0, 1, cyc2, 0) - o0 - o1 - m0;
        float n0 = cc_alpha(1, 1, 0, cyc2, 0) - o0 - m0, n1 = cc_alpha(1, 1, 1, cyc2, 0) - o0 - o1 - m0 - m1 - n0;
        if (textured && (!tiny(m0) || !tiny(m1))) uses_t0a = 1;
        if (textured && (!tiny(n0) || !tiny(n1))) need_t1a = 1;
        if (uses_t0a || need_t1a) { c1.a0 = (m0 + n0) * 255; c1.a1 = m1 + n1; }
        else { c1.a0 = o0 * 255; c1.a1 = o1; }
        c2.a0 = c1.a0; c2.a1 = c1.a1;
    }

    /* mezclador */
    p = om_l >> 30; a = om_l >> 26 & 3;
    fog_mode = p == 3 ? (a == 2 ? 1 : a == 1 ? 2 : 0) : 0;
    b = cyc2 ? om_l >> 16 & 3 : om_l >> 18 & 3;
    blended = (om_l & 0x4000) && (cyc2 ? om_l >> 20 & 3 : om_l >> 22 & 3) == 1;
    additive = blended && b == 2;
    c1.plain = fast && !c1.off;
    if (fog_mode && textured) c1.off = 1;
}

/* Los materiales se repiten en cada cuadro y las particulas alternan unos pocos colores. */
static void compile_coef(int textured)
{
    static struct Memo {
        uint32_t k[6];
        Coef a1, a2;
        int want_two, need_t1a, uses_t0a, fog_mode, blended, additive;
    } memo[256];
    /* sin textura ni PRIM/ENV en juego la clave varia igual: solo cuesta otra entrada */
    uint32_t a = om_l & ~0x3Fu, b = (om_h & 0x00300000) | primlod << 1 | textured | 0x80000000u;
    uint32_t h = (cc0 ^ cc1 * 0x9E3779B1u) + a;
    struct Memo *m;
    h = (h ^ prim ^ env * 0x85EBCA6Bu) * 0x9E3779B1u + b;
    m = &memo[(h ^ h >> 13 ^ h >> 22) & 255];
    if (m->k[0] == cc0 && m->k[1] == cc1 && m->k[2] == prim && m->k[3] == env && m->k[4] == a && m->k[5] == b) {
        pc1 = &m->a1; pc2 = &m->a2;
        want_two = m->want_two; need_t1a = m->need_t1a; uses_t0a = m->uses_t0a;
        fog_mode = m->fog_mode; blended = m->blended; additive = m->additive;
        return;
    }
    pc1 = &m->a1; pc2 = &m->a2;
    compile_coef_now(textured);
    m->k[0] = cc0; m->k[1] = cc1; m->k[2] = prim; m->k[3] = env; m->k[4] = a; m->k[5] = b;
    m->want_two = want_two; m->need_t1a = need_t1a; m->uses_t0a = uses_t0a;
    m->fog_mode = fog_mode; m->blended = blended; m->additive = additive;
}

/* --- texturas ------------------------------------------------------------------------ */
static const uint8_t *tmem_ptr(uint32_t tm, int *swap)
{
    int best = -1;
    for (int i = 0; i < ntload; i++)
        if (tload[i].tmem <= tm && (best < 0 || tload[i].tmem > tload[best].tmem)) best = i;
    if (best < 0 || (tload[best].addr & 0xFFFFFF) < 0x10000) return NULL;
    if (swap) *swap = tload[best].swap;
    return (const uint8_t *)RAM(tload[best].addr) + (tm - tload[best].tmem) * 8;
}

static float shift(int s) { return s < 11 ? 1.0f / (1 << s) : (float)(1 << (16 - s)); }

static int tile_get(const struct Tile *t, DcTile *d)
{
    int swap = 0;
    memset(d, 0, sizeof *d);
    if (!(d->texels = tmem_ptr(t->tmem, &swap))) return 0;
    d->swap = swap;
    d->fmt = t->fmt; d->siz = t->siz;
    d->w = t->masks ? 1 << t->masks : ((t->sh - t->sl) >> 2) + 1;
    d->h = t->maskt ? 1 << t->maskt : ((t->th - t->tl) >> 2) + 1;
    d->row = t->line * (t->siz == 3 ? 16 : 8);
    if (t->fmt == 2) {
        if (!(d->pal = tmem_ptr(0x100 + (t->siz == 0 ? t->pal * 16 : 0), NULL))) return 0;
        d->ia16 = (om_h >> 14 & 3) == 3;
    }
    return d->w <= 1024 && d->h <= 1024 && d->row;
}

static int tile_tex(int n, int alpha_from, DcTex *out, float uv[4])
{
    const struct Tile *t = &tiles[n & 7];
    float half = (om_h >> 12 & 3) ? 0.5f : 0.0f; /* el PVR centra el texel en +0.5 */
    DcTile d, al;
    int id;
    if (!tile_get(t, &d)) return 0;
    out->u0 = out->v0 = 0;
    out->seam = 0; /* solo las de nivel (dc_tex_level) */
    if (dc_ui_is_tag((const uint32_t *)d.texels)) {
        const uint32_t *a = alpha_from >= 0 && tile_get(&tiles[alpha_from & 7], &al) ? (const uint32_t *)al.texels : NULL;
        if (!dc_tex_ui((const uint32_t *)d.texels, a && dc_ui_is_tag(a) ? a : NULL, out)) return 0;
        goto coords;
    }
    id = ((uint32_t)d.texels & 3) ? -1 : dc_tex_tag_id((const uint32_t *)d.texels);
    if (id >= 0) {
        if (!dc_tex_level(id, out)) return 0;
        out->su = 1.0f / d.w; out->sv = 1.0f / d.h;
    } else {
        int two_tiles = alpha_from >= 0 && tile_get(&tiles[alpha_from & 7], &al);
        if (!dc_tex_runtime(&d, two_tiles ? &al : NULL, out)) return 0;
    }
coords:
    out->wrap = (t->cms & 1) << 18 | (t->cmt & 1) << 17
              | ((t->cms & 2) || !t->masks ? 1 : 0) << 16 | ((t->cmt & 2) || !t->maskt ? 1 : 0) << 15;
    uv[0] = shift(t->shs) * out->su;
    uv[1] = (half - t->sl * 0.25f) * out->su + out->u0;
    uv[2] = shift(t->sht) * out->sv;
    uv[3] = (half - t->tl * 0.25f) * out->sv + out->v0;
    return 1;
}

/* --- listas de material ------------------------------------------------------------------
 * El juego cuelga de cada cubeta la lista que carga su textura y su combinador, y solo la reescribe
 * al mover o cambiar la textura (dc_mat_touch). Se guarda lo que deja puesto y la textura resuelta. */
static struct Mat {
    uint32_t a;                          /* 0 = libre */
    uint32_t mh, vh, ml, vl;             /* bits de om_h y om_l que pone */
    uint32_t cc0, cc1, prim, env, set;   /* set: 1 FC, 2 PRIM, 4 ENV */
    uint32_t primlod;
    uint32_t key, gen;                   /* con que se resolvio la textura; 0 = sin resolver */
    int two, id0, id1;                   /* etiquetas: el juego recarga iconos en el mismo sitio */
    const uint32_t *p0, *p1;
    DcTex t0, t1;
    float uv0[4], uv1[4];
} mats[256], *mat_cur; /* mat_cur: de el son las texturas, y tiles/tload pueden estar sin poner */
static int tiles_stale;
#define MAT_SLOT(a) (&mats[((a) >> 3) * 0x9E3779B1u >> 24])

void dc_mat_touch(uint32_t dl)
{
    int i;
    for (i = 0; i < 2; i++) { /* a veces reescribe a partir de la septima orden */
        uint32_t a = (dl - 8 - i * 56) & 0xFFFFFF;
        struct Mat *m = MAT_SLOT(a);
        if (m->a == a) { m->a = 0; if (mat_cur == m) mat_cur = NULL; }
    }
}

static void loaded(uint32_t tm, int swap)
{
    int i;
    for (i = 0; i < ntload && tload[i].tmem != tm; i++) ;
    if (i == 16) i = 0;
    else if (i == ntload) ntload++;
    tload[i].tmem = tm; tload[i].addr = timg; tload[i].swap = swap;
    dirty |= DIRTY_TEX;
}

static int tile_op(uint32_t w0, uint32_t w1) /* 0 = no es de texturas */
{
    struct Tile *t = &tiles[w1 >> 24 & 7];
    switch (w0 >> 24) {
    case 0xFD: timg = w1; return 1;
    case 0xF0: loaded(t->tmem, 0); return 1;
    case 0xF3: loaded(t->tmem, (w1 & 0xFFF) == 0); return 1;
    case 0xF2:
        t->sl = w0 >> 12 & 0xFFF; t->tl = w0 & 0xFFF; t->sh = w1 >> 12 & 0xFFF; t->th = w1 & 0xFFF;
        dirty |= DIRTY_TEX;
        return 1;
    case 0xF5:
        t->fmt = w0 >> 21 & 7; t->siz = w0 >> 19 & 3; t->line = w0 >> 9 & 0x1FF; t->tmem = w0 & 0x1FF;
        t->pal = w1 >> 20 & 15; t->cmt = w1 >> 18 & 3; t->maskt = w1 >> 14 & 15; t->sht = w1 >> 10 & 15;
        t->cms = w1 >> 8 & 3; t->masks = w1 >> 4 & 15; t->shs = w1 & 15;
        dirty |= DIRTY_TEX;
        return 1;
    }
    return 0;
}

static uint32_t field_mask(uint32_t w0)
{
    uint32_t k = w0 & 31, m = w0 >> 8 & 31;
    int off = 31 - (int)m - (int)k;
    if (off < 0) { k = 31 - m; off = 0; }
    return (k == 31 ? 0xFFFFFFFFu : (2u << k) - 1) << off;
}

/* Ejecuta la lista de un material; con m, apunta lo que cambia; sin m, solo pone los azulejos.
 * 0 = trae algo que no es de un material. */
static int mat_run(uint32_t a, struct Mat *m)
{
    const uint32_t *c = RAM(a), *p = c + 2;
    int n;
    for (n = 0; n < 128; n++, p += 2) {
        uint32_t w0, w1, mask;
        if (p == c + 66 || p[0] >> 24 == 0xB5) {
            if ((c[0] & 0xFFFFFF) < 0x10000) return 0;
            c = RAM(c[0]); p = c + 2;
        }
        w0 = p[0]; w1 = p[1];
        if (tile_op(w0, w1)) continue;
        switch (w0 >> 24) {
        case 0xB8: return 1;
        case 0x00: case 0xE6: case 0xE7: case 0xE8: case 0xE9: continue;
        }
        if (!m) continue;
        switch (w0 >> 24) {
        case 0xBA:
            mask = field_mask(w0);
            if ((w0 >> 16 & 7) == 0) { m->mh |= mask; m->vh = (m->vh & ~mask) | (w1 & mask); }
            else if ((w0 >> 16 & 7) == 4) { m->ml |= mask; m->vl = (m->vl & ~mask) | (w1 & mask); }
            break;
        case 0xFA: m->set |= 2; m->prim = w1; m->primlod = w0 & 255; break;
        case 0xFB: m->set |= 4; m->env = w1; break;
        case 0xFC: m->set |= 1; m->cc0 = w0 & 0xFFFFFF; m->cc1 = w1; break;
        default: return 0;
        }
    }
    return 0;
}

#define SET(var, val, bits) do { uint32_t v_ = (val); if (var != v_) { var = v_; dirty |= bits; mode_dirty = 1; } } while (0)

static void set_modes(uint32_t h, uint32_t l)
{
    if (h == om_h && l == om_l) return;
    if (((h ^ om_h) & 0x00300000u) || ((l ^ om_l) & ~0x3Fu)) dirty |= DIRTY_COEF;
    if ((h ^ om_h) & 0xF000) dirty |= DIRTY_TEX; /* filtro y paleta */
    om_h = h; om_l = l;
    mode_dirty = 1;
}

/* Aplica un material. 0 = hay que recorrer su lista como una cualquiera. */
static int material(uint32_t a)
{
    struct Mat *m;
    a &= 0xFFFFFF;
    if (a < 0x10000 || (a & 3)) return 0;
    m = MAT_SLOT(a);
    if (m->a != a) {
        memset(m, 0, sizeof *m);
        ntload = 0; /* la lista carga todo lo que usa */
        if (mat_cur == m) mat_cur = NULL;
        if (!mat_run(a, m)) { mat_cur = NULL; tiles_stale = 0; dirty |= DIRTY_TEX; return 0; }
        m->a = a;
        mat_cur = m;
        tiles_stale = 0;
        dirty |= DIRTY_TEX;
    } else if (mat_cur != m) {
        mat_cur = m;
        tiles_stale = 1;
        dirty |= DIRTY_TEX;
    }
    set_modes((om_h & ~m->mh) | m->vh, (om_l & ~m->ml) | m->vl);
    if (m->set & 1) { SET(cc0, m->cc0, DIRTY_COEF); SET(cc1, m->cc1, DIRTY_COEF); }
    if (m->set & 2) { SET(prim, m->prim, DIRTY_COEF); primlod = m->primlod; }
    if (m->set & 4) SET(env, m->env, DIRTY_COEF);
    return 1;
}

/* Antes de tocar o leer tiles/tload fuera de un material. */
static void tiles_live(void)
{
    if (tiles_stale) { tiles_stale = 0; ntload = 0; mat_run(mat_cur->a, NULL); }
}

static int level_tile(int n, const uint32_t **at) /* etiqueta, o -1 */
{
    const uint8_t *p = tmem_ptr(tiles[n & 7].tmem, NULL);
    *at = (const uint32_t *)p;
    return p && !((uint32_t)p & 3) ? dc_tex_tag_id(*at) : -1;
}

static void compile(int textured, int tile)
{
    if (mat_textured != textured) dirty |= DIRTY_COEF | DIRTY_TEX;
    if (mat_tile != tile) dirty |= DIRTY_TEX;
    if (!dirty) return;
    if (dirty & DIRTY_COEF) {
        int was = need_t1a, was2 = want_two;
        compile_coef(textured);
        if (was2 != want_two || was != need_t1a) dirty |= DIRTY_TEX;
    }
    if (dirty & DIRTY_TEX) {
        uint32_t key = 0x80000000u | tile | textured << 3 | need_t1a << 4 | want_two << 5 | (om_h & 0xF000);
        struct Mat *m = textured ? mat_cur : NULL;
        if (m && m->key == key && m->gen == dc_tex_gen && dc_tex_tag_id(m->p0) == m->id0
            && (!m->two || dc_tex_tag_id(m->p1) == m->id1)) {
            have_tex = 1;
            two = m->two;
            t0 = m->t0;
            memcpy(uv0, m->uv0, sizeof uv0);
            if (two) { t1 = m->t1; memcpy(uv1, m->uv1, sizeof uv1); }
            goto resolved;
        }
        if (textured) tiles_live();
        have_tex = 0;
        two = want_two;
        if (textured) {
            have_tex = tile_tex(tile, need_t1a ? tile + 1 : -1, &t0, uv0);
            if (!have_tex) dc_gfx_stats.tex_missing++;
            if (two) {
                /* T1 sin etiqueta detras de una textura de nivel es su propio detalle, no otra capa */
                const uint32_t *a = (const uint32_t *)tmem_ptr(tiles[tile & 7].tmem, NULL);
                const uint32_t *b = (const uint32_t *)tmem_ptr(tiles[(tile + 1) & 7].tmem, NULL);
                if (!have_tex || !b || (b != a && dc_tex_tag_id(a) >= 0 && dc_tex_tag_id(b) < 0 && b > a && b < a + 4096)
                    || !tile_tex(tile + 1, -1, &t1, uv1)) two = 0;
            }
            /* solo las de nivel tienen sitio fijo en VRAM */
            if (m) m->key = 0;
            if (m && have_tex && (m->id0 = level_tile(tile, &m->p0)) >= 0
                && (!two || (m->id1 = level_tile(tile + 1, &m->p1)) >= 0)) {
                m->key = key; m->gen = dc_tex_gen; m->two = two;
                m->t0 = t0; memcpy(m->uv0, uv0, sizeof uv0);
                if (two) { m->t1 = t1; memcpy(m->uv1, uv1, sizeof uv1); }
            }
        }
    }
resolved:
    mat_textured = textured;
    mat_tile = tile;
    dirty = 0;
    mode_dirty = 1;
    RESHADE();
}

/* --- listas ---------------------------------------------------------------------------- */
static inline V *vnext(int l)
{
    if (l == L_OP) return (V *)pvr_dr_target();
    return &out[l].base[out[l].n++];
}
static inline void vdone(int l, V *v) { if (l == L_OP) sq_flush(v); }

/* Sitio para n vertices mas una cabecera y un recorte. */
static int room(int l, int n)
{
    if (l == L_OP || out[l].n + n + 2 <= out[l].max) return 1;
    dc_gfx_stats.dropped++;
    return 0;
}

typedef struct { int cmp, nowrite, clip, pass2; } Mode;

static PIECE void header(int l, const Mode *m, int textured, int off, const DcTex *t)
{
    struct Out *o = &out[l];
    uint32_t h[4], clip = 0, *w;
    int src = PVR_BLEND_ONE, dst = PVR_BLEND_ZERO;
    if (m->clip && (sc_x0 > 0 || sc_y0 > 0 || sc_x1 * RX < dc_gfx_w - 0.5f || sc_y1 * RY < dc_gfx_h - 0.5f)) {
        int x0 = (int)(sc_x0 * RX) >> 5, y0 = (int)(sc_y0 * RY) >> 5;
        /* hacia fuera, salvo que sobren menos de 3 pixeles: si no, la escena asoma en la banda negra */
        int x1 = ((int)(sc_x1 * RX + 31.99f) >> 5) - 1, y1 = ((int)(sc_y1 * RY + 31.99f) >> 5) - 1; /* hacia fuera */
        if (x1 > dc_gfx_w / 32 - 1) x1 = dc_gfx_w / 32 - 1;
        if (y1 > 14) y1 = 14;
        if (x1 < x0) x1 = x0;
        if (y1 < y0) y1 = y0;
        clip = 0x80000000u | x0 << 24 | y0 << 16 | x1 << 8 | y1;
    }
    if (l == L_TR) {
        src = PVR_BLEND_SRCALPHA;
        dst = additive ? PVR_BLEND_ONE : PVR_BLEND_INVSRCALPHA;
        if (!blended) { src = PVR_BLEND_ONE; dst = PVR_BLEND_ZERO; }
        if (m->pass2) {
            if (two == 2) { src = PVR_BLEND_DESTCOLOR; dst = PVR_BLEND_ZERO; }
            else { src = PVR_BLEND_SRCALPHA; dst = PVR_BLEND_ONE; }
        }
    }
    h[0] = 0x80840000u | list_id[l] << 24 | (clip ? PVR_USERCLIP_INSIDE << 16 : 0) | (textured ? 8 : 0) | (off ? 4 : 0) | 2;
    h[1] = (uint32_t)m->cmp << 29 | (uint32_t)m->nowrite << 26 | (textured ? 1 << 25 : 0);
    h[2] = (uint32_t)src << 29 | dst << 26 | PVR_FOG_DISABLE << 22 | (l != L_OP) << 20;
    h[3] = 0;
    if (textured) {
        /* textura opaca o alfa que no viene de ella */
        int noalpha = l == L_OP || m->pass2 || !(uses_t0a || need_t1a);
        h[2] |= noalpha << 19 | (l == L_OP ? PVR_TXRENV_MODULATE : PVR_TXRENV_MODULATEALPHA) << 6
              | t->wrap
              | ((om_h >> 12 & 3) ? PVR_FILTER_BILINEAR : PVR_FILTER_NEAREST) << 13
              | (dc_gfx_low ? 1 : 4) << 8 | t->us << 3 | t->vs;
        h[3] = t->mode3;
    }
    if (clip && clip != o->clip) {
        w = (uint32_t *)vnext(l);
        w[0] = PVR_CMD_USERCLIP; w[1] = w[2] = w[3] = 0;
        w[4] = clip >> 24 & 127; w[5] = clip >> 16 & 255; w[6] = clip >> 8 & 255; w[7] = clip & 255;
        vdone(l, (V *)w);
        o->clip = clip;
        o->hdr[0] = 0;
    }
    if (h[0] == o->hdr[0] && h[1] == o->hdr[1] && h[2] == o->hdr[2] && h[3] == o->hdr[3]) return;
    memcpy(o->hdr, h, sizeof h);
    w = (uint32_t *)vnext(l);
    w[0] = h[0]; w[1] = h[1]; w[2] = h[2]; w[3] = h[3];
    w[4] = w[5] = w[6] = w[7] = 0;
    vdone(l, (V *)w);
}

/* --- color de un vertice ----------------------------------------------------------------- */
static inline uint32_t u8c(float f) { return f <= 0 ? 0 : f >= 255 ? 255 : (uint32_t)f; }

static float pt_scale; /* el PVR tiene un solo umbral de alfa: se escala el alfa del vertice */
#define PT_REF 0x3F

static inline uint32_t scale8(uint32_t c, uint32_t k) /* RGB * k / 256 */
{
    return ((c & 0xFF00FF) * k >> 8 & 0xFF00FF) | ((c & 0xFF00) * k >> 8 & 0xFF00);
}

/* fog: 0..256. Devuelve el color base; en off, lo que se suma despues de la textura. */
static inline uint32_t shade(const Coef *c, uint32_t l, uint32_t fog, uint32_t *off)
{
    float a = c->a0;
    uint32_t al, f, rgb, o = 0;
    if (c->a1 != 0) /* con niebla, el alfa de la luz es la niebla */
        a += c->a1 * (float)(geom & 0x10000 ? fog - (fog >> 8) : l >> 24);
    al = u8c(a * pt_scale) << 24;
    if (c->plain) rgb = l & 0xFFFFFF;
    else {
        float sr = l >> 16 & 255, sg = l >> 8 & 255, sb = l & 255;
        rgb = u8c(c->m0[0] + c->m1[0] * sr) << 16 | u8c(c->m0[1] + c->m1[1] * sg) << 8 | u8c(c->m0[2] + c->m1[2] * sb);
        if (c->off)
            o = u8c(c->o0[0] + c->o1[0] * sr) << 16 | u8c(c->o0[1] + c->o1[1] * sg) << 8 | u8c(c->o0[2] + c->o1[2] * sb);
    }
    if (fog_mode && !(c == &c2 && two == 2)) {
        f = fog_mode == 1 ? fog : (fogc & 255) + (fogc >> 7 & 1);
        if (f) {
            uint32_t add = c == &c1 ? scale8(fogc >> 8, f) : 0;
            rgb = scale8(rgb, 256 - f);
            if (c->tex) o = scale8(o, 256 - f) + add;
            else rgb += add;
        }
    }
    *off = o;
    return al | rgb;
}

/* --- poligonos ------------------------------------------------------------------------------ */
typedef struct { float x, y, nd, w, s, t; float c[4]; } CV; /* vertice que se recorta */

static float fog_mul, fog_off;
static inline uint32_t fog_at(float nd, float iw) /* nd = z + w; 0..256 */
{
    float f = (nd * iw - 1.0f) * fog_mul + fog_off;
    return f <= 0 ? 0 : f >= 256 ? 256 : (uint32_t)f;
}

static int pick_list(void)
{
    if (blended) return L_TR;
    return (om_l & 3) == 1 || ((om_l & 0x1000) && (uses_t0a || need_t1a)) ? L_PT : L_OP;
}

static void set_pt_scale(int l)
{
    pt_scale = l == L_PT && (om_l & 3) == 1 && (blendc & 255) > PT_REF ? (float)PT_REF / (blendc & 255) : 1;
}

/* Modo de profundidad de un triangulo; devuelve la escala de 1/w. */
static float tri_mode(int *l, Mode *m)
{
    int zc = geom & 1 ? om_l & 0x10 : 0, zu = geom & 1 ? om_l & 0x20 : 0;
    float k = DEPTH_K * z_epoch;
    m->clip = 1; m->pass2 = 0;
    m->cmp = PVR_DEPTHCMP_GEQUAL;
    m->nowrite = !zu;
    *l = pick_list();
    if (!zc && !zu) { /* sin Z: cielo detras de todo o adornos delante */
        if (!seen3d && *l == L_OP) { m->cmp = PVR_DEPTHCMP_ALWAYS; k *= 1.0f / 32768; }
        else if (!seen3d) k *= 1.0f / 16384;
        else { if (*l == L_OP) *l = L_TR; k *= 16384.0f; }
        return k;
    }
    /* Los sectores opacos no comparan Z en la N64 (van ordenados y con tijera de portal);
     * aqui comparan siempre. */
    if (zu) seen3d = 1; /* quien cambie mode_dirty vuelve a pasar por aqui */
    if ((om_l >> 10 & 3) == 3) k *= 1.0005f; /* calcomanias */
    return k;
}

/* dc_st.h: que ejes de la textura puesta se repiten, y cada cuanto */
static DcWrap st_wrap[2];
static void st_setup(void)
{
    float half = (om_h >> 12 & 3) ? 0.5f : 0.0f;
    for (int a = 0; a < 2; a++) {
        float k = uv0[2 * a], texel = a ? t0.sv : t0.su;
        DcWrap *w = &st_wrap[a];
        w->bits = 0;
        /* 0x8000 << ... : bits de clamp (16 S, 15 T) y de espejo (18 S, 17 T) */
        if (!have_tex || !(t0.seam >> a & 1) || k <= 0 || (t0.wrap & (a ? 1 << 15 | 1 << 17 : 1 << 16 | 1 << 18))) continue;
        int per = (int)(32.0f / k + 0.5f), one = (int)(32.0f * texel / k + 0.5f);
        if (per < 64 || per > 16384 || (per & (per - 1)) || one < 1) continue;
        w->bits = __builtin_ctz(per);
        w->ofs = (int)((half * texel - uv0[2 * a + 1]) * 32.0f / k);
        w->margin = half ? one : 1;
        w->tol = one / 2;
    }
}

static void draw_pass(int l, const Mode *m, const Coef *c, const DcTex *t,
                      const float uv[4], const CV *cv, int n, const uint8_t *ord, float zk)
{
    int tex = c->tex && have_tex, i;
    if (!room(l, n)) return;
    header(l, m, tex, tex && c->off, t);
    for (i = 0; i < n; i++) {
        const CV *p = &cv[ord[i]];
        float iw = 1.0f / p->w;
        V *v = vnext(l);
        uint32_t off, lc = u8c(p->c[3]) << 24 | u8c(p->c[0]) << 16 | u8c(p->c[1]) << 8 | u8c(p->c[2]);
        v->cmd = i == n - 1 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        v->x = p->x * iw; v->y = p->y * iw; v->z = iw * zk;
        v->u = p->s * uv[0] + uv[1]; v->v = p->t * uv[2] + uv[3];
        v->argb = shade(c, lc, fog_at(p->nd, iw), &off);
        v->oargb = off;
        vdone(l, v);
    }
    dc_gfx_stats.verts += n;
}

static PIECE void draw_poly(const CV *cv, int n)
{
    static const uint8_t strip[7][6] = { {0}, {0}, {0}, {0,1,2}, {1,0,2,3}, {0,1,4,2,3}, {0,1,5,2,4,3} };
    Mode m;
    int l;
    float zk = tri_mode(&l, &m);
    set_pt_scale(l);
    /* {1,0,2,3} es la tira de (a,b,c)(a,c,d) */
    draw_pass(l, &m, &c1, &t0, uv0, cv, n, strip[n], zk);
    if (dc_shadow_live && l == L_OP && seen3d) {
        float p[6][3];
        for (int i = 0; i < n; i++) { p[i][0] = cv[i].x; p[i][1] = cv[i].y; p[i][2] = cv[i].w; }
        dc_shadow_poly((const float (*)[3])p, n, zk);
        xm_which = 0;
    }
    if (dc_bump_live && l == L_OP && !dc_shadow_kind && have_tex && t0.bump) {
        float p[6][3], uv[6][2];
        uint32_t li[6];
        for (int i = 0; i < n; i++) {
            const CV *q = &cv[strip[n][i]];
            p[i][0] = q->x; p[i][1] = q->y; p[i][2] = q->w;
            li[i] = u8c(q->c[0]) << 16 | u8c(q->c[1]) << 8 | u8c(q->c[2]);
            uv[i][0] = q->s * uv0[0] + uv0[1]; uv[i][1] = q->t * uv0[2] + uv0[3];
        }
        dc_bump_poly((const float (*)[3])p, (const float (*)[2])uv, li, n, zk, &t0);
    }
    dc_gfx_stats.tris += n - 2;
    if (two) {
        m.pass2 = 1;
        m.nowrite = 1;
        if (l != L_TR) m.cmp = PVR_DEPTHCMP_EQUAL;
        pt_scale = 1;
        draw_pass(L_TR, &m, &c2, &t1, uv1, cv, n, strip[n], zk);
    }
}

static int offscreen(const CV *p, int n)
{
    int i, a = 15;
    for (i = 0; i < n; i++)
        a &= (p[i].x < 0) | (p[i].x > dc_gfx_w * p[i].w) << 1 | (p[i].y < 0) << 2 | (p[i].y > dc_gfx_h * p[i].w) << 3;
    return a;
}

static PIECE void clip_tri(const CV *a, const CV *b, const CV *c)
{
    const CV *in[3] = { a, b, c };
    CV o[4];
    int i, k, n = 0;
    for (i = 0; i < 3; i++) {
        const CV *p = in[i], *q = in[i == 2 ? 0 : i + 1];
        int pi = p->nd > NEAR_EPS, qi = q->nd > NEAR_EPS;
        if (pi) o[n++] = *p;
        if (pi != qi) {
            float t = (NEAR_EPS - p->nd) / (q->nd - p->nd);
            const float *pf = &p->x, *qf = &q->x;
            float *of = &o[n++].x;
            for (k = 0; k < 10; k++) of[k] = pf[k] + (qf[k] - pf[k]) * t;
        }
    }
    dc_gfx_stats.clipped++;
    if (n >= 3 && !offscreen(o, n)) draw_poly(o, n);
}

/* 05:F5INDI_CalcST: coordenadas de reflejo a partir de la posicion. */
static uint32_t calc_st(uint32_t idx)
{
    const int16_t *p = DP16(0x170 + (idx & 0xF8)), *sub = DP16(0xF0);
    float x = p[0], y = p[1], z = p[2], k;
    float X = x * mtx2[0][0] + y * mtx2[1][0] + z * mtx2[2][0] + mtx2[3][0] - sub[0];
    float Y = x * mtx2[0][1] + y * mtx2[1][1] + z * mtx2[2][1] + mtx2[3][1] - sub[1];
    float Z = x * mtx2[0][2] + y * mtx2[1][2] + z * mtx2[2][2] + mtx2[3][2] - sub[2];
    float d2 = X * X + Y * Y + Z * Z;
    /* D = 2^32 / (|v| en s8.8 * 0x300); S = v * D * mul */
    k = d2 > 0 ? frsqrt(d2) * (65536.0f / 0x300 / 256.0f) * (1 / 1.0f) : 0;
    return (uint32_t)(int)(X * k * (int16_t)cell16(0xEC)) << 16 | ((int)(Y * k * (int16_t)cell16(0xEE)) & 0xFFFF);
}

/* Camino lento de un triangulo: recorte, dos capas o reflejos. */
static PIECE void triangle(const uint32_t *p, int quad)
{
    int tex = (p[0] & 0x200) != 0, n = 3 + quad, i, all = 31, any = 0;
    uint32_t slot[4] = { p[1] >> 16 & 0xFFF, p[1] & 0xFFF, p[3] >> 16 & 0xFFF, p[3] & 0xFFF };
    uint32_t col[4] = { p[2] >> 16 & 255, p[2] >> 8 & 255, p[2] & 255, p[2] >> 24 }, st[4];
    const uint32_t *stp = p + 4;
    CV cv[4];
    for (i = 0; i < n; i++) {
        uint32_t k = (slot[i] - 0x600) / 40;
        if (slot[i] < 0x600 || k >= 32) return;
        slot[i] = k;
        all &= vtx[k].out; any |= vtx[k].out;
    }
    if (all) return;
    if (geom & 0x2000) { /* la cara trasera, sin dividir: det(x, y, w) */
        const DcVtx *a = &vtx[slot[0]];
        for (i = 1; i < n - 1; i++) {
            const DcVtx *b = &vtx[slot[i]], *c = &vtx[slot[i + 1]];
            if (a->x * (b->y * c->w - c->y * b->w) - a->y * (b->x * c->w - c->x * b->w)
                + a->w * (b->x * c->y - c->x * b->y) <= 0) break;
        }
        if (i == n - 1) return;
    }
    if (tex && (p[0] & 0x800)) {
        for (i = 0; i < n; i++) st[i] = calc_st(p[4 + i]);
        stp = st;
    } else if (tex) {
        st_setup();
        stp = dc_st_inset(st_wrap, p + 4, n, st);
    }
    for (i = 0; i < n; i++) {
        const DcVtx *v = &vtx[slot[i]];
        uint32_t c = lit[col[i] >> 2];
        cv[i].x = v->x; cv[i].y = v->y; cv[i].nd = v->nd; cv[i].w = v->w;
        cv[i].c[0] = c >> 16 & 255; cv[i].c[1] = c >> 8 & 255; cv[i].c[2] = c & 255; cv[i].c[3] = c >> 24;
        /* tambien sin perspectiva: el titulo pide 0..39 texeles por casilla de 40 */
        cv[i].s = tex ? (int16_t)(stp[i] >> 16) * (1 / 32.0f) : 0;
        cv[i].t = tex ? (int16_t)stp[i] * (1 / 32.0f) : 0;
    }
    mode_dirty = 1;
    if (!(any & 16)) { draw_poly(cv, n); return; }
    clip_tri(&cv[0], &cv[1], &cv[2]);
    if (quad) clip_tri(&cv[0], &cv[2], &cv[3]);
}

/* Triangulos seguidos con el mismo estado. Devuelve la primera orden que no lo es. */
static PIECE const uint32_t *triangles(const uint32_t *p, const uint32_t *end)
{
    static uint8_t vert[512]; /* direccion / 8 -> vertice; 255 = no cae en uno */
    static Mode md;
    static int ml;
    static float mk;
    static uint32_t col_and, col_or; /* atajo: color = luz & col_and | col_or; col_and = 0: no hay */
    float su, sv, ou, ov;
    int l, tex, fog, recv, bump;
    V *o, *lim;            /* ultimo escrito y tope; o avanza a (o + step) ^ flip: cola o memoria */
    uint32_t step, flip;
    if (!vert[0]) { memset(vert, 255, sizeof vert); for (int i = 0; i < 32; i++) vert[0xC0 + i * 5] = i; }
    if ((om_h >> 20 & 3) >= 2) goto skip;
again:
    tex = p[0] >> 9 & 1;
    if (dirty | (mat_textured ^ tex) | (mat_tile ^ cur_tile)) compile(tex, cur_tile);
    if (mode_dirty) {
        mode_dirty = 0;
        mk = tri_mode(&ml, &md);
        set_pt_scale(ml);
        if (!room(ml, 0)) goto skip;
        header(ml, &md, tex && have_tex, tex && have_tex && c1.off, &t0);
        RESHADE(); /* niebla y escala de alfa */
        col_and = 0;
        if (c1.plain && !fog_mode && !(geom & 0x10000)) {
            if (tiny(c1.a1)) { col_and = 0xFFFFFF; col_or = u8c(c1.a0 * pt_scale) << 24; }
            else if (tiny(c1.a0) && tiny(c1.a1 * pt_scale - 1)) { col_and = 0xFFFFFFFF; col_or = 0; }
        }
    }
    l = ml;
    fog = fog_mode == 1 || (geom & 0x10000);
    bump = dc_bump_live && !dc_shadow_kind && l == L_OP && tex && have_tex && t0.bump;
    recv = 0;
    if (dc_shadow_live && !dc_shadow_kind && l == L_OP) { recv = dc_shadow_batch(vtx); xm_which = 0; }
    if (tex) st_setup();
    su = uv0[0] * (1 / 32.0f); sv = uv0[2] * (1 / 32.0f); ou = uv0[1]; ov = uv0[3];
    if (l == L_OP) { o = (V *)pvr_dr_addr; lim = (V *)~0u; step = 0; flip = 32; }
    else { o = out[l].base + (int)out[l].n - 1; lim = out[l].base + out[l].max - 7; step = 32; flip = 0; }
#define FLUSH() do { if (flip) pvr_dr_addr = (uint32_t)o; else out[l].n = o + 1 - out[l].base; } while (0)
/* Un vertice: el color ya calculado, y a la cola (en memoria, pref solo adelanta la linea). */
#define EMIT(q, k, ci, st, c0) do { \
        uint32_t ci_ = (ci), tag_ = shade_gen | ci_; \
        struct Shaded *sh_ = &shaded[k]; \
        if (__builtin_expect(sh_->tag != tag_, 0)) { \
            sh_->tag = tag_; \
            if (col_and) { sh_->argb = (lit[ci_ >> 2] & col_and) | col_or; sh_->oargb = 0; } \
            else sh_->argb = shade(&c1, lit[ci_ >> 2], fog ? fog_at((q)->nd, (q)->iw) : 0, &sh_->oargb); \
        } \
        o = (V *)(((uint32_t)o + step) ^ flip); \
        if (!flip) dcache_alloc_block(o, 0); /* movca.l; el opaco va por las colas */ \
        if (tex) dc_vertex(o, (q), sh_, (st), mk, su, ou, sv, ov, (c0)); \
        else { \
            o->cmd = (c0); \
            o->x = (q)->sx; o->y = (q)->sy; o->z = (q)->iw * mk; \
            o->argb = sh_->argb; o->oargb = sh_->oargb; \
        } \
        sq_flush(o); \
    } while (0)
    for (;;) {
        uint32_t w0 = p[0], w1 = p[1], w3 = p[3], col = p[2], all, any;
        uint32_t k0 = vert[w1 >> 19 & 511], k1 = vert[w1 >> 3 & 511], k2 = vert[w3 >> 19 & 511], k3 = 0;
        int quad = !(w0 >> 24 & 1); /* B4 cuadrado, BF triangulo */
        const DcVtx *v0 = &vtx[k0], *v1 = &vtx[k1], *v2 = &vtx[k2], *v3 = v2;
        if (quad) { k3 = vert[w3 >> 3 & 511]; v3 = &vtx[k3]; }
        if ((k0 | k1 | k2 | k3) > 31) goto next;
        if (dc_shadow_kind) {
            dc_shadow_tri(vtx, (const uint8_t[4]){ k0, k1, k2, k3 }, 3 + quad, 0);
            xm_which = 0;
        }
        all = v0->out & v1->out & v2->out & v3->out;
        any = v0->out | v1->out | v2->out | v3->out;
        if (all) goto next;
        if ((any & 16) || two || (w0 & 0x800)) { /* recorte, dos capas o reflejos */
            FLUSH();
            triangle(p, quad);
            p += tex ? 8 : 4;
            if (p < end && (p[0] >> 24 == 0xB4 || p[0] >> 24 == 0xBF)) goto again;
            return p;
        }
        if (geom & 0x2000) {
            float x = v0->sx, y = v0->sy, x2 = v2->sx - x, y2 = v2->sy - y;
            if ((v1->sx - x) * y2 - (v1->sy - y) * x2 >= 0
                && (!quad || x2 * (v3->sy - y) - y2 * (v3->sx - x) >= 0)) goto next;
        }
        if (o > lim) { dc_gfx_stats.dropped++; goto next; }
        uint32_t stw[4];
        const uint32_t *sp = tex ? dc_st_inset(st_wrap, p + 4, 3 + quad, stw) : p + 4;
        if (quad) {
            EMIT(v1, k1, col >> 8 & 255, sp[1], PVR_CMD_VERTEX);
            EMIT(v0, k0, col >> 16 & 255, sp[0], PVR_CMD_VERTEX);
            EMIT(v2, k2, col & 255, sp[2], PVR_CMD_VERTEX);
            EMIT(v3, k3, col >> 24, sp[3], PVR_CMD_VERTEX_EOL);
        } else {
            EMIT(v0, k0, col >> 16 & 255, sp[0], PVR_CMD_VERTEX);
            EMIT(v1, k1, col >> 8 & 255, sp[1], PVR_CMD_VERTEX);
            EMIT(v2, k2, col & 255, sp[2], PVR_CMD_VERTEX_EOL);
        }
        dc_gfx_stats.verts += 3 + quad;
        dc_gfx_stats.tris += 1 + quad;
        if (recv) {
            dc_shadow_tri(vtx, (const uint8_t[4]){ k0, k1, k2, k3 }, 3 + quad, mk);
        }
        if (bump) {
            const DcVtx *q[4] = { v0, v1, v2, v3 };
            const uint8_t *od = quad ? (const uint8_t *)"\1\0\2\3" : (const uint8_t *)"\0\1\2";
            float pp[4][3], uv[4][2];
            uint32_t li[4];
            for (int i = 0; i < 3 + quad; i++) {
                const DcVtx *a = q[od[i]];
                uint32_t st = sp[od[i]];
                li[i] = lit[(col >> (16 - 8 * od[i] & 31) & 255) >> 2]; /* 16, 8, 0, 24 */
                pp[i][0] = a->x; pp[i][1] = a->y; pp[i][2] = a->w;
                uv[i][0] = (int16_t)(st >> 16) * su + ou; uv[i][1] = (int16_t)st * sv + ov;
            }
            dc_bump_poly((const float (*)[3])pp, (const float (*)[2])uv, li, 3 + quad, mk, &t0);
        }
    next:
        p += tex ? 8 : 4;
        if (p >= end || (p[0] >> 24 != 0xB4 && p[0] >> 24 != 0xBF)) { FLUSH(); return p; }
        if ((int)(p[0] >> 9 & 1) != tex) { FLUSH(); goto again; }
    }
#undef EMIT
#undef FLUSH
skip:
    return p + (p[0] & 0x200 ? 8 : 4);
}

/* --- rectangulos ------------------------------------------------------------------------------ */
static float z_front(void) /* profundidad del proximo 2D */
{
    float z;
    if (seen3d && z_2d < 32768 * z_epoch) z_2d = 32768 * z_epoch;
    z = z_2d;
    z_2d *= 1.00001f;
    return z;
}

/* En pixeles del juego; s y t en texeles. z = 0: 2D en el orden de la lista. */
static void rect(float x0, float y0, float x1, float y1, float s0, float t0_, float s1, float t1_, int flip,
                 int tex, float z, uint32_t color)
{
    Mode m = { PVR_DEPTHCMP_GEQUAL, 0, 0, 0 };
    float ds, dt, sx0 = s0, sx1 = s1, ty0 = t0_, ty1 = t1_;
    int l = pick_list(), i, pass;
    uint32_t c, off;
    if (x1 <= x0 || y1 <= y0) return;
    mode_dirty = 1;
    ds = (s1 - s0) / (flip ? y1 - y0 : x1 - x0);
    dt = (t1_ - t0_) / (flip ? x1 - x0 : y1 - y0);
    if (x0 < sc_x0) { if (flip) ty0 += (sc_x0 - x0) * dt; else sx0 += (sc_x0 - x0) * ds; x0 = sc_x0; }
    if (y0 < sc_y0) { if (flip) sx0 += (sc_y0 - y0) * ds; else ty0 += (sc_y0 - y0) * dt; y0 = sc_y0; }
    if (x1 > sc_x1) { if (flip) ty1 += (sc_x1 - x1) * dt; else sx1 += (sc_x1 - x1) * ds; x1 = sc_x1; }
    if (y1 > sc_y1) { if (flip) sx1 += (sc_y1 - y1) * ds; else ty1 += (sc_y1 - y1) * dt; y1 = sc_y1; }
    if (x1 <= x0 || y1 <= y0) return;
    if (z == 0) {
        z = z_front();
        m.nowrite = l == L_TR;
    } else {
        m.nowrite = !(om_l & 0x20);
        if (!(om_l & 0x10)) z = z_front();
    }
    set_pt_scale(l);
    for (pass = 0; pass <= (tex && two ? 1 : 0); pass++) {
        const Coef *cf = pass ? &c2 : &c1;
        const float *uv = pass ? uv1 : uv0;
        int ll = pass ? L_TR : l, tx = tex && have_tex;
        if (pass) { m.pass2 = 1; m.nowrite = 1; if (l != L_TR) m.cmp = PVR_DEPTHCMP_EQUAL; pt_scale = 1; }
        if (!room(ll, 4)) return;
        header(ll, &m, tx, tx && cf->off, pass ? &t1 : &t0);
        c = shade(cf, color, 0, &off);
        for (i = 0; i < 4; i++) {
            V *v = vnext(ll);
            float s = (flip ? i >> 1 : i & 1) ? sx1 : sx0, t = (flip ? i & 1 : i >> 1) ? ty1 : ty0;
            v->cmd = i == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
            v->x = (i & 1 ? x1 : x0) * RX; v->y = (i >> 1 ? y1 : y0) * RY; v->z = z;
            v->u = s * uv[0] + uv[1]; v->v = t * uv[2] + uv[3];
            v->argb = c; v->oargb = off;
            vdone(ll, v);
        }
        dc_gfx_stats.verts += 4;
    }
    dc_gfx_stats.tris += 2;
}

/* Profundidad de primitiva (s15 de la N64) -> 1/w con la proyeccion actual: z = A*w + B. */
static float prim_iw(void)
{
    float ww = mvp[0][3] * mvp[0][3] + mvp[1][3] * mvp[1][3] + mvp[2][3] * mvp[2][3], A, B, ndc, iw;
    if (ww < 1e-9f || vp[2] == 0) return 0;
    A = (mvp[0][2] * mvp[0][3] + mvp[1][2] * mvp[1][3] + mvp[2][2] * mvp[2][3]) / ww;
    B = mvp[3][2] - A * mvp[3][3];
    ndc = ((primz >> 16) * (1 / 32768.0f) - vp[6]) / vp[2];
    if (B == 0) return 0;
    iw = (ndc - A) / B;
    return iw > 1 / 32768.0f ? iw * DEPTH_K * z_epoch : 2.0f * z_epoch;
}

static PIECE void texrect(const uint32_t *p, int flip)
{
    float x1 = (p[0] >> 12 & 0xFFF) * 0.25f, y1 = (p[0] & 0xFFF) * 0.25f;
    float x0 = (p[1] >> 12 & 0xFFF) * 0.25f, y0 = (p[1] & 0xFFF) * 0.25f;
    float s = (int16_t)(p[2] >> 16) * (1 / 32.0f), t = (int16_t)p[2] * (1 / 32.0f);
    float ds = (int16_t)(p[3] >> 16) * (1 / 1024.0f), dt = (int16_t)p[3] * (1 / 1024.0f);
    int cyc = om_h >> 20 & 3;
    if (cyc == 2) { ds *= 0.25f; x1 += 1; y1 += 1; } /* COPY: bordes incluidos */
    if (om_h >> 12 & 3) { s -= 0.5f * ds; t -= 0.5f * dt; } /* la N64 muestrea en la esquina del pixel */
    compile(1, p[1] >> 24 & 7);
    if (!have_tex) return;
    rect(x0, y0, x1, y1, s, t, s + ds * (flip ? y1 - y0 : x1 - x0), t + dt * (flip ? x1 - x0 : y1 - y0), flip, 1,
         (om_l & 0x14) == 0x14 ? prim_iw() : 0, 0xFFFFFFFF);
}

static void fillrect(uint32_t w0, uint32_t w1)
{
    float x1 = (w0 >> 12 & 0xFFF) * 0.25f, y1 = (w0 & 0xFFF) * 0.25f;
    float x0 = (w1 >> 12 & 0xFFF) * 0.25f, y0 = (w1 & 0xFFF) * 0.25f;
    if ((om_h >> 20 & 3) == 3) {
        uint32_t c = fillc & 0xFFFF, h = om_h, lw = om_l;
        if (fillc == 0xFFFCFFFC) { /* borrado de Z: franja nueva si la actual ya tiene 3D */
            if (seen3d) {
                z_front();
                seen3d = 0;
                mode_dirty = 1;
                z_epoch *= 65536.0f;
            }
            return;
        }
        c = (c & 0xF800) << 8 | (c & 0x07C0) << 5 | (c & 0x3E) << 2;
        c |= c >> 5 & 0x070707;
        x1 += 1; y1 += 1;
        /* un material plano para el relleno */
        pc1 = &own1;
        memset(&c1, 0, sizeof c1);
        c1.plain = 1; c1.a0 = 255;
        two = blended = fog_mode = uses_t0a = need_t1a = 0;
        om_h = om_l = 0;
        rect(x0, y0, x1, y1, 0, 0, 0, 0, 0, 0, 0, c);
        om_h = h; om_l = lw;
        dirty = DIRTY_COEF | DIRTY_TEX;
        return;
    }
    compile(0, cur_tile);
    rect(x0, y0, x1, y1, 0, 0, 0, 0, 0, 0, 0, 0xFFFFFFFF);
}

/* --- matrices y vertices --------------------------------------------------------------------------- */
static void load_mtx(float m[4][4], const uint32_t *s) /* mitades enteras y luego fraccionarias */
{
    for (int i = 0; i < 16; i++) {
        int sh = i & 1 ? 0 : 16;
        m[i >> 2][i & 3] = (int32_t)((s[i >> 1] >> sh) << 16 | (s[8 + (i >> 1)] >> sh & 0xFFFF)) * (1 / 65536.0f);
    }
}

/* XMTRX = matriz * viewport en 640x480; la tercera salida es z + w. */
static void set_xmtrx(float m[4][4], float ox, float oy, float oz)
{
    static matrix_t x;
    float sx = vp[0] * RX, sy = vp[1] * RY, tx = vp[4] * RX, ty = vp[5] * RY;
    for (int i = 0; i < 4; i++) {
        float a = m[i][0], b = m[i][1], c = m[i][2], w = m[i][3];
        if (i == 3) {
            a += ox * m[0][0] + oy * m[1][0] + oz * m[2][0]; b += ox * m[0][1] + oy * m[1][1] + oz * m[2][1];
            c += ox * m[0][2] + oy * m[1][2] + oz * m[2][2]; w += ox * m[0][3] + oy * m[1][3] + oz * m[2][3];
        }
        x[i][0] = a * sx + w * tx; x[i][1] = b * sy + w * ty; x[i][2] = c + w; x[i][3] = w;
    }
    mat_load((const matrix_t *)&x);
}

static void use_mvp(int origin)
{
    static float o[3];
    float n[3] = { 0, 0, 0 };
    if (origin) { n[0] = (int16_t)cell16(0x128); n[1] = (int16_t)cell16(0x12A); n[2] = (int16_t)cell16(0x12C); }
    if (xm_which == 1 && n[0] == o[0] && n[1] == o[1] && n[2] == o[2]) return;
    memcpy(o, n, sizeof o);
    set_xmtrx(mvp, n[0], n[1], n[2]);
    xm_which = 1;
}

static PIECE void load_vtx(uint32_t w0, uint32_t w1)
{
    uint32_t a = w0 >> 8 & 0xFFF, n = w1 >> 24 & 0x7F, i;
    const int16_t (*src)[4] = (const int16_t (*)[4])(dmem + a);
    static int16_t tmp[32][4];
    if (n > 32) n = 32;
    if (!n || a + n * (w0 & 0x400000 ? 2 : 8) > 0x1000) return;
    if (w0 & 0x400000) { /* por indice, vertices de 6 bytes */
        const int16_t (*base)[3] = RAM(D32(0x154));
        const uint16_t *idx = (const uint16_t *)(dmem + a);
        for (i = 0; i < n; i++) {
            const int16_t *v = base[idx[i]];
            tmp[i][0] = v[0]; tmp[i][1] = v[1]; tmp[i][2] = v[2];
        }
        src = (const int16_t (*)[4])tmp;
    }
    use_mvp(1);
    dc_vtx_xform(vtx, src, n);
    RESHADE();
    dc_shadow_dirty();
}

/* 05:18, piel de dos huesos: los vertices marcados se transforman con la segunda matriz. */
static void gen_vertices(uint32_t mask)
{
    int i = 0, n;
    if (!mask) return;
    set_xmtrx(mtx2, 0, 0, 0);
    xm_which = 2;
    RESHADE();
    dc_shadow_dirty();
    while (mask >> i) {
        if (!(mask >> i & 1)) { i++; continue; }
        for (n = 1; i + n < 32 && (mask >> (i + n) & 1); n++) ;
        dc_vtx_xform(&vtx[i], (const int16_t (*)[4])DP16(0x170 + i * 8), n);
        i += n;
        if (i >= 32) break;
    }
}

/* --- luces ---------------------------------------------------------------------------------------------- */
static inline uint32_t mul_rgba(uint32_t argb, uint32_t rgba) /* por canal, >> 8 */
{
    return ((argb >> 24) * (rgba & 255) >> 8) << 24 | ((argb >> 16 & 255) * (rgba >> 24) >> 8) << 16
         | ((argb >> 8 & 255) * (rgba >> 16 & 255) >> 8) << 8 | (argb & 255) * (rgba >> 8 & 255) >> 8;
}

static PIECE void colors565(uint32_t a, uint32_t n)
{
    uint16_t *s = (uint16_t *)(dmem + a);
    uint32_t *d = (uint32_t *)(dmem + a);
    if (a & 3) return;
    if (n > (0x588 - a) >> 2) n = (0x588 - a) >> 2;
    while (n--) { /* de atras adelante: crece en el sitio */
        uint32_t v = s[n];
        d[n] = 0xFF000000u | (v & 0x1F) << 19 | (v & 0x7E0) << 5 | (v >> 8 & 0xF8);
    }
}

/* Vertices seguidos con la misma direccion/posicion de luz (5B0/5B4 eligen hueso). */
static void light_runs(float (*acc)[4], int n, const uint8_t *lp, DcLight *l, int point, int ov1)
{
    int i = 0, k;
    while (i < n) {
        uint32_t b = i < 32 ? D32(0x5B0) >> i & 1 : D32(0x5B4) >> (i - 32) & 1;
        const int16_t *pos = (const int16_t *)(lp - (b && (!point || ov1) ? 8 : 16));
        for (k = i + 1; k < n && (k < 32 ? D32(0x5B0) >> k & 1 : D32(0x5B4) >> (k - 32) & 1) == b; k++) ;
        l->x = pos[0]; l->y = pos[1]; l->z = pos[2]; l->zero = 0;
        if (!point) dc_light_dir(acc + i, (const int8_t (*)[4])(dmem + 0x380 + i * 4), k - i, l);
        else dc_light_point(acc + i, dmem + 0x380 + (ov1 ? i : i * 4 + 3), k - i, l);
        i = k;
    }
}

static PIECE void lighting(uint32_t w0, uint32_t w1)
{
    static float acc[64][4], add[64][4];
    uint32_t a = w0 >> 8 & 0xFFC, n = w1 >> 24 & 0x7F, f0 = D32(0x158), i;
    int ov1 = w0 >> 22 & 1, adds = 0, L;
    const uint8_t (*rgba)[4] = (const uint8_t (*)[4])(dmem + a);
    float fr = f0 >> 24, fg = f0 >> 16 & 255, fb = f0 >> 8 & 255, fa = (f0 & 255) * (1 / 256.0f);
    const uint8_t *lp = dmem + 0xB10;

    RESHADE();
    if (w0 >> 23 & 1) colors565(a, n);
    if (D32(0x15C) != f0) unhandled(0xBC00015C); /* el juego siempre los pone iguales */
    if ((w1 >> 24 | light_n) & 0x80) { /* sin luces: solo el factor */
        n = (n + 3) & ~3;
        if (n > 64) n = 64;
        if (f0 == 0xFFFFFFFF) /* lo normal; el original deja 254 de 255 */
            for (i = 0; i < n; i++) {
                uint32_t c = *(const uint32_t *)rgba[i];
                c = (c & 0xFF00FF00u) | (c & 0xFF) << 16 | (c >> 16 & 0xFF);
                lit[i] = c - ((c >> 7 | c >> 6 | c >> 5 | c >> 4 | c >> 3 | c >> 2 | c >> 1 | c) & 0x01010101);
            }
        else for (i = 0; i < n; i++) {
            const uint8_t *c = rgba[i];
            lit[i] = mul_rgba((uint32_t)c[3] << 24 | c[0] << 16 | c[1] << 8 | c[2], f0);
        }
        return;
    }
    n = ((n * 4 + 4) & ~7) >> 2;
    if (n > 64) n = 64;
    if (!n) return;
    { /* las ambientales juntas, como valor de partida */
        uint32_t ar = 0, ag = 0, ab = 0;
        float r, g, b;
        for (L = light_n; L > 0 && lp < dmem + 0xFF8; L--, lp += 0x18)
            if (lp[3] == 0) { ar += lp[0]; ag += lp[1]; ab += lp[2]; }
        r = ar * fr * (1 / 65536.0f); g = ag * fg * (1 / 65536.0f); b = ab * fb * (1 / 65536.0f);
        for (i = 0; i < n; i++) { acc[i][0] = r; acc[i][1] = g; acc[i][2] = b; acc[i][3] = fa; }
        lp = dmem + 0xB10;
    }
    for (L = light_n; L > 0 && lp < dmem + 0xFF8; L--, lp += 0x18) {
        float r = lp[0], g = lp[1], b = lp[2];
        if (lp[3] == 0) continue;
        if (lp[3] == 1 && !ov1) {
            const float k = 1 / 274877906944.0f; /* 2^-38 */
            DcLight l = { 0 };
            l.r = r * fr * k; l.g = g * fg * k; l.b = b * fb * k;
            light_runs(acc, n, lp, &l, 0, 0);
        } else {
            const float k = 1 / 65536.0f;
            DcLight l = { 0 };
            l.slope = -(4294967296.0f - (float)*(const uint32_t *)(lp + 4)) * (1 / 4294967296.0f);
            l.pos = (const int16_t (*)[4])DP16(0x170);
            l.stride = ov1 ? 1 : 4;
            if (lp[3] == 4 && ov1) { /* suma sin pasar por el color del vertice */
                if (!adds) memset(add, 0, n * sizeof add[0]);
                adds = 1;
                l.r = r; l.g = g; l.b = b;
                light_runs(add, n, lp, &l, 1, ov1);
            } else {
                l.r = r * fr * k; l.g = g * fg * k; l.b = b * fb * k;
                light_runs(acc, n, lp, &l, 1, ov1);
            }
        }
    }
    D32(0x5B0) = D32(0x5B4) = 0;
    if (!light_n) { memset(lit, 0, n * 4); return; }
    dc_light_end(lit, (const float (*)[4])acc, rgba, n);
    if (adds)
        for (i = 0; i < n; i++) {
            uint32_t c = lit[i];
            lit[i] = (c & 0xFF000000u) | u8c((c >> 16 & 255) + add[i][0]) << 16
                   | u8c((c >> 8 & 255) + add[i][1]) << 8 | u8c((c & 255) + add[i][2]);
        }
    if (ov1 && D32(0x5A8) != 0xFFFFFFFFu)
        for (i = 0; i < n; i++) lit[i] = mul_rgba(lit[i], D32(0x5A8));
}

/* --- DMA y MOVEMEM ------------------------------------------------------------------------------------------- */
static void dma(uint32_t dst, uint32_t len, uint32_t src)
{
    if ((src & 0xFFFFFF) < 0x10000) return;
    if (dst + len > 0x1000) len = 0x1000 - dst;
    if (((dst | src | len) & 7) == 0) dc_copy8(dmem + dst, RAM(src), len >> 3);
    else memcpy(dmem + dst, RAM(src), len);
}

/* Lee de la cadena de trozos de 0x100 bytes que puso la orden 02 (celdas FD4, FD8, FDC). */
static void dma_chain(uint32_t dst, uint32_t len)
{
    for (;;) {
        uint32_t left = D32(0xFDC), n = len < left ? len : left, nx;
        dma(dst, n, D32(0xFD4));
        dst += n; len -= n;
        D32(0xFD4) += n; D32(0xFDC) = left - n;
        if (left != n) return;
        nx = D32(0xFD8) & 0xFFFFFF;
        if (nx < 0x10000) return;
        D32(0xFD8) = *(uint32_t *)RAM(nx);
        D32(0xFDC) = 0x100;
        D32(0xFD4) = nx + 8;
        if (!len) return;
    }
}

static PIECE void movemem(uint32_t w0, uint32_t w1)
{
    if (w0 & 0xFF) {
        if (w1 & 0xFFFFFF) dma(w0 >> 8 & 0xFFF, ((w0 & 0xFF) | 7) + 1, w1);
        else dma_chain(w0 >> 8 & 0xFFF, (w0 & 0xFF) + 1);
    }
    switch (w0 >> 20 & 3) {
    case 0:
        if (w0 == 0x0101300F) { /* viewport */
            const int16_t *v = RAM(w1);
            for (int i = 0; i < 8; i++) vp[i] = v[i] * (i & 2 ? 1 / 1024.0f : 0.25f);
            D32(0x130) = (uint32_t)(uint16_t)v[0] << 16 | (uint16_t)v[1];
            xm_which = 0;
        } else if (w0 == 0x0105C03F) {
            load_mtx(mvp, RAM(w1));
            xm_which = 0;
        } else if (w0 == 0x010E403F)
            load_mtx(mtx2, RAM(w1));
        break;
    case 1: load_vtx(w0, w1); break;
    case 2: lighting(w0, w1); break;
    case 3: light_n = w1 >> 24; break;
    }
}

/* --- 05: carteles y particulas ------------------------------------------------------------------------------------ */
static PIECE void billboard(const uint32_t *p)
{
    uint32_t k = (p[0] >> 5 & 0x7F8) / 40, vpw = D32(0x130);
    const DcVtx *v = &vtx[k & 31];
    int flip = p[0] & 1;
    float mx = (float)((p[5] & 0xFFFF0000u) | p[6] >> 16), my = (float)(p[5] << 16 | (p[6] & 0xFFFF));
    float px = p[3] >> 16, py = p[3] & 0xFFFF, ox, oy, sw = (p[4] >> 16) * (1 / 32.0f), th = (p[4] & 0xFFFF) * (1 / 32.0f);
    float x = v->sx / RX, y = v->sy / RY, s0 = -0.5f, s1 = sw - 0.5f, t0_ = -0.5f, t1_ = th - 0.5f;
    if (v->nd <= NEAR_EPS) return;
    if (flip) { ox = px; px = py; py = ox; }
    ox = px * (vpw >> 17) * mx * v->iw * (1 / 65536.0f / 4); /* 10.2 -> pixeles */
    oy = py * (vpw >> 1 & 0x7FFF) * my * v->iw * (1 / 65536.0f / 4);
    if (ox < 0.25f || oy < 0.25f) return;
    if (p[0] & 2) { s0 = sw - 0.5f; s1 = -0.5f; }
    if (p[0] & 4) { t0_ = th - 0.5f; t1_ = -0.5f; }
    if (prim != p[7]) { prim = p[7]; dirty |= DIRTY_COEF; }
    if (geom & 0x10000) {
        uint32_t f = (p[2] & 0xFFFFFF00u) | (fog_at(v->nd, v->iw) * 255 >> 8);
        if (f != fogc) fogc = f;
    }
    compile(1, cur_tile);
    if (have_tex)
        rect(x - ox, y - oy, x + ox, y + oy, s0, t0_, s1, t1_, flip, 1, v->iw * DEPTH_K * z_epoch, 0xFFFFFFFF);
}

/* Color de las particulas en funcion de PRIM: afin por canal, salvo combinaciones raras. */
static struct { int ok, l; Mode m; int base[4], gain[4]; uint32_t off; } pt;
static void particle_material(void)
{
    static const uint32_t probe[3] = { 0xFFFFFFFF, 0, 0x80808080 };
    uint32_t c[3], off[3], save = prim;
    int i, k;
    dirty |= DIRTY_COEF;
    for (i = 2; i >= 0; i--) { /* termina con blanco: la cabecera depende de que el alfa de la textura cuente */
        prim = probe[i];
        dirty |= DIRTY_COEF;
        compile(1, 0);
        pt.l = pick_list();
        set_pt_scale(pt.l);
        c[i] = shade(&c1, 0xFFFFFFFF, 0, &off[i]);
    }
    prim = save;
    dirty |= DIRTY_COEF;
    pt.off = off[0];
    pt.ok = !two && off[0] == off[1];
    for (k = 0; k < 4; k++) {
        int hi = c[0] >> (24 - 8 * k) & 255, lo = c[1] >> (24 - 8 * k) & 255, mid = c[2] >> (24 - 8 * k) & 255;
        pt.base[k] = lo * 256; pt.gain[k] = (hi - lo) * 257 / 255;
        if (abs(lo + (hi - lo) * 128 / 255 - mid) > 2) pt.ok = 0;
    }
    pt.m = (Mode){ PVR_DEPTHCMP_GEQUAL, !(om_l & 0x20), 0, 0 };
}

static PIECE void particles(const uint32_t *p)
{
    uint32_t vpw = D32(0x130), mp = D32(0x5C8);
    float vx = vpw >> 17, vy = vpw >> 1 & 0x7FFF;
    float maxx = (float)(int)((p[0] & 0xFFFF) * vx * (1 / 65536.0f)), maxy = (float)(int)((p[1] >> 16) * vy * (1 / 65536.0f));
    float kx = (float)((p[4] & 0xFFFF0000u) | p[5] >> 16) * (p[7] >> 16) * vx * (1 / 4294967296.0f);
    float ky = (float)(p[4] << 16 | (p[5] & 0xFFFF)) * (p[7] & 0xFFFF) * vy * (1 / 4294967296.0f);
    float sw = (float)((p[6] & 0xFFFF0000u) | mp >> 16) * (1 / 2097152.0f);
    float th = (float)(p[6] << 16 | (mp & 0xFFFF)) * (1 / 2097152.0f);
    float cx = vp[4] * RX, cy = vp[5] * RY, rx = 2 * fabsf(vp[0]) * RX, ry = 2 * fabsf(vp[1]) * RY;
    float X0 = sc_x0 * RX, Y0 = sc_y0 * RY, X1 = sc_x1 * RX, Y1 = sc_y1 * RY, u0, v0_, u1, v1_, zk = DEPTH_K * z_epoch;
    float hx = RX * 0.25f, hy = RY * 0.25f;
    int count = p[0] >> 16 & 255, boxes = p[9] & 255, i, b, fast;
    uint32_t a = p[2], tint[64], uva, uvb, uvc, spr = 0; /* spr: color del ultimo sprite */
    uint8_t known[64];
    int any = 0;
    static DcVtx o[32] __attribute__((aligned(32)));
    if (maxx < 4) maxx = 4;
    if (maxy < 4) maxy = 4;
    kx *= hx; ky *= hy; maxx *= hx; maxy *= hy;
    if (boxes > 0x3D) boxes = 0x3D;
    use_mvp(0);
    memset(known, 0, sizeof known);
    particle_material();
    if (!have_tex) return;
    fast = pt.ok && (om_l & 0x10);
    if (fast) {
        header(pt.l, &pt.m, 1, c1.off, &t0);
        mode_dirty = 1;
    }
    u0 = -0.5f * uv0[0] + uv0[1]; u1 = (sw - 0.5f) * uv0[0] + uv0[1];
    v0_ = -0.5f * uv0[2] + uv0[3]; v1_ = (th - 0.5f) * uv0[2] + uv0[3];
    uva = PVR_PACK_16BIT_UV(u0, v0_); uvb = PVR_PACK_16BIT_UV(u1, v0_); uvc = PVR_PACK_16BIT_UV(u1, v1_);
    for (; count > 0; count--, a += 0x100) {
        const int16_t (*v)[4] = RAM(a);
        uint32_t mask = p[8];
        for (b = 0; b < boxes; b++) { /* cajas que ocultan */
            const int16_t *lim = DP16(0xC28 + b * 16);
            for (i = 0; i < 32; i++)
                if (v[i][0] >= lim[0] && v[i][0] < lim[4] && v[i][1] >= lim[1] && v[i][1] < lim[5]
                    && v[i][2] >= lim[2] && v[i][2] < lim[6]) mask &= ~(1u << i);
        }
        if (!mask) continue;
        if (fast && !room(pt.l, 128)) break;
        dc_vtx_xform(o, v, 32);
        for (i = 0; mask; i++, mask >>= 1) {
            const uint8_t *raw = (const uint8_t *)v[i];
            const DcVtx *q = &o[i];
            const uint16_t *sz;
            float x, y, ox, oy, iw;
            uint32_t c, k;
            if (!(mask & 1) || q->nd <= NEAR_EPS || q->nd > 2 * q->w) continue;
            x = q->sx; y = q->sy; iw = q->iw;
            if (fabsf(x - cx) > rx || fabsf(y - cy) > ry) continue;
            sz = (const uint16_t *)(dmem + 0x480 + (raw[6] & 0xFE));
            ox = kx * sz[0] * iw; oy = ky * sz[1] * iw;
            ox = ox < 4 * hx ? 4 * hx : ox > maxx ? maxx : ox;
            oy = oy < 4 * hy ? 4 * hy : oy > maxy ? maxy : oy;
            if (x + ox <= X0 || x - ox >= X1 || y + oy <= Y0 || y - oy >= Y1) continue;
            k = raw[7] >> 2;
            if (!known[k]) {
                known[k] = 1;
                c = *(uint32_t *)(dmem + 0x380 + k * 4); /* bytes R G B A */
                c = mul_rgba((c & 0xFF00FF00u) | (c & 0xFF) << 16 | (c >> 16 & 0xFF), p[3]);
                if (!fast) c = c << 8 | c >> 24; /* ARGB -> RGBA, como PRIM */
                else
                    c = (uint32_t)((pt.base[0] + pt.gain[0] * (int)(c >> 24)) >> 8) << 24
                      | (uint32_t)((pt.base[1] + pt.gain[1] * (int)(c >> 16 & 255)) >> 8) << 16
                      | (uint32_t)((pt.base[2] + pt.gain[2] * (int)(c >> 8 & 255)) >> 8) << 8
                      | (uint32_t)((pt.base[3] + pt.gain[3] * (int)(c & 255)) >> 8);
                tint[k] = c;
            }
            c = tint[k];
            if (fast && x - ox >= X0 && x + ox <= X1 && y - oy >= Y0 && y + oy <= Y1) {
                float *d;
                if (c != spr || !any) { /* la cabecera lleva el color */
                    uint32_t *h = (uint32_t *)vnext(pt.l);
                    const uint32_t *w = out[pt.l].hdr;
                    spr = c; any = 1;
                    if (pt.l != L_OP) dcache_alloc_block(h, 0); /* movca.l; el opaco va por las colas */
                    h[0] = (w[0] & ~2u) | 0x20000001u; h[1] = w[1]; h[2] = w[2]; h[3] = w[3];
                    h[4] = c; h[5] = pt.off; h[6] = h[7] = 0;
                    vdone(pt.l, (V *)h);
                }
                d = (float *)vnext(pt.l);
                if (pt.l != L_OP) dcache_alloc_block(d, 0);
                *(uint32_t *)d = PVR_CMD_VERTEX_EOL;
                d[3] = d[6] = iw *= zk;
                d[1] = x - ox; d[2] = d[5] = y - oy;
                d[4] = d[7] = x + ox;
                vdone(pt.l, (V *)d); d = (float *)vnext(pt.l);
                if (pt.l != L_OP) dcache_alloc_block(d, 0);
                d[0] = y + oy; d[1] = iw; d[2] = x - ox; d[3] = y + oy;
                d[4] = 0; ((uint32_t *)d)[5] = uva; ((uint32_t *)d)[6] = uvb; ((uint32_t *)d)[7] = uvc;
                vdone(pt.l, (V *)d);
                dc_gfx_stats.verts += 4;
                dc_gfx_stats.tris += 2;
                continue;
            }
            if (fast) { /* a caballo del borde: por el camino general */
                c = *(uint32_t *)(dmem + 0x380 + k * 4);
                c = mul_rgba((c & 0xFF00FF00u) | (c & 0xFF) << 16 | (c >> 16 & 0xFF), p[3]);
                c = c << 8 | c >> 24;
            }
            if (c != prim) { prim = c; dirty |= DIRTY_COEF; }
            if (any) out[pt.l].hdr[0] = 0; /* la ultima cabecera es de sprite */
            compile(1, 0);
            rect((x - ox) / RX, (y - oy) / RY, (x + ox) / RX, (y + oy) / RY, -0.5f, -0.5f, sw - 0.5f, th - 0.5f, 0, 1,
                 iw * zk, 0xFFFFFFFF);
            if (fast) { header(pt.l, &pt.m, 1, c1.off, &t0); any = 0; }
        }
    }
    if (any) out[pt.l].hdr[0] = 0;
}

/* 05:27: la fisica de las particulas la hace el RSP y vuelve a la RAM. */
static uint32_t part_clock;
static PIECE void particle_step(const uint32_t *p)
{
    uint32_t live, dead = 0, dt = p[0] & 0xFFFF, M = p[5] & 0xFFFF, i;
    if ((p[3] & 0xFFFFFF) < 0x10000 || (p[2] & 0xFFFFFF) < 0x10000) return;
    dma(0xC10, 8, p[3]);
    if (!(live = D32(0xC10))) return;
    dma(0x170, 256, p[2]);
    part_clock += 137;
    /* Lo que no cambia de una particula a otra, fuera del bucle: las tablas de velocidad activas. */
    struct { uint16_t base; uint8_t mode, k; } tab[2]; /* mode: 0 la propia, 1 por edad, 2 la que diga */
    int nt = 0;
    for (int k = 0; k < 2; k++)
        if (M & (k ? 0x1C00 : 0x380))
            tab[nt++] = (typeof(tab[0])){ k ? 0x480 : 0x380, M & (k ? 0x1000 : 0x200) ? 0 : M & (k ? 0x400 : 0x80) ? 1 : 2, k };
    const int32_t vx = (int16_t)(p[4] >> 16), vy = (int16_t)p[4], vz = (int16_t)(p[5] >> 16);
    for (i = 0; i < 32; i++) {
        int16_t *v = DP16(0x170 + i * 8);
        uint16_t *li = (uint16_t *)DP16(0xB00 + i * 8);
        uint8_t *lb = (uint8_t *)li;
        uint32_t F, off, X, Y, Z;
        int guard, end = 0;
        if (!(live >> i & 1)) continue;
        F = (((uint32_t)li[0] << 12) + li[1] * dt) >> 12 & 0xFFFF;
        if (!(M & 0x2000))
            for (guard = 0; guard < 8; guard++) {
                F = (((uint32_t)li[0] << 12) + li[1] * dt) >> 12 & 0xFFFF;
                if ((int16_t)(F + 0xF000) < 0) {
                    li[0] = F;
                    if (M & 0x40) ((uint8_t *)v)[6] = F >> 4 & 0xFC;
                    if (M & 0x20) ((uint8_t *)v)[7] = F >> 4 & 0xFC;
                    break;
                }
                li[0] = 0;
                if (M & 0x4000) { /* renace en un sitio al azar */
                    uint32_t c = part_clock * 1664525u + i * 1013904223u;
                    const uint16_t *q = (uint16_t *)DP16(0xC18);
                    v[0] = (c & q[0]) + q[4]; v[1] = (c >> 3 & q[1]) + q[5]; v[2] = (c >> 9 & q[2]) + q[6];
                    v[3] = ((uint16_t)v[3] & q[3]) + q[7];
                } else { dead |= 1u << i; end = 1; break; }
            }
        if (end) continue;
        /* v += dt * (velocidad comun + tablas): sumar antes y multiplicar una vez da lo mismo (modulo 2^32) */
        int32_t sx = vx, sy = vy, sz = vz;
        for (int j = 0; j < nt; j++) {
            off = tab[j].mode == 0 ? i * 8 : tab[j].mode == 1 ? (F >> 4 & 0xF8) : (uint32_t)lb[4 + tab[j].k] << 3;
            if (tab[j].base + off + 6 > 0x1000) continue;
            const int16_t *t = DP16(tab[j].base + off);
            sx += t[0]; sy += t[1]; sz += t[2];
        }
        X = ((uint32_t)(uint16_t)v[0] << 12) + (uint32_t)sx * dt;
        Y = ((uint32_t)(uint16_t)v[1] << 12) + (uint32_t)sy * dt;
        Z = ((uint32_t)(uint16_t)v[2] << 12) + (uint32_t)sz * dt;
        v[0] = X >> 12; v[1] = Y >> 12; v[2] = Z >> 12;
        if (M & 8) { /* caja que se repite */
            const int16_t *bx = DP16(0xC00);
            for (int k = 0; k < 3; k++) {
                if (v[k] < bx[k]) v[k] += bx[k + 4];
                else if (v[k] >= bx[k] + bx[k + 4]) v[k] -= bx[k + 4];
            }
        }
    }
    memcpy(RAM(p[2]), dmem + 0x170, 256);
    if (!(M & 4)) {
        *(uint32_t *)RAM(p[3]) = live & ~dead;
        if ((p[1] >> 8) >= 0x10000) memcpy(RAM(p[1] >> 8), dmem + 0xB00, 256);
    }
}

/* --- recorrido ------------------------------------------------------------------------------------------------------ */
static const uint32_t *enter(uint32_t a)
{
    const uint32_t *c = RAM(a);
    if ((a & 0xFFFFFF) < 0x10000 || (a & 3)) return NULL;
    stk[depth].next = c[0];
    stk[depth].end = c + 66;
    return c + 2;
}

static const uint32_t *call(uint32_t a, const uint32_t *ret)
{
    if (depth >= 15) return ret;
    stk[++depth].ret = ret;
    return enter(a);
}

static PIECE void field(uint32_t w0, uint32_t w1)
{
    uint32_t mask = field_mask(w0), f = w0 >> 16 & 7;
    if (f == 0) set_modes((om_h & ~mask) | (w1 & mask), om_l);
    else if (f == 4) set_modes(om_h, (om_l & ~mask) | (w1 & mask));
}

static PIECE void moveword(uint32_t a, uint32_t w1)
{
    D32(a) = w1;
    if (a == 0x160) fog_mul = (int32_t)w1 * (1 / 256.0f);
    else if (a == 0x164) fog_off = (int32_t)w1 * (1 / 256.0f);
    else if (a == 0x58C) pending = w1;
}

static PIECE void walk(uint32_t dl)
{
    const uint32_t *p, *q;
    uint32_t w0, w1;
    depth = 0;
    for (p = enter(dl); p; ) {
        if (p == stk[depth].end) { p = enter(stk[depth].next); continue; }
        q = p; w0 = p[0]; w1 = p[1];
        p += 2;
        if (++dc_gfx_stats.cmds > 400000) { unhandled(0xDEAD0000); return; }
        if (pending) { /* el material se ejecuta justo antes del primer dibujo */
            uint32_t op = w0 >> 24, md = w1 & 0x3F;
            if (op == 0xB4 || op == 0xBF || op == 0xE4 || op == 0xE5 || (op == 5 && (md == 0x15 || md == 0x24))) {
                uint32_t a = pending;
                pending = 0;
                if (!material(a)) { p = call(a, q); continue; }
            }
        }
        switch (w0 >> 24) {
        case 0x01: movemem(w0, w1); break;
        case 0x02:
            D32(0xFD4) = (w1 & 0xFFFFFF) + 8;
            D32(0xFD8) = (w1 & 0xFFFFFF) >= 0x10000 ? *(uint32_t *)RAM(w1) : 0;
            D32(0xFDC) = w0 & 0x1FF;
            break;
        case 0x03: if (w0 == 0x03DC0000) { dc_shadow_tag(w1, vp, RX, RY); dc_bump_tag(w1, vp, RX, RY); } break;
        case 0x00: case 0x04: case 0xBD: break;
        case 0x05:
            switch (w1 & 0x3F) {
            case 0x15: billboard(q); p += 6; break;
            case 0x18: gen_vertices((w0 & 0xFFFF) | (w1 & 0xFFFF0000u)); break;
            case 0x24: particles(q); p += 8; break;
            case 0x27: particle_step(q); p += 4; break;
            case 0x09: case 0x0C: unhandled(0x05000000 | (w1 & 0x3F)); p += 4; break;
            case 0x0F: if (w1 & 0x40) fmt37e = 0; else { unhandled(0x0500000F); p += fmt37e ? 2 : 14; } break;
            default: unhandled(0x05000000 | (w1 & 0x3F)); break;
            }
            break;
        case 0x06: p = call(w1, p); break;
        case 0x07: p = enter(w1); break;
        case 0xB5: p = enter(stk[depth].next); break;
        case 0xB8:
            if (!depth) return;
            p = stk[depth--].ret;
            break;
        case 0xB4: case 0xBF: p = triangles(q, stk[depth].end); break;
        case 0xB6: SET(geom, geom & w1, 0); break;
        case 0xB7: SET(geom, geom | w1, 0); break;
        case 0xB9: if ((w0 >> 23 & 1) == D32(0x11C)) field(w0, w1); break;
        case 0xBA: field(w0, w1); break;
        case 0xBB: cur_tile = w0 >> 8 & 7; break;
        case 0xBC: moveword(w0 & 0xFFF, w1); break;
        case 0xE4: texrect(q, 0); p += 2; break;
        case 0xE5: texrect(q, 1); p += 2; break;
        case 0xE6: case 0xE7: case 0xE8: case 0xE9: break;
        case 0xED:
            sc_x0 = (w0 >> 12 & 0xFFF) * 0.25f; sc_y0 = (w0 & 0xFFF) * 0.25f;
            sc_x1 = (w1 >> 12 & 0xFFF) * 0.25f; sc_y1 = (w1 & 0xFFF) * 0.25f;
            /* el juego recorta a ancho-1 y alto-1; en la N64 lo tapa el borde del televisor */
            if (sc_x1 >= coldtbl_ptr[0] - 1) sc_x1 = coldtbl_ptr[0];
            if (sc_y1 >= coldtbl_ptr[1] - 1) sc_y1 = coldtbl_ptr[1];
            mode_dirty = 1;
            break;
        case 0xEE: primz = w1; break;
        case 0xF0: case 0xF2: case 0xF3: case 0xF5: case 0xFD:
            tiles_live();
            mat_cur = NULL;
            tile_op(w0, w1);
            break;
        case 0xF6: fillrect(w0, w1); break;
        case 0xF7: fillc = w1; break;
        case 0xF8: SET(fogc, w1, 0); break;
        case 0xF9: SET(blendc, w1, 0); break;
        case 0xFA: SET(prim, w1, DIRTY_COEF); primlod = w0 & 255; break;
        case 0xFB: SET(env, w1, DIRTY_COEF); break;
        case 0xFC: SET(cc0, w0 & 0xFFFFFF, DIRTY_COEF); SET(cc1, w1, DIRTY_COEF); break;
        case 0xFE: break;
        case 0xFF: cimg = w1; break;
        default: unhandled(w0); break;
        }
    }
}

/* --- entradas --------------------------------------------------------------------------------------------------------- */
void dc_gfx_init(void)
{
    static const pvr_init_params_t params = {
        .opb_sizes = { PVR_BINSIZE_32, PVR_BINSIZE_0, PVR_BINSIZE_16, PVR_BINSIZE_0, PVR_BINSIZE_16 },
        .vertex_buf_size = 512 * 1024,
        .autosort_disabled = 1, /* TR en el orden del juego, como en la N64 */
        .opb_overflow_count = 3,
    };
    pvr_init(&params);
    dc_ui_vram();
    dc_shadow_vram();
    pvr_set_bg_color(0, 0, 0);
    PVR_SET(PVR_PT_ALPHA_REF, PT_REF);
}

volatile uint32_t dc_gfx_frames;
int dc_gfx_low;

/* 320x240 sin rehacer el PVR: la imagen ocupa la esquina del mismo bufer y la salida de video lee solo eso. */
static void resize(void)
{
    extern float dc_xform_lim[2];
    pvr_wait_render_done();
    dc_gfx_w = dc_gfx_low ? 320 : 640; dc_gfx_h = dc_gfx_low ? 240 : 480;
    dc_xform_lim[0] = dc_gfx_w; dc_xform_lim[1] = dc_gfx_h;
    vid_set_mode(dc_gfx_low ? DM_320x240 : DM_640x480, PM_RGB565);
    if (dc_gfx_low) PVR_SET(PVR_FB_SIZE, (PVR_GET(PVR_FB_SIZE) & 0xFFFFF) | (640 * 2 / 4 - 320 * 2 / 4 + 1) << 20);
}
uint32_t dc_gfx_us;
int dc_cut_skip; /* mode5_render_pump: se esta saltando una escena */
void dc_gfx_submit(uint32_t dl)
{
    uint64_t a, b;
    int i, nsh, nbp, ngl;
    void *sh, *bp, *gl;

    memset(&dc_gfx_stats, 0, sizeof dc_gfx_stats);
    dc_tex_frame();
    a = timer_us_gettime64();
    pvr_wait_ready();
    b = timer_us_gettime64();
    dc_gfx_stats.us_wait = b - a;

    D32(0x11C) = D32(0x120) = D32(0x128) = D32(0x12C) = 0;
    D32(0x158) = D32(0x15C) = D32(0x5A8) = 0xFFFFFFFF;
    D32(0x5B0) = D32(0x5B4) = 0;
    pending = 0; light_n = 0xFF; fmt37e = 0;
    lit[0] = 0xFFFFFFFF;
    geom = om_h = om_l = 0;
    ntload = 0; cur_tile = 0; mat_cur = NULL; tiles_stale = 0;
    xm_which = 0; dirty = DIRTY_COEF | DIRTY_TEX; mode_dirty = 1;
    if (dc_gfx_w != (dc_gfx_low ? 320 : 640)) resize();
    RX = (float)dc_gfx_w / (coldtbl_ptr[0] > 0 ? coldtbl_ptr[0] : 320);
    RY = (float)dc_gfx_h / (coldtbl_ptr[1] > 0 ? coldtbl_ptr[1] : 240);
    sc_x0 = sc_y0 = 0; sc_x1 = dc_gfx_w / RX; sc_y1 = dc_gfx_h / RY;
    z_epoch = 1; z_2d = 1; seen3d = 0;
    for (i = 0; i < L_N; i++) { out[i].n = 0; out[i].hdr[0] = 0; out[i].clip = 0; }

    dc_shadow_begin();
    dc_bump_begin();
    pvr_scene_begin();
    pvr_list_begin(PVR_LIST_OP_POLY);

    if (!dc_cut_skip) walk(dl); /* saltando una escena, en negro */

    pvr_list_finish();
    out[L_TR].n += dc_ui_cells(out[L_TR].base + out[L_TR].n, TR_MAX - out[L_TR].n);
    nsh = dc_shadow_end(&sh);
    nbp = dc_bump_end(&bp, &gl, &ngl);
    for (i = L_PT; i <= L_TR; i++)
        if (out[i].n || (i == L_TR && nsh + nbp)) {
            pvr_list_begin(list_id[i]);
            if (i == L_TR && nbp) pvr_prim(bp, nbp * sizeof(V));
            if (i == L_TR && ngl) pvr_prim(gl, ngl * sizeof(V));
            if (i == L_TR && nsh) pvr_prim(sh, nsh * sizeof(V));
            if (out[i].n) pvr_prim(out[i].base, out[i].n * sizeof(V));
            pvr_list_finish();
        }
    static unsigned long top_tris, top_cpu, sum_cpu;
    static uint64_t since;
    if (dc_gfx_stats.tris > top_tris) top_tris = dc_gfx_stats.tris;

    pvr_scene_finish();
    dc_gfx_us = dc_gfx_stats.us_walk = timer_us_gettime64() - b;
    if (dc_gfx_stats.us_walk > top_cpu) top_cpu = dc_gfx_stats.us_walk;
    sum_cpu += dc_gfx_stats.us_walk;
    if (dc_gfx_frames++ % 300 == 0) {
        const DcGfxStats *s = &dc_gfx_stats;
        printf("[gfx] cuadro %lu: %lu ordenes, %lu tri, %lu perdidos, sin textura %lu, subidas %lu, sin tratar %lu (%08lx), CPU %lu us, espera %lu us, VRAM libre %lu KB, monton libre %lu KB + %lu KB en huecos, tri max %lu, CPU max %lu us; medias: cuadro %lu us, dibujo %lu us\n",
               dc_gfx_frames, s->cmds, s->tris, s->dropped, s->tex_missing, s->tex_uploads, s->unhandled, dc_gfx_unhandled[0],
               s->us_walk, s->us_wait, (unsigned long)pvr_mem_available() / 1024,
               (0x8cff0000u - (unsigned long)sbrk(0)) / 1024, (unsigned long)mallinfo().fordblks / 1024, top_tris, top_cpu,
               (unsigned long)(b - since) / 300, sum_cpu / 300); /* 64 KB de pila arriba */
        top_tris = top_cpu = sum_cpu = 0;
        since = b;
    }
}

void dc_gfx_snapshot(uint16_t *dst, int w, int h)
{
    const volatile uint16_t *fb;
    pvr_wait_render_done();
    vid_waitvbl();
    fb = (const volatile uint16_t *)(PVR_RAM_BASE | (PVR_GET(PVR_FB_ADDR) & 0x7FFFFF));
    for (int y = 0; y < h; y++) {
        const volatile uint16_t *s = fb + (y * dc_gfx_h / h) * 640;
        for (int x = 0; x < w; x++) {
            uint16_t v = s[x * dc_gfx_w / w];
            *dst++ = (v & 0xFFC0) | (v & 0x1F) << 1 | 1;
        }
    }
}

/* vi_fb_mode.c: el juego va a leer el framebuffer que se esta viendo. */
int pc_gfx_readback_fb_to_rdram(uint32_t front, uint32_t back, uint32_t w, uint32_t h)
{
    (void)back;
    dc_gfx_snapshot(RAM(front), w, h);
    return 1;
}
