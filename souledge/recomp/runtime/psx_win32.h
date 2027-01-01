#ifndef PSX_WIN32_H
#define PSX_WIN32_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int scale;          /* 1..4 internal resolution multiplier */
    int win_w;          /* initial window width */
    int win_h;          /* initial window height */
    int fullscreen;     /* 1 = start borderless fullscreen */
    int aspect_mode;    /* 0 = 4:3, 1 = 16:9, 2 = stretch */
    int filter_linear;  /* 0 = nearest, 1 = linear/halftone */
    int fps_cap;        /* 1 = pace to 59.94006 Hz, 0 = uncapped */
    int show_fps;       /* 1 = show live FPS/res in window title */
    const char *title;  /* base window title */
} PsxDisplayCfg;

/* 17 remappable PS1 / arcade / menu buttons */
enum {
    PSX_BTN_CROSS = 0,
    PSX_BTN_CIRCLE,
    PSX_BTN_SQUARE,
    PSX_BTN_TRIANGLE,
    PSX_BTN_L1,
    PSX_BTN_R1,
    PSX_BTN_L2,
    PSX_BTN_R2,
    PSX_BTN_START,
    PSX_BTN_SELECT,
    PSX_BTN_UP,
    PSX_BTN_DOWN,
    PSX_BTN_LEFT,
    PSX_BTN_RIGHT,
    PSX_BTN_SERVICE,
    PSX_BTN_TEST,
    PSX_BTN_MENU,
    PSX_BTN_COUNT
};

/* Special pad_btn sentinel values for analog triggers */
#define PSX_PAD_AXIS_LT (-101)
#define PSX_PAD_AXIS_RT (-102)

typedef struct {
    int pad_btn[PSX_BTN_COUNT];  /* SDL_GameControllerButton or PSX_PAD_AXIS_LT/RT */
    int key_code[PSX_BTN_COUNT]; /* SDL_Scancode */
} PsxInputBindings;

void     psx_win32_configure(const PsxDisplayCfg *cfg);
int      psx_win32_init(int width, int height);
void     psx_win32_show_splash(const uint8_t *png16, size_t n16,
                               const uint8_t *png4,  size_t n4);
void     psx_win32_present(const uint16_t *vram, int dx, int dy, int dw, int dh);
uint16_t psx_win32_poll_pad1(void);
uint16_t psx_win32_poll_pad2(void);
int      psx_win32_poll_arcade_coin(void);
int      psx_win32_poll_arcade_service(void);
int      psx_win32_poll_arcade_test(void);
int      psx_win32_poll_menu(void);
int      psx_win32_should_quit(void);
int      psx_win32_is_fps_capped(void);
uint64_t psx_win32_now_us(void);
uint64_t psx_win32_vblank_tick(void);
uint64_t psx_win32_wait_vblank(uint64_t target_tick);
void     psx_win32_reset_vblank_clock(void);
void     psx_win32_sleep_ms(int ms);

#ifdef PSX_USE_SDL
void     psx_input_default_bindings(PsxInputBindings *b);
void     psx_sdl_set_bindings(const PsxInputBindings *b);
void     psx_sdl_set_touch_mode(int mode); /* 0 = Auto, 1 = Off, 2 = On */
void     psx_sdl_apply_filter(int filter_linear);
void     psx_sdl_apply_display(int scale, int filter_linear, int aspect_mode, int fps_cap);
int      psx_sdl_apply_output_mode(int mode);
void     psx_sdl_request_quit(void);
void    *psx_sdl_get_renderer(void);
void    *psx_sdl_get_window(void);
#endif

#endif /* PSX_WIN32_H */
