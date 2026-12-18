#!/bin/bash
# albw-nx: builds albw-nx.nro on your own PC from your own game dump (0.5.1, after MSR-nx's
# local_build.sh). It first brings in what was uploaded to the fork on GitHub (git pull), so after
# an upload this one command is all a new build needs.
#
# Run in devkitPro's MSYS2 terminal (Start, devkitPro, MSYS2), from anywhere:
#
#     bash /d/ALBW-nx/ALBW-nx-src/tools/switch/local_build.sh "<dump>" "<MSR-nx kit folder>" ["<official albw-nx.nro>"]
#
#   <dump>                 your decrypted .cci or .3ds, or a folder with code.bin and exheader.bin
#   <MSR-nx kit folder>    the unzipped msr-kit download: only its libuam.a (the shader compiler that
#                          runs on the Switch) is used, the same code ALBW pins (tools/switch/uam)
#   <official albw-nx.nro> optional, needed once: the 0.5.0 release's albw-nx.nro. Its precompiled
#                          shaders and their configurations are copied into this build, so effects do
#                          not compile on the Switch the first time they appear. Kept in build/local.
#
# Windows paths work as they are, in quotes ("D:\Emulation\...\game.cci").
# Needs: devkitPro with switch-dev, Python 3 with capstone (py -3 -m pip install capstone).
# The game files and everything made from them stay in build/local/ (ignored by git). Never commit it.
#
# The first build translates and compiles the game's code (about 15 to 60 minutes, depending on the
# PC). After that only what changed is compiled again.

set -e

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$REPO"

fail() {
    echo
    echo "error: $1"
    exit 1
}

unix_path() {
    if command -v cygpath > /dev/null 2>&1; then cygpath -u "$1"; else echo "$1"; fi
}
win_path() {
    if command -v cygpath > /dev/null 2>&1; then cygpath -w "$1"; else echo "$1"; fi
}

[ -n "$1" ] && [ -n "$2" ] || fail "usage: bash tools/switch/local_build.sh \"<dump>\" \"<MSR-nx kit folder>\" [\"<official albw-nx.nro>\"]"
DUMP="$(unix_path "$1")"
KIT="$(unix_path "$2")"
OFFICIAL=""
[ -z "$3" ] || OFFICIAL="$(unix_path "$3")"

export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
export PATH=$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:$PATH
B=build/local
VERSION="0.5.1q-local"

# ---- the fork's latest files -----------------------------------------------------------------
echo "[1/8] Bringing in the fork's latest files from GitHub"
if [ -d .git ]; then
    BEFORE="$(git rev-parse HEAD)"
    git pull --ff-only || fail "git pull did not work (the message above says why). Files changed in this folder by hand stop it; tell Claude what it printed"
    # an update may have changed this script while bash was running the old copy: start the new one
    if [ "$(git rev-parse HEAD)" != "$BEFORE" ] && [ -z "$ALBW_BUILD_RESTARTED" ]; then
        echo "    updated: starting the new build script"
        export ALBW_BUILD_RESTARTED=1
        exec bash "$REPO/tools/switch/local_build.sh" "$@"
    fi
else
    echo "    not a git clone: building the files as they are"
fi

# ---- tools -----------------------------------------------------------------------------------
echo "[2/8] Checking tools"
command -v aarch64-none-elf-gcc > /dev/null || fail "devkitA64 not found. In this terminal run: pacman -S --needed switch-dev"
command -v nacptool > /dev/null || fail "nacptool not found. In this terminal run: pacman -S --needed switch-dev"
command -v elf2nro > /dev/null || fail "elf2nro not found. In this terminal run: pacman -S --needed switch-dev"
[ -f "$DEVKITPRO/libnx/lib/libdeko3d.a" ] || fail "deko3d not found. In this terminal run: pacman -S --needed switch-dev"
UAM_BIN=""
for u in "$DEVKITPRO/tools/bin/uam.exe" "$DEVKITPRO/tools/bin/uam"; do
    if [ -f "$u" ]; then UAM_BIN="$u"; break; fi
done
[ -n "$UAM_BIN" ] || fail "uam (deko3d's shader compiler) not found. In this terminal run: pacman -S --needed switch-dev uam"
export UAM="$(win_path "$UAM_BIN")"

PY=""
for p in py /c/Windows/py.exe python3 python; do
    if command -v "$p" > /dev/null 2>&1 && "$p" -c "import sys; sys.exit(0 if sys.version_info[0] == 3 else 1)" > /dev/null 2>&1; then
        PY="$p"
        break
    fi
done
[ -n "$PY" ] || fail "Python 3 not found. Install it from python.org (tick 'Add python.exe to PATH'), then reopen this terminal"
# The Windows launcher (py) follows a script's first line ("#!/usr/bin/env python3"), which in MSYS2
# finds MSYS2's own Python instead of the one with capstone; -3 makes it take Windows Python 3.
PYA=""
case "$(basename "$PY")" in py|py.exe) PYA="-3" ;; esac
pyrun() { "$PY" $PYA "$@"; }
pyrun -c "import capstone" > /dev/null 2>&1 || fail "capstone not installed. In PowerShell run: py -3 -m pip install capstone"
echo "    Python: $(pyrun -c 'import sys; print(sys.executable)')"

# ---- inputs ----------------------------------------------------------------------------------
echo "[3/8] Checking the game files and the kit"
[ -f "$KIT/libuam.a" ] || fail "no libuam.a in $KIT (the unzipped msr-kit download)"
mkdir -p "$B/extract" "$B/gen" "$B/nxobj" "$B/nxrt" "$B/out"
if [ -f "$DUMP" ]; then
    # a dump: its code only (no RomFS), once; again only when the dump file changes
    SIG="$(stat -c '%s %Y' "$DUMP")"
    if [ -f "$B/extract/code.bin" ] && [ -f "$B/extract/layout.json" ] && [ "$(cat "$B/extract/dump.sig" 2>/dev/null)" = "$SIG" ]; then
        echo "    game code already taken from the dump"
    else
        echo "    taking the game code from the dump"
        pyrun tools/extract_3ds.py --code-only "$(win_path "$DUMP")" "$B/extract" || fail "extract_3ds.py could not use the dump (see above)"
        echo "$SIG" > "$B/extract/dump.sig"
    fi
elif [ -d "$DUMP" ]; then
    [ -f "$DUMP/code.bin" ] || fail "no code.bin in $DUMP"
    [ -f "$DUMP/exheader.bin" ] || fail "no exheader.bin in $DUMP"
    [ -f "$DUMP/layout.json" ] || fail "no layout.json in $DUMP (made by extract_3ds.py; or give the .cci itself)"
    cp "$DUMP/code.bin" "$DUMP/exheader.bin" "$DUMP/layout.json" "$B/extract/"
else
    fail "not found: $1"
fi

# ---- translate (only when the generator or the CPU headers changed) --------------------------
# extra_entries.txt next to this build (build/local, optional): functions a receipt said ran on the
# interpreter, one "0xADDRESS" per line (odd = Thumb), translated like the rest from then on
EXTRA=""
[ ! -f "$B/extra_entries.txt" ] || EXTRA="$B/extra_entries.txt"
STAMP=$(cat tools/gen/*.py runtime/cpu/*.h runtime/os/*.h "$B/extract/code.bin" $EXTRA | sha256sum | cut -c1-16)
if [ -f "$B/gen/table.c" ] && [ "$(cat "$B/stamp" 2>/dev/null)" = "$STAMP" ]; then
    echo "[4/8] Game code already translated: skipping"
else
    echo "[4/8] Translating the game code to C (a few minutes)"
    rm -rf "$B/gen" "$B/nxobj"
    mkdir -p "$B/gen" "$B/nxobj"
    pyrun tools/gen/discover.py "$B/extract" "$B/extract/functions.csv" > "$B/discover.log" 2>&1 || fail "discover.py failed (see $B/discover.log)"
    pyrun tools/gen/generate.py "$B/extract" "$B/extract/functions.csv" "$B/gen" $EXTRA > "$B/generate.log" 2>&1 || fail "generate.py failed (see $B/generate.log)"
    echo "$STAMP" > "$B/stamp"
fi

# ---- compile the game code (only units not yet compiled) -------------------------------------
echo "[5/8] Compiling the game code (the first time is the long part)"
ARCH="-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE"
FLAGS="-O2 $ARCH -ffunction-sections -fdata-sections -w -fno-strict-aliasing -ffp-contract=off -D__SWITCH__ -DMSR_FN_PROF -Iruntime/cpu -Iruntime/os -I$B/gen"
export FLAGS B
JOBS=$(nproc)
for f in "$B"/gen/unit_*.c "$B/gen/table.c"; do
    o="$B/nxobj/$(basename "$f" .c).o"
    if [ ! -f "$o" ] || [ "$f" -nt "$o" ]; then
        echo "$f"
    fi
done > "$B/todo.txt"
todo=$(wc -l < "$B/todo.txt")
total=$(ls "$B"/gen/unit_*.c "$B/gen/table.c" | wc -l)
echo "    $todo of $total units to compile, $JOBS at a time"
rm -f "$B/failed.txt"
xargs -a "$B/todo.txt" -P "$JOBS" -I{} sh -c '
    f="{}"
    b=$(basename "$f" .c)
    if aarch64-none-elf-gcc $FLAGS -c "$f" -o "$B/nxobj/$b.o.tmp"; then
        mv "$B/nxobj/$b.o.tmp" "$B/nxobj/$b.o"
        echo "    built $b"
    else
        echo "$b" >> "$B/failed.txt"
    fi'
[ ! -f "$B/failed.txt" ] || fail "these units did not compile: $(tr '\n' ' ' < "$B/failed.txt")"

# ---- the runtime (the port's own code and shaders) -------------------------------------------
echo "[6/8] Building the runtime"
pyrun tools/switch/mkshaders.py runtime "$B" || fail "the renderer's shaders did not compile (see above)"
CFLAGS="-O2 $ARCH -ffunction-sections -fdata-sections -fno-strict-aliasing -ffp-contract=off -Wall -Wno-unused -Wno-format-truncation -D__SWITCH__ -DMSR_FN_PROF -I$DEVKITPRO/libnx/include -Iruntime/cpu -Iruntime/os -Iruntime/gpu -I$B/nxout"
RT="cpu/dispatch.c cpu/native.c os/log.c os/mem.c os/svc.c os/kernel.c os/boot.c os/hle_apt.c os/hle_hid_gsp.c os/hle_fs_cfg.c os/sched.c os/hle_dsp.c os/dsp_audio.c os/audio_stretch.c gpu/pica_cmd.c gpu/pica_shader.c gpu/sw_raster.c gpu/sw_light.c gpu/frame_plan.c gpu/capture.c gpu/vsgen.c gpu/fs_straight.c gpu/eye_reuse.c gpu/dk/dk_pica.c gpu/dk/texpack.c switch/port_menu.c switch/albw_ui.c switch/main_nx.c"
rm -f "$B/rt_failed.txt"
for f in $RT; do echo "$f"; done | xargs -P "$JOBS" -I{} sh -c '
    f="{}"
    if ! aarch64-none-elf-gcc '"$CFLAGS"' -c "runtime/$f" -o "'"$B"'/nxrt/$(basename "$f" .c).o"; then
        echo "$f" >> "'"$B"'/rt_failed.txt"
    fi'
[ ! -f "$B/rt_failed.txt" ] || fail "these runtime files did not compile: $(tr '\n' ' ' < "$B/rt_failed.txt")"
aarch64-none-elf-g++ $CFLAGS -fno-exceptions -fno-rtti -Iruntime/gpu/dk -c runtime/gpu/dk/vram_ref.cpp -o "$B/nxrt/vram_ref.o" || fail "vram_ref.cpp did not compile"

# ---- the shader pack and its configurations, from the official albw-nx.nro --------------------
echo "[7/8] Shader pack"
if [ -n "$OFFICIAL" ]; then
    [ -f "$OFFICIAL" ] || fail "not found: $3"
    pyrun - "$(win_path "$OFFICIAL")" "$B/shaders.pack" "$B/fs.bin" <<'PY'
import struct
import sys

nro = open(sys.argv[1], 'rb').read()

# the vertex and fragment shader pack: "MSRVSPK1", count, 0, then (key, offset, size) entries
pack = None
start = 0
while pack is None:
    i = nro.find(b'MSRVSPK1', start)
    if i < 0:
        break
    start = i + 1
    if i % 256:
        continue
    count = struct.unpack_from('<I', nro, i + 8)[0]
    if not 0 < count < 100000:
        continue
    end, last, ok = 0, -1, True
    for k in range(count):
        key, pos, size = struct.unpack_from('<QII', nro, i + 16 + 16 * k)
        if key <= last or pos % 256 or size == 0 or i + pos + size > len(nro) or nro[i + pos:i + pos + 4] != b'DKSH':
            ok = False
            break
        last = key
        end = max(end, pos + size)
    if ok:
        pack = (i, (end + 255) & ~255, count)
if pack is None:
    sys.exit('error: no shader pack found in that albw-nx.nro (is it the 0.5.0 release one?)')
i, end, count = pack
open(sys.argv[2], 'wb').write(nro[i:i + end])
print('    shader pack copied: %d shaders' % count)

# the fragment configurations (fs.bin records: "PFS1", key, register count, pairs, w-buffer flag)
best = (0, 0, 0)
pos = 0
while True:
    j = nro.find(b'PFS1', pos)
    if j < 0:
        break
    pos = j + 1
    if j % 16:
        continue
    n, p = 0, j
    while p + 16 <= len(nro) and nro[p:p + 4] == b'PFS1':
        regs = struct.unpack_from('<I', nro, p + 12)[0]
        if not 0 < regs < 400:
            break
        p += 16 + 8 * regs + 4
        n += 1
    if n > best[0]:
        best = (n, j, p)
    pos = max(pos, p)
n, a, b = best
if n == 0:
    sys.exit('error: no fragment configurations found in that albw-nx.nro')
open(sys.argv[3], 'wb').write(nro[a:b])
print('    fragment configurations copied: %d (the 0.5.0 receipt says 429 close matches)' % n)
PY
fi
PACKOBJ=""
if [ -f "$B/shaders.pack" ]; then
    printf '.section .rodata.msr_pack,"a"\n.global msr_pack_data\n.global msr_pack_end\n.balign 256\nmsr_pack_data:\n.incbin "%s"\nmsr_pack_end:\n' "$B/shaders.pack" > "$B/out/pack_blob.S"
    aarch64-none-elf-gcc $ARCH -c "$B/out/pack_blob.S" -o "$B/out/pack_blob.o"
    PACKOBJ="$B/out/pack_blob.o"
    if [ -f "$B/fs.bin" ]; then
        printf '.section .rodata.msr_fsrec,"a"\n.global msr_fsrec_data\n.global msr_fsrec_end\n.balign 16\nmsr_fsrec_data:\n.incbin "%s"\nmsr_fsrec_end:\n' "$B/fs.bin" > "$B/out/fsrec_blob.S"
        aarch64-none-elf-gcc $ARCH -c "$B/out/fsrec_blob.S" -o "$B/out/fsrec_blob.o"
        PACKOBJ="$PACKOBJ $B/out/fsrec_blob.o"
    fi
else
    echo "    no shader pack yet: give the 0.5.0 release's albw-nx.nro as the third path once"
fi

# ---- link ------------------------------------------------------------------------------------
echo "[8/8] Linking albw-nx.nro"
aarch64-none-elf-gcc -specs=$DEVKITPRO/libnx/switch.specs $ARCH -Wl,--gc-sections \
    -o "$B/out/albw-nx.elf" \
    "$B"/nxrt/*.o \
    "$B"/nxobj/*.o \
    $PACKOBJ \
    "$KIT/libuam.a" \
    -L$DEVKITPRO/libnx/lib -ldeko3d -lnx -lm -lstdc++
nacptool --create "albw-nx" "FurryLilManChild" "$VERSION" "$B/out/albw-nx.nacp"
elf2nro "$B/out/albw-nx.elf" "$B/out/albw-nx.nro" --nacp="$B/out/albw-nx.nacp" --icon=runtime/switch/res/icon.jpg > /dev/null

echo
echo "Done: $VERSION"
echo
echo "    $(win_path "$REPO/$B/out/albw-nx.nro")"
echo
echo "Copy it to sdmc:/switch/albw-nx/ on the Switch, replacing the old albw-nx.nro."
