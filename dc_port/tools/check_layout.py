"""Compara el tamano y los campos de cada struct del juego con y sin alineacion de 8 bytes
para los tipos de 64 bits (la de la N64). Cualquier diferencia es un campo movido en el SH4.

    python check_layout.py <sh-elf-bin>      # sale con 1 si hay diferencias"""
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
SRC = os.path.join(ROOT, 'decomp', 'src', 'matching')
WIDE = re.compile(r'\b(u64|s64|f64|double|long long|OSTime)\b')


def structs(tool, src, tmp, extra):
    obj = os.path.join(tmp, re.sub(r'\W', '_', src) + '_'.join(extra) + '.o')
    subprocess.run([tool + 'gcc', '-c', '-g', '-O0', '-w', '-std=gnu89', '-ml', '-m4-single', '-DPC_PORT=1',
                    '-D__DREAMCAST__', '-fno-eliminate-unused-debug-types', *extra,
                    '-I' + ROOT + '/dc_port/include', '-I' + ROOT + '/decomp/include', '-I' + ROOT + '/decomp',
                    '-I' + ROOT + '/pc_port/include', '-include', ROOT + '/dc_port/include/dc_prefix.h',
                    src, '-o', obj], check=True)
    text = subprocess.run([tool + 'objdump', '--dwarf=info', obj], capture_output=True, text=True, check=True).stdout
    os.remove(obj)
    out, cur, member = [], None, False
    for line in text.splitlines():
        m = re.match(r' <\w+><(\w+)>: Abbrev Number: \d+ \(DW_TAG_(\w+)\)', line)
        if m:
            member = m[2] == 'member'
            if m[2] in ('structure_type', 'union_type'):
                cur = [None, None, []]
                out.append(cur)
            continue
        m = re.match(r'\s+<\w+>\s+DW_AT_(\w+)\s*:(.*)', line)
        if not m or cur is None:
            continue
        value = m[2].split(':')[-1].strip()
        if member and m[1] in ('name', 'data_member_location'):
            cur[2].append(value)
        elif not member and m[1] in ('name', 'byte_size') and not cur[2]:
            cur[m[1] == 'byte_size'] = cur[m[1] == 'byte_size'] or value
    return out


def check(args):
    tool, src, tmp = args
    a, b = structs(tool, src, tmp, []), structs(tool, src, tmp, ['-mdalign'])
    assert len(a) == len(b)
    return [(os.path.relpath(src, SRC), x, y) for x, y in zip(a, b) if x != y]


def main():
    tool = os.path.join(sys.argv[1], 'sh-elf-')
    files = [os.path.join(d, f) for d, _, fs in os.walk(SRC) for f in fs if f.endswith('.c')
             and not re.search(r'libultra.(libc|gu)', d)]
    files = [f for f in files if WIDE.search(open(f, encoding='utf-8', errors='replace').read())
             or 'musyx' in f]
    seen = {}
    with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor(2) as pool:
        for diffs in pool.map(check, [(tool, f, tmp) for f in files]):
            for src, x, y in diffs:
                seen.setdefault((x[0], x[1], y[1], tuple(x[2][:8])), []).append(src)
    for (name, sx, sy, fields), where in seen.items():
        print(f'{name}: SH4 {sx} N64 {sy} {fields} en {len(where)}: {where[0]}')
    print(f'{len(files)} archivos, {len(seen)} estructuras distintas')
    return bool(seen)


if __name__ == '__main__':
    sys.exit(main())
