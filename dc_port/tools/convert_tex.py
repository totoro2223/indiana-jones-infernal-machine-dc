"""Convierte las texturas de nivel de la ROM (level/text) a formatos del PowerVR.

    python convert_tex.py <ijim_usa.z64> <salida>           # TEX.BIN, TEX.DIR, presupuesto y laminas
    python convert_tex.py <ijim_usa.z64> <salida> --check   # relee lo escrito y lo compara con la ROM
    python convert_tex.py <ijim_usa.z64> <salida> --bump [--check]   # relieve: BUMP.BIN, BUMP.DIR y laminas

TEX.DIR (little-endian): 'IJTX', u32 cantidad, u32 bytes de TEX.BIN, u32 0, y por id de textura:
    u32 offset, u32 size     en TEX.BIN, multiplos de 32: se copia tal cual a la VRAM
    u32 pvr                  bits del texture control word: 31 mipmaps, 30 VQ, 29-27 formato (0 ARGB1555,
                             2 ARGB4444), 26 = 0 (twiddled); falta sumarle la direccion / 8
    u32 flags                0-1 alfa: 0 opaca, 1 recorte (alpha compare), 2 usa el alfa de la textura
                             2 clamp S, 3 clamp T (si no, repite; ninguna usa espejo)
                             4 S x2, 5 T x2 (tile shift -1: la coordenada se dobla)
                             6-8 efecto TEX_FX_* (agua...), 9 G_TD_DETAIL
                             10 S, 11 T: los bordes opuestos no encajan (dc_st.h evita que se mezclen)
                             16-21 cuadros de la animacion, solo en el primero; los demas son los ids
                             que siguen en la lista del nivel
    u16 w, h, n64_w, n64_h   del PowerVR y de la N64: las UV de la N64 van en texeles de n64_w/n64_h
    u32 w0, w1               cabecera original: color del material en w1 >> 16 (565), alfa en w0 & 63
                             si w0 & 0x100, etc.

BUMP.DIR: 'IJBM', u32 cantidad, u32 bytes de BUMP.BIN, u32 0, y por id de textura u32 offset, size, pvr. size 0:
sin relieve. Mide y repite como su textura; cada texel es elevacion << 8 | giro (de u hacia v). Solo lo tienen
las texturas de la geometria de las salas.

El id es el de level/toff. Cada nivel nombra sus texturas por la posicion en su lista level/lNN/trlc."""
import collections
import ctypes
import os
import struct
import subprocess
import sys

import numpy as np

import n64fs

GCC = os.environ.get('HOST_GCC', r'D:\DreamSDK\mingw64\bin\gcc.exe')
LEVELS = 17
RGBA16, RGBA32, I4 = 2, 3, 4
ENTRY = '<4I4H2I'
MIP, VQ, RGB565, ARGB4444, BUMP, PAL4, PAL8 = 1 << 31, 1 << 30, 1 << 27, 2 << 27, 4 << 27, 5 << 27, 6 << 27
VQ_MIN = 2048    # texeles; por debajo el libro de codigos ocupa mas que la textura en 16 bits
VQ_PSNR = 32.0   # dB; la que no llega se queda en 16 bits
FREE_KB = 8192 - 1200 - 2048  # VRAM sin los dos framebuffers ni ~2 MB de listas y vertices


# ---- Origen: N64 ----

def decompress(src, pos):
    """codec_backref_decompress (pc_hle_asm_rewrites.c). Devuelve los datos y donde acaba de leer."""
    size, wide = int.from_bytes(src[pos:pos + 3], 'big'), src[pos + 3]
    pos += 4
    out = bytearray()
    while len(out) < size:
        ctrl = src[pos]
        if ctrl < 0x80:
            out += src[pos + 1:pos + ctrl + 2]
            pos += ctrl + 2
            continue
        if wide:
            back, count = src[pos + 1] << 8 | src[pos + 2], (ctrl & 0x7f) + 4
            pos += 3
        else:
            back, count = src[pos + 1] | (ctrl & 7) << 8, ((ctrl & 0x7f) >> 3) + 3
            pos += 2
        start = len(out) - back - 1
        assert start >= 0, 'referencia antes del inicio'
        for i in range(count):
            out.append(out[start + i])
    assert len(out) == size, 'el ultimo tramo se pasa'
    return bytes(out), pos


def expand5(c):
    """RGBA5551 -> RGBA8."""
    c = c.astype(np.uint16)
    five = [(c >> s) & 31 for s in (11, 6, 1)]
    return np.stack([v << 3 | v >> 2 for v in five] + [(c & 1) * 255], -1).astype(np.uint8)


class Source:
    def __init__(self, path):
        rom = n64fs.Rom(path)
        self.text = rom.read('level/text')
        self.toff = np.frombuffer(rom.read('level/toff'), '>u4').tolist()
        self.count = len(self.toff) - 1
        self.lists, self.rooms = [], []
        for n in range(LEVELS):
            ids = np.frombuffer(rom.read(f'level/l{n:02}/trlc'), '>u2').tolist()
            assert len(ids) == int.from_bytes(rom.read(f'level/l{n:02}/wrld')[0x16:0x18], 'big')
            mats = set((np.frombuffer(rom.read(f'level/l{n:02}/gsrf'), '>u4') & 0x7ff).tolist()) - {0x7ff}
            assert max(mats) < len(ids)
            self.lists.append(ids)
            self.rooms.append({ids[m] for m in mats})

    def texels(self, i):
        """Cabecera, posicion de la paleta y texeles descomprimidos (paged_tex_record_load)."""
        start, end = self.toff[i], self.toff[i + 1]
        w0, w1 = struct.unpack_from('>2I', self.text, start)
        pos = start + 8
        if w0 >> 15 & 7 == 0:
            pos += 0x40 if w0 & 0x200 or w1 & 0x10 else 0x30
        if not w1 & 0x100:
            return w0, w1, self.text[pos:end]
        zero, stored = struct.unpack_from('>2H', self.text, pos)
        data, stop = decompress(self.text, pos + 4)
        assert zero == 0 and stop == pos + 4 + stored and 0 <= end - stop <= 4, f'{i}: consume {stop}, acaba en {end}'
        return w0, w1, data

    def palette(self, i, w0, w1):
        """16 colores RGBA5551, como texture_rec_fill_from_format."""
        size = 4 if w0 & 0x200 or w1 & 0x10 else 3
        p = np.frombuffer(self.text, np.uint8, 16 * size, self.toff[i] + 8).reshape(16, size).astype(np.uint16)
        if size == 4:
            a = p[:, 3] != 0
        elif w0 & 0x40:  # color clave: el de la entrada 0
            a = (p[:, :3] != p[0, :3]).any(1)
        else:
            a = np.ones(16, bool)
        return (p[:, 0] >> 3) << 11 | (p[:, 1] >> 3) << 6 | (p[:, 2] >> 3) << 1 | a

    def decode(self, i):
        """w0, w1 y los niveles que trae, RGBA8 (h, w, 4). Los datos estan como en la TMEM: las filas
        impares llevan cambiadas las dos palabras de cada 64 bits."""
        w0, w1, data = self.texels(i)
        fmt, w, h, levels = w0 >> 15 & 7, 1 << (w0 >> 18 & 7), 1 << (w0 >> 21 & 7), w0 >> 24 & 7
        pos, out, self.padded, self.padding_ok = 0, [], False, True

        def plane(bits, w, h):
            nonlocal pos
            align = 128 if bits == 32 else 64  # RGBA32: cada mitad del texel va a una mitad de la TMEM
            row = (w * bits + align - 1) // align * align // 8
            a = np.frombuffer(data, np.uint8, row * h, pos).reshape(h, row).copy()
            pos += row * h
            swap = 8 if bits == 32 else 4
            a[1::2] = a[1::2].reshape(h // 2, row // swap // 2, 2, swap)[:, :, ::-1].reshape(h // 2, row)
            if bits == 4:
                a = np.stack([a >> 4, a & 15], -1).reshape(h, -1)
            elif bits == 16:
                a = a.reshape(h, -1, 2).astype(np.uint16)
                a = a[..., 0] << 8 | a[..., 1]
            else:
                a = a.reshape(h, -1, 4)
            # Relleno de fila: ceros, o el ultimo texel repetido en RGBA16. Solo cae a la derecha y con
            # ese valor si el cambio de las filas impares esta bien deshecho.
            self.padded |= a.shape[1] > w
            self.padding_ok &= not (a[:, w:] != (a[:, w - 1:w] if bits == 16 else 0)).any()
            return a[:, :w]

        for lv in range(levels):
            lw, lh = max(w >> lv, 1), h >> lv
            if not lh:  # el juego sigue contando niveles, pero ya no ocupan nada
                break
            if fmt == 0:
                out.append(expand5(self.palette(i, w0, w1))[plane(4, lw, lh)])
            elif fmt == RGBA16:
                out.append(expand5(plane(16, lw, lh)))
            elif fmt == RGBA32:
                out.append(plane(32, lw, lh))
            elif fmt == I4:
                out.append(np.repeat(plane(4, lw, lh)[..., None] * 17, 4, -1))
            else:
                raise AssertionError(f'{i}: formato {fmt}')
        if w0 & 0x80:  # segunda capa I4 del mismo tamano: el alfa
            assert levels == 1
            out[0][..., 3] = plane(4, w, h) * 17
        assert pos == len(data), f'{i}: usa {pos} de {len(data)} bytes'
        if alpha_kind(w0, w1) == 0:  # el combiner de las opacas toma el alfa del vertice
            for o in out:
                o[..., 3] = 255
        return w0, w1, out


def alpha_kind(w0, w1):
    return 1 if w0 & 0x1040 else 2 if w0 & 0x280 or w1 & 0x10 else 0


def flags_of(w0, w1):
    return (alpha_kind(w0, w1) | (not w0 & 0x2000) << 2 | (not w0 & 0x4000) << 3 | (w1 >> 5 & 3) << 4
            | (w1 >> 9 & 7) << 6 | (w1 >> 7 & 1) << 9 | ((w0 >> 27) + 1 << 16 if w0 >> 27 else 0))


def seam_bits(a):
    """Bits 10 (S) y 11 (T): al repetirla, la ultima columna o fila contra la primera se nota bastante mas que
    cualquier par de vecinas; el filtro dejaria ahi una linea donde termina un poligono."""
    a, bits = a.astype(float), 0
    for axis, bit in ((1, 10), (0, 11)):
        inside = np.abs(np.diff(a, axis=axis)).mean()
        edge = np.abs(a.take(0, axis) - a.take(-1, axis)).mean()
        bits |= (edge > 2 * inside + 8) << bit
    return int(bits)


# ---- Destino: PowerVR ----

_order = {}


def order(w, h):
    """Posicion lineal de cada texel twiddled: bits de y y x alternos (y el bajo); lo que sobra del lado
    largo son cuadrados seguidos."""
    if (w, h) not in _order:
        y, x = np.mgrid[0:h, 0:w]
        side = min(w, h)
        at = (x // side + y // side) * side * side
        for b in range(side.bit_length() - 1):
            at += (y >> b & 1) << 2 * b | (x >> b & 1) << 2 * b + 1
        _order[w, h] = np.argsort(at.ravel())
    return _order[w, h]


def mip_chain(levels):
    """Los niveles de la ROM y, a partir de ahi hasta 1x1, medias de 2x2. El color de un texel
    transparente no cuenta si alguno de los cuatro es solido."""
    levels = list(levels)
    while levels[-1].shape[0] > 1:
        s = levels[-1].shape[0] // 2
        q = levels[-1].reshape(s, 2, s, 2, 4).transpose(0, 2, 1, 3, 4).reshape(s, s, 4, 4).astype(float)
        a = q[..., 3:]
        weight = np.where(a.sum(2, keepdims=True) > 0, a, 1)
        color = (q[..., :3] * weight).sum(2) / weight.sum(2)
        levels.append((np.concatenate([color, a.mean(2)], -1) + 0.5).astype(np.uint8))
    return levels


def pack16(rgba, fmt):
    """RGBA8 -> ARGB1555, RGB565 o ARGB4444, al mas cercano."""
    if fmt == BUMP:  # normales: x, y, z = 128 +- 127
        n = rgba[..., :3].astype(float) - 128
        up = np.arctan2(n[..., 2], np.hypot(n[..., 0], n[..., 1])) * 255 / (np.pi / 2) + 0.5
        turn = np.arctan2(n[..., 1], n[..., 0]) * 128 / np.pi + 0.5
        return np.clip(up, 0, 255).astype(np.uint16) << 8 | np.floor(turn).astype(int).astype(np.uint16) & 255
    c = rgba.astype(np.uint16)
    if fmt == RGB565:
        c = (c.astype(np.uint32) * (31, 63, 31, 0) + 127) // 255
        return (c[..., 0] << 11 | c[..., 1] << 5 | c[..., 2]).astype(np.uint16)
    if fmt == ARGB4444:
        c = (c * 15 + 127) // 255
        return c[..., 3] << 12 | c[..., 0] << 8 | c[..., 1] << 4 | c[..., 2]
    a = (c[..., 3] >= 128).astype(np.uint16)
    c = (c * 31 + 127) // 255
    return a << 15 | c[..., 0] << 10 | c[..., 1] << 5 | c[..., 2]


def pad32(b):
    return b + bytes(-len(b) % 32)


def encode16(levels, fmt):
    h, w = levels[0].shape[:2]
    data = b''.join(pack16(l.reshape(-1, 4)[order(l.shape[1], l.shape[0])], fmt).astype('<u2').tobytes()
                    for l in reversed(levels))
    return pad32((bytes(6) if len(levels) > 1 else b'') + data)


def encode_vq(lib, levels, fmt, opaque):
    """Libro de 256 bloques de 2x2 y un byte por bloque; los niveles, del menor al mayor."""
    blocks = []
    for l in levels:
        h, w = l.shape[:2]
        if w == 1:  # el nivel 1x1 gasta un byte: un bloque entero de ese color
            blocks.append(np.repeat(l.reshape(1, 1, 4), 4, 1))
        else:
            b = l.reshape(h // 2, 2, w // 2, 2, 4).transpose(0, 2, 3, 1, 4).reshape(-1, 4, 4)
            blocks.append(b[order(w // 2, h // 2)])
    flat = np.ascontiguousarray(np.concatenate(blocks))
    bits = bytes({ARGB4444: [15] * 4, RGB565: [31, 63, 31, 1], BUMP: [255] * 4}.get(fmt, [31, 31, 31, 1]))
    book, index = np.zeros((256, 4, 4), np.uint8), np.zeros(len(flat), np.uint8)
    assert lib.vq(flat.ctypes.data, len(flat), len(blocks[0]), bits, ctypes.c_float(0 if opaque else 1),
                  book.ctypes.data, index.ctypes.data)
    b = book.astype(np.uint16)
    if opaque:
        b[..., 3] = bits[3]
    if fmt == BUMP:
        b = pack16(b, fmt)
    elif fmt == ARGB4444:
        b = b[..., 3] << 12 | b[..., 0] << 8 | b[..., 1] << 4 | b[..., 2]
    elif fmt == RGB565:
        b = b[..., 0] << 11 | b[..., 1] << 5 | b[..., 2]
    else:
        b = b[..., 3] << 15 | b[..., 0] << 10 | b[..., 1] << 5 | b[..., 2]
    parts = np.split(index, np.cumsum([len(x) for x in blocks])[:-1])
    return pad32(b.astype('<u2').tobytes() + b''.join(p.tobytes() for p in reversed(parts)))


def decode_pvr(data, pvr, w, h):
    """El nivel grande de vuelta a RGBA8. A proposito no usa order(): recorre bit a bit.
    PAL4 y PAL8 (sin mipmaps): la paleta es la rampa de grises, que vale tambien de alfa."""
    bw, bh = (w // 2, h // 2) if pvr & VQ else (w, h)
    y, x = np.mgrid[0:bh, 0:bw]
    at, shift, b = np.zeros_like(x), 0, 0
    while 1 << b < max(bw, bh):
        if 1 << b < bh:
            at |= (y >> b & 1) << shift
            shift += 1
        if 1 << b < bw:
            at |= (x >> b & 1) << shift
            shift += 1
        b += 1
    fmt = pvr & 7 << 27
    if fmt in (PAL4, PAL8):
        c = np.frombuffer(data, np.uint8)
        c = (c[at >> 1] >> (at & 1) * 4 & 15) * 17 if fmt == PAL4 else c[at]
        return np.repeat(c[..., None], 4, -1).astype(np.uint8)
    small = sum(4 ** k for k in range(b)) if pvr & MIP else 0  # texeles (o bloques) de los niveles menores
    if pvr & VQ:
        if pvr & MIP:
            small += 1  # el 1x1 tiene un byte propio
        book = np.frombuffer(data, '<u2', 1024).reshape(256, 4)
        blk = book[np.frombuffer(data, np.uint8, bw * bh, 2048 + small)[at]]
        c = np.zeros((h, w), np.uint16)
        c[::2, ::2], c[1::2, ::2], c[::2, 1::2], c[1::2, 1::2] = (blk[..., k] for k in range(4))
    else:
        c = np.frombuffer(data, '<u2', w * h, (small + 3) * 2 if pvr & MIP else 0)[at]
    if fmt == BUMP:
        return np.stack([c >> 8, c & 255], -1).astype(np.uint8)
    if fmt == RGB565:
        r, g, b = c >> 11, c >> 5 & 63, c & 31
        return np.stack([r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2, np.full_like(c, 255)], -1).astype(np.uint8)
    if fmt == ARGB4444:
        return np.stack([(c >> s & 15) * 17 for s in (8, 4, 0, 12)], -1).astype(np.uint8)
    five = [c >> s & 31 for s in (10, 5, 0)]
    return np.stack([v << 3 | v >> 2 for v in five] + [(c >> 15) * 255], -1).astype(np.uint8)


def psnr(a, b):
    mse = np.mean((a.astype(float) - b) ** 2)
    return 99.0 if mse == 0 else 10 * np.log10(255 ** 2 / mse)


def widen(levels):
    """El PowerVR no baja de 8x8: las de 4x4 se amplian repitiendo texeles, que conserva las UV normalizadas."""
    if min(levels[0].shape[:2]) >= 8:
        return levels
    return [levels[0].repeat(2, 0).repeat(2, 1)]


def pvr_format(w0, w1):
    """RGBA5551 cabe en ARGB1555; con alfa de 4 u 8 bits o gris de 4, ARGB4444."""
    return ARGB4444 if w0 >> 15 & 7 in (RGBA32, I4) or w0 & 0x80 else 0


# ---- Modos ----

def build_lib(out):
    dll, src = os.path.abspath(os.path.join(out, 'texconv.dll')), os.path.join(os.path.dirname(os.path.abspath(__file__)), 'texconv.c')
    if not os.path.exists(dll) or os.path.getmtime(dll) < os.path.getmtime(src):
        env = dict(os.environ, PATH=os.path.dirname(GCC) + os.pathsep + os.environ['PATH'])
        subprocess.run([GCC, '-O3', '-ffast-math', '-march=native', '-shared', '-static', '-o', dll, src], check=True, env=env)
    lib = ctypes.CDLL(dll)
    lib.vq.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_char_p, ctypes.c_float, ctypes.c_void_p, ctypes.c_void_p]
    return lib


def convert(src, out):
    lib, pos, entries = build_lib(out), 0, []
    with open(os.path.join(out, 'TEX.BIN'), 'wb') as f:
        for i in range(src.count):
            w0, w1, levels = src.decode(i)
            n64_h, n64_w = levels[0].shape[:2]
            levels = widen(levels)
            h, w = levels[0].shape[:2]
            fmt, opaque = pvr_format(w0, w1), alpha_kind(w0, w1) == 0
            levels = mip_chain(levels) if w == h else levels[:1]  # el PowerVR solo admite mipmaps en cuadradas
            pvr, data = fmt | (MIP if w == h else 0), encode16(levels, fmt)
            if w * h >= VQ_MIN:
                small = encode_vq(lib, levels, fmt, opaque)
                ch = 3 if opaque else 4
                # contra lo que dan los 16 bits: es la perdida que anade el VQ
                if psnr(decode_pvr(small, pvr | VQ, w, h)[..., :ch], decode_pvr(data, pvr, w, h)[..., :ch]) >= VQ_PSNR:
                    pvr, data = pvr | VQ, small
            entries.append(struct.pack(ENTRY, pos, len(data), pvr, flags_of(w0, w1) | seam_bits(levels[0]), w, h, n64_w, n64_h, w0, w1))
            f.write(data)
            pos += len(data)
    with open(os.path.join(out, 'TEX.DIR'), 'wb') as f:
        f.write(struct.pack('<4s3I', b'IJTX', len(entries), pos, 0) + b''.join(entries))


def load(out):
    d = open(os.path.join(out, 'TEX.DIR'), 'rb').read()
    magic, count, size, _ = struct.unpack_from('<4s3I', d)
    data = open(os.path.join(out, 'TEX.BIN'), 'rb').read()
    assert magic == b'IJTX' and len(d) == 16 + 32 * count and len(data) == size
    return list(struct.iter_unpack(ENTRY, d[16:])), data


def budget(src, entries):
    """KB por nivel de cada forma. Todo redondeado a 32 bytes, como lo reserva pvr_mem_malloc."""
    up = lambda n: (n + 31) // 32 * 32

    def sizes(i):
        w0, w1 = entries[i][8:]
        w, h = entries[i][4:6]
        n, sq = w * h, w == h
        mips = (n * 4 - 1) // 3 if sq else n  # texeles con toda la cadena
        pal4 = w0 >> 15 & 7 in (0, I4) and not w0 & 0x80
        s16, s16m = up(2 * n), up(2 * mips + 6 * sq)
        vq, vqm = up(2048 + n // 4), up(2048 + (mips + 3) // 4 + 1)
        header = 8 if w0 >> 15 & 7 else 0x48 if w0 & 0x200 or w1 & 0x10 else 0x38
        return (header + src.raw[i], s16, s16m, up(n // 2) if pal4 else s16, up(mips // 2 + 2) if pal4 else s16m,
                min(vq, s16) if n >= VQ_MIN else s16, min(vqm, s16m) if n >= VQ_MIN else s16m, entries[i][1])

    print(f'\nKB por nivel; libres para texturas {FREE_KB} (8192 - 1200 framebuffers - 2048 listas)')
    print('niv  tex  pal colores  N64  16b  16b+m pal4 pal4+m  vq  vq+m | TEX.BIN  libre | salas  relieve 16b  vq')
    for n, ids in enumerate(src.lists):
        total = np.sum([sizes(i) for i in ids], 0) / 1024
        pals = {tuple(src.palette(i, *entries[i][8:])) for i in ids if entries[i][8] >> 15 & 7 == 0}
        rooms = [entries[i] for i in src.rooms[n] if entries[i][3] & 3 == 0]
        b16 = sum(e[4] * e[5] * 2 for e in rooms) / 1024
        bvq = sum(min(2048 + e[4] * e[5] // 4, e[4] * e[5] * 2) for e in rooms) / 1024
        print(f'{n:3} {len(ids):4} {len(pals):4} {len(set().union(*pals)):6} ' + ' '.join(f'{v:5.0f}' for v in total[:7])
              + f' | {total[7]:6.0f} {FREE_KB - total[7]:6.0f} | {len(rooms):4} {b16:8.0f} {bvq:8.0f}')


def sheets(src, entries, data, out):
    """Una lamina por nivel, en el orden de su lista y sacada de TEX.BIN, sobre cuadros grises."""
    from PIL import Image
    os.makedirs(os.path.join(out, 'sheets'), exist_ok=True)
    for n, ids in enumerate(src.lists):
        width, x, y, row, spots = 2048, 0, 0, 0, []
        for i in ids:
            w, h = entries[i][4:6]
            if x + w > width:
                x, y, row = 0, y + row + 2, 0
            spots.append((i, x, y))
            x, row = x + w + 2, max(row, h)
        yy, xx = np.mgrid[0:y + row, 0:width]
        page = np.repeat((((yy // 8 + xx // 8) % 2) * 60 + 100)[..., None], 3, -1).astype(np.uint8)
        for i, x, y in spots:
            off, size, pvr, _, w, h = entries[i][:6]
            t = decode_pvr(data[off:off + size], pvr, w, h).astype(float)
            a = t[..., 3:] / 255
            page[y:y + h, x:x + w] = t[..., :3] * a + page[y:y + h, x:x + w] * (1 - a)
        Image.fromarray(page).save(os.path.join(out, 'sheets', f'l{n:02}.png'))


def check(src, entries, data):
    bad, loss, exact, four, pos, padded, rough = [], [], 0, [], 0, 0, [0, 0]
    names = collections.Counter()
    for i, (off, size, pvr, flags, w, h, n64_w, n64_h, w0, w1) in enumerate(entries):
        try:
            s0, s1, levels = src.decode(i)  # falla si los datos no se consumen justos
        except AssertionError as e:
            bad.append(str(e))
            continue
        padded += src.padded
        if not src.padding_ok:
            bad.append(f'{i}: relleno de fila')
        if (s0, s1) != (w0, w1) or off != pos or off % 32 or flags != flags_of(w0, w1) | seam_bits(src.decode(i)[2][0]) or (n64_h, n64_w) != levels[0].shape[:2]:
            bad.append(f'{i}: entrada del directorio')
        pos = off + size
        n, sq = w * h, w == h
        cells = n // 4 if pvr & VQ else n
        chain = sum(4 ** k for k in range(cells.bit_length() // 2 + 1)) if sq else cells
        want = 2048 + chain + (1 if sq else 0) if pvr & VQ else 2 * chain + (6 if sq else 0)
        if size != (want + 31) // 32 * 32 or bool(pvr & MIP) != sq:
            bad.append(f'{i}: {size} bytes, esperaba {want}')
            continue
        source = widen(levels)[0]
        got = decode_pvr(data[off:off + size], pvr, w, h)
        ch = 4 if flags & 3 else 3
        d = psnr(got[..., :ch], source[..., :ch])
        names[('VQ ' if pvr & VQ else '') + ('ARGB4444' if pvr & ARGB4444 else 'ARGB1555')] += 1
        g = source[..., :3].astype(int).sum(-1)
        rough[0] += np.abs(np.diff(g, axis=0)).sum()
        rough[1] += np.abs(np.diff(g, axis=1)).sum()
        if pvr & VQ:
            loss.append((d, i))
        elif pvr & ARGB4444 and w0 >> 15 & 7 != I4:
            four.append((d, i))  # 5 u 8 bits a 4: el error maximo es medio paso
            if np.abs(got.astype(int) - source).max() > 9:
                bad.append(f'{i}: ARGB4444 se aleja mas de medio paso')
        elif not np.array_equal(got, source):
            bad.append(f'{i}: sin perdida y no vuelve igual')
        else:
            exact += 1
    if pos != len(data):
        bad.append('TEX.BIN no acaba en la ultima entrada')
    unused = set(range(src.count)) - set().union(*src.lists)
    if unused:
        bad.append(f'sin nivel que las use: {sorted(unused)}')
    for n, ids in enumerate(src.lists):
        for k, i in enumerate(ids):
            run = ids[k:k + (entries[i][3] >> 16)]
            if any(j != i + d for d, j in enumerate(run)):
                bad.append(f'l{n:02}: animacion {i} no seguida')
    loss.sort()
    four.sort()
    if loss[0][0] < VQ_PSNR - 1:  # medido contra la ROM, no contra los 16 bits
        bad.append(f'VQ por debajo del umbral: {loss[0]}')
    vals = np.array([d for d, _ in loss])
    print(f'{len(entries)} texturas, {len(data)} bytes: {dict(names)}')
    print(f'16 bits identicas a la ROM: {exact}; ARGB4444 redondeadas: {len(four)}, peores (dB, id): '
          + ', '.join(f'{d:.1f} {i}' for d, i in four[:5]))
    print(f'VQ: {len(loss)}, identicas {int((vals == 99).sum())}, mediana {np.median(vals):.1f} dB, peores: '
          + ', '.join(f'{d:.1f} {i}' for d, i in loss[:12]))
    print(f'relleno de fila correcto en {padded}; variacion vertical/horizontal {rough[0] / rough[1]:.3f}')
    sizes = collections.Counter(e[4:8] for e in entries if e[4:6] != e[6:8] or e[4] != e[5])
    print('no cuadradas (sin mipmaps) o ampliadas:', {f'{c[2]}x{c[3]}' + ('' if c[:2] == c[2:] else f'->{c[0]}x{c[1]}'): k for c, k in sorted(sizes.items())})
    for b in bad[:20]:
        print('MAL', b)
    print('FALLA' if bad else 'OK', len(bad))
    return 1 if bad else 0


# ---- Relieve ----

FLAT_RANGE = 14    # niveles de brillo entre los percentiles 5 y 95; con menos se queda lisa


def unseam(n):
    """El PVR filtra el giro como un numero: entre un texel con 250 y otro con 5 pasa por 128, la direccion
    contraria, y sale una raya. Los dos se aplanan. Devuelve las normales unitarias."""
    n = n / np.linalg.norm(n, axis=-1, keepdims=True)
    turn = np.arctan2(n[..., 1], n[..., 0]) % (2 * np.pi)
    cut = np.zeros(turn.shape, bool)
    for axis in (0, 1):
        jump = np.abs(turn - np.roll(turn, -1, axis)) > np.pi
        cut |= jump | np.roll(jump, 1, axis)
    n[cut, :2] *= 0.2
    return n / np.linalg.norm(n, axis=-1, keepdims=True)


def bump_normals(levels, w0, w1):
    """Las normales de una textura (h, w, 3) segun su brillo, o None si no merece relieve. Metodo de
    trx2-dc/src/platform/dreamcast/render/bump_page.h, con sus constantes: las lineas oscuras y estrechas se
    hunden, el sombreado ancho no cuenta y la pendiente vale segun lo coherente que sea alrededor."""
    px = levels[0].astype(int)
    h, w = px.shape[:2]
    luma = (px[..., 0] * 77 + px[..., 1] * 151 + px[..., 2] * 28) >> 8
    lo, hi = np.percentile(luma, (5, 95))
    # con alfa, animadas o con efecto (agua, lava), pequenas y lisas: sin relieve
    if alpha_kind(w0, w1) or w0 >> 27 or w1 >> 9 & 7 or min(w, h) < 32 or hi - lo < FLAT_RANGE:
        return None
    edges = ['edge' if w0 & 0x4000 else 'wrap', 'edge' if w0 & 0x2000 else 'wrap']  # T, S

    def filtered(a, r, f):
        for axis in (0, 1):
            q = min(r, a.shape[axis] // 2 - 1)
            pad = [(0, 0), (0, 0)]
            pad[axis] = q, q
            a = f(np.lib.stride_tricks.sliding_window_view(np.pad(a, pad, edges[axis]), 2 * q + 1, axis), -1)
        return a

    def around(a):
        return np.pad(np.pad(a, ((1, 1), (0, 0)), edges[0]), ((0, 0), (1, 1)), edges[1])

    luma = 1 + (luma - luma.min()) * 254 / (luma.max() - luma.min())
    med = np.median(np.lib.stride_tricks.sliding_window_view(around(luma), (3, 3)).reshape(h, w, 9), -1)
    broad, soft = filtered(med, 24, np.mean), filtered(med, 6, np.mean)
    valley = filtered(filtered(med, 4, np.max), 4, np.min) - med
    d = 0.3 * (med - broad) + (soft - broad) - 1.3 * valley
    z = np.clip(128 + np.clip(112 / max(np.percentile(np.abs(d), 99), 1), 0.5, 6) * d, 1, 255)

    p = around(z)
    row, col = p[:-2] + 2 * p[1:-1] + p[2:], p[:, :-2] + 2 * p[:, 1:-1] + p[:, 2:]
    x, y = -(row[:, 2:] - row[:, :-2]) * 3 / 255, -(col[2:] - col[:-2]) * 3 / 255
    xx, yy, xy = (filtered(v, 4, np.mean) for v in (x * x, y * y, x * y))
    coherence = np.hypot(xx - yy, 2 * xy) / np.maximum(xx + yy, 1e-9)
    k = 0.25 + 0.75 * np.clip((coherence - 0.1) / 0.4, 0, 1)
    size = np.hypot(x, y) * k
    size1 = size * np.clip(0.8 / max(np.percentile(size, 90), 0.02), 0.7, 5)
    k = k * 3 * np.tanh(1.8 * size1 / 3) / np.maximum(size, 1e-6)
    return unseam(np.stack([x * k, y * k, np.ones((h, w))], -1))


def normal_mips(n):
    """Las normales como RGBA8 (128 +- 127) y sus mipmaps."""
    out = []
    while True:
        out.append(np.concatenate([np.round(n * 127) + 128, np.full(n.shape[:2] + (1,), 255)], -1).astype(np.uint8))
        s = n.shape[0] // 2
        if n.shape[0] != n.shape[1] or not s:
            return out
        n = unseam(n.reshape(s, 2, s, 2, 3).mean((1, 3)))


def room_textures(src):
    return sorted(set().union(*src.rooms))


def convert_bump(src, out):
    lib, pos = build_lib(out), 0
    entries = [(0, 0, 0)] * src.count
    with open(os.path.join(out, 'BUMP.BIN'), 'wb') as f:
        for i in room_textures(src):
            w0, w1, levels = src.decode(i)
            n = bump_normals(levels, w0, w1)
            if n is None:
                continue
            levels = normal_mips(n)
            pvr, big = BUMP | (MIP if len(levels) > 1 else 0), n.shape[0] * n.shape[1] >= VQ_MIN
            data = encode_vq(lib, levels, BUMP, True) if big else encode16(levels, BUMP)
            entries[i] = pos, len(data), pvr | (VQ if big else 0)
            f.write(data)
            pos += len(data)
    with open(os.path.join(out, 'BUMP.DIR'), 'wb') as f:
        f.write(struct.pack('<4s3I', b'IJBM', src.count, pos, 0) + b''.join(struct.pack('<3I', *e) for e in entries))


def bump_vectors(sr):
    """Texeles de relieve ya leidos -> normales."""
    s, r = sr[..., 0] * np.pi / 510, sr[..., 1] * np.pi / 128
    return np.stack([np.cos(s) * np.cos(r), np.cos(s) * np.sin(r), np.sin(s)], -1)


def check_bump(src, out):
    from PIL import Image
    d = open(os.path.join(out, 'BUMP.DIR'), 'rb').read()
    magic, count, total, _ = struct.unpack_from('<4s3I', d)
    data = open(os.path.join(out, 'BUMP.BIN'), 'rb').read()
    bumps, (tex, _) = list(struct.iter_unpack('<3I', d[16:])), load(out)
    bad, pos, errors, kept, kinds = [], 0, [], {}, collections.Counter()
    if magic != b'IJBM' or count != src.count or len(bumps) != count or total != len(data):
        bad.append('cabecera')
    # Una loma redonda: a su derecha la normal mira a +u (giro 0) y debajo a +v (giro 64)
    y, x = np.mgrid[-32:32, -32:32]
    hill = np.repeat((200 * np.exp(-(x * x + y * y) / 100) + 20)[..., None], 4, -1).astype(np.uint8)
    hill = decode_pvr(encode16(normal_mips(bump_normals([hill], 0x6000, 0)), BUMP), BUMP | MIP, 64, 64)
    turn = [int(hill[r, c, 1]) for r, c in ((32, 40), (40, 32), (32, 24), (24, 32))]
    if any(abs((t - want + 128) % 256 - 128) > 12 for t, want in zip(turn, (0, 64, 128, 192))):
        bad.append(f'orientacion: {turn}')
    rooms = set(room_textures(src))
    for i, (off, size, pvr) in enumerate(bumps):
        if not size:
            if i in rooms:
                w0, w1, levels = src.decode(i)
                if bump_normals(levels, w0, w1) is not None:
                    bad.append(f'{i}: falta')
            continue
        w0, w1, levels = src.decode(i)
        want = bump_normals(levels, w0, w1)
        h, w = levels[0].shape[:2]
        cells = w * h // 4 if pvr & VQ else w * h
        chain = sum(4 ** k for k in range(cells.bit_length() // 2 + 1)) if w == h else cells
        need = 2048 + chain + (w == h) if pvr & VQ else 2 * chain + 6 * (w == h)
        if want is None or off != pos or (w, h) != tex[i][4:6] or size != need + 31 & ~31 or bool(pvr & MIP) != (w == h):
            bad.append(f'{i}: entrada')
            continue
        pos = off + size
        got = bump_vectors(decode_pvr(data[off:off + size], pvr, w, h).astype(float))
        angle = np.degrees(np.arccos(np.clip((got * want).sum(-1), -1, 1)))
        errors.append((angle.mean(), i))
        if angle.mean() > 15 or not pvr & VQ and angle.max() > 1.5:
            bad.append(f'{i}: {angle.mean():.1f} grados de media, {angle.max():.1f} de maximo')
        kinds['VQ' if pvr & VQ else '16 bits'] += 1
        light = np.clip(got @ np.array([-0.5, -0.5, 0.7071]), 0, 1)  # luz arriba a la izquierda
        kept[i] = levels[0][..., :3], np.repeat((light * 255)[..., None], 3, -1).astype(np.uint8)
    if pos != len(data):
        bad.append('BUMP.BIN no acaba en la ultima entrada')
    errors.sort()
    print(f'{len(errors)} relieves de {len(rooms)} texturas de sala, {len(data)} bytes: {dict(kinds)}; error medio '
          f'{np.mean([e for e, _ in errors]):.1f} grados, peores: ' + ', '.join(f'{e:.1f} {i}' for e, i in errors[:-6:-1]))
    print('nivel  relieves  KB  VRAM libre antes y despues (sin contar la interfaz)')
    os.makedirs(os.path.join(out, 'sheets'), exist_ok=True)
    for n, ids in enumerate(src.lists):
        mine = [i for i in dict.fromkeys(ids) if i in kept]
        size, free = sum(bumps[i][1] for i in mine) / 1024, FREE_KB - sum(tex[i][1] for i in ids) / 1024
        print(f'{n:5} {len(mine):9} {size:4.0f} {free:6.0f} {free - size:6.0f}')
        if size > free:
            bad.append(f'l{n:02}: no cabe')
        width, x, y, row, spots = 2064, 0, 0, 0, []
        for i in mine:
            h, w = kept[i][0].shape[:2]
            if x + 2 * w > width:
                x, y, row = 0, y + row + 2, 0
            spots.append((i, x, y))
            x, row = x + 2 * w + 2, max(row, h)
        page = np.zeros((y + row, width, 3), np.uint8)
        for i, x, y in spots:
            h, w = kept[i][0].shape[:2]
            page[y:y + h, x:x + 2 * w] = np.concatenate(kept[i], 1)
        Image.fromarray(page).save(os.path.join(out, 'sheets', f'bump_l{n:02}.png'))
    for b in bad[:20]:
        print('MAL', b)
    print('FALLA' if bad else 'OK', len(bad))
    return 1 if bad else 0


def main():
    if sys.argv[3:] not in ([], ['--check'], ['--bump'], ['--bump', '--check']):
        sys.exit(__doc__)
    src, out = Source(sys.argv[1]), sys.argv[2]
    if '--bump' in sys.argv:
        if '--check' not in sys.argv:
            convert_bump(src, out)
        sys.exit(check_bump(src, out))
    if sys.argv[3:]:
        sys.exit(check(src, *load(out)))
    os.makedirs(out, exist_ok=True)
    convert(src, out)
    entries, data = load(out)
    src.raw = [len(src.texels(i)[2]) for i in range(src.count)]
    budget(src, entries)
    sheets(src, entries, data, out)


if __name__ == '__main__':
    main()
