"""Resume el ultimo perfil de IJIM_PROF: python perfil.py <ijim_dc.elf> <registro> [cuantas] [funcion a detallar]"""
import bisect, collections, re, subprocess, sys

NM = 'D:/DreamSDK/opt/toolchains/dc/sh-elf/bin/sh-elf-nm.exe'
out = subprocess.run([NM, '-n', sys.argv[1]], capture_output=True, text=True).stdout
syms = [(int(a, 16), n) for a, t, n in (x.split() for x in out.splitlines() if len(x.split()) == 3) if t in 'tT']
addrs = [a for a, _ in syms]
log = open(sys.argv[2], encoding='utf8', errors='replace').read()
runs = re.findall(r'\[perfil\] (\d+) muestras, (\d+) cuadros(.*?)\[perfil\] fin', log, re.S)
total, frames, body = runs[-1]
total = int(total)
K = 0.5 / max(int(frames), 1) # muestras -> ms por cuadro
cnt, det = collections.Counter(), collections.Counter()
for i, n in re.findall(r'\b([0-9a-f]+):(\d+)', body):
    a = 0x8c010000 + (int(i, 16) << 4)
    k = bisect.bisect_right(addrs, a + 8) - 1
    f = syms[k][1].lstrip('_')
    cnt[f] += int(n)
    if len(sys.argv) > 4 and f == sys.argv[4]:
        det[a] += int(n)
idle = cnt['thd_idle_task']
print(f'{len(runs)} perfiles; ms por cuadro ({frames} cuadros): total {total * K:.1f}, trabajo {(total - idle) * K:.2f}')
for f, n in cnt.most_common(int(sys.argv[3]) if len(sys.argv) > 3 else 40):
    print(f'{n * K:6.2f} {f}')
if det: # por linea de codigo (necesita -g)
    al = subprocess.run([NM.replace('nm.exe', 'addr2line.exe'), '-e', sys.argv[1]] + [hex(a + 8) for a in det], capture_output=True, text=True).stdout.split('\n')
    ln = collections.Counter()
    for (a, n), w in zip(det.items(), al):
        m = re.match(r'(.*):(\d+)', w)
        ln[(m.group(1), int(m.group(2))) if m else (w, 0)] += n
    for (f, l), n in ln.most_common(45):
        try: src = open(f, encoding='utf8', errors='replace').read().split('\n')[l - 1].strip()[:110]
        except OSError: src = f
        print(f'  {n * K:5.2f} {l}: {src}')
