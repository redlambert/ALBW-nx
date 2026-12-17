"""albw-nx: checks that this port can compute the same texture hashes Citra uses for custom
texture packs, before any loader is written for the Switch.

It finds the game's fonts (CFNT) in romfs.bin, hashes every font sheet the way Citra does, and
compares the results with the hashes in a pack's file names (tex1_WxH_HASH_FMT.png).

Two hashes are computed for each sheet, both CityHash64, matching Citra/Azahar
rasterizer_cache.h ComputeHash:
  old: over the texture decoded to Citra's linear layout (packs with no pack.json use this)
  new: over the texture's raw tiled bytes (packs whose pack.json sets "use_new_hash": true)

Usage:
  python tools/texhash_check.py <romfs.bin> <pack .zip or folder>

Needs only Python 3. Reads game data; writes nothing."""
import os
import re
import struct
import sys
import time
import zipfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'shaders'))
from romfs import RomFS, sarc  # noqa: E402


# ---------------------------------------------------------------------------------------------
# CityHash64, as in Citra/Azahar src/common/cityhash.cpp (little-endian)
# ---------------------------------------------------------------------------------------------

M64 = 0xFFFFFFFFFFFFFFFF
K0 = 0xc3a5c85c97cb3127
K1 = 0xb492b66fbe98f273
K2 = 0x9ae16a3b2f90404f
KMUL = 0x9ddfea08eb382d69


def _f64(s, p):
    return struct.unpack_from('<Q', s, p)[0]


def _f32(s, p):
    return struct.unpack_from('<I', s, p)[0]


def _rot(v, sh):
    return v if sh == 0 else ((v >> sh) | (v << (64 - sh))) & M64


def _shift_mix(v):
    return v ^ (v >> 47)


def _swap64(v):
    return int.from_bytes(v.to_bytes(8, 'little'), 'big')


def _hash128to64(lo, hi):
    a = ((lo ^ hi) * KMUL) & M64
    a ^= a >> 47
    b = ((hi ^ a) * KMUL) & M64
    b ^= b >> 47
    return (b * KMUL) & M64


def _hash_len16_mul(u, v, mul):
    a = ((u ^ v) * mul) & M64
    a ^= a >> 47
    b = ((v ^ a) * mul) & M64
    b ^= b >> 47
    return (b * mul) & M64


def _len0to16(s, n):
    if n >= 8:
        mul = (K2 + n * 2) & M64
        a = (_f64(s, 0) + K2) & M64
        b = _f64(s, n - 8)
        c = (_rot(b, 37) * mul + a) & M64
        d = ((_rot(a, 25) + b) * mul) & M64
        return _hash_len16_mul(c, d, mul)
    if n >= 4:
        mul = (K2 + n * 2) & M64
        a = _f32(s, 0)
        return _hash_len16_mul((n + (a << 3)) & M64, _f32(s, n - 4), mul)
    if n > 0:
        a, b, c = s[0], s[n >> 1], s[n - 1]
        y = (a + (b << 8)) & 0xFFFFFFFF
        z = (n + (c << 2)) & 0xFFFFFFFF
        return (_shift_mix(((y * K2) ^ (z * K0)) & M64) * K2) & M64
    return K2


def _len17to32(s, n):
    mul = (K2 + n * 2) & M64
    a = (_f64(s, 0) * K1) & M64
    b = _f64(s, 8)
    c = (_f64(s, n - 8) * mul) & M64
    d = (_f64(s, n - 16) * K2) & M64
    return _hash_len16_mul((_rot((a + b) & M64, 43) + _rot(c, 30) + d) & M64,
                           (a + _rot((b + K2) & M64, 18) + c) & M64, mul)


def _len33to64(s, n):
    mul = (K2 + n * 2) & M64
    a = (_f64(s, 0) * K2) & M64
    b = _f64(s, 8)
    c = _f64(s, n - 24)
    d = _f64(s, n - 32)
    e = (_f64(s, 16) * K2) & M64
    f = (_f64(s, 24) * 9) & M64
    g = _f64(s, n - 8)
    h = (_f64(s, n - 16) * mul) & M64
    u = (_rot((a + g) & M64, 43) + ((_rot(b, 30) + c) & M64) * 9) & M64
    v = ((((a + g) & M64) ^ d) + f + 1) & M64
    w = (_swap64(((u + v) * mul) & M64) + h) & M64
    x = (_rot((e + f) & M64, 42) + c) & M64
    y = (((_swap64(((v + w) * mul) & M64) + g) & M64) * mul) & M64
    z = (e + f + c) & M64
    a = (_swap64((((x + z) * mul) + y) & M64) + b) & M64
    b = (_shift_mix(((z + a) * mul + d + h) & M64) * mul) & M64
    return (b + x) & M64


def _weak32(w, x, y, z, a, b):
    a = (a + w) & M64
    b = _rot((b + a + z) & M64, 21)
    c = a
    a = (a + x + y) & M64
    b = (b + _rot(a, 44)) & M64
    return (a + z) & M64, (b + c) & M64


def _weak32s(s, p, a, b):
    w, x, y, z = struct.unpack_from('<4Q', s, p)
    return _weak32(w, x, y, z, a, b)


def cityhash64(s):
    s = bytes(s)
    n = len(s)
    if n <= 16:
        return _len0to16(s, n)
    if n <= 32:
        return _len17to32(s, n)
    if n <= 64:
        return _len33to64(s, n)
    x = _f64(s, n - 40)
    y = (_f64(s, n - 16) + _f64(s, n - 56)) & M64
    z = _hash128to64((_f64(s, n - 48) + n) & M64, _f64(s, n - 24))
    v = _weak32s(s, n - 64, n, z)
    w = _weak32s(s, n - 32, (y + K1) & M64, x)
    x = (x * K1 + _f64(s, 0)) & M64
    left = (n - 1) & ~63
    p = 0
    while True:
        q = struct.unpack_from('<8Q', s, p)
        x = (_rot((x + y + v[0] + q[1]) & M64, 37) * K1) & M64
        y = (_rot((y + v[1] + q[6]) & M64, 42) * K1) & M64
        x ^= w[1]
        y = (y + v[0] + q[5]) & M64
        z = (_rot((z + w[0]) & M64, 33) * K1) & M64
        v = _weak32(q[0], q[1], q[2], q[3], (v[1] * K1) & M64, (x + w[0]) & M64)
        w = _weak32(q[4], q[5], q[6], q[7], (z + w[1]) & M64, (y + q[2]) & M64)
        z, x = x, z
        p += 64
        left -= 64
        if left == 0:
            break
    return _hash128to64(
        (_hash128to64(v[0], w[0]) + _shift_mix(y) * K1 + z) & M64,
        (_hash128to64(v[1], w[1]) + x) & M64)


# ---------------------------------------------------------------------------------------------
# PICA texture decode to Citra's linear layout (rasterizer_cache/texture_codec.h, convert=false)
# Tiles are 8x8 in Morton order; tile row y of the data lands on linear row height-1-y.
# ---------------------------------------------------------------------------------------------

MORTON_X = (0x00, 0x01, 0x04, 0x05, 0x10, 0x11, 0x14, 0x15)
MORTON_ROW = (0x00, 0x02, 0x08, 0x0A, 0x20, 0x22, 0x28, 0x2A)

# format: (bits per pixel in the data, decoder from raw pixel bytes to output bytes or None)
FORMATS = {
    0: (32, None),                                       # RGBA8, copied as is
    1: (24, None),                                       # RGB8
    2: (16, None),                                       # RGB5A1
    3: (16, None),                                       # RGB565
    4: (16, None),                                       # RGBA4
    5: (16, lambda b: bytes((b[1], b[1], b[1], b[0]))),  # IA8
    6: (16, lambda b: bytes((b[1], b[0], 0, 255))),      # RG8
    7: (8, lambda b: bytes((b[0], b[0], b[0], 255))),    # I8
    8: (8, lambda b: bytes((0, 0, 0, b[0]))),            # A8
    9: (8, lambda b: bytes(((b[0] >> 4) * 17,) * 3 + ((b[0] & 15) * 17,))),  # IA4
    10: (4, lambda v: bytes((v, v, v, 255))),            # I4 (v already 8-bit)
    11: (4, lambda v: bytes((0, 0, 0, v))),              # A4 (v already 8-bit)
}
FORMAT_NAMES = {0: 'RGBA8', 1: 'RGB8', 2: 'RGB5A1', 3: 'RGB565', 4: 'RGBA4', 5: 'IA8', 6: 'RG8',
                7: 'I8', 8: 'A8', 9: 'IA4', 10: 'I4', 11: 'A4', 12: 'ETC1', 13: 'ETC1A4'}


def decode_linear(raw, w, h, fmt):
    bits, dec = FORMATS[fmt]
    out_bpp = 4 if dec else bits // 8
    out = bytearray(w * h * out_bpp)
    tile_bytes = bits * 64 // 8
    lut = None
    if dec:
        if bits == 4:
            lut = [dec(v * 17) for v in range(16)]
        else:
            lut = {}
    pos = 0
    for ty in range(0, h, 8):
        for tx in range(0, w, 8):
            tile = raw[pos:pos + tile_bytes]
            pos += tile_bytes
            for yy in range(8):
                row = h - 1 - (ty + yy)
                base = (row * w + tx) * out_bpp
                for xx in range(8):
                    p = MORTON_ROW[yy] + MORTON_X[xx]
                    o = base + xx * out_bpp
                    if bits == 4:
                        b = tile[p >> 1]
                        out[o:o + 4] = lut[(b >> 4) if p & 1 else (b & 15)]
                    else:
                        bpp = bits // 8
                        px = tile[p * bpp:p * bpp + bpp]
                        if dec:
                            d = lut.get(px)
                            if d is None:
                                d = lut[px] = dec(px)
                            out[o:o + 4] = d
                        else:
                            out[o:o + bpp] = px
    return bytes(out)


# ---------------------------------------------------------------------------------------------
# Finding fonts
# ---------------------------------------------------------------------------------------------

def lz1x(data):
    """LZ10/LZ11 (Nintendo .lz) decompression. None if the data is not one."""
    if len(data) < 4 or data[0] not in (0x10, 0x11):
        return None
    t = data[0]
    size = int.from_bytes(data[1:4], 'little')
    s = 4
    if size == 0:
        size = struct.unpack_from('<I', data, 4)[0]
        s = 8
    out = bytearray()
    try:
        while len(out) < size:
            flags = data[s]
            s += 1
            for bit in range(8):
                if len(out) >= size:
                    break
                if not flags & (0x80 >> bit):
                    out.append(data[s])
                    s += 1
                    continue
                if t == 0x10:
                    b1, b2 = data[s], data[s + 1]
                    s += 2
                    ln = (b1 >> 4) + 3
                    dist = ((b1 & 15) << 8 | b2) + 1
                else:
                    b1 = data[s]
                    ind = b1 >> 4
                    if ind == 0:
                        b2, b3 = data[s + 1], data[s + 2]
                        ln = ((b1 & 15) << 4 | b2 >> 4) + 0x11
                        dist = ((b2 & 15) << 8 | b3) + 1
                        s += 3
                    elif ind == 1:
                        b2, b3, b4 = data[s + 1], data[s + 2], data[s + 3]
                        ln = ((b1 & 15) << 12 | b2 << 4 | b3 >> 4) + 0x111
                        dist = ((b3 & 15) << 8 | b4) + 1
                        s += 4
                    else:
                        b2 = data[s + 1]
                        ln = ind + 1
                        dist = ((b1 & 15) << 8 | b2) + 1
                        s += 2
                if dist > len(out):
                    return None
                for _ in range(ln):
                    out.append(out[-dist])
    except IndexError:
        return None
    return bytes(out[:size])


def yaz0_fast(data):
    """Yaz0 decompression, same output as romfs.yaz0 but copies runs as slices (much faster)."""
    size = struct.unpack_from('>I', data, 4)[0]
    out = bytearray(size)
    s, d, n = 16, 0, len(data)
    while d < size and s < n:
        code = data[s]
        s += 1
        if code == 0xFF and d + 8 <= size and s + 8 <= n:
            out[d:d + 8] = data[s:s + 8]
            d += 8
            s += 8
            continue
        for bit in range(8):
            if d >= size or s >= n:
                break
            if code & (0x80 >> bit):
                out[d] = data[s]
                d += 1
                s += 1
                continue
            b1, b2 = data[s], data[s + 1]
            s += 2
            dist = ((b1 & 0x0F) << 8 | b2) + 1
            ln = b1 >> 4
            if ln == 0:
                ln = data[s] + 0x12
                s += 1
            else:
                ln += 2
            ln = min(ln, size - d)
            src = d - dist
            if dist >= ln:
                out[d:d + ln] = out[src:src + ln]
            else:
                chunk = bytes(out[src:d])
                out[d:d + ln] = (chunk * (ln // dist + 1))[:ln]
            d += ln
    return bytes(out)


def walk_fast(blob, name, depth=0):
    """Yields (path, bytes) for a file and everything nested in it (Yaz0, SARC)."""
    if blob[:4] == b'Yaz0':
        blob = yaz0_fast(blob)
    yield name, blob
    if blob[:4] == b'SARC' and depth < 4:
        for n, b in sarc(blob):
            yield from walk_fast(b, name + '/' + n, depth + 1)


# Path words that make a file more likely to hold the UI fonts; those files are scanned first.
LIKELY = ('font', 'layout', 'lyt', 'ui', 'common', 'resident', 'system', 'boot', 'menu', 'msg',
          'message', 'title', 'archive')


def likelihood(entry):
    name = entry[0].lower()
    return (-sum(w in name for w in LIKELY), entry[2])


def fonts_in(blob):
    """(offset, bytes) of each CFNT inside a blob."""
    found = []
    p = blob.find(b'CFNT')
    while p != -1:
        if p % 4 == 0 and blob[p + 4:p + 6] in (b'\xff\xfe', b'\xfe\xff'):
            size = struct.unpack_from('<I', blob, p + 0x0C)[0]
            if 0x20 < size <= len(blob) - p:
                found.append((p, blob[p:p + size]))
        p = blob.find(b'CFNT', p + 4)
    return found


def font_sheets(font):
    """(index, width, height, format, raw bytes) for each sheet of a CFNT."""
    p = font.find(b'TGLP')
    if p == -1:
        return []
    (sheet_size, n, fmt, cols, rows, w, h, data_off) = struct.unpack_from('<IHHHHHHI', font, p + 0x0C)
    sheets = []
    for k in range(n):
        o = data_off + k * sheet_size
        sheets.append((k, w, h, fmt, font[o:o + sheet_size]))
    return sheets


def pack_hashes(path):
    names = []
    if os.path.isdir(path):
        for root, _, files in os.walk(path):
            names += files
    else:
        with zipfile.ZipFile(path) as z:
            names = [os.path.basename(n) for n in z.namelist()]
    out = {}
    for n in names:
        m = re.match(r'tex1_(\d+)x(\d+)_([0-9A-Fa-f]{16})_(\d+)(?:_mip\d+)?\.png$', n)
        if m:
            out[int(m.group(3), 16)] = (int(m.group(1)), int(m.group(2)), int(m.group(4)), n)
    return out


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        sys.exit(1)
    rom = RomFS(sys.argv[1])
    targets = pack_hashes(sys.argv[2])
    print('pack: %d texture names' % len(targets))
    for hsh, (w, h, f, n) in targets.items():
        print('  %016X  %dx%d %s  (%s)' % (hsh, w, h, FORMAT_NAMES.get(f, f), n))

    dirs = {}
    for e in rom.files:
        top = e[0].split('/')[1] if e[0].count('/') > 1 else '(root)'
        dirs[top] = dirs.get(top, 0) + 1
    print('romfs: %d files; top folders: %s' % (len(rom.files), ', '.join(
        '%s (%d)' % kv for kv in sorted(dirs.items()))))

    order = sorted(rom.files, key=likelihood)
    results = []
    matched = set()
    t0 = time.time()
    for i, e in enumerate(order):
        if i % 25 == 0:
            print('  scanning %d/%d (%ds) %s' % (i, len(order), time.time() - t0, e[0]), flush=True)
        blob = rom.read(e)
        if e[0].lower().endswith('.lz'):
            blob = lz1x(blob) or blob
        for path, b in walk_fast(blob, e[0]):
            for off, font in fonts_in(b):
                for k, w, h, fmt, raw in font_sheets(font):
                    results.append((path, off, k, w, h, fmt, raw))
                    if fmt in FORMATS and not fmt & 0x8000:
                        old = cityhash64(decode_linear(raw, w, h, fmt))
                        new = cityhash64(raw)
                        if old in targets or new in targets:
                            matched.add(old if old in targets else new)
                            print('  found a match in %s' % path, flush=True)
        # The font sheet is the one target a CFNT can hold; stop once it is matched.
        if any(targets[h][2] == 11 for h in matched) or matched == set(targets):
            print('  stopping early: font sheet matched')
            break

    if not results:
        print('\nRESULT: no CFNT font found anywhere. Paste this whole output back to Claude.')
        sys.exit(2)

    print('\n%d font sheets found' % len(results))
    hits = []
    for path, off, k, w, h, fmt, raw in results:
        fname = FORMAT_NAMES.get(fmt & 0x7FFF, str(fmt))
        line = '%s @%X sheet %d: %dx%d %s' % (path, off, k, w, h, fname)
        if fmt & 0x8000 or (fmt & 0x7FFF) not in FORMATS:
            print(line + '  (compressed or unsupported format, skipped)')
            continue
        old = cityhash64(decode_linear(raw, w, h, fmt))
        new = cityhash64(raw)
        tag = ''
        if old in targets:
            tag += '  <== MATCH old hash: ' + targets[old][3]
            hits.append(('old', targets[old][3]))
        if new in targets:
            tag += '  <== MATCH new hash: ' + targets[new][3]
            hits.append(('new', targets[new][3]))
        print('%s\n    old %016X  new %016X%s' % (line, old, new, tag))

    print()
    if hits:
        for kind, n in hits:
            print('RESULT: MATCH (%s hash) for %s' % (kind, n))
        print('The port can reproduce Citra\'s hash. Tell Claude it matched.')
    else:
        print('RESULT: no match. Paste this whole output back to Claude.')


if __name__ == '__main__':
    main()
