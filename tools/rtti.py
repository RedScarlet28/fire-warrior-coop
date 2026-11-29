# Map MSVC RTTI class names -> vtable VAs for FireWarrior.exe (x86).
# Usage: python -I rtti.py <FireWarrior.exe> <out.tsv>
import struct, sys
d = open(sys.argv[1], 'rb').read()
pe = struct.unpack_from('<I', d, 0x3c)[0]
ib = struct.unpack_from('<I', d, pe + 24 + 28)[0]
s = pe + 24 + struct.unpack_from('<H', d, pe + 20)[0]
secs = [struct.unpack_from('<8sIIII', d, s + i * 40) for i in range(struct.unpack_from('<H', d, pe + 6)[0])]
def off(va):
    for n, vs, v, rs, ra in secs:
        if v <= va - ib < v + min(vs, rs): return ra + va - ib - v
    return None
def va_of(o):
    for n, vs, v, rs, ra in secs:
        if ra <= o < ra + rs: return ib + v + o - ra
text = [x for x in secs if x[0].startswith(b'.text')][0]
tlo, thi = ib + text[2], ib + text[2] + text[1]
# type descriptors: name string ".?AV" at TD+8
tds = {}
i = d.find(b'.?AV')
while i != -1:
    name = d[i:d.index(b'\0', i)].decode('latin1')
    tds[va_of(i - 8)] = name
    i = d.find(b'.?AV', i + 1)
# COLs: signature 0, offset, cdOffset, pTypeDescriptor, pClassHierarchy
cols = {}
for o in range(0, len(d) - 20, 4):
    sig, offs, cd, ptd, pch = struct.unpack_from('<5I', d, o)
    if sig == 0 and ptd in tds and off(pch) is not None:
        cols[va_of(o)] = (tds[ptd], offs)
# vtables: dword == COL address, followed by code pointers
rows = []
for o in range(0, len(d) - 8, 4):
    v = struct.unpack_from('<I', d, o)[0]
    if v in cols:
        vt = va_of(o + 4)
        meths = []
        p = o + 4
        while p + 4 <= len(d):
            f = struct.unpack_from('<I', d, p)[0]
            if not (tlo <= f < thi): break
            meths.append(f); p += 4
            if va_of(p) in cols or len(meths) > 400: break
        if meths:
            name, offs = cols[v]
            rows.append((name, vt, offs, meths))
with open(sys.argv[2], 'w') as f:
    for name, vt, offs, meths in sorted(rows):
        f.write('%s\t0x%x\toff=%d\tn=%d\t%s\n' % (name, vt, offs, len(meths), ' '.join('%d:0x%x' % (k, m) for k, m in enumerate(meths))))
print(len(tds), 'type descriptors;', len(cols), 'COLs;', len(rows), 'vtables')
