"""Convierte el sistema de archivos de la ROM en una imagen little-endian para la Dreamcast.

    python convert_fs.py <ijim_usa.z64> <salida>           # escribe CART.BIN y CART.TXT
    python convert_fs.py <ijim_usa.z64> <salida> --check   # comprueba la imagen (la crea si falta)

CART.BIN sigue el formato del volumen de la ROM (desplazamientos desde el inicio de la imagen):
    0x00  u32 desplazamiento del TOC, u32 tamano | 0x80000000
    0x20  tabla raiz (2 entradas de 32 bytes: data y dbg_data; en la ROM va justo antes del volumen)
    0x60  TOC en el orden de la ROM; despues los archivos: comunes y l00..l16
Las conversiones no estan aqui: son las de pc_port/src/loader/pc_asset_endian.c (ver fsconv.c),
aplicadas con las mismas lecturas que hace el juego.

Sigue en big-endian, porque el juego lo espera asi con PC_PORT:
    sound/samp, mort      muestras ADPCM y voces GSM (el lector usa F5_BE32)
    backdrop/* JPEG       flujo de bytes
    texeles y paletas     backdrop, fonts, *_HMT, level/text (solo se convierten las cabeceras)
    txt_*                 el texto XOR va por bytes (cabecera y tabla si se convierten)
    level/lXX/pvsd, pupp  bytes
    level/tmpl y las secciones LZ de level/ogeo: LZ; hay que convertir despues de descomprimir,
                          como en __wrap_codec_backref_decompress"""
import ctypes
import math
import os
import pathlib
import struct
import subprocess
import sys
import zlib

import n64fs

REPO = pathlib.Path(__file__).resolve().parents[2]
GCC = pathlib.Path(os.environ.get('HOST_GCC', r'D:\DreamSDK\mingw64\bin\gcc.exe'))
NIVELES = [f'level/l{i:02}/' for i in range(17)]
RAIZ, TOC = 0x20, 0x60
# Leidos a trozos y uniformes: una sola lectura del archivo entero equivale a todas (1 = rom_block_read_wait)
UNIFORMES = ('level/coll', 'level/keys', 'level/koff', 'level/cogs', 'level/tmpl')
CRUDOS = ('sound/samp', 'mort')  # el gancho no los ve: MusyX los lee por direccion de cartucho


def u(fmt, data, off=0):
    return struct.unpack_from('<' + fmt, data, off)


def tabla(t, data):
    return struct.unpack(f'<{len(data) // struct.calcsize(t)}{t}', data)


class Conversor:
    def __init__(self, rom, salida):
        dll = salida / 'fsconv.dll'
        fuentes = [REPO / 'dc_port/tools/fsconv.c', REPO / 'pc_port/src/hle/pc_hle_asm_rewrites.c']
        deps = fuentes + [REPO / 'pc_port/src/loader/pc_asset_endian.c']
        if not dll.exists() or dll.stat().st_mtime < max(f.stat().st_mtime for f in deps):
            env = dict(os.environ, PATH=f'{GCC.parent};{os.environ["PATH"]}')
            subprocess.run([GCC, '-O2', '-w', '-shared', '-static', f'-I{REPO}', f'-I{REPO}/pc_port/include',
                            *fuentes, '-o', dll], check=True, env=env)
        self.c = ctypes.CDLL(str(dll))
        if not self.c.fs_init():
            sys.exit('fsconv: sin memoria por debajo de 2 GB')
        self.rom = rom
        # numero de nodo de cada archivo en el TOC
        self.nodo, pila, i = {}, [], 0
        while i * 32 < len(rom.toc):
            while pila and i >= pila[-1][1]:
                pila.pop()
            flags, _, size = struct.unpack_from('>BBH', rom.toc, i * 32 + 12)
            nombre = (pila[-1][0] if pila else '') + rom.toc[i * 32 + 16:i * 32 + 32].split(b'\0')[0].decode()
            if flags & 0x80:
                pila.append((nombre + '/', i + size // 32))
            else:
                self.nodo[nombre] = i
            i += 1
        assert list(self.nodo) == rom.names()
        # No sirve rom.read: da por crudo todo lo que tiene guardado == real, y level/l11/cgso y
        # level/l13/cp2s coinciden en eso estando comprimidos. Sin comprimir es solo 0xffffffff.
        self.guardado = {n: struct.unpack_from('>I', rom.toc, i * 32 + 8)[0] for n, i in self.nodo.items()}
        self.be = {}
        for n, f in rom.files.items():
            data = rom.data[f.offset:f.offset + f.stored]
            self.be[n] = data if self.guardado[n] == 0xffffffff else zlib.decompress(data)
            assert len(self.be[n]) == f.raw, n
        self.montar(rom.toc, 0)

    def montar(self, toc, off):
        """(raiz, cabecera, TOC) ya en LE; el volumen de la ROM lleva el bit alto del tamano puesto."""
        raiz = ctypes.create_string_buffer(self.rom.data[n64fs.BLOB - 64:n64fs.BLOB], 64)
        cab = ctypes.create_string_buffer(struct.pack('>II', off, len(toc) | 0x80000000), 8)
        buf = ctypes.create_string_buffer(toc, len(toc))
        self.c.fs_montar(raiz, cab, buf, len(toc))
        return raiz.raw, cab.raw, buf.raw

    def recurso(self, n):
        buf = ctypes.create_string_buffer(self.be[n], len(self.be[n]))
        self.c.fs_recurso(n.encode(), buf, len(self.be[n]))
        return buf.raw

    def abrir(self, n):
        self.c.fs_abrir(self.nodo[n], self.be[n], len(self.be[n]))

    def leer(self, bloque, off, size):
        buf = ctypes.create_string_buffer(size)
        assert self.c.fs_leer(bloque, off, size, buf)
        return buf.raw

    def nivel(self, pre):
        olst, omod = self.recurso(pre + 'olst'), self.recurso(pre + 'omod')
        self.c.fs_nivel(olst, len(olst), omod, len(omod))

    def ogeo(self):
        """level/ogeo: cada registro se convierte segun la cabecera omod de cada nivel que lo usa."""
        data = bytearray(self.be['level/ogeo'])
        hecho = bytearray(len(data))
        for pre in NIVELES:
            self.nivel(pre)
            self.abrir('level/ogeo')
            for h in omods(self.recurso(pre + 'olst'), self.recurso(pre + 'omod')):
                if h['bytes']:
                    a, b = h['off'], h['off'] + h['bytes']
                    nuevo = self.leer(0, a, h['bytes'])
                    for i in range(a, b):
                        if hecho[i] and data[i] != nuevo[i - a]:
                            sys.exit(f'level/ogeo+{i:#x}: {pre} lo convierte distinto que un nivel anterior')
                    data[a:b] = nuevo
                    hecho[a:b] = b'\1' * h['bytes']
        self.ogeo_sin_uso = [i for i, x in enumerate(hecho) if not x]
        return bytes(data)

    def convertir(self, n):
        """Contenido LE del archivo n. Todo archivo cae en un caso; fs_avisos() delata los desconocidos."""
        be = self.be[n]
        if n in CRUDOS or not be:
            return be
        if n == 'level/ogeo':
            return self.ogeo()
        self.abrir(n)
        if n in UNIFORMES or n.endswith(('/pvsd', '/gsrf', '/pnts')):
            return self.leer(1, 0, len(be))
        if n == 'level/toff':
            return b''.join(self.leer(0, o, 4) for o in range(0, len(be), 4))
        if n == 'level/text':
            data = bytearray(be)
            toff = struct.unpack(f'>{len(self.be["level/toff"]) // 4}I', self.be['level/toff'])
            for a, b in zip(toff, toff[1:]):
                k = min(0x4c, b - a)
                data[a:a + k] = self.leer(1, a, 0x4c)[:k]
            return bytes(data)
        if n.startswith('txt_'):
            data = bytearray(be)
            data[:12] = self.leer(0, 0, 12)
            nseg = u('H', data)[0]
            off = struct.unpack_from(f'>{nseg + 1}I', be, 4)
            assert nseg == 1 and off[1] == len(be)  # la cabecera de 12 bytes cubre los dos desplazamientos
            data[off[0]:off[1]] = self.leer(0, off[0], off[1] - off[0])
            return bytes(data)
        return self.recurso(n)


def omods(olst, omod):
    """Cabeceras omod del nivel (LE): lo que usan mesh_omod_record_build y mesh_vertex_slot_alloc."""
    for o in tabla('H', olst):
        f, nv, voff, size, lo, hi, ilo, ihi, isize = u('H10x8H', omod, o)
        yield dict(at=o, flags=f, partes=f & 0x3f, nverts=nv, voff=voff, bytes=size,
                   off=((hi << 16 | lo) & 0x3fffff) * 2, coll=ihi << 16 | ilo, collsize=isize,
                   crudas=[u('H', omod, o + 0x22 + e * 0x16)[0] >> 15 for e in range(f & 0x3f)])


def crear(rom, salida):
    conv = Conversor(rom, salida)
    toc, img = bytearray(rom.toc), bytearray(TOC + len(rom.toc))
    lineas = []
    comunes = [n for n in rom.names() if not n.startswith('level/l')]
    grupos = [comunes] + [[n for n in rom.names() if n.startswith(pre)] for pre in NIVELES]
    for g, grupo in enumerate(grupos):
        img += bytes(-len(img) % (2048 if g else 32))
        for n in grupo:
            data = conv.convertir(n)
            assert len(data) == rom.files[n].raw, n
            nodo = conv.nodo[n] * 32
            img += bytes(-len(img) % 32)
            campo = 0xffffffff
            if conv.guardado[n] != campo:
                data = zlib.compress(data, 9) + bytes(10)  # en la ROM el campo tambien cuenta 10 de mas
                campo = len(data)
            struct.pack_into('>III', toc, nodo, len(img), rom.files[n].raw, campo)
            lineas.append(f'{n:32} {len(img):08x} {rom.files[n].raw:8} {len(data):8}')
            img += data
    if conv.c.fs_avisos():
        sys.exit('hay archivos que pc_asset_endian.c no sabe convertir')
    img += bytes(-len(img) % 2048)
    raiz, cab, toc = conv.montar(bytes(toc), TOC)
    img[:8], img[RAIZ:TOC], img[TOC:TOC + len(toc)] = cab, raiz, toc
    (salida / 'CART.BIN').write_bytes(img)
    (salida / 'CART.TXT').write_text('\n'.join(['# nombre, desplazamiento (hex), tamano, guardado'] + lineas) + '\n')


# ---------------------------------------------------------------- comprobacion

class Imagen:
    """Lee CART.BIN solo con lo que dice CART.BIN, en little-endian."""
    def __init__(self, path):
        self.data = path.read_bytes()
        off, size = u('II', self.data)
        nombre, estado, blob = u('24sII', self.data, RAIZ)
        assert (nombre.rstrip(b'\0'), estado, blob, size >> 31) == (b'data', 0, 0, 1), 'tabla raiz'
        self.files = {}
        self._walk(off, off + (size & 0x7fffffff), '')

    def _walk(self, pos, end, path):
        while pos < end:
            off, raw, stored, flags, _, size, nombre = u('IIIBBH16s', self.data, pos)
            n = path + nombre.split(b'\0')[0].decode()
            if flags & 0x80:
                self._walk(pos + 32, pos + size, n + '/')
                pos += size
            else:
                self.files[n] = off, raw, stored
                pos += 32

    def read(self, n):
        off, raw, stored = self.files[n]
        data = self.data[off:off + (raw if stored == 0xffffffff else stored)]
        data = data if stored == 0xffffffff else zlib.decompress(data)
        assert len(data) == raw, n
        return data


def comprobar(rom, salida):
    img, conv = Imagen(salida / 'CART.BIN'), Conversor(rom, salida)
    fallos = []

    def ok(cond, *que):
        if not cond:
            fallos.append(' '.join(map(str, que)))

    # 1. Estructura y contenido de cada archivo
    ok(list(img.files) == rom.names(), 'TOC: faltan o sobran archivos')
    f = {n: img.read(n) for n in img.files}
    orden = sorted((off, raw if st == 0xffffffff else st, n) for n, (off, raw, st) in img.files.items())
    for (a, la, n), (b, _, m) in zip(orden, orden[1:]):
        ok(a + la <= b, n, 'se solapa con', m)
    ok(orden[-1][0] + orden[-1][1] <= len(img.data) and orden[0][0] >= TOC + len(rom.toc), 'archivos fuera de la imagen')
    grupo = [n[:10] if n.startswith('level/l') else '' for _, _, n in orden]
    ok(grupo == sorted(grupo), 'orden fisico')
    for i, (off, _, n) in enumerate(orden):
        ok(off % 32 == 0 and (off % 2048 == 0 or not grupo[i] or grupo[i] == grupo[i - 1]), n, 'mal alineado')
        ok((img.files[n][2] == 0xffffffff) == (conv.guardado[n] == 0xffffffff),
           n, 'cambia de comprimido a sin comprimir o al reves')
        ok(f[n] == conv.convertir(n), n, 'no es la conversion del original')
    sin_uso = set(conv.ogeo_sin_uso)
    for i in sin_uso:  # solo relleno a u16 tras los registros de tamano impar
        ok(i % 2 and i - 1 not in sin_uso and i + 1 not in sin_uso, 'level/ogeo', hex(i), 'sin dueno y no es relleno')
    ok(conv.c.fs_avisos() == 0, 'archivos sin conversion conocida:', conv.c.fs_avisos())

    # 2. Lecturas del juego en los archivos paginados: gancho sobre la ROM == trozo de la imagen
    lecturas = 0

    def lee(n, bloque, off, size, util=None):
        nonlocal lecturas
        lecturas += 1
        dentro = 0 <= off and off + (util or size) <= len(f[n])
        ok(dentro, n, hex(off), size, 'fuera del archivo')
        if dentro and size:
            conv.abrir(n)
            k = util or size
            ok(conv.leer(bloque, off, size)[:k] == f[n][off:off + k], n, hex(off), size, 'lectura distinta')

    toff = tabla('I', f['level/toff'])
    ok(toff[-1] == len(f['level/text']) and list(toff) == sorted(toff), 'level/toff')
    for i, (a, b) in enumerate(zip(toff, toff[1:])):
        lee('level/text', 1, a, 0x4c, min(0x4c, b - a))
        w0, w1 = u('II', f['level/text'], a)
        fmt = w0 >> 15 & 7
        cab = (0x48 if w0 & 0x200 or w1 & 0x10 else 0x38) if fmt == 0 else 8  # paged_tex_record_load
        ok(fmt <= 5, 'level/text', i, 'formato', fmt)
        if w1 & 0x100:
            lz = u('H', f['level/text'], a + cab + 2)[0]
            ok(cab + 4 + lz <= b - a < cab + 4 + lz + 8, 'level/text', i, 'tamano comprimido', lz, b - a - cab)
            lee('level/text', 0, a + cab + 4, lz + 3 & 0xfffc)
        else:
            lee('level/text', 0, a + cab, b - a - cab)

    tpld = tabla('H', f['level/tpld'])
    for i, (off, size) in enumerate(zip(tpld[::2], tpld[1::2])):
        lee('level/tmpl', 1, off, size + 1 & ~1)
        lz = f['level/tmpl'][off:off + size]
        ok(int.from_bytes(lz[:3], 'big') == 0x1fc, 'level/tmpl', i, 'no mide un SithThing')
        cosa = ctypes.create_string_buffer(0x1fc)
        conv.c.fs_plantilla(lz + bytes(8), cosa)
        ver_cosa(ok, f'level/tmpl {i}', cosa.raw)

    # 3. Sentido de cada nivel
    registros = {}
    for pre in NIVELES:
        ver_nivel(ok, lee, conv, pre, f, registros, len(toff) - 1, len(tpld) // 2)
    compartidos = sum(len(v[1]) > 1 for v in registros.values())
    print(f'{len(f)} archivos, {lecturas} lecturas del juego comparadas, {len(registros)} registros de ogeo '
          f'({compartidos} en varios niveles), {len(conv.ogeo_sin_uso)} bytes de ogeo sin dueno')
    tam = lambda pre: [sum(x) for x in zip(*((r if s == 0xffffffff else s, r) for n, (_, r, s) in img.files.items()
                                            if (n[:10] if n.startswith('level/l') else '') == pre))]
    for pre in [''] + NIVELES:
        print('{:10} guardado {:9} real {:9}'.format(pre or 'comunes', *tam(pre)))
    print(f'imagen {len(img.data)} bytes')
    for x in fallos[:40]:
        print('FALLO', x)
    print(f'{len(fallos)} fallos' if fallos else 'todo bien')
    return 1 if fallos else 0


def flotantes(ok, que, data, off, n, tope=1e6):
    for i, x in enumerate(u(f'{n}f', data, off)):
        ok(math.isfinite(x) and (x == 0 or 1e-12 < abs(x) < tope), que, f'float +{off + i * 4:#x} = {x}')


def ver_cosa(ok, que, t):
    ok(t[4] <= 15, que, 'tipo', t[4])
    flotantes(ok, que, t, 0x40, 3)    # giro; la matriz que sigue se calcula al cargar (en la ROM trae basura)
    flotantes(ok, que, t, 0x70, 3)    # posicion
    flotantes(ok, que, t, 0x174, 3)


def ver_nivel(ok, lee, conv, pre, f, registros, ntex, ntpl):
    r = {n[len(pre):]: d for n, d in f.items() if n.startswith(pre)}
    w = r['wrld']
    c = lambda off: u('H', w, off)[0]
    nvert, nnorm, nsurf, nidx = u('4I', w)
    nport, nplst, nsect, ntrlc, nmod, nktrk, npupp, nthng = u('8H', w, 0x10)
    flotantes(ok, pre + 'wrld', w, 0x3c, 4)

    # Cuentas de wrld contra tamanos
    for n, cuenta, paso in (
            ('vert', nvert, 6), ('norm', nnorm, 6), ('gsrf', nsurf, 4), ('esrf', nsurf, 8), ('pnts', nidx * 4, 2),
            ('plst', nplst, 4), ('sect', nsect, 64), ('pvsl', nsect + 1, 2), ('trlc', ntrlc, 2), ('olst', nmod, 2),
            ('ktrk', nktrk, 56), ('pupp', npupp, 35), ('thng', nthng, 0x1fc), ('pthg', c(0x20), 60),
            ('vthg', c(0x22), 14), ('cogo', c(0x26), 2), ('aicl', c(0x28), 0xd30), ('aimf', c(0x2a) * 3, 4),
            ('sndc', c(0x2c), 0x11c), ('kthg', c(0x30), 2), ('sprt', c(0x34), 28), ('cp2s', c(0x10e), 4)):
        ok(len(r[n]) == cuenta * paso, pre + n, len(r[n]), '!=', cuenta, '*', paso)

    # Registros de largo variable: el recorrido termina justo y las tablas de indices apuntan a sus inicios
    def recorre(n, largo):
        pos, ini = 0, []
        while pos < len(r[n]):
            ini.append(pos)
            pos += largo(r[n], pos)
        ok(pos == len(r[n]), pre + n, 'no cierra')
        return ini

    def largo_port(d, p):
        q = p + 6
        if d[p]:
            while not u('H', d, q)[0] & 0x8000:
                q += 2
            q += 2
        return q - p
    port = recorre('port', largo_port)
    ok(len(port) == nport, pre + 'port', len(port), nport)
    snde = set(recorre('snde', lambda d, p: 6 + d[p + 1] * 2))
    for i in range(c(0x2c)):
        for x in u('141H', r['sndc'], i * 0x11c):
            ok(x == 0xffff or x * 2 in snde, pre + 'sndc', i, x)
    cgsc = recorre('cgsc', lambda d, p: 8 + d[p + 6] * 4)
    cogp = recorre('cogp', lambda d, p: 0x60 + (d[p + 1] + 3 & ~3) + d[p + 1] * 4)
    ok(list(tabla('H', r['cgso'])) == cgsc, pre + 'cgso')
    ok(list(tabla('H', r['cogo'])) == cogp, pre + 'cogo')
    for p in cogp:
        ok(u('H', r['cogp'], p + 2)[0] < len(cgsc), pre + 'cogp', hex(p), 'script')
    for p in cgsc:
        off, pal = u('IH', r['cgsc'], p)
        ok(off % 4 == 0, pre + 'cgsc', hex(p), 'desalineado')
        for q in range(0, pal * 4, 0x80):  # tile_slot_acquire_refcount
            lee('level/cogs', 1, off + q, min(0x80, pal * 4 - q))

    # Salas
    pnts, vert, pvsl = r['pnts'], r['vert'], tabla('H', r['pvsl'])
    ok(list(pvsl) == sorted(pvsl) and pvsl[-1] * 2 == len(r['pvsd']), pre + 'pvsl')
    for i in range(nsect):
        s = f'{pre}sect {i}'
        base, = u('H', r['sect'], i * 64 + 2)
        n = r['sect'][i * 64 + 4]
        vbase, = u('H', r['sect'], i * 64 + 0x0e)
        lo, hi = u('HH', r['sect'], i * 64 + 0x12)
        off, cuenta = lo | (hi & 0x8000) << 1, hi & 0x1fff
        ok(base + n <= nsurf, s, 'superficies', base, n)
        if n:
            lee(pre + 'gsrf', 0, base * 4, n * 4)
        if n and cuenta:  # mesh_entry_vertex_load y sized_ctx
            lee(pre + 'pnts', 0, off * 2, cuenta * 2)
            lee(pre + 'pnts', 1, off * 2, cuenta * 2)
            lee(pre + 'pnts', 0, (nidx + off * 3) * 2, cuenta * 6)
            tope = max(x & 0x7fff for x in u(f'{cuenta}H', pnts, off * 2))
            ok(vbase + tope < nvert, s, 'vertice', vbase, tope, nvert)
        a, b = pvsl[i] * 2, pvsl[i + 1] * 2  # rle_zero_fill_writer
        if b > a:
            lee(pre + 'pvsd', 1, a, b - a)
        out = 0
        while a < b and out < nsect + 7 >> 3:
            ctl = r['pvsd'][a]
            a += 1 if ctl < 128 else ctl - 126
            out += ctl + 3 if ctl < 128 else ctl - 127
        ok(out >= nsect + 7 >> 3 and b - a in (0, 1), s, 'pvsd', out, b - a)
    for x in tabla('I', r['plst']):
        ok(x & 0xffff < len(r['port']), pre + 'plst', hex(x))
    for x in tabla('H', r['trlc']):
        ok(x < ntex, pre + 'trlc', x)

    # Objetos
    for i in range(nthng):
        t = r['thng'][i * 0x1fc:][:0x1fc]
        ver_cosa(ok, f'{pre}thng {i}', t)
        ok(t[4] == 0 or u('I', t, 0x24)[0] < nsect, pre + 'thng', i, 'sala', u('I', t, 0x24)[0])
    for x in tabla('H', r['kthg']):
        ok(x < nthng, pre + 'kthg', x)
    for i in range(c(0x22)):
        ok(u('H', r['vthg'], i * 14 + 12)[0] < nsect, pre + 'vthg', i, 'sala')
    for i in range(c(0x20)):
        flotantes(ok, f'{pre}pthg {i}', r['pthg'], i * 60, 6)
    for i in range(c(0x34)):
        flotantes(ok, f'{pre}sprt {i}', r['sprt'], i * 28 + 8, 5)
    for i in range(c(0x28)):
        flotantes(ok, f'{pre}aicl {i}', r['aicl'], i * 0xd30 + 8, 9)
    for n in ('path', 'aimf'):
        flotantes(ok, pre + n, r[n], 0, len(r[n]) // 4)
    for x in tabla('h', r['tmpm']):
        ok(-1 <= x < ntpl, pre + 'tmpm', x)
    for x in tabla('h', r['kmap']):
        ok(-1 <= x < nktrk, pre + 'kmap', x)

    # Animaciones: paged_file_cache_load
    for i in range(nktrk):
        k = r['ktrk'][i * 56:][:56]
        pal, (ini,), (size,) = k[1], u('H', k, 0x14), u('H', k, 0x32)
        lee('level/koff', 1, ini * 4, pal * 4)
        lee('level/keys', 1, u('I', f['level/koff'], ini * 4)[0] * 6, size)

    # Modelos: mesh_omod_record_build y mesh_vertex_slot_alloc
    conv.nivel(pre)
    ogeo, coll = f['level/ogeo'], f['level/coll']
    for i, h in enumerate(omods(r['olst'], r['omod'])):
        s = f'{pre}omod {i}'
        ok(h['at'] + 0x22 + h['partes'] * 0x16 <= len(r['omod']) and h['partes'], s, 'fuera de omod')
        if not h['bytes']:
            continue
        # Todo lo que decide la conversion tiene que coincidir entre niveles
        clave = h['bytes'], h['flags'] & 0xff, h['nverts'], h['voff'], h['crudas']
        antes, usan = registros.setdefault(h['off'], (clave, set()))
        ok(antes == clave, s, 'el mismo registro de ogeo con otra forma:', clave, antes)
        usan.add(pre)
        lee('level/ogeo', 0, h['off'], h['bytes'])
        ok(h['voff'] + h['nverts'] * 6 <= h['bytes'], s, 'vertices fuera')
        vsize = h['bytes'] - h['voff'] + 1 & 0xfffe
        lee('level/ogeo', 1, h['off'] + h['voff'], vsize, h['bytes'] - h['voff'])
        # Secciones de poligonos: terminan antes de los vertices y sus indices existen
        pos, paso = h['off'], 6 if not h['flags'] & 0xc0 else 8
        for e, cruda in enumerate(h['crudas']):
            if cruda:
                continue
            _, npol, lz = u('3H', ogeo, pos)
            d, q = ogeo, pos + 6
            pos += 6 + lz
            if lz:
                d, q = lz_abre(ogeo[q:q + lz]), 0
            for _ in range(npol):
                ok(q + 4 <= len(d), s, e, 'poligonos fuera')
                nv = u('I', d, q)[0] >> 27
                ok(3 <= nv, s, e, 'poligono de', nv)
                ok(q + 4 + nv * paso <= len(d), s, e, 'poligono cortado')
                xs = u(f'{nv * paso // 2}H', d, q + 4)
                norm = xs[3::4] if h['flags'] & 0x40 else [u('I', d, q)[0] >> 15 & 0x7ff]
                ok(max(x & 0x7fff for x in xs[::paso // 2]) < h['nverts'], s, e, 'indice de vertice')
                ok(h['voff'] + h['nverts'] * 6 + max(norm) * 3 + 3 <= h['bytes'], s, e, 'indice de normal')
                q += 4 + nv * paso
            if lz:
                ok(len(d) - q in (0, 1), s, e, 'LZ sobra', len(d) - q)
            else:
                pos = q
        ok(pos <= h['off'] + h['voff'], s, 'poligonos sobre los vertices')
        # Choque: tiras de indices con marcas 0xffff, una por parte
        if h['collsize']:
            lee('level/coll', 1, h['coll'], h['collsize'])
            q, fin, partes = h['coll'], h['coll'] + h['collsize'], 0
            while q < fin and partes < h['partes']:
                x, = u('H', coll, q)
                q += 2
                if x == 0xffff:
                    partes += 1
                    continue
                x, = u('H', coll, q)
                n, modo = x & 0x1f, x >> 5 & 3
                q += 2 + 2 * (n + 3 >> 2, n + 1 >> 1, n, 0)[modo]
            ok(partes == h['partes'] and q <= fin, s, 'coll no cierra', partes, h['partes'], fin - q)


def lz_abre(d):
    """codec_backref_decompress; el contenido son u16 BE, que se devuelven en LE como hace el gancho."""
    fin, m16, p, o = int.from_bytes(d[:3], 'big'), d[3], 4, bytearray()
    while len(o) < fin:
        x = d[p]
        if x < 0x80:
            o += d[p + 1:p + x + 2]
            p += x + 2
            continue
        if m16:
            off, n, p = d[p + 1] << 8 | d[p + 2], (x & 0x7f) + 4, p + 3
        else:
            off, n, p = d[p + 1] | (x & 7) << 8, (x >> 3 & 15) + 3, p + 2
        for _ in range(n):
            o.append(o[-off - 1])
    o = o[:fin & ~1]
    o[::2], o[1::2] = o[1::2], o[::2]
    return bytes(o)


if __name__ == '__main__':
    args = [a for a in sys.argv[1:] if a != '--check']
    if len(args) != 2:
        sys.exit(__doc__)
    rom, salida = n64fs.Rom(args[0]), pathlib.Path(args[1])
    salida.mkdir(parents=True, exist_ok=True)
    if '--check' not in sys.argv or not (salida / 'CART.BIN').exists():
        crear(rom, salida)
    if '--check' in sys.argv:
        sys.exit(comprobar(rom, salida))
