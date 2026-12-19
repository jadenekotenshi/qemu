#!/usr/bin/env python3
# Make Acorn media that keep RISC OS file types: an 800K ADFS D-format
# floppy, or a CD image that CDFS reads with its ARCHIMEDES extension.
#
# Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
#
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Usage:
#   mkmedia.py adfs [-n NAME] OUT.adf SOURCE...
#   mkmedia.py iso  [-n NAME] OUT.iso SOURCE...
#
# Each SOURCE is a zip file, a directory or a single file; their contents
# are merged into the root of the new disc, or into $.A.B for "SOURCE@A/B".
# "ZIP#PATH" takes only that file or folder of a zip, under its own name.
# A single file is taken as it is, typed by its ",xxx" ending. Zips made by SparkFS or Acorn's !Zip carry each
# file's load and exec addresses (the "ARC0" extra field, ID 0x4341), so the
# files keep their types. In a directory, a name ending in ",xxx" gives the
# file type xxx (hex), as in RPCEmu's HostFS; other files become Data (FFD).
# As there, a "." in a zip or host name is a "/" in RISC OS.
#
# adfs: 80 tracks, 2 sides, 5 sectors of 1024 bytes, sides interleaved, as
# RISC OS 3 reads in ADFS::0. The layout follows FileCore's Doc/DFormat,
# Doc/OldMaps and Doc/Dirs: the old free space map in bytes 0-&1FF, the root
# directory at &400, and files after it.
#
# iso: ISO 9660 where each directory record ends with the 32 bytes CDFS
# looks for (CDFS Doc/Notes): "ARCHIMEDES", load, exec, attributes, and
# reserved bytes. Names are written as RISC OS has them.

import argparse
import os
import random
import struct
import sys
import time
import zlib

# ------------------------------------------------------------------ #
# The tree of files, from zips and directories


def riscos_time(t=None):
    """Centiseconds since 1900 as a 40-bit number."""
    if t is None:
        t = time.time()
    return int((t + 2208988800) * 100) & 0xFFFFFFFFFF


def typed_load_exec(ftype, t=None):
    cs = riscos_time(t)
    return (0xFFF00000 | (ftype << 8) | (cs >> 32)), cs & 0xFFFFFFFF


class Node:
    def __init__(self, name, load=0, exec_=0, attr=0x03, data=None):
        self.name = name
        self.load = load
        self.exec_ = exec_
        self.attr = attr
        self.data = data          # bytes for a file, None for a directory
        self.children = {}
        self.addr = 0

    def is_dir(self):
        return self.data is None

    def sorted_children(self):
        return sorted(self.children.values(), key=lambda n: n.name.lower())


def die(msg):
    sys.exit(f"mkmedia: {msg}")


def check_name(name):
    if not name:
        die("an empty name")
    for c in name:
        if ord(c) <= 32 or ord(c) >= 127 or c in '.:*#$&@^%\\"|':
            die(f"'{name}' has a character RISC OS names cannot hold")
    return name


def get_dir(root, parts):
    d = root
    for p in parts:
        key = p.lower()
        if key not in d.children:
            ld, ex = typed_load_exec(0xFFD)
            d.children[key] = Node(check_name(p), ld, ex, 0x08)
        d = d.children[key]
        if not d.is_dir():
            die(f"'{p}' is both a file and a directory")
    return d


def acorn_extra(extra):
    """The load, exec and attributes from a SparkFS/ARC0 extra field."""
    i = 0
    while i + 4 <= len(extra):
        tag, size = struct.unpack_from("<HH", extra, i)
        body = extra[i + 4:i + 4 + size]
        # Some zips give a size of 24 but only 20 bytes: take what is there.
        if tag == 0x4341 and body[:4] == b"ARC0" and len(body) >= 16:
            return struct.unpack_from("<III", body, 4)
        i += 4 + size
    return None


def zip_entries(path):
    """The entries of a zip: (name, is_dir, extra, date_time, data).

    Python's zipfile refuses the short ARC0 fields some RISC OS zips
    have, so read the central directory here."""
    with open(path, "rb") as f:
        z = f.read()
    eocd = z.rfind(b"PK\x05\x06")
    if eocd < 0:
        die(f"{path} is not a zip file")
    count, _, cd = struct.unpack_from("<HII", z, eocd + 10)
    for _ in range(count):
        (sig, _, _, _, method, mtime, mdate, _, csize, usize, nlen, xlen,
         clen, _, _, _, local) = struct.unpack_from("<IHHHHHHIIIHHHHHII",
                                                    z, cd)
        if sig != 0x02014B50:
            die(f"{path}: bad central directory")
        name = z[cd + 46:cd + 46 + nlen].decode("latin-1")
        extra = z[cd + 46 + nlen:cd + 46 + nlen + xlen]
        cd += 46 + nlen + xlen + clen
        lnlen, lxlen = struct.unpack_from("<HH", z, local + 26)
        start = local + 30 + lnlen + lxlen
        raw = z[start:start + csize]
        if method == 0:
            data = raw
        elif method == 8:
            data = zlib.decompress(raw, -15)
        else:
            die(f"{name}: compression method {method}")
        if len(data) != usize:
            die(f"{name}: wrong length after unpacking")
        dt = (1980 + (mdate >> 9), (mdate >> 5) & 15, mdate & 31,
              mtime >> 11, (mtime >> 5) & 63, (mtime & 31) * 2)
        yield name, name.endswith("/"), extra, dt, data


def from_zip(path, root, select=None):
    """A zip's files; with select, only that file or folder of it, which
    lands in root under its own name."""
    if os.path.splitext(path)[1].lower() not in (".zip",) and \
            "," in os.path.basename(path):
        return from_file(path, root)
    skip = 0
    if select:
        select = [p for p in select.split("/") if p]
        skip = len(select) - 1
    for fname, is_dir, extra, dt, data in zip_entries(path):
        names = [p for p in fname.split("/") if p]
        if select:
            if names[:len(select)] != select:
                continue
            names = names[skip:]
        # Zips write RISC OS's "/" as "."
        parts = [p.replace(".", "/") for p in names]
        if not parts:
            continue
        if is_dir:
            get_dir(root, parts)
            continue
        d = get_dir(root, parts[:-1])
        meta = acorn_extra(extra)
        if meta:
            load, exec_, attr = meta
            a = attr & 0x33
            if attr & 0x08:
                a |= 0x04           # locked: bit 3 outside, bit 2 inside
        else:
            load, exec_ = typed_load_exec(0xFFD,
                                          time.mktime(dt + (0, 0, -1)))
            a = 0x03
        if not a & 0x03:
            a |= 0x03
        d.children[parts[-1].lower()] = Node(check_name(parts[-1]), load,
                                             exec_, a, data)


def from_dir(path, root):
    for top, dirs, files in os.walk(path):
        rel = os.path.relpath(top, path)
        parts = [] if rel == "." else \
            [p.replace(".", "/") for p in rel.split(os.sep)]
        d = get_dir(root, parts)
        for name in sorted(files):
            base, ftype = typed_name(name)
            base = base.replace(".", "/")
            full = os.path.join(top, name)
            with open(full, "rb") as f:
                data = f.read()
            load, exec_ = typed_load_exec(ftype, os.path.getmtime(full))
            d.children[base.lower()] = Node(check_name(base), load, exec_,
                                            0x03, data)
        for name in dirs:
            get_dir(d, [name.replace(".", "/")])


def typed_name(name):
    """A host name and the file type its ",xxx" ending gives (or FFD)."""
    if len(name) > 4 and name[-4] == ",":
        try:
            return name[:-4], int(name[-3:], 16)
        except ValueError:
            pass
    return name, 0xFFD


def from_file(path, root):
    """One host file, typed by a ",xxx" ending, kept as it is."""
    base, ftype = typed_name(os.path.basename(path))
    with open(path, "rb") as f:
        data = f.read()
    load, exec_ = typed_load_exec(ftype, os.path.getmtime(path))
    name = base.replace(".", "/")
    root.children[name.lower()] = Node(check_name(name), load, exec_, 0x03,
                                       data)


def build_tree(sources):
    """Merge the sources into one tree; "SOURCE@A/B" puts one in $.A.B."""
    root = Node("$", 0, 0, 0x08)
    for src in sources:
        where = root
        if "@" in src:
            src, sub = src.rsplit("@", 1)
            where = get_dir(root, [p for p in sub.split("/") if p])
        select = None
        if "#" in src:
            src, select = src.split("#", 1)
        if os.path.isdir(src):
            from_dir(src, where)
        else:
            from_zip(src, where, select)
    return root


def walk(node):
    yield node
    for k in node.sorted_children():
        if k.is_dir():
            yield from walk(k)


# ------------------------------------------------------------------ #
# ADFS D format

D_DISC_SIZE = 80 * 2 * 5 * 1024
D_DIR_SIZE = 0x800
D_DIR_ENTRIES = 77
D_ROOT = 0x400
D_NAME_LEN = 10
D_SECTOR = 1024


def d_allocate(node, nxt):
    """Give every object a disc address, depth first.

    The map and the directories count in 256-byte units, but FileCore
    refuses to read an object that does not start on a 1024-byte sector,
    so every object starts on one."""
    for child in node.sorted_children():
        if len(child.name) > D_NAME_LEN:
            die(f"'{child.name}' is longer than {D_NAME_LEN} characters")
        child.addr = nxt
        if child.is_dir():
            nxt = d_allocate(child, nxt + D_DIR_SIZE)
        else:
            nxt += (len(child.data) + D_SECTOR - 1) & ~(D_SECTOR - 1)
    return nxt


def d_name(name):
    b = name.encode("latin-1")
    if len(b) < D_NAME_LEN:
        b += b"\r"
    return b.ljust(D_NAME_LEN, b"\0")


def d_check_byte(buf, entries):
    """FileCore's TestDirCheckByte for a 'new' (D/E format) directory."""
    end_entries = 5 + 26 * entries
    acc = 0

    def eor(v):
        nonlocal acc
        acc = (v ^ ((acc >> 13) | (acc << 19))) & 0xFFFFFFFF

    pos = 0
    words_end = end_entries & ~3
    while True:                 # whole words before the end of the entries
        eor(struct.unpack_from("<I", buf, pos)[0])
        pos += 4
        if pos == words_end:
            break
    while pos != end_entries:   # the odd bytes left
        eor(buf[pos])
        pos += 1
    pos = D_DIR_SIZE - 40       # the tail, after the last-entry marker
    while True:                 # whole words, but not the last one
        eor(struct.unpack_from("<I", buf, pos)[0])
        pos += 4
        if pos == D_DIR_SIZE - 4:
            break
    acc ^= acc >> 16
    acc ^= acc >> 8
    return acc & 0xFF


def d_write_dir(img, node, parent_addr):
    kids = node.sorted_children()
    if len(kids) > D_DIR_ENTRIES:
        die(f"'{node.name}' has more than {D_DIR_ENTRIES} objects")
    buf = bytearray(D_DIR_SIZE)
    buf[0:5] = b"\0Hugo"
    pos = 5
    for k in kids:
        length = D_DIR_SIZE if k.is_dir() else len(k.data)
        buf[pos:pos + 10] = d_name(k.name)
        struct.pack_into("<III", buf, pos + 10, k.load, k.exec_, length)
        buf[pos + 22:pos + 25] = (k.addr >> 8).to_bytes(3, "little")
        buf[pos + 25] = k.attr
        pos += 26
    t = D_DIR_SIZE - 41
    buf[t] = 0                                  # last entry marker
    buf[t + 3:t + 6] = (parent_addr >> 8).to_bytes(3, "little")
    tb = node.name.encode("latin-1")[:19]
    buf[t + 6:t + 25] = (tb + (b"\r" if len(tb) < 19 else b"")).ljust(19,
                                                                      b"\0")
    buf[t + 25:t + 35] = d_name(node.name)
    buf[D_DIR_SIZE - 6] = 0                     # end master sequence
    buf[D_DIR_SIZE - 5:D_DIR_SIZE - 1] = b"Hugo"
    buf[D_DIR_SIZE - 1] = d_check_byte(buf, len(kids))
    img[node.addr:node.addr + D_DIR_SIZE] = buf
    for k in kids:
        if k.is_dir():
            d_write_dir(img, k, node.addr)
        else:
            img[k.addr:k.addr + len(k.data)] = k.data


def d_map_check(sector):
    """FileCore's CheckSum: ADC the bytes from &FE down to 0, carry kept."""
    s = 0
    carry = 0
    for i in range(254, -1, -1):
        s += sector[i] + carry
        carry = s >> 8
        s &= 0xFF
    return s


def make_adfs(root, name):
    root.addr = D_ROOT
    used = d_allocate(root, D_ROOT + D_DIR_SIZE)
    if used > D_DISC_SIZE:
        die(f"{used} bytes do not fit on an 800K disc")

    img = bytearray(D_DISC_SIZE)
    d_write_dir(img, root, D_ROOT)

    # The old free space map: one free area from the end of the files.
    img[0:3] = (used >> 8).to_bytes(3, "little")
    img[0x100:0x103] = ((D_DISC_SIZE - used) >> 8).to_bytes(3, "little")
    nm = name.encode("latin-1")[:10].ljust(10, b" ")
    img[0xF7:0xFC] = nm[0::2]                   # even characters
    img[0x1F6:0x1FB] = nm[1::2]                 # odd characters
    img[0xFC:0xFF] = (D_DISC_SIZE >> 8).to_bytes(3, "little")
    struct.pack_into("<H", img, 0x1FB, random.randrange(1, 0x10000))
    img[0x1FD] = 0                              # boot option
    img[0x1FE] = 0 if used == D_DISC_SIZE else 3
    img[0xFF] = d_map_check(img[0:0x100])
    img[0x1FF] = d_map_check(img[0x100:0x200])
    return img


# ------------------------------------------------------------------ #
# ISO 9660 with the ARCHIMEDES extension

BLOCK = 2048


def both16(v):
    return struct.pack("<H", v) + struct.pack(">H", v)


def both32(v):
    return struct.pack("<I", v) + struct.pack(">I", v)


def iso_date(t):
    tm = time.gmtime(t)
    return bytes((tm.tm_year - 1900, tm.tm_mon, tm.tm_mday, tm.tm_hour,
                  tm.tm_min, tm.tm_sec, 0))


def iso_ident(node):
    """The name on the disc, with "." for RISC OS's "/" as CDFS expects.

    Files get the ";1" version, which CDFS strips."""
    ident = node.name.replace("/", ".").encode("latin-1")
    return ident if node.is_dir() else ident + b";1"


def iso_record(ident, extent, size, is_dir, t, archy=None):
    rec = bytearray()
    rec += b"\0\0" + both32(extent) + both32(size) + iso_date(t)
    rec += bytes((2 if is_dir else 0, 0, 0)) + both16(1)
    rec += bytes((len(ident),)) + ident
    if len(rec) % 2:
        rec += b"\0"
    if archy is not None:
        load, exec_, attr = archy
        rec += b"ARCHIMEDES" + struct.pack("<III", load, exec_, attr)
        rec += bytes(32 - 22)
    rec[0] = len(rec)
    return bytes(rec)


def make_iso(root, name):
    now = time.time()
    dirs = list(walk(root))         # depth first: parents come first

    # Path table order: breadth first, children sorted.
    order = [root]
    i = 0
    while i < len(order):
        order += [k for k in order[i].sorted_children() if k.is_dir()]
        i += 1
    number = {id(d): n + 1 for n, d in enumerate(order)}
    parent = {id(root): root}
    for d in dirs:
        for k in d.children.values():
            parent[id(k)] = d

    def records(d):
        recs = [(b"\0", d, None), (b"\1", parent[id(d)], None)]
        for k in d.sorted_children():
            recs.append((iso_ident(k), k, (k.load, k.exec_,
                                           k.attr & 0x37 | 0x11)))
        return recs

    def dir_size(d):
        size = 0
        for ident, k, archy in records(d):
            n = len(iso_record(ident, 0, 0, True, 0, archy))
            if size % BLOCK + n > BLOCK:
                size = (size + BLOCK - 1) // BLOCK * BLOCK
            size += n
        return (size + BLOCK - 1) // BLOCK * BLOCK

    def path_table(big):
        pt = bytearray()
        for d in order:
            ident = b"\0" if d is root else iso_ident(d)
            pt += bytes((len(ident), 0))
            pt += struct.pack(">I" if big else "<I", d.addr)
            pt += struct.pack(">H" if big else "<H",
                              number[id(parent[id(d)])])
            pt += ident + (b"\0" if len(ident) % 2 else b"")
        return bytes(pt)

    pt_size = len(path_table(False))
    pt_blocks = (pt_size + BLOCK - 1) // BLOCK
    nxt = 18 + 2 * pt_blocks
    for d in dirs:
        d.addr = nxt
        d.size = dir_size(d)
        nxt += d.size // BLOCK
    for d in dirs:
        for k in d.sorted_children():
            if not k.is_dir():
                k.addr = nxt
                nxt += max(1, (len(k.data) + BLOCK - 1) // BLOCK)
    img = bytearray(nxt * BLOCK)

    for d in dirs:
        buf = bytearray()
        for ident, k, archy in records(d):
            size = k.size if k.is_dir() else len(k.data)
            r = iso_record(ident, k.addr, size, k.is_dir(), now, archy)
            if len(buf) % BLOCK + len(r) > BLOCK:
                buf += bytes(BLOCK - len(buf) % BLOCK)
            buf += r
        img[d.addr * BLOCK:d.addr * BLOCK + len(buf)] = buf
        for k in d.children.values():
            if not k.is_dir():
                img[k.addr * BLOCK:k.addr * BLOCK + len(k.data)] = k.data

    lpt, mpt = 18, 18 + pt_blocks
    img[lpt * BLOCK:lpt * BLOCK + pt_size] = path_table(False)
    img[mpt * BLOCK:mpt * BLOCK + pt_size] = path_table(True)

    def text(s, n):
        return s.upper().encode("ascii", "replace")[:n].ljust(n, b" ")

    stamp = time.strftime("%Y%m%d%H%M%S00", time.gmtime(now)).encode() + b"\0"
    pvd = bytearray(BLOCK)
    pvd[0:7] = b"\1CD001\1"
    pvd[8:40] = text("RISC OS", 32)
    pvd[40:72] = text(name, 32)
    pvd[80:88] = both32(nxt)
    pvd[120:124] = both16(1)
    pvd[124:128] = both16(1)
    pvd[128:132] = both16(BLOCK)
    pvd[132:140] = both32(pt_size)
    pvd[140:144] = struct.pack("<I", lpt)
    pvd[148:152] = struct.pack(">I", mpt)
    pvd[156:190] = iso_record(b"\0", root.addr, root.size, True, now)
    pvd[190:318] = text("", 128)
    pvd[318:446] = text("", 128)
    pvd[446:574] = text("LEMU MKMEDIA", 128)
    pvd[574:702] = text("", 128)
    pvd[702:813] = text("", 111)
    pvd[813:830] = stamp
    pvd[830:847] = stamp
    pvd[847:864] = b"0" * 16 + b"\0"
    pvd[864:881] = b"0" * 16 + b"\0"
    pvd[881] = 1
    img[16 * BLOCK:17 * BLOCK] = pvd
    img[17 * BLOCK:17 * BLOCK + 7] = b"\xffCD001\1"
    return img


def main():
    ap = argparse.ArgumentParser(
        description="Make Acorn media that keep RISC OS file types.")
    ap.add_argument("format", choices=("adfs", "iso"))
    ap.add_argument("-n", "--name", default="LEMU",
                    help="disc name (default LEMU)")
    ap.add_argument("output", help="the image to write")
    ap.add_argument("sources", nargs="+", help="zip files or directories")
    args = ap.parse_args()

    root = build_tree(args.sources)
    img = make_adfs(root, args.name) if args.format == "adfs" else \
        make_iso(root, args.name)
    with open(args.output, "wb") as f:
        f.write(img)


if __name__ == "__main__":
    main()
