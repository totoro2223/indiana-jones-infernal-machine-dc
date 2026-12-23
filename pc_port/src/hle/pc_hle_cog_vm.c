/* pc_hle_cog_vm.c — Native C implementation of the retail 53-opcode Sith COG
 * bytecode virtual machine (cog_program_step @ 0x41029cb0 + ovl_island_41029dd0
 * + ovl_island_4102a8e8 + cog_param_push/pop + tile_block_advance_refcount).
 *
 * Transcribed faithfully from rom_match/rom_build/asm/nonmatchings/overlay/:
 *   - cog_program_step.s
 *   - ovl_island_41029dd0.s (53 opcodes 0x00..0x34 + RET @ 0x4102a7a0)
 *   - ovl_island_4102a8e8.s (14 argument poppers + symref deref + var store)
 *   - cog_param_push.s / cog_param_pop.s
 *   - tile_block_advance_refcount.s
 *
 * Overrides the weak no-op stub in pc_hle_closure_stubs.c. */

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

extern uint32_t world_ptr;
extern uint8_t *tile_slot_acquire_refcount(int32_t cog_id, int32_t blk_idx);
extern void tile_refcount_dec(int32_t cog_id, int32_t blk_idx);
extern void cog_message_pair_enqueue(void *rec);
extern void *alloc_thing_from_world_template_entry(int32_t template_id);
extern void *sithTemplate_CacheLoadByIndex(int32_t cache_id);

static inline float u32_to_f32(uint32_t u)
{
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static inline uint32_t f32_to_u32(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

/* Exact-ABI 404-verb dispatch table (generated from 0x4004A820 + compiled C defs). */
#include "pc_hle_cog_verbs_gen.inc"

/* Retail return-type lookup table @ 0x4004A500 (16 bytes indexed by sig >> 60). */
static const uint8_t kCogRetTypeTable[16] = {
    0, 4, 3, 0, 0, 0, 0, 0, 0, 0, 0, 6, 0, 0, 0, 0
};

/* Global COG float scratch register bank @ 0x4004A4C0 (16 floats). */
#ifdef __DREAMCAST__
#include "pc_guestmem.h" /* dc_port */
#define COG_VA(va) ((uint32_t)pc_guest_ptr(va))
#else
#define COG_VA(va) (va)
#endif
#define COG_GLOBAL_REGS ((float *)(uintptr_t)COG_VA(0x4004A4C0u))
/* Fallback zero vector @ 0x4004A510 (3 floats, guest 32-bit address). */
#define COG_ZERO_VEC_VA COG_VA(0x4004A510u)
/* Verb table @ 0x4004A820 (404 entries x 12 bytes: u32 sig_hi, u32 sig_lo, u32 fn). */
#define COG_VERB_TABLE_VA COG_VA(0x4004A820u)
/* Cleared to 0 after every COG verb call (g_thing_template_cand_count @ 0x400807E2). */
#define COG_CAND_COUNT_VA COG_VA(0x400807E2u)

typedef struct CogVmState {
    uint8_t  *rec;       /* $16: SithCog record base */
    uint8_t  *blk_ptr;   /* $17: current 128-byte (32-word) bytecode block */
    uint16_t  pc;        /* $18: word PC */
    int32_t   cur_blk;   /* $19: current block index (pc >> 5), -1 if none */
    uint32_t *s_vals;    /* $20: 16-word value stack (lives on <2GiB thread stack!) */
    uint8_t  *s_types;   /* $21: 16-byte type stack */
    uint32_t *sym_vals;  /* $22: symbol value array inside rec */
    uint8_t  *sym_types; /* $23: symbol type array at rec + 0x60 */
} CogVmState;

static inline uint32_t vm_fetch(CogVmState *vm)
{
    int32_t blk = (int32_t)(vm->pc >> 5);
    if (blk != vm->cur_blk) {
        uint16_t cog_id = *(uint16_t *)(vm->rec + 2);
        if (vm->cur_blk >= 0) {
            tile_refcount_dec((int32_t)cog_id, vm->cur_blk);
        }
        vm->blk_ptr = tile_slot_acquire_refcount((int32_t)cog_id, blk);
        vm->cur_blk = blk;
    }
    uint32_t w = *(uint32_t *)(vm->blk_ptr + ((vm->pc & 31u) * 4u));
    vm->pc = (uint16_t)(vm->pc + 1u);
    *(uint16_t *)(vm->rec + 6) = vm->pc;
    return w;
}

static inline void vm_push_scalar(CogVmState *vm, uint8_t type, uint32_t val)
{
    int8_t sp = *(int8_t *)(vm->rec + 0x11);
    if (sp >= 16) return;
    vm->s_types[sp] = type;
    vm->s_vals[sp] = val;
    *(int8_t *)(vm->rec + 0x11) = (int8_t)(sp + 1);
}

static inline void vm_push_float(CogVmState *vm, float f)
{
    vm_push_scalar(vm, 3, f32_to_u32(f));
}

static inline void vm_push_vec(CogVmState *vm, float x, float y, float z)
{
    int8_t sp = *(int8_t *)(vm->rec + 0x11);
    if (sp >= 16) return;
    if (sp + 3 > 16) {
        /* Matches cog_param_push.s guard (never overruns 16-slot stack). */
        return;
    }
    vm->s_types[sp + 0] = 6;
    vm->s_types[sp + 1] = 6;
    vm->s_types[sp + 2] = 6;
    vm->s_vals[sp + 0] = f32_to_u32(x);
    vm->s_vals[sp + 1] = f32_to_u32(y);
    vm->s_vals[sp + 2] = f32_to_u32(z);
    *(int8_t *)(vm->rec + 0x11) = (int8_t)(sp + 3);
}

static inline void vm_pop_raw(CogVmState *vm, uint8_t *out_type, uint32_t *out_val)
{
    int8_t sp = *(int8_t *)(vm->rec + 0x11);
    if (sp <= 0) {
        *out_type = 0;
        *out_val = 0;
        return;
    }
    sp = (int8_t)(sp - 1);
    uint8_t t = vm->s_types[sp];
    uint32_t v = vm->s_vals[sp];
    if (t == 6) {
        if (sp >= 2) {
            sp = (int8_t)(sp - 2);
            /* Return 32-bit guest pointer to the 3 floats on our <2GiB stack! */
            v = (uint32_t)(uintptr_t)&vm->s_vals[sp];
        } else {
            sp = 0;
            v = COG_ZERO_VEC_VA;
        }
    }
    *(int8_t *)(vm->rec + 0x11) = sp;
    *out_type = t;
    *out_val = v;
}

/* 0x4102ad24: dereference symbol-ref (type == 2) */
static inline void vm_deref_sym(CogVmState *vm, uint8_t *type, uint32_t *val)
{
    if (*type != 2) return;
    uint32_t idx = *val;
    uint8_t st = vm->sym_types[idx];
    uint32_t sv = vm->sym_vals[idx];
    *type = st;
    if (st == 5 || st == 6) {
        *val = (uint32_t)(uintptr_t)&vm->sym_vals[idx];
    } else {
        *val = sv;
    }
}

/* 0x4102a8e8: pop int */
static int32_t vm_pop_int(CogVmState *vm)
{
    uint8_t t;
    uint32_t v;
    vm_pop_raw(vm, &t, &v);
    vm_deref_sym(vm, &t, &v);
    if (t == 4) return (int32_t)v;
    if (t == 3) return (int32_t)u32_to_f32(v);
    return -1;
}

/* 0x4102a928: pop float */
static float vm_pop_float(CogVmState *vm)
{
    uint8_t t;
    uint32_t v;
    vm_pop_raw(vm, &t, &v);
    vm_deref_sym(vm, &t, &v);
    if (t == 3) return u32_to_f32(v);
    if (t == 4) return (float)(int32_t)v;
    return 0.0f;
}

/* 0x4102a974: pop string ptr (type 5) */
static uint32_t vm_pop_str(CogVmState *vm)
{
    uint8_t t;
    uint32_t v;
    vm_pop_raw(vm, &t, &v);
    vm_deref_sym(vm, &t, &v);
    return (t == 5) ? v : 0u;
}

/* 0x4102a9a4: pop vector ptr (type 6) */
static uint32_t vm_pop_vec(CogVmState *vm)
{
    uint8_t t;
    uint32_t v;
    vm_pop_raw(vm, &t, &v);
    vm_deref_sym(vm, &t, &v);
    return (t == 6) ? v : COG_ZERO_VEC_VA;
}

/* 0x4102a9d8: pop raw symref (type 2) */
static uint32_t vm_pop_symref(CogVmState *vm)
{
    uint8_t t;
    uint32_t v;
    vm_pop_raw(vm, &t, &v);
    return (t == 2) ? v : 0u;
}

/* 0x4102aa00..0x4102ad1c: world handle resolvers */
static uint32_t vm_pop_arg_by_nibble(CogVmState *vm, uint32_t nib)
{
    uint8_t *w = (uint8_t *)(uintptr_t)world_ptr;
    switch (nib) {
    case 1:
    case 8:
    case 10:
        return (uint32_t)vm_pop_int(vm);
    case 2:
        return f32_to_u32(vm_pop_float(vm));
    case 3: { /* thing */
        int32_t id = vm_pop_int(vm);
        if (((uint32_t)id >> 24) == 0x80u) {
            return (uint32_t)(uintptr_t)alloc_thing_from_world_template_entry(id);
        }
        uint16_t cnt = *(uint16_t *)(w + 0x4C);
        if (id >= 0 && (uint32_t)id < cnt) {
            uint32_t base = *(uint32_t *)(w + 0x14);
            return base + (uint32_t)id * 0x1FCu;
        }
        return 0u;
    }
    case 4: { /* template */
        int32_t id = vm_pop_int(vm);
        uint16_t cnt = *(uint16_t *)(w + 0x54);
        if (id >= 0 && (uint32_t)id < cnt) {
            return (uint32_t)(uintptr_t)sithTemplate_CacheLoadByIndex(id);
        }
        return 0u;
    }
    case 5: { /* sector */
        int32_t id = vm_pop_int(vm);
        uint16_t cnt = *(uint16_t *)(w + 0x42);
        if (id >= 0 && (uint32_t)id < cnt) {
            uint32_t base = *(uint32_t *)(w + 0x0C);
            return base + (uint32_t)id * 0x40u;
        }
        return 0u;
    }
    case 6: { /* surface */
        int32_t id = vm_pop_int(vm);
        uint16_t cnt = *(uint16_t *)(w + 0x40);
        if (id >= 0 && (uint32_t)id < cnt) {
            uint32_t base = *(uint32_t *)(w + 0x08);
            return base + (uint32_t)id * 0x08u;
        }
        return 0u;
    }
    case 7: { /* keyframe */
        int32_t id = vm_pop_int(vm);
        uint16_t cnt = *(uint16_t *)(w + 0x4A);
        if (id >= 0 && (uint32_t)id < cnt) {
            uint32_t base = *(uint32_t *)(w + 0x10);
            return base + (uint32_t)id * 0x38u;
        }
        return 0u;
    }
    case 9: { /* cog */
        int32_t id = vm_pop_int(vm);
        uint16_t cnt = *(uint16_t *)(w + 0x56);
        if (id >= 0 && (uint32_t)id < cnt) {
            uint32_t base = *(uint32_t *)(w + 0x18);
            uint16_t *offs = (uint16_t *)(uintptr_t)(*(uint32_t *)(w + 0x1C));
            return base + offs[id];
        }
        return 0u;
    }
    case 11:
        return vm_pop_vec(vm);
    case 12: { /* model */
        int32_t id = vm_pop_int(vm);
        uint16_t cnt = *(uint16_t *)(w + 0x48);
        if (id >= 0 && (uint32_t)id < cnt) {
            uint8_t *mgr = (uint8_t *)(uintptr_t)(*(uint32_t *)(w + 0x68));
            uint16_t *offs = (uint16_t *)(uintptr_t)(*(uint32_t *)(mgr + 0x08));
            uint32_t base = *(uint32_t *)(mgr + 0x0C);
            return base + offs[id];
        }
        return 0u;
    }
    case 13: { /* ai class */
        int32_t id = vm_pop_int(vm);
        uint16_t cnt = *(uint16_t *)(w + 0x58);
        if (id >= 0 && (uint32_t)id < cnt) {
            uint32_t base = *(uint32_t *)(w + 0x24);
            return base + (uint32_t)id * 0xD30u;
        }
        return 0u;
    }
    case 14:
        return vm_pop_str(vm);
    default:
        return 0u;
    }
}

/* Shared helper for op 6 (ASSIGN) and op 49 (ASSIGN_INDEXED) */
static inline void vm_assign_sym(CogVmState *vm, uint32_t sym_idx)
{
    uint8_t old_t = vm->sym_types[sym_idx];
    uint8_t t;
    uint32_t v;
    vm_pop_raw(vm, &t, &v);
    vm_deref_sym(vm, &t, &v);
    if (t != 6) {
        vm->sym_types[sym_idx] = t;
        vm->sym_vals[sym_idx] = v;
    } else if (old_t == 6) {
        const uint32_t *src = (const uint32_t *)(uintptr_t)v;
        vm->sym_vals[sym_idx + 0] = src[0];
        vm->sym_vals[sym_idx + 1] = src[1];
        vm->sym_vals[sym_idx + 2] = src[2];
    }
}

/* Reentrant <2GiB guest-VA value stack pool inside committed KUSEG
 * [0x40000000,0x48000000) (0x47F80000..0x47F80400, 16 nested levels x 64 B = 1 KiB).
 * Committed RW on BOTH Linux and Windows (above RCP shadow MMIO 0x43..0x46xxxxxx).
 * Guarantees &vm.s_vals[sp] ALWAYS fits in a 32-bit guest VA even when
 * cog_program_step is invoked from a 64-bit host stack (e.g. FIBERS=0,
 * Win64 main thread, or unit tests). */
#define COG_VM_STACK_POOL_VA   0x47F80000u
#define COG_VM_MAX_NEST_DEPTH  16u
static uint32_t g_cog_vm_nest_depth = 0u;

/* Strong definition overriding weak stub in pc_hle_closure_stubs.c */
void cog_program_step(void *rec_ptr)
{
    if (!rec_ptr) return;

    uint32_t stack_vals_fallback[16];
    uint8_t  stack_types[16];
    uint32_t *stack_vals;
    int used_pool = 0;

    if ((uintptr_t)stack_vals_fallback >= 0x10000ULL &&
        (uintptr_t)stack_vals_fallback < 0xC0000000ULL) {
        /* Already on a <3 GiB fiber stack (0x20000000..0x30000000) or guest window. */
        stack_vals = stack_vals_fallback;
    } else if (g_cog_vm_nest_depth < COG_VM_MAX_NEST_DEPTH) {
        stack_vals = (uint32_t *)(uintptr_t)(COG_VM_STACK_POOL_VA + g_cog_vm_nest_depth * 64u);
        g_cog_vm_nest_depth++;
        used_pool = 1;
    } else {
        stack_vals = stack_vals_fallback;
    }
    memset(stack_vals, 0, 16u * sizeof(uint32_t));
    memset(stack_types, 0, sizeof(stack_types));

    uint8_t *rec = (uint8_t *)rec_ptr;
    uint32_t sym_count = (uint32_t)rec[1];
    uint32_t sym_aligned = (sym_count + 3u) & ~3u;

    CogVmState vm;
    vm.rec = rec;
    vm.blk_ptr = NULL;
    vm.pc = *(uint16_t *)(rec + 6);
    vm.cur_blk = -1;
    vm.s_vals = stack_vals;
    vm.s_types = stack_types;
    vm.sym_types = rec + 0x60;
    vm.sym_vals = (uint32_t *)(rec + 0x60 + sym_aligned);

    /* Restore 1 saved stack item across Sleep/yield (cog_program_step.s:28-33) */
    if (rec[0x11] == 1) {
        uint8_t saved_t = rec[0x19];
        uint32_t saved_v = *(uint32_t *)(rec + 0x1C);
        rec[0x11] = 0;
        vm_push_scalar(&vm, saved_t, saved_v);
    }

    uint32_t step_guard = 0;
    while ((int8_t)rec[5] == 1) {
        if (++step_guard > 200000u) {
            fprintf(stderr, "[cog-vm] runaway script cog_id=%u pc=%u; breaking\n",
                    (unsigned)*(uint16_t *)(rec + 2), (unsigned)vm.pc);
            rec[5] = 0;
            break;
        }
        uint32_t w = vm_fetch(&vm);
        uint32_t op = w & 0x3Fu;

        switch (op) {
        case 0x00: /* NOP */
        case 0x03: /* NOP */
        case 0x19: /* NOP */
            break;

        case 0x01: { /* PUSH_INTS (n = (w>>16)+1 words) */
            uint32_t cnt = w >> 16;
            for (;;) {
                uint32_t imm = vm_fetch(&vm);
                vm_push_scalar(&vm, 4, imm);
                if (cnt == 0) break;
                cnt--;
            }
            break;
        }

        case 0x02: { /* PUSH_FLOATS (n = (w>>16)+1 words) */
            uint32_t cnt = w >> 16;
            for (;;) {
                uint32_t imm = vm_fetch(&vm);
                vm_push_scalar(&vm, 3, imm);
                if (cnt == 0) break;
                cnt--;
            }
            break;
        }

        case 0x04: { /* ARRAY_INDEX */
            int32_t idx = vm_pop_int(&vm);
            uint32_t base_sym = vm_pop_symref(&vm);
            if (vm.sym_types[base_sym] == 6) {
                idx *= 3;
            }
            vm_push_scalar(&vm, 2, base_sym + (uint32_t)idx);
            break;
        }

        case 0x05: { /* CALL_VERB */
            uint32_t verb_id = w >> 16;
            if (verb_id >= 404u) break;
            const uint32_t *entry = (const uint32_t *)(uintptr_t)(COG_VERB_TABLE_VA + verb_id * 12u);
            uint64_t sig = ((uint64_t)entry[0] << 32) | (uint64_t)entry[1];
            uint64_t saved_sig = ((int32_t)(w << 16) < 0) ? 0ULL : sig;

            uint32_t args[16];
            memset(args, 0, sizeof(args));
            uint64_t tmp = sig;
            uint32_t argc = 0;
            while (argc < 16u) {
                uint32_t nib = (uint32_t)(tmp & 0xFu);
                if (nib == 0u) break;
                tmp >>= 4;
                args[argc++] = vm_pop_arg_by_nibble(&vm, nib);
            }

            uint32_t out_u = 0u;
            float out_f = 0.0f;
            cog_dispatch_verb(verb_id, (uint32_t)(uintptr_t)rec, args, &out_u, &out_f);

            *(uint16_t *)(uintptr_t)COG_CAND_COUNT_VA = 0;

            uint8_t ret_t = kCogRetTypeTable[saved_sig >> 60];
            if (ret_t == 6) {
                if (out_u != 0u) {
                    const float *vp = (const float *)(uintptr_t)out_u;
                    vm_push_vec(&vm, vp[0], vp[1], vp[2]);
                } else {
                    vm_push_vec(&vm, 0.0f, 0.0f, 0.0f);
                }
            } else if (ret_t == 3) {
                vm_push_float(&vm, out_f);
            } else if (ret_t != 0) {
                vm_push_scalar(&vm, ret_t, out_u);
            }
            break;
        }

        case 0x06: /* ASSIGN */
            vm_assign_sym(&vm, (w >> 16) & 0xFFu);
            break;

        case 0x07: { /* PUSH_VEC_IMM */
            float x = u32_to_f32(vm_fetch(&vm));
            float y = u32_to_f32(vm_fetch(&vm));
            float z = u32_to_f32(vm_fetch(&vm));
            vm_push_vec(&vm, x, y, z);
            break;
        }

        case 0x08: { float b = vm_pop_float(&vm); float a = vm_pop_float(&vm); vm_push_float(&vm, a + b); break; }
        case 0x09: { float b = vm_pop_float(&vm); float a = vm_pop_float(&vm); vm_push_float(&vm, a - b); break; }
        case 0x0A: { float b = vm_pop_float(&vm); float a = vm_pop_float(&vm); vm_push_float(&vm, a * b); break; }
        case 0x0B: {
            float b = vm_pop_float(&vm);
            float a = vm_pop_float(&vm);
            vm_push_float(&vm, (f32_to_u32(b) != 0u) ? (a / b) : 0.0f);
            break;
        }
        case 0x0C: {
            float b = vm_pop_float(&vm);
            float a = vm_pop_float(&vm);
            if (f32_to_u32(b) != 0u) {
                float q = a / b;
                float t = (float)(int32_t)q;
                vm_push_float(&vm, (q - t) * b);
            } else {
                vm_push_float(&vm, 0.0f);
            }
            break;
        }
        case 0x0D: { int32_t a = vm_pop_int(&vm); vm_push_scalar(&vm, 4, (a == 0) ? 1u : 0u); break; }
        case 0x0E: { float a = vm_pop_float(&vm); vm_push_float(&vm, -a); break; }
        case 0x0F: { float b = vm_pop_float(&vm); float a = vm_pop_float(&vm); vm_push_scalar(&vm, 4, (!(a <= b)) ? 0xFFFFFFFFu : 0u); break; }
        case 0x10: { float b = vm_pop_float(&vm); float a = vm_pop_float(&vm); vm_push_scalar(&vm, 4, (a < b) ? 0xFFFFFFFFu : 0u); break; }
        case 0x11: { float b = vm_pop_float(&vm); float a = vm_pop_float(&vm); vm_push_scalar(&vm, 4, (a == b) ? 0xFFFFFFFFu : 0u); break; }
        case 0x12: { float b = vm_pop_float(&vm); float a = vm_pop_float(&vm); vm_push_scalar(&vm, 4, (a <= b) ? 0xFFFFFFFFu : 0u); break; }
        case 0x13: { float b = vm_pop_float(&vm); float a = vm_pop_float(&vm); vm_push_scalar(&vm, 4, (a >= b) ? 0xFFFFFFFFu : 0u); break; }
        case 0x14: { int32_t b = vm_pop_int(&vm); int32_t a = vm_pop_int(&vm); vm_push_scalar(&vm, 4, (a != 0 && b != 0) ? 1u : 0u); break; }
        case 0x15: { int32_t b = vm_pop_int(&vm); int32_t a = vm_pop_int(&vm); vm_push_scalar(&vm, 4, ((a | b) != 0) ? 1u : 0u); break; }
        case 0x16: { float b = vm_pop_float(&vm); float a = vm_pop_float(&vm); vm_push_scalar(&vm, 4, (!(a == b)) ? 0xFFFFFFFFu : 0u); break; }
        case 0x17: { int32_t b = vm_pop_int(&vm); int32_t a = vm_pop_int(&vm); vm_push_scalar(&vm, 4, (uint32_t)(a & b)); break; }
        case 0x18: { int32_t b = vm_pop_int(&vm); int32_t a = vm_pop_int(&vm); vm_push_scalar(&vm, 4, (uint32_t)(a | b)); break; }

        case 0x1A: { /* JZ */
            int32_t cond = vm_pop_int(&vm);
            if (cond == 0) vm.pc = (uint16_t)(w >> 16);
            break;
        }
        case 0x1B: { /* JNZ */
            int32_t cond = vm_pop_int(&vm);
            if (cond != 0) vm.pc = (uint16_t)(w >> 16);
            break;
        }
        case 0x1C: /* JMP */
            vm.pc = (uint16_t)(w >> 16);
            break;

        case 0x1D: { /* RET (0x4102a7a0) */
            int8_t depth = *(int8_t *)(rec + 0x10);
            if (depth == 0) {
                rec[5] = 0;
            } else {
                depth = (int8_t)(depth - 1);
                rec[0x10] = (uint8_t)depth;
                uint8_t *slot = rec + 0x40 + ((uint32_t)(uint8_t)depth * 8u);
                memcpy(rec + 4, slot, 8);
                vm.pc = *(uint16_t *)(rec + 6);
            }
            break;
        }

        case 0x1E: { /* CALL */
            *(uint16_t *)(rec + 6) = vm.pc;
            cog_message_pair_enqueue(rec);
            vm.pc = (uint16_t)(w >> 16);
            break;
        }

        case 0x1F: { vm_push_float(&vm, vm_pop_float(&vm) + 1.0f); break; }
        case 0x20: { vm_push_float(&vm, vm_pop_float(&vm) - 1.0f); break; }

        case 0x21: /* INC_VAR */
        case 0x34: { /* DEC_VAR */
            int32_t delta = (op == 0x21) ? 1 : -1;
            uint32_t idx = (w >> 16) & 0xFFu;
            uint8_t t = vm.sym_types[idx];
            if (t == 4) {
                vm.sym_vals[idx] = (uint32_t)((int32_t)vm.sym_vals[idx] + delta);
            } else if (t == 3) {
                vm.sym_vals[idx] = f32_to_u32(u32_to_f32(vm.sym_vals[idx]) + (float)delta);
            }
            break;
        }

        case 0x22: { /* SET_VAR_IMM32 */
            uint32_t idx = (w >> 16) & 0xFFu;
            int32_t imm = (int32_t)vm_fetch(&vm);
            uint8_t t = vm.sym_types[idx];
            if (t == 4) {
                vm.sym_vals[idx] = (uint32_t)imm;
            } else if (t == 3) {
                vm.sym_vals[idx] = f32_to_u32((float)imm);
            }
            break;
        }

        case 0x23: { /* SET_VAR_IMM8 (BE byte 2 of w = (s8)(w >> 8)) */
            uint32_t idx = (w >> 16) & 0xFFu;
            int32_t imm = (int32_t)(int8_t)((w >> 8) & 0xFFu);
            uint8_t t = vm.sym_types[idx];
            if (t == 4) {
                vm.sym_vals[idx] = (uint32_t)imm;
            } else if (t == 3) {
                vm.sym_vals[idx] = f32_to_u32((float)imm);
            }
            break;
        }

        case 0x24: /* PUSH_INT16 */
            vm_push_scalar(&vm, 4, (uint32_t)(int32_t)(int16_t)(w >> 16));
            break;

        case 0x25: /* PUSH_SYM */
            vm_push_scalar(&vm, 2, (w >> 16) & 0xFFu);
            break;

        case 0x26: /* PUSH_BIT */
            vm_push_scalar(&vm, 4, 1u << ((w >> 16) & 0x1Fu));
            break;

        case 0x27: { /* PUSH_INT16_REP (cnt = (s8)(w >> 8)) */
            int32_t cnt = (int32_t)(int8_t)((w >> 8) & 0xFFu);
            uint32_t val = (uint32_t)(int32_t)(int16_t)(w >> 16);
            do {
                vm_push_scalar(&vm, 4, val);
                cnt--;
            } while (cnt != 0);
            break;
        }

        case 0x28: { /* PUSH_4_S8 (BE bytes 3,2,1,0 of next word) */
            uint32_t w2 = vm_fetch(&vm);
            vm_push_scalar(&vm, 4, (uint32_t)(int32_t)(int8_t)( w2        & 0xFFu));
            vm_push_scalar(&vm, 4, (uint32_t)(int32_t)(int8_t)((w2 >>  8) & 0xFFu));
            vm_push_scalar(&vm, 4, (uint32_t)(int32_t)(int8_t)((w2 >> 16) & 0xFFu));
            vm_push_scalar(&vm, 4, (uint32_t)(int32_t)(int8_t)((w2 >> 24) & 0xFFu));
            break;
        }

        case 0x29: { /* PUSH_4_SYM (BE bytes 3,2,1,0 of next word) */
            uint32_t w2 = vm_fetch(&vm);
            vm_push_scalar(&vm, 2,  w2        & 0xFFu);
            vm_push_scalar(&vm, 2, (w2 >>  8) & 0xFFu);
            vm_push_scalar(&vm, 2, (w2 >> 16) & 0xFFu);
            vm_push_scalar(&vm, 2, (w2 >> 24) & 0xFFu);
            break;
        }

        case 0x2A: /* PUSH_SYM_INT16 */
            vm_push_scalar(&vm, 2, (w >> 8) & 0xFFu);
            vm_push_scalar(&vm, 4, (uint32_t)(int32_t)(int16_t)(w >> 16));
            break;

        case 0x2B: /* PUSH_2_SYM */
            vm_push_scalar(&vm, 2, (w >>  8) & 0xFFu);
            vm_push_scalar(&vm, 2, (w >> 16) & 0xFFu);
            break;

        case 0x2C: /* PUSH_3_SYM */
            vm_push_scalar(&vm, 2, (w >>  8) & 0xFFu);
            vm_push_scalar(&vm, 2, (w >> 16) & 0xFFu);
            vm_push_scalar(&vm, 2, (w >> 24) & 0xFFu);
            break;

        case 0x2D: /* PUSH_VEC_ZERO */
            vm_push_vec(&vm, 0.0f, 0.0f, 0.0f);
            break;

        case 0x2E: /* PUSH_VEC_ONE */
            vm_push_vec(&vm, 1.0f, 1.0f, 1.0f);
            break;

        case 0x2F: /* PUSH_2_S8 (BE bytes 2,1 of w) */
            vm_push_scalar(&vm, 4, (uint32_t)(int32_t)(int8_t)((w >>  8) & 0xFFu));
            vm_push_scalar(&vm, 4, (uint32_t)(int32_t)(int8_t)((w >> 16) & 0xFFu));
            break;

        case 0x30: /* PUSH_3_S8 (BE bytes 2,1,0 of w) */
            vm_push_scalar(&vm, 4, (uint32_t)(int32_t)(int8_t)((w >>  8) & 0xFFu));
            vm_push_scalar(&vm, 4, (uint32_t)(int32_t)(int8_t)((w >> 16) & 0xFFu));
            vm_push_scalar(&vm, 4, (uint32_t)(int32_t)(int8_t)((w >> 24) & 0xFFu));
            break;

        case 0x31: { /* ASSIGN_INDEXED */
            uint8_t val_t;
            uint32_t val_v;
            vm_pop_raw(&vm, &val_t, &val_v);
            uint32_t sym_idx = vm_pop_symref(&vm);
            if (val_t == 6) {
                const float *vp = (const float *)(uintptr_t)val_v;
                vm_push_vec(&vm, vp[0], vp[1], vp[2]);
            } else {
                vm_push_scalar(&vm, val_t, val_v);
            }
            vm_assign_sym(&vm, sym_idx & 0xFFu);
            break;
        }

        case 0x32: { /* STORE_REG */
            float f = vm_pop_float(&vm);
            COG_GLOBAL_REGS[(w >> 8) & 0xFu] = f;
            break;
        }

        case 0x33: /* LOAD_REG */
            vm_push_float(&vm, COG_GLOBAL_REGS[(w >> 8) & 0xFu]);
            break;

        default:
            break;
        }
    }

    if (vm.cur_blk >= 0) {
        tile_refcount_dec((int32_t)(*(uint16_t *)(rec + 2)), vm.cur_blk);
    }

    /* Save 1 remaining stack item across Sleep/yield (cog_program_step.s:59-69) */
    if ((int8_t)rec[0x11] == 1) {
        uint8_t t;
        uint32_t v;
        vm_pop_raw(&vm, &t, &v);
        rec[0x11] = 1;
        rec[0x19] = t;
        *(uint32_t *)(rec + 0x1C) = v;
    }
    if (used_pool) {
        g_cog_vm_nest_depth--;
    }
}
