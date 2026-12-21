# geticons.py APP.bin icons.r: copy the icon family 128 (ICN#, icl8, icl4,
# ics#, ics8, ics4) of an application in MacBinary into a Rez file.
import struct, sys

def resource_fork(path):
    b = open(path, 'rb').read()
    dl, rl = struct.unpack('>II', b[83:91])
    off = 128 + (dl + 127) // 128 * 128
    return b[off:off + rl]

def resources(r):
    doff, moff, _, mlen = struct.unpack('>IIII', r[:16])
    m = r[moff:moff + mlen]
    tl = struct.unpack('>H', m[24:26])[0]
    out = {}
    for i in range(struct.unpack('>H', m[tl:tl + 2])[0] + 1):
        t, cnt, ref = struct.unpack('>4sHH', m[tl + 2 + i * 8:tl + 10 + i * 8])
        for j in range(cnt + 1):
            e = tl + ref + j * 12
            rid, _, ao = struct.unpack('>hhI', m[e:e + 8])
            o = doff + (ao & 0xffffff)
            ln = struct.unpack('>I', r[o:o + 4])[0]
            out[(t.decode('mac_roman'), rid)] = r[o + 4:o + 4 + ln]
    return out

res = resources(resource_fork(sys.argv[1]))
out = ['/* The icon of %s, made by geticons.py */' % sys.argv[1].split('/')[-1]]
for t in ('ICN#', 'icl8', 'icl4', 'ics#', 'ics8', 'ics4'):
    d = res.get((t, 128))
    if not d:
        continue
    out.append("data '%s' (128) {" % t)
    out += ['\t$"%s"' % d[i:i + 32].hex().upper() for i in range(0, len(d), 32)]
    out.append('};')
open(sys.argv[2], 'w').write('\n'.join(out) + '\n')
