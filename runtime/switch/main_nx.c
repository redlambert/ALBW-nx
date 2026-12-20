// MSR-nx: the Switch platform layer. Boots the game's translated code on its own threads, shows
// the two 3DS screens with deko3d, plays the DSP mix through audout and feeds the Joy-Cons to hid.
//
// Bring-up version: the 3DS GPU work is drawn by the reference renderer on the CPU (correct but
// slow); the deko3d PICA renderer replaces it next. Files live in sdmc:/switch/albw-nx/.
#include <deko3d.h>
#include <malloc.h>
#include <pthread.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <switch.h>
#include "boot.h"
#define MSR_VERSION "0.5.1z"
#include "frame_plan.h"
#include "audio_stretch.h"
#include "msr_cpu.h"
#include "msr_log.h"
#include "msr_mem.h"
#include "sched.h"
#include "port_menu.h"
#include "dk_shaders.h"   // generated (tools/switch/mkshaders.py): hud_vsh, hud_fsh

#include <dirent.h>
#include <unistd.h>
typedef DIR DirHandle;   // DIR is the folder below from here on
#define DIR "sdmc:/switch/albw-nx"
// MSR-nx's single-screen logic read Samus Returns' own screens by pixel; off for A Link Between Worlds.

void msr_run(Cpu* c, u32 entry, u32 stop);
const char* msr_trace_ring[64];
unsigned msr_trace_pos;
void msr_dump_trace(void) {}

extern int msr_full_log;
extern int sched_realtime;
extern u64 msr_time_limit_ns;
extern unsigned msr_svc_limit;
extern char msr_save_dir[512];
extern u32 msr_buttons;
extern s16 msr_circle_x, msr_circle_y;
extern int msr_touch_down;
extern u16 msr_touch_x, msr_touch_y;
extern s16 msr_audio_ring[];
extern volatile u32 msr_audio_write;
typedef struct { u32 left, right, stride, format; unsigned swaps; } MsrFramebuffer;
extern MsrFramebuffer msr_fb[2];

// ---- the game ------------------------------------------------------------------------------------

static Cpu* g_main_cpu;
// Moves the calling thread to one CPU core: the game's threads stay on core 0, the graphics
// thread (os/hle_hid_gsp.c) goes to core 1, the screens, input and sound to core 2.
void msr_thread_to_core(int core) {
    Result rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
    if (R_FAILED(rc)) msr_receipt("core: could not move a thread to core %d (%08X)", core, rc);
}
// switch-test5: thread priorities. libnx pthreads start at 0x3B (the lowest homebrew may use, and the
// only level the kernel time-slices); the shader compiler's 0x2C locked the screen and sound threads
// out for each 0.8 s compile. Now: audio 0x2A, present (main) and the graphics thread 0x2C, the
// compiler 0x3B. Lower numbers run first.
void msr_thread_prio(int prio, const char* who) {
    Result rc = svcSetThreadPriority(CUR_THREAD_HANDLE, prio);
    s32 now = -1;
    svcGetThreadPriority(&now, CUR_THREAD_HANDLE);
    msr_receipt("thread: %s at priority 0x%X%s", who, (unsigned)now, R_FAILED(rc) ? " (could not change it)" : "");
}

static void* game_main(void* arg) {
    (void)arg;
    void sched_enter_main(void);
    sched_enter_main();
    msr_run(g_main_cpu, MSR_CODE_BASE, 0xFFFFFFF0u);
    msr_receipt("the game's entry function returned");
    msr_log_close();
    exit(0);
    return 0;
}

// ---- display ---------------------------------------------------------------------------------------

#define FB_W 1280
#define FB_H 720
static DkDevice g_dev;
static DkQueue g_queue;
static DkSwapchain g_swap;
static DkMemBlock g_fb_mem, g_cmd_mem, g_tex_mem, g_up_mem, g_panel_mem, g_fps_mem, g_lbl_mem;
static DkImage g_fb[3], g_scr[2], g_panel_img, g_fps_img, g_lbl_img;
static int g_swap_n;   // screen buffers in the swapchain now: 2, or 3 (port menu "Screen buffers")
// single-screen HUD: its shaders, a uniform block, and the bottom screen's descriptors
static DkMemBlock g_hud_code, g_hud_data;
static DkMemBlock g_yellow_mem;
static DkImage g_yellow;   // test15: the highlight frame's colour (8x8, blitted as thin strips)
#include "albw_ui.h"
static struct { int on; UiTarget t; } g_hl;   // test15: the highlighted button of the bottom screen page
// 0.5.1h: the right stick pointer on the page. It moves freely over the bottom screen (320x240),
// slowly near the centre of the stick and fast at full tilt; ZL or ZR puts the finger down where
// it is (held while the button is held, so it drags as the stick moves). ALBW never reads ZL, ZR
// or a second stick (those reach a 3DS game only through the ir:rst or ir:USER services, which it
// never opened in run005, run006 or run008), so they cannot clash with the game; A stays the
// game's A while the pointer is in use. The D-pad or left stick go back to the highlight. hover:
// the button under the pointer, framed thinly so it shows what ZL or ZR would touch.
static struct { int on; float x, y; int hover_on; UiTarget hover; } g_ptr;
static int g_finger;   // the page's finger is down (page_input, below)
static DkShader g_hud_vsh, g_hud_fsh;
static DkCmdBuf g_cmd;
static u32* g_upload;   // CPU-visible staging: top 400x240 then bottom 320x240, RGBA8
static Mutex g_qlock;   // the game's renderer and the presenter share the queue
void dkr_init(DkDevice dev, DkQueue q, Mutex* qlock);

// 0.5.1, from Alec's MSR-nx fork (0.8.7): the swapchain with n screen buffers (2 or 3). With 2, a
// picture that misses a screen refresh by a little leaves the GPU waiting for the next one; a third
// lets it start the next picture meanwhile (one more frame of delay). Remade when the menu setting
// changes: the queue must be idle first, so it is called with g_qlock held or before the game starts.
static void swap_make(int n) {
    if (n == g_swap_n) return;
    if (g_swap) { dkQueueWaitIdle(g_queue); dkSwapchainDestroy(g_swap); g_swap = 0; }
    DkImage const* list[3] = {&g_fb[0], &g_fb[1], &g_fb[2]};
    DkSwapchainMaker sm;
    dkSwapchainMakerDefaults(&sm, g_dev, nwindowGetDefault(), list, (u32)n);
    g_swap = dkSwapchainCreate(&sm);
    g_swap_n = n;
    msr_receipt("display: %d screen buffers", n);
}

static void display_init(void) {
    DkDeviceMaker dm;
    dkDeviceMakerDefaults(&dm);
    dm.flags = DkDeviceFlags_DepthZeroToOne | DkDeviceFlags_OriginLowerLeft;   // the PICA's conventions
    g_dev = dkDeviceCreate(&dm);

    DkImageLayoutMaker lm;
    DkImageLayout fbl;
    dkImageLayoutMakerDefaults(&lm, g_dev);
    lm.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_Usage2DEngine;
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = FB_W;
    lm.dimensions[1] = FB_H;
    dkImageLayoutInitialize(&fbl, &lm);
    u32 fsz = (u32)dkImageLayoutGetSize(&fbl), falign = dkImageLayoutGetAlignment(&fbl);
    fsz = (fsz + falign - 1) & ~(falign - 1);
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, g_dev, (3 * fsz + 0xFFFF) & ~0xFFFFu);   // room for 3 (Screen buffers)
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    g_fb_mem = dkMemBlockCreate(&mm);
    for (int k = 0; k < 3; k++) dkImageInitialize(&g_fb[k], &fbl, g_fb_mem, k * fsz);
    swap_make(2 + g_set.buffers);

    // the two screen images, sources for the scaled blits
    DkImageLayout sl[2];
    u32 off = 0, offs[2];
    for (int k = 0; k < 2; k++) {
        dkImageLayoutMakerDefaults(&lm, g_dev);
        lm.flags = DkImageFlags_Usage2DEngine;
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.dimensions[0] = k ? 320 : 400;
        lm.dimensions[1] = 240;
        dkImageLayoutInitialize(&sl[k], &lm);
        u32 a = dkImageLayoutGetAlignment(&sl[k]);
        off = (off + a - 1) & ~(a - 1);
        offs[k] = off;
        off += (u32)dkImageLayoutGetSize(&sl[k]);
    }
    dkMemBlockMakerDefaults(&mm, g_dev, (off + 0xFFFF) & ~0xFFFFu);
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    g_tex_mem = dkMemBlockCreate(&mm);
    for (int k = 0; k < 2; k++) dkImageInitialize(&g_scr[k], &sl[k], g_tex_mem, offs[k]);

    dkMemBlockMakerDefaults(&mm, g_dev, 0x80000);   // (400 + 320) * 240 * 4 = 691200 > 0x80000? use 1 MiB
    mm.size = 0x100000;
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g_up_mem = dkMemBlockCreate(&mm);
    g_upload = (u32*)dkMemBlockGetCpuAddr(g_up_mem);

    // the port menu's panel: CPU-drawn pixels (staging, then an image for the blit)
    {
        DkImageLayout pl;
        dkImageLayoutMakerDefaults(&lm, g_dev);
        lm.flags = DkImageFlags_Usage2DEngine;
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.dimensions[0] = PANEL_W;
        lm.dimensions[1] = PANEL_H;
        dkImageLayoutInitialize(&pl, &lm);
        u32 psz = (u32)dkImageLayoutGetSize(&pl), pal = dkImageLayoutGetAlignment(&pl);
        u32 img_off = (PANEL_W * PANEL_H * 4 + pal - 1) & ~(pal - 1);
        dkMemBlockMakerDefaults(&mm, g_dev, (img_off + psz + 0xFFFF) & ~0xFFFFu);
        mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        g_panel_mem = dkMemBlockCreate(&mm);
        dkImageInitialize(&g_panel_img, &pl, g_panel_mem, img_off);
        // and the frame counter's
        dkImageLayoutMakerDefaults(&lm, g_dev);
        lm.flags = DkImageFlags_Usage2DEngine;
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.dimensions[0] = FPS_W;
        lm.dimensions[1] = FPS_H;
        dkImageLayoutInitialize(&pl, &lm);
        psz = (u32)dkImageLayoutGetSize(&pl);
        pal = dkImageLayoutGetAlignment(&pl);
        img_off = (FPS_W * FPS_H * 4 + pal - 1) & ~(pal - 1);
        dkMemBlockMakerDefaults(&mm, g_dev, (img_off + psz + 0xFFFF) & ~0xFFFFu);
        mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        g_fps_mem = dkMemBlockCreate(&mm);
        dkImageInitialize(&g_fps_img, &pl, g_fps_mem, img_off);
        // 0.5.1x: and the test label's
        dkImageLayoutMakerDefaults(&lm, g_dev);
        lm.flags = DkImageFlags_Usage2DEngine;
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.dimensions[0] = LBL_W;
        lm.dimensions[1] = LBL_H;
        dkImageLayoutInitialize(&pl, &lm);
        psz = (u32)dkImageLayoutGetSize(&pl);
        pal = dkImageLayoutGetAlignment(&pl);
        img_off = (LBL_W * LBL_H * 4 + pal - 1) & ~(pal - 1);
        dkMemBlockMakerDefaults(&mm, g_dev, (img_off + psz + 0xFFFF) & ~0xFFFFu);
        mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        g_lbl_mem = dkMemBlockCreate(&mm);
        dkImageInitialize(&g_lbl_img, &pl, g_lbl_mem, img_off);
    }

    {   // test15: the highlight's colour, an 8x8 image (CPU-filled, copied in once)
        DkImageLayout yl;
        dkImageLayoutMakerDefaults(&lm, g_dev);
        lm.flags = DkImageFlags_Usage2DEngine;
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.dimensions[0] = 8;
        lm.dimensions[1] = 8;
        dkImageLayoutInitialize(&yl, &lm);
        u32 ysz = (u32)dkImageLayoutGetSize(&yl), yal = dkImageLayoutGetAlignment(&yl);
        u32 yoff = (256 + yal - 1) & ~(yal - 1);
        dkMemBlockMakerDefaults(&mm, g_dev, (yoff + ysz + 0xFFFF) & ~0xFFFFu);
        mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        g_yellow_mem = dkMemBlockCreate(&mm);
        dkImageInitialize(&g_yellow, &yl, g_yellow_mem, yoff);
        u32* px = (u32*)((u8*)dkMemBlockGetCpuAddr(g_yellow_mem) + yoff);   // one colour: the tiling does not matter
        for (u32 k = 0; k < ysz / 4; k++) px[k] = 0xFF20E0FFu;   // RGBA8: yellow
    }
    {   // the single-screen HUD's shaders and data
        u32 vsz = (sizeof hud_vsh_dksh + DK_SHADER_CODE_ALIGNMENT - 1) & ~(DK_SHADER_CODE_ALIGNMENT - 1);
        dkMemBlockMakerDefaults(&mm, g_dev, (vsz + sizeof hud_fsh_dksh + DK_SHADER_CODE_UNUSABLE_SIZE + 0xFFFF) & ~0xFFFFu);
        mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
        g_hud_code = dkMemBlockCreate(&mm);
        u8* code = (u8*)dkMemBlockGetCpuAddr(g_hud_code);
        memcpy(code, hud_vsh_dksh, sizeof hud_vsh_dksh);
        memcpy(code + vsz, hud_fsh_dksh, sizeof hud_fsh_dksh);
        DkShaderMaker sm2;
        dkShaderMakerDefaults(&sm2, g_hud_code, 0);
        dkShaderInitialize(&g_hud_vsh, &sm2);
        dkShaderMakerDefaults(&sm2, g_hud_code, vsz);
        dkShaderInitialize(&g_hud_fsh, &sm2);
        // 0x000 uniforms (32 bytes), 0x100 image descriptor, 0x200 sampler descriptor
        dkMemBlockMakerDefaults(&mm, g_dev, 0x1000);
        mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
        g_hud_data = dkMemBlockCreate(&mm);
        u8* d = (u8*)dkMemBlockGetCpuAddr(g_hud_data);
        DkImageView iv;
        dkImageViewDefaults(&iv, &g_scr[1]);
        dkImageDescriptorInitialize((DkImageDescriptor*)(d + 0x100), &iv, false, false);
        DkSampler smp;
        dkSamplerDefaults(&smp);   // nearest: the readouts stay as sharp as the game drew them
        dkSamplerDescriptorInitialize((DkSamplerDescriptor*)(d + 0x200), &smp);
    }

    dkMemBlockMakerDefaults(&mm, g_dev, 0x10000);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g_cmd_mem = dkMemBlockCreate(&mm);
    DkCmdBufMaker cm;
    dkCmdBufMakerDefaults(&cm, g_dev);
    g_cmd = dkCmdBufCreate(&cm);
    dkCmdBufAddMemory(g_cmd, g_cmd_mem, 0, 0x10000);

    DkQueueMaker qm;
    dkQueueMakerDefaults(&qm, g_dev);
    qm.flags = DkQueueFlags_Graphics | DkQueueFlags_Compute;   // the VRAM kernels and the screen conversion are compute work
    // scratch memory for the interpreter vertex shader's spills (43520 bytes per warp); the translated
    // shaders need none, but a configuration missing from the shader pack falls back to it
    qm.perWarpScratchMemorySize = 0xE000;   // the interpreter vertex shader spills 57344 bytes per warp (check the .dksh when it changes)
    g_queue = dkQueueCreate(&qm);
}

// An LCD framebuffer is 240 pixels per column, columns left to right, each column bottom to top.
static void convert_screen(int screen, u32* out, int flip) {
    MsrFramebuffer* f = &msr_fb[screen];
    u32 W = screen ? 320 : 400, H = 240, fmt = f->format & 7;
    if (!f->left) { memset(out, 0, W * H * 4); return; }
    u32 bpp = fmt == 0 ? 4 : fmt == 1 ? 3 : 2;
    u32 stride = f->stride ? f->stride : 240 * bpp;
    const u8* base = g_mem + f->left;
    for (u32 x = 0; x < W; x++) {
        const u8* col = base + x * stride;
        for (u32 y = 0; y < H; y++) {
            const u8* p = col + (H - 1 - y) * bpp;
            u32 r, g, b;
            u16 h = (u16)(p[0] | (bpp > 1 ? p[1] << 8 : 0));
            switch (fmt) {
            case 0: r = p[3]; g = p[2]; b = p[1]; break;
            case 1: r = p[2]; g = p[1]; b = p[0]; break;
            // LCD framebuffer formats: 2 RGB565, 3 RGB5A1 (swapped before switch-test8, see vram_ops.inc k_screen)
            case 2: r = ((h >> 11) & 31) << 3; g = ((h >> 5) & 63) << 2; b = (h & 31) << 3; break;
            case 3: r = ((h >> 11) & 31) << 3; g = ((h >> 6) & 31) << 3; b = ((h >> 1) & 31) << 3; break;
            default: r = (h >> 12) << 4; g = ((h >> 8) & 15) << 4; b = ((h >> 4) & 15) << 4; break;
            }
            // Rows go in bottom to top: the device uses OriginLowerLeft (the PICA's convention), so
            // deko3d tells the compositor to flip the whole window vertically (HAL_TRANSFORM_FLIP_V,
            // deko3d source/dk_swapchain.cpp). Our 2D-engine blits copy rows in memory order, so
            // the picture has to be stored upside down to come out the right way up.
            out[(flip ? H - 1 - y : y) * W + x] = r | (g << 8) | (b << 16) | 0xFF000000u;
        }
    }
}

void dkr_frame_end(void);
static int g_gpu_render;
static int g_debug;   // sdmc:/switch/albw-nx/debug exists: a test run
static int g_shot_request, g_shots_left = 6;   // pictures of both screens when the pause view first comes up
static unsigned g_hires_shown, g_native_shown, g_hires_held;
// A picture of the whole Switch output (scaler, HUD and all) as tNNN_screen.png: with each automatic
// pair of pictures, and on both sticks pressed in together.
static int g_out_shot;
static char g_out_shot_tag[48];
static char g_run_dir[128];
static DkMemBlock g_out_mem;   // top-screen pictures shown from the scaler's picture, and not
// test16: a picture of the Switch output after a slow frame, then one more (os/hle_hid_gsp.c)
static char g_hitch_next[48];
int msr_hitch_shot(const char* tag) {   // 1: both pictures will be taken
    if (__atomic_load_n(&g_out_shot, __ATOMIC_ACQUIRE) || !g_debug) return 0;
    snprintf(g_out_shot_tag, sizeof g_out_shot_tag, "%s", tag);
    snprintf(g_hitch_next, sizeof g_hitch_next, "%s_next", tag);
    __atomic_store_n(&g_out_shot, 1, __ATOMIC_RELEASE);
    return 1;
}
static u64 g_present_acquire_ns, g_present_fence_ns;   // switch-test5: present() split per report
static u64 g_audio_gap_max_ns;
// ---- test18: the replay ---------------------------------------------------------------------
// On a test run (the debug file), every Switch output frame is also kept at 640x360 in a ring of
// the last 120 (2 seconds at 60). A left stick click saves the ring to replay_NNN.bin in the run's
// folder (tools/replay/albw_replay.py turns it into pictures). The game stops for a few seconds
// while it saves. Up to 10 per run.
#define RP_W 640
#define RP_H 360
#define RP_N 120
#define RP_FRAME (RP_W * RP_H * 4)
static DkMemBlock g_rp_mem, g_rp_img_mem;
static DkImage g_rp_img;
static int g_rp_state;   // 0 not set up yet, 1 recording, -1 off (no debug file, or no memory)
static u32 g_rp_head, g_rp_count, g_rp_saved;
static volatile int g_rp_save;
static struct { u64 t_ns; u32 game_pics, bottom_pics, present_no, cpu_mhz; } g_rp_meta[RP_N];
static u32 g_present_no;
static void rp_setup(void) {
    g_rp_state = -1;
    if (!g_debug) return;
    DkImageLayoutMaker lm;
    DkImageLayout rl;
    dkImageLayoutMakerDefaults(&lm, g_dev);
    lm.flags = DkImageFlags_Usage2DEngine;
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = RP_W;
    lm.dimensions[1] = RP_H;
    dkImageLayoutInitialize(&rl, &lm);
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, g_dev, ((u32)dkImageLayoutGetSize(&rl) + 0xFFFF) & ~0xFFFFu);
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    g_rp_img_mem = dkMemBlockCreate(&mm);
    dkMemBlockMakerDefaults(&mm, g_dev, ((u32)RP_FRAME * RP_N + 0xFFFF) & ~0xFFFFu);
    mm.flags = DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached;
    g_rp_mem = dkMemBlockCreate(&mm);
    if (!g_rp_img_mem || !g_rp_mem) { msr_receipt("replay: no memory for the 2 second ring: off"); return; }
    dkImageInitialize(&g_rp_img, &rl, g_rp_img_mem, 0);
    g_rp_state = 1;
    msr_receipt("replay: recording the last 2 seconds (left stick click saves them)");
}
static void rp_write(void) {   // after the frame's fence: every slot in the ring is finished
    char path[300];
    snprintf(path, sizeof path, "%s/replay_%03u.bin", g_run_dir, ++g_rp_saved);
    u64 t0 = armTicksToNs(armGetSystemTick());
    FILE* f = fopen(path, "wb");
    if (!f) { msr_receipt("replay: could not open %s", path); return; }
    // test19: the graphics thread's records of these pictures, copied now (the ring moves on while
    // the pictures are written)
    unsigned msr_frame_records(u32 first, u32 last, void* out, unsigned cap);
    unsigned msr_frame_record_size(void);
    static u8 recs[400 * 512];
    unsigned rsz = msr_frame_record_size(), rcap = sizeof recs / (rsz ? rsz : 1), nrec = 0;
    {
        u32 f0 = (g_rp_head + RP_N - g_rp_count) % RP_N;
        u32 p0 = g_rp_meta[f0].game_pics, p1 = g_rp_meta[(f0 + g_rp_count - 1) % RP_N].game_pics + 2;
        nrec = msr_frame_records(p0 > 4 ? p0 - 4 : 1, p1, recs, rcap);
    }
    u8* px = (u8*)dkMemBlockGetCpuAddr(g_rp_mem);
    armDCacheFlush(px, (size_t)RP_FRAME * RP_N);
    u32 hdr[6] = {0x4C504552u /* "REPL" */, 2, RP_W, RP_H, g_rp_count, 0 /* rows bottom to top */};
    fwrite(hdr, sizeof hdr, 1, f);
    u32 first = (g_rp_head + RP_N - g_rp_count) % RP_N;
    for (u32 k = 0; k < g_rp_count; k++) {
        u32 i = (first + k) % RP_N;
        fwrite(&g_rp_meta[i], sizeof g_rp_meta[i], 1, f);
        fwrite(px + (size_t)i * RP_FRAME, RP_FRAME, 1, f);
    }
    {   // test19 (version 2): the graphics thread's record of each game picture in those 2 seconds
        u32 fh[3] = {0x43455246u /* "FREC" */, nrec, rsz};
        fwrite(fh, sizeof fh, 1, f);
        fwrite(recs, rsz, nrec, f);
    }
    {   // test20: the game functions called for the first time after the last area change, by picture
        unsigned albw_fn_new(u32 first, u32 last, void* out, unsigned cap) __attribute__((weak));
        static u32 fnew[2 * 8192];
        u32 f0 = (g_rp_head + RP_N - g_rp_count) % RP_N;
        u32 p0 = g_rp_meta[f0].game_pics, p1 = g_rp_meta[(f0 + g_rp_count - 1) % RP_N].game_pics + 4;
        u32 fh[3] = {0x57454E46u /* "FNEW" */, albw_fn_new ? albw_fn_new(p0 > 8 ? p0 - 8 : 0, p1, fnew, 8192) : 0, 8};
        fwrite(fh, sizeof fh, 1, f);
        fwrite(fnew, 8, fh[1], f);
    }
    fclose(f);
    msr_receipt("replay: saved replay_%03u.bin (%u frames, game pictures %u to %u) in %.1f s", g_rp_saved, g_rp_count,
                g_rp_meta[first].game_pics, g_rp_meta[(first + g_rp_count - 1) % RP_N].game_pics,
                (armTicksToNs(armGetSystemTick()) - t0) / 1e9);
}

static void present(void) {
    if (g_gpu_render) dkr_frame_end();
    // only convert the screens when the game showed a new picture on one of them; the menu (open,
    // or just closed) and a layout change redraw the output from the last pictures
    static unsigned seen[2] = {~0u, ~0u};
    static int last_layout = -1, menu_was_open;
    int fresh = !(msr_fb[0].swaps == seen[0] && msr_fb[1].swaps == seen[1]);
    int redraw = g_menu_open || menu_was_open || last_layout != g_set.layout || g_map_view;   // test15: the page's highlight moves without a new picture
    if (!fresh && !redraw) return;
    menu_was_open = g_menu_open;
    last_layout = g_set.layout;
    seen[0] = msr_fb[0].swaps; seen[1] = msr_fb[1].swaps;
    MSR_PERF_BEGIN(PERF_PRESENT);
    u64 led_p0 = armTicksToNs(armGetSystemTick());
    // the GPU renderer converts the screens on the GPU from its copy of VRAM; otherwise (or for a
    // framebuffer outside VRAM) the CPU does it
    DkGpuAddr up = dkMemBlockGetGpuAddr(g_up_mem);
    int done0 = 0, done1 = 0;
    if (fresh && g_gpu_render) {
        int dkr_record_screen(DkCmdBuf cmd, int screen, u32 addr, u32 stride, u32 format, DkGpuAddr out, u32 out_word);
        done0 = dkr_record_screen(g_cmd, 0, msr_fb[0].left, msr_fb[0].stride, msr_fb[0].format, up, 0);
        done1 = dkr_record_screen(g_cmd, 1, msr_fb[1].left, msr_fb[1].stride, msr_fb[1].format, up, 400 * 240);
    }
    if (fresh && !done0) convert_screen(0, g_upload, 1);
    if (fresh && !done1) convert_screen(1, g_upload + 400 * 240, 1);
    u64 pa0 = armTicksToNs(armGetSystemTick());
    mutexLock(&g_qlock);
    swap_make(2 + g_set.buffers);   // the menu setting changed
    int slot = dkQueueAcquireImage(g_queue, g_swap);
    mutexUnlock(&g_qlock);
    g_present_acquire_ns += armTicksToNs(armGetSystemTick()) - pa0;
    DkImageView fbv, sv[2];
    dkImageViewDefaults(&fbv, &g_fb[slot]);
    dkCmdBufBindRenderTarget(g_cmd, &fbv, NULL);
    // the whole output: the scissor is GPU state the game's draws leave behind (test 11's clear
    // missed the corners, and the closed menu stayed there)
    DkScissor fsc = {0, 0, FB_W, FB_H};
    dkCmdBufSetScissors(g_cmd, 0, &fsc, 1);
    dkCmdBufClearColorFloat(g_cmd, 0, DkColorMask_RGBA, 0, 0, 0, 1);
    for (int k = 0; k < 2; k++) {
        dkImageViewDefaults(&sv[k], &g_scr[k]);
        if (!fresh) continue;   // the images still hold the last pictures
        u32 W = k ? 320 : 400;
        DkCopyBuf src = {up + (k ? 400 * 240 * 4 : 0), 0, 0};
        DkImageRect r = {0, 0, 0, W, 240, 1};
        dkCmdBufCopyBufferToImage(g_cmd, &src, &sv[k], &r, 0);
    }
    // the screens where the port menu's layout puts them
    Rect tr, br;
    port_menu_layout(&tr, &br);
    // (the output image is shown upside down under OriginLowerLeft: its row 0 is the bottom of the TV)
    DkImageRect ts = {0, 0, 0, 400, 240, 1}, td = {(u32)tr.x, (u32)(FB_H - tr.y - tr.h), 0, (u32)tr.w, (u32)tr.h, 1};
    DkImageRect bs = {0, 0, 0, 320, 240, 1}, bd = {(u32)br.x, (u32)(FB_H - br.y - br.h), 0, (u32)br.w, (u32)br.h, 1};
    // the resolution scaler: the top screen from the large picture made from the game's render
    // target (dk_pica.c k_hires), while its framebuffer still holds what that picture was made for
    DkImage* hi = 0;
    u32 hw = 0, hh = 0;
    if (tr.w && g_gpu_render) {
        int dkr_hires_top(u32 addr, DkImage** img, u32* w, u32* h);
        // 0.5.1i: the large picture only after 30 screens in a row had one; a run of misses (run009:
        // about every other screen) shows native size until it is steady again, so the 3D scene does
        // not jump between sharp and soft every few frames
        static int streak;
        if (dkr_hires_top(msr_fb[0].left, &hi, &hw, &hh)) {
            if (streak < 30) {
                streak++;
                hi = 0;
                g_hires_held++;
                g_native_shown++;
            } else g_hires_shown++;
        } else {
            streak = 0;
            g_native_shown++;
        }
    }
    if (tr.w && hi) {
        DkImageView hv;
        dkImageViewDefaults(&hv, hi);
        DkImageRect hs = {0, 0, 0, hw, hh, 1};
        dkCmdBufBarrier(g_cmd, DkBarrier_Full, DkInvalidateFlags_Image);   // the renderer's kernel wrote it
        dkCmdBufBlitImage(g_cmd, &hv, &hs, &fbv, &td, DkBlitFlag_FilterLinear, 0);
    } else if (tr.w) dkCmdBufBlitImage(g_cmd, &sv[0], &ts, &fbv, &td, DkBlitFlag_FilterLinear, 0);
    if (br.w) dkCmdBufBlitImage(g_cmd, &sv[1], &bs, &fbv, &bd, DkBlitFlag_FilterLinear, 0);
    // test15 minimap: during play, the bottom screen small in the top right corner (port menu)
    if (g_set.layout == LAYOUT_TOP_ONLY && g_set.minimap && !g_map_view && albw_ui_gameplay()) {
        DkImageRect md = {FB_W - 40 - 8 - 288, FB_H - 8 - 216, 0, 288, 216, 1};   // 0.9x, inside the top screen's right edge
        dkCmdBufBlitImage(g_cmd, &sv[1], &bs, &fbv, &md, DkBlitFlag_FilterLinear, 0);
    }
    // test15 highlight: the selected button of the bottom screen page, a yellow frame.
    // 0.5.1h: with the right stick pointer in use, the pointer instead (a yellow cross, a square in
    // its middle while the finger is down) and a thin frame round the button under it.
    if (br.w && (g_hl.on || g_ptr.on)) {
        DkImageView yv;
        dkImageViewDefaults(&yv, &g_yellow);
        DkImageRect ys = {0, 0, 0, 8, 8, 1};
        int bars[8][4];
        int nb = 0;
        const UiTarget* ft = 0;
        int th = 4;
        if (g_ptr.on) {
            if (g_ptr.hover_on) {
                ft = &g_ptr.hover;
                th = 2;
            }
            int px = br.x + (int)g_ptr.x * br.w / 320;
            int py = br.y + (int)g_ptr.y * br.h / 240;
            int arm = 14, gap = 5, w = 4;
            int bars_c[4][4] = {{px - gap - arm, py - w / 2, arm, w}, {px + gap, py - w / 2, arm, w},
                                {px - w / 2, py - gap - arm, w, arm}, {px - w / 2, py + gap, w, arm}};
            for (int k = 0; k < 4; k++) {
                memcpy(bars[nb], bars_c[k], sizeof bars[nb]);
                nb++;
            }
            if (g_finger) {
                int sq[4] = {px - 4, py - 4, 8, 8};
                memcpy(bars[nb], sq, sizeof sq);
                nb++;
            }
        } else ft = &g_hl.t;
        if (ft) {
            int sx = br.x + ft->x * br.w / 320, sy = br.y + ft->y * br.h / 240;
            int sw = ft->w * br.w / 320, sh = ft->h * br.h / 240;
            int edges[4][4] = {{sx - th, sy - th, sw + 2 * th, th}, {sx - th, sy + sh, sw + 2 * th, th}, {sx - th, sy, th, sh}, {sx + sw, sy, th, sh}};
            for (int k = 0; k < 4 && nb < 8; k++) {
                memcpy(bars[nb], edges[k], sizeof bars[nb]);
                nb++;
            }
        }
        for (int k = 0; k < nb; k++) {
            int x = bars[k][0], y = bars[k][1], w = bars[k][2], h = bars[k][3];
            if (x < 0) { w += x; x = 0; }
            if (y < 0) { h += y; y = 0; }
            if (x + w > FB_W) w = FB_W - x;
            if (y + h > FB_H) h = FB_H - y;
            if (w <= 0 || h <= 0) continue;
            DkImageRect yd = {(u32)x, (u32)(FB_H - y - h), 0, (u32)w, (u32)h, 1};
            dkCmdBufBlitImage(g_cmd, &yv, &ys, &fbv, &yd, 0, 0);
        }
    }
    if (g_set.show_fps) {   // pictures the game showed on the top screen in the last half second or so
        static unsigned long long t0;
        static unsigned s0;
        static int fps10;
        unsigned long long t = msr_now_ns();
        if (!t0) { t0 = t; s0 = msr_fb[0].swaps; }
        if (t - t0 >= 500000000ull) {
            fps10 = (int)((msr_fb[0].swaps - s0) * 10000000000ull / (t - t0));
            if (fps10 > 999) fps10 = 999;
            t0 = t;
            s0 = msr_fb[0].swaps;
        }
        DkImageView fv;
        dkImageViewDefaults(&fv, &g_fps_img);
        const u32* px = port_menu_fps(fps10);
        if (px) {
            u32* dst = (u32*)dkMemBlockGetCpuAddr(g_fps_mem);
            for (u32 y = 0; y < FPS_H; y++) memcpy(dst + y * FPS_W, px + (FPS_H - 1 - y) * FPS_W, FPS_W * 4);
            DkCopyBuf src = {dkMemBlockGetGpuAddr(g_fps_mem), 0, 0};
            DkImageRect r = {0, 0, 0, FPS_W, FPS_H, 1};
            dkCmdBufCopyBufferToImage(g_cmd, &src, &fv, &r, 0);
        }
        DkImageRect fs = {0, 0, 0, FPS_W, FPS_H, 1}, fd = {FB_W - 8 - FPS_W, 8, 0, FPS_W, FPS_H, 1};   // bottom right
        dkCmdBufBlitImage(g_cmd, &fv, &fs, &fbv, &fd, 0, 0);
    }
    {   // 0.5.1x: the test label (the rotation's turn and setup), top left, whatever the frame counter does
        unsigned dkr_rot_label(char* out, size_t n);   // gpu/dk/dk_pica.c
        char lt[64];
        unsigned key = dkr_rot_label(lt, sizeof lt);
        if (key) {
            DkImageView lv;
            dkImageViewDefaults(&lv, &g_lbl_img);
            const u32* px = port_menu_label(lt, key);
            if (px) {   // rows bottom to top, like the frame counter
                u32* dst = (u32*)dkMemBlockGetCpuAddr(g_lbl_mem);
                for (u32 y = 0; y < LBL_H; y++) memcpy(dst + y * LBL_W, px + (LBL_H - 1 - y) * LBL_W, LBL_W * 4);
                DkCopyBuf src = {dkMemBlockGetGpuAddr(g_lbl_mem), 0, 0};
                DkImageRect r = {0, 0, 0, LBL_W, LBL_H, 1};
                dkCmdBufCopyBufferToImage(g_cmd, &src, &lv, &r, 0);
            }
            DkImageRect ls = {0, 0, 0, LBL_W, LBL_H, 1}, ld = {8, FB_H - 8 - LBL_H, 0, LBL_W, LBL_H, 1};   // top left
            dkCmdBufBlitImage(g_cmd, &lv, &ls, &fbv, &ld, 0, 0);
        }
    }
    if (g_menu_open) {
        DkImageView pv;
        dkImageViewDefaults(&pv, &g_panel_img);
        const u32* px = port_menu_panel();
        if (px) {   // rows bottom to top, like the screens (the output is shown upside down)
            u32* dst = (u32*)dkMemBlockGetCpuAddr(g_panel_mem);
            for (u32 y = 0; y < PANEL_H; y++) memcpy(dst + y * PANEL_W, px + (PANEL_H - 1 - y) * PANEL_W, PANEL_W * 4);
            DkCopyBuf src = {dkMemBlockGetGpuAddr(g_panel_mem), 0, 0};
            DkImageRect r = {0, 0, 0, PANEL_W, PANEL_H, 1};
            dkCmdBufCopyBufferToImage(g_cmd, &src, &pv, &r, 0);
        }
        DkImageRect ps = {0, 0, 0, PANEL_W, PANEL_H, 1}, pd = {(FB_W - PANEL_W) / 2, (FB_H - PANEL_H) / 2, 0, PANEL_W, PANEL_H, 1};
        dkCmdBufBlitImage(g_cmd, &pv, &ps, &fbv, &pd, 0, 0);
    }
    if (g_out_shot == 1) {   // the finished output into memory the CPU reads after the wait below
        if (!g_out_mem) {
            DkMemBlockMaker mm;
            dkMemBlockMakerDefaults(&mm, g_dev, (FB_W * FB_H * 4 + 0xFFF) & ~0xFFFu);
            mm.flags = DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached;
            g_out_mem = dkMemBlockCreate(&mm);
        }
        dkCmdBufBarrier(g_cmd, DkBarrier_Full, 0);
        DkCopyBuf ob = {dkMemBlockGetGpuAddr(g_out_mem), 0, 0};
        DkImageRect orr = {0, 0, 0, FB_W, FB_H, 1};
        dkCmdBufCopyImageToBuffer(g_cmd, &fbv, &orr, &ob, 0);
        g_out_shot = 2;
    }
    if (!g_rp_state) rp_setup();
    if (g_rp_state == 1) {   // test18: this frame, smaller, into the replay ring
        DkImageView rv;
        dkImageViewDefaults(&rv, &g_rp_img);
        DkImageRect fs = {0, 0, 0, FB_W, FB_H, 1}, rs = {0, 0, 0, RP_W, RP_H, 1};
        dkCmdBufBarrier(g_cmd, DkBarrier_Full, 0);
        dkCmdBufBlitImage(g_cmd, &fbv, &fs, &rv, &rs, DkBlitFlag_FilterLinear, 0);
        dkCmdBufBarrier(g_cmd, DkBarrier_Full, 0);
        DkCopyBuf rb = {dkMemBlockGetGpuAddr(g_rp_mem) + (u64)g_rp_head * RP_FRAME, 0, 0};
        dkCmdBufCopyImageToBuffer(g_cmd, &rv, &rs, &rb, 0);
        u32 mhz = 0;
        { extern u32 msr_cpu_mhz_now(void) __attribute__((weak)); if (msr_cpu_mhz_now) mhz = msr_cpu_mhz_now(); }
        g_rp_meta[g_rp_head].t_ns = armTicksToNs(armGetSystemTick());
        g_rp_meta[g_rp_head].game_pics = msr_fb[0].swaps;
        g_rp_meta[g_rp_head].bottom_pics = msr_fb[1].swaps;
        g_rp_meta[g_rp_head].present_no = g_present_no;
        g_rp_meta[g_rp_head].cpu_mhz = mhz;
    }
    g_present_no++;
    // Submit and present, then wait for this list alone, outside the queue lock: waiting for the
    // whole queue under the lock made the game thread stop until the GPU was idle (test 6c).
    DkFence done;
    mutexLock(&g_qlock);
    dkQueueSubmitCommands(g_queue, dkCmdBufFinishList(g_cmd));
    dkQueueSignalFence(g_queue, &done, false);
    dkQueuePresentImage(g_queue, g_swap, slot);
    dkQueueFlush(g_queue);
    if (g_gpu_render) { void dkr_present_submitted(void); dkr_present_submitted(); }   // test12: its pictures are queued
    mutexUnlock(&g_qlock);
    u64 pf0 = armTicksToNs(armGetSystemTick());
    dkFenceWait(&done, -1);
    { u64 dw = armTicksToNs(armGetSystemTick()) - pf0; g_present_fence_ns += dw; led_add(LED_PRESENT_WAIT_NS, dw); }
    dkCmdBufClear(g_cmd);
    if (g_rp_state == 1) {   // test18: that ring slot is done
        g_rp_head = (g_rp_head + 1) % RP_N;
        if (g_rp_count < RP_N) g_rp_count++;
        if (g_rp_save) { g_rp_save = 0; if (g_rp_saved < 10) rp_write(); else msr_receipt("replay: 10 saved this run already"); }
    }
    if (g_out_shot == 2) {   // rows bottom to top there (the output is shown upside down)
        // test16: g_out_shot stays 2 until the save and the hand-off below are done, so a hitch
        // request from the game thread cannot rename a picture that is being saved
        const u32* src = (const u32*)dkMemBlockGetCpuAddr(g_out_mem);
        armDCacheFlush((void*)src, FB_W * FB_H * 4);
        u8* rgb = malloc(FB_W * FB_H * 3);
        if (rgb) {
            for (u32 y = 0; y < FB_H; y++)
                for (u32 x = 0; x < FB_W; x++) {
                    u32 c = src[(FB_H - 1 - y) * FB_W + x];
                    u8* o = rgb + (y * FB_W + x) * 3;
                    o[0] = c & 0xFF; o[1] = (c >> 8) & 0xFF; o[2] = (c >> 16) & 0xFF;
                }
            char path[300];
            snprintf(path, sizeof path, "%s/%s_screen.png", g_run_dir, g_out_shot_tag);
            int msr_write_png(const char* path, const u8* rgb, u32 w, u32 h);
            msr_write_png(path, rgb, FB_W, FB_H);
            free(rgb);
            msr_receipt("  picture of the Switch output saved: %s_screen.png", g_out_shot_tag);
        }
        if (g_hitch_next[0]) {   // test16: and the screen after it
            snprintf(g_out_shot_tag, sizeof g_out_shot_tag, "%s", g_hitch_next);
            g_hitch_next[0] = 0;
            __atomic_store_n(&g_out_shot, 1, __ATOMIC_RELEASE);
        } else __atomic_store_n(&g_out_shot, 0, __ATOMIC_RELEASE);
    }
    MSR_PERF_END(PERF_PRESENT);
    led_add(LED_PRESENT_NS, armTicksToNs(armGetSystemTick()) - led_p0);
}

// ---- audio: the DSP's 32728 Hz mix, resampled to 48 kHz -----------------------------------------

#define AUD_SAMPLES 1440   // 30 ms per buffer
#define RING (32768 * 2)
static AudioOutBuffer g_abuf[3];
static s16* g_adata[3];

// g_audio_gap_max_ns (above present): the longest time between two audio buffer refills per report
static void* audio_thread(void* arg) {
    (void)arg;
    msr_thread_to_core(2);
    msr_thread_prio(0x2A, "audio");
    u32 size = (AUD_SAMPLES * 4 + 0xFFF) & ~0xFFFu;
    for (int k = 0; k < 3; k++) {
        g_adata[k] = (s16*)memalign(0x1000, size);
        memset(g_adata[k], 0, size);
        g_abuf[k].buffer = g_adata[k];
        g_abuf[k].buffer_size = size;
        g_abuf[k].data_size = AUD_SAMPLES * 4;
        g_abuf[k].data_offset = 0;
        audoutAppendAudioOutBuffer(&g_abuf[k]);
    }
    stretch_reset();
    for (;;) {
        AudioOutBuffer* done = 0;
        u32 n = 0;
        audoutWaitPlayFinish(&done, &n, UINT64_MAX);
        {
            static u64 last;
            u64 now = armTicksToNs(armGetSystemTick());
            if (last && now - last > g_audio_gap_max_ns) g_audio_gap_max_ns = now - last;
            if (last && now - last > 45000000ull) led_add(LED_AUDIO_LATE, 1);   // a buffer refilled later than 1.5 buffers
            last = now;
        }
        if (!done) continue;
        // stretched to the game's speed (no crackle in slowdowns), then resampled to 48 kHz
        stretch_fill((s16*)done->buffer, AUD_SAMPLES, 48000.0, msr_audio_ring, RING, msr_audio_write);
        audoutAppendAudioOutBuffer(done);
    }
    return 0;
}

// ---- input ------------------------------------------------------------------------------------------

static PadState g_pad;
static char g_run_dir[128];
// The shader pack, built into msr.nro by tools/switch/nxbuild.sh when the build has one.
extern const u8 msr_pack_data[] __attribute__((weak));
extern const u8 msr_pack_end[] __attribute__((weak));
// The fragment configurations the pack was made from (fs.bin), for the start-up self-test.
extern const u8 msr_fsrec_data[] __attribute__((weak));
extern const u8 msr_fsrec_end[] __attribute__((weak));

int msr_write_png(const char* path, const u8* rgb, u32 w, u32 h);
static u32 g_shot_buf[400 * 240];
static u8 g_shot_rgb[400 * 240 * 3];
static void convert_screen(int screen, u32* out, int flip);
// Both screens as the game drew them, straight from its framebuffers.
static void save_shots(const char* tag) {
    for (int sc = 0; sc < 2; sc++) {
        u32 W = sc ? 320 : 400;
        if (g_gpu_render) {   // what present() last put up (rows bottom to top there)
            const u32* src = g_upload + (sc ? 400 * 240 : 0);
            for (u32 y = 0; y < 240; y++) memcpy(g_shot_buf + y * W, src + (239 - y) * W, W * 4);
        } else convert_screen(sc, g_shot_buf, 0);
        for (u32 i = 0; i < W * 240; i++) {
            g_shot_rgb[i * 3] = g_shot_buf[i] & 0xFF;
            g_shot_rgb[i * 3 + 1] = (g_shot_buf[i] >> 8) & 0xFF;
            g_shot_rgb[i * 3 + 2] = (g_shot_buf[i] >> 16) & 0xFF;
        }
        char path[300];
        snprintf(path, sizeof path, "%s/%s_%s.png", g_run_dir, tag, sc ? "bottom" : "top");
        msr_write_png(path, g_shot_rgb, W, 240);
    }
    msr_receipt("  pictures saved: %s_top.png, %s_bottom.png", tag, tag);
    snprintf(g_out_shot_tag, sizeof g_out_shot_tag, "%s", tag);
    g_out_shot = 1;   // and the output, at the next present
}

// Clock speeds as the system has them now (sys-clk changes included).
static void clocks(u32* cpu, u32* gpu, u32* mem) {
    *cpu = *gpu = *mem = 0;
    if (hosversionAtLeast(8, 0, 0)) {
        static int ok = -1;
        if (ok < 0) ok = R_SUCCEEDED(clkrstInitialize());
        if (!ok) return;
        PcvModuleId ids[3] = {PcvModuleId_CpuBus, PcvModuleId_GPU, PcvModuleId_EMC};
        u32* outs[3] = {cpu, gpu, mem};
        for (int k = 0; k < 3; k++) {
            ClkrstSession s;
            if (R_SUCCEEDED(clkrstOpenSession(&s, ids[k], 3))) {
                clkrstGetClockRate(&s, outs[k]);
                clkrstCloseSession(&s);
            }
        }
    } else {
        static int ok = -1;
        if (ok < 0) ok = R_SUCCEEDED(pcvInitialize());
        if (!ok) return;
        pcvGetClockRate(PcvModule_CpuBus, cpu);
        pcvGetClockRate(PcvModule_GPU, gpu);
        pcvGetClockRate(PcvModule_EMC, mem);
    }
}
static unsigned long long g_start_ns;

// test15: the 3DS software keyboard (the game's Rename and new file names, os/hle_apt.c) as the
// Switch's own keyboard. Returns the text's length in UTF-16 units, or -1 when cancelled.
int msr_keyboard(const u16* hint, const u16* initial, int max_len, u16* out, int cap) {
    SwkbdConfig kbd;
    if (R_FAILED(swkbdCreate(&kbd, 0))) return -1;
    swkbdConfigMakePresetDefault(&kbd);
    char h8[200] = {0}, i8[600] = {0}, o8[600] = {0};
    int hn = 0, in = 0;
    while (hn < 64 && hint[hn]) hn++;
    while (in < 255 && initial[in]) in++;
    utf16_to_utf8((u8*)h8, hint, sizeof h8 - 1);
    utf16_to_utf8((u8*)i8, initial, sizeof i8 - 1);
    if (h8[0]) swkbdConfigSetGuideText(&kbd, h8);
    if (i8[0]) swkbdConfigSetInitialText(&kbd, i8);
    swkbdConfigSetStringLenMax(&kbd, max_len > 0 && max_len < 255 ? max_len : 16);
    Result rc = swkbdShow(&kbd, o8, sizeof o8);
    swkbdClose(&kbd);
    if (R_FAILED(rc)) return -1;
    ssize_t n = utf8_to_utf16(out, (const u8*)o8, cap);
    return n < 0 ? -1 : (int)(n > cap ? cap : n);
}

// test15: the bottom screen page (single screen, during play). The stick or D-pad moves a highlight
// between the buttons the game shows there (switch/albw_ui.c reads them from the game's layouts), A
// taps the highlighted one as a finger would, B goes to the game as its B. Touch works as always.
// While the page is up the stick, D-pad and A do not reach the game.
// 0.5.1c: A is a finger held on the highlighted button for as long as A is held (6 frames at
// least, as the old tap), and moving the highlight while A is held slides the finger to the new
// button, so the game's drags (an item onto the Y slot) work without touching the screen.
static int g_finger;          // the finger is down
static int g_finger_ptr;      // 0.5.1h: it went down at the right stick pointer (it follows the pointer)
static int g_finger_held;     // A is still held
static int g_finger_frames;   // frames since it went down
static float g_finger_x, g_finger_y;
// Returns the 3DS button bits the page keeps from the game (applied before they reach it).
static u32 page_input(u64 held) {
    static u64 prev;
    static int was_open;
    u64 down = held & ~prev;
    prev = held;
    if (!g_map_view || g_menu_open || g_set.layout != LAYOUT_TOP_ONLY) {
        g_hl.on = 0;
        g_ptr.on = 0;
        g_finger = 0;
        g_finger_held = 0;
        was_open = 0;
        return 0;
    }
    UiTarget t[64];
    int n = albw_ui_targets(t, 64);
    // keep the highlight on the same button when the set changes (nearest centre), else the first
    if (n == 0) g_hl.on = 0;
    else {
        int best = 0, bd = 1 << 30;
        int cx = g_hl.on ? g_hl.t.x + g_hl.t.w / 2 : 160, cy = g_hl.on ? g_hl.t.y + g_hl.t.h / 2 : 0;
        for (int k = 0; k < n; k++) {
            int dx = t[k].x + t[k].w / 2 - cx, dy = t[k].y + t[k].h / 2 - cy, d = dx * dx + dy * dy;
            if (d < bd) { bd = d; best = k; }
        }
        g_hl.t = t[best];
        g_hl.on = 1;
    }
    // stick or D-pad: the nearest button that way (along counts once, across three times)
    HidAnalogStickState s = padGetStickPos(&g_pad, 0);
    static int stick_dir;
    int sd = s.x > 20000 ? 1 : s.x < -20000 ? 2 : s.y > 20000 ? 3 : s.y < -20000 ? 4 : 0;
    if (!was_open) { stick_dir = sd; was_open = 1; }   // a stick already held as the page opens does not move it
    int dir = (down & HidNpadButton_Right) ? 1 : (down & HidNpadButton_Left) ? 2 : (down & HidNpadButton_Up) ? 3 : (down & HidNpadButton_Down) ? 4 : 0;
    if (!dir && sd && sd != stick_dir) dir = sd;
    stick_dir = sd;
    {   // 0.5.1h: the right stick pointer
        HidAnalogStickState r = padGetStickPos(&g_pad, 1);
        float fx = (float)r.x;
        float fy = (float)r.y;
        float mag = sqrtf(fx * fx + fy * fy);
        const float dz = 5000.0f;
        if (mag > dz) {
            if (!g_ptr.on) {
                g_ptr.on = 1;
                g_ptr.x = g_hl.on ? (float)(g_hl.t.x + g_hl.t.w / 2) : 160.0f;
                g_ptr.y = g_hl.on ? (float)(g_hl.t.y + g_hl.t.h / 2) : 120.0f;
                static int logged;
                if (logged < 50) {
                    logged++;
                    msr_receipt("ui: pointer on (right stick) at %d,%d", (int)g_ptr.x, (int)g_ptr.y);
                }
            }
            float v = (mag - dz) / (32767.0f - dz);
            if (v > 1) v = 1;
            float speed = 0.5f + 6.5f * v * v;   // pixels of the bottom screen per frame
            g_ptr.x += fx / mag * speed;
            g_ptr.y -= fy / mag * speed;   // stick up is +y, screen y grows downward
            if (g_ptr.x < 0) g_ptr.x = 0;
            if (g_ptr.x > 319) g_ptr.x = 319;
            if (g_ptr.y < 0) g_ptr.y = 0;
            if (g_ptr.y > 239) g_ptr.y = 239;
        }
        if (dir && g_ptr.on && !g_finger) {   // the D-pad or left stick: back to the highlight
            g_ptr.on = 0;
            if (n) {   // on the button nearest the pointer, so the move starts from there
                int best = 0, bd = 1 << 30;
                for (int k = 0; k < n; k++) {
                    int dx = t[k].x + t[k].w / 2 - (int)g_ptr.x, dy = t[k].y + t[k].h / 2 - (int)g_ptr.y, d = dx * dx + dy * dy;
                    if (d < bd) { bd = d; best = k; }
                }
                g_hl.t = t[best];
                g_hl.on = 1;
            }
            dir = 0;
        }
        g_ptr.hover_on = 0;
        if (g_ptr.on) {   // the smallest button under the pointer
            int ba = 1 << 30;
            for (int k = 0; k < n; k++) {
                int px = (int)g_ptr.x, py = (int)g_ptr.y;
                if (px >= t[k].x && px < t[k].x + t[k].w && py >= t[k].y && py < t[k].y + t[k].h && t[k].w * t[k].h < ba) {
                    ba = t[k].w * t[k].h;
                    g_ptr.hover = t[k];
                    g_ptr.hover_on = 1;
                }
            }
        }
    }
    if (g_ptr.on) dir = 0;   // the left stick or D-pad held during a drag does not move the highlight
    if (dir && g_hl.on) {
        int cx = g_hl.t.x + g_hl.t.w / 2, cy = g_hl.t.y + g_hl.t.h / 2, best = -1, bs = 1 << 30;
        for (int k = 0; k < n; k++) {
            int dx = t[k].x + t[k].w / 2 - cx, dy = t[k].y + t[k].h / 2 - cy;
            int along = dir == 1 ? dx : dir == 2 ? -dx : dir == 3 ? -dy : dy;   // screen y grows downward
            int across = dir <= 2 ? (dy < 0 ? -dy : dy) : (dx < 0 ? -dx : dx);
            if (along <= 4) continue;
            int sc = along + 3 * across;
            if (sc < bs) { bs = sc; best = k; }
        }
        if (best >= 0) g_hl.t = t[best];
        static int logged;   // 0.5.1e: each move, so a run shows what the D-pad and stick did
        if (logged < 300) {
            logged++;
            static const char* k_dir[] = {"", "right", "left", "up", "down"};
            if (best >= 0) msr_receipt("ui: highlight %s to %s %s at %d,%d", k_dir[dir], g_hl.t.layout, g_hl.t.pane, g_hl.t.x, g_hl.t.y);
            else msr_receipt("ui: highlight %s: no button that way (on %s %s at %d,%d, %d buttons)", k_dir[dir], g_hl.t.layout, g_hl.t.pane, g_hl.t.x, g_hl.t.y, n);
        }
    }
    const u64 ptr_btns = HidNpadButton_ZL | HidNpadButton_ZR;
    if ((down & ptr_btns) && g_ptr.on && !g_finger) {   // 0.5.1h: at the pointer, ZL or ZR
        g_finger = 1;
        g_finger_ptr = 1;
        g_finger_frames = 0;
        g_finger_x = g_ptr.x;
        g_finger_y = g_ptr.y;
        static int logged;
        if (logged < 100) {
            logged++;
            msr_receipt("ui: finger down (%s) at the pointer %d,%d, on %s %s", (down & HidNpadButton_ZL) ? "ZL" : "ZR", (int)g_ptr.x, (int)g_ptr.y,
                        g_ptr.hover_on ? g_ptr.hover.layout : "no button", g_ptr.hover_on ? g_ptr.hover.pane : "");
        }
    }
    if ((down & HidNpadButton_A) && g_hl.on && !g_ptr.on && !g_finger) {
        g_finger = 1;
        g_finger_ptr = 0;
        g_finger_frames = 0;
        g_finger_x = (float)(g_hl.t.x + g_hl.t.w / 2);
        g_finger_y = (float)(g_hl.t.y + g_hl.t.h / 2);
        static int logged;
        if (logged < 100) {
            logged++;
            msr_receipt("ui: finger down (A) on %s %s at %d,%d", g_hl.t.layout, g_hl.t.pane, g_hl.t.x + g_hl.t.w / 2, g_hl.t.y + g_hl.t.h / 2);
        }
    }
    g_finger_held = g_finger_ptr ? (held & ptr_btns) != 0 : (held & HidNpadButton_A) != 0;
    // the stick, D-pad and A stay with the page (B and the rest go to the game)
    // 0.5.1h: A stays with the page for the highlight only; with the pointer in use it is the game's
    return 0xF0u | (((g_hl.on && !g_ptr.on) || (g_finger && !g_finger_ptr)) ? 1u : 0u);
}
// The A tap: a finger on the highlighted button's centre for a few frames (after the real touch).
// 0.5.1c: the finger follows the highlight 12 pixels a frame (a drag the game can follow).
static void page_touch(void) {
    if (!g_finger) return;
    if (!g_finger_held && g_finger_frames >= 6) {
        g_finger = 0;
        static int logged;
        if (logged < 100) {
            logged++;
            msr_receipt("ui: finger up at %d,%d after %d frames", (int)g_finger_x, (int)g_finger_y, g_finger_frames);
        }
        return;
    }
    g_finger_frames++;
    float tx = g_finger_ptr ? g_ptr.x : (float)(g_hl.t.x + g_hl.t.w / 2);
    float ty = g_finger_ptr ? g_ptr.y : (float)(g_hl.t.y + g_hl.t.h / 2);
    float dx = tx - g_finger_x;
    float dy = ty - g_finger_y;
    if (dx > 12) dx = 12;
    if (dx < -12) dx = -12;
    if (dy > 12) dy = 12;
    if (dy < -12) dy = -12;
    g_finger_x += dx;
    g_finger_y += dy;
    msr_touch_x = (u16)g_finger_x;
    msr_touch_y = (u16)g_finger_y;
    msr_touch_down = 1;
}

static void input_poll(void) {
    padUpdate(&g_pad);
    u64 k = padGetButtons(&g_pad);
    u32 b = port_menu_input(k);   // the port menu's button mapping (0 while the menu is open)
    // ZL + ZR + minus held for a second: capture the next frame for the reference renderer
    {
        static unsigned long long held_since;
        static int fired;
        u64 combo = HidNpadButton_ZL | HidNpadButton_ZR | HidNpadButton_Minus;
        if ((k & combo) == combo) {
            unsigned long long t = msr_now_ns();
            if (!held_since) held_since = t;
            if (!fired && t - held_since >= 1000000000ull) {   // a second by the clock (test 7 counted loops)
                fired = 1;
                static int nth;
                char path[300];
                snprintf(path, sizeof path, "%s/capture%d.bin", g_run_dir, ++nth);
                void msr_capture_request(const char* path);
                msr_capture_request(path);
                msr_receipt("input: frame capture requested (%s)", path);
            }
        } else { held_since = 0; fired = 0; }
    }
    // the first presses go to the receipt, to check that the game is being told about them.
    // 0.5.1e: compared with the last raw value (it was compared with the value after the page took
    // its buttons, so a D-pad held on the page logged every frame and run006 used all 60 in 3 s),
    // and 300 of them; "(page)" marks ones the page kept from the game.
    static u32 last_raw;
    static unsigned logged;
    u32 keep = page_input(padGetButtons(&g_pad));   // test15: the page's own buttons, kept from the game
    if (b != last_raw && logged < 300) {
        logged++;
        msr_receipt("input: buttons %03X at %.1f s (game has shown %u top-screen pictures)%s", b,
                    (msr_now_ns() - g_start_ns) / 1e9, msr_fb[0].swaps, (b & keep) ? " (page)" : "");
    }
    last_raw = b;
    b &= ~keep;
    msr_buttons = b;
    HidAnalogStickState s = padGetStickPos(&g_pad, 0);
    int stick_off = g_menu_open || keep;
    msr_circle_x = stick_off ? 0 : (s16)(s.x * 156 / 32767);
    msr_circle_y = stick_off ? 0 : (s16)(s.y * 156 / 32767);
    // touch screen (handheld): wherever the layout puts the bottom screen
    HidTouchScreenState ts = {0};
    msr_touch_down = 0;
    Rect tr, br;
    port_menu_layout(&tr, &br);
    if (!g_menu_open && br.w && hidGetTouchScreenStates(&ts, 1) && ts.count > 0) {
        int x = ((int)ts.touches[0].x - br.x) * 320 / br.w, y = ((int)ts.touches[0].y - br.y) * 240 / br.h;
        if ((int)ts.touches[0].x >= br.x && (int)ts.touches[0].y >= br.y && x < 320 && y < 240) {
            msr_touch_down = 1; msr_touch_x = (u16)x; msr_touch_y = (u16)y;
        }
    }
    {   // test18: the left stick clicked alone (let go without the right one pressed at any point,
        // and not set as a 3DS button in the menu): save the replay (the last 2 seconds)
        static int down, spoiled;
        u64 held = padGetButtons(&g_pad);
        int l = !!(held & HidNpadButton_StickL);
        if (l) { if (!down) spoiled = 0; if (held & HidNpadButton_StickR) spoiled = 1; }
        int port_menu_bound(u64 b);
        if (!l && down && !spoiled && !port_menu_bound(HidNpadButton_StickL) && g_rp_state == 1 && !g_rp_save) {
            g_rp_save = 1;
            msr_receipt("replay: left stick clicked at %.1f s", (msr_now_ns() - g_start_ns) / 1e9);
        }
        down = l;
    }
    {   // both sticks pressed in: a picture of the Switch output now
        static int was;
        u64 held = padGetButtons(&g_pad);
        int both = (held & HidNpadButton_StickL) && (held & HidNpadButton_StickR);
        if (both && !was && !g_out_shot) {
            snprintf(g_out_shot_tag, sizeof g_out_shot_tag, "p%03d", (int)((msr_now_ns() - g_start_ns) / 1000000000ull));
            g_out_shot = 1;
            if (g_set.scale && g_debug) {   // and the renderer's own images on the way (dk_pica.c dump_all)
                char pre[200];
                snprintf(pre, sizeof pre, "%s/%s", g_run_dir, g_out_shot_tag);
                void dkr_request_dump(const char* prefix);
                dkr_request_dump(pre);
            }
        }
        was = both;
    }
    page_touch();
}

// ---- main -------------------------------------------------------------------------------------------

int main(int argc, char** argv) {
    (void)argc; (void)argv;
    appletLockExit();
    mkdir(DIR, 0777);
    struct stat st;
    msr_full_log = stat(DIR "/fulllog", &st) == 0;   // create this file to get the detailed msr.log
    g_debug = stat(DIR "/debug", &st) == 0;          // create this file for test runs: pictures every 30 s, renderer dumps
    // every launch gets its own folder for the receipt, pictures and anything else it writes
    mkdir(DIR "/switchlogs", 0777);
    // The next number after the highest one there (0.5.0 took the lowest free number, and its own
    // clean-up of old runs freed low numbers, so new runs hid among old ones), then the runs ten or
    // more numbers back are removed.
    int top = 0;
    {
        DirHandle* d = opendir(DIR "/switchlogs");
        if (d) {
            struct dirent* e;
            while ((e = readdir(d))) {
                int k;
                if (sscanf(e->d_name, "run%d", &k) == 1 && k > top) top = k;
            }
            closedir(d);
        }
    }
    int n = top + 1 > 999 ? 1 : top + 1;
    snprintf(g_run_dir, sizeof g_run_dir, DIR "/switchlogs/run%03d", n);
    mkdir(g_run_dir, 0777);
    albw_ui_set_dir(g_run_dir);   // 0.5.1d: the page's pane dumps (albw_ui.c)
    {
        void dkr_set_run_dir(const char* dir);   // gpu/dk/dk_pica.c
        dkr_set_run_dir(g_run_dir);   // 0.5.1j: the capture and trace files
    }
    if (!g_debug) {   // keep the last thirty runs
        DirHandle* d = opendir(DIR "/switchlogs");
        char old[160], f[300];
        int gone[64], ng = 0;
        if (d) {
            struct dirent* e;
            while ((e = readdir(d)) && ng < 64) {
                int k;
                if (sscanf(e->d_name, "run%d", &k) == 1 && k <= n - 30) gone[ng++] = k;
            }
            closedir(d);
        }
        for (int g = 0; g < ng; g++) {
            snprintf(old, sizeof old, DIR "/switchlogs/run%03d", gone[g]);
            DirHandle* r = opendir(old);
            if (!r) continue;
            struct dirent* e;
            while ((e = readdir(r))) {
                if (e->d_name[0] == '.') continue;
                snprintf(f, sizeof f, "%s/%s", old, e->d_name);
                remove(f);
            }
            closedir(r);
            rmdir(old);
        }
    }
    msr_log_open(g_run_dir);
    msr_log_buffered = 1;   // the main loop writes the logs out; the game's threads never wait on the SD card
    int cpu_render = stat(DIR "/cpurender", &st) == 0;   // create this file to draw with the CPU reference renderer
    msr_receipt("albw-nx " MSR_VERSION " (%s)", cpu_render ? "CPU reference renderer" : "deko3d PICA renderer");
    snprintf(msr_save_dir, sizeof msr_save_dir, DIR "/save");
    sched_realtime = 1;
    { extern size_t sched_thread_stack; sched_thread_stack = 4u << 20; }
    msr_time_limit_ns = ~0ull;
    msr_svc_limit = ~0u;

    port_menu_init(DIR "/settings.ini");
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);
    hidInitializeTouchScreen();
    mutexInit(&g_qlock);
    display_init();
    if (!cpu_render) {
        dkr_init(g_dev, g_queue, &g_qlock);
        void dkr_texpack_load(const char* dir, int scale);
        dkr_texpack_load(DIR "/textures", g_set.hdtex_scale);   // HD texture packs in Citra's format (gpu/dk/texpack.c)
        void dkr_load_pack(const u8* data, size_t size, const char* new_path, const char* fs_new_path);
        char vs_new[300], fs_new[300];
        snprintf(vs_new, sizeof vs_new, "%s/vs_new.bin", g_run_dir);
        snprintf(fs_new, sizeof fs_new, "%s/fs_new.bin", g_run_dir);
        dkr_load_pack(msr_pack_data, msr_pack_data ? (size_t)(msr_pack_end - msr_pack_data) : 0, vs_new, fs_new);
        void dkr_compiler_init(const char* cache_dir);
        dkr_compiler_init(DIR "/shadercache11");   // test11: a fresh folder, so no older (slower) compiles are reused
        void dkr_set_fsrec(const u8* rec, size_t size);
        dkr_set_fsrec(msr_fsrec_data, msr_fsrec_data ? (size_t)(msr_fsrec_end - msr_fsrec_data) : 0);
        void dkr_selftest(const u8* rec, size_t size, const char* png_path);
        char st_png[300];
        snprintf(st_png, sizeof st_png, "%s/selftest.png", g_run_dir);
        dkr_selftest(msr_fsrec_data, msr_fsrec_data ? (size_t)(msr_fsrec_end - msr_fsrec_data) : 0, st_png);
        void dkr_scaler_selftest(void);
        dkr_scaler_selftest();
        g_gpu_render = 1;
    }
    if (R_SUCCEEDED(audoutInitialize()) && R_SUCCEEDED(audoutStartAudioOut())) {
        pthread_t at;
        pthread_create(&at, 0, audio_thread, 0);
    } else msr_receipt("audio: audout did not start");

    g_main_cpu = msr_boot(DIR);
    if (!g_main_cpu) {
        // switch-test8: say so instead of dropping back to the home menu without a word
        ErrorApplicationConfig ec;
        errorApplicationCreate(&ec, "albw-nx could not start. Please launch it again.",
                               "albw-nx could not start (the details are in switchlogs, receipt.txt). Launching it again usually works.");
        errorApplicationShow(&ec);
        msr_log_close();
        appletUnlockExit();
        return 1;
    }
    // msr_boot took the baton for the main guest thread on this host thread; the game runs on its
    // own thread with a large stack, so hand the baton over by running it there.
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 16u << 20);
    pthread_t gt;
    void sched_handoff_main(void);
    sched_handoff_main();
    pthread_create(&gt, &at, game_main, 0);

    g_start_ns = msr_now_ns();
    unsigned long long next_report = g_start_ns + 5000000000ull;
    unsigned last_swaps = 0;
    int reports = 0;
    unsigned long long shot_at = g_debug ? g_start_ns + 5000000000ull : 0;
    void dkr_force_general(int vs, int fs);
    if (g_gpu_render) dkr_force_general(0, 0);   // the shader pack, with the general shaders only for misses
    msr_thread_to_core(2);
    msr_thread_prio(0x2C, "screens and input (main)");
    unsigned long long next_pump = 0;
    while (appletMainLoop()) {
        input_poll();
        present();
        unsigned long long now = msr_now_ns();
        if (now >= next_pump) { msr_log_pump(); next_pump = now + 1000000000ull; }
        if (now >= next_report) {
            // the speed meter: the real 3DS shows up to 60 pictures a second on the top screen
            double secs = (now - next_report + 5000000000ull) / 1e9;
            unsigned sw = msr_fb[0].swaps;
            u32 ccpu, cgpu, cmem;
            clocks(&ccpu, &cgpu, &cmem);
            msr_receipt("speed at %.0f s: %.1f top-screen pictures per second; clocks CPU %u MHz, GPU %u MHz, memory %u MHz",
                        (now - g_start_ns) / 1e9, (sw - last_swaps) / secs, ccpu / 1000000, cgpu / 1000000,
                        cmem / 1000000);
            msr_perf_report(secs);
            port_menu_clocks_refresh();
            if (g_gpu_render) {
                void dkr_vs_stats(unsigned* hits, unsigned* misses);
                unsigned h, m;
                dkr_vs_stats(&h, &m);
                msr_receipt("  vertex shaders: %u draws translated, %u on the interpreter", h, m);
                void dkr_fs_stats(unsigned* hits, unsigned* misses, unsigned* waits);
                unsigned wt;
                dkr_fs_stats(&h, &m, &wt);
                unsigned dkr_fs_near_stat(void);
                unsigned nr = dkr_fs_near_stat();
                msr_receipt("  fragment shaders: %u draws specialized, %u on the general one, %u on a close match and %u on the general one while compiling", h, m, nr, wt);
                unsigned fs_draws = h + m + wt + nr; (void)fs_draws;
                void dkr_compile_stats(unsigned* compiled, unsigned* avg_ms, unsigned* max_ms, unsigned* pending);
                unsigned cc, ca, cm, cp;
                dkr_compile_stats(&cc, &ca, &cm, &cp);
                if (cc || cp) msr_receipt("  compiled on the Switch so far: %u (%u ms each on average, longest %u ms), %u in progress", cc, ca, cm, cp);
                void dkr_gpu_times(unsigned* draw_ms, unsigned* vram_ms, unsigned* other_ms);
                unsigned gd, gv, go;
                dkr_gpu_times(&gd, &gv, &go);
                msr_receipt("  GPU time: draws %u ms, VRAM work %u ms, elsewhere or idle %u ms", gd, gv, go);
                {
                    void dkr_target_report(void);   // 0.5.1j: draw time by render target
                    dkr_target_report();
                }
                {   // switch-test6: the per-draw cost and what the two draw switches saved
                    void dkr_draw_stats(unsigned* desc_written, unsigned* push_skipped, unsigned* bind_skipped);
                    unsigned dw, ps, bsk;
                    dkr_draw_stats(&dw, &ps, &bsk);
                    extern int g_gpu_test_mode;
                    unsigned dkr_draw_total(void);
                    int dkr_desc_shared_now(void);   // 0.5.1j: A/B and the trace change the bindings for a while
                    unsigned dn = dkr_draw_total();   // test14: every draw recorded (fragment shader lookups skip kept translations)
                    msr_receipt("  per draw: %.1f us of GPU time over %u draws (texture bindings %s, state uploads %s, GPU test %s); %u descriptors written, %u uniform uploads and %u state binds skipped",
                                dn ? gd * 1000.0 / dn : 0.0, dn, dkr_desc_shared_now() ? "shared" : "per draw",
                                g_set.state_every ? "every draw" : "on change",
                                g_gpu_test_mode == 1 ? "skip draws" : g_gpu_test_mode == 2 ? "flat pixels" : g_gpu_test_mode == 6 ? "no upload waits" : g_gpu_test_mode >= 7 ? "a Shared test" : "off", dw, ps, bsk);
                    unsigned dkr_tex_wait_stat(void);
                    {
                        unsigned dkr_upload_wait_stat(void);   // 0.5.1l
                        unsigned dkr_shared_test_stat(void);   // 0.5.1m
                        unsigned dkr_clear_wait_stat(void);    // 0.5.1n
                        unsigned tw = dkr_tex_wait_stat();
                        unsigned uw = dkr_upload_wait_stat();
                        unsigned cw = dkr_clear_wait_stat();
                        msr_receipt("  shared bindings: %u waits for a texture or render target write before a draw; %u waits before an image was written over; %u waits before a clear; %u draws under a Shared test",
                                    tw, uw, cw, dkr_shared_test_stat());
                        void dkr_hz_report(void);   // 0.5.1o
                        dkr_hz_report();
                    }
                    {
                        void dkr_kept_stats(unsigned out[4]);
                        unsigned ks[4];
                        dkr_kept_stats(ks);
                        msr_receipt("  kept draw states bound again: %u found a texture changed, %u followed a VRAM job, %u found new pixel shader values; %u waited for an image write",
                                    ks[0], ks[1], ks[2], ks[3]);
                        void dkr_reuse_stats(unsigned out[4]);
                        unsigned rs[4];
                        dkr_reuse_stats(rs);
                        if (rs[1] | rs[2] | rs[3])
                            msr_receipt("  reuse test: kept-state draws changed by test 1 (no kept values) %u, 2 (textures bound again) %u, 3 (state looked up again) %u", rs[1], rs[2], rs[3]);
                        void dkr_set_stats(unsigned* wraps, unsigned* waits);
                        unsigned dw, dwt;
                        dkr_set_stats(&dw, &dwt);
                        msr_receipt("  shared set: moved to the next part of its slots %u times, %u of them waited over 1 ms", dw, dwt);
                        void msr_fs_big_stats(unsigned* reads, unsigned* kb, unsigned* ms);
                        unsigned br, bkb, bms;
                        msr_fs_big_stats(&br, &bkb, &bms);
                        if (br) msr_receipt("  large file reads (unbuffered): %u, %u KB in %u ms", br, bkb, bms);
                    }
                }
                {   // switch-test5: where waits went
                    u64 dkr_qlock_stat(void);
                    void dkr_pace_stats(u64* total_ns, u64* max_ns);
                    void dkr_queue_stats(u64* max_ms, u64* avg_ms);
                    u64 ql = dkr_qlock_stat(), pt, pm, qm, qa;
                    dkr_pace_stats(&pt, &pm);
                    dkr_queue_stats(&qm, &qa);
                    msr_receipt("  waits: present acquire %llu ms, present GPU wait %llu ms; graphics thread longest queue-lock wait %llu ms; pacing waited %llu ms (longest %llu ms); audio longest gap %llu ms; compile request to ready %llu ms on average, longest %llu ms",
                                (unsigned long long)(g_present_acquire_ns / 1000000), (unsigned long long)(g_present_fence_ns / 1000000),
                                (unsigned long long)(ql / 1000000), (unsigned long long)(pt / 1000000), (unsigned long long)(pm / 1000000),
                                (unsigned long long)(g_audio_gap_max_ns / 1000000), (unsigned long long)qa, (unsigned long long)qm);
                    g_present_acquire_ns = g_present_fence_ns = g_audio_gap_max_ns = 0;
                }
                extern unsigned eye_runs[2], eye_total[2];
                static unsigned er0, er1, et0, et1;
                msr_receipt("  eyes: left %u draws run of %u, right %u run of %u (the frame plan skips the rest)", eye_runs[0] - er0, eye_total[0] - et0,
                            eye_runs[1] - er1, eye_total[1] - et1);
                er0 = eye_runs[0]; er1 = eye_runs[1]; et0 = eye_total[0]; et1 = eye_total[1];
                void dkr_barrier_stats(unsigned* asked, unsigned* done);
                unsigned ba, bd;
                dkr_barrier_stats(&ba, &bd);
                msr_receipt("  GPU barriers: %u recorded of %u asked (GPU sync %s)", bd, ba,
                            g_set.sync == 0 ? "Safe" : g_set.sync == 1 ? "Fewer waits" : "Lean");
                unsigned dkr_ez_stats(void);
                msr_receipt("  early depth: %u draws", dkr_ez_stats());
                {   // 0.5.1i: draws the renderer left out, by reason (they were only in the replays)
                    extern volatile unsigned msr_draw_skip[10];
                    static unsigned s0[10];
                    unsigned d[10];
                    for (int k = 0; k < 10; k++) {
                        unsigned v = msr_draw_skip[k];
                        d[k] = v - s0[k];
                        s0[k] = v;
                    }
                    msr_receipt("  draws left out: %u geometry shader, %u no vertices, %u no render target address or size, %u no render target, %u no index data, %u over 65536 vertices, %u fragment shader still compiling, %u feeding no shown screen",
                                d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[8]);
                }
                void dkr_vram_stats(unsigned* out);
                unsigned vo[32] = {0};   // K_COUNT entries (dk_pica.c), room to spare
                dkr_vram_stats(vo);
                msr_receipt("  VRAM on the GPU: %u fills, %u copies (%u from images), %u transfers (%u from images), %u stores, %u loads, %u texture decodes",
                            vo[0], vo[1] + vo[8], vo[8], vo[2] + vo[7], vo[7], vo[3], vo[4], vo[5]);
                {   // test12: where VRAM time goes, what stores render targets, and the screens' pictures
                    void dkr_vram_times(unsigned out[9]);
                    void dkr_store_causes(unsigned out[8]);
                    void dkr_pic_stats(unsigned out[8]);
                    unsigned vt[9], sc[8], ps[8];
                    dkr_vram_times(vt);
                    dkr_store_causes(sc);
                    dkr_pic_stats(ps);
                    msr_receipt("  VRAM time: stores %u ms, transfers %u ms, screen pictures %u ms, large screen pictures %u ms, copies %u ms, fills %u ms, texture decodes and loads %u ms, waits before them %u ms, other %u ms",
                                vt[0], vt[1], vt[7], vt[8], vt[2], vt[3], vt[4], vt[5], vt[6]);
                    msr_receipt("  render target stores by cause: %u texture reads, %u copy or transfer sources, %u overwritten nearby, %u CPU reads, %u CPU writes, %u fills, %u resets, %u other",
                                sc[1], sc[2], sc[3], sc[4], sc[5], sc[6], sc[7], sc[0]);
                    {   // Option A: draws whose state was translated before and used again
                        void dkr_xlate_stats(unsigned out[5]);
                        unsigned xs[5];
                        dkr_xlate_stats(xs);
                        void dkr_draw_phases(unsigned out_ms[7]);
                        unsigned dp[7];
                        dkr_draw_phases(dp);
                        msr_receipt("  recording draws by step: surfaces and textures %u ms, vertex and index data %u ms, descriptors %u ms, uniform pushes %u ms, descriptor binds %u ms, shaders and render state %u ms, draw command %u ms",
                                    dp[0], dp[1], dp[2], dp[3], dp[4], dp[5], dp[6]);
                        void dkr_xc_stats(unsigned out[2]);
                        void dkr_desc_stats(unsigned out[2]);
                        unsigned xc[2], dc[2];
                        dkr_xc_stats(xc);
                        dkr_desc_stats(dc);
                        msr_receipt("  draw state: %u draws used the draw before's translation (%u of them with new textures or constants), %u did not; of those, %u found a kept structure translation and %u built one; %u checked, %u differed; image descriptors %u kept, %u built",
                                    xs[0], xs[4], xs[1], xc[0], xc[1], xs[2], xs[3], dc[0], dc[1]);
                    }
                    {
                        void dkr_pic_refusals(unsigned out[6]);
                        unsigned pr[6];
                        dkr_pic_refusals(pr);
                        msr_receipt("  whole-screen transfers not made into pictures: %u linear input, %u no newer render target image, %u not exactly the target, %u pixel sizes differ, %u not a whole screen, %u no free slot",
                                    pr[0], pr[1], pr[2], pr[3], pr[4], pr[5]);
                    }
                    msr_receipt("  screen pictures (Screens %s): %u made (%u of them copies of the other eye's), %u screens shown straight from one, %u stored to VRAM after all, %u dropped; %u screens from VRAM (%u of them with a picture that did not fit); %u right-eye large pictures not made",
                                g_set.screens_vram ? "through VRAM" : "direct", ps[0], ps[6], ps[1], ps[2], ps[3], ps[4], ps[5], ps[7]);
                }
                {
                    {   // the game's threads waiting for something (idle) and the graphics thread at work
                    extern unsigned long long msr_idle_ns, msr_idle_gx_ns, msr_gx_busy_ns, msr_frame_worst_ns;
                    extern unsigned msr_frame_gaps[3];
                    extern volatile int msr_gx_async;
                    static unsigned long long i0, g0, b0;
                    static unsigned f0[3];
                    unsigned long long i1 = msr_idle_ns, g1 = msr_idle_gx_ns, b1 = msr_gx_busy_ns;
                    msr_receipt("  threads per 5 s: game idle %llu ms (%llu of it waiting for the graphics thread, %llu for the screen or a timer), graphics thread busy %llu ms (graphics thread %s)",
                                (i1 - i0) / 1000000ull, (g1 - g0) / 1000000ull, ((i1 - i0) - (g1 - g0)) / 1000000ull,
                                (b1 - b0) / 1000000ull, msr_gx_async ? "on" : "off");
                    {   // test12b: where the CPU time goes (the emulation-versus-native table)
                        void dkr_cpu_split(unsigned out_ms[4]);
                        extern unsigned long long msr_ipc_ns, msr_ipc_n;
                        static unsigned long long ipc0 = ~0ull, ipcn0;
                        if (ipc0 == ~0ull) { ipc0 = msr_ipc_ns; ipcn0 = msr_ipc_n; }
                        unsigned cs[4];
                        dkr_cpu_split(cs);
                        unsigned long long busy = (b1 - b0) / 1000000ull, known = (unsigned long long)cs[0] + cs[1] + cs[2] + cs[3];
                        unsigned long long game = 5000ull > (i1 - i0) / 1000000ull ? 5000ull - (i1 - i0) / 1000000ull : 0;
                        unsigned long long ipc = (msr_ipc_ns - ipc0) / 1000000ull;
                        msr_receipt("  CPU split: game thread working %llu ms, of it %llu ms inside %llu service requests (any waiting they do included; the rest is the game's own translated code and quick kernel calls); graphics thread %llu ms: recording draws %u ms, GX operations %u ms, frame latches %u ms (pacing waits included), submitting to the GPU %u ms (waits for the GPU to finish included), reading command lists %llu ms",
                                    game, ipc, msr_ipc_n - ipcn0, busy, cs[0], cs[1], cs[2], cs[3], busy > known ? busy - known : 0ull);
                        ipc0 = msr_ipc_ns; ipcn0 = msr_ipc_n;
                    }
                    unsigned fg[3] = {msr_frame_gaps[0], msr_frame_gaps[1], msr_frame_gaps[2]};
                    if (g_set.fps60)
                        msr_receipt("  game frames: %u, %u of them late (missed a 60 Hz slot), %u missed two or more; longest %.1f ms",
                                    fg[0] - f0[0], fg[1] - f0[1], fg[2] - f0[2], msr_frame_worst_ns / 1e6);
                    else
                        msr_receipt("  game frames: %u, %u more than 35 ms after the last; longest %.1f ms",
                                    fg[0] - f0[0], fg[2] - f0[2], msr_frame_worst_ns / 1e6);
                    msr_frame_worst_ns = 0;
                    for (int k = 0; k < 3; k++) f0[k] = fg[k];
                    i0 = i1; g0 = g1; b0 = b1;
                }
                unsigned dkr_hires_count(void), dkr_shadow_count(void);
                    unsigned hw[2];
                    void dkr_hires_why(unsigned out[2]);
                    dkr_hires_why(hw);
                    msr_receipt("  3D screen resolution: %u pictures made at the larger size, %u shown from them, %u at native size (%u with no large picture made, %u with it dropped by a later write, %u held back until 30 in a row had one); %u textures read at the larger size",
                                dkr_hires_count(), g_hires_shown, g_native_shown, hw[0], hw[1], g_hires_held, dkr_shadow_count());
                    g_hires_held = 0;
                    g_hires_shown = g_native_shown = 0;
                }
                static unsigned last_skip, last_total, last_realign;
                extern unsigned fp_realigned;
                msr_receipt("  frame plan: %u of %u GPU operations skipped (right eye and other unseen work), %u realigned",
                            fp_skipped_ops - last_skip, fp_total_ops - last_total, fp_realigned - last_realign);
                last_skip = fp_skipped_ops; last_total = fp_total_ops; last_realign = fp_realigned;
            }
            last_swaps = sw;
            next_report = now + 5000000000ull;
            // pictures of both screens every 30 seconds, for comparing against the reference renderer
            if (++reports % 6 == 0 && g_debug) shot_at = now;
        }
        {   // the top screen mostly white (the white-out): capture that frame, up to twice a run. Off
            // since test 16: the white-out is fixed, the game's own white screens tripped it, and
            // saving the 80 MB capture stalls the game
            static unsigned long long next_check;
            static int auto_caps = 2;
            if (g_gpu_render && auto_caps < 2 && now >= next_check) {
                next_check = now + 1000000000ull;
                unsigned white = 0, total = 0;
                for (u32 y = 8; y < 240; y += 16)
                    for (u32 x = 8; x < 400; x += 16) {
                        u32 c = g_upload[y * 400 + x];
                        if ((c & 0xFF) > 235 && ((c >> 8) & 0xFF) > 235 && ((c >> 16) & 0xFF) > 235) white++;
                        total++;
                    }
                if (white * 10 >= total * 8) {   // 80% of the samples
                    char path[300];
                    snprintf(path, sizeof path, "%s/autocapture%d.bin", g_run_dir, ++auto_caps);
                    void msr_capture_request(const char* path);
                    msr_capture_request(path);
                    msr_receipt("white-out detected (%u of %u samples white): capturing the next frame (%s)", white, total, path);
                    shot_at = now;   // and pictures of both screens
                    next_check = now + 20000000000ull;
                }
            }
        }
        if (g_shot_request) { g_shot_request = 0; shot_at = now + 300000000ull; }   // the pause view: once it has settled
        if (shot_at && now >= shot_at) {
            char tag[48];
            snprintf(tag, sizeof tag, "t%03d", (int)((now - g_start_ns) / 1000000000ull));
            save_shots(tag);
            shot_at = 0;
        }
        if ((padGetButtons(&g_pad) & (HidNpadButton_Plus | HidNpadButton_Minus | HidNpadButton_L | HidNpadButton_R)) ==
            (HidNpadButton_Plus | HidNpadButton_Minus | HidNpadButton_L | HidNpadButton_R))
            break;   // L + R + plus + minus: quit
        svcSleepThread(g_set.fps60 ? 4000000 : 16666667);   // at 60 the screens are looked at often enough to show every picture
    }
    port_menu_clocks_restore();
    msr_receipt("quit");
    msr_log_close();
    appletUnlockExit();
    exit(0);
}
