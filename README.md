# albw-nx

Native Nintendo Switch homebrew port of The Legend of Zelda: A Link Between Worlds (3DS), made by
static recompilation: the game's own ARM code is translated to C and compiled for the Switch, with
a native 3DS system layer and a PICA200 renderer on deko3d. It is not an emulator.

No game data is included. You need your own decrypted dump of the USA cartridge.

## Status: 0.5.0, needs testing

The game boots, plays and saves. It has been played from the start into the open overworld, not
through to the end, so expect problems further in. Reports are very welcome (see below).

- **Single screen:** the top screen fills the display. Title and file select show both screens
  side by side.
- **The bottom screen** (map, items, gear) opens as a page with a tap of **Minus**. The action
  pauses while it is open and the map and menus stay usable. Move between its buttons with the
  stick or D-pad, press **A**, go back with **B**. Or move a free pointer with the **right stick**
  and press **ZL** or **ZR** to touch there (hold it and move the pointer to drag); A stays the
  game's A while the pointer is showing. Touch works too, in
  handheld.
- **Name entry** uses the Switch keyboard.
- **Optional minimap** in a corner during play (port menu).
- Runs at 60 fps in most places at stock clocks.

## Known issues

- **Busy scenes in handheld** (many enemies or objects on screen) can drop to 30 fps at the
  default GPU clock. Setting the GPU clock to 460 MHz in the port menu helps.
- **Overworld screen edges:** crossing one can cost a frame. One frame the game draws wrong at the
  end of the scroll is held back by the port (a workaround; the cause is not known yet).
- **Bottom screen highlights** may still land on a spot without a button on some pages. Touch
  always works.
- StreetPass does nothing (no 3DS to meet).

## Install

1. Make the game files from your own decrypted dump (GodMode9 "decrypt" makes one) with
   `extract_3ds.py` from this release. It needs only Python 3:

   ```
   python extract_3ds.py "your dump.3ds" out
   ```

   It writes `code.bin`, `exheader.bin` and `romfs.bin` into `out` and checks each against the
   USA cartridge the port was made from.
2. Copy `switch/albw-nx/albw-nx.nro` from the zip to `sdmc:/switch/albw-nx/` on your SD card,
   and the three files from step 1 into the same folder.
3. Start albw-nx from the homebrew menu. Use title takeover (hold R while starting a game), not
   the album applet, so the port gets the full memory.

## Controls

| Switch | 3DS |
| --- | --- |
| A, B, X, Y, L, R | the same buttons |
| Plus | Start |
| Minus (tap) | the bottom screen page |
| Minus (hold half a second) | the port menu |
| Left stick | circle pad |
| Right stick (bottom screen page) | a pointer; ZL or ZR touches where it is |
| Both sticks clicked | saves a picture of the screen to the log folder |

The port menu sets the screen layout, minimap, pause, clocks, renderer options, the frame counter
and the button mapping. Settings apply at once and are saved.

## Reporting problems

Each start writes a log folder to `sdmc:/switch/albw-nx/switchlogs/runNNN`. Open an issue with the
latest run folder (zip it), what you were doing and what went wrong. A picture (both sticks) helps
for anything visual.

## Building

See `tools/switch/README.md`. The translated game code is derived from the game, so it is never
committed; you build it from your own dump.

## License

MIT for this project's code (LICENSE). Third-party parts are listed in NOTICE.md. The game itself
is Nintendo's and is not included.
