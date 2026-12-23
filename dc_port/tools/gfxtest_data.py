"""Datos de la prueba del render (-DDC_GFX_TEST=ON): un nivel real en lotes listos para el microcodigo.

    python gfxtest_data.py <ijim_usa.z64> <build/data> <salida GFXTEST.BIN> [nivel]

Cabecera: 'GFXT', lotes, posicion de lotes, de vertices, de TEX.DIR, bytes de TEX.DIR, texturas, posicion de la
lista de texturas (id, posicion, bytes), salas, posicion de las salas (3 floats con el centro).
Lote: u16 textura, sala; u8 transparente, vertices, colores, caras; u16 indices[32], colores RGB565[64], y por
cara u8 vertices[4], colores[4] (el ultimo indice 255 = triangulo), s16 uv[8]."""
import struct
import sys

import n64fs

rom = n64fs.Rom(sys.argv[1])
lv = int(sys.argv[4]) if len(sys.argv) > 4 else 0
rd = lambda n, f: struct.unpack(f'>{len(d := rom.read(f"level/l{lv:02}/{n}")) // struct.calcsize(f)}{f}', d)
data = lambda n: open(f'{sys.argv[2]}/{n}', 'rb').read()
texdir, texbin = data('TEX.DIR'), data('TEX.BIN')
trlc, gsrf, pnts, vert, sect = rd('trlc', 'H'), rd('gsrf', 'I'), rd('pnts', 'H'), rd('vert', 'h'), rom.read(f'level/l{lv:02}/sect')
nidx = struct.unpack('>4I', rom.read(f'level/l{lv:02}/wrld')[:16])[3]
info = lambda t: struct.unpack_from('<4I4H2I', texdir, 16 + t * 32)

batches, used, centers = [], [], []
tris = 0
for s in range(len(sect) // 64):
    rec = sect[s * 64:s * 64 + 64]
    base, n = struct.unpack_from('>HB', rec, 2)
    vbase, _, lo, hi = struct.unpack_from('>4H', rec, 0xE)
    cur, cnt = lo | (hi & 0x8000) << 1, hi & 0x1FFF
    seen, groups = [], {}
    if not n or not cnt:
        centers.append((0, 0, 0))
        continue
    for face in gsrf[base:base + n]:
        k = face >> 13 & 63
        corners = [(vbase + (pnts[m] & 0x7FFF), pnts[nidx + m * 3:nidx + m * 3 + 3]) for m in range(cur, cur + k)]
        cur += k
        seen += [c[0] for c in corners]
        if face & 0x7FF == 0x7FF:
            continue
        groups.setdefault((trlc[face & 0x7FF], face >> 11 & 1), []).append(corners)
    centers.append(tuple(sum(vert[v * 3 + a] for v in seen) / len(seen) for a in range(3)))
    for (tex, xlu), faces in groups.items():
        _, _, _, _, _, _, nw, nh, w0, w1 = info(tex)
        if tex not in used:
            used.append(tex)
        us, vs = (nw - 1) / 128, (nh - 1) / 128
        vs_, cs, prims = [], [], []

        def flush():
            global vs_, cs, prims
            if prims:
                batches.append(struct.pack('<2H4B', tex, s, xlu, len(vs_), len(cs), len(prims))
                               + struct.pack('<32H', *vs_ + [0] * (32 - len(vs_)))
                               + struct.pack('<64H', *cs + [0] * (64 - len(cs))) + b''.join(prims))
            vs_, cs, prims = [], [], []

        for f in faces:
            i = 1
            while i < len(f) - 1:  # abanico en cuadrilateros, como dl_mesh_prim_emit
                p = [f[0], f[i], f[i + 1]] + ([f[i + 2]] if i + 2 < len(f) else [])
                i += len(p) - 2
                if len(set(vs_) | {c[0] for c in p}) > 32 or len(cs) + len(p) > 64:
                    flush()
                sv, sc, uv = [], [], []
                for v, (a, b, c) in p:
                    if v not in vs_:
                        vs_.append(v)
                    sv.append(vs_.index(v))
                    sc.append(len(cs))
                    cs.append(c)
                    a, b = (x - 65536 if x > 32767 else x for x in (a, b))
                    uv += [int(a * us) & 0xFFFF, int(b * vs) & 0xFFFF]
                tris += len(p) - 2
                pad = 4 - len(p)
                prims.append(bytes(sv + [0] * pad + sc + [255] * pad) + struct.pack('<8H', *uv + [0] * 2 * pad))
        flush()

pad = lambda b: b + bytes(-len(b) % 32)
out = bytearray(64)
pos = lambda b: (out.extend(pad(b)), len(out) - len(pad(b)))[1]
obat = pos(b''.join(batches))
overt = pos(struct.pack(f'<{len(vert)}h', *vert))
odir = pos(texdir)
ocen = pos(b''.join(struct.pack('<3f', *c) for c in centers))
lst = [(t, pos(texbin[info(t)[0]:info(t)[0] + info(t)[1]]), info(t)[1]) for t in used]
olst = pos(b''.join(struct.pack('<3I', *t) for t in lst))
struct.pack_into('<4s9I', out, 0, b'GFXT', len(batches), obat, overt, odir, len(texdir), len(lst), olst, len(centers), ocen)
open(sys.argv[3], 'wb').write(out)
print(f'l{lv:02}: {len(batches)} lotes, {tris} triangulos, {len(lst)} texturas ({sum(t[2] for t in lst) // 1024} KB), {len(centers)} salas, {len(out)} bytes')
