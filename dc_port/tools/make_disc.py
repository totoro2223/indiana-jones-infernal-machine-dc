"""Ordena los datos convertidos en los archivos que van al disco, en el orden en que se leen.

    python make_disc.py <ijim_usa.z64> <build/data> <carpeta del disco> [--check]

COMMON.BIN  lo que queda siempre en RAM: se lee entero al arrancar
MENU.BIN    fondos y modelos de menu; se lee por tramos, segun la cabecera
Lnn.PAK     un nivel completo. Primero lo que no comparte con el nivel anterior: al avanzar en
            orden basta leer el principio, de un tiron; al cargar una partida se lee todo
SONGS.BIN   por cancion, su secuencia (ya descomprimida) y sus muestras seguidas
VOICE.BIN   voces, en streaming

COMMON y MENU: 'IJCM', cantidad y por tramo 3 x u32: posicion en CART.BIN (o 0x80000000 | n: 0 = TEX.DIR,
1 = SAMP.DIR, 2 = VOICE.DIR, 3 = SAMP.LVL, 4 = muestras comunes, 5 = SONGS.DIR, 6 = UI.DIR,
7 = principio de UI.BIN, el residente, 8 = resto de UI.BIN, en MENU, 9 = por nivel, posicion en CART.BIN y
bytes, 10 = muestras de los menus, en MENU), posicion, bytes. 7 y 4 cierran COMMON: el juego los pasa a VRAM y a la RAM del AICA y no los guarda.
PAK: 'IJPK', nivel, posicion en CART.BIN, bytes, posicion en el archivo, bytes a leer si se viene del nivel
anterior, 4 cantidades (muestras nuevas, texturas nuevas, texturas y muestras compartidas), 2 u32 en cero, y
los u16 con los ids en ese orden. Los datos van en el mismo orden; los tamanos salen de los .DIR.
SONGS.DIR: por cancion, u32 posicion en CART.BIN de la secuencia, posicion en SONGS.BIN, bytes de secuencia,
bytes en total. Todo en little-endian y alineado a 32; cada paquete empieza en sector."""
import os
import struct
import sys
import zlib

import convert_ui
import n64fs
from convert_tex import FREE_KB

LEVELS, SONGS, SECTOR = 17, 139, 2048
RAM_FREE = 11068 * 1024  # build.ps1 / prueba: lo que queda tras enlazar


def pad(data, n):
    return data + bytes(-len(data) % n)


class Source:
    def __init__(self, rom, data):
        get = lambda n: open(os.path.join(data, n), 'rb').read()
        self.rom = n64fs.Rom(rom)
        self.cart, self.tex, self.samp = get('CART.BIN'), get('TEX.BIN'), get('SAMP.BIN')
        self.voice = os.path.join(data, 'VOICE.BIN')
        self.dirs = [get(n) for n in ('TEX.DIR', 'SAMP.DIR', 'VOICE.DIR', 'SAMP.LVL')]
        # El relieve va pegado a su textura; TEX.DIR lleva en off (que en el disco no sirve) sus bits de formato y sus bytes.
        self.where = list(struct.iter_unpack('<8I', self.dirs[0][16:]))
        bump, bdir = get('BUMP.BIN'), list(struct.iter_unpack('<3I', get('BUMP.DIR')[16:]))
        self.bump, tdir = [bump[o:o + s] for o, s, _ in bdir], bytearray(self.dirs[0])
        for i, (_, size, pvr) in enumerate(bdir):
            if size and self.where[i][1]:
                assert size % 32 == 0
                struct.pack_into('<II', tdir, 16 + i * 32, pvr | size, (self.where[i][1] + 31 & ~31) + size)
            else:
                self.bump[i] = b''
                struct.pack_into('<I', tdir, 16 + i * 32, 0)
        self.dirs[0] = bytes(tdir)
        self.ui, self.uidir = get('UI.BIN'), get('UI.DIR')
        self.ui_resident = struct.unpack_from('<I', self.uidir, 12)[0]
        self.files, self.sizes = {}, {}
        for line in get('CART.TXT').decode().splitlines()[1:]:
            name, off, size, stored = line.split()
            self.files[name] = int(off, 16), int(stored)
            self.sizes[name] = int(size)
        lvl = self.dirs[3]
        groups = [struct.unpack_from('<HH', lvl, i * 4) for i in range(158)]
        ids = [list(struct.unpack_from(f'<{n}H', lvl, 158 * 4 + first * 2)) for first, n in groups]
        self.snd_common, self.snd_level, self.snd_menu, self.snd_song = ids[0], ids[1:1 + LEVELS], ids[1 + LEVELS], ids[2 + LEVELS:]
        assert len(self.snd_song) == SONGS
        self.tex_level = []
        for n in range(LEVELS):
            raw = self.rom.read(f'level/l{n:02}/trlc')
            self.tex_level.append(list(dict.fromkeys(struct.unpack(f'>{len(raw) // 2}H', raw))))

    def file(self, name):
        off, size = self.files[name]
        return self.cart[off:off + size]

    def song(self, name):
        data = self.file(name)
        return data if len(data) == self.sizes[name] else zlib.decompress(data)

    def texture(self, i):
        off, size = self.where[i][:2]
        return pad(self.tex[off:off + size], 32) + self.bump[i]

    def tex_size(self, i):
        return struct.unpack_from('<I', self.dirs[0], 16 + i * 32 + 4)[0]

    def sample(self, i):
        off, size = struct.unpack_from('<II', self.dirs[1], 4 + i * 32 + 4)
        return pad(self.samp[off:off + size], 32)

    def level_range(self, n):
        mine = [v for k, v in self.files.items() if k.startswith(f'level/l{n:02}/')]
        lo = min(o for o, _ in mine)
        return lo, max(o + s for o, s in mine) - lo

    def common_names(self):
        """Lo que el juego lee a trozos en plena partida, mas lo pequeno que piden todos."""
        play = {'backdrop/' + n for n in [*convert_ui.ICONS, *convert_ui.PAIRS, *convert_ui.PAIRS.values(), *convert_ui.AQUA]}
        return [n for n in self.files if n.startswith(('fonts/', 'sky/', 'txt_', 'gamesave')) or n in play or
                n.startswith('level/') and n.count('/') == 1 and n != 'level/text' or
                n in ('sound/pool', 'sound/proj', 'sound/sdir')]

    def photos(self):
        """Los JPEG: nadie los lee, f5jpeg.c saca sus texturas de UI.BIN (patches/10_dc_gfx.patch)."""
        n, _, _, images = struct.unpack_from('<4I', self.uidir, 4)
        keys = {k for m in struct.iter_unpack('<2I6HI', self.uidir[32 + n * 32:][:images * 24]) for k in m[:2]}
        names = {n for n in self.files if n.startswith('backdrop/') and b'\xff\xd8\xff' in self.file(n)[:32]}
        assert all(self.files[n][0] in keys for n in names)
        return names

    def menu_names(self):
        skip = self.photos().union(self.common_names())
        return [n for n in self.files if n.startswith(('backdrop/', 'vrml/')) and n not in skip]

    def ui_vram(self, n):
        """Texturas de interfaz que pueden estar a la vez en un nivel: todo lo residente menos los otros cielos
        (y el agua entera, que no esta en todos)."""
        # Tabla del juego: cielo de cada nivel
        sky = {0: 1, 1: 2, 2: 4, 3: 4, **{i: 3 for i in range(4, 10)}, 11: 0, 13: 0, 16: 1}
        mine = self.files[f'sky/{sky[n]:02}/sky_HMT'][0] if n in sky else None
        others = {v[0] for k, v in self.files.items() if k.startswith('sky/')} - {mine}
        entries = struct.iter_unpack('<4I4H2I', self.uidir[32:32 + 32 * struct.unpack_from('<I', self.uidir, 4)[0]])
        return sum(e[1] for e in entries if e[0] < self.ui_resident and e[8] not in others)


def split_level(src, n):
    prev_t = set(src.tex_level[n - 1]) if n else set()
    prev_s = set(src.snd_level[n - 1]) if n else set()
    tex, snd = src.tex_level[n], src.snd_level[n]
    return ([i for i in snd if i not in prev_s], [i for i in tex if i not in prev_t],
            [i for i in tex if i in prev_t], [i for i in snd if i in prev_s])


def make_pak(src, n):
    parts = split_level(src, n)
    ids = [i for p in parts for i in p]
    head = pad(bytes(48 + 2 * len(ids)), 32)
    lo, size = src.level_range(n)
    body = pad(src.cart[lo:lo + size], 32)
    ends = []
    for get, part in zip((src.sample, src.texture, src.texture, src.sample), parts):
        body += b''.join(get(i) for i in part)
        ends.append(len(head) + len(body))
    fields = struct.pack('<4s11I', b'IJPK', n, lo, size, len(head), ends[1], *map(len, parts), 0, 0)
    return pad(fields + struct.pack(f'<{len(ids)}H', *ids), 32) + body, ends[1]


def make_bundle(items):
    head = pad(bytes(8 + 12 * len(items)), 32)
    table, body = b'', b''
    for key, data in items:
        table += struct.pack('<III', key, len(head) + len(body), len(data))
        body += pad(data, 32)
    return pad(b'IJCM' + struct.pack('<I', len(items)) + table, 32) + body


def make_songs(src):
    names = {int(k[8:]): k for k in src.files if k.startswith('sound/s_')}
    out, index = [], b''
    pos = 0
    for n in range(SONGS):
        seq = src.song(names[n]) if n in names else b''
        data = pad(seq, 32) + b''.join(src.sample(i) for i in src.snd_song[n] if i not in src.snd_common)
        index += struct.pack('<4I', src.files[names[n]][0] if n in names else 0, pos, len(seq), len(data))
        out.append(pad(data, SECTOR))
        pos += len(out[-1])
    return b''.join(out), index


def build(src, out):
    os.makedirs(out, exist_ok=True)
    def save(name, data):
        with open(os.path.join(out, name), 'wb') as f:
            f.write(data)
        return len(data)
    songs, index = make_songs(src)
    cart = lambda names: [(src.files[n][0], src.file(n)) for n in names]
    extra = src.dirs + [b''.join(src.sample(i) for i in src.snd_common), index, src.uidir, src.ui[:src.ui_resident],
                        None, b''.join(struct.pack('<II', *src.level_range(n)) for n in range(LEVELS))]
    toc = [(0, src.cart[:min(o for o, _ in src.files.values())])]
    common = save('COMMON.BIN', make_bundle(toc + cart(src.common_names()) +
                                            [(0x80000000 | i, extra[i]) for i in (0, 1, 2, 3, 5, 6, 9, 7, 4)]))
    save('MENU.BIN', make_bundle(cart(src.menu_names()) + [(0x8000000a, b''.join(src.sample(i) for i in src.snd_menu)),
                                                             (0x80000008, src.ui[src.ui_resident:])]))
    save('SONGS.BIN', songs)
    save('VOICE.BIN', open(src.voice, 'rb').read())
    # Orden fisico: arranque, menus, niveles en orden de juego, y en medio lo que se lee durante la partida.
    order = ['1ST_READ.BIN', 'COMMON.BIN', 'MENU.BIN'] + [f'L{n:02}.PAK' for n in range(9)]
    order += ['SONGS.BIN', 'VOICE.BIN'] + [f'L{n:02}.PAK' for n in range(9, LEVELS)]
    with open(os.path.join(os.path.dirname(os.path.abspath(out)), 'disc.sort'), 'w', newline='\n') as f:
        f.writelines(f'{os.path.basename(out)}/{n} {1000 - i}\n' for i, n in enumerate(order))

    resident = common - len(extra[4]) - len(extra[7])  # se van a la RAM del AICA y a VRAM
    free = RAM_FREE - resident
    print(f'COMMON {common / 1024:.0f} KB; en RAM {resident / 1024:.0f} KB; quedan {free / 1024:.0f} KB')
    print('nivel  paquete  desde el anterior  RAM del nivel actual  libre con el siguiente adelantado  VRAM libre (KB)')
    live = [sum(src.files[f'level/l{n:02}/{k}'][1] for k in ('gsrf', 'pnts', 'pvsd')) for n in range(LEVELS)]
    worst = free
    vram = []
    for n in range(LEVELS):
        pak, prefix = make_pak(src, n)
        save(f'L{n:02}.PAK', pak)
        left = free - live[n - 1 if n else 0] - prefix
        worst = min(worst, left)
        vram.append(FREE_KB - (sum(map(src.tex_size, src.tex_level[n])) + src.ui_vram(n)) / 1024)
        print(f'{n:5} {len(pak) / 1024:8.0f} {prefix / 1024:18.0f} {live[n] / 1024:21.0f} {left / 1024:10.0f} {vram[-1]:33.0f}')
    print(f'peor caso: {worst / 1024:.0f} KB libres con el nivel siguiente entero en RAM; {min(vram):.0f} KB de VRAM')
    return min(worst, min(vram))


def check(src, out):
    """Relee los archivos escritos solo con lo que dice su cabecera y compara con el origen."""
    get = lambda n: open(os.path.join(out, n), 'rb').read()
    seen = {}
    for name in ('COMMON.BIN', 'MENU.BIN'):
        data = get(name)
        assert data[:4] == b'IJCM'
        for i in range(struct.unpack_from('<I', data, 4)[0]):
            key, off, size = struct.unpack_from('<III', data, 8 + i * 12)
            assert off % 32 == 0 and off + size <= len(data)
            assert key not in seen
            seen[key] = data[off:off + size]
    for n in src.common_names() + src.menu_names():
        assert seen[src.files[n][0]] == src.file(n), n
    assert [seen[0x80000000 | i] for i in range(4)] == src.dirs
    assert seen[0] == src.cart[:len(seen[0])]
    assert (seen[0x80000006], seen[0x80000007] + seen[0x80000008]) == (src.uidir, src.ui)
    assert seen[0x8000000a] == b''.join(src.sample(i) for i in src.snd_menu)
    songs, index = get('SONGS.BIN'), seen[0x80000005]
    covered = set(src.common_names() + src.menu_names())
    where = {src.files[k][0]: k for k in src.files if k.startswith('sound/s_')}
    for n in range(SONGS):
        cart, off, seq, total = struct.unpack_from('<4I', index, n * 16)
        assert off % SECTOR == 0
        if seq:
            covered.add(where[cart])
            name = where[cart]
            assert seq == src.sizes[name] and songs[off:off + seq] == src.song(name)
            assert struct.unpack_from('<5I', songs, off) == struct.unpack_from('>5I', src.rom.read(name)), name
        pos = off + (seq + 31 & ~31)
        for i in src.snd_song[n]:
            if i not in src.snd_common:
                s = src.sample(i)
                assert songs[pos:pos + len(s)] == s
                pos += len(s)
        assert pos == off + total
    for n in range(LEVELS):
        pak = get(f'L{n:02}.PAK')
        magic, lvl, cart, size, pos, prefix, *count = struct.unpack_from('<4s9I', pak)
        assert (magic, lvl) == (b'IJPK', n) and (cart, size) == struct.unpack_from('<II', seen[0x80000009], n * 8)
        assert pak[pos:pos + size] == src.cart[cart:cart + size]
        for name, (o, s) in src.files.items():
            if name.startswith(f'level/l{n:02}/'):
                assert cart <= o and o + s <= cart + size
                covered.add(name)
        ids = struct.unpack_from(f'<{sum(count)}H', pak, 48)
        pos += size + 31 & ~31
        groups, at = [], 0
        for k, c in enumerate(count):
            groups.append(ids[at:at + c])
            at += c
            for i in groups[-1]:
                want = (src.sample if k in (0, 3) else src.texture)(i)
                assert pos % 32 == 0 and pak[pos:pos + len(want)] == want
                pos += len(want)
            assert k != 1 or pos == prefix
        assert pos == len(pak)
        assert set(groups[1]) | set(groups[2]) == set(src.tex_level[n])
        assert set(groups[0]) | set(groups[3]) | set(src.snd_common) >= set(src.snd_level[n])
        if n:  # lo que se salta al venir del nivel anterior tiene que estar alli
            assert set(groups[2]) <= set(src.tex_level[n - 1]) and set(groups[3]) <= set(src.snd_level[n - 1])
    rest = set(src.files) - covered - src.photos() - {'level/text', 'sound/samp', 'mort'}
    assert not rest, f'archivos sin sitio en el disco: {sorted(rest)}'
    print(f'disco: {len(covered)} archivos de la ROM, {LEVELS} niveles y {SONGS} canciones releidos sin diferencias')


if __name__ == '__main__':
    source = Source(sys.argv[1], sys.argv[2])
    if '--check' not in sys.argv:
        if build(source, sys.argv[3]) < 0:
            sys.exit('un nivel no cabe en RAM o en VRAM')
    check(source, sys.argv[3])
