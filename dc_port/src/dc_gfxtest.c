/* Prueba del render (cmake -DDC_GFX_TEST=ON): listas con la codificacion del juego, comprobadas
 * leyendo el framebuffer, y un nivel real con sus texturas (tools/gfxtest_data.py). */
#include <kos.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "dc_data.h"
#include "dc_gfx.h"

extern int16_t coldtbl_ptr[];

/* --- constructor de listas: trozos de 0x108 bytes, 31 ordenes y el salto B5 --------------- */
static uint32_t arena[4096][66] __attribute__((aligned(32)));
static uint32_t mem[65536] __attribute__((aligned(32))); /* matrices, vertices, luces */
static int narena, nmem;
typedef struct { uint32_t *head, *cur, *end; } DL;

static uint32_t *chunk(void)
{
    uint32_t *c = arena[narena++];
    c[0] = c[1] = 0;
    return c;
}
static void dl_new(DL *d) { d->head = chunk(); d->cur = d->head + 2; d->end = d->head + 64; }
static uint32_t *put(DL *d, int pairs)
{
    uint32_t *p;
    if (d->cur + pairs * 2 > d->end) {
        uint32_t *c = chunk(), *old = d->end - 64;
        d->cur[0] = 0xB5000000; d->cur[1] = 0;
        old[0] = (uint32_t)c;
        c[1] = (uint32_t)old;
        d->cur = c + 2; d->end = c + 64;
    }
    p = d->cur;
    d->cur += pairs * 2;
    return p;
}
static void g(DL *d, uint32_t w0, uint32_t w1) { uint32_t *p = put(d, 1); p[0] = w0; p[1] = w1; }
static void *ram(const void *src, int bytes) /* copia alineada a 8, como el anillo del juego */
{
    void *p = &mem[nmem];
    nmem += (bytes + 7) / 8 * 2;
    memcpy(p, src, bytes);
    return p;
}

extern void rsp_matrix_pack(void *dst, const float *src); /* la del juego: columnas, y la traslacion * 256 */
static void mtx(DL *d, uint32_t cmd, const float m[4][4])
{
    float t[16];
    uint32_t w[16];
    for (int i = 0; i < 16; i++) t[i] = m[i & 3][i >> 2] / (i % 4 == 3 ? 256.0f : 1.0f);
    rsp_matrix_pack(w, t);
    g(d, cmd, (uint32_t)ram(w, 64));
}

#define ZN 8.0f
#define ZF 20000.0f
/* Camara en e con los ejes r (derecha), dn (abajo) y f (adelante). */
static void camera(DL *d, const float e[3], const float r[3], const float dn[3], const float f[3], float fx, float fy)
{
    float m[4][4], A = (ZF + ZN) / (ZF - ZN), B = -2 * ZF * ZN / (ZF - ZN), t[3] = { 0, 0, 0 };
    for (int i = 0; i < 3; i++) {
        m[i][0] = r[i] * fx; m[i][1] = dn[i] * fy; m[i][2] = f[i] * A; m[i][3] = f[i];
        t[0] -= e[i] * r[i]; t[1] -= e[i] * dn[i]; t[2] -= e[i] * f[i];
    }
    m[3][0] = t[0] * fx; m[3][1] = t[1] * fy; m[3][2] = t[2] * A + B; m[3][3] = t[2];
    mtx(d, 0x0105C03F, m);
}
static const float X[3] = { 1, 0, 0 }, Y[3] = { 0, 1, 0 }, Z[3] = { 0, 0, 1 }, O[3] = { 0, 0, 0 };

/* dl_segment_begin */
static void segment(DL *d, int w, int h, uint32_t clear5551)
{
    int16_t vp[8] = { w * 2, h * 2, 0x1FF, 0, w * 2, h * 2, 0x1FF, 0 };
    uint32_t lr = (uint32_t)((w - 1) * 4) << 12 | (h - 1) * 4;
    g(d, 0xE7000000, 0); g(d, 0xBC000128, 0); g(d, 0xBC00012C, 0);
    g(d, 0x0101300F, (uint32_t)ram(vp, 16));
    g(d, 0xBC000160, 0x8000); g(d, 0xBC000164, 0x8000); g(d, 0xF8000000, 0x8090A0FF);
    g(d, 0xED000000, lr);
    g(d, 0xBA04001C, 0x0F0A4000); g(d, 0xBA000A01, 0x00300000);
    g(d, 0xFF100000 | (w - 1), 0x80300000); g(d, 0xF7000000, 0xFFFCFFFC); g(d, 0xF6000000 | lr, 0); g(d, 0xE7000000, 0);
    g(d, 0xFF100000 | (w - 1), 0x80200000); g(d, 0xF7000000, clear5551 << 16 | clear5551); g(d, 0xF6000000 | lr, 0);
    g(d, 0xE7000000, 0); g(d, 0xBA000A01, 0);
    g(d, 0xBA000C00, 0x80000); g(d, 0xBA001201, 0x2000);
    g(d, 0xB6000000, 0); g(d, 0xB7000000, 1);
    g(d, 0xBC00011C, 0);
}
static void finish(DL *d) { g(d, 0xE9000000, 0); g(d, 0xB8000000, 0); }

/* Combinador de un ciclo repetido en los dos, como gsDPSetCombineMode(X, X). */
static void cc(DL *d, int a, int b, int c, int e, int Aa, int Ab, int Ac, int Ad)
{
    g(d, 0xFC000000 | a << 20 | c << 15 | Aa << 12 | Ac << 9 | a << 5 | c,
      (uint32_t)b << 28 | b << 24 | Aa << 21 | Ac << 18 | e << 15 | Ab << 12 | Ad << 9 | e << 6 | Ab << 3 | Ad);
}
enum { T0 = 1, T1 = 2, PRIM = 3, SHADE = 4, ENV = 5, NO = 15, C0 = 31, D0 = 7, A0 = 7 };
#define CC_SHADE cc(&d, NO, NO, C0, SHADE, A0, A0, A0, SHADE)
#define CC_TEX_PRIM cc(&d, T0, NO, PRIM, D0, T0, A0, PRIM, A0)
#define OPAQUE 0x0C080000u | 0x00112078u
#define XLU 0x00404A50u | 0x00104A50u

/* Material: como tex_subdl_emitter. fs = fmt << 21 | siz << 19; line en palabras de 64 bits. */
static uint32_t tile_w1(int t, int w, int h, int pal, int mirror)
{
    int ms = 31 - __builtin_clz(w), mt = 31 - __builtin_clz(h);
    return (uint32_t)t << 24 | pal << 20 | mirror << 18 | mt << 14 | mirror << 8 | ms << 4;
}
static void load(DL *d, const void *tex, const void *pal, uint32_t fmt, uint32_t siz, int w, int h, int t, uint32_t tmem)
{
    uint32_t fs = fmt << 21 | siz << 19, ls = siz < 2 ? 2 : siz, line = (w << siz >> 1) + 7 >> 3;
    uint32_t n = ((w * h << siz) >> 1) / (siz == 3 ? 4 : 2) - 1;
    if (siz == 3) line >>= 1;
    if (pal) {
        g(d, 0xE6000000, 0); g(d, 0xFD100000, (uint32_t)pal); g(d, 0xE8000000, 0);
        g(d, siz ? 0xF5000100 : 0xF50001F0, 0x07000000); g(d, 0xF0000000, siz ? 0x073FC000 : 0x0703C000);
        g(d, 0xBA001001, 0x8000);
    }
    g(d, 0xE6000000, 0); g(d, 0xFD000000 | fmt << 21 | ls << 19, (uint32_t)tex);
    g(d, 0xF5000000 | fmt << 21 | ls << 19 | tmem, 0x07080200);
    g(d, 0xF3000000, 0x07000000 | n << 12);
    g(d, 0xF5000000 | fs | line << 9 | tmem, tile_w1(t, w, h, siz ? 0 : 15, 0));
    g(d, 0xF2000000, (uint32_t)t << 24 | (w - 1) * 4 << 12 | (h - 1) * 4);
}
static void texrect(DL *d, int x0, int y0, int x1, int y1, int s, int t, int dsdx, int dtdy)
{
    uint32_t *p = put(d, 2);
    p[0] = 0xE4000000 | x1 * 4 << 12 | y1 * 4; p[1] = x0 * 4 << 12 | y0 * 4;
    p[2] = (uint32_t)(uint16_t)s << 16 | (uint16_t)t; p[3] = (uint32_t)(uint16_t)dsdx << 16 | (uint16_t)dtdy;
}

#define SLOT(i) (0x600u + (i) * 40)
static void quad(DL *d, int a, int b, int c, int e, uint32_t cols)
{
    uint32_t *p = put(d, 2);
    p[0] = 0xB4000400; p[1] = SLOT(a) << 16 | SLOT(b); p[2] = cols; p[3] = SLOT(c) << 16 | SLOT(e);
}
/* Cuatro vertices en un plano z y sus colores RGBA. */
static void square(DL *d, int x0, int y0, int x1, int y1, int z, const uint8_t rgba[4][4])
{
    int16_t v[4][4] = { { x0, y0, z }, { x1, y0, z }, { x1, y1, z }, { x0, y1, z } };
    g(d, 0x01117000 | 31, 4u << 24 | ((uint32_t)ram(v, 32) & 0xFFFFFF));
    g(d, 0x01248000 | 15, 0x84u << 24 | ((uint32_t)ram(rgba, 16) & 0xFFFFFF));
    quad(d, 0, 1, 2, 3, 0x0C000408);
}

/* --- comprobaciones ------------------------------------------------------------------------- */
static uint16_t shot[448 * 512];
static int fails;
static void check(const char *what, int x, int y, int r, int gr, int b)
{
    uint16_t v = shot[y * coldtbl_ptr[0] + x];
    int R = v >> 11 << 3, G = (v >> 6 & 31) << 3, B = (v >> 1 & 31) << 3;
    int ok = abs(R - r) <= 12 && abs(G - gr) <= 12 && abs(B - b) <= 12;
    printf("[gfx] %-28s %3d %3d %3d (%3d %3d %3d) %s\n", what, R, G, B, r, gr, b, ok ? "bien" : "MAL");
    fails += !ok;
}

static void show(DL *d, int frames)
{
    while (frames--) dc_gfx_submit((uint32_t)d->head);
    dc_gfx_snapshot(shot, coldtbl_ptr[0], coldtbl_ptr[1]);
}
static void stats(const char *what)
{
    const DcGfxStats *s = &dc_gfx_stats;
    printf("[gfx] %s: %lu ordenes, %lu tri, %lu vert, %lu recortados, %lu perdidos, sin textura %lu, subidas %lu, "
           "sin tratar %lu, CPU %lu us, espera %lu us, VRAM libre %lu KB\n", what, s->cmds, s->tris, s->verts, s->clipped,
           s->dropped, s->tex_missing, s->tex_uploads, s->unhandled, s->us_walk, s->us_wait,
           (unsigned long)pvr_mem_available() / 1024);
}
static void reset(DL *d, int w, int h) { narena = nmem = 0; coldtbl_ptr[0] = w; coldtbl_ptr[1] = h; dl_new(d); }

#define C4(r, g, b, a) { { r, g, b, a }, { r, g, b, a }, { r, g, b, a }, { r, g, b, a } }

/* Fila impar con las mitades de 64 bits cambiadas, como en la TMEM. */
static void tmem_swap(uint32_t *t, int words, int h)
{
    for (int y = 1; y < h; y += 2)
        for (int x = 0; x < words; x += 2) {
            uint32_t a = t[y * words + x];
            t[y * words + x] = t[y * words + x + 1];
            t[y * words + x + 1] = a;
        }
}

static void synthetic(void)
{
    static const uint8_t red[4][4] = C4(200, 0, 0, 255), green[4][4] = C4(0, 200, 0, 255), white[4][4] = C4(255, 255, 255, 255),
        blue[4][4] = C4(0, 0, 255, 128), grad[4][4] = { { 255, 0, 0, 255 }, { 0, 255, 0, 255 }, { 0, 0, 255, 255 }, { 255, 255, 255, 255 } };
    static uint8_t rgba16[8 * 8 * 2] __attribute__((aligned(8))), ci4[16 * 16 / 2] __attribute__((aligned(8))),
        pal[32] __attribute__((aligned(8))), ia8[8 * 8] __attribute__((aligned(8))), i4[16 * 8 / 2] __attribute__((aligned(8))),
        rgba32[8 * 8 * 4] __attribute__((aligned(16)));
    DL d;
    int x, y;
    reset(&d, 320, 240);
    segment(&d, 320, 240, 0x0011); /* azul 8 */
    camera(&d, O, X, Y, Z, 1, 1);
    CC_SHADE;
    g(&d, 0xBA04001C, OPAQUE);
    /* z = 1000: x de -1000 a 1000 cubre la pantalla */
    square(&d, -900, -900, -600, -600, 1000, red);     /* pantalla 16..64 x 12..48 */
    square(&d, -1500, -1500, -900, -900, 2000, green); /* detras: 40..88, 30..66 */
    square(&d, -200, -900, 200, -600, 1000, grad);
    /* tijera de portal: solo se cumple por losas de 32; aqui no debe quitar nada de dentro */
    g(&d, 0xED000000 | 208 * 4 << 12, 288u * 4 << 12 | 60 * 4);
    square(&d, 300, -900, 800, -600, 1000, white);
    g(&d, 0xED000000, 1276u << 12 | 956);
    /* triangulo a la izquierda que cruza el plano cercano */
    {
        int16_t v[4][4] = { { -300, 300, 1000 }, { 300, 300, 1000 }, { 60, 60, -100 }, { -60, 60, -100 } };
        g(&d, 0x01117000 | 31, 4u << 24 | ((uint32_t)ram(v, 32) & 0xFFFFFF));
        g(&d, 0x01248000 | 15, 0x84u << 24 | ((uint32_t)ram(red, 16) & 0xFFFFFF));
        quad(&d, 0, 1, 2, 3, 0x0C000408);
    }
    /* niebla: plantilla c8, color 80 90 A0; alfa 0.5 con mul = 0, off = 0.5 */
    g(&d, 0xBC000160, 0); g(&d, 0xBC000164, 0x8000);
    g(&d, 0xB7000000, 0x10000); g(&d, 0xBA04001C, 0xC8112078);
    square(&d, -900, -400, -600, -100, 1000, white);
    g(&d, 0xB6000000, ~0x10000u);
    /* transparente sobre el blanco */
    g(&d, 0xBA04001C, XLU);
    square(&d, 300, -900, 500, -600, 900, blue);
    /* luces: ambiente 64 y direccional 128 de frente, normal 0,0,-127 y 0,0,127 */
    g(&d, 0xBA04001C, OPAQUE);
    {
        struct { int16_t a[4], b[4]; uint8_t rgbt[4]; uint32_t att; } l[2] = {
            { { 0 }, { 0 }, { 64, 64, 64, 0 }, 0 }, { { 0, 0, -0x7FFF }, { 0, 0, -0x7FFF }, { 128, 0, 0, 1 }, 0 } };
        int8_t n[4][4] = { { 0, 0, -127, 0 }, { 0, 0, -127, 8 }, { 0, 0, 127, 16 }, { 0, 0, 127, 24 } };
        int16_t v[4][4] = { { 300, -400, 1000 }, { 800, -400, 1000 }, { 800, -100, 1000 }, { 300, -100, 1000 } };
        g(&d, 0x013B0000 | 47, 2u << 24 | ((uint32_t)ram(l, 48) & 0xFFFFFF));
        g(&d, 0x01117000 | 31, 4u << 24 | ((uint32_t)ram(v, 32) & 0xFFFFFF));
        g(&d, 0x01038000 | 15, (uint32_t)ram(n, 16));
        g(&d, 0x01248000 | 15, 4u << 24 | ((uint32_t)ram(white, 16) & 0xFFFFFF));
        quad(&d, 0, 1, 2, 3, 0x0C000408);
        g(&d, 0x01300000, 0xFFu << 24);
    }

    /* 2D: 8x8 RGBA16 (mitad izquierda amarilla, derecha cian), a 4x sin filtro */
    for (y = 0; y < 8; y++) for (x = 0; x < 8; x++) {
        uint16_t c = x < 4 ? 0xFFC1 : 0x07FF;
        rgba16[(y * 8 + x) * 2] = c >> 8; rgba16[(y * 8 + x) * 2 + 1] = c;
    }
    tmem_swap((uint32_t *)rgba16, 4, 8);
    g(&d, 0xBA001201, 0); g(&d, 0xBA04001C, 0x0C080000 | 0x00112048); CC_TEX_PRIM;
    g(&d, 0xFA008800, 0xFFFFFFFF);
    load(&d, rgba16, 0, 0, 2, 8, 8, 0, 0);
    texrect(&d, 20, 180, 52, 212, 0, 0, 256, 256);
    /* CI4 con paleta, tenido por PRIM y por el material pendiente de 58C */
    for (x = 0; x < 16; x++) { uint16_t c = x == 5 ? 0xFFFF : 0x0001; pal[x * 2] = c >> 8; pal[x * 2 + 1] = c; }
    memset(ci4, 0x55, sizeof ci4);
    {
        DL m;
        dl_new(&m);
        load(&m, ci4, pal, 2, 0, 16, 16, 0, 0);
        g(&m, 0xB8000000, 0);
        g(&d, 0xBC00058C, (uint32_t)m.head);
    }
    g(&d, 0xFA008800, 0xFF8040FF);
    texrect(&d, 60, 180, 92, 212, 0, 0, 512, 512);
    g(&d, 0xBA001001, 0);
    /* IA8: intensidad 15, alfa 8 -> medio blanco sobre el fondo */
    memset(ia8, 0xF8, sizeof ia8);
    g(&d, 0xFA008800, 0xFFFFFFFF); g(&d, 0xBA04001C, XLU);
    load(&d, ia8, 0, 3, 1, 8, 8, 0, 0);
    texrect(&d, 100, 180, 132, 212, 0, 0, 256, 256);
    /* I4 opaca */
    memset(i4, 0x88, sizeof i4);
    g(&d, 0xBA04001C, 0x0C080000 | 0x00112048);
    load(&d, i4, 0, 4, 0, 16, 8, 0, 0);
    texrect(&d, 140, 180, 172, 212, 0, 0, 512, 256);
    /* RGBA32 */
    for (x = 0; x < 64; x++) { rgba32[x * 4] = 10 * 8; rgba32[x * 4 + 1] = 160; rgba32[x * 4 + 2] = 240; rgba32[x * 4 + 3] = 255; }
    load(&d, rgba32, 0, 0, 3, 8, 8, 0, 0);
    texrect(&d, 180, 180, 212, 212, 0, 0, 256, 256);
    /* prueba de alfa: la mitad cian pasa a alfa 0 */
    {
        static uint8_t cut[128] __attribute__((aligned(8)));
        for (y = 0; y < 8; y++) for (x = 0; x < 8; x++) { uint16_t c = x < 4 ? 0xF801 : 0x07C0; cut[(y * 8 + x) * 2] = c >> 8; cut[(y * 8 + x) * 2 + 1] = c; }
        tmem_swap((uint32_t *)cut, 4, 8);
        load(&d, cut, 0, 0, 2, 8, 8, 0, 0);
        g(&d, 0xF9000000, 0x80); g(&d, 0xBA041E01, 1);
        texrect(&d, 220, 180, 252, 212, 0, 0, 256, 256);
        g(&d, 0xBA041E01, 0);
    }
    /* dos capas: LERP(T0, T1, ENV) con ENV = 0.5; T0 roja y T1 azul */
    {
        static uint8_t a[128] __attribute__((aligned(8))), b[128] __attribute__((aligned(8)));
        for (x = 0; x < 64; x++) { a[x * 2] = 0xF8; a[x * 2 + 1] = 1; b[x * 2] = 0; b[x * 2 + 1] = 0x3F; }
        load(&d, a, 0, 0, 2, 8, 8, 0, 0);
        load(&d, b, 0, 0, 2, 8, 8, 1, 16);
        cc(&d, T1, T0, ENV, T0, A0, A0, A0, 6);
        g(&d, 0xFB000000, 0x80808080);
        texrect(&d, 260, 180, 292, 212, 0, 0, 256, 256);
    }
    /* rectangulo de color encima del 3D, medio transparente */
    cc(&d, NO, NO, C0, PRIM, A0, A0, A0, PRIM);
    g(&d, 0xBA04001C, XLU); g(&d, 0xFA000000, 0x00000080);
    g(&d, 0xF6000000 | 64 * 4 << 12 | 40 * 4, 40 * 4 << 12 | 12 * 4);
    /* cartel 05:15 en el vertice 0: 32 texeles de alto y ancho, a z = 1000 */
    g(&d, 0xBA04001C, 0x0C080000 | 0x00112078); CC_TEX_PRIM;
    load(&d, rgba16, 0, 0, 2, 8, 8, 0, 0);
    {
        int16_t v[1][4] = { { 0, -250, 1000 } };
        uint32_t *p, k = 0x10000; /* escala 1.0 en 16.16 */
        g(&d, 0x01117000 | 7, 1u << 24 | ((uint32_t)ram(v, 8) & 0xFFFFFF));
        p = put(&d, 4);
        p[0] = 0x05000000; p[1] = 0x15; p[2] = 0; p[3] = 200u << 16 | 200;
        /* la escala va partida: enteros y fracciones de x e y */
        p[4] = (8 * 32) << 16 | 8 * 32; p[5] = (4 * k & 0xFFFF0000u) | (4 * k >> 16); p[6] = 0; p[7] = 0xFFFFFFFF;
    }
    finish(&d);
    show(&d, 3);
    stats("sintetica");
    check("borrado", 8, 120, 0, 0, 64);
    check("Z: delante", 50, 30, 100, 0, 0);
    check("Z: detras visible", 76, 58, 0, 200, 0);
    check("rectangulo sobre 3D", 58, 20, 100, 0, 0);
    check("3D sin tapar", 24, 20, 200, 0, 0);
    check("degradado, esquina", 131, 15, 240, 8, 24);
    check("blanco dentro de tijera", 270, 30, 255, 255, 255);
    check("transparente 50%", 220, 30, 128, 128, 255);
    check("recorte cercano", 160, 165, 200, 0, 0);
    check("niebla 50%", 40, 90, 192, 200, 208);
    check("luz direccional", 250, 74, 183, 64, 64);
    check("solo ambiente", 250, 106, 72, 64, 64);
    check("RGBA16 izquierda", 28, 196, 255, 255, 0);
    check("RGBA16 derecha", 44, 197, 0, 255, 255);
    check("CI4 por PRIM", 76, 196, 255, 128, 64);
    check("IA8 50% sobre rojo", 116, 196, 229, 136, 136);
    check("I4", 156, 196, 136, 136, 136);
    check("RGBA32", 196, 196, 80, 160, 240);
    check("recorte por alfa: texel", 228, 196, 255, 0, 0);
    check("recorte por alfa: hueco", 244, 196, 200, 0, 0);
    check("dos capas", 276, 196, 128, 0, 128);
    check("cartel, izquierda", 152, 90, 255, 255, 0);
    check("cartel, derecha", 168, 90, 0, 255, 255);
}

/* --- nivel real --------------------------------------------------------------------------------- */
typedef struct { uint16_t tex, room; uint8_t xlu, nv, nc, np; uint16_t idx[32], col[64]; } Batch;
typedef struct { uint8_t v[4], c[4]; int16_t uv[8]; } Prim;
static uint8_t *g_file;
#define H(i) (((uint32_t *)g_file)[i])

const uint8_t *dc_data_table(int n, uint32_t *size)
{
    if (n || !g_file) return NULL;
    *size = H(5);
    return g_file + H(4);
}

static void room_view(DL *d, const float *eye, float yaw, float pitch)
{
    static uint32_t tags[8192][2] __attribute__((aligned(8)));
    const uint8_t *p = g_file + H(2);
    float f[3] = { cosf(yaw) * cosf(pitch), sinf(yaw) * cosf(pitch), sinf(pitch) }, r[3] = { sinf(yaw), -cosf(yaw), 0 };
    float dn[3] = { f[1] * r[2] - f[2] * r[1], f[2] * r[0] - f[0] * r[2], f[0] * r[1] - f[1] * r[0] };
    int last = -1;
    reset(d, 400, 448);
    segment(d, 400, 448, 0x0001);
    camera(d, eye, r, dn, f, 1.3f, 1.3f * 4 / 3);
    g(d, 0xBC000160, 0x8000 * 40); g(d, 0xBC000164, -0x8000 * 39); /* niebla corta para que se vea */
    g(d, 0xB7000000, 0x12000);
    g(d, 0xBC000154, (uint32_t)(g_file + H(3)));
    g(d, 0xBA000A01, 0x00100000); g(d, 0xFC127FFF, 0xFFFFF838); /* dos ciclos: T0 * SHADE y paso */
    for (uint32_t i = 0; i < H(1); i++) {
        const Batch *b = (const Batch *)p;
        const Prim *q = (const Prim *)(b + 1);
        const uint32_t *dir = (const uint32_t *)(g_file + H(4)) + 4 + b->tex * 8;
        if (b->tex != last) {
            DL m;
            tags[b->tex][0] = DC_TEX_TAG; tags[b->tex][1] = b->tex | (~(uint32_t)b->tex << 16);
            dl_new(&m);
            load(&m, tags[b->tex], 0, 2, 0, dir[5] & 0xFFFF, dir[5] >> 16, 0, 0);
            g(&m, 0xB8000000, 0);
            g(d, 0xBC00058C, (uint32_t)m.head);
            last = b->tex;
        }
        g(d, 0xBA04001C, b->xlu ? 0xC8104A50 : 0xC8112078);
        /* con niebla el alfa de la luz es la niebla: el de lo transparente sale de PRIM */
        g(d, 0xFA000000, 0xFFFFFFFF); g(d, 0xFC127FFF, b->xlu ? 0xFFFFF638 : 0xFFFFF838);
        g(d, 0x01517000 | (b->nv * 2 - 1), (uint32_t)b->nv << 24 | ((uint32_t)b->idx & 0xFFFFFF));
        g(d, 0x01A48000 | (b->nc * 2 - 1), (uint32_t)(b->nc | 0x80) << 24 | ((uint32_t)b->col & 0xFFFFFF));
        for (int k = 0; k < b->np; k++, q++) {
            int tri = q->c[3] == 255;
            uint32_t *o = put(d, 4), c3 = tri ? q->c[0] : q->c[3];
            o[0] = tri ? 0xBF000200 : 0xB4000600;
            o[1] = SLOT(q->v[0]) << 16 | SLOT(q->v[1]);
            o[2] = c3 * 4 << 24 | q->c[0] * 4 << 16 | q->c[1] * 4 << 8 | q->c[2] * 4;
            o[3] = SLOT(q->v[2]) << 16 | SLOT(tri ? q->v[0] : q->v[3]);
            for (int j = 0; j < 4; j++) o[4 + j] = (uint32_t)(uint16_t)q->uv[j * 2] << 16 | (uint16_t)q->uv[j * 2 + 1];
        }
        p = (const uint8_t *)q;
    }
    finish(d);
}

static void level(void)
{
    static const struct { int room; float yaw, pitch; } view[] = { { 0, 0, 0 }, { 20, 1.6f, -0.1f }, { 60, 3.1f, 0 }, { 120, 0.8f, -0.2f }, { 200, 2.4f, 0 }, { 280, 4.5f, 0.1f } };
    static uint16_t ids[1024];
    DL d;
    uint32_t i, up;
    if (fs_load("/cd/GFXTEST.BIN", (void **)&g_file) <= 0) { printf("[gfx] sin GFXTEST.BIN: no se prueba el nivel\n"); return; }
    for (i = 0; i < H(6); i++) ids[i] = ((uint32_t *)(g_file + H(7)))[i * 3];
    dc_tex_level_begin(ids, H(6));
    for (i = up = 0; i < H(6); i++) {
        const uint32_t *t = (uint32_t *)(g_file + H(7)) + i * 3;
        if (dc_tex_need(t[0])) { dc_tex_put(t[0], g_file + t[1], t[2]); up += t[2]; }
        if (dc_tex_need(t[0])) fails++;
    }
    printf("[gfx] nivel: %lu texturas, %lu KB\n", H(6), up / 1024);
    for (i = 0; i < sizeof view / sizeof view[0]; i++) {
        char s[24];
        int lit_px = 0, k;
        room_view(&d, (const float *)(g_file + H(9)) + view[i].room * 3, view[i].yaw, view[i].pitch);
        show(&d, 10);
        sprintf(s, "sala %d", view[i].room);
        stats(s);
        for (k = 0; k < 400 * 448; k++) lit_px += (shot[k] & 0xFFFE) != 0;
        /* la cascada, a 10 unidades, tapa las paredes que se dibujan despues */
        if (view[i].room == 120) check("cascada delante", 187, 140, 0, 48, 112);
        printf("[gfx] pixeles pintados: %d%%\n", lit_px / (400 * 448 / 100));
        if (dc_gfx_stats.tex_missing || dc_gfx_stats.unhandled || dc_gfx_stats.dropped) fails++;
        thd_sleep(6000);
    }
}

void dc_gfx_test(void)
{
    thd_get_current()->stack = NULL; /* dc_gfx_submit dibuja en pila propia, como en dc_os_init */
    dc_gfx_init();
    synthetic();
    thd_sleep(6000);
    level();
    for (int i = 0; i < 8 && dc_gfx_unhandled[i]; i++) printf("[gfx] sin tratar: %08lx\n", dc_gfx_unhandled[i]);
    printf("[gfx] selftest %s (%d)\n", fails ? "FALLO" : "OK", fails);
}
