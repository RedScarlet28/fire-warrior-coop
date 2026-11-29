# Map addresses to containing decompiled functions. Usage: python -I addr2func.py 0x41f0be 0x41e828 ...
import json, sys, os, bisect
idx = json.load(open(os.path.join(os.path.dirname(__file__), '..', 'decomp', 'decompile-index.json')))
spans = []
for f in idx['functions']:
    for r in ((f.get('body') or {}).get('ranges') or []):
        s, e = (r['start'], r['end']) if isinstance(r, dict) else r
        spans.append((int(s, 16), int(e, 16), f.get('address'), f.get('name')))
spans.sort()
starts = [s[0] for s in spans]
for a in sys.argv[1:]:
    v = int(a, 16); i = bisect.bisect_right(starts, v) - 1
    hit = spans[i] if i >= 0 and spans[i][0] <= v <= spans[i][1] else None
    print(a, '->', '%s (%s)' % (hit[3], hit[2]) if hit else '?')
