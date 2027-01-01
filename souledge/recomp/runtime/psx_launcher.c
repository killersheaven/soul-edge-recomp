#include "psx_launcher.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef PSX_USE_SDL
#include <SDL.h>
#include "psx_audio.h"
#include "psx_gpu.h"
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "khl/third_party/stb_truetype.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#include "kh_menu_assets.h"

extern void psx_sdl_apply_display(int scale, int filter_linear, int aspect_mode, int fps_cap);
#endif

void psx_launcher_defaults(PsxLauncherConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->selected_version  = 0;
    cfg->scale             = 2;
    cfg->output_mode       = PSX_OUTPUT_DEFAULT;
    cfg->filter_linear     = 1;
    cfg->aspect_mode       = 0; /* 4:3 */
    cfg->fps_cap           = 1; /* Original (30/60) */
    cfg->touch_mode        = 0; /* Auto (off when gamepad attached) */
    cfg->audio_mute        = 0;
    cfg->master_vol        = 100;
    cfg->bgm_vol           = 100;
    cfg->sfx_vol           = 100;
    cfg->arc_free_play     = 0;
    cfg->arc_start_credits = 2;
    cfg->arc_test_mode     = 0;
#ifdef PSX_USE_SDL
    psx_input_default_bindings(&cfg->bindings);
#endif
}

static int clamp_int(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

void psx_launcher_load(PsxLauncherConfig *cfg, const char *cfg_path) {
    psx_launcher_defaults(cfg);
    if (!cfg || !cfg_path || !cfg_path[0]) return;
    FILE *f = fopen(cfg_path, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        char key[64];
        int val = 0;
        if (sscanf(line, "%63[^=]=%d", key, &val) != 2) continue;
        if (strcmp(key, "selected_version") == 0) cfg->selected_version = val < 0 ? 0 : val;
        else if (strcmp(key, "scale") == 0) cfg->scale = clamp_int(val, 1, 4);
        else if (strcmp(key, "output_mode") == 0) cfg->output_mode = psx_output_normalize(val);
        else if (strcmp(key, "filter_linear") == 0) cfg->filter_linear = val ? 1 : 0;
        else if (strcmp(key, "aspect_mode") == 0) cfg->aspect_mode = clamp_int(val, 0, 2);
        else if (strcmp(key, "fps_cap") == 0) cfg->fps_cap = clamp_int(val, 0, 2);
        else if (strcmp(key, "touch_mode") == 0) cfg->touch_mode = clamp_int(val, 0, 2);
        else if (strcmp(key, "audio_mute") == 0) cfg->audio_mute = val ? 1 : 0;
        else if (strcmp(key, "master_vol") == 0) cfg->master_vol = clamp_int(val, 0, 200);
        else if (strcmp(key, "bgm_vol") == 0) cfg->bgm_vol = clamp_int(val, 0, 150);
        else if (strcmp(key, "sfx_vol") == 0) cfg->sfx_vol = clamp_int(val, 0, 150);
        else if (strcmp(key, "arc_free_play") == 0) cfg->arc_free_play = val ? 1 : 0;
        else if (strcmp(key, "arc_start_credits") == 0) cfg->arc_start_credits = clamp_int(val, 0, 99);
        else if (strncmp(key, "pad_", 4) == 0) {
            int idx = atoi(key + 4);
            if (idx >= 0 && idx < PSX_BTN_COUNT) cfg->bindings.pad_btn[idx] = val;
        } else if (strncmp(key, "key_", 4) == 0) {
            int idx = atoi(key + 4);
            if (idx >= 0 && idx < PSX_BTN_COUNT) cfg->bindings.key_code[idx] = val;
        }
    }
    fclose(f);
}

void psx_launcher_save(const PsxLauncherConfig *cfg, const char *cfg_path) {
    if (!cfg || !cfg_path || !cfg_path[0]) return;
    char tmp[1040];
    snprintf(tmp, sizeof(tmp), "%s.tmp", cfg_path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "selected_version=%d\n", cfg->selected_version);
    fprintf(f, "scale=%d\n", cfg->scale);
#ifndef __ANDROID__
    fprintf(f, "output_mode=%d\n", psx_output_normalize(cfg->output_mode));
#endif
    fprintf(f, "filter_linear=%d\n", cfg->filter_linear);
    fprintf(f, "aspect_mode=%d\n", cfg->aspect_mode);
    fprintf(f, "fps_cap=%d\n", cfg->fps_cap);
    fprintf(f, "touch_mode=%d\n", cfg->touch_mode);
    fprintf(f, "audio_mute=%d\n", cfg->audio_mute);
    fprintf(f, "master_vol=%d\n", cfg->master_vol);
    fprintf(f, "bgm_vol=%d\n", cfg->bgm_vol);
    fprintf(f, "sfx_vol=%d\n", cfg->sfx_vol);
    fprintf(f, "arc_free_play=%d\n", cfg->arc_free_play);
    fprintf(f, "arc_start_credits=%d\n", cfg->arc_start_credits);
    fprintf(f, "arc_test_mode=0\n");
    for (int i = 0; i < PSX_BTN_COUNT; i++) {
        fprintf(f, "pad_%d=%d\n", i, cfg->bindings.pad_btn[i]);
        fprintf(f, "key_%d=%d\n", i, cfg->bindings.key_code[i]);
    }
    fflush(f);
    fclose(f);
    remove(cfg_path);
    rename(tmp, cfg_path);
}

#ifdef PSX_USE_SDL

/* ============================================================================
 * Killers' Heaven Launcher Menu — Exact Grid v0.1.1-alpha R14r Visual Design
 *   - Home: silver-grey radial vignette, black+red Killers' heaven wordmark,
 *           centered 5-item list, dark selected bar with #D41920 red left edge,
 *           3-line centered disclaimer footer.
 *   - Subpages & In-Game Options: dark charcoal radial vignette, smooth
 *           DejaVu Sans Bold (stb_truetype 2x2 oversampled), #D41920 rule,
 *           #3B3006 olive-gold selected bar with red left edge & #E5BE1A text,
 *           white labels left, grey values right.
 * ============================================================================ */

enum {
    UI_W     = 1024,
    UI_H     = 768,
    ATLAS_SZ = 2048,
    NFONT    = 5,
};

/* Font sizes: footer/help(16), small(19), row/body(23), home_item(32), header(36) */
static const float K_FONT_PX[NFONT] = { 16.0f, 19.0f, 23.0f, 32.0f, 36.0f };

/* Exact palette sampled from The Grid v0.1.1-alpha R14r */
#define C_RED        0xD41920u
#define C_HOME_INK   0x141414u
#define C_HOME_SUB   0x222224u
#define C_HOME_BAR   0x141414u
#define C_WHITE      0xECECECu
#define C_PURE_WHITE 0xFFFFFFu
#define C_GREY       0x9A9A9Au
#define C_HELP       0xA0A0A0u
#define C_SEL_BG     0x3B3006u
#define C_GOLD       0xE5BE1Au

typedef struct {
    SDL_Texture      *font_tex;
    stbtt_packedchar  ch[NFONT][96];
    float             scale;
    SDL_Texture      *bg_home;
    SDL_Texture      *bg_dark;
    SDL_Texture      *logo_tex;
} MenuGfx;

static MenuGfx g_gfx;

/* Persisted session state for live in-game menu */
static struct {
    PsxLauncherConfig *cfg;
    const char        *app_title;
    const char        *subtitle;
    const char        *const *versions;
    int                version_count;
    char               storage_dir[512];
    char               nvram_path[512];
    char               cfg_path[512];
    char               help_text[1024];
    int                is_ehrgeiz;
    int                initialized;
} g_ctx;

static SDL_Texture *make_vignette(SDL_Renderer *r, int w, int h,
                                  int r0, int g0, int b0,
                                  int r1, int g1, int b1) {
    uint32_t *px = (uint32_t *)malloc((size_t)w * (size_t)h * 4u);
    if (!px) return NULL;
    float cx = (float)w * 0.5f, cy = (float)h * 0.45f;
    float rx = (float)w * 0.62f, ry = (float)h * 0.66f;
    for (int y = 0; y < h; y++) {
        float dy = ((float)y - cy) / ry;
        for (int x = 0; x < w; x++) {
            float dx = ((float)x - cx) / rx;
            float t = sqrtf(dx * dx + dy * dy);
            if (t > 1.0f) t = 1.0f;
            float s = t * t * (3.0f - 2.0f * t); /* smoothstep */
            uint32_t rr = (uint32_t)(r0 + (r1 - r0) * s + 0.5f);
            uint32_t gg = (uint32_t)(g0 + (g1 - g0) * s + 0.5f);
            uint32_t bb = (uint32_t)(b0 + (b1 - b0) * s + 0.5f);
            px[(size_t)y * (size_t)w + (size_t)x] = 0xFF000000u | (rr << 16) | (gg << 8) | bb;
        }
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    SDL_Texture *tex = SDL_CreateTexture(r, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, w, h);
    if (tex) SDL_UpdateTexture(tex, NULL, px, w * 4);
    free(px);
    return tex;
}

static int gfx_init(SDL_Renderer *r, float scale) {
    memset(&g_gfx, 0, sizeof(g_gfx));
    if (scale < 1.0f) scale = 1.0f;
    if (scale > 2.0f) scale = 2.0f;
    g_gfx.scale = scale;

    unsigned char *bmp = (unsigned char *)calloc(ATLAS_SZ, ATLAS_SZ);
    stbtt_pack_context pc;
    if (!bmp || !stbtt_PackBegin(&pc, bmp, ATLAS_SZ, ATLAS_SZ, 0, 1, NULL)) {
        free(bmp);
        return 0;
    }
    stbtt_PackSetOversampling(&pc, 2, 2);
    for (int s = 0; s < NFONT; s++) {
        stbtt_PackFontRange(&pc, kh_dejavu_bold_ttf, 0, K_FONT_PX[s] * scale, 32, 95, g_gfx.ch[s]);
    }
    stbtt_PackEnd(&pc);

    uint32_t *rgba = (uint32_t *)malloc((size_t)ATLAS_SZ * (size_t)ATLAS_SZ * 4u);
    if (!rgba) { free(bmp); return 0; }
    for (int i = 0; i < ATLAS_SZ * ATLAS_SZ; i++) {
        rgba[i] = 0x00FFFFFFu | ((uint32_t)bmp[i] << 24);
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    g_gfx.font_tex = SDL_CreateTexture(r, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, ATLAS_SZ, ATLAS_SZ);
    if (g_gfx.font_tex) {
        SDL_UpdateTexture(g_gfx.font_tex, NULL, rgba, ATLAS_SZ * 4);
        SDL_SetTextureBlendMode(g_gfx.font_tex, SDL_BLENDMODE_BLEND);
    }
    free(rgba);
    free(bmp);

    /* Home: silver-grey vignette matching Grid screenshot (138 -> 68) */
    g_gfx.bg_home = make_vignette(r, 128, 96, 140, 140, 142, 68, 68, 70);
    /* Dark subpages: charcoal vignette matching Grid Options screenshot (26 -> 10) */
    g_gfx.bg_dark = make_vignette(r, 128, 96, 26, 26, 26, 10, 10, 10);

    /* Embedded crisp black+red Killers' heaven wordmark */
    uint32_t *lpx = (uint32_t *)malloc((size_t)KH_LOGO_W * (size_t)KH_LOGO_H * 4u);
    if (lpx) {
        for (int i = 0; i < KH_LOGO_W * KH_LOGO_H; i++) {
            uint32_t rr = kh_logo_rgba[i * 4 + 0];
            uint32_t gg = kh_logo_rgba[i * 4 + 1];
            uint32_t bb = kh_logo_rgba[i * 4 + 2];
            uint32_t aa = kh_logo_rgba[i * 4 + 3];
            lpx[i] = (aa << 24) | (rr << 16) | (gg << 8) | bb;
        }
        g_gfx.logo_tex = SDL_CreateTexture(r, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, KH_LOGO_W, KH_LOGO_H);
        if (g_gfx.logo_tex) {
            SDL_UpdateTexture(g_gfx.logo_tex, NULL, lpx, KH_LOGO_W * 4);
            SDL_SetTextureBlendMode(g_gfx.logo_tex, SDL_BLENDMODE_BLEND);
        }
        free(lpx);
    }
    return g_gfx.font_tex != NULL;
}

static void gfx_free(void) {
    if (g_gfx.font_tex) SDL_DestroyTexture(g_gfx.font_tex);
    if (g_gfx.bg_home)  SDL_DestroyTexture(g_gfx.bg_home);
    if (g_gfx.bg_dark)  SDL_DestroyTexture(g_gfx.bg_dark);
    if (g_gfx.logo_tex) SDL_DestroyTexture(g_gfx.logo_tex);
    memset(&g_gfx, 0, sizeof(g_gfx));
}

static float text_w(int sz, const char *s) {
    if (!s || !g_gfx.font_tex) return 0.0f;
    float w = 0.0f;
    for (; *s; s++) {
        int c = (unsigned char)*s;
        if (c < 32 || c > 126) c = ' ';
        w += g_gfx.ch[sz][c - 32].xadvance;
    }
    return w / g_gfx.scale;
}

/* align: 0 = left, 1 = center, 2 = right; y = baseline */
static void draw_text(SDL_Renderer *r, int sz, float x, float y, int align, uint32_t rgb, const char *s) {
    if (!s || !s[0] || !g_gfx.font_tex) return;
    if (align == 1) x -= text_w(sz, s) * 0.5f;
    else if (align == 2) x -= text_w(sz, s);
    float px = x * g_gfx.scale;
    float py = y * g_gfx.scale;
    SDL_SetTextureColorMod(g_gfx.font_tex, (Uint8)((rgb >> 16) & 255u),
                           (Uint8)((rgb >> 8) & 255u), (Uint8)(rgb & 255u));
    SDL_SetTextureAlphaMod(g_gfx.font_tex, 255);
    for (; *s; s++) {
        int c = (unsigned char)*s;
        if (c < 32 || c > 126) c = ' ';
        stbtt_aligned_quad q;
        SDL_Rect src;
        SDL_FRect dst;
        stbtt_GetPackedQuad(g_gfx.ch[sz], ATLAS_SZ, ATLAS_SZ, c - 32, &px, &py, &q, 0);
        src.x = (int)(q.s0 * ATLAS_SZ + 0.5f);
        src.y = (int)(q.t0 * ATLAS_SZ + 0.5f);
        src.w = (int)((q.s1 - q.s0) * ATLAS_SZ + 0.5f);
        src.h = (int)((q.t1 - q.t0) * ATLAS_SZ + 0.5f);
        dst.x = q.x0 / g_gfx.scale;
        dst.y = q.y0 / g_gfx.scale;
        dst.w = (q.x1 - q.x0) / g_gfx.scale;
        dst.h = (q.y1 - q.y0) / g_gfx.scale;
        SDL_RenderCopyF(r, g_gfx.font_tex, &src, &dst);
    }
}

static void fit_text(int sz, float max_w, const char *src, char *out, size_t n) {
    if (!src) { out[0] = '\0'; return; }
    snprintf(out, n, "%s", src);
    size_t len = strlen(out);
    while (len > 3 && text_w(sz, out) > max_w) {
        out[len - 3] = '.'; out[len - 2] = '.'; out[len - 1] = '.'; out[len] = '\0';
        len--;
    }
}

static void draw_rect(SDL_Renderer *r, float x, float y, float w, float h, uint32_t rgb) {
    SDL_FRect rc = { x, y, w, h };
    SDL_SetRenderDrawColor(r, (Uint8)((rgb >> 16) & 255u), (Uint8)((rgb >> 8) & 255u), (Uint8)(rgb & 255u), 255);
    SDL_RenderFillRectF(r, &rc);
}

static void draw_sel_bar(SDL_Renderer *r, float x, float y, float w, float h, uint32_t fill) {
    draw_rect(r, x, y, w, h, fill);
    draw_rect(r, x, y, 5.0f, h, C_RED);
}

static const char *const k_btn_names_souledge[PSX_BTN_COUNT] = {
    "CROSS / A (ARC: B / VERT)",
    "CIRCLE / B (ARC: K / KICK)",
    "SQUARE / X (ARC: A / HORIZ)",
    "TRIANGLE / Y (ARC: G / GUARD)",
    "L1",
    "R1 (ARC: G / GUARD)",
    "L2",
    "R2",
    "START",
    "SELECT / COIN",
    "D-PAD UP",
    "D-PAD DOWN",
    "D-PAD LEFT",
    "D-PAD RIGHT",
    "ARCADE SERVICE",
    "ARCADE TEST",
    "IN-GAME MENU",
};

static const char *const k_btn_names_ehrgeiz[PSX_BTN_COUNT] = {
    "CROSS / A (ARC: LOW)",
    "CIRCLE / B (ARC: GUARD)",
    "SQUARE / X (ARC: SPECIAL)",
    "TRIANGLE / Y (ARC: HIGH)",
    "L1",
    "R1 (ARC: GUARD)",
    "L2",
    "R2",
    "START",
    "SELECT / COIN",
    "D-PAD UP",
    "D-PAD DOWN",
    "D-PAD LEFT",
    "D-PAD RIGHT",
    "ARCADE SERVICE",
    "ARCADE TEST",
    "IN-GAME MENU",
};

static const char *pad_btn_name(int btn) {
    if (btn == PSX_PAD_AXIS_LT) return "LEFT TRIGGER (LT)";
    if (btn == PSX_PAD_AXIS_RT) return "RIGHT TRIGGER (RT)";
    switch (btn) {
        case SDL_CONTROLLER_BUTTON_A:             return "A";
        case SDL_CONTROLLER_BUTTON_B:             return "B";
        case SDL_CONTROLLER_BUTTON_X:             return "X";
        case SDL_CONTROLLER_BUTTON_Y:             return "Y";
        case SDL_CONTROLLER_BUTTON_BACK:          return "BACK / SELECT";
        case SDL_CONTROLLER_BUTTON_GUIDE:         return "GUIDE";
        case SDL_CONTROLLER_BUTTON_START:         return "START";
        case SDL_CONTROLLER_BUTTON_LEFTSTICK:     return "L3";
        case SDL_CONTROLLER_BUTTON_RIGHTSTICK:    return "R3";
        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:  return "LB";
        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return "RB";
        case SDL_CONTROLLER_BUTTON_DPAD_UP:       return "D-PAD UP";
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:     return "D-PAD DOWN";
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:     return "D-PAD LEFT";
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:    return "D-PAD RIGHT";
        default: return "-";
    }
}

static const char *key_code_name(int sc) {
    if (sc <= 0 || sc >= SDL_NUM_SCANCODES) return "-";
    const char *nm = SDL_GetScancodeName((SDL_Scancode)sc);
    return (nm && nm[0]) ? nm : "-";
}

static int cycle_credits(int cur, int dir) {
    static const int vals[4] = { 0, 2, 4, 9 };
    int idx = 0;
    for (int i = 0; i < 4; i++) if (vals[i] == cur) idx = i;
    return vals[(idx + dir + 4) % 4];
}

enum {
    PAGE_HOME = 0,
    PAGE_OPTIONS,
    PAGE_CONTROLS,
    PAGE_PAD,
    PAGE_KEYS,
    PAGE_CREDITS
};

enum {
    ROW_BACK = 0,
    ROW_START_GAME,
    ROW_GO_OPTIONS,
    ROW_GO_CONTROLS,
    ROW_GO_CREDITS,
    ROW_RETURN_LAUNCHER,
    ROW_QUIT,
    ROW_CHOOSE_FOLDER,
    ROW_DEFAULT_FOLDER,
    ROW_RESCAN_FOLDER,

    ROW_VERSION,
    ROW_SCALE,
    ROW_OUTPUT_MODE,
    ROW_FILTER,
    ROW_ASPECT,
    ROW_FPS_CAP,
    ROW_TOUCH_MODE,
    ROW_AUDIO_MUTE,
    ROW_MASTER_VOL,
    ROW_BGM_VOL,
    ROW_SFX_VOL,
    ROW_FREE_PLAY,
    ROW_START_CREDITS,
    ROW_TEST_MODE,
    ROW_RESET_NVRAM,
    ROW_RESET_ALL,

    ROW_GO_PAD,
    ROW_GO_KEYS,
    ROW_BIND_RESET,
    ROW_BIND_BASE = 100
};

typedef struct {
    int id;
    int is_choice;
    const char *label;
} MenuRow;

static const MenuRow K_HOME_ROWS[] = {
    { ROW_START_GAME,  0, "START GAME" },
    { ROW_GO_OPTIONS,  0, "OPTIONS" },
    { ROW_GO_CONTROLS, 0, "CONTROLS" },
    { ROW_GO_CREDITS,  0, "CREDITS" },
    { ROW_QUIT,        0, "QUIT" },
};

static const MenuRow K_OPT_ROWS[] = {
    { ROW_BACK,          0, "BACK" },
    { ROW_VERSION,       1, "VERSION" },
#ifdef __ANDROID__
    { ROW_CHOOSE_FOLDER, 0, "CHOOSE GAME FOLDER" },
    { ROW_DEFAULT_FOLDER,0, "USE DEFAULT FOLDER" },
    { ROW_RESCAN_FOLDER, 0, "RESCAN GAME FOLDER" },
#endif
    { ROW_FREE_PLAY,     1, "FREE PLAY" },
    { ROW_START_CREDITS, 1, "START CREDITS" },
    { ROW_TEST_MODE,     1, "BOOT TO TEST MENU" },
    { ROW_SCALE,         1, "INTERNAL RESOLUTION" },
#ifndef __ANDROID__
    { ROW_OUTPUT_MODE,   1, "OUTPUT RESOLUTION" },
#endif
    { ROW_FILTER,        1, "SCALING FILTER" },
    { ROW_ASPECT,        1, "SCREEN FIT" },
    { ROW_FPS_CAP,       1, "FRAME PACING" },
    { ROW_TOUCH_MODE,    1, "TOUCH OVERLAY" },
    { ROW_AUDIO_MUTE,    1, "SOUND" },
    { ROW_MASTER_VOL,    1, "VOLUME" },
    { ROW_BGM_VOL,       1, "BGM / XA VOLUME" },
    { ROW_SFX_VOL,       1, "SFX / SPU VOLUME" },
    { ROW_RESET_NVRAM,     0, "RESET ARCADE NVRAM" },
    { ROW_RESET_ALL,       0, "RESET EVERYTHING" },
    { ROW_GO_CONTROLS,     0, "CONTROLS" },
    { ROW_RETURN_LAUNCHER, 0, "RETURN TO LAUNCHER" },
    { ROW_QUIT,            0, "QUIT GAME" },
};

static const MenuRow K_CTL_ROWS[] = {
    { ROW_BACK,       0, "BACK" },
    { ROW_GO_PAD,     0, "GAMEPAD BUTTONS" },
    { ROW_GO_KEYS,    0, "KEYBOARD KEYS" },
    { ROW_BIND_RESET, 0, "RESET CONTROLS" },
};

static void apply_live_settings(const PsxLauncherConfig *cfg) {
    psx_sdl_apply_display(cfg->scale, cfg->filter_linear, cfg->aspect_mode, cfg->fps_cap);
    psx_sdl_set_touch_mode(cfg->touch_mode);
    psx_sdl_set_bindings(&cfg->bindings);
    psx_audio_set_options(cfg->audio_mute, cfg->master_vol, cfg->bgm_vol, cfg->sfx_vol);
}

static void get_val_str(int id, const PsxLauncherConfig *cfg, char *out, size_t n) {
    out[0] = '\0';
    switch (id) {
        case ROW_VERSION:
            if (g_ctx.version_count > 0 && cfg->selected_version >= 0 && cfg->selected_version < g_ctx.version_count)
                snprintf(out, n, "%s", g_ctx.versions[cfg->selected_version]);
            else
                snprintf(out, n, "NONE FOUND");
            break;
        case ROW_FREE_PLAY:     snprintf(out, n, "%s", cfg->arc_free_play ? "ON" : "OFF"); break;
        case ROW_START_CREDITS: snprintf(out, n, "%d", cfg->arc_start_credits); break;
        case ROW_TEST_MODE:     snprintf(out, n, "%s", cfg->arc_test_mode ? "ON" : "OFF"); break;
        case ROW_SCALE:         snprintf(out, n, "%dX  (%dX%d)", cfg->scale, 320 * cfg->scale, 240 * cfg->scale); break;
        case ROW_OUTPUT_MODE:   snprintf(out, n, "%s", psx_output_choice(cfg->output_mode).label); break;
        case ROW_FILTER:        snprintf(out, n, "%s", cfg->filter_linear ? "LINEAR" : "NEAREST"); break;
        case ROW_ASPECT:        snprintf(out, n, "%s", cfg->aspect_mode == 1 ? "16:9 LETTERBOX" : (cfg->aspect_mode == 2 ? "FILL SCREEN (STRETCH)" : "4:3 LETTERBOX")); break;
        case ROW_FPS_CAP:
            if (g_ctx.is_ehrgeiz && cfg->fps_cap == 2) snprintf(out, n, "SMOOTH (60 FPS)");
            else snprintf(out, n, "%s", cfg->fps_cap == 0 ? "UNCAPPED" : "ORIGINAL (30/60)");
            break;
        case ROW_TOUCH_MODE:    snprintf(out, n, "%s", cfg->touch_mode == 1 ? "OFF" : (cfg->touch_mode == 2 ? "ON" : "AUTO")); break;
        case ROW_AUDIO_MUTE:    snprintf(out, n, "%s", cfg->audio_mute ? "MUTED" : "ON"); break;
        case ROW_MASTER_VOL:    snprintf(out, n, "%d", cfg->master_vol); break;
        case ROW_BGM_VOL:       snprintf(out, n, "%d%%", cfg->bgm_vol); break;
        case ROW_SFX_VOL:       snprintf(out, n, "%d%%", cfg->sfx_vol); break;
        default: break;
    }
}

static void step_val(int id, int dir, int ingame) {
    PsxLauncherConfig *c = g_ctx.cfg;
    switch (id) {
        case ROW_VERSION:
            if (!ingame && g_ctx.version_count > 1)
                c->selected_version = (c->selected_version + dir + g_ctx.version_count) % g_ctx.version_count;
            break;
        case ROW_FREE_PLAY:     c->arc_free_play = !c->arc_free_play; break;
        case ROW_START_CREDITS: c->arc_start_credits = cycle_credits(c->arc_start_credits, dir); break;
        case ROW_TEST_MODE:     c->arc_test_mode = !c->arc_test_mode; break;
        case ROW_SCALE:         c->scale = ((c->scale - 1 + dir + 4) % 4) + 1; break;
        case ROW_OUTPUT_MODE: {
#ifndef __ANDROID__
            int next = psx_output_step(c->output_mode, dir);
            if (psx_sdl_apply_output_mode(next)) c->output_mode = next;
#endif
            break;
        }
        case ROW_FILTER:        c->filter_linear = !c->filter_linear; break;
        case ROW_ASPECT:        c->aspect_mode = (c->aspect_mode + dir + 3) % 3; break;
        case ROW_FPS_CAP:
            if (g_ctx.is_ehrgeiz) c->fps_cap = (c->fps_cap + dir + 3) % 3;
            else c->fps_cap = (c->fps_cap == 0) ? 1 : 0;
            break;
        case ROW_TOUCH_MODE:    c->touch_mode = (c->touch_mode + dir + 3) % 3; break;
        case ROW_AUDIO_MUTE:    c->audio_mute = !c->audio_mute; break;
        case ROW_MASTER_VOL:    c->master_vol = clamp_int(c->master_vol + dir * 10, 0, 200); break;
        case ROW_BGM_VOL:       c->bgm_vol = clamp_int(c->bgm_vol + dir * 10, 0, 150); break;
        case ROW_SFX_VOL:       c->sfx_vol = clamp_int(c->sfx_vol + dir * 10, 0, 150); break;
        default: return;
    }
    psx_launcher_save(c, g_ctx.cfg_path);
    if (ingame) apply_live_settings(c);
}

static int build_rows(int page, int ingame, MenuRow *out, int max_out) {
    const char *const *bnames = g_ctx.is_ehrgeiz ? k_btn_names_ehrgeiz : k_btn_names_souledge;
    int n = 0;
    if (page == PAGE_HOME) {
        int c = (int)(sizeof(K_HOME_ROWS) / sizeof(K_HOME_ROWS[0]));
        for (int i = 0; i < c && n < max_out; i++) out[n++] = K_HOME_ROWS[i];
    } else if (page == PAGE_OPTIONS) {
        int c = (int)(sizeof(K_OPT_ROWS) / sizeof(K_OPT_ROWS[0]));
        for (int i = 0; i < c && n < max_out; i++) {
            if (ingame && (K_OPT_ROWS[i].id == ROW_VERSION || K_OPT_ROWS[i].id == ROW_CHOOSE_FOLDER || K_OPT_ROWS[i].id == ROW_DEFAULT_FOLDER || K_OPT_ROWS[i].id == ROW_RESCAN_FOLDER)) continue;
            if (!ingame && (K_OPT_ROWS[i].id == ROW_QUIT ||
                            K_OPT_ROWS[i].id == ROW_RETURN_LAUNCHER ||
                            K_OPT_ROWS[i].id == ROW_GO_CONTROLS)) continue;
            out[n++] = K_OPT_ROWS[i];
            if (ingame && out[n - 1].id == ROW_BACK) out[n - 1].label = "BACK TO GAME";
        }
    } else if (page == PAGE_CONTROLS) {
        int c = (int)(sizeof(K_CTL_ROWS) / sizeof(K_CTL_ROWS[0]));
        for (int i = 0; i < c && n < max_out; i++) out[n++] = K_CTL_ROWS[i];
    } else if (page == PAGE_PAD || page == PAGE_KEYS) {
        if (n < max_out) { out[n].id = ROW_BACK; out[n].is_choice = 0; out[n].label = "BACK"; n++; }
        for (int i = 0; i < PSX_BTN_COUNT && n < max_out; i++) {
            out[n].id = ROW_BIND_BASE + i;
            out[n].is_choice = 0;
            out[n].label = bnames[i];
            n++;
        }
        if (n < max_out) { out[n].id = ROW_BIND_RESET; out[n].is_choice = 0; out[n].label = "RESET DEFAULTS"; n++; }
    }
    return n;
}

static int run_menu_loop(int start_page, int ingame) {
    SDL_Window *win = (SDL_Window *)psx_sdl_get_window();
    SDL_Renderer *ren = (SDL_Renderer *)psx_sdl_get_renderer();
    if (!win || !ren || !g_ctx.cfg) return 0;

    int ow = 0, oh = 0;
    SDL_GetRendererOutputSize(ren, &ow, &oh);
    float sc = (ow > 0 && oh > 0) ? fminf((float)ow / UI_W, (float)oh / UI_H) : 1.0f;
    if (!gfx_init(ren, sc)) return 0;

    SDL_RenderSetLogicalSize(ren, UI_W, UI_H);

    SDL_GameController *pad = NULL;
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        if (SDL_IsGameController(i)) { pad = SDL_GameControllerOpen(i); break; }
    }

    int page = start_page;
    int at = 0, home_at = 0, opt_at = 0;
    int waiting = 0;
    Uint32 wait_since = 0;
    int result = -1; /* -1 running, 0 back/quit, 1 start game */
    int stick_dir = 0;
    Uint32 stick_next = 0;
    char toast[96] = "";
    Uint32 toast_until = 0;

    MenuRow rows[24];
    int nrows = build_rows(page, ingame, rows, 24);

    /* Copyright line matching Grid screenshot */
    const char *copy_line = g_ctx.is_ehrgeiz
        ? "Ehrgeiz BYO  \xC2\xA9 1998 DreamFactory / Namco Ltd. / Square Co., Ltd."
        : "Soul Blade / Soul Edge  (C) 1995, 1996 Namco Ltd.";

    char cred_lines[16][96];
    int ncred = 0;
    snprintf(cred_lines[ncred++], 96, "%s", g_ctx.app_title ? g_ctx.app_title : "KILLERS' HEAVEN");
    snprintf(cred_lines[ncred++], 96, "RECOMPILED BY KILLERS' HEAVEN, 2026");
    snprintf(cred_lines[ncred++], 96, "");
    snprintf(cred_lines[ncred++], 96, "UNOFFICIAL FAN PRESERVATION PROJECT. NOT AFFILIATED WITH");
    snprintf(cred_lines[ncred++], 96, "OR ENDORSED BY THE ORIGINAL RIGHTS HOLDERS.");
    snprintf(cred_lines[ncred++], 96, "%s", g_ctx.is_ehrgeiz
             ? "(C) 1998 DREAMFACTORY / NAMCO LTD. / SQUARE CO., LTD."
             : "(C) 1995, 1996 NAMCO LTD.");
    snprintf(cred_lines[ncred++], 96, "");
    snprintf(cred_lines[ncred++], 96, "GAME FILES:");
    snprintf(cred_lines[ncred++], 96, "%s", g_ctx.version_count > 0 ? "LOCAL GAME FILES DETECTED" : "NO SUPPORTED GAME FILES DETECTED");
    snprintf(cred_lines[ncred++], 96, "");
    snprintf(cred_lines[ncred++], 96, "OPEN-SOURCE COMPONENTS:");
    snprintf(cred_lines[ncred++], 96, "- SDL2 2.30.9 (ZLIB LICENSE)");
    snprintf(cred_lines[ncred++], 96, "- TINYCC 0.9.28RC / LIBTCC (LGPL 2.1+, BYO)");
    snprintf(cred_lines[ncred++], 96, "- DEJAVU SANS BOLD (BITSTREAM VERA LICENSE)");
    snprintf(cred_lines[ncred++], 96, "- STB_TRUETYPE (PUBLIC DOMAIN / MIT)");

    while (result < 0) {
        int dy = 0, dx = 0, ok = 0, back = 0, clr = 0;
        SDL_Event e;
        Uint32 now = SDL_GetTicks();

        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) { result = 0; break; }
            if (e.type == SDL_CONTROLLERDEVICEADDED && !pad) {
                pad = SDL_GameControllerOpen(e.cdevice.which);
                continue;
            }
            if (e.type == SDL_CONTROLLERDEVICEREMOVED && pad) {
                SDL_JoystickID jid = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad));
                if (e.cdevice.which == jid) { SDL_GameControllerClose(pad); pad = NULL; }
                continue;
            }

            if (waiting) {
                int bidx = rows[at].id - ROW_BIND_BASE;
                if (e.type == SDL_KEYDOWN && !e.key.repeat) {
                    SDL_Scancode sc = e.key.keysym.scancode;
                    if (sc == SDL_SCANCODE_ESCAPE || sc == SDL_SCANCODE_AC_BACK) waiting = 0;
                    else if (sc == SDL_SCANCODE_DELETE) {
                        if (page == PAGE_PAD) g_ctx.cfg->bindings.pad_btn[bidx] = -1;
                        else g_ctx.cfg->bindings.key_code[bidx] = 0;
                        psx_launcher_save(g_ctx.cfg, g_ctx.cfg_path);
                        if (ingame) apply_live_settings(g_ctx.cfg);
                        waiting = 0;
                    } else if (page == PAGE_KEYS) {
                        g_ctx.cfg->bindings.key_code[bidx] = (int)sc;
                        psx_launcher_save(g_ctx.cfg, g_ctx.cfg_path);
                        if (ingame) apply_live_settings(g_ctx.cfg);
                        waiting = 0;
                    }
                } else if (page == PAGE_PAD && e.type == SDL_CONTROLLERBUTTONDOWN) {
                    if (e.cbutton.button == SDL_CONTROLLER_BUTTON_BACK && bidx != PSX_BTN_SELECT) {
                        waiting = 0;
                    } else {
                        g_ctx.cfg->bindings.pad_btn[bidx] = (int)e.cbutton.button;
                        psx_launcher_save(g_ctx.cfg, g_ctx.cfg_path);
                        if (ingame) apply_live_settings(g_ctx.cfg);
                        waiting = 0;
                    }
                } else if (page == PAGE_PAD && e.type == SDL_CONTROLLERAXISMOTION && e.caxis.value > 16384) {
                    if (e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT) {
                        g_ctx.cfg->bindings.pad_btn[bidx] = PSX_PAD_AXIS_LT;
                        psx_launcher_save(g_ctx.cfg, g_ctx.cfg_path);
                        if (ingame) apply_live_settings(g_ctx.cfg);
                        waiting = 0;
                    } else if (e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) {
                        g_ctx.cfg->bindings.pad_btn[bidx] = PSX_PAD_AXIS_RT;
                        psx_launcher_save(g_ctx.cfg, g_ctx.cfg_path);
                        if (ingame) apply_live_settings(g_ctx.cfg);
                        waiting = 0;
                    }
                } else if (page == PAGE_PAD && e.type == SDL_JOYBUTTONDOWN) {
                    if (e.jbutton.button == 15 || e.jbutton.button == 16) {
                        g_ctx.cfg->bindings.pad_btn[bidx] = (e.jbutton.button == 15) ? PSX_PAD_AXIS_LT : PSX_PAD_AXIS_RT;
                        psx_launcher_save(g_ctx.cfg, g_ctx.cfg_path);
                        if (ingame) apply_live_settings(g_ctx.cfg);
                        waiting = 0;
                    }
                }
                continue;
            }

            if (e.type == SDL_KEYDOWN) {
                switch (e.key.keysym.sym) {
                    case SDLK_UP: dy--; break;
                    case SDLK_DOWN: dy++; break;
                    case SDLK_LEFT: dx--; break;
                    case SDLK_RIGHT: dx++; break;
                    case SDLK_PAGEUP: dy -= 6; break;
                    case SDLK_PAGEDOWN: dy += 6; break;
                    case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_SPACE:
                        if (!e.key.repeat) ok = 1;
                        break;
                    case SDLK_ESCAPE: case SDLK_AC_BACK: case SDLK_F1:
                        if (!e.key.repeat) back = 1;
                        break;
                    case SDLK_BACKSPACE: case SDLK_DELETE:
                        if (!e.key.repeat) clr = 1;
                        break;
                }
            } else if (e.type == SDL_CONTROLLERBUTTONDOWN) {
                switch (e.cbutton.button) {
                    case SDL_CONTROLLER_BUTTON_DPAD_UP: dy--; break;
                    case SDL_CONTROLLER_BUTTON_DPAD_DOWN: dy++; break;
                    case SDL_CONTROLLER_BUTTON_DPAD_LEFT: dx--; break;
                    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: dx++; break;
                    case SDL_CONTROLLER_BUTTON_A:
                    case SDL_CONTROLLER_BUTTON_START: ok = 1; break;
                    case SDL_CONTROLLER_BUTTON_B:
                    case SDL_CONTROLLER_BUTTON_BACK: back = 1; break;
                    case SDL_CONTROLLER_BUTTON_X: clr = 1; break;
                }
            } else if (e.type == SDL_MOUSEWHEEL && e.wheel.y) {
                dy += (e.wheel.y > 0) ? -2 : 2;
            } else if ((e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_LEFT) ||
                       e.type == SDL_FINGERDOWN) {
                float lx = 0, ly = 0;
                if (e.type == SDL_FINGERDOWN) {
                    /* SDL has already scaled the finger to the logical viewport and
                     * kept it normalized. Don't apply the window transform again. */
                    int lw = 0, lh = 0;
                    SDL_RenderGetLogicalSize(ren, &lw, &lh);
                    lx = e.tfinger.x * (float)(lw > 0 ? lw : UI_W);
                    ly = e.tfinger.y * (float)(lh > 0 ? lh : UI_H);
                } else {
                    lx = (float)e.button.x;
                    ly = (float)e.button.y;
                }
                if (page == PAGE_HOME) {
                    for (int i = 0; i < nrows; i++) {
                        float ry = 432.0f + i * 54.0f;
                        if (lx >= 300 && lx <= 724 && ly >= ry - 34 && ly <= ry + 16) {
                            at = i; ok = 1; break;
                        }
                    }
                } else if (page == PAGE_CREDITS) {
                    back = 1;
                } else {
                    const int SHOW = 12;
                    int first = at - SHOW / 2;
                    if (first < 0) first = 0;
                    if (first > nrows - SHOW) first = nrows - SHOW;
                    if (first < 0) first = 0;
                    int end = (first + SHOW < nrows) ? (first + SHOW) : nrows;
                    for (int i = first; i < end; i++) {
                        float ry = 148.0f + (i - first) * 44.0f;
                        if (lx >= 36 && lx <= UI_W - 36 && ly >= ry - 30 && ly <= ry + 14) {
                            at = i;
                            if (rows[i].is_choice) dx = (lx < UI_W * 0.65f) ? -1 : 1;
                            else ok = 1;
                            break;
                        }
                    }
                }
            } else if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_RIGHT) {
                back = 1;
            }
        }
        if (result >= 0) break;

        if (waiting && page == PAGE_PAD && SDL_TICKS_PASSED(now, wait_since + 6000u)) waiting = 0;

        if (!waiting && pad) {
            float lx = (float)SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX) / 32767.0f;
            float ly = (float)SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY) / 32767.0f;
            int sd = 0;
            if (fabsf(lx) > 0.6f || fabsf(ly) > 0.6f) {
                sd = (fabsf(lx) > fabsf(ly)) ? ((lx > 0) ? 8 : 4) : ((ly > 0) ? 2 : 1);
            }
            int fire = 0;
            if (sd != stick_dir) { stick_dir = sd; fire = sd; stick_next = now + 400u; }
            else if (sd && SDL_TICKS_PASSED(now, stick_next)) { fire = sd; stick_next = now + 90u; }
            if (fire == 1) dy--;
            else if (fire == 2) dy++;
            else if (fire == 4) dx--;
            else if (fire == 8) dx++;
        }

        if (!waiting) {
            if (page == PAGE_CREDITS) {
                if (back || ok) { page = PAGE_HOME; nrows = build_rows(page, ingame, rows, 24); at = home_at; }
            } else {
                if (dy && nrows > 0) at = ((at + dy) % nrows + nrows) % nrows;
                if (back) {
                    if (page == PAGE_HOME) { result = 0; break; }
                    if (ingame && page == PAGE_OPTIONS) { result = 0; break; }
                    if (page == PAGE_PAD || page == PAGE_KEYS) {
                        page = PAGE_CONTROLS; nrows = build_rows(page, ingame, rows, 24); at = 0;
                    } else if (ingame && page == PAGE_CONTROLS) {
                        page = PAGE_OPTIONS; nrows = build_rows(page, ingame, rows, 24); at = 0;
                    } else {
                        page = PAGE_HOME; nrows = build_rows(page, ingame, rows, 24); at = home_at;
                    }
                } else if (clr && nrows > 0 && rows[at].id >= ROW_BIND_BASE && rows[at].id < ROW_BIND_BASE + PSX_BTN_COUNT) {
                    int bidx = rows[at].id - ROW_BIND_BASE;
                    if (page == PAGE_PAD) g_ctx.cfg->bindings.pad_btn[bidx] = -1;
                    else g_ctx.cfg->bindings.key_code[bidx] = 0;
                    psx_launcher_save(g_ctx.cfg, g_ctx.cfg_path);
                    if (ingame) apply_live_settings(g_ctx.cfg);
                } else if (dx && nrows > 0 && rows[at].is_choice) {
                    step_val(rows[at].id, dx > 0 ? 1 : -1, ingame);
                } else if (ok && nrows > 0) {
                    int rid = rows[at].id;
                    if (rid == ROW_START_GAME) {
                        if (g_ctx.version_count <= 0) {
                            snprintf(toast, sizeof(toast), "NO GAME FILES - OPTIONS > CHOOSE GAME FOLDER");
                            toast_until = now + 3500u;
                        } else {
                            psx_launcher_save(g_ctx.cfg, g_ctx.cfg_path);
                            result = 1; break;
                        }
                    } else if (!ingame && rid == ROW_CHOOSE_FOLDER) {
                        psx_launcher_save(g_ctx.cfg,g_ctx.cfg_path);result=4;break;
                    } else if (!ingame && rid == ROW_DEFAULT_FOLDER) {
                        psx_launcher_save(g_ctx.cfg,g_ctx.cfg_path);result=5;break;
                    } else if (!ingame && rid == ROW_RESCAN_FOLDER) {
                        psx_launcher_save(g_ctx.cfg,g_ctx.cfg_path);result=6;break;
                    } else if (rid == ROW_RETURN_LAUNCHER) {
                        psx_launcher_save(g_ctx.cfg, g_ctx.cfg_path);
                        result = 3; break;
                    } else if (rid == ROW_QUIT) {
                        result = ingame ? 2 : 0; break;
                    } else if (rid == ROW_GO_OPTIONS) {
                        home_at = at; page = PAGE_OPTIONS; nrows = build_rows(page, ingame, rows, 24); at = 0;
                    } else if (rid == ROW_GO_CONTROLS) {
                        home_at = at; page = PAGE_CONTROLS; nrows = build_rows(page, ingame, rows, 24); at = 0;
                    } else if (rid == ROW_GO_CREDITS) {
                        home_at = at; page = PAGE_CREDITS;
                    } else if (rid == ROW_GO_PAD) {
                        opt_at = at; page = PAGE_PAD; nrows = build_rows(page, ingame, rows, 24); at = 0;
                    } else if (rid == ROW_GO_KEYS) {
                        opt_at = at; page = PAGE_KEYS; nrows = build_rows(page, ingame, rows, 24); at = 0;
                    } else if (rid == ROW_BACK) {
                        if (ingame && page == PAGE_OPTIONS) { result = 0; break; }
                        if (page == PAGE_PAD || page == PAGE_KEYS) {
                            page = PAGE_CONTROLS; nrows = build_rows(page, ingame, rows, 24); at = opt_at;
                        } else if (ingame && page == PAGE_CONTROLS) {
                            page = PAGE_OPTIONS; nrows = build_rows(page, ingame, rows, 24); at = 0;
                        } else {
                            page = PAGE_HOME; nrows = build_rows(page, ingame, rows, 24); at = home_at;
                        }
                    } else if (rid == ROW_RESET_NVRAM) {
                        if (g_ctx.nvram_path[0]) remove(g_ctx.nvram_path);
                        snprintf(toast, sizeof(toast), "ARCADE NVRAM CLEARED.");
                        toast_until = now + 2500u;
                    } else if (rid == ROW_RESET_ALL) {
                        int keep_ver = g_ctx.cfg->selected_version;
                        psx_launcher_defaults(g_ctx.cfg);
                        if (g_ctx.version_count > 0 && keep_ver >= 0 && keep_ver < g_ctx.version_count)
                            g_ctx.cfg->selected_version = keep_ver;
                        psx_sdl_apply_output_mode(g_ctx.cfg->output_mode);
                        psx_launcher_save(g_ctx.cfg, g_ctx.cfg_path);
                        if (ingame) apply_live_settings(g_ctx.cfg);
                        snprintf(toast, sizeof(toast), "DEFAULTS RESTORED.");
                        toast_until = now + 2500u;
                    } else if (rid == ROW_BIND_RESET) {
                        psx_input_default_bindings(&g_ctx.cfg->bindings);
                        psx_launcher_save(g_ctx.cfg, g_ctx.cfg_path);
                        if (ingame) apply_live_settings(g_ctx.cfg);
                        snprintf(toast, sizeof(toast), "CONTROLS RESET.");
                        toast_until = now + 2500u;
                    } else if (rid >= ROW_BIND_BASE && rid < ROW_BIND_BASE + PSX_BTN_COUNT) {
                        waiting = 1; wait_since = now;
                    } else if (rows[at].is_choice) {
                        step_val(rid, 1, ingame);
                    }
                }
            }
        }

        /* ---- Render ---- */
        if (page == PAGE_HOME) {
            if (g_gfx.bg_home) SDL_RenderCopy(ren, g_gfx.bg_home, NULL, NULL);
            else draw_rect(ren, 0, 0, UI_W, UI_H, 0x6E6E70u);

            if (g_gfx.logo_tex) {
                SDL_FRect lr = { (UI_W - (float)KH_LOGO_W) * 0.5f, 114.0f, (float)KH_LOGO_W, (float)KH_LOGO_H };
                SDL_RenderCopyF(ren, g_gfx.logo_tex, NULL, &lr);
            }
            const char *tstr = g_ctx.app_title ? g_ctx.app_title : "Killers' Heaven";
            draw_text(ren, 3, UI_W * 0.5f, 294.0f, 1, C_HOME_INK, tstr);
            draw_text(ren, 1, UI_W * 0.5f, 330.0f, 1, C_HOME_SUB, "RECOMPILED BY KILLERS' HEAVEN, 2026");

            for (int i = 0; i < nrows; i++) {
                float y = 432.0f + i * 54.0f;
                int sel = (i == at);
                if (sel) draw_sel_bar(ren, 320.0f, y - 34.0f, 384.0f, 50.0f, C_HOME_BAR);
                draw_text(ren, 3, UI_W * 0.5f, y, 1, sel ? C_PURE_WHITE : C_HOME_INK, rows[i].label);
            }

            if (toast[0] && !SDL_TICKS_PASSED(now, toast_until)) {
                draw_text(ren, 0, UI_W * 0.5f, 690.0f, 1, C_RED, toast);
            }
            draw_text(ren, 0, UI_W * 0.5f, 712.0f, 1, C_HOME_INK, copy_line);
            draw_text(ren, 0, UI_W * 0.5f, 732.0f, 1, C_HOME_INK, "A free fan project, not affiliated with or endorsed by the rights holders.");
            draw_text(ren, 0, UI_W * 0.5f, 752.0f, 1, C_HOME_INK, "Requires your own copy of the game.");
        } else {
            if (g_gfx.bg_dark) SDL_RenderCopy(ren, g_gfx.bg_dark, NULL, NULL);
            else draw_rect(ren, 0, 0, UI_W, UI_H, 0x101010u);

            const char *hdr = "OPTIONS";
            if (page == PAGE_CONTROLS) hdr = "CONTROLS";
            else if (page == PAGE_PAD) hdr = "GAMEPAD BUTTONS";
            else if (page == PAGE_KEYS) hdr = "KEYBOARD KEYS";
            else if (page == PAGE_CREDITS) hdr = "CREDITS";
            draw_text(ren, 4, 48.0f, 72.0f, 0, C_WHITE, hdr);
            if (g_ctx.subtitle && g_ctx.subtitle[0]) {
                draw_text(ren, 2, UI_W - 48.0f, 72.0f, 2, C_GREY, g_ctx.subtitle);
            }
            draw_rect(ren, 48.0f, 90.0f, UI_W - 96.0f, 3.0f, C_RED);

            if (page == PAGE_CREDITS) {
                for (int i = 0; i < ncred; i++) {
                    uint32_t col = C_WHITE;
                    if (strstr(cred_lines[i], "KILLERS' HEAVEN")) col = C_GOLD;
                    else if (cred_lines[i][0] == '-') col = C_GREY;
                    char fit[128];
                    fit_text(1, UI_W - 104.0f, cred_lines[i], fit, sizeof(fit));
                    draw_text(ren, 1, 52.0f, 142.0f + i * 32.0f, 0, col, fit);
                }
                draw_text(ren, 0, 48.0f, UI_H - 28.0f, 0, C_HELP, "ENTER OR A: OK   ESC OR B: BACK");
            } else {
                const int SHOW = 12;
                int first = at - SHOW / 2;
                if (first < 0) first = 0;
                if (first > nrows - SHOW) first = nrows - SHOW;
                if (first < 0) first = 0;
                int end = (first + SHOW < nrows) ? (first + SHOW) : nrows;

                for (int i = first; i < end; i++) {
                    const MenuRow *mr = &rows[i];
                    float y = 148.0f + (i - first) * 44.0f;
                    int sel = (i == at);
                    if (sel) draw_sel_bar(ren, 36.0f, y - 31.0f, UI_W - 72.0f, 42.0f, C_SEL_BG);
                    draw_text(ren, 2, 52.0f, y, 0, sel ? C_GOLD : C_WHITE, mr->label);

                    char val[160] = "";
                    if (mr->id >= ROW_BIND_BASE && mr->id < ROW_BIND_BASE + PSX_BTN_COUNT) {
                        int bidx = mr->id - ROW_BIND_BASE;
                        if (sel && waiting) snprintf(val, sizeof(val), "%s", page == PAGE_PAD ? "PRESS A BUTTON" : "PRESS A KEY");
                        else if (page == PAGE_PAD) snprintf(val, sizeof(val), "%s", pad_btn_name(g_ctx.cfg->bindings.pad_btn[bidx]));
                        else snprintf(val, sizeof(val), "%s", key_code_name(g_ctx.cfg->bindings.key_code[bidx]));
                    } else if (mr->is_choice) {
                        get_val_str(mr->id, g_ctx.cfg, val, sizeof(val));
                    }
                    if (val[0]) {
                        char vf[160];
                        fit_text(2, 460.0f, val, vf, sizeof(vf));
                        draw_text(ren, 2, UI_W - 52.0f, y, 2, sel ? C_GOLD : C_GREY, vf);
                    }
                }
                if (first > 0) draw_text(ren, 1, UI_W * 0.5f, 118.0f, 1, C_HELP, "^");
                if (first + SHOW < nrows) draw_text(ren, 1, UI_W * 0.5f, 148.0f + SHOW * 44.0f - 8.0f, 1, C_HELP, "V");

                if (toast[0] && !SDL_TICKS_PASSED(now, toast_until)) {
                    draw_text(ren, 0, 48.0f, UI_H - 52.0f, 0, C_GOLD, toast);
                }
                draw_text(ren, 0, 48.0f, UI_H - 28.0f, 0, C_HELP,
                          waiting ? (page == PAGE_PAD ? "PRESS A BUTTON OR TRIGGER   BACK: CANCEL" : "PRESS A KEY   ESC: CANCEL")
                                  : (page == PAGE_CONTROLS
                                         ? "IN-GAME MENU SHORTCUT: L3+R3  OR  SELECT+L1+R1  OR  MENU BUTTON"
                                         : "ARROWS, D-PAD OR MOUSE: CHOOSE AND CHANGE   ENTER OR A: OK   ESC OR B: BACK"));
            }
        }

        SDL_RenderPresent(ren);
        SDL_Delay(16);
    }

    if (pad) SDL_GameControllerClose(pad);
    SDL_RenderSetLogicalSize(ren, 0, 0);
    SDL_RenderSetScale(ren, 1.0f, 1.0f);
    SDL_RenderSetViewport(ren, NULL);
    SDL_RenderSetClipRect(ren, NULL);
    gfx_free();
    return result;
}

int psx_launcher_run(const char *app_title,
                     const char *subtitle,
                     const char *const *version_labels,
                     int version_count,
                     const char *storage_dir,
                     const char *nvram_path,
                     const char *cfg_path,
                     const char *help_text,
                     PsxLauncherConfig *cfg) {
    if (!cfg) return version_count > 0 ? 0 : -1;
    if (version_count > 0 && (cfg->selected_version < 0 || cfg->selected_version >= version_count))
        cfg->selected_version = 0;

    memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.cfg = cfg;
    g_ctx.app_title = app_title ? app_title : "Killers' Heaven";
    g_ctx.subtitle = subtitle ? subtitle : "";
    g_ctx.versions = version_labels;
    g_ctx.version_count = version_count;
    if (storage_dir) snprintf(g_ctx.storage_dir, sizeof(g_ctx.storage_dir), "%s", storage_dir);
    if (nvram_path)  snprintf(g_ctx.nvram_path,  sizeof(g_ctx.nvram_path),  "%s", nvram_path);
    if (cfg_path)    snprintf(g_ctx.cfg_path,    sizeof(g_ctx.cfg_path),    "%s", cfg_path);
    if (help_text)   snprintf(g_ctx.help_text,   sizeof(g_ctx.help_text),   "%s", help_text);
    g_ctx.is_ehrgeiz = (app_title && (strstr(app_title, "Ehrgeiz") != NULL ||
                                      strstr(app_title, "EHRGEIZ") != NULL)) ? 1 : 0;
    if (!g_ctx.is_ehrgeiz && cfg->fps_cap == 2) cfg->fps_cap = 1;
    cfg->arc_test_mode = 0;
    g_ctx.initialized = 1;
    psx_sdl_apply_output_mode(cfg->output_mode);

    int res = run_menu_loop(PAGE_HOME, 0);
    if(res==4)return -2;
    if(res==5)return -3;
    if(res==6)return -4;
    if (res != 1) return -1;
    return cfg->selected_version;
}

int psx_launcher_open_ingame(void) {
    if (!g_ctx.initialized || !g_ctx.cfg) return 0;
    int res = run_menu_loop(PAGE_OPTIONS, 1);
    psx_win32_reset_vblank_clock();
    if (res == 3) return 2;
    return (res == 2) ? 1 : 0;
}

void psx_launcher_show_status(const char *banner, const char *subtitle, const char *status) {
    SDL_Window *win = (SDL_Window *)psx_sdl_get_window();
    SDL_Renderer *ren = (SDL_Renderer *)psx_sdl_get_renderer();
    if (!win || !ren) return;

    int ow = 0, oh = 0;
    SDL_GetRendererOutputSize(ren, &ow, &oh);
    float sc = (ow > 0 && oh > 0) ? fminf((float)ow / UI_W, (float)oh / UI_H) : 1.0f;
    if (!gfx_init(ren, sc)) return;
    SDL_RenderSetLogicalSize(ren, UI_W, UI_H);

    for (int f = 0; f < 2; f++) {
        if (g_gfx.bg_dark) SDL_RenderCopy(ren, g_gfx.bg_dark, NULL, NULL);
        else draw_rect(ren, 0, 0, UI_W, UI_H, 0x101010u);

        draw_text(ren, 4, 48.0f, 72.0f, 0, C_WHITE, banner ? banner : "KILLERS' HEAVEN");
        if (subtitle && subtitle[0]) draw_text(ren, 2, UI_W - 48.0f, 72.0f, 2, C_GREY, subtitle);
        draw_rect(ren, 48.0f, 90.0f, UI_W - 96.0f, 3.0f, C_RED);

        draw_sel_bar(ren, 36.0f, 354.0f, UI_W - 72.0f, 64.0f, C_SEL_BG);
        draw_text(ren, 2, UI_W * 0.5f, 394.0f, 1, C_GOLD, status ? status : "LOADING...");

        draw_text(ren, 0, 48.0f, UI_H - 28.0f, 0, C_HELP, "RECOMPILED BY KILLERS' HEAVEN, 2026");
        SDL_RenderPresent(ren);
        SDL_Delay(16);
    }

    SDL_RenderSetLogicalSize(ren, 0, 0);
    SDL_RenderSetScale(ren, 1.0f, 1.0f);
    SDL_RenderSetViewport(ren, NULL);
    SDL_RenderSetClipRect(ren, NULL);
    gfx_free();
}

#endif /* PSX_USE_SDL */
