"""Genera gamedata.S (datos del juego como bloques reubicables) y aliases.ld.

    python gen_gamedata.py <pc_port> <objetos.txt> <nm> <gamedata.S> <aliases.ld> [rom]
    python gen_gamedata.py --check <pc_port> <nm> <ijim_dc.elf> <rom>

Cada bloque conserva la disposicion de la N64, asi que un simbolo es bloque + desplazamiento.
Con la ROM, .main.data y .ovl.data salen en little-endian segun los anchos que el pc_port ya
tiene verificados, y cada puntero sale como simbolo. Sin ella, todo a cero.
La comprobacion relee el .elf enlazado y deshace la conversion hasta recuperar la ROM."""
import re
import struct
import subprocess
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
SECTIONS = [(0x40044c00, 0x8430, 0x45800), (0x410b49b0, 0x9cb0, 0x1025e0)]  # direccion, tamano, sitio en la ROM
# Floats que parecen direcciones: 8.0 es la primera del overlay, y 2.1189, 2.125, 2.1 y 2.0555 caen en los datos.
FLOATS = {0x41000000, 0x40079c80, 0x40080000, 0x40066666, 0x40038d4a}


def parse(path):
    syms = [(n, int(v, 16)) for n, v in re.findall(r'\.set\s+(\w+),\s*(0x[0-9a-fA-F]+)', open(path).read())]
    return syms + [('g_tlb_pager_lru_head', 0x40000454)]  # este el pc_port lo define en C


def parse_aliases(pc):
    return re.findall(r'^(\w+) = (\w+);', open(pc + '/src/fn_aliases.ld').read(), re.M)


def parse_spans(pc):
    text = open(pc + '/src/loader/pc_data_layout_table.c').read()
    spans = [(int(a, 16), int(s, 16), int(w)) for a, s, w in re.findall(r'\{ (0x\w+)u, (0x\w+)u, (\d)u \}', text)]
    for lo, size, _ in SECTIONS:  # contiguos y completos
        for a, s, _ in sorted(x for x in spans if lo <= x[0] < lo + size):
            assert a == lo, hex(a)
            size -= s
            lo += s
        assert size == 0
    return spans


def parse_functions(pc):
    """direccion N64 -> nombres"""
    out = {}
    for v, n in re.findall(r'\{(0x\w+)u, "([^"]+)"\}', open(pc + '/src/loader/pc_embedded_meta.c').read()):
        out.setdefault(int(v, 16), []).append(n)
    return out


def rom_bytes(rom, va, size):
    return next(rom[off + va - lo:off + va - lo + size] for lo, n, off in SECTIONS if lo <= va < lo + n)


def block_of(va):
    return next((b for b in BLOCKS if b[1] <= va < b[2]), None)


def locate(va):
    b = block_of(va)
    return f'_{b[0]}' if b[0] == 'dc_ucode' else f'_{b[0]} + {va - b[1]:#x}'


def emit_data(pc, nm, objects, rom):
    """Devuelve direccion -> lineas de ensamblador, y su tamano."""
    out = subprocess.run([nm, '-g', '--defined-only', '@' + objects], capture_output=True, text=True, check=True).stdout
    defined = set(re.findall(r' [TtWw] _(\w+)', out))
    alias = dict(parse_aliases(pc))
    names = parse_functions(pc)
    chunks, missing, count = {}, {}, {'funciones': 0, 'datos': 0}
    for va, size, width in parse_spans(pc):
        raw = rom_bytes(rom, va, size)
        n = size // width
        fmt = {1: 'B', 2: 'H', 4: 'I', 8: 'Q'}[width]
        lines = []
        for v in struct.unpack(f'>{n}{fmt}', raw):
            text = f'{v:#x}'
            if width == 4 and v not in FLOATS:
                if v in names:
                    fn = next((f for f in (alias.get(x, x) for x in names[v]) if f in defined), None)
                    if fn:
                        text = '_' + fn
                        count['funciones'] += 1
                    else:  # destinos de los switch del original: el C compilado trae los suyos
                        missing[v] = names[v][0]
                elif block_of(v):
                    text = locate(v)
                    count['datos'] += 1
            lines.append(text)
        op = {1: '.byte', 2: '.2byte', 4: '.4byte', 8: '.8byte'}[width]
        chunks[va] = [f'    {op} ' + ', '.join(lines[i:i + 16]) for i in range(0, n, 16)], size
    real = sorted(f'{n} ({v:#x})' for v, n in missing.items()
                  if not re.match(r'(glabel_mid|main_island|ovl_island|func|L)_', n))
    print(f'gamedata: {count}, {len(missing)} direcciones de codigo sin funcion en C')
    if real:
        print('  con nombre propio: ' + ', '.join(real))
    return chunks


def generate(pc, objects, nm, out_s, out_ld, rom=None):
    chunks = emit_data(pc, nm, objects, open(rom, 'rb').read()) if rom else {}
    lines = ['! Generado por gen_gamedata.py; no editar.']
    for name, lo, hi in BLOCKS:
        mine = sorted(va for va in chunks if lo <= va < hi)
        lines += ['    .data' if mine else '    .bss', '    .balign 32', f'    .globl _{name}', f'_{name}:']
        pos = lo
        for va in mine:
            if va > pos:
                lines.append(f'    .space {va - pos}')
            lines += chunks[va][0]
            pos = va + chunks[va][1]
        lines.append(f'    .space {32 if name == "dc_ucode" else hi - pos}')
    lines += ['    .bss', '    .balign 32', '_dc_mmio:', '    .space 32']
    for n, v in parse(pc + '/src/data_symbols.S'):
        if block_of(v):
            value = locate(v)
        elif MMIO[0] <= v < MMIO[1]:
            value = f'_dc_mmio + {v & 0x1c:#x}'  # registros RCP: un acceso perdido no cae en el hardware
        elif v < 0x40000000 or 0xb0000000 <= v < 0xc0000000:
            value = f'{v:#x}'  # tamanos y direcciones de cartucho
        else:
            sys.exit(f'{n} = {v:#x} no cae en ningun bloque')
        lines += [f'    .globl _{n}', f'    .set _{n}, {value}']
    open(out_s, 'w', newline='\n').write('\n'.join(lines) + '\n')
    # PROVIDE: solo cuentan los alias que alguien pide
    open(out_ld, 'w', newline='\n').write(''.join(f'PROVIDE(_{a} = _{b});\n' for a, b in parse_aliases(pc)))


def check(pc, nm, elf, rom):
    """Cada byte enlazado, devuelto a su forma N64, es el de la ROM."""
    rom = open(rom, 'rb').read()
    img = open(elf, 'rb').read()
    phoff, phnum = struct.unpack_from('<I', img, 28)[0], struct.unpack_from('<H', img, 44)[0]
    segs = [struct.unpack_from('<IIIIII', img, phoff + i * 32) for i in range(phnum)]
    sym = {n: int(a, 16) for a, n in re.findall(r'^(\w+) \w _(\w+)$', subprocess.run(
        [nm, elf], capture_output=True, text=True, check=True).stdout, re.M)}

    def load(addr, size):
        return next(img[off + addr - va:off + addr - va + size] for t, off, va, _, fs, _ in segs
                    if t == 1 and va <= addr and addr + size <= va + fs)

    alias, back = dict(parse_aliases(pc)), {}
    for va, names in parse_functions(pc).items():
        for n in names:
            if alias.get(n, n) in sym:
                back.setdefault(sym[alias.get(n, n)], set()).add(va)
    ranges = [(sym[n], sym[n] + hi - lo, lo) for n, lo, hi in BLOCKS if n != 'dc_ucode']
    total = pointers = 0
    for va, size, width in parse_spans(pc):
        b = block_of(va)
        got = load(sym[b[0]] + va - b[1], size)
        want = rom_bytes(rom, va, size)
        for i in range(0, size, width):
            g, w = int.from_bytes(got[i:i + width], 'little'), int.from_bytes(want[i:i + width], 'big')
            total += width
            if g == w:
                continue
            pointers += 1
            data = next((lo + g - a for a, z, lo in ranges if a <= g < z), None)
            if width != 4 or (w not in back.get(g, ()) and data != w):
                sys.exit(f'{va + i:#x}: la ROM dice {w:#x} y quedo {g:#x}')
    assert total == sum(n for _, n, _ in SECTIONS)
    print(f'gamedata: {total} bytes identicos a la ROM ({pointers} punteros reubicados)')


if __name__ == '__main__':
    if sys.argv[1] == '--check':
        check(*sys.argv[2:6])
    else:
        generate(*sys.argv[1:7])
