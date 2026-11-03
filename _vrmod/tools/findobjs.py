"""Lists TArray-shaped globals in TFOC.exe's .data that look like GObjects (read-only).
Usage: findobjs.py"""
import sys, struct
sys.path.insert(0, __file__.rsplit('\\', 1)[0])
from memscan import find_pid, modules, Proc

pid = find_pid('TFOC.exe')
p = Proc(pid)
base = modules(pid)['tfoc.exe'][0]
hdr = p.read(base, 0x1000)
pe = struct.unpack_from('<I', hdr, 0x3c)[0]
size = struct.unpack_from('<I', hdr, pe + 24 + 56)[0]
ns = struct.unpack_from('<H', hdr, pe + 6)[0]
so = pe + 24 + struct.unpack_from('<H', hdr, pe + 20)[0]
for i in range(ns):
    n, vs, va = struct.unpack_from('<8sII', hdr, so + 40 * i)
    if n.rstrip(b'\0') == b'.data':
        lo, hi = base + va, base + va + vs
print('base %x size %x .data %x-%x' % (base, size, lo, hi))
data = p.read(lo, hi - lo)


def u32(a):
    try:
        return p.u32(a)
    except Exception:
        return None


for off in range(0, len(data) - 12, 4):
    d, num, mx = struct.unpack_from('<III', data, off)
    if not (5000 <= num <= 4000000 and mx >= num and d > 0x10000):
        continue
    try:
        els = struct.unpack('<64I', p.read(d, 256))
    except Exception:
        continue
    nz = [e for e in els if e]
    if len(nz) < 32:
        continue
    vt = [u32(e) for e in nz]
    inimg = sum(1 for v in vt if v and base <= v < base + size)
    if inimg >= len(nz) // 2:
        print('exe+%x data %x num %d max %d: %d/%d objects with exe vtables' % (lo + off - base, d, num, mx, inimg, len(nz)))
