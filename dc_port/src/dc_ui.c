#include "dc_ui.h"

#include <dc/biosfont.h>
#include <dc/pvr.h>
#include <string.h>

#define CW 12
#define CH 24
#define COLS 42 /* 512 / CW */
#define FRONT 1e15f

static char g_text[64];
static int g_left; /* cuadros que le quedan al cartel */

static uint8_t g_font[95][CH * CW / 8]; /* 1 bit por punto, filas de 12 seguidas */

/* Al arrancar y antes de leer el disco: la ROM de la BIOS comparte bus con el lector. */
void dc_ui_init(void)
{
    int c;
    for (c = 0; c < 95; c++) memcpy(g_font[c], bfont_find_char(c + 32), sizeof g_font[c]);
}

static pvr_ptr_t font(void)
{
    static pvr_ptr_t tex;
    volatile uint32_t *d;
    int c, y, x;
    if (tex || !(tex = pvr_mem_malloc(512 * 128 * 2))) return tex;
    for (c = 0; c < 95; c++)
        for (y = 0; y < CH; y++) {
            const uint8_t *g = g_font[c] + y / 2 * 3;
            int row = y & 1 ? (g[1] & 15) << 8 | g[2] : g[0] << 4 | g[1] >> 4;
            d = (volatile uint32_t *)((uint16_t *)tex + (c / COLS * CH + y) * 512 + c % COLS * CW);
            for (x = 0; x < CW; x += 2)
                *d++ = (row >> (11 - x) & 1 ? 0xFFFF : 0) | (row >> (10 - x) & 1 ? 0xFFFF0000u : 0);
        }
    return tex;
}

static pvr_vertex_t *quad(pvr_vertex_t *v, float x, float y, float w, float h, float z, float u, float t, uint32_t argb)
{
    int i;
    for (i = 0; i < 4; i++, v++) {
        int r = i >> 1, up = i & 1;
        v->flags = i == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        v->x = x + (r ? w : 0); v->y = y + (up ? 0 : h); v->z = z;
        v->u = (u + (r ? w : 0)) / 512; v->v = (t + (up ? 0 : h)) / 128;
        v->argb = argb; v->oargb = 0;
    }
    return v;
}

static pvr_vertex_t *text(pvr_vertex_t *v, int x, int y, const char *s, uint32_t argb)
{
    for (; *s; s++, x += CW) {
        int c = *s - 32;
        if (c <= 0 || c >= 95) continue;
        v = quad(v, x + 2, y + 2, CW, CH, FRONT, c % COLS * CW, c / COLS * CH, 0xFF000000);
        v = quad(v, x, y, CW, CH, FRONT * 2, c % COLS * CW, c / COLS * CH, argb);
    }
    return v;
}

void dc_ui_notice(const char *s)
{
    strlcpy(g_text, s, sizeof g_text);
    g_left = 75;
}

int dc_ui_cells(void *cells, int max)
{
    pvr_vertex_t *v = cells;
    pvr_poly_cxt_t cxt;
    pvr_ptr_t f;
    if (g_left <= 0 || max < (int)sizeof g_text * 8 + 1 || !(f = font())) return 0;
    g_left--;
    pvr_poly_cxt_txr(&cxt, PVR_LIST_TR_POLY, PVR_TXRFMT_ARGB1555 | PVR_TXRFMT_NONTWIDDLED, 512, 128, f, PVR_FILTER_NONE);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
    pvr_poly_compile((pvr_poly_hdr_t *)v++, &cxt);
    v = text(v, 320 - (int)strlen(g_text) * CW / 2, 400, g_text, 0xFFFFE070);
    return v - (pvr_vertex_t *)cells;
}
