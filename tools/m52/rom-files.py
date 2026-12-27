#!/usr/bin/env python3
"""Files of a logical partition (vendor, system, product...) inside the super of an M52 disk, without mounting it.

    python3 tools/m52/rom-files.py DISK PARTITION ls PATH | cat PATH OUTPUT | find REGEX
"""
import re, struct, sys
class Disk:
    def __init__(s, path): s.f = open(path, 'rb')
    def at(s, o, n): s.f.seek(o); return s.f.read(n)
def gpt(d):
    for ss in (4096, 512):
        h = d.at(ss, 92)
        if h[:8] == b'EFI PART': break
    lba, n, sz = struct.unpack('<QII', h[72:88]); t = d.at(lba * ss, n * sz); r = {}
    for i in range(n):
        e = t[i * sz:(i + 1) * sz]
        if e[:16] != bytes(16):
            a, b = struct.unpack('<QQ', e[32:48]); r[e[56:128].decode('utf-16le').rstrip('\0')] = (a * ss, (b - a + 1) * ss)
    return r
def logical(d, base):
    g = d.at(base + 4096, 4096); assert struct.unpack('<I', g[:4])[0] == 0x616C4467, 'super geometry'
    h = d.at(base + 4096 * 3, 256); assert struct.unpack('<I', h[:4])[0] == 0x414C5030
    hs, ts = struct.unpack('<I', h[8:12])[0], struct.unpack('<I', h[44:48])[0]
    tab = d.at(base + 4096 * 3 + hs, ts); desc = [struct.unpack('<III', h[80 + 12 * i:92 + 12 * i]) for i in range(4)]
    parts = {}
    for i in range(desc[0][1]):
        e = tab[desc[0][0] + i * desc[0][2]:][:desc[0][2]]
        name = e[:36].rstrip(b'\0').decode(); attr, first, num, grp = struct.unpack('<IIII', e[36:52]); ex = []
        for k in range(first, first + num):
            x = tab[desc[1][0] + k * desc[1][2]:][:desc[1][2]]
            secs, typ, data, src = struct.unpack('<QIQI', x[:24]); ex.append((secs * 512, base + data * 512 if typ == 0 else None))
        parts[name] = ex
    return parts
class Vol:
    def __init__(s, d, ex): s.d, s.ex = d, ex
    def at(s, o, n):
        out = b''
        for size, phys in s.ex:
            if n <= 0: break
            if o < size:
                k = min(n, size - o); out += s.d.at(phys + o, k) if phys is not None else bytes(k); o += k; n -= k
            o -= size
        return out
class Ext4:
    def __init__(s, v):
        s.v = v; sb = v.at(1024, 1024); assert sb[0x38:0x3a] == b'\x53\xef', 'nao e ext4: ' + v.at(1024, 4).hex()
        s.bs = 1024 << struct.unpack('<I', sb[0x18:0x1c])[0]; s.ipg = struct.unpack('<I', sb[0x28:0x2c])[0]
        s.isz = struct.unpack('<H', sb[0x58:0x5a])[0]; s.first = struct.unpack('<I', sb[0x14:0x18])[0]
        inc = struct.unpack('<I', sb[0x60:0x64])[0]; s.ds = struct.unpack('<H', sb[0xfe:0x100])[0] if inc & 0x80 else 32
    def inode(s, n):
        g, i = divmod(n - 1, s.ipg); gd = s.v.at((s.first + 1) * s.bs + g * s.ds, s.ds)
        t = struct.unpack('<I', gd[8:12])[0] | (struct.unpack('<I', gd[0x28:0x2c])[0] << 32 if s.ds >= 64 else 0)
        return s.v.at(t * s.bs + i * s.isz, s.isz)
    def size(s, ino): return struct.unpack('<I', ino[4:8])[0] | struct.unpack('<I', ino[0x6c:0x70])[0] << 32
    def extents(s, node):
        _, n, _, depth = struct.unpack('<HHHH', node[:8])
        for k in range(n):
            e = node[12 + 12 * k:24 + 12 * k]
            if depth: lo, hi = struct.unpack('<IH', e[4:10]); yield from s.extents(s.v.at((hi << 32 | lo) * s.bs, s.bs))
            else: b, ln, hi, lo = struct.unpack('<IHHI', e); yield b, ln, hi << 32 | lo
    def data(s, ino):
        size = s.size(ino); flags = struct.unpack('<I', ino[0x20:0x24])[0]
        if flags & 0x10000000: return ino[0x28:0x28 + min(size, 60)]
        if (struct.unpack('<H', ino[:2])[0] >> 12) == 0xa and size < 60: return ino[0x28:0x28 + size]
        out = bytearray(size)
        for b, ln, phys in s.extents(ino[0x28:0x64]):
            if ln > 32768: continue
            c = s.v.at(phys * s.bs, ln * s.bs); o = b * s.bs; k = min(len(c), size - o); out[o:o + k] = c[:k]
        return bytes(out)
    def dir(s, ino):
        d, o = s.data(ino), 0
        while o + 8 <= len(d):
            n, rl, nl, ft = struct.unpack('<IHBB', d[o:o + 8])
            if n and ft != 0xde: yield d[o + 8:o + 8 + nl].decode('utf8', 'replace'), n, ft
            if rl < 8: break
            o += rl
    def lookup(s, path):
        n = 2
        for c in [x for x in path.split('/') if x]: n = {a: b for a, b, _ in s.dir(s.inode(n))}[c]
        return s.inode(n)
    def walk(s, n=2, p=''):
        for name, i, ft in s.dir(s.inode(n)):
            if name in ('.', '..'): continue
            yield p + '/' + name, i, ft
            if ft == 2: yield from s.walk(i, p + '/' + name)
if __name__ == '__main__':
    d = Disk(sys.argv[1]); parts = logical(d, gpt(d)['super'][0])
    if len(sys.argv) < 3: print({k: sum(x[0] for x in v) >> 20 for k, v in parts.items()}); sys.exit()
    v = Vol(d, parts[sys.argv[2]]); fs = Ext4(v); cmd = sys.argv[3]
    if cmd == 'ls':
        for n, i, ft in fs.dir(fs.lookup(sys.argv[4])): print(ft, fs.size(fs.inode(i)), n)
    elif cmd == 'cat': open(sys.argv[5], 'wb').write(fs.data(fs.lookup(sys.argv[4])))
    elif cmd == 'find':
        for p, i, ft in fs.walk():
            if re.search(sys.argv[4], p): print(ft, fs.size(fs.inode(i)), p)
