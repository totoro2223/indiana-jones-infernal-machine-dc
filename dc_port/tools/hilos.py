"""Pone nombre a las direcciones de las lineas [hilo] de un registro: python hilos.py <ijim_dc.elf> <registro> [nm]"""
import bisect
import re
import subprocess
import sys

NM = 'D:/DreamSDK/opt/toolchains/dc/sh-elf/bin/sh-elf-nm.exe'
out = subprocess.run([sys.argv[3] if len(sys.argv) > 3 else NM, '-n', sys.argv[1]], capture_output=True, text=True).stdout
syms = [(int(a, 16), n) for a, t, n in (x.split() for x in out.splitlines() if len(x.split()) == 3) if t in 'tT']
addrs = [a for a, _ in syms]


def name(m):
    a = int(m.group(0), 16)
    i = bisect.bisect_right(addrs, a) - 1
    return f'{syms[i][1].lstrip("_")}+{a - syms[i][0]:x}' if i >= 0 else m.group(0)


for line in open(sys.argv[2], encoding='utf8', errors='replace'):
    if line.startswith(('[hilo]', '[pila]')):
        print(re.sub(r'\b8c[0-9a-f]{6}\b', name, line.rstrip()))
