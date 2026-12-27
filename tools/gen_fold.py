#!/usr/bin/env python3
"""gen_fold.py <tsv from measure_fold.py> <out.inc>: writes the measured case-folding table."""
import sys, unicodedata
old = unicodedata.ucd_3_2_0
def plain(c):
    return c == 0 or old.normalize('NFD', chr(c)) == chr(c) or 0x2000 <= c < 0x3000 or 0xF900 <= c < 0xFB00

classes, rows = {}, []
for line in open(sys.argv[1]):
    a, t = map(int, line.split())
    if a > 0 or not plain(-a) or not plain(t): continue
    if t == 0: rows.append((-a, 0))        # ignored when comparing
    else: classes.setdefault(t, {t}).add(-a)
for members in classes.values():
    # The lower-case member is the value macOS sorts by. Georgian's modern lower case is newer
    # than HFS+, so fall back to the highest code, which is the lower-case one there.
    low = [m for m in members if any(chr(o).lower() == chr(m) for o in members if o != m)] or [max(members)]
    assert len(low) == 1, members
    rows += [(m, low[0]) for m in members if m != low[0]]
print(len(rows), 'entries,', len(classes), 'classes')
rows.sort()
with open(sys.argv[2], 'w') as f:
    f.write('// Measured on macOS with tools/measure_fold.py. Do not edit.\nstatic const Upper kHfsFold[] = {\n')
    for i in range(0, len(rows), 8): f.write('  ' + ' '.join('{0x%04x,0x%04x},' % r for r in rows[i:i+8]) + '\n')
    f.write('};\n')
