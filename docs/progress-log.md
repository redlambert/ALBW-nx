# albw-nx progress log

Newest first.

## 2026-12-20: 0.5.2e, HD textures: rebind, bottom screen at the larger size, 2.5x and 3x (run039)

- run039 (0.5.2d, HD on, 1.5x): the map/items page flickered (rupee count red, B sword missing, tabs
  dark for single frames) on HD-replaced textures: the UI rebind skipped any draw with an HD texture.
  37 of 331 pack textures matched; they looked low res because the bottom screen was shrunk to 320x240
  on its way out and stretched up to 3x, and the scaler stopped at 2x
- 0.5.2e: HD textures count as the texture they replace in the UI test; the bottom screen is shown
  from a large picture of the same target (k_hires reads its 320 rows); 3D screen resolution adds 2.5x
  and 3x; receipt lines for HD UI draws and bottom screen large pictures. Details in handoff.md

## 2026-12-19: 0.5.2d, Shared with a rebind before UI draws is the default (run034 to run036)

- run035/036 (0.5.2c): no flicker with the shared set bound again before UI and text draws, nor with
  those draws bound as Per draw; GPU time a draw 40 to 43 us against Per draw's 54 to 65 at the same
  clocks. Binding a set is what prevents the flicker, not the texture numbers
- 0.5.2d: Texture bindings "Shared" (with that rebind) by default, "Per draw" as the fallback, the
  other 0.5.2c choices removed. run034's high clocks came from sys-clk's temporary override, not the port

## 2026-12-19: 0.5.2c, three Shared variants on the Texture bindings row (review)

- Review of 0.5.1w to 0.5.2b: the 0.5.2b removal checks out (compiles in the sandbox, no dangling
  calls, shader files as 0.5.1o). The one Per draw change since 0.5.1o is 0.5.1u's Fragments wait on
  kept draw states after a target switch (run029 Per draw showed no flicker with it)
- The stop line's reason does not hold: run026 (waits before UI only) played far worse than Per draw
  (binds before every draw), so Per draw's bind is likely not a full wait
- 0.5.2c: Texture bindings gains "Shared, UI rebind", "Shared, UI own set" and "Shared, rebind all",
  to tell the bind itself from the texture numbers. Details in handoff.md

## 2026-12-19: 0.5.2b, Per draw and the flicker test code removed (run032)

- run032 (0.5.2a): controls wrong on screen 2 of 4 checks; fixed texture right 24 of 24; own slots wrong
  16 of 24. The fixed-texture verdict printed ("contents, #10") does not hold: one stand-in for every UI
  draw hides a draw reading another UI draw's texture, and no texture the UI draws read was written in
  the picture. Strongest reading: #17, not proven. Alec and Claude settled on Per draw (the agreed stop
  line: the only working fixes are waits before UI draws, which played worse than Per draw in run026)
- Checked: MSR-nx 0.8.6's lighting change is already here (fs_straight.c, test11); nothing to port
- 0.5.2b: test code removed (see handoff.md "0.5.2b"); dk_pica.c 6233 to 3833 lines; the hazard
  checker's per-access work and the guards' per-write checks are gone from the draw path. Per draw saved
  under a new key (descperdraw6). Not compiled here: clang syntax passes on dk_pica.c, main_nx.c and
  port_menu.c show only the stub-header errors they always show; every removed function was checked for
  callers in other files

## 2026-12-19: 0.5.2a, fixed texture and own slots (run031)

- run031 (0.5.1z, CPU 1224 MHz, GPU 460 MHz, file select, no crash): controls wrong on screen in 13 of
  18 replays (3 usable checks, 1 unusable); flat UI right in 24 of 24 (4 checks): CAUSE, rows #10, #13,
  #17 (with #13 ruled out in run030, #10 or #17); draw settings wrong in 15 of 24: rows #16, #18, #19
  ruled out; native size wrong in 15 of 18: row #24 ruled out; all waits 1 of 6 on screen on its one
  usable check (the other's reference did not match itself): rows #11, #12 ruled out on thin evidence.
  The crash fix held: at most 2302 gpfifo entries in one replay, 3 to 6 waits added per check
- 0.5.2a: plan control, fixed texture (SV_TEXCONST: UI draws read g_tex_stand, an 8x8 texture nothing
  writes, through the usual slots), own slots (SV_OWNSLOT: each UI texture kept in one fixed slot of the
  top DESC_OWN_N, the candidate fix for #17), four rounds; chk_ui_writes logs the textures UI draws read
  that the same picture wrote, by what and when

## 2026-12-19: 0.5.1z, the suspect test again with the crash moved last (run030)

- run030 (0.5.1y, CPU 1224 MHz, GPU 460 MHz, file select screen): 5 of 15 checks ran. Control and flat
  UI matched (6 of 6 each). Depth and stencil off differed 6 of 6, the saved picture showing the flicker
  itself ("New file" came out "ile"): rows #14 and #15 ruled out. Light tables stand-in differed 4 of 6
  (bottom edge of the "3" box missing): row #13 ruled out. Draw settings differed 6 of 6, but only in one
  VRAM block (003A0000) no colour target covers; the screen picture was right in every replay.
  UI draws per picture: 72 to 103; depth test on in 12 to 48, depth writes 3 to 4, stencil in 16 to 56
- The game crashed as test 6 "all waits" started: Atmosphere report 2359-0001, deko3d's own abort with
  DkResult_Fail (module 359), the graphics thread at albw-nx + 0x1afae5c. In deko3d's source almost every
  runtime path to that error means the GPU channel went into an error state (a GPU fault), so this is a
  GPU fault under every wait issued, as 0.5.1s's "Shared: wait" crash was (a theory until the .elf
  resolves the call)
- The 0.5.1y .elf resolves the crash: graphics thread, gx_worker > latch_renderer > dk_latch_timed >
  chk_run > chk_replay (+0x22c, the dkQueueFlush after a recorded flush inside the replay loop) >
  deko3d Queue::flush > RaiseError(DkResult_Fail). So the live game survived the all-waits picture; the
  check tool's replay of it crashed. Queue::flush raises Fail either when the queue is already in an error
  state (a GPU fault found earlier) or when the kickoff fails with no GPU error; the dump can't tell which.
  What the code does show: the replay counted a full wait as one gpfifo entry (deko3d makes two) and only
  flushed at 1900 entries without waiting, so with all waits the GPU's 2048-entry queue could be asked to
  hold several flushes' worth at once
- 0.5.1z fix: two entries per full wait, three per wait list, and a wait for the GPU whenever the entries
  sent since it was last idle would pass 1024 (normal pictures stay at about 400 to 700, so their replays
  are unchanged); the receipt is written to the SD card before each check's replays and after it, and the
  check line gives the most entries in one replay and the waits this added
- 0.5.1z: verdicts count only replays where a colour render target or its VRAM copy differed; each
  check's result is written as soon as it ends; plan: control, draw settings, flat UI four times, three
  native-size controls, then all waits twice at the very end (scaler restored first)

## 2026-12-19: 0.5.1y, the suspect test (run029)

- run029 (0.5.1x): Dekopon rules differed in 8 of 8 checks, flicker unchanged by eye; Shared 0.2% late
  pictures against Per draw 3.0%. Saved pictures: single letters and UI pieces missing whole, background
  intact, in the render target itself
- A table of every suspect with its status now lives in handoff.md
- 0.5.1y: 15 checks, each recording with one suspect changed (draw settings, depth and stencil, flat UI,
  light tables, all waits, native size, and controls), ending in a verdict per row

## 2026-12-19: 0.5.1x, Dekopon rules against Per draw, and pictures of the difference (run027, run028)

- run027 (0.5.1v again): the CPU read 1020 MHz (1683 in run023 and run024, 1224 in run025 and run026)
  with the port menu at Stock each time; the 0.5.1v fix was on, so late frames rose in busy scenes
- run028 (0.5.1w): Per draw 6.6% late pictures, fix 2 0.5%, fix 3 0.1%; every check of both fixes
  differed (12 of 12) and Alec saw the flicker unchanged in the smooth turns, so both fixes failed.
  The "fix on: none" in those lines was a stale label, now fixed. Fix 3 ruled out the shared uniform
  block; reading dk_draw ruled out vertex and index data (fresh ring memory every draw)
- Dekopon (open-source deko3d 3DS emulator, which Spectra builds on) read: Primitives wait before a
  copy when draws are pending, a 3D no-op after each copy, Full wait before the next draw, descriptor
  caches refreshed when new descriptors were written, Fragments wait on a render target change or a
  draw sampling its own target
- 0.5.1x: those rules under Shared (g_dk_rules), on top of our own waits; rotation of Per draw and
  Dekopon rules, 4 rounds, the setup shown on the screen; the check saves PNGs of the render targets
  and raw bytes of other blocks that differ, wrong and right, for the first 3 differing checks

## 2026-12-19: 0.5.1w, two cheap fixes against Per draw (run026)

- run026 (0.5.1v): a Primitives wait before every UI and text draw ended the flicker (Alec saw none
  after it went on) but played far worse than Per draw
- 0.5.1w: the timer bug fixed, a late-pictures line, and a 3-round rotation of Per draw, Shared with a
  wait only before the first UI draw after other draws, and Shared with each draw's uniform values
  in memory of its own (no waits); it keeps a fix only if every check matched and it is no later than
  Per draw, otherwise Per draw

## 2026-12-19: 0.5.1v, waits by draw kind and a fix the check chooses (run025)

- run025 (0.5.1u): replays reproduce a difference in 3 of 5 pictures, but no small set of draws
  explains it; most draws named were UI and text, and Alec sees flicker only on UI and text
- 0.5.1v: draws sorted into UI and text, layer passes and the rest; the check tries a wait before each
  kind in 5 strengths and puts the lightest one that held on live for the session, then confirms it
  in later checks. Details in handoff.md

## 2026-12-19: 0.5.1u, light waits and the comparison check (0.5.1s tests, run023, deko3d source)

- 0.5.1s tests: "Shared: wait" (a full barrier before every Shared draw, no cache clear) stopped the
  flicker; "new cache" (descriptor and image caches cleared with no wait) did not; idle each picture,
  idle each submit and a GPU wait at each batch did not. run023: turning off ALBW's shortcuts did not
- deko3d's source: DkBarrier_Full clears nothing without flags, and every descriptor invalidate is the
  no-wait kind. So a wait alone ends the flicker, and stale descriptor slots are ruled out (the earlier
  plan's push-data descriptor writes and slot reuse were dropped for that reason)
- 0.5.1u: light waits (Fragments after a draw-made picture, full only after copy-engine writes), a
  receipt line of waits per picture, and the comparison check: one picture recorded draw by draw,
  replayed on the GPU from saved memory with and without waits to find the draw that needs one and
  the lightest wait that is enough there. Details in handoff.md

## 2026-12-17: 0.5.1s, the probe without waits, the waits split (gap check of 0.5.1r)

- 0.5.1r's gap: if idling stopped the flicker with the guard quiet, nothing would name the work
  involved; and its idle test changed two things (the CPU racing ahead, the GPU running one batch
  into the next). 0.5.1s: the probe checks pictures after their fences (no waits), tests 14 and 15
  split the two effects, and the guard covers command memory

## 2026-12-17: 0.5.1r, the overwrite guard (run021)

- run021 (0.5.1q): the probe found every draw correct in 60 Shared pictures (self-test 23 of 23), and
  both captures show no flicker for exactly the probe's run. So the drawing is right, and the flicker
  needs one of the probe's conditions to be absent: the CPU recording the next picture while the GPU
  still draws the last one, or the specialized shaders
- 0.5.1r: a guard on every CPU write into GPU memory against unfinished submits, plus GPU test
  choices to try each probe condition alone

## 2026-12-17: 0.5.1q, the probe rebuilt (run020)

- run020 (0.5.1p): still flickers. The probe ran during the flicker and logged 0 wrong, because its
  pictures ended only at top-screen latches (0 to 1.4 a second at the pause screen): the bottom
  screen's frames went unchecked. A design flaw, not a clean result
- The capture: in flicker frames UI pieces show the top screen's gameplay picture, and text is cut
- 0.5.1q's probe: both screens' latches (and its own boundary after 100 ms with no swap), fragment
  counts per draw, a 4-texel content hash, content versions, overwrite checks for slots, vertex,
  index and program bytes, a self-test with planted errors, an address map with overlaps, and a
  timeline file of the pictures with findings. Shaders built with a native uam: pica_fsh.dksh is
  byte-identical to before

## 2026-12-17: 0.5.1p, Shared as in MSR-nx (run018, run019, pause menu capture)

- run018, run019: the checker saw no image clashes; GPU sync Safe and Graphics thread Off did not
  stop the Shared flicker
- The pause menu capture: flicker frames draw some elements with the wrong texture (letters as red
  blobs, the dim overlay and a button frame gone, text cut off), never torn pictures
- MSR-nx (same shared set, no flicker) differs in two ways: no kept values (every draw writes fresh
  slots) and kernels use the shared set. ALBW-nx reused the draw before's slots (vals_same) and its
  kernels bound a set of their own, so the shared set was bound again after each one. 0.5.1p does as
  MSR-nx: vals_same is never set under Shared, and kernel_ex puts its two descriptors in the shared
  set (room made before its first barrier, since making room may submit the list)
- deko3d's source: every queue flush invalidates the descriptor caches and L2 (postSubmitFlush), so
  stale cached slots are ruled out; binding a set only points the 3D and compute engines at it,
  with no wait; a Full barrier stops the command processor prefetching until all earlier work is done
- The draw probe (GPU test "Draw probe"): ground truth from the GPU of which texture each draw
  sampled, Shared against Per draw, with the slots of any wrong one. Built with a native uam in
  the sandbox: pica_fsh.dksh comes out byte-identical to the one before; pica_fsh_probe compiles

## 2026-12-16: 0.5.1o, a hazard checker for the Shared flicker (run016, run017)

- run017 (0.5.1n): Shared brought the title screen flicker back. While Shared was on the clear
  wait fired 0 times (no clear in that scene), so 0.5.1n's fix was never reached. The waits for a
  texture write before a draw fired (3,230) and the flicker came through anyway
- Every copy, upload and VRAM job already has a wait before and after it, so the missing wait is
  between ordinary draws. Instead of more menu tests, 0.5.1o adds a checker (hz_access) that
  records each image's last read and write per stretch with no wait between and logs any clash:
  read after write, write after read, write after write, a draw reading its own target. Images are
  compared by memory, so aliased images count. Waits seen: full barriers and the GPU going idle;
  descriptor set binds counted apart, so Per draw's hidden hazards show as "only a set bind between"
- run017's 16.4 fps at 15 to 20 s was the port menu open with the game paused (game time moved
  about 1.6 s in that window), not a slowdown

## 2026-12-16: 0.5.1n, a wait before clears (Alec's 0.5.1m tests)

- Alec at the title screen with Texture bindings Shared, each GPU test choice about 10 s:
  "Shared: wait" stopped the flicker, "Shared: new cache" did not (it came back entirely),
  "Shared: both" stopped it, "Shared: rebind" stopped it. So a missing wait, not a stale cache
  (the upstream per-write invalidate is not the cause). The run folder was not sent
- Listed every GPU write in dk_pica.c: uploads (0.5.1l waits), kernels (gpu_barrier before and
  after), the DMA and the picture copy (read only by kernels, which wait), and the clears in
  dk_draw with nothing before them. The order there: bind the target, clear it, then the
  g_tex_written barrier before the draw. So a clear could run while draws recorded before it, that
  sample the target or still draw into it, were unfinished. Per draw narrowed that to the one draw
  before (its own bind waits for the rest); Shared left it wide open
- 0.5.1n: a full barrier before a clear when anything was recorded since the last one (g_clean).
  Receipt: the shared bindings line counts them. Per draw stays the default until Alec has seen
  Shared clean on the title screen and in text boxes; the Shared tests stay on the GPU test row

## 2026-12-16: 0.5.1m, Per draw again and four Shared tests (run013, run014)

- run013 was still 0.5.1k (receipt first line); the build had not been redone. run014 is 0.5.1l:
  the waits before overwrites ran (about 11,000 per 5 s) and the title screen UI flickered the same
- So 0.5.1l's cause (images written over in place) was wrong, or not the only one. With two fixes
  that changed nothing seen (0.5.1k was no fix, 0.5.1l was), no third guess: a test build instead
- Record set straight: the flicker fixed before (0.5.1i) was Draw state Translated's; Check still
  fixes that. Shared texture bindings have flickered since 0.5.1 (run004, parked, cause unknown).
  0.5.1k turned Shared on as the default on the strength of run011's overworld A/B turns, with no
  text boxes or title screen seen, though the handoff listed it as open. That brought it back
- 0.5.1m:
  - Texture bindings Per draw by default again (key descperdraw5)
  - GPU test row, this session only, each changing one thing before every draw that uses the
    shared set: "Shared: wait" (full barrier), "Shared: new cache" (descriptor and image caches
    invalidated, the upstream per-write invalidate 0.5.1 removed), "Shared: both", "Shared:
    rebind" (the shared set bound again, as Per draw binds its own). Receipt: the shared bindings
    line counts the draws a test acted on; menu lines time each change
  - 0.5.1l's waits stay on (harmless, about 0.1 ms a picture, and they close a real race)

## 2026-12-14: 0.5.1l, a wait before images are written over (run012)

- run012 (0.5.1k, Shared by default, overclock still on: CPU 1581, GPU 460): the title screen's UI
  flickered at once. Speed held 59.6 to 60.0 (run011's slow spots no longer slow). Draw state Check
  found 0 differences; no draws left out; 10368 shared waits per 5 s
- Ruled out by reading deko3d 0.5.0: stale descriptor cache lines. dkQueueFlush runs
  postSubmitFlush, which invalidates the image, shader, descriptor and L2 caches for the next work,
  and flush_body calls it on every submit; the descriptor memory is CPU uncached
- Found: tex_get writes a texture's new pixels over the same image in place when the game changes
  them (hash differs), with no wait first; lut_update writes over the one light table image (34
  times a picture in run011); surf_upload writes a render target from the CPU. The barrier after
  them (g_tex_written) only makes later draws wait; draws recorded before the copy, which should
  see the old pixels, could still be unexecuted while the copy ran. Per draw hid it (binding a set
  waits for the draw before, so the GPU never got far behind), and the Translated draw state (kept
  bindings, more overlap) showed it: the same pattern as the original text flicker
- 0.5.1l: wait_before_overwrite, a full barrier before each of those three copies when anything was
  recorded since the last one. GPU test row: "No upload waits" turns it off for the session, to see
  the flicker come back. Receipt: the shared bindings line counts these waits

## 2026-12-12: 0.5.1k, Shared texture bindings by default (run011)

- run011 (0.5.1j; the outside overclock left the GPU at stock 307 MHz for most of it, CPU 1581):
  - A/B bindings at a slow spot, 5 turns each: Shared 59.5 to 59.9 pictures a second with no wait
    for the GPU, Per draw 38.0 to 39.3 with 12.1 to 12.4 ms a picture waiting for it (+20.3 to
    +21.9). Alec saw no flicker in any Shared turn (no text boxes opened)
  - Trace, Per draw: GPU span 25.11 ms a picture, busy 22.95; 5884 waiting steps came right after a
    descriptor set bind (1.95 ms a picture of gaps), the graphics thread waited 10.54 ms a picture.
    Shared: span 16.38 ms, busy 11.81, idle gaps 4.35 (the GPU is no longer the limit), the graphics
    thread waited 0.11 ms. Shared's waits follow full barriers: 34 a picture are draws after a light
    table upload (0.31 ms a picture), the rest around the VRAM transfers and stores
  - Capture 1 s crashed the game right after it started: Atmosphere report 2359-0001 (deko3d
    DkResult_Fail), User Break in deko3d RaiseError from dk_queue.cpp:334 ("attempted to flush queue
    in error state") under submitCommands, called from flush_body in dk_draw on the graphics thread
    (gx_worker, gx_execute, pica_run_list, draw_inner, dk_draw_timed). The GPU had failed on the
    capture's own steps (barriers, timestamps and pixel counters around every step, one empty step a
    picture); which one is not in the report. The trace, with the same hooks and no barriers or
    pixel counters, ran twice without trouble
- 0.5.1k:
  - Texture bindings default to Shared (new settings key descperdraw4, so a saved Per draw does not
    carry over). The Per draw row stays for comparison
  - Capture 1 s is off the GPU test row (its code stays, unreachable). Trace 2 s and A/B stay
  - Not done, by the numbers: narrowing Shared's full barriers (about 0.3 ms a picture to gain)

## 2026-12-12: 0.5.1j, GPU measuring tools for the slow spots (run010)

- run010 (0.5.1i, 1.5x, outside overclock on: CPU 1581, GPU 460): Alec reports the flicker about 99%
  gone (one frame seen in 5 to 10 minutes), menus stable, and small shader glitches entering some
  buildings. The fs lines show the stand-ins while new shaders compile on the Switch (291 compiled
  by the end, saved to shadercache11), so those should only show on a first visit
- Slow spots: 3 stretches (about 540 to 555 s, 600 to 620 s, 630 to 640 s), 43 to 53 pictures a
  second. In each, about 280 draws a game frame against about 90 normally (up to 64,600 per 5 s),
  the GPU busy 97% (idle 150 to 700 ms per 5 s), the game thread mostly idle waiting for the
  graphics thread. Over all 157 reports, GPU draw time is close to 60 us times the draw count with
  almost nothing fixed: a cost per draw, not per pixel. Texture bindings were Per draw throughout
- MSR-nx hit the same cost: 0.8.3's one shared descriptor set gave +6 to +21.6 (most +10 to +13)
  there. ALBW-nx has that set (0.5.1) but Per draw is the default because Shared made the flicker
  far worse in run004, when Draw state was Translated (itself the text flicker's source). Not yet
  known whether Shared is clean with Draw state Check
- Checked against MSR-nx: its 0.8.6 lighting change (light values once a draw) is not needed here.
  ALBW draws every draw with fs_straight.c's specialized shaders, which already take the lights
  from pica_fs_consts once a draw (run010: 0 draws on the general shader). The other MSR-nx speed
  changes are in ALBW or were taken out of MSR-nx for no gain (0.7.9). Missing: the measuring tools
- Noted in the code, not changed yet: with Shared, a draw after any render target change or image
  upload makes a full barrier (g_tex_written); the 256-draw flush also restarts the shared set's
  binding
- 0.5.1j (no change to how anything is drawn when the new rows are off):
  - Receipt: a line per render target every 5 s (draw time, draws, lit draws, size), MSR-nx 0.8.0
  - GPU test row: Capture 1 s, Trace 2 s, A/B bindings (from MSR-nx 0.8.1, 0.8.2, 0.8.4). They
    start when the port menu closes (the game is paused while it is open). Capture and Trace run
    once and set the row back to Off
  - Capture: 60 top-screen pictures, every draw, clear, kernel, upload, readback and copy timed on
    its own between full barriers, with pixels shaded and passed for draws. capture.csv in the run
    folder and a receipt summary by kind
  - Trace: 60 pictures with Per draw, then 60 with Shared, back to back, no barriers added (front
    end and finish time of each step). trace_per_draw.csv and trace_shared.csv in the run folder,
    receipt summaries (span, busy, idle gaps, steps that waited for the one before, by kind)
  - A/B bindings: Shared and Per draw take 10 s turns (first 2 s of each left out) until the row is
    changed; a receipt line per turn. Held while the menu is open. The frame counter shows S or P
    after the number during it
  - The per draw receipt line shows the bindings actually in use (A/B and the trace change them)
  - Review before upload added: every traced or captured step records what was recorded just
    before it (a descriptor set bound, a full barrier, a render target bound; and whether it opens
    a command list), in the CSVs and as a trace summary of waits by cause. That is what tells which
    fix the per-draw time needs. The capture times one empty step a picture (a barrier and two
    timestamps) and reports draw time less that floor (MSR-nx 0.8.3 found every timed step carries
    10 to 30 us of its own). A receipt line if a capture or trace runs out of room (32768 steps)

## 2026-12-10: 0.5.1i, the flicker back (run009)

- run009 (0.5.1h, 3D at 1.5x, outside overclock on, first time past the lamp into the Sanctuary
  cutscenes): Alec saw flicker everywhere in cutscenes, more text flicker, the lamp light flickering
  on water. Four capture videos, every frame compared:
  - The whole 3D picture changes sharpness every few frames (edge differences over the whole
    screen; sharpness per frame alternates in a steady pattern). The receipt: per 5 s about 143
    screens shown from the 1.5x picture and 151 at native size. The scene is jumping between the
    large picture and the native one. Same split in run008, so not new in 0.5.1h; it shows most in
    the dark, high-contrast cutscene and lamp scenes
  - Runs of letters missing for one frame in text boxes ("in thi   ner", "nothin  less   ..."):
    open problem 1, back
  - 396 fragment shaders compiled on the Switch (new areas), up to 1557 draws per 5 s on a close
    match while they compiled
- 0.5.1i:
  - A large picture is dropped by later writes into exactly the bytes its transfer wrote (2, 3 or
    4 a pixel by the transfer's output format), not 3 a pixel always (theory: a 2-byte left-eye
    framebuffer's 3-byte span covered the start of the right eye's, whose transfer then dropped it)
  - Workaround: the large picture is shown only after 30 screens in a row had one, so a run of
    misses shows native size steadily instead of switching every few frames
  - Receipt: why each native screen was native (none made, dropped by a write, held back), the
    first 30 drops with the writer's offset and size
  - Draw state defaults to Check (new xlate2 key): every draw from its full state, as Full (Alec's
    tests: Full ends the text flicker), plus the kept-translation comparison logged (200 lines)
  - Receipt: draws left out by reason every 5 s (they were only in the replays), among them draws
    sitting out while their fragment shader compiles

## 2026-12-09: 0.5.1h, a right stick pointer on the bottom screen page

- Other ports (Kid Icarus: Uprising recomps, DraStic, Tanuki3DS, BizHawk) reach touch screens from a
  controller with a stick-driven pointer; ALBW-nx only had the highlight jumping between touch areas
  read from the game's layouts, which misses or invents buttons on screens its rules don't know.
  Alec chose to add the pointer.
- 0.5.1h: on the page the right stick (unused by ALBW) moves a yellow cross over the bottom screen,
  0.5 to 7 pixels a frame by tilt. ZL or ZR puts the finger down there for as long as it is held,
  and the finger follows the pointer (drags). A stays the game's A while the pointer is showing (A
  as the trigger would have blocked messages on the top screen). ALBW does not read ZL, ZR or a
  second stick: on a 3DS they come only through the ir:rst or ir:USER services, and the game opened
  neither in run005, run006 or run008 (APT, ndm, cfg, fs, hid, ptm, gsp, dsp, cecd only). The
  button under the pointer gets a thin frame. The D-pad or left stick go back to the highlight,
  starting from the button nearest the pointer. Receipt: "pointer on", "finger down (ZL or ZR) at
  the pointer x,y, on LAYOUT PANE".
- 0.5.1g's fixes are in the same zip (it was not uploaded on its own).

## 2026-12-09: 0.5.1g, side effects of the page changes checked

- Review of 0.5.1c to 0.5.1f against run008's pane dumps, for glitches in normal play:
  - At the start of play the Items window is flags 13 with alpha FF (closed is 13 alpha 00, open
    and an item being got are 03 alpha FF). 0.5.1f read flags 13 + FF as open: until the first
    Items visit a page opened by hand would not pause the game and would offer the hidden Items
    slots over the map. Now flag 0x10 must be clear
  - While an item is got the Items panel is up with TaskMainGame running: no buttons are offered
    then, so A reaches the game (the "got" message)
  - The tutorial trigger (Gm_Explain...B) opens the page only while the game itself has
    TaskMainGame paused, never over live play
  - A pause left to the game is cleared by the port if the game's Items screen has been gone for
    a second with the page down and TaskMainGame still paused, so play cannot stay stopped
  - Layout dumps are written by a thread of their own (run008: 44 to 70 ms hitches at the start
    of play from writing them on the game thread)

## 2026-12-09: 0.5.1f, the softlock on getting the lamp

- run008 (0.5.1e) and Alec's video: on getting the lamp (Gm_GetWindowSilverT at 42 s) the port
  opened the page itself ("the game's Items screen is up") and paused TaskMainGame. The game draws
  its Items panel while an item is got (and at 14 s, at the start of play, where it also opened
  the page), so N_Window_00's alpha is not "open". With TaskMainGame paused the got sequence never
  finished; the page's only button was the invisible slide button (scaled to 0x0, its size kept),
  so A went to the page and not to the game. Nothing could move.
- 0.5.1f: the page no longer opens itself for the Items panel (the Gm_Explain tutorial trigger
  stays). A page the port opens, or one opened while the game's Items panel is drawn, does not
  pause TaskMainGame. Zero size is judged on the screen (the slide button is gone), so with no
  button on the page A goes to the game. The Y slot counts whenever the Items screen is up (where
  an item is put); if no slot shows its Item_00 while some are empty, all slots are offered.
- Shaders: run008 installed a finished compile 2906 ms late (the draws reused the draw before's
  translation and looked up no shader). Now installed from every draw while compiles run, the kept
  translation and the fragment shader cache start over when one is installed.

## 2026-12-07: 0.5.1e, the lamp tutorial and the Items page highlight

- run006 (0.5.1d, outside overclock still on): new game to the lamp. Three capture videos (every
  frame looked at), 12 pane dumps, receipt. In the lamp tutorial the game calculated no layouts at
  all (95 s), so 0.5.1c's check (Gm_MainSystemItemB calculated in the last half second) said the
  game's Items screen was not up: the page went down at 110 s, the port lifted the pause ("flags
  were 3"), and the top screen sat on "Equip your items." until Alec opened the page again and
  equipped the lamp by touch. With no layout calculated, the highlight also fell back to the map's
  4 buttons (pin stock, zoom, an unplaced pin, the pin delete button) on top of the Items page, so
  the D-pad could not reach the lamp.
- Pane dumps: the Items window N_Window_00 is flags 13 alpha 00 00 closed, flags 03 alpha FF FF
  open; every empty slot's Item_00 picture is hidden (flags 10); the slide button (L_SlideBtn_00)
  is drawn by 0x0 panes; the 20 Gm_PinSticked are unplaced (calculated 1089 frames before) and
  Gm_PinMenuWindow was never calculated.
- 0.5.1e: the game's Items screen is found by N_Window_00's alpha, and while it is up the page
  offers its buttons only. Slots need their Item_00 shown; 0x0 art draws nothing. Of the map's
  layouts only Gm_FieldMap and the tabs skip the in-use check. The page opens by itself when the
  game's Items screen has been up half a second with the page down, or when a Gm_Explain...B
  tutorial layout starts drawing (theory: the "Equip your items." step uses Gm_ExplainItemMaskB;
  the receipt logs each start and stop). Button lists go to the receipt once steady for 10 frames
  (run006 spent all 80 on the opening slide); pane dumps are built in memory and written at once
  (run006's took about 350 ms each, 17 pictures a second at 50 s); highlight moves and TaskMainGame
  flag changes are logged.
- Unverified: that a slot holding an item has Item_00 shown (no dump yet of a slot with an item).
- Data for the next run, checked against every open problem before it went out: event_NN.txt
  (every layout of both screens, pane by pane) when the port opens the page, a Gm_Explain layout
  starts or stops drawing, the game changes TaskMainGame's flags with the page down, or the page
  goes down with the game's Items screen up; page_NN.txt for each steady set of page buttons;
  TaskMainGame flag changes marked by the port or by the game; every highlight move; input lines
  fixed (they were compared after the page took its buttons, so a held D-pad logged every frame)
  and 300 of them; each compiled shader's time in the queue and before install (run005's 45 s wait
  for two shaders compiled in 70 ms).

## 2026-12-07: 0.5.1d, the page's pane dumps without a button

- Alec never clicks the sticks in, so 0.5.1c's dump on both sticks clicked would never run. Now
  each new set of page buttons (the receipt's "ui: bottom screen buttons" lines) also writes
  page_NN.txt in the run folder, the first 12 sets. Nothing to press.

## 2026-12-07: 0.5.1c, the bottom screen page and the game's own Items screen

- run005 (0.5.1b, CPU 1581 and GPU 460 MHz from an outside tool, Reuse test never changed, 3D
  screen 1.5x from 330 s): Alec reports the text flicker gone. New game to the lamp. He was stuck
  on the top screen's "Equip your items." with Link heard moving. Receipt and three capture videos
  (every frame compared): the page went up at 348.5 s (port paused TaskMainGame, flags 3), Items
  was opened by touch, the page went down at about 408 s and the port cleared the flags while the
  game's own Items screen (its lamp tutorial) was up. On the top screen after that only the hearts
  changed: the game world ran under the game's still menu picture. The Lamp description box
  flashed on the top screen for single capture frames then (theory: the same cause).
- Fix: the page going down leaves TaskMainGame paused when the game's Items screen is up
  (Gm_MainSystemItemB calculated in the last half second and its panel has drawn buttons); the
  game clears it when its screen closes. Receipt lines "left paused for the game" or "resumed
  ... (flags were N)".
- Highlight (Alec's 9 pictures, all matched to receipt button lists): the Gear and Items tabs
  (Gm_MainSystemBaseB) were left out as not in use, so Items, which the tutorial points at, needed
  a touch. Now they count like the map's own layouts while the map is shown. With the game's Items
  screen up, the map's buttons (pin stock, zoom, pins) and the tabs are left out (they were offered
  on the Items page). A frame where the game calculated no layout used all layouts and offered the
  unused item balloon's B_Decide_00: now the layouts in use at the last build count.
- Not fixed yet (need the game's panes): the pin delete button (Gm_PinMenuWindow B_PinBtnDelete_00)
  and a pin (Gm_PinSticked B_PinL_00) offered on the map where nothing is drawn, empty item slots,
  and Gm_MainSystemItemB's B_Btn_00 at 0,179 (26x40) at the left edge. Both sticks clicked with the
  page up now also writes pNNN_page.txt: every bottom screen layout pane by pane (0.5.1d: written on
  its own instead).
- A on the page is a finger held while A is held (6 frames at least); moving the highlight with A
  held slides the finger 12 pixels a frame, so drags (an item onto the Y slot) work.
- Seen, not changed: two fragment shaders took 45 s from request to ready (366 to 411 s) while
  others compiled in about 0.1 s.

## 2026-12-07: 0.5.1b, the Reuse test row (text flicker not found yet)

- run004 (0.5.1, CPU 1581 and GPU 460 MHz from an outside tool, Texture bindings Shared by
  default): the text flicker much worse (two capture videos: 42 one-frame blanks in 30 s, 28 in
  16 s). Every 0.5.1 kept-state check counted 0 the whole run, so stale textures, a VRAM kernel in
  between, new pixel shader values and missing image-write waits are ruled out as the cause.
  Shared bindings made up to 13,000 full barriers per 5 s (g_tex_written). Large RomFS reads
  through the unbuffered handle: 11169 KB in 264 ms, 5011 KB in 152 ms (run003 through the FILE:
  13 to 25 MB/s; run003 was at stock CPU, so not a like-for-like comparison).
- Texture bindings Per draw is the default again (key descperdraw3). The 0.5.1 shared set and its
  counters stay, selectable in the menu.
- Reuse test row (not saved, dk_pica.c g_reuse_test): 1 no kept values (vals_same never), 2 kept
  values with the textures and descriptors bound again, 3 kept values with the render target,
  textures, translation and render state looked up and bound again. Receipt line "reuse test"
  counts the draws each changed. Which of them stops the flicker says where the cause is.
- local_build.sh starts its new copy after git pull brings an update (bash keeps reading the old
  file otherwise, which is what happened on the first 0.5.1 build).
- docs/handoff.md: the state of the fork for a fresh session.

## 2026-12-07: 0.5.1 (redlambert fork), text flicker, shared set from MSR-nx, local build

- Alec's run001 and run002 (0.5.0, CPU 1581 and GPU 460 MHz from an outside tool): text box lines
  lost runs of letters for one frame, every 0.1 to 0.3 s, two- and three-line boxes alike (every
  frame of two capture videos checked). Gone with Draw state Full or State uploads Every draw, the
  two settings that turn off kept draw states (vals_same). run003 (stock clocks, 9 minutes): 59 to
  60 a second in most places, 42 to 50 in busy ones with the GPU idle 5 to 10% of the time; about 70
  to 80 us of GPU time per draw over 200 to 260 draws a picture; VRAM work about 3 ms a picture
  (stores and transfers). Area changes: the game's own code 14 to 30 ms, file reads 6.6 ms of it.
- Kept draw states (theory until a test shows which): they used their textures without looking
  them up and bound nothing, so (1) a texture changed since was drawn from the old copy, (2) a VRAM
  kernel in between left its own descriptor set bound, (3) the wait for an image write that
  rebinding brought (see g_tex_written) was missing. Now a kept state looks its textures up, is
  bound again after any kernel (Xlate.kruns) or when the pixel shader values differ from the last
  pushed, and waits for image writes. Receipt line "kept draw states bound again" counts each case.
- Shared descriptor set: MSR-nx 0.8.3 to 0.8.5's design (65536 image slots used in order in 4
  parts with fences, samplers by content in a hash table). The old pool searched up to 4096 slots
  per texture unit per draw and started over with flush(1). Shared is the default again (settings
  key descperdraw3); receipt line "shared set".
- Screen buffers row (2 or 3, MSR-nx 0.8.7, settings key buffers). Menu rows 22 px apart.
- vram_ops.inc: a pixel's bytes from one or two word loads (ldpx) instead of a load per byte;
  k_store does not read VRAM first (its groups are written whole). tools/tests/vram_ops_test.cpp:
  all 669 checks pass. All 16 kernels compile (glslangValidator).
- RomFS reads over 64 KB through an unbuffered file descriptor (run003: about 40 us per KB whatever
  the size through the FILE). Receipt line "large file reads". Theory until a run shows the time.
- tools/switch/local_build.sh: git pull, then the whole build on the owner's PC (MSYS2), the dump
  itself as input (extract_3ds.py --code-only), libuam.a from the MSR-nx kit, the shader pack and
  fragment configurations copied from the 0.5.0 release's albw-nx.nro.

## 2026-11-25: test11 to test12c, shader cost, the emulation table, screen pictures

- test11 (commit cccd458): straight-line fragment shaders (runtime/gpu/fs_straight.c), light and
  combiner constants unpacked on the CPU per draw (FragmentConsts, binding 2). Lit shaders compile
  about 39% smaller (median 4096 to 2560 bytes); 392 configurations rendered identical on Mesa
  llvmpipe. On the Switch only about 8% less GPU time per draw (run020, 460 MHz: about 60 to 55 us).
  Per draw texture bindings made the default (the shared pool flickers, cause unknown, parked).
- Owner's question "what is still emulated": answered from the code, then measured. run022
  (307 MHz, larger 3D resolution), share of all CPU and GPU busy time: game's own code 14.5%,
  service replies 0.6%, front end recording draws 22.1%, reading command lists 10.1%, GPU draws
  (3DS pixel pipeline in shaders) 43.1%, screen steps 9.0%. About 85% is emulation or translation
  layers; this table should have existed before the shader work (rule: say plainly what is still
  emulation-style).
- test12: display transfers of whole render targets into framebuffers become screen pictures
  (vram_ops.inc k_fbpic, k_picscreen, k_picstore; VRAM only when read). Never ran on hardware
  (run021: 0 made): the render target format (3, RGB565 in PICA numbering) was compared with the
  transfer format (2, RGB565 in GX numbering). See docs/pitfalls.md.
- test12b (commit c6045da): match by pixel size, encode with the target's own format; CPU test
  checks the picture route against the old route for every format, ALBW's flags 0x2200/0x2204,
  native and 2x. run022: about 600 pictures per 5 s, stores 337 to about 100 ms per 5 s, but total
  VRAM time unchanged (about 850 ms per 5 s): the game sends the top picture twice (both eyes) and
  the owner's larger 3D resolution added a large picture per transfer. CPU split added to the
  receipt.
- test12c: the second eye's picture is a copy of the first (same source, unchanged image), no
  large picture for right-eye-only framebuffers, screen timings split by kind.

## 2026-11-24: switch-test1 result, shaders from the game's files

- switch-test1 (owner's Switch): black screen. Log: the game came up (12 threads, RomFS, gsp)
  and then made no frames; no game idle time. Reproduced in the cloud probe with the graphics
  thread on (MSR_GXASYNC=1), caught with gdb: a game thread polls for the DMA-done interrupt in
  a loop with no kernel call (0x504ED0 calling 0x600634), and interrupts the graphics thread
  finishes are only delivered at the next thread switch. Fix: GX DMA runs on the game's thread
  after the graphics thread has caught up (gx_drain), so its interrupt is delivered at once.
  Probe run 18 with the graphics thread on: past the hang, 144,939 draws in 30 s.
- Shaders from the game's files (tools/shaders/extract_cmdlists.py): ALBW keeps its shaders as
  PICA command lists in SPBD3 packages (RegionBoot.szs, Demo.szs) and 3,164 BCH models, plus 41
  DVLB binaries. Replaying every list: 988 vertex shader configurations; all 9 the game used in
  probe run 16 are among them, with the runtime's own keys (tools/shaders/pica_keys.py).
- pica2glsl.py: if/else written as two forward jumps (ALBW's skinning shaders) now translates;
  987 of 988 configurations translate (was 927, and 6 of the 9 used ones were interpreter-only).
  Probe check (MSR_VS_CHECK) over 30 s: 863,808 vertices compared, 0 differ.
- Fragment keys: the lighting setup registers left the key (they stay uniforms). Fragment setups
  from the files: 13,236 (TEV state carried list to list, times the texture-unit settings the
  code may pick), but the code also sets lighting on/off, alpha test and other bits per draw:
  only 6 of the 58 setups seen in the probe match. Not packed; the 58 seen are.

## 2026-11-24: switch-test1 handed over

- First-boot sweep done (docs/sweep.md). NRO built in the cloud from commit 2c91564 with the
  devkitA64 image (mirror.gcr.io; Docker Hub was rate-limited), libuam (on-console shader
  compiler) linked in, no shader pack yet. albw-nx.nro sha256
  b9a6bcb83928e8a98364ad802aab4cab68c541484dc30090ab94f68b3f1e6d94 (29,254,231 bytes; holds
  translated game code: never published).
- Test folder: out\sd\switch\albw-nx with the NRO, code.bin, exheader.bin, romfs.bin and an
  empty `debug` file (pictures every 30 s into the run's log folder).

## 2026-11-24: probe reaches the title screen (run 15)

- Run 15 (40 s of game time, Linux probe, reference software renderer): the title screen with the
  ZELDA logo over the Hyrule Castle flyover on the top screen, "Press A" on the bottom screen.
  211,232 draws, 7,180 display transfers, 12 threads, save data and Play Coins extra data
  created, no fatal stop (ended at the time limit).
- Fixes since run 10: extra data archives 6 and 7 kept in host folders (extdata_6, extdata_7
  beside save/); fs:file OpenLinkFile (0x080C) as a second session on the same file; stall
  detection ignores repeated calls that did work (GX commands, file reads); discovery trusts
  every pointer into code (lone rodata pointer 0x297A7C, `mov r0, r0` starts falling into the
  next function).
- Stand-in IPC replies seen so far (success, zero outputs): ndm:u 0006 0007 0014, ptm:u 000B
  000C (pedometer), cecd:u 0012. To be reviewed in the first-boot sweep.

## 2026-11-24: first probe runs

- Runs 3 to 8: srv, APT, ndm, cfg, fs (RomFS opened), hid, ptm, gsp (interrupt queue, shared
  memory), dsp (firmware upload) all reached; 8 threads created. Fixes on the way: thread entry
  ending in ExitThread (svc allowed for literal targets), resource limits (svc 39/3A now report
  the Old 3DS application limits; values from 3dbrew as remembered, to be checked), the
  current-thread pseudo-handle 0xFFFF8000, constructors that branch into shared code, a vtable
  method that closes a handle (svc 0x23), a worker using the CP15 barrier.

- Run 1: stopped at once, a call to 0x5EDF44: ALBW's start-up code walks a self-relative init
  array (0x6FD2C0 to 0x6FE5F8, 1,230 constructors). discover.py now finds such tables; 24,524
  functions, 91.2% of text covered (was 74.1%).
- Run 2: about 1,000 constructors ran, then "lost control" at 0x100AB9: an ARM-to-Thumb veneer
  (`add ip, pc, #1; bx ip` at 0x100AB0) into a Thumb `bx lr`. decode.py now treats that veneer
  form as a code pointer; discover.py accepts Thumb pointers from code literal pools without
  the push-lr test.
- Instruction checker: failures in the first pass were the checker's own (loads at FFFFFFFx that
  wrap in Unicorn only) and Thumb-2 bytes taken as code; both fixed (the ARM11 has no Thumb-2).
- Generator units now cover fixed 128 KB address ranges and are rewritten only when they change.

## 2026-11-24: kickoff

- Dump: decrypted USA cartridge, `Legend of Zelda, The - A Link Between Worlds (USA) (En,Fr,Es).3ds`,
  NoCrypto, title 00040000000EC300, product CTR-P-BZLE, SHA-1 37b52eb539efd8947f8df9b6bb084315997f6d49
  (not checked against a dump database).
- Extracted with tools/extract_3ds.py: code.bin sha256 f1fb7b5a601c89b8f7bd35b05c0ec5399e67af59ddd67ae0d36d91575ff7778f
  (6,455,296 bytes), exheader.bin sha256 3526c9d1f0f04f3318d77a9d7febf647267640b35a691f390b60c8abb49e229f,
  romfs.bin sha256 ac92ce8a82ca674cdab830859a21eaf3fa235c86702bb8327bd372073038b0f4 (704,647,168 bytes).
- Layout: text 0x00100000 (5,841,180 bytes), rodata 0x00693000 (439,800), data 0x006FF000
  (166,384), bss 555,588, stack 0x40000, main thread priority 0x30 per exheader. Title name in
  the exheader: CTRJack. RomFS: 1,342 files, 666 MB, no CRO modules (one executable, like
  Samus Returns).
- Services in the exheader: APT:U, ac:u, boss:U, cam:u, cecd:u, cfg:u, dlp:FKCL, dlp:SRVR,
  dsp::DSP, frd:u, fs:USER, gsp::Gpu, hid:USER, http:C, mic:u, ndm:u, news:u, nwm::UDS, ptm:u,
  soc:U, ssl:C, y2r:u, ldr:ro, ir:USER (plus debug ports).
- Function discovery (tools/gen/discover.py, new, our own): 21,139 functions (36 Thumb),
  1,179,968 instructions, 412 jump tables, 210 svc sites, 1,603 register jumps (almost all
  `bx ip` veneers and tail calls, resolved at run time through the function table).
  Running msr2ds's analyzer in the cloud was refused, so discovery is ours from the start.
- Kernel calls used by the game: 01 03 08 0A 0B 14 17 18 19 1E 1F 20 21 22 23 24 28 2D 32 35 37
  38 3A 3C. All are implemented in the MSR-nx runtime.
- Cleared from the MSR-nx copy: frame-rate patches (generate.py), Samus Returns' title ID (APT),
  user name (cfg), SD folder (now sdmc:/switch/albw-nx), NRO name, pixel-based screen checks.
