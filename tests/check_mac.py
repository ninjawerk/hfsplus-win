#!/usr/bin/env python3
"""check_mac.py <image> [manifest]

Lets macOS mount the image (replaying its journal if needed) and, given a manifest from the
stress test, compares every name, size and byte. Without one it only proves the volume mounts
and reads back completely.
"""
import hashlib, os, stat, subprocess, sys, tempfile
img, manifest = sys.argv[1], sys.argv[2] if len(sys.argv) > 2 else None
mnt = tempfile.mkdtemp()
args = ['hdiutil', 'attach', '-nobrowse', '-noverify', '-mountpoint', mnt, '-imagekey', 'diskimage-class=CRawDiskImage', img]
if manifest: args.insert(2, '-readonly')
p = subprocess.run(args, capture_output=True, text=True)
if p.returncode:
    sys.exit(f'macOS could not mount {img}: {p.stderr[-300:]}')
err = []
SYSTEM = {b'.fseventsd', b'.Trashes', b'.Spotlight-V100', b'.metadata_never_index', b'.TemporaryItems'}
try:
    root = os.fsencode(mnt)
    if manifest:
        want = {}
        for line in open(manifest, 'rb').read().split(b'\n'):
            if line:
                k, size, h, path = line.split(b'\t', 3)
                want[path] = (k, int(size), h if h.startswith(b'sha256:') else int(h))
        got = set()
        contents = {}
        # Working relative to each folder keeps very long paths usable.
        for d, ds, fs, fd in os.fwalk(root):
            for n in ds + fs:
                p = os.path.relpath(os.path.join(d, n), root)
                got.add(p)
                if os.path.islink(os.path.join(d, n)): contents[p] = b''
                elif n in ds: contents[p] = None
                elif p.split(b'/')[0] not in SYSTEM:
                    with open(os.open(n, os.O_RDONLY, dir_fd=fd), 'rb') as f: contents[p] = f.read()
        # The manifest writes the on-disk '/' as '/'; macOS shows it as ':'.
        want = {k.replace(b'\xef\x80\xaf', b':'): v for k, v in want.items()}
        extra = {g for g in got if g.split(b'/')[0] not in SYSTEM} - set(want)
        if extra or set(want) - got: err.append(f'names differ: missing {list(set(want) - got)[:3]} extra {list(extra)[:3]}')
        M = (1 << 64) - 1
        for path, (k, size, h) in want.items():
            if path not in got or path.split(b'/')[0] in SYSTEM: continue
            if (k == b'd') != (contents[path] is None): err.append(f'kind {path}'); continue
            if k in b'dlx': continue   # links and files Windows could not read: presence is enough
            data = contents[path]
            if len(data) != size: err.append(f'size {path} {len(data)} {size}'); continue
            if isinstance(h, bytes):
                if h != b'sha256:' + hashlib.sha256(data).hexdigest().encode(): err.append(f'contents {path}')
            elif size <= 60000:
                x = 1469598103934665603
                for c in data: x = ((x ^ c) * 1099511628211) & M
                if x != h: err.append(f'contents {path}')
    else:
        for d, ds, fs, fd in os.fwalk(root, onerror=lambda e: err.append(str(e)) if os.fsencode(e.filename).split(b'/')[-1] not in SYSTEM else None):
            for n in fs:
                if (d == root and n in SYSTEM) or stat.S_ISLNK(os.lstat(n, dir_fd=fd).st_mode): continue
                with open(os.open(n, os.O_RDONLY, dir_fd=fd), 'rb') as f: f.read()
finally:
    subprocess.run(['hdiutil', 'detach', mnt, '-quiet']).returncode and subprocess.run(['hdiutil', 'detach', mnt, '-force', '-quiet'])
    os.rmdir(mnt)
if err: sys.exit(f'{img}: ' + '; '.join(err[:5]))
