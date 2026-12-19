// MSR-nx: the port menu. Hold minus (half a second) to open it; a short tap of minus still reaches
// the game as Select. Up/down picks a row, left/right changes it, A confirms, B or minus closes.
// Button mapping: pick a 3DS button, press A, then the Switch button for it.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include "port_menu.h"
#include "msr_log.h"

void dkr_set_sync_mode(int m);   // gpu/dk/dk_pica.c
void dkr_set_pacing(int on);     // gpu/dk/dk_pica.c
void dkr_set_hdtex(int on);      // gpu/dk/dk_pica.c
void dkr_set_draw_opts(int shared_desc, int state_cache);   // gpu/dk/dk_pica.c
void fp_set_enabled(int on);   // gpu/frame_plan.c
void dkr_set_gpu_test(int m);   // gpu/dk/dk_pica.c
int g_gpu_test_mode;   // switch-test10: 0 off, 1 skip draws, 2 flat pixels (this session only, not saved)
                       // 0.5.1j: 4 trace 2 s, 5 A/B bindings (started when the menu closes). 0.5.1k: 3
                       // (capture 1 s) is off the row: in run011 its GPU steps put the GPU queue in an error
                       // state and deko3d stopped the game (2359-0001); the trace and A/B ran fine
// 0.5.1l: 6 "No upload waits" (dk_pica.c wait_before_overwrite off, to see the flicker it stops)
// 0.5.1m: 7 to 10 the Shared tests (dk_pica.c g_shared_test)
// 0.5.1p: 11 "Draw probe" (dk_pica.c probe_frame), started when the menu closes, runs once
// 0.5.1q: 12 "Shared: idle each picture" (the CPU waits for the GPU at each screen latch), 13 "Shared:
// general shader" (every draw on the general fragment shader): the two things the probe changed
// 0.5.1r: 14 "Shared: idle each submit" (the CPU waits after every submit), 15 "Shared: GPU wait at
// each batch" (a full barrier at each list's first draw; the CPU does not wait)
#define GPU_TEST_N 15
static const int k_gpu_test_modes[GPU_TEST_N] = {0, 1, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};   // the row's choices, as dkr_set_gpu_test numbers them
static const char* gpu_test_name(int m) {
    switch (m) {
    case 1: return "Skip draws";
    case 2: return "Flat pixels";
    case 4: return "Trace 2 s";
    case 5: return "A/B bindings";
    case 6: return "No upload waits";
    case 7: return "Shared: wait";
    case 8: return "Shared: new cache";
    case 9: return "Shared: both";
    case 10: return "Shared: rebind";
    case 11: return "Draw probe";
    case 12: return "Shared: idle each picture";
    case 13: return "Shared: general shader";
    case 14: return "Shared: idle each submit";
    case 15: return "Shared: GPU wait at each batch";
    }
    return "Off";
}
void dkr_gpu_test_menu(int open);   // gpu/dk/dk_pica.c
int dkr_ab_mode(void);              // gpu/dk/dk_pica.c
void dkr_set_img_path(int on);    // gpu/dk/dk_pica.c
void dkr_set_pic_path(int on);    // gpu/dk/dk_pica.c (test12)
void dkr_set_xlate(int mode);     // gpu/dk/dk_pica.c (Option A: 1 translated, 0 full, 2 check)
void dkr_set_scale(int halves);   // gpu/dk/dk_pica.c
extern volatile u32 msr_frame_limit_ms;   // os/sched.c
extern volatile int msr_fps60;
extern volatile int msr_gx_async;   // os/hle_hid_gsp.c
static void fps_apply(void) { msr_frame_limit_ms = g_set.fps60 ? 16 : 33; msr_fps60 = g_set.fps60; }

PortSettings g_set;
int g_menu_open;
int g_map_view;
#include "albw_ui.h"
static char g_path[256];
static int g_row, g_wait_bind = -1, g_dirty = 1;
static u32 g_panel[PANEL_W * PANEL_H];

extern volatile int sched_pause_request;   // os/sched.c holds the game at its next switch while set

static const char* k_layout_names[LAYOUT_COUNT] = {"Top large, bottom small", "Side by side", "Stacked", "Single screen"};
static const char* k_pause_names[3] = {"Off", "Task only", "Full"};
static const char* k_clock_names[CLOCK_COUNT] = {"Stock (1020 MHz)", "Boost (1785 MHz)"};
static const char* k_bind_names[NBIND] = {"3DS A", "3DS B", "3DS X", "3DS Y", "3DS L", "3DS R", "3DS Start", "3DS Select"};
static const int k_bind_bits[NBIND] = {B3_A, B3_B, B3_X, B3_Y, B3_L, B3_R, B3_START, B3_SELECT};
static const u64 k_bind_default[NBIND] = {HidNpadButton_A, HidNpadButton_B, HidNpadButton_X, HidNpadButton_Y,
                                          HidNpadButton_L, HidNpadButton_R, HidNpadButton_Plus, HidNpadButton_Minus};
static const struct { u64 b; const char* name; } k_sw[] = {
    {HidNpadButton_A, "A"}, {HidNpadButton_B, "B"}, {HidNpadButton_X, "X"}, {HidNpadButton_Y, "Y"},
    {HidNpadButton_L, "L"}, {HidNpadButton_R, "R"}, {HidNpadButton_ZL, "ZL"}, {HidNpadButton_ZR, "ZR"},
    {HidNpadButton_Plus, "Plus"}, {HidNpadButton_Minus, "Minus (tap)"}, {HidNpadButton_StickL, "Left stick click"},
    {HidNpadButton_StickR, "Right stick click"},
};
#define NSW (sizeof k_sw / sizeof k_sw[0])

static const char* sw_name(u64 b) {
    for (unsigned k = 0; k < NSW; k++) if (k_sw[k].b == b) return k_sw[k].name;
    return "(none)";
}

enum { ROW_LAYOUT, ROW_MINIMAP, ROW_PAUSE, ROW_SCALE, ROW_HDTEX, ROW_GXT, ROW_CLOCK, ROW_GPU, ROW_FPS, ROW_SYNC, ROW_PACING, ROW_BUFFERS, ROW_DESC, ROW_STATE, ROW_SKIP, ROW_GPUTEST, ROW_COPIES, ROW_SCREENS, ROW_XLATE, ROW_REUSE, ROW_BIND0, ROW_RESET = ROW_BIND0 + NBIND, ROW_CLOSE, NROWS };
static int g_reuse;   // 0.5.1b: Reuse test row (not saved)

// ---- clocks -----------------------------------------------------------------------------------------
// The clocks the system had when the port first changed one, put back when the port exits.
// GPU choices (sys-clk's list): 0 the system's own (307 handheld, 768 docked), then 460 (the most
// handheld games get), 614 and 768 (docked speed).
static const u32 k_gpu_hz[GPU_COUNT] = {0, 460800000u, 614400000u, 768000000u};
static const char* k_gpu_names[GPU_COUNT] = {"System default", "460 MHz", "614 MHz", "768 MHz (docked)"};
static int g_clk_ok = -1;
static ClkrstSession g_cpu, g_gpu;
static u32 g_cpu_orig, g_gpu_orig;
static int clk_open(void) {
    if (g_clk_ok < 0) {
        g_clk_ok = hosversionAtLeast(8, 0, 0) && R_SUCCEEDED(clkrstInitialize()) &&
                   R_SUCCEEDED(clkrstOpenSession(&g_cpu, PcvModuleId_CpuBus, 3)) &&
                   R_SUCCEEDED(clkrstOpenSession(&g_gpu, PcvModuleId_GPU, 3));
        if (g_clk_ok) { clkrstGetClockRate(&g_cpu, &g_cpu_orig); clkrstGetClockRate(&g_gpu, &g_gpu_orig); }
    }
    return g_clk_ok;
}
static void clock_apply(void) {
    if (!clk_open()) return;
    u32 hz = g_set.clock == CLOCK_BOOST ? 1785000000u : 1020000000u;
    clkrstSetClockRate(&g_cpu, hz);
    u32 now = 0;
    clkrstGetClockRate(&g_cpu, &now);
    msr_receipt("menu: CPU clock set to %u MHz (reads back %u MHz)", hz / 1000000, now / 1000000);
}
static void gpu_apply(void) {
    if (!clk_open()) return;
    u32 hz = k_gpu_hz[g_set.gpu] ? k_gpu_hz[g_set.gpu] : g_gpu_orig;
    if (hz) clkrstSetClockRate(&g_gpu, hz);
    u32 now = 0;
    clkrstGetClockRate(&g_gpu, &now);
    msr_receipt("menu: GPU clock set to %s (reads back %u MHz)", k_gpu_names[g_set.gpu], now / 1000000);
}
// The port's clocks again after the system changed them (docking switches the GPU clock), and the
// system's own back when the port exits.
void port_menu_clocks_refresh(void) {
    if (g_clk_ok != 1) return;
    u32 now = 0;
    if (g_set.gpu) { clkrstGetClockRate(&g_gpu, &now); if (now != k_gpu_hz[g_set.gpu]) clkrstSetClockRate(&g_gpu, k_gpu_hz[g_set.gpu]); }
    if (g_set.clock == CLOCK_BOOST) { clkrstGetClockRate(&g_cpu, &now); if (now != 1785000000u) clkrstSetClockRate(&g_cpu, 1785000000u); }
}
// test18: the CPU at 1785 MHz for a moment (the game's area change, switch/albw_ui.c), then back to
// the menu's choice. Nothing changes when the menu already has it at Boost.
static int g_burst_on, g_clocks_restored;
// test18: a 3DS button is on this Switch button (the replay leaves the left stick click alone then)
int port_menu_bound(u64 b) { for (int k = 0; k < NBIND; k++) if (g_set.bind[k] == b) return 1; return 0; }
u32 msr_cpu_mhz_now(void) { return (g_set.clock == CLOCK_BOOST || g_burst_on) ? 1785 : 1020; }   // the replay's frame notes
void port_menu_cpu_burst(int on) {
    if (!on) g_burst_on = 0;
    if (g_clocks_restored || g_set.clock == CLOCK_BOOST || g_clk_ok != 1) return;   // the port is exiting, or Boost is chosen, or no clock access
    g_burst_on = on;
    clkrstSetClockRate(&g_cpu, on ? 1785000000u : (g_cpu_orig ? g_cpu_orig : 1020000000u));
    static int logged;
    if (on && logged++ < 3) {
        u32 now = 0;
        clkrstGetClockRate(&g_cpu, &now);
        msr_receipt("clock: area change boost on (CPU reads back %u MHz)", now / 1000000);
    }
}
void port_menu_clocks_restore(void) {
    g_clocks_restored = 1;   // test18: no area change boost after this
    if (g_clk_ok != 1) return;
    if (g_cpu_orig) clkrstSetClockRate(&g_cpu, g_cpu_orig);
    if (g_gpu_orig) clkrstSetClockRate(&g_gpu, g_gpu_orig);
}

// ---- settings file ----------------------------------------------------------------------------------
static void save(void) {
    // written in place: the SD card cannot rename over an existing file (learned on MPH-nx)
    FILE* f = fopen(g_path, "w");
    if (!f) return;
    fprintf(f, "layout=%d\nclock=%d\ngpu=%d\nfps=%d\nsync=%d\ncopies=%d\nscale=%d\nfps60=%d\ngxthread=%d\npacing=%d\ndescperdraw5=%d\nstateevery=%d\nnoskip=%d\nscreens=%d\nxlate2=%d\nminimap=%d\npausemode=%d\nbuffers=%d\nhdtex=%d\nhdtex_scale=%d\nlayout15=1\n", g_set.layout, g_set.clock, g_set.gpu, g_set.show_fps, g_set.sync, g_set.copies, g_set.scale, g_set.fps60, g_set.gxthread, g_set.pacing, g_set.desc_per_draw, g_set.state_every, g_set.noskip, g_set.screens_vram, g_set.xlate, g_set.minimap, g_set.pause_mode, g_set.buffers, g_set.hdtex, g_set.hdtex_scale);
    for (int k = 0; k < NBIND; k++) fprintf(f, "bind%d=%llu\n", k, (unsigned long long)g_set.bind[k]);
    fclose(f);
}

void port_menu_init(const char* settings_path) {
    snprintf(g_path, sizeof g_path, "%s", settings_path);
    clk_open();   // test18: on the main thread now; the game thread's area change boost only uses it
    g_set.layout = LAYOUT_BIG_SMALL;
    g_set.clock = CLOCK_STOCK;
    g_set.sync = 1;   // Fewer waits: played on since test 13 without problems
    g_set.pacing = 1;  // switch-test5: on by default, the menu turns it off for comparison
    g_set.desc_per_draw = 1;   // 0.5.1m: Per draw again. 0.5.1k made Shared the default for its speed (run011:
                               // 59.9 against 39 at a slow spot) but it flickers on the title screen and
                               // UI (run012 to run014), as in run004. The descperdraw5 key, so 0.5.1k's
                               // saved Shared does not carry over
    g_set.state_every = 0;   // 0.5.0: the settings played through test 22 (state on change, screens and
    g_set.screens_vram = 1;  // copies through VRAM) are the defaults for a fresh install
    g_set.copies = 1;
    g_set.pause_mode = 2;
    // 0.5.1i: Draw state Check by default (the xlate2 key, so a saved Translated does not carry
    // over). Check draws every draw from its full state, as Full does (Alec's tests: Full ends the
    // text flicker), and also compares the kept translation, logging what it would have got wrong
    g_set.xlate = 2;
    g_set.hdtex = 1;
    g_set.hdtex_scale = 3;   // HD texture packs at most 3x the original: the handheld screen is 3x the 3DS's
    memcpy(g_set.bind, k_bind_default, sizeof g_set.bind);
    FILE* f = fopen(g_path, "r");
    int found = 0, layout15 = 0;
    if (f) {
        char line[128];
        while (fgets(line, sizeof line, f)) {
            int v, k;
            unsigned long long b;
            if (sscanf(line, "layout=%d", &v) == 1 && v >= 0 && v < LAYOUT_COUNT) g_set.layout = v;
            else if (sscanf(line, "clock=%d", &v) == 1 && v >= 0 && v < CLOCK_COUNT) g_set.clock = v;
            else if (sscanf(line, "fps=%d", &v) == 1) g_set.show_fps = v != 0;
            else if (sscanf(line, "gpu=%d", &v) == 1 && v >= 0 && v < GPU_COUNT) g_set.gpu = v;
            else if (sscanf(line, "sync=%d", &v) == 1 && v >= 0 && v < 3) g_set.sync = v;
            else if (sscanf(line, "copies=%d", &v) == 1) g_set.copies = v != 0;
            else if (sscanf(line, "screens=%d", &v) == 1) g_set.screens_vram = v != 0;
            else if (sscanf(line, "xlate2=%d", &v) == 1) g_set.xlate = v >= 0 && v <= 2 ? v : 2;
            else if (sscanf(line, "scale=%d", &v) == 1 && v >= 0 && v < 3) g_set.scale = v;
            else if (sscanf(line, "fps60=%d", &v) == 1) g_set.fps60 = v != 0;
            else if (sscanf(line, "gxthread=%d", &v) == 1) g_set.gxthread = v != 0;
            else if (sscanf(line, "pacing=%d", &v) == 1) g_set.pacing = v != 0;
            else if (sscanf(line, "descperdraw5=%d", &v) == 1) g_set.desc_per_draw = v != 0;
            else if (sscanf(line, "buffers=%d", &v) == 1) g_set.buffers = v != 0;
            else if (sscanf(line, "stateevery=%d", &v) == 1) g_set.state_every = v != 0;
            else if (sscanf(line, "noskip=%d", &v) == 1) g_set.noskip = v != 0;
            else if (sscanf(line, "minimap=%d", &v) == 1) g_set.minimap = v != 0;
            else if (sscanf(line, "pausemode=%d", &v) == 1 && v >= 0 && v < 3) g_set.pause_mode = v;
            else if (sscanf(line, "hdtex_scale=%d", &v) == 1 && v >= 1 && v <= 8) g_set.hdtex_scale = v;
            else if (sscanf(line, "hdtex=%d", &v) == 1) g_set.hdtex = v != 0;
            else if (sscanf(line, "layout15=%d", &v) == 1) layout15 = 1;
            else if (sscanf(line, "bind%d=%llu", &k, &b) == 2 && k >= 0 && k < NBIND) g_set.bind[k] = b;
        }
        fclose(f);
        found = 1;
    }
    if (!layout15) g_set.layout = LAYOUT_TOP_ONLY;   // test15: single screen once by default (the menu changes it back)
    albw_ui_set_pause_mode(g_set.pause_mode);
    dkr_set_sync_mode(g_set.sync);
    g_set.fps60 = 1;   // ALBW runs at 60 on the 3DS: MSR-nx's 30 setting only slowed the screen loop here (switch-test6)
    dkr_set_pacing(g_set.pacing);
    msr_receipt("menu: frame pacing %s", g_set.pacing ? "on" : "off");
    dkr_set_hdtex(g_set.hdtex);
    msr_receipt("menu: HD textures %s", g_set.hdtex ? "on" : "off");
    dkr_set_draw_opts(!g_set.desc_per_draw, !g_set.state_every);
    msr_receipt("menu: texture bindings %s, state uploads %s", g_set.desc_per_draw ? "per draw" : "shared", g_set.state_every ? "every draw" : "on change");
    fp_set_enabled(!g_set.noskip);
    msr_receipt("menu: skip unseen work %s", g_set.noskip ? "off" : "on");
    dkr_set_img_path(!g_set.copies);
    dkr_set_pic_path(!g_set.screens_vram);
    msr_receipt("menu: screens %s", g_set.screens_vram ? "through VRAM" : "direct");
    dkr_set_xlate(g_set.xlate == 0 ? 1 : g_set.xlate == 1 ? 0 : 2);
    msr_receipt("menu: draw state %s", g_set.xlate == 0 ? "translated" : g_set.xlate == 1 ? "full" : "check");
    dkr_set_scale(2 + g_set.scale);
    fps_apply();
    msr_gx_async = !g_set.gxthread;
    msr_receipt("menu: settings %s: layout %s, CPU clock %s", found ? "loaded" : "default", k_layout_names[g_set.layout],
                k_clock_names[g_set.clock]);
    if (g_set.clock != CLOCK_STOCK) clock_apply();
    if (g_set.gpu) gpu_apply();
}

// ---- drawing ----------------------------------------------------------------------------------------
static void fill(int x, int y, int w, int h, u32 c) {
    for (int j = y; j < y + h; j++)
        if (j >= 0 && j < PANEL_H)
            for (int i = x; i < x + w; i++)
                if (i >= 0 && i < PANEL_W) g_panel[j * PANEL_W + i] = c;
}

// libnx's console font: 256 glyphs of 16x16, one little-endian u16 per row, bit 15 the left pixel
// (test 11 read bit 0 as the left one and drew every letter mirrored).
static void text_to(u32* buf, int bw, int bh, int x, int y, const char* s, u32 c) {
    const u16* font = (const u16*)consoleGetDefault()->font.gfx;
    for (; *s; s++, x += 16) {
        const u16* g = font + 16 * (u8)*s;
        for (int r = 0; r < 16; r++)
            for (int b = 0; b < 16; b++)
                if ((g[r] >> (15 - b)) & 1) {
                    int px = x + b, py = y + r;
                    if (px >= 0 && px < bw && py >= 0 && py < bh) buf[py * bw + px] = c;
                }
    }
}
static void text(int x, int y, const char* s, u32 c) { text_to(g_panel, PANEL_W, PANEL_H, x, y, s, c); }

#define RGBA(r, g, b) (0xFF000000u | ((u32)(b) << 16) | ((u32)(g) << 8) | (u32)(r))
static void draw(void) {
    fill(0, 0, PANEL_W, PANEL_H, RGBA(16, 20, 32));
    fill(0, 0, PANEL_W, 4, RGBA(230, 120, 30));
    fill(0, PANEL_H - 4, PANEL_W, 4, RGBA(230, 120, 30));
    text(24, 16, "albw-nx port menu", RGBA(255, 200, 120));
    int y = 56;
    for (int r = 0; r < NROWS; r++, y += 20) {   // 30 rows since HD textures: 20 apart to fit above the help line
        if (r == ROW_BIND0 || r == ROW_RESET) y += 8;
        int sel = r == g_row;
        if (sel) fill(12, y - 4, PANEL_W - 24, 20, RGBA(50, 70, 110));
        u32 c = sel ? RGBA(255, 255, 255) : RGBA(190, 200, 215);
        char v[64] = "";
        const char* label = "";
        if (r == ROW_LAYOUT) { label = "Screen layout"; snprintf(v, sizeof v, "< %s >", k_layout_names[g_set.layout]); }
        else if (r == ROW_MINIMAP) { label = "Minimap (single screen)"; snprintf(v, sizeof v, "< %s >", g_set.minimap ? "On" : "Off"); }
        else if (r == ROW_PAUSE) { label = "Pause with map page"; snprintf(v, sizeof v, "< %s >", k_pause_names[g_set.pause_mode]); }
        else if (r == ROW_CLOCK) { label = "CPU clock"; snprintf(v, sizeof v, "< %s >", k_clock_names[g_set.clock]); }
        else if (r == ROW_GPU) { label = "GPU clock"; snprintf(v, sizeof v, "< %s >", k_gpu_names[g_set.gpu]); }
        else if (r == ROW_SYNC) { static const char* sn[3] = {"Safe", "Fewer waits", "Lean"}; label = "GPU sync"; snprintf(v, sizeof v, "< %s >", sn[g_set.sync]); }
        else if (r == ROW_PACING) { label = "Frame pacing"; snprintf(v, sizeof v, "< %s >", g_set.pacing ? "On" : "Off"); }
        else if (r == ROW_BUFFERS) { label = "Screen buffers"; snprintf(v, sizeof v, "< %s >", g_set.buffers ? "3 (smoother)" : "2"); }
        else if (r == ROW_GXT) { label = "Graphics thread"; snprintf(v, sizeof v, "< %s >", g_set.gxthread ? "Off" : "On"); }
        else if (r == ROW_REUSE) {   // 0.5.1b: a test, not saved (dk_pica.c g_reuse_test)
            static const char* k_reuse[4] = {"Off", "No kept values", "Bind textures again", "Look up state again"};
            label = "Reuse test"; snprintf(v, sizeof v, "< %s >", k_reuse[g_reuse & 3]);
        }
        else if (r == ROW_DESC) { label = "Texture bindings"; snprintf(v, sizeof v, "< %s >", g_set.desc_per_draw ? "Per draw" : "Shared"); }
        else if (r == ROW_GPUTEST) { label = "GPU test"; snprintf(v, sizeof v, "< %s >", gpu_test_name(g_gpu_test_mode)); }
        else if (r == ROW_SKIP) { label = "Skip unseen work"; snprintf(v, sizeof v, "< %s >", g_set.noskip ? "Off" : "On"); }
        else if (r == ROW_STATE) { label = "State uploads"; snprintf(v, sizeof v, "< %s >", g_set.state_every ? "Every draw" : "On change"); }
        else if (r == ROW_HDTEX) { label = "HD textures"; snprintf(v, sizeof v, "< %s >", g_set.hdtex ? "On" : "Off"); }
        else if (r == ROW_SCALE) { static const char* sn[3] = {"1x (native)", "1.5x", "2x"}; label = "3D screen resolution"; snprintf(v, sizeof v, "< %s >", sn[g_set.scale]); }
        else if (r == ROW_XLATE) { static const char* m[3] = {"Translated", "Full", "Check"}; label = "Draw state"; snprintf(v, sizeof v, "< %s >", m[g_set.xlate]); }
        else if (r == ROW_SCREENS) { label = "Screens"; snprintf(v, sizeof v, "< %s >", g_set.screens_vram ? "Through VRAM" : "Direct"); }
        else if (r == ROW_COPIES) { label = "Copies"; snprintf(v, sizeof v, "< %s >", g_set.copies ? "Through VRAM" : "From images"); }
        else if (r == ROW_FPS) { label = "Frame counter"; snprintf(v, sizeof v, "< %s >", g_set.show_fps ? "On" : "Off"); }
        else if (r < ROW_RESET) {
            int k = r - ROW_BIND0;
            label = k_bind_names[k];
            if (g_wait_bind == k) snprintf(v, sizeof v, "press a Switch button...");
            else snprintf(v, sizeof v, "%s", sw_name(g_set.bind[k]));
        } else if (r == ROW_RESET) label = "Reset button mapping";
        else label = "Back to the game";
        text(24, y, label, c);
        text(PANEL_W - 24 - 16 * (int)strlen(v), y, v, sel ? RGBA(255, 210, 120) : c);
    }
    text(24, PANEL_H - 30, "Up/Down: choose  Left/Right: change  A: set  B: back", RGBA(140, 150, 170));
}

const u32* port_menu_panel(void) {
    if (!g_dirty) return 0;
    g_dirty = 0;
    draw();
    return g_panel;
}

// ---- input --------------------------------------------------------------------------------------------
static void open_menu(int open) {
    g_menu_open = open;
    sched_pause_request = open;
    g_wait_bind = -1;
    g_dirty = 1;
    msr_receipt("menu: %s", open ? "opened (game paused)" : "closed");
    if (!open) save();
    dkr_gpu_test_menu(open);   // 0.5.1j: a capture, trace or A/B starts as the menu closes
    if (!open && (g_gpu_test_mode == 4 || g_gpu_test_mode == 11)) {   // the trace and the probe run once: the row goes back to Off
        g_gpu_test_mode = 0;
        dkr_set_gpu_test(0);
    }
}

u32 port_menu_input(u64 held) {
    static u64 prev;
    static unsigned long long minus_since, select_until;
    static int minus_used;
    u64 down = held & ~prev;
    prev = held;
    unsigned long long now = armTicksToNs(armGetSystemTick());

    if (g_menu_open) {
        if (g_wait_bind >= 0) {
            for (unsigned k = 0; k < NSW; k++)
                if (down & k_sw[k].b) {
                    g_set.bind[g_wait_bind] = k_sw[k].b;
                    g_wait_bind = -1;
                    g_dirty = 1;
                    break;
                }
            return 0;
        }
        int dx = !!(down & (HidNpadButton_Right | HidNpadButton_StickLRight)) - !!(down & (HidNpadButton_Left | HidNpadButton_StickLLeft));
        if (down & (HidNpadButton_Down | HidNpadButton_StickLDown)) { g_row = (g_row + 1) % NROWS; g_dirty = 1; }
        if (down & (HidNpadButton_Up | HidNpadButton_StickLUp)) { g_row = (g_row + NROWS - 1) % NROWS; g_dirty = 1; }
        if ((dx || (down & HidNpadButton_A)) && g_row == ROW_MINIMAP) { g_set.minimap = !g_set.minimap; g_dirty = 1; }
        if (dx && g_row == ROW_PAUSE) {
            g_set.pause_mode = (g_set.pause_mode + 3 + dx) % 3;
            albw_ui_set_pause_mode(g_set.pause_mode);
            msr_receipt("menu: pause with map page %s", k_pause_names[g_set.pause_mode]);
            g_dirty = 1;
        }
        if (dx && g_row == ROW_LAYOUT) { g_set.layout = (g_set.layout + LAYOUT_COUNT + dx) % LAYOUT_COUNT; g_dirty = 1; }
        if (dx && g_row == ROW_GPU) { g_set.gpu = (g_set.gpu + GPU_COUNT + dx) % GPU_COUNT; gpu_apply(); g_dirty = 1; }
        if ((dx || (down & HidNpadButton_A)) && g_row == ROW_COPIES) {
            g_set.copies = !g_set.copies;
            dkr_set_img_path(!g_set.copies);
            msr_receipt("menu: copies %s", g_set.copies ? "through VRAM" : "from images");
            g_dirty = 1;
        }
        if ((dx || (down & HidNpadButton_A)) && g_row == ROW_XLATE) {
            g_set.xlate = (g_set.xlate + (dx < 0 ? 2 : 1)) % 3;
            dkr_set_xlate(g_set.xlate == 0 ? 1 : g_set.xlate == 1 ? 0 : 2);
            msr_receipt("menu: draw state %s", g_set.xlate == 0 ? "translated" : g_set.xlate == 1 ? "full" : "check");
            g_dirty = 1;
        }
        if ((dx || (down & HidNpadButton_A)) && g_row == ROW_SCREENS) {
            g_set.screens_vram = !g_set.screens_vram;
            dkr_set_pic_path(!g_set.screens_vram);
            msr_receipt("menu: screens %s", g_set.screens_vram ? "through VRAM" : "direct");
            g_dirty = 1;
        }
        if ((dx || (down & HidNpadButton_A)) && g_row == ROW_GXT) {
            g_set.gxthread = !g_set.gxthread;
            msr_gx_async = !g_set.gxthread;
            msr_receipt("menu: graphics thread %s", g_set.gxthread ? "off" : "on");
            g_dirty = 1;
        }
        if (dx && g_row == ROW_GPUTEST) {
            int at = 0;
            for (int k = 0; k < GPU_TEST_N; k++)
                if (k_gpu_test_modes[k] == g_gpu_test_mode) at = k;
            g_gpu_test_mode = k_gpu_test_modes[(at + GPU_TEST_N + dx) % GPU_TEST_N];
            dkr_set_gpu_test(g_gpu_test_mode);
            msr_receipt("menu: GPU test %s", gpu_test_name(g_gpu_test_mode));
            g_dirty = 1;
        }
        if ((dx || (down & HidNpadButton_A)) && g_row == ROW_SKIP) {
            g_set.noskip = !g_set.noskip;
            fp_set_enabled(!g_set.noskip);
            msr_receipt("menu: skip unseen work %s", g_set.noskip ? "off" : "on");
            g_dirty = 1;
        }
        if ((dx || (down & HidNpadButton_A)) && g_row == ROW_REUSE) {
            g_reuse = (g_reuse + (dx < 0 ? 3 : 1)) & 3;
            void dkr_set_reuse_test(int t);
            dkr_set_reuse_test(g_reuse);
            msr_receipt("menu: reuse test %d", g_reuse);
        }
        if ((dx || (down & HidNpadButton_A)) && (g_row == ROW_DESC || g_row == ROW_STATE)) {
            if (g_row == ROW_DESC) g_set.desc_per_draw = !g_set.desc_per_draw; else g_set.state_every = !g_set.state_every;
            dkr_set_draw_opts(!g_set.desc_per_draw, !g_set.state_every);
            msr_receipt("menu: texture bindings %s, state uploads %s", g_set.desc_per_draw ? "per draw" : "shared", g_set.state_every ? "every draw" : "on change");
            g_dirty = 1;
        }
        if (dx && g_row == ROW_SCALE) {
            g_set.scale = (g_set.scale + 3 + dx) % 3;
            dkr_set_scale(2 + g_set.scale);
            msr_receipt("menu: 3D screen resolution %s", g_set.scale == 0 ? "1x" : g_set.scale == 1 ? "1.5x" : "2x");
            g_dirty = 1;
        }
        if ((dx || (down & HidNpadButton_A)) && g_row == ROW_HDTEX) {
            g_set.hdtex = !g_set.hdtex;
            dkr_set_hdtex(g_set.hdtex);
            msr_receipt("menu: HD textures %s", g_set.hdtex ? "on" : "off");
            g_dirty = 1;
        }
        if ((dx || (down & HidNpadButton_A)) && g_row == ROW_PACING) {
            g_set.pacing = !g_set.pacing;
            dkr_set_pacing(g_set.pacing);
            msr_receipt("menu: frame pacing %s", g_set.pacing ? "on" : "off");
            g_dirty = 1;
        }
        if (dx && g_row == ROW_SYNC) { g_set.sync = (g_set.sync + 3 + dx) % 3; dkr_set_sync_mode(g_set.sync); g_dirty = 1; }
        if ((dx || (down & HidNpadButton_A)) && g_row == ROW_BUFFERS) {   // main_nx.c remakes the swapchain at the next present
            g_set.buffers = !g_set.buffers;
            msr_receipt("menu: screen buffers %d", 2 + g_set.buffers);
            g_dirty = 1;
        }
        if ((dx || (down & HidNpadButton_A)) && g_row == ROW_FPS) { g_set.show_fps = !g_set.show_fps; g_dirty = 1; }
        if (dx && g_row == ROW_CLOCK) { g_set.clock = (g_set.clock + CLOCK_COUNT + dx) % CLOCK_COUNT; clock_apply(); g_dirty = 1; }
        if (down & HidNpadButton_A) {
            if (g_row >= ROW_BIND0 && g_row < ROW_RESET) { g_wait_bind = g_row - ROW_BIND0; g_dirty = 1; }
            else if (g_row == ROW_RESET) { memcpy(g_set.bind, k_bind_default, sizeof g_set.bind); g_dirty = 1; }
            else if (g_row == ROW_CLOSE) open_menu(0);
        } else if (down & (HidNpadButton_B | HidNpadButton_Minus)) open_menu(0);
        if (!g_menu_open) minus_used = 1;   // the minus that closed it is not a tap
        return 0;
    }

    // hold minus half a second: the menu; a shorter tap reaches the game as Select (when Select is
    // on minus). ZL + ZR + minus is the frame capture, not the menu. Single-screen mode, during
    // play: a tap of minus opens or closes the bottom screen page (the map and menus) instead.
    int single = g_set.layout == LAYOUT_TOP_ONLY;
    int minus = (held & HidNpadButton_Minus) != 0;
    int capture_combo = (held & HidNpadButton_ZL) && (held & HidNpadButton_ZR);
    if (minus) {
        if (!minus_since) { minus_since = now; if (!(down & HidNpadButton_Minus)) minus_used = 1; }
        if (!minus_used && !capture_combo && now - minus_since >= 500000000ull) {
            minus_used = 1;
            open_menu(1);
            return 0;
        }
    } else {
        if (minus_since && !minus_used && now - minus_since < 500000000ull) {
            if (single && albw_ui_gameplay()) {
                g_map_view = !g_map_view;
                albw_ui_set_page(g_map_view);
                msr_receipt("ui: bottom screen page %s", g_map_view ? "opened" : "closed");
            } else select_until = now + 100000000ull;
        }
        minus_since = 0;
        minus_used = 0;
    }
    if (g_map_view && (!single || !albw_ui_gameplay())) { g_map_view = 0; albw_ui_set_page(0); }   // layout changed, or play ended
    if (single && albw_ui_gameplay() && !g_map_view && !g_menu_open) {   // 0.5.1e: the game wants the bottom screen
        char why[96];
        if (albw_ui_page_wanted(why, sizeof why)) {
            albw_ui_page_opened_by_port();   // first, so the game side sees it with the page
            g_map_view = 1;
            albw_ui_set_page(1);
            msr_receipt("ui: bottom screen page opened by the port: %s", why);
        }
    }
    u32 b = 0;
    for (int k = 0; k < NBIND; k++) {
        u64 sb = g_set.bind[k];
        if (sb == HidNpadButton_Minus) { if (now < select_until) b |= 1u << k_bind_bits[k]; }
        else if (held & sb) b |= 1u << k_bind_bits[k];
    }
    if (held & HidNpadButton_Right) b |= 1 << 4;
    if (held & HidNpadButton_Left) b |= 1 << 5;
    if (held & HidNpadButton_Up) b |= 1 << 6;
    if (held & HidNpadButton_Down) b |= 1 << 7;
    return b;
}

// ---- layouts -------------------------------------------------------------------------------------------
void port_menu_layout(Rect* t, Rect* b) {
    switch (g_set.layout) {
    default:
    case LAYOUT_BIG_SMALL: *t = (Rect){0, 72, 960, 576}; *b = (Rect){960, 240, 320, 240}; break;   // 2.4x and 1x
    case LAYOUT_SIDE: *t = (Rect){0, 147, 711, 427}; *b = (Rect){711, 147, 569, 427}; break;       // both 1.78x
    case LAYOUT_STACKED: *t = (Rect){340, 0, 600, 360}; *b = (Rect){400, 360, 480, 360}; break;    // both 1.5x
    case LAYOUT_TOP_ONLY:
        // title and file select (before the game's TaskMainGame exists): both screens side by side;
        // play: the top screen at 3x, or (the page) the bottom screen at 3x with the top one held
        // at the left (the game draws some page text there: item and gear descriptions)
        if (!albw_ui_gameplay()) { *t = (Rect){0, 147, 711, 427}; *b = (Rect){711, 147, 569, 427}; }
        else if (g_map_view) { *t = (Rect){0, 264, 320, 192}; *b = (Rect){320, 0, 960, 720}; }
        else { *t = (Rect){40, 0, 1200, 720}; *b = (Rect){0, 0, 0, 0}; }
        break;
    }
}

// ---- 0.5.1x: test label -------------------------------------------------------------------------------
static u32 g_lbl_px[LBL_W * LBL_H];
const u32* port_menu_label(const char* t, unsigned key) {
    static unsigned last;
    if (key == last) return 0;
    last = key;
    for (int i = 0; i < LBL_W * LBL_H; i++) g_lbl_px[i] = RGBA(0, 0, 0);
    text_to(g_lbl_px, LBL_W, LBL_H, 4, 4, t, RGBA(255, 255, 255));
    return g_lbl_px;
}

// ---- frame counter -------------------------------------------------------------------------------------
static u32 g_fps_px[FPS_W * FPS_H];
const u32* port_menu_fps(int fps10) {
    static int last = -1;
    int ab = dkr_ab_mode();   // 0.5.1j: during A/B bindings, S (shared) or P (per draw) after the number
    int key = fps10 * 4 + ab + 1;
    if (key == last) return 0;
    last = key;
    for (int i = 0; i < FPS_W * FPS_H; i++) g_fps_px[i] = RGBA(0, 0, 0);
    char t[32];
    if (ab < 0) snprintf(t, sizeof t, "%2d.%d fps", fps10 / 10, fps10 % 10);
    else snprintf(t, sizeof t, "%2d.%d %s", fps10 / 10, fps10 % 10, ab ? "S" : "P");
    text_to(g_fps_px, FPS_W, FPS_H, 4, 4, t, fps10 >= 290 ? RGBA(120, 255, 140) : fps10 >= 200 ? RGBA(255, 220, 90) : RGBA(255, 110, 90));
    return g_fps_px;
}
