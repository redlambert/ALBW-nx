"""albw-nx: checks that this port can compute the same texture hashes Citra uses for custom
texture packs, before any loader is written for the Switch.

It finds the game's fonts (CFNT/FFNT) and textures in romfs.bin, hashes every font sheet the way Citra does, and
compares the results with the hashes in a pack's file names (tex1_WxH_HASH_FMT.png).

Two hashes are computed for each sheet, both CityHash64, matching Citra/Azahar
rasterizer_cache.h ComputeHash:
  old: over the texture decoded to Citra's linear layout (packs with no pack.json use this)
  new: over the texture's raw tiled bytes (packs whose pack.json sets "use_new_hash": true)

Usage:
  python tools/texhash_check.py <romfs.bin> <pack .zip or folder>

Needs only Python 3. Reads game data; writes nothing."""
import hashlib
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


def darc(data):
    """Files of a darc archive (3DS layout archives): (name, bytes)."""
    if data[:4] != b'darc':
        return []
    table, data_start = struct.unpack_from('<I', data, 0x10)[0], struct.unpack_from('<I', data, 0x18)[0]
    count = struct.unpack_from('<I', data, table + 8)[0]
    names = table + count * 12
    out = []
    stack = []   # (end index, path) of open directories
    path = ''
    for k in range(count):
        while stack and k >= stack[-1][0]:
            stack.pop()
            path = stack[-1][1] if stack else ''
        no, a, b = struct.unpack_from('<III', data, table + k * 12)
        p = names + (no & 0xFFFFFF)
        e = p
        while data[e:e + 2] != b'\0\0':
            e += 2
        name = data[p:e].decode('utf-16le', 'replace')
        if no & 0x01000000:
            if k:
                stack.append((b, path + '/' + name if name not in ('', '.') else path))
                path = stack[-1][1]
        else:
            out.append((path + '/' + name, data[a:a + b]))
    return out


RAW_EXT = ('.bch', '.byaml', '.bcstm', '.bcwav', '.bcsar', '.bflim', '.bclim', '.msbt', '.bcma')


def unpack(blob, name):
    """The blob with any Yaz0 or LZ10/LZ11 compression removed."""
    if blob[:4] == b'Yaz0':
        return yaz0_fast(blob)
    if blob[:1] in (b'\x10', b'\x11') and not name.lower().endswith(RAW_EXT) and len(blob) > 8:
        size = int.from_bytes(blob[1:4], 'little') or struct.unpack_from('<I', blob, 4)[0]
        if len(blob) < size < len(blob) * 32:
            return lz1x(blob) or blob
    return blob


def walk_fast(blob, name, depth=0):
    """Yields (path, bytes) for a file and everything nested in it (Yaz0, LZ, SARC, darc)."""
    blob = unpack(blob, name)
    yield name, blob
    if depth < 5:
        kids = []
        if blob[:4] == b'SARC':
            kids = sarc(blob)
        elif blob[:4] == b'darc':
            kids = darc(blob)
        for n, b in kids:
            yield from walk_fast(b, name + '/' + n.lstrip('/'), depth + 1)


# ---------------------------------------------------------------------------------------------
# Textures outside fonts: layout images (CLIM/FLIM) and BCH textures (found from GPU commands)
# ---------------------------------------------------------------------------------------------

# CLIM/FLIM format numbers to PICA format numbers
LIM_TO_PICA = {0: 7, 1: 8, 2: 9, 3: 5, 4: 6, 5: 3, 6: 1, 7: 2, 8: 4, 9: 0, 10: 12, 11: 13, 12: 10, 13: 11}


def lim_textures(blob):
    """(width, height, format, raw) candidates for a CLIM or FLIM image (footer at the end)."""
    if len(blob) < 0x28 or blob[-0x28:-0x24] not in (b'CLIM', b'FLIM'):
        return []
    imag = len(blob) - 0x14
    if blob[imag:imag + 4] != b'imag':
        return []
    w, h = struct.unpack_from('<HH', blob, imag + 8)
    if blob[-0x28:-0x24] == b'CLIM':
        f = struct.unpack_from('<I', blob, imag + 12)[0]
    else:
        f = blob[imag + 14]
    fmt = LIM_TO_PICA.get(f)
    if fmt is None:
        return []

    def p2(v):
        n = 8
        while n < v:
            n *= 2
        return n
    data = blob[:len(blob) - 0x28]
    out = []
    for cw, ch in {(w, h), (p2(w), p2(h)), (h, w), (p2(h), p2(w))}:
        out.append((cw, ch, fmt, data))
    return out


def bch_textures(blob):
    """(width, height, format, raw) for textures set up by a BCH file's GPU commands."""
    if blob[:4] != b'BCH\0':
        return []
    back = blob[4]
    o = 8
    hdr = []
    for _ in range(6 if back > 0x20 else 5):
        hdr.append(struct.unpack_from('<I', blob, o)[0])
        o += 4
    if back > 0x20:
        _, _, gpu_off, data_off, _, _ = hdr
    else:
        _, _, gpu_off, data_off, _ = hdr
    lens = []
    for _ in range(6 if back > 0x20 else 5):
        lens.append(struct.unpack_from('<I', blob, o)[0])
        o += 4
    gpu_len = lens[2]
    end = min(len(blob), gpu_off + gpu_len)
    out = []
    size = addr = None
    p = gpu_off
    while p + 8 <= end:
        param, head = struct.unpack_from('<II', blob, p)
        reg = head & 0xFFFF
        extra = (head >> 20) & 0xFF
        seq = head >> 31
        vals = [param] + [struct.unpack_from('<I', blob, p + 8 + 4 * k)[0]
                          for k in range(extra) if p + 8 + 4 * k + 4 <= end]
        for k, v in enumerate(vals):
            r = reg + (k if seq else 0)
            if r == 0x82:
                size = ((v >> 16) & 0x7FF, v & 0x7FF)
            elif r == 0x85:
                addr = v
            elif r == 0x8E and size and addr is not None:
                w, h = size
                fmt = v & 0xF
                if fmt in FORMATS and w and h:
                    n = w * h * FORMATS[fmt][0] // 8
                    for base in (data_off + addr, addr):
                        if 0 <= base and base + n <= len(blob):
                            out.append((w, h, fmt, blob[base:base + n]))
                size = addr = None
        p += 8 + ((extra + 1) // 2) * 8
    return out

def ctpk_textures(blob):
    """(width, height, format, raw) for each texture in a CTPK texture package."""
    if blob[:4] != b'CTPK':
        return []
    count = struct.unpack_from('<H', blob, 6)[0]
    tex_off = struct.unpack_from('<I', blob, 8)[0]
    out = []
    for k in range(count):
        e = 0x20 + k * 0x20
        if e + 0x20 > len(blob):
            break
        _, size, off, fmt, w, h = struct.unpack_from('<IIIIHH', blob, e)
        if fmt in FORMATS and w and h:
            n = w * h * FORMATS[fmt][0] // 8
            out.append((w, h, fmt, blob[tex_off + off:tex_off + off + n]))
    return out


def write_png(path, w, h, rows):
    """Grayscale PNG from a list of h rows of w bytes."""
    import zlib

    def chunk(t, d):
        return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xFFFFFFFF)
    raw = b''.join(b'\0' + r for r in rows)
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 0, 0, 0, 0))
                + chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))


def save_sheet(out_dir, name, w, h, fmt, raw):
    """Saves a texture as a grayscale PNG (alpha for A4/A8, else the first channel), rows in data
    order, so it can be compared with a pack image."""
    lin = decode_linear(raw, w, h, fmt)
    bpp = len(lin) // (w * h)
    ch = 3 if fmt in (8, 11) else 0
    rows = [bytes(lin[(y * w) * bpp + ch:(y * w + w) * bpp:bpp]) for y in range(h)][::-1]
    os.makedirs(out_dir, exist_ok=True)
    write_png(os.path.join(out_dir, name), w, h, rows)


# Path words that make a file more likely to hold the UI fonts; those files are scanned first.
LIKELY = ('font', 'layout', 'lyt', '.arc', 'ui', 'common', 'resident', 'system', 'boot', 'menu', 'msg',
          'message', 'title', 'archive')


def likelihood(entry):
    name = entry[0].lower()
    return (-sum(w in name for w in LIKELY), entry[2])


def fonts_in(blob):
    """(offset, bytes) of each CFNT or FFNT font inside a blob."""
    found = []
    for magic in (b'CFNT', b'FFNT'):
        p = blob.find(magic)
        while p != -1:
            if p % 4 == 0 and blob[p + 4:p + 6] in (b'\xff\xfe', b'\xfe\xff'):
                size = struct.unpack_from('<I', blob, p + 0x0C)[0]
                if 0x20 < size <= len(blob) - p:
                    found.append((p, blob[p:p + size]))
            p = blob.find(magic, p + 4)
    return found


def font_sheets(font):
    """(index, width, height, format, raw bytes) for each sheet of a CFNT or FFNT font.
    CFNT (older) and FFNT (newer, .bffnt) lay out the TGLP block differently, so both are read
    and the one whose sheet size agrees with its width, height and format is used."""
    p = font.find(b'TGLP')
    if p == -1:
        return []
    layouts = []
    # CFNT: sheet size, sheet count (u16), format, cols, rows, width, height, data offset
    size, n, fmt, _, _, w, h, off = struct.unpack_from('<IHHHHHHI', font, p + 0x0C)
    layouts.append((size, n, fmt, w, h, off))
    # FFNT: sheet count (u8) at 0x0A; sheet size, baseline, format, rows, cols, width, height, offset
    n2 = font[p + 0x0A]
    size2, _, fmt2, _, _, w2, h2, off2 = struct.unpack_from('<IHHHHHHI', font, p + 0x0C)
    layouts.append((size2, n2, fmt2, w2, h2, off2))
    for size, n, fmt, w, h, off in (layouts[::-1] if font[:4] == b'FFNT' else layouts):
        f = fmt & 0x7FFF
        if f in FORMATS and w * h * FORMATS[f][0] // 8 == size and 0 < n < 256:
            return [(k, w, h, fmt, font[off + k * size:off + (k + 1) * size]) for k in range(n)]
    size, n, fmt, w, h, off = layouts[1] if font[:4] == b'FFNT' else layouts[0]
    return [(k, w, h, fmt, font[off + k * size:off + (k + 1) * size]) for k in range(min(n, 64))]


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

    out_dir = os.path.expanduser('~/albw-texhash-out')
    order = sorted(rom.files, key=likelihood)
    matched = set()
    magics = {}
    named = []
    fonts = []
    want = {(w, h, f) for (w, h, f, _) in targets.values()}
    sizes = {w * h * FORMATS[f][0] // 8: (w, h, f) for (w, h, f) in want if f in FORMATS}
    tested = []
    saved = [0]
    seen = set()

    def check(kind, path, w, h, fmt, raw, save=False):
        if fmt not in FORMATS:
            return
        n = w * h * FORMATS[fmt][0] // 8
        if len(raw) < n:
            return
        raw = raw[:n]
        if save and saved[0] < 40:
            saved[0] += 1
            save_sheet(out_dir, '%02d_%dx%d_f%d.png' % (saved[0], w, h, fmt), w, h, fmt, raw)
            tested.append('    saved as %02d_%dx%d_f%d.png' % (saved[0], w, h, fmt))
        if (w, h, fmt) not in want:
            return
        variants = [('old', cityhash64(decode_linear(raw, w, h, fmt))), ('new', cityhash64(raw))]
        if w != h and (h, w, fmt) in want:
            variants.append(('old swapped', cityhash64(decode_linear(raw, h, w, fmt))))
        hit = ''
        for label, hv in variants:
            if hv in targets:
                matched.add(hv)
                hit += '  <== MATCH (%s): %s' % (label, targets[hv][3])
        tested.append('  %s %s %dx%d %s: %s%s' % (kind, path, w, h, FORMAT_NAMES[fmt], '  '.join(
            '%s %016X' % v for v in variants), hit))
        if hit:
            print('  MATCH %s in %s' % (kind, path), flush=True)

    t0 = time.time()
    for i, e in enumerate(order):
        if i % 25 == 0:
            print('  scanning %d/%d (%ds) %s' % (i, len(order), time.time() - t0, e[0]), flush=True)
        for path, b in walk_fast(rom.read(e), e[0]):
            ext = os.path.splitext(path)[1].lower() or '(none)'
            m = b[:4]
            tag = m.decode('latin-1') if all(32 <= c < 127 for c in m) else m.hex()
            magics[(ext, tag)] = magics.get((ext, tag), 0) + 1
            low = path.lower()
            if 'fnt' in low or 'font' in low:
                named.append('%s  %d bytes  starts %s' % (path, len(b), b[:16].hex()))
            if b[:4] in (b'CFNT', b'FFNT', b'CFNA', b'CFNU', b'FFNA', b'FFNU'):
                fonts.append('%s  %s  %d bytes' % (path, b[:4].decode(), len(b)))
            for off, font in fonts_in(b):
                sheets = font_sheets(font)
                fonts.append('%s @%X %s: %d sheets %s' % (path, off, font[:4].decode(), len(sheets), ', '.join(
                    '%dx%d %s' % (w, h, FORMAT_NAMES.get(f & 0x7FFF, f) + (' compressed' if f & 0x8000 else ''))
                    for _, w, h, f, _ in sheets[:3])))
                for k, w, h, fmt, raw in sheets:
                    key = hashlib.md5(raw).digest()
                    if key not in seen:   # the same font is also seen inside its parent archive
                        seen.add(key)
                        check('font sheet %d' % k, path, w, h, fmt & 0x7FFF if not fmt & 0x8000 else 99, raw, True)
            for w, h, fmt, raw in lim_textures(b):
                check('layout image', path, w, h, fmt, raw)
            for w, h, fmt, raw in bch_textures(b):
                check('BCH texture', path, w, h, fmt, raw, (w, h, fmt) in want)
            for w, h, fmt, raw in ctpk_textures(b):
                check('CTPK texture', path, w, h, fmt, raw, (w, h, fmt) in want)
            if len(b) in sizes:
                w, h, fmt = sizes[len(b)]
                check('exact-size file', path, w, h, fmt, b)
        if matched == set(targets):
            print('  stopping early: every pack texture matched')
            break

    print('\nfonts found: %d' % len(fonts))
    for line in fonts[:40]:
        print('  ' + line)
    print('textures checked against the pack (same size and format): %d' % sum(
        1 for t in tested if not t.startswith('    saved')))
    for line in tested[:80]:
        print(line)
    print('files with "fnt" or "font" in the path: %d' % len(named))
    for line in named[:20]:
        print('  ' + line)
    print('file types seen (extension, first 4 bytes, count):')
    for (ext, tag), c in sorted(magics.items(), key=lambda kv: -kv[1])[:25]:
        print('  %-10s %-10s %d' % (ext, tag, c))
    if saved[0]:
        print('\n%d texture images saved in %s' % (saved[0], out_dir))

    print()
    for hv, (w, h, f, n) in targets.items():
        print('RESULT: %s for %s' % ('MATCH' if hv in matched else 'no match', n))
    print('Paste this whole output back to Claude, and send the images in %s if there are any.' % out_dir)


if __name__ == '__main__':
    main()
