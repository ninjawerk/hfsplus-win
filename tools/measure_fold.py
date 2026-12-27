#!/usr/bin/env python3
"""measure_fold.py <mounted case-insensitive HFS+ folder> <out.inc> <out.tsv>

Finds out how macOS compares names on case-insensitive HFS+ by creating one file per
character and seeing which ones collide. The tsv maps file IDs to characters.
"""
import os, sys
d, inc, tsv = sys.argv[1:4]
os.chdir(d)
base = 'x'
os.close(os.open(base, os.O_CREAT | os.O_EXCL))
ids, order = {os.stat(base).st_ino: 0}, []
fold = {}
for c in list(range(0x61, 0x7B)) + list(range(0x80, 0xD800)) + list(range(0xE000, 0x10000)):
    if 0xAC00 <= c <= 0xD7A3 and c % 97: continue
    n = base + chr(c)
    try:
        os.close(os.open(n, os.O_CREAT | os.O_EXCL))
        ids[os.stat(n).st_ino] = c
    except FileExistsError:
        fold[c] = ids[os.stat(n).st_ino]
    except OSError as e:
        print('skipped U+%04X: %s' % (c, e))
with open(tsv, 'w') as f:
    for i, c in ids.items(): f.write('%d\t%d\n' % (i, c))
    for c, t in fold.items(): f.write('-%d\t%d\n' % (c, t))
print(len(ids), 'files', len(fold), 'collisions')
