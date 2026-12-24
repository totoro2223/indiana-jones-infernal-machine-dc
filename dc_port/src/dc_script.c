/* Pruebas sin manos (opcion IJIM_SCRIPT): pulsa el mando segun un guion y saca capturas por el
 * puerto serie (tools/capturas.py las pasa a PNG). El guion es un .h con lineas
 *   { ms, "botones", ms_pulsado },   botones: S A B X Y, cruceta U D < >, gatillos l r,
 *   palo 8 2 4 6, "!" = captura. Sin ms_pulsado: 200. */
#include <kos.h>
#include <dc/scif.h>
#include <stdio.h>
#include <string.h>
#include "dc_gfx.h"
#include "dc_script.h"

static const struct { uint32_t at; const char *keys; uint32_t hold; } kScript[] = {
#include IJIM_SCRIPT_FILE
    { ~0u, "", 0 },
};

/* El scif de KOS se apaga para siempre si el emulador tarda en vaciarlo: aqui se espera lo que haga falta. */
static void out(const char *s)
{
    volatile uint8_t *tx = (volatile uint8_t *)0xffe8000c;
    volatile uint16_t *fs = (volatile uint16_t *)0xffe80010;
    static int fast;
    if (!fast) { /* a 57600 una captura tarda medio minuto */
        scif_set_parameters(1562500, 1);
        scif_init();
        fast = 1;
    }
    for (; *s; s++) {
        while (!(*fs & 0x20))
            ;
        *tx = *s;
        *fs &= ~0x60;
    }
}

static void shot(int n)
{
    /* la imagen que se ve (RGB565, 640x480), 1 de cada 2 puntos en RGB332 */
    const volatile uint16_t *fb = (const volatile uint16_t *)(0xa5000000u + (*(volatile uint32_t *)0xa05f8050 & 0x7ffffc));
    static const char hex[] = "0123456789abcdef";
    char line[648];
    for (int y = 0; y < 240; y++) {
        char *p = line;
        for (int x = 0; x < 320; x++) {
            uint16_t c = fb[y * dc_gfx_h / 240 * 640 + x * dc_gfx_w / 320];
            uint8_t v = (c >> 8 & 0xe0) | (c >> 6 & 0x1c) | (c >> 3 & 3);
            *p++ = hex[v >> 4];
            *p++ = hex[v & 15];
        }
        *p = 0;
        char head[24];
        sprintf(head, "[fb] %d %d ", n, y);
        out(head);
        out(line);
        out("\r\n");
    }
}

cont_state_t *dc_script_pad(void)
{
    static cont_state_t st;
    static int next, shots;
    static uint64_t until;
    static uint64_t frozen; /* las capturas paran el juego: no cuentan */
    uint64_t t = timer_ms_gettime64() - frozen;
    if (until && t >= until) {
        memset(&st, 0, sizeof st);
        until = 0;
    }
    if (!until && t >= kScript[next].at) {
        const char *k = kScript[next].keys;
        {
            char msg[64];
            snprintf(msg, sizeof msg, "[script] %lu ms: %s\r\n", (unsigned long)t, k);
            out(msg);
        }
        if (*k == '!') {
            uint64_t from = timer_ms_gettime64();
            shot(shots++);
            frozen += timer_ms_gettime64() - from;
        } else {
            for (; *k; k++)
                switch (*k) {
                case 'S': st.buttons |= CONT_START; break;
                case 'A': st.buttons |= CONT_A; break;
                case 'B': st.buttons |= CONT_B; break;
                case 'X': st.buttons |= CONT_X; break;
                case 'Y': st.buttons |= CONT_Y; break;
                case 'U': st.buttons |= CONT_DPAD_UP; break;
                case 'D': st.buttons |= CONT_DPAD_DOWN; break;
                case '<': st.buttons |= CONT_DPAD_LEFT; break;
                case '>': st.buttons |= CONT_DPAD_RIGHT; break;
                case 'l': st.ltrig = 255; break;
                case 'r': st.rtrig = 255; break;
                case '8': st.joyy = -127; break;
                case '2': st.joyy = 127; break;
                case '4': st.joyx = -127; break;
                case '6': st.joyx = 127; break;
                }
            until = t + (kScript[next].hold ? kScript[next].hold : 200);
        }
        next++;
    }
    return &st;
}
