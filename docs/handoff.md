# Handoff: redlambert/ALBW-nx (December 2026)

This document is for a fresh Claude session that has only this file and the repo. Read it fully,
then `CLAUDE.md`, then the top of `docs/progress-log.md` (newest first). Everything below was true
on 2026-12-20 (0.5.2e, not yet tested on the Switch).

## What this is

- ALBW-nx is FurryLilManChild's native Nintendo Switch port of The Legend of Zelda: A Link Between
  Worlds (3DS, USA cartridge). The game's ARM code is translated to C ahead of time (`tools/gen`)
  and compiled into the .nro. The 3DS GPU (PICA200) is reimplemented on deko3d
  (`runtime/gpu/dk/dk_pica.c`). Upstream: https://github.com/FurryLilManChild/ALBW-nx, release
  0.5.0 (commit 91bf732).
- `redlambert/ALBW-nx` is the owner's fork. The owner is Alec. He plays on a modded Switch, in
  handheld mode, and is not a programmer by background: he follows exact instructions.
- The same author made MSR-nx (Metroid: Samus Returns). Alec's fork `redlambert/MSR-nx` is public
  and further along on GPU speed (its `docs/progress-log.md`, versions 0.8.2 to 0.8.7). ALBW-nx was
  split from MSR-nx before those changes; identifiers still say `msr_`. Ideas move between the two.

## How Alec works (follow these)

- Never use em dashes in anything you write (replies, code comments, docs, commits)
- Bullet points never end with a period
- Answer direct questions briefly and get to action. Plain words, no jargon he would have to look up
- Give a firm recommendation when he asks for one, not a menu of options
- Never build on a guess: get the log, file or video first. Never present a guess as a fact
- Minimize test rounds, even at a higher credit cost: put everything testable into one build, and
  give him one test session that answers all open questions. He dislikes "one more round"
- After two failed attempts with no visible change, stop and find the real cause first
- Don't expand scope without asking. If you worry about including something, say so and ask
- When he challenges a claim, recheck the source instead of defending it
- Review logs and videos fully, not by sampling
- Code deliveries: a zip of only the files changed in that turn, in the repo's folder layout
  (for example `runtime/gpu/dk/dk_pica.c`). He uploads them to GitHub (Add file, Upload files), and
  one command (`local_build.sh`, below) brings them onto his PC and builds. Never tell him to copy
  files into PC folders by hand
- Every delivery says which files go where on the Switch, even when it's only the .nro
- Never put game files (dump, code.bin, exheader, RomFS, generated code, shader packs) in any repo
- Code must be cleanly formatted: one statement per line, nested lines indented
- Never write code that deletes data it was not told to delete
- Never ask him to click the sticks in (both sticks clicked for a picture, or anything else): he
  won't. Diagnostics must happen on their own

## Alec's setup

- Windows PC with devkitPro (switch-dev) and its MSYS2 terminal; Windows Python 3 with capstone
  (run through `py -3`; MSYS2's own python3 has no capstone and crashes, see local_build.sh)
- `D:\ALBW-nx\ALBW-nx-src`: git clone of redlambert/ALBW-nx (never edit it by hand: git pull)
- `D:\ALBW-nx\official-0.5.0.nro`: the 0.5.0 release's albw-nx.nro (source of the shader pack)
- `C:\MSR-kit\libuam.a`: from his MSR-nx "Switch runtime kit" workflow; ALBW pins the same uam
  commit and the same `tools/switch/uam/uam_iface.cpp`, so it is reused
- Dump: `D:\Emulation\3DS Emulation\3DS Games\Legend of Zelda, The - A Link Between Worlds (USA) (En,Fr,Es).cci`
- The build command (one line, in MSYS2; it does git pull first):

      bash /d/ALBW-nx/ALBW-nx-src/tools/switch/local_build.sh "D:\Emulation\3DS Emulation\3DS Games\Legend of Zelda, The - A Link Between Worlds (USA) (En,Fr,Es).cci" "C:\MSR-kit" "D:\ALBW-nx\official-0.5.0.nro"

  Output: `D:\ALBW-nx\ALBW-nx-src\build\local\out\albw-nx.nro`. It should print "fragment
  configurations copied: 429". His MSYS2 window once added `^[[200~` to pasted lines; the fix is
  `bind 'set enable-bracketed-paste off'`
- Switch: `sdmc:/switch/albw-nx/` holds albw-nx.nro, code.bin, exheader.bin, romfs.bin and
  `shadercache11` (keep it). Logs: `sdmc:/switch/albw-nx/switchlogs/runNNN/receipt.txt`; he sends
  the zipped run folder. He cannot give timestamps; find events in the log yourself
- His last runs read CPU 1581 MHz and GPU 460 MHz even with the port menu at Stock: something
  outside the port (likely sys-clk) overclocks. For baselines, ask him to turn it off and check
  the "clocks" in each "speed at" line before trusting a run
- He wants 60 fps at 1.5x (and eventually higher) resolution. His MSR-nx reached 57 to 60 at 2x
  with the GPU at 614 MHz

## Checking code without devkitPro (what worked in the sandbox)

- C: `clang --target=aarch64-linux-gnu -D__x86_64__ -fsyntax-only -std=gnu11 -D__SWITCH__
  -DMSR_FN_PROF` with `-idirafter /usr/include/x86_64-linux-gnu`, headers from clones of
  switchbrew/libnx (`nx/include`) and devkitPro/deko3d (`include`), a stub `sys/lock.h`
  (`_LOCK_T` u32, `_LOCK_RECURSIVE_T` {lock, thread_tag, counter}, `_COND_T` u32) and a stub
  `dk_shaders.h`, plus `-Iruntime/cpu -Iruntime/os -Iruntime/gpu`
- GLSL: npm package `glslang-validator-prebuilt-predownloaded`; wrap `vram_ops.inc` with
  `WRAPPER` from `tools/switch/mkshaders.py` for each name in its `KERNELS` list
- VRAM kernels on the CPU: `g++ -O2 -I runtime/gpu/dk tools/tests/vram_ops_test.cpp` (669 checks)
- You cannot build the game here (it needs his dump). Say so; his build is the real test

## What was done (all in the fork)

0.5.1 (uploaded, built and run as run004):
- `tools/switch/local_build.sh` (new): git pull, then the whole build from the .cci
  (`tools/extract_3ds.py --code-only`), the shader pack and fragment configurations copied out of
  the official .nro, libuam.a from the MSR kit. `tools/switch/mkshaders.py` takes `UAM` from the
  environment
- Kept draw states (Draw state Translated, `vals_same` in dk_draw) now look their textures up
  again, are bound again after a VRAM kernel (`Xlate.kruns`) or when pixel shader values differ,
  and wait for image writes. Receipt line "kept draw states bound again". run004: all 0, all run
- Shared descriptor set rewritten after MSR-nx 0.8.3 to 0.8.5 (65536 image slots in 4 parts with
  fences, samplers by content). Receipt line "shared set"
- Screen buffers row (2 or 3), from MSR-nx 0.8.7
- `vram_ops.inc`: a pixel read with one or two word loads (`ldpx`); `k_store` does not read VRAM
  first. Passes vram_ops_test.cpp
- RomFS reads over 64 KB through an unbuffered `open()` handle. Receipt line "large file reads"

0.5.1b (in the zip that came with this handoff; to be uploaded):
- Texture bindings default back to Per draw
- Reuse test row (see below), version 0.5.1b, local_build.sh restarts itself after pulling an update
- This file and a progress-log entry

0.5.1c (the zip after run005):
- The page going down leaves TaskMainGame paused when the game's own Items screen is up
- Gear and Items tabs offered with the map; map buttons and tabs left out while the game's Items
  screen is up; no "all checked" fallback while some layouts were in use before
- A held on the page is a finger held (drags work)
- 0.5.1d: each new set of page buttons writes page_NN.txt in the run folder (every bottom screen
  pane, the first 12 sets), no button needed

## Measurements so far

- run001, run002 (0.5.0, overclocked): 59.8 fps nearly everywhere; hitches only on loading
- run003 (0.5.0, stock CPU 1020 / GPU 307): 59 to 60 in most places, 42 to 50 in busy ones (around
  4:00 to 4:30 and 5:05 to 5:20 of the run), GPU idle only 5 to 10% there; 70 to 80 us of GPU time
  per draw, 200 to 260 draws a picture; VRAM work about 3 ms a picture. Area changes 14 to 30 ms
  of game code (file reads 6.6 ms of it). Big reads 13 to 25 MB/s
- run004 (0.5.1, overclocked, Shared default): flicker much worse; Shared made up to 13,000 full
  barriers per 5 s; large reads 33 to 42 MB/s

## Open problems, in priority order

Current state (0.5.2b): the Shared flicker hunt is closed. Per draw is the setting (default, and the
saved key moved to descperdraw6). Speed is now the main open problem: make Per draw hold 60 by making
everything else cheaper. The items below are history; 2 and 3 are superseded by this paragraph.

0. run005 (0.5.1b): Alec reports the text flicker gone without using the Reuse test. Not yet
   seen across a long run. If it comes back, the Reuse test row below is still in the menu
1. Text flicker (not in upstream's known issues). In text boxes, runs of letters go blank for one
   frame, every 0.1 to 0.3 s, two- and three-line boxes alike. Alec's tests: Draw state Full or
   State uploads Every draw each remove it; GPU sync, Graphics thread, Skip unseen work do not.
   Both working settings turn off kept draw states (`fast`/`vals_same` in dk_draw). 0.5.1's checks
   ruled out stale textures, kernels in between, pixel shader values and image-write waits.
   Not yet ruled out: the descriptor and texture binds a kept draw skips, and the structure part of
   a kept state (render target lookup, translation, render state binds, the stencil set).
   0.5.1b's "Reuse test" row splits this, one choice at a time with a text box open:
   - 1 "No kept values": flicker gone means the cause is in the value reuse (vals_same)
   - 2 "Bind textures again": gone means the skipped descriptor and texture binds
   - 3 "Look up state again": gone means the kept structure (target, translation, state binds)
   The receipt's "reuse test" line confirms each choice was active. Find the exact cause in that
   part, fix it, then remove the row
2. (0.5.1m: Per draw is the default again. Shared flickers on the title screen and UI, run012 to
   run014; 0.5.1l's waits before overwrites did not help.) Shared texture bindings flickered far
   worse than Per draw in run004. Upstream parked it too ("test10b").
   One theory, not tested: the GPU's descriptor cache holds lines covering slots written later
   (0.5.1 removed upstream's per-write `DkInvalidateFlags_Descriptors`). Shared matters for speed:
   in MSR-nx it gave +10 to 13 fps, and run003 shows the GPU is the limit in busy scenes
3. Speed at 1.5x: run010 (0.5.1i, flicker fixed, overclocked) holds 60 nearly everywhere but dips
   to 43 to 53 where the draw count triples (often water). GPU bound, about 60 us per draw. Alec
   wants real optimization first and a GPU-only overclock as a last resort. 0.5.1j has the tools to
   find where the per-draw time goes. Screen buffers 3 has not been judged yet. Stock clocks after
4. Upstream known issue: bottom screen highlights on spots without a button. 0.5.1c fixed the
   tabs and the Items page leaks (see the progress log). Still open: pin delete button, an unplaced
   pin, empty item slots, the 26x40 button at 0,179 on the Items page. Fix them from the
   page_NN.txt pane dumps in the run folder
5. Upstream known issue: a lost frame crossing overworld screen edges. Alec chose to leave it
   out: the game's own area-change code is the cost, not file reads

0.5.1e to 0.5.1i: see the progress log (the bottom screen page, the pointer, the lamp softlock, the
large-picture switching, Draw state Check by default). run010 on 0.5.1i: flicker about 99% gone.

0.5.1j (uploaded, run011): GPU measuring tools on the GPU test row (Trace 2 s, A/B bindings) and a
receipt line per render target. Its Capture 1 s crashed the game (see the progress log).

0.5.1k (uploaded, run012): Texture bindings Shared by default (run011: 59.9 against 39 at stock
GPU clock at a slow spot), Capture off the GPU test row. run012: UI flicker at the title screen.

0.5.1l (uploaded, run014): a full barrier before textures, the light tables and CPU render target
uploads are written over in place. It did not stop the Shared flicker.

0.5.1m (uploaded): Per draw by default again; four Shared tests on the GPU test row. Alec's
results: wait, both and rebind stopped the Shared flicker, new cache did not.

0.5.1n (uploaded, run016, run017): a full barrier before clears. run017: Shared still flickered,
and the clear wait fired 0 times while Shared was on, so the fix was never reached.

0.5.1o (uploaded, run018, run019): the hazard checker (hz_access) found 0 image clashes. run019:
GPU sync Safe and Graphics thread Off did not stop the Shared flicker. The run017-era capture of the
pause menu shows the flicker as draws using the wrong texture (red blobs for letters, the dim
overlay and the Quit frame missing), not torn or half-drawn pictures.

0.5.1p (to be uploaded): Shared made to work as MSR-nx's (which does not flicker): no kept values
under Shared (every draw writes fresh slots; MSR-nx has no vals_same), and VRAM jobs put their
descriptors in the shared set instead of binding a set of their own (kernel_ex). Per draw is still
the default. Plus the draw probe: GPU test "Draw probe" (starts as the menu closes, about 5 s).
Every draw uses pica_fsh_probe (pica_fsh.glsl with PROBE, built by mkshaders.py; the normal
shaders compile byte-identical), which writes per draw the size and middle texel of each texture it
sampled. Pictures alternate Per draw and Shared; Shared draws are checked against Per draw's view of
each image, and their slots are read back after the GPU is idle. Receipt lines start "probe:".
Caveat: probe pictures use the general shader, which changes GPU timing.

0.5.1p run020: the flicker kept going during the probe (capture), and the probe logged 0 wrong. Its
pictures ended only at top-screen latches, which at a pause screen come 0 to 1.4 a second, so the
bottom-screen frames where the flicker was went unchecked. The capture's flicker frames show UI
pieces drawn with the top screen's gameplay picture (map area, right panel), and text cut off.

0.5.1q (to be uploaded): the probe rebuilt (dk_pica.c, "0.5.1p: the draw probe"; pica_fsh.glsl PROBE):
pictures end at either screen's latch, or by the probe itself at a draw's start after 100 ms with no
swap or near the draw limit; turns of 3 pictures, Per draw then Shared; at least 10 s and 30 Shared
pictures, at most 20 s. Per draw: size, middle texel and a 4-texel hash per unit, the draw's
fragment count. Checks: wrong image (size), wrong pixels at the same content version (HzImg.cgen,
moved by every write hz_access sees) or against a static texture's last Per draw content, missing or
cut draws (fragments against Per draw for the same draw signature), and after the GPU is idle the
slots, vertex bytes, index bytes and vertex program copy against what was written. Self-test:
planted wrong textures (unit 0 pointed at the draw before's slot) and planted skipped draws in the
first 6 Shared pictures, with caught counts. Also: last writer and picture of each flagged texture,
redirected targets (eye reuse), an address map with overlaps (screen buffers, targets, sampled
textures), a timeline of every GPU step (and the main thread's screen reads) of up to 3 pictures with
findings, in probe_timeline.txt in the run folder. Report lines start "probe:".

0.5.1q run021: two probe runs (pause screen, NPC text box), 30 Shared pictures each: 0 wrong images, 0
wrong pixels, 0 missing or cut draws, 0 overwrites; self-test caught all 23 checkable planted errors.
Both captures: no flicker for exactly the probe's run, flicker right before and right after. The probe
makes the CPU wait for the GPU at every picture (flush(1) at each latch) and runs every draw on the
general shader; one of those stops the flicker.

0.5.1r (to be uploaded): the overwrite guard (dk_pica.c, guard_write): every CPU write into GPU memory
(dyn_alloc, desc_img_put) is checked against the spans of submits whose fence has not passed (one
span per submit, counted on without wrapping). Hits are logged with size, alignment, caller address
(resolve with the .elf), submit and picture; the 5 s report counts them. GPU test choices 12 "Shared:
idle each picture" (flush(1) at each latch) and 13 "Shared: general shader" (sh[1] = &g_fsh), to tell
which of the probe's two changes stops the flicker.

0.5.1s (to be uploaded), after a gap check of 0.5.1r: the probe no longer makes the CPU wait (four
pictures in flight, each checked once its fence passes: PROBE_RING, probe_collect), so it watches
the flicker's own conditions; GPU test 14 "Shared: idle each submit" (CPU waits after every flush)
and 15 "Shared: GPU wait at each batch" (a full barrier at each list's first Shared draw, the CPU
does not wait), to split 12's two effects; the guard also covers command memory chunks.

0.5.1s results (Alec, 2026-12-19): 7 "Shared: wait" stopped the flicker but the menu crawled and
the game crashed; 8 new cache flickered; 9 both and 10 rebind stopped it (title screen, speed not
measured); 12 idle each picture flickered (29 frames); 13 general shader showed none but ran at 1.4
to 2.6 pictures/s; 14 idle each submit flickered (11 frames); 15 GPU wait at each batch flickered (62
frames). run023: State uploads Every draw, Draw state Full and Skip unseen work Off each still
flicker (0.5.1t, which forced them off under Shared, was built and dropped).

deko3d source (devkitPro/deko3d, source/maxwell/gpu_base.cpp, read 2026-12-19): DkBarrier_Full is
only a host wait (SetReference, a new gpfifo entry with NoPrefetch); with no flags it clears no
cache. Fragments is FragmentBarrier plus WFI, Primitives is a 3D WaitForIdle. The descriptor
invalidate is InvalidateTextureHeaderCacheNoWfi and InvalidateSamplerCacheNoWfi in every mode.
dkCmdBufBindImageDescriptorSet sets SetTexHeaderPool on 3D and compute. So 7 ending the flicker with
no cache cleared means a wait alone is enough; with 14 ruling out slots carried between lists, stale
descriptor slots are not the cause. Some draw in a list needs a wait before it that it does not get,
outside what the 0.5.1o checker tracks (it compares images by memory and found 0).

0.5.1u (to be uploaded):
- Light waits: g_tex_written has two bits. A picture the 3D engine drew (target switch) gets
  DkBarrier_Fragments + image cache clear before the next draw (tex_wait); a copy-engine write
  (surface upload, texture upload, light tables) keeps the full wait. The 0.5.1l and 0.5.1n waits
  are unchanged
- Receipt line "waits (0.5.1u)" in the 5 s report: barriers per top-screen picture by kind, light
  waits by kind, image descriptors written per picture
- The comparison check (dk_pica.c, "0.5.1u: the comparison check", ChkEnt, chk_*): automatic with
  Texture bindings Shared and no GPU test, first 20 s after Shared is seen, then every 15 s, at most
  12 checks, stops after 3 that found a draw. At a top-screen latch it waits for GPU idle and saves
  all GPU picture memory (g_img, shadow, VRAM, screen pictures, scaled pictures, readback, uniforms,
  about 180 MB, allocated on the first check) and hashes it in 64 KB blocks. The next picture is
  recorded with each draw starting its own command list (chk_split in dk_draw; flushes go through
  chk_submit; the command buffer is not cleared until the check ends; ring, slot and command memory
  wraps mark the recording unusable). At the next top-screen latch the queue lock is held and the
  picture is replayed from the saved memory: twice with a full wait before every draw (the
  reference, must match itself), 8 times as recorded (how often it differs sets the repeats per
  test for a 5% miss chance, at most 12), then a binary search on "waits before every draw from k
  on" for the draw that needs one, up to 4 draws, then which of 6 lighter waits is enough before
  each. Last, a reference replay, so the game goes on from a correct picture. The game pauses while
  a check runs. Receipt lines start "check". Lines name the draw (target, size, depth, shader key,
  vertices, textures on), what it reads and writes, the up to 6 steps before it back to a full
  wait, and the images over the blocks that differ
- Not compiled with devkitPro in the sandbox: a host clang and gcc syntax pass against libnx and
  deko3d headers (stub dk_shaders.h) showed no new errors or warnings

run025 (0.5.1u, Shared, stock clocks): 5 checks. Checks 1 and 4 matched the reference in 8 of 8
replays; 2, 3 and 5 differed in 8, 7 and 8 of 8 (the top screen's target 1F0BB880, the large screen
picture made from it, and the VRAM written from it). The binary search named different draws each
time and 4 waits never made it match: the difference is spread over many draws, not one. 8 of the 11
draws it named were UI and text draws (6 to 24 vertices, textures from main memory, one a 512x1024
4-bit texture, likely the font), 3 were model draws. Light waits: about 1 per picture became a
Fragments wait; 30 to 45 full waits per picture remain, all after texture uploads mid-picture. Speed:
59 to 60 in most places, 40 to 43 in busy spots. Alec: the flicker is only ever UI and text, never
models. The "eyes: left 0, right N" receipt line: with 3D off both eyes are one target, and
eye_reuse.c counts such draws under right; eye reuse itself is off on the Switch (only the probe
tool calls eye_reuse_set(1)).

0.5.1v (to be uploaded):
- Draw kinds (draw_cat, CAT_): UI and text (lighting off, every enabled texture from main memory
  or none), layer passes (a texture that is a render target, a snapshot of one or a large screen
  picture), other (models, HD textures). Counted per picture in the receipt ("draw kinds")
- The check's binary search is replaced by a grid: the picture as recorded 6 times, then a wait
  before every draw of a set (UI and text; UI, text and layer passes; every draw) in 5 strengths
  (full with caches cleared, full, Primitives, Fragments with image cache cleared, cache clears with
  no wait), each until it differs or 6 replays. Plus samples of the first 3 UI draws
- The fix (chk_choose, g_fix_set, g_fix_w): the lightest wait that held for the smallest set is put
  before those draws live (Shared only, dk_draw phase C), added to any fix already on. Checks go on
  every 15 s (at most 12) and stop after 2 in a row match with the fix on. Receipt lines "fix:"

run026 (0.5.1v): check 2 differed in 4 of 6 replays; before UI and text draws a full wait and a
Primitives wait held, a Fragments wait and cache clears alone did not. The build put a Primitives wait
before every UI and text draw (about 70 to 108 a picture) at 44 s; checks 3 and 4 matched. Alec: the
flicker was gone but it played far worse than Per draw. The receipt's "pictures per second" average
hid it; "game frames" shows 30 to 85 late frames per 5 s in many windows. Alec's rule from this: a
fix that plays worse than Per draw is worse than no fix. Also found: "GPU time: draws 0 ms" from the
first check on, because chk_latch cleared the commands recorded after the last submit (flush_body's
own timer mark), and ts_collect waits for marks in order.

0.5.1w (to be uploaded):
- The timer mark is submitted before the clear at the end of a check
- Receipt line "late pictures": gaps between top-screen pictures over 20 ms and over 36 ms
- Fix 2 (g_first_ui): a Primitives wait only before a UI or text draw that follows another kind
- Fix 3 (g_fresh_ubo): no waits; each draw's vertex, fragment and FSC uniform values are copied into
  ring memory of their own (taken in phase B, since taking ring memory may submit the list) and bound
  each draw; VRAM jobs' parameters likewise (kfresh). Theory: draws overlapping read the next draw's
  values from the one g_ubo block. Not confirmed
- The rotation (rot_picture, at the end of dk_pica.c): from 20 s, 20 s turns of Per draw, Shared with
  fix 2, Shared with fix 3, 3 rounds, the first 2 s of each turn not counted, two checks in each Shared
  turn (picture as recorded against the full-wait reference, 6 replays, no grid). Kept for the rest
  of the session: a fix with no differing check, at least one matching, and late pictures no more
  often than Per draw (fewest late wins); otherwise Per draw. The port menu's Texture bindings is
  ignored while the rotation runs. The 0.5.1v fix (g_fix_set) is never turned on now

run027 (0.5.1v again, CPU 1020 MHz): the 0.5.1v fix came on at 68 s; late frames 55 to 89 per 5 s in
busy scenes. The CPU clock read 1683 MHz in run023 and run024, 1224 in run025, run026 and run028, 1020
in run027, with the port menu at Stock every time: something outside the port sets it. At 1020 MHz the
graphics thread needs 15 to 16 ms per picture in 300-draw scenes. Check the clocks before comparing runs.

run028 (0.5.1w): Per draw 6.6% late pictures, fix 2 0.5%, fix 3 0.1%; all 12 checks of the two fixes
differed. Alec: the smoothest turns flickered as badly as ever. Both fixes failed. In a busy Per draw turn
"GPU time: draws" read 4249 ms of 5 s (the GPU full). Ruled out since: the shared uniform block (fix 3)
and vertex and index data (dk_draw copies them into fresh ring memory every draw; the vertex program
copy too, when it changes). Alec cannot tell which turn he is watching unless the screen says so.

Dekopon (github.com/PalindromicBreadLoaf/Dekopon, open source, Azahar based, its own deko3d renderer;
Spectra, a closed 3DS player for Switch, says it is built on it) runs draws with no waits between them
and orders copies like this (dk_rasterizer.cpp, dk_texture_runtime.cpp): a Primitives wait before a
copy when draws are pending (TransferBegin), a 3D NoOperation command (0x80000040) after each copy
(TransferEnd, no comment saying why), a Full wait before the next draw after a copy, the descriptor
caches refreshed in the wait whenever new descriptors were written, a Fragments wait with the image
cache refreshed when the render target changes or a draw samples its bound target.

0.5.1x (to be uploaded):
- g_dk_rules under Shared ("Dekopon rules"): xfer_pre (Primitives wait when g_render_pending) and
  xfer_post (the 3D no-op) around the in-game copies (vram_upload, the screen picture copy, surf_upload,
  surf_readback, the texture and light table uploads, VRAM DMA); g_desc_inval set whenever a draw or a
  VRAM job writes new shared descriptors; a Fragments wait before a draw whose texture is its own render
  target. On top of the existing waits. Receipt line "Dekopon rules (0.5.1x)" with per-picture counts
- The rotation now: Per draw and Shared with Dekopon rules, 4 rounds of 20 s turns, two checks in each
  Shared turn. Kept: Dekopon rules if no check differed, at least one matched, and late pictures no
  more often than Per draw; else Per draw. Fixes 2 and 3 are no longer tried (code still there)
- On-screen label, top left (dkr_rot_label, port_menu_label): "Turn N of 8: Per draw" or "Dekopon
  rules", then "Kept: ..." for 10 s
- Check lines name the setup ("fix on: Dekopon rules") instead of the stale "none"
- Pictures of the difference: at the first differing replay of a check (first 3 such checks), the
  colour render targets over the differing blocks go to checkN_wrong_target_ADDR.png and every other
  differing block (up to 48) to checkN_wrong_blocks.bin ("ALBWBLK1", count, then per block region,
  offset, bytes, 0, then the bytes); the same after the closing reference replay as checkN_right_*.
  Receipt line "check: pictures of the difference saved" names the targets (address, size, PICA format)
  and, for VRAM blocks, the colour target stored there. PNGs are the GPU images as stored (portrait,
  rows as the renderer keeps them): rotate when viewing. Regions by number: 0 render targets and
  textures, 1 copy snapshots, 2 VRAM, 3 screen pictures, 4 scaled screen pictures, 5 readback, 6
  uniforms (when all exist)

run029 (0.5.1x): Dekopon rules differed in all 8 checks; Alec saw the flicker unchanged. Late pictures:
Per draw 3.0% (0.8% without one busy turn), Shared with Dekopon rules 0.2%. The saved pictures (file
select) show the flicker itself: single letters and small UI pieces missing whole, the background
intact, no garbage, no older picture. "New file" came out "ile" and "Ne  i"; part of the gold highlight
frame; the "1" diamond and the round face icon by "Kakariko". The render target itself is wrong, not
only its VRAM copy. Note: "draw writes depth target" in check samples only means a depth buffer is
attached (hz_access logs it whenever ds is bound), not that depth is tested or written.

### Suspects (keep this table up to date every round)

| # | Possible cause | Status | Evidence |
|---|---|---|---|
| 1 | Per-draw values (uniform block) | Ruled out | fix 3, run028 |
| 2 | Vertex and index data | Ruled out | dk_draw: fresh ring memory every draw |
| 3 | Vertex program copy | Ruled out | fresh ring memory when it changes |
| 4 | Texture descriptors and samplers | Ruled out | 0.5.1s plain wait fixes, cache refresh alone does not; run029 refresh each draw did not |
| 5 | Copy and upload ordering | Ruled out | Dekopon rules, run029 |
| 6 | Saving the picture to VRAM | Ruled out | the render target itself is wrong (run029 pictures) |
| 7 | Overwrites of memory the GPU still needs | Ruled out | guard 0 hits |
| 8 | Several submits per picture | Ruled out | idle each submit, 0.5.1s |
| 9 | Eye reuse, skip unseen work, HD textures | Ruled out | off |
| 10 | Letter texture contents | CAUSE (with #17) | run031: flat UI right 24 of 24, controls wrong 13 of 18. 0.5.2a: fixed texture splits #10 from #17 |
| 11 | VRAM conversion jobs | Ruled out (thin) | run031: all waits 1 of 6 wrong on screen, one usable check |
| 12 | Render target clears and switches | Ruled out (thin) | as #11 |
| 13 | Light tables image | Ruled out | run030 check 5: stand-in still differed 4 of 6, on screen |
| 14 | Depth test | Ruled out | run030 check 3: off for UI, still differed 6 of 6 ("ile") |
| 15 | Stencil test | Ruled out | run030 check 3, same |
| 16 | Draw settings skipped by kept draw states | Ruled out | run031: still wrong 15 of 24 on screen |
| 17 | Texture handles (how a draw finds its texture) | CAUSE (with #10) | as #10. 0.5.2a: own slots, the candidate fix |
| 18 | Scissor and viewport | Ruled out | as #16 |
| 19 | Blend and color write | Ruled out | as #16 |
| 20 | Alpha test | Ruled out | its values travel with #1 |
| 21 | Stale caches of any kind | Ruled out | 0.5.1s |
| 22 | Pixel shader code changing in use | Ruled out | compiled shaders are append-only |
| 23 | The game itself | Ruled out | Per draw never flickers |
| 24 | Resolution scaler | Ruled out | run031: native size still wrong 15 of 18 |
| 25 | deko3d's own waits | Not testable directly | what is left if every other row is ruled out |

0.5.1y (to be uploaded): the suspect test replaces the rotation (rot_picture, at the end of dk_pica.c).
From 20 s, a check about every 12 s, 15 in all (k_sw_plan): control, draw settings, no depth/stencil,
flat UI, light tables, all waits, twice; then 3 controls at native size (g_scale_req 2, 5 s to settle),
then the scaler and Texture bindings back to the menu's choices. Shared throughout, Dekopon rules and
fixes 2 and 3 off. g_sv is the change, applied only while g_chk_rec (SV()): SV_REBIND sets g_state_valid
and g_x.valid to 0 at each draw and builds every translation (xm 0), so every setting and uniform is
bound again (the set is not rebound, which would wait); SV_NODEPTH and SV_FLAT bind a changed depth
state or the flat pixel shader for UI draws after the state block (sv_override makes the next draw bind
everything again); SV_LUT gives unlit draws g_lut_stand (never written) for unit 3 and disabled units;
SV_WAITS makes gpu_barrier, wait_before_overwrite and the clear wait ignore g_clean. Every recorded
picture logs its UI draws' depth test, depth write and stencil use ("check: suspect test N"). Pictures
saved once per suspect kind. At the end, "suspects:" lines give each row RULED OUT, CAUSE, or NO RESULT.
On-screen label "Test N/15: ...". CHK_CHECKS 24. Label 512 wide.

run030 (0.5.1y, CPU 1224, GPU 460, file select): 5 of 15 checks before a crash. 1 control matched, 2 draw
settings differed only in VRAM 003A0000 (no target there; screen right), 3 depth and stencil off differed
6 of 6 with the flicker on screen, 4 flat UI matched, 5 light tables differed 4 of 6 on screen. Test 6 "all
waits" crashed: Atmosphere 2359-0001 = deko3d abort, DkResult_Fail. In deko3d's source (dk_queue.cpp,
gpu_error.cpp, dk_swapchain.cpp) that error at run time almost always follows the GPU channel entering an
error state (a GPU fault), which deko3d's release build reports with no message. 0.5.1s's "Shared: wait"
crash looks the same. Crash addresses: graphics thread PC albw-nx + 0x1afae5c, our frames + 0xf91c,
+ 0xffcc, + 0x186f8, + 0x2fb34, + 0x31a64. Resolved with the 0.5.1y .elf: gx_worker > latch_renderer >
dk_latch_timed > chk_run > chk_replay (the dkQueueFlush after a recorded flush in its loop) > deko3d
Queue::flush > RaiseError(Fail): the check's replay crashed, not the live game. Fail there means the queue
was already in an error state (GPU fault) or the kickoff failed with no GPU error; the dump can't tell which.
Known flaw fixed in 0.5.1z: the replay counted a full wait as 1 gpfifo entry (deko3d: 2) and flushed at 1900
without ever waiting, so all-waits replays could overfill the 2048-entry GPU queue (CHK_GP_PEND 1024 now).

0.5.1z (to be uploaded): plan control, draw settings, flat UI x4, 3 native controls, all waits x2 last (the
scaler goes back to the menu's size, 5 s to settle, before them). g_sw_scr / chk_screen_diff: replays where
a colour render target or VRAM holding one differed; verdicts use only those, "only elsewhere" counted on
its own. A "suspects: test N of 17" line after every check. Depth/stencil and light-table checks dropped.
Replay queue: chk_replay waits for the GPU when entries since it was last idle would pass CHK_GP_PEND
(1024), counting 2 per full wait (bars[] now u16); "check N: done" gives the most entries in one replay and
the waits added; msr_log_pump runs before and after each check's replays (log.c: g_pump_lock). If the
all-waits checks still crash with this, it is the GPU-fault path: the receipt names the check and its counts.

run031 (0.5.1z, no crash): controls wrong on screen 13 of 18; flat UI right 24 of 24 (CAUSE: what UI
and text draws read from their textures); draw settings, native size ruled out; all waits ruled out on one
usable check. Light tables were ruled out in run030, so #10 (contents) or #17 (finding the texture) is left.
Earlier captures (wrong textures: red blobs, gameplay picture in UI pieces) lean to #17, not proven.

0.5.2a (to be uploaded): plan control, fixed texture, own slots, four rounds (12 checks, about 3 minutes).
SV_TEXCONST: UI draws' enabled units get g_tex_stand's descriptor (8x8 RGBA8, never written) through the
normal fresh slots. SV_OWNSLOT: UI draws' 4 descriptors go to own_slot (top DESC_OWN_N = 1024 slots, kept by
content, written once with g_desc_inval; the table starts over with flush(1) at 3/4 and marks a recording
unusable); DESC_SEG_N shrank to (65536 - 1024) / 4. chk_ui_writes: per check, the textures UI draws read
that the same picture wrote, with the writer kind and when (before, between, after the UI reads).

run032 (0.5.2a, all 12 checks): controls wrong on screen in 2 of 4 checks (9 of 24 replays); fixed texture
right 24 of 24; own slots wrong 16 of 24 (did not fix it). The receipt's fixed-texture verdict ("contents,
#10") is not sound: every UI draw got the same stand-in, so a UI draw reading another UI draw's texture
could not show. chk_ui_writes found no write to any texture UI draws read during the picture (the one
"render target" it listed was the screen's own target, read by the copy to VRAM inside the same entry,
not sampled), which leaves #17, a draw reading another draw's texture, as the strongest reading. Not
proven. Every working fix so far is a wait before the UI draws (run026, Shared: wait, Shared: rebind),
and Per draw is the same in effect (binding its own set waits); none played better than Per draw.

0.5.2b (to be uploaded): Per draw kept; the flicker test code removed: the comparison check, suspect test
and rotation, fixes 2 and 3, Dekopon rules, the 0.5.1v fix and draw kinds, the draw probe (code, shader,
mkshaders job, PROBE blocks: pica_fsh.glsl and mkshaders.py are byte-identical to 0.5.1o again), the
hazard checker, the overwrite and command chunk guards, GPU test choices 7 to 15 and 11, the startup
self-tests (fragment shader and scaler), the on-screen test label (main_nx.c, port_menu.c/h). Kept as
measuring tools for the speed work: the 5 s reports (dkr_hz_report now gives the waits and late pictures
lines only), hitch lines, the trace and A/B (GPU test row), layout dumps (the highlight issue is still
open). The Shared texture bindings option is still in the menu; it flickers.

### Final state of the suspects table (0.5.2b)

Ruled out: #1 to #9, #11 to #16, #18 to #24 (as listed above). #10 or #17 is where it is: what UI and text
draws read from their textures (flat UI: right 24 of 24 in run031). #17 is the strongest reading (run032).
Not fixed without a wait; settled on Per draw.

### 0.5.2c: what keeps Per draw from flickering (review of 0.5.1w to 0.5.2b)

The stop line rested on "Per draw's own set makes the GPU wait, so a UI-only Per draw is the same as
run026's Primitives wait before UI draws". The numbers argue against it: run026 waited before only
the UI and text draws (70 to 108 a picture) and was 15 to 30% late in many 5 s windows; Per draw binds
before every draw (150 to 300 a picture) and was 3.0% late in run029. So Per draw's bind is likely not
a full wait. Two candidates for what protects it:
- Candidate 1, the texture numbers: deko3d writes a draw's texture handles into its driver constant
  buffer (dkCmdBufBindTextures, LoadConstbufData, source/cmd_bind_common.cpp). Under Shared they change
  every draw, under Per draw they are always 0 to 3. Fits flat UI right, fixed stand-in texture right,
  own slots wrong, fix 3 (fresh uniforms) failing. Bindless textures were the first idea for a fix,
  but the shader pack is copied finished from the official 0.5.0 nro (local_build.sh step 7), so the
  pack's shaders cannot be changed
- Candidate 2, the bind itself: binding a set refreshes the texture side in a way lighter than a
  Primitives wait. Fits old GPU test 10 ("Shared: rebind" stopped the flicker on the title screen with
  the numbers still changing; 10 s, never timed)
Crash note: in libnx a full gpfifo fails in nvGpuChannelAppendEntry (inside submitCommands), not in
Queue::flush, so the 0.5.1y crash in Queue::flush more likely followed an earlier GPU fault. The check
is gone, so this only matters if it comes back (log the queue's error state then).

0.5.2c adds three choices to the Texture bindings row (g_ui_mode, saved as texbind7, default Per draw):
"Shared, UI rebind" (the shared set bound again before each UI and text draw), "Shared, UI own set"
(UI and text draws bound exactly as Per draw), "Shared, rebind all" (old test 10). UI and text draws:
lighting off and every enabled texture from main memory or none (the set run026's wait fixed). The
5 s report adds a "Shared variant" line.

### 0.5.2d: the flicker fixed

run035/036 (0.5.2c, Alec's eyes, clocks mildly raised): "Shared, UI rebind" and "Shared, UI own set"
had no flicker; "Shared, rebind all" had none either but played like Per draw. So candidate 2 holds:
binding a set is what keeps draws from flickering, not the texture numbers. run035 at one set of clocks
(CPU 1326, GPU 537, memory 1600): GPU time a draw 54 to 65 us on Per draw, 40 to 43 on UI rebind, 45 on
UI own set; late pictures 0 to 2 per 5 s on UI rebind. run036 (mostly UI rebind, clocks moving): 59 to
60 fps at GPU 460 and up; at stock (1020/307) busy stretches ran 24 to 48 fps with many late pictures
(no Per draw at 307 in the same spot to compare).

0.5.2d: Texture bindings is "Shared" (the shared set bound again before each UI and text draw,
g_ui_mode) by default, with "Per draw" as the fallback; saved as texbind8, so earlier saves are not
read. Plain Shared, UI own set and rebind all are gone. The 5 s report's "UI rebind" line gives UI
draws and rebinds per picture. Note: an outside clock tool (sys-clk's temporary override) raised the
clocks in run034; the port changes clocks only through its menu, and logs every change.

### 0.5.2e: HD textures (run039)

Alec: "there are issues with the hd textures both not rendering correctly, AND reintroducing the
flicker when turned on." run039 (0.5.2d, HD on from 15 s, 3D screen resolution 1.5x, CPU 1224 / GPU
460 / memory 1331 MHz) and three album clips:
- Flicker: the map and items page showed the rupee count red, the B sword missing and the Gear and
  Items tabs dark for single frames. The pack replaces exactly those textures (font 512x1024 format 11,
  HUD icons format 4 and 13). The 0.5.2d UI test only accepted pointers into g_tex, so a draw with an
  HD texture got no rebind
- Low resolution: 37 of 331 pack textures matched, so they were drawn. Every draw goes to one 240x400
  target (1F0BB880) at the scaler's size; the top screen is shown from the large picture (k_hires),
  but the bottom screen's transfer (first 320 rows to a 240x320 framebuffer) shrank it to 320x240,
  shown stretched (3x on the map page). The scaler also stopped at 2x, under the pack's 3x
- Unexplained, likely not related: the 61 s report's clocks (CPU 1785, GPU 76) with a 1.7 s freeze
  (frame 3159) and no port clock change logged; guess: the system or sys-clk for a moment

0.5.2e:
- dk_draw's UI test: an HD image (g_hd_img) counts as the texture it replaces: rebind when its PICA
  address is in main memory (lighting off still required). The UI rebind line adds UI draws with an
  HD texture and unlit HD draws from VRAM that got none
- hires_capture also takes 240x320 transfers (bottom screen) from the whole 240x400 scaled target;
  k_hires has q[0].y = the picture's width at the scaler's size (0 = whole target, as before), reading
  the transfer's rows. dkr_hires_screen(screen, ...) in main_nx.c shows the bottom screen (layout and
  minimap) from it, with the same 30-in-a-row hold as the top. A new receipt line "bottom screen at
  the larger size" gives made, shown, native and why, plus bottom transfers that made none by reason;
  the first 4 such transfers are logged with their words. HIRES_N 6, free slots first
- HD receipt lines: "texpack: no pack texture for ..." (first 16 texture loads with a pack texture's
  size and format but no hash match, or a match over the memory limit) and a 5 s line "HD textures
  on/off: N texture loads had a pack texture's size and format, M of them replaced"
- 3D screen resolution adds 2.5x and 3x (g_scale 5 and 6). Screen picture slots sized for 3x at boot
  (HIRES_MAX_SCALE), snapshot slots 10 MB (SHADOW_SLOT). Default stays as saved (Alec plays at 1.5x)
- Not compiled with devkitPro; checked with gcc -fsyntax-only against 0.5.2d. vram_ops.inc changed:
  mkshaders.py rebuilds it in local_build.sh

## Next step

Alec's run of 0.5.2e with HD on: the UI rebind line's HD counts, the bottom screen line (if bottom
screen transfers made no large picture, its reasons and the logged transfer words say why), the
flicker on the map/items page, and speed at 2.5x and 3x if he tries them. Then: speed on Shared (UI
rebind) at stock clocks (1020 / 307 handheld). Get one run over the busy spots
(water, crowded overworld) with sys-clk off or at stock, and build from its numbers: GPU time per draw,
recording time per draw, the CPU split, late pictures. Known before: run022's split (GPU draws 43%,
recording draws 22%, reading command lists 10%, screen steps 9%), and busy scenes GPU bound. Check the
"speed at" clocks in every receipt before comparing runs.

## Touch menus: what other ports do (researched Dec 2026)

- Kid Icarus: Uprising ports (Angle-Brackets/UprisingRecompiled, with a Switch build; patricksmill
  icarus-hack): menus rebuilt or moved onto the main screen, the game's own cursor for buttons,
  the original bottom screen on a toggle (R3 on Switch), the whole bottom screen shown over the top
  when paused
- Emulators (DraStic, Tanuki3DS, BizHawk, Azahar cores): a pointer moved by a stick, a button taps
- ALBW-nx today: the highlight jumps between the game's touch areas read from its layouts (fast, but
  every screen's invisible areas need rules). Recommended next: a right-stick pointer on the page
  as well (the right stick is unused), so every touch spot is reachable even where the highlight
  rules miss. Alec said yes: in 0.5.1h

