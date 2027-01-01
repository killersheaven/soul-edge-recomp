#ifndef PSX_LAUNCHER_H
#define PSX_LAUNCHER_H

#include "psx_win32.h"
#include "psx_display_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PSX_LAUNCHER_MAX_VERSIONS 8

typedef struct {
    int  selected_version;
    /* Display */
    int  scale;          /* 1..4 */
    int  output_mode;    /* desktop window / fullscreen preset; Android automatic */
    int  filter_linear;  /* 0 = Nearest, 1 = Linear */
    int  aspect_mode;    /* 0 = 4:3, 1 = 16:9, 2 = Stretch */
    int  fps_cap;        /* 0 = Uncapped, 1 = Original (30/60), 2 = Smooth (60 FPS) */
    int  touch_mode;     /* 0 = Auto, 1 = Off, 2 = On */
    /* Sound */
    int  audio_mute;     /* 0 = On, 1 = Muted */
    int  master_vol;     /* 0..200 (%) */
    int  bgm_vol;        /* 0..150 (%) */
    int  sfx_vol;        /* 0..150 (%) */
    /* Arcade operator */
    int  arc_free_play;     /* 0 = Off, 1 = On */
    int  arc_start_credits; /* 0, 2, 4, 9 */
    int  arc_test_mode;     /* 0 = Off, 1 = Boot to Test Menu */
    /* Remappable bindings */
    PsxInputBindings bindings;
} PsxLauncherConfig;

void psx_launcher_defaults(PsxLauncherConfig *cfg);
void psx_launcher_load(PsxLauncherConfig *cfg, const char *cfg_path);
void psx_launcher_save(const PsxLauncherConfig *cfg, const char *cfg_path);

#ifdef PSX_USE_SDL
/* Returns chosen version index (>=0) when user hits START GAME, or -1 if user quits. */
int psx_launcher_run(const char *app_title,
                     const char *subtitle,
                     const char *const *version_labels,
                     int version_count,
                     const char *storage_dir,
                     const char *nvram_path,
                     const char *cfg_path,
                     const char *help_text,
                     PsxLauncherConfig *cfg);
/* Opens the dark Grid-style Options overlay in-game. Returns 1 to quit game, 0 to resume. */
int psx_launcher_open_ingame(void);
void psx_launcher_show_status(const char *banner, const char *subtitle, const char *status);
#endif

#ifdef __cplusplus
}
#endif

#endif /* PSX_LAUNCHER_H */
