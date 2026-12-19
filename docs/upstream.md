# Upstream projects (reference material)

None of these dictate our design. Pinned commits are added when each is read in depth.

| Project | License | What it gives us |
|---|---|---|
| FurryLilManChild/MSR-nx (commit 0cdc24a) | MIT (same owner) | The base: our ARM/Thumb/VFP generator, 3DS kernel and services, DSP audio, PICA200 front end, deko3d renderer, port menu. Copied in, not a submodule. |
| spacestate1/albw-native | MIT for its own code; its decomp/ sources come from albw-decomp-ai (no license file) | Native Linux source port of ALBW (EUR only), OpenGL. Reference for how the game uses 3DS services and screens, and what is hard (effects, cutscenes). |
| 7akeem0/albw-decomp-ai | no license file | Matching decompilation, about 16,000 matched functions with names and an address map. Region to be confirmed against our USA code before its addresses are used. |
| nathsou/3dsrecomp | to check | Static recompiler with ALBW (EUR) support; reference for game-specific needs. |
| fearkov/zakuro, fearkov/3dsrecomp | MIT | 3DS service and GPU behaviour (already read for MSR-nx). |
| JohnUzoka/TriAevum-Switch | GPL-3.0-or-later | 3DS to Switch porting lessons, deko3d approach (read for MSR-nx; no code copied). |
| PalindromicBreadLoaf/Dekopon (commit ee6e000, Dec 2026) | GPL (Azahar based) | Open-source 3DS emulator for Switch with its own deko3d renderer (src/video_core/renderer_deko3d). Read for how it orders GPU work under no per-draw waits: dk_rasterizer.cpp (waits before draws) and dk_texture_runtime.cpp (TransferBegin and TransferEnd around copies). The 0.5.1x "Dekopon rules" test copies those rules; no code taken. Spectra (aks796, closed beta) says it is built on Dekopon. |
