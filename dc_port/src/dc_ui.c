#include "dc_ui.h"

#include <dc/biosfont.h>
#include <dc/pvr.h>
#include <arch/timer.h>
#include <dc/maple.h>
#include <dc/maple/controller.h>
#include <stdio.h>
#include <string.h>

#include "dc_bump.h"
#include "dc_gfx.h"
#include "dc_save.h"
#include "dc_shadow.h"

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

static pvr_ptr_t tex;

/* Con la VRAM recien estrenada: en plena partida esta llena de texturas del juego y no hay hueco. */
void dc_ui_vram(void)
{
    volatile uint32_t *d;
    int c, y, x;
    if (!(tex = pvr_mem_malloc(512 * 128 * 2))) return;
    for (c = 0; c < 95; c++)
        for (y = 0; y < CH; y++) {
            const uint8_t *g = g_font[c] + y / 2 * 3;
            int row = y & 1 ? (g[1] & 15) << 8 | g[2] : g[0] << 4 | g[1] >> 4;
            d = (volatile uint32_t *)((uint16_t *)tex + (c / COLS * CH + y) * 512 + c % COLS * CW);
            for (x = 0; x < CW; x += 2)
                *d++ = (row >> (11 - x) & 1 ? 0xFFFF : 0) | (row >> (10 - x) & 1 ? 0xFFFF0000u : 0);
        }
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

/* --- Menu de imagen ------------------------------------------------------------------------- */
volatile int dc_ui_menu_open;
static int g_fps, g_row;
static const struct { const char *name; int relief, soft; } kMode[] = {
    { "GRAPHICS", 1, 1 }, { "PERFORMANCE", 0, 1 }, { "ORIGINAL", 0, 0 },
};
enum { MODES = 3, ROWS = 5 };

uint32_t dc_opt_value(void) { return 0x49440000u | dc_bump_on | dc_shadow_on << 1 | g_fps << 2; }
void dc_opt_load(uint32_t v)
{
    if (v >> 16 != 0x4944) return;
    dc_bump_on = v & 1; dc_shadow_on = v >> 1 & 1; g_fps = v >> 2 & 1;
}

static int mode(void)
{
    int i;
    for (i = 0; i < MODES && (kMode[i].relief != dc_bump_on || kMode[i].soft != dc_shadow_on); i++) ;
    return i;
}

int dc_ui_menu_step(void)
{
    static uint32_t was = ~0u;
    static int closing;
    maple_device_t *d = maple_enum_type(0, MAPLE_FUNC_CONTROLLER);
    cont_state_t *st = d ? maple_dev_status(d) : NULL;
    uint32_t now = st ? st->buttons : 0, hit;
    int turn;
    if (st && st->joyy < -64) now |= CONT_DPAD_UP;
    if (st && st->joyy > 64) now |= CONT_DPAD_DOWN;
    if (st && st->joyx < -64) now |= CONT_DPAD_LEFT;
    if (st && st->joyx > 64) now |= CONT_DPAD_RIGHT;
    hit = now & ~was; was = now;
    if (closing) { /* que el juego no vea el boton con que se sale */
        if (now) return 1;
        closing = 0; was = ~0u;
        dc_ui_menu_open = 0;
        dc_save_options();
        return 0;
    }
    if (hit & CONT_DPAD_UP) g_row = (g_row + ROWS - 1) % ROWS;
    if (hit & CONT_DPAD_DOWN) g_row = (g_row + 1) % ROWS;
    turn = hit & CONT_DPAD_LEFT ? -1 : hit & (CONT_DPAD_RIGHT | CONT_A) ? 1 : 0;
    if (turn && g_row == 0) {
        int m = mode();
        m = m == MODES ? 0 : (m + turn + MODES) % MODES;
        dc_bump_on = kMode[m].relief; dc_shadow_on = kMode[m].soft;
    }
    if (turn && g_row == 1) dc_bump_on ^= 1;
    if (turn && g_row == 2) dc_shadow_on ^= 1;
    if (turn && g_row == 3) g_fps ^= 1;
    if (hit & (CONT_B | CONT_START) || (g_row == 4 && hit & CONT_A)) closing = 1;
    return 1;
}

static pvr_vertex_t *menu(pvr_vertex_t *v)
{
    const char *val[ROWS] = { mode() < MODES ? kMode[mode()].name : "CUSTOM", dc_bump_on ? "ON" : "OFF",
                              dc_shadow_on ? "SOFT" : "ORIGINAL", g_fps ? "ON" : "OFF", "" };
    static const char *name[ROWS] = { "MODE", "BUMP MAPPING", "SHADOWS", "FPS COUNTER", "BACK" };
    int i;
    v = text(v, 320 - 15 * CW / 2, 130, "DISPLAY OPTIONS", 0xFFFFE070);
    for (i = 0; i < ROWS; i++) {
        uint32_t c = i == g_row ? 0xFFFFFFFF : 0xFFB09040;
        v = text(v, 150, 180 + i * 32, name[i], c);
        v = text(v, 490 - (int)strlen(val[i]) * CW, 180 + i * 32, val[i], c);
    }
    return v;
}

int dc_ui_cells(void *cells, int max)
{
    pvr_vertex_t *v = cells;
    pvr_poly_cxt_t cxt;
    static uint64_t since;
    static int frames, fps;
    uint64_t t;
    if (g_fps && (frames++, t = timer_us_gettime64()) - since >= 1000000) {
        fps = (int)((uint64_t)frames * 10000000 / (t - since));
        frames = 0; since = t;
    }
    if ((g_left <= 0 && !g_fps && !dc_ui_menu_open) || max < 1024 || !tex) return 0;
    if (dc_ui_menu_open) {
        pvr_poly_cxt_col(&cxt, PVR_LIST_TR_POLY);
        cxt.gen.culling = PVR_CULLING_NONE;
        cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
        pvr_poly_compile((pvr_poly_hdr_t *)v++, &cxt);
        v = quad(v, 120, 110, 400, 240, FRONT / 2, 0, 0, 0xC0000000);
    }
    pvr_poly_cxt_txr(&cxt, PVR_LIST_TR_POLY, PVR_TXRFMT_ARGB1555 | PVR_TXRFMT_NONTWIDDLED, 512, 128, tex, PVR_FILTER_NONE);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
    pvr_poly_compile((pvr_poly_hdr_t *)v++, &cxt);
    if (g_left > 0) {
        g_left--;
        v = text(v, 320 - (int)strlen(g_text) * CW / 2, 400, g_text, 0xFFFFE070);
    }
    if (g_fps) {
        char s[24];
        snprintf(s, sizeof s, "%d.%d  %lu", fps / 10, fps % 10, (unsigned long)dc_gfx_us / 1000);
        v = text(v, 40, 24, s, 0xFF80FF80);
    }
    if (dc_ui_menu_open) v = menu(v);
    return v - (pvr_vertex_t *)cells;
}
