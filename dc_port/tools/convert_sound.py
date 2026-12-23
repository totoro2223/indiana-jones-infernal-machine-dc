"""Convierte el sonido de la ROM (MusyX) para el AICA y calcula la RAM de sonido que pide cada nivel.

    python convert_sound.py <ijim_usa.z64> <carpeta> [--check]

SAMP.BIN / SAMP.DIR    muestras; el indice es el id de sdir. Detras van las variantes: copias que empiezan a mitad, para las
                       macros que arrancan asi una muestra (el AICA no puede entrar a mitad de un ADPCM)
VOICE.BIN / VOICE.DIR  voces de `mort`; el indice es el id que recibe sndStreamAlloc, a 11.000 Hz
SAMP.LVL               muestras que hay que tener en RAM por grupo: efectos comunes, efectos de los niveles 0-16,
                       efectos de los menus y canciones 0-138

Todo en little-endian. Los .DIR: u32 cantidad y, por entrada, 8 x u32 (muestras) o 2 x u32 (voces):
    muestra: id | formato << 16 | nota base << 24, posicion, bytes, muestras, Hz, inicio del bucle, fin del
             bucle (0 = sin bucle), muestra de la N64 en la que empieza (0 salvo en las variantes)
    voz:     posicion (multiplo de 2048), muestras
SAMP.LVL: 158 x (u16 primero, u16 cantidad) y detras los u16 con los ids, variantes incluidas. Los niveles y los menus no repiten los
comunes; las canciones van completas, asi que hay que quitar lo que ya este cargado.
El formato es el campo PCMS del AICA (2 = ADPCM de Yamaha, 4 bits, nibble bajo primero).

La decodificacion de voces usa el C del juego; necesita gcc (DreamSDK) y numpy."""
import collections
import os
import re
import struct
import subprocess
import sys
import tempfile

import numpy as np

import n64fs

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
GCC = os.environ.get('HOST_GCC', 'D:/DreamSDK/mingw64/bin/gcc.exe')
LEVELS = 17
VOICE_RATE = 11000  # todas las llamadas a sndStreamAlloc pasan 0x2AF8; la cabecera de 16 clips dice otra cosa
MAX_LEN = 65504     # el AICA cuenta las muestras de un canal con 16 bits
UNROLL = 64         # muestras de margen antes de un bucle, ver aica_ready
AICA_FREE = 0x200000 - 32 - 2 * 4096  # sin driver de ARM; menos el doble bufer de las dos voces
MIN_SNR = 10.0      # dB, por muestra y por voz
MAIN_DATA = 0x45800 - 0x40044c00  # .main.data: direccion -> sitio en la ROM
COG_VERBS, SONG_GROUPS = 0x4004a820, 0x40048de0
U = struct.unpack_from

# Ids que el codigo del juego pide directamente. Los de sithSoundMixer_PlaySound* llevan sumado 1 y el tipo en
# los bits 10-11 (0 efecto, 1 cancion, 2 voz); los de sndFXStartEx son el efecto tal cual.
GAME_IDS = [0x101, 0x2f8, 0x2f9, 0x2f4, 0x2f5, 0x138, 0x137, 0x6e, 0x113, 0x114, 0x115, 0x116, 0x117, 0x2e8, 0x2eb,
            0x11e, 0x13d, 0x17, 0x1d, 0x11f, 0x120, 0x121,  # particulas, armas, golpes, superficies
            0x16b, 0x16c, 0x16d, 0x16e, 0x16f, 0x170, 0xec, 0xed, 0x2f6, 0x2fb, 0x218,  # HUD y pausa
            0x472, 0x416]
GAME_FX = [0x1be, 0x1aa, 0x1f0, 0x1f1, 0x1f2, 0x1f3]  # opciones, tambien en pausa
MENU_FX = [0x2f2, 0x2f6, 0x137, 0x2f5, 0x16a, 0x16c, 0x16e, 0xec, 0x2c6, 0x102]
MENU_SONGS = [0, 1, 2, 0x80, 0x81, 0x82, 0x84, 0x85]


# --- quien usa que ---------------------------------------------------------------------------------------------

class MusyX:
    """Efecto o cancion -> muestras, siguiendo proj, pool y las canciones como hace el motor."""

    def __init__(self, rom):
        self.rom, self.proj, pool = rom, rom.read('sound/proj'), rom.read('sound/pool')
        self.count = len(rom.read('sound/sdir')) // 28
        self.pool = {}  # id con su tipo -> datos
        for off, kind in zip(U('>4I', pool), (0, None, 0x4000, 0x8000)):
            while kind is not None and U('>I', pool, off)[0] != 0xffffffff:
                size, ident = U('>IH', pool, off)
                self.pool[ident & 0x3fff | kind] = pool[off + 8:off + size]
                off += size
        self.groups, off = {}, 0
        while U('>I', self.proj, off)[0] != 0xffffffff:
            size, ident = U('>IH', self.proj, off)
            self.groups[ident] = off
            off = size
        starts = {(a >> 8 & 0xffff, a >> 24, b) for ident, data in self.pool.items() if not ident & 0xc000
                  for a, b in struct.iter_unpack('>II', data) if a & 0x7f == 0x10 and b}
        self.variants = sorted({(s, off) for s, mode, x in starts for off in self.grid(mode, x) if off})
        table = U('>I', self.proj, self.groups[0] + 28)[0]
        self.fx = {f[0]: (f[1], f[6]) for f in (U('>HH6B', self.proj, table + 4 + i * 10)
                                               for i in range(U('>H', self.proj, table)[0]))}
        pairs = rom.data[SONG_GROUPS + MAIN_DATA:][:278]
        self.song_group = dict(zip(pairs[::2], pairs[1::2]))

    @staticmethod
    def grid(mode, x):
        """Arranques que se preparan. Los que dependen del volumen (modos 1 y 2) se redondean al mas cercano."""
        return [x] if mode == 0 else [x // 2] if x <= 1000 else [x * i // max(2, x // 1500) for i in range(max(2, x // 1500) + 1)]

    def start(self, sample, mode, x, vols):
        """Muestra o variantes que toca START_SAMPLE con esos volumenes."""
        steps = self.grid(mode, x)
        wanted = [x] if mode == 0 else [((127 - v) if mode == 1 else v) * x // 127 for v in vols]
        offs = {min(steps, key=lambda s: abs(s - w)) for w in wanted}
        return {self.count + self.variants.index((sample, o)) if o else sample for o in offs}

    def base(self, ident):
        return self.variants[ident - self.count][0] if ident >= self.count else ident

    def samples(self, ident, keys, vols=range(128), seen=None):
        seen = set() if seen is None else seen
        state = ident, tuple(keys), tuple(vols)
        if state in seen or ident == 0xffff:
            return set()
        seen.add(state)
        out, data = set(), self.pool[ident]
        clamp = lambda k: min(127, max(0, k))
        if ident & 0x8000:
            for i in range(U('>I', data)[0]):
                mac, low, high, shift, volume = U('>HBBbB', data, 4 + i * 12)
                inside = sorted({clamp(k + shift) for k in keys if low <= k <= high})
                if inside:
                    out |= self.samples(mac, inside, sorted({v * volume // 127 for v in vols}), seen)
        elif ident & 0x4000:
            for k in keys:
                mac, shift = U('>Hb', data, k * 8)
                out |= self.samples(mac, [clamp(k + shift)], vols, seen)
        else:
            for a, b in struct.iter_unpack('>II', data):
                op = a & 0x7f
                if op == 0x10:
                    out |= self.start(a >> 8 & 0xffff, a >> 24, b, vols)
                elif op in (0x06, 0x08, 0x28):  # GOSUB, PLAY_MACRO, TRAP_EVENT
                    out |= self.samples(a >> 16, range(128), range(128), seen)
        return out

    def fx_samples(self, ident):
        mac, key = self.fx[ident]
        return self.samples(mac, [key & 0x7f])

    def song_samples(self, song):
        """Todos los programas que toma cada canal MIDI por todas las notas que toca."""
        s, off = self.rom.read(f'sound/s_{song:03}'), self.groups[self.song_group[song]]
        norm, drum, setup = U('>3I', self.proj, off + 28)
        assert U('>H', self.proj, setup)[0] == song
        pages = []
        for p in norm, drum:
            page = {}
            while self.proj[p + 4] != 0xff:
                page[self.proj[p + 4]] = U('>H', self.proj, p)[0]
                p += 6
            pages.append(page)
        tracks, patterns, channels = U('>3I', s)
        progs, keys, vels = (collections.defaultdict(set) for _ in range(3))
        for t, pos in enumerate(U('>38I', s, tracks)):
            chan = s[channels + t]
            while pos:
                prog, pat, shift = U('>4xB3xHb', s, pos)
                if pat >= 0xfffe:
                    break
                pos += 12
                if prog != 0xff:
                    progs[chan].add(prog)
                n = U('>I', s, patterns + pat * 4)[0] + 12
                while s[n + 2:n + 4] != b'\xff\xff':
                    key, vel = s[n + 2], s[n + 3]
                    if key & 0x80 and vel == 0:
                        progs[chan].add(key & 0x7f)
                    if key & 0x80 or not (key or vel):
                        n += 4
                    else:
                        keys[chan].add(min(127, max(0, key + shift)))
                        vels[chan].add(vel)
                        n += 6
        out = set()
        for chan, notes in keys.items():
            for prog in progs[chan] | {self.proj[setup + 4 + chan * 5]}:
                if prog in pages[chan == 9]:
                    out |= self.samples(pages[chan == 9][prog], sorted(notes), sorted(vels[chan]))
        listed, p = set(), U('>I', self.proj, off + 12)[0]  # lo que el grupo declara
        while U('>H', self.proj, p)[0] != 0xffff:
            a, b = U('>HH', self.proj, p)
            listed |= set(range(a & 0x3fff, b + 1)) if a & 0x8000 else {a}
            p += 4 if a & 0x8000 else 2
        assert {self.base(i) for i in out} <= listed, song
        return out


class Cogs:
    """Ids de sonido que los scripts de un nivel pueden pasar a los verbos (argumento de tipo 8 en su firma)."""
    POPS = {0xd: (1, 1), 0xe: (1, 1), 0x1a: (1, 0), 0x1b: (1, 0), 0x1f: (1, 1), 0x20: (1, 1),
            0x32: (1, 0), 0x33: (0, 1), 0x2d: (0, 1), 0x2e: (0, 1)}
    POPS.update({op: (2, 1) for op in [*range(8, 0xd), *range(0xf, 0x19)]})

    def __init__(self, rom):
        self.rom, self.code = rom, rom.read('level/cogs')
        self.verbs = [U('>Q', rom.data, COG_VERBS + MAIN_DATA + i * 12)[0] for i in range(404)]
        self.unknown = collections.Counter()

    def script(self, start, words):
        """Recorre el codigo en orden con una pila simbolica: ('i', valor), ('s', variable), ('a', variable) o None.
        -> argumentos de sonido, asignaciones y variables que se nombran por su cuenta."""
        w = U(f'>{words}I', self.code, start)
        s8 = lambda v: (v & 0xff) - (v & 0x80) * 2
        s16 = lambda v: (v & 0xffff) - (v & 0x8000) * 2
        stack, uses, sets, named, pc = [], [], [], set(), 0
        pop = lambda: stack.pop() if stack else None
        while pc < words:
            v, pc = w[pc], pc + 1
            op, depth = v & 0x3f, len(stack)
            if op in (1, 2):
                n = (v >> 16) + 1
                stack += [('i', x) if op == 1 else None for x in w[pc:pc + n]]
                pc += n
            elif op == 5:
                sig = self.verbs[v >> 16]
                rest = sig & (1 << 60) - 1
                while rest & 15:
                    arg = pop()
                    if rest & 15 == 8:
                        uses.append(arg)
                    rest >>= 4
                if not v & 0x8000 and sig >> 60 in (1, 2, 11):
                    stack.append(None)
            elif op == 7:
                stack.append(None)
                pc += 3
            elif op == 4:
                pop()
                base = pop()
                stack.append(('a', base[1]) if base else None)
            elif op == 6:
                sets.append((v >> 16 & 0xff, pop()))
            elif op == 0x31:
                value, var = pop(), pop()
                if var:
                    sets.append((var[1], value))
            elif op == 0x22:
                sets.append((v >> 16 & 0xff, ('i', w[pc])))
                pc += 1
            elif op == 0x23:
                sets.append((v >> 16 & 0xff, ('i', s8(v >> 8))))
            elif op == 0x24:
                stack.append(('i', s16(v >> 16)))
            elif op == 0x25:
                stack.append(('s', v >> 16 & 0xff))
            elif op == 0x26:
                stack.append(('i', 1 << (v >> 16 & 31)))
            elif op == 0x27:
                stack += [('i', s16(v >> 16))] * (v >> 8 & 0xff)
            elif op in (0x28, 0x29):
                stack += [('i', s8(w[pc] >> i)) if op == 0x28 else ('s', w[pc] >> i & 0xff) for i in (0, 8, 16, 24)]
                pc += 1
            elif op == 0x2a:
                stack += [('s', v >> 8 & 0xff), ('i', s16(v >> 16))]
            elif op in (0x2b, 0x2c):
                stack += [('s', v >> i & 0xff) for i in (8, 16, 24)[:op - 0x29]]
            elif op in (0x2f, 0x30):
                stack += [('i', s8(v >> i)) for i in (8, 16, 24)[:op - 0x2d]]
            elif op in self.POPS:
                n, push = self.POPS[op]
                for _ in range(n):
                    pop()
                stack += [None] * push
            named |= {a[1] for a in stack[depth:] if a and a[0] == 's'}
            if op in (6, 0x21, 0x22, 0x23, 0x34):
                named.add(v >> 16 & 0xff)
        return uses, sets, named

    def level(self, lvl):
        info, offs, cogs = (self.rom.read(f'level/l{lvl:02}/{n}') for n in ('cgsc', 'cgso', 'cogp'))
        out, pos, cache = set(), 0, {}
        while pos + 0x60 <= len(cogs):
            count, script = U('>xBH', cogs, pos)
            types = cogs[pos + 0x60:pos + 0x60 + count]
            pos += 0x60 + (count + 3 & ~3)
            start = U(f'>{count}I', cogs, pos)
            pos += count * 4
            if script not in cache:
                cache[script] = self.script(*U('>IH', info, U('>H', offs, script * 2)[0]))
            uses, sets, named = cache[script]
            values = [{v} if t == 4 else set() for v, t in zip(start, types)]

            def of(arg):
                if arg is None:
                    return {None}
                if arg[0] == 'i':
                    return {arg[1]}
                if arg[0] == 's':
                    return values[arg[1]]
                got = set()  # vector: lo que sigue, hasta la primera variable que el script nombra aparte
                for i in range(arg[1], count):
                    if i > arg[1] and i in named or types[i] != 4 or any(
                            x is not None and not is_sound(x) and x not in (0, 0xffffffff) for x in values[i]):
                        break
                    got |= values[i]
                return got

            changed = True
            while changed:
                changed = False
                for var, arg in sets:
                    new = of(arg) - values[var]
                    if new:
                        values[var] |= new
                        changed = True
            for arg in uses:
                got = of(arg)
                self.unknown['sin resolver' if None in got else 'resueltos'] += 1
                out |= {x for x in got if x is not None and is_sound(x)}
        return out


def is_sound(ident):
    index = (ident & 0x3ff) - 1
    return 0 < ident < 0xc00 and 0 <= index < (763, 139, 816)[ident >> 10]


def usage(rom):
    """Por grupo (comunes, niveles, menus): muestras, canciones y voces."""
    mx, cogs = MusyX(rom), Cogs(rom)
    fx_cache, song_cache = {}, {}

    def expand(ids, fx=(), songs=()):
        fx = set(fx) | {(i & 0x3ff) - 1 for i in ids if i >> 10 == 0}
        songs = set(songs) | {(i & 0x3ff) - 1 for i in ids if i >> 10 == 1}
        voices = {(i & 0x3ff) - 1 for i in ids if i >> 10 == 2}
        for i in fx - set(fx_cache):
            fx_cache[i] = mx.fx_samples(i)
        for i in songs - set(song_cache):
            song_cache[i] = mx.song_samples(i)
        return (set().union(*(fx_cache[i] for i in fx)), set().union(*(song_cache[i] for i in songs)), songs, voices)

    levels = []
    for lvl in range(LEVELS):
        data, pos, ids = rom.read(f'level/l{lvl:02}/snde'), 0, set()
        while pos < len(data):  # clases de sonido: pasos, golpes, voces de cada personaje
            ids |= set(U(f'>{data[pos + 1]}H', data, pos + 6))
            pos += 6 + data[pos + 1] * 2
        sect = rom.read(f'level/l{lvl:02}/sect')
        ids |= {U('>H', sect, i + 12)[0] for i in range(0, len(sect), 64)}  # ambiente de cada sala
        ids |= cogs.level(lvl)
        levels.append(expand({i for i in ids if is_sound(i)}))
    for song in range(139):
        song_cache.setdefault(song, mx.song_samples(song))
    return expand(GAME_IDS, GAME_FX), levels, expand((), MENU_FX, MENU_SONGS), mx, cogs, song_cache


# --- conversion ------------------------------------------------------------------------------------------------

def build(tmp):
    """Compila sndconv con el decodificador del juego. Las tres funciones que alli son ASM salen del pc_port."""
    text = open(f'{REPO}/pc_port/src/hle/pc_hle_closure_stubs.c', encoding='utf-8').read()
    tail = text[text.index('static int32_t pc_gsm_mulhi15'):text.index('/* fmt_vsnprintf -- ')]
    open(f'{tmp}/gsm_tail.c', 'w').write('#include <stdint.h>\n#include <string.h>\n' + tail)
    audio = f'{REPO}/decomp/src/matching/overlay/audio/'
    env = dict(os.environ, PATH=os.path.dirname(GCC) + os.pathsep + os.environ['PATH'])
    subprocess.run([GCC, '-O2', '-w', '-std=gnu11', '-fno-strict-aliasing', '-fpermissive', '-DPC_PORT',
                    f'-I{REPO}/decomp/include', '-static',
                    '-Wl,--image-base,0x10000000,--disable-dynamicbase,--disable-high-entropy-va',
                    '-o', f'{tmp}/sndconv.exe', f'{HERE}/sndconv.c', audio + 'audio_stream_slot_decode.c',
                    audio + 'gsm_param_subframe_decode.c', f'{tmp}/gsm_tail.c'], check=True, env=env)


def resample(x, n):
    """Seno cardinal con ventana, a n muestras. Solo para reducir."""
    ratio, half = len(x) / n, 24
    at = (np.arange(n) + 0.5) * ratio - 0.5
    reach = int(half * ratio) + 1
    k = np.floor(at).astype(int)[:, None] + np.arange(-reach, reach + 1)
    d = (k - at[:, None]) / ratio
    w = np.sinc(d * 0.95) * np.where(abs(d) < half, 0.5 + 0.5 * np.cos(np.pi * d / half), 0)
    y = (x.astype(float)[k.clip(0, len(x) - 1)] * w).sum(1) / w.sum(1)
    return np.clip(np.rint(y), -32768, 32767).astype('<i2')


def cut(x, start, end, off):
    """Variante que empieza en `off`. Si el bucle empieza antes, se gira: suena lo mismo desde ahi."""
    if not end:
        return x[off:], 0, 0
    if off <= start:
        return x[off:], start - off, end - off
    return np.concatenate([x[off:end], x[start:off + UNROLL]]), UNROLL, UNROLL + end - start


def aica_ready(x, rate, start, end, limit=MAX_LEN):
    """Adapta al AICA -> muestras, Hz, inicio y fin del bucle. Pasa de `limit` muestras bajando la frecuencia.

    Al volver al inicio del bucle el AICA (modo ADPCM, no el de flujo) recupera el estado que tenia el decodificador
    la primera vez que paso por ahi, asi que cada vuelta suena igual y el empalme no chasquea. Pero si el bucle
    empieza en la muestra 0 ese estado es el de arranque, que tarda unas muestras en alcanzar la onda: se copia el
    principio del bucle detras del final y se corre todo UNROLL muestras."""
    if len(x) > limit:
        ratio = limit / len(x)
        cuts = [0, start, end, len(x)] if end else [0, len(x)]
        new = [int(c * ratio) for c in cuts]
        x = np.concatenate([resample(x[a:b], d - c) for a, b, c, d in zip(cuts, cuts[1:], new, new[1:]) if b > a])
        rate = round(rate * ratio)
        if end:
            start, end = new[1:3]
    if end and start < UNROLL and len(x) - end < 10:
        x = np.concatenate([x[:end], x[start:start + UNROLL]])
        start, end = start + UNROLL, end + UNROLL
    return x, rate, start, end


def fit(full, rates, levels, songs, common):
    """Largo maximo de cada muestra para que cada nivel entre con cualquiera de sus canciones. Se recortan solo
    muestras de cancion que no sean pequenas, siempre la de mas frecuencia del caso que no entra."""
    sizes = [min(n, MAX_LEN) for n in full]
    total = lambda ids: sum(stored_size(sizes[i] + UNROLL) for i in ids)
    for fx, _, played, _ in levels:
        fx = fx | common[0]
        for song in played | common[2]:
            while total(fx | songs[song]) > AICA_FREE:
                big = max((i for i in songs[song] - fx if sizes[i] > 8000), key=lambda i: rates[i] * sizes[i] / full[i])
                sizes[big] = int(sizes[big] * 0.97)
    return sizes


def stored_size(n):
    return (n + 1) // 2 + 31 & ~31


def snr(x, y):
    x, y = x.astype(float), y.astype(float)
    return 10 * np.log10(max(1, (x * x).sum()) / max(1, ((x - y) ** 2).sum()))


def jump(x, frame):
    """Salto medio en el borde de cada trama entre el salto medio: 1 si el decodificador empalma bien."""
    d = abs(np.diff(x.astype(float)))
    return d[frame - 1::frame].mean() / max(1, d.mean()) if len(x) > frame else 1.0


def split(data, sizes):
    return np.split(data, np.cumsum(sizes)[:-1])


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    rom, out, check = n64fs.Rom(sys.argv[1]), sys.argv[2], '--check' in sys.argv
    os.makedirs(out, exist_ok=True)
    errors = []

    def expect(ok, text):
        if not ok:
            errors.append(text)

    sdir, samp, mort = rom.read('sound/sdir'), rom.read('sound/samp'), rom.read('mort')
    smp = [U('>HHIIIIII', sdir, i) for i in range(0, len(sdir) - 4, 28)]
    assert sdir[-4:] == b'\xff' * 4 and [s[0] for s in smp] == list(range(len(smp)))
    n64_len = [s[5] & 0xffffff for s in smp]
    voice_count = U('>I', mort)[0]
    voice_at = [v & 0xffffff for v in U(f'>{voice_count}I', mort, 4)]

    common, levels, menus, mx, cogs, songs = usage(rom)
    with tempfile.TemporaryDirectory() as tmp:
        build(tmp)
        run = lambda *a: subprocess.run([f'{tmp}/sndconv.exe', a[0], *(f'{tmp}/{x}' for x in a[1:])], check=True)
        open(f'{tmp}/samp', 'wb').write(samp)
        open(f'{tmp}/mort', 'wb').write(mort)

        # Muestras
        np.array([(s[2], n) for s, n in zip(smp, n64_len)], '<u4').tofile(f'{tmp}/lista')
        run('n64', 'samp', 'lista', 'pcm')
        pcm = split(np.fromfile(f'{tmp}/pcm', '<i2'), n64_len)
        loops = [(s[6], s[6] + s[7] if s[7] else 0) for s in smp]
        source = [(x, *l) for x, l in zip(pcm, loops)] + [cut(pcm[i], *loops[i], off) for i, off in mx.variants]
        origin = [(i, 0) for i in range(len(smp))] + mx.variants
        limits = fit([len(x) for x, _, _ in source], [smp[i][4] & 0xffffff for i, _ in origin], levels, songs, common)
        ready = [aica_ready(x, smp[i][4] & 0xffffff, start, end, n)
                 for (x, start, end), (i, _), n in zip(source, origin, limits)]
        sizes = [len(r[0]) for r in ready]
        np.concatenate([r[0] for r in ready]).tofile(f'{tmp}/pcm')
        np.array(sizes, '<u4').tofile(f'{tmp}/lista')
        run('aica', 'pcm', 'lista', 'adpcm', 'vuelta')
        back = split(np.fromfile(f'{tmp}/vuelta', '<i2'), sizes)
        stored = [stored_size(n) for n in sizes]
        with open(f'{out}/SAMP.BIN', 'wb') as f:
            f.write(open(f'{tmp}/adpcm', 'rb').read())
        with open(f'{out}/SAMP.DIR', 'wb') as f:
            f.write(struct.pack('<I', len(ready)))
            for n, ((x, rate, start, end), (i, off)) in enumerate(zip(ready, origin)):
                f.write(struct.pack('<8I', i | 2 << 16 | (smp[i][4] >> 24) << 24, sum(stored[:n]), stored[n], len(x),
                                    rate, start, end, off))

        # Voces
        run('voces', 'mort', 'vpcm', 'informe')
        info = np.fromfile(f'{tmp}/informe', '<u4').reshape(-1, 3).astype(int)
        info[:, 0].astype('<u4').tofile(f'{tmp}/lista')
        run('aica', 'vpcm', 'lista', 'adpcm', 'vuelta')
        voices = split(np.fromfile(f'{tmp}/vpcm', '<i2'), info[:, 0])
        voices_back = split(np.fromfile(f'{tmp}/vuelta', '<i2'), info[:, 0])
        data, pos, entries = open(f'{tmp}/adpcm', 'rb').read(), 0, []
        with open(f'{out}/VOICE.BIN', 'wb') as f:
            for n in info[:, 0]:
                entries.append((f.tell(), n))
                size = (n + 1) // 2 + 31 & ~31
                f.write(data[pos:pos + size])
                f.write(bytes(-f.tell() % 2048))
                pos += size
            voice_bytes = f.tell()
        with open(f'{out}/VOICE.DIR', 'wb') as f:
            f.write(struct.pack('<I', len(entries)) + b''.join(struct.pack('<II', *e) for e in entries))

    need = [common[0], *(l[0] - common[0] for l in levels), menus[0] - common[0], *(songs[i] for i in range(139))]
    with open(f'{out}/SAMP.LVL', 'wb') as f:
        first = 0
        for ids in need:
            f.write(struct.pack('<HH', first, len(ids)))
            first += len(ids)
        for ids in need:
            f.write(struct.pack(f'<{len(ids)}H', *sorted(ids)))

    total = lambda ids: sum(stored[i] for i in ids)
    kb = lambda ids: f'{total(ids) / 1024:7.0f}'
    print(f'muestras: {len(smp)} (ADPCM de N64), {len(samp)} -> {sum(stored)} bytes, '
          f'{sum(s[7] != 0 for s in smp)} con bucle, {sum(n > MAX_LEN for n in n64_len)} reducidas a {MAX_LEN}, {len(mx.variants)} variantes')
    for (i, off), (x, _, _), n, r in zip(origin, source, limits, ready):
        if n < min(len(x), MAX_LEN):
            print(f'muestra {i} desde {off}: de {smp[i][4] & 0xffffff} a {r[1]} Hz para que entren los niveles')
    print(f'voces: {len(voices)}, {len(mort)} -> {voice_bytes} bytes, {info[:, 0].sum() / VOICE_RATE / 60:.1f} min')
    print(f'efectos comunes (los pide el codigo del juego): {len(common[0])} muestras, {kb(common[0])} KB;  '
          f'solo de los menus: {kb(need[18])} KB')
    everywhere = set.intersection(*(l[0] for l in levels)) | common[0]
    print(f'efectos en todos los niveles, con los anteriores: {len(everywhere)} muestras, {kb(everywhere)} KB')
    print('KB por nivel, comunes incluidos (cada muestra se cuenta una vez):')
    print('nivel  n.efectos  efectos  +cancion mayor  +todas sus canciones  canciones  voces  sobran con la mayor')
    worst = []
    for i, (fx, music, played, spoken) in enumerate(levels):
        base = common[0] | fx
        played |= common[2]
        big = max(played, key=lambda n: total(songs[n] - base))
        worst.append(total(base | songs[big]))
        full = base | music | common[1]
        print(f'  {i:2}     {len(base):6}  {kb(base)}  {kb(base | songs[big])} ({big:3})  {kb(full)}'
              f'{"   " if total(full) <= AICA_FREE else " NO"}           {len(played):6} {len(spoken):7} {(AICA_FREE - worst[-1]) / 1024:7.0f}')
    expect(max(worst) <= AICA_FREE, 'algun nivel no entra en la RAM de sonido con su cancion mayor')
    print(f'verbos de sonido en los scripts: {dict(cogs.unknown)}')

    if check:
        end = 0
        for s, n in zip(smp, n64_len):  # el mezclador lee por adelantado: hay 72 muestras de relleno
            expect(s[2] == end, f'muestra {s[0]}: hueco de {s[2] - end} bytes')
            expect(s[5] >> 24 == 3 and s[6] + s[7] <= n, f'muestra {s[0]}: tipo o bucle')
            end = s[2] + 256 + (n + 72 + 63) // 64 * 40
        expect(end == len(samp), f'samp: acaba en {end} de {len(samp)}')
        for i, v in enumerate(voice_at):
            nxt = voice_at[i + 1] if i + 1 < voice_count else len(mort)
            frames, words = U('>H', mort, v + 4)[0], info[i, 1]
            expect(mort[v:v + 4] == b'MORT' and nxt - v == words * 4, f'voz {i}: cabecera o hueco')
            expect(info[i, 0] == frames * 160 and 0 <= words - info[i, 2] <= 1,
                   f'voz {i}: {info[i, 0]} muestras, {info[i, 2]} de {words} palabras')
        joins = [jump(x, 32) for x in pcm], [jump(x, 160) for x in voices]
        print(f'salto en el borde de trama / salto medio: muestras {np.mean(joins[0]):.3f} (max {max(joins[0]):.2f}), '
              f'voces {np.mean(joins[1]):.3f} (max {max(joins[1]):.2f})')
        expect(abs(np.mean(joins[0]) - 1) < 0.05 and max(joins[0]) < 1.6, 'muestras: no empalman')
        expect(abs(np.mean(joins[1]) - 1) < 0.05 and max(joins[1]) < 1.6, 'voces: no empalman')
        clipped = [[(abs(x.astype(int)) > 32700).mean() * 100 for x in g] for g in (pcm, voices)]
        print(f'saturado: muestras max {max(clipped[0]):.2f} %, voces max {max(clipped[1]):.2f} %')
        expect(max(map(max, clipped)) < 2, 'saturacion')
        for name, src, dst in ('muestra', [r[0] for r in ready], back), ('voz', voices, voices_back):
            q = sorted((snr(x, y), i) for i, (x, y) in enumerate(zip(src, dst)))
            print(f'ADPCM, {name}: mediana {q[len(q) // 2][0]:.1f} dB; peores: '
                  + ', '.join(f'{i} ({v:.1f})' for v, i in q[:8]))
            expect(q[0][0] >= MIN_SNR, f'{name}s por debajo de {MIN_SNR} dB: {[i for v, i in q if v < MIN_SNR]}')
        loops = [(snr(x[s:e], y[s:e]), i) for i, ((x, _, s, e), y) in enumerate(zip(ready, back)) if e]
        print('bucles, solo la parte que se repite: peores ' + ', '.join(f'{i} ({v:.1f})' for v, i in sorted(loops)[:8]))
        expect(min(loops)[0] >= MIN_SNR, 'bucles por debajo del minimo')
        expect(max(sizes) <= 65535, 'muestra demasiado larga')
        unused = set(range(len(ready))).difference(*need)
        print(f'muestras que ningun nivel ni cancion pide: {len(unused)}')
    if errors:
        print('\n'.join('ERROR ' + e for e in errors))
        sys.exit(1)
    if check:
        print('bien')


if __name__ == '__main__':
    main()
