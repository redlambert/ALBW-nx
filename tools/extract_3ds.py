#!/usr/bin/env python3
"""albw-nx: makes the three files the port reads (code.bin, exheader.bin, romfs.bin) from your own
decrypted cartridge dump of The Legend of Zelda: A Link Between Worlds (USA), with nothing but Python 3.

    python extract_3ds.py "Legend of Zelda, The - A Link Between Worlds (USA) (En,Fr,Es).3ds" out_folder

With --code-only only code.bin, exheader.bin and layout.json are written (tools/switch/local_build.sh
uses this: the build needs the game's code, not its 700 MB RomFS):

    python extract_3ds.py --code-only "<dump>.cci" out_folder

The dump must be decrypted (the NCCH "NoCrypto" flag set), as GodMode9 makes them with the
"decrypt" option. The files written are checked against the ones the port was made from.
"""
import hashlib
import json
import os
import struct
import sys

MEDIA = 0x200
EXPECTED = {   # sha256 of the files from the USA cartridge (docs/progress-log.md, 2026-11-24)
    'code.bin': 'f1fb7b5a601c89b8f7bd35b05c0ec5399e67af59ddd67ae0d36d91575ff7778f',
    'exheader.bin': '3526c9d1f0f04f3318d77a9d7febf647267640b35a691f390b60c8abb49e229f',
    'romfs.bin': 'ac92ce8a82ca674cdab830859a21eaf3fa235c86702bb8327bd372073038b0f4',
}


def fail(msg):
    print('error: ' + msg)
    sys.exit(1)


def blz_decompress(data):
    """The 3DS executable's backward LZ compression (the .code file of the ExeFS)."""
    if len(data) < 8:
        return data
    off_size, addl = struct.unpack_from('<II', data, len(data) - 8)
    if addl == 0:
        return data
    comp_len = off_size & 0xFFFFFF
    header_len = off_size >> 24
    out = bytearray(data) + bytearray(addl)
    src = len(data) - header_len
    dst = len(out)
    end = len(data) - comp_len
    while src > end:
        src -= 1
        flags = data[src]
        for bit in range(8):
            if src <= end:
                break
            if flags & (0x80 >> bit):
                src -= 2
                seg = data[src] | (data[src + 1] << 8)
                length = (seg >> 12) + 3
                disp = (seg & 0x0FFF) + 3
                for _ in range(length):
                    dst -= 1
                    out[dst] = out[dst + disp]
            else:
                src -= 1
                dst -= 1
                out[dst] = data[src]
    return bytes(out)


def main():
    args = sys.argv[1:]
    code_only = '--code-only' in args
    args = [a for a in args if a != '--code-only']
    if len(args) != 2:
        print(__doc__)
        sys.exit(1)
    rom, out_dir = args[0], args[1]
    os.makedirs(out_dir, exist_ok=True)
    with open(rom, 'rb') as f:
        ncsd = f.read(0x200)
        if ncsd[0x100:0x104] != b'NCSD':
            fail('not a .3ds cartridge dump (no NCSD header)')
        part0, part0_size = struct.unpack_from('<II', ncsd, 0x120)
        base = part0 * MEDIA
        f.seek(base)
        ncch = f.read(0x200)
        if ncch[0x100:0x104] != b'NCCH':
            fail('the first partition is not an NCCH')
        flags7 = ncch[0x188 + 7]
        if not flags7 & 0x04:
            fail('the dump is encrypted; make a decrypted dump (GodMode9: "decrypt") and try again')
        title = struct.unpack_from('<Q', ncch, 0x118)[0]
        print('title %016X, product %s' % (title, ncch[0x150:0x160].rstrip(b'\0').decode('ascii', 'replace')))
        exefs_off, exefs_size = struct.unpack_from('<II', ncch, 0x1A0)
        romfs_off, romfs_size = struct.unpack_from('<II', ncch, 0x1B0)

        # exheader.bin: the extended header and the access descriptor that follows it
        f.seek(base + 0x200)
        exh = f.read(0x800)
        compressed = exh[0xD] & 1

        # code.bin: .code from the ExeFS, decompressed
        f.seek(base + exefs_off * MEDIA)
        exefs_hdr = f.read(0x200)
        code = None
        for k in range(10):
            name, off, size = struct.unpack_from('<8sII', exefs_hdr, k * 16)
            if name.rstrip(b'\0') == b'.code':
                f.seek(base + exefs_off * MEDIA + 0x200 + off)
                code = f.read(size)
        if code is None:
            fail('no .code in the ExeFS')
        if compressed:
            print('decompressing the code...')
            code = blz_decompress(code)

        def segment(o):
            a, p, n = struct.unpack_from('<III', exh, o)
            return {'address': a, 'pages': p, 'size': n}
        layout = {'title': exh[:8].rstrip(b'\0').decode('ascii', 'replace'), 'program_id': '%016X' % title,
                  'text': segment(0x10), 'rodata': segment(0x20), 'data': segment(0x30),
                  'bss_size': struct.unpack_from('<I', exh, 0x3C)[0], 'code_size': len(code)}
        with open(os.path.join(out_dir, 'layout.json'), 'w') as o:   # for tools/gen
            json.dump(layout, o, indent=1)

        files = {'code.bin': code, 'exheader.bin': exh}
        for name, data in files.items():
            with open(os.path.join(out_dir, name), 'wb') as o:
                o.write(data)

        if code_only:
            ok = True
            for name, data in files.items():
                good = hashlib.sha256(data).hexdigest() == EXPECTED[name]
                ok = ok and good
                print('%-13s %s' % (name, 'checks out' if good else 'DIFFERENT from the supported USA cartridge'))
            if not ok:
                fail('this is not the supported version of the game (USA cartridge)')
            return

        # romfs.bin: the RomFS as it is on the cartridge
        print('copying the RomFS (%d MB)...' % (romfs_size * MEDIA >> 20))
        f.seek(base + romfs_off * MEDIA)
        left = romfs_size * MEDIA
        h = hashlib.sha256()
        with open(os.path.join(out_dir, 'romfs.bin'), 'wb') as o:
            while left:
                chunk = f.read(min(left, 8 << 20))
                if not chunk:
                    fail('the dump ends inside the RomFS')
                o.write(chunk)
                h.update(chunk)
                left -= len(chunk)

    sums = {'code.bin': hashlib.sha256(code).hexdigest(), 'exheader.bin': hashlib.sha256(exh).hexdigest(), 'romfs.bin': h.hexdigest()}
    ok = True
    for name in ('code.bin', 'exheader.bin', 'romfs.bin'):
        good = sums[name] == EXPECTED[name]
        ok = ok and good
        print('%-13s %s' % (name, 'checks out' if good else 'DIFFERENT from the supported USA cartridge (%s)' % sums[name]))
    if not ok:
        fail('this is not the supported version of the game (USA cartridge); the port may not run')
    print('done: copy code.bin, exheader.bin and romfs.bin to sdmc:/switch/albw-nx/')


if __name__ == '__main__':
    main()
