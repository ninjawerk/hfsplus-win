"""windows_test.py <hfsplus.exe> <image> <manifest out> <image|disk>

Mounts a Mac-made volume on Windows, uses it hard through normal Windows calls, ejects it, mounts
it again to check everything, and writes a manifest for check_mac.py. "disk" attaches the image as
a virtual disk, so the raw-disk code runs as it would for a USB drive.
"""
import concurrent.futures, ctypes, hashlib, mmap, os, random, shutil, struct, subprocess, sys, threading, time, traceback, unicodedata
sys.stdout.reconfigure(encoding='utf-8', errors='backslashreplace')
exe, image, manifest, how = sys.argv[1:5]
image = os.path.abspath(image)
R = 'R:\\'
rnd = random.Random(5)
want = {}   # path relative to R:\ -> bytes

def ps(cmd):
    p = subprocess.run(['powershell', '-NoProfile', '-Command', cmd], capture_output=True, text=True)
    if p.returncode: sys.exit(f'{cmd}\n{p.stdout}{p.stderr}')
    return p.stdout.strip()

vhd, args = None, ['--image', image]
if how == 'disk':
    size = os.path.getsize(image)
    vhd = image + '.vhd'
    shutil.copyfile(image, vhd)
    foot = struct.pack('>8sIIQI4sI4sQQ', b'conectix', 2, 0x10000, 0xFFFFFFFFFFFFFFFF, 0, b'test', 0x10000, b'Wi2k', size, size)
    foot += struct.pack('>HBB', min(65535, size // 512 // 16 // 63), 16, 63) + struct.pack('>I', 2)
    foot += b'\0' * 4 + bytes(range(16)) + b'\0' * 428
    foot = foot[:64] + struct.pack('>I', ~sum(foot) & 0xFFFFFFFF) + foot[68:]
    assert len(foot) == 512
    with open(vhd, 'ab') as f: f.write(foot)
    n = ps(f'(Mount-DiskImage -ImagePath "{vhd}" -Access ReadWrite -NoDriveLetter -PassThru | Get-DiskImage).Number')
    print('attached as disk', n)
    ps(f'$d = Get-Disk {n}; if ($d.IsOffline) {{ Set-Disk {n} -IsOffline $false }}; if ($d.IsReadOnly) {{ Set-Disk {n} -IsReadOnly $false }}')
    args = ['--disk', n]
    print(subprocess.run([exe, '--list'], capture_output=True, text=True, encoding='utf-8').stdout)

def mount():
    p = subprocess.Popen([exe, '--drive', 'R', *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding='utf-8')
    lines = []
    threading.Thread(target=lambda: [lines.append(l) for l in p.stdout], daemon=True).start()
    for _ in range(100):
        if os.path.exists(R) or p.poll() is not None: break
        time.sleep(0.2)
    if not os.path.exists(R): sys.exit('did not mount: ' + ''.join(lines))
    return p, lines
def eject(p, lines):
    p.stdin.write('\n'); p.stdin.flush()
    rc = p.wait(60); time.sleep(0.5)
    print(''.join(lines))
    assert rc == 0 and 'safe to unplug' in ''.join(lines), rc

def put(rel, data):
    with open(R + rel, 'wb') as f:
        i = 0
        while i < len(data):
            n = rnd.randint(1, 300000); f.write(data[i:i + n]); i += n
    want[rel] = data
def get(rel):
    with open(R + rel, 'rb') as f: return f.read()
def check_all():
    for rel, data in want.items():
        got = get(rel)
        assert got == data, f'{rel}: {len(got)} bytes, expected {len(data)}'

def mac_items():
    # What the Mac wrote
    assert get('mac\\real\\a.txt') == b'hello from mac'
    assert get('mac\\link-file') == b'hello from mac'
    assert get('mac\\link-dir\\b.txt') == b'deeper'
    assert not os.path.exists(R + 'mac\\link-abs') and os.path.lexists(R + 'mac\\link-abs')
    assert get('mac\\hard1') == get('mac\\hard2') == b'shared contents'
    assert get('mac\\caf\u00e9') == b'accent' and get('mac\\colon\uf02fname') == b'slash in finder'
    twins = sorted(n for n in os.listdir(R + 'mac') if n.lower().startswith('case'))
    assert len(twins) == 2 and {get('mac\\' + n) for n in twins} == {b'first', b'second'}, twins
    for bad in (lambda: get('mac\\packed'), lambda: os.remove(R + 'mac\\hard1'), lambda: os.rmdir(R + 'mac\\real')):
        try: bad()
        except OSError: pass
        else: raise AssertionError('should have been refused')

def names():
    # Everyday use
    os.makedirs(R + 'win\\a\\b\\c')
    for i, n in enumerate([0, 1, 511, 512, 4095, 4096, 4097, 65536, 1000003, 9000001]): put(f'win\\size{i}.bin', rnd.randbytes(n))
    put('win\\\u00e5\u00e4\u00f6 \ud55c\uae00 \u1e69.txt', b'unicode')
    assert get('WIN\\\u00c5\u00c4\u00d6 \ud55c\uae00 \u1e68.TXT') == b'unicode'
    assert get('win\\a\u030aa\u0308o\u0308 \ud55c\uae00 \u1e69.txt') == b'unicode'
    # Both spellings reach one file, also while it is open
    with open(R + 'win\\\u00e5\u00e4\u00f6 \ud55c\uae00 \u1e69.txt', 'r+b') as f:
        f.write(b'UNI'); f.flush()
        assert get('win\\a\u030aa\u0308o\u0308 \ud55c\uae00 \u1e69.txt') == b'UNIcode'
        f.seek(0); f.write(b'uni')
    os.mkdir(R + 'win\\de\u0301p'); put('win\\d\u00e9p\\in.txt', b'inside'); assert get('win\\de\u0301p\\in.txt') == b'inside'
    os.rename(R + 'win\\d\u00e9p\\in.txt', R + 'win\\de\u0301p\\e\u0301.txt'); want['win\\d\u00e9p\\\u00e9.txt'] = want.pop('win\\d\u00e9p\\in.txt')
    assert get('win\\d\u00e9p\\\u00e9.txt') == b'inside'
    os.rename(R + 'win\\d\u00e9p', R + 'win\\o\u0301'); want['win\\\u00f3\\\u00e9.txt'] = want.pop('win\\d\u00e9p\\\u00e9.txt')
    assert get('win\\\u00f3\\\u00e9.txt') == get('win\\o\u0301\\\u00e9.txt') == b'inside'
    with open(R + 'mac\\hard1', 'rb') as x, open(R + 'mac\\hard2', 'rb') as y: assert x.read() == y.read() == b'shared contents'
    # As unzipping an archive made on a Mac does
    with open(R + 'win\\re\u0301sume\u0301.txt', 'wb') as f: f.write(b'decomposed')
    os.utime(R + 'win\\re\u0301sume\u0301.txt', (1400000000, 1400000000))
    want['win\\r\u00e9sum\u00e9.txt'] = b'decomposed'
    assert 'r\u00e9sum\u00e9.txt' in os.listdir(R + 'win')
    deep = 'win\\' + '\\'.join(['d' * 60] * 6)
    os.makedirs('\\\\?\\' + R + deep)
    with open('\\\\?\\' + R + deep + '\\f.txt', 'wb') as f: f.write(b'deep')
    assert open('\\\\?\\' + R + deep + '\\f.txt', 'rb').read() == b'deep'

def renames():
    # rename, replace, change of case, move
    put('win\\x.tmp', b'new'); put('win\\x.txt', b'old' * 5000); get('win\\x.txt')
    os.replace(R + 'win\\x.tmp', R + 'win\\x.txt'); want['win\\x.txt'] = want.pop('win\\x.tmp')
    os.rename(R + 'win\\x.txt', R + 'win\\X.txt'); want['win\\X.txt'] = want.pop('win\\x.txt')
    assert 'X.txt' in os.listdir(R + 'win')
    os.rename(R + 'win\\size8.bin', R + 'win\\a\\b\\c\\moved.bin'); want['win\\a\\b\\c\\moved.bin'] = want.pop('win\\size8.bin')
    os.rename(R + 'win\\a\\b', R + 'win\\b2')
    for k in list(want):
        if k.startswith('win\\a\\b\\'): want['win\\b2\\' + k[8:]] = want.pop(k)
    try: os.rename(R + 'win\\b2', R + 'win\\b2\\c\\self')
    except OSError: pass
    else: raise AssertionError('moved a folder into itself')

def contents():
    # append, truncate, extend, random access, memory mapping
    d = bytearray(want['win\\size9.bin'])
    with open(R + 'win\\size9.bin', 'ab') as f: f.write(b'tail'); d += b'tail'
    with open(R + 'win\\size9.bin', 'r+b') as f:
        for _ in range(200):
            o = rnd.randrange(len(d)); b = rnd.randbytes(rnd.randint(1, 20000)); f.seek(o); f.write(b); d[o:o + len(b)] = b
        f.truncate(5000000); del d[5000000:]
        f.truncate(5100000); d += bytes(100000)
    with open(R + 'win\\size9.bin', 'r+b') as f, mmap.mmap(f.fileno(), 0) as m: m[123456:123460] = b'MMAP'
    d[123456:123460] = b'MMAP'; want['win\\size9.bin'] = bytes(d)

def attributes():
    # times and attributes
    os.utime(R + 'win\\size1.bin', (1500000000, 1400000000)); assert os.path.getmtime(R + 'win\\size1.bin') == 1400000000
    subprocess.run(['attrib', '+R', '+H', R + 'win\\size2.bin'], check=True)
    assert os.stat(R + 'win\\size2.bin').st_file_attributes & 3 == 3
    try: open(R + 'win\\size2.bin', 'wb'); raise AssertionError('read-only file was writable')
    except PermissionError: pass
    subprocess.run(['attrib', '-R', '-H', R + 'win\\size2.bin'], check=True)

def programs():
    # A real program tree with robocopy, then a git repository
    src = os.path.join(os.path.dirname(os.__file__), 'encodings'); lib = os.path.join(os.path.dirname(os.__file__), 'email')
    for s, t in ((src, 'enc'), (lib, 'email')):
        r = subprocess.run(['robocopy', s, R + 'win\\' + t, '/E', '/MT:8', '/NFL', '/NDL', '/NJH', '/XD', '__pycache__'], capture_output=True, text=True)
        assert r.returncode < 8, r.stdout
        for a, ds, fs in os.walk(s):
            ds[:] = [x for x in ds if x != '__pycache__']
            for f in fs:
                rel = os.path.relpath(os.path.join(a, f), s); want[f'win\\{t}\\{rel}'] = open(os.path.join(a, f), 'rb').read()
    g = ['git', '-c', 'user.name=t', '-c', 'user.email=t@example.com', '-c', 'safe.directory=*', '-C', R + 'win\\enc']
    for c in (['init', '-q'], ['add', '.'], ['commit', '-qm', 'x'], ['gc', '-q'], ['fsck', '--strict'], ['status', '--porcelain']):
        r = subprocess.run(g + c, capture_output=True, text=True); assert r.returncode == 0, (c, r.stderr)

def threads():
    # Many threads at once
    def work(t):
        q = random.Random(t); mine = {}
        os.makedirs(R + f'win\\t{t}')
        for i in range(60):
            n = f'win\\t{t}\\{q.randrange(25)}'
            if n in mine and q.random() < 0.3: os.remove(R + n); del mine[n]; continue
            b = q.randbytes(q.randrange(150000))
            with open(R + n, 'wb') as f: f.write(b)
            mine[n] = b
            k = q.choice(list(mine)); assert get(k) == mine[k], k
        return mine
    with concurrent.futures.ThreadPoolExecutor(8) as ex:
        for m in ex.map(work, range(8)): want.update(m)

def full_disk():
    global still_open
    # A full disk must give an error and leave the rest alone
    free = shutil.disk_usage(R).free
    try:
        with open(R + 'win\\full', 'wb') as f:
            for _ in range(free // 1000000 + 20): f.write(rnd.randbytes(1000000))
        raise AssertionError('no disk-full error')
    except OSError: pass
    os.remove(R + 'win\\full')
    still_open = f = open(R + 'win\\still-open', 'wb'); f.write(b'written, never closed'); f.flush()
    want['win\\still-open'] = b'written, never closed'

failed = []
def step(f):
    t = time.time()
    try: f(); print(f'ok   {f.__name__} {time.time() - t:.1f}s', flush=True)
    except BaseException: failed.append(f.__name__); print(f'FAIL {f.__name__}'); traceback.print_exc(file=sys.stdout); sys.stdout.flush()

p, lines = mount()
try:
    for f in (mac_items, names, renames, contents, attributes, check_all, programs, threads, full_disk, check_all): step(f)
finally:
    eject(p, lines)
p, lines = mount()
try:
    print('after ejecting and mounting again:'); step(check_all)
    with open(manifest, 'wb') as out:
        for a, ds, fs in os.walk('\\\\?\\' + R):
            for n in ds + fs:
                full = os.path.join(a, n); rel = os.path.relpath(full, '\\\\?\\' + R)
                if '~' in n and rel.startswith('mac\\'): n2 = n.split('~')[0]; rel = os.path.join(os.path.dirname(rel), n2)
                kind, size, h = 'f', 0, b'0'
                if os.path.islink(full): kind = 'l'
                elif n in ds: kind = 'd'
                else:
                    try: data = open(full, 'rb').read(); size = len(data); h = b'sha256:' + hashlib.sha256(data).hexdigest().encode()
                    except OSError: kind = 'x'
                name = unicodedata.normalize('NFD', rel.replace('\\', '/')).encode()
                out.write(kind.encode() + b'\t%d\t' % size + h + b'\t' + name + b'\n')
finally:
    eject(p, lines)
if vhd:
    ps(f'Dismount-DiskImage -ImagePath "{vhd}"')
    size = os.path.getsize(image)
    with open(vhd, 'rb') as a, open(image, 'wb') as b:
        left = size
        while left: c = a.read(min(left, 1 << 20)); b.write(c); left -= len(c)
if failed: sys.exit('failed: ' + ', '.join(failed))
print('PASSED', how)
