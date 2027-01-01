#ifdef PSX_USE_SDL
#include "psx_win32.h"
#include "psx_display_layout.h"
#include "psx_gpu.h"
#include "splash_kit.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static SDL_Window   *g_win = NULL;
static SDL_Renderer *g_ren = NULL;
static SDL_Texture  *g_tex = NULL;
static int g_tex_w = 0, g_tex_h = 0;
static uint32_t *g_fb32 = NULL;
static int g_fb_w = 0, g_fb_h = 0;
static int g_quit = 0;

static SDL_GameController *g_pad[2] = { NULL, NULL };
static uint64_t g_qpf = 0, g_vblank_epoch = 0, g_fps_t0 = 0;
static int g_fps_frames = 0;
static double g_last_fps = 0.0;
static int g_is_fullscreen = 0;
#ifndef __ANDROID__
static int g_output_mode = -1;
#endif
static int g_coin_edge = 0;
static int g_service_held = 0;
static int g_test_held = 0;
static int g_menu_edge = 0;
static int g_menu_held_prev = 0;

#ifdef __ANDROID__
#define MAX_TOUCH 10
typedef struct { SDL_FingerID id; float x, y; int active; } TouchPt;
static TouchPt g_touches[MAX_TOUCH];
static uint16_t g_touch_pad = 0;
static int g_touch_scale_prev = 0;
static int g_show_touch_overlay = 0;
#endif
static int g_touch_mode = 0; /* 0 = Auto, 1 = Off, 2 = On */
static PsxInputBindings g_bindings;
static int g_bindings_inited = 0;

static const uint16_t k_btn_mask[PSX_BTN_COUNT] = {
    0x0040u, /* Cross */
    0x0020u, /* Circle */
    0x0080u, /* Square */
    0x0010u, /* Triangle */
    0x0004u, /* L1 */
    0x0008u, /* R1 */
    0x0001u, /* L2 */
    0x0002u, /* R2 */
    0x0800u, /* Start */
    0x0100u, /* Select/Coin */
    0x1000u, /* Up */
    0x4000u, /* Down */
    0x8000u, /* Left */
    0x2000u, /* Right */
    0x0000u, /* Arcade Service (polled separately) */
    0x0000u, /* Arcade Test (polled separately) */
    0x0000u, /* In-Game Menu (polled separately) */
};

void psx_input_default_bindings(PsxInputBindings *b) {
    if (!b) return;
    b->pad_btn[PSX_BTN_CROSS]    = SDL_CONTROLLER_BUTTON_A;
    b->pad_btn[PSX_BTN_CIRCLE]   = SDL_CONTROLLER_BUTTON_B;
    b->pad_btn[PSX_BTN_SQUARE]   = SDL_CONTROLLER_BUTTON_X;
    b->pad_btn[PSX_BTN_TRIANGLE] = SDL_CONTROLLER_BUTTON_Y;
    b->pad_btn[PSX_BTN_L1]       = SDL_CONTROLLER_BUTTON_LEFTSHOULDER;
    b->pad_btn[PSX_BTN_R1]       = SDL_CONTROLLER_BUTTON_RIGHTSHOULDER;
    b->pad_btn[PSX_BTN_L2]       = PSX_PAD_AXIS_LT;
    b->pad_btn[PSX_BTN_R2]       = PSX_PAD_AXIS_RT;
    b->pad_btn[PSX_BTN_START]    = SDL_CONTROLLER_BUTTON_START;
    b->pad_btn[PSX_BTN_SELECT]   = SDL_CONTROLLER_BUTTON_BACK;
    b->pad_btn[PSX_BTN_UP]       = SDL_CONTROLLER_BUTTON_DPAD_UP;
    b->pad_btn[PSX_BTN_DOWN]     = SDL_CONTROLLER_BUTTON_DPAD_DOWN;
    b->pad_btn[PSX_BTN_LEFT]     = SDL_CONTROLLER_BUTTON_DPAD_LEFT;
    b->pad_btn[PSX_BTN_RIGHT]    = SDL_CONTROLLER_BUTTON_DPAD_RIGHT;
    b->pad_btn[PSX_BTN_SERVICE]  = -1;
    b->pad_btn[PSX_BTN_TEST]     = -1;
    b->pad_btn[PSX_BTN_MENU]     = SDL_CONTROLLER_BUTTON_GUIDE;

    b->key_code[PSX_BTN_CROSS]    = SDL_SCANCODE_Z;
    b->key_code[PSX_BTN_CIRCLE]   = SDL_SCANCODE_X;
    b->key_code[PSX_BTN_SQUARE]   = SDL_SCANCODE_C;
    b->key_code[PSX_BTN_TRIANGLE] = SDL_SCANCODE_V;
    b->key_code[PSX_BTN_L1]       = SDL_SCANCODE_Q;
    b->key_code[PSX_BTN_R1]       = SDL_SCANCODE_E;
    b->key_code[PSX_BTN_L2]       = SDL_SCANCODE_1;
    b->key_code[PSX_BTN_R2]       = SDL_SCANCODE_2;
    b->key_code[PSX_BTN_START]    = SDL_SCANCODE_RETURN;
    b->key_code[PSX_BTN_SELECT]   = SDL_SCANCODE_SPACE;
    b->key_code[PSX_BTN_UP]       = SDL_SCANCODE_UP;
    b->key_code[PSX_BTN_DOWN]     = SDL_SCANCODE_DOWN;
    b->key_code[PSX_BTN_LEFT]     = SDL_SCANCODE_LEFT;
    b->key_code[PSX_BTN_RIGHT]    = SDL_SCANCODE_RIGHT;
    b->key_code[PSX_BTN_SERVICE]  = SDL_SCANCODE_F9;
    b->key_code[PSX_BTN_TEST]     = SDL_SCANCODE_F10;
    b->key_code[PSX_BTN_MENU]     = SDL_SCANCODE_F1;
}

static void ensure_bindings(void) {
    if (!g_bindings_inited) {
        psx_input_default_bindings(&g_bindings);
        g_bindings_inited = 1;
    }
}

void psx_sdl_set_bindings(const PsxInputBindings *b) {
    if (!b) return;
    g_bindings = *b;
    g_bindings_inited = 1;
}

void psx_sdl_set_touch_mode(int mode) {
    if (mode < 0 || mode > 2) mode = 0;
    g_touch_mode = mode;
}

void psx_sdl_request_quit(void) { g_quit = 1; }

void *psx_sdl_get_renderer(void) { return (void *)g_ren; }
void *psx_sdl_get_window(void)   { return (void *)g_win; }

static PsxDisplayCfg g_cfg = {
    2, 960, 720, 0, 0, 1, 1, 1,
    "Killers' Heaven PS1 Static Recomp"
};

void psx_win32_configure(const PsxDisplayCfg *cfg) {
    if (!cfg) return;
    g_cfg = *cfg;
    if (g_cfg.scale < 1) g_cfg.scale = 1;
    if (g_cfg.scale > 4) g_cfg.scale = 4;
    if (!g_cfg.title || !g_cfg.title[0]) g_cfg.title = "Killers' Heaven PS1 Static Recomp";
    psx_gpu_set_scale(g_cfg.scale);
    psx_gpu_set_tween(g_cfg.fps_cap == 2);
}

static void open_controllers(void) {
    int n = SDL_NumJoysticks();
    int slot = 0;
    for (int i = 0; i < n && slot < 2; i++) {
        if (SDL_IsGameController(i) && !g_pad[slot]) {
            g_pad[slot] = SDL_GameControllerOpen(i);
            slot++;
        }
    }
}

static void apply_filter_hint(void) {
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, g_cfg.filter_linear ? "linear" : "nearest");
    if (g_tex) {
        SDL_DestroyTexture(g_tex);
        g_tex = NULL;
        g_tex_w = g_tex_h = 0;
    }
}

void psx_sdl_apply_filter(int filter_linear) {
    g_cfg.filter_linear = filter_linear ? 1 : 0;
    apply_filter_hint();
}

void psx_sdl_apply_display(int scale, int filter_linear, int aspect_mode, int fps_cap) {
    if (scale < 1) scale = 1;
    if (scale > 4) scale = 4;
    if (aspect_mode < 0 || aspect_mode > 2) aspect_mode = 0;
    int flt_changed = (g_cfg.filter_linear != (filter_linear ? 1 : 0));
    g_cfg.scale = scale;
    g_cfg.filter_linear = filter_linear ? 1 : 0;
    g_cfg.aspect_mode = aspect_mode;
    g_cfg.fps_cap = fps_cap;
    psx_gpu_set_scale(scale);
    psx_gpu_set_tween(fps_cap == 2);
    if (flt_changed) apply_filter_hint();
}

int psx_sdl_apply_output_mode(int mode) {
#ifdef __ANDROID__
    (void)mode;
    return 1; /* Android uses device output size; no desktop resize. */
#else
    if (!g_win) return 0;
    mode=psx_output_normalize(mode);
    if (g_output_mode==mode) return 1;
    PsxOutputChoice p=psx_output_choice(mode);
    if (p.fullscreen) {
        if (SDL_SetWindowFullscreen(g_win,SDL_WINDOW_FULLSCREEN_DESKTOP)!=0) return 0;
    } else {
        if ((SDL_GetWindowFlags(g_win)&SDL_WINDOW_FULLSCREEN)!=0 && SDL_SetWindowFullscreen(g_win,0)!=0) return 0;
        int display=SDL_GetWindowDisplayIndex(g_win); if(display<0)display=0;
        SDL_Rect bounds;
        if(SDL_GetDisplayUsableBounds(display,&bounds)==0 || SDL_GetDisplayBounds(display,&bounds)==0) {
            int t=0,l=0,b=0,r=0;
            if(SDL_GetWindowBordersSize(g_win,&t,&l,&b,&r)==0 && bounds.w>l+r && bounds.h>t+b) {bounds.w-=l+r;bounds.h-=t+b;}
            psx_window_fit(&p.w,&p.h,bounds.w,bounds.h);
        }
        SDL_SetWindowSize(g_win,p.w,p.h);
        SDL_SetWindowPosition(g_win,SDL_WINDOWPOS_CENTERED_DISPLAY(display),SDL_WINDOWPOS_CENTERED_DISPLAY(display));
    }
    g_is_fullscreen=(SDL_GetWindowFlags(g_win)&SDL_WINDOW_FULLSCREEN)!=0;
    g_output_mode=mode;
    g_cfg.win_w=p.w;g_cfg.win_h=p.h;g_cfg.fullscreen=g_is_fullscreen;
    return 1;
#endif
}

int psx_win32_init(int width, int height) {
    if (g_cfg.win_w > 0 && g_cfg.win_h > 0) {
        width = g_cfg.win_w;
        height = g_cfg.win_h;
    }
#ifdef __ANDROID__
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
#endif
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "[PSX-SDL] SDL_Init failed: %s\n", SDL_GetError());
        return -1;
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, g_cfg.filter_linear ? "linear" : "nearest");
    psx_gpu_set_scale(g_cfg.scale);

    Uint32 flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;
#ifdef __ANDROID__
    flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    g_is_fullscreen = 1;
#else
    if (g_cfg.fullscreen) {
        flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
        g_is_fullscreen = 1;
    }
#endif
    g_win = SDL_CreateWindow(g_cfg.title,
                             SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                             width, height, flags);
    if (!g_win) {
        fprintf(stderr, "[PSX-SDL] SDL_CreateWindow failed: %s\n", SDL_GetError());
        return -1;
    }
    g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_ACCELERATED);
    if (!g_ren) g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_SOFTWARE);
    if (!g_ren) {
        fprintf(stderr, "[PSX-SDL] SDL_CreateRenderer failed: %s\n", SDL_GetError());
        return -1;
    }
    open_controllers();
    g_qpf = SDL_GetPerformanceFrequency();
    g_vblank_epoch = SDL_GetPerformanceCounter();
    g_fps_t0 = g_vblank_epoch;
    printf("[PSX-SDL] Display ready: %dx%d, scale=%dx, fps_cap=%s\n",
           width, height, psx_gpu_get_scale(), g_cfg.fps_cap ? "59.94Hz" : "Uncapped");
    fflush(stdout);
    return 0;
}

static SDL_Texture *make_splash_tex(const uint32_t *pic, int w, int h) {
    if (!g_ren || !pic || w <= 0 || h <= 0) return NULL;
    size_t cnt = (size_t)w * (size_t)h;
    uint32_t *rgba = (uint32_t *)malloc(cnt * 4u);
    if (!rgba) return NULL;
    for (size_t i = 0; i < cnt; i++) rgba[i] = 0xFF000000u | pic[i];
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    SDL_Texture *tex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, w, h);
    if (tex) SDL_UpdateTexture(tex, NULL, rgba, w * 4);
    free(rgba);
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, g_cfg.filter_linear ? "linear" : "nearest");
    return tex;
}

void psx_win32_show_splash(const uint8_t *png16, size_t n16,
                           const uint8_t *png4,  size_t n4) {
    if (!g_ren || !png16 || !n16 || !png4 || !n4) return;
    int w16 = 0, h16 = 0, w4 = 0, h4 = 0;
    uint32_t *pic16 = kh_png_read(png16, n16, &w16, &h16);
    uint32_t *pic4  = kh_png_read(png4,  n4,  &w4,  &h4);
    if (!pic16 || !pic4 || w16 <= 0 || h16 <= 0 || w4 <= 0 || h4 <= 0) {
        free(pic16);
        free(pic4);
        return;
    }
    SDL_Texture *tex16 = make_splash_tex(pic16, w16, h16);
    SDL_Texture *tex4  = make_splash_tex(pic4,  w4,  h4);
    free(pic16);
    free(pic4);
    if (!tex16 || !tex4) {
        if (tex16) SDL_DestroyTexture(tex16);
        if (tex4)  SDL_DestroyTexture(tex4);
        return;
    }

    Uint32 t0 = SDL_GetTicks();
    for (;;) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) g_quit = 1;
        }
        if (g_quit) break;
        int ms = (int)(SDL_GetTicks() - t0);
        int level = kh_splash_level(ms);
        if (level < 0) break;

        int cw = 0, ch = 0;
        SDL_GetRendererOutputSize(g_ren, &cw, &ch);
        if (cw > 0 && ch > 0) {
            int is16 = kh_splash_pick(cw, ch);
            int pw = is16 ? w16 : w4;
            int ph = is16 ? h16 : h4;
            int r[4];
            kh_splash_place(pw, ph, cw, ch, r);
            uint32_t edge = kh_splash_fade(KH_SPLASH_EDGE, level);
            Uint8 mod = (Uint8)(level >= 256 ? 255 : (level < 0 ? 0 : level));
            SDL_Texture *tex = is16 ? tex16 : tex4;
            SDL_Rect dst = { r[0], r[1], r[2], r[3] };
            SDL_SetRenderDrawColor(g_ren, (Uint8)((edge >> 16) & 255u),
                                   (Uint8)((edge >> 8) & 255u),
                                   (Uint8)(edge & 255u), 255);
            SDL_RenderClear(g_ren);
            SDL_SetTextureColorMod(tex, mod, mod, mod);
            SDL_RenderCopy(g_ren, tex, NULL, &dst);
            SDL_RenderPresent(g_ren);
        }
        SDL_Delay(12);
    }
    SDL_DestroyTexture(tex16);
    SDL_DestroyTexture(tex4);
    psx_win32_reset_vblank_clock();
}

#ifdef __ANDROID__
static void update_touch_pad(void) {
    uint16_t pad = 0;
    int scale_btn = 0;
    for (int i = 0; i < MAX_TOUCH; i++) {
        if (!g_touches[i].active) continue;
        float x = g_touches[i].x, y = g_touches[i].y;
        /* Left D-Pad zone */
        if (x < 0.30f && y > 0.45f) {
            float dx = x - 0.14f, dy = y - 0.72f;
            if (dy < -0.05f) pad |= 0x1000u; /* Up */
            if (dx >  0.05f) pad |= 0x2000u; /* Right */
            if (dy >  0.05f) pad |= 0x4000u; /* Down */
            if (dx < -0.05f) pad |= 0x8000u; /* Left */
        }
        /* Right face buttons (Cross/Circle/Square/Triangle diamond) */
        if (x > 0.70f && y > 0.45f) {
            float dx = x - 0.85f, dy = y - 0.72f;
            if (dy >  0.05f) pad |= 0x0040u; /* Cross */
            if (dx >  0.05f) pad |= 0x0020u; /* Circle */
            if (dx < -0.05f) pad |= 0x0080u; /* Square */
            if (dy < -0.05f) pad |= 0x0010u; /* Triangle */
        }
        /* Shoulders + Start/Select + Res scale button */
        if (y < 0.18f) {
            if (x < 0.20f) pad |= 0x0004u; /* L1 */
            else if (x > 0.80f && x < 0.92f) pad |= 0x0008u; /* R1 */
            else if (x >= 0.92f) scale_btn = 1; /* Cycle 1x-4x */
            else if (x >= 0.38f && x <= 0.49f) pad |= 0x0100u; /* Select */
            else if (x >= 0.51f && x <= 0.62f) pad |= 0x0800u; /* Start */
        }
    }
    if (scale_btn && !g_touch_scale_prev) {
        g_menu_edge = 1; /* Top-right touch button opens the in-game menu */
    }
    g_touch_scale_prev = scale_btn;
    g_touch_pad = pad;
}

static void draw_touch_overlay(int cw, int ch) {
    SDL_SetRenderDrawBlendMode(g_ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(g_ren, 255, 255, 255, 55);
    SDL_Rect dpad = { (int)(cw * 0.05f), (int)(ch * 0.54f), (int)(cw * 0.18f), (int)(ch * 0.36f) };
    SDL_Rect face = { (int)(cw * 0.76f), (int)(ch * 0.54f), (int)(cw * 0.18f), (int)(ch * 0.36f) };
    SDL_Rect l1   = { (int)(cw * 0.02f), (int)(ch * 0.02f), (int)(cw * 0.16f), (int)(ch * 0.11f) };
    SDL_Rect r1   = { (int)(cw * 0.80f), (int)(ch * 0.02f), (int)(cw * 0.11f), (int)(ch * 0.11f) };
    SDL_Rect resb = { (int)(cw * 0.92f), (int)(ch * 0.02f), (int)(cw * 0.07f), (int)(ch * 0.11f) };
    SDL_Rect sel  = { (int)(cw * 0.38f), (int)(ch * 0.03f), (int)(cw * 0.10f), (int)(ch * 0.09f) };
    SDL_Rect sta  = { (int)(cw * 0.52f), (int)(ch * 0.03f), (int)(cw * 0.10f), (int)(ch * 0.09f) };
    SDL_RenderDrawRect(g_ren, &dpad);
    SDL_RenderDrawRect(g_ren, &face);
    SDL_RenderDrawRect(g_ren, &l1);
    SDL_RenderDrawRect(g_ren, &r1);
    SDL_RenderDrawRect(g_ren, &resb);
    SDL_RenderDrawRect(g_ren, &sel);
    SDL_RenderDrawRect(g_ren, &sta);
}
#endif

static void pump_events(void) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT) g_quit = 1;
        else if (ev.type == SDL_CONTROLLERDEVICEADDED || ev.type == SDL_CONTROLLERDEVICEREMOVED) {
            for (int i = 0; i < 2; i++) {
                if (g_pad[i] && !SDL_GameControllerGetAttached(g_pad[i])) {
                    SDL_GameControllerClose(g_pad[i]);
                    g_pad[i] = NULL;
                }
            }
            open_controllers();
        } else if (ev.type == SDL_KEYDOWN && !ev.key.repeat) {
            SDL_Keycode k = ev.key.keysym.sym;
            if (k == SDLK_ESCAPE) g_menu_edge = 1;
            else if (k == SDLK_AC_BACK) {
                /* Open menu on Android Back, ignoring duplicate B press from a pad */
                if (!(g_pad[0] && SDL_GameControllerGetButton(g_pad[0], SDL_CONTROLLER_BUTTON_B))) {
                    g_menu_edge = 1;
                }
            } else if (k == SDLK_F1) {
                g_menu_edge = 1;
            } else if (k == SDLK_F2) {
                g_cfg.aspect_mode = (g_cfg.aspect_mode + 1) % 3;
            } else if (k == SDLK_F3) {
                g_cfg.filter_linear = !g_cfg.filter_linear;
                apply_filter_hint();
            } else if (k == SDLK_F11 || (k == SDLK_RETURN && (ev.key.keysym.mod & KMOD_ALT))) {
#ifndef __ANDROID__
                int next = !g_is_fullscreen;
                if (SDL_SetWindowFullscreen(g_win, next ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0)==0) {
                    g_is_fullscreen = next; g_output_mode = -1;
                }
#endif
            } else if (k == SDLK_F12) {
                psx_gpu_dump_ppm("vram_live.ppm", "screenshot.ppm");
            } else if (k == SDLK_5 || k == SDLK_6) {
                g_coin_edge = 1;
            }
        }
#ifdef __ANDROID__
        else if (ev.type == SDL_FINGERDOWN || ev.type == SDL_FINGERMOTION) {
            if (ev.type == SDL_FINGERDOWN && g_pad[0] == NULL) g_show_touch_overlay = 1;
            int idx = -1;
            for (int i = 0; i < MAX_TOUCH; i++) {
                if (g_touches[i].active && g_touches[i].id == ev.tfinger.fingerId) { idx = i; break; }
            }
            if (idx < 0) {
                for (int i = 0; i < MAX_TOUCH; i++) if (!g_touches[i].active) { idx = i; break; }
            }
            if (idx >= 0) {
                g_touches[idx].id = ev.tfinger.fingerId;
                g_touches[idx].x = ev.tfinger.x;
                g_touches[idx].y = ev.tfinger.y;
                g_touches[idx].active = 1;
            }
            update_touch_pad();
        } else if (ev.type == SDL_FINGERUP) {
            for (int i = 0; i < MAX_TOUCH; i++) {
                if (g_touches[i].active && g_touches[i].id == ev.tfinger.fingerId) {
                    g_touches[i].active = 0;
                }
            }
            update_touch_pad();
        }
#endif
    }
}

int psx_win32_is_fps_capped(void) {
    return g_cfg.fps_cap ? 1 : 0;
}

void psx_win32_reset_vblank_clock(void) {
    if (g_qpf == 0) g_qpf = SDL_GetPerformanceFrequency();
    g_vblank_epoch = SDL_GetPerformanceCounter();
    g_fps_t0 = g_vblank_epoch;
    g_fps_frames = 0;
}

uint64_t psx_win32_now_us(void) {
    if (g_qpf == 0) g_qpf = SDL_GetPerformanceFrequency();
    if (g_vblank_epoch == 0) g_vblank_epoch = SDL_GetPerformanceCounter();
    uint64_t now = SDL_GetPerformanceCounter();
    if (now <= g_vblank_epoch) return 0;
    return (uint64_t)((double)(now - g_vblank_epoch) * 1000000.0 / (double)g_qpf);
}

uint64_t psx_win32_vblank_tick(void) {
    if (g_qpf == 0) g_qpf = SDL_GetPerformanceFrequency();
    if (g_vblank_epoch == 0) g_vblank_epoch = SDL_GetPerformanceCounter();
    uint64_t now = SDL_GetPerformanceCounter();
    if (now <= g_vblank_epoch) return 0;
    return (uint64_t)((double)(now - g_vblank_epoch) * 59.94005994 / (double)g_qpf);
}

void psx_win32_sleep_ms(int ms) {
    if (ms > 0) SDL_Delay((Uint32)ms);
}

uint64_t psx_win32_wait_vblank(uint64_t target_tick) {
    if (!g_cfg.fps_cap || g_qpf == 0) return target_tick;
    if (g_vblank_epoch == 0) g_vblank_epoch = SDL_GetPerformanceCounter();
    uint64_t target_cnt = g_vblank_epoch + (uint64_t)((double)target_tick * (double)g_qpf / 59.94005994);
    for (;;) {
        uint64_t now = SDL_GetPerformanceCounter();
        if (now >= target_cnt || g_quit) break;
        double rem_ms = (double)(target_cnt - now) * 1000.0 / (double)g_qpf;
        if (rem_ms > 2.0) {
            Uint32 sl = (Uint32)(rem_ms - 1.5);
            if (sl > 10u) sl = 10u;
            SDL_Delay(sl);
            pump_events();
        } else {
            break;
        }
    }
    while (!g_quit && SDL_GetPerformanceCounter() < target_cnt) {}
    return psx_win32_vblank_tick();
}

void psx_win32_present(const uint16_t *vram, int dx, int dy, int dw, int dh) {
    if (!g_ren || !vram || dw <= 0 || dh <= 0) return;
    pump_events();
    if (g_quit) return;

    const uint32_t *hi_bgra = NULL;
    int hi_w = 0, hi_h = 0, hi_stride = 0, hi_ox = 0, hi_oy = 0;
    int disp_off = psx_gpu_is_disp_disabled();
    int is_rgb24 = psx_gpu_is_rgb24();
    int vram_h = psx_gpu_get_vram_h();
    if (vram_h <= 0) vram_h = 512;
    int vram_ymask = vram_h - 1;
    int use_hires = (!disp_off && !is_rgb24)
        ? psx_gpu_get_hires_display(&hi_bgra, &hi_w, &hi_h, &hi_stride, &hi_ox, &hi_oy) : 0;

    int src_w = use_hires ? hi_w : dw;
    int src_h = use_hires ? hi_h : dh;
    if (src_w != g_fb_w || src_h != g_fb_h) {
        free(g_fb32);
        g_fb32 = (uint32_t *)malloc((size_t)src_w * (size_t)src_h * 4u);
        g_fb_w = src_w; g_fb_h = src_h;
    }
    if (!g_fb32) return;

    if (disp_off) {
        size_t cnt = (size_t)src_w * (size_t)src_h;
        for (size_t i = 0; i < cnt; i++) g_fb32[i] = 0xFF000000u;
    } else if (is_rgb24) {
        const uint8_t *vbytes = (const uint8_t *)vram;
        int bx0 = (dx & 1023) * 2;
        for (int y = 0; y < dh; y++) {
            int vy = (dy + y) & vram_ymask;
            const uint8_t *srow = vbytes + (size_t)vy * 2048u;
            uint32_t *drow = g_fb32 + (size_t)y * (size_t)dw;
            for (int x = 0; x < dw; x++) {
                int bx = bx0 + x * 3;
                uint32_t r = srow[(bx + 0) & 2047];
                uint32_t g = srow[(bx + 1) & 2047];
                uint32_t b = srow[(bx + 2) & 2047];
                drow[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
    } else if (use_hires && hi_bgra) {
        int max_h = vram_h * psx_gpu_get_present_scale();
        for (int y = 0; y < hi_h; y++) {
            int vy = (hi_oy + y) % max_h;
            const uint32_t *srow = hi_bgra + (size_t)vy * (size_t)hi_stride;
            uint32_t *drow = g_fb32 + (size_t)y * (size_t)hi_w;
            if (hi_ox + hi_w <= hi_stride) memcpy(drow, srow + hi_ox, (size_t)hi_w * 4u);
            else for (int x = 0; x < hi_w; x++) drow[x] = srow[(hi_ox + x) % hi_stride];
        }
    } else {
        for (int y = 0; y < dh; y++) {
            int vy = (dy + y) & vram_ymask;
            uint32_t *drow = g_fb32 + (size_t)y * (size_t)dw;
            for (int x = 0; x < dw; x++) {
                uint16_t p = vram[vy * 1024 + ((dx + x) & 1023)];
                uint32_t r = (p & 31u) * 255u / 31u;
                uint32_t g = ((p >> 5) & 31u) * 255u / 31u;
                uint32_t b = ((p >> 10) & 31u) * 255u / 31u;
                drow[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
    }

    if (!g_tex || g_tex_w != src_w || g_tex_h != src_h) {
        if (g_tex) SDL_DestroyTexture(g_tex);
        g_tex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, src_w, src_h);
        g_tex_w = src_w; g_tex_h = src_h;
    }
    SDL_UpdateTexture(g_tex, NULL, g_fb32, src_w * 4);

    int cw = 0, ch = 0;
    SDL_GetRendererOutputSize(g_ren, &cw, &ch);
    PsxScreenRect fit = psx_screen_rect(cw, ch, g_cfg.aspect_mode);
    SDL_Rect dst = {fit.x, fit.y, fit.w, fit.h};

    SDL_RenderSetViewport(g_ren, NULL);
    SDL_SetRenderDrawColor(g_ren, 0, 0, 0, 255);
    SDL_RenderClear(g_ren);
    if (dst.w > 0 && dst.h > 0) SDL_RenderCopy(g_ren, g_tex, NULL, &dst);
#ifdef __ANDROID__
    if (g_touch_mode == 2 || (g_touch_mode == 0 && g_show_touch_overlay && g_pad[0] == NULL)) {
        draw_touch_overlay(cw, ch);
    }
#endif
    SDL_RenderPresent(g_ren);

    g_fps_frames++;
    uint64_t now = SDL_GetPerformanceCounter();
    double dt = (double)(now - g_fps_t0) / (double)g_qpf;
    if (dt >= 0.5) {
        g_last_fps = (double)g_fps_frames / dt;
        g_fps_frames = 0;
        g_fps_t0 = now;
        const char *asp = (g_cfg.aspect_mode == 1) ? "16:9" : (g_cfg.aspect_mode == 2 ? "Stretch" : "4:3");
        char title[256];
        snprintf(title, sizeof(title), "%s | %.1f FPS | %dx (%dx%d) | %s",
                 g_cfg.title, g_last_fps, psx_gpu_get_scale(), src_w, src_h, asp);
        SDL_SetWindowTitle(g_win, title);
    }
}

static int g_pad_menu_held = 0;

static uint16_t poll_sdl_pad(int slot) {
    SDL_GameController *c = g_pad[slot];
    if (!c) return 0;
    ensure_bindings();
    uint16_t pad = 0;
    int lx = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX);
    int ly = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY);
    if (ly < -12000) pad |= 0x1000u;
    if (lx >  12000) pad |= 0x2000u;
    if (ly >  12000) pad |= 0x4000u;
    if (lx < -12000) pad |= 0x8000u;
    for (int i = 0; i < PSX_BTN_COUNT; i++) {
        int b = g_bindings.pad_btn[i];
        int pressed = 0;
        if (b == PSX_PAD_AXIS_LT) {
            pressed = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 8000;
        } else if (b == PSX_PAD_AXIS_RT) {
            pressed = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 8000;
        } else if (b >= 0 && b < SDL_CONTROLLER_BUTTON_MAX) {
            pressed = SDL_GameControllerGetButton(c, (SDL_GameControllerButton)b);
        }
        if (pressed) {
            if (i == PSX_BTN_SERVICE) g_service_held = 1;
            else if (i == PSX_BTN_TEST) g_test_held = 1;
            else if (i == PSX_BTN_MENU) g_pad_menu_held = 1;
            else pad |= k_btn_mask[i];
        }
    }
    if (slot == 0) {
        int l3 = SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_LEFTSTICK);
        int r3 = SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_RIGHTSTICK);
        int sel = SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_BACK);
        int l1 = SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_LEFTSHOULDER);
        int r1 = SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_GUIDE) ||
            (l3 && r3) || (sel && l1 && r1)) {
            g_pad_menu_held = 1;
        }
    }
#ifdef __ANDROID__
    if (pad != 0) g_show_touch_overlay = 0;
#endif
    return pad;
}

uint16_t psx_win32_poll_pad1(void) {
    pump_events();
    ensure_bindings();
    g_service_held = 0;
    g_test_held = 0;
    g_pad_menu_held = 0;
    const Uint8 *k = SDL_GetKeyboardState(NULL);
    uint16_t pad = 0;
    for (int i = 0; i < PSX_BTN_COUNT; i++) {
        int sc = g_bindings.key_code[i];
        if (sc > 0 && sc < SDL_NUM_SCANCODES && k[sc]) {
            if (i == PSX_BTN_SERVICE) g_service_held = 1;
            else if (i == PSX_BTN_TEST) g_test_held = 1;
            else if (i == PSX_BTN_MENU) g_pad_menu_held = 1;
            else pad |= k_btn_mask[i];
        }
    }
    if (k[SDL_SCANCODE_F9])  g_service_held = 1;
    if (k[SDL_SCANCODE_F10]) g_test_held = 1;
    /* Secondary WASD / IJKL conveniences when using default layout */
    if (k[SDL_SCANCODE_W]) pad |= 0x1000u;
    if (k[SDL_SCANCODE_D]) pad |= 0x2000u;
    if (k[SDL_SCANCODE_S]) pad |= 0x4000u;
    if (k[SDL_SCANCODE_A]) pad |= 0x8000u;
    pad |= poll_sdl_pad(0);
    if (g_pad_menu_held && !g_menu_held_prev) g_menu_edge = 1;
    g_menu_held_prev = g_pad_menu_held;
#ifdef __ANDROID__
    if (g_touch_mode == 2 || (g_touch_mode == 0 && g_pad[0] == NULL)) pad |= g_touch_pad;
#endif
    return pad;
}

uint16_t psx_win32_poll_pad2(void) {
    return poll_sdl_pad(1);
}

int psx_win32_poll_arcade_coin(void) {
    int e = g_coin_edge;
    g_coin_edge = 0;
    return e;
}

int psx_win32_poll_arcade_service(void) {
    return g_service_held;
}

int psx_win32_poll_arcade_test(void) {
    return g_test_held;
}

int psx_win32_poll_menu(void) {
    int e = g_menu_edge;
    g_menu_edge = 0;
    return e;
}

int psx_win32_should_quit(void) {
    return g_quit;
}
#endif /* PSX_USE_SDL */
