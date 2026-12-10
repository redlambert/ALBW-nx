// albw-nx: the game's screens and tasks as the game's code names them (see albw_ui.h).
//
// Layouts: the game's layout setup (001673D0) gets the layout holder in r0 and its name (a
// SafeString, the text pointer at +4) in r1; when it returns the holder's first word is the
// nw::lyt layout. A layout's root pane is at layout+0x10. Panes (nw::lyt for this game, worked out
// from cloud run memory, 2026-11-25): +0x10 child count, +0x14 first child link (link = pane+4,
// next link at link+0), +0x3C size w h, +0x44 flags (bit 0 visible), +0x48 global matrix (3x4,
// translation at +0x54 and +0x64, y up, origin at the screen centre), +0x80 name. Bounding panes
// (the touch areas of buttons) have vtable 006F01C0.
//
// Tasks: the game's task setup (0048D088) gets the task in r0. A task's name pointer is at +0x28;
// its update node is at +0x6C (tag: vtable 006F5930, delegate vtable 006F7800 at +0x2C) and the
// node's pause flags at +0x44: bit 0 skips the task's own update, bit 1 everything under it. When
// the game opens its Items or Gear screen it sets TaskMainGame's flags to 3 and back to 0 on close
// (cloud runs 5 and 15). The port does the same while its bottom screen page is up.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include "albw_ui.h"
#include "msr_log.h"
#include "sched.h"

// calc: the ui frame of its last CalculateMtx. used (0.5.1c): in use at the last build of the
// buttons that found any layout in use (kept for the frames where the game calculates none).
typedef struct {
    u32 holder, layout, calc;
    u8 used;
    u8 shown;   // 0.5.1e: a Gm_Explain...B tutorial layout drew something at the last check
    char name[40];
} Lay;
static Lay g_lay[256];
static int g_nlay;
static struct { u32 holder, sp; char name[40]; } g_lay_pend[8];
static int g_nlay_pend;
static u32 g_task[512];
static int g_ntask, g_task_next;
static struct { u32 task, sp; } g_task_pend[8];
static int g_ntask_pend;

static Mutex g_lock;
static UiTarget g_tgt[64];
static int g_ntgt;
static volatile int g_page, g_pause_mode = 2, g_gameplay;
static int g_paused_by_us;
static u32 g_last_set;
static u32 g_main_task;
static unsigned g_title_gen, g_task_gen[512];   // the title count when each task was set up
static u8 g_task_named[512];   // test16: its name went to the receipt
static u32 g_ui_frame;   // 3DS frames counted by albw_ui_tick

// ---- test17: the area change profile ---------------------------------------------------------
// The game's area change (004EF7EC, entered on every overworld edge crossing) and the rest of
// that frame: how long, on which thread, and which game functions were called how often (the
// generated code marks each function's entry, MSR_FN_PROF in cpu/msr_cpu.h).
volatile int msr_prof_on;   // test18: never set (the call counts did their job in run029); kept for the build flag
static int g_ac_window;     // an area change window is open (its receipt goes out at the next picture)
static u32 g_burst_until;   // test18: the ui frame the CPU boost for an area change ends
#define PROF_SLOTS 16384
static struct { u32 a, n; } g_prof[PROF_SLOTS];
static u32 g_prof_used, g_prof_lost;
// test20: first calls after an area change. From the change for 90 frames (1.5 s), every game
// function's first call in that time is noted with the game picture it came in (os/hle_hid_gsp.c
// msr_game_pics); a replay saves the notes of its 2 seconds, so the flash frame (about 620 ms
// after the change, runs 030 to 033) shows what the game did for the first time in it. One byte
// per possible function start (the generated code marks every function's entry, cpu/msr_cpu.h).
#define FN_TEXT_LO 0x00100000u
#define FN_TEXT_HI 0x00693000u
static u8* g_fn_seen;
typedef struct { u32 pic, addr; } FnNew;
#define FN_NEW_MAX 16384
static FnNew g_fn_new[FN_NEW_MAX];
static volatile u32 g_fn_new_n;
static u32 g_fn_window_left;   // frames left in the window (albw_ui_tick)
extern volatile u32 msr_game_pics;
void msr_prof_hit(u32 a) {
    if (a >= FN_TEXT_LO && a < FN_TEXT_HI && g_fn_seen) {
        u32 i = (a - FN_TEXT_LO) >> 1;
        if (!g_fn_seen[i]) {
            g_fn_seen[i] = 1;
            u32 n = g_fn_new_n;
            if (n < FN_NEW_MAX) { g_fn_new[n].pic = msr_game_pics; g_fn_new[n].addr = a; g_fn_new_n = n + 1; }
        }
        return;
    }
    u32 h = ((a >> 2) * 2654435761u) >> 18;
    for (int k = 0; k < 16; k++) {
        u32 i = (h + k) & (PROF_SLOTS - 1);
        if (g_prof[i].a == a) { g_prof[i].n++; return; }
        if (!g_prof[i].a) { g_prof[i].a = a; g_prof[i].n = 1; g_prof_used++; return; }
    }
    g_prof_lost++;
}
static u64 g_ac_t0, g_ac_ns, g_ac_sp, g_ac_win0;
static u32 g_ac_windows, g_ac_frames;
static int g_ac_unmatched;
static u32 g_ac_thread, g_ac_count, g_ac_layouts;
static unsigned long long g_ac_led0[LED_COUNT];
static char g_ac_lay_names[160];
static u64 now_ns(void) { return armTicksToNs(armGetSystemTick()); }

int msr_mem_page_ok(u32 addr);   // os/mem.c: the page is mapped (game pointers are checked before every read)
static int ok(u32 a, u32 n) {
    if (a < 0x00100000u || a >= 0x20000000u || n > 0x1000 || a + n < a || a + n > 0x20000000u) return 0;
    return msr_mem_page_ok(a) && msr_mem_page_ok(a + n - 1);
}
static u32 rd(u32 a) { return ok(a, 4) ? rd32(a) : 0; }
static int is_code(u32 v) { return v >= 0x00100000u && v < 0x00800000u; }   // a vtable (game code and data)
static int str_at(u32 p, char* out, int cap) {
    int k = 0;
    if (!ok(p, (u32)cap)) { out[0] = 0; return 0; }
    for (; k < cap - 1; k++) { u8 ch = rd8(p + k); if (!ch) break; if (ch < 32 || ch >= 127) { k = 0; break; } out[k] = (char)ch; }
    out[k] = 0;
    return k;
}

void msr_fn_hook(Cpu* c, u32 addr, int after) {
    if (addr == 0x0040430Cu) {   // nw::lyt Layout::CalculateMtx (r0 = the layout): it is in use this frame
        if (after) return;
        u32 lay = c->r[0];
        for (int k = 0; k < g_nlay; k++) if (g_lay[k].layout == lay) { g_lay[k].calc = g_ui_frame; break; }
        return;
    }
    if (addr == 0x004EF004u) {   // test21: the scene manager retires the old area (end of the scroll)
        // Runs 030 to 035: the third top-screen picture after this call comes out with parts of the
        // world missing (replays: draws and order normal, so it is the game's own drawing). The
        // port keeps the previous picture on screen for that one (os/hle_hid_gsp.c). A workaround,
        // not a fix: why the game draws that frame so is not known yet.
        if (after) return;
        extern volatile u32 msr_game_pics, msr_hold_pic;
        // test22: the third picture after it (run035 replays: holding the second showed the repeat
        // and then the flash right after it; run034's notes were read one picture early)
        msr_hold_pic = msr_game_pics + 3;
        return;
    }
    if (addr == 0x004EF7ECu) {   // the area change
        if (!after) {
            if (g_ac_t0) return;   // already inside one (nested or another thread): time the outer one
            {   // test18: the CPU at 1785 MHz for about a second (the change and the scroll after it)
                void port_menu_cpu_burst(int on);
                if (!g_burst_until) port_menu_cpu_burst(1);
                g_burst_until = g_ui_frame + 60;
            }
            if (!g_ac_window && g_ac_windows >= 60) return;   // the receipt has had its 60
            if (!g_ac_window) {   // a new window: clear the counts
                g_ac_windows++; g_ac_frames = 0; g_ac_unmatched = 0;
                g_ac_win0 = now_ns(); g_ac_ns = 0; g_ac_count = 0;
                memset(g_prof, 0, sizeof g_prof);
                g_prof_used = g_prof_lost = 0;
                for (int k = 0; k < LED_COUNT; k++) g_ac_led0[k] = msr_led[k];
                g_ac_layouts = 0; g_ac_lay_names[0] = 0;
            }
            g_ac_t0 = now_ns(); g_ac_sp = c->r[13];
            g_ac_thread = sched_current_id();
            g_ac_window = 1;
            if (0) {   // test20: a new first-call window (test21: off, it found the old area step)
                if (!g_fn_seen) g_fn_seen = (u8*)malloc((FN_TEXT_HI - FN_TEXT_LO) >> 1);
                if (g_fn_seen) {
                    memset(g_fn_seen, 0, (FN_TEXT_HI - FN_TEXT_LO) >> 1);
                    g_fn_new_n = 0;
                    g_fn_window_left = 90;
                    msr_prof_on = 1;
                }
            }
            return;
        }
        if (!g_ac_t0) return;
        // the same thread leaving it: normally with the stack it came in with; one that left
        // through an unwind (another stack) still ends it, so the window cannot stay open
        if (c->r[13] != g_ac_sp) { if (sched_current_id() != g_ac_thread) return; g_ac_unmatched = 1; }
        g_ac_ns += now_ns() - g_ac_t0;
        g_ac_t0 = 0;
        g_ac_count++;
        return;
    }
    if (addr == 0x001673D0u) {
        if (!after) {   // the name: the SafeString in r1 (its text pointer at +4)
            if (g_nlay_pend >= 8) return;
            g_lay_pend[g_nlay_pend].holder = c->r[0];
            g_lay_pend[g_nlay_pend].sp = c->r[13];
            str_at(rd(c->r[1] + 4), g_lay_pend[g_nlay_pend].name, 40);
            g_nlay_pend++;
            return;
        }
        // this call's entry (its stack pointer: another game thread may have entered meanwhile)
        int e = -1;
        for (int k = g_nlay_pend - 1; k >= 0; k--) if (g_lay_pend[k].sp == c->r[13]) { e = k; break; }
        if (e < 0) return;
        u32 holder = g_lay_pend[e].holder;
        char name[40];
        memcpy(name, g_lay_pend[e].name, sizeof name);
        g_lay_pend[e] = g_lay_pend[--g_nlay_pend];
        if (!strncmp(name, "Mn_Title", 8)) { g_main_task = 0; g_title_gen++; }   // back at the title: the old play's tasks are gone
        int slot = -1;
        for (int k = 0; k < g_nlay; k++) if (g_lay[k].holder == holder) slot = k;
        if (slot < 0 && g_nlay < 256) slot = g_nlay++;
        for (int k = 0; slot < 0 && k < g_nlay; k++) if (rd(g_lay[k].holder) != g_lay[k].layout) slot = k;   // full: a layout that is gone
        if (slot < 0) return;
        led_add(LED_LAYOUTS, 1);
        g_lay[slot].holder = holder;
        g_lay[slot].layout = rd(holder);
        g_lay[slot].calc = 0;
        g_lay[slot].used = 0;
        g_lay[slot].shown = 0;
        snprintf(g_lay[slot].name, sizeof g_lay[slot].name, "%s", name);
        static int logged;
        if (logged < 200) { logged++; msr_receipt("ui: the game set up layout %s", name[0] ? name : "(no name)"); }
        if (g_ac_window) {   // test17: set up inside an area change window
            g_ac_layouts++;
            size_t L = strlen(g_ac_lay_names);
            if (L + strlen(name) + 3 < sizeof g_ac_lay_names) snprintf(g_ac_lay_names + L, sizeof g_ac_lay_names - L, "%s%s", L ? ", " : "", name);
        }
        return;
    }
    if (addr == 0x0048D088u) {
        if (!after) { if (g_ntask_pend < 8) { g_task_pend[g_ntask_pend].task = c->r[0]; g_task_pend[g_ntask_pend].sp = c->r[13]; g_ntask_pend++; } return; }
        int e = -1;
        for (int k = g_ntask_pend - 1; k >= 0; k--) if (g_task_pend[k].sp == c->r[13]) { e = k; break; }
        if (e < 0) return;
        u32 t = g_task_pend[e].task;
        led_add(LED_TASKS, 1);
        g_task_pend[e] = g_task_pend[--g_ntask_pend];
        for (int k = 0; k < g_ntask; k++) if (g_task[k] == t) { g_task_gen[k] = g_title_gen; g_task_named[k] = 0; return; }
        if (g_ntask < 512) { g_task_gen[g_ntask] = g_title_gen; g_task_named[g_ntask] = 0; g_task[g_ntask++] = t; }
        else { g_task_gen[g_task_next] = g_title_gen; g_task_named[g_task_next] = 0; g_task[g_task_next] = t; g_task_next = (g_task_next + 1) % 512; }
    }
}

// test17: called at each new top-screen picture (os/hle_hid_gsp.c): an area change window ends
// with the frame it happened in, and its receipt goes out.
// test20: the first calls noted for pictures first..last (main thread, at a replay save)
unsigned albw_fn_new(u32 first, u32 last, void* out, unsigned cap) {
    unsigned n = 0, total = g_fn_new_n;
    FnNew* o = (FnNew*)out;
    for (unsigned k = 0; k < total && n < cap; k++) if (g_fn_new[k].pic >= first && g_fn_new[k].pic <= last) o[n++] = g_fn_new[k];
    return n;
}
void albw_prof_frame_end(unsigned long long gap_ns) {
    if (!g_ac_window) return;
    if (g_ac_t0 && ++g_ac_frames < 30) return;   // the area change is still running (half a second at most)
    int cut = g_ac_t0 != 0;
    if (cut) { g_ac_ns += now_ns() - g_ac_t0; g_ac_t0 = 0; }
    g_ac_window = 0;
    int logged = (int)g_ac_windows;
    unsigned long long d[LED_COUNT];
    for (int k = 0; k < LED_COUNT; k++) d[k] = msr_led[k] - g_ac_led0[k];
    u64 win = now_ns() - g_ac_win0;
    unsigned long long hits = 0, misses = 0; unsigned bytes = 0;
    void msr_fs_cache_stats(unsigned long long*, unsigned long long*, unsigned*);
    msr_fs_cache_stats(&hits, &misses, &bytes);
    msr_receipt("area change %d: the game's area change (004EF7EC) took %.1f ms on game thread %u (%u call%s); its frame took %.1f ms, %.1f ms from the change to the picture",
                logged, g_ac_ns / 1e6, g_ac_thread, g_ac_count, g_ac_count == 1 ? "" : "s", gap_ns / 1e6, win / 1e6);
    msr_receipt("  in that time: file reads %llu (%.1f ms, %llu KB), all service calls %.1f ms, game threads idle %.1f ms, thread switches %llu, new threads %llu, new textures %llu, texture loads %.1f ms, new translations %llu",
                d[LED_FS_READS], d[LED_FS_NS] / 1e6, d[LED_FS_BYTES] / 1024, d[LED_IPC_NS] / 1e6, d[LED_IDLE_NS] / 1e6, d[LED_SWITCHES], d[LED_THREADS], d[LED_TEX_NEW], d[LED_TEX_LOAD_NS] / 1e6, d[LED_XC_BUILD]);
    if (cut || g_ac_unmatched) msr_receipt("  (%s)", cut ? "the area change had not returned after 30 frames: counted up to here" : "it returned through an unwind");
    msr_receipt("  layouts set up (%u): %s; file cache so far: %llu reads from memory, %llu from the SD card, %u KB kept",
                g_ac_layouts, g_ac_layouts ? g_ac_lay_names : "none", hits, misses, bytes / 1024);
    // the game functions called most in the window
    static struct { u32 a, n; } top[30];
    int nt = 0;
    unsigned long long calls = 0;
    for (int i = 0; i < PROF_SLOTS; i++) {
        if (!g_prof[i].a) continue;
        calls += g_prof[i].n;
        int at;
        if (nt < 30) at = nt++;
        else if (g_prof[i].n > top[29].n) at = 29;
        else continue;
        top[at].a = g_prof[i].a; top[at].n = g_prof[i].n;
        while (at > 0 && top[at].n > top[at - 1].n) { u32 ta = top[at].a, tn = top[at].n; top[at] = top[at - 1]; top[at - 1].a = ta; top[at - 1].n = tn; at--; }
    }
    if (!calls) return;   // test18: no call counts are taken
    char line[1000];
    int o = snprintf(line, sizeof line, "  game calls: %llu to %u functions%s; most called:", calls, g_prof_used, g_prof_lost ? " (some not counted: table full)" : "");
    for (int k = 0; k < nt && o < (int)sizeof line - 24; k++) o += snprintf(line + o, sizeof line - o, " %08X x%u", top[k].a, top[k].n);
    msr_receipt("%s", line);
}

static int task_ok(u32 t, const char* want) {
    u32 node = t + 0x6C;
    if (rd(node) != 0x006F5930u || rd(node + 0x2C) != 0x006F7800u) return 0;
    char name[32];
    str_at(rd(t + 0x28), name, sizeof name);
    return !strcmp(name, want);
}

static u32 find_main_task(void) {
    if (g_main_task && task_ok(g_main_task, "TaskMainGame")) return g_main_task;
    g_main_task = 0;
    for (int k = 0; k < g_ntask; k++)   // only tasks set up since the title was last shown (older ones are freed)
        if (g_task_gen[k] == g_title_gen && task_ok(g_task[k], "TaskMainGame")) { g_main_task = g_task[k]; break; }
    return g_main_task;
}

// ---- the bottom screen's buttons --------------------------------------------------------------
static UiTarget g_work[64];
static int g_nwork, g_budget;

// test17: where a pane is on the bottom screen. Its global matrix puts the pane's origin point on
// the screen (+0x54, +0x64, centre origin, y up); the origin is the base position byte (+0x47):
// bits 0-1 across (0 centre, 1 left edge, 2 right edge), bits 2-3 down (0 centre, 1 top, 2
// bottom). Cloud run 15 memory: the map's zoom button B_BtnScope_00 is 54x52 with its origin at
// the screen's top left (base position 05), so its centre is on screen, not at -4,0 (run028 left
// it out for that).
typedef struct { float x, y, w, h; } Rect;
static float rdf(u32 a) { u32 v = rd32(a); float f; memcpy(&f, &v, 4); return f; }
static Rect pane_rect(u32 pane) {
    float m00 = rdf(pane + 0x48), m11 = rdf(pane + 0x5C), w = rdf(pane + 0x3C), h = rdf(pane + 0x40);
    if (m00 < 0) m00 = -m00;
    if (m11 < 0) m11 = -m11;
    w *= m00; h *= m11;
    float X = 160 + rdf(pane + 0x54), Y = 120 - rdf(pane + 0x64);
    u8 bp = rd8(pane + 0x47);
    Rect r = { X - w / 2, Y - h / 2, w, h };
    if ((bp & 3) == 1) r.x = X; else if ((bp & 3) == 2) r.x = X - w;
    if (((bp >> 2) & 3) == 1) r.y = Y; else if (((bp >> 2) & 3) == 2) r.y = Y - h;
    return r;
}
static float overlap(Rect a, Rect b) {
    float x0 = a.x > b.x ? a.x : b.x, x1 = a.x + a.w < b.x + b.w ? a.x + a.w : b.x + b.w;
    float y0 = a.y > b.y ? a.y : b.y, y1 = a.y + a.h < b.y + b.h ? a.y + a.h : b.y + b.h;
    return (x1 > x0 && y1 > y0) ? (x1 - x0) * (y1 - y0) : 0;
}
static int pane_ok(u32 pane) { return ok(pane, 0x98) && is_code(rd32(pane)); }
static int is_art(u32 vt) { return vt == 0x006F00ECu || vt == 0x006F0090u || vt == 0x006C6380u; }   // picture, window, text
// Something under this pane is drawn: a visible picture, window or text with alpha (the
// button's own art). Within a few levels; whole subtrees under a hidden pane are not drawn.
// With near: adds up the drawn art's overlap with near in *area (all of it) and returns 0.
// g_art_budget is per button; when it runs out the answer is "drawn" (a button kept, not lost).
static int g_art_budget;
static int drawn_art(u32 pane, int depth, Rect* near, float* area) {
    if (--g_art_budget < 0) { if (area) *area = 1e9f; return 1; }
    if (depth > 5 || !pane_ok(pane) || !(rd8(pane + 0x44) & 1)) return 0;
    // 0.5.1e: art of size 0 draws nothing (run006: the Items page's slide button, N_Btn_00 and its
    // P_Btn_00 both 0x0, was offered at the left edge and in the middle)
    // (0.5.1f: by its size on the screen; run008's slide button has a size but is scaled to 0x0)
    if (is_art(rd32(pane)) && rd8(pane + 0x46) && pane_rect(pane).w > 0.5f && pane_rect(pane).h > 0.5f) {
        if (!near) return 1;
        *area += overlap(*near, pane_rect(pane));
    }
    u32 n = rd32(pane + 0x10), link = rd32(pane + 0x14), head = pane + 0x14;
    for (u32 i = 0; i < n && i < 64 && link && link != head; i++) {
        if (drawn_art(link - 4, depth + 1, near, area)) return 1;
        link = rd(link);
    }
    return 0;
}
// The name after B_ up to its _NN number ("B_BtnScope_00" -> "BtnScope"), lower case.
static void stem(const char* nm, char* out, int cap) {
    int k = 0;
    if (!nm[0] || !nm[1]) { out[0] = 0; return; }
    const char* p = nm + 2;
    for (; *p && k < cap - 1; p++, k++) out[k] = (char)(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p);
    out[k] = 0;
    char* u = strrchr(out, '_');
    if (u && u[1] >= '0' && u[1] <= '9') *u = 0;
}
static int starts_ci(const char* s, const char* pre) {
    for (; *pre; s++, pre++) { char c = *s >= 'A' && *s <= 'Z' ? *s + 32 : *s; if (c != *pre) return 0; }
    return 1;
}
// test17: a touch area counts as a button the player sees only when its art is drawn. The game's
// buttons are a bounding pane (invisible) next to the panes that draw them: B_BtnScope_00 beside
// N_BtnScope_00, B_BtnKinSta_00 beside N_BtnKinsta_00 (hidden until Maiamai), the X and Y item
// buttons' B_Btn_00 beside P_BtnIcon/P_Btn_02/P_Btn_03/N_Btn_00 (all hidden with no item set:
// run028's highlights on empty spots at the right edge). So: siblings named like the button
// (N_, P_, W_ or T_ plus the same name) decide; with none, any drawn art of a sibling that covers
// part of the button does.
// 0.5.1e: a pane named name within a few levels under pane (0 if none).
static u32 find_named(u32 pane, const char* name, int depth) {
    if (depth > 4 || !pane_ok(pane)) return 0;
    char nm[24];
    str_at(pane + 0x80, nm, sizeof nm);
    if (!strcmp(nm, name)) return pane;
    u32 n = rd32(pane + 0x10);
    u32 link = rd32(pane + 0x14);
    u32 head = pane + 0x14;
    for (u32 i = 0; i < n && i < 64 && link && link != head; i++) {
        u32 f = find_named(link - 4, name, depth + 1);
        if (f) return f;
        link = rd(link);
    }
    return 0;
}
// 0.5.1f: if no slot shows its Item_00 while some are empty, every slot is offered again (the slot
// rule is read from empty slots only; a slot holding an item has not been seen in a pane dump yet)
static int g_all_slots, g_slots_empty, g_slots_full, g_in_ybtn;
static int button_drawn(u32 parent, u32 btn, Rect r) {
    char pn[24], st[24];
    g_art_budget = 600;
    {   // 0.5.1e: an Items page slot (L_ItemPanel_NN) is a button only with an item in it: its
        // Item_00 picture is hidden in an empty slot (run006 pane dumps: flags 10 in all 20 empty
        // slots), while the slot's frame is always drawn
        char par[24];
        str_at(parent + 0x80, par, sizeof par);
        if (!strncmp(par, "L_ItemPanel", 11) && !g_all_slots) {
            u32 item = find_named(parent, "Item_00", 0);
            if (item && !(rd8(item + 0x44) & 1)) {
                g_slots_empty++;
                return 0;
            }
            g_slots_full++;
        }
        // 0.5.1f: the Y slot is where an item is put, so it counts whenever the Items screen is up,
        // empty or not
        if (g_in_ybtn) return 1;
    }
    str_at(btn + 0x80, pn, sizeof pn);
    stem(pn, st, sizeof st);
    u32 n = rd32(parent + 0x10), link = rd32(parent + 0x14), head = parent + 0x14;
    int named = 0;
    for (u32 i = 0; i < n && i < 64 && link && link != head; i++, link = rd(link)) {
        u32 sib = link - 4;
        if (sib == btn || !pane_ok(sib)) continue;
        char sn[24];
        str_at(sib + 0x80, sn, sizeof sn);
        if (!sn[0] || sn[1] != '_' || sn[0] == 'B' || !st[0] || !starts_ci(sn + 2, st)) continue;
        named = 1;
        if (drawn_art(sib, 0, 0, 0)) return 1;
    }
    if (named) return 0;
    link = rd32(parent + 0x14);
    for (u32 i = 0; i < n && i < 64 && link && link != head; i++, link = rd(link)) {
        u32 sib = link - 4;
        if (sib == btn || !pane_ok(sib)) continue;
        char sn[24];
        str_at(sib + 0x80, sn, sizeof sn);
        if (sn[0] == 'B' && sn[1] == '_') continue;
        float area = 0;
        drawn_art(sib, 0, &r, &area);
        if (area >= 0.25f * r.w * r.h) return 1;
    }
    return 0;
}
static void walk(const char* lay, u32 pane, u32 parent, int depth) {
    if (depth > 14 || g_nwork >= 64 || --g_budget < 0 || !pane_ok(pane)) return;
    if (!(rd8(pane + 0x44) & 1)) return;   // hidden: and everything under it
    // test16: see-through (its alpha or the alpha it gets from above is 0): the game keeps the Items
    // screen's panel visible but fully transparent while it is closed (cloud run 5 memory: bytes
    // +0x45 and +0x46 are 00 closed, FF open), and run027's highlight landed on those slots
    if (!rd8(pane + 0x45) || !rd8(pane + 0x46)) return;
    if (rd32(pane) == 0x006F01C0u && parent) {   // a bounding pane: a touch area
        Rect r = pane_rect(pane);
        // on the screen: the part inside it (Gear and Items run off the bottom edge)
        float x0 = r.x < 0 ? 0 : r.x, y0 = r.y < 0 ? 0 : r.y;
        float x1 = r.x + r.w > 320 ? 320 : r.x + r.w, y1 = r.y + r.h > 240 ? 240 : r.y + r.h;
        float vw = x1 - x0, vh = y1 - y0;
        // big touch surfaces (the whole map, the pin area) are not buttons: touch only
        if (vw >= 6 && vh >= 6 && r.w <= 200 && r.h <= 150 && vw * vh >= 0.4f * r.w * r.h && button_drawn(parent, pane, r)) {
            UiTarget* t = &g_work[g_nwork];
            t->x = (short)x0; t->y = (short)y0; t->w = (short)vw; t->h = (short)vh;
            int dup = 0;
            for (int k = 0; k < g_nwork; k++) {
                UiTarget* o = &g_work[k];
                int dx = (o->x + o->w / 2) - (t->x + t->w / 2), dy = (o->y + o->h / 2) - (t->y + t->h / 2);
                if (dx < 9 && dx > -9 && dy < 9 && dy > -9) dup = 1;   // the same button twice (a part and its frame)
            }
            if (!dup) {
                snprintf(t->layout, sizeof t->layout, "%s", lay);
                char pn[24];
                str_at(pane + 0x80, pn, sizeof pn);
                memcpy(t->pane, pn, sizeof t->pane);
                g_nwork++;
            }
        }
    }
    char me[24];
    str_at(pane + 0x80, me, sizeof me);
    int was_y = g_in_ybtn;
    if (!strcmp(me, "L_Ybtn_00")) g_in_ybtn = 1;
    u32 n = rd32(pane + 0x10), link = rd32(pane + 0x14), head = pane + 0x14;
    for (u32 i = 0; i < n && i < 128 && link && link != head && g_budget > 0; i++) {
        walk(lay, link - 4, pane, depth + 1);
        link = rd(link);
    }
    g_in_ybtn = was_y;
}

static u32 g_open_frame;   // the ui frame the page opened
static int in_use(int k) {
    u32 c = g_lay[k].calc;
    if (!c) return 0;
    if (g_ui_frame - c <= 3) return 1;
    return g_open_frame && c <= g_open_frame && g_open_frame - c <= 3;
}
// the bottom screen's own layouts (names end in B; Cm_ ones are system bits: HOME, skip), and the
// field map's, which the game names without the B (run027: the map's zoom, Maiamai and world switch)
static int is_map(const char* nm) {
    static const char* k_map[] = {"Gm_FieldMap", "Gm_PinMenuWindow", "Gm_WarpChoices", "Gm_AreaMapArrow", "Gm_Pin", "Gm_PinSticked", "Gm_KMapLight", "Gm_KMapDark"};
    for (unsigned j = 0; j < sizeof k_map / sizeof k_map[0]; j++) if (!strcmp(nm, k_map[j])) return 1;
    return 0;
}
// test18: the map's layouts skip the in-use check only while the field map itself is shown (its
// root pane visible with alpha), so they add nothing when another page is up
static int map_shown(void) {
    for (int k = 0; k < g_nlay; k++) {
        if (strcmp(g_lay[k].name, "Gm_FieldMap")) continue;
        u32 lay = rd(g_lay[k].holder);
        if (lay != g_lay[k].layout || !ok(lay, 0x20)) continue;
        u32 root = rd(lay + 0x10);
        if (ok(root, 0x98) && (rd8(root + 0x44) & 1) && rd8(root + 0x46)) return 1;
    }
    return 0;
}
static int cand(const char* nm) {
    if (is_map(nm)) return 1;
    size_t L = strlen(nm);
    return L >= 2 && nm[L - 1] == 'B' && strncmp(nm, "Cm_", 3);
}
// 0.5.1e: the game's own Items screen is up: Gm_MainSystemItemB's window N_Window_00 is visible
// with alpha (run006 pane dumps: flags 13 alpha 00 00 while closed, flags 03 alpha FF FF while
// open). 0.5.1c asked whether the game calculated the layout lately, but in the lamp tutorial it
// calculated none (run006 at 95 s), so the page went down, the port lifted the pause, and the
// highlight was offered the map's 4 buttons on the Items page instead of the items.
static int g_items_slot = -1;
static int game_items_open(void) {
    g_items_slot = -1;
    for (int k = 0; k < g_nlay; k++) {
        if (strcmp(g_lay[k].name, "Gm_MainSystemItemB")) continue;
        u32 lay = rd(g_lay[k].holder);
        if (lay != g_lay[k].layout || !ok(lay, 0x20) || !is_code(rd32(lay))) continue;
        u32 root = rd(lay + 0x10);
        if (!pane_ok(root) || !(rd8(root + 0x44) & 1) || !rd8(root + 0x46)) continue;
        u32 win = find_named(root, "N_Window_00", 0);
        if (!win || !(rd8(win + 0x44) & 1) || !rd8(win + 0x45) || !rd8(win + 0x46)) continue;
        // 0.5.1g: and flag 0x10 clear. run008: at the start of play, before the game has ever
        // calculated the layout, N_Window_00 is flags 13 with alpha FF FF (closed: 13 alpha 00 00;
        // open, and while an item is got: 03 alpha FF FF)
        if (rd8(win + 0x44) & 0x10) continue;
        g_items_slot = k;
        return 1;
    }
    return 0;
}
// 0.5.1e: something under pane is drawn, with every alpha on the way there above 0.
static int tree_drawn(u32 pane, int depth) {
    if (--g_art_budget < 0) return 0;
    if (depth > 8 || !pane_ok(pane) || !(rd8(pane + 0x44) & 1) || !rd8(pane + 0x45) || !rd8(pane + 0x46)) return 0;
    if (is_art(rd32(pane)) && pane_rect(pane).w > 0.5f && pane_rect(pane).h > 0.5f) return 1;
    u32 n = rd32(pane + 0x10);
    u32 link = rd32(pane + 0x14);
    u32 head = pane + 0x14;
    for (u32 i = 0; i < n && i < 64 && link && link != head; i++) {
        if (tree_drawn(link - 4, depth + 1)) return 1;
        link = rd(link);
    }
    return 0;
}
static u32 g_tmg_flags;   // 0.5.1g: TaskMainGame's pause flags this frame (0: running)
static void want_dump(void);
static void build_targets(void) {
    int items = game_items_open();
    g_nwork = 0;
    g_budget = 6000;   // panes looked at per build, whatever the trees hold
    char skipped[200]; skipped[0] = 0;
    int any_calc = 0;
    int any_used = 0;
    if (items && !g_tmg_flags) {
        // 0.5.1g: the Items panel is up while TaskMainGame runs: an item being got (the item
        // drops into the grid). Nothing on it is a button then, so A goes to the game (run008)
        any_calc = 1;
    } else if (items) {
        // 0.5.1e: with the game's Items screen up it covers the whole bottom screen: its own
        // buttons only, whether the game calculated it lately or not
        u32 lay = rd(g_lay[g_items_slot].holder);
        g_all_slots = 0;
        g_slots_empty = 0;
        g_slots_full = 0;
        walk(g_lay[g_items_slot].name, rd(lay + 0x10), 0, 0);
        if (!g_slots_full && g_slots_empty) {
            g_nwork = 0;
            g_budget = 6000;
            g_all_slots = 1;
            walk(g_lay[g_items_slot].name, rd(lay + 0x10), 0, 0);
            g_all_slots = 0;
        }
        any_calc = 1;
    } else {
        // test17: only layouts the game calculated in the last few frames (Layout::CalculateMtx,
        // 0040430C): one it keeps but is not using has no buttons on screen. In use: calculated
        // in the last 3 frames, or in the 3 frames before the page opened and not since (the
        // port's pause can stop the game calculating the screens under TaskMainGame).
        // 0.5.1c: if the game calculated none this frame, the layouts in use at the last build
        // that found some count; only if there never was one do all count.
        for (int k = 0; k < g_nlay; k++) {
            if (!cand(g_lay[k].name)) continue;
            if (in_use(k)) any_calc = 1;
            if (g_lay[k].used) any_used = 1;
        }
        if (any_calc) {
            for (int k = 0; k < g_nlay; k++) g_lay[k].used = cand(g_lay[k].name) && in_use(k);
        }
        int filter = any_calc || any_used;
        int map_ok = map_shown();
        for (int k = 0; k < g_nlay; k++) {
            const char* nm = g_lay[k].name;
            if (!cand(nm)) continue;
            u32 lay = rd(g_lay[k].holder);
            if (lay != g_lay[k].layout || !ok(lay, 0x20) || !is_code(rd32(lay))) continue;   // gone
            if (!strcmp(nm, "Gm_MainSystemItemB")) continue;   // closed (game_items_open)
            // test18: the map itself counts while it is shown (run029 left it out while the page
            // was up); 0.5.1c: the Gear and Items tabs with it. 0.5.1e: only those two: the
            // other map layouts (pins, the pin menu, the area arrows) must be in use (run006 pane
            // dumps: the 20 Gm_PinSticked never placed, calculated 1089 frames before, still
            // offered B_PinL_00 at 148,83; Gm_PinMenuWindow never calculated offered its
            // B_PinBtnDelete_00)
            int own = !strcmp(nm, "Gm_FieldMap") || !strcmp(nm, "Gm_MainSystemBaseB");
            int used = any_calc ? in_use(k) : g_lay[k].used;
            int keep = !filter || used || (own && map_ok);
            if (!keep) {
                size_t L = strlen(skipped);
                if (L + strlen(nm) + 3 < sizeof skipped) snprintf(skipped + L, sizeof skipped - L, "%s%s", L ? ", " : "", nm);
                continue;
            }
            walk(nm, rd(lay + 0x10), 0, 0);
        }
    }
    mutexLock(&g_lock);
    memcpy(g_tgt, g_work, sizeof g_work);
    g_ntgt = g_nwork;
    mutexUnlock(&g_lock);
    // the receipt: each new set of buttons once it has held for 10 frames (0.5.1e: run006 spent
    // all 80 lines and all 12 pane dumps on the Items page's opening slide)
    static u32 last, seen;
    static int steady;
    u32 h = 2166136261u;
    for (int k = 0; k < g_nwork; k++) h = (h ^ (u32)(g_work[k].x * 7919 + g_work[k].y * 31 + g_work[k].w)) * 16777619u;
    if (h != seen) {
        seen = h;
        steady = 0;
        return;
    }
    if (++steady != 10 || h == last) return;
    last = h;
    static int logged;
    if (logged >= 200) return;
    logged++;
    const char* how = items ? (g_slots_full ? "; the game's Items screen is up" : "; the game's Items screen is up, no slot shows an item: all slots") : any_calc ? "" : any_used ? " (the game calculated no layouts: the last ones in use)" : " (the game calculated no layouts: all checked)";
    msr_receipt("ui: bottom screen buttons (%d)%s%s%s:", g_nwork, how, skipped[0] ? "; layouts not used: " : "", skipped);
    for (int k = 0; k < g_nwork; k++)
        msr_receipt("  %s %s at %d,%d size %dx%d", g_work[k].layout, g_work[k].pane, g_work[k].x, g_work[k].y, g_work[k].w, g_work[k].h);
    want_dump();
}

// 0.5.1d: the bottom screen's layouts pane by pane, into page_NN.txt in the run folder, on its own
// each time the page offers a new set of buttons (0.5.1e: once it has held 10 frames, the first 8
// sets, built in memory and written at once: run006's took 350 ms each), so the next fixes to the
// highlight are made from what the game has, not guesses: every pane's name, kind (vtable),
// visible flag, alphas, base position and place on the screen. (0.5.1c asked for both sticks
// clicked; Alec never clicks them.)
// 0.5.1e: also event_NN.txt (the first 12) at the moments that decide the open problems: the page
// opened by the port, a Gm_Explain tutorial layout starting or stopping, TaskMainGame's flags
// changing with the page down, the page going down with the game's Items screen up. Every layout
// of both screens goes in, so the top screen's "Equip your items." and the like are there too.
static char g_dump_dir[160];
static char g_dump_path[200];
static char g_dump_why[120];
static int g_dump_want, g_dumps, g_events;
void albw_ui_set_dir(const char* dir) {
    snprintf(g_dump_dir, sizeof g_dump_dir, "%s", dir);
}
static void want_dump(void) {
    if (g_dump_want || !g_dump_dir[0] || g_dumps >= 10) return;
    g_dumps++;
    snprintf(g_dump_path, sizeof g_dump_path, "%s/page_%02d.txt", g_dump_dir, g_dumps);
    snprintf(g_dump_why, sizeof g_dump_why, "a new set of page buttons");
    g_dump_want = 1;
}
static void want_event_dump(const char* why) {
    if (g_dump_want || !g_dump_dir[0] || g_events >= 12) return;
    g_events++;
    snprintf(g_dump_path, sizeof g_dump_path, "%s/event_%02d.txt", g_dump_dir, g_events);
    snprintf(g_dump_why, sizeof g_dump_why, "%s", why);
    g_dump_want = 1;
    msr_receipt("ui: event_%02d.txt: %s", g_events, why);
}
static int g_dump_lines;
static char* g_db;
static size_t g_dn, g_dcap;
static void dput(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void dput(const char* fmt, ...) {
    if (!g_db || g_dn + 400 > g_dcap) return;
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(g_db + g_dn, g_dcap - g_dn, fmt, ap);
    va_end(ap);
    if (w > 0) g_dn += (size_t)w < g_dcap - g_dn ? (size_t)w : g_dcap - g_dn - 1;
}
static void dump_pane(u32 pane, int depth) {
    if (depth > 16 || g_dump_lines >= 30000 || !pane_ok(pane)) return;
    g_dump_lines++;
    char nm[24];
    str_at(pane + 0x80, nm, sizeof nm);
    Rect r = pane_rect(pane);
    u32 vt = rd32(pane);
    const char* kind = vt == 0x006F01C0u ? "bounding" : vt == 0x006F00ECu ? "picture" : vt == 0x006F0090u ? "window" : vt == 0x006C6380u ? "text" : "other";
    dput("%*s%s %s vt %08X flags %02X alpha %02X %02X base %02X at %.0f,%.0f size %.0fx%.0f\n",
         depth * 2, "", nm[0] ? nm : "(no name)", kind, vt, rd8(pane + 0x44), rd8(pane + 0x45), rd8(pane + 0x46),
         rd8(pane + 0x47), r.x, r.y, r.w, r.h);
    u32 n = rd32(pane + 0x10);
    u32 link = rd32(pane + 0x14);
    u32 head = pane + 0x14;
    for (u32 i = 0; i < n && i < 256 && link && link != head; i++) {
        dump_pane(link - 4, depth + 1);
        link = rd(link);
    }
}
static Thread g_dw;
static Mutex g_dw_m;
static CondVar g_dw_c;
static int g_dw_started;
static char* g_dw_buf;
static size_t g_dw_n;
static int g_dw_panes;
static char g_dw_path[200];
static void dump_writer(void* arg) {
    (void)arg;
    for (;;) {
        mutexLock(&g_dw_m);
        while (!g_dw_buf) condvarWait(&g_dw_c, &g_dw_m);
        char* b = g_dw_buf;
        size_t n = g_dw_n;
        int panes = g_dw_panes;
        char path[200];
        snprintf(path, sizeof path, "%s", g_dw_path);
        mutexUnlock(&g_dw_m);
        FILE* f = fopen(path, "wb");
        if (f) {
            fwrite(b, 1, n, f);
            fclose(f);
            msr_receipt("ui: layouts written to %s (%d panes)", path, panes);
        } else msr_receipt("ui: could not write %s", path);
        free(b);
        mutexLock(&g_dw_m);
        g_dw_buf = 0;
        mutexUnlock(&g_dw_m);
    }
}
static int dump_hand_off(char* buf, size_t n, const char* path, int panes) {
    if (!g_dw_started) {
        mutexInit(&g_dw_m);
        condvarInit(&g_dw_c);
        if (R_FAILED(threadCreate(&g_dw, dump_writer, NULL, NULL, 0x8000, 0x3B, -2)) || R_FAILED(threadStart(&g_dw))) return 0;
        g_dw_started = 1;
    }
    mutexLock(&g_dw_m);
    if (g_dw_buf) {
        mutexUnlock(&g_dw_m);
        return 0;
    }
    g_dw_buf = buf;
    g_dw_n = n;
    g_dw_panes = panes;
    snprintf(g_dw_path, sizeof g_dw_path, "%s", path);
    condvarWakeOne(&g_dw_c);
    mutexUnlock(&g_dw_m);
    return 1;
}
static void write_dump(void) {
    g_dcap = 3u << 20;
    g_db = (char*)malloc(g_dcap);
    if (!g_db) return;
    g_dn = 0;
    g_dump_lines = 0;
    dput("albw-nx layouts at ui frame %u: %s (game's Items screen %s, field map shown %s, page %s)\n",
         g_ui_frame, g_dump_why, game_items_open() ? "up" : "not up", map_shown() ? "yes" : "no", g_page ? "up" : "down");
    dput("\nbuttons the highlight offers now (%d):\n", g_ntgt);
    for (int k = 0; k < g_ntgt; k++)
        dput("  %s %s at %d,%d size %dx%d\n", g_tgt[k].layout, g_tgt[k].pane, g_tgt[k].x, g_tgt[k].y, g_tgt[k].w, g_tgt[k].h);
    for (int k = 0; k < g_nlay; k++) {
        u32 lay = rd(g_lay[k].holder);
        int current = lay == g_lay[k].layout && ok(lay, 0x20) && is_code(rd32(lay));
        char when[40];
        if (g_lay[k].calc) snprintf(when, sizeof when, "calculated %u frames ago", g_ui_frame - g_lay[k].calc);
        else snprintf(when, sizeof when, "never calculated");
        dput("\nlayout %s (slot %d): %s, %s, %s, in use %d, last used %d\n",
             g_lay[k].name, k, cand(g_lay[k].name) ? "bottom screen" : "not bottom screen", current ? "current" : "gone",
             when, in_use(k), g_lay[k].used);
        if (current) dump_pane(rd(lay + 0x10), 1);
    }
    // 0.5.1g: written by a thread of its own, not the game's (run008: 44 to 70 ms hitches when
    // these were written at the start of play)
    if (!dump_hand_off(g_db, g_dn, g_dump_path, g_dump_lines)) {
        msr_receipt("ui: %s not written: the last one is still being written", g_dump_path);
        free(g_db);
    }
    g_db = 0;
}

// 0.5.1e: the game wants the bottom screen and the page is down. (1) its Items screen has been up
// for half a second (the lamp tutorial: "Equip your items." on the top screen and nothing to do
// there, run005 and run006); (2) a bottom screen tutorial layout (Gm_Explain...B) starts drawing.
// The main thread opens the page (port_menu.c albw_ui_page_wanted).
static char g_want[96];
static volatile int g_want_set;
static volatile int g_port_opened;
static volatile int g_by_port;   // 0.5.1f: the page that just went up was the port's
static u32 g_port_wrote = 0xFFFFFFFFu;
static int g_handed;   // 0.5.1g: the port left its pause to the game (see the watchdog in the tick)   // the flags value the port wrote this frame (seen next frame)
static void want_page(const char* why) {
    if (g_want_set) return;
    snprintf(g_want, sizeof g_want, "%s", why);
    __atomic_store_n(&g_want_set, 1, __ATOMIC_RELEASE);
}
int albw_ui_page_wanted(char* why, int cap) {
    if (!__atomic_load_n(&g_want_set, __ATOMIC_ACQUIRE)) return 0;
    snprintf(why, cap, "%s", g_want);
    __atomic_store_n(&g_want_set, 0, __ATOMIC_RELEASE);
    return 1;
}
static void watch_bottom_wants(int items) {
    static int items_frames;
    if (!g_page && items) items_frames++;
    else items_frames = 0;
    // 0.5.1f: not any more. run008: the panel is drawn with alpha at the start of play (14 s) and
    // while an item is got (the item drops into the grid), so the page went up, the port paused
    // TaskMainGame and the lamp's "got" sequence stopped for good
    (void)items_frames;
    static int logged;
    for (int k = 0; k < g_nlay; k++) {
        const char* nm = g_lay[k].name;
        size_t L = strlen(nm);
        if (strncmp(nm, "Gm_Explain", 10) || L < 2 || nm[L - 1] != 'B') continue;
        u32 lay = rd(g_lay[k].holder);
        int shown = 0;
        if (lay == g_lay[k].layout && ok(lay, 0x20) && is_code(rd32(lay))) {
            g_art_budget = 2000;
            shown = tree_drawn(rd(lay + 0x10), 0);
        }
        if (shown == g_lay[k].shown) continue;
        g_lay[k].shown = (u8)shown;
        if (logged < 60) {
            logged++;
            msr_receipt("ui: %s %s drawing (calculated %s%u frames ago)", nm, shown ? "started" : "stopped",
                        g_lay[k].calc ? "" : "never, ", g_lay[k].calc ? g_ui_frame - g_lay[k].calc : 0);
        }
        {
            char ev[120];
            snprintf(ev, sizeof ev, "%s %s drawing", nm, shown ? "started" : "stopped");
            want_event_dump(ev);
        }
        // 0.5.1g: only while the game itself has TaskMainGame paused, so the page never comes up
        // over live play
        if (shown && !g_page && g_tmg_flags && !g_paused_by_us) {
            char why[96];
            snprintf(why, sizeof why, "the game's bottom screen tutorial (%s)", nm);
            want_page(why);
        }
    }
}

// Once per 3DS frame, on the game's side (between its threads).
void albw_ui_tick(void) {
    g_ui_frame++;
    if (g_fn_window_left && !--g_fn_window_left) msr_prof_on = 0;   // test20: the first-call window is over
    if (g_burst_until && g_ui_frame >= g_burst_until) {   // test18: the area change boost is over
        void port_menu_cpu_burst(int on);
        port_menu_cpu_burst(0);
        g_burst_until = 0;
    }
    {   // test17: the frame the bottom screen page opened (in_use)
        static int was;
        if (g_page && !was) g_open_frame = g_ui_frame;
        was = g_page;
    }
    {   // test16: each task's name once it has one (what the game sets up when you enter an area)
        static int logged;
        for (int k = 0; k < g_ntask && logged < 400; k++) {
            if (g_task_named[k] || g_task_gen[k] != g_title_gen) continue;   // set up before the last title screen: may be gone
            char nm[32];
            str_at(rd(g_task[k] + 0x28), nm, sizeof nm);
            if (!nm[0]) continue;
            g_task_named[k] = 1;
            logged++;
            msr_receipt("ui: the game set up task %s", nm);
        }
    }
    u32 t = find_main_task();
    int was = g_gameplay;
    g_gameplay = t != 0;
    if (g_gameplay != was) msr_receipt("ui: play %s (TaskMainGame %s)", g_gameplay ? "started" : "ended", g_gameplay ? "found" : "gone");
    u32 node = t + 0x6C;
    if (t && !ok(node + 0x44, 4)) t = 0;
    {   // 0.5.1e: every change of TaskMainGame's pause flags (the game's own menus set them too)
        static u32 last_f;
        static int logged;
        u32 f = t ? rd32(node + 0x44) : 0;
        if (t && f != last_f && logged < 100) {
            logged++;
            int ours = f == g_port_wrote;
            msr_receipt("ui: TaskMainGame flags %u to %u (page %s, by %s)", last_f, f, g_page ? "up" : "down", ours ? "the port" : "the game");
            if (!g_page && !ours) {
                char ev[80];
                snprintf(ev, sizeof ev, "TaskMainGame flags %u to %u with the page down", last_f, f);
                want_event_dump(ev);
            }
        }
        last_f = f;
        g_port_wrote = 0xFFFFFFFFu;
    }
    g_tmg_flags = t ? rd32(node + 0x44) : 0;
    int items_now = t && game_items_open();
    if (t) watch_bottom_wants(items_now);
    {   // 0.5.1g: a pause left to the game (the page went down with its Items screen up) that the
        // game does not clear: once its Items screen has been gone for a second with the page down
        // and TaskMainGame still paused, the port clears it, so play can never stay stopped
        static int gone;
        if (g_handed && !g_page && !items_now && t && g_tmg_flags) {
            if (++gone == 60) {
                wr32(node + 0x44, 0);
                g_port_wrote = 0;
                g_handed = 0;
                msr_receipt("ui: the game's Items screen closed but TaskMainGame stayed paused (flags %u): the port resumed it", g_tmg_flags);
            }
        } else {
            gone = 0;
            if (!g_tmg_flags || g_page) g_handed = 0;
        }
    }
    // 0.5.1f: the port pauses TaskMainGame only for a page the player opened while the game's own
    // Items screen is not up: a page the port opened, or one opened while the game runs its own
    // bottom screen (an item being got), leaves the game running (run008)
    static int was_page, no_pause;
    if (g_page && !was_page) {
        no_pause = g_by_port || items_now;
        if (no_pause) msr_receipt("ui: page up without pausing the game (%s)", g_by_port ? "the port opened it" : "the game's Items screen is up");
        g_by_port = 0;
    }
    was_page = g_page;
    int want = t && g_page && g_pause_mode && !no_pause;
    if (want) {
        u32 f = rd32(node + 0x44);
        u32 set = g_pause_mode == 2 ? 3 : 1;
        if (f == 0 || (g_paused_by_us && (f == 1 || f == 3) && f != set && f == g_last_set)) {   // never over the game's own flags; again after the game cleared them (its menu closed); a new pause mode at once
            wr32(node + 0x44, set);
            g_port_wrote = set;
            g_last_set = set;
            if (!g_paused_by_us) msr_receipt("ui: paused the game's TaskMainGame (flags %u)", set);
            g_paused_by_us = 1;
        }
    } else if (g_paused_by_us) {
        // 0.5.1c: the game pauses TaskMainGame the same way (flags 3) for its own Items and Gear
        // screens, so the flags cannot tell whose pause it is. run005: the page went down while the
        // game's Items screen (its lamp tutorial) was up, the port cleared the flags, and the world
        // ran under the game's still menu picture (Link heard moving, the top screen frozen on
        // "Equip your items."). Now, with the game's Items screen up, the pause is left to the game,
        // which clears it when its screen closes.
        u32 f = t ? rd32(node + 0x44) : 0;
        if (items_now) {
            g_handed = 1;
            msr_receipt("ui: the page went down with the game's Items screen up: TaskMainGame left paused for the game (flags %u)", f);
            want_event_dump("the page went down with the game's Items screen up");
        } else {
            if (t && (f == 1 || f == 3)) {
                wr32(node + 0x44, 0);
                g_port_wrote = 0;
            }
            msr_receipt("ui: resumed the game's TaskMainGame (flags were %u)", f);
        }
        g_paused_by_us = 0;
    }
    if (g_page) build_targets();
    if (g_port_opened) {
        g_port_opened = 0;
        want_event_dump("the port opened the page");
    }
    if (g_dump_want) {
        write_dump();
        g_dump_want = 0;
    }
}

int albw_ui_gameplay(void) { return g_gameplay; }
void albw_ui_set_page(int open) {
    g_page = open;
    if (open) __atomic_store_n(&g_want_set, 0, __ATOMIC_RELEASE);   // 0.5.1e: a request made before the page went up is spent
}
// 0.5.1e: the port opened the page itself (port_menu.c): a dump of that moment.
void albw_ui_page_opened_by_port(void) {
    g_port_opened = 1;
    g_by_port = 1;
}
void albw_ui_set_pause_mode(int mode) { g_pause_mode = mode; }
int albw_ui_targets(UiTarget* out, int max) {
    mutexLock(&g_lock);
    int n = g_ntgt < max ? g_ntgt : max;
    memcpy(out, g_tgt, n * sizeof *out);
    mutexUnlock(&g_lock);
    return n;
}
