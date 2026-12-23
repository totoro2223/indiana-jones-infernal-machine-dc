"""Genera gamedata.S (datos del juego como bloques reubicables) y aliases.ld.

    python gen_gamedata.py <data_symbols.S> <fn_aliases.ld> <gamedata.S> <aliases.ld>

Cada bloque conserva la disposicion de la N64, asi que un simbolo es bloque + desplazamiento.
Fase 0: todo a cero. Los contenidos llegan con el extractor de la fase 1."""
import re
import sys

ARENA_END = 0x400000  # la N64 reparte de aqui al final de sus 4 MB
BLOCKS = [  # nombre, primera direccion, fin; las direcciones de pc_guestmem.h dependen de estas
    ('dc_low', 0x40000440, 0x40001720),
    ('dc_ucode', 0x400371b0, 0x4003c6e0),  # microcodigo RSP: en DC no se ejecuta, sin espacio propio
    ('dc_main', 0x40044c00, 0x40081d60),
    ('dc_ovl', 0x410b49a0, 0x410be660),
    ('dc_os', 0x80000300, 0x80000360),
    ('dc_arena', 0x80081d50, 0x80000000 + ARENA_END),
]
MMIO = (0xa4000000, 0xa4900000)


def parse(path):
    return [(n, int(v, 16)) for n, v in re.findall(r'\.set\s+(\w+),\s*(0x[0-9a-fA-F]+)', open(path).read())]


def main(syms, aliases, out_s, out_ld):
    lines = ['! Generado por gen_gamedata.py; no editar.', '    .bss']
    for name, lo, hi in BLOCKS:
        size = 32 if name == 'dc_ucode' else hi - lo
        lines += ['    .balign 32', f'    .globl _{name}', f'_{name}:', f'    .space {size}']
    lines += ['    .balign 32', '_dc_mmio:', '    .space 32']
    for n, v in parse(syms) + [('g_tlb_pager_lru_head', 0x40000454)]:  # este el pc_port lo define en C
        block = next((b for b in BLOCKS if b[1] <= v < b[2]), None)
        if block:
            value = f'_{block[0]}' if block[0] == 'dc_ucode' else f'_{block[0]} + {v - block[1]:#x}'
        elif MMIO[0] <= v < MMIO[1]:
            value = f'_dc_mmio + {v & 0x1c:#x}'  # registros RCP: un acceso perdido no cae en el hardware
        elif v < 0x40000000 or 0xb0000000 <= v < 0xc0000000:
            value = f'{v:#x}'  # tamanos y direcciones de cartucho
        else:
            sys.exit(f'{n} = {v:#x} no cae en ningun bloque')
        lines += [f'    .globl _{n}', f'    .set _{n}, {value}']
    open(out_s, 'w', newline='\n').write('\n'.join(lines) + '\n')
    # PROVIDE: solo cuentan los alias que alguien pide
    pairs = re.findall(r'^(\w+) = (\w+);', open(aliases).read(), re.M)
    open(out_ld, 'w', newline='\n').write(''.join(f'PROVIDE(_{a} = _{b});\n' for a, b in pairs))


if __name__ == '__main__':
    main(*sys.argv[1:5])
