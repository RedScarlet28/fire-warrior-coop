# Fire Warrior .des descriptor dumper (format inferred from FUN_0044a930 / FUN_004e39d0).
# Header: u32 version(1), u32 strtab_offset(0x10), u32 records_offset, u32 record_count.
# Record: u32 type, u16 size (bytes, incl. header), ... payload; string refs are offsets into strtab.
# Usage: python -I desdump.py file.des [type_filter]
import struct, sys, collections
p = sys.argv[1]; flt = int(sys.argv[2]) if len(sys.argv) > 2 else None
d = open(p, 'rb').read()
ver, so, ro, cnt = struct.unpack_from('<4I', d, 0)
strtab = d[so:ro]
def s(off):
    if 0 <= off < len(strtab) and (off == 0 or strtab[off-1] == 0):
        e = strtab.find(b'\0', off)
        t = strtab[off:e]
        if t and all(32 <= c < 127 for c in t): return t.decode()
o = ro; types = collections.Counter()
for i in range(cnt):
    t, sz = struct.unpack_from('<IH', d, o)
    types[t] += 1
    if flt is None or t == flt:
        words = [struct.unpack_from('<I', d, o + k)[0] for k in range(8, min(sz, 64), 4)]
        names = [s(w) for w in words]
        print('#%d type=%d size=%d @0x%x  %s' % (i, t, sz, o, ' '.join(n for n in names if n)[:150]))
    if sz < 6: print('bad size at', i); break
    o += sz
print('end 0x%x of 0x%x; types:' % (o, len(d)), sorted(types.items()))
