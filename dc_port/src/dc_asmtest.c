/* Cada rutina ASM contra su version en C (ref_*, la que usa el pc_port, o escrita aqui
 * desde rt64_render.patch), con entradas pseudoaleatorias fijas. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <arch/timer.h>
#include <dc/fmath.h>
#include <dc/matrix.h>

#include "dc_geom.h"
#include "dc_st.h"

#define PAIR(ret, name, args) extern ret name args; extern ret ref_##name args
PAIR(void, math_scalar_util_3, (const float *, const float *, float *));
PAIR(void, math_scalar_util_4, (const float *, const float *, float *));
PAIR(void, math_scalar_util_5, (const float *, const float *, float *));
PAIR(float, vec3_normalize, (float *));
PAIR(float, math_scalar_util_2, (float *, const float *));
PAIR(void, rle_zero_fill_writer, (const int8_t *, uint8_t *, const uint8_t *));

PAIR(void, rsp_matrix_pack, (void *, const float *));

#define N 32
static uint32_t seed = 1;
static uint32_t rnd(void) { seed = seed * 1664525u + 1013904223u; return seed >> 8; }
static float frnd(float range) { return ((float)(rnd() & 0xffff) / 32768.0f - 1.0f) * range; }

/* error relativo a la escala de los operandos: ftrv y fsrra redondean a ~2^-21 */
static int near(const float *a, const float *b, int n, float scale)
{
    for (int i = 0; i < n; i++)
        if (!(fabsf(a[i] - b[i]) <= scale * 2e-6f)) {
            printf("  [%d] %.9g != %.9g\n", i, (double)a[i], (double)b[i]);
            return 0;
        }
    return 1;
}

static int test_math(void)
{
    float a[12], b[12], x[12], y[12];
    for (int t = 0; t < 2000; t++) {
        float s = (t & 1) ? 1.0f : 500.0f; /* rotaciones y traslaciones del mundo */
        for (int i = 0; i < 12; i++) {
            a[i] = frnd(i < 9 ? 1.0f : s);
            b[i] = frnd(i < 9 ? 1.0f : s);
        }
        math_scalar_util_3(a, b, x); ref_math_scalar_util_3(a, b, y);
        if (!near(x, y, 9, 4) || !near(x + 9, y + 9, 3, 4 * s)) return 0;
        memcpy(x, a, 48); math_scalar_util_3(x, b, x); /* salida sobre cada entrada */
        if (!near(x, y, 9, 4) || !near(x + 9, y + 9, 3, 4 * s)) return 0;
        memcpy(x, b, 48); math_scalar_util_3(a, x, x);
        if (!near(x, y, 9, 4) || !near(x + 9, y + 9, 3, 4 * s)) return 0;
        memcpy(x, b + 9, 12); math_scalar_util_4(a, x, x); ref_math_scalar_util_4(a, b + 9, y);
        if (!near(x, y, 3, 4 * s)) return 0;
        memcpy(x, b + 9, 12); math_scalar_util_5(a, x, x); ref_math_scalar_util_5(a, b + 9, y);
        if (!near(x, y, 3, 4 * s)) return 0;
        memcpy(x, b + 9, 12); memcpy(y, b + 9, 12);
        if (t < 2) { x[0] = y[0] = t; x[1] = x[2] = y[1] = y[2] = 0; } /* nulo y unitario */
        x[3] = vec3_normalize(x); y[3] = ref_vec3_normalize(y);
        if (!near(x, y, 3, 1) || !near(x + 3, y + 3, 1, 2 * s)) return 0;
        x[3] = math_scalar_util_2(x, b + 9); y[3] = ref_math_scalar_util_2(y, b + 9);
        if (!near(x, y, 3, 1) || !near(x + 3, y + 3, 1, 2 * s)) return 0;
    }
    return 1;
}

static int test_rle(void)
{
    static int8_t src[700];
    static uint8_t x[900], y[900];
    for (int t = 0; t < 500; t++) {
        for (int i = 0; i < 700; i++)
            src[i] = rnd();
        int start = t & 3, end = start + 1 + rnd() % 500;
        memset(x, 0x55, sizeof(x)); memset(y, 0x55, sizeof(y));
        rle_zero_fill_writer(src, x + start, x + end);
        ref_rle_zero_fill_writer(src, y + start, y + end);
        if (memcmp(x, y, sizeof(x))) return 0;
    }
    return 1;
}

static DcVtx vtx[N] __attribute__((aligned(32)));
static int16_t pos[N][4];
static int8_t nrm[N][4];
static uint8_t base[N][4];
static float acc[N][4], accr[N][4];
static uint32_t argb[N];
static matrix_t mtx __attribute__((aligned(32)));

static void ref_xform(DcVtx *o, const int16_t (*p)[4], int n)
{
    for (int i = 0; i < n; i++) {
        float r[4];
        for (int c = 0; c < 4; c++)
            r[c] = mtx[0][c] * p[i][0] + mtx[1][c] * p[i][1] + mtx[2][c] * p[i][2] + mtx[3][c];
        o[i].x = r[0]; o[i].y = r[1]; o[i].nd = r[2]; o[i].w = r[3];
        o[i].iw = 1.0f / fabsf(r[3]);
        o[i].sx = r[0] * o[i].iw; o[i].sy = r[1] * o[i].iw;
    }
}

static int test_xform(void)
{
    static DcVtx want[N];
    for (int t = 0; t < 200; t++) {
        int n = 1 + t % N;
        for (int i = 0; i < 16; i++)
            ((float *)mtx)[i] = frnd(i < 12 ? 2.0f : 300.0f);
        for (int i = 0; i < n; i++)
            for (int c = 0; c < 4; c++)
                pos[i][c] = rnd();
        mat_load(&mtx);
        memset(vtx, 0, sizeof(vtx));
        dc_vtx_xform(vtx, (const void *)pos, n);
        ref_xform(want, (const void *)pos, n);
        for (int i = 0; i < n; i++) {
            float w = fabsf(want[i].w), rel = 2e5f / w; /* cerca de w = 0 el cociente amplifica */
            if (!near(&vtx[i].x, &want[i].x, 4, 2e5f)) return 0;
            if (w > 100 && (!near(&vtx[i].iw, &want[i].iw, 1, want[i].iw * (2 + rel)) ||
                            !near(&vtx[i].sx, &want[i].sx, 2, (1 + fabsf(want[i].sx) + fabsf(want[i].sy)) * (2 + rel))))
                return 0;
        }
        if (n < N && vtx[n].w != 0) return 0; /* no escribe de mas */
    }
    return 1;
}

/* Enteros del microcodigo para una luz ambiente, una direccional y una puntual. */
static int test_light(void)
{
    int worst = 0, by_dir = 0, by_point = 0;
    for (int t = 0; t < 300; t++) {
        int n = 1 + t % N, amb[3], dirc[3], ptc[3], d[3], p[3], fac[4];
        uint32_t want[N][4], slope = 1u + rnd() % 60; /* 2^32 - atenuacion: alcance de 8.000 a 65.000 */
        DcLight dl = {0}, pl = {0};
        for (int c = 0; c < 4; c++) fac[c] = rnd() & 255;
        for (int c = 0; c < 3; c++) {
            amb[c] = rnd() & 127; dirc[c] = rnd() & 255; ptc[c] = rnd() & 255;
            d[c] = (int16_t)rnd() / 2; p[c] = (int16_t)rnd() / 4;
        }
        for (int i = 0; i < n; i++)
            for (int c = 0; c < 4; c++) {
                pos[i][c] = (int16_t)rnd() / 4; nrm[i][c] = (int8_t)rnd() / 2; base[i][c] = rnd();
            }
        for (int i = 0; i < n; i++)
            nrm[i][3] = (rnd() % n) * 8;
        for (int i = 0; i < n; i++) {
            const int16_t *q = pos[(uint8_t)nrm[i][3] / 8];
            int dot = (d[0] * nrm[i][0] + d[1] * nrm[i][1] + d[2] * nrm[i][2]) >> 8;
            int64_t dx = q[0] - p[0], dy = q[1] - p[1], dz = q[2] - p[2];
            int64_t P1 = 65535 - (((dx * dx + dy * dy + dz * dz) * slope) >> 16);
            if (dot < 0) dot = 0;
            if (P1 < 0) P1 = 0;
            by_dir += dot > 0; by_point += P1 > 0;
            for (int c = 0; c < 3; c++) {
                uint32_t v = (base[i][c] * fac[c] * amb[c]) >> 16;
                v += (uint32_t)(((uint64_t)((dirc[c] * dot) >> 8) * (fac[c] * base[i][c])) >> 22);
                v += (uint32_t)((((ptc[c] * P1) >> 16) * base[i][c] * fac[c] + 0x8000) >> 16);
                want[i][c] = v > 255 ? 255 : v;
            }
            want[i][3] = (base[i][3] * fac[3]) >> 8;
            for (int c = 0; c < 3; c++) acc[i][c] = amb[c] * fac[c] / 65536.0f;
            acc[i][3] = fac[3] / 256.0f;
        }
        dl.x = d[0]; dl.y = d[1]; dl.z = d[2];
        dl.r = dirc[0] * fac[0] / 274877906944.0f; dl.g = dirc[1] * fac[1] / 274877906944.0f; dl.b = dirc[2] * fac[2] / 274877906944.0f;
        pl.x = p[0]; pl.y = p[1]; pl.z = p[2]; pl.slope = -(float)slope / 4294967296.0f;
        pl.r = ptc[0] * fac[0] / 65536.0f; pl.g = ptc[1] * fac[1] / 65536.0f; pl.b = ptc[2] * fac[2] / 65536.0f;
        pl.pos = (const void *)pos; pl.stride = 4;
        dc_light_dir(acc, (const void *)nrm, n, &dl);
        dc_light_point(acc, (const uint8_t *)&nrm[0][3], n, &pl);
        dc_light_end(argb, (const void *)acc, (const void *)base, n);
        for (int i = 0; i < n; i++) {
            int got[4] = {argb[i] >> 16 & 255, argb[i] >> 8 & 255, argb[i] & 255, argb[i] >> 24};
            for (int c = 0; c < 4; c++) {
                int e = got[c] - (int)want[i][c];
                if (e < 0) e = -e;
                if (e > worst) worst = e;
            }
        }
    }
    printf("[asm] luces: diferencia maxima %d de 255; con luz direccional %d, puntual %d\n", worst, by_dir, by_point);
    return worst <= 3 && by_dir > 1000 && by_point > 1000; /* el entero trunca tres veces por luz */
}

#define TIME(label, asm_call, c_call) do { \
    uint64_t t0 = timer_ns_gettime64(), t1; \
    for (int k = 0; k < 2000; k++) { asm_call; } \
    t1 = timer_ns_gettime64(); \
    for (int k = 0; k < 2000; k++) { c_call; } \
    printf("[asm] %s: %u ns, en C %u ns\n", label, (unsigned)((t1 - t0) / 2000), \
           (unsigned)((timer_ns_gettime64() - t1) / 2000)); } while (0)

static void ref_span_edge(int32_t (*lr)[2], int32_t x, int32_t n, int32_t k, int rows)
{
    for (; rows--; lr++, x = n, n += k) {
        int32_t l = x < n ? x : n, r = x < n ? n : x;
        if (l < (*lr)[0]) (*lr)[0] = l;
        if (r > (*lr)[1]) (*lr)[1] = r;
    }
}

static void ref_span_or(uint64_t *row, const int32_t (*lr)[2], int rows, int max)
{
    for (; rows--; row++, lr++) {
        int l = (*lr)[0] >> 16, r = (*lr)[1] >> 16;
        if (l < 1) l = 1;
        if (r > max) r = max;
        if (r >= l) *row |= (~0ull >> (63 - (r - l))) << l;
    }
}

static int test_span(void)
{
    static int32_t a[64][2], b[64][2];
    static uint64_t ra[64], rb[64];
    for (int t = 0; t < 4000; t++) {
        int rows = 1 + rnd() % 64;
        int32_t x = rnd() % (64 << 16), n = rnd() % (64 << 16), k = (int)(rnd() % 0x20000) - 0x10000;
        for (int i = 0; i < 64; i++) {
            a[i][0] = b[i][0] = t & 1 ? 64 << 16 : rnd() % (64 << 16);
            a[i][1] = b[i][1] = t & 1 ? 0 : rnd() % (64 << 16);
            ra[i] = rb[i] = t & 2 ? 0 : (uint64_t)rnd() << 32 | rnd();
        }
        dc_span_edge(a, x, n, k, rows);
        ref_span_edge(b, x, n, k, rows);
        if (memcmp(a, b, sizeof a)) return 0;
        dc_span_or((uint32_t (*)[2])ra, (const int32_t (*)[2])a, rows, 62);
        ref_span_or(rb, (const int32_t (*)[2])b, rows, 62);
        if (memcmp(ra, rb, sizeof ra)) return 0;
    }
    return 1;
}

static int test_shadow(void)
{
    static DcVtx v[33];
    static float got[32][8] __attribute__((aligned(32)));
    static matrix_t m __attribute__((aligned(32)));
    int some = 0, none = 0;
    for (int t = 0; t < 3000; t++) {
        for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) m[i][j] = i == 3 && j == 3 ? 1 : j == 3 ? 0 : frnd(i == 3 ? 3 : 0.01f);
        float spread = t & 1 ? 200 : 20, ox = frnd(100), oy = frnd(100), ow = frnd(100);
        for (int i = 0; i < 32; i++) v[i].x = ox + frnd(spread), v[i].y = oy + frnd(spread), v[i].w = ow + frnd(spread);
        float dist = 1 + frnd(0.5f), fade = 1.5f + frnd(1), h = 0.5f * (1 + fade / dist);
        const float p[5] = { dist, dist * (1 / 3.0f), fade, -0.25f, 0.5f }, q[4] = { 0.5f - h, 0.5f + h, -0.25f, fade };
        uint32_t all = 63, farc = 63;
        mat_load((const matrix_t *)&m);
        uint32_t got_all = dc_shadow_xform(got, v, p);
        int got_far = dc_shadow_far(v, q);
        for (int i = 0; i < 32; i++) {
            float x = v[i].x, y = v[i].y, z = v[i].w, w = 1;
            mat_trans_nodiv(x, y, z, w);
            float k = dist + z, l = p[1];
            k = frsqrt(k > l ? k : l);
            k = dist * k * k;
            float pu = 0.5f + (x - 0.5f) * k, pv = 0.5f + (y - 0.5f) * k;
            const float want[6] = { x, y, z, 0, pu, pv };
            for (int c = 0; c < 6; c++)
                if (c != 3 && fabsf(got[i][c] - want[c]) > 1e-4f * (1 + fabsf(want[c]))) return 0;
            float gu = got[i][4], gv = got[i][5], gd = got[i][2];
            uint32_t o, out = (gu < 0) | (gu > 1) << 1 | (gv < 0) << 2 | (gv > 1) << 3 | (gd < -0.25f) << 4 | (gd > fade) << 5;
            memcpy(&o, &got[i][3], 4);
            if (o != out) return 0;
            all &= out;
            farc &= (x < q[0]) | (x > q[1]) << 1 | (y < q[0]) << 2 | (y > q[1]) << 3 | (z < -0.25f) << 4 | (z > fade) << 5;
        }
        if (got_all != all || got_far != (farc != 0)) return 0;
        if (farc) none++; else some++;
    }
    printf("[asm] sombra: %d lotes fuera de la caja y %d dentro\n", none, some);
    return none > 100 && some > 100; /* las dos ramas se probaron */
}

static int test_vertex(void)
{
    static DcVtx q;
    static union { uint32_t w[8]; float f[8]; } got __attribute__((aligned(32)));
    for (int t = 0; t < 20000; t++) {
        uint32_t sh[4] = { 0, rnd() * 2654435761u, rnd() * 2654435761u, 0 }, st = rnd() * 2654435761u, cmd = rnd();
        q.sx = frnd(640); q.sy = frnd(480); q.iw = frnd(10);
        float mk = 1 + frnd(0.01f), su = frnd(0.1f), ou = frnd(2), sv = frnd(0.1f), ov = frnd(2);
        memset(&got, 0x5A, sizeof got);
        dc_vertex(&got, &q, sh, st, mk, su, ou, sv, ov, cmd);
        if (got.w[0] != cmd || got.f[1] != q.sx || got.f[2] != q.sy || got.w[6] != sh[1] || got.w[7] != sh[2]) return 0;
        const float want[3] = { q.iw * mk, (int16_t)(st >> 16) * su + ou, (int16_t)st * sv + ov };
        const float have[3] = { got.f[3], got.f[4], got.f[5] };
        for (int i = 0; i < 3; i++)
            if (fabsf(have[i] - want[i]) > 1e-5f * (1 + fabsf(want[i]) + 2)) return 0;
    }
    return 1;
}

static int test_copy(void)
{
    static uint32_t src[40] __attribute__((aligned(32))), dst[44] __attribute__((aligned(32))), want[16], got[16];
    for (int n = 1; n < 20; n++) {
        for (int i = 0; i < 40; i++) src[i] = rnd() * 2654435761u; /* tambien NaN y desnormales */
        memset(dst, 0x5A, sizeof dst);
        dc_copy8(dst + 2, src + 2 * (n & 1), n);
        if (memcmp(dst + 2, src + 2 * (n & 1), n * 8) || dst[1] != 0x5A5A5A5A || dst[2 + n * 2] != 0x5A5A5A5A) return 0;
    }
    for (int t = 0; t < 500; t++) {
        float m[16];
        for (int i = 0; i < 16; i++) m[i] = t & 1 ? (int)(rnd() & 0xFFFF) / 131072.0f - 0.25f : frnd(i % 4 == 3 ? 100 : 30000);
        rsp_matrix_pack(got, m); ref_rsp_matrix_pack(want, m);
        if (memcmp(got, want, sizeof got)) return 0;
    }
    return 1;
}

static int test_wrap(void) /* dc_st.h con una textura de 32 texeles */
{
    const DcWrap w[2] = { { 10, 0, 32, 16 }, { 10, 0, 32, 16 } };
#define ST(s, t) ((uint32_t)(uint16_t)(s) << 16 | (uint16_t)(t))
    static const uint32_t in[3][3] = {
        { ST(0, 1024), ST(1024, 2048), ST(512, 1500) },   /* cabe: los bordes entran medio texel */
        { ST(-1024, -8), ST(0, 1032), ST(-40, 500) },     /* cabe, negativos y con algo de holgura */
        { ST(0, 0), ST(2048, 3072), ST(100, 100) },       /* repite: no se toca */
    };
    static const uint32_t want[3][3] = {
        { ST(0, 1024), ST(992, 2016), ST(512, 1500) },
        { ST(-1024, 0), ST(-32, 992), ST(-40, 500) },
        { ST(0, 0), ST(2048, 3072), ST(100, 100) },
    };
#undef ST
    uint32_t out[4];
    for (int i = 0; i < 3; i++)
        if (memcmp(dc_st_inset(w, in[i], 3, out), want[i], sizeof want[i])) return 0;
    return 1;
}

int dc_asm_selftest(void)
{
    static const struct { const char *name; int (*fn)(void); } tests[] = {
        {"matematicas", test_math}, {"visibilidad", test_rle}, {"vertices", test_xform}, {"luces", test_light}, {"copias", test_copy}, {"silueta", test_span}, {"sombra", test_shadow}, {"vertice", test_vertex}, {"costuras", test_wrap}};
    float a[12], b[12];
    int ok = 1;
    for (unsigned i = 0; i < sizeof(tests) / sizeof(*tests); i++)
        if (!tests[i].fn()) {
            printf("[selftest] FALLO asm %s\n", tests[i].name);
            ok = 0;
        }
    for (int i = 0; i < 12; i++) a[i] = b[i] = frnd(1);
    /* orientativo: Flycast no modela la segmentacion del SH4 */
    TIME("matriz x matriz", math_scalar_util_3(a, b, b), ref_math_scalar_util_3(a, b, b));
    TIME("matriz x vector", math_scalar_util_4(a, b, b), ref_math_scalar_util_4(a, b, b));
    TIME("normalizar", vec3_normalize(b), ref_vec3_normalize(b));
    mat_load(&mtx);
    TIME("32 vertices", dc_vtx_xform(vtx, (const void *)pos, N), ref_xform(vtx, (const void *)pos, N));
    return ok;
}
