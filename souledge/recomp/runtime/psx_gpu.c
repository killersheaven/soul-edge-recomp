#include "psx_gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t  g_vram[1024 * 1024];
static int       g_vram_2mb = 0;
static int       g_vram_h = 512;
static int       g_vram_ymask = 511;
static uint32_t *g_hires_fb = NULL;
static int       g_scale = 1;
static int       g_hires_w = 0;
static int       g_hires_h = 0;

/* Precomputed zero-division color lookup tables */
static uint32_t  g_c555_to_bgra[65536];
static uint8_t   g_c5_to_8[32];
static int       g_luts_ready = 0;

/* DMA2 (GPU) & DMA6 (OTC) registers */
static uint32_t g_dma2_madr = 0;
static uint32_t g_dma2_bcr  = 0;
static uint32_t g_dma6_madr = 0;
static uint32_t g_dma6_bcr  = 0;

/* GPU draw state */
static int g_draw_x1 = 0, g_draw_y1 = 0, g_draw_x2 = 1023, g_draw_y2 = 511;
static int g_off_x = 0, g_off_y = 0;
static int g_disp_x = 0, g_disp_y = 0, g_disp_w = 368, g_disp_h = 240;
static int g_disp_disabled = 0;
static int g_disp_rgb24 = 0;
static uint32_t g_texpage = 0;
static int g_tw_mask_x = 0, g_tw_mask_y = 0, g_tw_off_x = 0, g_tw_off_y = 0;

/* GP0 command FIFO state */
static uint32_t g_cmd_buf[32];
static int g_cmd_len = 0;
static int g_cmd_expected = 0;

/* GP0 polyline state (0x48..0x4F, 0x58..0x5F terminated by (w & 0xF000F000) == 0x50005000) */
static int      g_poly_active = 0;
static int      g_poly_gouraud = 0;
static int      g_poly_semi = 0;
static int      g_poly_has_prev = 0;
static int      g_poly_expect_col = 0;
static int      g_poly_x = 0, g_poly_y = 0;
static int      g_poly_r = 0, g_poly_g = 0, g_poly_b = 0;
static uint32_t g_poly_next_col = 0;

/* CPU->VRAM image transfer state */
static int g_vram_tx_active = 0;
static int g_vram_tx_x = 0, g_vram_tx_y = 0, g_vram_tx_w = 0, g_vram_tx_h = 0;
static int g_vram_tx_cx = 0, g_vram_tx_cy = 0;

/* VRAM->CPU image readback state */
static int g_vram_rx_active = 0;
static int g_vram_rx_x = 0, g_vram_rx_y = 0, g_vram_rx_w = 0, g_vram_rx_h = 0;
static int g_vram_rx_cx = 0, g_vram_rx_cy = 0;

/* Stats */
static uint32_t g_ot_count = 0;
static uint32_t g_vram_uploads = 0;
static uint32_t g_prim_count = 0;

/* Legit 60 FPS geometric auto-tween state (fps_cap == 2) */
#define TWEEN_MAX_PRIMS 4096
#define TWEEN_HASH_SIZE 8192
#define TWEEN_HASH_MASK (TWEEN_HASH_SIZE - 1)
#define TWEEN_MAX_DELTA 28

typedef struct {
    uint64_t sig;
    uint8_t  kind;     /* 1 = poly, 2 = rect */
    uint8_t  cmd;
    uint8_t  tex, raw, semi, quad;
    uint8_t  pad0, pad1;
    uint32_t tpage, clut;
    int16_t  dx1, dy1, dx2, dy2;
    int16_t  off_x, off_y;
    int16_t  tw_mx, tw_my, tw_ox, tw_oy;
    int16_t  w, h;     /* for rects */
    int16_t  vx[4], vy[4]; /* normalized relative to draw_x1, draw_y1 */
    uint8_t  vu[4], vv[4];
    uint8_t  vr[4], vg[4], vb[4];
} TweenPrim;

static int        g_tween_enabled = 0;
static int        g_tween_rendering = 0;
static int        g_use_tween_display = 0;
static int        g_tween_ready = 0;
static int        g_tween_scale = 2;
static int        g_tween_w = 0, g_tween_h = 0;
static int        g_tween_disp_x = 0, g_tween_disp_y = 0, g_tween_disp_w = 368, g_tween_disp_h = 240;
static uint32_t  *g_tween_fb = NULL;
static TweenPrim *g_prev_prims = NULL;
static TweenPrim *g_cur_prims  = NULL;
static TweenPrim *g_build_prims = NULL;
static int       *g_tween_hash_head = NULL;
static int       *g_tween_hash_next = NULL;
static uint8_t   *g_tween_used = NULL;
static int        g_prev_n = 0, g_cur_n = 0, g_build_n = 0;
static int        g_cur_bg_valid = 0, g_build_bg_valid = 0;
static uint32_t   g_cur_bg_bgra = 0, g_build_bg_bgra = 0;
static int        g_cur_env_x1 = 0, g_cur_env_y1 = 0, g_cur_env_x2 = 367, g_cur_env_y2 = 239;
static int        g_build_env_x1 = 0, g_build_env_y1 = 0, g_build_env_x2 = 367, g_build_env_y2 = 239;

static uint64_t tween_hash_bytes(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ULL; }
    return h;
}

static void tween_alloc_buffers(void) {
    if (!g_prev_prims)  g_prev_prims  = (TweenPrim *)malloc(sizeof(TweenPrim) * TWEEN_MAX_PRIMS);
    if (!g_cur_prims)   g_cur_prims   = (TweenPrim *)malloc(sizeof(TweenPrim) * TWEEN_MAX_PRIMS);
    if (!g_build_prims) g_build_prims = (TweenPrim *)malloc(sizeof(TweenPrim) * TWEEN_MAX_PRIMS);
    if (!g_tween_hash_head) g_tween_hash_head = (int *)malloc(sizeof(int) * TWEEN_HASH_SIZE);
    if (!g_tween_hash_next) g_tween_hash_next = (int *)malloc(sizeof(int) * TWEEN_MAX_PRIMS);
    if (!g_tween_used)  g_tween_used  = (uint8_t *)malloc(TWEEN_MAX_PRIMS);
}

void psx_gpu_reset_tween(void) {
    g_prev_n = g_cur_n = g_build_n = 0;
    g_tween_ready = 0;
    g_use_tween_display = 0;
    g_cur_bg_valid = g_build_bg_valid = 0;
}

void psx_gpu_set_tween(int enable) {
    int want = enable ? 1 : 0;
    if (want == g_tween_enabled) return;
    g_tween_enabled = want;
    if (want) tween_alloc_buffers();
    psx_gpu_reset_tween();
}

int psx_gpu_get_tween(void) { return g_tween_enabled; }
void psx_gpu_set_present_tween(int use_tween) { g_use_tween_display = (use_tween && g_tween_ready && g_tween_fb) ? 1 : 0; }
int psx_gpu_get_present_scale(void) { return g_use_tween_display ? g_tween_scale : g_scale; }

/* Optional env-gated diagnostics (KH_GPU_DIAG=1, KH_DIAG_FRAME=N) */
static int g_gpu_diag = -1;
static int g_diag_frame = -1;
static uint32_t g_diag_area0 = 0;
static uint32_t g_diag_clipped = 0;
static uint32_t g_diag_depth[4] = { 0, 0, 0, 0 };
static uint32_t g_diag_env_logs = 0;
static uint32_t g_diag_gp1_logs = 0;
static uint32_t g_diag_load_logs = 0;
static uint32_t g_diag_prim_idx = 0;
static uint32_t g_diag_tpage_cnt[32];
static uint32_t g_diag_cmd_cnt[256];
static int g_diag_active = 0;

static void diag_init(void) {
    if (g_gpu_diag >= 0) return;
    const char *e = getenv("KH_GPU_DIAG");
    g_gpu_diag = (e && e[0] == '1') ? 1 : 0;
    const char *f = getenv("KH_DIAG_FRAME");
    g_diag_frame = (f && f[0]) ? atoi(f) : 495;
}

static void psx_gpu_init_luts(void) {
    if (g_luts_ready) return;
    for (int i = 0; i < 32; i++) {
        g_c5_to_8[i] = (uint8_t)((i * 255 + 15) / 31);
    }
    for (uint32_t p = 0; p < 65536u; p++) {
        uint32_t r = g_c5_to_8[p & 31u];
        uint32_t g = g_c5_to_8[(p >> 5) & 31u];
        uint32_t b = g_c5_to_8[(p >> 10) & 31u];
        g_c555_to_bgra[p] = (r << 16) | (g << 8) | b;
    }
    g_luts_ready = 1;
}

static inline uint32_t c555_to_bgra(uint16_t p) {
    return g_c555_to_bgra[p];
}

static inline uint32_t clamp_u8(int v) {
    if ((unsigned)v <= 255u) return (uint32_t)v;
    return v < 0 ? 0u : 255u;
}

static inline uint32_t rgb888_to_bgra(int r, int g, int b) {
    return (clamp_u8(r) << 16) | (clamp_u8(g) << 8) | clamp_u8(b);
}

static inline uint16_t rgb888_to_555(int r, int g, int b) {
    uint32_t cr = clamp_u8(r) >> 3;
    uint32_t cg = clamp_u8(g) >> 3;
    uint32_t cb = clamp_u8(b) >> 3;
    return (uint16_t)(cr | (cg << 5) | (cb << 10));
}

static inline int tpage_y_base(uint32_t tpage) {
    int y = (int)((tpage >> 4) & 1u) * 256;
    if (g_vram_2mb && (tpage & 0x0800u)) y += 512;
    return y & g_vram_ymask;
}

static inline int clut_y_base(uint32_t clut) {
    uint32_t mask = g_vram_2mb ? 0x3FFu : 0x1FFu;
    return (int)((clut >> 6) & mask) & g_vram_ymask;
}

static inline void mirror_texel_hires(int vx, int vy, uint16_t px) {
    if (!g_hires_fb || g_scale <= 1) return;
    uint32_t bgra = g_c555_to_bgra[px];
    int s = g_scale;
    int bx = (vx & 1023) * s;
    int by = (vy & g_vram_ymask) * s;
    uint32_t *row0 = g_hires_fb + (size_t)by * (size_t)g_hires_w + (size_t)bx;
    if (s == 2) {
        row0[0] = bgra; row0[1] = bgra;
        uint32_t *row1 = row0 + g_hires_w;
        row1[0] = bgra; row1[1] = bgra;
    } else {
        for (int sy = 0; sy < s; sy++) {
            uint32_t *row = row0 + (size_t)sy * (size_t)g_hires_w;
            for (int sx = 0; sx < s; sx++) row[sx] = bgra;
        }
    }
}

static void fill_vram_and_hires_wrapped(int x, int y, int w, int h, uint16_t col555, uint32_t bgra) {
    if (w <= 0 || h <= 0) return;
    int hires = (g_scale > 1 && g_hires_fb != NULL);
    int s = g_scale;
    int hw = g_hires_w;
    for (int dy = 0; dy < h; dy++) {
        int vy = (y + dy) & g_vram_ymask;
        uint16_t *vrow = g_vram + vy * 1024;
        int vx0 = x & 1023;
        if (vx0 + w <= 1024) {
            for (int dx = 0; dx < w; dx++) vrow[vx0 + dx] = col555;
            if (hires) {
                uint32_t *hrow0 = g_hires_fb + (size_t)(vy * s) * (size_t)hw + (size_t)(vx0 * s);
                int sw = w * s;
                for (int i = 0; i < sw; i++) hrow0[i] = bgra;
                for (int sy = 1; sy < s; sy++) {
                    memcpy(hrow0 + (size_t)sy * (size_t)hw, hrow0, (size_t)sw * 4u);
                }
            }
        } else {
            for (int dx = 0; dx < w; dx++) {
                int vx = (x + dx) & 1023;
                vrow[vx] = col555;
                if (hires) mirror_texel_hires(vx, vy, col555);
            }
        }
    }
}

static void sync_vram_to_hires(void) {
    if (!g_hires_fb || g_scale <= 1) return;
    psx_gpu_init_luts();
    int s = g_scale;
    int w = g_hires_w;
    for (int y = 0; y < g_vram_h; y++) {
        const uint16_t *src = g_vram + y * 1024;
        uint32_t *dst0 = g_hires_fb + (size_t)(y * s) * (size_t)w;
        for (int x = 0; x < 1024; x++) {
            uint32_t c = g_c555_to_bgra[src[x]];
            int bx = x * s;
            for (int sx = 0; sx < s; sx++) dst0[bx + sx] = c;
        }
        for (int sy = 1; sy < s; sy++) {
            memcpy(dst0 + (size_t)sy * (size_t)w, dst0, (size_t)w * 4u);
        }
    }
}

void psx_gpu_set_vram_2mb(int enable) {
    int want = enable ? 1 : 0;
    if (want == g_vram_2mb) return;
    g_vram_2mb = want;
    g_vram_h = g_vram_2mb ? 1024 : 512;
    g_vram_ymask = g_vram_h - 1;
    if (g_draw_y2 == 511 && g_vram_2mb) g_draw_y2 = 1023;
    else if (g_draw_y2 > g_vram_ymask) g_draw_y2 = g_vram_ymask;
    if (g_scale > 1) {
        int prev_scale = g_scale;
        g_scale = 1;
        free(g_hires_fb);
        g_hires_fb = NULL;
        psx_gpu_set_scale(prev_scale);
    }
    printf("[PSX-GPU] VRAM mode set to %s (1024x%d)\n", g_vram_2mb ? "2MB (System 11/12)" : "1MB (PS1)", g_vram_h);
    fflush(stdout);
}

void psx_gpu_set_scale(int scale) {
    psx_gpu_init_luts();
    if (scale < 1) scale = 1;
    if (scale > 4) scale = 4;
    if (scale == g_scale && (scale == 1 || g_hires_fb != NULL)) return;
    g_scale = scale;
    free(g_hires_fb);
    g_hires_fb = NULL;
    g_hires_w = 0;
    g_hires_h = 0;
    if (scale > 1) {
        g_hires_w = 1024 * scale;
        g_hires_h = g_vram_h * scale;
        g_hires_fb = (uint32_t *)calloc((size_t)g_hires_w * (size_t)g_hires_h, sizeof(uint32_t));
        if (!g_hires_fb) {
            g_scale = 1;
            g_hires_w = g_hires_h = 0;
            return;
        }
        sync_vram_to_hires();
    }
    printf("[PSX-GPU] Internal resolution scale set to %dx (%dx%d VRAM buffer)\n",
           g_scale, g_scale > 1 ? g_hires_w : 1024, g_scale > 1 ? g_hires_h : g_vram_h);
    fflush(stdout);
}

int psx_gpu_get_scale(void) {
    return g_scale;
}

int psx_gpu_is_disp_disabled(void) { return g_disp_disabled; }
int psx_gpu_is_rgb24(void)         { return g_disp_rgb24; }
int psx_gpu_get_vram_h(void)       { return g_vram_h; }

int psx_gpu_get_hires_display(const uint32_t **out_bgra, int *w, int *h, int *stride_px, int *ox, int *oy) {
    if (g_disp_rgb24 || g_disp_disabled) return 0;
    if (g_use_tween_display && g_tween_ready && g_tween_fb) {
        if (out_bgra)  *out_bgra  = g_tween_fb;
        if (w)         *w         = g_tween_disp_w * g_tween_scale;
        if (h)         *h         = g_tween_disp_h * g_tween_scale;
        if (stride_px) *stride_px = g_tween_w;
        if (ox)        *ox        = g_tween_disp_x * g_tween_scale;
        if (oy)        *oy        = g_tween_disp_y * g_tween_scale;
        return 1;
    }
    if (g_scale <= 1 || !g_hires_fb) return 0;
    if (out_bgra)  *out_bgra  = g_hires_fb;
    if (w)         *w         = g_disp_w * g_scale;
    if (h)         *h         = g_disp_h * g_scale;
    if (stride_px) *stride_px = g_hires_w;
    if (ox)        *ox        = g_disp_x * g_scale;
    if (oy)        *oy        = g_disp_y * g_scale;
    return 1;
}

void psx_gpu_init(void) {
    psx_gpu_init_luts();
    g_gpu_diag = -1;
    diag_init();
    g_diag_area0 = g_diag_clipped = 0;
    g_diag_env_logs = g_diag_gp1_logs = g_diag_load_logs = 0;
    g_diag_active = 0;
    memset(g_diag_depth, 0, sizeof(g_diag_depth));
    memset(g_diag_tpage_cnt, 0, sizeof(g_diag_tpage_cnt));
    memset(g_diag_cmd_cnt, 0, sizeof(g_diag_cmd_cnt));
    memset(g_vram, 0, sizeof(g_vram));
    if (g_hires_fb) memset(g_hires_fb, 0, (size_t)g_hires_w * (size_t)g_hires_h * sizeof(uint32_t));
    g_dma2_madr = g_dma2_bcr = 0;
    g_draw_x1 = 0; g_draw_y1 = 0; g_draw_x2 = 1023; g_draw_y2 = g_vram_ymask;
    g_off_x = 0; g_off_y = 0;
    g_disp_x = 0; g_disp_y = 0; g_disp_w = 368; g_disp_h = 240;
    g_disp_disabled = 0;
    g_disp_rgb24 = 0;
    g_texpage = 0;
    g_tw_mask_x = g_tw_mask_y = g_tw_off_x = g_tw_off_y = 0;
    g_cmd_len = g_cmd_expected = 0;
    g_poly_active = 0;
    g_vram_tx_active = 0;
    g_vram_rx_active = 0;
    g_ot_count = g_vram_uploads = g_prim_count = 0;
    psx_gpu_reset_tween();
}

uint32_t psx_gpu_get_ot_count(void)     { return g_ot_count; }
uint32_t psx_gpu_get_vram_uploads(void) { return g_vram_uploads; }
uint32_t psx_gpu_get_prim_count(void)   { return g_prim_count; }

static inline int sign11(uint32_t v) {
    v &= 0x7FFu;
    return (v & 0x400u) ? (int)(v | 0xFFFFF800u) : (int)v;
}

static inline void put_pixel_1x(int x, int y, uint16_t col) {
    if (x < g_draw_x1 || x > g_draw_x2 || y < g_draw_y1 || y > g_draw_y2) return;
    if ((unsigned)x < 1024u && (unsigned)y < (unsigned)g_vram_h) {
        g_vram[y * 1024 + x] = col;
    }
}

static inline uint32_t blend_semi_bgra(uint32_t bg, uint32_t fg, uint32_t tpage) {
    int abr = (int)((tpage >> 5) & 3u);
    int br = (int)((bg >> 16) & 255u), bgc = (int)((bg >> 8) & 255u), bb = (int)(bg & 255u);
    int fr = (int)((fg >> 16) & 255u), fgc = (int)((fg >> 8) & 255u), fb = (int)(fg & 255u);
    int r, g, b;
    if (abr == 0)      { r = (br + fr) >> 1; g = (bgc + fgc) >> 1; b = (bb + fb) >> 1; }
    else if (abr == 1) { r = br + fr; g = bgc + fgc; b = bb + fb; }
    else if (abr == 2) { r = br - fr; g = bgc - fgc; b = bb - fb; }
    else               { r = br + (fr >> 2); g = bgc + (fgc >> 2); b = bb + (fb >> 2); }
    return rgb888_to_bgra(r, g, b);
}

static inline uint16_t sample_tex(int u, int v, uint32_t tpage, uint32_t clut) {
    int tx = (int)(tpage & 0xFu) * 64;
    int ty = tpage_y_base(tpage);
    int depth = (int)((tpage >> 7) & 3u);
    int cx = (int)(clut & 0x3Fu) * 16;
    int cy = clut_y_base(clut);
    u &= 0xFF; v &= 0xFF;
    u = (u & ~g_tw_mask_x) | (g_tw_off_x & g_tw_mask_x);
    v = (v & ~g_tw_mask_y) | (g_tw_off_y & g_tw_mask_y);
    int vy = (ty + v) & g_vram_ymask;

    if (depth == 0) { /* 4bpp */
        int vx = (tx + (u >> 2)) & 1023;
        uint16_t word = g_vram[vy * 1024 + vx];
        int idx = (word >> ((u & 3) << 2)) & 0xF;
        return g_vram[(cy & g_vram_ymask) * 1024 + ((cx + idx) & 1023)];
    } else if (depth == 1) { /* 8bpp */
        int vx = (tx + (u >> 1)) & 1023;
        uint16_t word = g_vram[vy * 1024 + vx];
        int idx = (word >> ((u & 1) << 3)) & 0xFF;
        return g_vram[(cy & g_vram_ymask) * 1024 + ((cx + idx) & 1023)];
    } else { /* 15bpp direct */
        int vx = (tx + u) & 1023;
        return g_vram[vy * 1024 + vx];
    }
}

static inline uint16_t modulate_tex(uint16_t tex, int r, int g, int b, int raw_tex) {
    if (raw_tex) return tex;
    int tr = (tex & 31) << 3;
    int tg = ((tex >> 5) & 31) << 3;
    int tb = ((tex >> 10) & 31) << 3;
    return rgb888_to_555((tr * r) >> 7, (tg * g) >> 7, (tb * b) >> 7);
}

static inline uint32_t modulate_tex_bgra(uint16_t tex, int r, int g, int b, int raw_tex) {
    if (raw_tex) return g_c555_to_bgra[tex];
    int tr = g_c5_to_8[tex & 31u];
    int tg = g_c5_to_8[(tex >> 5) & 31u];
    int tb = g_c5_to_8[(tex >> 10) & 31u];
    return rgb888_to_bgra((tr * r) >> 7, (tg * g) >> 7, (tb * b) >> 7);
}

static inline uint16_t blend_semi(uint16_t bg, uint16_t fg, uint32_t tpage) {
    int abr = (int)((tpage >> 5) & 3u);
    int br = bg & 31, bgc = (bg >> 5) & 31, bb = (bg >> 10) & 31;
    int fr = fg & 31, fgc = (fg >> 5) & 31, fb = (fg >> 10) & 31;
    int r = fr, g = fgc, b = fb;
    if (abr == 0)      { r = (br + fr) >> 1; g = (bgc + fgc) >> 1; b = (bb + fb) >> 1; }
    else if (abr == 1) { r = br + fr; g = bgc + fgc; b = bb + fb; }
    else if (abr == 2) { r = br - fr; g = bgc - fgc; b = bb - fb; }
    else               { r = br + (fr >> 2); g = bgc + (fgc >> 2); b = bb + (fb >> 2); }
    if (r < 0) r = 0; else if (r > 31) r = 31;
    if (g < 0) g = 0; else if (g > 31) g = 31;
    if (b < 0) b = 0; else if (b > 31) b = 31;
    return (uint16_t)(r | (g << 5) | (b << 10));
}

static void draw_rect_pass(int x, int y, int w, int h, uint32_t rgb, int textured, int raw_tex,
                           int semi_trans, int u0, int v0, uint32_t clut, int scale) {
    if (w <= 0 || h <= 0) return;
    int r = (int)(rgb & 0xFF), g = (int)((rgb >> 8) & 0xFF), b = (int)((rgb >> 16) & 0xFF);
    x += g_off_x;
    y += g_off_y;

    /* Pre-clip rect against draw window & VRAM bounds */
    int dx0 = 0, dy0 = 0, dx1 = w, dy1 = h;
    int cx1 = g_draw_x1 < 0 ? 0 : g_draw_x1;
    int cy1 = g_draw_y1 < 0 ? 0 : g_draw_y1;
    int cx2 = g_draw_x2 > 1023 ? 1023 : g_draw_x2;
    int cy2 = g_draw_y2 > g_vram_ymask ? g_vram_ymask : g_draw_y2;
    if (x + dx0 < cx1) dx0 = cx1 - x;
    if (y + dy0 < cy1) dy0 = cy1 - y;
    if (x + dx1 - 1 > cx2) dx1 = cx2 - x + 1;
    if (y + dy1 - 1 > cy2) dy1 = cy2 - y + 1;
    if (dx0 >= dx1 || dy0 >= dy1) return;

    if (scale > 1) {
        int s = scale;
        int hw = g_hires_w;
        uint32_t flat_bgra = rgb888_to_bgra(r, g, b);
        if (!textured) {
            int cw = (dx1 - dx0) * s;
            int bx = (x + dx0) * s;
            if (!semi_trans) {
                for (int dy = dy0; dy < dy1; dy++) {
                    uint32_t *row0 = g_hires_fb + (size_t)((y + dy) * s) * (size_t)hw + (size_t)bx;
                    for (int i = 0; i < cw; i++) row0[i] = flat_bgra;
                    for (int sy = 1; sy < s; sy++) {
                        memcpy(row0 + (size_t)sy * (size_t)hw, row0, (size_t)cw * 4u);
                    }
                }
            } else {
                for (int dy = dy0; dy < dy1; dy++) {
                    int by = (y + dy) * s;
                    for (int sy = 0; sy < s; sy++) {
                        uint32_t *row = g_hires_fb + (size_t)(by + sy) * (size_t)hw + (size_t)bx;
                        for (int i = 0; i < cw; i++) row[i] = blend_semi_bgra(row[i], flat_bgra, g_texpage);
                    }
                }
            }
            return;
        }
        /* Textured rect at hires */
        for (int dy = dy0; dy < dy1; dy++) {
            int by = (y + dy) * s;
            uint32_t *hrow0 = g_hires_fb + (size_t)by * (size_t)hw;
            for (int dx = dx0; dx < dx1; dx++) {
                uint16_t t = sample_tex(u0 + dx, v0 + dy, g_texpage, clut);
                if (t == 0) continue;
                uint32_t col = modulate_tex_bgra(t, r, g, b, raw_tex);
                int do_semi = (semi_trans && (t & 0x8000u));
                int bx = (x + dx) * s;
                if (do_semi) {
                    for (int sy = 0; sy < s; sy++) {
                        uint32_t *row = hrow0 + (size_t)sy * (size_t)hw + (size_t)bx;
                        for (int sx = 0; sx < s; sx++) row[sx] = blend_semi_bgra(row[sx], col, g_texpage);
                    }
                } else if (s == 2) {
                    hrow0[bx] = col; hrow0[bx + 1] = col;
                    uint32_t *hrow1 = hrow0 + hw;
                    hrow1[bx] = col; hrow1[bx + 1] = col;
                } else {
                    for (int sy = 0; sy < s; sy++) {
                        uint32_t *row = hrow0 + (size_t)sy * (size_t)hw + (size_t)bx;
                        for (int sx = 0; sx < s; sx++) row[sx] = col;
                    }
                }
            }
        }
        return;
    }

    uint16_t flat_col = rgb888_to_555(r, g, b);
    if (!textured && !semi_trans) {
        for (int dy = dy0; dy < dy1; dy++) {
            uint16_t *vrow = g_vram + (y + dy) * 1024 + x;
            for (int dx = dx0; dx < dx1; dx++) vrow[dx] = flat_col;
        }
        return;
    }
    for (int dy = dy0; dy < dy1; dy++) {
        uint16_t *vrow = g_vram + (y + dy) * 1024 + x;
        for (int dx = dx0; dx < dx1; dx++) {
            uint16_t col;
            int do_semi = semi_trans;
            if (textured) {
                uint16_t t = sample_tex(u0 + dx, v0 + dy, g_texpage, clut);
                if (t == 0) continue;
                col = modulate_tex(t, r, g, b, raw_tex);
                if ((t & 0x8000u) == 0) do_semi = 0;
            } else {
                col = flat_col;
            }
            vrow[dx] = do_semi ? blend_semi(vrow[dx], col, g_texpage) : col;
        }
    }
}

// Draw the high-resolution view before writing to native VRAM. Texture reads
// during that pass must see the same VRAM the native pass will start from.
static void draw_rect(int x, int y, int w, int h, uint32_t rgb, int textured, int raw_tex,
                      int semi_trans, int u0, int v0, uint32_t clut) {
    if (g_scale > 1 && g_hires_fb) {
        draw_rect_pass(x, y, w, h, rgb, textured, raw_tex, semi_trans, u0, v0, clut, g_scale);
    }
    draw_rect_pass(x, y, w, h, rgb, textured, raw_tex, semi_trans, u0, v0, clut, 1);
}

static void draw_line_pass(int x0, int y0, int r0, int g0, int b0,
                           int x1, int y1, int r1, int g1, int b1, int semi_trans, int s) {
    /* Hardware PS1 GPU limit: discard lines spanning >= 1024 horizontally or >= 512 vertically */
    if (abs(x1 - x0) >= 1024 || abs(y1 - y0) >= 512) return;
    x0 *= s; y0 *= s; x1 *= s; y1 *= s;
    int cx1 = g_draw_x1 * s, cy1 = g_draw_y1 * s;
    int cx2 = g_draw_x2 * s + (s - 1), cy2 = g_draw_y2 * s + (s - 1);
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    int steps = dx > -dy ? dx : -dy;
    int step = 0;
    for (;;) {
        int r = steps > 0 ? (r0 + (r1 - r0) * step / steps) : r0;
        int g = steps > 0 ? (g0 + (g1 - g0) * step / steps) : g0;
        int b = steps > 0 ? (b0 + (b1 - b0) * step / steps) : b0;
        if (x0 >= cx1 && x0 <= cx2 && y0 >= cy1 && y0 <= cy2) {
            if (s > 1) {
                if ((unsigned)x0 < (unsigned)g_hires_w && (unsigned)y0 < (unsigned)g_hires_h) {
                    uint32_t col = rgb888_to_bgra(r, g, b);
                    uint32_t *dst = &g_hires_fb[(size_t)y0 * (size_t)g_hires_w + (size_t)x0];
                    *dst = semi_trans ? blend_semi_bgra(*dst, col, g_texpage) : col;
                }
            } else {
                uint16_t col = rgb888_to_555(r, g, b);
                if (semi_trans && (unsigned)x0 < 1024u && (unsigned)y0 < (unsigned)g_vram_h) {
                    col = blend_semi(g_vram[y0 * 1024 + x0], col, g_texpage);
                }
                put_pixel_1x(x0, y0, col);
            }
        }
        if (x0 == x1 && y0 == y1) break;
        int e2 = err * 2;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
        step++;
        if (step > 8192) break;
    }
}

static void draw_line(int x0, int y0, int r0, int g0, int b0,
                      int x1, int y1, int r1, int g1, int b1, int semi_trans) {
    if (g_scale > 1 && g_hires_fb) {
        draw_line_pass(x0, y0, r0, g0, b0, x1, y1, r1, g1, b1, semi_trans, g_scale);
    }
    draw_line_pass(x0, y0, r0, g0, b0, x1, y1, r1, g1, b1, semi_trans, 1);
}

typedef struct {
    int x, y;
    int r, g, b;
    int u, v;
} GpuVert;

static inline int64_t edge_fn(int ax, int ay, int bx, int by, int cx, int cy) {
    return (int64_t)(cx - ax) * (int64_t)(by - ay) - (int64_t)(cy - ay) * (int64_t)(bx - ax);
}

static inline uint16_t sample_tex_fast(int u, int v, int tx, int ty, int depth, int cx, int cy) {
    u &= 0xFF;
    v &= 0xFF;
    if (g_tw_mask_x) u = (u & ~g_tw_mask_x) | (g_tw_off_x & g_tw_mask_x);
    if (g_tw_mask_y) v = (v & ~g_tw_mask_y) | (g_tw_off_y & g_tw_mask_y);
    int vy = (ty + v) & g_vram_ymask;
    if (depth == 0) {
        uint16_t word = g_vram[vy * 1024 + ((tx + (u >> 2)) & 1023)];
        int idx = (word >> ((u & 3) << 2)) & 0xF;
        return g_vram[cy + ((cx + idx) & 1023)];
    } else if (depth == 1) {
        uint16_t word = g_vram[vy * 1024 + ((tx + (u >> 1)) & 1023)];
        int idx = (word >> ((u & 1) << 3)) & 0xFF;
        return g_vram[cy + ((cx + idx) & 1023)];
    }
    return g_vram[vy * 1024 + ((tx + u) & 1023)];
}

/* Compute exact horizontal span [k_lo, k_hi] (relative to minx) where w_row + a*k >= 0 for all 3 edges */
static inline int clip_scanline_span(int64_t w0, int64_t a0,
                                     int64_t w1, int64_t a1,
                                     int64_t w2, int64_t a2,
                                     int max_k, int *out_lo, int *out_hi) {
    int64_t lo = 0, hi = (int64_t)max_k;
    int64_t ws[3] = { w0, w1, w2 };
    int64_t as[3] = { a0, a1, a2 };
    for (int i = 0; i < 3; i++) {
        int64_t a = as[i], w = ws[i];
        if (a > 0) {
            if (w < 0) {
                int64_t need = (-w + a - 1) / a;
                if (need > lo) lo = need;
            }
        } else if (a < 0) {
            if (w < 0) return 0;
            int64_t lim = w / (-a);
            if (lim < hi) hi = lim;
        } else {
            if (w < 0) return 0;
        }
        if (lo > hi) return 0;
    }
    *out_lo = (int)lo;
    *out_hi = (int)hi;
    return 1;
}

static void draw_tri_pass(GpuVert v0, GpuVert v1, GpuVert v2, int textured, int raw_tex,
                          int semi_trans, uint32_t tpage, uint32_t clut, int s) {
    /* Hardware PS1 GPU limit: discard polygons spanning >= 1024 horizontally or >= 512 vertically (native 1x) */
    int minx0 = v0.x; if (v1.x < minx0) minx0 = v1.x; if (v2.x < minx0) minx0 = v2.x;
    int maxx0 = v0.x; if (v1.x > maxx0) maxx0 = v1.x; if (v2.x > maxx0) maxx0 = v2.x;
    int miny0 = v0.y; if (v1.y < miny0) miny0 = v1.y; if (v2.y < miny0) miny0 = v2.y;
    int maxy0 = v0.y; if (v1.y > maxy0) maxy0 = v1.y; if (v2.y > maxy0) maxy0 = v2.y;
    if ((maxx0 - minx0) >= 1024 || (maxy0 - miny0) >= 512) {
        if (g_diag_active) g_diag_clipped++;
        return;
    }

    int hires = s > 1;
    if (hires) {
        v0.x *= s; v0.y *= s;
        v1.x *= s; v1.y *= s;
        v2.x *= s; v2.y *= s;
    }

    int64_t area = edge_fn(v0.x, v0.y, v1.x, v1.y, v2.x, v2.y);
    if (area == 0) {
        if (g_diag_active) g_diag_area0++;
        return;
    }
    if (area < 0) {
        GpuVert tmp = v1; v1 = v2; v2 = tmp;
        area = -area;
    }

    int minx = v0.x; if (v1.x < minx) minx = v1.x; if (v2.x < minx) minx = v2.x;
    int maxx = v0.x; if (v1.x > maxx) maxx = v1.x; if (v2.x > maxx) maxx = v2.x;
    int miny = v0.y; if (v1.y < miny) miny = v1.y; if (v2.y < miny) miny = v2.y;
    int maxy = v0.y; if (v1.y > maxy) maxy = v1.y; if (v2.y > maxy) maxy = v2.y;

    int cx1 = g_draw_x1 * s, cy1 = g_draw_y1 * s;
    int cx2 = g_draw_x2 * s + (s - 1), cy2 = g_draw_y2 * s + (s - 1);
    int fbw = hires ? g_hires_w : 1024;
    int fbh = hires ? g_hires_h : g_vram_h;

    if (minx < cx1) minx = cx1; if (minx < 0) minx = 0;
    if (maxx > cx2) maxx = cx2; if (maxx >= fbw) maxx = fbw - 1;
    if (miny < cy1) miny = cy1; if (miny < 0) miny = 0;
    if (maxy > cy2) maxy = cy2; if (maxy >= fbh) maxy = fbh - 1;
    if (minx > maxx || miny > maxy) {
        if (g_diag_active) g_diag_clipped++;
        return;
    }
    if (g_diag_active && textured) {
        g_diag_depth[(tpage >> 7) & 3u]++;
        g_diag_tpage_cnt[tpage & 31u]++;
    }

    int64_t a0 = (int64_t)(v2.y - v1.y), b0 = (int64_t)(v1.x - v2.x);
    int64_t a1 = (int64_t)(v0.y - v2.y), b1 = (int64_t)(v2.x - v0.x);
    int64_t a2 = (int64_t)(v1.y - v0.y), b2 = (int64_t)(v0.x - v1.x);

    int64_t w0_row = edge_fn(v1.x, v1.y, v2.x, v2.y, minx, miny);
    int64_t w1_row = edge_fn(v2.x, v2.y, v0.x, v0.y, minx, miny);
    int64_t w2_row = edge_fn(v0.x, v0.y, v1.x, v1.y, minx, miny);

    double inv_a = 65536.0 / (double)area;
    int flat_color = (v0.r == v1.r && v1.r == v2.r &&
                      v0.g == v1.g && v1.g == v2.g &&
                      v0.b == v1.b && v1.b == v2.b);

    int32_t dr_dx = 0, dg_dx = 0, db_dx = 0;
    int32_t dr_dy = 0, dg_dy = 0, db_dy = 0;
    int32_t r_row = v0.r << 16, g_row = v0.g << 16, b_row = v0.b << 16;
    if (!flat_color) {
        dr_dx = (int32_t)((a0 * v0.r + a1 * v1.r + a2 * v2.r) * inv_a);
        dg_dx = (int32_t)((a0 * v0.g + a1 * v1.g + a2 * v2.g) * inv_a);
        db_dx = (int32_t)((a0 * v0.b + a1 * v1.b + a2 * v2.b) * inv_a);
        dr_dy = (int32_t)((b0 * v0.r + b1 * v1.r + b2 * v2.r) * inv_a);
        dg_dy = (int32_t)((b0 * v0.g + b1 * v1.g + b2 * v2.g) * inv_a);
        db_dy = (int32_t)((b0 * v0.b + b1 * v1.b + b2 * v2.b) * inv_a);
        r_row = (int32_t)((w0_row * v0.r + w1_row * v1.r + w2_row * v2.r) * inv_a);
        g_row = (int32_t)((w0_row * v0.g + w1_row * v1.g + w2_row * v2.g) * inv_a);
        b_row = (int32_t)((w0_row * v0.b + w1_row * v1.b + w2_row * v2.b) * inv_a);
    }

    int32_t du_dx = 0, dv_dx = 0, du_dy = 0, dv_dy = 0, u_row = 0, v_row = 0;
    int tx = 0, ty = 0, depth = 0, cx = 0, cy = 0;
    if (textured) {
        du_dx = (int32_t)((a0 * v0.u + a1 * v1.u + a2 * v2.u) * inv_a);
        dv_dx = (int32_t)((a0 * v0.v + a1 * v1.v + a2 * v2.v) * inv_a);
        du_dy = (int32_t)((b0 * v0.u + b1 * v1.u + b2 * v2.u) * inv_a);
        dv_dy = (int32_t)((b0 * v0.v + b1 * v1.v + b2 * v2.v) * inv_a);
        u_row = (int32_t)((w0_row * v0.u + w1_row * v1.u + w2_row * v2.u) * inv_a);
        v_row = (int32_t)((w0_row * v0.v + w1_row * v1.v + w2_row * v2.v) * inv_a);
        tx = (int)(tpage & 0xFu) * 64;
        ty = tpage_y_base(tpage);
        depth = (int)((tpage >> 7) & 3u);
        cx = (int)(clut & 0x3Fu) * 16;
        cy = clut_y_base(clut) * 1024;
    }

    int max_k = maxx - minx;

    if (hires) {
        /* Fast Path 1: Untextured hires triangle */
        if (!textured) {
            if (flat_color) {
                uint32_t col = rgb888_to_bgra(v0.r, v0.g, v0.b);
                for (int py = miny; py <= maxy; py++) {
                    int k0, k1;
                    if (clip_scanline_span(w0_row, a0, w1_row, a1, w2_row, a2, max_k, &k0, &k1)) {
                        uint32_t *row = g_hires_fb + (size_t)py * (size_t)fbw + (size_t)(minx + k0);
                        int n = k1 - k0 + 1;
                        if (!semi_trans) {
                            for (int i = 0; i < n; i++) row[i] = col;
                        } else {
                            for (int i = 0; i < n; i++) row[i] = blend_semi_bgra(row[i], col, tpage);
                        }
                    }
                    w0_row += b0; w1_row += b1; w2_row += b2;
                }
            } else {
                for (int py = miny; py <= maxy; py++) {
                    int k0, k1;
                    if (clip_scanline_span(w0_row, a0, w1_row, a1, w2_row, a2, max_k, &k0, &k1)) {
                        uint32_t *row = g_hires_fb + (size_t)py * (size_t)fbw + (size_t)(minx + k0);
                        int32_t r = r_row + k0 * dr_dx;
                        int32_t g = g_row + k0 * dg_dx;
                        int32_t b = b_row + k0 * db_dx;
                        int n = k1 - k0 + 1;
                        if (!semi_trans) {
                            for (int i = 0; i < n; i++) {
                                row[i] = rgb888_to_bgra(r >> 16, g >> 16, b >> 16);
                                r += dr_dx; g += dg_dx; b += db_dx;
                            }
                        } else {
                            for (int i = 0; i < n; i++) {
                                uint32_t col = rgb888_to_bgra(r >> 16, g >> 16, b >> 16);
                                row[i] = blend_semi_bgra(row[i], col, tpage);
                                r += dr_dx; g += dg_dx; b += db_dx;
                            }
                        }
                    }
                    w0_row += b0; w1_row += b1; w2_row += b2;
                    r_row += dr_dy; g_row += dg_dy; b_row += db_dy;
                }
            }
            return;
        }

        /* Fast Path 2: 4bpp textured hires with no texture window (90%+ of PS1 3D geometry) */
        if (depth == 0 && g_tw_mask_x == 0 && g_tw_mask_y == 0) {
            const uint16_t *clut_row = g_vram + cy;
            if (raw_tex || flat_color) {
                uint32_t clut_col[16];
                uint8_t  clut_mode[16]; /* 0=transparent, 1=opaque, 2=semi */
                for (int i = 0; i < 16; i++) {
                    uint16_t t = clut_row[(cx + i) & 1023];
                    if (t == 0) {
                        clut_mode[i] = 0;
                        clut_col[i] = 0;
                    } else {
                        clut_col[i] = modulate_tex_bgra(t, v0.r, v0.g, v0.b, raw_tex);
                        clut_mode[i] = (semi_trans && (t & 0x8000u)) ? 2 : 1;
                    }
                }
                for (int py = miny; py <= maxy; py++) {
                    int k0, k1;
                    if (clip_scanline_span(w0_row, a0, w1_row, a1, w2_row, a2, max_k, &k0, &k1)) {
                        uint32_t *row = g_hires_fb + (size_t)py * (size_t)fbw + (size_t)(minx + k0);
                        int32_t u = u_row + k0 * du_dx;
                        int32_t v = v_row + k0 * dv_dx;
                        int n = k1 - k0 + 1;
                        if (!semi_trans) {
                            for (int i = 0; i < n; i++) {
                                int ui = (u >> 16) & 0xFF;
                                int vi = (v >> 16) & 0xFF;
                                uint16_t word = g_vram[((ty + vi) & g_vram_ymask) * 1024 + ((tx + (ui >> 2)) & 1023)];
                                int idx = (word >> ((ui & 3) << 2)) & 0xF;
                                if (clut_mode[idx]) row[i] = clut_col[idx];
                                u += du_dx; v += dv_dx;
                            }
                        } else {
                            for (int i = 0; i < n; i++) {
                                int ui = (u >> 16) & 0xFF;
                                int vi = (v >> 16) & 0xFF;
                                uint16_t word = g_vram[((ty + vi) & g_vram_ymask) * 1024 + ((tx + (ui >> 2)) & 1023)];
                                int idx = (word >> ((ui & 3) << 2)) & 0xF;
                                uint8_t m = clut_mode[idx];
                                if (m == 1) row[i] = clut_col[idx];
                                else if (m == 2) row[i] = blend_semi_bgra(row[i], clut_col[idx], tpage);
                                u += du_dx; v += dv_dx;
                            }
                        }
                    }
                    w0_row += b0; w1_row += b1; w2_row += b2;
                    u_row += du_dy; v_row += dv_dy;
                }
                return;
            } else {
                /* Gouraud-shaded 4bpp: pre-unpack 16 CLUT RGB888 entries once per triangle */
                int clut_r[16], clut_g[16], clut_b[16];
                uint8_t clut_mode[16];
                for (int i = 0; i < 16; i++) {
                    uint16_t t = clut_row[(cx + i) & 1023];
                    if (t == 0) {
                        clut_mode[i] = 0;
                        clut_r[i] = clut_g[i] = clut_b[i] = 0;
                    } else {
                        clut_r[i] = g_c5_to_8[t & 31u];
                        clut_g[i] = g_c5_to_8[(t >> 5) & 31u];
                        clut_b[i] = g_c5_to_8[(t >> 10) & 31u];
                        clut_mode[i] = (semi_trans && (t & 0x8000u)) ? 2 : 1;
                    }
                }
                for (int py = miny; py <= maxy; py++) {
                    int k0, k1;
                    if (clip_scanline_span(w0_row, a0, w1_row, a1, w2_row, a2, max_k, &k0, &k1)) {
                        uint32_t *row = g_hires_fb + (size_t)py * (size_t)fbw + (size_t)(minx + k0);
                        int32_t r = r_row + k0 * dr_dx;
                        int32_t g = g_row + k0 * dg_dx;
                        int32_t b = b_row + k0 * db_dx;
                        int32_t u = u_row + k0 * du_dx;
                        int32_t v = v_row + k0 * dv_dx;
                        int n = k1 - k0 + 1;
                        if (!semi_trans) {
                            for (int i = 0; i < n; i++) {
                                int ui = (u >> 16) & 0xFF;
                                int vi = (v >> 16) & 0xFF;
                                uint16_t word = g_vram[((ty + vi) & g_vram_ymask) * 1024 + ((tx + (ui >> 2)) & 1023)];
                                int idx = (word >> ((ui & 3) << 2)) & 0xF;
                                if (clut_mode[idx]) {
                                    row[i] = rgb888_to_bgra((clut_r[idx] * (r >> 16)) >> 7,
                                                            (clut_g[idx] * (g >> 16)) >> 7,
                                                            (clut_b[idx] * (b >> 16)) >> 7);
                                }
                                r += dr_dx; g += dg_dx; b += db_dx;
                                u += du_dx; v += dv_dx;
                            }
                        } else {
                            for (int i = 0; i < n; i++) {
                                int ui = (u >> 16) & 0xFF;
                                int vi = (v >> 16) & 0xFF;
                                uint16_t word = g_vram[((ty + vi) & g_vram_ymask) * 1024 + ((tx + (ui >> 2)) & 1023)];
                                int idx = (word >> ((ui & 3) << 2)) & 0xF;
                                uint8_t m = clut_mode[idx];
                                if (m) {
                                    uint32_t col = rgb888_to_bgra((clut_r[idx] * (r >> 16)) >> 7,
                                                                  (clut_g[idx] * (g >> 16)) >> 7,
                                                                  (clut_b[idx] * (b >> 16)) >> 7);
                                    row[i] = (m == 2) ? blend_semi_bgra(row[i], col, tpage) : col;
                                }
                                r += dr_dx; g += dg_dx; b += db_dx;
                                u += du_dx; v += dv_dx;
                            }
                        }
                    }
                    w0_row += b0; w1_row += b1; w2_row += b2;
                    r_row += dr_dy; g_row += dg_dy; b_row += db_dy;
                    u_row += du_dy; v_row += dv_dy;
                }
                return;
            }
        }

        /* General textured hires path (8bpp, 15bpp, or active texture window) */
        for (int py = miny; py <= maxy; py++) {
            int k0, k1;
            if (clip_scanline_span(w0_row, a0, w1_row, a1, w2_row, a2, max_k, &k0, &k1)) {
                uint32_t *row = g_hires_fb + (size_t)py * (size_t)fbw + (size_t)(minx + k0);
                int32_t r = r_row + k0 * dr_dx;
                int32_t g = g_row + k0 * dg_dx;
                int32_t b = b_row + k0 * db_dx;
                int32_t u = u_row + k0 * du_dx;
                int32_t v = v_row + k0 * dv_dx;
                int n = k1 - k0 + 1;
                for (int i = 0; i < n; i++) {
                    uint16_t t = sample_tex_fast(u >> 16, v >> 16, tx, ty, depth, cx, cy);
                    if (t != 0) {
                        uint32_t col = modulate_tex_bgra(t, r >> 16, g >> 16, b >> 16, raw_tex);
                        int do_semi = (semi_trans && (t & 0x8000u));
                        row[i] = do_semi ? blend_semi_bgra(row[i], col, tpage) : col;
                    }
                    r += dr_dx; g += dg_dx; b += db_dx;
                    u += du_dx; v += dv_dx;
                }
            }
            w0_row += b0; w1_row += b1; w2_row += b2;
            r_row += dr_dy; g_row += dg_dy; b_row += db_dy;
            u_row += du_dy; v_row += dv_dy;
        }
        return;
    }

    /* Native 1x VRAM path (scanline-bounded) */
    for (int py = miny; py <= maxy; py++) {
        int k0, k1;
        if (clip_scanline_span(w0_row, a0, w1_row, a1, w2_row, a2, max_k, &k0, &k1)) {
            uint16_t *row = g_vram + py * 1024 + (minx + k0);
            int32_t r = r_row + k0 * dr_dx;
            int32_t g = g_row + k0 * dg_dx;
            int32_t b = b_row + k0 * db_dx;
            int32_t u = u_row + k0 * du_dx;
            int32_t v = v_row + k0 * dv_dx;
            int n = k1 - k0 + 1;
            if (!textured) {
                if (flat_color) {
                    uint16_t col = rgb888_to_555(v0.r, v0.g, v0.b);
                    if (!semi_trans) {
                        for (int i = 0; i < n; i++) row[i] = col;
                    } else {
                        for (int i = 0; i < n; i++) row[i] = blend_semi(row[i], col, tpage);
                    }
                } else {
                    for (int i = 0; i < n; i++) {
                        uint16_t col = rgb888_to_555(r >> 16, g >> 16, b >> 16);
                        row[i] = semi_trans ? blend_semi(row[i], col, tpage) : col;
                        r += dr_dx; g += dg_dx; b += db_dx;
                    }
                }
            } else {
                for (int i = 0; i < n; i++) {
                    uint16_t t = sample_tex_fast(u >> 16, v >> 16, tx, ty, depth, cx, cy);
                    if (t != 0) {
                        uint16_t col = modulate_tex(t, r >> 16, g >> 16, b >> 16, raw_tex);
                        int do_semi = (semi_trans && (t & 0x8000u));
                        row[i] = do_semi ? blend_semi(row[i], col, tpage) : col;
                    }
                    r += dr_dx; g += dg_dx; b += db_dx;
                    u += du_dx; v += dv_dx;
                }
            }
        }
        w0_row += b0; w1_row += b1; w2_row += b2;
        r_row += dr_dy; g_row += dg_dy; b_row += db_dy;
        u_row += du_dy; v_row += dv_dy;
    }
}

static void draw_tri(GpuVert v0, GpuVert v1, GpuVert v2, int textured, int raw_tex,
                     int semi_trans, uint32_t tpage, uint32_t clut) {
    if (g_scale > 1 && g_hires_fb) {
        draw_tri_pass(v0, v1, v2, textured, raw_tex, semi_trans, tpage, clut, g_scale);
    }
    draw_tri_pass(v0, v1, v2, textured, raw_tex, semi_trans, tpage, clut, 1);
}

static int gp0_cmd_words(uint8_t cmd) {
    if (cmd == 0x00 || cmd == 0x01 || cmd == 0x1F) return 1;
    if (cmd == 0x02) return 3; /* Fill Rect */
    if (cmd >= 0x20 && cmd <= 0x3F) {
        int quad = (cmd & 0x08) != 0;
        int gouraud = (cmd & 0x10) != 0;
        int tex = (cmd & 0x04) != 0;
        int n = quad ? 4 : 3;
        return 1 + n + (tex ? n : 0) + (gouraud ? (n - 1) : 0);
    }
    if (cmd >= 0x40 && cmd <= 0x5F) {
        int gouraud = (cmd & 0x10) != 0;
        return gouraud ? 4 : 3;
    }
    if (cmd >= 0x60 && cmd <= 0x7F) {
        int tex = (cmd & 0x04) != 0;
        int var_sz = ((cmd >> 3) & 3) == 0;
        return 2 + (tex ? 1 : 0) + (var_sz ? 1 : 0);
    }
    if (cmd >= 0x80 && cmd <= 0x9F) return 4; /* VRAM->VRAM */
    if (cmd >= 0xA0 && cmd <= 0xBF) return 3; /* CPU->VRAM */
    if (cmd >= 0xC0 && cmd <= 0xDF) return 3; /* VRAM->CPU */
    if (cmd >= 0xE1 && cmd <= 0xE6) return 1; /* Draw env */
    return 1;
}

static void exec_gp0_cmd(void) {
    uint32_t w0 = g_cmd_buf[0];
    uint8_t cmd = (uint8_t)(w0 >> 24);
    if (g_diag_active) g_diag_cmd_cnt[cmd]++;

    if (cmd == 0x02) { /* Fill Rect */
        int x = (int)(g_cmd_buf[1] & 0x3F0u);
        int y = (int)((g_cmd_buf[1] >> 16) & (uint32_t)g_vram_ymask);
        int w = (int)(((g_cmd_buf[2] & 0x3FFu) + 0xFu) & ~0xFu);
        int h = (int)((g_cmd_buf[2] >> 16) & (uint32_t)g_vram_ymask);
        int r = (int)(w0 & 0xFF), g = (int)((w0 >> 8) & 0xFF), b = (int)((w0 >> 16) & 0xFF);
        uint16_t col = rgb888_to_555(r, g, b);
        fill_vram_and_hires_wrapped(x, y, w, h, col, g_c555_to_bgra[col]);
        if (g_tween_enabled && !g_tween_rendering && w >= 200 && h >= 160) {
            g_build_bg_valid = 1;
            g_build_bg_bgra = g_c555_to_bgra[col];
        }
        g_prim_count++;
    } else if (cmd >= 0x20 && cmd <= 0x3F) { /* Polygons */
        int quad = (cmd & 0x08) != 0;
        int gouraud = (cmd & 0x10) != 0;
        int tex = (cmd & 0x04) != 0;
        int semi = (cmd & 0x02) != 0;
        int raw = (cmd & 0x01) != 0;
        int n = quad ? 4 : 3;
        GpuVert v[4];
        uint32_t clut = 0, tpage = g_texpage;
        int idx = 0;
        for (int i = 0; i < n; i++) {
            uint32_t c = (i == 0 || gouraud) ? g_cmd_buf[idx++] : w0;
            uint32_t xy = g_cmd_buf[idx++];
            v[i].r = (int)(c & 0xFF);
            v[i].g = (int)((c >> 8) & 0xFF);
            v[i].b = (int)((c >> 16) & 0xFF);
            v[i].x = sign11(xy & 0xFFFFu) + g_off_x;
            v[i].y = sign11(xy >> 16) + g_off_y;
            v[i].u = v[i].v = 0;
            if (tex) {
                uint32_t uv = g_cmd_buf[idx++];
                v[i].u = (int)(uv & 0xFFu);
                v[i].v = (int)((uv >> 8) & 0xFFu);
                if (i == 0) clut = uv >> 16;
                if (i == 1) { tpage = uv >> 16; g_texpage = tpage; }
            }
        }
        draw_tri(v[0], v[1], v[2], tex, raw, semi, tpage, clut);
        if (quad) draw_tri(v[1], v[2], v[3], tex, raw, semi, tpage, clut);
        if (g_tween_enabled && !g_tween_rendering && !g_disp_rgb24 && g_build_prims && g_build_n < TWEEN_MAX_PRIMS) {
            TweenPrim *tp = &g_build_prims[g_build_n++];
            tp->kind = 1; tp->cmd = cmd;
            tp->tex = (uint8_t)tex; tp->raw = (uint8_t)raw;
            tp->semi = (uint8_t)semi; tp->quad = (uint8_t)quad;
            tp->tpage = tpage & 0xFFFFu; tp->clut = clut & 0xFFFFu;
            tp->dx1 = (int16_t)g_draw_x1; tp->dy1 = (int16_t)g_draw_y1;
            tp->dx2 = (int16_t)g_draw_x2; tp->dy2 = (int16_t)g_draw_y2;
            tp->off_x = (int16_t)g_off_x; tp->off_y = (int16_t)g_off_y;
            tp->tw_mx = (int16_t)g_tw_mask_x; tp->tw_my = (int16_t)g_tw_mask_y;
            tp->tw_ox = (int16_t)g_tw_off_x;  tp->tw_oy = (int16_t)g_tw_off_y;
            tp->w = tp->h = 0;
            uint64_t h = 14695981039346656037ULL;
            h = tween_hash_bytes(h, &tp->kind, 1);
            h = tween_hash_bytes(h, &tp->cmd, 1);
            h = tween_hash_bytes(h, &tp->tpage, 4);
            h = tween_hash_bytes(h, &tp->clut, 4);
            for (int i = 0; i < n; i++) {
                tp->vx[i] = (int16_t)(v[i].x - g_draw_x1);
                tp->vy[i] = (int16_t)(v[i].y - g_draw_y1);
                tp->vu[i] = (uint8_t)v[i].u;
                tp->vv[i] = (uint8_t)v[i].v;
                tp->vr[i] = (uint8_t)v[i].r;
                tp->vg[i] = (uint8_t)v[i].g;
                tp->vb[i] = (uint8_t)v[i].b;
                if (tex) {
                    h = tween_hash_bytes(h, &tp->vu[i], 1);
                    h = tween_hash_bytes(h, &tp->vv[i], 1);
                }
            }
            tp->sig = h;
        }
        if (g_diag_active && g_diag_prim_idx < 30) {
            printf("[DIAG-P#%u] cmd=0x%02X tex=%d raw=%d semi=%d tp=0x%04X cl=0x%04X v0=(%d,%d %d,%d) v1=(%d,%d) v2=(%d,%d) rgb=%06X\n",
                   g_diag_prim_idx, cmd, tex, raw, semi, tpage & 0xFFFFu, clut & 0xFFFFu,
                   v[0].x, v[0].y, v[0].u, v[0].v, v[1].x, v[1].y, v[2].x, v[2].y, w0 & 0xFFFFFFu);
        }
        if (g_diag_active) g_diag_prim_idx++;
        g_prim_count++;
    } else if (cmd >= 0x40 && cmd <= 0x5F) { /* Single lines (polylines handled in gp0_write) */
        int polyline = (cmd & 0x08) != 0;
        if (!polyline) {
            int gouraud = (cmd & 0x10) != 0;
            int semi = (cmd & 0x02) != 0;
            int idx = 0;
            uint32_t c0 = g_cmd_buf[idx++];
            uint32_t xy0 = g_cmd_buf[idx++];
            uint32_t c1 = gouraud ? g_cmd_buf[idx++] : c0;
            uint32_t xy1 = g_cmd_buf[idx++];
            draw_line(sign11(xy0 & 0xFFFFu) + g_off_x, sign11(xy0 >> 16) + g_off_y,
                      (int)(c0 & 0xFF), (int)((c0 >> 8) & 0xFF), (int)((c0 >> 16) & 0xFF),
                      sign11(xy1 & 0xFFFFu) + g_off_x, sign11(xy1 >> 16) + g_off_y,
                      (int)(c1 & 0xFF), (int)((c1 >> 8) & 0xFF), (int)((c1 >> 16) & 0xFF),
                      semi);
        }
        g_prim_count++;
    } else if (cmd >= 0x60 && cmd <= 0x7F) { /* Rectangles / Sprites */
        int tex = (cmd & 0x04) != 0;
        int semi = (cmd & 0x02) != 0;
        int raw = (cmd & 0x01) != 0;
        int sz_mode = (cmd >> 3) & 3;
        int idx = 1;
        uint32_t xy = g_cmd_buf[idx++];
        int x = sign11(xy & 0xFFFFu);
        int y = sign11(xy >> 16);
        int u = 0, v = 0;
        uint32_t clut = 0;
        if (tex) {
            uint32_t uv = g_cmd_buf[idx++];
            u = (int)(uv & 0xFFu);
            v = (int)((uv >> 8) & 0xFFu);
            clut = uv >> 16;
        }
        int w = 1, h = 1;
        if (sz_mode == 0) {
            uint32_t wh = g_cmd_buf[idx++];
            w = (int)(wh & 0x3FFu);
            h = (int)((wh >> 16) & 0x1FFu);
        } else if (sz_mode == 2) { w = h = 8; }
        else if (sz_mode == 3) { w = h = 16; }
        draw_rect(x, y, w, h, w0, tex, raw, semi, u, v, clut);
        if (g_tween_enabled && !g_tween_rendering && !g_disp_rgb24 && g_build_prims && g_build_n < TWEEN_MAX_PRIMS) {
            TweenPrim *tp = &g_build_prims[g_build_n++];
            tp->kind = 2; tp->cmd = cmd;
            tp->tex = (uint8_t)tex; tp->raw = (uint8_t)raw;
            tp->semi = (uint8_t)semi; tp->quad = 0;
            tp->tpage = g_texpage & 0xFFFFu; tp->clut = clut & 0xFFFFu;
            tp->dx1 = (int16_t)g_draw_x1; tp->dy1 = (int16_t)g_draw_y1;
            tp->dx2 = (int16_t)g_draw_x2; tp->dy2 = (int16_t)g_draw_y2;
            tp->off_x = (int16_t)g_off_x; tp->off_y = (int16_t)g_off_y;
            tp->tw_mx = (int16_t)g_tw_mask_x; tp->tw_my = (int16_t)g_tw_mask_y;
            tp->tw_ox = (int16_t)g_tw_off_x;  tp->tw_oy = (int16_t)g_tw_off_y;
            tp->w = (int16_t)w; tp->h = (int16_t)h;
            tp->vx[0] = (int16_t)(x + g_off_x - g_draw_x1);
            tp->vy[0] = (int16_t)(y + g_off_y - g_draw_y1);
            tp->vu[0] = (uint8_t)u; tp->vv[0] = (uint8_t)v;
            tp->vr[0] = (uint8_t)(w0 & 0xFFu);
            tp->vg[0] = (uint8_t)((w0 >> 8) & 0xFFu);
            tp->vb[0] = (uint8_t)((w0 >> 16) & 0xFFu);
            uint64_t hh = 14695981039346656037ULL;
            hh = tween_hash_bytes(hh, &tp->kind, 1);
            hh = tween_hash_bytes(hh, &tp->tpage, 4);
            hh = tween_hash_bytes(hh, &tp->clut, 4);
            hh = tween_hash_bytes(hh, &tp->w, 2);
            hh = tween_hash_bytes(hh, &tp->h, 2);
            hh = tween_hash_bytes(hh, &tp->vu[0], 1);
            hh = tween_hash_bytes(hh, &tp->vv[0], 1);
            tp->sig = hh;
        }
        g_prim_count++;
    } else if (cmd >= 0x80 && cmd <= 0x9F) { /* VRAM->VRAM copy */
        int sx = (int)(g_cmd_buf[1] & 0x3FFu), sy = (int)((g_cmd_buf[1] >> 16) & (uint32_t)g_vram_ymask);
        int dx = (int)(g_cmd_buf[2] & 0x3FFu), dy = (int)((g_cmd_buf[2] >> 16) & (uint32_t)g_vram_ymask);
        int w = (int)(g_cmd_buf[3] & 0xFFFFu); if (w == 0) w = 1024;
        int h = (int)(g_cmd_buf[3] >> 16);     if (h == 0) h = g_vram_h;
        for (int row = 0; row < h; row++) {
            for (int col = 0; col < w; col++) {
                int px = (dx + col) & 1023, py = (dy + row) & g_vram_ymask;
                uint16_t val = g_vram[((sy + row) & g_vram_ymask) * 1024 + ((sx + col) & 1023)];
                g_vram[py * 1024 + px] = val;
                mirror_texel_hires(px, py, val);
            }
        }
    } else if (cmd >= 0xA0 && cmd <= 0xBF) { /* CPU->VRAM upload */
        g_vram_tx_x = (int)(g_cmd_buf[1] & 0x3FFu);
        g_vram_tx_y = (int)((g_cmd_buf[1] >> 16) & (uint32_t)g_vram_ymask);
        g_vram_tx_w = (int)(((g_cmd_buf[2] & 0xFFFFu) - 1u) & 0x3FFu) + 1;
        g_vram_tx_h = (int)(((g_cmd_buf[2] >> 16) - 1u) & (uint32_t)g_vram_ymask) + 1;
        g_vram_tx_cx = 0;
        g_vram_tx_cy = 0;
        g_vram_tx_active = 1;
        g_vram_uploads++;
    } else if (cmd >= 0xC0 && cmd <= 0xDF) { /* VRAM->CPU readback */
        g_vram_rx_x = (int)(g_cmd_buf[1] & 0x3FFu);
        g_vram_rx_y = (int)((g_cmd_buf[1] >> 16) & (uint32_t)g_vram_ymask);
        g_vram_rx_w = (int)(((g_cmd_buf[2] & 0xFFFFu) - 1u) & 0x3FFu) + 1;
        g_vram_rx_h = (int)(((g_cmd_buf[2] >> 16) - 1u) & (uint32_t)g_vram_ymask) + 1;
        g_vram_rx_cx = 0;
        g_vram_rx_cy = 0;
        g_vram_rx_active = 1;
    } else if (cmd == 0xE1) {
        g_texpage = w0 & 0xFFFFFFu;
        if (g_diag_active && g_diag_prim_idx < 60) printf("[DIAG-E1] 0x%06X\n", w0 & 0xFFFFFFu);
    } else if (cmd == 0xE2) {
        g_tw_mask_x = (int)(w0 & 0x1Fu) * 8;
        g_tw_mask_y = (int)((w0 >> 5) & 0x1Fu) * 8;
        g_tw_off_x  = (int)((w0 >> 10) & 0x1Fu) * 8;
        g_tw_off_y  = (int)((w0 >> 15) & 0x1Fu) * 8;
        if (g_diag_active) printf("[DIAG-E2] 0x%06X mask=%dx%d off=%d,%d\n", w0 & 0xFFFFFFu, g_tw_mask_x, g_tw_mask_y, g_tw_off_x, g_tw_off_y);
    } else if (cmd == 0xE3) {
        if ((w0 & 0xFFFFFu) != 0xFFFFFu) {
            g_draw_x1 = (int)(w0 & 0x3FFu);
            g_draw_y1 = (int)((w0 >> 10) & (uint32_t)g_vram_ymask);
        }
        if (g_diag_active) printf("[DIAG-E3] 0x%06X -> (%d,%d)\n", w0 & 0xFFFFFFu, g_draw_x1, g_draw_y1);
    } else if (cmd == 0xE4) {
        if ((w0 & 0xFFFFFu) != 0xFFFFFu) {
            g_draw_x2 = (int)(w0 & 0x3FFu);
            g_draw_y2 = (int)((w0 >> 10) & (uint32_t)g_vram_ymask);
        }
        if (g_diag_active) printf("[DIAG-E4] 0x%06X -> (%d,%d)\n", w0 & 0xFFFFFFu, g_draw_x2, g_draw_y2);
    } else if (cmd == 0xE5) {
        g_off_x = sign11(w0 & 0x7FFu);
        g_off_y = sign11((w0 >> 11) & 0x7FFu);
        if (g_diag_active) printf("[DIAG-E5] 0x%06X -> (%d,%d)\n", w0 & 0xFFFFFFu, g_off_x, g_off_y);
    } else if (cmd == 0xE6) {
        if (g_diag_active) printf("[DIAG-E6] IGNORED 0x%06X\n", w0 & 0xFFFFFFu);
    }
}

static void gp0_write(uint32_t val) {
    if (!g_luts_ready) psx_gpu_init_luts();
    if (g_vram_tx_active) {
        uint16_t p0 = (uint16_t)(val & 0xFFFFu);
        uint16_t p1 = (uint16_t)(val >> 16);
        for (int k = 0; k < 2; k++) {
            uint16_t px = (k == 0) ? p0 : p1;
            int vx = (g_vram_tx_x + g_vram_tx_cx) & 1023;
            int vy = (g_vram_tx_y + g_vram_tx_cy) & g_vram_ymask;
            g_vram[vy * 1024 + vx] = px;
            mirror_texel_hires(vx, vy, px);
            if (++g_vram_tx_cx >= g_vram_tx_w) {
                g_vram_tx_cx = 0;
                if (++g_vram_tx_cy >= g_vram_tx_h) {
                    g_vram_tx_active = 0;
                    return;
                }
            }
        }
        return;
    }

    /* Variable-length GP0 Polyline stream (0x48..0x4F flat, 0x58..0x5F Gouraud) */
    if (g_poly_active) {
        if ((val & 0xF000F000u) == 0x50005000u) {
            g_poly_active = 0;
            g_prim_count++;
            return;
        }
        if (g_poly_gouraud && g_poly_expect_col) {
            g_poly_next_col = val;
            g_poly_expect_col = 0;
            return;
        }
        int nx = sign11(val & 0xFFFFu) + g_off_x;
        int ny = sign11(val >> 16) + g_off_y;
        if (!g_poly_has_prev) {
            g_poly_x = nx;
            g_poly_y = ny;
            g_poly_has_prev = 1;
            if (g_poly_gouraud) g_poly_expect_col = 1;
        } else {
            int nr = g_poly_gouraud ? (int)(g_poly_next_col & 0xFFu) : g_poly_r;
            int ng = g_poly_gouraud ? (int)((g_poly_next_col >> 8) & 0xFFu) : g_poly_g;
            int nb = g_poly_gouraud ? (int)((g_poly_next_col >> 16) & 0xFFu) : g_poly_b;
            draw_line(g_poly_x, g_poly_y, g_poly_r, g_poly_g, g_poly_b,
                      nx, ny, nr, ng, nb, g_poly_semi);
            g_poly_x = nx; g_poly_y = ny;
            g_poly_r = nr; g_poly_g = ng; g_poly_b = nb;
            if (g_poly_gouraud) g_poly_expect_col = 1;
        }
        return;
    }

    if (g_cmd_len == 0) {
        uint8_t cmd = (uint8_t)(val >> 24);
        if (cmd >= 0x40 && cmd <= 0x5F && (cmd & 0x08)) {
            g_poly_active = 1;
            g_poly_gouraud = (cmd & 0x10) != 0;
            g_poly_semi = (cmd & 0x02) != 0;
            g_poly_has_prev = 0;
            g_poly_expect_col = 0;
            g_poly_r = (int)(val & 0xFFu);
            g_poly_g = (int)((val >> 8) & 0xFFu);
            g_poly_b = (int)((val >> 16) & 0xFFu);
            g_poly_next_col = val;
            return;
        }
        g_cmd_expected = gp0_cmd_words(cmd);
    }
    if (g_cmd_len < 32) {
        g_cmd_buf[g_cmd_len++] = val;
    }
    if (g_cmd_len >= g_cmd_expected) {
        exec_gp0_cmd();
        g_cmd_len = 0;
        g_cmd_expected = 0;
    }
}

static void gp1_write(uint32_t val) {
    uint8_t cmd = (uint8_t)(val >> 24);
    if (g_gpu_diag > 0 && g_diag_gp1_logs < 40) {
        g_diag_gp1_logs++;
        printf("[DIAG-GP1] ot=%u cmd=0x%02X val=0x%06X\n", g_ot_count, cmd, val & 0xFFFFFFu);
    }
    if (cmd == 0x00 || cmd == 0x01) {
        g_cmd_len = g_cmd_expected = 0;
        g_poly_active = 0;
        g_vram_tx_active = 0;
        g_vram_rx_active = 0;
    } else if (cmd == 0x03) {
        g_disp_disabled = (int)(val & 1u);
    } else if (cmd == 0x05) {
        g_disp_x = (int)(val & 0x3FFu);
        g_disp_y = (int)((val >> 10) & (uint32_t)g_vram_ymask);
    } else if (cmd == 0x08) {
        static const int hres_tbl[4] = { 256, 320, 512, 640 };
        g_disp_w = (val & 0x40u) ? 368 : hres_tbl[val & 3u];
        g_disp_h = (val & 0x04u) ? 480 : 240;
        g_disp_rgb24 = (val & 0x10u) ? 1 : 0;
    }
}

static uint32_t gpu_read_vram_word(void) {
    if (!g_vram_rx_active) return 0u;
    uint16_t px[2] = { 0u, 0u };
    for (int k = 0; k < 2; k++) {
        if (!g_vram_rx_active) break;
        int vx = (g_vram_rx_x + g_vram_rx_cx) & 1023;
        int vy = (g_vram_rx_y + g_vram_rx_cy) & g_vram_ymask;
        px[k] = g_vram[vy * 1024 + vx];
        if (++g_vram_rx_cx >= g_vram_rx_w) {
            g_vram_rx_cx = 0;
            if (++g_vram_rx_cy >= g_vram_rx_h) {
                g_vram_rx_active = 0;
            }
        }
    }
    return (uint32_t)px[0] | ((uint32_t)px[1] << 16);
}

uint32_t psx_gpu_mmio_r32(uint32_t p) {
    if (p == 0x1F801810u) return gpu_read_vram_word();
    return 0u;
}

void psx_gpu_mmio_w32(PsxCpu *cpu, uint32_t p, uint32_t val) {
    if (p == 0x1F801810u) {
        gp0_write(val);
    } else if (p == 0x1F801814u) {
        gp1_write(val);
    } else if (p == 0x1F8010A0u) {
        g_dma2_madr = val;
    } else if (p == 0x1F8010A4u) {
        g_dma2_bcr = val;
    } else if (p == 0x1F8010E0u) {
        g_dma6_madr = val;
    } else if (p == 0x1F8010E4u) {
        g_dma6_bcr = val;
    } else if (p == 0x1F8010E8u) {
        if ((val & 0x01000000u) == 0) return;
        uint32_t addr = g_dma6_madr & 0x3FFFFCu;
        uint32_t cnt = g_dma6_bcr & 0xFFFFu;
        if (cnt == 0) cnt = 0x10000u;
        for (uint32_t i = 0; i < cnt; i++) {
            uint32_t nxt = (i + 1u == cnt) ? 0x00FFFFFFu : ((addr - 4u) & 0x00FFFFFFu);
            psx_w32(cpu, addr, nxt);
            addr = (addr - 4u) & 0x3FFFFCu;
        }
    } else if (p == 0x1F8010A8u) {
        if ((val & 0x01000000u) == 0) return;
        uint32_t sync_mode = (val >> 9) & 3u;
        uint32_t dir = val & 1u;
        if (dir == 1 && sync_mode == 2) {
            uint32_t cur = g_dma2_madr & 0x3FFFFCu;
            int safety = 0;
            while (cur != 0x00FFFFFFu && safety++ < 65536) {
                uint32_t hdr = psx_r32(cpu, cur);
                uint32_t count = hdr >> 24;
                uint32_t next = hdr & 0x00FFFFFFu;
                for (uint32_t i = 0; i < count; i++) {
                    gp0_write(psx_r32(cpu, cur + 4u + i * 4u));
                }
                if (next == 0x00FFFFFFu || next == cur) break;
                cur = next & 0x3FFFFCu;
            }
            g_ot_count++;
        } else if (dir == 1 && (sync_mode == 1 || sync_mode == 0)) {
            uint32_t bs = g_dma2_bcr & 0xFFFFu;
            uint32_t ba = (sync_mode == 1) ? (g_dma2_bcr >> 16) : 1u;
            if (bs == 0) bs = 0x10000u;
            if (ba == 0) ba = 1u;
            uint32_t total = bs * ba;
            uint32_t cur = g_dma2_madr & 0x3FFFFCu;
            int32_t step = (val & 2u) ? -4 : 4;
            for (uint32_t i = 0; i < total; i++) {
                gp0_write(psx_r32(cpu, cur));
                cur = (cur + (uint32_t)step) & 0x3FFFFCu;
            }
        } else if (dir == 0 && (sync_mode == 1 || sync_mode == 0)) {
            uint32_t bs = g_dma2_bcr & 0xFFFFu;
            uint32_t ba = (sync_mode == 1) ? (g_dma2_bcr >> 16) : 1u;
            if (bs == 0) bs = 0x10000u;
            if (ba == 0) ba = 1u;
            uint32_t total = bs * ba;
            uint32_t cur = g_dma2_madr & 0x3FFFFCu;
            int32_t step = (val & 2u) ? -4 : 4;
            for (uint32_t i = 0; i < total; i++) {
                psx_w32(cpu, cur, gpu_read_vram_word());
                cur = (cur + (uint32_t)step) & 0x3FFFFCu;
            }
        }
    }
}

static void write_ppm_rect(const char *path, int x0, int y0, int w, int h) {
    psx_gpu_init_luts();
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    uint8_t *rowbuf = (uint8_t *)malloc((size_t)w * 3u);
    if (!rowbuf) { fclose(f); return; }
    if (g_disp_rgb24) {
        const uint8_t *vbytes = (const uint8_t *)g_vram;
        int bx0 = (x0 & 1023) * 2;
        for (int y = 0; y < h; y++) {
            int vy = (y0 + y) & g_vram_ymask;
            const uint8_t *srow = vbytes + (size_t)vy * 2048u;
            for (int x = 0; x < w; x++) {
                int bx = bx0 + x * 3;
                rowbuf[x * 3 + 0] = srow[(bx + 0) & 2047];
                rowbuf[x * 3 + 1] = srow[(bx + 1) & 2047];
                rowbuf[x * 3 + 2] = srow[(bx + 2) & 2047];
            }
            fwrite(rowbuf, 1, (size_t)w * 3u, f);
        }
    } else {
        for (int y = 0; y < h; y++) {
            int vy = (y0 + y) & g_vram_ymask;
            for (int x = 0; x < w; x++) {
                uint32_t c = g_c555_to_bgra[g_vram[vy * 1024 + ((x0 + x) & 1023)]];
                rowbuf[x * 3 + 0] = (uint8_t)((c >> 16) & 255u);
                rowbuf[x * 3 + 1] = (uint8_t)((c >> 8) & 255u);
                rowbuf[x * 3 + 2] = (uint8_t)(c & 255u);
            }
            fwrite(rowbuf, 1, (size_t)w * 3u, f);
        }
    }
    free(rowbuf);
    fclose(f);
}

static void write_ppm_hires_rect(const char *path, int x0, int y0, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    uint8_t *rowbuf = (uint8_t *)malloc((size_t)w * 3u);
    if (!rowbuf) { fclose(f); return; }
    for (int y = 0; y < h; y++) {
        int vy = (y0 + y) % g_hires_h;
        const uint32_t *src = g_hires_fb + (size_t)vy * (size_t)g_hires_w;
        for (int x = 0; x < w; x++) {
            uint32_t c = src[(x0 + x) % g_hires_w];
            rowbuf[x * 3 + 0] = (uint8_t)((c >> 16) & 255u);
            rowbuf[x * 3 + 1] = (uint8_t)((c >> 8) & 255u);
            rowbuf[x * 3 + 2] = (uint8_t)(c & 255u);
        }
        fwrite(rowbuf, 1, (size_t)w * 3u, f);
    }
    free(rowbuf);
    fclose(f);
}

void psx_gpu_get_display(const uint16_t **out_vram, int *x, int *y, int *w, int *h) {
    if (out_vram) *out_vram = g_vram;
    if (x) *x = g_disp_x;
    if (y) *y = g_disp_y;
    if (w) *w = g_disp_w;
    if (h) *h = g_disp_h;
}

void psx_gpu_dump_ppm(const char *vram_path, const char *disp_path) {
    if (vram_path) write_ppm_rect(vram_path, 0, 0, 1024, g_vram_h);
    if (disp_path) {
        if (g_scale > 1 && g_hires_fb && !g_disp_rgb24 && !g_disp_disabled) {
            write_ppm_hires_rect(disp_path, g_disp_x * g_scale, g_disp_y * g_scale,
                                 g_disp_w * g_scale, g_disp_h * g_scale);
        } else {
            write_ppm_rect(disp_path, g_disp_x, g_disp_y, g_disp_w, g_disp_h);
        }
    }
    printf("[PSX-GPU] Dumped VRAM (1024x%d) -> %s & Display (%dx%d @ %dx,%d %dx) -> %s (OTs=%u uploads=%u prims=%u)\n",
           g_vram_h, vram_path ? vram_path : "-",
           g_disp_w * g_scale, g_disp_h * g_scale, g_disp_x, g_disp_y, g_scale,
           disp_path ? disp_path : "-", g_ot_count, g_vram_uploads, g_prim_count);
    fflush(stdout);
}

/* ---- PsyQ libgpu HLE Functions ---- */

void psx_gpu_hle_DrawSync(PsxCpu *cpu) {
    static uint32_t s_last_ot = 0xFFFFFFFFu;
    static uint32_t s_polls = 0;
    if (g_ot_count == s_last_ot) {
        if (++s_polls >= 4u) {
            s_polls = 0;
            psx_notify_drawsync(cpu);
        }
    } else {
        s_last_ot = g_ot_count;
        s_polls = 0;
    }
    cpu->r[2] = 0;
}

void psx_gpu_hle_ClearImage(PsxCpu *cpu) {
    if (!g_luts_ready) psx_gpu_init_luts();
    uint32_t rect = cpu->r[4];
    int x = (int16_t)psx_r16(cpu, rect + 0);
    int y = (int16_t)psx_r16(cpu, rect + 2);
    int w = (int16_t)psx_r16(cpu, rect + 4);
    int h = (int16_t)psx_r16(cpu, rect + 6);
    uint16_t col = rgb888_to_555((int)(cpu->r[5] & 0xFF), (int)(cpu->r[6] & 0xFF), (int)(cpu->r[7] & 0xFF));
    fill_vram_and_hires_wrapped(x, y, w, h, col, g_c555_to_bgra[col]);
    g_prim_count++;
    cpu->r[2] = 0;
}

void psx_gpu_hle_LoadImage(PsxCpu *cpu) {
    if (!g_luts_ready) psx_gpu_init_luts();
    uint32_t rect = cpu->r[4];
    uint32_t src  = cpu->r[5];
    int x = (int16_t)psx_r16(cpu, rect + 0);
    int y = (int16_t)psx_r16(cpu, rect + 2);
    int w = (int16_t)psx_r16(cpu, rect + 4);
    int h = (int16_t)psx_r16(cpu, rect + 6);
    if (w > 0 && h > 0 && src != 0) {
        if (g_gpu_diag > 0 && (g_diag_load_logs < 40 || (x < 640 && g_ot_count > 100))) {
            if (g_diag_load_logs < 80) {
                g_diag_load_logs++;
                printf("[DIAG-LOAD] ot=%u rect=(%d,%d %dx%d) src=0x%08X\n", g_ot_count, x, y, w, h, src);
            }
        }
        uint32_t p = src;
        for (int dy = 0; dy < h; dy++) {
            int vy = (y + dy) & g_vram_ymask;
            for (int dx = 0; dx < w; dx++) {
                int vx = (x + dx) & 1023;
                uint16_t px = psx_r16(cpu, p);
                g_vram[vy * 1024 + vx] = px;
                mirror_texel_hires(vx, vy, px);
                p += 2;
            }
        }
        g_vram_uploads++;
    }
    cpu->r[2] = 0;
}

void psx_gpu_hle_StoreImage(PsxCpu *cpu) {
    uint32_t rect = cpu->r[4];
    uint32_t dst  = cpu->r[5];
    int x = (int16_t)psx_r16(cpu, rect + 0);
    int y = (int16_t)psx_r16(cpu, rect + 2);
    int w = (int16_t)psx_r16(cpu, rect + 4);
    int h = (int16_t)psx_r16(cpu, rect + 6);
    if (w > 0 && h > 0 && dst != 0) {
        uint32_t p = dst;
        for (int dy = 0; dy < h; dy++) {
            int vy = (y + dy) & g_vram_ymask;
            for (int dx = 0; dx < w; dx++) {
                psx_w16(cpu, p, g_vram[vy * 1024 + ((x + dx) & 1023)]);
                p += 2;
            }
        }
    }
    cpu->r[2] = 0;
}

void psx_gpu_hle_MoveImage(PsxCpu *cpu) {
    if (!g_luts_ready) psx_gpu_init_luts();
    uint32_t rect = cpu->r[4];
    int sx = (int16_t)psx_r16(cpu, rect + 0);
    int sy = (int16_t)psx_r16(cpu, rect + 2);
    int w  = (int16_t)psx_r16(cpu, rect + 4);
    int h  = (int16_t)psx_r16(cpu, rect + 6);
    int dx = (int)cpu->r[5];
    int dy = (int)cpu->r[6];
    if (w > 0 && h > 0 && w <= 1024 && h <= 1024) {
        size_t cnt = (size_t)w * (size_t)h;
        uint16_t *tmp = (uint16_t *)malloc(cnt * sizeof(uint16_t));
        if (tmp) {
            for (int r = 0; r < h; r++) {
                int sry = (sy + r) & g_vram_ymask;
                for (int c = 0; c < w; c++) {
                    tmp[(size_t)r * (size_t)w + (size_t)c] = g_vram[sry * 1024 + ((sx + c) & 1023)];
                }
            }
            for (int r = 0; r < h; r++) {
                int vy = (dy + r) & g_vram_ymask;
                for (int c = 0; c < w; c++) {
                    int vx = (dx + c) & 1023;
                    uint16_t px = tmp[(size_t)r * (size_t)w + (size_t)c];
                    g_vram[vy * 1024 + vx] = px;
                    mirror_texel_hires(vx, vy, px);
                }
            }
            free(tmp);
        } else {
            for (int r = 0; r < h; r++) {
                for (int c = 0; c < w; c++) {
                    int vx = (dx + c) & 1023, vy = (dy + r) & g_vram_ymask;
                    uint16_t px = g_vram[((sy + r) & g_vram_ymask) * 1024 + ((sx + c) & 1023)];
                    g_vram[vy * 1024 + vx] = px;
                    mirror_texel_hires(vx, vy, px);
                }
            }
        }
    }
    cpu->r[2] = 0;
}

static void tween_commit_frame(void) {
    if (!g_tween_enabled || g_disp_rgb24 || !g_prev_prims || !g_cur_prims || !g_build_prims) return;
    if (g_build_n < 8) return;
    TweenPrim *tmp = g_prev_prims;
    g_prev_prims = g_cur_prims;
    g_cur_prims  = g_build_prims;
    g_build_prims = tmp;
    g_prev_n = g_cur_n;
    g_cur_n  = g_build_n;
    g_build_n = 0;
    g_cur_bg_valid = g_build_bg_valid;
    g_cur_bg_bgra  = g_build_bg_bgra;
    g_build_bg_valid = 0;
    g_cur_env_x1 = g_build_env_x1; g_cur_env_y1 = g_build_env_y1;
    g_cur_env_x2 = g_build_env_x2; g_cur_env_y2 = g_build_env_y2;
}

int psx_gpu_render_tween_frame(void) {
    if (!g_tween_enabled || g_disp_rgb24 || g_disp_disabled) return 0;
    if (!g_prev_prims || !g_cur_prims || g_prev_n < 8 || g_cur_n < 8) return 0;
    if (!g_tween_hash_head || !g_tween_hash_next || !g_tween_used) return 0;

    int ts = (g_scale > 1) ? g_scale : 2;
    int tw = 1024 * ts;
    int th = g_vram_h * ts;
    if (!g_tween_fb || g_tween_w != tw || g_tween_h != th) {
        free(g_tween_fb);
        g_tween_fb = (uint32_t *)calloc((size_t)tw * (size_t)th, sizeof(uint32_t));
        if (!g_tween_fb) { g_tween_w = g_tween_h = 0; return 0; }
        g_tween_w = tw; g_tween_h = th;
    }
    g_tween_scale = ts;

    /* Build signature hash table over previous frame */
    memset(g_tween_hash_head, 0xFF, sizeof(int) * TWEEN_HASH_SIZE);
    memset(g_tween_used, 0, (size_t)g_prev_n);
    for (int i = 0; i < g_prev_n; i++) {
        uint32_t b = (uint32_t)g_prev_prims[i].sig & TWEEN_HASH_MASK;
        g_tween_hash_next[i] = g_tween_hash_head[b];
        g_tween_hash_head[b] = i;
    }

    /* Save live GPU state and redirect hires rasterizer to g_tween_fb */
    uint32_t *saved_fb = g_hires_fb;
    int saved_scale = g_scale, saved_hw = g_hires_w, saved_hh = g_hires_h;
    int saved_dx1 = g_draw_x1, saved_dy1 = g_draw_y1, saved_dx2 = g_draw_x2, saved_dy2 = g_draw_y2;
    int saved_ox = g_off_x, saved_oy = g_off_y;
    uint32_t saved_tp = g_texpage;
    int saved_mx = g_tw_mask_x, saved_my = g_tw_mask_y, saved_tx = g_tw_off_x, saved_ty = g_tw_off_y;

    g_tween_rendering = 1;
    g_hires_fb = g_tween_fb;
    g_scale = ts; g_hires_w = tw; g_hires_h = th;

    /* Initialize target display region from current background color or copy of live frame */
    int ox = g_cur_prims[0].dx1;
    int oy = g_cur_prims[0].dy1;
    int rw = g_cur_prims[0].dx2 - ox + 1;
    int rh = g_cur_prims[0].dy2 - oy + 1;
    if (rw <= 0 || rh <= 0 || ox < 0 || oy < 0) {
        ox = g_disp_x; oy = g_disp_y; rw = g_disp_w; rh = g_disp_h;
    }
    if (ox + rw > 1024) rw = 1024 - ox;
    if (oy + rh > g_vram_h) rh = g_vram_h - oy;
    g_tween_disp_x = ox; g_tween_disp_y = oy; g_tween_disp_w = rw; g_tween_disp_h = rh;

    if (saved_fb && saved_scale == ts) {
        /* Copy backdrop pixels first so skies/unlogged fills never flash black */
        for (int y = oy * ts; y < (oy + rh) * ts; y++) {
            size_t off = (size_t)y * (size_t)tw + (size_t)(ox * ts);
            memcpy(g_tween_fb + off, saved_fb + off, (size_t)(rw * ts) * 4u);
        }
    } else if (g_cur_bg_valid) {
        uint32_t bg = g_cur_bg_bgra;
        for (int y = oy * ts; y < (oy + rh) * ts; y++) {
            uint32_t *row = g_tween_fb + (size_t)y * (size_t)tw + (size_t)(ox * ts);
            for (int x = 0; x < rw * ts; x++) row[x] = bg;
        }
    }

    int matched = 0;
    for (int i = 0; i < g_cur_n; i++) {
        const TweenPrim *c = &g_cur_prims[i];
        int best = -1;
        int best_d = TWEEN_MAX_DELTA + 1;
        int nv = (c->kind == 1) ? (c->quad ? 4 : 3) : 1;
        uint32_t b = (uint32_t)c->sig & TWEEN_HASH_MASK;
        int tries = 0;
        for (int j = g_tween_hash_head[b]; j >= 0 && tries < 24; j = g_tween_hash_next[j], tries++) {
            if (g_tween_used[j]) continue;
            const TweenPrim *p = &g_prev_prims[j];
            if (p->sig != c->sig || p->kind != c->kind || p->cmd != c->cmd ||
                p->quad != c->quad || p->tpage != c->tpage || p->clut != c->clut) continue;
            int max_d = 0;
            for (int k = 0; k < nv; k++) {
                int dx = (int)c->vx[k] - (int)p->vx[k]; if (dx < 0) dx = -dx;
                int dy = (int)c->vy[k] - (int)p->vy[k]; if (dy < 0) dy = -dy;
                if (dx > max_d) max_d = dx;
                if (dy > max_d) max_d = dy;
            }
            if (max_d < best_d) { best_d = max_d; best = j; }
        }
        if (best >= 0) { g_tween_used[best] = 1; matched++; }

        /* Render primitive at midpoint (if matched) or frame N (if newly spawned/cut) */
        g_draw_x1 = c->dx1; g_draw_y1 = c->dy1;
        g_draw_x2 = c->dx2; g_draw_y2 = c->dy2;
        g_tw_mask_x = c->tw_mx; g_tw_mask_y = c->tw_my;
        g_tw_off_x  = c->tw_ox; g_tw_off_y  = c->tw_oy;
        g_texpage   = c->tpage;

        if (c->kind == 1) {
            GpuVert v[4];
            for (int k = 0; k < nv; k++) {
                if (best >= 0) {
                    const TweenPrim *p = &g_prev_prims[best];
                    v[k].x = ((int)p->vx[k] + (int)c->vx[k]) / 2 + c->dx1;
                    v[k].y = ((int)p->vy[k] + (int)c->vy[k]) / 2 + c->dy1;
                    v[k].r = ((int)p->vr[k] + (int)c->vr[k]) / 2;
                    v[k].g = ((int)p->vg[k] + (int)c->vg[k]) / 2;
                    v[k].b = ((int)p->vb[k] + (int)c->vb[k]) / 2;
                } else {
                    v[k].x = (int)c->vx[k] + c->dx1;
                    v[k].y = (int)c->vy[k] + c->dy1;
                    v[k].r = (int)c->vr[k];
                    v[k].g = (int)c->vg[k];
                    v[k].b = (int)c->vb[k];
                }
                v[k].u = (int)c->vu[k];
                v[k].v = (int)c->vv[k];
            }
            draw_tri(v[0], v[1], v[2], c->tex, c->raw, c->semi, c->tpage, c->clut);
            if (c->quad) draw_tri(v[1], v[2], v[3], c->tex, c->raw, c->semi, c->tpage, c->clut);
        } else {
            g_off_x = 0; g_off_y = 0;
            int rx, ry, rr, rg, rb;
            if (best >= 0) {
                const TweenPrim *p = &g_prev_prims[best];
                rx = ((int)p->vx[0] + (int)c->vx[0]) / 2 + c->dx1;
                ry = ((int)p->vy[0] + (int)c->vy[0]) / 2 + c->dy1;
                rr = ((int)p->vr[0] + (int)c->vr[0]) / 2;
                rg = ((int)p->vg[0] + (int)c->vg[0]) / 2;
                rb = ((int)p->vb[0] + (int)c->vb[0]) / 2;
            } else {
                rx = (int)c->vx[0] + c->dx1;
                ry = (int)c->vy[0] + c->dy1;
                rr = (int)c->vr[0]; rg = (int)c->vg[0]; rb = (int)c->vb[0];
            }
            uint32_t col = (uint32_t)rr | ((uint32_t)rg << 8) | ((uint32_t)rb << 16);
            draw_rect(rx, ry, c->w, c->h, col, c->tex, c->raw, c->semi, c->vu[0], c->vv[0], c->clut);
        }
    }

    /* Restore live GPU state */
    g_hires_fb = saved_fb;
    g_scale = saved_scale; g_hires_w = saved_hw; g_hires_h = saved_hh;
    g_draw_x1 = saved_dx1; g_draw_y1 = saved_dy1; g_draw_x2 = saved_dx2; g_draw_y2 = saved_dy2;
    g_off_x = saved_ox; g_off_y = saved_oy;
    g_texpage = saved_tp;
    g_tw_mask_x = saved_mx; g_tw_mask_y = saved_my; g_tw_off_x = saved_tx; g_tw_off_y = saved_ty;
    g_tween_rendering = 0;

    /* Require >= 25% match ratio so scene cuts stay crisp without morphing */
    g_tween_ready = (matched * 4 >= g_cur_n) ? 1 : 0;
    return g_tween_ready;
}

static void walk_ot(PsxCpu *cpu, uint32_t ot_addr) {
    if (g_tween_enabled && !g_disp_rgb24) {
        g_build_n = 0;
        g_build_bg_valid = 0;
        g_build_env_x1 = g_draw_x1; g_build_env_y1 = g_draw_y1;
        g_build_env_x2 = g_draw_x2; g_build_env_y2 = g_draw_y2;
    }
    diag_init();
    int is_diag = (g_gpu_diag > 0 && ((int)g_ot_count == g_diag_frame || (int)g_ot_count == g_diag_frame + 1));
    if (is_diag) {
        g_diag_active = 1;
        g_diag_area0 = g_diag_clipped = g_diag_prim_idx = 0;
        memset(g_diag_depth, 0, sizeof(g_diag_depth));
        memset(g_diag_tpage_cnt, 0, sizeof(g_diag_tpage_cnt));
        memset(g_diag_cmd_cnt, 0, sizeof(g_diag_cmd_cnt));
        printf("[DIAG-OT-BEGIN] ot=%u addr=0x%08X clip=(%d,%d)-(%d,%d) off=(%d,%d) tp=0x%04X tw=(%d,%d,%d,%d)\n",
               g_ot_count, ot_addr, g_draw_x1, g_draw_y1, g_draw_x2, g_draw_y2,
               g_off_x, g_off_y, g_texpage & 0xFFFFu, g_tw_mask_x, g_tw_mask_y, g_tw_off_x, g_tw_off_y);
    }
    uint32_t cur = ot_addr & 0x3FFFFCu;
    int safety = 0;
    int prims_this_ot = 0;
    while (cur != 0x00FFFFFFu && safety++ < 65536) {
        uint32_t hdr = psx_r32(cpu, cur);
        uint32_t count = hdr >> 24;
        uint32_t next = hdr & 0x00FFFFFFu;
        if (count > 0) prims_this_ot++;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t w = psx_r32(cpu, cur + 4u + i * 4u);
            gp0_write(w);
        }
        if (next == 0x00FFFFFFu || next == cur) break;
        cur = next & 0x3FFFFCu;
    }
    if (is_diag) {
        printf("[DIAG-OT-END] ot=%u nodes=%d prims=%d area0=%u clipped=%u depth=(4:%u 8:%u 15:%u 15b:%u)\n",
               g_ot_count, safety, prims_this_ot, g_diag_area0, g_diag_clipped,
               g_diag_depth[0], g_diag_depth[1], g_diag_depth[2], g_diag_depth[3]);
        printf("[DIAG-OT-CMDS]");
        for (int c = 0; c < 256; c++) {
            if (g_diag_cmd_cnt[c]) printf(" %02X:%u", c, g_diag_cmd_cnt[c]);
        }
        printf("\n[DIAG-OT-TPAGES]");
        for (int t = 0; t < 32; t++) {
            if (g_diag_tpage_cnt[t]) printf(" %d:%u", t, g_diag_tpage_cnt[t]);
        }
        printf("\n");
        fflush(stdout);
        g_diag_active = 0;
    }
    if (prims_this_ot > 5 && g_ot_count < 600 && (g_ot_count % 30u == 0u)) {
        printf("[OT#%u] total_nodes=%d prims_this_ot=%d (total_prims=%u)\n",
               g_ot_count, safety, prims_this_ot, g_prim_count);
        fflush(stdout);
    }
    if (g_tween_enabled && !g_disp_rgb24) tween_commit_frame();
    g_ot_count++;
}

void psx_gpu_hle_ClearOTag(PsxCpu *cpu) {
    uint32_t ot = cpu->r[4];
    uint32_t n  = cpu->r[5];
    if (n > 0 && n <= 65536u) {
        for (uint32_t i = 0; i + 1 < n; i++) {
            psx_w32(cpu, ot + i * 4u, (ot + (i + 1u) * 4u) & 0x00FFFFFFu);
        }
        psx_w32(cpu, ot + (n - 1u) * 4u, 0x00FFFFFFu);
    }
    cpu->r[2] = ot;
}

void psx_gpu_hle_ClearOTagR(PsxCpu *cpu) {
    uint32_t ot = cpu->r[4];
    uint32_t n  = cpu->r[5];
    if (n > 0 && n <= 65536u) {
        psx_w32(cpu, ot, 0x00FFFFFFu);
        for (uint32_t i = 1; i < n; i++) {
            psx_w32(cpu, ot + i * 4u, (ot + (i - 1u) * 4u) & 0x00FFFFFFu);
        }
    }
    cpu->r[2] = ot;
}

void psx_gpu_hle_DrawOTag(PsxCpu *cpu) {
    walk_ot(cpu, cpu->r[4]);
    psx_notify_drawsync(cpu);
    cpu->r[2] = 0;
}

static void apply_drawenv(PsxCpu *cpu, uint32_t env) {
    if (!g_luts_ready) psx_gpu_init_luts();
    int x = (int16_t)psx_r16(cpu, env + 0);
    int y = (int16_t)psx_r16(cpu, env + 2);
    int w = (int16_t)psx_r16(cpu, env + 4);
    int h = (int16_t)psx_r16(cpu, env + 6);
    g_draw_x1 = x; g_draw_y1 = y;
    g_draw_x2 = x + w - 1; g_draw_y2 = y + h - 1;
    g_off_x = (int16_t)psx_r16(cpu, env + 8);
    g_off_y = (int16_t)psx_r16(cpu, env + 10);
    g_texpage = psx_r16(cpu, env + 20);
    /* DRAWENV.tw (bytes 12..19): RECT {x, y, w, h} -> GP0(E2) texture window */
    int tw_x = (int16_t)psx_r16(cpu, env + 12);
    int tw_y = (int16_t)psx_r16(cpu, env + 14);
    int tw_w = (int16_t)psx_r16(cpu, env + 16);
    int tw_h = (int16_t)psx_r16(cpu, env + 18);
    if (tw_w > 0 || tw_h > 0 || tw_x > 0 || tw_y > 0) {
        g_tw_mask_x = ((-(tw_w >> 3)) & 0x1F) * 8;
        g_tw_mask_y = ((-(tw_h >> 3)) & 0x1F) * 8;
        g_tw_off_x  = ((tw_x >> 3) & 0x1F) * 8;
        g_tw_off_y  = ((tw_y >> 3) & 0x1F) * 8;
    } else {
        g_tw_mask_x = g_tw_mask_y = g_tw_off_x = g_tw_off_y = 0;
    }
    /* PS1 DRAWENV: +22 dtd, +23 dfe, +24 isbg, +25..27 r0,g0,b0 */
    uint8_t isbg = psx_r8(cpu, env + 24);
    if (g_gpu_diag > 0 && (g_diag_env_logs < 24 || (int)g_ot_count == g_diag_frame || (int)g_ot_count == g_diag_frame + 1)) {
        g_diag_env_logs++;
        printf("[DIAG-DRAWENV] ot=%u clip=(%d,%d %dx%d) off=(%d,%d) tw=(%d,%d %dx%d) tp=0x%04X dtd=%u dfe=%u isbg=%u rgb=%02X%02X%02X\n",
               g_ot_count, x, y, w, h, g_off_x, g_off_y, tw_x, tw_y, tw_w, tw_h,
               psx_r16(cpu, env + 20), psx_r8(cpu, env + 22), psx_r8(cpu, env + 23), isbg,
               psx_r8(cpu, env + 25), psx_r8(cpu, env + 26), psx_r8(cpu, env + 27));
    }
    if (isbg) {
        uint16_t col = rgb888_to_555(psx_r8(cpu, env + 25), psx_r8(cpu, env + 26), psx_r8(cpu, env + 27));
        fill_vram_and_hires_wrapped(x, y, w, h, col, g_c555_to_bgra[col]);
    }
}

void psx_gpu_hle_PutDrawEnv(PsxCpu *cpu) {
    apply_drawenv(cpu, cpu->r[4]);
    cpu->r[2] = cpu->r[4];
}

void psx_gpu_hle_DrawOTagEnv(PsxCpu *cpu) {
    apply_drawenv(cpu, cpu->r[5]);
    walk_ot(cpu, cpu->r[4]);
    cpu->r[2] = 0;
}

void psx_gpu_hle_PutDispEnv(PsxCpu *cpu) {
    uint32_t env = cpu->r[4];
    int x = (int16_t)psx_r16(cpu, env + 0);
    int y = (int16_t)psx_r16(cpu, env + 2);
    int w = (int16_t)psx_r16(cpu, env + 4);
    int h = (int16_t)psx_r16(cpu, env + 6);
    if (g_gpu_diag > 0 && (g_diag_env_logs < 32 || (int)g_ot_count == g_diag_frame || (int)g_ot_count == g_diag_frame + 1)) {
        printf("[DIAG-DISPENV] ot=%u disp=(%d,%d %dx%d) scr=(%d,%d %dx%d) inter=%u rgb24=%u\n",
               g_ot_count, x, y, w, h,
               (int16_t)psx_r16(cpu, env + 8), (int16_t)psx_r16(cpu, env + 10),
               (int16_t)psx_r16(cpu, env + 12), (int16_t)psx_r16(cpu, env + 14),
               psx_r8(cpu, env + 16), psx_r8(cpu, env + 17));
    }
    if (w > 0 && h > 0) {
        g_disp_x = x; g_disp_y = y; g_disp_w = w; g_disp_h = h;
    }
    g_disp_rgb24 = (psx_r8(cpu, env + 17) != 0) ? 1 : 0;
    cpu->r[2] = env;
}

void psx_gpu_write_vram_rect(int x, int y, int w, int h, const uint16_t *src) {
    if (!src || w <= 0 || h <= 0) return;
    if (!g_luts_ready) psx_gpu_init_luts();
    for (int dy = 0; dy < h; dy++) {
        int vy = (y + dy) & g_vram_ymask;
        for (int dx = 0; dx < w; dx++) {
            int vx = (x + dx) & 1023;
            uint16_t px = src[(size_t)dy * (size_t)w + (size_t)dx];
            g_vram[vy * 1024 + vx] = px;
            mirror_texel_hires(vx, vy, px);
        }
    }
}
