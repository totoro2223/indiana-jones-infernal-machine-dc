"""Lector del sistema de archivos interno de la ROM.

    python n64fs.py <ijim_usa.z64>     # lista los archivos

    rom = n64fs.Rom(ruta); rom.names(); rom.read('level/l00/thng')  -> bytes ya descomprimidos"""
import collections
import hashlib
import struct
import sys
import zlib

BLOB = 0x10c290
MD5 = '70de1eab508596b6bbefd168b5d07194'
File = collections.namedtuple('File', 'name offset raw stored flags packed')  # offset: en la ROM


class Rom:
    def __init__(self, path):
        self.data = open(path, 'rb').read()
        if hashlib.md5(self.data).hexdigest() != MD5:
            sys.exit(f'{path}: no es la ROM USA en orden .z64')
        off, size = struct.unpack_from('>II', self.data, BLOB)
        self.toc = self.data[BLOB + off:BLOB + off + (size & 0x7fffffff)]
        self.files = {f.name: f for f in self._walk(0, len(self.toc), '')}

    def _walk(self, pos, end, path):
        """Nodo: u32 desplazamiento, u32 tamano, u32 guardado (0xffffffff = sin comprimir), u8 banderas
        (0x80 = carpeta), u8, u16 tamano de la carpeta, nombre[16]."""
        while pos < end:
            off, raw, stored, flags, _, size = struct.unpack_from('>IIIBBH', self.toc, pos)
            name = path + self.toc[pos + 16:pos + 32].split(b'\0')[0].decode('latin1')
            if flags & 0x80:
                yield from self._walk(pos + 32, pos + size, name + '/')
                pos += size
            else:
                yield File(name, BLOB + off, raw, raw if stored == 0xffffffff else stored, flags,
                           stored != 0xffffffff)
                pos += 32

    def names(self):
        return list(self.files)

    def read(self, name):
        f = self.files[name]
        data = self.data[f.offset:f.offset + f.stored]
        if f.packed:  # no comparar tamanos: hay comprimidos que ocupan lo mismo
            data = zlib.decompress(data)
        assert len(data) == f.raw, name
        return data


if __name__ == '__main__':
    for f in Rom(sys.argv[1]).files.values():
        print(f'{f.name:40} {f.offset:08x} {f.raw:8} {f.stored:8}')
