// albw-nx: what the port knows about the game's own screens and tasks, from the game's code.
// The game's layout setup (001673D0) and task setup (0048D088) are watched (tools/gen/generate.py
// FN_HOOKS); the work runs on the game's side once per 3DS frame (os/hle_hid_gsp.c hid_frame).
#pragma once
#include "msr_cpu.h"

// A button the game shows on the bottom screen (a bounding pane of one of its bottom layouts),
// in bottom-screen pixels (0,0 top left).
typedef struct { short x, y, w, h; char layout[24], pane[24]; } UiTarget;

// Play has started: the game's TaskMainGame exists (title and file select come before it).
int albw_ui_gameplay(void);
// The bottom screen page is up (main thread sets it); the game's TaskMainGame is paused while it is.
void albw_ui_set_page(int open);
// 0 off, 1 the task alone, 2 the task and everything under it (the game's own menus use 2).
void albw_ui_set_pause_mode(int mode);
// The buttons on the bottom screen now (copied out; returns how many, at most max).
int albw_ui_targets(UiTarget* out, int max);
// 0.5.1d: the run folder; each new set of page buttons writes page_NN.txt there (the first 12).
void albw_ui_set_dir(const char* dir);
// 0.5.1e: the game wants the bottom screen while the page is down (its Items screen, a bottom
// screen tutorial): returns 1 once per request with the reason in why.
int albw_ui_page_wanted(char* why, int cap);
void albw_ui_page_opened_by_port(void);
