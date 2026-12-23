/* DLL de PC para convert_fs.py: usa tal cual las conversiones BE -> LE de pc_asset_endian.c,
 * poniendo las lecturas "reales" del cartucho en lugar de las del juego.
 *   gcc -O2 -w -shared -static -I<repo> -I<repo>/pc_port/include fsconv.c pc_hle_asm_rewrites.c -o fsconv.dll */
#include <stdio.h>
#include <windows.h>
static int avisos; /* el original solo escribe en stderr cuando no sabe convertir algo */
#define fprintf(...) (avisos++)
#include "pc_port/src/loader/pc_asset_endian.c"
#undef fprintf

#define API __declspec(dllexport)

/* --- Variables y funciones del juego que el archivo espera --- */
uint32_t drive_dir_entry_count, drive_dir_table_base, drive_blob_data_base = 0x1000;
pc_drive_slot_t drive_slot_entries[2];
pc_drive_handle_t drive_handle_table[16];
int32_t drive_ring_active_slot;
uint8_t drive_dir_seg_count[16], g_hud_tex_decomp_scratch_buf;
uint16_t drive_xfer_str_count;
uint32_t world_ptr, texmat_table, inst_rec_tbl, os_running_thread;
int32_t drive_entry_stored_size(int32_t s, const char *n) { return 0; }
void *pc_hle_current_thread_va(void) { return 0; }
void pc_hle_charge_add(uint64_t t) {}
void *heap_alloc(int32_t n, uint8_t f) { return 0; }
void record_grid_emit_dispatch(void *n, uint32_t a, uint32_t b, uint8_t c) {}
void __real_spawn_boot_asset_tasks(void) {}
void sithPlayerControls_StartJumpVelocity(void) {} /* lo pide pc_hle_asm_rewrites.c */
void *__real_res_load_by_name(char *n) { return 0; }
void __real_record_emit_driver(int32_t r) {}
void *__real_scene_bundle_build(int32_t a, int32_t b, uint16_t c, uint16_t d, uint16_t e, uint16_t f,
                                uint8_t g, int32_t h) { return 0; }
int32_t __real_jpeg_decode_tile(void *c, uint8_t *d, uint8_t s) { return 0; }
int32_t __real_drive_dma_read_slot_request(uint32_t cart, uint8_t *buf, uint32_t len) { return 0; }
void __real_drive_dma_remainder_chunk_pump(int32_t slot) {}
extern void codec_backref_decompress(const uint8_t *src, uint8_t *dst); /* pc_hle_asm_rewrites.c */
void __real_codec_backref_decompress(void *src, void *dst) { codec_backref_decompress(src, dst); }

/* Archivo abierto (siempre fd 0), entero y tal como esta en la ROM */
static const uint8_t *src;
static uint32_t src_size;
static void leer(int32_t off, int32_t size, void *dst)
{
    for (int32_t i = 0; i < size; i++)
        ((uint8_t *)dst)[i] = (uint32_t)(off + i) < src_size ? src[off + i] : 0;
}
uint8_t __real_drive_ring_post_read(void *r, int32_t fd, int32_t off, int32_t size, void *buf)
{
    leer(off, size, buf);
    return 0;
}
void __real_rom_block_read_wait(int32_t fd, int32_t off, int32_t size, int32_t dst)
{
    leer(off, size, (void *)(uintptr_t)(uint32_t)dst);
}

/* --- Memoria: el codigo guarda punteros en 32 bits, asi que vive por debajo de 2 GB --- */
enum { RAIZ = 0, TOC = 0x100, MUNDO = 0x20000, OLST = 0x21000, OMOD = 0x30000, BUF = 0x80000, TOTAL = 0x1000000 };
static uint8_t *mem;
#define VA(o) ((uint32_t)(uintptr_t)(mem + (o)))

API int fs_init(void)
{
    for (uintptr_t a = 0x10000000; !mem && a < 0x7f000000; a += 0x1000000)
        mem = VirtualAlloc((void *)a, TOTAL, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    return mem != 0;
}
API int fs_avisos(void) { return avisos; }

/* Tabla raiz (2 entradas de 32 B), cabecera del volumen (8 B) y TOC. Deja montado el TOC para fs_leer. */
API void fs_montar(uint8_t *raiz, uint8_t *cab, uint8_t *toc, uint32_t toc_size)
{
    memcpy(mem + RAIZ, raiz, 64);
    drive_dir_table_base = VA(RAIZ);
    drive_dir_entry_count = 2;
    __wrap_spawn_boot_asset_tasks();
    memcpy(raiz, mem + RAIZ, 64);
    uint32_t off = ((pc_drive_dir_entry_t *)(mem + RAIZ))->blob_off;
    __wrap_drive_dma_remainder_chunk_pump(__wrap_drive_dma_read_slot_request(drive_blob_data_base + off, cab, 8));
    memcpy(mem + TOC, toc, toc_size);
    drive_slot_entries[0].active = 1;
    drive_slot_entries[0].image_buf = VA(TOC);
    drive_slot_entries[0].node_count = toc_size / 32;
    __wrap_drive_dma_remainder_chunk_pump(__wrap_drive_dma_read_slot_request(0, mem + TOC, toc_size));
    memcpy(toc, mem + TOC, toc_size);
}

/* Recurso que el juego carga entero con res_load_by_name */
API void fs_recurso(const char *nombre, uint8_t *buf, uint32_t size) { pc_asset_swap_by_name(nombre, buf, size); }

/* Tablas olst/omod (ya LE) del nivel, para las lecturas de level/ogeo */
API void fs_nivel(const uint8_t *olst, uint32_t nolst, const uint8_t *omod, uint32_t nomod)
{
    uint8_t *w = mem + MUNDO, *mm = w + 0x200;
    memcpy(mem + OLST, olst, nolst);
    memcpy(mem + OMOD, omod, nomod);
    *(uint16_t *)(w + 0x48) = nolst / 2;
    *(uint32_t *)(w + 0x68) = VA(MUNDO + 0x200);
    *(uint32_t *)(mm + 0x08) = VA(OLST);
    *(uint32_t *)(mm + 0x0c) = VA(OMOD);
    world_ptr = VA(MUNDO);
}

API void fs_abrir(uint32_t nodo, const uint8_t *datos, uint32_t size)
{
    drive_handle_table[0].active = 1;
    drive_handle_table[0].file = VA(TOC) + nodo * 32;
    src = datos;
    src_size = size;
}

/* Una lectura del juego: bloque=1 rom_block_read_wait, bloque=0 drive_ring_post_read */
API int fs_leer(int bloque, int32_t off, int32_t size, uint8_t *dst)
{
    uint8_t *b = mem + BUF;
    if (size > TOTAL - BUF)
        return 0;
    if (bloque) {
        __wrap_rom_block_read_wait(0, off, size, (int32_t)VA(BUF));
    } else {
        if (off == 0 && size == 12)
            b = drive_dir_seg_count; /* cabecera de txt_* */
        __wrap_drive_ring_post_read(0, 0, off, size, b);
        if (off == 0 && size == 12)
            memcpy(&drive_xfer_str_count, b + 2, 2);
    }
    memcpy(dst, b, size);
    return 1;
}

/* Plantilla de level/tmpl: descompresion + conversion posterior, como en sithTemplate_CacheLoadByIndex */
API void fs_plantilla(const uint8_t *lz, uint8_t *dst)
{
    *(uint32_t *)(mem + MUNDO + 0xa0) = VA(BUF);
    world_ptr = VA(MUNDO);
    __wrap_codec_backref_decompress((void *)lz, mem + BUF);
    memcpy(dst, mem + BUF, 0x1fc);
}
