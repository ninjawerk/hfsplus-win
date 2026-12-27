#!/bin/bash
# mac_fixture.sh <image>: adds the kinds of items a Mac creates and Windows does not.
set -euo pipefail
mnt=$(mktemp -d)
hdiutil attach -nobrowse -noverify -mountpoint "$mnt" -imagekey diskimage-class=CRawDiskImage "$1" >/dev/null 2>&1
trap 'hdiutil detach "$mnt" -quiet || { sleep 1; hdiutil detach "$mnt" -force -quiet; }; rmdir "$mnt"' EXIT
python3 -I - "$mnt" <<'P'
import os, subprocess, sys, tempfile
src = tempfile.NamedTemporaryFile(delete=False); src.write(b'compress me ' * 20000); src.close()
os.chdir(sys.argv[1])
def w(p, b):
    with open(p, 'wb') as f: f.write(b)
os.makedirs('mac/real/sub')
os.chdir('mac')
w('real/a.txt', b'hello from mac')
w('real/sub/b.txt', b'deeper')
os.symlink('real/a.txt', 'link-file'); os.symlink('real/sub', 'link-dir'); os.symlink('/usr/bin/python3', 'link-abs')
w('hard1', b'shared contents'); os.link('hard1', 'hard2')
w('attrs', b'x' * 5000)
subprocess.run(['xattr', '-w', 'small', 'v', 'attrs'], check=True)
subprocess.run(['xattr', '-wx', 'big', (b'\xab' * 60000).hex(), 'attrs'], check=True)
w('attrs/..namedfork/rsrc', b'R' * 70000)
w('colon:name', b'slash in finder'); w('caf\u00e9', b'accent')
w('Case', b'first'); w('case', b'second')
subprocess.run(['ditto', '--hfsCompression', src.name, 'packed'], check=True)
os.remove(src.name)
P
