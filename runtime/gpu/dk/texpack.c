// albw-nx: HD texture packs in Citra's custom texture format.
//
// A pack is a folder of PNGs named tex1_WxH_HASH_FMT.png (optionally _mip0), as Citra, Lime3DS
// and Azahar load them: W x H and FMT are the original texture's size and PICA format, HASH is
// CityHash64 of the texture, either "old" (of the texture decoded to Citra's linear layout, packs
// with no pack.json) or "new" (of the raw bytes, packs whose pack.json sets "use_new_hash": true).
//
// Packs go anywhere under sdmc:/switch/albw-nx/textures/. Each PNG is converted once (on the first
// start after it appears or changes) into textures/.cache/: flipped to the renderer's row order,
// shrunk to at most max_scale times the original size (settings.ini hdtex_scale, 3 by default: the
// handheld screen is 3x the 3DS's) and compressed to BC3, the Switch GPU's own format (a quarter of
// the memory). So a large pack costs neither boot time (PNG decoding) nor graphics memory beyond
// what the Switch screen can show.
//
// Hashing matches Citra/Azahar (checked against their code on every format): see texpack_citra_linear.
// CityHash64 is Google's (MIT). The ETC1 decoder here is written from the ETC1 specification; on
// malformed blocks (a differential color leaving 0..31) it wraps as Citra does.
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <strings.h>
#include "msr_log.h"
#include "texpack.h"
#ifdef __SWITCH__
#include <switch.h>
#else   // host builds (tests)
static uint64_t armGetSystemTick(void) { return 0; }
static uint64_t armTicksToNs(uint64_t t) { return t; }
#endif

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#include "../../third_party/stb_image.h"
#define STB_DXT_IMPLEMENTATION
#include "../../third_party/stb_dxt.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

// ---- CityHash64 (Google, MIT) ---------------------------------------------------------------------

static const u64 K0 = 0xc3a5c85c97cb3127ull;
static const u64 K1 = 0xb492b66fbe98f273ull;
static const u64 K2 = 0x9ae16a3b2f90404full;

static u64 f64(const u8* p) {
    u64 v;
    memcpy(&v, p, 8);
    return v;
}
static u32 f32(const u8* p) {
    u32 v;
    memcpy(&v, p, 4);
    return v;
}
static u64 rot(u64 v, int s) {
    return s == 0 ? v : (v >> s) | (v << (64 - s));
}
static u64 shift_mix(u64 v) {
    return v ^ (v >> 47);
}
static u64 h128to64(u64 lo, u64 hi) {
    const u64 mul = 0x9ddfea08eb382d69ull;
    u64 a = (lo ^ hi) * mul;
    a ^= a >> 47;
    u64 b = (hi ^ a) * mul;
    b ^= b >> 47;
    return b * mul;
}
static u64 hl16(u64 u, u64 v, u64 mul) {
    u64 a = (u ^ v) * mul;
    a ^= a >> 47;
    u64 b = (v ^ a) * mul;
    b ^= b >> 47;
    return b * mul;
}
static u64 len0to16(const u8* s, size_t n) {
    if (n >= 8) {
        u64 mul = K2 + n * 2;
        u64 a = f64(s) + K2;
        u64 b = f64(s + n - 8);
        u64 c = rot(b, 37) * mul + a;
        u64 d = (rot(a, 25) + b) * mul;
        return hl16(c, d, mul);
    }
    if (n >= 4) {
        u64 mul = K2 + n * 2;
        u64 a = f32(s);
        return hl16(n + (a << 3), f32(s + n - 4), mul);
    }
    if (n > 0) {
        u8 a = s[0], b = s[n >> 1], c = s[n - 1];
        u32 y = (u32)a + ((u32)b << 8);
        u32 z = (u32)n + ((u32)c << 2);
        return shift_mix(y * K2 ^ z * K0) * K2;
    }
    return K2;
}
static u64 len17to32(const u8* s, size_t n) {
    u64 mul = K2 + n * 2;
    u64 a = f64(s) * K1;
    u64 b = f64(s + 8);
    u64 c = f64(s + n - 8) * mul;
    u64 d = f64(s + n - 16) * K2;
    return hl16(rot(a + b, 43) + rot(c, 30) + d, a + rot(b + K2, 18) + c, mul);
}
static u64 len33to64(const u8* s, size_t n) {
    u64 mul = K2 + n * 2;
    u64 a = f64(s) * K2;
    u64 b = f64(s + 8);
    u64 c = f64(s + n - 24);
    u64 d = f64(s + n - 32);
    u64 e = f64(s + 16) * K2;
    u64 f = f64(s + 24) * 9;
    u64 g = f64(s + n - 8);
    u64 h = f64(s + n - 16) * mul;
    u64 u = rot(a + g, 43) + (rot(b, 30) + c) * 9;
    u64 v = ((a + g) ^ d) + f + 1;
    u64 w = __builtin_bswap64((u + v) * mul) + h;
    u64 x = rot(e + f, 42) + c;
    u64 y = (__builtin_bswap64((v + w) * mul) + g) * mul;
    u64 z = e + f + c;
    a = __builtin_bswap64((x + z) * mul + y) + b;
    b = shift_mix((z + a) * mul + d + h) * mul;
    return b + x;
}
typedef struct {
    u64 first, second;
} Pair;
static Pair weak32(u64 w, u64 x, u64 y, u64 z, u64 a, u64 b) {
    a += w;
    b = rot(b + a + z, 21);
    u64 c = a;
    a += x;
    a += y;
    b += rot(a, 44);
    Pair p = {a + z, b + c};
    return p;
}
static Pair weak32s(const u8* s, u64 a, u64 b) {
    return weak32(f64(s), f64(s + 8), f64(s + 16), f64(s + 24), a, b);
}

uint64_t texpack_cityhash64(const uint8_t* s, size_t n) {
    if (n <= 32) return n <= 16 ? len0to16(s, n) : len17to32(s, n);
    if (n <= 64) return len33to64(s, n);
    u64 x = f64(s + n - 40);
    u64 y = f64(s + n - 16) + f64(s + n - 56);
    u64 z = h128to64(f64(s + n - 48) + n, f64(s + n - 24));
    Pair v = weak32s(s + n - 64, n, z);
    Pair w = weak32s(s + n - 32, y + K1, x);
    x = x * K1 + f64(s);
    n = (n - 1) & ~(size_t)63;
    do {
        x = rot(x + y + v.first + f64(s + 8), 37) * K1;
        y = rot(y + v.second + f64(s + 48), 42) * K1;
        x ^= w.second;
        y += v.first + f64(s + 40);
        z = rot(z + w.first, 33) * K1;
        v = weak32s(s, v.second * K1, x + w.first);
        w = weak32s(s + 32, z + w.second, y + f64(s + 16));
        u64 t = z;
        z = x;
        x = t;
        s += 64;
        n -= 64;
    } while (n != 0);
    return h128to64(h128to64(v.first, w.first) + shift_mix(y) * K1 + z, h128to64(v.second, w.second) + x);
}

// ---- Citra's linear layout (what the "old" hash is taken over) ------------------------------------
// Rows from the bottom: data row y (in 8x8 Morton tiles) lands on row h - 1 - y. Color formats 0-4
// keep their own bytes; the others become 4 bytes a pixel: IA8 (I,I,I,A), RG8 (G,R,0,255), I8
// (I,I,I,255), A8 (0,0,0,A), IA4 (I,I,I,A), I4 (I,I,I,255), A4 (0,0,0,A), ETC1 (R,G,B,255),
// ETC1A4 (R,G,B,A), 4-bit values widened as v * 17.

static const u32 k_bits[14] = {32, 24, 16, 16, 16, 16, 16, 8, 8, 8, 4, 4, 4, 8};
static const u8 k_mx[8] = {0x00, 0x01, 0x04, 0x05, 0x10, 0x11, 0x14, 0x15};
static const u8 k_my[8] = {0x00, 0x02, 0x08, 0x0A, 0x20, 0x22, 0x28, 0x2A};
static const int k_etc_mod[8][2] = {{2, 8}, {5, 17}, {9, 29}, {13, 42}, {18, 60}, {24, 80}, {33, 106}, {47, 183}};

static u32 out_bpp(u32 fmt) {
    return fmt == 0 ? 4 : fmt == 1 ? 3 : fmt <= 4 ? 2 : 4;
}

static u8 c4to8(u32 v) {
    return (u8)((v << 4) | v);
}
static u8 c5to8(u8 v) {   // 8-bit arithmetic, as Citra (only matters on malformed blocks)
    return (u8)((v << 3) | (v >> 2));
}
static int sext3(u32 v) {
    return (int)(v << 29) >> 29;
}
static u8 clamp8(int v) {
    return (u8)(v < 0 ? 0 : v > 255 ? 255 : v);
}

// One 4x4 ETC1 block at data rows y0.., columns x0..
static void etc_block(u64 blk, u64 alpha, int has_alpha, u8* out, u32 w, u32 h, u32 x0, u32 y0) {
    u32 hi = (u32)(blk >> 32);
    int flip = hi & 1, diff = (hi >> 1) & 1;
    u32 table[2] = {(hi >> 5) & 7, (hi >> 2) & 7};
    u8 base[2][3];
    static const int sh[3] = {56, 48, 40};
    for (int c = 0; c < 3; c++) {
        if (diff) {
            u8 v = (u8)((blk >> (sh[c] + 3)) & 31);
            int d = sext3((u32)(blk >> sh[c]) & 7);
            base[0][c] = c5to8(v);
            base[1][c] = c5to8((u8)(v + d));
        } else {
            base[0][c] = c4to8((u32)(blk >> (sh[c] + 4)) & 15);
            base[1][c] = c4to8((u32)(blk >> sh[c]) & 15);
        }
    }
    for (u32 x = 0; x < 4; x++)
        for (u32 y = 0; y < 4; y++) {
            u32 i = x * 4 + y;
            int sub = flip ? y >= 2 : x >= 2;
            int m = k_etc_mod[table[sub]][(blk >> i) & 1];
            if ((blk >> (16 + i)) & 1) m = -m;
            u8* o = out + ((h - 1 - (y0 + y)) * w + x0 + x) * 4;
            for (int c = 0; c < 3; c++) o[c] = clamp8(base[sub][c] + m);
            o[3] = has_alpha ? c4to8((u32)(alpha >> (4 * i)) & 15) : 255;
        }
}

size_t texpack_citra_linear(const uint8_t* src, uint32_t fmt, uint32_t w, uint32_t h, uint8_t* out) {
    if (fmt > 13 || !w || !h || (w & 7) || (h & 7)) return 0;
    if (fmt == 12 || fmt == 13) {
        u32 bs = fmt == 13 ? 16 : 8;
        const u8* p = src;
        for (u32 ty = 0; ty < h; ty += 8)
            for (u32 tx = 0; tx < w; tx += 8)
                for (u32 i = 0; i < 4; i++, p += bs) {
                    u64 alpha = fmt == 13 ? f64(p) : 0;
                    u64 blk = f64(p + (fmt == 13 ? 8 : 0));
                    etc_block(blk, alpha, fmt == 13, out, w, h, tx + (i & 1) * 4, ty + (i >> 1) * 4);
                }
        return (size_t)w * h * 4;
    }
    u32 bits = k_bits[fmt], ob = out_bpp(fmt);
    u32 tile = bits * 64 / 8;
    const u8* t = src;
    for (u32 ty = 0; ty < h; ty += 8)
        for (u32 tx = 0; tx < w; tx += 8, t += tile)
            for (u32 yy = 0; yy < 8; yy++) {
                u8* row = out + ((size_t)(h - 1 - (ty + yy)) * w + tx) * ob;
                for (u32 xx = 0; xx < 8; xx++) {
                    u32 pi = k_my[yy] + k_mx[xx];
                    u8* o = row + xx * ob;
                    if (bits == 4) {
                        u8 b = t[pi >> 1];
                        u8 v = (u8)(((pi & 1) ? b >> 4 : b & 15) * 17);
                        if (fmt == 11) { o[0] = o[1] = o[2] = 0; o[3] = v; }
                        else { o[0] = o[1] = o[2] = v; o[3] = 255; }
                        continue;
                    }
                    const u8* q = t + pi * (bits / 8);
                    switch (fmt) {
                    case 0: memcpy(o, q, 4); break;
                    case 1: memcpy(o, q, 3); break;
                    case 2: case 3: case 4: memcpy(o, q, 2); break;
                    case 5: o[0] = o[1] = o[2] = q[1]; o[3] = q[0]; break;
                    case 6: o[0] = q[1]; o[1] = q[0]; o[2] = 0; o[3] = 255; break;
                    case 7: o[0] = o[1] = o[2] = q[0]; o[3] = 255; break;
                    case 8: o[0] = o[1] = o[2] = 0; o[3] = q[0]; break;
                    case 9: o[0] = o[1] = o[2] = (u8)((q[0] >> 4) * 17); o[3] = (u8)((q[0] & 15) * 17); break;
                    }
                }
            }
    return (size_t)w * h * ob;
}

// ---- the pack ------------------------------------------------------------------------------------

typedef struct {
    u64 hash;
    u16 w, h;           // the original texture
    u8 fmt, newhash;
    u32 tw, th;         // as uploaded (multiples of 4)
    u8 used;
    char cache[300];
} Entry;

static Entry* g_e;
static int g_n, g_cap;
typedef struct {
    u16 w, h;
    u8 fmt, kinds;      // bit 0: an old-hash entry, bit 1: a new-hash entry
} Kind;
static Kind g_kinds[256];
static int g_kind_n;
static u8* g_scratch;
static size_t g_scratch_size;

static int cmp_entry(const void* a, const void* b) {
    const Entry* x = a;
    const Entry* y = b;
    if (x->hash != y->hash) return x->hash < y->hash ? -1 : 1;
    return (int)x->newhash - (int)y->newhash;
}

static int find(u64 hash, int newhash, u32 w, u32 h, u32 fmt) {
    int lo = 0, hi = g_n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (g_e[mid].hash < hash) lo = mid + 1;
        else if (g_e[mid].hash > hash) hi = mid - 1;
        else {
            while (mid > 0 && g_e[mid - 1].hash == hash) mid--;
            for (; mid < g_n && g_e[mid].hash == hash; mid++)
                if (g_e[mid].newhash == newhash && g_e[mid].w == w && g_e[mid].h == h && g_e[mid].fmt == fmt) return mid;
            return -1;
        }
    }
    return -1;
}

int texpack_wants(uint32_t w, uint32_t h, uint32_t fmt) {
    for (int k = 0; k < g_kind_n; k++)
        if (g_kinds[k].w == w && g_kinds[k].h == h && g_kinds[k].fmt == fmt) return g_kinds[k].kinds;
    return 0;
}

int texpack_match(const uint8_t* raw, uint32_t fmt, uint32_t w, uint32_t h) {
    int kinds = texpack_wants(w, h, fmt);
    if (!kinds || fmt > 13) return -1;
    if (kinds & 2) {
        int i = find(texpack_cityhash64(raw, (size_t)w * h * k_bits[fmt] / 8), 1, w, h, fmt);
        if (i >= 0) return i;
    }
    if (kinds & 1) {
        size_t need = (size_t)w * h * 4;
        if (need > g_scratch_size) {
            free(g_scratch);
            g_scratch = malloc(need);
            g_scratch_size = g_scratch ? need : 0;
            if (!g_scratch) return -1;
        }
        size_t n = texpack_citra_linear(raw, fmt, w, h, g_scratch);
        if (n) return find(texpack_cityhash64(g_scratch, n), 0, w, h, fmt);
    }
    return -1;
}

void texpack_size(int i, uint32_t* w, uint32_t* h) {
    *w = g_e[i].tw;
    *h = g_e[i].th;
}

// The cache file: a 32-byte header, then the texture as BC3 blocks (16 bytes per 4x4 pixels), block
// rows from the bottom.
typedef struct {
    char magic[4];      // "ATX2"
    u32 tw, th;
    u32 png_size, png_mtime;
    u32 max_scale;
    u32 flip;
    u32 reserved;
} CacheHeader;

size_t texpack_bytes(int i) {
    return (size_t)g_e[i].tw * g_e[i].th;   // BC3: one byte a pixel
}

const char* texpack_name(int i) {
    static char buf[64];
    snprintf(buf, sizeof buf, "%016llX (%ux%u, format %u)", (unsigned long long)g_e[i].hash, g_e[i].w, g_e[i].h, g_e[i].fmt);
    return buf;
}

int texpack_first_use(int i) {
    if (g_e[i].used) return 0;
    g_e[i].used = 1;
    return 1;
}

uint8_t* texpack_pixels(int i) {
    FILE* f = fopen(g_e[i].cache, "rb");
    if (!f) return 0;
    CacheHeader hd;
    size_t n = texpack_bytes(i);
    u8* px = malloc(n);
    int ok = px && fread(&hd, sizeof hd, 1, f) == 1 && fread(px, 1, n, f) == n;
    fclose(f);
    if (!ok) {
        free(px);
        return 0;
    }
    return px;
}

// Area-averaging shrink (alpha-weighted, so transparent pixels do not darken edges), one output
// row at a time. In and out are RGBA8, any row order (kept).
static int shrink(const u8* in, u32 iw, u32 ih, u8* out, u32 ow, u32 oh) {
    double sx = (double)iw / ow, sy = (double)ih / oh;
    float* row = malloc(sizeof(float) * ow * 4);      // one input row, shrunk across
    float* acc = calloc((size_t)ow * 4 * 2, sizeof(float));   // this output row and the next
    if (!row || !acc) {
        free(row);
        free(acc);
        return 0;
    }
    u32 oy = 0;
    for (u32 y = 0; y < ih && oy < oh; y++) {
        // across: each output pixel covers [ox * sx, (ox + 1) * sx) of the input row
        const u8* p = in + (size_t)y * iw * 4;
        for (u32 ox = 0; ox < ow; ox++) {
            double x0 = ox * sx, x1 = x0 + sx;
            float r = 0, g = 0, b = 0, a = 0;
            for (u32 x = (u32)x0; x < iw && x < x1; x++) {
                double l = x < x0 ? x0 : x, rgt = x + 1 > x1 ? x1 : x + 1;
                float wgt = (float)(rgt - l);
                const u8* q = p + x * 4;
                float qa = q[3] * wgt;
                r += q[0] * qa;
                g += q[1] * qa;
                b += q[2] * qa;
                a += qa;
            }
            float* o = row + ox * 4;
            o[0] = r;
            o[1] = g;
            o[2] = b;
            o[3] = a;
        }
        // down: input row y covers [y, y + 1); output row oy covers [oy * sy, (oy + 1) * sy)
        double y0 = y, y1 = y + 1.0;
        while (oy < oh) {
            double r0 = oy * sy, r1 = r0 + sy;
            double l = y0 > r0 ? y0 : r0, rgt = y1 < r1 ? y1 : r1;
            if (rgt > l) {
                float wgt = (float)(rgt - l);
                for (u32 k = 0; k < ow * 4; k++) acc[k] += row[k] * wgt;
            }
            if (y1 < r1 - 1e-9) break;   // this output row needs more input rows
            // output row oy is complete
            u8* o = out + (size_t)oy * ow * 4;
            float area = (float)(sx * sy);
            for (u32 ox = 0; ox < ow; ox++) {
                float* c = acc + ox * 4;
                float a = c[3];
                if (a > 0) {
                    o[ox * 4 + 0] = clamp8((int)(c[0] / a + 0.5f));
                    o[ox * 4 + 1] = clamp8((int)(c[1] / a + 0.5f));
                    o[ox * 4 + 2] = clamp8((int)(c[2] / a + 0.5f));
                } else {
                    o[ox * 4 + 0] = o[ox * 4 + 1] = o[ox * 4 + 2] = 0;
                }
                o[ox * 4 + 3] = clamp8((int)(a / area + 0.5f));
            }
            memset(acc, 0, sizeof(float) * ow * 4);
            oy++;
            if (y1 <= oy * sy + 1e-9) break;   // the rest of this input row belongs to no later row
        }
    }
    free(row);
    free(acc);
    return oy == oh;
}

// Makes (or checks) the cache file for one PNG. 1 if it is ready.
static int prepare(Entry* e, const char* png, int max_scale, int flip) {
    struct stat st;
    if (stat(png, &st) != 0) return 0;
    CacheHeader want = {{'A', 'T', 'X', '2'}, 0, 0, (u32)st.st_size, (u32)st.st_mtime, (u32)max_scale, (u32)flip, 0};
    FILE* f = fopen(e->cache, "rb");
    if (f) {
        CacheHeader hd;
        int ok = fread(&hd, sizeof hd, 1, f) == 1 && !memcmp(hd.magic, want.magic, 4) && hd.png_size == want.png_size &&
                 hd.png_mtime == want.png_mtime && hd.max_scale == want.max_scale && hd.flip == want.flip && hd.tw && hd.th;
        fclose(f);
        if (ok) {
            e->tw = hd.tw;
            e->th = hd.th;
            return 1;
        }
    }
    u64 t0 = armGetSystemTick();
    int pw, ph, ch;
    u8* img = stbi_load(png, &pw, &ph, &ch, 4);
    if (!img) {
        msr_receipt("texpack: cannot read %s (%s)", png, stbi_failure_reason());
        return 0;
    }
    double s = 1.0;
    double lim_w = (double)e->w * max_scale / pw, lim_h = (double)e->h * max_scale / ph;
    if (lim_w < s) s = lim_w;
    if (lim_h < s) s = lim_h;
    // BC3 works on 4x4 blocks: the size is rounded to a multiple of 4 (a fraction of a pixel's
    // stretch, invisible: textures are sampled by position across the whole image)
    u32 tw = ((u32)(pw * s + 2.0) / 4) * 4, th = ((u32)(ph * s + 2.0) / 4) * 4;
    if (tw < 4) tw = 4;
    if (th < 4) th = 4;
    u8* px = img;
    if (tw != (u32)pw || th != (u32)ph) {
        px = malloc((size_t)tw * th * 4);
        if (!px || !shrink(img, pw, ph, px, tw, th)) {
            msr_receipt("texpack: out of memory shrinking %s", png);
            free(px);
            stbi_image_free(img);
            return 0;
        }
        stbi_image_free(img);
        img = 0;
    }
    // Citra keeps a pack PNG upright (flip_png_files, the default): its top row is the texture's
    // first data row, which the renderer keeps last (row 0 = t 0). So the rows are taken reversed.
    u8* bc = malloc((size_t)tw * th);
    int ok = 0;
    if (bc) {
        u8 blk[64];
        u8* o = bc;
        for (u32 by = 0; by < th; by += 4)
            for (u32 bx = 0; bx < tw; bx += 4, o += 16) {
                for (u32 r = 0; r < 4; r++) {
                    u32 y = by + r;
                    const u8* row = px + (size_t)(flip ? th - 1 - y : y) * tw * 4;
                    memcpy(blk + r * 16, row + bx * 4, 16);
                }
                stb_compress_dxt_block(o, blk, 1, STB_DXT_HIGHQUAL);
            }
        f = fopen(e->cache, "wb");
        if (f) {
            want.tw = tw;
            want.th = th;
            ok = fwrite(&want, sizeof want, 1, f) == 1 && fwrite(bc, 1, (size_t)tw * th, f) == (size_t)tw * th;
            fclose(f);
            if (!ok) remove(e->cache);
        }
        free(bc);
    }
    if (img) stbi_image_free(img);
    else free(px);
    if (!ok) {
        msr_receipt("texpack: cannot write %s", e->cache);
        return 0;
    }
    e->tw = tw;
    e->th = th;
    msr_receipt("texpack: prepared %s (%dx%d -> %ux%u, %u ms)", png, pw, ph, tw, th,
                (unsigned)(armTicksToNs(armGetSystemTick() - t0) / 1000000));
    return 1;
}

static void read_options(const char* dir, int* newhash, int* flip) {
    *newhash = 0;
    *flip = 1;
    char path[600];
    snprintf(path, sizeof path, "%s/pack.json", dir);
    FILE* f = fopen(path, "rb");
    if (!f) return;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    const char* p = strstr(buf, "\"use_new_hash\"");
    if (p && (p = strchr(p, ':'))) {
        while (*++p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {}
        *newhash = !strncmp(p, "true", 4);
    }
    p = strstr(buf, "\"flip_png_files\"");
    if (p && (p = strchr(p, ':'))) {
        while (*++p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {}
        *flip = strncmp(p, "false", 5) != 0;
    }
}

static void add_kind(u16 w, u16 h, u8 fmt, int newhash) {
    for (int k = 0; k < g_kind_n; k++)
        if (g_kinds[k].w == w && g_kinds[k].h == h && g_kinds[k].fmt == fmt) {
            g_kinds[k].kinds |= newhash ? 2 : 1;
            return;
        }
    if (g_kind_n < (int)(sizeof g_kinds / sizeof g_kinds[0])) {
        Kind k = {w, h, fmt, (u8)(newhash ? 2 : 1)};
        g_kinds[g_kind_n++] = k;
    }
}

static void scan_dir(const char* root, const char* dir, int depth, int max_scale) {
    DIR* d = opendir(dir);
    if (!d) return;
    int newhash, flip;
    read_options(dir, &newhash, &flip);
    struct dirent* de;
    while ((de = readdir(d))) {
        const char* name = de->d_name;
        if (name[0] == '.') continue;   // also skips .cache
        char path[600];
        snprintf(path, sizeof path, "%s/%s", dir, name);
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth < 4) scan_dir(root, path, depth + 1, max_scale);
            continue;
        }
        unsigned w, h, fmt, mip = 0;
        unsigned long long hash;
        char tail[16] = "";
        if (sscanf(name, "tex1_%ux%u_%16llx_%u%15s", &w, &h, &hash, &fmt, tail) < 4) continue;
        size_t tl = strlen(tail);
        if (tl < 4 || strcasecmp(tail + tl - 4, ".png")) continue;
        if (tl > 4 && sscanf(tail, "_mip%u", &mip) != 1) continue;
        if (mip || fmt > 13 || !w || !h || w > 1024 || h > 1024) continue;
        int dup = 0;
        for (int k = 0; k < g_n; k++)
            if (g_e[k].hash == hash && g_e[k].newhash == newhash && g_e[k].w == w && g_e[k].h == h && g_e[k].fmt == fmt) dup = 1;
        if (dup) continue;
        if (g_n == g_cap) {
            int nc = g_cap ? g_cap * 2 : 64;
            Entry* ne = realloc(g_e, sizeof(Entry) * nc);
            if (!ne) break;
            g_e = ne;
            g_cap = nc;
        }
        Entry* e = &g_e[g_n];
        memset(e, 0, sizeof *e);
        e->hash = hash;
        e->w = (u16)w;
        e->h = (u16)h;
        e->fmt = (u8)fmt;
        e->newhash = (u8)newhash;
        snprintf(e->cache, sizeof e->cache, "%s/.cache/%016llX_%u_%ux%u_%c.bin", root, hash, fmt, w, h, newhash ? 'n' : 'o');
        if (prepare(e, path, max_scale, flip)) {
            add_kind(e->w, e->h, e->fmt, newhash);
            g_n++;
        }
    }
    closedir(d);
}

int texpack_scan(const char* dir, int max_scale) {
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
    char cache[600];
    snprintf(cache, sizeof cache, "%s/.cache", dir);
    mkdir(cache, 0777);
    u64 t0 = armGetSystemTick();
    scan_dir(dir, dir, 0, max_scale);
    if (g_n > 1) qsort(g_e, g_n, sizeof(Entry), cmp_entry);
    msr_receipt("texpack: %d textures ready from %s (%u ms)", g_n, dir,
                (unsigned)(armTicksToNs(armGetSystemTick() - t0) / 1000000));
    return g_n;
}
