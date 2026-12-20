// MSR-nx: the PICA200 renderer on the Switch GPU (deko3d).
//
// The game's command lists are read by pica_cmd.c as everywhere; each draw comes here instead of
// the CPU reference renderer. Vertices are fetched on the CPU into a buffer; the game's vertex
// programs are translated to GLSL (vsgen.c, the shader pack), with an interpreter shader
// (pica_vsh.glsl) only as the fallback; the fragment pipeline (textures, lighting, combiners, alpha
// test, PICA depth) runs in shaders specialized per configuration (fs_straight.c, the shader pack),
// with the general pica_fsh.glsl as the fallback while one compiles. Fixed-function
// state (blending, depth, stencil, culling, viewport, scissor) maps to deko3d state.
//
// The 3DS's VRAM (6 MiB at 0x1F000000) lives in Switch GPU memory, and the GX operations on it
// (fills, display transfers, texture copies) run there as compute shaders (vram_ops.inc), so the
// game's pictures never leave the GPU: render targets are images stored to and loaded from that
// copy of VRAM, textures in VRAM are decoded from it, and the screens are converted from it. The
// CPU's copy of VRAM (g_mem) is brought up to date only when the CPU side reads it. Render targets
// and textures outside VRAM keep the older CPU path (readback to and upload from guest memory).
#include <deko3d.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <switch.h>
#include "msr_log.h"
#include "pica.h"
#include "vsgen.h"
#include "fs_straight.h"
#include "dk_shaders.h"   // generated at build time from the .glsl files (uam)
#include "texpack.h"

#define DYN_SIZE (32u << 20)
#define IMG_SIZE (128u << 20)
#define CMD_SIZE (16u << 20)
#define CMD_CHUNK (256u << 10)
#define CMD_CHUNKS (CMD_SIZE / CMD_CHUNK)
#define DYN_SEGS 4u
#define DYN_SEG (DYN_SIZE / DYN_SEGS)
#define SURF_REGION (64u << 20)
#define VS_UBO_SIZE 0xA00u
#define FS_UBO_SIZE 0x600u
#define FSC_UBO_OFF 0x1200u                  // FragmentConsts (fs_straight.h), after the compute slots
#define FSC_UBO_SIZE (FSC_N * 16u)

static DkDevice g_dev;
static DkQueue g_q;
static Mutex* g_qlock;
static DkMemBlock g_code, g_dyn, g_img, g_cmdmem, g_ubo;
// Readbacks land in CPU-cached memory: reading the uncached dynamic area cost about 2 ms per
// 240x400 picture on test 4. The CPU's cache lines for it are invalidated before each read.
#define RB_SIZE (2u << 20)
static DkMemBlock g_rb;
static u8* g_rb_cpu;
static DkGpuAddr g_rb_gpu;
static DkCmdBuf g_cmd;
static DkShader g_vsh, g_fsh, g_test_vsh;
static unsigned g_img_epoch;   // test14: moves whenever an image is set up (kept descriptors go)
// 0.5.1o: the hazard checker (see hz_access) learns each image's memory here
static void hz_init(const DkImage* img, DkMemBlock mem, u32 off, u32 size);
#define IMG_INIT(img, lay, mem, off) (g_img_epoch++, led_add(LED_IMG_INIT, 1), \
    hz_init((img), (mem), (off), (u32)dkImageLayoutGetSize(lay)), dkImageInitialize((img), (lay), (mem), (off)))
// 0.5.1o: the hazard checker sees every wait the renderer records. A full barrier or the GPU
// going idle ends a stretch with no wait; binding a descriptor set is counted on its own, since
// Shared binds its set once a list where Per draw binds one every draw (see hz_access).
static void hz_barrier(DkCmdBuf c, DkBarrier m, uint32_t inv);
static void hz_bind_set(DkCmdBuf c);
static void hz_idle(void);
// 0.5.1p: VRAM jobs put their descriptors in the shared set, as MSR-nx does (see kernel_ex)
static void desc_reserve(u32 n);
static u32 desc_img_put(const DkImageDescriptor* d);
static int desc_smp_get(const DkSamplerDescriptor* d);
enum { HZ_DRAW, HZ_CLEAR, HZ_COPY, HZ_JOB };
static void hz_access(const DkImage* img, int write, int kind, u32 tgt, u32 dn, u64 key);
static unsigned g_hz_draw_n;   // draws this frame
// 0.5.1p: the draw probe (see probe_draw)
static volatile int g_probe_on;
static DkShader g_fsh_probe;
static unsigned g_probe_pic;   // the probe's picture number
static DkGpuAddr g_program_addr;   // the vertex program copy in the dynamic area (declared here for the probe)
static DkFence g_last_fence;   // the fence after the last submit (declared here for the probe)
enum { PEV_READ, PEV_WRITE, PEV_BARRIER, PEV_BIND, PEV_IDLE, PEV_SUBMIT, PEV_PRESENT, PEV_PIC, PEV_DRAW };
static void probe_event(u16 type, u16 sub, const void* a, u32 x);
#define dkCmdBufBarrier(c, m, i) hz_barrier((c), (m), (i))
#define dkCmdBufBindImageDescriptorSet(c, a, n) (hz_bind_set(c), (dkCmdBufBindImageDescriptorSet)((c), (a), (n)))
#define dkQueueWaitIdle(q) (hz_idle(), (dkQueueWaitIdle)(q))
static void xc_clear(void);   // test14: kept structure translations go
static volatile unsigned g_force_version;
static unsigned g_fs_near;   // draws on a close match while their shader compiled (per report)
static unsigned g_fs_hits, g_fs_misses, g_ez_draws, g_fs_waits;
static u8* g_dyn_cpu;
static DkGpuAddr g_dyn_gpu;
static u32 g_dyn_pos, g_img_pos, g_tex_pos = SURF_REGION;
static unsigned g_draws_since_flush;

// ---- 0.5.1u: the comparison check (recording side; the replays are after the A/B code) -----------
// "Shared: wait" (a full wait before every Shared draw, no cache clears) ended the flicker, and
// deko3d's DkBarrier_Full clears no cache (source/maxwell/gpu_base.cpp), so some draw needs a wait
// before it that it does not get. To find it without changing how the picture runs: one picture is
// recorded with each draw starting its own command list (CHK_ entries), after a copy of all GPU
// picture memory is saved. After the picture the GPU replays the same lists from that copy, once
// with a full wait before every draw (the reference) and with waits left out of a growing stretch,
// to find the first draw that needs one, then which lighter wait is enough there. Automatic with
// Texture bindings on Shared (see chk_latch).
#define CHK_MAX 4096
#define CHK_ACC 8
typedef struct {
    DkCmdList list;
    int draw;             // the draw (number in the picture) whose commands start this entry; -1 none
    u8 flush_after;       // the original submitted and flushed after this entry
    u8 nacc, clear;
    u16 bars[5];          // barriers recorded in it, by DkBarrier (0.5.1z: u16, the all-waits test records many)
    u32 tgt, tw, th, dtgt, verts;
    u8 scaled, tex_on, cat;   // cat: CAT_ bit of the draw (0.5.1v)
    u64 key;
    const DkImage* acc_img[CHK_ACC];
    u8 acc_kind[CHK_ACC], acc_w[CHK_ACC];
} ChkEnt;
static ChkEnt* g_chk_ent;       // CHK_MAX, allocated when the first check starts
static int g_chk_rec;           // recording a picture
static int g_chk_bad;           // the recording can't be replayed (reason in g_chk_why)
static const char* g_chk_why;
static u32 g_chk_n, g_chk_draws, g_chk_chunks, g_chk_dyn_moves, g_chk_desc_moves;
static void chk_access(const DkImage* img, int write, int kind) {
    if (!g_chk_rec || !g_chk_n) return;
    ChkEnt* e = &g_chk_ent[g_chk_n - 1];
    for (int k = 0; k < e->nacc; k++) if (e->acc_img[k] == img && e->acc_w[k] == write) return;
    if (e->nacc < CHK_ACC) { e->acc_img[e->nacc] = img; e->acc_kind[e->nacc] = (u8)kind; e->acc_w[e->nacc] = (u8)write; e->nacc++; }
}
static void chk_split(int is_draw);   // a new entry (the next draw's commands start a new list)
static void chk_submit(int wait);      // from flush_body: the recorded entries go to the queue
static void chk_latch(void);           // from dk_latch (top screen): starts or ends a recording
// 0.5.1v: draws in three kinds, from run025 (the draws the check named were mostly UI and text, and
// Alec sees the flicker only on UI and text, never on models): UI and text (lighting off, every
// texture from main memory, or none), layer passes (a texture that is a render target, a snapshot of
// one or a large screen picture: the glow and copy passes the top screen is built with), and the
// rest (models). draw_cat is after the large screen pictures' code.
#define CAT_UI 1
#define CAT_LAYER 2
#define CAT_OTHER 4
static int draw_cat(DkImage* const tex[3], u32 on, int lit);
static unsigned g_cat_n[3];   // draws per kind, per report
// The waits the check tries (CW_) and the fix uses. The table is here for dk_draw.
enum { CW_NONE, CW_REF, CW_FULL, CW_PRIM, CW_FRAG, CW_PRIM_DESC, CW_NOWAIT_CLEAR, CW_FRAG_DESC, CW_KINDS };
static const u8 k_cw_mode[CW_KINDS] = {0, DkBarrier_Full, DkBarrier_Full, DkBarrier_Primitives, DkBarrier_Fragments, DkBarrier_Primitives, DkBarrier_None, DkBarrier_Fragments};
static const u32 k_cw_inv[CW_KINDS] = {0, DkInvalidateFlags_Image | DkInvalidateFlags_Shader | DkInvalidateFlags_Descriptors, 0, 0, DkInvalidateFlags_Image,
                                       DkInvalidateFlags_Descriptors, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors};
// 0.5.1v: the fix the check chose (chk_choose): this wait before every Shared draw of these kinds
static int g_fix_set, g_fix_w;
static void chk_fix_text(char* out, size_t n);
static unsigned g_fix_waits;   // per report
// 0.5.1w: gaps between top-screen pictures (per report): all, over 20 ms (a frame late), over 36 ms
static unsigned g_gap_n, g_gap_late, g_gap_late2, g_gap_skip;
static void rot_picture(u64 gap);   // the rotation of fixes (after the check)
// 0.5.1w: the two cheap fixes the rotation tries under Shared (run026: a Primitives wait before every
// UI and text draw ended the flicker but stuttered worse than Per draw; a Fragments wait did not end
// it, so the clash is likely before the pixel stage: the values each draw pushes into the one shared
// uniform block, a guess)
static int g_first_ui;    // fix 2: a Primitives wait before a UI or text draw that follows another kind
static int g_fresh_ubo;   // fix 3: each draw's (and VRAM job's) uniform values in fresh ring memory, no waits
// 0.5.1x: "Dekopon rules" under Shared, the order Dekopon's deko3d renderer gives its work
// (github.com/PalindromicBreadLoaf/Dekopon, dk_rasterizer.cpp and dk_texture_runtime.cpp, read Dec 2026;
// information only, no code taken): a Primitives wait before a copy when draws may still be running,
// a 3D no-op command after each copy, the descriptor caches refreshed whenever new descriptors were
// written, and a Fragments wait before a draw that samples its own render target. These come on top
// of the waits already here (0.5.1l, 0.5.1n, 0.5.1u). Theory: one of them is what our Shared lacks.
static int g_dk_rules;
static int g_render_pending;   // a draw recorded since the last Full or Primitives wait
static unsigned g_dkr_prim, g_dkr_nop, g_dkr_desc, g_dkr_fb;   // per report
static void xfer_pre(void);
static void xfer_post(void);
// 0.5.1y: the suspect test. Each check records its picture with one suspect changed (g_sv, only while
// recording) and replays it against the full-wait reference: a change that makes every replay right
// while the unchanged pictures keep differing names the cause; one that still differs is ruled out.
// The rows are the numbered suspects in docs/handoff.md.
// 0.5.2a: run031 named flat UI (no textures on UI and text draws) as the cause: 0 of 24 replays wrong,
// controls 13 of 18. Two tests split what in a UI draw's texture read goes wrong: SV_TEXCONST (UI draws
// read one stand-in texture nothing writes, through the usual slots: right means the textures' contents,
// row #10; still wrong means how the draw finds its texture, row #17) and SV_OWNSLOT (each UI texture
// keeps one fixed slot instead of a new one every draw: the candidate fix for #17).
enum { SV_NONE, SV_CTRL, SV_REBIND, SV_NODEPTH, SV_FLAT, SV_LUT, SV_WAITS, SV_NATIVE, SV_TEXCONST, SV_OWNSLOT, SV_KINDS };
static int g_sv;   // the change for the picture being recorded (and its check), 0 none
#define SV(v) (g_chk_rec && g_sv == (v))
static unsigned g_sv_ui_n, g_sv_ui_depth, g_sv_ui_dwrite, g_sv_ui_stencil, g_sv_ui_flat, g_sv_ui_nodepth, g_sv_lut_swaps;
static DkDepthStencilState g_last_dss;   // what the GPU has bound now (a kept draw state binds nothing)
static int g_dss_have;
static DkImage g_lut_stand;   // SV_LUT: an image of the light tables' size that nothing ever writes
static DkImage g_tex_stand;   // 0.5.2a SV_TEXCONST: an 8x8 RGBA8 texture that nothing ever writes
static unsigned g_sv_texc_n, g_sv_own_n, g_sv_own_new;   // 0.5.2a: UI units given the stand-in; UI draws on own slots, own slots written
static void chk_ui_writes(void);   // 0.5.2a
// the suspect test's plan, names and state (driven by rot_picture, at the end of this file)
#define SW_GAP_NS 12000000000ull
#define SW_SCALE_SETTLE_NS 5000000000ull
// 0.5.1z: run030 ruled out depth and stencil (check 3) and the light tables (check 5), and the GPU
// faulted (deko3d error 2359-0001) as test 6 "all waits" began. So: four rounds of control, draw
// settings and flat UI, three controls at native size, and the all-waits checks last of all, so a
// crash there costs no other result.
// 0.5.2a: run031 ruled out draw settings, native size and (on one usable check) all waits; flat UI
// came out right every time. Now four rounds of control, fixed texture and own slots.
static const u8 k_sw_plan[] = {SV_CTRL, SV_TEXCONST, SV_OWNSLOT,
                               SV_CTRL, SV_TEXCONST, SV_OWNSLOT,
                               SV_CTRL, SV_TEXCONST, SV_OWNSLOT,
                               SV_CTRL, SV_TEXCONST, SV_OWNSLOT};
#define SW_N ((int)sizeof k_sw_plan)
static const char* const k_sv_short[SV_KINDS] = {"none", "control", "draw settings", "no depth/stencil", "flat UI", "light tables", "all waits", "native size",
    "fixed texture", "own slots"};
static const char* const k_sv_long[SV_KINDS] = {"none", "nothing changed (control)", "every draw setting derived and bound again on every draw",
    "depth and stencil off for UI and text draws", "UI and text drawn in flat color, no texture", "unlit draws given a stand-in for the light tables",
    "the waits around VRAM jobs, uploads and clears always issued", "native size, nothing changed",
    "UI and text draws read one stand-in texture that nothing writes, through the usual slots", "each UI and text texture kept in one fixed slot"};
static const char* const k_sv_rows[SV_KINDS] = {"", "baseline", "#16 #18 #19", "#14 #15", "#10 #13 #17", "#13", "#11 #12", "#24", "#10 or #17", "#17 (fix)"};
static int g_sw_i, g_sw_wait_check, g_sw_scale0;
static int g_sw_res[SW_N];   // differing replays of each check, -1 no usable result
static int g_sw_scr[SW_N];   // 0.5.1z: of those, replays where a colour render target (or its VRAM copy) differed
static u64 g_sw_first_ns, g_sw_next_ns, g_sw_done_ns;
static volatile unsigned g_rot_label_ver;
static unsigned g_sw_saved;   // suspect kinds whose pictures were saved
static int g_prev_cat;
static int g_rot_state;   // 0 not started, 1 running, 2 done
static int g_chk_req;     // the rotation asks for a check at the next top-screen picture
static void rot_check_result(int hits, int scr);
// 0.5.1u: barriers per picture, by kind, for the receipt
static unsigned g_bar_n[5], g_light_frag, g_light_full, g_rep_pics, g_rep_desc_img;

// ---- memory -------------------------------------------------------------------------------------

static void flush(int wait);
static u64 g_qlock_wait_max_ns;   // switch-test5: the longest wait for the queue lock in flush() per report
u64 dkr_qlock_stat(void) { u64 v = g_qlock_wait_max_ns; g_qlock_wait_max_ns = 0; return v; }
static const DkShader* vs_select(void);
static const DkShader* fs_select(int* ez);
static void fs_compile_poll(void);   // 0.5.1f: also from every draw
static volatile unsigned g_jobs_live;

// The dynamic area (vertex data, uploads, descriptors) is used as four segments in turn. When one
// fills up, what was recorded so far is submitted with a fence, and the next segment is used once
// the GPU has finished with it (normally long ago). Test 6b crashed when nothing ever freed memory.
static u32 g_dyn_seg;
static void dyn_next_segment(void);
// ---- 0.5.1q: the overwrite guard ------------------------------------------------------------------
// run021: the flicker never happened while the draw probe ran (it makes the CPU wait for the GPU at
// every picture) and came back the moment it stopped. So: does the CPU write, for a new picture,
// memory that an earlier picture still being drawn on the GPU reads? Every CPU write into GPU memory
// goes through the dynamic ring (dyn_alloc: vertex and index bytes, the vertex program copy, upload
// staging, light tables, Per draw descriptors) or the shared descriptor slots (desc_img_put). Each
// picture (screen latch to screen latch) keeps the span of ring and slot positions it wrote, counted
// on without wrapping, and its fence. A new write that lands on the ring or slot addresses of a
// picture whose fence has not passed is logged with what was written (size, alignment, the caller's
// address for the .elf) and which picture still needed it. Always on; costs a compare per write.
#define GUARD_PICS 128   // spans in flight (a span is the work of one submit)
typedef struct { u64 d0, d1, s0, s1; DkFence fence; int live; unsigned no, pic; } GuardPic;
static GuardPic g_gp[GUARD_PICS];
static unsigned g_gp_no;                 // the picture being recorded
static u64 g_dyn_cycle, g_desc_cycle;    // ring wraps so far
static u64 g_gp_d0, g_gp_s0;             // where the picture being recorded started
static unsigned g_guard_hits[2], g_guard_logged, g_guard_pics_checked, g_guard_dropped, g_guard_latches;
static unsigned g_chunk_guard_hits;   // 0.5.1r: command memory (cmd_add_chunk)
static u64 g_gp_s1_now(void);   // the slot position counted without wrapping (after the slot code)
static int guard_pending(GuardPic* g) {
    if (!g->live) return 0;
    if (dkFenceWait(&g->fence, 0) == DkResult_Success) { g->live = 0; return 0; }
    return 1;
}
// A write of [w0, w1) in ring positions counted without wrapping; ring bytes or slots in size. Spans
// end at each submit (flush), not at each picture: what a span wrote is read only by that submit's
// work (the kept vertex program copy can be read later, which can only hide a hit, not invent one).
static void guard_write(int which, u64 w0, u64 w1, u64 ring, u32 size, u32 align, void* caller) {
    if (w1 <= ring) return;
    u64 o0 = w0 >= ring ? w0 - ring : 0, o1 = w1 - ring;   // the positions this write lands on, one ring back
    for (int k = 0; k < GUARD_PICS; k++) {
        GuardPic* g = &g_gp[k];
        if (!g->live) continue;
        u64 a = which ? g->s0 : g->d0, b = which ? g->s1 : g->d1;
        if (a >= o1 || o0 >= b) continue;
        if (!guard_pending(g)) continue;
        g_guard_hits[which]++;
        if (g_guard_logged < 40) {
            g_guard_logged++;
            msr_receipt("guard: OVERWRITE: %s write of %u bytes (alignment %u, from %p) in submit %u (picture %u) lands on %s of submit %u (picture %u), which the GPU has not finished",
                        which ? "descriptor slot" : "dynamic ring", size, align, caller, g_gp_no, g_guard_latches, which ? "a slot" : "ring bytes", g->no, g->pic);
        }
    }
    {   // the picture being recorded wrapping onto its own start
        u64 a = which ? g_gp_s0 : g_gp_d0;
        if (o1 > a && g_guard_logged < 40) {
            g_guard_hits[which]++;
            g_guard_logged++;
            msr_receipt("guard: OVERWRITE: submit %u is larger than the %s and wrapped onto its own start", g_gp_no, which ? "descriptor slots" : "dynamic ring");
        }
    }
}
// At each submit, after its fence is signalled: the span just submitted is in flight with that fence.
static void guard_picture_end(const DkFence* last) {
    GuardPic* g = &g_gp[g_gp_no % GUARD_PICS];
    if (g->live && guard_pending(g)) g_guard_dropped++;   // still in flight 128 submits later: no longer tracked
    g->d0 = g_gp_d0;
    g->d1 = g_dyn_cycle * DYN_SIZE + g_dyn_pos;
    g->s0 = g_gp_s0;
    g->s1 = g_gp_s1_now();
    g->fence = *last;
    g->live = 1;
    g->no = g_gp_no;
    g->pic = g_guard_latches;
    g_gp_no++;
    g_guard_pics_checked++;
    g_gp_d0 = g->d1;
    g_gp_s0 = g->s1;
}
static u32 dyn_alloc(u32 size, u32 align) {
    u32 p = (g_dyn_pos + align - 1) & ~(align - 1);
    if (p + size > (g_dyn_seg + 1) * DYN_SEG) {
        dyn_next_segment();
        p = (g_dyn_pos + align - 1) & ~(align - 1);
    }
    g_dyn_pos = p + size;
    guard_write(0, g_dyn_cycle * DYN_SIZE + p, g_dyn_cycle * DYN_SIZE + p + size, DYN_SIZE, size, align, __builtin_return_address(0));   // 0.5.1q
    return p;
}
// Room for need bytes in the current segment (a draw keeps all its data together).
static void dyn_reserve(u32 need) {
    if (((g_dyn_pos + 255) & ~255u) + need > (g_dyn_seg + 1) * DYN_SEG) dyn_next_segment();
}

// ---- surfaces (render targets) --------------------------------------------------------------------

typedef struct {
    u32 addr, w, h, bytes;   // guest address, PICA width x height, size in guest memory
    u32 fmt;                 // PICA color format (or depth format)
    int depth, used;
    int gpu_dirty;           // the GPU drew it; guest memory is older
    int cpu_dirty;           // guest memory changed; the image is older
    int clear_pending;
    u32 clear_value;
    u32 gen;                 // test12c: changes whenever the image is written (surf_written)
    int scaled;              // the resolution scaler's size: the image is sw x sh, not w x h
    u32 sw, sh;
    u32 draws, lit_draws;    // 0.5.1j: this report period (dkr_target_report)
    DkImage img;
} Surf;
static u32 g_surf_gen;
static void surf_written(Surf* s) { s->gen = ++g_surf_gen; }

// ---- Option A: translated draw state (2026-11-25) ---------------------------------------------------
// What dk_draw derives from the GPU registers (render target, textures and their descriptors,
// shaders, rasterizer, blend, depth, viewport, scissor, the fragment uniforms) is kept from the
// draw before and used again, not derived again, while none of its inputs has changed: no register
// the renderer reads changed value (pica_state_version), the same lighting tables and shader
// program, no GX operation, sync or latch in between, the same command list and scale, and no
// texture read from the render target being drawn. What changes per draw (vertex and index data,
// the vertex uniforms, the primitive) is still done every draw. Port menu "Draw state": Translated
// (this), Full (every draw from the registers), Check (Full, compared with the kept translation).
extern unsigned pica_state_version, pica_unif_version, pica_value_version;
static int g_xlate_mode = 1;
static unsigned g_gx_serial;
typedef struct {
    int valid, scale; unsigned sv, valv, lutv, progv, gxs;
    unsigned kruns;   // 0.5.1: g_kernel_runs after the draw (a kernel in between binds its own descriptors)
    u32 cva, dva, W, H;   // the targets as the registers name them (eye reuse redirects them directly)
    Surf* cs, *ds; DkImage* tex[3]; u32 doff, islot[4], sslot[4];
    DkShader const* sh[2]; int ez; u64 state_hash;
} Xlate;
static Xlate g_x;
// receipt: where dk_draw's CPU time goes (surfaces and textures; vertex and index data; descriptors;
// uniform pushes; descriptor binds; shaders and render state; the draw command)
static u64 g_t_ph[7];
#define PH(k) do { u64 t_ = armGetSystemTick(); g_t_ph[k] += t_ - ph_t; ph_t = t_; } while (0)
void dkr_draw_phases(unsigned out_ms[7]) {
    for (int k = 0; k < 7; k++) { out_ms[k] = (unsigned)(armTicksToNs(g_t_ph[k]) / 1000000); g_t_ph[k] = 0; }
}
static unsigned g_x_fast, g_x_full, g_x_checked, g_x_bad, g_x_logged, g_x_values;
void dkr_set_xlate(int mode) { g_xlate_mode = mode; g_x.valid = 0; }
void dkr_xlate_stats(unsigned out[5]) {
    out[0] = g_x_fast; out[1] = g_x_full; out[2] = g_x_checked; out[3] = g_x_bad; out[4] = g_x_values;
    g_x_fast = g_x_full = g_x_checked = g_x_bad = g_x_values = 0;
}

// The resolution scaler (port menu): the top screen's 3D render targets (240 x 400, in VRAM) and
// their depth buffers are drawn at g_scale / 2 times their size. Everything that reads them back to
// the 3DS's VRAM shrinks them again (vram_ops.inc img_read_s); the top screen itself is shown from
// the large image (k_hires). 2 is 1x, 3 is 1.5x, 4 is 2x.
static int g_scale = 2;
static volatile int g_scale_req = 2;
void dkr_set_scale(int halves) { if (halves >= 2 && halves <= 4) g_scale_req = halves; }
static int scale_fits(u32 w, u32 h) { return g_scale != 2 && w == 240 && h == 400; }

#define MAX_SURF 32
static Surf g_surf[MAX_SURF];
static Surf* g_bound_color;
static Surf* g_bound_depth;

static const u32 k_bpp[8] = {4, 3, 2, 2, 2, 4, 4, 4};
static u32 k_bpp_fb(u32 fmt) { return fmt == 0 ? 4 : fmt == 1 ? 3 : 2; }   // framebuffer formats (vram_ops.inc fb_bpp)

static u32 img_alloc_in(u32* pos, u32 limit, DkImageLayout* lay) {
    u32 a = dkImageLayoutGetAlignment(lay), size = (u32)dkImageLayoutGetSize(lay);
    u32 p = (*pos + a - 1) & ~(a - 1);
    if (p + size > limit) return ~0u;
    *pos = p + size;
    return p;
}
static u32 img_alloc(DkImageLayout* lay) { return img_alloc_in(&g_img_pos, SURF_REGION, lay); }

static u32 morton(u32 x, u32 y) {
    return (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
}
static u32 tiled(u32 x, u32 y, u32 w) { return (y & ~7u) * w + (x & ~7u) * 8 + morton(x & 7, y & 7); }

// RGBA8 render targets, the common case: a guest pixel is the byte-reversed image pixel. These walk
// the picture 8x8 tile by tile instead of converting pixel by pixel through the format switch.
static u8 g_morton[64];
static void rgba8_detile(const u8* src, u8* dst, u32 w, u32 h) {   // guest tiled -> image rows, row y = tiled row h-1-y
    if (!g_morton[1]) for (u32 i = 0; i < 64; i++) g_morton[i] = (u8)morton(i & 7, i >> 3);
    const u32* s = (const u32*)src;
    u32* d = (u32*)dst;
    for (u32 ty = 0; ty < h; ty += 8)
        for (u32 tx = 0; tx < w; tx += 8) {
            const u32* tile = s + ty * w + tx * 8;
            for (u32 i = 0; i < 64; i++) {
                u32 x = tx + (i & 7), y = ty + (i >> 3);
                d[(h - 1 - y) * w + x] = __builtin_bswap32(tile[g_morton[i]]);
            }
        }
}
static void rgba8_tile(const u8* src, u8* dst, u32 w, u32 h) {     // image rows -> guest tiled
    if (!g_morton[1]) for (u32 i = 0; i < 64; i++) g_morton[i] = (u8)morton(i & 7, i >> 3);
    const u32* s = (const u32*)src;
    u32* d = (u32*)dst;
    for (u32 ty = 0; ty < h; ty += 8)
        for (u32 tx = 0; tx < w; tx += 8) {
            u32* tile = d + ty * w + tx * 8;
            for (u32 i = 0; i < 64; i++) {
                u32 x = tx + (i & 7), y = ty + (i >> 3);
                tile[g_morton[i]] = __builtin_bswap32(s[(h - 1 - y) * w + x]);
            }
        }
}

// Guest (PICA tiled, any color format) -> RGBA8 rows, row 0 = bottom.
static void decode_color_px(const u8* p, u32 fmt, u8* o) {
    u16 h;
    switch (fmt) {
    case 0: o[0] = p[3]; o[1] = p[2]; o[2] = p[1]; o[3] = p[0]; break;
    case 1: o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; o[3] = 255; break;
    case 2: memcpy(&h, p, 2); o[0] = ((h >> 11) & 31) * 255 / 31; o[1] = ((h >> 6) & 31) * 255 / 31; o[2] = ((h >> 1) & 31) * 255 / 31; o[3] = (h & 1) * 255; break;
    case 3: memcpy(&h, p, 2); o[0] = ((h >> 11) & 31) * 255 / 31; o[1] = ((h >> 5) & 63) * 255 / 63; o[2] = (h & 31) * 255 / 31; o[3] = 255; break;
    default: memcpy(&h, p, 2); o[0] = (h >> 12) * 17; o[1] = ((h >> 8) & 15) * 17; o[2] = ((h >> 4) & 15) * 17; o[3] = (h & 15) * 17; break;
    }
}
static void encode_color_px(u8* p, u32 fmt, const u8* c) {
    u16 h;
    switch (fmt) {
    case 0: p[0] = c[3]; p[1] = c[2]; p[2] = c[1]; p[3] = c[0]; break;
    case 1: p[0] = c[2]; p[1] = c[1]; p[2] = c[0]; break;
    case 2: h = (u16)(((c[0] >> 3) << 11) | ((c[1] >> 3) << 6) | ((c[2] >> 3) << 1) | (c[3] >> 7)); memcpy(p, &h, 2); break;
    case 3: h = (u16)(((c[0] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[2] >> 3)); memcpy(p, &h, 2); break;
    default: h = (u16)(((c[0] >> 4) << 12) | ((c[1] >> 4) << 8) | ((c[2] >> 4) << 4) | (c[3] >> 4)); memcpy(p, &h, 2); break;
    }
}

// ---- VRAM on the GPU ---------------------------------------------------------------------------------

#define VRAM_BASE 0x1F000000u
#define VRAM_SIZE (6u << 20)
#define VRAM_PAGES (VRAM_SIZE >> 12)
enum { K_FILL, K_COPY, K_TRANSFER, K_STORE, K_LOAD, K_TEXDECODE, K_SCREEN, K_TRANSFER_IMG, K_COPY_IMG, K_HIRES, K_TEXUP, K_IMGCOPY, K_DUMP, K_FBPIC, K_PICSTORE, K_PICSCREEN, K_COUNT };
static DkMemBlock g_vram;
static DkGpuAddr g_vram_gpu;
static DkShader g_k[K_COUNT];
static u32 g_vram_ver[VRAM_PAGES];   // bumped whenever the GPU's VRAM page changes (textures recheck)
static u8 g_cpu_stale[VRAM_PAGES];   // the GPU changed the page after the CPU's copy was taken
static u32 g_vram_tick;
static unsigned g_vram_ops[K_COUNT];

static int in_vram(u32 a, u32 n) { return a >= VRAM_BASE && n <= VRAM_SIZE && a - VRAM_BASE <= VRAM_SIZE - n; }

static void hires_written(u32 a, u32 n);
static void shadow_written(u32 a, u32 n);
static void vram_touch(u32 a, u32 n) {   // the GPU wrote [a, a + n) of VRAM
    if (!n) return;
    hires_written(a, n);
    shadow_written(a, n);
    g_vram_tick++;
    for (u32 p = (a - VRAM_BASE) >> 12; p <= (a - VRAM_BASE + n - 1) >> 12 && p < VRAM_PAGES; p++) {
        g_vram_ver[p] = g_vram_tick;
        g_cpu_stale[p] = 1;
    }
}

static u32 vram_version(u32 a, u32 n) {
    u32 v = 0;
    for (u32 p = (a - VRAM_BASE) >> 12; p <= (a - VRAM_BASE + n - 1) >> 12 && p < VRAM_PAGES; p++)
        if (g_vram_ver[p] > v) v = g_vram_ver[p];
    return v;
}

// A barrier between steps that hand data to each other through memory or images.
// GPU sync (port menu): 0 Safe, a full barrier with every cache invalidated at each call; 1 Fewer
// waits, no barrier when nothing was recorded since the last one (back-to-back kernels asked for
// two); 2 Lean, as 1 without invalidating the L2 cache. g_clean: nothing recorded since a barrier.
static int g_sync_mode, g_clean;
static unsigned g_barriers_asked, g_barriers_done;
// ---- switch-test6: per-draw cost --------------------------------------------------------------
// Every draw cost about 80 us of GPU time in every scene (title, house, overworld), whatever it
// drew: overhead, not pixels. Two suspects, each behind a port menu switch:
//  - texture bindings: each draw wrote 4 image and 4 sampler descriptors into the dynamic area and
//    bound a new descriptor pool (likely a texture header cache flush and a wait for idle per draw).
//    Shared: one pool for the whole run, descriptors written once per distinct content (an image or
//    sampler descriptor is found by its bytes, so a slot is never rewritten while the GPU may read
//    it), bound once per command list; a draw only binds texture handles.
//  - state uploads: each draw pushed 3.7 KB of uniforms and re-bound every state object. On change:
//    pushed and bound only when different from the last draw's (in this command list).
static volatile int g_gpu_test;   // switch-test10 port menu "GPU test": 0 off, 1 draws skipped (only their setup reaches the GPU), 2 flat pixel shader
static const DkShader* g_flat_fsh;
// 0.5.1j: the GPU test row's choice. 1 and 2 act at once; 3 (Capture 1 s), 4 (Trace 2 s) and
// 5 (A/B bindings) start when the port menu closes (dkr_gpu_test_menu), since the game is paused
// while it is open.
static volatile int g_gpu_test_pending;
static volatile int g_upload_wait = 1;   // 0.5.1l: see wait_before_overwrite
// 0.5.1m: Shared tests on the GPU test row (this session only), to find why Shared flickers where Per
// draw does not (run012 to run014; 0.5.1l's waits before overwrites changed nothing). Each changes
// one thing before every draw that uses the shared set: 7 a full wait for everything before; 8 the
// descriptor and image caches invalidated; 9 both; 10 the shared set bound again (as Per draw binds
// its own each draw).
static volatile int g_shared_test;
// 0.5.1j: what was recorded since the last captured or traced step, so a step that waited can be
// matched to its cause: 1 a descriptor set bound (a draw's own set, the shared set, a kernel's set),
// 2 a full barrier, 4 a render target bound
static u8 g_cap_pre;
#define CAP_PRE_SET 1
#define CAP_PRE_BARRIER 2
#define CAP_PRE_TARGET 4
void dkr_set_gpu_test(int m) {
    g_gpu_test = m == 1 || m == 2 ? m : 0;
    g_upload_wait = m != 6;   // 0.5.1l: "No upload waits"
    g_shared_test = (m >= 7 && m <= 10) || (m >= 12 && m <= 15) ? m : 0;   // 0.5.1m; 0.5.1q 12, 13; 0.5.1r 14, 15
    g_x.valid = 0;   // 0.5.1q: a kept translation holds the shader the last choice used
    g_gpu_test_pending = m;
    g_x.valid = 0;
}
static volatile int g_desc_shared = 1, g_state_cache = 1;
void dkr_set_draw_opts(int shared_desc, int state_cache);   // after the A/B code (0.5.1j)
// 0.5.1, from Alec's MSR-nx fork (0.8.3 to 0.8.5): one large set bound once a command list. Image
// slots are used once, in order (no search: the old pool looked through up to 4096 entries per
// texture unit per draw), and come round again only after the GPU is done with them. They are in
// DESC_SEGS parts: moving to the next part submits the work so far (its fence marks when the part
// left behind is free; deko3d clears the descriptor cache at the start of the next submitted work)
// and waits only if the part coming up is still in use. The old pool started over with flush(1),
// the GPU idle, each time it filled (MSR-nx 0.8.4: a 35 to 112 ms wait every few seconds).
// Samplers are kept by content in a hash table and never move.
#define DESC_IMG_N 65536
#define DESC_SMP_N 4096
#define SMP_TAB 8192
#define DESC_SEGS 4
#define DESC_OWN_N 1024   // 0.5.2a: the top slots, kept for SV_OWNSLOT (one fixed slot per UI texture)
#define DESC_SEG_N ((DESC_IMG_N - DESC_OWN_N) / DESC_SEGS)
static DkMemBlock g_desc_mem;
static u8* g_desc_cpu;
static u32 g_desc_img_pos, g_desc_seg, g_desc_seg_end = DESC_SEG_N, g_smp_n;
static DkFence g_desc_seg_fence[DESC_SEGS];
static int g_desc_seg_pending[DESC_SEGS];
static u8 g_smp_shadow[DESC_SMP_N][sizeof(DkSamplerDescriptor)];
static u16 g_smp_tab[SMP_TAB];   // sampler slot + 1, by content hash
static unsigned g_desc_wraps, g_desc_seg_waits;
static int g_desc_bound;      // the shared set is bound in this command list
static int g_desc_inval;      // a new sampler slot was written: invalidate before the next texture bind
// switch-test10: an image the draws sample was written (a texture or render target upload, the
// lighting tables, a draw into another render target). With per-draw descriptor sets the rebinding
// made the GPU wait and drop its texture caches on every draw, which hid the missing wait; with the
// shared pool a draw could sample a texture before its upload finished (the file select banner
// lost letters from frame to frame). The next draw now waits for that write first.
static int g_tex_written;   // 0.5.1u: bit 1 a draw (3D engine) wrote it, bit 2 the copy engine did
// 0.5.1u: light waits (as SwitchWakerHD's lazy barriers and plume): an image the 3D engine drew is
// ready after DkBarrier_Fragments (the pipeline drained, texture cache cleared, with its wait); a
// copy-engine write still gets the full wait, since only that one waits for the copy engine.
static void tex_wait(void);
static unsigned g_tex_waits;   // per report
// 0.5.1: kept draw states (Draw state Translated) that found something changed since the draw they
// copy, per report: a texture (looked up again), the color values pushed to the pixel shader, and
// waits for a texture write before a draw that did not bind its textures again
static unsigned g_tex_changes;   // textures decoded or uploaded again (any draw)
// 0.5.1b: Reuse test (port menu, not saved), to find which part of a kept draw state (Draw state
// Translated) leaves runs of text letters out for a frame (run001/run002; run004 with 0.5.1: every
// 0.5.1 check counted 0). 0 normal; 1 no kept values (vals_same never); 2 kept values but the
// textures and their descriptors bound again; 3 kept values but the render target, textures and
// render state looked up and bound again (the structure not kept). Draw state Full or State
// uploads Every draw keep nothing (both stopped it in run002).
static int g_reuse_test;
static unsigned g_reuse_draws[4];
void dkr_set_reuse_test(int t) { g_reuse_test = t; g_x.valid = 0; }
void dkr_reuse_stats(unsigned out[4]) { for (int k = 0; k < 4; k++) { out[k] = g_reuse_draws[k]; g_reuse_draws[k] = 0; } }
static unsigned g_kept_tex_moved, g_kept_fs_moved, g_kept_waits, g_kept_kernel;
void dkr_kept_stats(unsigned out[4]) {
    out[0] = g_kept_tex_moved; out[1] = g_kept_kernel; out[2] = g_kept_fs_moved; out[3] = g_kept_waits;
    g_kept_tex_moved = g_kept_kernel = g_kept_fs_moved = g_kept_waits = 0;
}
static int g_state_valid;     // the cached state below matches what this command list last bound
static unsigned g_desc_written, g_state_pushes_skipped, g_state_binds_skipped;
static u64 hash_bytes(const void* p, size_t n) {
    const u8* b = (const u8*)p;
    u64 h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h ? h : 1;
}
static void draw_state_forget(void) { g_desc_bound = 0; g_state_valid = 0; }
void dkr_draw_stats(unsigned* desc_written, unsigned* push_skipped, unsigned* bind_skipped) {
    *desc_written = g_desc_written; *push_skipped = g_state_pushes_skipped; *bind_skipped = g_state_binds_skipped;
    g_desc_written = g_state_pushes_skipped = g_state_binds_skipped = 0;
}
unsigned dkr_tex_wait_stat(void) { unsigned v = g_tex_waits; g_tex_waits = 0; return v; }
#define GPU_WORK() (g_clean = 0)
// 0.5.1l: before an image the draws sample is written over in place (a texture whose pixels the game
// changed, the light tables, a render target from the CPU), wait for the GPU to finish what was
// recorded before. Draws recorded earlier sample the old pixels; without the wait the copy could run
// while they still had not, and they drew with the new or half-written pixels. Per draw texture
// bindings hid this (binding a set waits for the draw before), Shared showed it as UI and text
// flicker (run012). Off only through the GPU test row's "No upload waits", to see it come back.
static unsigned g_upload_waits;   // per report
static unsigned g_shared_tests;   // 0.5.1m: draws a Shared test acted on, per report
static unsigned g_clear_waits;    // 0.5.1n: waits before a clear, per report
static void wait_before_overwrite(void) {
    if (!g_upload_wait || (g_clean && !SV(SV_WAITS))) return;   // g_clean: nothing recorded since the last full barrier (0.5.1y: SV_WAITS issues it anyway)
    dkCmdBufBarrier(g_cmd, DkBarrier_Full, 0);
    g_upload_waits++;
    g_cap_pre |= CAP_PRE_BARRIER;
}
static void tex_wait(void) {   // 0.5.1u: see g_tex_written
    if (g_tex_written & 2) { dkCmdBufBarrier(g_cmd, DkBarrier_Full, DkInvalidateFlags_Image); g_light_full++; }
    else { dkCmdBufBarrier(g_cmd, DkBarrier_Fragments, DkInvalidateFlags_Image); g_light_frag++; }
}
unsigned dkr_upload_wait_stat(void) { unsigned v = g_upload_waits; g_upload_waits = 0; return v; }
unsigned dkr_shared_test_stat(void) { unsigned v = g_shared_tests; g_shared_tests = 0; return v; }
unsigned dkr_clear_wait_stat(void) { unsigned v = g_clear_waits; g_clear_waits = 0; return v; }
static void gpu_barrier(void) {
    g_barriers_asked++;
    if (g_sync_mode >= 1 && g_clean && !SV(SV_WAITS)) return;   // 0.5.1y: SV_WAITS issues it anyway
    g_barriers_done++;
    u32 inv = DkInvalidateFlags_Image | DkInvalidateFlags_Shader | (g_sync_mode >= 2 ? 0 : DkInvalidateFlags_L2Cache);
    dkCmdBufBarrier(g_cmd, DkBarrier_Full, inv);
    g_cap_pre |= CAP_PRE_BARRIER;
    g_clean = 1;
}
// 0.5.1x: Dekopon rules around a copy (see g_dk_rules). Before: draws still running finish first.
// After: one 3D no-op command, as Dekopon's TransferEnd does (its code gives no reason).
static void xfer_pre(void) {
    if (!g_dk_rules || !g_desc_shared || !g_render_pending) return;
    dkCmdBufBarrier(g_cmd, DkBarrier_Primitives, 0);
    g_cap_pre |= CAP_PRE_BARRIER;
    g_dkr_prim++;
}
static void xfer_post(void) {
    if (!g_dk_rules || !g_desc_shared) return;
    static const u32 nop3d = 0x80000040;   // the 3D engine's NoOperation, inline
    dkCmdBufReplayCmds(g_cmd, &nop3d, 1);
    g_dkr_nop++;
}
void dkr_set_sync_mode(int m) {
    static const char* names[3] = {"Safe", "Fewer waits", "Lean"};
    if (m < 0 || m > 2) m = 0;
    g_sync_mode = m;
    g_clean = 0;   // the next barrier is always recorded
    msr_receipt("gpu: GPU sync set to %s", names[m]);
}
void dkr_barrier_stats(unsigned* asked, unsigned* done) {
    *asked = g_barriers_asked; *done = g_barriers_done;
    g_barriers_asked = g_barriers_done = 0;
}

// ---- GPU timers -------------------------------------------------------------------------------
// The GPU writes its clock into a ring at every change between kinds of work in the game's
// command lists (draws, VRAM work: kernels and copies) and at the start of each list. The time from
// one mark to the next goes to the kind of work that ended at it; time up to a list's first mark
// is the GPU doing something else (the presenter's lists) or nothing. Read back when the GPU has
// written the marks, reported every 5 seconds.
// test12: VRAM work split by kind, and the barriers around each kernel as their own kind.
// 0.5.1j: draws by render target (TS_SURF0 + its slot), from MSR-nx 0.8.0
enum { TS_NONE, TS_DRAW, TS_VRAM, TS_START, TS_V_STORE, TS_V_XFER, TS_V_COPY, TS_V_FILL, TS_V_TEX, TS_V_WAIT, TS_V_PIC, TS_V_HIRES,
       TS_SURF0, TS_KINDS = TS_SURF0 + MAX_SURF };
#define TS_RING 4096
static DkMemBlock g_ts_mem;
static u8 g_ts_kind[TS_RING];
static u32 g_ts_w, g_ts_r;
static int g_ts_seg;
static u64 g_ts_ns[TS_KINDS], g_ts_last;
static void ts_mark(int kind) {
    if (!g_ts_mem || kind == g_ts_seg) return;
    if (g_ts_w - g_ts_r >= TS_RING) return;   // the reader is behind: skip marks rather than overwrite
    u32 i = g_ts_w % TS_RING;
    u64* e = (u64*)((u8*)dkMemBlockGetCpuAddr(g_ts_mem) + i * 16);
    e[0] = e[1] = 0;
    g_ts_kind[i] = (u8)g_ts_seg;   // the segment that ends here
    dkCmdBufReportCounter(g_cmd, DkCounter_Timestamp, dkMemBlockGetGpuAddr(g_ts_mem) + i * 16);
    g_ts_w++;
    g_ts_seg = kind;
}
static void ts_collect(void) {
    if (!g_ts_mem) return;
    const u8* base = (const u8*)dkMemBlockGetCpuAddr(g_ts_mem);
    while (g_ts_r != g_ts_w) {
        u32 i = g_ts_r % TS_RING;
        u64 t = *(volatile const u64*)(base + i * 16 + 8);
        if (!t) break;   // not written yet
        t = dkTimestampToNs(t);   // GPU ticks (as deko3d's own timestamps); the three parts adding up to the
                                  // report period (5000 ms) in the log is the check of this
        if (g_ts_last && t > g_ts_last && t - g_ts_last < 1000000000ull) g_ts_ns[g_ts_kind[i]] += t - g_ts_last;
        g_ts_last = t;
        g_ts_r++;
    }
}
// GPU milliseconds (per 5 seconds, or whatever the caller's period) in draws, VRAM work, and
// elsewhere (the presenter's lists, idle), then zeroed.
static unsigned g_vram_ms[9];   // the last dkr_gpu_times split: stores, transfers, copies, fills, textures, waits, other, pictures, large pictures
void dkr_vram_times(unsigned out[9]) { memcpy(out, g_vram_ms, sizeof g_vram_ms); }
static u64 g_surf_ns[MAX_SURF];   // 0.5.1j: the last period's draw time per target slot (dkr_target_report)
void dkr_gpu_times(unsigned* draw_ms, unsigned* vram_ms, unsigned* other_ms) {
    ts_collect();
    for (int k = 0; k < MAX_SURF; k++) {
        g_surf_ns[k] = g_ts_ns[TS_SURF0 + k];
        g_ts_ns[TS_DRAW] += g_ts_ns[TS_SURF0 + k];
    }
    *draw_ms = (unsigned)(g_ts_ns[TS_DRAW] / 1000000);
    u64 v = 0;
    for (int k = TS_VRAM; k < TS_SURF0; k++) if (k != TS_START) v += g_ts_ns[k];
    *vram_ms = (unsigned)(v / 1000000);
    for (int k = 0; k < 7; k++) g_vram_ms[k] = (unsigned)(g_ts_ns[k == 6 ? TS_VRAM : TS_V_STORE + k] / 1000000);
    g_vram_ms[7] = (unsigned)(g_ts_ns[TS_V_PIC] / 1000000);
    g_vram_ms[8] = (unsigned)(g_ts_ns[TS_V_HIRES] / 1000000);
    *other_ms = (unsigned)((g_ts_ns[TS_START] + g_ts_ns[TS_NONE]) / 1000000);
    memset(g_ts_ns, 0, sizeof g_ts_ns);
}

// 0.5.1j, from MSR-nx 0.8.0: one receipt line per render target drawn to in the last period: its
// GPU draw time, its draws (and how many used fragment lighting) and its size. The time is between
// timestamps at target changes, so a target's share is close but not exact. Call after
// dkr_gpu_times.
void dkr_target_report(void) {
    for (int k = 0; k < MAX_SURF; k++) {
        Surf* s = &g_surf[k];
        unsigned ms = (unsigned)(g_surf_ns[k] / 1000000);
        if (!s->used || s->depth || (!s->draws && !ms)) {
            s->draws = 0;
            s->lit_draws = 0;
            continue;
        }
        msr_receipt("  target %08X %ux%u%s: %u ms, %u draws (%u lit)", s->addr, s->w, s->h,
                    s->scaled ? " at the larger size" : "", ms, s->draws, s->lit_draws);
        s->draws = 0;
        s->lit_draws = 0;
    }
}

// ---- 0.5.1j: frame capture and trace (port menu GPU test), from MSR-nx 0.8.1, 0.8.2 and 0.8.4 ------
// Capture: for 60 top-screen pictures every GPU step is timed by itself, with a full barrier and a
// timestamp before and after it, so its time is its own (the game runs slower meanwhile). Trace:
// the same steps with no barriers added, each with the time the GPU's command reader reached it and
// the time it (and all before it) finished, so the steps overlap as in normal play. The code is
// after the submission section (it needs flush and the fences); the hooks are declared here.
enum { CAP_DRAW = 0, CAP_KERNEL0 = 1, CAP_VRAM_UPLOAD = CAP_KERNEL0 + K_COUNT, CAP_SURF_UPLOAD, CAP_TEX_UPLOAD, CAP_LUT_UPLOAD,
       CAP_READBACK, CAP_DMA, CAP_CLEAR, CAP_EMPTY, CAP_KINDS };
#define CAP_MAX 32768
#define CAP_FRAMES 60
typedef struct {
    u8 kind, frame, scaled, ez, lit, lights, tex, state;   // state: 1 depth test, 2 depth write, 4 blend, 8 alpha test, 16 stencil
    u32 target, n, area;
    u16 w, h;
    u64 key;
    u8 wbuf;           // draws: PICA w-buffer (depth from w; the shader must write it)
    u8 list_start;     // the first step after a command list was submitted (deko3d clears caches there)
    u8 pre;            // CAP_PRE_ bits: what was recorded between the step before and this one
    float zn, zf;      // draws: the PICA depth mapping's near and far values (early depth needs both in 0..1)
} CapOp;
static CapOp* cap_begin(int kind);
static void cap_end(CapOp* o);

// Runs one of the vram_ops.inc kernels: q = four uvec4 parameters, n = invocations.
static int ts_kind_of(int k) {
    switch (k) {
    case K_STORE: case K_PICSTORE: return TS_V_STORE;
    case K_TRANSFER: case K_TRANSFER_IMG: return TS_V_XFER;
    case K_FBPIC: return TS_V_PIC;
    case K_HIRES: return TS_V_HIRES;
    case K_COPY: case K_COPY_IMG: case K_TEXUP: case K_IMGCOPY: return TS_V_COPY;
    case K_FILL: return TS_V_FILL;
    case K_TEXDECODE: case K_LOAD: return TS_V_TEX;
    default: return TS_VRAM;
    }
}
// kernel() with its two storage buffers given (test12's pictures): b0 is Vram (LDW, STW), b1 Out.
static void kernel_ex(int k, const u32 q[16], u32 n, const DkImage* src, const DkImage* dst, DkGpuAddr b0, u32 n0, DkGpuAddr b1, u32 n1);
static unsigned g_kernel_runs;   // 0.5.1: a kernel binds its own descriptor set, so a kept draw state may not follow one
static unsigned g_kshared_runs;  // 0.5.1p: kernels that used the shared set (per report)
static void kernel(int k, const u32 q[16], u32 n, const DkImage* src, const DkImage* dst) {
    kernel_ex(k, q, n, src, dst, g_vram_gpu, VRAM_SIZE, k == K_DUMP ? g_rb_gpu : g_vram_gpu, k == K_DUMP ? RB_SIZE : VRAM_SIZE);
}
static void kernel_ex(int k, const u32 q[16], u32 n, const DkImage* src, const DkImage* dst, DkGpuAddr b0, u32 n0, DkGpuAddr b1, u32 n1) {
    if (!n) return;
    g_vram_ops[k]++;
    g_kernel_runs++;
    // 0.5.1p: with Shared, the job's descriptors go into the shared set's next slots, as MSR-nx does,
    // so the set is never swapped for one of the job's own between draws. Room is made before the
    // barrier: making room may submit the list, and the barrier belongs in the new one.
    int kshared = (src || dst) && g_desc_shared && g_desc_mem;
    if (kshared) desc_reserve(2);
    // 0.5.1w fix 3: the job's parameters in ring memory of their own (compute reads them when it runs)
    u32 kfresh = g_desc_shared && g_fresh_ubo ? dyn_alloc(256, 256) : ~0u;
    ts_mark(TS_V_WAIT);
    gpu_barrier();   // what earlier draws and kernels wrote is visible
    ts_mark(ts_kind_of(k));
    if (src) hz_access(src, 0, HZ_JOB, 0, 0, 0);   // 0.5.1o
    if (dst) hz_access(dst, 1, HZ_JOB, 0, 0, 0);
    DkGpuAddr ubo = dkMemBlockGetGpuAddr(g_ubo) + 0x1000;   // after the draw uniforms
    if (kfresh != ~0u) { memcpy(g_dyn_cpu + kfresh, q, 64); ubo = g_dyn_gpu + kfresh; }
    else dkCmdBufPushConstants(g_cmd, ubo, 64, 0, 64, q);
    DkBufExtents ub = {ubo, 64};
    dkCmdBufBindUniformBuffers(g_cmd, DkStage_Compute, 0, &ub, 1);
    DkBufExtents sb[2] = {{b0, n0}, {b1, n1}};
    dkCmdBufBindStorageBuffers(g_cmd, DkStage_Compute, 0, sb, 2);
    int ksmp = -1;
    if (kshared) {
        DkSampler smp;
        dkSamplerDefaults(&smp);
        DkSamplerDescriptor sdk;
        dkSamplerDescriptorInitialize(&sdk, &smp);
        ksmp = desc_smp_get(&sdk);   // -1: the sampler table is full, the job binds a set of its own
    }
    if (kshared && ksmp >= 0) {   // 0.5.1p: the shared set, as MSR-nx
        DkImageDescriptor idk[2];
        DkImageView iv;
        dkImageViewDefaults(&iv, src ? src : dst);
        dkImageDescriptorInitialize(&idk[0], &iv, false, false);
        dkImageViewDefaults(&iv, dst ? dst : src);
        dkImageDescriptorInitialize(&idk[1], &iv, false, false);
        u32 s0 = desc_img_put(&idk[0]);
        u32 s1 = desc_img_put(&idk[1]);
        g_desc_written += 2;
        if (g_dk_rules) { g_desc_inval = 1; g_dkr_desc++; }   // 0.5.1x
        if (g_desc_inval) {
            dkCmdBufBarrier(g_cmd, DkBarrier_None, DkInvalidateFlags_Descriptors);
            g_desc_inval = 0;
        }
        if (!g_desc_bound) {
            DkGpuAddr pool = dkMemBlockGetGpuAddr(g_desc_mem);
            dkCmdBufBindImageDescriptorSet(g_cmd, pool, DESC_IMG_N);
            g_cap_pre |= CAP_PRE_SET;
            dkCmdBufBindSamplerDescriptorSet(g_cmd, pool + DESC_IMG_N * sizeof(DkImageDescriptor), DESC_SMP_N);
            g_desc_bound = 1;
        }
        if (src) {
            DkResHandle th = dkMakeTextureHandle(s0, (u32)ksmp);
            dkCmdBufBindTextures(g_cmd, DkStage_Compute, 0, &th, 1);
        }
        if (dst) {
            DkResHandle ih = dkMakeImageHandle(s1);
            dkCmdBufBindImages(g_cmd, DkStage_Compute, 0, &ih, 1);
        }
        g_kshared_runs++;
    }
    else if (src || dst) {   // image descriptor 0 the source (a texture), 1 the destination (an image)
        u32 doff = dyn_alloc(2 * sizeof(DkImageDescriptor) + sizeof(DkSamplerDescriptor), 64);
        DkImageDescriptor* id = (DkImageDescriptor*)(g_dyn_cpu + doff);
        DkSamplerDescriptor* sd = (DkSamplerDescriptor*)(g_dyn_cpu + doff + 2 * sizeof(DkImageDescriptor));
        DkImageView iv;
        dkImageViewDefaults(&iv, src ? src : dst);
        dkImageDescriptorInitialize(&id[0], &iv, false, false);
        dkImageViewDefaults(&iv, dst ? dst : src);
        dkImageDescriptorInitialize(&id[1], &iv, false, false);
        DkSampler smp;
        dkSamplerDefaults(&smp);
        dkSamplerDescriptorInitialize(sd, &smp);
        dkCmdBufBindImageDescriptorSet(g_cmd, g_dyn_gpu + doff, 2);
        g_cap_pre |= CAP_PRE_SET;
        dkCmdBufBindSamplerDescriptorSet(g_cmd, g_dyn_gpu + doff + 2 * sizeof(DkImageDescriptor), 1);
        g_desc_bound = 0;   // the draws' shared pool must be bound again
        if (src) {
            DkResHandle th = dkMakeTextureHandle(0, 0);
            dkCmdBufBindTextures(g_cmd, DkStage_Compute, 0, &th, 1);
        }
        if (dst) {
            DkResHandle ih = dkMakeImageHandle(1);
            dkCmdBufBindImages(g_cmd, DkStage_Compute, 0, &ih, 1);
        }
    }
    DkShader const* sh = &g_k[k];
    dkCmdBufBindShaders(g_cmd, DkStageFlag_Compute, &sh, 1);
    CapOp* co = cap_begin(CAP_KERNEL0 + k);
    if (co) {   // lit, tex: writes, reads an image
        co->target = q[0];
        co->n = n;
        co->tex = src != 0;
        co->lit = dst != 0;
    }
    dkCmdBufDispatchCompute(g_cmd, (n + 63) / 64, 1, 1);
    cap_end(co);
    GPU_WORK();
    gpu_barrier();   // its kind's segment runs to the next mark, so this barrier counts with the kernel
}

// The CPU wrote guest VRAM [a, a + n): send it to the GPU's copy, in order with queued work.
static void pic_overwrite(u32 a, u32 n);
static void vram_upload(u32 a, u32 n) {
    pic_overwrite(a, n);
    ts_mark(TS_VRAM);
    while (n) {
        u32 chunk = n > (4u << 20) ? (4u << 20) : n;
        u32 off = dyn_alloc((chunk + 3) & ~3u, 256);
        memcpy(g_dyn_cpu + off, g_mem + a, chunk);
        CapOp* co = cap_begin(CAP_VRAM_UPLOAD);
        if (co) {
            co->target = a;
            co->n = chunk;
        }
        xfer_pre();   // 0.5.1x
        dkCmdBufCopyBuffer(g_cmd, g_dyn_gpu + off, g_vram_gpu + (a - VRAM_BASE), chunk);
        xfer_post();
        cap_end(co);
        GPU_WORK();
        a += chunk;
        n -= chunk;
    }
    gpu_barrier();
}

// ---- test12: framebuffer pictures --------------------------------------------------------------
// A display transfer of a whole render target image into a framebuffer (the top and bottom screens'
// pictures, both eyes) goes into a picture buffer of the transfer's output bytes instead of the
// GPU's VRAM (vram_ops.inc k_fbpic). The screen is made from the picture (dkr_record_screen); VRAM
// gets the bytes only when something reads that range (pic_settle: the CPU, a texture, a copy, a
// render target load) and loses the picture when something writes it (pic_overwrite). The right
// eye's picture is never shown and normally never read, so it is never stored. Port menu: Screens.
#define PIC_N 8
#define PIC_WORDS (400u * 240u)
typedef struct {
    u32 addr, fo, oh, bytes, flags;   // the graphics thread's view, including work not yet submitted
    u32 src, src_gen, src_fmt, idims, odims;   // test12c: what it was made from (a same picture is copied)
    int pending;
    u32 pub_addr, pub_fo, pub_oh;     // what the main thread may show: the state as of the last flush()
} Pic;
static Pic g_pic[PIC_N];
static DkMemBlock g_pic_mem;
static DkGpuAddr g_pic_gpu;
static u32 g_pic_next, g_pic_keep;
static volatile int g_pic_on = 1;
static unsigned g_pic_made, g_pic_stored, g_pic_dropped, g_pic_copied;
static unsigned g_hires_skipped;   // right-eye large pictures not made (hires_capture)
// test12b: why a transfer did not become a picture: 0 linear input, 1 no render target image newer
// than VRAM, 2 not exactly the target, 3 pixel sizes differ, 4 not a whole screen (flags, size),
// 5 no free slot
static unsigned g_pic_refuse[6];
void dkr_pic_refusals(unsigned out[6]) { memcpy(out, g_pic_refuse, sizeof g_pic_refuse); memset(g_pic_refuse, 0, sizeof g_pic_refuse); }
static volatile unsigned g_pic_shown, g_pic_vram_screens, g_pic_vram_pending;
// flush(): the pictures' state as submitted becomes what the main thread may show. Before test12's
// review the main thread read the live state, which could name a picture whose kernel (or a VRAM
// store) was recorded but not yet submitted: a frame-old or another framebuffer's picture.
// Only a slot that changed is touched (an unchanged one stays readable throughout).
static volatile u32 g_pic_busy;   // slots the main thread's present is using, until its submit
static void pic_publish(void) {
    for (int k = 0; k < PIC_N; k++) {
        Pic* p = &g_pic[k];
        u32 a = p->addr;
        if (__atomic_load_n(&p->pub_addr, __ATOMIC_ACQUIRE) == a && (!a || (p->pub_fo == p->fo && p->pub_oh == p->oh))) continue;
        __atomic_store_n(&p->pub_addr, 0, __ATOMIC_RELEASE);
        if (!a) continue;
        p->pub_fo = p->fo;
        p->pub_oh = p->oh;
        __atomic_store_n(&p->pub_addr, a, __ATOMIC_RELEASE);
    }
}
// main_nx.c, after its present list is submitted: the slots it showed may be reused.
void dkr_present_submitted(void) { __atomic_store_n(&g_pic_busy, 0, __ATOMIC_RELEASE); }
static int pic_free(int k) { return !(__atomic_load_n(&g_pic_busy, __ATOMIC_ACQUIRE) & (1u << k)); }
void dkr_set_pic_path(int on) { g_pic_on = on; }
static void pic_store(Pic* p) {   // its bytes into VRAM (k_picstore)
    u32 q[16] = {0, p->addr - VRAM_BASE, 0, (p->oh << 16) | 240u, p->flags};
    u32 i = (u32)(p - g_pic);
    kernel_ex(K_PICSTORE, q, 240 * p->oh / 4, 0, 0, g_vram_gpu, VRAM_SIZE, g_pic_gpu + i * PIC_WORDS * 4, PIC_WORDS * 4);
    // the CPU's copy works in 4 KiB pages, and a picture can share one with a neighbour that a CPU
    // read copied in the meantime: its pages are stale again (no version bump: the bytes are the
    // ones the deferral already announced)
    for (u32 pg = (p->addr - VRAM_BASE) >> 12; pg <= (p->addr - VRAM_BASE + p->bytes - 1) >> 12 && pg < VRAM_PAGES; pg++) g_cpu_stale[pg] = 1;
    p->pending = 0;
    g_pic_stored++;
}
// Something is about to read [a, a + n) of the GPU's VRAM: pictures still owed there are stored.
static void pic_settle(u32 a, u32 n) {
    for (int k = 0; k < PIC_N; k++) {
        Pic* p = &g_pic[k];
        if (p->addr && p->pending && p->addr != g_pic_keep && a < p->addr + p->bytes && p->addr < a + n) pic_store(p);
    }
}
// Something is about to write [a, a + n): a picture there no longer matches VRAM and goes (a write
// over part of it stores it first, so VRAM keeps the rest). g_pic_keep: the transfer about to
// replace the picture for that very framebuffer keeps its slot.
static void pic_overwrite(u32 a, u32 n) {
    for (int k = 0; k < PIC_N; k++) {
        Pic* p = &g_pic[k];
        if (!p->addr || !(a < p->addr + p->bytes && p->addr < a + n)) continue;
        int whole = a <= p->addr && a + n >= p->addr + p->bytes;
        if (whole && p->addr == g_pic_keep) continue;
        if (p->pending && !whole) pic_store(p);
        p->pending = 0;
        p->addr = 0;
        g_pic_dropped++;
    }
}
// The transfer d (dk_gx op 3) from the render target is as a picture: 1 if done that way.
static int pic_defer(const u32* d, const Surf* is) {
    u32 fo = (d[4] >> 12) & 7, ow = d[3] & 0xFFFF, oh = d[3] >> 16;
    if (!g_pic_on || !g_pic_mem) return 0;
    if ((d[4] & 0x22) || ((d[4] >> 24) & 3) || fo > 4 || d[2] != 0x019000F0u || ow != 240 || (oh != 400 && oh != 320)) { g_pic_refuse[4]++; return 0; }
    Pic* p = 0;
    for (int k = 0; k < PIC_N && !p; k++) if (g_pic[k].addr == d[1]) p = &g_pic[k];
    // a free slot the main thread can no longer show (its published state is empty) first
    for (int k = 0; k < PIC_N && !p; k++) if (!g_pic[k].addr && pic_free(k) && !__atomic_load_n(&g_pic[k].pub_addr, __ATOMIC_ACQUIRE)) p = &g_pic[k];
    for (int k = 0; k < PIC_N && !p; k++) if (!g_pic[k].addr && pic_free(k)) p = &g_pic[k];
    for (int t = 0; t < PIC_N && !p; t++) {   // evict, never a slot the present is using
        int k = (int)(g_pic_next++ % PIC_N);
        if (pic_free(k)) p = &g_pic[k];
    }
    if (!p) { g_pic_refuse[5]++; return 0; }
    if (p->pending && p->addr != d[1]) pic_store(p);
    u32 i = (u32)(p - g_pic);
    u32 q[16] = {d[0] - VRAM_BASE, d[1] - VRAM_BASE, d[2], d[3], d[4]};
    q[8] = is->fmt;   // the render target's own format (vram_ops.inc xfer_e)
    if (is->scaled) { q[12] = is->sw; q[13] = is->sh; }
    // test12c: the game sends each top-screen picture twice, once per eye, from the same unchanged
    // render target (3D is always off here): the second is a copy of the first, not made again
    Pic* same = 0;
    for (int k = 0; k < PIC_N && !same; k++) {
        Pic* o = &g_pic[k];
        if (o != p && o->addr && o->src == d[0] && o->src_gen == is->gen && o->src_fmt == is->fmt && o->idims == d[2] && o->odims == d[3] && o->flags == d[4]) same = o;
    }
    if (same) {
        ts_mark(TS_V_WAIT);
        gpu_barrier();   // the first picture's kernel has finished
        ts_mark(TS_V_PIC);
        xfer_pre();   // 0.5.1x
        dkCmdBufCopyBuffer(g_cmd, g_pic_gpu + (u32)(same - g_pic) * PIC_WORDS * 4, g_pic_gpu + i * PIC_WORDS * 4, 240 * oh * 4);
        xfer_post();
        GPU_WORK();
        gpu_barrier();
        g_pic_copied++;
    } else
        kernel_ex(K_FBPIC, q, 240 * oh, &is->img, 0, g_vram_gpu, VRAM_SIZE, g_pic_gpu + i * PIC_WORDS * 4, PIC_WORDS * 4);
    p->src = d[0]; p->src_gen = is->gen; p->src_fmt = is->fmt; p->idims = d[2]; p->odims = d[3];
    p->fo = fo;
    p->oh = oh;
    p->bytes = 240 * oh * k_bpp_fb(fo);
    p->flags = d[4];
    p->pending = 1;
    p->addr = d[1];
    g_pic_made++;
    return 1;
}
void dkr_pic_stats(unsigned out[8]) {
    out[0] = g_pic_made; out[1] = g_pic_shown; out[2] = g_pic_stored; out[3] = g_pic_dropped; out[4] = g_pic_vram_screens; out[5] = g_pic_vram_pending;
    out[6] = g_pic_copied; out[7] = g_hires_skipped;
    g_pic_made = g_pic_stored = g_pic_dropped = g_pic_copied = g_hires_skipped = 0;
    g_pic_shown = g_pic_vram_screens = g_pic_vram_pending = 0;
}

// test12: what made render targets go to VRAM (the receipt's "stores by cause").
enum { WHY_OTHER, WHY_TEX, WHY_SRC, WHY_OVERWRITE, WHY_CPU_READ, WHY_CPU_WRITE, WHY_FILL, WHY_RESET, WHY_N };
static int g_why;
static unsigned g_store_why[WHY_N];
void dkr_store_causes(unsigned out[WHY_N]) { memcpy(out, g_store_why, sizeof g_store_why); memset(g_store_why, 0, sizeof g_store_why); }

static void surf_store(Surf* s);
static void surf_load(Surf* s);

static void surf_upload(Surf* s) {
    if (s->depth) { s->cpu_dirty = 0; return; }   // depth only ever comes from clears
    if (in_vram(s->addr, s->bytes)) { surf_load(s); return; }
    MSR_PERF_BEGIN(PERF_SURF_UPLOAD);
    u32 off = dyn_alloc(s->w * s->h * 4, 256);
    u8* dst = g_dyn_cpu + off;
    const u8* src = g_mem + s->addr;
    u32 bpp = k_bpp[s->fmt];
    if (s->fmt == 0 && !(s->w & 7) && !(s->h & 7)) rgba8_detile(src, dst, s->w, s->h);
    else
    for (u32 y = 0; y < s->h; y++)
        for (u32 x = 0; x < s->w; x++)
            decode_color_px(src + tiled(x, s->h - 1 - y, s->w) * bpp, s->fmt, dst + (y * s->w + x) * 4);
    DkImageView v;
    dkImageViewDefaults(&v, &s->img);
    DkCopyBuf cb = {g_dyn_gpu + off, 0, 0};
    DkImageRect r = {0, 0, 0, s->w, s->h, 1};
    wait_before_overwrite();   // 0.5.1l
    CapOp* co = cap_begin(CAP_SURF_UPLOAD);
    if (co) {
        co->target = s->addr;
        co->w = (u16)s->w;
        co->h = (u16)s->h;
    }
    hz_access(&s->img, 1, HZ_COPY, 0, 0, 0);   // 0.5.1o
    xfer_pre();   // 0.5.1x
    dkCmdBufCopyBufferToImage(g_cmd, &cb, &v, &r, 0);
    xfer_post();
    cap_end(co);
    GPU_WORK();
    g_tex_written |= 2;   // 0.5.1u: written by the copy engine: the wait before the next draw stays full
    s->cpu_dirty = 0;
    surf_written(s);
    MSR_PERF_END(PERF_SURF_UPLOAD);
}

static void surf_readback(Surf* s) {
    if (s->depth || !s->gpu_dirty) { s->gpu_dirty = 0; return; }
    if (in_vram(s->addr, s->bytes)) { surf_store(s); return; }
    MSR_PERF_BEGIN(PERF_READBACK);
    u32 bytes = s->w * s->h * 4;
    if (bytes > RB_SIZE) { s->gpu_dirty = 0; return; }
    DkImageView v;
    dkImageViewDefaults(&v, &s->img);
    DkCopyBuf cb = {g_rb_gpu, 0, 0};
    DkImageRect r = {0, 0, 0, s->w, s->h, 1};
    CapOp* co = cap_begin(CAP_READBACK);
    if (co) {
        co->target = s->addr;
        co->w = (u16)s->w;
        co->h = (u16)s->h;
    }
    hz_access(&s->img, 0, HZ_COPY, 0, 0, 0);   // 0.5.1o
    xfer_pre();   // 0.5.1x
    dkCmdBufCopyImageToBuffer(g_cmd, &v, &r, &cb, 0);
    xfer_post();
    cap_end(co);
    GPU_WORK();
    flush(1);
    armDCacheFlush(g_rb_cpu, bytes);   // drop any stale lines before reading what the GPU wrote
    const u8* src = g_rb_cpu;
    u8* dst = g_mem + s->addr;
    u32 bpp = k_bpp[s->fmt];
    if (s->fmt == 0 && !(s->w & 7) && !(s->h & 7)) rgba8_tile(src, dst, s->w, s->h);
    else
    for (u32 y = 0; y < s->h; y++)
        for (u32 x = 0; x < s->w; x++)
            encode_color_px(dst + tiled(x, s->h - 1 - y, s->w) * bpp, s->fmt, src + (y * s->w + x) * 4);
    s->gpu_dirty = 0;
    MSR_PERF_END(PERF_READBACK);
}

// Out of surface slots or surface memory: every render target goes back to memory (VRAM or guest)
// and the set starts over; they are loaded again from there when next drawn to. Depth buffers start
// cleared (this game clears them every frame).
static u32 g_img_floor;
static void surf_reset_all(void) {
    led_add(LED_SURF_RESET, 1);
    g_x.valid = 0;   // Option A: kept surfaces go
    xc_clear();
    g_why = WHY_RESET;
    for (int k = 0; k < MAX_SURF; k++)
        if (g_surf[k].used && g_surf[k].gpu_dirty) surf_readback(&g_surf[k]);
    g_why = WHY_OTHER;
    flush(1);
    for (int k = 0; k < MAX_SURF; k++) g_surf[k].used = 0;
    g_img_pos = g_img_floor;
    g_bound_color = g_bound_depth = 0;
    msr_receipt("gpu: render target set started over (out of slots or memory)");
}

static Surf* surf_get(u32 addr, u32 w, u32 h, u32 fmt, int depth) {
    Surf* free_s = 0;
    for (int k = 0; k < MAX_SURF; k++) {
        Surf* s = &g_surf[k];
        if (s->used && s->addr == addr && s->w == w && s->h == h && s->depth == depth) { s->fmt = fmt; return s; }
        if (!s->used && !free_s) free_s = s;
    }
    if (!free_s) { surf_reset_all(); free_s = &g_surf[0]; }
    led_add(LED_SURF_NEW, 1);
    Surf* s = free_s;
    DkImageLayoutMaker lm;
    DkImageLayout lay;
    dkImageLayoutMakerDefaults(&lm, g_dev);
    lm.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine | (depth ? 0 : DkImageFlags_UsageLoadStore);
    lm.format = depth ? DkImageFormat_Z24S8 : DkImageFormat_RGBA8_Unorm;
    u32 bytes = depth ? w * h * (fmt == 0 ? 2 : fmt == 3 ? 4 : 3) : w * h * k_bpp[fmt];
    int scaled = scale_fits(w, h) && (depth || in_vram(addr, bytes));
    u32 sw = scaled ? w * g_scale / 2 : w, sh = scaled ? h * g_scale / 2 : h;
    lm.dimensions[0] = sw;
    lm.dimensions[1] = sh;
    dkImageLayoutInitialize(&lay, &lm);
    u32 off = img_alloc(&lay);
    if (off == ~0u) { surf_reset_all(); s = &g_surf[0]; off = img_alloc(&lay); }
    if (off == ~0u) return 0;
    memset(s, 0, sizeof *s);
    IMG_INIT(&s->img, &lay, g_img, off);
    s->used = 1;
    s->addr = addr; s->w = w; s->h = h; s->fmt = fmt; s->depth = depth;
    s->bytes = bytes;
    s->scaled = scaled; s->sw = sw; s->sh = sh;
    s->cpu_dirty = 1;
    surf_written(s);
    if (depth) { s->clear_pending = 1; s->clear_value = 0x00FFFFFFu; }
    msr_log("gpu: new %s surface %08X %ux%u format %u", depth ? "depth" : "color", addr, w, h, fmt);
    return s;
}

static int overlaps(Surf* s, u32 a, u32 n) { return s->used && a < s->addr + s->bytes && s->addr < a + n; }

// A render target in VRAM: image -> the GPU's VRAM, and back.
static void surf_store(Surf* s) {
    pic_overwrite(s->addr, s->bytes);
    g_store_why[g_why]++;
    u32 q[16] = {s->addr - VRAM_BASE, s->w, s->h, s->fmt};
    if (s->scaled) { q[12] = s->sw; q[13] = s->sh; }
    kernel(K_STORE, q, s->w * s->h / 4, &s->img, 0);
    vram_touch(s->addr, s->bytes);
    s->gpu_dirty = 0;
}
static void surf_load(Surf* s) {
    pic_settle(s->addr, s->bytes);
    u32 q[16] = {s->addr - VRAM_BASE, s->w, s->h, s->fmt};
    if (s->scaled) { q[12] = s->sw; q[13] = s->sh; }
    g_bound_color = g_bound_depth = 0;   // the image is written outside the render pass
    kernel(K_LOAD, q, s->sw * s->sh, 0, &s->img);
    s->cpu_dirty = 0;
    surf_written(s);
}

// Everything the GPU drew in [a, a + n) reaches the GPU's VRAM (or guest memory, outside VRAM).
static void store_range_body(u32 a, u32 n);
static void store_range(u32 a, u32 n) {
    pic_settle(a, n);
    store_range_body(a, n);
    g_why = WHY_OTHER;
}
static void store_range_body(u32 a, u32 n) {
    for (int k = 0; k < MAX_SURF; k++)
        if (overlaps(&g_surf[k], a, n) && g_surf[k].gpu_dirty) surf_readback(&g_surf[k]);
}

// About to change [a, a + n) of VRAM on the GPU: render targets there keep what lies outside the
// write (stored first) and will load the result before they are drawn to again.
static void vram_will_write(u32 a, u32 n) {
    pic_overwrite(a, n);
    if (g_why != WHY_CPU_WRITE) g_why = WHY_OVERWRITE;
    store_range(a, n);
    for (int k = 0; k < MAX_SURF; k++) {
        Surf* s = &g_surf[k];
        if (!overlaps(s, a, n) || s->depth) continue;
        s->cpu_dirty = 1;
        s->clear_pending = 0;
    }
}

// The CPU side is about to read [a, a + n): bring guest memory up to date.
static void sync_range(u32 a, u32 n) {
    g_why = WHY_CPU_READ;
    store_range(a, n);
    if (!n || !in_vram(a, n)) return;
    u32 p0 = (a - VRAM_BASE) >> 12, p1 = (a - VRAM_BASE + n - 1) >> 12;
    int stale = 0;
    for (u32 p = p0; p <= p1; p++) stale |= g_cpu_stale[p];
    if (!stale) return;
    flush(1);
    const u8* src = (const u8*)dkMemBlockGetCpuAddr(g_vram);
    for (u32 p = p0; p <= p1; p++)
        if (g_cpu_stale[p]) {
            memcpy(g_mem + VRAM_BASE + (p << 12), src + (p << 12), 4096);
            g_cpu_stale[p] = 0;
        }
}

// ---- textures copied out of scaled render targets ------------------------------------------------
// The game builds each top-screen picture through several full-screen passes: it copies the eye's
// render target into a texture (GX texture copy), draws that texture back into a render target with
// the glow, copies again, and so on (probe frame plan, test 19). Without this the scaler's detail
// would be lost at the first copy, the texture being the native-size copy in VRAM. So a copy of a
// whole scaled target also snapshots its image, and a texture read from exactly that copy is made
// from the snapshot at the scaler's size (k_texup) instead of from VRAM. Any other write to the
// copy's bytes drops it.
#define SHADOW_N 6
#define SHADOW_SLOT (4u << 20)   // a 2x snapshot (480 x 800) and a 2x texture (512 x 1024) fit
typedef struct {
    u32 dst, span, tw, rows, fmt;
    u32 sw, sh;                  // the snapshot's size
    int valid, built;
    u32 tex_h;                   // the texture height it was built for
    DkImage snap, tex;
} Shadow;
static Shadow g_shadow[SHADOW_N];
static DkMemBlock g_shadow_mem;
static unsigned g_shadow_next, g_shadow_used;
static void shadow_written(u32 a, u32 n) {
    for (int k = 0; k < SHADOW_N; k++) {
        Shadow* h = &g_shadow[k];
        if (h->valid && a < h->dst + h->span && h->dst < a + n) h->valid = 0;
    }
}
static int shadow_image(DkImage* img, u32 off, u32 w, u32 h, u32 room) {
    DkImageLayoutMaker lm;
    DkImageLayout lay;
    dkImageLayoutMakerDefaults(&lm, g_dev);
    lm.flags = DkImageFlags_UsageLoadStore | DkImageFlags_Usage2DEngine;
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = w;
    lm.dimensions[1] = h;
    dkImageLayoutInitialize(&lay, &lm);
    if (dkImageLayoutGetSize(&lay) > room || (off & (dkImageLayoutGetAlignment(&lay) - 1))) return 0;
    IMG_INIT(img, &lay, g_shadow_mem, off);
    return 1;
}
// A texture copy just done (its VRAM write recorded): input d[0], output d[1], size, input row
// width and gap, output row width and gap (bytes), the output's span.
static void shadow_capture(const u32* d, u32 size, u32 iw, u32 ig, u32 ow, u32 og, u32 out_span) {
    if (g_scale == 2 || !g_shadow_mem) return;
    Surf* src = 0;
    for (int k = 0; k < MAX_SURF; k++) {
        Surf* t = &g_surf[k];
        if (t->used && !t->depth && t->scaled && t->addr == d[0]) { src = t; break; }
    }
    if (!src || src->cpu_dirty || src->clear_pending) return;
    u32 bpp = k_bpp[src->fmt];
    if (ig || iw != src->w * bpp * 8 || ow != iw || size != src->w * src->h * bpp || (ow + og) % (8 * bpp)) return;
    int slot = -1;
    for (int k = 0; k < SHADOW_N; k++) if (g_shadow[k].dst == d[1]) slot = k;
    if (slot < 0) slot = (int)(g_shadow_next++ % SHADOW_N);
    Shadow* h = &g_shadow[slot];
    h->valid = 0;
    if (h->sw != src->sw || h->sh != src->sh || h->dst != d[1]) {
        if (!shadow_image(&h->snap, slot * SHADOW_SLOT, src->sw, src->sh, SHADOW_SLOT / 2)) return;
        h->sw = src->sw; h->sh = src->sh;
        h->tex_h = 0;
    }
    // a compute copy, like every other step here (test 20 used dkCmdBufCopyImage, the copy engine,
    // and the scaled screens came out dark)
    u32 q[16] = {0};
    q[12] = src->sw; q[13] = src->sh;
    g_bound_color = g_bound_depth = 0;
    kernel(K_IMGCOPY, q, src->sw * src->sh, &src->img, &h->snap);
    h->dst = d[1]; h->span = out_span; h->tw = (ow + og) / (8 * bpp); h->rows = src->h; h->fmt = src->fmt;
    h->built = 0;
    h->valid = 1;
}
// tex_get: the texture at the scaler's size, if [v, ...) is a current copy of a scaled target read
// whole, in the target's own format (PICA texture formats 0 to 4 are the color formats).
static DkImage* shadow_texture(u32 v, u32 fmt, u32 w, u32 h) {
    if (g_scale == 2) return 0;
    for (int k = 0; k < SHADOW_N; k++) {
        Shadow* s = &g_shadow[k];
        if (!s->valid || s->dst != v || s->tw != w || s->fmt != fmt || h < s->rows) continue;
        u32 TW = w * s->sh / s->rows, TH = h * s->sh / s->rows;
        if (!s->built || s->tex_h != h) {
            if (s->tex_h != h) {
                if (!shadow_image(&s->tex, k * SHADOW_SLOT + SHADOW_SLOT / 2, TW, TH, SHADOW_SLOT / 2)) { s->valid = 0; return 0; }
                s->tex_h = h;
            }
            u32 q[16] = {w, h, fmt, s->rows, TW, TH};
            q[12] = s->sw; q[13] = s->sh;
            g_bound_color = g_bound_depth = 0;
            kernel(K_TEXUP, q, TW * TH, &s->snap, &s->tex);
            s->built = 1;
        }
        g_shadow_used++;
        return &s->tex;
    }
    return 0;
}
unsigned dkr_shadow_count(void) { unsigned n = g_shadow_used; g_shadow_used = 0; return n; }

// ---- textures --------------------------------------------------------------------------------------

typedef struct {
    u32 addr, w, h, fmt, used;
    u64 hash;
    unsigned checked_frame;
    DkImage img;
    DkImage* hd;   // the HD texture pack's replacement for these pixels (texpack.c), or 0
} Tex;

#define MAX_TEX 512
static Tex g_tex[MAX_TEX];
static unsigned g_frame;
static DkImage g_lut_img;
static unsigned g_lut_uploaded = ~0u;

static u64 hash_mem(const u8* p, u32 n) {
    u64 h = 0xCBF29CE484222325ull;
    u32 step = n > 0x40000 ? 64 : 8;   // big textures: a sparse check (writes from our own hooks are caught separately)
    for (u32 i = 0; i + 8 <= n; i += step) {
        u64 v;
        memcpy(&v, p + i, 8);
        h = (h ^ v) * 0x100000001B3ull;
    }
    return h;
}

static const u32 k_tex_bits[14] = {32, 24, 16, 16, 16, 16, 16, 8, 8, 8, 4, 4, 4, 8};

static const int k_etc_mod[8][2] = {{2, 8}, {5, 17}, {9, 29}, {13, 42}, {18, 60}, {24, 80}, {33, 106}, {47, 183}};
static void etc1_block(const u8* blk, u8 out[16][4]) {
    u64 w;
    memcpy(&w, blk, 8);
    u32 hi = (u32)(w >> 32), lo = (u32)w;
    int flip = hi & 1, diff = (hi >> 1) & 1;
    for (int x = 0; x < 4; x++)
        for (int y = 0; y < 4; y++) {
            int sub = flip ? (y >= 2) : (x >= 2);
            int r, g, b;
            if (diff) {
                int r0 = (hi >> 27) & 31, g0 = (hi >> 19) & 31, b0 = (hi >> 11) & 31;
                if (sub) { r0 += (int)((hi >> 24) & 7) << 29 >> 29; g0 += (int)((hi >> 16) & 7) << 29 >> 29; b0 += (int)((hi >> 8) & 7) << 29 >> 29; }
                r = (r0 << 3) | (r0 >> 2); g = (g0 << 3) | (g0 >> 2); b = (b0 << 3) | (b0 >> 2);
            } else {
                int s = sub ? 0 : 4;
                r = (hi >> (24 + s)) & 15; g = (hi >> (16 + s)) & 15; b = (hi >> (8 + s)) & 15;
                r |= r << 4; g |= g << 4; b |= b << 4;
            }
            int table = sub ? (hi >> 2) & 7 : (hi >> 5) & 7;
            int i = x * 4 + y;
            int m = k_etc_mod[table][(lo >> i) & 1];
            if ((lo >> (16 + i)) & 1) m = -m;
            u8* o = out[y * 4 + x];
            o[0] = (u8)(r + m < 0 ? 0 : r + m > 255 ? 255 : r + m);
            o[1] = (u8)(g + m < 0 ? 0 : g + m > 255 ? 255 : g + m);
            o[2] = (u8)(b + m < 0 ? 0 : b + m > 255 ? 255 : b + m);
            o[3] = 255;
        }
}

// Decodes a PICA texture into RGBA8 rows, row 0 = t 0 (the bottom row in memory order).
static void decode_texture(const u8* src, u32 fmt, u32 w, u32 h, u8* dst) {
    if (fmt == 12 || fmt == 13) {
        u32 bs = fmt == 13 ? 16 : 8;
        for (u32 ty = 0; ty < h; ty += 8)
            for (u32 tx = 0; tx < w; tx += 8)
                for (u32 sub = 0; sub < 4; sub++) {
                    const u8* blk = src + (((ty / 8) * (w / 8) + tx / 8) * 4 + sub) * bs;
                    u8 px[16][4];
                    etc1_block(blk + (fmt == 13 ? 8 : 0), px);
                    u64 a = 0;
                    if (fmt == 13) memcpy(&a, blk, 8);
                    u32 bx = tx + (sub & 1) * 4, by = ty + (sub >> 1) * 4;
                    for (u32 y = 0; y < 4; y++)
                        for (u32 x = 0; x < 4; x++) {
                            u8* o = dst + ((h - 1 - (by + y)) * w + bx + x) * 4;
                            memcpy(o, px[y * 4 + x], 4);
                            if (fmt == 13) o[3] = (u8)(((a >> (4 * (x * 4 + y))) & 15) * 17);
                        }
                }
        return;
    }
    u32 bits = k_tex_bits[fmt];
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++) {
            u32 t = tiled(x, y, w);
            u8* o = dst + ((h - 1 - y) * w + x) * 4;
            const u8* p = src + (t * bits) / 8;
            switch (fmt) {
            case 0: case 1: case 2: case 3: case 4: decode_color_px(p, fmt, o); break;
            case 5: o[0] = o[1] = o[2] = p[1]; o[3] = p[0]; break;
            case 6: o[0] = p[1]; o[1] = p[0]; o[2] = 0; o[3] = 255; break;
            case 7: o[0] = o[1] = o[2] = p[0]; o[3] = 255; break;
            case 8: o[0] = o[1] = o[2] = 0; o[3] = p[0]; break;
            case 9: o[0] = o[1] = o[2] = (p[0] >> 4) * 17; o[3] = (p[0] & 15) * 17; break;
            case 10: { u8 v = t & 1 ? p[0] >> 4 : p[0] & 15; o[0] = o[1] = o[2] = v * 17; o[3] = 255; break; }
            case 11: { u8 v = t & 1 ? p[0] >> 4 : p[0] & 15; o[0] = o[1] = o[2] = 0; o[3] = v * 17; break; }
            }
        }
}

// ---- HD texture packs (texpack.c) ------------------------------------------------------------------
// Pack textures are uploaded once at boot into their own memory (dkr_texpack_load) and stay there.
// A texture is matched when its pixels are (re)loaded, so the hash is computed only when it changes,
// and only for textures whose size and format some pack texture has.
// Pack textures are BC3 (one byte a pixel) and at most settings.ini hdtex_scale times the original
// size (3 by default: 1536 x 3072 for the font).
#define HD_MEM_LIMIT (512u << 20)      // graphics memory the packs may use; textures past it are skipped
static DkMemBlock g_hd_mem;
static DkImage* g_hd_img;
static u8* g_hd_ok;
static int g_hd_n;
static unsigned g_hd_used;
static volatile int g_hd_on = 1;   // port menu "HD textures": off draws the originals (matches are kept, so on is instant)
void dkr_set_hdtex(int on) { g_hd_on = on != 0; }
#define TEX_OUT(t) ((t)->hd && g_hd_on ? (t)->hd : &(t)->img)

static DkImage* hd_lookup(u32 v, u32 fmt, u32 w, u32 h, int vram) {
    if (!g_hd_n || !texpack_wants(w, h, fmt)) return 0;
    if (vram) sync_range(v, w * h * k_tex_bits[fmt] / 8);   // the GPU's copy of VRAM, if newer
    int i = texpack_match(g_mem + v, fmt, w, h);
    if (i < 0 || !g_hd_ok[i]) return 0;
    if (texpack_first_use(i)) msr_receipt("texpack: using %s (%u of %d pack textures used so far)", texpack_name(i), ++g_hd_used, g_hd_n);
    return &g_hd_img[i];
}

void dkr_texpack_load(const char* dir, int scale) {
    if (scale < 1 || scale > 8) scale = 3;
    int n = texpack_scan(dir, scale);
    if (n <= 0) return;
    g_hd_img = calloc(n, sizeof(DkImage));
    g_hd_ok = calloc(n, 1);
    DkImageLayout* lay = calloc(n, sizeof(DkImageLayout));
    if (!g_hd_img || !g_hd_ok || !lay) { free(lay); return; }
    // one memory block for all of them, laid out first so its size is known
    u64 total = 0, biggest = 0;
    for (int i = 0; i < n; i++) {
        u32 w, h;
        texpack_size(i, &w, &h);
        DkImageLayoutMaker lm;
        dkImageLayoutMakerDefaults(&lm, g_dev);
        lm.format = DkImageFormat_RGBA_BC3;
        lm.dimensions[0] = w;
        lm.dimensions[1] = h;
        dkImageLayoutInitialize(&lay[i], &lm);
        u64 al = dkImageLayoutGetAlignment(&lay[i]), sz = dkImageLayoutGetSize(&lay[i]);
        u64 at = (total + al - 1) & ~(al - 1);
        if (at + sz > HD_MEM_LIMIT) {
            msr_receipt("texpack: over %u MB of HD textures; skipping %ux%u (the original stays)", HD_MEM_LIMIT >> 20, w, h);
            continue;
        }
        g_hd_ok[i] = 1;
        total = at + sz;
        if (texpack_bytes(i) > biggest) biggest = texpack_bytes(i);
    }
    if (!total) { free(lay); return; }
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, g_dev, (total + DK_MEMBLOCK_ALIGNMENT - 1) & ~(u64)(DK_MEMBLOCK_ALIGNMENT - 1));
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    g_hd_mem = dkMemBlockCreate(&mm);
    dkMemBlockMakerDefaults(&mm, g_dev, (biggest + DK_MEMBLOCK_ALIGNMENT - 1) & ~(u64)(DK_MEMBLOCK_ALIGNMENT - 1));
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    DkMemBlock staging = g_hd_mem ? dkMemBlockCreate(&mm) : 0;
    dkMemBlockMakerDefaults(&mm, g_dev, 0x10000);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    DkMemBlock cmdmem = staging ? dkMemBlockCreate(&mm) : 0;
    if (!cmdmem) {
        msr_receipt("texpack: not enough graphics memory for %u MB of HD textures; none loaded", (unsigned)(total >> 20));
        if (staging) dkMemBlockDestroy(staging);
        if (g_hd_mem) dkMemBlockDestroy(g_hd_mem);
        g_hd_mem = 0;
        free(lay);
        return;
    }
    DkCmdBufMaker cm;
    dkCmdBufMakerDefaults(&cm, g_dev);
    DkCmdBuf cmd = dkCmdBufCreate(&cm);
    u64 t0 = armGetSystemTick();
    u64 pos = 0;
    int loaded = 0;
    for (int i = 0; i < n; i++) {
        if (!g_hd_ok[i]) continue;
        u32 w, h;
        texpack_size(i, &w, &h);
        u64 al = dkImageLayoutGetAlignment(&lay[i]);
        pos = (pos + al - 1) & ~(al - 1);
        hz_init(&g_hd_img[i], g_hd_mem, (u32)pos, (u32)dkImageLayoutGetSize(&lay[i]));   // 0.5.1o
        dkImageInitialize(&g_hd_img[i], &lay[i], g_hd_mem, (u32)pos);
        pos += dkImageLayoutGetSize(&lay[i]);
        u8* px = texpack_pixels(i);
        if (!px) { g_hd_ok[i] = 0; continue; }
        memcpy(dkMemBlockGetCpuAddr(staging), px, texpack_bytes(i));
        free(px);
        dkCmdBufClear(cmd);
        dkCmdBufAddMemory(cmd, cmdmem, 0, 0x10000);
        DkImageView iv;
        dkImageViewDefaults(&iv, &g_hd_img[i]);
        DkCopyBuf cb = {dkMemBlockGetGpuAddr(staging), 0, 0};
        DkImageRect r = {0, 0, 0, w, h, 1};
        dkCmdBufCopyBufferToImage(cmd, &cb, &iv, &r, 0);
        DkCmdList list = dkCmdBufFinishList(cmd);
        mutexLock(g_qlock);
        dkQueueSubmitCommands(g_q, list);
        dkQueueFlush(g_q);
        dkQueueWaitIdle(g_q);   // the staging memory is reused for the next texture
        mutexUnlock(g_qlock);
        loaded++;
    }
    dkCmdBufDestroy(cmd);
    dkMemBlockDestroy(cmdmem);
    dkMemBlockDestroy(staging);
    free(lay);
    g_hd_n = n;
    msr_receipt("texpack: %d HD textures uploaded (%u MB, %u ms)", loaded, (unsigned)(total >> 20),
                (unsigned)(armTicksToNs(armGetSystemTick() - t0) / 1000000));
}

// ---- 0.5.1o: the hazard checker ------------------------------------------------------------------
// Shared texture bindings flicker where Per draw does not, and a full wait before every draw stops
// it (run015), yet every copy, upload and VRAM job here already waits before and after it runs, and
// 0.5.1l's and 0.5.1n's waits changed nothing seen. So this checker records, for every image, which
// operation last read it and last wrote it, and in which stretch of GPU work with no wait between
// (a full barrier or the GPU going idle starts a new stretch). An operation that writes an image
// an earlier operation of the same stretch still reads or writes, or reads one an earlier operation
// of the same stretch wrote, is a hazard: nothing made the GPU finish the first before the second.
// Images are compared by memory, so two images over the same bytes count as one. Draws into the
// same render target are ordered by the GPU and are not hazards with each other. Each hazard is
// also marked when a descriptor set was bound between the two (Per draw binds one every draw,
// Shared once a list): those are the ones Per draw hides if binding a set waits. Each new kind of
// hazard goes into the receipt once, in full; the 5 s report counts them all.
static const char* const k_hz_kind[4] = {"draw", "clear", "copy", "VRAM job"};
typedef struct {
    const DkImage* img;
    DkMemBlock mem;
    u32 off, size;
    unsigned rd_e, wr_e;     // the stretch of its last read and last write (0: none)
    unsigned rd_b, wr_b;     // the set-bind count at them
    u8 rd_kind, wr_kind;
    u32 rd_tgt, wr_tgt;      // for draws: the render target's guest address
    u32 rd_n, wr_n;          // the draw's number in its frame
    u64 rd_key, wr_key;      // for draws: the pixel shader key
    unsigned touch_e;        // in the touched list for this stretch
    unsigned gen;            // 0.5.1p: moves whenever the image is set up again (the probe's reference)
    unsigned cgen;           // 0.5.1p: moves whenever anything writes the image (its content version)
    u8 last_wkind;           // 0.5.1p: what wrote it last (HZ_*), and in which probe picture
    unsigned last_wpic;
    u8 probe_seen;           // 0.5.1p: a draw sampled it during the probe (the address map)
} HzImg;
#define HZ_TAB 4096
static HzImg g_hz[HZ_TAB];
static unsigned g_hz_e = 1, g_hz_b = 1;   // the stretch, the set binds
static HzImg* g_hz_touched[512];
static unsigned g_hz_touched_n, g_hz_full, g_hz_accesses;   // g_hz_accesses: per report, proof the checker ran   // g_hz_full: images not tracked, the list full (per report)
static unsigned g_hz_cnt[2][4];           // per report: [no set bind, a set bind between][read after write, write after read, write after write, same draw]
#define HZ_SIG_N 96
static u64 g_hz_sig[HZ_SIG_N];
static unsigned g_hz_sig_n, g_hz_sig_count[HZ_SIG_N];
static HzImg* hz_find(const DkImage* img, int add) {
    u32 h = (u32)(((uintptr_t)img >> 4) * 2654435761u) % HZ_TAB;
    for (u32 k = 0; k < HZ_TAB; k++, h = (h + 1) % HZ_TAB) {
        HzImg* e = &g_hz[h];
        if (e->img == img) return e;
        if (!e->img) {
            if (!add) return 0;
            memset(e, 0, sizeof *e);
            e->img = img;
            return e;
        }
    }
    return 0;
}
static void hz_init(const DkImage* img, DkMemBlock mem, u32 off, u32 size) {
    HzImg* e = hz_find(img, 1);
    if (!e) return;
    e->mem = mem; e->off = off; e->size = size;
    e->rd_e = e->wr_e = 0;   // a new image: what was there before is the old image's
    e->gen++;
}
static void hz_new_stretch(void) {
    g_hz_e++;
    g_hz_touched_n = 0;
}
static void hz_barrier(DkCmdBuf c, DkBarrier m, uint32_t inv) {
    if (c == g_cmd && g_probe_on) probe_event(PEV_BARRIER, (u16)m, 0, inv);
    if (c == g_cmd && m != DkBarrier_None) hz_new_stretch();
    if (c == g_cmd && (m == DkBarrier_Full || m == DkBarrier_Primitives)) g_render_pending = 0;   // 0.5.1x
    if (c == g_cmd && (unsigned)m < 5) {   // 0.5.1u: counted per picture, and per comparison-check entry
        g_bar_n[m]++;
        if (g_chk_rec && g_chk_n && g_chk_ent[g_chk_n - 1].bars[m] < 65535) g_chk_ent[g_chk_n - 1].bars[m]++;
    }
    (dkCmdBufBarrier)(c, m, inv);
}
static void hz_bind_set(DkCmdBuf c) { if (c == g_cmd) { g_hz_b++; if (g_probe_on) probe_event(PEV_BIND, 0, 0, 0); } }
static void hz_idle(void) { hz_new_stretch(); if (g_probe_on) probe_event(PEV_IDLE, 0, 0, 0); }
static void hz_name(const DkImage* img, char* out, size_t n) {
    for (int k = 0; k < MAX_SURF; k++)
        if (img == &g_surf[k].img) {
            Surf* s = &g_surf[k];
            snprintf(out, n, "%s target %08X %ux%u%s", s->depth ? "depth" : "render", s->addr, s->w, s->h, s->scaled ? " (scaled)" : "");
            return;
        }
    for (int k = 0; k < MAX_TEX; k++)
        if (img == &g_tex[k].img) {
            Tex* t = &g_tex[k];
            snprintf(out, n, "texture %08X %ux%u format %u%s", t->addr, t->w, t->h, t->fmt, in_vram(t->addr, 1) ? " (from VRAM)" : "");
            return;
        }
    if (img == &g_lut_img) { snprintf(out, n, "light tables"); return; }
    for (int k = 0; k < SHADOW_N; k++) {
        if (img == &g_shadow[k].snap) { snprintf(out, n, "snapshot of a copy to %08X", g_shadow[k].dst); return; }
        if (img == &g_shadow[k].tex) { snprintf(out, n, "scaled texture of a copy to %08X", g_shadow[k].dst); return; }
    }
    if (g_hd_img && img >= g_hd_img && img < g_hd_img + g_hd_n) { snprintf(out, n, "HD texture %s", texpack_name((int)(img - g_hd_img))); return; }
    snprintf(out, n, "image %p", (const void*)img);
}
static void hz_op(int kind, u32 tgt, u32 dn, u64 key, char* out, size_t n) {
    if (kind == HZ_DRAW) snprintf(out, n, "draw %u of the frame into %08X (pixel shader %016llX)", dn, tgt, (unsigned long long)key);
    else snprintf(out, n, "%s", k_hz_kind[kind]);
}
// One access: write 0 a read, 1 a write. dn and key describe a draw (kind HZ_DRAW).
static void hz_access(const DkImage* img, int write, int kind, u32 tgt, u32 dn, u64 key) {
    if (!img) return;
    chk_access(img, write, kind);   // 0.5.1u: what each comparison-check entry reads and writes
    HzImg* me = hz_find(img, 1);
    if (!me) return;
    g_hz_accesses++;
    if (g_probe_on) probe_event(write ? PEV_WRITE : PEV_READ, (u16)kind, img, tgt);
    if (write) { me->cgen++; me->last_wkind = (u8)kind; me->last_wpic = g_probe_pic; }
    if (me->touch_e != g_hz_e) {
        if (g_hz_touched_n < 512) { me->touch_e = g_hz_e; g_hz_touched[g_hz_touched_n++] = me; }
        else g_hz_full++;
    }
    for (unsigned t = 0; t < g_hz_touched_n; t++) {
        HzImg* o = g_hz_touched[t];
        if (o != me && (!o->mem || o->mem != me->mem || o->off >= me->off + me->size || me->off >= o->off + o->size)) continue;
        int type = -1, okind = 0, bound = 0;
        u32 otgt = 0, odn = 0;
        u64 okey = 0;
        if (o->wr_e == g_hz_e) {   // written earlier in this stretch
            int same_draw = kind == HZ_DRAW && o->wr_kind == HZ_DRAW && o->wr_n == dn && o->wr_tgt == tgt;
            int ordered = write && (kind == HZ_DRAW || kind == HZ_CLEAR) && (o->wr_kind == HZ_DRAW || o->wr_kind == HZ_CLEAR) && o == me;
            if (same_draw && !write) type = 3;
            else if (!same_draw && !ordered) type = write ? 2 : 0;
            if (type >= 0) { okind = o->wr_kind; otgt = o->wr_tgt; odn = o->wr_n; okey = o->wr_key; bound = o->wr_b != g_hz_b; }
        }
        if (type < 0 && write && o->rd_e == g_hz_e) {   // read earlier in this stretch
            int same_draw = kind == HZ_DRAW && o->rd_kind == HZ_DRAW && o->rd_n == dn && o->rd_tgt == tgt;
            type = same_draw ? 3 : 1;
            okind = o->rd_kind; otgt = o->rd_tgt; odn = o->rd_n; okey = o->rd_key; bound = o->rd_b != g_hz_b;
        }
        if (type < 0) continue;
        g_hz_cnt[bound][type]++;
        u64 sig;
        {   // the signature: the two images, the hazard, both kinds, set bind or not, both shaders
            struct { const void* a; const void* b; int t, k, ok, bd; u64 key, okey; } sg;
            memset(&sg, 0, sizeof sg);
            sg.a = img; sg.b = o->img; sg.t = type; sg.k = kind; sg.ok = okind; sg.bd = bound; sg.key = key; sg.okey = okey;
            sig = hash_bytes(&sg, sizeof sg);
        }
        int found = -1;
        for (unsigned s = 0; s < g_hz_sig_n; s++) if (g_hz_sig[s] == sig) { found = (int)s; break; }
        if (found >= 0) { g_hz_sig_count[found]++; continue; }
        if (g_hz_sig_n >= HZ_SIG_N) continue;
        g_hz_sig[g_hz_sig_n] = sig;
        g_hz_sig_count[g_hz_sig_n] = 1;
        g_hz_sig_n++;
        static const char* const tn[4] = {"read after a write", "write after a read", "write after a write", "read and written by one draw"};
        char a[96], b[96], opa[128], opb[128];
        hz_name(img, a, sizeof a);
        hz_name(o->img, b, sizeof b);
        hz_op(kind, tgt, dn, key, opa, sizeof opa);
        hz_op(okind, otgt, odn, okey, opb, sizeof opb);
        msr_receipt("hazard %u: %s, %s: %s %s %s; earlier, %s %s %s (frame %u)",
                    g_hz_sig_n, tn[type], bound ? "only a descriptor set bind between" : "no wait between",
                    opa, write ? "writes" : "reads", a, opb, type == 0 || type == 2 ? "wrote" : "read", b,
                    g_frame);
    }
    if (write) { me->wr_e = g_hz_e; me->wr_b = g_hz_b; me->wr_kind = (u8)kind; me->wr_tgt = tgt; me->wr_n = dn; me->wr_key = key; }
    else { me->rd_e = g_hz_e; me->rd_b = g_hz_b; me->rd_kind = (u8)kind; me->rd_tgt = tgt; me->rd_n = dn; me->rd_key = key; }
}
// the 5 s report (main_nx.c)
void dkr_hz_report(void) {
    unsigned (*c)[4] = g_hz_cnt;
    msr_receipt("  hazards (0.5.1o checker): no wait between: %u read after write, %u write after read, %u write after write, %u in one draw; only a set bind between: %u, %u, %u, %u; %u kinds seen so far; %u accesses not compared (list full); %u accesses checked; %u VRAM jobs used the shared set",
                c[0][0], c[0][1], c[0][2], c[0][3], c[1][0], c[1][1], c[1][2], c[1][3], g_hz_sig_n, g_hz_full, g_hz_accesses, g_kshared_runs);
    g_hz_full = 0;
    g_hz_accesses = 0;
    g_kshared_runs = 0;
    msr_receipt("  guard (0.5.1q): %u submits checked, overwrites of memory unfinished GPU work needed: %u in the dynamic ring, %u in the descriptor slots, %u in command memory; %u spans dropped untracked",
                g_guard_pics_checked, g_guard_hits[0], g_guard_hits[1], g_chunk_guard_hits, g_guard_dropped);
    g_guard_pics_checked = g_guard_hits[0] = g_guard_hits[1] = g_guard_dropped = g_chunk_guard_hits = 0;
    memset(g_hz_cnt, 0, sizeof g_hz_cnt);
    {   // 0.5.1u: waits and descriptor writes per top-screen picture, texture bindings as they are now
        double pics = g_rep_pics ? (double)g_rep_pics : 1.0;
        msr_receipt("  waits (0.5.1u), texture bindings %s, per picture: %.1f full, %.1f fragments, %.1f primitives, %.1f with no wait; light waits before draws: %.1f fragments, %.1f full (after a copy); %.1f image descriptors written",
                    g_desc_shared ? "Shared" : "Per draw", g_bar_n[DkBarrier_Full] / pics, g_bar_n[DkBarrier_Fragments] / pics, g_bar_n[DkBarrier_Primitives] / pics,
                    g_bar_n[DkBarrier_None] / pics, g_light_frag / pics, g_light_full / pics, g_rep_desc_img / pics);
        char t[160];
        chk_fix_text(t, sizeof t);
        msr_receipt("  draw kinds (0.5.1v) per picture: %.1f UI and text, %.1f layer passes, %.1f other; fix: %s, %.1f of its waits per picture",
                    g_cat_n[0] / pics, g_cat_n[1] / pics, g_cat_n[2] / pics, t, g_fix_waits / pics);
        msr_receipt("  late pictures (0.5.1w): %u top-screen pictures, %u came a frame or more late (over 20 ms after the one before), %u two or more (over 36 ms)",
                    g_gap_n, g_gap_late, g_gap_late2);
        g_gap_n = g_gap_late = g_gap_late2 = 0;
        msr_receipt("  Dekopon rules (0.5.1x): %s; per picture: %.1f Primitives waits before a copy, %.1f 3D no-ops after one, %.1f descriptor refreshes, %.1f waits before a draw that samples its own target",
                    g_dk_rules && g_desc_shared ? "on" : "off", g_dkr_prim / pics, g_dkr_nop / pics, g_dkr_desc / pics, g_dkr_fb / pics);
        g_dkr_prim = g_dkr_nop = g_dkr_desc = g_dkr_fb = 0;
        memset(g_cat_n, 0, sizeof g_cat_n);
        g_fix_waits = 0;
        memset(g_bar_n, 0, sizeof g_bar_n);
        g_light_frag = g_light_full = g_rep_pics = g_rep_desc_img = 0;
    }
    if (g_hz_sig_n) {
        char line[512];
        int p = snprintf(line, sizeof line, "  hazard kinds this period (kind: times):");
        int any = 0;
        for (unsigned s = 0; s < g_hz_sig_n && p < (int)sizeof line - 16; s++)
            if (g_hz_sig_count[s]) { p += snprintf(line + p, sizeof line - p, " %u: %u", s + 1, g_hz_sig_count[s]); g_hz_sig_count[s] = 0; any = 1; }
        if (any) msr_receipt("%s", line);
    }
}

// ---- 0.5.1p: the draw probe --------------------------------------------------------------------
// GPU test "Draw probe" (starts as the port menu closes; at least 10 s and 30 Shared pictures, at
// most 20 s). 0.5.1r: the CPU no longer waits for the GPU at each picture (see PROBE_RING). Every draw uses pica_fsh_probe: the general fragment shader plus a few lines that
// write, for the draw, the size, middle texel and four quarter texels of each texture it actually
// sampled, how many fragments it ran, and a mark that it ran at all (pica_fsh.glsl, PROBE). The
// normal shaders are untouched. A picture is the work between two screen latches of either screen.
// Pictures go in turns of three: Per draw, then Shared. Per draw never flickers, so its pictures
// say what each texture looks like and how many fragments each draw makes. Checked for each
// Shared draw:
//   - wrong image: a sampled size differs from what Per draw saw for that image
//   - wrong pixels: the content differs from Per draw's at the same content version, or from the
//     last Per draw content of a texture that Per draw always saw the same (static textures)
//   - missing or cut: far fewer fragments than the same draw (same shader, textures, target, vertex
//     count and vertex bytes) made in Per draw pictures
//   - overwritten: after the GPU is idle, the draw's slots, vertex bytes, index bytes and vertex
//     program copy are hashed again and compared with what was written for it
// The probe tests itself: in its first Shared pictures it points some draws at another draw's
// texture slot and skips some draws, and reports how many of those it caught. Per draw pictures
// are checked the same way, so the method's own error rate is in the log. Also logged: what
// wrote each flagged texture last and when, draws whose target the port redirected (eye reuse),
// an address map of the textures sampled, the targets and the screen buffers with their overlaps,
// and a timeline of every GPU step of the first pictures with findings (probe_timeline.txt).
#define PROBE_DRAWS 4096
#define PROBE_STRIDE 16
#define PROBE_MIN_NS 10000000000ull
#define PROBE_MAX_NS 20000000000ull
#define PROBE_MIN_SHARED 30
#define PROBE_TURN 3
#define PROBE_PLANT_PICS 6     // Shared pictures with planted errors
#define PROBE_REF_N 8192
#define PROBE_SIG_N 8192
#define PROBE_EV_N 32768
#define PROBE_DETAIL_MAX 80
typedef struct {
    u32 tgt, cva, tc, n;
    u64 fk;
    const DkImage* tex[4];
    const DkImage* target;
    unsigned gen[4], cgen[4];
    u32 islot[4], sslot[4];
    u64 dh[4];                 // Shared: hash of the image descriptor written in each slot
    u32 voff, vbytes, ioff, ibytes, poff;
    u64 vh, ih, ph;            // hashes of the vertex bytes, index bytes, vertex program copy at record
    u64 sig;                   // the draw's identity across pictures
    const DkImage* planted;    // planted wrong texture on unit 0 (self-test)
    u8 planted_skip;           // planted skipped draw (self-test)
    u32 ev;                    // its index in the event ring
} ProbeDraw;
typedef struct { const DkImage* img; unsigned gen, cgen; u32 size, center, hash, seen; u8 varies, used, kind; } ProbeRef;
typedef struct { u64 sig; u32 min_frag, max_frag, seen; } ProbeSig;
typedef struct { u32 pic; u16 type, sub; u32 draw; u32 x; const void* a; } ProbeEvent;
static DkMemBlock g_probe_mem;
static u32* g_probe_cpu;
static DkGpuAddr g_probe_gpu;
static volatile int g_probe_req;
static int g_probe_mode, g_probe_saved_shared, g_probe_turn_left;   // mode 0 Per draw, 1 Shared
static unsigned g_probe_shared_pics;
static u64 g_probe_t0, g_probe_pic_t0;
static unsigned g_probe_forced;   // pictures the probe ended itself (no screen swap for 100 ms, or the draw limit near)
// 0.5.1r: four pictures in flight, each with its own part of the probe buffer and its own fence;
// a picture is checked once its fence has passed, so the CPU never waits for the GPU (the condition
// run021 showed the flicker needs). PROBE_PER draws a picture; the shader's index is slot * PROBE_PER + draw.
#define PROBE_RING 4
#define PROBE_PER (PROBE_DRAWS / PROBE_RING)
static ProbeDraw g_pds[PROBE_RING][PROBE_PER];
static ProbeDraw* g_pd = g_pds[0];      // the picture being recorded
static u32 g_pd_n, g_pd_over;
static int g_pslot;                     // its slot
static struct { int pending, mode; unsigned pic; u32 n, over; u64 d0, s0; DkFence fence; } g_pslots[PROBE_RING];
static unsigned g_probe_waits;          // pictures the CPU had to wait for (all four slots in flight)
static ProbeRef g_pref[PROBE_REF_N];      // by (image, setup, content version)
static ProbeRef g_pref_last[PROBE_REF_N]; // by (image, setup): the last Per draw content, and whether it ever changed
static ProbeSig g_psig[PROBE_SIG_N];
static ProbeEvent g_pev[PROBE_EV_N];
static u32 g_pev_n;                       // events written (the ring wraps)
static unsigned g_probe_detail, g_probe_timelines;
static char g_probe_dir[128];
static const DkImage* g_probe_prev_tex0;
static u32 g_probe_prev_islot0;
static const DkImage* g_probe_plant_img;
static int g_probe_plant_skip_next;
static u64 g_probe_prog_hash;
static u32 g_probe_prog_off = ~0u;
// totals: [0] Per draw, [1] Shared
static struct {
    unsigned pics, draws, ran, units, size_checked, content_checked, content_static, uncheckable_novers, uncheckable_varies;
    unsigned wrong_image, wrong_pixels, wrong_static, missing, cut, frag_checked, overwritten_slot, overwritten_vtx, overwritten_idx, overwritten_prog, redirected;
} g_pt[2];
static struct { unsigned img_total, img_caught, img_same_look, img_no_pixels, img_unchecked, skip_total, skip_caught, skip_unchecked; } g_pplant;
static unsigned g_unchk_by_kind[5];       // uncheckable content by the image's last writer (HZ_*, 4 none)


static void probe_event(u16 type, u16 sub, const void* a, u32 x) {
    u32 i = __atomic_fetch_add(&g_pev_n, 1, __ATOMIC_RELAXED) % PROBE_EV_N;
    ProbeEvent* e = &g_pev[i];
    e->pic = g_probe_pic;
    e->type = type;
    e->sub = sub;
    e->draw = g_pd_n;
    e->x = x;
    e->a = a;
}
static unsigned hz_gen(const DkImage* img) { HzImg* e = img ? hz_find(img, 0) : 0; return e ? e->gen : 0; }
static unsigned hz_cgen(const DkImage* img) { HzImg* e = img ? hz_find(img, 0) : 0; return e ? e->cgen : 0; }
static ProbeRef* probe_ref_in(ProbeRef* tab, const DkImage* img, unsigned gen, unsigned cgen, int add) {
    u32 h = (u32)((((uintptr_t)img >> 4) ^ gen * 0x9E3779B9u ^ cgen * 0x85EBCA6Bu) * 2654435761u) % PROBE_REF_N;
    for (u32 k = 0; k < PROBE_REF_N; k++, h = (h + 1) % PROBE_REF_N) {
        ProbeRef* e = &tab[h];
        if (e->used && e->img == img && e->gen == gen && e->cgen == cgen) return e;
        if (!e->used) {
            if (!add) return 0;
            memset(e, 0, sizeof *e);
            e->used = 1;
            e->img = img;
            e->gen = gen;
            e->cgen = cgen;
            return e;
        }
    }
    return 0;
}
static ProbeSig* probe_sig(u64 sig, int add) {
    u32 h = (u32)(sig % PROBE_SIG_N);
    for (u32 k = 0; k < PROBE_SIG_N; k++, h = (h + 1) % PROBE_SIG_N) {
        ProbeSig* e = &g_psig[h];
        if (e->seen && e->sig == sig) return e;
        if (!e->seen) {
            if (!add) return 0;
            e->sig = sig;
            e->min_frag = ~0u;
            e->max_frag = 0;
            return e;
        }
    }
    return 0;
}
static const char* k_hz_wname[5] = {"a draw (render target)", "a clear", "an upload copy", "a VRAM job (decode or copy)", "nothing seen"};
static void probe_img_desc(const DkImage* img, char* out, size_t n) {
    char a[96];
    hz_name(img, a, sizeof a);
    HzImg* e = img ? hz_find(img, 0) : 0;
    if (e && e->cgen) snprintf(out, n, "%s, last written by %s in picture %u (content version %u)", a, k_hz_wname[e->last_wkind < 4 ? e->last_wkind : 4], e->last_wpic, e->cgen);
    else snprintf(out, n, "%s, never written since the probe's checker saw it", a);
}

// Unit 0's handle may be planted with the previous draw's texture slot (self-test). Shared only.
static void probe_plant(DkResHandle th[4], DkImage* const tex[3], const u32* islot, const u32* sslot, u32 tc) {
    if (!(tc & 1) || !tex[0]) return;
    int planting = g_probe_mode == 1 && g_probe_shared_pics < PROBE_PLANT_PICS;
    if (planting && g_probe_prev_tex0 && g_probe_prev_tex0 != tex[0] && g_pd_n % 23 == 5) {
        th[0] = dkMakeTextureHandle(g_probe_prev_islot0, sslot[0]);
        g_probe_plant_img = g_probe_prev_tex0;
    }
    if (planting && g_pd_n % 31 == 11) g_probe_plant_skip_next = 1;
    g_probe_prev_tex0 = tex[0];
    g_probe_prev_islot0 = islot[0];
}
// Called by every draw while the probe runs, just before the draw command: the draw's number for
// the shader, the probe buffer, and what the draw means to do. Returns 1 to skip the draw (self-test).
static int probe_draw(DkImage* const tex[3], u32 tc, u32 tgt, u32 cva, const DkImage* target, u64 fk, u32 n,
                      const u32* islot, const u32* sslot, const DkImageDescriptor* idesc,
                      u32 voff, u32 vbytes, u32 ioff, u32 ibytes) {
    u32 id[4] = {g_pd_n < PROBE_PER ? (u32)g_pslot * PROBE_PER + g_pd_n : 0xFFFFFFFFu, 0, 0, 0};
    DkGpuAddr pu = dkMemBlockGetGpuAddr(g_ubo) + 0x1200;   // after the kernels' and the main thread's
    dkCmdBufPushConstants(g_cmd, pu, 256, 0, 16, id);
    DkBufExtents pb = {pu, 256};
    dkCmdBufBindUniformBuffers(g_cmd, DkStage_Fragment, 3, &pb, 1);
    DkBufExtents ps = {g_probe_gpu, PROBE_DRAWS * PROBE_STRIDE * 4};
    dkCmdBufBindStorageBuffers(g_cmd, DkStage_Fragment, 0, &ps, 1);
    if (g_pd_n >= PROBE_PER) { g_pd_over++; g_probe_plant_img = 0; g_probe_plant_skip_next = 0; return 0; }
    probe_event(PEV_DRAW, (u16)tc, target, tgt);
    ProbeDraw* d = &g_pd[g_pd_n++];
    memset(d, 0, sizeof *d);
    d->ev = g_pev_n - 1;
    d->tgt = tgt;
    d->cva = cva;
    d->tc = tc;
    d->n = n;
    d->fk = fk;
    d->target = target;
    for (int u = 0; u < 4; u++) {
        d->tex[u] = u < 3 ? tex[u] : &g_lut_img;
        if (!d->tex[u]) d->tex[u] = &g_lut_img;   // the draw binds the light tables for a disabled unit
        d->gen[u] = hz_gen(d->tex[u]);
        d->cgen[u] = hz_cgen(d->tex[u]);
        HzImg* hz = hz_find(d->tex[u], 0);
        if (hz && (u == 3 || ((tc >> u) & 1))) hz->probe_seen = 1;
        if (islot) {
            d->islot[u] = islot[u];
            d->sslot[u] = sslot[u];
            d->dh[u] = hash_bytes(&idesc[u], sizeof idesc[u]);
        }
    }
    d->voff = voff; d->vbytes = vbytes; d->ioff = ioff; d->ibytes = ibytes;
    d->vh = vbytes ? hash_bytes(g_dyn_cpu + voff, vbytes) : 0;
    d->ih = ibytes ? hash_bytes(g_dyn_cpu + ioff, ibytes) : 0;
    d->poff = (u32)(g_program_addr - g_dyn_gpu);
    if (d->poff != g_probe_prog_off) { g_probe_prog_off = d->poff; g_probe_prog_hash = hash_bytes(g_dyn_cpu + d->poff, (4096 + 128) * 4); }
    d->ph = g_probe_prog_hash;
    struct { u64 fk; const void* t[3]; unsigned g[3]; u32 tgt, n, tc; u64 vh; } sg;
    memset(&sg, 0, sizeof sg);
    sg.fk = fk; sg.tgt = tgt; sg.n = n; sg.tc = tc; sg.vh = d->vh;
    for (int u = 0; u < 3; u++) { sg.t[u] = d->tex[u]; sg.g[u] = d->gen[u]; }
    d->sig = hash_bytes(&sg, sizeof sg);
    d->planted = g_probe_plant_img;
    g_probe_plant_img = 0;
    d->planted_skip = (u8)g_probe_plant_skip_next;
    g_probe_plant_skip_next = 0;
    return d->planted_skip;
}
static int probe_unit_on(const ProbeDraw* d, int u) { return u == 3 || ((d->tc >> u) & 1); }
static void probe_timeline(unsigned pic, int mode, const char* why) {
    if (!g_probe_dir[0] || g_probe_timelines >= 3) return;
    char path[192];
    snprintf(path, sizeof path, "%s/probe_timeline.txt", g_probe_dir);
    FILE* f = fopen(path, "a");
    if (!f) return;
    g_probe_timelines++;
    fprintf(f, "==== picture %u (%s): %s\n", pic, mode ? "Shared" : "Per draw", why);
    static const char* tn[] = {"reads", "writes", "barrier", "binds a descriptor set", "GPU idle (CPU waited)", "submit", "present", "picture", "draw"};
    static const char* kn[] = {"draw", "clear", "copy", "VRAM job"};
    u32 total = g_pev_n, first = total > PROBE_EV_N ? total - PROBE_EV_N : 0;
    for (u32 i = first; i < total; i++) {
        ProbeEvent* e = &g_pev[i % PROBE_EV_N];
        if (e->pic != pic) continue;
        char a[96] = "";
        if ((e->type == PEV_READ || e->type == PEV_WRITE || e->type == PEV_DRAW) && e->a) hz_name((const DkImage*)e->a, a, sizeof a);
        if (e->type == PEV_READ || e->type == PEV_WRITE)
            fprintf(f, "%6u  after %4u draws  %s %s %s (target %08X)\n", i, e->draw, kn[e->sub < 4 ? e->sub : 0], tn[e->type], a, e->x);
        else if (e->type == PEV_DRAW)
            fprintf(f, "%6u  draw %4u  DRAW into %s (guest %08X), units on %X\n", i, e->draw - 1, a, e->x, e->sub);
        else if (e->type == PEV_BARRIER)
            fprintf(f, "%6u  after %4u draws  barrier mode %u, invalidate %X\n", i, e->draw, e->sub, e->x);
        else if (e->type == PEV_PRESENT)
            fprintf(f, "%6u  after %4u draws  present (main thread) reads screen %u at %08X\n", i, e->draw, e->sub, e->x);
        else
            fprintf(f, "%6u  after %4u draws  %s\n", i, e->draw, tn[e->type < 9 ? e->type : 0]);
    }
    fclose(f);
}
// A picture whose fence has passed: check it, learn from it.
static void probe_picture(int slot) {
    int shared = g_pslots[slot].mode;
    const ProbeDraw* pd = g_pds[slot];
    u32 pdn = g_pslots[slot].n, pover = g_pslots[slot].over;
    unsigned pic = g_pslots[slot].pic;
    const u32* gbase = g_probe_cpu + (size_t)slot * PROBE_PER * PROBE_STRIDE;
    // the overwrite checks hold only while neither ring has come round onto this picture since
    int rings_ok = g_dyn_cycle * DYN_SIZE + g_dyn_pos - g_pslots[slot].d0 < DYN_SIZE && g_gp_s1_now() - g_pslots[slot].s0 < DESC_IMG_N;
    unsigned pic_findings = 0, ran = 0;
    char why[160] = "";
    for (u32 i = 0; i < pdn; i++) {
        const ProbeDraw* d = &pd[i];
        const u32* g = gbase + i * PROBE_STRIDE;
        int did_run = g[15] == i + 1;
        u32 frags = did_run ? g[14] : 0;
        if (d->cva != d->tgt) g_pt[shared].redirected++;
        // overwritten after it was written (the GPU is idle now; a change means the CPU wrote it again)
        if (shared && rings_ok) for (int u = 0; u < 4; u++) {
            u64 now = hash_bytes(g_desc_cpu + (size_t)d->islot[u] * sizeof(DkImageDescriptor), sizeof(DkImageDescriptor));
            if (now != d->dh[u]) { g_pt[1].overwritten_slot++; pic_findings++; if (!why[0]) snprintf(why, sizeof why, "draw %u slot %u overwritten", i, d->islot[u]); }
        }
        if (rings_ok && d->vbytes && hash_bytes(g_dyn_cpu + d->voff, d->vbytes) != d->vh) { g_pt[shared].overwritten_vtx++; pic_findings++; if (!why[0]) snprintf(why, sizeof why, "draw %u vertex bytes overwritten", i); }
        if (rings_ok && d->ibytes && hash_bytes(g_dyn_cpu + d->ioff, d->ibytes) != d->ih) { g_pt[shared].overwritten_idx++; pic_findings++; if (!why[0]) snprintf(why, sizeof why, "draw %u index bytes overwritten", i); }
        if (rings_ok && (i == 0 || d->poff != pd[i - 1].poff)) {
            if (hash_bytes(g_dyn_cpu + d->poff, (4096 + 128) * 4) != d->ph) { g_pt[shared].overwritten_prog++; pic_findings++; if (!why[0]) snprintf(why, sizeof why, "draw %u vertex program copy overwritten", i); }
        }
        // fragments: missing or cut against Per draw's view of the same draw
        if (!shared) {
            ProbeSig* ps = probe_sig(d->sig, 1);
            if (ps) { ps->seen++; if (frags < ps->min_frag) ps->min_frag = frags; if (frags > ps->max_frag) ps->max_frag = frags; }
        } else {
            ProbeSig* ps = probe_sig(d->sig, 0);
            if (ps && ps->min_frag != ~0u && ps->min_frag > 0) {
                g_pt[1].frag_checked++;
                int missing = frags == 0, cut = !missing && frags * 2 < ps->min_frag;
                if (d->planted_skip) {
                    g_pplant.skip_total++;
                    if (missing) g_pplant.skip_caught++;
                } else if (missing || cut) {
                    if (missing) g_pt[1].missing++; else g_pt[1].cut++;
                    pic_findings++;
                    if (!why[0]) snprintf(why, sizeof why, "draw %u %s", i, missing ? "missing" : "cut");
                    if (g_probe_detail < PROBE_DETAIL_MAX) {
                        g_probe_detail++;
                        char t[96];
                        hz_name(d->target, t, sizeof t);
                        msr_receipt("probe: shared picture %u draw %u into %s (pixel shader %016llX, %u vertices) %s: %u fragments, Per draw made %u to %u for the same draw",
                                    pic, i, t, (unsigned long long)d->fk, d->n, missing ? "MADE NO FRAGMENTS" : "CUT SHORT", frags, ps->min_frag, ps->max_frag);
                    }
                }
            } else if (d->planted_skip) { g_pplant.skip_total++; g_pplant.skip_unchecked++; }
        }
        if (!did_run) continue;
        ran++;
        for (int u = 0; u < 4; u++) {
            if (!probe_unit_on(d, u)) continue;
            g_pt[shared].units++;
            u32 size = g[u * 3], center = u < 3 ? g[u * 3 + 1] : 0, hash = u < 3 ? g[u * 3 + 2] : 0;
            if (u == 3) size = g[9];
            int planted = u == 0 && d->planted;
            ProbeRef* lr = probe_ref_in(g_pref_last, d->tex[u], d->gen[u], 0, !shared);   // by image and setup
            ProbeRef* cr = probe_ref_in(g_pref, d->tex[u], d->gen[u], d->cgen[u], !shared); // by content version too
            if (!shared) {   // learn
                if (lr) {
                    if (!lr->seen) { lr->size = size; lr->center = center; lr->hash = hash; }
                    else if (lr->size == size && (lr->center != center || lr->hash != hash)) lr->varies = 1;
                    if (lr->size == size) { lr->center = center; lr->hash = hash; }
                    else if (g_probe_detail < PROBE_DETAIL_MAX) {   // Per draw disagreeing with itself: the method's error
                        g_probe_detail++;
                        g_pt[0].wrong_image++;
                        char a[160];
                        probe_img_desc(d->tex[u], a, sizeof a);
                        msr_receipt("probe: per draw picture %u draw %u unit %d: %s sampled %ux%u, earlier %ux%u (Per draw disagreeing with itself)",
                                    pic, i, u, a, size >> 16, size & 0xFFFF, lr->size >> 16, lr->size & 0xFFFF);
                    }
                    lr->seen++;
                }
                if (cr) {
                    if (!cr->seen) { cr->size = size; cr->center = center; cr->hash = hash; }
                    else if (cr->size == size && (cr->center != center || cr->hash != hash)) { cr->varies = 1; g_pt[0].wrong_pixels++; }
                    cr->seen++;
                }
                continue;
            }
            // check (Shared)
            int bad_image = 0, bad_pixels = 0, bad_static = 0;
            if (lr && lr->seen) { g_pt[1].size_checked++; bad_image = size != lr->size; }
            if (!bad_image && u < 3) {
                if (cr && cr->seen && !cr->varies) { g_pt[1].content_checked++; bad_pixels = center != cr->center || hash != cr->hash; }
                else if (lr && lr->seen && !lr->varies && lr->seen >= 2) { g_pt[1].content_static++; bad_static = center != lr->center || hash != lr->hash; }
                else {
                    if (lr && lr->varies) g_pt[1].uncheckable_varies++; else g_pt[1].uncheckable_novers++;
                    HzImg* hz = hz_find(d->tex[u], 0);
                    g_unchk_by_kind[hz && hz->cgen ? (hz->last_wkind < 4 ? hz->last_wkind : 4) : 4]++;
                }
            }
            int bad = bad_image || bad_pixels || bad_static;
            if (planted) {
                g_pplant.img_total++;
                ProbeRef* pr = probe_ref_in(g_pref_last, d->planted, hz_gen(d->planted), 0, 0);
                if (bad) g_pplant.img_caught++;
                else if (pr && lr && pr->size == lr->size && pr->center == lr->center && pr->hash == lr->hash) g_pplant.img_same_look++;
                else if (!lr || !lr->seen) g_pplant.img_unchecked++;
                continue;
            }
            if (!bad) continue;
            if (bad_image) g_pt[1].wrong_image++; else if (bad_pixels) g_pt[1].wrong_pixels++; else g_pt[1].wrong_static++;
            pic_findings++;
            if (!why[0]) snprintf(why, sizeof why, "draw %u unit %d %s", i, u, bad_image ? "wrong image" : "wrong pixels");
            if (g_probe_detail >= PROBE_DETAIL_MAX) continue;
            g_probe_detail++;
            char a[192], b[192] = "no image Per draw saw", t[96];
            probe_img_desc(d->tex[u], a, sizeof a);
            hz_name(d->target, t, sizeof t);
            const DkImage* got = 0;
            for (u32 k = 0; k < PROBE_REF_N && !got; k++) {   // which image looks like what it got
                ProbeRef* e = &g_pref_last[k];
                if (e->used && e->img != d->tex[u] && e->size == size && (u == 3 || (e->center == center && e->hash == hash))) got = e->img;
            }
            for (u32 k = 0; k < PROBE_REF_N && !got; k++) {
                ProbeRef* e = &g_pref[k];
                if (e->used && e->img != d->tex[u] && e->size == size && e->center == center && e->hash == hash) got = e->img;
            }
            int from = -1;
            if (got) {
                probe_img_desc(got, b, sizeof b);
                for (int j = (int)i - 1; j >= 0 && from < 0; j--)
                    for (int v = 0; v < 4; v++) if (pd[j].tex[v] == got) { from = j; break; }
            }
            ProbeRef* ref = cr && cr->seen ? cr : lr;
            msr_receipt("probe: shared picture %u draw %u into %s (pixel shader %016llX)%s unit %d: %s. Meant %s; Per draw saw %ux%u %08X/%08X; sampled %ux%u %08X/%08X",
                        pic, i, t, (unsigned long long)d->fk, d->cva != d->tgt ? " (target redirected)" : "", u,
                        bad_image ? "WRONG IMAGE" : bad_pixels ? "WRONG PIXELS (same content version)" : "WRONG PIXELS (texture Per draw always saw the same)",
                        a, ref ? ref->size >> 16 : 0, ref ? ref->size & 0xFFFF : 0, ref ? ref->center : 0, ref ? ref->hash : 0,
                        size >> 16, size & 0xFFFF, center, hash);
            msr_receipt("probe:   looks like %s%s; this draw's slots %u %u %u %u, samplers %u %u %u %u",
                        b, from >= 0 ? " (meant by an earlier draw of this picture)" : "",
                        d->islot[0], d->islot[1], d->islot[2], d->islot[3], d->sslot[0], d->sslot[1], d->sslot[2], d->sslot[3]);
            if (from >= 0) msr_receipt("probe:   that draw was %d, %u draws before", from, i - (u32)from);
        }
    }
    g_pt[shared].pics++;
    g_pt[shared].draws += pdn;
    g_pt[shared].ran += ran;
    if (shared) g_probe_shared_pics++;
    if (pic_findings) probe_timeline(pic, shared, why);
    if (pic_findings || pic % 30 == 0)
        msr_receipt("probe: picture %u (%s): %u draws (%u past the limit), %u ran pixels, %u findings%s%s",
                    pic, shared ? "Shared" : "Per draw", pdn, pover, ran, pic_findings, why[0] ? ", first: " : "", why);
}
static void probe_begin_picture(void) {
    g_pd = g_pds[g_pslot];   // the slot is free and its part of the buffer cleared (probe_collect)
    g_pd_n = 0;
    g_pd_over = 0;
    g_probe_prev_tex0 = 0;
    g_probe_prog_off = ~0u;
    g_desc_shared = g_probe_mode;
    g_x.valid = 0;
    g_desc_bound = 0;
    probe_event(PEV_PIC, (u16)g_probe_mode, 0, g_probe_pic);
    g_probe_pic_t0 = msr_now_ns();
    g_pslots[g_pslot].d0 = g_dyn_cycle * DYN_SIZE + g_dyn_pos;
    g_pslots[g_pslot].s0 = g_gp_s1_now();
}
// Check the pictures whose fence has passed (wait: also the ones still in flight), oldest first.
static void probe_collect(int wait) {
    for (int k = 1; k <= PROBE_RING; k++) {
        int sl = (g_pslot + k) % PROBE_RING;   // the oldest first
        if (!g_pslots[sl].pending) continue;
        if (dkFenceWait(&g_pslots[sl].fence, wait ? -1 : 0) != DkResult_Success) continue;
        probe_picture(sl);
        memset(g_probe_cpu + (size_t)sl * PROBE_PER * PROBE_STRIDE, 0, PROBE_PER * PROBE_STRIDE * 4);   // the GPU is done with it
        g_pslots[sl].pending = 0;
    }
}
static u32 probe_tex_bytes(u32 fmt, u32 w, u32 h) {
    static const u8 bits[16] = {32, 24, 16, 16, 16, 16, 16, 8, 8, 8, 4, 4, 4, 8, 0, 0};
    return (u32)((u64)w * h * bits[fmt & 15] / 8);
}
// os/hle_hid_gsp.c's screen buffers (declared once here for the probe and the eye reuse below)
typedef struct { u32 left, right, stride, format; unsigned swaps; } MsrFramebuffer;
extern MsrFramebuffer msr_fb[2];
static void probe_address_map(void) {
    typedef struct { u32 a, b; char name[80]; } Range;
    static Range rs[MAX_TEX + MAX_SURF + 4];
    unsigned n = 0, ntex = 0, nsurf = 0;
    for (int k = 0; k < 2; k++) {
        u32 rows = k ? 320 : 400, bytes = msr_fb[k].stride * rows;
        if (msr_fb[k].left) { rs[n].a = msr_fb[k].left; rs[n].b = msr_fb[k].left + bytes; snprintf(rs[n].name, sizeof rs[n].name, "%s screen buffer (left)", k ? "bottom" : "top"); n++; }
        if (msr_fb[k].right && msr_fb[k].right != msr_fb[k].left) { rs[n].a = msr_fb[k].right; rs[n].b = msr_fb[k].right + bytes; snprintf(rs[n].name, sizeof rs[n].name, "%s screen buffer (right)", k ? "bottom" : "top"); n++; }
    }
    for (int k = 0; k < MAX_SURF; k++) {
        Surf* sf = &g_surf[k];
        if (!sf->used || !sf->bytes) continue;
        rs[n].a = sf->addr; rs[n].b = sf->addr + sf->bytes;
        snprintf(rs[n].name, sizeof rs[n].name, "%s target %08X %ux%u", sf->depth ? "depth" : "render", sf->addr, sf->w, sf->h);
        n++; nsurf++;
    }
    unsigned nfixed = n;
    for (int k = 0; k < MAX_TEX; k++) {
        Tex* t = &g_tex[k];
        if (!t->used || !t->w) continue;
        HzImg* hz = hz_find(&t->img, 0);
        if (!hz || !hz->probe_seen) continue;
        rs[n].a = t->addr; rs[n].b = t->addr + probe_tex_bytes(t->fmt, t->w, t->h);
        snprintf(rs[n].name, sizeof rs[n].name, "texture %08X %ux%u format %u", t->addr, t->w, t->h, t->fmt);
        n++; ntex++;
    }
    msr_receipt("probe: address map: %u screen buffers, %u targets, %u textures sampled during the probe", nfixed - nsurf, nsurf, ntex);
    for (unsigned k = 0; k < nfixed - nsurf; k++) msr_receipt("probe:   %s at %08X to %08X", rs[k].name, rs[k].a, rs[k].b);
    unsigned overlaps = 0;
    for (unsigned i = 0; i < n; i++)
        for (unsigned j = i + 1; j < n; j++) {
            if (i >= nfixed && j >= nfixed) continue;   // texture against texture: not a finding
            if (rs[i].a < rs[j].b && rs[j].a < rs[i].b) {
                overlaps++;
                if (overlaps <= 40) msr_receipt("probe:   OVERLAP: %s [%08X, %08X) and %s [%08X, %08X)", rs[i].name, rs[i].a, rs[i].b, rs[j].name, rs[j].a, rs[j].b);
            }
        }
    msr_receipt("probe: address map: %u overlaps (screen buffers and targets with each other and with the sampled textures)", overlaps);
}
static void probe_report(void) {
    for (int m = 0; m < 2; m++) {
        __typeof__(g_pt[0])* t = &g_pt[m];
        msr_receipt("probe: %s: %u pictures, %u draws, %u ran pixels, %u texture units; sizes checked %u, content checked %u (same version) + %u (static texture), not checkable %u (no Per draw view of that version) + %u (content moves)",
                    m ? "SHARED  " : "PER DRAW", t->pics, t->draws, t->ran, t->units, t->size_checked, t->content_checked, t->content_static, t->uncheckable_novers, t->uncheckable_varies);
        msr_receipt("probe: %s: wrong image %u, wrong pixels %u (same version) + %u (static), draws missing %u, cut short %u (of %u compared), overwritten slots %u, vertex bytes %u, index bytes %u, vertex program %u, redirected targets %u",
                    m ? "SHARED  " : "PER DRAW", t->wrong_image, t->wrong_pixels, t->wrong_static, t->missing, t->cut, t->frag_checked,
                    t->overwritten_slot, t->overwritten_vtx, t->overwritten_idx, t->overwritten_prog, t->redirected);
    }
    msr_receipt("probe: not checkable by last writer: draw %u, clear %u, upload %u, VRAM job %u, none seen %u",
                g_unchk_by_kind[0], g_unchk_by_kind[1], g_unchk_by_kind[2], g_unchk_by_kind[3], g_unchk_by_kind[4]);
    msr_receipt("probe: SELF-TEST: planted wrong textures %u: caught %u, looked the same as the right one %u, not checkable %u; planted skipped draws %u: caught %u, not checkable %u",
                g_pplant.img_total, g_pplant.img_caught, g_pplant.img_same_look, g_pplant.img_unchecked, g_pplant.skip_total, g_pplant.skip_caught, g_pplant.skip_unchecked);
    probe_address_map();
}
static void probe_frame(int screen);
// At the start of every draw (nothing of it recorded yet, so a flush is safe): end the picture here
// when no screen swapped for 100 ms or the draw limit is near, so a scene where the game stops
// swapping (a still pause screen) neither stalls the probe nor overflows it.
static void probe_safe_point(void) {
    if (g_pd_n >= PROBE_PER - 64 || msr_now_ns() - g_probe_pic_t0 > 100000000ull) {
        g_probe_forced++;
        probe_frame(-1);
    }
}
// At each latch of either screen (the graphics thread), or -1 from probe_safe_point.
static void probe_frame(int screen) {
    if (g_probe_req && !g_probe_on) {
        g_probe_req = 0;
        if (!g_probe_mem) { msr_receipt("probe: no probe buffer, not run"); return; }
        g_probe_saved_shared = g_desc_shared;
        memset(g_pref, 0, sizeof g_pref);
        memset(g_pref_last, 0, sizeof g_pref_last);
        memset(g_psig, 0, sizeof g_psig);
        memset(g_pt, 0, sizeof g_pt);
        memset(&g_pplant, 0, sizeof g_pplant);
        memset(g_unchk_by_kind, 0, sizeof g_unchk_by_kind);
        for (u32 k = 0; k < HZ_TAB; k++) g_hz[k].probe_seen = 0;
        g_probe_detail = 0;
        g_probe_timelines = 0;
        g_probe_shared_pics = 0;
        g_probe_pic = 0;
        g_pev_n = 0;
        g_probe_forced = 0;
        g_probe_mode = 0;
        g_probe_turn_left = PROBE_TURN;
        g_probe_waits = 0;
        flush(1);   // once, at the start: the buffer is cleared with the GPU idle
        memset(g_probe_cpu, 0, PROBE_DRAWS * PROBE_STRIDE * 4);
        memset(g_pslots, 0, sizeof g_pslots);
        g_pslot = 0;
        probe_begin_picture();
        g_probe_t0 = msr_now_ns();
        g_probe_on = 1;
        msr_receipt("probe: started (10 to 20 s; pictures in turns of %d, Per draw then Shared; the first %d Shared pictures carry planted errors)", PROBE_TURN, PROBE_PLANT_PICS);
        return;
    }
    if (!g_probe_on) return;
    probe_event(PEV_SUBMIT, (u16)screen, 0, 0);
    if (screen < 0) flush(0);   // a latch has flushed already; the probe's own boundary submits here
    // the picture is in flight: check it once its fence passes (deko3d flushes L2 at each submit)
    g_pslots[g_pslot].pending = 1;
    g_pslots[g_pslot].mode = g_probe_mode;
    g_pslots[g_pslot].pic = g_probe_pic;
    g_pslots[g_pslot].n = g_pd_n;
    g_pslots[g_pslot].over = g_pd_over;
    g_pslots[g_pslot].fence = g_last_fence;
    g_probe_pic++;
    probe_collect(0);
    u64 el = msr_now_ns() - g_probe_t0;
    if ((el >= PROBE_MIN_NS && g_probe_shared_pics >= PROBE_MIN_SHARED) || el >= PROBE_MAX_NS) {
        probe_collect(1);   // the last pictures in flight
        g_probe_on = 0;
        g_desc_shared = g_probe_saved_shared;
        g_x.valid = 0;
        g_desc_bound = 0;
        msr_receipt("probe: done after %.1f s (%u pictures ended by the probe itself: no screen swap for 100 ms, or the draw limit near; the CPU waited for the GPU %u times, only when four pictures were in flight)", el / 1e9, g_probe_forced, g_probe_waits);
        probe_report();
        return;
    }
    if (--g_probe_turn_left <= 0) { g_probe_mode ^= 1; g_probe_turn_left = PROBE_TURN; }
    g_pslot = (g_pslot + 1) % PROBE_RING;
    if (g_pslots[g_pslot].pending) {   // all four in flight: wait for the oldest (rare; pacing keeps two)
        g_probe_waits++;
        dkFenceWait(&g_pslots[g_pslot].fence, -1);
        probe_collect(0);
    }
    probe_begin_picture();
}

static void tex_create(Tex* t, u32 w, u32 h) {
    led_add(LED_TEX_NEW, 1);
    DkImageLayoutMaker lm;
    DkImageLayout lay;
    dkImageLayoutMakerDefaults(&lm, g_dev);
    lm.flags = DkImageFlags_UsageLoadStore;   // VRAM textures are decoded into it by a compute shader
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = w;
    lm.dimensions[1] = h;
    dkImageLayoutInitialize(&lay, &lm);
    u32 off = img_alloc_in(&g_tex_pos, IMG_SIZE, &lay);
    if (off == ~0u) {   // out of texture memory: drop every texture and start again
        flush(1);
        for (int k = 0; k < MAX_TEX; k++) g_tex[k].used = 0;
        g_tex_pos = SURF_REGION;
        off = img_alloc_in(&g_tex_pos, IMG_SIZE, &lay);
    }
    IMG_INIT(&t->img, &lay, g_img, off);
}

static DkImage* tex_get(u32 paddr, u32 fmt, u32 w, u32 h) {
    u32 v = pica_vaddr(paddr);
    if (!v || !w || !h || fmt > 13) return 0;
    u32 size = w * h * k_tex_bits[fmt] / 8;
    int vr = in_vram(v, size);
    g_why = WHY_TEX;
    if (vr) store_range(v, size);
    else sync_range(v, size);
    Tex* hit = 0, *free_t = 0;
    for (int k = 0; k < MAX_TEX; k++) {
        Tex* t = &g_tex[k];
        if (t->used && t->addr == v && t->w == w && t->h == h && t->fmt == fmt) { hit = t; break; }
        if (!t->used && !free_t) free_t = t;
    }
    if (vr) {
        DkImage* sht = shadow_texture(v, fmt, w, h);
        if (sht) return sht;
    }
    if (vr) {   // decoded on the GPU from its VRAM whenever those pages changed
        u32 ver = vram_version(v, size);
        if (hit && hit->hash == ver && hit->checked_frame != ~0u) return TEX_OUT(hit);
        if (!hit) {
            if (!free_t) {
                flush(1);
                for (int k = 0; k < MAX_TEX; k++) g_tex[k].used = 0;
                g_tex_pos = SURF_REGION;
                free_t = &g_tex[0];
            }
            hit = free_t;
            memset(hit, 0, sizeof *hit);
            hit->used = 1; hit->addr = v; hit->w = w; hit->h = h; hit->fmt = fmt;
            tex_create(hit, w, h);
        }
        hit->hash = ver;
        hit->checked_frame = g_frame;
        u32 q[16] = {v - VRAM_BASE, w, h, fmt};
        kernel(K_TEXDECODE, q, w * h, 0, &hit->img);
        g_tex_changes++;
        hit->hd = hd_lookup(v, fmt, w, h, 1);
        return TEX_OUT(hit);
    }
    if (hit && hit->checked_frame == g_frame) return TEX_OUT(hit);
    u64 hs = hash_mem(g_mem + v, size);
    if (hit && hit->hash == hs) { hit->checked_frame = g_frame; return TEX_OUT(hit); }
    if (hit) wait_before_overwrite();   // 0.5.1l: new pixels into an image earlier draws may still sample
    if (!hit) {
        if (!free_t) {   // table full: start the texture cache over
            flush(1);
            for (int k = 0; k < MAX_TEX; k++) g_tex[k].used = 0;
            g_tex_pos = SURF_REGION;
            free_t = &g_tex[0];
        }
        hit = free_t;
        memset(hit, 0, sizeof *hit);
        hit->used = 1; hit->addr = v; hit->w = w; hit->h = h; hit->fmt = fmt;
        tex_create(hit, w, h);
    }
    hit->hash = hs;
    hit->checked_frame = g_frame;
    MSR_PERF_BEGIN(PERF_TEX_UPLOAD);
    u64 tl0 = armGetSystemTick();
    u32 off = dyn_alloc(w * h * 4, 256);
    decode_texture(g_mem + v, fmt, w, h, g_dyn_cpu + off);
    MSR_PERF_END(PERF_TEX_UPLOAD);
    led_add(LED_TEX_LOADS, 1); led_add(LED_TEX_BYTES, w * h * 4); led_add(LED_TEX_LOAD_NS, armTicksToNs(armGetSystemTick() - tl0));
    DkImageView iv;
    dkImageViewDefaults(&iv, &hit->img);
    DkCopyBuf cb = {g_dyn_gpu + off, 0, 0};
    DkImageRect r = {0, 0, 0, w, h, 1};
    CapOp* co = cap_begin(CAP_TEX_UPLOAD);
    if (co) {
        co->target = v;
        co->w = (u16)w;
        co->h = (u16)h;
        co->n = fmt;
    }
    hz_access(&hit->img, 1, HZ_COPY, 0, 0, 0);   // 0.5.1o
    xfer_pre();   // 0.5.1x
    dkCmdBufCopyBufferToImage(g_cmd, &cb, &iv, &r, 0);
    xfer_post();
    cap_end(co);
    GPU_WORK();
    g_tex_written |= 2;   // 0.5.1u: written by the copy engine: the wait before the next draw stays full
    g_tex_changes++;
    hit->hd = hd_lookup(v, fmt, w, h, 0);
    return TEX_OUT(hit);
}

static void lut_update(void) {
    if (g_lut_uploaded == pica_lut_version) return;
    g_lut_uploaded = pica_lut_version;
    u32 off = dyn_alloc(256 * 24 * 8, 256);
    memcpy(g_dyn_cpu + off, pica_lut, 256 * 24 * 8);
    DkImageView iv;
    dkImageViewDefaults(&iv, &g_lut_img);
    DkCopyBuf cb = {g_dyn_gpu + off, 0, 0};
    DkImageRect r = {0, 0, 0, 256, 24, 1};
    wait_before_overwrite();   // 0.5.1l: the light tables are one image, written over each change
    CapOp* co = cap_begin(CAP_LUT_UPLOAD);
    hz_access(&g_lut_img, 1, HZ_COPY, 0, 0, 0);   // 0.5.1o
    xfer_pre();   // 0.5.1x
    dkCmdBufCopyBufferToImage(g_cmd, &cb, &iv, &r, 0);
    xfer_post();
    cap_end(co);
    GPU_WORK();
    g_tex_written |= 2;   // 0.5.1u: written by the copy engine: the wait before the next draw stays full
}

// ---- submission ----------------------------------------------------------------------------------

static unsigned g_program_uploaded = ~0u;
static unsigned g_flushes;

// Command memory is handed to the command buffer in 256 KB chunks around a ring. Each submitted
// list's chunks carry the fence signalled after it, and a chunk is reused only after that fence.
static DkFence g_chunk_fence[CMD_CHUNKS];
static u8 g_chunk_pending[CMD_CHUNKS];
static u32 g_chunk_next, g_list_chunks[CMD_CHUNKS], g_list_n;
static DkFence g_seg_fence[DYN_SEGS];
static u8 g_seg_pending[DYN_SEGS];

static unsigned g_chunk_list[CMD_CHUNKS];   // 0.5.1r: the list (g_flushes + 1) a chunk was last added to
static void cmd_add_chunk(void) {
    u32 c = g_chunk_next;
    g_chunk_next = (c + 1) % CMD_CHUNKS;
    if (g_chunk_pending[c]) { dkFenceWait(&g_chunk_fence[c], -1); g_chunk_pending[c] = 0; }
    // 0.5.1r: the overwrite guard for command memory. A chunk the current list already holds, or
    // one that was in a list beyond the ones tracked (g_list_chunks full), is about to be written
    // over with no wait for the GPU.
    if (g_chunk_list[c] == g_flushes + 1) {
        g_chunk_guard_hits++;
        if (g_guard_logged < 40) { g_guard_logged++; msr_receipt("guard: OVERWRITE: command memory chunk %u reused inside its own list (list %u)", c, g_flushes); }
    }
    g_chunk_list[c] = g_flushes + 1;
    if (g_list_n >= CMD_CHUNKS) {
        g_chunk_guard_hits++;
        if (g_guard_logged < 40) { g_guard_logged++; msr_receipt("guard: OVERWRITE risk: list %u holds more chunks than are tracked; chunk %u gets no fence", g_flushes, c); }
    }
    dkCmdBufAddMemory(g_cmd, g_cmdmem, c * CMD_CHUNK, CMD_CHUNK);
    if (g_list_n < CMD_CHUNKS) g_list_chunks[g_list_n++] = c;
    // 0.5.1u: the comparison check replays the picture's command memory after it: none of it may come round again
    if (g_chk_rec && ++g_chk_chunks >= CMD_CHUNKS - 2 && !g_chk_bad) { g_chk_bad = 1; g_chk_why = "its commands filled the command memory ring"; }
}
static void cmd_out_of_memory(void* user, DkCmdBuf cmd, size_t need) { (void)user; (void)cmd; (void)need; cmd_add_chunk(); }

static u64 g_t_flush;
static void flush_body(int wait);
static void flush(int wait) { led_add(LED_FLUSHES, 1); u64 t0 = armGetSystemTick(); flush_body(wait); g_t_flush += armGetSystemTick() - t0; }
static void flush_body(int wait) {
    if (g_shared_test == 14 && g_desc_shared) wait = 1;   // 0.5.1r GPU test "Shared: idle each submit"
    ts_mark(TS_NONE);   // the end of the list's last segment
    u64 lk0 = armTicksToNs(armGetSystemTick());
    mutexLock(g_qlock);
    {
        u64 lw = armTicksToNs(armGetSystemTick()) - lk0;
        if (lw > g_qlock_wait_max_ns) g_qlock_wait_max_ns = lw;
    }
    if (g_chk_rec) chk_submit(wait);   // 0.5.1u: the comparison check's entries, in order
    else dkQueueSubmitCommands(g_q, dkCmdBufFinishList(g_cmd));
    pic_publish();   // under the queue lock: the main thread's present goes after this submit
    dkQueueSignalFence(g_q, &g_last_fence, false);
    guard_picture_end(&g_last_fence);   // 0.5.1q: the overwrite guard (see guard_write)
    dkQueueFlush(g_q);
    if (wait) { MSR_PERF_BEGIN(PERF_GPU_WAIT); u64 w0 = armGetSystemTick(); dkQueueWaitIdle(g_q); MSR_PERF_END(PERF_GPU_WAIT); led_add(LED_POOL_WAIT_NS, armTicksToNs(armGetSystemTick() - w0)); }
    mutexUnlock(g_qlock);
    for (u32 k = 0; k < g_list_n; k++) {
        g_chunk_fence[g_list_chunks[k]] = g_last_fence;
        g_chunk_pending[g_list_chunks[k]] = !wait;
    }
    if (!g_chk_rec) {   // 0.5.1u: while the check records, the lists stay (cleared after its replays)
        g_list_n = 0;
        dkCmdBufClear(g_cmd);
        cmd_add_chunk();
    }
    if (wait) for (u32 k = 0; k < DYN_SEGS; k++) g_seg_pending[k] = 0;   // the GPU is idle
    g_draws_since_flush = 0;
    g_flushes++;
    g_bound_color = g_bound_depth = 0;   // bindings do not carry over a new command list
    draw_state_forget();
    g_ts_seg = TS_START;
    ts_mark(TS_NONE);   // the GPU reaching this list: the time since the last one was not the game's
    ts_collect();
}

static void dyn_next_segment(void) {
    flush(0);   // everything using this segment is submitted; its fence marks when it is free
    g_seg_fence[g_dyn_seg] = g_last_fence;
    g_seg_pending[g_dyn_seg] = 1;
    g_dyn_seg = (g_dyn_seg + 1) % DYN_SEGS;
    if (g_chk_rec && ++g_chk_dyn_moves >= DYN_SEGS - 1 && !g_chk_bad) { g_chk_bad = 1; g_chk_why = "it went round the dynamic ring"; }   // 0.5.1u
    if (!g_dyn_seg) g_dyn_cycle++;   // 0.5.1q: the guard's count of ring wraps
    if (g_seg_pending[g_dyn_seg]) { dkFenceWait(&g_seg_fence[g_dyn_seg], -1); g_seg_pending[g_dyn_seg] = 0; }
    g_dyn_pos = g_dyn_seg * DYN_SEG;
    g_program_uploaded = ~0u;   // the program copy lived in the segment left behind
}

static unsigned g_ab_draws;   // draws recorded (A/B's draws a picture; dk_draw counts them)

// ---- 0.5.1j: frame capture, trace and A/B texture bindings (port menu GPU test) --------------------
// Each step has 6 report slots: timestamps before and after, then for draws the fragment shader
// invocations (pixels shaded) and the samples that passed the depth test, before and after. The
// files go into this run's log folder (dkr_set_run_dir).
#define CAP_SLOTS 6
static char g_cap_dir[128] = "sdmc:/switch/albw-nx";
void dkr_set_run_dir(const char* dir) {
    snprintf(g_cap_dir, sizeof g_cap_dir, "%s", dir);
    snprintf(g_probe_dir, sizeof g_probe_dir, "%s", dir);   // 0.5.1p: the draw probe's timeline file
}
static DkMemBlock g_cap_mem;
static CapOp* g_cap_ops;
static u32 g_cap_n;
static volatile int g_cap_req;      // 1 capture, 2 trace (both passes): armed by the port menu, started at the next top-screen picture
static int g_cap_left, g_cap_frame, g_cap_trace, g_cap_pass;
static unsigned g_cap_flushes;
// Trace: the CPU side of each picture (the graphics thread's time from latch to latch, and how long
// it waited there for the GPU)
static u64 g_cap_latch_ns[CAP_FRAMES + 2], g_cap_wait_ns[CAP_FRAMES + 2];
static u64 g_last_latch_wait;   // the frame pacing wait at the last top-screen latch
static volatile int g_desc_menu = 0;   // what the Texture bindings row asks for (the trace and A/B go back to it)
static int g_ab_on;   // A/B bindings running (see ab_frame)
static void cap_stamp(u32 slot) {
    dkCmdBufReportCounter(g_cmd, DkCounter_Timestamp, dkMemBlockGetGpuAddr(g_cap_mem) + slot * 16);
}
static CapOp* cap_begin(int kind) {
    if (g_cap_left <= 0 || !g_cap_ops || g_cap_n >= CAP_MAX) return 0;
    u32 i = g_cap_n++;
    if (g_cap_trace) {   // no barriers: when the GPU's front end reached the step
        dkCmdBufReportCounter(g_cmd, DkCounter_TimestampPipelineTop, dkMemBlockGetGpuAddr(g_cap_mem) + CAP_SLOTS * i * 16);
    } else {
        dkCmdBufBarrier(g_cmd, DkBarrier_Full, 0);
        cap_stamp(CAP_SLOTS * i);
    }
    if (kind == CAP_DRAW && !g_cap_trace) {
        DkGpuAddr a = dkMemBlockGetGpuAddr(g_cap_mem) + (CAP_SLOTS * i + 2) * 16;
        dkCmdBufReportCounter(g_cmd, DkCounter_FragmentShaderInvocations, a);
        dkCmdBufReportCounter(g_cmd, DkCounter_SamplesPassed, a + 32);
    }
    CapOp* o = &g_cap_ops[i];
    memset(o, 0, sizeof *o);
    o->kind = (u8)kind;
    o->frame = (u8)g_cap_frame;
    o->list_start = g_cap_flushes != g_flushes;
    g_cap_flushes = g_flushes;
    o->pre = g_cap_pre;
    g_cap_pre = 0;
    return o;
}
static void cap_end(CapOp* o) {
    if (!o) return;
    u32 i = (u32)(o - g_cap_ops);
    if (g_cap_trace) {   // when the step and everything before it finished
        cap_stamp(CAP_SLOTS * i + 1);
        return;
    }
    dkCmdBufBarrier(g_cmd, DkBarrier_Full, 0);
    cap_stamp(CAP_SLOTS * i + 1);
    if (o->kind == CAP_DRAW) {
        DkGpuAddr a = dkMemBlockGetGpuAddr(g_cap_mem) + (CAP_SLOTS * i + 3) * 16;
        dkCmdBufReportCounter(g_cmd, DkCounter_FragmentShaderInvocations, a);
        dkCmdBufReportCounter(g_cmd, DkCounter_SamplesPassed, a + 32);
    }
}
static const char* cap_kind_name(int k) {
    static const char* kn[K_COUNT] = {"fill", "copy", "transfer", "store", "load", "texdecode", "screen", "transfer_img",
                                      "copy_img", "hires", "texup", "imgcopy", "dump", "fbpic", "picstore", "picscreen"};
    if (k == CAP_DRAW) return "draw";
    if (k >= CAP_KERNEL0 && k < CAP_KERNEL0 + K_COUNT) return kn[k - CAP_KERNEL0];
    switch (k) {
    case CAP_VRAM_UPLOAD: return "vram_upload";
    case CAP_SURF_UPLOAD: return "surf_upload";
    case CAP_TEX_UPLOAD: return "tex_upload";
    case CAP_LUT_UPLOAD: return "lut_upload";
    case CAP_READBACK: return "readback";
    case CAP_DMA: return "dma";
    case CAP_CLEAR: return "clear";
    case CAP_EMPTY: return "empty";
    }
    return "other";
}
static void cap_start(void) {
    g_cap_trace = g_cap_req == 2;
    g_cap_req = 0;
    g_cap_flushes = g_flushes;
    if (!g_cap_mem) {
        DkMemBlockMaker mm;
        dkMemBlockMakerDefaults(&mm, g_dev, CAP_MAX * CAP_SLOTS * 16);
        mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
        g_cap_mem = dkMemBlockCreate(&mm);
    }
    if (!g_cap_ops) g_cap_ops = (CapOp*)malloc(CAP_MAX * sizeof(CapOp));
    if (!g_cap_mem || !g_cap_ops) {
        msr_receipt("capture: out of memory, not started");
        return;
    }
    // the trace's first pass with a set per draw, its second with the shared set (same place, back to back)
    if (g_cap_trace) {
        g_desc_shared = g_cap_pass == 1;
        g_x.valid = 0;
        g_desc_bound = 0;
    }
    memset(dkMemBlockGetCpuAddr(g_cap_mem), 0, CAP_MAX * CAP_SLOTS * 16);
    g_cap_n = 0;
    g_cap_frame = 0;
    g_cap_pre = 0;
    g_cap_left = CAP_FRAMES;
    msr_receipt("%s: started (%d top-screen pictures, 3D screen at %d.%dx, texture bindings %s)", g_cap_trace ? "trace" : "capture",
                CAP_FRAMES, g_scale / 2, g_scale & 1 ? 5 : 0, g_desc_shared ? "shared" : "per draw");
}

// Trace: a step whose front-end time is not before the previous step's finish time waited for it
// ("in a row"); one far after it found the GPU with nothing to do (the CPU had not sent it yet).
static void trace_finish(void) {
    const u8* base = (const u8*)dkMemBlockGetCpuAddr(g_cap_mem);
    const char* mode = g_desc_shared ? "shared" : "per_draw";
    char path[192];
    snprintf(path, sizeof path, "%s/trace_%s.csv", g_cap_dir, mode);
    FILE* f = fopen(path, "w");
    if (f) {
        fprintf(f, "# ALBW-nx trace: %u steps over %d top-screen pictures, 3D screen at %d.%dx, texture bindings %s\n", g_cap_n, CAP_FRAMES,
                g_scale / 2, g_scale & 1 ? 5 : 0, mode);
        fprintf(f, "frame,kind,front_us,finish_us,after_prev_finish_us,list_start,set_bound_before,barrier_before,target_bound_before,target,larger,shader,lit,count\n");
    }
    double t_first = 0, prev_finish = 0, busy = 0, idle = 0, inrow_n = 0, overlap_n = 0;
    double last_end = 0;
    unsigned inrow_kind[CAP_KINDS] = {0}, list_starts = 0;
    // by what was recorded before the step: [0] waited, [1] did not; causes: set, barrier, target, list start, none of them
    unsigned cause_n[2][5] = {{0}};
    double cause_wait_us[5] = {0};   // gap between the previous finish and this step's start, for the steps that waited
    for (u32 i = 0; i < g_cap_n; i++) {
        const CapOp* o = &g_cap_ops[i];
        const u8* sl = base + CAP_SLOTS * i * 16;
        u64 a = *(volatile const u64*)(sl + 8), b = *(volatile const u64*)(sl + 16 + 8);
        if (!a || !b) continue;
        double ta = dkTimestampToNs(a) / 1000.0, tb = dkTimestampToNs(b) / 1000.0;
        if (!t_first) t_first = ta;
        ta -= t_first;
        tb -= t_first;
        double after = prev_finish ? ta - prev_finish : 0;
        if (prev_finish) {
            int waited = after >= -1.0;
            if (waited) {
                inrow_n++;
                if (o->kind < CAP_KINDS) inrow_kind[o->kind]++;
            }
            else overlap_n++;
            if (after > 20.0) idle += after;
            int any = 0;
            for (int c = 0; c < 4; c++) {
                int has = c == 3 ? o->list_start : (o->pre >> c) & 1;
                if (!has) continue;
                any = 1;
                cause_n[waited ? 0 : 1][c]++;
                if (waited && after > 0) cause_wait_us[c] += after;
            }
            if (!any) {
                cause_n[waited ? 0 : 1][4]++;
                if (waited && after > 0) cause_wait_us[4] += after;
            }
        }
        if (o->list_start) list_starts++;
        double s0 = ta > last_end ? ta : last_end;   // busy time: the union of [front, finish]
        if (tb > s0) busy += tb - s0;
        if (tb > last_end) last_end = tb;
        if (f)
            fprintf(f, "%u,%s,%.1f,%.1f,%.1f,%u,%u,%u,%u,%08X,%u,%016llX,%u,%u\n", o->frame, cap_kind_name(o->kind), ta, tb, after, o->list_start,
                    o->pre & CAP_PRE_SET ? 1 : 0, o->pre & CAP_PRE_BARRIER ? 1 : 0, o->pre & CAP_PRE_TARGET ? 1 : 0,
                    (unsigned)o->target, o->scaled, (unsigned long long)o->key, o->lit, (unsigned)o->n);
        prev_finish = tb;
    }
    if (f) {
        fprintf(f, "# frames: frame,graphics_thread_latch_to_latch_us,waited_for_gpu_at_latch_us\n");
        for (int k = 1; k <= CAP_FRAMES; k++)
            fprintf(f, "#f,%d,%.1f,%.1f\n", k, (g_cap_latch_ns[k] - g_cap_latch_ns[k - 1]) / 1000.0, g_cap_wait_ns[k] / 1000.0);
        fclose(f);
    }
    double cpu = 0, wait = 0;
    for (int k = 1; k <= CAP_FRAMES; k++) {
        cpu += (g_cap_latch_ns[k] - g_cap_latch_ns[k - 1]) / 1e6;
        wait += g_cap_wait_ns[k] / 1e6;
    }
    msr_receipt("trace: %u steps saved to %s%s (texture bindings %s)", g_cap_n, path, f ? "" : " (could not write the file)", mode);
    if (g_cap_n >= CAP_MAX) msr_receipt("trace:   the step list filled up (%d): the last pictures are missing steps", CAP_MAX);
    msr_receipt("trace:   GPU span %.2f ms a picture, busy %.2f ms, idle gaps over 20 us %.2f ms", last_end / CAP_FRAMES / 1000.0,
                busy / CAP_FRAMES / 1000.0, idle / CAP_FRAMES / 1000.0);
    msr_receipt("trace:   steps that waited for the one before: %.0f of %.0f (%u right after a command list was sent)", inrow_n,
                inrow_n + overlap_n, list_starts);
    for (int pass = 0; pass < 6; pass++) {
        int best = -1;
        for (int k = 0; k < CAP_KINDS; k++) if (inrow_kind[k] && (best < 0 || inrow_kind[k] > inrow_kind[best])) best = k;
        if (best < 0) break;
        msr_receipt("trace:     %-12s waited %u times", cap_kind_name(best), inrow_kind[best]);
        inrow_kind[best] = 0;
    }
    {
        static const char* cn[5] = {"a descriptor set bound", "a full barrier", "a render target bound", "a new command list", "none of these"};
        msr_receipt("trace:   steps by what came just before them (a step can have several): waited / did not wait / gap before the waiting ones");
        for (int c = 0; c < 5; c++)
            msr_receipt("trace:     %-24s %6u / %6u / %.2f ms a picture", cn[c], cause_n[0][c], cause_n[1][c], cause_wait_us[c] / CAP_FRAMES / 1000.0);
    }
    msr_receipt("trace:   CPU: graphics thread %.2f ms a picture from latch to latch, %.2f ms of it waiting for the GPU", cpu / CAP_FRAMES,
                wait / CAP_FRAMES);
}
static void cap_finish(void) {
    flush(1);   // every step done and stamped
    if (g_cap_trace) {
        trace_finish();
        g_cap_trace = 0;
        if (g_cap_pass == 0) {   // the second pass, with the shared set, from the next picture
            g_cap_pass = 1;
            g_cap_req = 2;
        } else {
            g_cap_pass = 0;
            if (!g_ab_on) g_desc_shared = g_desc_menu;   // A/B, if started meanwhile, keeps its turns
            g_x.valid = 0;
            g_desc_bound = 0;
            msr_receipt("trace: done; texture bindings back to %s", g_desc_shared ? "shared" : "per draw");
        }
        return;
    }
    const u8* base = (const u8*)dkMemBlockGetCpuAddr(g_cap_mem);
    double kind_us[CAP_KINDS] = {0};
    unsigned kind_n[CAP_KINDS] = {0};
    double lit_us = 0, unlit_us = 0, shaded = 0, passed = 0, ez_us = 0, late_us = 0, late_wbuf_us = 0, late_range_us = 0;
    char path[192];
    snprintf(path, sizeof path, "%s/capture.csv", g_cap_dir);
    FILE* f = fopen(path, "w");
    if (f) {
        fprintf(f, "# ALBW-nx capture: %u steps over %d top-screen pictures, 3D screen at %d.%dx, texture bindings %s\n", g_cap_n, CAP_FRAMES,
                g_scale / 2, g_scale & 1 ? 5 : 0, g_desc_shared ? "shared" : "per draw");
        fprintf(f, "frame,kind,gpu_us,target,w,h,larger,shader,early_depth,lit,lights,textures,count,area,depth_test,depth_write,blend,alpha_test,stencil,"
                   "w_buffer,depth_near,depth_far,pixels_shaded,pixels_passed\n");
    }
    for (u32 i = 0; i < g_cap_n; i++) {
        const CapOp* o = &g_cap_ops[i];
        const u8* sl = base + CAP_SLOTS * i * 16;
        u64 t0 = *(volatile const u64*)(sl + 8), t1 = *(volatile const u64*)(sl + 16 + 8);
        double us = (t0 && t1 && t1 >= t0) ? (dkTimestampToNs(t1) - dkTimestampToNs(t0)) / 1000.0 : -1;
        u64 f0 = *(volatile const u64*)(sl + 32), f1 = *(volatile const u64*)(sl + 48);
        u64 p0 = *(volatile const u64*)(sl + 64), p1 = *(volatile const u64*)(sl + 80);
        u64 fsn = o->kind == CAP_DRAW && f1 >= f0 ? f1 - f0 : 0;
        u64 psn = o->kind == CAP_DRAW && p1 >= p0 ? p1 - p0 : 0;
        if (o->kind == CAP_DRAW && us >= 0) {
            shaded += (double)fsn;
            passed += (double)psn;
            if (o->ez) ez_us += us;
            else {
                late_us += us;
                if (o->wbuf) late_wbuf_us += us;
                else late_range_us += us;
            }
        }
        if (us >= 0 && o->kind < CAP_KINDS) {
            kind_us[o->kind] += us;
            kind_n[o->kind]++;
            if (o->kind == CAP_DRAW) {
                if (o->lit) lit_us += us;
                else unlit_us += us;
            }
        }
        if (f)
            fprintf(f, "%u,%s,%.1f,%08X,%u,%u,%u,%016llX,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%.4f,%.4f,%llu,%llu\n", o->frame,
                    cap_kind_name(o->kind), us, (unsigned)o->target, o->w, o->h, o->scaled, (unsigned long long)o->key, o->ez, o->lit,
                    o->lights, o->tex, (unsigned)o->n, (unsigned)o->area, o->state & 1, (o->state >> 1) & 1, (o->state >> 2) & 1,
                    (o->state >> 3) & 1, (o->state >> 4) & 1, o->wbuf, o->zn, o->zf, (unsigned long long)fsn, (unsigned long long)psn);
    }
    if (f) fclose(f);
    msr_receipt("capture: %u steps saved to %s%s", g_cap_n, path, f ? "" : " (could not write the file)");
    if (g_cap_n >= CAP_MAX) msr_receipt("capture:   the step list filled up (%d): the last pictures are missing steps", CAP_MAX);
    // the empty steps: a barrier and two timestamps with nothing between, the cost every timed step carries
    double floor_us = kind_n[CAP_EMPTY] ? kind_us[CAP_EMPTY] / kind_n[CAP_EMPTY] : 0;
    msr_receipt("capture: an empty step takes %.1f us (in every step's time below; draws less that: %.2f ms a picture)", floor_us,
                (kind_us[CAP_DRAW] - floor_us * kind_n[CAP_DRAW]) / CAP_FRAMES / 1000.0);
    double total = 0;
    for (int k = 0; k < CAP_KINDS; k++) if (k != CAP_EMPTY) total += kind_us[k];
    msr_receipt("capture: GPU time per picture %.2f ms (each step on its own; normal play overlaps some of it)", total / CAP_FRAMES / 1000.0);
    for (int pass = 0; pass < CAP_KINDS; pass++) {   // the kinds, most time first
        int best = -1;
        for (int k = 0; k < CAP_KINDS; k++) if (kind_n[k] && (best < 0 || kind_us[k] > kind_us[best])) best = k;
        if (best < 0) break;
        msr_receipt("capture:   %-12s %7.2f ms a picture, %5u steps", cap_kind_name(best), kind_us[best] / CAP_FRAMES / 1000.0,
                    kind_n[best]);
        kind_n[best] = 0;
    }
    msr_receipt("capture:   draws with lighting %.2f ms a picture, without %.2f ms", lit_us / CAP_FRAMES / 1000.0, unlit_us / CAP_FRAMES / 1000.0);
    msr_receipt("capture:   draws with early depth %.2f ms, without %.2f ms (w-buffer %.2f, depth range outside 0..1 %.2f)",
                ez_us / CAP_FRAMES / 1000.0, late_us / CAP_FRAMES / 1000.0, late_wbuf_us / CAP_FRAMES / 1000.0, late_range_us / CAP_FRAMES / 1000.0);
    msr_receipt("capture:   pixels a picture: %.0f shaded, %.0f passed the depth test", shaded / CAP_FRAMES, passed / CAP_FRAMES);
}
static void cap_frame(void) {   // at each top-screen latch
    if (g_cap_req && g_cap_left <= 0) {
        cap_start();
        g_cap_latch_ns[0] = msr_now_ns();
        return;
    }
    if (g_cap_left <= 0) return;
    if (!g_cap_trace) {   // the capture's floor: one empty step a picture
        CapOp* ce = cap_begin(CAP_EMPTY);
        cap_end(ce);
    }
    g_cap_frame++;
    if (g_cap_frame < CAP_FRAMES + 2) {
        g_cap_latch_ns[g_cap_frame] = msr_now_ns();
        g_cap_wait_ns[g_cap_frame] = g_last_latch_wait;
    }
    if (--g_cap_left == 0) cap_finish();
}

// A/B texture bindings (from MSR-nx 0.8.4): the shared set and a set per draw take turns, 10 s each,
// for as long as it is on. Each turn's first 2 s are left out (a change of setting settles there).
// A receipt line per turn: pictures a second, draws a picture, and how long the graphics thread
// waited for the GPU a picture (high: the GPU is the limit; near zero: the CPU side is). While the
// port menu is open the turn is put on hold and started over when it closes (the game is paused).
static volatile int g_ab_req;   // 1 start, 2 stop
static volatile int g_ab_hold;  // the port menu is open
static u64 g_ab_t0;
static unsigned g_ab_frames, g_ab_draws0;
static u64 g_ab_wait;
static double g_ab_last_fps[2];
static void ab_turn_restart(u64 now) {
    g_ab_t0 = now;
    g_ab_frames = 0;
    g_ab_wait = 0;
    g_ab_draws0 = g_ab_draws;
}
static void ab_frame(void) {
    u64 now = msr_now_ns();
    if (g_ab_req) {
        int on = g_ab_req == 1;
        g_ab_req = 0;
        if (on && !g_ab_on) {
            g_ab_on = 1;
            g_desc_shared = 1;
            g_x.valid = 0;
            g_desc_bound = 0;
            ab_turn_restart(now);
            msr_receipt("ab: started (10 s turns, the first 2 s of each left out)");
        }
        if (!on && g_ab_on) {
            g_ab_on = 0;
            g_desc_shared = g_desc_menu;
            g_x.valid = 0;
            g_desc_bound = 0;
            msr_receipt("ab: stopped; texture bindings back to %s", g_desc_shared ? "shared" : "per draw");
        }
    }
    if (!g_ab_on) return;
    if (g_ab_hold) {
        ab_turn_restart(now);
        return;
    }
    u64 el = now - g_ab_t0;
    if (el < 2000000000ull) {
        g_ab_frames = 0;
        g_ab_wait = 0;
        g_ab_draws0 = g_ab_draws;
        return;
    }
    g_ab_frames++;
    g_ab_wait += g_last_latch_wait;
    if (el < 10000000000ull) return;
    double secs = (el - 2000000000ull) / 1e9, fps = g_ab_frames / secs;
    int m = g_desc_shared ? 1 : 0;
    g_ab_last_fps[m] = fps;
    msr_receipt("ab: %s: %.1f pictures a second, %.0f draws a picture, waited for the GPU %.2f ms a picture",
                m ? "shared  " : "per draw", fps, g_ab_frames ? (double)(g_ab_draws - g_ab_draws0) / g_ab_frames : 0.0,
                g_ab_frames ? g_ab_wait / 1e6 / g_ab_frames : 0.0);
    if (g_ab_last_fps[0] > 0 && g_ab_last_fps[1] > 0)
        msr_receipt("ab:   last two turns: shared %.1f, per draw %.1f (%+.1f)", g_ab_last_fps[1], g_ab_last_fps[0], g_ab_last_fps[1] - g_ab_last_fps[0]);
    g_desc_shared = !g_desc_shared;
    g_x.valid = 0;
    g_desc_bound = 0;
    ab_turn_restart(now);
}
// The port menu opened (1) or closed (0): A/B holds its turn while it is open; a capture, trace or
// A/B chosen on the GPU test row starts when it closes.
void dkr_gpu_test_menu(int open) {
    g_ab_hold = open;
    if (open) return;
    if (g_gpu_test_pending == 11) { g_probe_req = 1; g_gpu_test_pending = 0; }   // 0.5.1p: the draw probe
    int m = g_gpu_test_pending;
    g_ab_req = m == 5 ? 1 : 2;
    if ((m == 3 || m == 4) && !g_cap_req && g_cap_left <= 0 && !g_cap_pass) {
        g_cap_req = m == 3 ? 1 : 2;
        msr_receipt("%s: armed; it starts at the next top-screen picture", m == 3 ? "capture" : "trace");
    }
}
void dkr_set_draw_opts(int shared_desc, int state_cache) {
    g_x.valid = 0;   // Option A: a kept translation does not outlive a setting change
    g_desc_menu = shared_desc;
    // 0.5.1j: A/B and the trace set the bindings themselves, and go back to the row's choice after
    if (!g_ab_on && !g_cap_trace && !g_cap_pass && g_cap_req != 2 && g_rot_state != 1) g_desc_shared = shared_desc;   // 0.5.1w: not while the rotation runs
    g_state_cache = state_cache;
}
// For the frame counter: -1 when A/B is off, else the texture bindings of the current turn (1 shared)
int dkr_ab_mode(void) { return g_ab_on ? (g_desc_shared ? 1 : 0) : -1; }
// For the speed report: the texture bindings in use now (A/B and the trace change them)
int dkr_desc_shared_now(void) { return g_desc_shared; }

// ---- the shared descriptor set (0.5.1, see DESC_IMG_N) ------------------------------------------
// Room for n more image slots in this part, or move to the next part (a flush: called where a draw
// may flush, before its slots are written).
static void desc_reserve(u32 n) {
    if (g_desc_img_pos + n <= g_desc_seg_end) return;
    flush(0);
    g_desc_seg_fence[g_desc_seg] = g_last_fence;
    g_desc_seg_pending[g_desc_seg] = 1;
    g_desc_seg = (g_desc_seg + 1) % DESC_SEGS;
    if (g_chk_rec && ++g_chk_desc_moves >= DESC_SEGS - 1 && !g_chk_bad) { g_chk_bad = 1; g_chk_why = "it went round the descriptor slots"; }   // 0.5.1u
    if (!g_desc_seg) g_desc_cycle++;   // 0.5.1q: the guard's count of slot wraps
    if (g_desc_seg_pending[g_desc_seg]) {
        u64 t0 = armGetSystemTick();
        dkFenceWait(&g_desc_seg_fence[g_desc_seg], -1);
        u64 ns = armTicksToNs(armGetSystemTick() - t0);
        if (ns > 1000000ull) { g_desc_seg_waits++; msr_receipt("descriptors: waited %.2f ms for the GPU to finish with a part of the slots", ns / 1e6); }
        g_desc_seg_pending[g_desc_seg] = 0;
    }
    g_desc_img_pos = g_desc_seg * DESC_SEG_N;
    g_desc_seg_end = g_desc_img_pos + DESC_SEG_N;
    g_desc_wraps++;
    g_desc_inval = 1;   // slots used before: no line of them kept in the descriptor cache
}
static u64 g_gp_s1_now(void) { return g_desc_cycle * DESC_IMG_N + g_desc_img_pos; }
static u32 desc_img_put(const DkImageDescriptor* d) {
    guard_write(1, g_gp_s1_now(), g_gp_s1_now() + 1, DESC_IMG_N, sizeof *d, 1, __builtin_return_address(0));   // 0.5.1q
    memcpy(g_desc_cpu + g_desc_img_pos * sizeof(DkImageDescriptor), d, sizeof *d);
    g_rep_desc_img++;   // 0.5.1u: per picture in the receipt
    return g_desc_img_pos++;
}
// 0.5.2a: SV_OWNSLOT. A UI texture's descriptor gets one slot in the top DESC_OWN_N, kept by content, so
// UI draws reading the same texture use the same handle every time. A new slot is written once (with
// the descriptor cache refreshed before the draw); the table starts over with the GPU idle when 3/4
// full, which makes a check's recording unusable (its earlier entries read the old slots).
typedef struct { u8 d[sizeof(DkImageDescriptor)]; u8 used; } OwnSlot;
static OwnSlot g_own[DESC_OWN_N];
static u32 g_own_n;
static u32 own_slot(const DkImageDescriptor* d) {
    const u8* b = (const u8*)d;
    u32 h = 2166136261u;
    for (u32 k = 0; k < sizeof *d; k++) h = (h ^ b[k]) * 16777619u;
    for (u32 p = h % DESC_OWN_N, tries = 0; tries < DESC_OWN_N; p = (p + 1) % DESC_OWN_N, tries++) {
        OwnSlot* o = &g_own[p];
        if (o->used && !memcmp(o->d, d, sizeof *d)) return DESC_IMG_N - DESC_OWN_N + p;
        if (o->used) continue;
        if (g_own_n >= DESC_OWN_N * 3 / 4) {
            flush(1);
            memset(g_own, 0, sizeof g_own);
            g_own_n = 0;
            if (g_chk_rec && !g_chk_bad) { g_chk_bad = 1; g_chk_why = "the fixed slots started over"; }
            msr_receipt("descriptors: the fixed UI slots were full and started over");
            return own_slot(d);
        }
        memcpy(o->d, d, sizeof *d);
        o->used = 1;
        g_own_n++;
        memcpy(g_desc_cpu + (DESC_IMG_N - DESC_OWN_N + p) * sizeof(DkImageDescriptor), d, sizeof *d);
        g_desc_inval = 1;   // never read before, but the cache may hold its line
        g_sv_own_new++;
        return DESC_IMG_N - DESC_OWN_N + p;
    }
    return desc_img_put(d);   // not reached (the table starts over at 3/4)
}
// The sampler's slot, kept by content; -1 when the table is full (the draw then binds a set of its own).
static int desc_smp_get(const DkSamplerDescriptor* d) {
    const u8* b = (const u8*)d;
    u32 h = 2166136261u;
    for (u32 k = 0; k < sizeof *d; k++) h = (h ^ b[k]) * 16777619u;
    for (u32 p = h % SMP_TAB, tries = 0; tries < SMP_TAB; p = (p + 1) % SMP_TAB, tries++) {
        u16 e = g_smp_tab[p];
        if (!e) {
            if (g_smp_n >= DESC_SMP_N) return -1;
            u32 i = g_smp_n++;
            memcpy(g_smp_shadow[i], d, sizeof *d);
            memcpy(g_desc_cpu + DESC_IMG_N * sizeof(DkImageDescriptor) + i * sizeof(DkSamplerDescriptor), d, sizeof *d);
            g_smp_tab[p] = (u16)(i + 1);
            g_desc_inval = 1;   // the descriptor cache may hold this slot's line from before it was written
            g_desc_written++;
            return (int)i;
        }
        if (!memcmp(g_smp_shadow[e - 1], d, sizeof *d)) return e - 1;
    }
    return -1;
}
void dkr_set_stats(unsigned* wraps, unsigned* waits) { *wraps = g_desc_wraps; *waits = g_desc_seg_waits; g_desc_wraps = g_desc_seg_waits = 0; }

// ---- state mapping ---------------------------------------------------------------------------------

static DkCompareOp cmp_op(u32 f) {
    static const DkCompareOp m[8] = {DkCompareOp_Never, DkCompareOp_Always, DkCompareOp_Equal, DkCompareOp_NotEqual,
                                     DkCompareOp_Less, DkCompareOp_Lequal, DkCompareOp_Greater, DkCompareOp_Gequal};
    return m[f & 7];
}
static DkBlendFactor blend_factor(u32 f) {
    static const DkBlendFactor m[16] = {
        DkBlendFactor_Zero, DkBlendFactor_One, DkBlendFactor_SrcColor, DkBlendFactor_InvSrcColor, DkBlendFactor_DstColor,
        DkBlendFactor_InvDstColor, DkBlendFactor_SrcAlpha, DkBlendFactor_InvSrcAlpha, DkBlendFactor_DstAlpha,
        DkBlendFactor_InvDstAlpha, DkBlendFactor_ConstColor, DkBlendFactor_InvConstColor, DkBlendFactor_ConstAlpha,
        DkBlendFactor_InvConstAlpha, DkBlendFactor_SrcAlphaSaturate, DkBlendFactor_One};
    return m[f & 15];
}
static DkBlendOp blend_op(u32 e) {
    static const DkBlendOp m[8] = {DkBlendOp_Add, DkBlendOp_Sub, DkBlendOp_RevSub, DkBlendOp_Min, DkBlendOp_Max,
                                   DkBlendOp_Add, DkBlendOp_Add, DkBlendOp_Add};
    return m[e & 7];
}
static DkStencilOp stencil_op(u32 o) {
    static const DkStencilOp m[8] = {DkStencilOp_Keep, DkStencilOp_Zero, DkStencilOp_Replace, DkStencilOp_Incr,
                                     DkStencilOp_Decr, DkStencilOp_Invert, DkStencilOp_IncrWrap, DkStencilOp_DecrWrap};
    return m[o & 7];
}
static DkLogicOp logic_op(u32 o) {
    static const DkLogicOp m[16] = {DkLogicOp_Clear, DkLogicOp_And, DkLogicOp_AndReverse, DkLogicOp_Copy, DkLogicOp_Set,
                                    DkLogicOp_CopyInverted, DkLogicOp_NoOp, DkLogicOp_Invert, DkLogicOp_Nand, DkLogicOp_Or,
                                    DkLogicOp_Nor, DkLogicOp_Xor, DkLogicOp_Equivalent, DkLogicOp_AndInverted,
                                    DkLogicOp_OrReverse, DkLogicOp_OrInverted};
    return m[o & 15];
}
static DkWrapMode wrap(u32 m) {
    switch (m & 7) {
    case 0: return DkWrapMode_ClampToEdge;
    case 1: return DkWrapMode_ClampToBorder;
    case 3: return DkWrapMode_MirroredRepeat;
    default: return DkWrapMode_Repeat;
    }
}

// ---- draws ---------------------------------------------------------------------------------------------

static const u32 k_texregs[3][5] = {{0x81, 0x82, 0x83, 0x85, 0x8E}, {0x91, 0x92, 0x93, 0x95, 0x96}, {0x99, 0x9A, 0x9B, 0x9D, 0x9E}};


// ---- test14: kept structure translations -----------------------------------------------------------
// everything a translation is derived from besides the structure registers (raw, compared in full)
typedef struct { u64 shash, vkey; u32 cva, dva, W, H, sw, sh, dsf, fv, gt, pad; } XKey;
typedef struct {
    XKey k;
    u64 key;
    DkShader const* sh[2];
    int ez, standin;
    DkRasterizerState rs; DkColorState cst; DkBlendState bs; u32 kc;
    DkColorWriteState cw; DkDepthStencilState dss; DkViewport vp; DkScissor sc;
    u64 state_hash;
} XEnt;
#define XC_N 2048
static XEnt g_xc[XC_N];
static unsigned g_xc_hits, g_xc_builds;
static unsigned g_draws_total;   // draws recorded (the receipt's per draw time)
unsigned dkr_draw_total(void) { unsigned n = g_draws_total; g_draws_total = 0; return n; }
void dkr_xc_stats(unsigned out[2]) { out[0] = g_xc_hits; out[1] = g_xc_builds; g_xc_hits = g_xc_builds = 0; }
static void xc_clear(void) { memset(g_xc, 0, sizeof g_xc); }
static XEnt* xc_find(const XKey* k, u64 key) {
    XEnt* e = &g_xc[key % XC_N];
    if (e->key == key && !memcmp(&e->k, k, sizeof *k)) return e;
    e = &g_xc[(key >> 17) % XC_N];
    return e->key == key && !memcmp(&e->k, k, sizeof *k) ? e : 0;
}
static void xc_put(const XKey* k, u64 key, const XEnt* v) {
    XEnt* a = &g_xc[key % XC_N], *b = &g_xc[(key >> 17) % XC_N];
    XEnt* d = !a->key || (a->key == key && !memcmp(&a->k, k, sizeof *k)) ? a
            : !b->key || (b->key == key && !memcmp(&b->k, k, sizeof *k)) ? b : ((key >> 40) & 1 ? a : b);
    *d = *v;
    d->k = *k;
    d->key = key;
}
static int g_sel_standin;   // fs_select handed out a close match (set on the graphics thread only)
// The draw's shaders and render state from the registers (what dk_draw did inline before test14).
// 0: the fragment shader is still compiling and the draw sits out.
static int xc_build(XEnt* e, const u32* r, Surf* cs, Surf* ds, u32 W, u32 H, int gt) {
    memset(e, 0, sizeof *e);
    dkRasterizerStateDefaults(&e->rs);
    e->rs.frontFace = DkFrontFace_CCW;
    u32 cull = r[0x40] & 3;
    e->rs.cullMode = cull == 1 ? DkFace_Front : cull == 2 ? DkFace_Back : DkFace_None;
    dkColorStateDefaults(&e->cst);
    int blend = (r[0x100] >> 8) & 1;
    e->cst.blendEnableMask = blend ? 1 : 0;
    e->cst.logicOp = blend ? DkLogicOp_Copy : logic_op(r[0x102]);
    dkBlendStateDefaults(&e->bs);
    u32 bf = r[0x101];
    e->bs.colorBlendOp = blend_op(bf);
    e->bs.alphaBlendOp = blend_op(bf >> 8);
    e->bs.srcColorBlendFactor = blend_factor(bf >> 16);
    e->bs.dstColorBlendFactor = blend_factor(bf >> 20);
    e->bs.srcAlphaBlendFactor = blend_factor(bf >> 24);
    e->bs.dstAlphaBlendFactor = blend_factor(bf >> 28);
    e->kc = r[0x103];
    u32 dm = r[0x107];
    dkColorWriteStateDefaults(&e->cw);
    dkColorWriteStateSetMask(&e->cw, 0, r[0x113] ? ((dm >> 8) & 0xF) : 0);
    dkDepthStencilStateDefaults(&e->dss);
    e->dss.depthTestEnable = ds != 0;
    e->dss.depthWriteEnable = ds && ((dm >> 12) & 1) && r[0x115];
    e->dss.depthCompareOp = (dm & 1) ? cmp_op(dm >> 4) : DkCompareOp_Always;
    u32 st = r[0x105], so = r[0x106];
    e->dss.stencilTestEnable = ds && (st & 1) && ds->fmt == 3;
    e->dss.stencilFrontCompareOp = e->dss.stencilBackCompareOp = cmp_op(st >> 4);
    e->dss.stencilFrontFailOp = e->dss.stencilBackFailOp = stencil_op(so);
    e->dss.stencilFrontDepthFailOp = e->dss.stencilBackDepthFailOp = stencil_op(so >> 4);
    e->dss.stencilFrontPassOp = e->dss.stencilBackPassOp = stencil_op(so >> 8);
    float vw = pica_f24(r[0x41]), vh = pica_f24(r[0x43]);
    s32 vx = (s32)(r[0x68] << 22) >> 22, vy = (s32)((r[0x68] >> 16) << 22) >> 22;
    g_sel_standin = 0;
    e->sh[0] = vs_select();
    e->sh[1] = fs_select(&e->ez);
    if (!e->sh[1]) return 0;
    // a stand-in (a close match or the general shader while one compiles, the vertex interpreter) is
    // not kept: the next draw of this structure looks again
    e->standin = g_sel_standin || e->sh[0] == &g_vsh || e->sh[1] == &g_fsh;
    if (gt == 2 && g_flat_fsh) { e->sh[1] = g_flat_fsh; e->ez = 0; }   // GPU test: pixel cost taken out
    e->vp = (DkViewport){(float)vx, (float)vy, 2 * vw, 2 * vh, 0.0f, 1.0f};
    if (e->ez) {   // the PICA depth mapping in the viewport: depth = offset + (-z/w) * (-scale)
        float scale = pica_f24(r[0x4D]), offset = pica_f24(r[0x4E]);
        e->vp.near = offset;
        e->vp.far = offset - scale;
    }
    if (cs->scaled) {   // the scaler: the same picture on the larger image
        float f = cs->sw / (float)W;
        e->vp.x *= f; e->vp.y *= f; e->vp.width *= f; e->vp.height *= f;
    }
    e->sc = (DkScissor){0, 0, cs->sw, cs->sh};
    if (r[0x65] & 3) {
        u32 x0 = r[0x66] & 0x3FF, y0 = (r[0x66] >> 16) & 0x3FF, x1 = r[0x67] & 0x3FF, y1 = (r[0x67] >> 16) & 0x3FF;
        e->sc = (DkScissor){x0, y0, x1 >= x0 ? x1 - x0 + 1 : 0, y1 >= y0 ? y1 - y0 + 1 : 0};
        if (cs->scaled) {   // pixel edges at the larger size (1.5x: the start rounds down, the end up)
            u32 e0x = e->sc.x + e->sc.width, e0y = e->sc.y + e->sc.height;
            e->sc.x = e->sc.x * cs->sw / W; e->sc.y = e->sc.y * cs->sh / H;
            e->sc.width = (e0x * cs->sw + W - 1) / W - e->sc.x; e->sc.height = (e0y * cs->sh + H - 1) / H - e->sc.y;
        }
    }
    e->state_hash = hash_bytes(&e->rs, sizeof e->rs) ^ (hash_bytes(&e->cst, sizeof e->cst) * 3) ^ (hash_bytes(&e->bs, sizeof e->bs) * 5) ^ ((u64)e->kc * 7) ^
                    (hash_bytes(&e->cw, sizeof e->cw) * 11) ^ (hash_bytes(&e->dss, sizeof e->dss) * 13) ^ (hash_bytes(&e->vp, sizeof e->vp) * 17) ^
                    (hash_bytes(&e->sc, sizeof e->sc) * 19);
    return 1;
}

// ---- test14: descriptors built once ------------------------------------------------------------------
// An image's descriptor depends only on the image; it is kept per DkImage until any image is set up
// again (g_img_epoch moves in every dkImageInitialize here: a texture slot or render target may be
// redone at the same address). A sampler's depends only on its filter, wrap and border color.
#define IDC_N 1024
typedef struct { const DkImage* im; unsigned epoch; DkImageDescriptor d; } IDesc;
static IDesc g_idc[IDC_N];
static unsigned g_idc_hits, g_idc_builds;
static void image_desc(DkImageDescriptor* out, DkImage* im) {
    IDesc* c = &g_idc[((uintptr_t)im >> 4) % IDC_N];
    if (c->im == im && c->epoch == g_img_epoch) { *out = c->d; g_idc_hits++; return; }
    DkImageView iv;
    dkImageViewDefaults(&iv, im);
    dkImageDescriptorInitialize(&c->d, &iv, false, false);
    c->im = im; c->epoch = g_img_epoch;
    *out = c->d;
    g_idc_builds++;
    led_add(LED_IDESC, 1);
}
#define SDC_N 256
typedef struct { u64 key; int used; DkSamplerDescriptor d; } SDesc;
static SDesc g_sdc[SDC_N];
static void sampler_desc(DkSamplerDescriptor* out, const DkSampler* smp) {
    u64 key = hash_bytes(smp, sizeof *smp);
    SDesc* c = &g_sdc[key % SDC_N];
    if (c->used && c->key == key) { *out = c->d; return; }
    dkSamplerDescriptorInitialize(&c->d, smp);
    c->key = key; c->used = 1;
    *out = c->d;
}
void dkr_desc_stats(unsigned out[2]) { out[0] = g_idc_hits; out[1] = g_idc_builds; g_idc_hits = g_idc_builds = 0; }

// a texture of this draw that reads the target or depth buffer being drawn (any byte of it)
static int tex_reads_target(const u32* r, DkImage* const* tex, Surf* cs, Surf* ds) {
    for (int u = 0; u < 3; u++) {
        if (!tex[u]) continue;
        u32 dim = r[k_texregs[u][1]], fmt = r[k_texregs[u][4]] & 0xF;
        if (fmt >= 14) return 1;   // not a format the texture cache knows: never kept
        u32 ta = pica_vaddr(r[k_texregs[u][3]] << 3), tb = ((dim >> 16) & 0x7FF) * (dim & 0x7FF) * k_tex_bits[fmt] / 8;
        if (!tb) tb = 1;
        if (overlaps(cs, ta, tb) || (ds && overlaps(ds, ta, tb))) return 1;
    }
    return 0;
}
// test19: draws left out, by reason (os/hle_hid_gsp.c frame records): 0 geometry shader, 1 no
// vertices, 2 no render target address or size, 3 no colour surface, 4 no index data, 5 too many
// vertices, 6 shader still compiling; 7 drawn on the CPU instead, 8 skipped by the frame plan
// (gpu/pica_cmd.c)
volatile unsigned msr_draw_skip[10];
static int dk_draw(int indexed) {
    u32* r = g_pica.reg;
    if (g_probe_on) probe_safe_point();   // 0.5.1p
    if ((r[0x229] & 3) == 2) { msr_draw_skip[0]++; return 1; }   // geometry shader draws: not yet (none seen in this game)
    u32 n = r[0x228];
    if (!n) { msr_draw_skip[1]++; return 1; }
    u32 W = r[0x11E] & 0x7FF, H = ((r[0x11E] >> 12) & 0x3FF) + 1;
    u32 cva = pica_vaddr(r[0x11D] << 3), dva = r[0x11C] ? pica_vaddr(r[0x11C] << 3) : 0;
    if (!cva || !W || !H) { msr_draw_skip[2]++; return 1; }
    if (g_chk_rec) chk_split(1);   // 0.5.1u: the comparison check: this draw starts its own command list
    if (SV(SV_REBIND)) { g_state_valid = 0; g_x.valid = 0; }   // 0.5.1y: every draw setting derived and bound again
    int sv_override = 0;   // 0.5.1y: this draw bound a changed state; the next one binds everything again
    if (g_scale_req != g_scale) {   // the scaler changed: every render target starts over at the new size
        surf_reset_all();
        g_scale = g_scale_req;
        msr_receipt("gpu: 3D screen drawn at %d.%dx", g_scale / 2, g_scale & 1 ? 5 : 0);
    }

    u64 ph_t = armGetSystemTick();
    // 0.5.1f: finished compiles are installed from every draw while any are running, not only
    // from shader lookups: a draw that reuses the draw before's translation looks up no shader,
    // so run008 installed one 2906 ms after it finished (the page up, the game paused)
    if (g_jobs_live) fs_compile_poll();
    int eligible = g_xlate_mode && g_x.valid && g_state_valid && g_state_cache && g_x.sv == pica_state_version &&
                   g_x.lutv == pica_lut_version && g_x.progv == pica_program_version && g_x.gxs == g_gx_serial && g_x.scale == g_scale &&
                   g_x.cva == cva && g_x.dva == dva && g_x.W == W && g_x.H == H;
    unsigned f_entry = g_flushes;
    int fast = eligible && g_xlate_mode == 1;
    // the values (textures, combiner constants, lights) too: then nothing is derived again
    // 0.5.1p: with Shared, every draw gets fresh slots, as in MSR-nx (no kept values: the Shared
    // flicker drew with the wrong textures, run017 capture)
    int vals_same = fast && g_x.valv == pica_value_version && g_reuse_test != 1 && !(g_desc_shared && g_desc_mem);
    if (vals_same && g_x.kruns != g_kernel_runs) { vals_same = 0; g_kept_kernel++; }   // 0.5.1, see Xlate.kruns

    // ---- phase A: everything that may flush (surface and texture uploads, readbacks)
    Surf* cs = 0, *ds = 0;
    DkImage* tex[3] = {0, 0, 0};
    int full_a = !fast || g_reuse_test == 3;
    if (fast && g_reuse_test != 3) {
        cs = g_x.cs; ds = g_x.ds;
        if (vals_same) {
            // 0.5.1 (Alec's run002: pieces of text lines blank for one frame, gone with Draw state Full
            // or State uploads Every draw): a kept draw state used its textures without looking them
            // up, so a texture whose VRAM or memory had changed since (or a render target stored to
            // VRAM for it) was drawn from the old copy. The lookup is cheap when nothing changed; when
            // something did, the draw is bound again like one with new values.
            unsigned f0 = g_flushes, c0 = g_tex_changes, k0 = g_kernel_runs;
            int moved = 0;
            for (int u = 0; u < 3; u++) {
                tex[u] = 0;
                if ((r[0x80] >> u) & 1) {
                    u32 dim = r[k_texregs[u][1]];
                    tex[u] = tex_get(r[k_texregs[u][3]] << 3, r[k_texregs[u][4]] & 0xF, (dim >> 16) & 0x7FF, dim & 0x7FF);
                }
                if (tex[u] != g_x.tex[u]) moved = 1;
            }
            if (g_flushes != f0) { fast = 0; vals_same = 0; full_a = 1; }
            else if (moved || g_tex_changes != c0 || g_kernel_runs != k0) { vals_same = 0; g_kept_tex_moved++; }
        }
        else {   // the same structure with new values: only the textures are looked up again
            unsigned f0 = g_flushes;
            for (int u = 0; u < 3; u++) {
                tex[u] = 0;
                if ((r[0x80] >> u) & 1) {
                    u32 dim = r[k_texregs[u][1]];
                    tex[u] = tex_get(r[k_texregs[u][3]] << 3, r[k_texregs[u][4]] & 0xF, (dim >> 16) & 0x7FF, dim & 0x7FF);
                }
            }
            // a flush (a texture cache restart may have dropped what was looked up first): the
            // whole of phase A again, and everything bound again
            if (g_flushes != f0) { fast = 0; vals_same = 0; full_a = 1; }
        }
    }
    if (full_a)
    for (int attempt = 0; attempt < 2; attempt++) {
        unsigned f0 = g_flushes;
        cs = surf_get(cva, W, H, (r[0x117] >> 16) & 7, 0);
        ds = dva ? surf_get(dva, W, H, r[0x116] & 3, 1) : 0;
        if (!cs) { msr_draw_skip[3]++; return 1; }
        if (ds && ds->scaled != cs->scaled) ds = 0;   // sizes must match (a depth buffer outside VRAM with a scaled target)
        if (cs->cpu_dirty) surf_upload(cs);
        if (ds && ds->cpu_dirty) surf_upload(ds);
        for (int u = 0; u < 3; u++) {
            tex[u] = 0;
            if ((r[0x80] >> u) & 1) {
                u32 dim = r[k_texregs[u][1]];
                tex[u] = tex_get(r[k_texregs[u][3]] << 3, r[k_texregs[u][4]] & 0xF, (dim >> 16) & 0x7FF, dim & 0x7FF);
            }
        }
        lut_update();
        if (g_flushes == f0) break;   // nothing moved under us
    }

    PH(0);
    // ---- phase B: the draw's own data, in one piece of the dynamic area
    u32 ib = r[0x227], base = r[0x200] << 3;
    u32 first = r[0x22A], lo = first, hi = first + n - 1;
    const u8* idx = 0;
    int wide = (ib >> 31) & 1;
    if (indexed) {
        idx = pica_ptr(base + (ib & 0x0FFFFFFF));
        if (!idx) { msr_draw_skip[4]++; return 1; }
        lo = 0xFFFFFFFF; hi = 0;
        for (u32 i = 0; i < n; i++) {
            u32 v;
            if (wide) { u16 s16; memcpy(&s16, idx + 2 * i, 2); v = s16; } else v = idx[i];
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
    }
    u32 count = hi - lo + 1;
    if (count > 65536) { msr_draw_skip[5]++; return 1; }
    // the game's vertex bytes go to the GPU as they are; the vertex shader decodes them
    static PicaAttrSrc vsrc[16];
    static PicaLoaderCopy vcp[12];
    u32 ncp, vbytes;
    pica_vertex_layout(lo, count, vsrc, vcp, &ncp, &vbytes);
    if (!vbytes) vbytes = 16;
    u32 need = vbytes + n * 2 + (4096 + 128) * 4 + 1024 + 4 * 256;
    unsigned fl0 = g_flushes;
    dyn_reserve(need);
    if (fast && g_flushes != fl0) fast = 0;   // a new list: its descriptors and binds are made again
    if (!fast) vals_same = 0;
    u32 voff = dyn_alloc(vbytes, 256);
    MSR_PERF_BEGIN(PERF_VERTEX);
    for (u32 k = 0; k < ncp; k++) memcpy(g_dyn_cpu + voff + vcp[k].dst, g_mem + vcp[k].src, vcp[k].bytes);
    MSR_PERF_END(PERF_VERTEX);
    u32 ioff = 0;
    if (indexed) {
        ioff = dyn_alloc(n * 2, 4);
        u16* id16 = (u16*)(g_dyn_cpu + ioff);
        for (u32 i = 0; i < n; i++) {
            u32 v;
            if (wide) { u16 s16; memcpy(&s16, idx + 2 * i, 2); v = s16; } else v = idx[i];
            id16[i] = (u16)(v - lo);
        }
    }
    if (g_program_uploaded != pica_program_version) {
        g_program_uploaded = pica_program_version;
        u32 po = dyn_alloc((4096 + 128) * 4, 256);
        memcpy(g_dyn_cpu + po, g_pica.vs.program, 4096 * 4);
        memcpy(g_dyn_cpu + po + 4096 * 4, g_pica.vs.swizzle, 128 * 4);
        g_program_addr = g_dyn_gpu + po;
    }
    PH(1);
    int shared = g_desc_shared && g_desc_mem;
    DkImageDescriptor idesc_tmp[4];
    DkSamplerDescriptor sdesc_tmp[4];
    u32 doff = shared || vals_same ? (vals_same ? g_x.doff : 0) : dyn_alloc(4 * sizeof(DkImageDescriptor) + 4 * sizeof(DkSamplerDescriptor), 64);
    DkImageDescriptor* idesc = shared ? idesc_tmp : (DkImageDescriptor*)(g_dyn_cpu + doff);
    DkSamplerDescriptor* sdesc = shared ? sdesc_tmp : (DkSamplerDescriptor*)(g_dyn_cpu + doff + 4 * sizeof(DkImageDescriptor));
    int sv_lut = SV(SV_LUT) && !((r[0x8F] & 1) && !(r[0x1C6] & 1));   // 0.5.1y: an unlit draw gets the stand-in
    if (sv_lut) g_sv_lut_swaps++;
    for (int u = 0; u < 4 && !vals_same; u++) {
        DkImage* im = u < 3 ? tex[u] : sv_lut ? &g_lut_stand : &g_lut_img;
        DkSampler smp;
        memset(&smp, 0, sizeof smp);   // test14: its padding is hashed for the kept descriptors
        dkSamplerDefaults(&smp);
        if (u < 3 && im) {
            u32 par = r[k_texregs[u][2]];
            smp.magFilter = (par >> 1) & 1 ? DkFilter_Linear : DkFilter_Nearest;
            smp.minFilter = (par >> 2) & 1 ? DkFilter_Linear : DkFilter_Nearest;
            smp.wrapMode[0] = wrap(par >> 12);
            smp.wrapMode[1] = wrap(par >> 8);
            u32 bc = r[k_texregs[u][0]];
            for (int c = 0; c < 4; c++) smp.borderColor[c].value_f = ((bc >> (8 * c)) & 0xFF) / 255.f;
        }
        if (!im) im = sv_lut ? &g_lut_stand : &g_lut_img;   // anything valid; the shader does not read a disabled unit
        image_desc(&idesc[u], im);     // test14: built once per image, once per sampler setting
        sampler_desc(&sdesc[u], &smp);
    }

    // 0.5.2a: the suspect test's texture changes, UI and text draws only, Shared only
    int sv_ui = shared && !vals_same && (SV(SV_TEXCONST) || SV(SV_OWNSLOT)) &&
                draw_cat(tex, r[0x80] & 7, (r[0x8F] & 1) && !(r[0x1C6] & 1)) == CAT_UI;
    if (sv_ui && SV(SV_TEXCONST)) {
        for (int u = 0; u < 3; u++) {
            if (!tex[u] || !((r[0x80] >> u) & 1)) continue;
            image_desc(&idesc[u], &g_tex_stand);
            g_sv_texc_n++;
        }
    }
    int own = sv_ui && SV(SV_OWNSLOT);
    if (own) g_sv_own_n++;

    // 0.5.1w: fix 3's uniform memory, taken here: taking ring memory may submit the list, which must
    // not happen once phase C has bound the target
    u32 fresh_uo = shared && g_fresh_ubo ? dyn_alloc(VS_UBO_SIZE + FS_UBO_SIZE + ((FSC_UBO_SIZE + 255) & ~255u), 256) : ~0u;
    u32 islot[4] = {0, 1, 2, 3}, sslot[4] = {0, 1, 2, 3};
    if (vals_same) { memcpy(islot, g_x.islot, sizeof islot); memcpy(sslot, g_x.sslot, sizeof sslot); }
    else if (shared) {   // the shared set: the next 4 image slots, samplers by content (0.5.1, see DESC_IMG_N)
        desc_reserve(4);
        for (int u = 0; u < 4; u++) {
            int sl = desc_smp_get(&sdesc[u]);
            if (sl < 0) {   // the sampler table is full (never seen): start it over with the GPU idle
                flush(1);
                memset(g_smp_tab, 0, sizeof g_smp_tab);
                g_smp_n = 0;
                msr_receipt("descriptors: the sampler table was full and started over");
                u = -1;
                continue;
            }
            sslot[u] = (u32)sl;
        }
        for (int u = 0; u < 4; u++) islot[u] = own ? own_slot(&idesc[u]) : desc_img_put(&idesc[u]);   // 0.5.2a: own
        g_desc_written += 4;
        if (g_dk_rules) { g_desc_inval = 1; g_dkr_desc++; }   // 0.5.1x: new descriptors, the caches refreshed before the draw
    }

    PH(2);
    // a flush since the start of this draw (a full descriptor pool starts over with flush(1)): the
    // new list has none of the kept binds
    if (fast && g_flushes != f_entry) { fast = 0; vals_same = 0; }
    // ---- phase C: commands
    int dcat;   // 0.5.1y: kept for the suspect test
    {   // 0.5.1v: the draw's kind (CAT_), counted, kept for the check, and the fix's wait before it
        int cat = draw_cat(tex, r[0x80] & 7, (r[0x8F] & 1) && !(r[0x1C6] & 1));
        dcat = cat;
        g_cat_n[cat == CAT_UI ? 0 : cat == CAT_LAYER ? 1 : 2]++;
        if (g_chk_rec && g_chk_n) g_chk_ent[g_chk_n - 1].cat = (u8)cat;
        if (shared && g_first_ui && cat == CAT_UI && g_prev_cat != CAT_UI) {   // 0.5.1w fix 2
            dkCmdBufBarrier(g_cmd, DkBarrier_Primitives, 0);
            g_fix_waits++;
        }
        g_prev_cat = cat;
        if (shared && g_fix_set & cat) {
            dkCmdBufBarrier(g_cmd, (DkBarrier)k_cw_mode[g_fix_w], k_cw_inv[g_fix_w]);
            g_cap_pre |= CAP_PRE_BARRIER;
            g_fix_waits++;
        }
    }
    {   // 0.5.1j: draw time by render target (dkr_target_report)
        int slot = (int)(cs - g_surf);
        ts_mark(slot >= 0 && slot < MAX_SURF ? TS_SURF0 + slot : TS_DRAW);
    }
    if (g_bound_color != cs || g_bound_depth != ds) {
        DkImageView cv, dv;
        dkImageViewDefaults(&cv, &cs->img);
        if (ds) dkImageViewDefaults(&dv, &ds->img);
        dkCmdBufBindRenderTarget(g_cmd, &cv, ds ? &dv : NULL);
        g_cap_pre |= CAP_PRE_TARGET;
        g_state_valid = 0;   // a new render target: viewport, scissor and the rest bound again
        g_tex_written |= 1;   // the target drawn so far may be sampled from now on (0.5.1u: a 3D-engine write, a light wait)
        g_bound_color = cs;
        g_bound_depth = ds;
    }
    if (cs->clear_pending || (ds && ds->clear_pending)) {
        // 0.5.1n: wait for everything recorded before the clear. The clear wrote over the target
        // while draws recorded earlier (that sample it, or still draw into it) could be unfinished:
        // the wait before the next draw (g_tex_written) comes after the clear. run015's GPU test
        // tests: a full wait before every draw or binding the set again (which waits) stopped the
        // Shared flicker, invalidating the caches did not.
        if (!g_clean || SV(SV_WAITS)) {   // 0.5.1y: SV_WAITS issues it anyway
            dkCmdBufBarrier(g_cmd, DkBarrier_Full, 0);
            g_cap_pre |= CAP_PRE_BARRIER;
            g_clear_waits++;
        }
        CapOp* cc = cap_begin(CAP_CLEAR);
        if (cc) {
            cc->target = cs->addr;
            cc->w = (u16)cs->sw;
            cc->h = (u16)cs->sh;
            cc->scaled = (u8)cs->scaled;
        }
        if (g_chk_rec && g_chk_n) g_chk_ent[g_chk_n - 1].clear = 1;   // 0.5.1u
        if (cs->clear_pending) hz_access(&cs->img, 1, HZ_CLEAR, cs->addr, 0, 0);   // 0.5.1o
        if (ds && ds->clear_pending) hz_access(&ds->img, 1, HZ_CLEAR, cs->addr, 0, 0);
        DkScissor full = {0, 0, cs->sw, cs->sh};
        dkCmdBufSetScissors(g_cmd, 0, &full, 1);
        DkColorWriteState all;
        dkColorWriteStateDefaults(&all);
        dkCmdBufBindColorWriteState(g_cmd, &all);
        if (cs->clear_pending) {
            u32 v = cs->clear_value;
            dkCmdBufClearColorFloat(g_cmd, 0, DkColorMask_RGBA, (v >> 24) / 255.f, ((v >> 16) & 0xFF) / 255.f, ((v >> 8) & 0xFF) / 255.f, (v & 0xFF) / 255.f);
            GPU_WORK();
            cs->clear_pending = 0;
            surf_written(cs);
        }
        if (ds && ds->clear_pending) {
            u32 v = ds->clear_value;
            dkCmdBufClearDepthStencil(g_cmd, true, (v & 0xFFFFFF) / 16777215.0f, 0xFF, (u8)(v >> 24));
            GPU_WORK();
            ds->clear_pending = 0;
        }
        cap_end(cc);
        g_state_valid = 0;   // the clear bound its own scissor and color mask
    }
    if (shared && g_dk_rules) {   // 0.5.1x: a draw that samples its own render target waits for the pixels drawn so far
        for (int u = 0; u < 3; u++)
            if (tex[u] == &cs->img && ((r[0x80] >> u) & 1)) {
                dkCmdBufBarrier(g_cmd, DkBarrier_Fragments, DkInvalidateFlags_Image);
                g_cap_pre |= CAP_PRE_BARRIER;
                g_dkr_fb++;
                break;
            }
    }
    if (fast && !g_state_valid) { fast = 0; vals_same = 0; }   // the target bound again or cleared: everything bound again
    DkBufExtents sb[2] = {{g_program_addr, (4096 + 128) * 4}, {g_dyn_gpu + voff, (vbytes + 3) & ~3u}};
    dkCmdBufBindStorageBuffers(g_cmd, DkStage_Vertex, 0, sb, 2);
    struct {
        Vec4 f[96];
        u32 ints[4][4];
        u32 cfg[4];
        u32 outmap[7][4];
        u32 base[4];
        u32 attr[16][4];
        Vec4 fixd[16];
    } vs;
    memcpy(vs.f, g_pica.vs.f, sizeof vs.f);
    for (int k = 0; k < 4; k++) {
        u32 iu = r[0x2B1 + k];
        vs.ints[k][0] = iu & 0xFF; vs.ints[k][1] = (iu >> 8) & 0xFF; vs.ints[k][2] = (iu >> 16) & 0xFF; vs.ints[k][3] = 0;
    }
    vs.cfg[0] = r[0x2B0] & 0xFFFF; vs.cfg[1] = r[0x2BA] & 0xFFFF; vs.cfg[2] = r[0x2BD]; vs.cfg[3] = r[0x4F] & 7;
    for (int k = 0; k < 7; k++) { vs.outmap[k][0] = r[0x50 + k]; vs.outmap[k][1] = vs.outmap[k][2] = vs.outmap[k][3] = 0; }
    vs.base[0] = vs.base[1] = vs.base[2] = vs.base[3] = 0;
    for (int k = 0; k < 16; k++) {
        vs.attr[k][0] = vsrc[k].mode;
        vs.attr[k][1] = vsrc[k].offset;
        vs.attr[k][2] = vsrc[k].stride;
        vs.attr[k][3] = vsrc[k].type | (vsrc[k].comps << 4);
        vs.fixd[k] = vsrc[k].fixed;
    }
    DkGpuAddr ubo = dkMemBlockGetGpuAddr(g_ubo);
    static u8 last_vs[sizeof vs], last_fs[0x600];
    static int fresh_bound;   // 0.5.1w: the uniform blocks bound are fix 3's, not g_ubo
    int cache = g_state_cache && g_state_valid && !fresh_bound;
    if (fresh_uo != ~0u) {   // 0.5.1w fix 3: this draw's values in memory of its own, bound each draw
        struct { u32 regs[352]; float depth[4]; } fs3;
        memcpy(fs3.regs, r + 0x80, sizeof fs3.regs);
        fs3.depth[0] = pica_f24(r[0x4D]); fs3.depth[1] = pica_f24(r[0x4E]); fs3.depth[2] = (r[0x6D] & 1) ? 0.f : 1.f; fs3.depth[3] = 0;
        static float fsc3[FSC_N][4];
        pica_fs_consts(r, fsc3);
        u8* m = g_dyn_cpu + fresh_uo;
        memcpy(m, &vs, sizeof vs);
        memcpy(m + VS_UBO_SIZE, &fs3, sizeof fs3);
        memcpy(m + VS_UBO_SIZE + FS_UBO_SIZE, fsc3, sizeof fsc3);
        DkGpuAddr a = g_dyn_gpu + fresh_uo;
        DkBufExtents ub0 = {a, VS_UBO_SIZE}, ub1 = {a + VS_UBO_SIZE, FS_UBO_SIZE}, ub2 = {a + VS_UBO_SIZE + FS_UBO_SIZE, FSC_UBO_SIZE};
        dkCmdBufBindUniformBuffers(g_cmd, DkStage_Vertex, 0, &ub0, 1);
        dkCmdBufBindUniformBuffers(g_cmd, DkStage_Fragment, 1, &ub1, 1);
        dkCmdBufBindUniformBuffers(g_cmd, DkStage_Fragment, 2, &ub2, 1);
        memset(last_vs, 0xA5, sizeof last_vs);   // the next draw without fix 3 pushes everything again
        memset(last_fs, 0xA5, sizeof last_fs);
        fresh_bound = 1;
        g_fix_waits++;   // counted as the fix's work (no wait)
    } else {
    if (cache && !memcmp(last_vs, &vs, sizeof vs)) g_state_pushes_skipped++;
    else { dkCmdBufPushConstants(g_cmd, ubo, VS_UBO_SIZE, 0, sizeof vs, &vs); memcpy(last_vs, &vs, sizeof vs); }
    struct { u32 regs[352]; float depth[4]; } fs;
    memcpy(fs.regs, r + 0x80, sizeof fs.regs);
    fs.depth[0] = pica_f24(r[0x4D]); fs.depth[1] = pica_f24(r[0x4E]); fs.depth[2] = (r[0x6D] & 1) ? 0.f : 1.f; fs.depth[3] = 0;
    // 0.5.1: a kept draw state whose pixel shader values are not the ones last sent (a register the
    // value version missed) is bound again like a draw with new values, and counted
    if (vals_same && memcmp(last_fs, &fs, sizeof fs)) { vals_same = 0; g_kept_fs_moved++; }
    if (!vals_same) {
    if (cache && !memcmp(last_fs, &fs, sizeof fs)) g_state_pushes_skipped++;
    else {
        dkCmdBufPushConstants(g_cmd, ubo + VS_UBO_SIZE, FS_UBO_SIZE, 0, sizeof fs, &fs); memcpy(last_fs, &fs, sizeof fs);
        // The straight-line shaders' values, unpacked here once instead of in every pixel. Every
        // register they come from is in fs.regs, so they change only when it does. With lighting
        // off only the slots after the lights are read.
        static float fsc[FSC_N][4];
        pica_fs_consts(r, fsc);
        u32 first = (r[0x8F] & 1) ? 0 : FSC_AMBIENT;
        dkCmdBufPushConstants(g_cmd, ubo + FSC_UBO_OFF, FSC_UBO_SIZE, first * 16, (FSC_N - first) * 16, fsc[first]);
    }
    }
    if (!cache) {
        DkBufExtents ub0 = {ubo, VS_UBO_SIZE}, ub1 = {ubo + VS_UBO_SIZE, FS_UBO_SIZE}, ub2 = {ubo + FSC_UBO_OFF, FSC_UBO_SIZE};
        dkCmdBufBindUniformBuffers(g_cmd, DkStage_Vertex, 0, &ub0, 1);
        dkCmdBufBindUniformBuffers(g_cmd, DkStage_Fragment, 1, &ub1, 1);
        dkCmdBufBindUniformBuffers(g_cmd, DkStage_Fragment, 2, &ub2, 1);
        fresh_bound = 0;
    }
    }
    PH(3);
    DkShader const* sh[2] = {0, 0};
    int ez = 0;
    u64 state_hash = 0;
    // 0.5.1: a kept draw state binds nothing, so the wait that binding the textures again brought
    // (see g_tex_written) is made here when an image was written since
    if (vals_same && g_tex_written) {
        tex_wait();
        g_cap_pre |= CAP_PRE_BARRIER;
        g_tex_written = 0;
        g_kept_waits++;
    }
    if (!vals_same || g_reuse_test == 2) {   // descriptors and textures bound (new values, or a full derivation; 0.5.1b: Reuse test 2 always)
    if (shared && g_tex_written) {   // see g_tex_written
        tex_wait();
        g_cap_pre |= CAP_PRE_BARRIER;
        g_tex_written = 0;
        g_tex_waits++;
    }
    if (shared && g_shared_test == 15) {   // 0.5.1r GPU test "Shared: GPU wait at each batch": the GPU, not the CPU, waits
        static unsigned seen = ~0u;
        if (seen != g_flushes) { seen = g_flushes; dkCmdBufBarrier(g_cmd, DkBarrier_Full, 0); }
    }
    if (shared && g_shared_test) {   // 0.5.1m: see g_shared_test
        int st = g_shared_test;
        if (st == 7) dkCmdBufBarrier(g_cmd, DkBarrier_Full, 0);
        else if (st == 8) dkCmdBufBarrier(g_cmd, DkBarrier_None, DkInvalidateFlags_Descriptors | DkInvalidateFlags_Image);
        else if (st == 9) dkCmdBufBarrier(g_cmd, DkBarrier_Full, DkInvalidateFlags_Descriptors | DkInvalidateFlags_Image);
        else if (st == 10) g_desc_bound = 0;
        g_shared_tests++;
    }
    if (shared) {
        if (g_desc_inval) { dkCmdBufBarrier(g_cmd, DkBarrier_None, DkInvalidateFlags_Descriptors); g_desc_inval = 0; }
        if (!g_desc_bound) {
            DkGpuAddr pool = dkMemBlockGetGpuAddr(g_desc_mem);
            dkCmdBufBindImageDescriptorSet(g_cmd, pool, DESC_IMG_N);
            g_cap_pre |= CAP_PRE_SET;
            dkCmdBufBindSamplerDescriptorSet(g_cmd, pool + DESC_IMG_N * sizeof(DkImageDescriptor), DESC_SMP_N);
            g_desc_bound = 1;
        }
    } else {
        dkCmdBufBindImageDescriptorSet(g_cmd, g_dyn_gpu + doff, 4);
        dkCmdBufBindSamplerDescriptorSet(g_cmd, g_dyn_gpu + doff + 4 * sizeof(DkImageDescriptor), 4);
        g_cap_pre |= CAP_PRE_SET;
        g_desc_bound = 0;
        g_tex_written = 0;   // binding a set of its own waits for what came before (see g_tex_written)
    }
    DkResHandle th[4];
    for (int u = 0; u < 4; u++) th[u] = dkMakeTextureHandle(islot[u], sslot[u]);
    if (g_probe_on && shared) probe_plant(th, tex, islot, sslot, r[0x80] & 7);   // 0.5.1p: the probe's self-test
    dkCmdBufBindTextures(g_cmd, DkStage_Fragment, 0, th, 4);
    }
    PH(4);
    u8 cap_state = 0;   // 0.5.1j: for the capture (set when the draw state is derived; Translated keeps none)
    u32 cap_area = 0;
    if (fast && g_reuse_test != 3) { sh[0] = g_x.sh[0]; sh[1] = g_x.sh[1]; ez = g_x.ez; }
    else {
    // test14: one kept translation per structure (shaders, render state), looked up by a hash of
    // the structure registers and what else they are derived with; built from the registers and
    // kept when not there (Check: built every time and compared)
    XEnt built, *xe = 0;
    XKey xk;
    u64 skey = 0;
    int gt = g_gpu_test;   // read once: the menu may change it on the other thread
    int xm = SV(SV_REBIND) ? 0 : g_xlate_mode;   // 0.5.1y: SV_REBIND builds every translation, like Draw state Full
    if (xm) {
        extern u64 pica_structure_hash(void);
        extern u64 pica_vs_key(void);
        memset(&xk, 0, sizeof xk);
        xk.shash = pica_structure_hash(); xk.vkey = pica_vs_key();
        xk.cva = cva; xk.dva = dva; xk.W = W; xk.H = H; xk.sw = cs->sw; xk.sh = cs->sh;
        xk.dsf = ds ? ds->fmt + 1 : 0; xk.fv = g_force_version; xk.gt = (u32)gt;
        skey = hash_bytes(&xk, sizeof xk) | 1;
        xe = xc_find(&xk, skey);
        if (xe && xm == 1) g_xc_hits++;
    }
    XEnt* e = xe && xm == 1 ? xe : &built;
    if (e == &built) {
        if (!xc_build(e, r, cs, ds, W, H, gt)) { msr_draw_skip[6]++; return 1; }   // its fragment shader is still compiling: this draw sits out
        if (xm) {
            if (xe && g_xlate_mode == 2 && (xe->sh[0] != e->sh[0] || xe->sh[1] != e->sh[1] || xe->ez != e->ez || xe->state_hash != e->state_hash)) {
                g_x_bad++;
                if (g_x_logged < 200) { g_x_logged++; msr_receipt("draw state check: a kept structure translation differs (%s)", xe->state_hash != e->state_hash ? "render state" : "shaders"); }
            }
            if (!e->standin && xk.fv == g_force_version) xc_put(&xk, skey, e);
            g_xc_builds++;
            led_add(LED_XC_BUILD, 1);
        }
    }
    sh[0] = e->sh[0]; sh[1] = e->sh[1]; ez = e->ez;
    if (g_probe_on) { sh[1] = &g_fsh_probe; ez = 0; }   // 0.5.1p: the draw probe's shader (see probe_draw)
    else if (g_shared_test == 13 && g_desc_shared) { sh[1] = &g_fsh; ez = 0; }   // 0.5.1q GPU test "Shared: general shader"
    cap_state = (u8)((e->dss.depthTestEnable ? 1 : 0) | (e->dss.depthWriteEnable ? 2 : 0) | (e->cst.blendEnableMask ? 4 : 0) |
                     (r[0x104] & 1 ? 8 : 0) | (e->dss.stencilTestEnable ? 16 : 0));
    cap_area = e->sc.width * e->sc.height;
    { static DkRasterizerState last; if (cache && !memcmp(&last, &e->rs, sizeof e->rs)) g_state_binds_skipped++; else { dkCmdBufBindRasterizerState(g_cmd, &e->rs); last = e->rs; } }
    { static DkColorState last; if (cache && !memcmp(&last, &e->cst, sizeof e->cst)) g_state_binds_skipped++; else { dkCmdBufBindColorState(g_cmd, &e->cst); last = e->cst; } }
    { static DkBlendState last; if (cache && !memcmp(&last, &e->bs, sizeof e->bs)) g_state_binds_skipped++; else { dkCmdBufBindBlendStates(g_cmd, 0, &e->bs, 1); last = e->bs; } }
    { static u32 last; u32 kc = e->kc; if (cache && last == kc) g_state_binds_skipped++; else { dkCmdBufSetBlendConst(g_cmd, (kc & 0xFF) / 255.f, ((kc >> 8) & 0xFF) / 255.f, ((kc >> 16) & 0xFF) / 255.f, (kc >> 24) / 255.f); last = kc; } }
    { static DkColorWriteState last; if (cache && !memcmp(&last, &e->cw, sizeof e->cw)) g_state_binds_skipped++; else { dkCmdBufBindColorWriteState(g_cmd, &e->cw); last = e->cw; } }
    { static DkDepthStencilState last; if (cache && !memcmp(&last, &e->dss, sizeof e->dss)) g_state_binds_skipped++; else { dkCmdBufBindDepthStencilState(g_cmd, &e->dss); last = e->dss; } }
    g_last_dss = e->dss;   // 0.5.1y
    g_dss_have = 1;
    if (e->dss.stencilTestEnable) { u32 st = r[0x105]; dkCmdBufSetStencil(g_cmd, DkFace_FrontAndBack, r[0x115] ? (u8)(st >> 8) : 0, (u8)(st >> 16), (u8)(st >> 24)); }
    { static DkViewport last; if (cache && !memcmp(&last, &e->vp, sizeof e->vp)) g_state_binds_skipped++; else { dkCmdBufSetViewports(g_cmd, 0, &e->vp, 1); last = e->vp; } }
    { static DkScissor last; if (cache && !memcmp(&last, &e->sc, sizeof e->sc)) g_state_binds_skipped++; else { dkCmdBufSetScissors(g_cmd, 0, &e->sc, 1); last = e->sc; } }
    { static DkShader const* last[2]; if (cache && last[0] == sh[0] && last[1] == sh[1]) g_state_binds_skipped++; else { dkCmdBufBindShaders(g_cmd, DkStageFlag_GraphicsMask, sh, 2); last[0] = sh[0]; last[1] = sh[1]; } }
    state_hash = e->state_hash;
    }
    if (g_chk_rec && dcat == CAT_UI) {   // 0.5.1y: what the UI and text draws of a recorded picture use, and the suspect test's changes
        g_sv_ui_n++;
        if (g_dss_have) {
            if (g_last_dss.depthTestEnable && g_last_dss.depthCompareOp != DkCompareOp_Always) g_sv_ui_depth++;
            if (g_last_dss.depthWriteEnable) g_sv_ui_dwrite++;
            if (g_last_dss.stencilTestEnable) g_sv_ui_stencil++;
        }
        if (g_sv == SV_NODEPTH && g_dss_have) {
            DkDepthStencilState o = g_last_dss;
            o.depthTestEnable = false;
            o.depthWriteEnable = false;
            o.stencilTestEnable = false;
            dkCmdBufBindDepthStencilState(g_cmd, &o);
            g_sv_ui_nodepth++;
            sv_override = 1;
        }
        if (g_sv == SV_FLAT && g_flat_fsh) {
            DkShader const* fl[2] = {sh[0], g_flat_fsh};
            dkCmdBufBindShaders(g_cmd, DkStageFlag_GraphicsMask, fl, 2);
            g_sv_ui_flat++;
            sv_override = 1;
        }
    }
    if (eligible && g_xlate_mode == 2) {   // Check: the full derivation must equal the kept translation
        g_x_checked++;
        const char* what = cs != g_x.cs ? "render target" : ds != g_x.ds ? "depth buffer" :
                           (g_x.valv == pica_value_version && (tex[0] != g_x.tex[0] || tex[1] != g_x.tex[1] || tex[2] != g_x.tex[2])) ? "textures" :
                           (sh[0] != g_x.sh[0] || sh[1] != g_x.sh[1]) ? "shaders" : ez != g_x.ez ? "early depth" :
                           state_hash != g_x.state_hash ? "render state" : 0;
        if (what) {
            g_x_bad++;
            if (g_x_logged < 200) { g_x_logged++; msr_receipt("draw state check: %s differs from the kept translation", what); }
        }
    }
    if (fast && g_reuse_test) g_reuse_draws[g_reuse_test]++;   // kept-state draws the test changed
    if (fast) {
        g_x_fast++;
        if (!vals_same) {   // new values kept for the next draw
            g_x_values++;
            if (tex_reads_target(r, tex, cs, ds)) g_x.valid = 0;
            g_x.valv = pica_value_version;
            g_x.tex[0] = tex[0]; g_x.tex[1] = tex[1]; g_x.tex[2] = tex[2];
            g_x.doff = doff;
            memcpy(g_x.islot, islot, sizeof islot); memcpy(g_x.sslot, sslot, sizeof sslot);
        }
    } else {
        g_x_full++;
        g_x.valid = !tex_reads_target(r, tex, cs, ds);
        g_x.sv = pica_state_version; g_x.valv = pica_value_version; g_x.lutv = pica_lut_version; g_x.progv = pica_program_version;
        g_x.gxs = g_gx_serial; g_x.scale = g_scale;
        g_x.cva = cva; g_x.dva = dva; g_x.W = W; g_x.H = H;
        g_x.cs = cs; g_x.ds = ds;
        g_x.tex[0] = tex[0]; g_x.tex[1] = tex[1]; g_x.tex[2] = tex[2];
        g_x.doff = doff;
        memcpy(g_x.islot, islot, sizeof islot); memcpy(g_x.sslot, sslot, sizeof sslot);
        g_x.sh[0] = sh[0]; g_x.sh[1] = sh[1]; g_x.ez = ez; g_x.state_hash = state_hash;
    }
    g_x.kruns = g_kernel_runs;
    PH(5);
    u32 mode = (r[0x25E] >> 8) & 3;
    DkPrimitive prim = mode == 1 ? DkPrimitive_TriangleStrip : mode == 2 ? DkPrimitive_TriangleFan : DkPrimitive_Triangles;
    int lit = (r[0x8F] & 1) && !(r[0x1C6] & 1);
    cs->draws++;
    if (lit) cs->lit_draws++;
    CapOp* co = g_gpu_test == 1 ? 0 : cap_begin(CAP_DRAW);
    if (co) {
        co->target = cs->addr;
        co->w = (u16)cs->sw;
        co->h = (u16)cs->sh;
        co->scaled = (u8)cs->scaled;
        co->key = pica_fs_key();
        co->ez = (u8)ez;
        co->lit = (u8)lit;
        co->lights = lit ? (u8)((r[0x1C2] & 7) + 1) : 0;
        co->tex = (u8)(r[0x80] & 7);
        co->n = n;
        co->area = cap_area;
        float zs = pica_f24(r[0x4D]), zo = pica_f24(r[0x4E]);
        co->wbuf = !(r[0x6D] & 1);
        co->zn = zo;
        co->zf = zo - zs;
        co->state = cap_state;
    }
    int probe_skip = 0;   // 0.5.1p: the draw probe (a planted skip is part of its self-test)
    if (g_probe_on) probe_skip = probe_draw(tex, r[0x80] & 7, cs->addr, cva, &cs->img, pica_fs_key(), n, shared ? islot : 0, shared ? sslot : 0, shared ? idesc : 0,
                                            voff, vbytes, indexed ? ioff : 0, indexed ? n * 2 : 0);
    if (g_chk_rec && g_chk_n) {   // 0.5.1u: what the comparison check's log says about this draw
        ChkEnt* ce = &g_chk_ent[g_chk_n - 1];
        ce->tgt = cs->addr; ce->tw = cs->w; ce->th = cs->h; ce->scaled = (u8)cs->scaled;
        ce->dtgt = ds ? ds->addr : 0; ce->key = pica_fs_key(); ce->verts = n; ce->tex_on = (u8)(r[0x80] & 7);
    }
    if (g_gpu_test != 1) {   // 0.5.1o: the hazard checker, reads first (a draw reading its own target shows as one)
        u32 dn = ++g_hz_draw_n;
        u64 fk = pica_fs_key();
        for (int u = 0; u < 3; u++) if (tex[u] && ((r[0x80] >> u) & 1)) hz_access(tex[u], 0, HZ_DRAW, cs->addr, dn, fk);
        if (lit) hz_access(&g_lut_img, 0, HZ_DRAW, cs->addr, dn, fk);
        if (r[0x113] && ((r[0x107] >> 8) & 0xF)) hz_access(&cs->img, 1, HZ_DRAW, cs->addr, dn, fk);
        if (ds) hz_access(&ds->img, 1, HZ_DRAW, cs->addr, dn, fk);
    }
    if (g_gpu_test == 1 || probe_skip) {}   // GPU test: everything but the draw itself
    else if (indexed) {
        dkCmdBufBindIdxBuffer(g_cmd, DkIdxFormat_Uint16, g_dyn_gpu + ioff);
        dkCmdBufDrawIndexed(g_cmd, prim, n, 1, 0, 0, 0);
        GPU_WORK();
        g_render_pending = 1;   // 0.5.1x
    } else { dkCmdBufDraw(g_cmd, prim, n, 1, 0, 0); GPU_WORK(); g_render_pending = 1; }
    cap_end(co);
    g_state_valid = 1;   // what this list has bound is now known (state uploads: on change)
    if (sv_override) { g_state_valid = 0; g_x.valid = 0; }   // 0.5.1y: the real state is bound again by the next draw
    if (r[0x113] && ((r[0x107] >> 8) & 0xF)) cs->gpu_dirty = 1;
    surf_written(cs);
    PH(6);
    g_draws_total++;
    g_ab_draws++;
    if (++g_draws_since_flush >= 256) flush(0);
    return 1;
}

// ---- hooks from the GSP side ------------------------------------------------------------------------

static void dk_sync(u32 a, u32 n) { g_gx_serial++; if (n) sync_range(a, n); }

static void dk_invalidate(u32 a, u32 n) {
    g_gx_serial++;   // Option A: a translated draw state is not used across this
    g_why = WHY_CPU_WRITE;
    if (n && in_vram(a, n)) {   // the CPU wrote VRAM: the GPU's copy takes it
        vram_will_write(a, n);
        vram_upload(a, n);
        vram_touch(a, n);
        return;
    }
    for (int k = 0; k < MAX_SURF; k++)
        if (overlaps(&g_surf[k], a, n)) {
            if (g_surf[k].gpu_dirty) surf_readback(&g_surf[k]);   // keep what the GPU drew outside the write
            g_surf[k].cpu_dirty = 1;
        }
    g_why = WHY_OTHER;
    for (int k = 0; k < MAX_TEX; k++) {
        Tex* t = &g_tex[k];
        if (t->used && a < t->addr + t->w * t->h * k_tex_bits[t->fmt] / 8 && t->addr < a + n) t->checked_frame = ~0u;
    }
}

static void dk_fill(u32 start, u32 end, u32 value, u32 width) {
    g_gx_serial++;
    // a fill that covers a whole surface becomes a GPU clear; anything else is re-uploaded later
    for (int k = 0; k < MAX_SURF; k++) {
        Surf* s = &g_surf[k];
        if (!s->used || !overlaps(s, start, end - start)) continue;
        if (start <= s->addr && end >= s->addr + s->bytes) {
            s->clear_pending = 1;
            if (s->depth) s->clear_value = value;
            else if (width & 2) s->clear_value = value;   // 32-bit fill of an RGBA8 target: R G B A from the top byte
            else s->clear_value = (value << 8) | 0xFF;      // 24-bit fill: RGB
            s->gpu_dirty = 0;
            s->cpu_dirty = 0;
        } else {
            if (s->gpu_dirty) surf_readback(s);
            s->cpu_dirty = 1;
        }
    }
}

// A transfer or copy that reads only a render target the GPU drew since it was last stored (and
// nothing else not yet stored) can read its image directly: no store to VRAM first. The render
// target stays unstored until something else needs its VRAM. Port menu: Copies, From images (1)
// or Through VRAM (0).
static int g_img_path = 1;
void dkr_set_img_path(int on) { g_img_path = on; }
static Surf* img_source_ex(u32 a, u32 n, int force);
static Surf* img_source(u32 a, u32 n) { return img_source_ex(a, n, 0); }
static Surf* img_source_ex(u32 a, u32 n, int force) {
    if (!g_img_path && !force) return 0;
    Surf* src = 0;
    for (int k = 0; k < MAX_SURF; k++) {
        Surf* s = &g_surf[k];
        if (!overlaps(s, a, n) || s->depth || !s->gpu_dirty) continue;   // depth is never stored; VRAM is current for the rest
        if (src) return 0;
        src = s;
    }
    if (!src || src->clear_pending || a < src->addr || a + n > src->addr + src->bytes || (src->w & 7) || (src->h & 7)) return 0;
    return src;
}

// ---- the top screen at the scaler's size ----------------------------------------------------------
// A display transfer of a whole scaled 3D render target into a 240 x 400 framebuffer (the game's
// last step of each eye's picture) also makes the screen-sized picture from the large image, kept
// per framebuffer address. main_nx.c shows it in place of the framebuffer while that framebuffer's
// VRAM is still what the transfer wrote (its version), and falls back to the framebuffer otherwise.
#define HIRES_N 4
static DkMemBlock g_hires_mem;
static DkImage g_hires_img[HIRES_N];
static int g_hires_scale;                       // the size the images were set up for
static volatile u32 g_hires_addr[HIRES_N];
static u32 g_hires_bytes[HIRES_N];   // 0.5.1i: the framebuffer bytes the transfer wrote (its own format)
// 0.5.1i: why a top screen is shown at native size (run009: 151 of 294 per 5 s, the picture going
// sharp and soft every few frames, seen as flicker all over the 3D scene)
enum { HW_NONE, HW_DROPPED, HW_N };
static u32 g_hires_drop_addr[8];
static int g_hires_drop_pos;
static unsigned g_hires_why[HW_N];
static unsigned g_hires_drop_logged;
static u32 g_hires_next;
static unsigned g_hires_made;
static void hires_setup(void) {
    if (g_hires_scale == g_scale) return;
    g_hires_scale = g_scale;
    for (int k = 0; k < HIRES_N; k++) g_hires_addr[k] = 0;
    if (g_scale == 2) return;
    DkImageLayoutMaker lm;
    DkImageLayout lay;
    dkImageLayoutMakerDefaults(&lm, g_dev);
    lm.flags = DkImageFlags_UsageLoadStore | DkImageFlags_Usage2DEngine;
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = 400 * g_scale / 2;
    lm.dimensions[1] = 240 * g_scale / 2;
    dkImageLayoutInitialize(&lay, &lm);
    u32 a = dkImageLayoutGetAlignment(&lay), size = ((u32)dkImageLayoutGetSize(&lay) + a - 1) & ~(a - 1);
    for (int k = 0; k < HIRES_N; k++) IMG_INIT(&g_hires_img[k], &lay, g_hires_mem, k * size);
}
static volatile int g_dump_req;
static void dump_all(Surf* src, int slot);
// test12c: framebuffers the game has latched as the top screen's right eye and never as its left:
// the Switch never shows them, so they get no large picture (it would be made and never seen)
static u32 g_eye_left[4], g_eye_right[4];
static int eye_has(const u32* set, u32 a) { for (int k = 0; k < 4; k++) if (set[k] == a) return 1; return 0; }
static void eye_add(u32* set, u32 a) { if (!a || eye_has(set, a)) return; for (int k = 0; k < 4; k++) if (!set[k]) { set[k] = a; return; } }
static void hires_capture(const u32* d, u32 outb) {
    int right_only = eye_has(g_eye_right, d[1]) && !eye_has(g_eye_left, d[1]);
    // a whole 240 x 400 picture, not shrunk, tiled in and linear out (flags bits 1 and 5 clear)
    if (g_scale == 2 || ((d[4] >> 24) & 3) || (d[4] & 0x22) || d[2] != 0x019000F0 || d[3] != 0x019000F0) return;
    Surf* src = 0;
    for (int k = 0; k < MAX_SURF; k++) {
        Surf* s = &g_surf[k];
        if (s->used && !s->depth && s->scaled && s->addr == d[0] && s->w == 240 && s->h == 400) { src = s; break; }
    }
    if (!src || src->cpu_dirty || src->clear_pending) return;
    if (right_only) { g_hires_skipped++; return; }   // test12c: never shown, not made
    hires_setup();
    int slot = -1;
    for (int k = 0; k < HIRES_N; k++) if (g_hires_addr[k] == d[1]) slot = k;
    if (slot < 0) slot = (int)(g_hires_next++ % HIRES_N);
    g_hires_addr[slot] = 0;   // not valid while it is redone
    u32 q[16] = {d[4] & 1};
    q[12] = src->sw; q[13] = src->sh;
    kernel(K_HIRES, q, src->sw * src->sh, &src->img, &g_hires_img[slot]);
    if (g_dump_req) dump_all(src, slot);
    g_hires_addr[slot] = d[1];
    g_hires_bytes[slot] = outb;
    g_hires_made++;
}
// Anything else written into a framebuffer (exactly its bytes: test 18 compared 4 KB page versions,
// and the framebuffer shares a page with the render target after it, cleared every frame, so the
// large picture was shown for only 1 picture in 5) drops its large picture. Called by vram_touch
// before hires_capture records the transfer's own write.
// 0.5.1i: by the bytes the transfer really wrote (its output format: 2, 3 or 4 a pixel), not 3 a
// pixel always: with a 2-byte framebuffer the next one (the right eye) can start inside the 3-byte
// span, and its transfer dropped the left eye's large picture
static void hires_written(u32 a, u32 n) {
    for (int k = 0; k < HIRES_N; k++) {
        u32 f = g_hires_addr[k];
        u32 fb = g_hires_bytes[k] ? g_hires_bytes[k] : 240 * 400 * 3;
        if (f && a < f + fb && f < a + n) {
            g_hires_addr[k] = 0;
            g_hires_drop_addr[g_hires_drop_pos] = f;
            g_hires_drop_pos = (g_hires_drop_pos + 1) & 7;
            if (g_hires_drop_logged < 30) {
                g_hires_drop_logged++;
                msr_receipt("gpu: large top screen picture of %08X dropped: %u bytes written at %+d from it (the picture's %u bytes)",
                            (unsigned)f, (unsigned)n, (int)(a - f), (unsigned)fb);
            }
        }
    }
}
// Pictures of the renderer's own images, for finding what goes wrong at a larger size: both sticks
// pressed in sets the request (main_nx.c), and the next large top-screen picture saves the render
// target it came from, the picture itself and the snapshots and textures of the copies.
static char g_dump_prefix[256];
void dkr_request_dump(const char* prefix) { snprintf(g_dump_prefix, sizeof g_dump_prefix, "%s", prefix); g_dump_req = 1; }
static void dump_image(const DkImage* img, u32 w, u32 h, const char* name) {
    if (!w || !h || w * h * 4 > RB_SIZE) { msr_receipt("dump: %s %ux%u too large, skipped", name, w, h); return; }
    u32 q[16] = {0};
    q[12] = w; q[13] = h;
    kernel(K_DUMP, q, w * h, img, 0);
    flush(1);
    armDCacheFlush(g_rb_cpu, w * h * 4);
    u8* rgb = malloc(w * h * 3);
    if (!rgb) return;
    const u32* px = (const u32*)g_rb_cpu;
    unsigned sum = 0;
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++) {
            u32 c = px[(h - 1 - y) * w + x];
            u8* o = rgb + (y * w + x) * 3;
            o[0] = c & 0xFF; o[1] = (c >> 8) & 0xFF; o[2] = (c >> 16) & 0xFF;
            sum += o[0] + o[1] + o[2];
        }
    char path[320];
    snprintf(path, sizeof path, "%s_%s.png", g_dump_prefix, name);
    int msr_write_png(const char* path, const u8* rgb, u32 w, u32 h);
    msr_write_png(path, rgb, w, h);
    free(rgb);
    msr_receipt("dump: %s %ux%u, mean level %u", name, w, h, sum / (w * h * 3));
}
static void dump_all(Surf* src, int slot) {
    g_dump_req = 0;
    msr_receipt("dump: scale %d, target %08X %ux%u image %ux%u", g_scale, src->addr, src->w, src->h, src->sw, src->sh);
    dump_image(&src->img, src->sw, src->sh, "target");
    dump_image(&g_hires_img[slot], 400 * g_scale / 2, 240 * g_scale / 2, "screen");
    for (int k = 0; k < SHADOW_N; k++) {
        Shadow* h = &g_shadow[k];
        if (!h->dst) continue;
        msr_receipt("dump: copy %d to %08X valid %d built %d tw %u rows %u fmt %u snapshot %ux%u texture h %u", k, h->dst, h->valid, h->built,
                    h->tw, h->rows, h->fmt, h->sw, h->sh, h->tex_h);
        char nm[32];
        snprintf(nm, sizeof nm, "snap%d", k);
        if (h->sw) dump_image(&h->snap, h->sw, h->sh, nm);
        snprintf(nm, sizeof nm, "tex%d", k);
        if (h->tex_h) dump_image(&h->tex, h->tw * h->sh / h->rows, h->tex_h * h->sh / h->rows, nm);
    }
}
// main_nx.c: the large picture for the top screen's framebuffer at addr, if there is a current one.
int dkr_hires_top(u32 addr, DkImage** img, u32* w, u32* h) {
    if (g_hires_scale == 2 || g_scale != g_hires_scale) return 0;
    for (int k = 0; k < HIRES_N; k++)
        if (g_hires_addr[k] == addr) {
            *img = &g_hires_img[k];
            *w = 400 * g_hires_scale / 2;
            *h = 240 * g_hires_scale / 2;
            return 1;
        }
    int why = HW_NONE;
    for (int k = 0; k < 8; k++)
        if (g_hires_drop_addr[k] == addr) why = HW_DROPPED;
    g_hires_why[why]++;
    return 0;
}
// 0.5.1i: why native pictures were shown, for the receipt (per report)
void dkr_hires_why(unsigned out[2]) {
    out[0] = g_hires_why[HW_NONE];
    out[1] = g_hires_why[HW_DROPPED];
    for (int k = 0; k < HW_N; k++) g_hires_why[k] = 0;
}
unsigned dkr_hires_count(void) { unsigned n = g_hires_made; g_hires_made = 0; return n; }

// GX commands on VRAM, done on the GPU (pica_gx_hook): see hle_hid_gsp.c for the command words.
static const u32 k_fb_bytes[8] = {4, 3, 2, 2, 2, 4, 4, 4};
static int dk_gx(int op, const u32* d) {
    g_gx_serial++;
    if (op == 2) {   // fill: start, end, value, width
        u32 start = d[0], end = d[1], value = d[2], width = d[3];
        if (!in_vram(start, end - start) || (start & 3) || (end & 3)) return 0;
        pic_overwrite(start, end - start);
        g_why = WHY_FILL;
        for (int k = 0; k < MAX_SURF; k++) {
            Surf* s = &g_surf[k];
            if (!s->used || !overlaps(s, start, end - start)) continue;
            if (!(start <= s->addr && end >= s->addr + s->bytes) && s->gpu_dirty) surf_readback(s);   // keep the rest
            if (start <= s->addr && end >= s->addr + s->bytes) {   // the whole surface: a GPU clear
                s->clear_pending = 1;
                if (s->depth) s->clear_value = value;
                else if (width & 2) s->clear_value = value;
                else s->clear_value = (value << 8) | 0xFF;
                s->gpu_dirty = 0;
                s->cpu_dirty = 0;
            } else if (!s->depth) {
                s->cpu_dirty = 1;
                s->clear_pending = 0;
            }
        }
        u32 q[16] = {start - VRAM_BASE, end - VRAM_BASE, value, width};
        kernel(K_FILL, q, (end - start + 3) / 4 + 1, 0, 0);
        vram_touch(start, end - start);
        return 1;
    }
    if (op == 3) {   // display transfer: input, output, input size, output size, flags
        u32 fi = (d[4] >> 8) & 7, fo = (d[4] >> 12) & 7, down = (d[4] >> 24) & 3;
        u32 ow = (d[3] & 0xFFFF) >> (down ? 1 : 0), oh = (d[3] >> 16) >> (down == 2 ? 1 : 0);
        u32 inb = (d[2] & 0xFFFF) * (d[2] >> 16) * k_fb_bytes[fi], outb = ow * oh * k_fb_bytes[fo];
        if (!inb || !outb || !in_vram(d[0], inb) || !in_vram(d[1], outb) || ((d[0] | d[1]) & 3) || (ow * oh) & 3) return 0;
        MSR_PERF_BEGIN(PERF_TRANSFER);
        u32 iw = d[2] & 0xFFFF, ih = d[2] >> 16;
        // tiled input only; Screens (test12) uses the image whatever the Copies row says
        int screen_shaped = !(d[4] & 0x22) && !((d[4] >> 24) & 3) && d[2] == 0x019000F0u && (d[3] & 0xFFFF) == 240 && ((d[3] >> 16) == 400 || (d[3] >> 16) == 320);
        int count = g_pic_on && screen_shaped;   // refusals are counted for whole-screen transfers only
        Surf* is = (d[4] & 2) ? 0 : img_source_ex(d[0], inb, count);
        // test12b: the render target's format and the transfer's are numbered differently (3 and 2
        // are both RGB565), so they match by pixel size; the kernels encode with the target's own
        if (!is) { if (count) g_pic_refuse[(d[4] & 2) ? 0 : 1]++; }
        else if (is->addr != d[0] || is->w != iw || is->h != ih) { if (count) g_pic_refuse[2]++; is = 0; }
        else if (k_bpp[is->fmt] != k_fb_bytes[fi]) { if (count) g_pic_refuse[3]++; is = 0; }
        if (is) {
            g_pic_keep = d[1];
            vram_will_write(d[1], outb);
            g_pic_keep = 0;
            if (pic_defer(d, is)) {   // test12: a picture for the screen, VRAM only if needed
                vram_touch(d[1], outb);
                hires_capture(d, outb);
                MSR_PERF_END(PERF_TRANSFER);
                return 1;
            }
            pic_overwrite(d[1], outb);   // not as a picture: an older one for this framebuffer goes
            u32 q[16] = {d[0] - VRAM_BASE, d[1] - VRAM_BASE, d[2], d[3], d[4]};
            q[8] = is->fmt;
            if (is->scaled) { q[12] = is->sw; q[13] = is->sh; }
            kernel(K_TRANSFER_IMG, q, ow * oh / 4, &is->img, 0);
            vram_touch(d[1], outb);
            hires_capture(d, outb);
            MSR_PERF_END(PERF_TRANSFER);
            return 1;
        }
        g_why = WHY_SRC;
        store_range(d[0], inb);
        pic_overwrite(d[1], outb);
        vram_will_write(d[1], outb);
        u32 q[16] = {d[0] - VRAM_BASE, d[1] - VRAM_BASE, d[2], d[3], d[4]};
        kernel(K_TRANSFER, q, ow * oh / 4, 0, 0);
        vram_touch(d[1], outb);
        hires_capture(d, outb);
        MSR_PERF_END(PERF_TRANSFER);
        return 1;
    }
    if (op == 4) {   // texture copy: input, output, size, input gap, output gap, flags
        u32 iw = (d[3] & 0xFFFF) * 16, ig = (d[3] >> 16) * 16, ow = (d[4] & 0xFFFF) * 16, og = (d[4] >> 16) * 16;
        u32 size = d[2] & ~15u;
        u32 in_span = iw ? size + size / iw * ig : size, out_span = ow ? size + size / ow * og : size;
        if (!size || !in_vram(d[0], in_span) || !in_vram(d[1], out_span) || ((d[0] | d[1]) & 3)) return 0;
        if (d[0] < d[1] + out_span && d[1] < d[0] + in_span) return 0;   // overlapping copies stay on the CPU
        MSR_PERF_BEGIN(PERF_TEXCOPY);
        Surf* is = img_source(d[0], in_span);
        if (is) {
            vram_will_write(d[1], out_span);
            u32 q[16] = {d[0] - VRAM_BASE, d[1] - VRAM_BASE, size, 0, iw, ig, ow, og, is->addr - VRAM_BASE, is->w, is->h, is->fmt,
                         is->scaled ? is->sw : 0, is->scaled ? is->sh : 0};
            kernel(K_COPY_IMG, q, size / 4, &is->img, 0);
            vram_touch(d[1], out_span);
            shadow_capture(d, size, iw, ig, ow, og, out_span);
            MSR_PERF_END(PERF_TEXCOPY);
            return 1;
        }
        g_why = WHY_SRC;
        store_range(d[0], in_span);
        vram_will_write(d[1], out_span);
        u32 q[16] = {d[0] - VRAM_BASE, d[1] - VRAM_BASE, size, 0, iw, ig, ow, og};
        kernel(K_COPY, q, size / 4, 0, 0);
        vram_touch(d[1], out_span);
        shadow_capture(d, size, iw, ig, ow, og, out_span);
        MSR_PERF_END(PERF_TEXCOPY);
        return 1;
    }
    if (op == 0) {   // DMA: source, destination, size
        u32 src = d[0], dst = d[1], n = d[2];
        if (!n || !src || !dst || !in_vram(dst, n)) return 0;   // into guest memory: the CPU path (it syncs)
        if (in_vram(src, n)) {
            if (src < dst + n && dst < src + n) return 0;
            g_why = WHY_SRC;
            store_range(src, n);
            vram_will_write(dst, n);
            ts_mark(TS_VRAM);
            CapOp* co = cap_begin(CAP_DMA);
            if (co) {
                co->target = dst;
                co->n = n;
            }
            xfer_pre();   // 0.5.1x
            dkCmdBufCopyBuffer(g_cmd, g_vram_gpu + (src - VRAM_BASE), g_vram_gpu + (dst - VRAM_BASE), n);
            xfer_post();
            cap_end(co);
            GPU_WORK();
            gpu_barrier();
            vram_touch(dst, n);
            return 1;
        }
        g_why = WHY_SRC;
        store_range(src, n);   // a render target in guest memory reaches it first
        memmove(g_mem + dst, g_mem + src, n);   // guest memory -> VRAM: the CPU's copy too
        vram_will_write(dst, n);
        vram_upload(dst, n);
        vram_touch(dst, n);
        return 1;
    }
    return 0;
}

// A picture was latched for display: everything queued so far goes to the GPU, so the screen output
// (on the main thread, the same queue) sees it.
// switch-test5 frame pacing (port menu, on by default): the game's work could pile up far ahead of
// the GPU (the overworld put about 5 pictures a second on screen while the game made 43, each
// present waiting behind the queue). With pacing on, each latch waits for the GPU to finish the
// work submitted PACE_DEPTH latches ago, so the game stays a few pictures ahead at most.
#define PACE_DEPTH 3
static volatile int g_pacing;
static DkFence g_pace_fence[PACE_DEPTH + 1];
static u8 g_pace_valid[PACE_DEPTH + 1];
static u32 g_pace_n;
static u64 g_pace_wait_ns, g_pace_wait_max_ns;
void dkr_set_pacing(int on) { g_pacing = on; }
void dkr_pace_stats(u64* total_ns, u64* max_ns) { *total_ns = g_pace_wait_ns; *max_ns = g_pace_wait_max_ns; g_pace_wait_ns = g_pace_wait_max_ns = 0; }
static void dk_latch(int screen) {
    g_gx_serial++;
    if (screen == 0) {   // test12c: which framebuffers are left and right eyes (hires_capture)
        eye_add(g_eye_left, msr_fb[0].left);
        if (msr_fb[0].right != msr_fb[0].left) eye_add(g_eye_right, msr_fb[0].right);
    }
    flush(0);
    if (screen == 0) {
        g_rep_pics++;
        // 0.5.1w: the gaps between top-screen pictures, as the player sees them (a check's pause is left out)
        static u64 last;
        u64 now = armTicksToNs(armGetSystemTick());
        if (last && !g_gap_skip) {
            u64 gap = now - last;
            if (gap > 20000000ull) g_gap_late++;
            if (gap > 36000000ull) g_gap_late2++;
            g_gap_n++;
            rot_picture(gap);
        }
        if (g_gap_skip) g_gap_skip--;
        chk_latch();
        last = armTicksToNs(armGetSystemTick());
    }   // 0.5.1u: the comparison check starts or ends at a top-screen picture
    g_guard_latches++;   // 0.5.1q: the overwrite guard's picture count
    if (g_shared_test == 12 && g_desc_shared) flush(1);   // 0.5.1q GPU test "Shared: idle each picture"
    u32 i = g_pace_n % (PACE_DEPTH + 1);
    g_pace_fence[i] = g_last_fence;
    g_pace_valid[i] = 1;
    g_pace_n++;
    static u64 wait_since_top;   // 0.5.1j: the pacing waits since the last top-screen latch
    u32 old = (g_pace_n + 0) % (PACE_DEPTH + 1);   // the oldest of the ring: PACE_DEPTH latches back
    if (g_pacing && g_pace_valid[old]) {
        u64 t0 = armTicksToNs(armGetSystemTick());
        dkFenceWait(&g_pace_fence[old], -1);
        u64 dt = armTicksToNs(armGetSystemTick()) - t0;
        g_pace_valid[old] = 0;
        g_pace_wait_ns += dt;
        if (dt > g_pace_wait_max_ns) g_pace_wait_max_ns = dt;
        wait_since_top += dt;
    }
    if (screen == 0) {   // 0.5.1j: the capture, trace and A/B count top-screen pictures
        g_last_latch_wait = wait_since_top;
        wait_since_top = 0;
        cap_frame();
        ab_frame();
    }
    probe_frame(screen);   // 0.5.1p: the draw probe's pictures end at either screen's latch
}

// The screens, converted on the GPU from its VRAM into out (top 400x240 then bottom 320x240, RGBA8,
// rows bottom to top as the swapchain wants). Recorded into the caller's command buffer; returns
// 0 for a framebuffer outside VRAM (the caller converts that one on the CPU).
int dkr_record_screen(DkCmdBuf cmd, int screen, u32 addr, u32 stride, u32 format, DkGpuAddr out, u32 out_word) {
    if (g_probe_on) probe_event(PEV_PRESENT, (u16)screen, 0, addr);   // 0.5.1p: the main thread's screen reads, in the probe's timeline
    u32 W = screen ? 320 : 400, bpp = (format & 7) == 0 ? 4 : (format & 7) == 1 ? 3 : 2;
    u32 bytes = W * (stride ? stride : 240 * bpp);
    if (!in_vram(addr, bytes)) return 0;
    u32 q[16] = {addr - VRAM_BASE, stride, format, W, out_word, 1};
    DkBufExtents sb[2] = {{g_vram_gpu, VRAM_SIZE}, {out, (400 + 320) * 240 * 4}};
    DkShader const* sh = &g_k[K_SCREEN];
    // test12: straight from the framebuffer's picture when there is one (k_picscreen)
    int pic = -1;
    for (int k = 0; k < PIC_N && pic < 0; k++) {
        Pic* p = &g_pic[k];
        if (__atomic_load_n(&p->pub_addr, __ATOMIC_ACQUIRE) != addr) continue;
        __atomic_or_fetch(&g_pic_busy, 1u << k, __ATOMIC_ACQ_REL);   // pic_defer leaves it alone from here
        u32 fo = p->pub_fo, oh = p->pub_oh;
        if (__atomic_load_n(&p->pub_addr, __ATOMIC_ACQUIRE) != addr) continue;   // changed meanwhile: look again
        if (fo == (format & 7) && oh == W && (!stride || stride == 240 * k_bpp_fb(fo))) pic = k;
        else { g_pic_vram_pending++; break; }   // receipt: should stay 0 (the screen would be stale)
    }
    if (pic >= 0) {
        q[0] = 0; q[1] = 0;
        sb[0].addr = g_pic_gpu + (u32)pic * PIC_WORDS * 4;
        sb[0].size = PIC_WORDS * 4;
        sh = &g_k[K_PICSCREEN];
        g_pic_shown++;
    } else g_pic_vram_screens++;
    DkGpuAddr ubo = dkMemBlockGetGpuAddr(g_ubo) + 0x1100;   // the main thread's own slot
    dkCmdBufPushConstants(cmd, ubo, 64, 0, 64, q);
    DkBufExtents ub = {ubo, 64};
    dkCmdBufBindUniformBuffers(cmd, DkStage_Compute, 0, &ub, 1);
    dkCmdBufBindStorageBuffers(cmd, DkStage_Compute, 0, sb, 2);
    dkCmdBufBindShaders(cmd, DkStageFlag_Compute, &sh, 1);
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Shader);   // the game's VRAM writes first
    dkCmdBufDispatchCompute(cmd, (W * 240 + 63) / 64, 1, 1);
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Shader | DkInvalidateFlags_L2Cache);
    return 1;
}

void dkr_vram_stats(unsigned* out) { for (int k = 0; k < K_COUNT; k++) { out[k] = g_vram_ops[k]; g_vram_ops[k] = 0; } }

void dkr_frame_end(void) { g_frame++; g_hz_draw_n = 0; }

// ---- setup ------------------------------------------------------------------------------------------------

// ---- the shader pack ----------------------------------------------------------------------------
// shaders.pack holds the game's vertex shaders translated to Switch shaders ahead of time
// (tools/shaders/pica2glsl.py and mkpack.py). Layout: "MSRVSPK1", u32 count, u32 0, then count
// entries {u64 key, u32 offset, u32 size} sorted by key, then the .dksh files at those offsets.
// A configuration missing from the pack runs on the interpreter (pica_vsh.glsl) and is appended
// to vs_new.bin so the next pack can include it.
typedef struct { u64 key; u32 offset, size; } PackEntry;
static PackEntry* g_pack;
static DkShader* g_pack_sh;
static u8* g_pack_ready;
static u32 g_pack_n;
static DkMemBlock g_pack_code;
static char g_new_path[256], g_fs_new_path[256];
static unsigned g_vs_hits, g_vs_misses;
static const DkShader* rt_find(u64 key);
static int compile_request(u64 key, int vert, int ez);
static void defer_record(const char* path, int vert, u64 key);
static void fs_compile_poll(void);
static volatile unsigned g_jobs_live;
static unsigned g_rt_version;
static int g_force_vs_interp, g_force_fs_general;
// Comparison switches for tests: run every draw on the interpreter vertex shader and/or the general
// fragment shader, as test builds 1 and 2 did.
void dkr_force_general(int vs, int fs) { g_x.valid = 0; g_force_vs_interp = vs; g_force_fs_general = fs; g_force_version++; }

// The pack, from memory (built into msr.nro). new_path and fs_new_path collect missing configurations.
void dkr_load_pack(const u8* data, size_t size, const char* new_path, const char* fs_new_path) {
    xc_clear();
    snprintf(g_new_path, sizeof g_new_path, "%s", new_path);
    snprintf(g_fs_new_path, sizeof g_fs_new_path, "%s", fs_new_path);
    if (!data || size < 16 || memcmp(data, "MSRVSPK1", 8)) {
        msr_receipt("gpu: no shader pack in this build; every draw uses the general shaders");
        return;
    }
    u32 n;
    memcpy(&n, data + 8, 4);
    if (16 + (size_t)n * sizeof(PackEntry) > size) { msr_receipt("gpu: shader pack is cut short"); return; }
    g_pack = (PackEntry*)malloc(n * sizeof *g_pack);
    memcpy(g_pack, data + 16, n * sizeof *g_pack);
    u32 code_size = (u32)((size + DK_SHADER_CODE_UNUSABLE_SIZE + DK_MEMBLOCK_ALIGNMENT - 1) & ~(DK_MEMBLOCK_ALIGNMENT - 1));
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, g_dev, code_size);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
    g_pack_code = dkMemBlockCreate(&mm);
    memcpy(dkMemBlockGetCpuAddr(g_pack_code), data, size);
    g_pack_sh = (DkShader*)calloc(n, sizeof *g_pack_sh);
    g_pack_ready = (u8*)calloc(n, 1);
    g_pack_n = n;
    msr_receipt("gpu: shader pack with %u shaders (%u bytes)", n, (unsigned)size);
}

// Finds a key in the pack and prepares its shader the first time; null when it is not there.
static const DkShader* pack_find(u64 key) {
    u32 lo = 0, hi = g_pack_n;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        if (g_pack[mid].key < key) lo = mid + 1; else hi = mid;
    }
    if (lo >= g_pack_n || g_pack[lo].key != key) return 0;
    if (!g_pack_ready[lo]) {
        DkShaderMaker sm;
        dkShaderMakerDefaults(&sm, g_pack_code, g_pack[lo].offset);
        dkShaderInitialize(&g_pack_sh[lo], &sm);
        g_pack_ready[lo] = 1;
    }
    return &g_pack_sh[lo];
}

// A configuration missing from the pack: a receipt line and a dump for the next pack, once each.
static int first_miss(u64 key) {
    static u64 told[512];
    static unsigned ntold;
    for (unsigned k = 0; k < ntold; k++) if (told[k] == key) return 0;
    if (ntold < 512) told[ntold++] = key;
    return 1;
}

static unsigned g_rt_version_seen_vs;
static const DkShader* vs_select(void) {
    static u64 last_key;
    static const DkShader* last = 0;
    static unsigned seen_version;
    u64 key = pica_vs_key();
    if (g_jobs_live) fs_compile_poll();
    if (seen_version != g_force_version) { seen_version = g_force_version; last = 0; }
    if (g_rt_version_seen_vs != g_rt_version) { g_rt_version_seen_vs = g_rt_version; last = 0; }
    if (last && key == last_key) { if (last == &g_vsh) g_vs_misses++; else g_vs_hits++; return last; }
    last_key = key;
    const DkShader* sh = g_force_vs_interp ? 0 : pack_find(key);
    if (!sh && !g_force_vs_interp) sh = rt_find(key);
    if (sh) { g_vs_hits++; return last = sh; }
    if (g_force_vs_interp) { g_vs_misses++; return last = &g_vsh; }
    g_vs_misses++;
    if (first_miss(key)) {
        msr_receipt("gpu: vertex shader %016llX is not in the pack; compiling it on the Switch, the interpreter meanwhile (saved to vs_new.bin)",
                    (unsigned long long)key);
        defer_record(g_new_path, 1, key);
    }
    if (compile_request(key, 1, 0)) { last = 0; return &g_vsh; }   // asks again next draw until it is ready
    return last = &g_vsh;
}

// ---- switch-test10: a close match while a fragment shader compiles ------------------------------
// The general shader cost 4 to 5 times a specialized one per draw, so a burst of new shaders made a
// slow stretch. While a configuration compiles, its draws use the packed shader whose configuration
// is closest instead: same texture units, lighting on or off, alpha test on or off and w-buffer,
// and the fewest other key registers different (at most NEAR_MAX). The pack's configurations come
// from the fs.bin built into the .nro (dkr_set_fsrec). Usually a lighting detail differs, so the
// draw looks nearly right for the moment the compile takes.
#define NEAR_MAX 16
#define NEAR_REGS 45
static u32 g_near_n, g_near_regs[NEAR_REGS];
static u64* g_near_key;
static u32 (*g_near_vals)[NEAR_REGS];
static u32* g_near_wbuf;
void dkr_set_fsrec(const u8* rec, size_t size) {
    if (!rec || size < 20) return;
    u32 n = 0;
    for (size_t pos = 0; pos + 16 <= size;) {
        u32 h[4];
        memcpy(h, rec + pos, 16);
        if (h[3] == NEAR_REGS) n++;
        pos += 16 + 8 * (size_t)h[3] + 4;
    }
    g_near_key = (u64*)malloc(n * sizeof *g_near_key);
    g_near_vals = malloc(n * sizeof *g_near_vals);
    g_near_wbuf = (u32*)malloc(n * sizeof *g_near_wbuf);
    if (!g_near_key || !g_near_vals || !g_near_wbuf) return;
    for (size_t pos = 0; pos + 16 <= size;) {
        u32 h[4];
        memcpy(h, rec + pos, 16);
        if (h[3] == NEAR_REGS && g_near_n < n) {
            u32 k = g_near_n++;
            g_near_key[k] = (u64)h[1] | ((u64)h[2] << 32);
            for (u32 i = 0; i < NEAR_REGS; i++) {
                u32 rv[2];
                memcpy(rv, rec + pos + 16 + 8 * i, 8);
                g_near_regs[i] = rv[0];
                g_near_vals[k][i] = rv[1];
            }
            memcpy(&g_near_wbuf[k], rec + pos + 16 + 8 * NEAR_REGS, 4);
        }
        pos += 16 + 8 * (size_t)h[3] + 4;
    }
    msr_receipt("gpu: %u packed configurations available as close matches while shaders compile", g_near_n);
}
// The closest packed shader for the current configuration, or 0 when none is close enough.
static const DkShader* nearest_fs(u64 base) {
    static u64 cache_key[256];
    static const DkShader* cache_sh[256];
    static unsigned cache_n;
    for (unsigned k = 0; k < cache_n; k++) if (cache_key[k] == base) return cache_sh[k];
    u32 regs[64], vals[64], wbuf;
    unsigned np = pica_fs_pairs(regs, vals, &wbuf);
    const DkShader* best = 0;
    if (np == NEAR_REGS && g_near_n) {
        int bi = -1;
        unsigned bd = NEAR_MAX + 1;
        for (u32 k = 0; k < g_near_n; k++) {
            if (g_near_wbuf[k] != wbuf) continue;
            unsigned d = 0;
            int ok = 1;
            for (u32 i = 0; i < NEAR_REGS && ok; i++) {
                u32 a = g_near_vals[k][i], b = vals[i], r = g_near_regs[i];
                if (r == 0x80 || r == 0x8F || r == 0x1C6) { if (a != b) ok = 0; }
                else if (r == 0x104) { if ((a ^ b) & 1) ok = 0; else if (a != b) d++; }
                else if (a != b) d++;
            }
            if (ok && d < bd) { bd = d; bi = (int)k; if (!d) break; }
        }
        if (bi >= 0) best = pack_find(g_near_key[bi]);
    }
    if (cache_n < 256) { cache_key[cache_n] = base; cache_sh[cache_n] = best; cache_n++; }
    return best;
}

// The fragment shader for this draw. *ez is set when it is the early-depth variant (no depth write;
// the caller gives the viewport the PICA depth mapping instead): only for a z-buffer whose mapping
// stays inside 0..1. While the configuration is being compiled on the Switch the draw runs on the
// general shader.
#define EZ_BIT (1ull << 63)
static const DkShader* fs_select(int* ez) {
    static u64 last_key;
    static int last_ez;
    static const DkShader* last = 0;
    static unsigned seen_version;
    const u32* r = g_pica.reg;
    float scale = pica_f24(r[0x4D]), offset = pica_f24(r[0x4E]);
    float nearz = offset, farz = offset - scale;
    int want_ez = (r[0x6D] & 1) && nearz >= 0 && nearz <= 1 && farz >= 0 && farz <= 1;
    u64 base = pica_fs_key();
    u64 key = base ^ (want_ez ? EZ_BIT : 0);
    if (g_jobs_live) fs_compile_poll();
    if (seen_version != g_force_version) { seen_version = g_force_version; last = 0; }
    {   // 0.5.1f: a newly installed shader is looked up again (the vertex side already did this)
        static unsigned seen_rt;
        if (seen_rt != g_rt_version) {
            seen_rt = g_rt_version;
            last = 0;
        }
    }
    if (last && key == last_key) {
        if (last == &g_fsh) { g_fs_misses++; led_add(LED_FS_MISS, 1); } else g_fs_hits++;
        *ez = last_ez;
        if (last_ez) g_ez_draws++;
        return last;
    }
    *ez = 0;
    if (g_force_fs_general) { { g_fs_misses++; led_add(LED_FS_MISS, 1); } last_key = key; last_ez = 0; return last = &g_fsh; }
    const DkShader* sh;
    int got_ez = want_ez;
    if (!(sh = pack_find(key)) && !(sh = rt_find(key))) {
        got_ez = 0;
        if (want_ez && !(sh = pack_find(base))) sh = rt_find(base);
    }
    if (sh) {
        g_fs_hits++;
        last_key = key; last_ez = got_ez; *ez = got_ez;
        if (got_ez) g_ez_draws++;
        return last = sh;
    }
    // missing: compile it here (the exact variant wanted); the general shader only if that failed
    if (first_miss(base)) {
        msr_receipt("gpu: fragment shader %016llX is not in the pack; compiling it on the Switch (saved to fs_new.bin)",
                    (unsigned long long)base);
        defer_record(g_fs_new_path, 0, base);
    }
    // switch-test3: draws that waited out a compile froze the prologue for most of a second each
    // time. Now the draw runs on the general shader while the specialized one compiles (looks may be
    // slightly off for that moment); last stays empty so the next draw checks again.
    if (compile_request(key, 0, want_ez)) {
        last = 0;   // the next draw checks again
        const DkShader* nsh = nearest_fs(base);
        if (nsh) { g_fs_near++; led_add(LED_FS_NEAR, 1); g_sel_standin = 1; return nsh; }
        g_fs_waits++;
        return &g_fsh;
    }
    { g_fs_misses++; led_add(LED_FS_MISS, 1); }
    last_key = key; last_ez = 0;
    return last = &g_fsh;
}

unsigned dkr_fs_near_stat(void) { unsigned v = g_fs_near; g_fs_near = 0; return v; }
void dkr_fs_stats(unsigned* hits, unsigned* misses, unsigned* waits) { *hits = g_fs_hits; *misses = g_fs_misses; *waits = g_fs_waits; g_fs_hits = g_fs_misses = g_fs_waits = 0; }
static u64 g_queue_ms_max, g_queue_ms_sum, g_queue_n;   // compile request to ready, per report
void dkr_queue_stats(u64* max_ms, u64* avg_ms) { *max_ms = g_queue_ms_max; *avg_ms = g_queue_n ? g_queue_ms_sum / g_queue_n : 0; g_queue_ms_max = g_queue_ms_sum = g_queue_n = 0; }
unsigned dkr_ez_stats(void) { unsigned n = g_ez_draws; g_ez_draws = 0; return n; }

// ---- shaders compiled on the Switch -------------------------------------------------------------
// A configuration missing from the pack is turned into GLSL here exactly as the pack's tools do
// (fragment: pica_fsh.glsl with the configuration's registers as constants, as fsgen.py; vertex:
// vsgen.c, the C version of pica2glsl.py) and compiled by uam, the same compiler the pack is built
// with, linked in from tools/switch/uam. One worker thread compiles (uam's front end is shared
// state, so two at once are not safe); the result goes to sdmc:/switch/albw-nx/shadercache, which is
// loaded at start, so each configuration is compiled once per SD card. A fragment shader's draws
// wait for it; a vertex shader's draws run on the interpreter meanwhile.
int msr_uam_compile_frag(const char* glsl, const char* out_path);   // tools/switch/uam/uam_iface.cpp
int msr_uam_compile_vert(const char* glsl, const char* out_path);
#define RT_CODE_SIZE (16u << 20)
#define RT_MAX 2048
#define MAX_JOBS 64
typedef struct { u64 key; DkShader sh; } RtShader;
static RtShader g_rt[RT_MAX];
static u32 g_rt_n, g_rt_pos;
static DkMemBlock g_rt_code;
static char g_cache_dir[256];
enum { JOB_FREE, JOB_QUEUED, JOB_RUNNING, JOB_DONE, JOB_FAILED };
// 0.5.1e: t_start and t_done, to split a compile's wait into the queue, the compile and the
// install (run005: two fragment shaders compiled in about 70 ms each were ready 45 s after asked)
typedef struct { int state, vert; u64 key; char* glsl; u8* dksh; u32 size; u32 ms; u32 hits; u64 t_req, t_start, t_done; } Job;
// switch-test5: the records of missing configurations (vs_new.bin / fs_new.bin) are written to the
// SD card by the compile thread, not the graphics thread.
typedef struct { const char* path; u8* data; u32 size; } PendingWrite;
#define MAX_WRITES 128
static PendingWrite g_writes[MAX_WRITES];
static unsigned g_nwrites;
static Job g_jobs[MAX_JOBS];
static Mutex g_jmutex;
static CondVar g_jcond;
static Thread g_cthread;
static int g_compiler_on;
static u64 g_failed[256];
static unsigned g_nfailed, g_compiled, g_compile_ms, g_compile_max_ms, g_cache_loaded;

static const DkShader* rt_find(u64 key) {
    for (u32 k = 0; k < g_rt_n; k++) if (g_rt[k].key == key) return &g_rt[k].sh;
    return 0;
}

static int rt_install(u64 key, const u8* dksh, u32 size) {
    if (size < 64 || memcmp(dksh, "DKSH", 4) || g_rt_n >= RT_MAX) return 0;
    u32 pos = (g_rt_pos + DK_SHADER_CODE_ALIGNMENT - 1) & ~(DK_SHADER_CODE_ALIGNMENT - 1);
    if (pos + size + DK_SHADER_CODE_UNUSABLE_SIZE > RT_CODE_SIZE) return 0;
    memcpy((u8*)dkMemBlockGetCpuAddr(g_rt_code) + pos, dksh, size);
    DkShaderMaker sm;
    dkShaderMakerDefaults(&sm, g_rt_code, pos);
    dkShaderInitialize(&g_rt[g_rt_n].sh, &sm);
    g_rt[g_rt_n].key = key;
    g_rt_n++;
    g_rt_pos = pos + size;
    g_rt_version++;
    g_x.valid = 0;   // 0.5.1f: a kept translation may hold the stand-in this replaces
    return 1;
}

// pica_fsh.glsl for the current configuration: fsgen.py's specialize(), line for line.
// Kept for reference and comparison: test11 compiles from fs_straight.c instead.
static char* fs_source_from(const u32* regs, const u32* vals, unsigned n, u32 wbuf, int ez) {
    size_t src_len = strlen(pica_fsh_glsl);
    char* out = (char*)malloc(src_len + 64 * 64 + 1024);
    if (!out) return 0;
    char* o = out;
    o += sprintf(o, "// Specialized on the Switch from pica_fsh.glsl (dk_pica.c, fs_source).\n");
    const char* p = pica_fsh_glsl;
    int skipping = 0;
    while (*p) {
        const char* e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        char line[512];
        size_t cl = len < sizeof line - 1 ? len : sizeof line - 1;
        memcpy(line, p, cl);
        line[cl] = 0;
        p += len + (e ? 1 : 0);
        if (ez && strstr(line, "MSR-DEPTH-BEGIN")) { skipping = 1; continue; }
        if (skipping) { if (strstr(line, "MSR-DEPTH-END")) skipping = 0; continue; }
        if (strstr(line, "MSR-STRUCTURAL")) {
            o += sprintf(o, "uint reg(uint id) {\n");
            for (unsigned k = 0; k < n; k++) o += sprintf(o, "    if (id == 0x%Xu) return 0x%Xu;\n", (unsigned)regs[k], (unsigned)vals[k]);
            o += sprintf(o, "    return dreg(id);\n}\n");
        } else if (strstr(line, "MSR-WBUFFER")) {
            o += sprintf(o, "bool wbuffer() { return %s; }\n", wbuf ? "true" : "false");
        } else {
            // switch-test5: a literal reg(0xNNNu) becomes the configuration's constant (or dreg() for
            // a register outside the key), so uam does not inline the whole reg() chain there.
            // Same shader, shorter compile (measured on a PC with uam: about 20 to 45 percent).
            const char* q = p - len - (e ? 1 : 0);
            const char* qe = q + len;
            while (q < qe) {
                int ident_before = q > p - len - (e ? 1 : 0) && ((q[-1] >= 'a' && q[-1] <= 'z') || (q[-1] >= 'A' && q[-1] <= 'Z') || (q[-1] >= '0' && q[-1] <= '9') || q[-1] == '_');
                if (!ident_before && qe - q > 7 && !memcmp(q, "reg(0x", 6)) {
                    char* endp;
                    unsigned long id = strtoul(q + 6, &endp, 16);
                    if (endp < qe - 1 && endp[0] == 'u' && endp[1] == ')') {
                        unsigned k;
                        for (k = 0; k < n && regs[k] != id; k++) {}
                        if (k < n) o += sprintf(o, "(0x%Xu)", (unsigned)vals[k]);
                        else o += sprintf(o, "dreg(0x%Xu)", (unsigned)id);
                        q = endp + 2;
                        continue;
                    }
                }
                *o++ = *q++;
            }
            *o++ = '\n';
        }
    }
    *o = 0;
    return out;
}

// test11: on-console compiles use the straight-line generator (fs_straight.c), as the pack does.
static char* fs_source(int ez) {
    u32 regs[64], vals[64], wbuf;
    unsigned n = pica_fs_pairs(regs, vals, &wbuf);
    return pica_fs_straight(regs, vals, n, wbuf, ez);
}

// Writes the pending records (taken under the lock, written outside it).
static void drain_writes(void) {
    PendingWrite w[MAX_WRITES];
    mutexLock(&g_jmutex);
    unsigned n = g_nwrites;
    memcpy(w, g_writes, n * sizeof *w);
    g_nwrites = 0;
    mutexUnlock(&g_jmutex);
    for (unsigned k = 0; k < n; k++) {
        FILE* f = fopen(w[k].path, "ab");
        if (f) { fwrite(w[k].data, 1, w[k].size, f); fclose(f); }
        free(w[k].data);
    }
}

static void defer_record(const char* path, int vert, u64 key) {
    u8* pica_vs_record(u64 h, u32* size);
    u8* pica_fs_record(u64 h, u32* size);
    u32 size = 0;
    u8* data = vert ? pica_vs_record(key, &size) : pica_fs_record(key, &size);
    if (!data) return;
    mutexLock(&g_jmutex);
    if (g_nwrites < MAX_WRITES) { g_writes[g_nwrites].path = path; g_writes[g_nwrites].data = data; g_writes[g_nwrites].size = size; g_nwrites++; data = 0; }
    condvarWakeOne(&g_jcond);
    mutexUnlock(&g_jmutex);
    free(data);
}

static void compile_thread(void* arg) {
    (void)arg;
    for (;;) {
        drain_writes();
        mutexLock(&g_jmutex);
        Job* j = 0;
        for (;;) {
            // the configuration the most draws are asking for goes first
            for (int k = 0; k < MAX_JOBS; k++)
                if (g_jobs[k].state == JOB_QUEUED && (!j || g_jobs[k].hits > j->hits)) j = &g_jobs[k];
            if (j || g_nwrites) break;
            condvarWait(&g_jcond, &g_jmutex);
        }
        if (!j) { mutexUnlock(&g_jmutex); continue; }
        j->state = JOB_RUNNING;
        u64 t0 = armGetSystemTick();
        j->t_start = t0;
        mutexUnlock(&g_jmutex);
        char tmp[300], final[300];
        const char* pre = j->vert ? "vs" : "fs";
        snprintf(tmp, sizeof tmp, "%s/%s_%016llX.tmp", g_cache_dir, pre, (unsigned long long)j->key);
        snprintf(final, sizeof final, "%s/%s_%016llX.dksh", g_cache_dir, pre, (unsigned long long)j->key);
        int ok = j->vert ? msr_uam_compile_vert(j->glsl, tmp) : msr_uam_compile_frag(j->glsl, tmp);
        u8* data = 0;
        long size = 0;
        if (ok) {
            remove(final);
            rename(tmp, final);
            FILE* f = fopen(final, "rb");
            if (f) {
                fseek(f, 0, SEEK_END);
                size = ftell(f);
                fseek(f, 0, SEEK_SET);
                data = size > 0 ? (u8*)malloc(size) : 0;
                if (data && fread(data, 1, size, f) != (size_t)size) { free(data); data = 0; }
                fclose(f);
            }
        }
        u32 ms = (u32)(armTicksToNs(armGetSystemTick() - t0) / 1000000);
        mutexLock(&g_jmutex);
        free(j->glsl);
        j->glsl = 0;
        j->dksh = data;
        j->size = (u32)size;
        j->ms = ms;
        j->t_done = armGetSystemTick();
        j->state = data ? JOB_DONE : JOB_FAILED;
        mutexUnlock(&g_jmutex);
    }
}

// Finished compiles become usable shaders (on the drawing thread, which owns the code memory).
static void fs_compile_poll(void) {
    if (!mutexTryLock(&g_jmutex)) return;   // the compile thread has it for a moment: next draw
    for (int k = 0; k < MAX_JOBS; k++) {
        Job* j = &g_jobs[k];
        if (j->state == JOB_DONE) {
            if (!rt_install(j->key, j->dksh, j->size)) {
                if (g_nfailed < 256) g_failed[g_nfailed++] = j->key;
                msr_receipt("gpu: compiled %s shader %016llX did not fit", j->vert ? "vertex" : "fragment", (unsigned long long)j->key);
            } else {
                g_compiled++;
                g_compile_ms += j->ms;
                {
                    u64 qms = armTicksToNs(armGetSystemTick() - j->t_req) / 1000000;
                    if (qms > g_queue_ms_max) g_queue_ms_max = qms;
                    g_queue_ms_sum += qms;
                    g_queue_n++;
                }
                if (j->ms > g_compile_max_ms) g_compile_max_ms = j->ms;
                u64 now = armGetSystemTick();
                msr_receipt("gpu: %s shader %016llX compiled on the Switch in %u ms (queued %llu ms before it started, installed %llu ms after it finished)",
                            j->vert ? "vertex" : "fragment", (unsigned long long)j->key, j->ms,
                            (unsigned long long)(armTicksToNs(j->t_start - j->t_req) / 1000000),
                            (unsigned long long)(armTicksToNs(now - j->t_done) / 1000000));
            }
            free(j->dksh);
            j->dksh = 0;
            j->state = JOB_FREE;
            g_jobs_live--;
        } else if (j->state == JOB_FAILED) {
            if (g_nfailed < 256) g_failed[g_nfailed++] = j->key;
            msr_receipt("gpu: %s shader %016llX failed to compile on the Switch; it uses the %s", j->vert ? "vertex" : "fragment",
                        (unsigned long long)j->key, j->vert ? "interpreter" : "general one");
            j->state = JOB_FREE;
            g_jobs_live--;
        }
    }
    mutexUnlock(&g_jmutex);
}

// 1: being compiled, 0: no compiler, or it failed before (general shader or interpreter).
static int compile_request(u64 key, int vert, int ez) {
    if (!g_compiler_on) return 0;
    for (unsigned k = 0; k < g_nfailed; k++) if (g_failed[k] == key) return 0;
    mutexLock(&g_jmutex);
    Job* free_j = 0;
    for (int k = 0; k < MAX_JOBS; k++) {
        Job* j = &g_jobs[k];
        if (j->state != JOB_FREE && j->key == key) { j->hits++; mutexUnlock(&g_jmutex); return 1; }
        if (j->state == JOB_FREE && !free_j) free_j = j;
    }
    if (!free_j) { mutexUnlock(&g_jmutex); return 1; }   // queue full: wait a frame and ask again
    char* src;
    if (vert) {
        const u32* r = g_pica.reg;
        VsConfig c;
        c.code = g_pica.vs.program;
        c.swz = g_pica.vs.swizzle;
        c.entry = r[0x2BA] & 0xFFFF;
        c.outmask = r[0x2BD];
        c.total = r[0x4F] & 7;
        for (int k = 0; k < 7; k++) c.outmap[k] = r[0x50 + k];
        const char* why = 0;
        src = vsgen_glsl(&c, &why);
        led_add(LED_VS_NEW, 1);
        if (!src) {
            if (g_nfailed < 256) g_failed[g_nfailed++] = key;
            msr_receipt("gpu: vertex shader %016llX cannot be translated (%s); it stays on the interpreter", (unsigned long long)key, why ? why : "?");
        }
    } else src = fs_source(ez);
    if (!src) { mutexUnlock(&g_jmutex); return 0; }
    free_j->vert = vert;
    free_j->key = key;
    free_j->glsl = src;
    free_j->hits = 1;
    free_j->t_req = armGetSystemTick();
    free_j->state = JOB_QUEUED;
    g_jobs_live++;
    condvarWakeOne(&g_jcond);
    mutexUnlock(&g_jmutex);
    return 1;
}

// Start-up: the compiled shaders already on the SD card, and the compiler thread.
void dkr_compiler_init(const char* cache_dir) {
    snprintf(g_cache_dir, sizeof g_cache_dir, "%s", cache_dir);
    mkdir(cache_dir, 0777);
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, g_dev, RT_CODE_SIZE);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
    g_rt_code = dkMemBlockCreate(&mm);
    DIR* d = opendir(cache_dir);
    if (d) {
        struct dirent* e;
        while ((e = readdir(d)) != 0) {
            const char* nm = e->d_name;
            if ((strncmp(nm, "fs_", 3) && strncmp(nm, "vs_", 3)) || strlen(nm) != 3 + 16 + 5 || strcmp(nm + 19, ".dksh")) continue;
            u64 key = strtoull(nm + 3, 0, 16);
            if (pack_find(key) || rt_find(key)) continue;
            char path[300];
            snprintf(path, sizeof path, "%s/%s", cache_dir, nm);
            FILE* f = fopen(path, "rb");
            if (!f) continue;
            fseek(f, 0, SEEK_END);
            long size = ftell(f);
            fseek(f, 0, SEEK_SET);
            u8* data = size > 0 && size < (1 << 20) ? (u8*)malloc(size) : 0;
            if (data && fread(data, 1, size, f) == (size_t)size && rt_install(key, data, (u32)size)) g_cache_loaded++;
            free(data);
            fclose(f);
        }
        closedir(d);
    }
    mutexInit(&g_jmutex);
    condvarInit(&g_jcond);
    Result rc = threadCreate(&g_cthread, compile_thread, 0, 0, 4u << 20, 0x3B, 2);   // switch-test5: below present (0x2C), audio (0x2A) and the graphics thread (0x2C); 0x3B is the lowest homebrew may use
    if (R_SUCCEEDED(rc)) rc = threadStart(&g_cthread);
    g_compiler_on = R_SUCCEEDED(rc);
    {   // the GPU test's flat pixel shader (one color, no inputs)
        char path[300];
        snprintf(path, sizeof path, "%s/flat_test.dksh", cache_dir);
        static const char flat[] = "#version 460\nlayout (location = 0) out vec4 o;\nvoid main() { o = vec4(1.0, 0.0, 1.0, 1.0); }\n";
        FILE* f = 0;
        if (msr_uam_compile_frag(flat, path) && (f = fopen(path, "rb"))) {
            static u8 buf[65536];
            size_t sz = fread(buf, 1, sizeof buf, f);
            if (rt_install(~0ull - 100, buf, (u32)sz)) g_flat_fsh = &g_rt[g_rt_n - 1].sh;
        }
        if (f) fclose(f);
        remove(path);
        msr_receipt("gpu: GPU test flat pixel shader %s", g_flat_fsh ? "ready" : "could not be made");
    }
    msr_receipt("gpu: %u compiled shaders loaded from %s; compiling on the Switch %s (thread priority 0x3B, core 2, result %08X)",
                g_cache_loaded, cache_dir, g_compiler_on ? "is on" : "could not start", rc);
}

void dkr_compile_stats(unsigned* compiled, unsigned* avg_ms, unsigned* max_ms, unsigned* pending) {
    *compiled = g_compiled;
    *avg_ms = g_compiled ? g_compile_ms / g_compiled : 0;
    *max_ms = g_compile_max_ms;
    *pending = g_jobs_live;
}

void dkr_vs_stats(unsigned* hits, unsigned* misses) { *hits = g_vs_hits; *misses = g_vs_misses; g_vs_hits = g_vs_misses = 0; }

static void shader_load(DkShader* sh, const u8* code, u32 size, u32* code_off) {
    u8* cpu = (u8*)dkMemBlockGetCpuAddr(g_code);
    memcpy(cpu + *code_off, code, size);
    DkShaderMaker sm;
    dkShaderMakerDefaults(&sm, g_code, *code_off);
    dkShaderInitialize(sh, &sm);
    *code_off += (size + DK_SHADER_CODE_ALIGNMENT - 1) & ~(DK_SHADER_CODE_ALIGNMENT - 1);
}

// test12b: the graphics thread's time split (receipt "CPU split"): recording draws (state, shaders,
// textures, vertices; everything dk_draw does), the GX operations, frame latches (pacing waits
// included, reported apart by dkr_pace_stats) and command list submits. The rest of its busy time
// is reading the game's command lists.
static u64 g_t_draw, g_t_gx, g_t_latch;
// (submits inside them count only as submitting: their time is taken out of the caller's)
static int dk_draw_timed(int indexed) { u64 f0 = g_t_flush, t0 = armGetSystemTick(); int r = dk_draw(indexed); u64 d = armGetSystemTick() - t0 - (g_t_flush - f0); g_t_draw += d; led_add(LED_REC_NS, armTicksToNs(d)); return r; }
static int dk_gx_timed(int op, const u32* d) { u64 f0 = g_t_flush, t0 = armGetSystemTick(); int r = dk_gx(op, d); g_t_gx += armGetSystemTick() - t0 - (g_t_flush - f0); return r; }
static void dk_latch_timed(int screen) { u64 f0 = g_t_flush, t0 = armGetSystemTick(); dk_latch(screen); g_t_latch += armGetSystemTick() - t0 - (g_t_flush - f0); }
void dkr_cpu_split(unsigned out_ms[4]) {
    out_ms[0] = (unsigned)(armTicksToNs(g_t_draw) / 1000000); out_ms[1] = (unsigned)(armTicksToNs(g_t_gx) / 1000000);
    out_ms[2] = (unsigned)(armTicksToNs(g_t_latch) / 1000000); out_ms[3] = (unsigned)(armTicksToNs(g_t_flush) / 1000000);
    g_t_draw = g_t_gx = g_t_latch = g_t_flush = 0;
}

void dkr_init(DkDevice dev, DkQueue q, Mutex* qlock) {
    g_dev = dev;
    g_q = q;
    g_qlock = qlock;
    DkMemBlockMaker mm;
    static const u8* const kcode[K_COUNT] = {vram_fill_dksh, vram_copy_dksh, vram_transfer_dksh, vram_store_dksh,
                                             vram_load_dksh, vram_texdecode_dksh, vram_screen_dksh, vram_transfer_img_dksh, vram_copy_img_dksh,
                                             vram_hires_dksh, vram_texup_dksh, vram_imgcopy_dksh, vram_dump_dksh,
                                             vram_fbpic_dksh, vram_picstore_dksh, vram_picscreen_dksh};
    static const u32 ksize[K_COUNT] = {vram_fill_dksh_size, vram_copy_dksh_size, vram_transfer_dksh_size, vram_store_dksh_size,
                                       vram_load_dksh_size, vram_texdecode_dksh_size, vram_screen_dksh_size, vram_transfer_img_dksh_size,
                                       vram_copy_img_dksh_size, vram_hires_dksh_size, vram_texup_dksh_size, vram_imgcopy_dksh_size, vram_dump_dksh_size,
                                       vram_fbpic_dksh_size, vram_picstore_dksh_size, vram_picscreen_dksh_size};
    u32 all = pica_vsh_dksh_size + pica_fsh_dksh_size + selftest_vsh_dksh_size + pica_fsh_probe_dksh_size;
    for (int k = 0; k < K_COUNT; k++) all += ksize[k];
    u32 code_size = ((all + (4 + K_COUNT) * DK_SHADER_CODE_ALIGNMENT + DK_SHADER_CODE_UNUSABLE_SIZE) + DK_MEMBLOCK_ALIGNMENT - 1) & ~(DK_MEMBLOCK_ALIGNMENT - 1);
    dkMemBlockMakerDefaults(&mm, dev, code_size);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
    g_code = dkMemBlockCreate(&mm);
    u32 co = 0;
    shader_load(&g_vsh, pica_vsh_dksh, pica_vsh_dksh_size, &co);
    shader_load(&g_fsh, pica_fsh_dksh, pica_fsh_dksh_size, &co);
    shader_load(&g_test_vsh, selftest_vsh_dksh, selftest_vsh_dksh_size, &co);
    shader_load(&g_fsh_probe, pica_fsh_probe_dksh, pica_fsh_probe_dksh_size, &co);   // 0.5.1p
    dkMemBlockMakerDefaults(&mm, dev, PROBE_DRAWS * PROBE_STRIDE * 4);   // 0.5.1p: the draw probe's results
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g_probe_mem = dkMemBlockCreate(&mm);   // PROBE_DRAWS * PROBE_STRIDE words
    if (g_probe_mem) {
        g_probe_cpu = (u32*)dkMemBlockGetCpuAddr(g_probe_mem);
        g_probe_gpu = dkMemBlockGetGpuAddr(g_probe_mem);
    }
    for (int k = 0; k < K_COUNT; k++) shader_load(&g_k[k], kcode[k], ksize[k], &co);

    // the GPU's copy of VRAM, empty like the guest's at boot. (dkr_init runs before the guest
    // address space is mapped: guest memory must not be touched here.)
    dkMemBlockMakerDefaults(&mm, dev, VRAM_SIZE);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g_vram = dkMemBlockCreate(&mm);
    dkMemBlockMakerDefaults(&mm, dev, (PIC_N * PIC_WORDS * 4 + DK_MEMBLOCK_ALIGNMENT - 1) & ~(DK_MEMBLOCK_ALIGNMENT - 1));
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g_pic_mem = dkMemBlockCreate(&mm);
    g_pic_gpu = dkMemBlockGetGpuAddr(g_pic_mem);
    g_vram_gpu = dkMemBlockGetGpuAddr(g_vram);
    memset(dkMemBlockGetCpuAddr(g_vram), 0, VRAM_SIZE);
    dkMemBlockMakerDefaults(&mm, dev, TS_RING * 16);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g_ts_mem = dkMemBlockCreate(&mm);

    dkMemBlockMakerDefaults(&mm, dev, DYN_SIZE);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g_dyn = dkMemBlockCreate(&mm);
    dkMemBlockMakerDefaults(&mm, dev, RB_SIZE);
    mm.flags = DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached;
    g_rb = dkMemBlockCreate(&mm);
    g_rb_cpu = (u8*)dkMemBlockGetCpuAddr(g_rb);
    g_rb_gpu = dkMemBlockGetGpuAddr(g_rb);
    g_dyn_cpu = (u8*)dkMemBlockGetCpuAddr(g_dyn);
    g_dyn_gpu = dkMemBlockGetGpuAddr(g_dyn);

    dkMemBlockMakerDefaults(&mm, dev, 0x2000);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g_ubo = dkMemBlockCreate(&mm);
    dkMemBlockMakerDefaults(&mm, dev, (DESC_IMG_N * sizeof(DkImageDescriptor) + DESC_SMP_N * sizeof(DkSamplerDescriptor) + 0xFFF) & ~0xFFFu);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g_desc_mem = dkMemBlockCreate(&mm);
    if (g_desc_mem) g_desc_cpu = (u8*)dkMemBlockGetCpuAddr(g_desc_mem);

    dkMemBlockMakerDefaults(&mm, dev, IMG_SIZE);
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    g_img = dkMemBlockCreate(&mm);
    dkMemBlockMakerDefaults(&mm, dev, 8u << 20);   // the scaler's top screen pictures: 4 at 800 x 480 at most
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    g_hires_mem = dkMemBlockCreate(&mm);
    dkMemBlockMakerDefaults(&mm, dev, SHADOW_N * SHADOW_SLOT);   // textures copied out of scaled targets
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    g_shadow_mem = dkMemBlockCreate(&mm);

    dkMemBlockMakerDefaults(&mm, dev, CMD_SIZE);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g_cmdmem = dkMemBlockCreate(&mm);
    DkCmdBufMaker cm;
    dkCmdBufMakerDefaults(&cm, dev);
    cm.cbAddMem = cmd_out_of_memory;
    g_cmd = dkCmdBufCreate(&cm);
    cmd_add_chunk();

    // the lighting tables: 256 x 24, value and difference
    DkImageLayoutMaker lm;
    DkImageLayout lay;
    dkImageLayoutMakerDefaults(&lm, dev);
    lm.format = DkImageFormat_RG32_Float;
    lm.dimensions[0] = 256;
    lm.dimensions[1] = 24;
    dkImageLayoutInitialize(&lay, &lm);
    IMG_INIT(&g_lut_img, &lay, g_img, img_alloc(&lay));
    IMG_INIT(&g_lut_stand, &lay, g_img, img_alloc(&lay));   // 0.5.1y: never written
    {   // 0.5.2a: SV_TEXCONST's stand-in texture, never written
        DkImageLayout tl;
        dkImageLayoutMakerDefaults(&lm, dev);
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.dimensions[0] = 8;
        lm.dimensions[1] = 8;
        dkImageLayoutInitialize(&tl, &lm);
        IMG_INIT(&g_tex_stand, &tl, g_img, img_alloc(&tl));
    }
    g_img_floor = g_img_pos;   // render targets go after the lighting tables

    pica_draw_hook = dk_draw_timed;
    pica_sync_hook = dk_sync;
    pica_invalidate_hook = dk_invalidate;
    pica_fill_hook = dk_fill;
    pica_gx_hook = dk_gx_timed;
    pica_latch_hook = dk_latch_timed;
    msr_receipt("gpu: deko3d PICA renderer ready (shaders %u + %u bytes)", (unsigned)pica_vsh_dksh_size, (unsigned)pica_fsh_dksh_size);
}

static unsigned g_st_gen[2][2][2], g_st_gen_max[2][2], g_st_gen_logged;
// ---- self-test: the general fragment shader against the pack's, on this GPU ----------------------
// Each fragment configuration the pack was made from (records as in fs_new.bin, built into msr.nro)
// is drawn over a 64x64 target with the same inputs: with the pack's shader for it and with the
// general shader; the first few are also specialized and compiled here on the Switch (as for a
// configuration missing from the pack) and drawn with that. Both should give the pack's picture.
int msr_write_png(const char* path, const u8* rgb, u32 w, u32 h);
static u32 st_rand(u32* x) { *x ^= *x << 13; *x ^= *x >> 17; *x ^= *x << 5; return *x; }

void dkr_selftest(const u8* rec, size_t size, const char* png_path) {
    if (!rec || size < 20 || !g_pack_n) return;
    enum { S = 64, NI = 3 };
    DkImageLayoutMaker lm;
    DkImageLayout lay, tlay;
    dkImageLayoutMakerDefaults(&lm, g_dev);
    lm.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = S;
    lm.dimensions[1] = S;
    dkImageLayoutInitialize(&lay, &lm);
    DkImage rt[NI], texi;
    for (int k = 0; k < NI; k++) IMG_INIT(&rt[k], &lay, g_img, img_alloc(&lay));
    dkImageLayoutMakerDefaults(&lm, g_dev);
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = S;
    lm.dimensions[1] = S;
    dkImageLayoutInitialize(&tlay, &lm);
    IMG_INIT(&texi, &tlay, g_img, img_alloc(&tlay));
    {   // a texture with every channel varying, and lighting tables with a slope
        u32 off = dyn_alloc(S * S * 4, 256);
        u8* t = g_dyn_cpu + off;
        for (u32 y = 0; y < S; y++)
            for (u32 x = 0; x < S; x++) {
                u8* p = t + (y * S + x) * 4;
                p[0] = (u8)(x * 4); p[1] = (u8)(y * 4); p[2] = (u8)((x ^ y) * 4); p[3] = (u8)(255 - x * 2);
            }
        DkImageView v;
        dkImageViewDefaults(&v, &texi);
        DkCopyBuf cb = {g_dyn_gpu + off, 0, 0};
        DkImageRect r = {0, 0, 0, S, S, 1};
        dkCmdBufCopyBufferToImage(g_cmd, &cb, &v, &r, 0);
        GPU_WORK();
        u32 lo = dyn_alloc(256 * 24 * 8, 256);
        float* l = (float*)(g_dyn_cpu + lo);
        for (u32 tb = 0; tb < 24; tb++)
            for (u32 e = 0; e < 256; e++) { l[(tb * 256 + e) * 2] = e / 255.f * (0.5f + tb / 48.f); l[(tb * 256 + e) * 2 + 1] = 1.f / 255.f; }
        dkImageViewDefaults(&v, &g_lut_img);
        DkCopyBuf lb = {g_dyn_gpu + lo, 0, 0};
        DkImageRect lr = {0, 0, 0, 256, 24, 1};
        dkCmdBufCopyBufferToImage(g_cmd, &lb, &v, &lr, 0);
        g_lut_uploaded = ~0u;   // the game's tables go in at its first draw
    }
    unsigned tested = 0, diff_new = 0, diff_old = 0, worst_n = 0, lines = 0, n_comp = 0;
    u64 worst_key = 0;
    static u8 worst[S * NI * S * 3];
    size_t pos = 0;
    while (pos + 16 <= size) {
        u32 h[4];
        memcpy(h, rec + pos, 16);
        if (h[0] != 0x31534650u || pos + 16 + h[3] * 8 + 4 > size) break;
        u64 key = h[1] | ((u64)h[2] << 32);
        const u8* pairs = rec + pos + 16;
        u32 wbuf;
        memcpy(&wbuf, pairs + h[3] * 8, 4);
        pos += 16 + h[3] * 8 + 4;
        const DkShader* packed = pack_find(key);
        if (!packed) continue;
        struct { u32 regs[352]; float depth[4]; } fs;
        u32 seed = (u32)key | 1u;
        for (int k = 0; k < 352; k++) fs.regs[k] = st_rand(&seed);
        for (u32 k = 0; k < h[3]; k++) {
            u32 rv[2];
            memcpy(rv, pairs + 8 * k, 8);
            if (rv[0] >= 0x80 && rv[0] < 0x80 + 352) fs.regs[rv[0] - 0x80] = rv[1];
        }
        fs.depth[0] = -1.f; fs.depth[1] = 0.f; fs.depth[2] = wbuf ? 1.f : 0.f; fs.depth[3] = 0.f;
        dyn_reserve(64 * 1024);
        DkGpuAddr ubo = dkMemBlockGetGpuAddr(g_ubo);
        draw_state_forget();
        dkCmdBufPushConstants(g_cmd, ubo + VS_UBO_SIZE, FS_UBO_SIZE, 0, sizeof fs, &fs);
        {
            static u32 full[0x300];
            static float fsc[FSC_N][4];
            memset(full, 0, sizeof full);
            memcpy(full + 0x80, fs.regs, sizeof fs.regs);
            pica_fs_consts(full, fsc);
            dkCmdBufPushConstants(g_cmd, ubo + FSC_UBO_OFF, FSC_UBO_SIZE, 0, sizeof fsc, fsc);
        }
        DkBufExtents ub1 = {ubo + VS_UBO_SIZE, FS_UBO_SIZE}, ub2 = {ubo + FSC_UBO_OFF, FSC_UBO_SIZE};
        dkCmdBufBindUniformBuffers(g_cmd, DkStage_Fragment, 1, &ub1, 1);
        dkCmdBufBindUniformBuffers(g_cmd, DkStage_Fragment, 2, &ub2, 1);
        u32 doff = dyn_alloc(4 * sizeof(DkImageDescriptor) + 4 * sizeof(DkSamplerDescriptor), 64);
        DkImageDescriptor* idesc = (DkImageDescriptor*)(g_dyn_cpu + doff);
        DkSamplerDescriptor* sdesc = (DkSamplerDescriptor*)(g_dyn_cpu + doff + 4 * sizeof(DkImageDescriptor));
        for (int u = 0; u < 4; u++) {
            DkImageView iv;
            dkImageViewDefaults(&iv, u < 3 ? &texi : &g_lut_img);
            dkImageDescriptorInitialize(&idesc[u], &iv, false, false);
            DkSampler smp;
            dkSamplerDefaults(&smp);
            dkSamplerDescriptorInitialize(&sdesc[u], &smp);
        }
        dkCmdBufBindImageDescriptorSet(g_cmd, g_dyn_gpu + doff, 4);
        dkCmdBufBindSamplerDescriptorSet(g_cmd, g_dyn_gpu + doff + 4 * sizeof(DkImageDescriptor), 4);
        DkResHandle th[4] = {dkMakeTextureHandle(0, 0), dkMakeTextureHandle(1, 1), dkMakeTextureHandle(2, 2), dkMakeTextureHandle(3, 3)};
        dkCmdBufBindTextures(g_cmd, DkStage_Fragment, 0, th, 4);
        DkRasterizerState rs;
        dkRasterizerStateDefaults(&rs);
        rs.cullMode = DkFace_None;
        dkCmdBufBindRasterizerState(g_cmd, &rs);
        DkColorState cst;
        dkColorStateDefaults(&cst);
        dkCmdBufBindColorState(g_cmd, &cst);
        DkColorWriteState cw;
        dkColorWriteStateDefaults(&cw);
        dkCmdBufBindColorWriteState(g_cmd, &cw);
        DkDepthStencilState dss;
        dkDepthStencilStateDefaults(&dss);
        dss.depthTestEnable = false;
        dss.depthWriteEnable = false;
        dkCmdBufBindDepthStencilState(g_cmd, &dss);
        DkViewport vp = {0, 0, S, S, 0.0f, 1.0f};
        dkCmdBufSetViewports(g_cmd, 0, &vp, 1);
        DkScissor sc = {0, 0, S, S};
        dkCmdBufSetScissors(g_cmd, 0, &sc, 1);
        const DkShader* compiled = 0;
        u32 cms = 0;
        if (g_compiler_on && n_comp < 4) {
            u32 regs[64], vals[64];
            unsigned np = 0;
            for (u32 k = 0; k < h[3] && np < 64; k++) { u32 rv[2]; memcpy(rv, pairs + 8 * k, 8); regs[np] = rv[0]; vals[np] = rv[1]; np++; }
            char* src = pica_fs_straight(regs, vals, np, wbuf, 0);
            char path[300];
            snprintf(path, sizeof path, "%s/selftest.dksh", g_cache_dir);
            u64 t0 = armGetSystemTick();
            int ok = src && msr_uam_compile_frag(src, path);
            cms = (u32)(armTicksToNs(armGetSystemTick() - t0) / 1000000);
            free(src);
            FILE* f = ok ? fopen(path, "rb") : 0;
            if (f) {
                static u8 buf[1 << 20];
                size_t sz = fread(buf, 1, sizeof buf, f);
                fclose(f);
                if (rt_install(~0ull - n_comp, buf, (u32)sz)) compiled = &g_rt[g_rt_n - 1].sh;
            }
            remove(path);
            n_comp++;
            if (!compiled) msr_receipt("fs self-test: %016llX could not be compiled on the Switch", (unsigned long long)key);
        }
        const DkShader* fsh[NI] = {packed, &g_fsh, compiled ? compiled : &g_fsh};
        for (int k = 0; k < NI; k++) {
            DkImageView cv;
            dkImageViewDefaults(&cv, &rt[k]);
            dkCmdBufBindRenderTarget(g_cmd, &cv, NULL);
            dkCmdBufClearColorFloat(g_cmd, 0, DkColorMask_RGBA, 1.f, 0.f, 1.f, 0.5f);   // magenta: discarded
            DkShader const* sh[2] = {&g_test_vsh, fsh[k]};
            dkCmdBufBindShaders(g_cmd, DkStageFlag_GraphicsMask, sh, 2);
            dkCmdBufDraw(g_cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
            gpu_barrier();
            DkCopyBuf cb = {g_rb_gpu + k * S * S * 4, 0, 0};
            DkImageRect r = {0, 0, 0, S, S, 1};
            dkCmdBufCopyImageToBuffer(g_cmd, &cv, &r, &cb, 0);
        }
        flush(1);
        armDCacheFlush(g_rb_cpu, NI * S * S * 4);
        const u8* px = g_rb_cpu;
        unsigned nd[NI] = {0}, md[NI] = {0};
        for (int k = 1; k < NI; k++)
            for (u32 i = 0; i < S * S * 4; i += 4) {
                unsigned m = 0;
                for (int c = 0; c < 4; c++) {
                    int d = (int)px[k * S * S * 4 + i + c] - (int)px[i + c];
                    if (d < 0) d = -d;
                    if ((unsigned)d > m) m = (unsigned)d;
                }
                if (m > 2) nd[k]++;
                if (m > md[k]) md[k] = m;
            }
        tested++;
        if (nd[1]) diff_new++;
        {   // switch-test5: how the general shader differs (lit or not, alpha test on or off, by how much)
            u32 lit = 0, at = 0;
            for (u32 k = 0; k < h[3]; k++) {
                u32 rv[2];
                memcpy(rv, pairs + 8 * k, 8);
                if (rv[0] == 0x8F) lit = rv[1] & 1;
                if (rv[0] == 0x104) at = rv[1] & 1;
            }
            g_st_gen[lit][at][0]++;
            if (nd[1]) {
                g_st_gen[lit][at][1]++;
                if (md[1] > g_st_gen_max[lit][at]) g_st_gen_max[lit][at] = md[1];
                if (g_st_gen_logged < 8) {
                    g_st_gen_logged++;
                    msr_receipt("fs self-test: general one on %016llX (%s, alpha test %s): %u of %u pixels differ, most %u",
                                (unsigned long long)key, lit ? "lit" : "unlit", at ? "on" : "off", nd[1], S * S, md[1]);
                }
            }
        }
        if (compiled) {
            if (nd[2]) diff_old++;
            msr_receipt("fs self-test: %016llX compiled on the Switch in %u ms: differs from the pack's at %u of %u pixels (most %u)",
                        (unsigned long long)key, cms, nd[2], S * S, md[2]);
        }
        unsigned score = compiled ? nd[2] * 2 + 1 : 0;
        if (score > worst_n || tested == 1) {   // the first one is pictured even when all match
            worst_n = score;
            worst_key = key;
            for (int k = 0; k < NI; k++)
                for (u32 y = 0; y < S; y++)
                    for (u32 x = 0; x < S; x++)
                        for (int c = 0; c < 3; c++) worst[(y * S * NI + k * S + x) * 3 + c] = px[k * S * S * 4 + (y * S + x) * 4 + c];
        }
    }
    msr_receipt("fs self-test: %u configurations drawn with the pack's shader and the general one: the general one differs in %u; %u compiled on the Switch, %u of them differ",
                tested, diff_new, n_comp, diff_old);
    for (int l = 0; l < 2; l++)
        for (int a = 0; a < 2; a++)
            if (g_st_gen[l][a][0])
                msr_receipt("fs self-test: general one, %s with alpha test %s: differs in %u of %u (most %u)", l ? "lit" : "unlit", a ? "on" : "off",
                            g_st_gen[l][a][1], g_st_gen[l][a][0], g_st_gen_max[l][a]);
    if (tested && png_path) {
        msr_write_png(png_path, worst, S * NI, S);
        msr_receipt("fs self-test: %016llX pictured in %s (pack's, general, compiled on the Switch)", (unsigned long long)worst_key, png_path);
    }
    g_bound_color = g_bound_depth = 0;
    g_img_pos = g_img_floor;   // the test's images are free again
}

// Called before the platform shows the LCD framebuffers: everything drawn so far reaches memory.
void dkr_present_sync(void) {
    if (g_draws_since_flush) flush(0);
}

// ---- self-test: the scaler's GPU steps against the same code on the CPU ---------------------------
// Run 24: the large textures came out wrong on the Switch though vram_ops_test passes on a PC. Each
// step here runs on the GPU and (vram_ref.cpp) on the CPU from the same pattern, and the receipt
// says where they first differ.
void vref_setup(const u32 qq[16], u32* vram, const u32* src, u32 src_w, u32* dst, u32 dst_w, u32* out);
int vref_run(const char* name, u32 n);
static u32 sc_rng = 12345;
static u32 sc_rand(void) { sc_rng = sc_rng * 1103515245u + 12345u; return sc_rng; }
// image -> u32 rows (image row 0 first) through the readback buffer
static const u32* g_sc_pat;
static u32 g_sc_pat_n, g_sc_pat_w;
static const u32* sc_read(const DkImage* img, u32 w, u32 h) {
    u32 q[16] = {0};
    q[12] = w; q[13] = h;
    kernel(K_DUMP, q, w * h, img, 0);
    flush(1);
    armDCacheFlush(g_rb_cpu, w * h * 4);
    return (const u32*)g_rb_cpu;
}
static void sc_compare(const char* what, const u32* gpu, const u32* cpu, u32 w, u32 h) {
    u32 bad = 0, fx = 0, fy = 0, gv = 0, cv = 0;
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++)
            if (gpu[y * w + x] != cpu[y * w + x]) {
                if (!bad) { fx = x; fy = y; gv = gpu[y * w + x]; cv = cpu[y * w + x]; }
                bad++;
            }
    if (!bad) msr_receipt("scaler self-test: %s: same on the GPU and the CPU (%ux%u)", what, w, h);
    else msr_receipt("scaler self-test: %s: %u of %u pixels differ; first at %u,%u (GPU %08X, CPU %08X)", what, bad, w * h, fx, fy, gv, cv);
    if (bad && g_sc_pat) {   // where in the pattern the GPU's texels came from, for a few of them
        static const u32 pts[6][2] = {{0, 0}, {1, 0}, {0, 1}, {100, 100}, {0, 700}, {300, 500}};
        for (int k = 0; k < 6; k++) {
            u32 x = pts[k][0], y = pts[k][1];
            if (x >= w || y >= h) continue;
            u32 v = gpu[y * w + x], hit = ~0u;
            for (u32 i = 0; i < g_sc_pat_n; i++) if (g_sc_pat[i] == v) { hit = i; break; }
            if (hit == ~0u) msr_receipt("scaler self-test:   GPU %u,%u = %08X, not in the pattern", x, y, v);
            else msr_receipt("scaler self-test:   GPU %u,%u = pattern %u,%u", x, y, hit % g_sc_pat_w, hit / g_sc_pat_w);
        }
    }
}
void dkr_scaler_selftest(void) {
    if (!g_shadow_mem) return;
    for (int sc = 3; sc <= 4; sc++) {
        u32 sw = 240 * sc / 2, sh = 400 * sc / 2, tw = 256, th = 512, TW = tw * sc / 2, TH = th * sc / 2;
        DkImage A, B, T;
        if (!shadow_image(&A, 4 * SHADOW_SLOT, sw, sh, SHADOW_SLOT / 2) || !shadow_image(&B, 4 * SHADOW_SLOT + SHADOW_SLOT / 2, sw, sh, SHADOW_SLOT / 2) ||
            !shadow_image(&T, 5 * SHADOW_SLOT, TW, TH, SHADOW_SLOT / 2)) {
            msr_receipt("scaler self-test: images did not fit"); return;
        }
        u32* pat = malloc(sw * sh * 4);
        u32* ref = malloc(TW * TH * 4);
        u32* got = malloc(TW * TH * 4);
        if (!pat || !ref || !got) { free(pat); free(ref); free(got); return; }
        for (u32 i = 0; i < sw * sh; i++) pat[i] = sc_rand() ^ (sc_rand() >> 16);
        g_sc_pat = pat; g_sc_pat_n = sw * sh; g_sc_pat_w = sw;
        // the pattern into A the way the renderer uploads pictures
        u32 off = dyn_alloc(sw * sh * 4, 256);
        memcpy(g_dyn_cpu + off, pat, sw * sh * 4);
        DkImageView av;
        dkImageViewDefaults(&av, &A);
        DkCopyBuf cb = {g_dyn_gpu + off, 0, 0};
        DkImageRect r = {0, 0, 0, sw, sh, 1};
        dkCmdBufCopyBufferToImage(g_cmd, &cb, &av, &r, 0);
        GPU_WORK();
        gpu_barrier();
        char what[64];
        snprintf(what, sizeof what, "upload and read back, %d.%dx", sc / 2, sc & 1 ? 5 : 0);
        sc_compare(what, sc_read(&A, sw, sh), pat, sw, sh);
        // the snapshot
        u32 q[16] = {0};
        q[12] = sw; q[13] = sh;
        kernel(K_IMGCOPY, q, sw * sh, &A, &B);
        snprintf(what, sizeof what, "snapshot (imgcopy), %d.%dx", sc / 2, sc & 1 ? 5 : 0);
        sc_compare(what, sc_read(&B, sw, sh), pat, sw, sh);
        // the large texture
        u32 q2[16] = {tw, th, 0, 400, TW, TH};
        q2[12] = sw; q2[13] = sh;
        kernel(K_TEXUP, q2, TW * TH, &B, &T);
        const u32* g = sc_read(&T, TW, TH);
        memcpy(got, g, TW * TH * 4);
        vref_setup(q2, 0, pat, sw, ref, TW, 0);
        vref_run("texup", TW * TH);
        snprintf(what, sizeof what, "large texture (texup), %d.%dx", sc / 2, sc & 1 ? 5 : 0);
        sc_compare(what, got, ref, TW, TH);
        // the screen picture
        if (!shadow_image(&T, 5 * SHADOW_SLOT, sh, sw, SHADOW_SLOT / 2)) { free(pat); free(ref); free(got); return; }
        u32 q3[16] = {0};
        q3[12] = sw; q3[13] = sh;
        kernel(K_HIRES, q3, sw * sh, &A, &T);
        g = sc_read(&T, sh, sw);
        memcpy(got, g, sw * sh * 4);
        vref_setup(q3, 0, pat, sw, ref, sh, 0);
        vref_run("hires", sw * sh);
        snprintf(what, sizeof what, "screen picture (hires), %d.%dx", sc / 2, sc & 1 ? 5 : 0);
        sc_compare(what, got, ref, sh, sw);
        g_sc_pat = 0;
        free(pat); free(ref); free(got);
    }
}

// ---- 0.5.1u: the comparison check (see ChkEnt) ------------------------------------------------------
// Memory the GPU writes during a picture, saved before the recorded picture and put back before each
// replay. The HD packs are only read, the dynamic ring and descriptor slots are written by the CPU
// and kept for the replays (g_chk_bad when they would not be).
#define CHK_REGS 7
#define CHK_BLK (64u << 10)           // compared in blocks of this size
#define CHK_STAGE (16u << 20)         // replay results come to the CPU through this, a piece at a time
#define CHK_CHECKS 24                 // checks per session at most (0.5.1y: the suspect test takes 15)
#define CHK_FIRST_NS 20000000000ull   // the first check this long after Shared is first seen
#define CHK_EVERY_NS 15000000000ull
static const char* const k_cw_name[CW_KINDS] = {"no wait", "full wait with image, shader and descriptor caches cleared", "full wait, nothing cleared",
    "Primitives wait", "Fragments wait with image cache cleared", "Primitives wait with descriptor caches cleared",
    "image and descriptor caches cleared with no wait", "Fragments wait with image and descriptor caches cleared"};
typedef struct { DkMemBlock mem; u32 size, first_blk; const char* name; } ChkReg;
static ChkReg g_chk_reg[CHK_REGS];
static int g_chk_nreg, g_chk_off;   // g_chk_off: could not be set up, not tried again
static u32 g_chk_nblk, g_chk_sub, g_chk_total;
static DkMemBlock g_chk_snap, g_chk_stage, g_chk_cmdmem;
static DkCmdBuf g_chk_cmd;
static DkCmdList g_chk_wait[CW_KINDS];
static u64 *g_chk_base, *g_chk_ref, *g_chk_cur;
static u8 *g_chk_watch, *g_chk_plan;
static u64 g_chk_next_ns;
static int g_chk_runs, g_chk_found;
static unsigned g_chk_replays;

static void chk_split(int is_draw) {
    if (g_chk_n >= CHK_MAX - 256) {   // 256 kept for the lists after flushes
        if (!g_chk_bad) { g_chk_bad = 1; g_chk_why = "it had more steps than the check keeps"; }
        return;   // the commands go on into the last entry
    }
    g_chk_ent[g_chk_n - 1].list = dkCmdBufFinishList(g_cmd);
    ChkEnt* e = &g_chk_ent[g_chk_n++];
    memset(e, 0, sizeof *e);
    e->draw = is_draw ? (int)g_chk_draws++ : -1;
}
static void chk_submit(int wait) {
    ChkEnt* last = &g_chk_ent[g_chk_n - 1];
    last->list = dkCmdBufFinishList(g_cmd);
    last->flush_after = wait ? 2 : 1;
    for (u32 i = g_chk_sub; i < g_chk_n; i++) dkQueueSubmitCommands(g_q, g_chk_ent[i].list);
    g_chk_sub = g_chk_n;
    if (g_chk_n >= CHK_MAX) {   // nowhere to put what comes next: the recording ends here, as a normal list
        if (!g_chk_bad) { g_chk_bad = 1; g_chk_why = "it had more submits than the check keeps"; }
        g_chk_rec = 0;
        msr_receipt("check: recording stopped early (%s)", g_chk_why);
        return;
    }
    ChkEnt* e = &g_chk_ent[g_chk_n++];
    memset(e, 0, sizeof *e);
    e->draw = -1;   // the rest of a draw cut by the flush, or work before the next draw
}

static u64 chk_hash(const u64* p, u32 words) {
    u64 a = 0x9E3779B97F4A7C15ull, b = 0xC2B2AE3D27D4EB4Full;
    for (u32 i = 0; i + 1 < words; i += 2) {
        a = (a ^ p[i]) * 0xFF51AFD7ED558CCDull;
        b = (b ^ p[i + 1]) * 0xC4CEB9FE1A85EC53ull;
        a ^= a >> 29; b ^= b >> 31;
    }
    return a ^ (b * 31);
}
static void chk_run_list(DkCmdList l, int idle) {
    dkQueueSubmitCommands(g_q, l);
    dkQueueFlush(g_q);
    if (idle) dkQueueWaitIdle(g_q);
}
// Live memory into the saved copy (save 1) or back (save 0).
static void chk_copy_all(int save) {
    DkGpuAddr snap = dkMemBlockGetGpuAddr(g_chk_snap);
    u64 at = 0;
    for (int r = 0; r < g_chk_nreg; r++) {
        DkGpuAddr live = dkMemBlockGetGpuAddr(g_chk_reg[r].mem);
        for (u32 o = 0; o < g_chk_reg[r].size; o += 8u << 20) {
            u32 n = g_chk_reg[r].size - o < (8u << 20) ? g_chk_reg[r].size - o : (8u << 20);
            if (save) dkCmdBufCopyBuffer(g_chk_cmd, live + o, snap + at + o, n);
            else dkCmdBufCopyBuffer(g_chk_cmd, snap + at + o, live + o, n);
        }
        at += g_chk_reg[r].size;
    }
    // everything written reaches memory, and nothing the replay reads is left in a cache
    dkCmdBufBarrier(g_chk_cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Shader | DkInvalidateFlags_Descriptors | DkInvalidateFlags_L2Cache);
}
// Hashes of live memory by block into out: every block (all), or the watched ones.
static void chk_hash_live(u64* out, int all) {
    u8* stage = (u8*)dkMemBlockGetCpuAddr(g_chk_stage);
    DkGpuAddr sg = dkMemBlockGetGpuAddr(g_chk_stage);
    for (int r = 0; r < g_chk_nreg; r++) {
        DkGpuAddr live = dkMemBlockGetGpuAddr(g_chk_reg[r].mem);
        for (u32 o = 0; o < g_chk_reg[r].size; o += CHK_STAGE) {
            u32 n = g_chk_reg[r].size - o < CHK_STAGE ? g_chk_reg[r].size - o : CHK_STAGE;
            u32 b0 = g_chk_reg[r].first_blk + o / CHK_BLK, nb = (n + CHK_BLK - 1) / CHK_BLK;
            int any = all;
            for (u32 b = 0; b < nb && !any; b++) any = g_chk_watch[b0 + b];
            if (!any) continue;
            dkCmdBufCopyBuffer(g_chk_cmd, live + o, sg, n);
            dkCmdBufBarrier(g_chk_cmd, DkBarrier_Full, DkInvalidateFlags_L2Cache);
            chk_run_list(dkCmdBufFinishList(g_chk_cmd), 1);
            armDCacheFlush(stage, n);   // the CPU's cache may hold this memory from the last piece
            for (u32 b = 0; b < nb; b++) {
                if (!all && !g_chk_watch[b0 + b]) continue;
                u32 len = n - b * CHK_BLK < CHK_BLK ? n - b * CHK_BLK : CHK_BLK;
                out[b0 + b] = chk_hash((const u64*)(stage + b * CHK_BLK), len / 8);
            }
        }
    }
}
// One replay: memory put back, the recorded lists with the planned wait before each entry, the
// result hashed. Returns the number of watched (or all) blocks that differ from the reference.
// 0.5.1z: run030 crashed (2359-0001, deko3d's abort) in the dkQueueFlush after a recorded flush inside
// this loop, replaying test 6 "all waits". The old count took a full wait as one gpfifo entry, but
// deko3d records it as two (maxwell/gpu_base.cpp: a split after SetReference and a NoPrefetch split),
// and it only flushed, never waited, so the GPU's queue of 2048 entries could hold the entries of
// several flushes at once. Now: two entries per full wait, three per wait list, and the CPU waits for
// the GPU whenever the entries sent since it last went idle would pass CHK_GP_PEND. A normal picture
// stays far below that (about 400 to 700), so its replays are unchanged.
#define CHK_GP_PEND 1024
static unsigned g_chk_gp_idles, g_chk_gp_max;   // per check: waits this added, most entries in one replay
static u32 chk_replay(const u8* plan, int all, u32* first_diff) {
    g_chk_replays++;
    chk_copy_all(0);
    chk_run_list(dkCmdBufFinishList(g_chk_cmd), 0);
    u32 pend = 2, total = 2;   // gpfifo entries since the GPU was last idle, and in this replay
    for (u32 i = 0; i + 1 < g_chk_n; i++) {   // the last entry was opened after the final submit and is empty
        ChkEnt* e = &g_chk_ent[i];
        u32 need = 1 + 2u * e->bars[DkBarrier_Full] + (plan[i] ? 3 : 0);
        if (pend + need > CHK_GP_PEND) {
            dkQueueFlush(g_q);
            dkQueueWaitIdle(g_q);
            pend = 0;
            g_chk_gp_idles++;
        }
        if (plan[i]) dkQueueSubmitCommands(g_q, g_chk_wait[plan[i]]);
        dkQueueSubmitCommands(g_q, e->list);
        pend += need;
        total += need;
        if (e->flush_after) {
            dkQueueFlush(g_q);
            if (e->flush_after == 2) {
                dkQueueWaitIdle(g_q);
                pend = 0;
            }
        }
    }
    if (total > g_chk_gp_max) g_chk_gp_max = total;
    dkQueueFlush(g_q);
    dkQueueWaitIdle(g_q);
    chk_hash_live(g_chk_cur, all);
    u32 diff = 0;
    for (u32 b = 0; b < g_chk_nblk; b++)
        if ((all || g_chk_watch[b]) && g_chk_cur[b] != g_chk_ref[b]) { if (!diff && first_diff) *first_diff = b; diff++; }
    return diff;
}
// Names of the images over the blocks that differ (cur against ref), for the log.
static void chk_diff_names(char* out, size_t n) {
    int p = 0, names = 0;
    const DkImage* seen[8];
    out[0] = 0;
    for (u32 b = 0; b < g_chk_nblk && names < 8 && p < (int)n - 96; b++) {
        if (g_chk_cur[b] == g_chk_ref[b]) continue;
        int r = 0;
        while (r + 1 < g_chk_nreg && b >= g_chk_reg[r + 1].first_blk) r++;
        u32 off = (b - g_chk_reg[r].first_blk) * CHK_BLK;
        const DkImage* img = 0;
        for (int k = 0; k < HZ_TAB && !img; k++) {
            HzImg* h = &g_hz[k];
            if (h->img && h->mem == g_chk_reg[r].mem && h->off < off + CHK_BLK && off < h->off + h->size) img = h->img;
        }
        int dup = 0;
        for (int k = 0; k < names; k++) if (img && seen[k] == img) dup = 1;
        if (dup) continue;
        char nm[96];
        if (img) hz_name(img, nm, sizeof nm);
        else snprintf(nm, sizeof nm, "%s at %08X", g_chk_reg[r].name, off);
        if (img) seen[names] = img;
        names++;
        p += snprintf(out + p, n - p, "%s%s", p ? "; " : "", nm);
    }
}
static void chk_entry_text(const ChkEnt* e, char* out, size_t n) {
    int p = 0;
    if (e->draw >= 0)
        p += snprintf(out + p, n - p, "draw %d into %08X %ux%u%s%s, depth %08X, pixel shader %016llX, %u vertices, texture units on %u",
                      e->draw, e->tgt, e->tw, e->th, e->scaled ? " (scaled)" : "", e->clear ? " (cleared first)" : "", e->dtgt,
                      (unsigned long long)e->key, e->verts, e->tex_on);
    else p += snprintf(out + p, n - p, "work between draws");
    for (int k = 0; k < e->nacc && p < (int)n - 128; k++) {
        char nm[96];
        hz_name(e->acc_img[k], nm, sizeof nm);
        p += snprintf(out + p, n - p, "; %s %s %s", k_hz_kind[e->acc_kind[k] & 3], e->acc_w[k] ? "writes" : "reads", nm);
    }
    if (p < (int)n - 64)
        snprintf(out + p, n - p, "; waits recorded in it: %u full, %u fragments, %u primitives, %u no-wait",
                 e->bars[DkBarrier_Full], e->bars[DkBarrier_Fragments], e->bars[DkBarrier_Primitives], e->bars[DkBarrier_None]);
}
static u32 chk_entry_of(u32 draw) {
    for (u32 i = 0; i + 1 < g_chk_n; i++) if (g_chk_ent[i].draw == (int)draw) return i;
    return 0;
}
// The plan: kind w before every draw entry whose draw is k or later, kind CW_REF before the forced ones.
static void chk_plan(u32 k, const u32* forced, int nf, int w) {
    for (u32 i = 0; i + 1 < g_chk_n; i++) {
        int d = g_chk_ent[i].draw;
        g_chk_plan[i] = d >= 0 && (u32)d >= k ? (u8)w : CW_NONE;
        for (int f = 0; f < nf; f++) if (d >= 0 && (u32)d == forced[f]) g_chk_plan[i] = CW_REF;
    }
}
// runs replays of the plan until one differs (returns 1) or all of tries match (0)
static int chk_differs(int tries) {
    for (int t = 0; t < tries; t++) if (chk_replay(g_chk_plan, 0, 0)) return 1;
    return 0;
}

static int chk_setup(void) {
    if (g_chk_off) return 0;
    g_chk_off = 1;   // until set up
    DkMemBlock regs[CHK_REGS] = {g_img, g_shadow_mem, g_vram, g_pic_mem, g_hires_mem, g_rb, g_ubo};
    static const char* const names[CHK_REGS] = {"render targets and textures", "copy snapshots", "VRAM", "screen pictures", "scaled screen pictures", "readback", "uniforms"};
    g_chk_nreg = 0;
    u64 total = 0;
    for (int r = 0; r < CHK_REGS; r++) {
        if (!regs[r]) continue;
        ChkReg* g = &g_chk_reg[g_chk_nreg++];
        g->mem = regs[r];
        g->size = dkMemBlockGetSize(regs[r]);
        g->name = names[r];
        g->first_blk = (u32)(total / CHK_BLK);
        total += (g->size + CHK_BLK - 1) / CHK_BLK * (u64)CHK_BLK;
    }
    g_chk_nblk = (u32)(total / CHK_BLK);
    g_chk_total = (u32)(total >> 20);
    // the saved copy is laid out region after region at each region's own size (chk_copy_all)
    u64 snap = 0;
    for (int r = 0; r < g_chk_nreg; r++) snap += g_chk_reg[r].size;
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, g_dev, (u32)((snap + DK_MEMBLOCK_ALIGNMENT - 1) & ~(u64)(DK_MEMBLOCK_ALIGNMENT - 1)));
    g_chk_snap = dkMemBlockCreate(&mm);
    dkMemBlockMakerDefaults(&mm, g_dev, CHK_STAGE);
    mm.flags = DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached;
    g_chk_stage = g_chk_snap ? dkMemBlockCreate(&mm) : 0;
    dkMemBlockMakerDefaults(&mm, g_dev, 8u << 20);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g_chk_cmdmem = g_chk_stage ? dkMemBlockCreate(&mm) : 0;
    g_chk_ent = (ChkEnt*)malloc(CHK_MAX * sizeof(ChkEnt));
    g_chk_base = (u64*)malloc(g_chk_nblk * 8ull);
    g_chk_ref = (u64*)malloc(g_chk_nblk * 8ull);
    g_chk_cur = (u64*)malloc(g_chk_nblk * 8ull);
    g_chk_watch = (u8*)malloc(g_chk_nblk);
    g_chk_plan = (u8*)malloc(CHK_MAX);
    if (!g_chk_snap || !g_chk_stage || !g_chk_cmdmem || !g_chk_ent || !g_chk_base || !g_chk_ref || !g_chk_cur || !g_chk_watch || !g_chk_plan) {
        msr_receipt("check: could not get memory for it (%u MB saved copy%s); the comparison check is off this session",
                    (unsigned)(snap >> 20), g_chk_snap ? ", which worked" : ", which failed");
        if (g_chk_cmdmem) dkMemBlockDestroy(g_chk_cmdmem);
        if (g_chk_stage) dkMemBlockDestroy(g_chk_stage);
        if (g_chk_snap) dkMemBlockDestroy(g_chk_snap);
        g_chk_cmdmem = g_chk_stage = g_chk_snap = 0;
        return 0;
    }
    DkCmdBufMaker cm;
    dkCmdBufMakerDefaults(&cm, g_dev);
    g_chk_cmd = dkCmdBufCreate(&cm);
    g_chk_off = 0;
    msr_receipt("check: set up: %u MB of picture memory in %d regions saved and compared in %u KB blocks", (unsigned)(snap >> 20), g_chk_nreg, CHK_BLK >> 10);
    return 1;
}
static void chk_cmd_reset(void) {
    dkCmdBufClear(g_chk_cmd);
    dkCmdBufAddMemory(g_chk_cmd, g_chk_cmdmem, 0, 8u << 20);
    for (int k = 1; k < CW_KINDS; k++) {
        dkCmdBufBarrier(g_chk_cmd, (DkBarrier)k_cw_mode[k], k_cw_inv[k]);
        g_chk_wait[k] = dkCmdBufFinishList(g_chk_cmd);
    }
}
static void chk_start(void) {
    if (!g_chk_ent && !chk_setup()) return;
    mutexLock(g_qlock);
    dkQueueWaitIdle(g_q);   // the GPU's picture memory is what the next picture starts from
    chk_cmd_reset();
    chk_copy_all(1);
    chk_run_list(dkCmdBufFinishList(g_chk_cmd), 1);
    memset(g_chk_watch, 0, g_chk_nblk);
    chk_hash_live(g_chk_base, 1);
    mutexUnlock(g_qlock);
    g_program_uploaded = ~0u;   // the vertex program copy goes into the ring again, inside the recording
    g_chk_n = 1;
    memset(&g_chk_ent[0], 0, sizeof g_chk_ent[0]);
    g_chk_ent[0].draw = -1;
    g_chk_sub = 0;
    g_chk_draws = g_chk_chunks = g_chk_dyn_moves = g_chk_desc_moves = 0;
    g_chk_bad = 0;
    g_chk_why = "";
    g_clean = 0;
    draw_state_forget();
    g_bound_color = g_bound_depth = 0;
    g_chk_rec = 1;
}
static void chk_log_draw(const char* what, u32 draw) {
    u32 i = chk_entry_of(draw);
    char t[640];
    chk_entry_text(&g_chk_ent[i], t, sizeof t);
    msr_receipt("check: %s: %s", what, t);
    // the steps before it back to the last one that had a full wait in it (at most 6): one of them
    // wrote or read what this draw uses with nothing making the GPU finish it first
    for (int back = 1; back <= 6 && i >= (u32)back; back++) {
        const ChkEnt* e = &g_chk_ent[i - back];
        chk_entry_text(e, t, sizeof t);
        msr_receipt("check:   %d step%s before: %s", back, back > 1 ? "s" : "", t);
        if (e->bars[DkBarrier_Full]) break;
    }
}
#define CHK_RUNS 6   // replays per test
static int g_chk_fix_ok;   // checks in a row that matched with the fix on
static const char* const k_cw_live[CW_KINDS] = {"none", "full wait with caches cleared", "full wait", "Primitives wait", "Fragments wait",
    "Primitives wait with descriptor caches cleared", "cache clears with no wait", "Fragments wait with descriptor caches cleared"};
static void chk_plan_cat(int set, int w) {
    for (u32 i = 0; i + 1 < g_chk_n; i++) g_chk_plan[i] = g_chk_ent[i].draw >= 0 && (g_chk_ent[i].cat & set) ? (u8)w : CW_NONE;
}
static void chk_fix_text(char* out, size_t n) {
    // 0.5.1x: run028's lines said "none" during fix 2 and fix 3 turns (only the 0.5.1v fix was named)
    if (g_dk_rules && g_desc_shared) { snprintf(out, n, "Dekopon rules"); return; }
    if (g_first_ui && g_desc_shared) { snprintf(out, n, "fix 2"); return; }
    if (g_fresh_ubo && g_desc_shared) { snprintf(out, n, "fix 3"); return; }
    if (!g_fix_set) { snprintf(out, n, "none"); return; }
    snprintf(out, n, "%s before %s", k_cw_live[g_fix_w],
             g_fix_set == CAT_UI ? "UI and text draws" : g_fix_set == (CAT_UI | CAT_LAYER) ? "UI, text and layer-pass draws" : "every draw");
}
// The lightest wait that held for the smallest set becomes the fix (added to any fix already on:
// the recorded picture had that one's waits in it already).
static void chk_choose(int set, int w) {
    char t[160];
    if (set < 0) { chk_fix_text(t, sizeof t); msr_receipt("fix: no test held; the fix stays as it was (%s)", t); return; }
    int nset = g_fix_set | set, nw = w;
    if (g_fix_set) {   // keep the stronger of the two waits (the order of ws: REF, FULL, PRIM, FRAG, NOWAIT_CLEAR)
        static const int rank[CW_KINDS] = {0, 5, 4, 3, 2, 0, 1, 0};
        if (rank[g_fix_w] > rank[nw]) nw = g_fix_w;
    }
    g_fix_set = nset;
    g_fix_w = nw;
    g_chk_fix_ok = 0;
    chk_fix_text(t, sizeof t);
    msr_receipt("fix: from now on, %s (Shared only, until the game is closed)", t);
}
// 0.5.1x: pictures of what differs. At the first replay that differs from the reference, the blocks
// that differ are listed; the render targets over them are saved as PNGs and every other block (VRAM,
// screen pictures and the rest) as raw bytes; the same again once the reference has been replayed at
// the end of the check. Files in the run folder: checkN_wrong_target_ADDR.png, checkN_right_...,
// checkN_wrong_blocks.bin, checkN_right_blocks.bin. The first CHK_SAVE_CHECKS differing checks only.
#define CHK_SAVE_CHECKS 3
#define CHK_SAVE_BLKS 48
#define CHK_SAVE_SURFS 4
int msr_write_png(const char* path, const u8* rgb, u32 w, u32 h);
static u32 g_chk_sv_blk[CHK_SAVE_BLKS];
static int g_chk_sv_nblk, g_chk_sv_surf[CHK_SAVE_SURFS], g_chk_sv_nsurf, g_chk_saved;
static int chk_region_of(u32 b) {
    int r = 0;
    while (r + 1 < g_chk_nreg && b >= g_chk_reg[r + 1].first_blk) r++;
    return r;
}
// Which blocks differ now (cur against ref), and which colour render targets lie over them.
static void chk_save_list(void) {
    g_chk_sv_nblk = g_chk_sv_nsurf = 0;
    for (u32 b = 0; b < g_chk_nblk; b++) {
        if (g_chk_cur[b] == g_chk_ref[b]) continue;
        int r = chk_region_of(b);
        u32 off = (b - g_chk_reg[r].first_blk) * CHK_BLK;
        int on_surf = 0;
        for (int k = 0; k < MAX_SURF; k++) {
            Surf* s = &g_surf[k];
            if (!s->used || s->depth) continue;
            HzImg* h = hz_find(&s->img, 0);
            if (!h || h->mem != g_chk_reg[r].mem || !(h->off < off + CHK_BLK && off < h->off + h->size)) continue;
            on_surf = 1;
            int dup = 0;
            for (int j = 0; j < g_chk_sv_nsurf; j++) if (g_chk_sv_surf[j] == k) dup = 1;
            if (!dup && g_chk_sv_nsurf < CHK_SAVE_SURFS) g_chk_sv_surf[g_chk_sv_nsurf++] = k;
        }
        if (!on_surf && g_chk_sv_nblk < CHK_SAVE_BLKS) g_chk_sv_blk[g_chk_sv_nblk++] = b;
    }
}
// 0.5.1z: does any block that differs now lie over a colour render target, or over VRAM that holds
// one (the picture the screens show)? run030 check 2 differed only in VRAM no target covers.
static int chk_screen_diff(void) {
    for (u32 b = 0; b < g_chk_nblk; b++) {
        if (g_chk_cur[b] == g_chk_ref[b]) continue;
        int r = chk_region_of(b);
        u32 off = (b - g_chk_reg[r].first_blk) * CHK_BLK;
        for (int k = 0; k < MAX_SURF; k++) {
            Surf* s = &g_surf[k];
            if (!s->used || s->depth) continue;
            HzImg* h = hz_find(&s->img, 0);
            if (h && h->mem == g_chk_reg[r].mem && h->off < off + CHK_BLK && off < h->off + h->size) return 1;
            if (g_chk_reg[r].mem == g_vram) {
                u32 ga = VRAM_BASE + off;
                if (s->addr < ga + CHK_BLK && ga < s->addr + s->bytes) return 1;
            }
        }
    }
    return 0;
}
// The listed targets and blocks as they are in live memory now, tagged "wrong" or "right".
static void chk_save_now(const char* tag) {
    u8* stage = (u8*)dkMemBlockGetCpuAddr(g_chk_stage);
    DkGpuAddr sg = dkMemBlockGetGpuAddr(g_chk_stage);
    char path[256];
    for (int j = 0; j < g_chk_sv_nsurf; j++) {
        Surf* s = &g_surf[g_chk_sv_surf[j]];
        u32 w = s->scaled ? s->sw : s->w, h = s->scaled ? s->sh : s->h;
        if ((u64)w * h * 4 > CHK_STAGE) continue;
        DkImageView v;
        dkImageViewDefaults(&v, &s->img);
        DkImageRect rc = {0, 0, 0, w, h, 1};
        DkCopyBuf cb = {sg, 0, 0};
        dkCmdBufCopyImageToBuffer(g_chk_cmd, &v, &rc, &cb, 0);
        dkCmdBufBarrier(g_chk_cmd, DkBarrier_Full, DkInvalidateFlags_L2Cache);
        chk_run_list(dkCmdBufFinishList(g_chk_cmd), 1);
        armDCacheFlush(stage, w * h * 4);
        u8* rgb = (u8*)malloc(w * h * 3);
        if (!rgb) continue;
        for (u32 i = 0; i < w * h; i++) { rgb[i * 3] = stage[i * 4]; rgb[i * 3 + 1] = stage[i * 4 + 1]; rgb[i * 3 + 2] = stage[i * 4 + 2]; }
        snprintf(path, sizeof path, "%s/check%d_%s_target_%08X.png", g_cap_dir, g_chk_runs + 1, tag, s->addr);
        msr_write_png(path, rgb, w, h);
        free(rgb);
    }
    if (g_chk_sv_nblk) {
        for (int j = 0; j < g_chk_sv_nblk; j++) {
            u32 b = g_chk_sv_blk[j];
            int r = chk_region_of(b);
            u32 off = (b - g_chk_reg[r].first_blk) * CHK_BLK;
            u32 n = g_chk_reg[r].size - off < CHK_BLK ? g_chk_reg[r].size - off : CHK_BLK;
            dkCmdBufCopyBuffer(g_chk_cmd, dkMemBlockGetGpuAddr(g_chk_reg[r].mem) + off, sg + (u64)j * CHK_BLK, n);
        }
        dkCmdBufBarrier(g_chk_cmd, DkBarrier_Full, DkInvalidateFlags_L2Cache);
        chk_run_list(dkCmdBufFinishList(g_chk_cmd), 1);
        armDCacheFlush(stage, (u32)g_chk_sv_nblk * CHK_BLK);
        // "ALBWBLK1", the count, then per block: region number, offset in it, bytes, 0; then the blocks
        snprintf(path, sizeof path, "%s/check%d_%s_blocks.bin", g_cap_dir, g_chk_runs + 1, tag);
        FILE* f = fopen(path, "wb");
        if (f) {
            u32 cnt = (u32)g_chk_sv_nblk;
            fwrite("ALBWBLK1", 1, 8, f);
            fwrite(&cnt, 4, 1, f);
            for (int j = 0; j < g_chk_sv_nblk; j++) {
                u32 b = g_chk_sv_blk[j];
                int r = chk_region_of(b);
                u32 e[4] = {(u32)r, (b - g_chk_reg[r].first_blk) * CHK_BLK, CHK_BLK, 0};
                fwrite(e, 4, 4, f);
            }
            fwrite(stage, 1, (size_t)g_chk_sv_nblk * CHK_BLK, f);
            fclose(f);
        }
    }
}
// The receipt line naming what was saved, and the colour targets that cover each VRAM block.
static void chk_save_note(void) {
    char t[900];
    int p = snprintf(t, sizeof t, "check: pictures of the difference saved (check%d_wrong_* and check%d_right_*):", g_chk_runs + 1, g_chk_runs + 1);
    for (int j = 0; j < g_chk_sv_nsurf && p < (int)sizeof t - 96; j++) {
        Surf* s = &g_surf[g_chk_sv_surf[j]];
        p += snprintf(t + p, sizeof t - p, " target %08X %ux%u%s format %u;", s->addr, s->w, s->h, s->scaled ? " (scaled)" : "", s->fmt);
    }
    if (g_chk_sv_nblk) p += snprintf(t + p, sizeof t - p, " %d raw blocks:", g_chk_sv_nblk);
    for (int j = 0; j < g_chk_sv_nblk && p < (int)sizeof t - 96; j++) {
        u32 b = g_chk_sv_blk[j];
        int r = chk_region_of(b);
        u32 off = (b - g_chk_reg[r].first_blk) * CHK_BLK;
        p += snprintf(t + p, sizeof t - p, " %s %08X", g_chk_reg[r].name, off);
        if (g_chk_reg[r].mem == g_vram) {   // a colour target stored at this guest address
            u32 ga = VRAM_BASE + off;
            for (int k = 0; k < MAX_SURF; k++) {
                Surf* s = &g_surf[k];
                if (s->used && !s->depth && s->addr < ga + CHK_BLK && ga < s->addr + s->bytes) {
                    p += snprintf(t + p, sizeof t - p, " (target %08X %ux%u format %u)", s->addr, s->w, s->h, s->fmt);
                    break;
                }
            }
        }
        p += snprintf(t + p, sizeof t - p, ";");
    }
    msr_receipt("%s", t);
}
// 0.5.2a: for row #10, the textures the recorded picture's UI and text draws read that something in the
// same picture also wrote: what wrote each, and whether the write came before or after the UI reads.
static void chk_ui_writes(void) {
    enum { UW_N = 64 };
    const DkImage* img[UW_N];
    u32 first_read[UW_N], last_read[UW_N];
    int n = 0;
    for (u32 i = 0; i + 1 < g_chk_n; i++) {
        ChkEnt* e = &g_chk_ent[i];
        if (e->draw < 0 || e->cat != CAT_UI) continue;
        for (int k = 0; k < e->nacc; k++) {
            if (e->acc_w[k]) continue;
            int j = 0;
            while (j < n && img[j] != e->acc_img[k]) j++;
            if (j == n) {
                if (n >= UW_N) continue;
                img[n] = e->acc_img[k];
                first_read[n] = i;
                n++;
            }
            last_read[j] = i;
        }
    }
    int written = 0, before = 0, between = 0, after = 0, shown = 0;
    for (int j = 0; j < n; j++) {
        int hit = 0;
        for (u32 i = 0; i + 1 < g_chk_n; i++) {
            ChkEnt* e = &g_chk_ent[i];
            for (int k = 0; k < e->nacc; k++) {
                if (!e->acc_w[k] || e->acc_img[k] != img[j]) continue;
                hit = 1;
                const char* when = i < first_read[j] ? "before the UI reads" : i > last_read[j] ? "after the UI reads" : "between UI reads";
                if (i < first_read[j]) before++;
                else if (i > last_read[j]) after++;
                else between++;
                if (shown < 12) {
                    char nm[96];
                    hz_name(img[j], nm, sizeof nm);
                    msr_receipt("check:   UI texture %s written by a %s at step %u, %s (read at steps %u to %u)",
                                nm, k_hz_kind[e->acc_kind[k] & 3], i, when, first_read[j], last_read[j]);
                    shown++;
                }
            }
        }
        written += hit;
    }
    msr_receipt("check: the UI and text draws read %d textures%s; %d of them were written in the same picture (writes: %d before the UI reads, %d between them, %d after)",
                n, n >= UW_N ? " (or more)" : "", written, before, between, after);
}
static void chk_run(void) {
    u64 t0 = armGetSystemTick();
    int save_right = 0;   // 0.5.1x
    unsigned r0 = g_chk_replays;
    u32 D = g_chk_draws, E = g_chk_n - 1, fd = 0;
    char names[640];
    msr_receipt("check %d: recorded a picture of %u draws in %u steps; replaying it", g_chk_runs + 1, D, E);
    g_chk_gp_idles = g_chk_gp_max = 0;   // 0.5.1z
    msr_log_pump();   // 0.5.1z: on the SD card before the replays (run030's crash lost the lines still in memory)
    mutexLock(g_qlock);
    // the reference: a full wait before every draw
    chk_plan(0, 0, 0, CW_REF);
    memset(g_chk_watch, 0, g_chk_nblk);
    chk_replay(g_chk_plan, 1, 0);
    memcpy(g_chk_ref, g_chk_cur, g_chk_nblk * 8ull);
    u32 written = 0;
    for (u32 b = 0; b < g_chk_nblk; b++) if (g_chk_ref[b] != g_chk_base[b]) { g_chk_watch[b] = 1; written++; }
    u32 rd = chk_replay(g_chk_plan, 1, &fd);
    if (rd) {
        chk_diff_names(names, sizeof names);
        msr_receipt("check: the reference replay (a full wait before every draw) came out different twice in %u blocks, so this picture can't be compared: %s", rd, names);
        goto done;
    }
    {
        // 0.5.1v: the picture as recorded (with the fix's waits, when one is on), 6 replays
        int cats[3] = {0, 0, 0};
        for (u32 i = 0; i + 1 < g_chk_n; i++) if (g_chk_ent[i].draw >= 0) cats[g_chk_ent[i].cat == CAT_UI ? 0 : g_chk_ent[i].cat == CAT_LAYER ? 1 : 2]++;
        u32 diff = 0, first = 0;
        int hits = 0, scr = 0;
        chk_plan_cat(0, CW_NONE);
        for (int run = 0; run < CHK_RUNS; run++) {
            u32 d = chk_replay(g_chk_plan, 1, &fd);
            if (!d) continue;
            hits++;
            if (chk_screen_diff()) scr++;   // 0.5.1z
            if (!diff) {
                diff = d;
                first = (u32)run + 1;
                chk_diff_names(names, sizeof names);
                for (u32 b = 0; b < g_chk_nblk; b++) if (g_chk_cur[b] != g_chk_ref[b]) g_chk_watch[b] = 1;
                if (g_rot_state == 1 ? !(g_sw_saved & (1u << g_sv)) : g_chk_saved < CHK_SAVE_CHECKS) {   // 0.5.1x: what the wrong picture looks like (0.5.1y: once per suspect test)
                    if (g_rot_state == 1) g_sw_saved |= 1u << g_sv;
                    chk_save_list();
                    chk_save_now("wrong");
                    save_right = 1;
                }
            }
        }
        char fixtxt[160];
        chk_fix_text(fixtxt, sizeof fixtxt);
        msr_receipt("check: the picture has %d UI and text draws, %d layer passes, %d other draws; fix on: %s", cats[0], cats[1], cats[2], fixtxt);
        if (g_rot_state == 1)   // 0.5.1y
        {
            msr_receipt("check: suspect test %d of %d: %s; the UI and text draws recorded: %u, depth test on (not Always) in %u, depth writes in %u, stencil in %u; changed: %u texture units given the stand-in, %u draws on fixed slots (%u slots written)",
                        g_sw_i + 1, SW_N, k_sv_long[g_sv], g_sv_ui_n, g_sv_ui_depth, g_sv_ui_dwrite, g_sv_ui_stencil, g_sv_texc_n, g_sv_own_n, g_sv_own_new);
            chk_ui_writes();   // 0.5.2a
        }
        if (g_rot_state == 1) rot_check_result(hits, scr);   // 0.5.1w: the rotation's turn gets the result, no grid
        if (!diff) {
            msr_receipt("check: the picture as recorded matched the reference in %d replays (%u MB written by the picture)", CHK_RUNS, written * (CHK_BLK >> 10) >> 10);
            if (g_fix_set) g_chk_fix_ok++;
            goto done;
        }
        if (g_rot_state == 1) {
            msr_receipt("check: the picture as recorded differs from the reference in %d of %d replays (%u blocks; a colour render target or its VRAM copy in %d of them); what differs: %s", hits, CHK_RUNS, diff, scr, names);
            goto done;
        }
        g_chk_fix_ok = 0;
        g_chk_found++;
        msr_receipt("check: the picture as recorded differs from the reference in %d of %d replays (first in replay %u, %u blocks); what differs: %s",
                    hits, CHK_RUNS, first, diff, names);
        {   // the first 3 UI and text draws of the picture, as the check sees them (to confirm the kinds)
            int shown = 0;
            for (u32 i = 0; i + 1 < g_chk_n && shown < 3; i++) {
                if (g_chk_ent[i].draw < 0 || g_chk_ent[i].cat != CAT_UI) continue;
                char t[640];
                chk_entry_text(&g_chk_ent[i], t, sizeof t);
                msr_receipt("check:   UI and text draw sample: %s", t);
                shown++;
            }
        }
        // the grid: one kind of wait before every draw of a set, each run until it differs or CHK_RUNS times
        static const int sets[3] = {CAT_UI, CAT_UI | CAT_LAYER, CAT_UI | CAT_LAYER | CAT_OTHER};
        static const char* const set_name[3] = {"UI and text draws", "UI, text and layer-pass draws", "every draw"};
        static const int ws[5] = {CW_REF, CW_FULL, CW_PRIM, CW_FRAG, CW_NOWAIT_CLEAR};   // strongest first
        int best_set = -1, best_w = -1;
        for (int si = 0; si < 3; si++) {
            char line[700];
            int p = snprintf(line, sizeof line, "check: a wait before %s:", set_name[si]);
            int ref_failed = 0, lightest = -1;
            for (int wi = 0; wi < 5; wi++) {
                if (ref_failed) { p += snprintf(line + p, sizeof line - p, " %s not tried;", k_cw_name[ws[wi]]); continue; }
                chk_plan_cat(sets[si], ws[wi]);
                int bad_in = 0;
                for (int t = 0; t < CHK_RUNS && !bad_in; t++) if (chk_replay(g_chk_plan, 0, 0)) bad_in = t + 1;
                if (bad_in) p += snprintf(line + p, sizeof line - p, " %s differs (replay %d);", k_cw_name[ws[wi]], bad_in);
                else { p += snprintf(line + p, sizeof line - p, " %s HELD (%d of %d);", k_cw_name[ws[wi]], CHK_RUNS, CHK_RUNS); lightest = ws[wi]; }
                if (bad_in && wi == 0) ref_failed = 1;
            }
            msr_receipt("%s", line);
            if (best_set < 0 && lightest >= 0) { best_set = sets[si]; best_w = lightest; }
        }
        chk_choose(best_set, best_w);
    }
done:
    // what the game goes on with: the reference picture
    chk_plan(0, 0, 0, CW_REF);
    chk_replay(g_chk_plan, 0, 0);
    if (save_right) {   // 0.5.1x: the same places in the reference picture
        chk_save_now("right");
        chk_save_note();
        g_chk_saved++;
    }
    mutexUnlock(g_qlock);
    msr_receipt("check %d: done in %.0f ms, %u replays; GPU queue: at most %u entries in one replay, %u waits added to keep it from filling",
                g_chk_runs + 1, armTicksToNs(armGetSystemTick() - t0) / 1e6, g_chk_replays - r0, g_chk_gp_max, g_chk_gp_idles);
    msr_log_pump();   // 0.5.1z
}
static void chk_latch(void) {
    if (g_chk_rec) {   // the recorded picture is complete (flush(0) just submitted its last entry)
        g_chk_rec = 0;
        g_gap_skip = 2;   // 0.5.1w: the pause is not a late picture
        if (g_chk_bad) msr_receipt("check %d: the recorded picture can't be replayed: %s", g_chk_runs + 1, g_chk_why);
        else chk_run();
        g_chk_runs++;
        mutexLock(g_qlock);
        // 0.5.1w: what was recorded after the last submit (flush_body's own timer mark) goes to the
        // GPU too. 0.5.1u/v cleared it away, and the GPU timer then waited for that mark for good
        // (run026: "GPU time: draws 0 ms" from the first check on).
        dkQueueSubmitCommands(g_q, dkCmdBufFinishList(g_cmd));
        dkQueueFlush(g_q);
        dkQueueWaitIdle(g_q);
        mutexUnlock(g_qlock);
        g_list_n = 0;
        dkCmdBufClear(g_cmd);
        cmd_add_chunk();
        g_clean = 0;
        draw_state_forget();
        g_bound_color = g_bound_depth = 0;
        return;
    }
    int req = g_chk_req;   // 0.5.1w: taken here whatever happens, so the rotation never waits on it
    g_chk_req = 0;
    if (g_chk_off || g_chk_runs >= CHK_CHECKS) return;
    if (g_chk_fix_ok >= 2) {   // 0.5.1v: the fix held in 2 checks in a row: no more pauses this session
        static int said;
        if (!said) { said = 1; char t[160]; chk_fix_text(t, sizeof t); msr_receipt("check: the fix (%s) matched the reference in 2 checks in a row; no more checks this session", t); }
        return;
    }
    if (!g_desc_shared && !g_chk_runs) {   // said once, so a receipt with no check lines explains itself
        static int said;
        if (!said) { said = 1; msr_receipt("check: the comparison check runs only with Texture bindings on Shared"); }
    }
    if (!g_desc_shared || !g_desc_mem || g_probe_on || g_ab_on || g_cap_req || g_cap_pass || g_cap_trace || g_gpu_test || g_shared_test) return;
    if (!req) return;   // 0.5.1w: checks run only when the rotation asks, twice in each Shared turn
    g_gap_skip = 2;
    g_sv_ui_n = g_sv_ui_depth = g_sv_ui_dwrite = g_sv_ui_stencil = g_sv_ui_flat = g_sv_ui_nodepth = g_sv_lut_swaps = 0;   // 0.5.1y
    g_sv_texc_n = g_sv_own_n = g_sv_own_new = 0;   // 0.5.2a
    chk_start();
    return;
    u64 now = armTicksToNs(armGetSystemTick());
    if (!g_chk_next_ns) { g_chk_next_ns = now + CHK_FIRST_NS; return; }
    if (now < g_chk_next_ns) return;
    g_chk_next_ns = now + CHK_EVERY_NS;
    g_gap_skip = 2;
    chk_start();
}

// 0.5.1v: a draw's kind (CAT_, see draw_cat's declaration)
static int draw_cat(DkImage* const tex[3], u32 on, int lit) {
    int layer = 0, vram = 0;
    for (int u = 0; u < 3; u++) {
        const DkImage* im = tex[u];
        if (!im || !((on >> u) & 1)) continue;
        const u8* p = (const u8*)im;
        if (p >= (const u8*)g_surf && p < (const u8*)(g_surf + MAX_SURF)) { layer = 1; continue; }
        if (p >= (const u8*)g_shadow && p < (const u8*)(g_shadow + SHADOW_N)) { layer = 1; continue; }
        if (p >= (const u8*)g_hires_img && p < (const u8*)(g_hires_img + HIRES_N)) { layer = 1; continue; }
        if (p >= (const u8*)g_tex && p < (const u8*)(g_tex + MAX_TEX)) {
            const Tex* t = &g_tex[(p - (const u8*)g_tex) / sizeof(Tex)];
            if (in_vram(t->addr, 1)) vram = 1;
            continue;
        }
        vram = 1;   // an HD texture or anything else: counted with the models
    }
    if (layer) return CAT_LAYER;
    if (!lit && !vram) return CAT_UI;
    return CAT_OTHER;
}

// ---- 0.5.1y: the suspect test (replaces 0.5.1w/x's rotation) -----------------------------------------
// From 20 s after the first picture, a check about every 12 s, each recording its picture with one
// suspect changed (g_sv): two rounds of control, draw settings, depth and stencil, flat UI, light
// tables and all waits at the scaler's size, then three controls at native size, then the scaler back.
// Shared throughout (the menu row is ignored until it ends), with 0.5.1x's rules and fixes off. At the
// end, a verdict per suspect row of docs/handoff.md. g_rot_state is kept as the name: 1 running, 2 done.
static void rot_check_result(int hits, int scr) {
    if (g_rot_state == 1 && g_sw_wait_check && g_sw_i < SW_N) {
        g_sw_res[g_sw_i] = hits;
        g_sw_scr[g_sw_i] = scr;
        // 0.5.1z: each result at once, so a crash later in the test still leaves it in the receipt
        msr_receipt("suspects: test %d of %d (%s): the picture differed in %d of %d replays, a colour render target or its VRAM copy in %d",
                    g_sw_i + 1, SW_N, k_sv_short[k_sw_plan[g_sw_i]], hits, CHK_RUNS, scr);
    }
}
// The label main_nx.c shows on the screen (0: none), a number that changes with the text.
unsigned dkr_rot_label(char* out, size_t n) {
    if (g_rot_state == 1) {
        int i = g_sw_i < SW_N ? g_sw_i : SW_N - 1;
        snprintf(out, n, "Test %d/%d: %s", i + 1, SW_N, k_sv_short[k_sw_plan[i]]);
        return g_rot_label_ver * 2 + 1;
    }
    if (g_rot_state == 2 && armTicksToNs(armGetSystemTick()) - g_sw_done_ns < 10000000000ull) {
        snprintf(out, n, "Suspect test finished");
        return g_rot_label_ver * 2 + 2;
    }
    return 0;
}
static void sw_verdicts(void) {
    // 0.5.1z: verdicts go by the replays where the picture the screens show differed (a colour render
    // target or its VRAM copy); differences only elsewhere are counted on their own ("other")
    int dif[SV_KINDS] = {0}, rep[SV_KINDS] = {0}, chk[SV_KINDS] = {0}, chk_diff[SV_KINDS] = {0}, bad[SV_KINDS] = {0}, oth[SV_KINDS] = {0};
    for (int i = 0; i < SW_N; i++) {
        int v = k_sw_plan[i];
        if (g_sw_res[i] < 0) { bad[v]++; continue; }
        chk[v]++;
        rep[v] += CHK_RUNS;
        dif[v] += g_sw_scr[i];
        oth[v] += g_sw_res[i] - g_sw_scr[i];
        if (g_sw_scr[i]) chk_diff[v]++;
    }
    msr_receipt("suspects: control at the scaler's size: %d usable checks, %d differed on screen (%d of %d replays, %d only elsewhere); %d could not be used",
                chk[SV_CTRL], chk_diff[SV_CTRL], dif[SV_CTRL], rep[SV_CTRL], oth[SV_CTRL], bad[SV_CTRL]);
    int base = chk_diff[SV_CTRL] > 0;
    if (!base) msr_receipt("suspects: no control picture showed the problem, so the results below can't name a cause (a change that matched may have matched by chance)");
    for (int v = SV_REBIND; v < SV_KINDS; v++) {
        if (v == SV_NATIVE) continue;
        const char* verdict = !chk[v] ? "NO RESULT (no usable check)" : dif[v] ? "RULED OUT (still differed)" : base ? "CAUSE: every replay came out right with this change" : "matched, but so did every control";
        if (!chk[v] && !bad[v]) continue;   // 0.5.2a: not in this plan
        if (v == SV_TEXCONST) {
            const char* t = !chk[v] ? "NO RESULT (no usable check)" : !base ? "matched, but so did every control" :
                            dif[v] ? "STILL WRONG with a texture nothing writes: the cause is how the draw finds its texture (row #17)" :
                                     "RIGHT every time: the cause is the textures' contents (row #10)";
            msr_receipt("suspects: %s, rows %s: %s; %d usable checks, %d of %d replays differed on screen, %d only elsewhere, %d could not be used",
                        k_sv_long[v], k_sv_rows[v], t, chk[v], dif[v], rep[v], oth[v], bad[v]);
            continue;
        }
        if (v == SV_OWNSLOT) {
            const char* t = !chk[v] ? "NO RESULT (no usable check)" : !base ? "matched, but so did every control" :
                            dif[v] ? "did NOT fix it (still differed)" : "FIXED it in every replay: the fix to try in play";
            msr_receipt("suspects: %s, rows %s: %s; %d usable checks, %d of %d replays differed on screen, %d only elsewhere, %d could not be used",
                        k_sv_long[v], k_sv_rows[v], t, chk[v], dif[v], rep[v], oth[v], bad[v]);
            continue;
        }
        msr_receipt("suspects: %s, rows %s: %s; %d usable checks, %d of %d replays differed on screen, %d only elsewhere, %d could not be used",
                    k_sv_long[v], k_sv_rows[v], verdict, chk[v], dif[v], rep[v], oth[v], bad[v]);
    }
    if (chk[SV_NATIVE] || bad[SV_NATIVE]) {   // 0.5.2a: only when in the plan
        const char* verdict = !chk[SV_NATIVE] ? "NO RESULT (no usable check)" : dif[SV_NATIVE] ? "RULED OUT (native size still differed)" :
                              base ? "INVOLVED: native size came out right while the scaler's size differed" : "matched, but so did every control";
        msr_receipt("suspects: resolution scaler, row #24: %s; %d usable checks, %d of %d replays differed, %d could not be used",
                    verdict, chk[SV_NATIVE], dif[SV_NATIVE], rep[SV_NATIVE], bad[SV_NATIVE]);
    }
    msr_receipt("suspects: row #25 (deko3d's waits) can't be tested directly: if every row above is ruled out, it (or two causes at once) is what's left");
}
static void rot_picture(u64 gap) {
    (void)gap;
    u64 now = armTicksToNs(armGetSystemTick());
    if (g_rot_state == 2) return;
    if (g_gpu_test || g_shared_test || g_probe_on || g_ab_on || g_cap_req || g_cap_pass || g_cap_trace || !g_desc_mem) return;
    if (g_rot_state == 0) {
        if (!g_sw_first_ns) { g_sw_first_ns = now; return; }
        if (now - g_sw_first_ns < 20000000000ull) return;
        g_rot_state = 1;
        g_desc_shared = 1;
        g_dk_rules = g_first_ui = g_fresh_ubo = 0;
        g_x.valid = 0;
        g_desc_bound = 0;
        for (int i = 0; i < SW_N; i++) {
            g_sw_res[i] = -1;
            g_sw_scr[i] = 0;
        }
        g_sw_i = 0;
        g_sw_next_ns = now;
        g_sw_scale0 = g_scale_req;
        g_rot_label_ver++;
        msr_receipt("suspects: started: %d checks, each recording its picture with one change (control, fixed texture, own slots; four rounds); Shared until the end; the test in use is shown on the screen", SW_N);
        return;
    }
    if (g_chk_rec || g_chk_req) return;   // a check in progress
    if (g_sw_wait_check) {   // the check asked for has run (or could not)
        g_sw_wait_check = 0;
        g_sw_i++;
        g_sv = 0;
        g_rot_label_ver++;
        g_sw_next_ns = now + SW_GAP_NS;
        if (g_sw_i < SW_N && k_sw_plan[g_sw_i] == SV_NATIVE && g_scale_req != 2) {   // to native size, settled before its checks
            g_scale_req = 2;
            g_sw_next_ns = now + SW_SCALE_SETTLE_NS;
            msr_receipt("suspects: the 3D screen goes to native size for the next checks");
        } else if (g_sw_i < SW_N && k_sw_plan[g_sw_i] != SV_NATIVE && g_scale_req != g_sw_scale0) {   // 0.5.1z: back to the menu's size (the all-waits checks come after the native ones)
            g_scale_req = g_sw_scale0;
            g_sw_next_ns = now + SW_SCALE_SETTLE_NS;
            msr_receipt("suspects: the 3D screen goes back to the menu's size for the next checks");
        }
        if (g_sw_i >= SW_N) {
            g_scale_req = g_sw_scale0;
            sw_verdicts();
            g_rot_state = 2;
            g_sw_done_ns = now;
            g_desc_shared = g_desc_menu;   // the menu row's choice again
            g_x.valid = 0;
            g_desc_bound = 0;
            g_rot_label_ver++;
            msr_receipt("suspects: done; the 3D screen size and Texture bindings are back to the menu's choices");
        }
        return;
    }
    if (now < g_sw_next_ns) return;
    g_sv = k_sw_plan[g_sw_i];
    g_sw_wait_check = 1;
    g_chk_req = 1;
}
