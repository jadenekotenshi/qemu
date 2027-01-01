#!/usr/bin/env python3
"""qnx2fs - read and write QNX 2.x filesystems (floppies and hard disk partitions) on the host.

  qnx2fs.py info    IMAGE
  qnx2fs.py ls      IMAGE [path]          list files (attr/perms, owner, size, date)
  qnx2fs.py md5     IMAGE
  qnx2fs.py cat     IMAGE path
  qnx2fs.py extract IMAGE hostdir
  qnx2fs.py check   IMAGE                 compare the bitmap with the files
  qnx2fs.py put     IMAGE hostfile|hostdir path [-x] [-t]   copy a file or a tree in
  qnx2fs.py mkdir   IMAGE path
  qnx2fs.py rm      IMAGE path [-r]
  qnx2fs.py zero    IMAGE                 fill the free blocks with zeros (deleted files are gone then)

-o N    the filesystem starts at byte N (default: the QNX partition, or 0 for a floppy)
-x      make the files executable (default: QNX programs are found by their load header)
-t      text: turn LF into the QNX 2 line end, RS (0x1e)

The format is in the QNX 2.1 Technical Notes, chapter 3: block 1 holds the root's directory
entry, block 2 on the bitmap, then files made of extents with a 16-byte header each."""
import argparse, hashlib, os, struct, sys, time

EPOCH = 315532800                   # 1980-01-01 UTC
READ, WRITE, APPEND, EXEC, MODIFY, DIR = 1, 2, 4, 8, 16, 32
ENT = '<BiiiHBBHIBBBBHH17s'         # 48 bytes
FREE_BIAS = 1024                    # every entry on real disks counts 1024 more free bytes
MAX_EXTENT = 128                    # blocks; QNX itself makes 64 KB extents


class FS:
    def __init__(s, fn, off=None, write=False):
        s.f = open(fn, 'r+b' if write else 'rb')
        s.size = os.path.getsize(fn)
        s.off = s._find() if off is None else off
        _, _, n, bound = struct.unpack('<4i', s.blk(2)[:16])
        if s.blk(2)[:8] != bytes(8) or not 0 < n <= (bound + 1) * 512:
            raise SystemExit('%s: no QNX 2 filesystem at byte %d' % (fn, s.off))
        s.nblks, s.root = n * 8, 2 + bound + 1
        s.bm = bytearray(s.data(2)) if write else None
        s.hint = s.root

    def _find(s):
        s.f.seek(0)
        b = s.f.read(512)
        if b[510:512] == b'\x55\xaa' and s.size > 3 << 20:
            for i in range(4):
                e = b[446 + 16 * i:462 + 16 * i]
                if e[4] in (7, 8, 9):
                    return struct.unpack_from('<I', e, 8)[0] * 512
        return 0

    # ---- blocks and extents
    def blk(s, n, c=1):
        s.f.seek(s.off + (n - 1) * 512)
        return s.f.read(512 * c)

    def wblk(s, n, d):
        s.f.seek(s.off + (n - 1) * 512)
        s.f.write(d)

    def extents(s, first):
        n, seen = first, set()
        while n:
            if n in seen:
                raise IOError('extent loop at %x' % n)
            seen.add(n)
            h = s.blk(n)
            if n < 1 or len(h) < 16:
                raise IOError('block %x is off the disk' % n)
            _, nxt, size, bound = struct.unpack_from('<4i', h)
            if bound < 0 or size < 0 or size > (bound + 1) * 512:
                raise IOError('bad extent %x' % n)
            yield n, size, bound + 1
            n = nxt

    def data(s, first):
        return b''.join(s.blk(n, c)[16:16 + z] for n, z, c in s.extents(first))

    # ---- directories
    @staticmethod
    def entry(d):
        v = struct.unpack(ENT, d)
        k = 'stat first last blks nx owner group free sec type gperms perms attr d1 d2 name'.split()
        e = dict(zip(k, v))
        e['name'] = e['name'].split(b'\0')[0].decode('latin1')
        return e

    @staticmethod
    def pack(e):
        v = [e[k] for k in 'stat first last blks nx owner group free sec type gperms perms attr d1 d2'.split()]
        return struct.pack(ENT, *v, e['name'].encode('latin1')[:16])

    def dirhdr(s, first):
        return 6 if struct.unpack_from('<H', s.data(first), 2)[0] & 0x8000 else 4

    def readdir(s, first):
        d, o, i = s.data(first), s.dirhdr(first), 0
        while o + 48 <= len(d):
            if d[o]:
                e = s.entry(d[o:o + 48])
                e['index'] = i
                yield e
            o += 48
            i += 1

    def walk(s, first=None, path=''):
        for e in s.readdir(first or s.root):
            yield path + '/' + e['name'], e
            if e['attr'] & DIR:
                try:
                    yield from s.walk(e['first'], path + '/' + e['name'])
                except (IOError, struct.error) as x:
                    print('!!', path, e['name'], x, file=sys.stderr)

    def lookup(s, path):
        cur = dict(first=s.root, attr=DIR, name='/', parent=None)
        for p in [x for x in path.split('/') if x]:
            if not cur['attr'] & DIR:
                return None
            for e in s.readdir(cur['first']):
                if e['name'] == p:
                    e['parent'] = cur
                    cur = e
                    break
            else:
                return None
        return cur

    # ---- writing
    def used(s, n):
        return s.bm[(n - 1) >> 3] >> ((n - 1) & 7) & 1

    def mark(s, n, c, on):
        for b in range(n - 1, n - 1 + c):
            if on:
                s.bm[b >> 3] |= 1 << (b & 7)
            else:
                s.bm[b >> 3] &= ~(1 << (b & 7))

    def alloc(s, want):
        """The first free run of want blocks, or else the longest one."""
        best = (0, 0)
        for start in (s.hint, s.root):
            n = start
            while n <= s.nblks:
                if (n - 1) & 7 == 0 and s.bm[(n - 1) >> 3] == 0xff:
                    n += 8
                    continue
                if s.used(n):
                    n += 1
                    continue
                m = n
                while m <= s.nblks and m - n < want and not s.used(m):
                    m += 1
                if m - n == want:
                    s.mark(n, want, 1)
                    s.hint = m
                    return n, want
                best = max(best, (m - n, n))
                n = m
        if not best[0]:
            raise SystemExit('the disk is full')
        s.mark(best[1], best[0], 1)
        return best[1], best[0]

    def flush(s):
        o = 0
        for n, z, c in s.extents(2):
            s.f.seek(s.off + (n - 1) * 512 + 16)
            s.f.write(s.bm[o:o + z])
            o += z
        s.f.flush()

    def store(s, d):
        """Write d as a new chain of extents: (first, last, blocks, extents)."""
        runs, left = [], len(d)
        while left > 0 or not runs:
            n, c = s.alloc(max(1, min(MAX_EXTENT, (left + 16 + 511) // 512)))
            z = min(left, c * 512 - 16)
            runs.append((n, c, z))
            left -= z
        o = 0
        for i, (n, c, z) in enumerate(runs):
            prev = runs[i - 1][0] if i else 0
            nxt = runs[i + 1][0] if i + 1 < len(runs) else 0
            s.wblk(n, (struct.pack('<4i', prev, nxt, z, c - 1) + d[o:o + z]).ljust(c * 512, b'\0'))
            o += z
        return runs[0][0], runs[-1][0], sum(r[1] for r in runs), len(runs)

    @staticmethod
    def olddate(t):
        """The date as QNX 1 keeps it, which FILES shows: 4 bits of year, so 1995 at most."""
        g = time.gmtime(t)
        y = min(max(g.tm_year - 1980, 0), 15)
        return ((y << 12) | (g.tm_mon << 8) | (g.tm_mday << 1) | (g.tm_hour >= 12),
                g.tm_hour % 12 * 3600 + g.tm_min * 60 + min(g.tm_sec, 59))

    def newentry(s, name, chain, size, t, attr, perms, gperms):
        first, last, blks, nx = chain
        d1, d2 = s.olddate(t)
        return dict(stat=0x50, first=first, last=last, blks=blks - 1, nx=nx, owner=255, group=255,
                    free=(blks * 512 - 16 * nx - size + FREE_BIAS) & 0xffff,
                    sec=max(0, int(t) - EPOCH), type=0, gperms=gperms, perms=perms, attr=attr,
                    d1=d1, d2=d2, name=name)

    def _dirpos(s, first, off):
        """Disk byte of byte off of a file."""
        for n, z, c in s.extents(first):
            if off < z:
                return s.off + (n - 1) * 512 + 16 + off
            off -= z
        raise IOError('past the end')

    def _wfile(s, first, off, d):
        for i, b in enumerate(d):
            s.f.seek(s._dirpos(first, off + i))
            s.f.write(bytes([b]))

    def setentry(s, parent, index, raw):
        s._wfile(parent['first'], s.dirhdr(parent['first']) + 48 * index, raw)

    def grow(s, d):
        """Add one block of empty entries to directory d and fix its own entry."""
        # entries run on across blocks and extents; only the last extent may be part full
        ex, h = list(s.extents(d['first'])), s.dirhdr(d['first'])
        n, z, c = ex[-1]
        size, full = sum(x[1] for x in ex), c * 512 - 16
        prev = ex[-2][0] if len(ex) > 1 else 0
        room = (size + full - z - h) // 48 * 48 + h - size
        fits = room >= 48
        z2 = z + room if fits else full
        s.f.seek(s.off + (n - 1) * 512 + 16 + z)
        s.f.write(bytes(full - z))              # deleted entries may be left there
        m = 0
        if not fits:
            m, _ = s.alloc(1)
            total = size + full - z
            s.wblk(m, struct.pack('<4i', n, 0, (total + 496 - h) // 48 * 48 + h - total, 0) + bytes(496))
        s.wblk(n, struct.pack('<4i', prev, m, z2, c - 1))
        ex = list(s.extents(d['first']))
        size, blks = sum(x[1] for x in ex), sum(x[2] for x in ex)
        fix = dict(last=ex[-1][0], blks=blks - 1, nx=len(ex),
                   free=(blks * 512 - 16 * len(ex) - size + FREE_BIAS) & 0xffff)
        if d.get('parent') is None:
            b = bytearray(s.blk(1))
            struct.pack_into('<iiH', b, 0x44 + 5, fix['last'], fix['blks'], fix['nx'])
            struct.pack_into('<H', b, 0x44 + 17, fix['free'])
            s.wblk(1, bytes(b))
        else:
            d.update(fix)
            s.setentry(d['parent'], d['index'], s.pack(d))

    def link(s, d, e):
        """Put entry e in directory d; its index."""
        for _ in range(2):
            raw, h = s.data(d['first']), s.dirhdr(d['first'])
            for i in range((len(raw) - h) // 48):
                if not raw[h + 48 * i]:
                    s.setentry(d, i, s.pack(e))
                    return i
            s.grow(d)
        raise IOError('no room in the directory')

    def mkdir(s, path, t=None, entries=10):
        e = s.lookup(path)
        if e:
            return e
        up, name = path.rstrip('/').rsplit('/', 1)
        if len(name) > 16:
            raise SystemExit('name too long: ' + name)
        d = s.mkdir(up) if up else s.lookup('/')
        blks = max(1, (4 + 48 * entries + 16 + 511) // 512)
        size = 4 + (blks * 512 - 16 - 4) // 48 * 48
        chain = s.store(bytes(size))
        e = s.newentry(name, chain, size, t or time.time(), 0x35, 0x21, 0x21)
        i = s.link(d, e)
        if d['first'] > 0xffff:
            raise SystemExit('parent above block 65535: ' + path)
        s._wfile(e['first'], 0, struct.pack('<HH', d['first'], i))
        e['parent'], e['index'] = d, i
        return e

    def rm(s, path, rec=False):
        e = s.lookup(path)
        if not e or e.get('parent') is None:
            return
        if e['attr'] & DIR:
            kids = list(s.readdir(e['first']))
            if kids and not rec:
                raise SystemExit(path + ' is not empty')
            for k in kids:
                s.rm(path.rstrip('/') + '/' + k['name'], True)
        for n, z, c in list(s.extents(e['first'])):
            s.mark(n, c, 0)
        s.setentry(e['parent'], e['index'], bytes(48))
        s.hint = s.root

    def put(s, path, d, t=None, ex=None, perms=None):
        old = s.lookup(path)
        if old:
            s.rm(path)
        up, name = path.rsplit('/', 1)
        if len(name) > 16:
            raise SystemExit('name too long: ' + name)
        p = s.mkdir(up) if up else s.lookup('/')
        attr, pm, gp = perms or ((0x1f, 9, 9) if ex else (0x17, 1, 1))
        s.link(p, s.newentry(name, s.store(d), len(d), t or time.time(), attr, pm, gp))


def when(e):
    return time.strftime('%Y-%m-%d %H:%M', time.gmtime(EPOCH + e['sec'])) if e['sec'] else '-'


def is_program(d):
    """QNX 2 load modules start with 0x01, a flag byte and the two segment sizes."""
    return len(d) > 64 and d[0] == 1


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('cmd', choices='info ls md5 cat extract check put mkdir rm zero'.split())
    p.add_argument('image')
    p.add_argument('args', nargs='*')
    p.add_argument('-o', type=int)
    p.add_argument('-x', action='store_true')
    p.add_argument('-t', action='store_true')
    p.add_argument('-r', action='store_true')
    a = p.parse_args()
    fs = FS(a.image, a.o, a.cmd in ('put', 'mkdir', 'rm', 'zero'))
    if a.cmd == 'info':
        used = sum(bin(x).count('1') for x in fs.data(2))
        print('offset %d, %d blocks (%.1f MB), %d used, %d free, root directory at block %d'
              % (fs.off, fs.nblks, fs.nblks / 2048, used, fs.nblks - used, fs.root))
    elif a.cmd in ('ls', 'md5', 'extract'):
        for path, e in fs.walk():
            isdir = e['attr'] & DIR
            err = ''
            try:
                d = b'' if isdir else fs.data(e['first'])
            except (IOError, struct.error) as x:
                d, err = b'', ' !! ' + str(x)
            if a.cmd == 'ls':
                if not a.args or path.startswith(a.args[0]):
                    print('%02x/%02x/%02x %3d,%-3d %9d %-16s %s%s%s' % (e['attr'], e['perms'], e['gperms'], e['owner'],
                          e['group'], len(d), when(e), path, '/' if isdir else '', err))
            elif a.cmd == 'md5':
                if not isdir:
                    print(hashlib.md5(d).hexdigest(), len(d), when(e), path)
            else:
                dst = os.path.join(a.args[0], path.lstrip('/').replace('..', '__'))
                os.makedirs(dst if isdir else os.path.dirname(dst) or '.', exist_ok=True)
                if not isdir:
                    with open(dst, 'wb') as f:
                        f.write(d)
                    if e['sec']:
                        os.utime(dst, (EPOCH + e['sec'],) * 2)
    elif a.cmd == 'cat':
        e = fs.lookup(a.args[0])
        if not e:
            raise SystemExit('no such file')
        sys.stdout.buffer.write(fs.data(e['first']))
    elif a.cmd == 'check':
        bm, own, bad = fs.data(2), {}, 0
        def claim(first, name):
            nonlocal bad
            for n, z, c in fs.extents(first):
                for b in range(n, n + c):
                    if b in own:
                        bad += 1
                        print('block %x is in %s and in %s' % (b, own[b], name))
                    own[b] = name
        claim(2, '/bitmap')
        claim(fs.root, '/')
        for path, e in fs.walk():
            if path != '/bitmap':
                claim(e['first'], path)
            x = list(fs.extents(e['first']))
            if path != '/bitmap' and (x[-1][0] != e['last'] or len(x) != e['nx'] or sum(i[2] for i in x) - 1 != e['blks']):
                bad += 1
                print('entry does not match the extents:', path)
        lost = [b for b in range(2, fs.nblks) if bm[(b - 1) >> 3] >> ((b - 1) & 7) & 1 and b not in own]
        miss = [b for b in own if not bm[(b - 1) >> 3] >> ((b - 1) & 7) & 1]
        print('%d blocks in files, %d marked but in no file, %d in files but not marked, %d other errors'
              % (len(own), len(lost), len(miss), bad))
        sys.exit(1 if bad or miss else 0)
    elif a.cmd == 'mkdir':
        fs.mkdir(a.args[0])
        fs.flush()
    elif a.cmd == 'rm':
        fs.rm(a.args[0], a.r)
        fs.flush()
    elif a.cmd == 'zero':
        bm, z = fs.data(2), 0
        for b in range(2, fs.nblks):
            if not bm[(b - 1) >> 3] >> ((b - 1) & 7) & 1 and any(fs.blk(b)):
                fs.wblk(b, bytes(512))
                z += 1
        print(z, 'free blocks had data')
    elif a.cmd == 'put':
        src, dst = a.args
        todo = []
        if os.path.isdir(src):
            for base, dirs, files in os.walk(src):
                dirs.sort()
                rel = os.path.relpath(base, src)
                t = dst.rstrip('/') + ('' if rel == '.' else '/' + rel)
                if t:
                    fs.mkdir(t, os.path.getmtime(base), max(10, len(files) + len(dirs)))
                todo += [(os.path.join(base, f), t + '/' + f) for f in sorted(files) if not f.startswith('._')]
        else:
            todo = [(src, dst)]
        for h, q in todo:
            d = open(h, 'rb').read()
            if a.t:
                d = d.replace(b'\r\n', b'\n').replace(b'\n', b'\x1e')
            fs.put(q, d, os.path.getmtime(h), a.x or is_program(d))
        fs.flush()
        print(len(todo), 'files')


if __name__ == '__main__':
    main()
