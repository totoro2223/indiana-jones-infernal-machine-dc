/* Bucles pesados de convert_sound.py: ADPCM de MusyX N64 -> PCM, voces GSM -> PCM y PCM -> ADPCM del AICA.
 *
 *     sndconv n64   samp  lista  pcm         lista: u32 posicion, muestras
 *     sndconv voces mort  pcm    informe     informe: 3 x u32 por voz (muestras, palabras de datos, palabras leidas)
 *     sndconv aica  pcm   lista  adpcm  pcm  lista: u32 muestras; cada clip sale alineado a 32 bytes
 *
 * El GSM lo decodifica el codigo del juego (overlay/audio), con punteros de 32 bits: lo que se le pasa es
 * estatico y el ejecutable se enlaza por debajo de los 2 GB. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define size_t msx_size_t /* las cabeceras del decomp traen los suyos, de 32 bits en Windows */
#define uintptr_t msx_uintptr_t
#include "musyx_types.h"
#include "f5_ovl_ui_types.h"
#undef size_t
#undef uintptr_t

typedef unsigned long long usize;

static void *load(const char *path, usize *size) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(1); }
    fseek(f, 0, SEEK_END);
    usize n = ftell(f);
    rewind(f);
    u8 *p = calloc(1, n + 64);
    if (fread(p, 1, n, f) != n) { perror(path); exit(1); }
    fclose(f);
    if (size) *size = n;
    return p;
}

static FILE *create(const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(1); }
    return f;
}

static int clamp16(int v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }
static s16 be16(const u8 *p) { return (s16)(p[0] << 8 | p[1]); }
static u32 be32(const u8 *p) { return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

/* 256 bytes de tablas (8 predictores x 2 x 8 s16) y bloques de 40 bytes = 2 tramos de 32 muestras. Cada tramo
 * trae sus 2 primeras muestras sin comprimir (4 bytes al principio del bloque) y 16 bytes: predictor y
 * desplazamiento, y 30 nibbles. */
static void n64_tramo(const u8 *book, const u8 *block, int half, s16 *out) {
    const u8 *raw = block + half * 4, *nib = block + 8 + half * 16;
    const u8 *b = book + (nib[0] >> 4) * 32;
    int shift = nib[0] & 15, coef[2][8], r[32], i, j, k;
    for (i = 0; i < 16; i++) coef[i >> 3][i & 7] = be16(b + i * 2);
    for (i = 2; i < 32; i++) r[i] = (s16)((nib[i >> 1] << (i & 1 ? 12 : 8)) & 0xf000) >> shift;
    out[0] = be16(raw);
    out[1] = be16(raw + 2);
    for (i = 2; i < 32; i = k) { /* grupos de 6, 8, 8 y 8 */
        k = i == 2 ? 8 : i + 8;
        int l1 = out[i == 2 ? 0 : i - 2], l2 = out[i == 2 ? 1 : i - 1];
        for (j = i; j < k; j++) {
            long long acc = ((long long)r[j] << 11) + coef[0][j - i] * l1 + coef[1][j - i] * l2;
            for (int m = i; m < j; m++) acc += coef[1][j - 1 - m] * r[m];
            out[j] = clamp16((int)(acc >> 11));
        }
    }
}

static int do_n64(char **a) {
    usize n;
    u8 *samp = load(a[0], 0);
    u32 *list = load(a[1], &n);
    FILE *f = create(a[2]);
    for (usize i = 0; i < n / 8; i++) {
        const u8 *s = samp + list[i * 2];
        for (u32 pos = 0, len = list[i * 2 + 1]; pos < len; pos += 32) {
            s16 out[32];
            n64_tramo(s, s + 256 + pos / 64 * 40, pos / 32 & 1, out);
            fwrite(out, 2, len - pos < 32 ? len - pos : 32, f);
        }
    }
    return fclose(f);
}

/* --- voces: lo que el juego pide al sistema --- */
static int msgs;
static const u8 *mort_end;
void bzero(u8 *p, s32 n) { memset(p, 0, n); }
s32 osCreateMesgQueue() { msgs = 0; return 0; }
s32 osRecvMesg(void *q, void *m, s32 wait) { return msgs ? msgs--, 0 : -1; }
static void dma(s32 src, u32 dst, s32 len, void *q) {
    const u8 *s = (const u8 *)(usize)(u32)src;
    usize left = s < mort_end ? mort_end - s : 0;
    memcpy((void *)(usize)dst, s, left < (usize)len ? left : (usize)len);
    msgs++;
}

extern void audio_stream_slot_init(STREAM_SLOT_N64 *, int, void *, u32, int);
extern void audio_stream_decode_pump(AudStreamU *);

static u8 mort[8 << 20];
static union { STREAM_SLOT_N64 s; AudStreamU u; u8 room[0x2000]; } slot;

static int do_voces(char **a) {
    static s16 ring[3040]; /* el tamano que calcula sndStreamAlloc para 11.000 Hz */
    usize size;
    u8 *file = load(a[0], &size);
    if (size > sizeof mort - 4096) return 1;
    memcpy(mort, file, size);
    mort_end = mort + size;
    FILE *f = create(a[1]), *r = create(a[2]);
    for (u32 i = 0, n = be32(mort); i < n; i++) {
        u8 *clip = mort + (be32(mort + 4 + i * 4) & 0xffffff);
        u32 total = (be32(clip + 4) >> 16) * 160, info[3];
        memset(&slot, 0, sizeof slot);
        audio_stream_slot_init(&slot.s, (int)(usize)clip, ring, 3040, (int)(usize)dma);
        slot.s.decode_mode = 1; /* tramas por vuelta (el juego pide 2): para ver donde acaba cada una */
        for (u32 turns = 0; (u32)slot.s.decode_write_pos < total && turns < total; turns++) {
            u32 pos = slot.s.decode_write_pos;
            audio_stream_decode_pump(&slot.u);
            if ((u32)slot.s.decode_write_pos != pos) fwrite(&ring[pos % 3040], 2, 160, f);
            slot.s.decode_read_pos = slot.s.decode_write_pos; /* ya consumido */
        }
        info[0] = slot.s.decode_write_pos;
        info[1] = be32(clip + 8) & 0xffffff;
        info[2] = (slot.u.a.bits_total_u32 + 31) / 32;
        fwrite(info, 4, 3, r);
    }
    fclose(r);
    return fclose(f);
}

/* --- ADPCM del AICA: haz de las BEAM mejores secuencias --- */
#define BEAM 6
typedef struct { double err; int hist, step; u8 from, nib; } Path;

static int aica_step(int nib, int hist, int *step) {
    static const int scale[8] = {230, 230, 230, 230, 307, 409, 512, 614};
    int d = (*step * (2 * (nib & 7) + 1)) >> 3, s = *step * scale[nib & 7] >> 8;
    if (d > 32767) d = 32767;
    *step = s < 127 ? 127 : s > 24576 ? 24576 : s;
    return clamp16(nib & 8 ? hist - d : hist + d);
}

static void aica_encode(const s16 *in, u32 n, u8 *nibs) {
    Path prev[BEAM] = {{0, 0, 127}}, best[BEAM];
    u8 (*back)[BEAM] = malloc((usize)n * BEAM + 1); /* de que camino viene cada uno << 4 | nibble */
    int count = 1;
    for (u32 i = 0; i < n; i++) {
        int found = 0;
        for (int k = 0; k < count; k++) {
            /* El nibble que mas se acerca y sus vecinos: el resto nunca gana. */
            int diff = in[i] - prev[k].hist, m = ((diff < 0 ? -diff : diff) << 2) / prev[k].step;
            for (int v = m > 8 ? 7 : m > 0 ? m - 1 : 0; v <= m + 1 && v < 8; v++) {
                int nib = v | (diff < 0 ? 8 : 0), step = prev[k].step, hist = aica_step(nib, prev[k].hist, &step), at;
                double e = prev[k].err + (double)(in[i] - hist) * (in[i] - hist);
                for (at = 0; at < found && !(best[at].hist == hist && best[at].step == step); at++) ;
                if (at == BEAM) at--;
                else if (at == found) best[found++].err = 1e300;
                if (best[at].err <= e) continue;
                for (; at > 0 && best[at - 1].err > e; at--) best[at] = best[at - 1];
                best[at] = (Path){e, hist, step, k, nib};
            }
        }
        for (int k = 0; k < found; k++) {
            back[i][k] = best[k].from << 4 | best[k].nib;
            prev[k] = best[k];
        }
        count = found;
    }
    for (int k = 0; n--; k = back[n][k] >> 4) nibs[n] = back[n][k] & 15;
    free(back);
}

static int do_aica(char **a) {
    usize n;
    s16 *pcm = load(a[0], 0);
    u32 *list = load(a[1], &n);
    FILE *f = create(a[2]), *g = create(a[3]);
    for (usize i = 0; i < n / 4; i++) {
        u32 len = list[i], bytes = ((len + 1) / 2 + 31) & ~31u;
        u8 *nibs = calloc(1, bytes * 2 + 1);
        aica_encode(pcm, len, nibs);
        int hist = 0, step = 127;
        for (u32 j = 0; j < len; j++) { /* lo que sonara: se decodifica lo que se escribe */
            s16 v = hist = aica_step(nibs[j], hist, &step);
            fwrite(&v, 2, 1, g);
        }
        for (u32 j = 0; j < bytes; j++) nibs[j] = nibs[j * 2] | nibs[j * 2 + 1] << 4;
        fwrite(nibs, 1, bytes, f);
        free(nibs);
        pcm += len;
    }
    fclose(g);
    return fclose(f);
}

int main(int argc, char **argv) {
    if (argc == 5 && !strcmp(argv[1], "n64")) return do_n64(argv + 2);
    if (argc == 5 && !strcmp(argv[1], "voces")) return do_voces(argv + 2);
    if (argc == 6 && !strcmp(argv[1], "aica")) return do_aica(argv + 2);
    return 1;
}
