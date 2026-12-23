"""Convierte a formatos del PowerVR lo que no es textura de nivel: fondos, iconos, fuentes, cielos y modelos de menu.

    python convert_ui.py <ijim_usa.z64> <build/data>           # UI.BIN, UI.DIR y laminas (necesita CART.TXT)
    python convert_ui.py <ijim_usa.z64> <build/data> --check   # relee lo escrito y lo compara con la ROM

El juego carga cada archivo y registra sus texturas en un orden fijo; la n-esima es el rectangulo n de su
imagen. Una textura del PowerVR puede llevar varios rectangulos (letras, iconos, casillas de un fondo).

UI.DIR (little-endian):
    'IJUI', u32 texturas, u32 bytes de UI.BIN, u32 bytes residentes (el principio de UI.BIN: lo que se usa
    en partida), u32 imagenes, u32 rectangulos, 2 u32 en cero
    texturas, 32 bytes, como en TEX.DIR (offset, size, pvr, flags, w, h, ancho y alto usados), y en lugar de
        w0 y w1 la clave de su primera imagen. pvr trae el formato completo: 0 ARGB1555, 1 RGB565, 2 ARGB4444,
        5 PAL4 (banco 63), 6 PAL8 (banco 0); solo falta sumarle la direccion / 8
    imagenes, 24 bytes, por orden de clave:
        u32 clave, clave2   desplazamiento en CART.BIN del archivo y del que le pone el alfa (0 = ninguno)
        u16 w, h            de la imagen entera
        u16 tw, th          de la casilla que pide el juego (0 = sin casillas); distingue las variantes de
                            un mismo archivo junto con el formato
        u16 tipo, u16 n     tipo: 0-2 formato N64 pedido, 8-9 alfa como en TEX.DIR; n rectangulos
        u32 primero         su primer rectangulo
    rectangulos, 6 bytes: u16 textura, u8 x, y, w, h (en texeles del PowerVR; 0..1 del juego = x..x+w)

Paleta (PVR_PAL_ARGB8888, fija): entrada i = i * 0x01010101 para i < 256; entrada 1008 + i = i * 0x11111111."""
import functools
import io
import os
import struct
import sys

import numpy as np
from PIL import Image

import convert_tex as ct
import n64fs

PAL4, PAL8 = ct.PAL4 | 63 << 21, ct.PAL8
HEAD, IMAGE, RECT = '<4s7I', '<2I6HI', '<H4B'
VQ_PHOTO, VQ_ART = 34.0, 45.0  # dB minimos para aceptar VQ: fotos JPEG y lo demas
MAX_PIECE = 128                # texconv.c no admite mas bloques
HI = 0x20000000                # el juego usa la intensidad como alfa

ICONS = {**{f'a_{i}': HI for i in range(1, 15)}, 'no_controller': HI, 'h_s': HI, 'menu_circle': HI, 'shad_round': HI,
         'shad_streak': HI, 'shad_square': HI, 'target': HI, 'star': 0, 'menu_rectangle': 0, 'slider_rectangle': 0,
         **{f'i_{i:02}': 0 for i in range(1, 19)}, **{f'tr_{i:02}': 0 for i in range(12)}, 'flake': 0, 'debris': 0,
         'blood': 0, 'blood_green': 0, 'h_w': HI, 'h_i': HI, 'iq_gr': 0, 'iq_g1': 0, 'iq_g2': 0, 'h_m': 0, 'h_a': 0}
PAIRS = {'h_r': 'h_ra', 'h_b': 'h_ra2', 'b_yellow': 'b_alpha', 'b_green': 'b_alpha'}
AQUA = [f'aqua_{i:02}' for i in range(16)]
MENU_ICONS = ['red_dot', 'spark', 'gear', 'gear_01', 'gear_02', 'wheel_burn', 'gem', 'hilite']  # gem e hilite: sin uso
PAGES = {'medal_sh': (64, 64, HI), 'logo': (16, 80, 0), 'logo_text': (64, 40, 0), 'surrender': (64, 64, 0), 'bomb': (64, 64, 0),
         'grab': (64, 128, 0), 'grab_map': (64, 32, 0), 'i_big': (64, 64, 0), 'i_upleft': (48, 64, 0), 'i_body': (48, 64, 0),
         'i_feet': (40, 40, 0), 'i_upright': (48, 48, 0), 'i_head': (48, 49, 0), 'i_hand': (40, 26, 0), 'nin': (64, 64, 0),
         'f5': (64, 32, 0), 'factor': (128, 32, HI), 'iq_gr2': (128, 16, 0), **{f'n64_gear_{i:02}': (64, 32, 0) for i in range(5)}}
LEVELS = [f'l_{i:02}' for i in range(17)]


def grey(a):
    return np.repeat(a[..., None], 4, -1).astype(np.uint8)


def alpha_kind(flags):
    return 1 if flags & 0x40004000 else 2 if flags & 0xac000000 else 0  # como tex_subdl_cmd_writer


def texels(data, flags, w, h, pal, key):
    """RGBA8 de una textura cruda del cartucho (texture_upload_mip_levels_swizzled, sin deshacer nada: aqui las
    filas van seguidas). pal: bytes de la paleta."""
    fmt, own, keyed = flags & 7, flags >> 31, flags >> 30 & 1
    if fmt in (0, 4):
        c = np.frombuffer(data, np.uint8, (w + 1) // 2 * h).reshape(h, (w + 1) // 2)
        c = np.stack([c >> 4, c & 15], -1).reshape(h, (w + 1) // 2 * 2)[:, :w]
    elif fmt == 2:
        c = np.frombuffer(data, '>u2', w * h).reshape(h, w)
        assert not keyed
        return ct.expand5(c << 1 | (c >> 15 if own else 1))
    elif fmt == 3:
        c = np.frombuffer(data, np.uint8, w * h * 4 if own else w * h * 3).reshape(h, w, -1)
        return c if own else np.concatenate([c, np.full((h, w, 1), 255, np.uint8)], -1)
    else:
        c = np.frombuffer(data, np.uint8, w * h).reshape(h, w)
    if fmt > 3:
        assert not own and not keyed
        return grey(c * 17 if fmt == 4 else c)
    p = np.frombuffer(pal, np.uint8, (16 if fmt == 0 else 256) * (3 + own)).reshape(-1, 3 + own)
    a = p[:, 3] != 0 if own else (p[:, :3] != list(key[:3])).any(1) if keyed else np.ones(len(p), bool)
    return ct.expand5((p[:, :3].astype(np.uint16) >> 3 << (11, 6, 1)).sum(1) | a)[c]


class Source:
    def __init__(self, rom, data):
        self.rom = n64fs.Rom(rom)
        self.key = {}
        for line in open(os.path.join(data, 'CART.TXT')).read().splitlines()[1:]:
            name, off = line.split()[:2]
            self.key[name] = int(off, 16)

    @functools.lru_cache(8)
    def jpeg(self, name, mode='RGB', size=None):
        im = Image.open(io.BytesIO(self.rom.read('backdrop/' + name)))
        im = im.convert(mode)
        a = np.asarray(im.resize(size, Image.BOX) if size else im)
        return grey(a) if mode == 'L' else np.concatenate([a, np.full(a.shape[:2] + (1,), 255, np.uint8)], -1)

    def raw(self, name):
        """flags del archivo y RGBA8."""
        d = self.rom.read('backdrop/' + name)
        flags, _, w, h = struct.unpack_from('>IIHH', d)
        size = {0: 16, 1: 256}.get(flags & 7, 0) * (4 if flags >> 31 else 3)
        return flags, texels(d[16 + size:], flags, w, h, d[16:16 + size], d[12:16])


class Img:
    """Una imagen tal como la pide el juego. tiles: RGBA8 de cada textura que registra, en su orden."""
    def __init__(self, src, name, name2, fmt, flags, tiles, whole=None, tile=(0, 0), photo=False, wrap=0):
        self.name, self.name2, self.fmt, self.photo, self.wrap, self.tile = name, name2, fmt, photo, wrap, tile
        self.key, self.key2 = src.key[name], src.key[name2] if name2 else 0
        self.kind, self.whole = alpha_kind(flags), whole
        self.h, self.w = (tiles[0] if whole is None else whole).shape[:2]
        if whole is not None:
            tw, th = tile
            assert self.w % tw == 0 and self.h % th == 0, name
            tiles = [whole[y:y + th, x:x + tw] for y in range(0, self.h, th) for x in range(0, self.w, tw)]
        self.tiles, self.rects = tiles, [None] * len(tiles)
        opaque = all((t[..., 3] == 255).all() for t in tiles)
        binary = all(np.isin(t[..., 3], (0, 255)).all() for t in tiles)
        self.pvr = (PAL4 if fmt == 4 else PAL8 if fmt == 5 else ct.ARGB4444 if not binary else 0 if fmt < 2 or
                    (fmt == 2 and not photo) or not opaque else ct.RGB565)
        if name2 and fmt in (4, 5):
            self.pvr = ct.ARGB4444


def catalogue(src):
    """(residentes, de menu), cada uno en grupos: las imagenes de un grupo comparten texturas."""
    b = lambda n: 'backdrop/' + n

    def single(name, extra=0, wrap=0):
        flags, px = src.raw(name)
        return Img(src, b(name), None, flags & 7, flags | extra, [px], wrap=wrap)

    def pair(name, alpha):
        flags, px = src.raw(name)
        px = px.copy()
        px[..., 3] = src.raw(alpha)[1][..., 0]
        return Img(src, b(name), b(alpha), flags & 7, flags | 0x08000000, [px])

    def page(name, tile):
        tw, th, extra = tile
        flags, px = src.raw(name)
        return Img(src, b(name), None, flags & 7, flags | extra, None, px, (tw, th))

    def photo(name, tw, th, mode='RGB', size=None):
        return Img(src, b(name), None, 5 if mode == 'L' else 2, 0, None, src.jpeg(name, mode, size), (tw, th), True)

    def masked(name, alpha, tw, th, bits):
        px = src.jpeg(name).copy()
        a = src.jpeg(alpha, 'L')[..., 0]
        px[..., 3] = (a >> 4) * 17 if bits == 4 else a
        return Img(src, b(name), b(alpha), 2, 0x08000000 if bits == 4 else 0x04000000, None, px, (tw, th), True)

    def font(name):
        d = src.rom.read(name)
        tiles = []
        for i in range(256):
            off, w, h, advance = struct.unpack_from('>HBBb', d, i * 8)
            if advance != -1:  # el juego no registra las demas
                tiles.append(texels(d[0x80a + off:], 4, w, h, b'', b''))
        return Img(src, name, None, 4, HI, tiles)

    def model(name):
        """Una imagen por textura del *_HMT, con todas bajo la misma clave: se distinguen por el rectangulo."""
        d = src.rom.read(name)
        out, at = [], struct.unpack_from('>I', d, 4)[0]
        for i in range(struct.unpack_from('>H', d, at)[0] if at else 0):
            v = struct.unpack_from('>10I2HI I4B', d, at + 4 + i * 0x38)
            w, h, flags = v[10], v[11], v[13]
            assert v[12] >> 16 == 0x0101
            out.append((flags, texels(d[v[0]:], flags, w, h, d[v[8]:], v[14:17])))
        return name, out

    icons = [single(n, f) for n, f in ICONS.items()] + [pair(*p) for p in PAIRS.items()]
    resident = [icons] + [[font(n)] for n in src.key if n.startswith('fonts/')]
    resident += [[single(n, 0x03000000, 3)] for n in AQUA]
    resident += [model(n) for n in src.key if n.startswith('sky/') and n.endswith('_HMT')]
    menu = [[single(n, HI if n == 'hilite' else 0) for n in MENU_ICONS if n != 'wheel_burn'], [single('wheel_burn', 0x03000000, 3)]]
    menu += [model(n) for n in src.key if n.startswith('vrml/') and n.endswith('_HMT')]
    menu += [[page(n, t)] for n, t in PAGES.items()]
    menu += [[photo(n, 40, 36)] for n in ['t_00', 't_01', 't_02'] + [f'map_{i:02}' for i in range(1, 17)]]
    menu += [[photo(n, 20, 18)] for n in ('title_back', 'map_back')]
    menu += [[photo('t_01', 40, 81, 'L')], [photo('lsel', 64, 64, 'L')]]
    menu += [[photo(n, 64, 32)] for n in ['team'] + [f'concept_{i}' for i in range(13)]]
    menu += [[photo(n, 32, 64, 'RGB', (96, 64)), photo(n, 48, 64, 'L', (96, 64))] for n in LEVELS + ['l_12b']]
    menu += [[masked(n, f'a_{i:02}', 32, 32, 4)] for n in LEVELS + ['l_blank'] for i in range(3)]
    menu += [[masked('f_body', 'f_alpha', 32, 32, 8)], [masked('f2_body', 'f2_alpha', 32, 32, 8)]]
    return resident, menu


# ---- Reparto en texturas ----

def pow2(n):
    return max(8, 1 << (n - 1).bit_length())


def extend(px, w, h):
    """Rellena hasta w x h repitiendo el borde."""
    return np.pad(px, ((0, h - px.shape[0]), (0, w - px.shape[1]), (0, 0)), 'edge')


def cut(img):
    """Trozos de casillas enteras. Con un texel de los vecinos alrededor, si no sale mucho mas grande: asi el
    filtrado no marca las juntas. Devuelve (pixeles, [(casilla, x, y)])."""
    tw, th = img.tile
    cols, rows = img.w // tw, img.h // th
    best = None
    for g in (1, 0):
        for k in range(1, min(cols, (MAX_PIECE - 2 * g) // tw) + 1):
            for m in range(1, min(rows, (MAX_PIECE - 2 * g) // th) + 1):
                xs = sum(pow2(min(k, cols - c) * tw + 2 * g) for c in range(0, cols, k))
                ys = sum(pow2(min(m, rows - r) * th + 2 * g) for r in range(0, rows, m))
                cost = xs * ys / (1.5 if g else 1), -k * m
                if best is None or cost < best[0]:
                    best = cost, g, k, m
    _, g, k, m = best
    full = np.pad(img.whole, ((g, g), (g, g), (0, 0)), 'edge')
    for r in range(0, rows, m):
        for c in range(0, cols, k):
            nc, nr = min(k, cols - c), min(m, rows - r)
            px = full[r * th:(r + nr) * th + 2 * g, c * tw:(c + nc) * tw + 2 * g]
            yield (extend(px, pow2(px.shape[1]), pow2(px.shape[0])),
                   [(c + i + (r + j) * cols, g + i * tw, g + j * th) for j in range(nr) for i in range(nc)])


def shelves(tiles):
    """Reparte texturas pequenas en paginas de hasta 256x256, con el borde repetido alrededor.
    tiles: [(quien, pixeles)]. Devuelve (pixeles, [(quien, x, y)])."""
    tiles = sorted(tiles, key=lambda t: (-t[1].shape[0], -t[1].shape[1]))
    area = sum((t.shape[0] + 2) * (t.shape[1] + 2) for _, t in tiles)
    best = None
    for width in (8, 16, 32, 64, 128, 256):
        if width < max(t.shape[1] for _, t in tiles) + 2 or width * 256 < area and width < 256:
            continue
        pages, x, y, row = [[]], 0, 0, 0
        for who, t in tiles:
            h, w = t.shape[0] + 2, t.shape[1] + 2
            if x + w > width:
                x, y, row = 0, y + row, 0
            if y + h > 256:
                pages.append([])
                x, y, row = 0, 0, 0
            pages[-1].append((who, t, x + 1, y + 1))
            x, row = x + w, max(row, h)
        sizes = [pow2(max(y + t.shape[0] + 1 for _, t, _, y in p)) for p in pages]
        if best is None or width * sum(sizes) < best[0]:
            best = width * sum(sizes), width, sizes, pages
    _, width, sizes, pages = best
    for h, page in zip(sizes, pages):
        px = np.zeros((h, width, 4), np.uint8)
        for _, t, x, y in page:
            px[y - 1:y + t.shape[0] + 1, x - 1:x + t.shape[1] + 1] = np.pad(t, ((1, 1), (1, 1), (0, 0)), 'edge')
        yield px, [(who, x, y) for who, _, x, y in page]


def dither(px):
    """Trama 4x4 en el color antes de pasar a 4 bits; el alfa no se toca."""
    bayer = np.array([[0, 8, 2, 10], [12, 4, 14, 6], [3, 11, 1, 9], [15, 7, 13, 5]])
    h, w = px.shape[:2]
    noise = ((np.tile(bayer, (h // 4 + 1, w // 4 + 1))[:h, :w] + 0.5) / 16 - 0.5) * 17
    out = px.astype(float)
    exact = (px[..., :3] % 17 == 0).all(-1)  # lo que ya cabe en 4 bits sale igual
    out[..., :3] += np.where(exact, 0, noise)[..., None]
    return np.clip(out + 0.5, 0, 255).astype(np.uint8)


def encode(lib, px, pvr, photo):
    """Datos y formato final; prueba el VQ donde ahorra."""
    h, w = px.shape[:2]
    if pvr in (PAL4, PAL8):
        i = px[..., 0].reshape(-1)[ct.order(w, h)]
        return ct.pad32((i[::2] // 17 | i[1::2] // 17 << 4 if pvr == PAL4 else i).tobytes()), pvr
    opaque = pvr == ct.RGB565
    data = ct.encode16([dither(px) if pvr == ct.ARGB4444 else px], pvr)
    if w * h >= ct.VQ_MIN and w * h <= MAX_PIECE ** 2 and pvr != ct.ARGB4444:
        small = ct.encode_vq(lib, [px], pvr, opaque)
        got, want = (ct.decode_pvr(d, f, w, h) for d, f in ((small, pvr | ct.VQ), (data, pvr)))
        if (got[..., 3] == want[..., 3]).all() and ct.psnr(got, want) >= (VQ_PHOTO if photo else VQ_ART):
            return small, pvr | ct.VQ
    return data, pvr


def convert(src, out):
    lib = ct.build_lib(out)
    entries, images, blob, resident = [], [], bytearray(), 0

    def add(px, pvr, photo, wrap, used, owner):
        data, pvr = encode(lib, px, pvr, photo)
        flags = owner.kind | (not wrap & 1) << 2 | (not wrap & 2) << 3
        entries.append(struct.pack(ct.ENTRY, len(blob), len(data), pvr, flags, px.shape[1], px.shape[0], *used, owner.key, owner.key2))
        blob.extend(data)
        return len(entries) - 1

    for part, groups in enumerate(catalogue(src)):
        for group in groups:
            if isinstance(group, tuple):  # modelo: una textura por entrada, que puede repetirse
                name, texs = group
                whole = Img(src, name, None, texs[0][0] & 7 if texs else 0, texs[0][0] if texs else 0, [t for _, t in texs]) if texs else None
                for i, (flags, t) in enumerate(texs):
                    one = Img(src, name, None, flags & 7, flags, [t])
                    one.photo = flags & 7 == 3
                    h, w = t.shape[:2]
                    if max(w, h) < 8:
                        t = t.repeat(8 // h, 0).repeat(8 // w, 1)
                    h2, w2 = t.shape[:2]
                    n = add(extend(t, pow2(w2), pow2(h2)), one.pvr, one.photo, flags >> 25 & 1 | flags >> 23 & 2, (w, h), one)
                    whole.rects[i] = n, 0, 0, w2, h2
                if whole:
                    images.append(whole)
                continue
            images += group
            loose = {}
            for img in group:
                if img.whole is not None:
                    for px, spots in cut(img):
                        n = add(px, img.pvr, img.photo, 0, px.shape[1::-1], img)
                        for i, x, y in spots:
                            img.rects[i] = n, x, y, *img.tile
                elif img.wrap:
                    img.rects[0] = add(img.tiles[0], img.pvr, False, img.wrap, (img.w, img.h), img), 0, 0, img.w, img.h
                else:
                    loose.setdefault(img.pvr, []).extend(((img, i), t) for i, t in enumerate(img.tiles) if t.size)
            for pvr, tiles in loose.items():
                for px, spots in shelves(tiles):
                    n = add(px, pvr, False, 0, px.shape[1::-1], spots[0][0][0])
                    for (img, i), x, y in spots:
                        img.rects[i] = n, x, y, img.tiles[i].shape[1], img.tiles[i].shape[0]
        if part == 0:
            resident = len(blob)

    images.sort(key=lambda i: (i.key, i.key2, i.tile, i.fmt))
    table, rects = b'', b''
    for img in images:
        table += struct.pack(IMAGE, img.key, img.key2, img.w, img.h, *img.tile, img.fmt | img.kind << 8, len(img.rects), len(rects) // 6)
        rects += b''.join(struct.pack(RECT, *(r or (0, 0, 0, 0, 0))) for r in img.rects)  # letra sin pixeles: vacio
    with open(os.path.join(out, 'UI.BIN'), 'wb') as f:
        f.write(blob)
    with open(os.path.join(out, 'UI.DIR'), 'wb') as f:
        f.write(struct.pack(HEAD, b'IJUI', len(entries), len(blob), resident, len(images), len(rects) // 6, 0, 0)
                + b''.join(entries) + table + rects)


# ---- Comprobacion ----

def load(out):
    d, blob = (open(os.path.join(out, n), 'rb').read() for n in ('UI.DIR', 'UI.BIN'))
    magic, n, size, resident, images, rects = struct.unpack_from('<4s5I', d)
    a, b = 32 + 32 * n, 32 + 32 * n + 24 * images
    assert magic == b'IJUI' and size == len(blob) and len(d) == b + 6 * rects
    return (list(struct.iter_unpack(ct.ENTRY, d[32:a])), list(struct.iter_unpack(IMAGE, d[a:b])),
            list(struct.iter_unpack(RECT, d[b:])), resident, blob)


def check(src, out):
    entries, images, rects, resident, blob = load(out)
    bad, pos, seen, stats = [], 0, set(), {}
    pages = []
    for off, size, pvr, _, w, h, *_ in entries:
        n, fmt = w * h, pvr & 7 << 27
        want = 2048 + n // 4 if pvr & ct.VQ else n // 2 if fmt == ct.PAL4 else n if fmt == ct.PAL8 else n * 2
        if off != pos or off % 32 or size != want + 31 & ~31 or off < resident < off + size:
            bad.append(f'textura en {off}')
        pages.append(ct.decode_pvr(blob[off:off + size], pvr, w, h))
        pos = off + size
    if pos != len(blob):
        bad.append('UI.BIN no acaba en la ultima textura')
    if [i[:2] + i[4:7] for i in images] != sorted(i[:2] + i[4:7] for i in images):
        bad.append('imagenes sin ordenar')

    found = {i[:2] + i[4:6] + (i[6] & 7,): i for i in images}
    if len(found) != len(images):
        bad.append('dos imagenes con la misma clave')
    for part, groups in enumerate(catalogue(src)):
        for group in groups:
            if isinstance(group, tuple):
                name, texs = group
                group = [Img(src, name, None, texs[0][0] & 7, texs[0][0], [t for _, t in texs])] if texs else []
            for img in group:
                k = img.key, img.key2, *img.tile, img.fmt
                if k not in found:
                    bad.append(f'{img.name}: falta')
                    continue
                e = found[k]
                seen.add(k)
                if e[2:4] != (img.w, img.h) or e[6] >> 8 != img.kind or e[7] != len(img.tiles):
                    bad.append(f'{img.name}: datos de la imagen')
                for i, t in enumerate(img.tiles):
                    n, x, y, w, h = rects[e[8] + i]
                    if not t.size:
                        continue
                    pvr, pw, ph = entries[n][2], *entries[n][4:6]
                    got = pages[n][y:y + h, x:x + w]
                    if x + w > pw or y + h > ph or (entries[n][0] < resident) != (part == 0):
                        bad.append(f'{img.name} {i}: rectangulo')
                        continue
                    if t.shape[:2] != (h, w):  # las de 2x2 se amplian
                        got = got[::h // t.shape[0], ::w // t.shape[1]]
                    fmt = pvr & 7 << 27
                    what = ('VQ ' if pvr & ct.VQ else '') + {0: '1555', ct.RGB565: '565', ct.ARGB4444: '4444', ct.PAL4: 'PAL4', ct.PAL8: 'PAL8'}[fmt]
                    d = ct.psnr(got, t)
                    stats.setdefault(what, []).append((d, img.name, i))
                    err = np.abs(got.astype(int) - t)
                    if not pvr & ct.VQ and (err.max() > {0: 4 if img.fmt == 3 else 0, ct.RGB565: 4, ct.ARGB4444: 17}.get(fmt, 0) or err[..., 3].max() > 8):
                        bad.append(f'{img.name} {i}: se aleja {err.max()} en {what}')
                    if pvr & ct.VQ and (d < 25 or err[..., 3].any()):
                        bad.append(f'{img.name} {i}: VQ {d:.1f} dB')
    if len(seen) != len(images):
        bad.append('imagenes de mas')
    # Todo lo que hay en la ROM esta convertido
    done = {i[0] for i in images} | {i[1] for i in images}
    for n in src.key:
        if n.startswith(('backdrop/', 'fonts/')) or n.endswith('_HMT') and src.rom.files[n].raw > 52:
            if src.key[n] not in done:
                bad.append(f'{n}: sin convertir')
    print(f'{len(entries)} texturas, {len(images)} imagenes, {len(rects)} rectangulos; {len(blob)} bytes, {resident} residentes')
    for what, v in sorted(stats.items()):
        v.sort()
        print(f'{what:9} {len(v):5} casillas, identicas {sum(d == 99 for d, *_ in v):5}, mediana {v[len(v) // 2][0]:.1f} dB, peores: '
              + ', '.join(f'{d:.1f} {n.split("/", 1)[1]}.{i}' for d, n, i in v[:4]))
    for b in bad[:20]:
        print('MAL', b)
    print('FALLA' if bad else 'OK', len(bad))
    return 1 if bad else 0


def sheets(src, out):
    """Las imagenes rehechas desde UI.BIN con sus rectangulos (como las dibujara el juego), sobre cuadros grises."""
    entries, images, rects, resident, blob = load(out)
    names = {v: k for k, v in src.key.items()}
    pages = [ct.decode_pvr(blob[o:o + s], p, w, h) for o, s, p, _, w, h, *_ in entries]
    parts = {}
    for key, key2, w, h, tw, th, kind, n, first in images:
        rs = rects[first:first + n]
        name = names[key]
        sheet = ('fuentes' if name.startswith('fonts/') else 'modelos' if name.endswith('_HMT') else
                 'iconos' if not tw else 'logos' if name[9:] in PAGES else 'guardados' if key2 else
                 'niveles' if w == 96 else 'fondos')
        grid = [pages[t][y:y + b, x:x + a] for t, x, y, a, b in rs if a]
        if not tw:
            tw, th = max(g.shape[1] for g in grid) + (n > 1), max(g.shape[0] for g in grid) + (n > 1)
            cols = min(n, 16, 2000 // tw)
        else:
            cols = w // tw
        px = np.zeros((-(-len(grid) // cols) * th, cols * tw, 4), np.uint8)
        for i, g in enumerate(grid):
            y, x = i // cols * th, i % cols * tw
            px[y:y + g.shape[0], x:x + g.shape[1]] = g
        if not kind >> 8:
            px[..., 3] = np.where(px.any(-1), 255, 0)
        parts.setdefault(sheet, []).append(px)
    for sheet, items in parts.items():
        width, x, y, row, spots = 2000, 0, 0, 0, []
        for px in items:
            h, w = px.shape[:2]
            if x + w > width:
                x, y, row = 0, y + row + 4, 0
            spots.append((px, x, y))
            x, row = x + w + 4, max(row, h)
        yy, xx = np.mgrid[0:y + row, 0:width]
        page = np.repeat((((yy // 8 + xx // 8) % 2) * 40 + 80)[..., None], 3, -1).astype(np.uint8)
        for px, x, y in spots:
            h, w = px.shape[:2]
            a = px[..., 3:] / 255
            page[y:y + h, x:x + w] = px[..., :3] * a + page[y:y + h, x:x + w] * (1 - a)
        Image.fromarray(page).save(os.path.join(out, 'sheets', f'ui_{sheet}.png'))


def main():
    if len(sys.argv) not in (3, 4) or sys.argv[3:] not in ([], ['--check']):
        sys.exit(__doc__)
    src, out = Source(sys.argv[1], sys.argv[2]), sys.argv[2]
    if sys.argv[3:]:
        sys.exit(check(src, out))
    os.makedirs(os.path.join(out, 'sheets'), exist_ok=True)
    convert(src, out)
    sheets(src, out)


if __name__ == '__main__':
    main()
