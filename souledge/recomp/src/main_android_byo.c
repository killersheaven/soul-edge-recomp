#include "psx_runtime.h"
#include "psx_gpu.h"
#include "psx_win32.h"
#include "psx_audio.h"
#include "psx_memcard.h"
#include "psx_launcher.h"
#include "ps1_tcc.h"
#include "splash/splash_16x9_png.h"
#include "splash/splash_4x3_png.h"
#include <SDL.h>
#include <SDL_main.h>
#include <dirent.h>
#include <pthread.h>
#include <android/log.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "kh_game_folder.h"
#include <unistd.h>

static PsxCpu g_cpu;

static const PsxTccSym SE_HOOKS[] = {
    { "psx_hle_VSync",           (const void *)(uintptr_t)psx_hle_VSync },
    { "psx_hle_DMACallback",     (const void *)(uintptr_t)psx_hle_DMACallback },
    { "psx_hle_ResetGraph",      (const void *)(uintptr_t)psx_hle_ResetGraph },
    { "psx_hle_SetGraphDebug",   (const void *)(uintptr_t)psx_hle_SetGraphDebug },
    { "psx_gpu_hle_DrawSync",    (const void *)(uintptr_t)psx_gpu_hle_DrawSync },
    { "psx_gpu_hle_ClearImage",  (const void *)(uintptr_t)psx_gpu_hle_ClearImage },
    { "psx_gpu_hle_LoadImage",   (const void *)(uintptr_t)psx_gpu_hle_LoadImage },
    { "psx_gpu_hle_StoreImage",  (const void *)(uintptr_t)psx_gpu_hle_StoreImage },
    { "psx_gpu_hle_MoveImage",   (const void *)(uintptr_t)psx_gpu_hle_MoveImage },
    { "psx_gpu_hle_ClearOTagR",  (const void *)(uintptr_t)psx_gpu_hle_ClearOTagR },
    { "psx_gpu_hle_DrawOTag",    (const void *)(uintptr_t)psx_gpu_hle_DrawOTag },
    { "psx_gpu_hle_PutDrawEnv",  (const void *)(uintptr_t)psx_gpu_hle_PutDrawEnv },
    { "psx_gpu_hle_PutDispEnv",  (const void *)(uintptr_t)psx_gpu_hle_PutDispEnv },
    { "psx_hle_CdSync",          (const void *)(uintptr_t)psx_hle_CdSync },
    { "psx_hle_CdReadyCallback", (const void *)(uintptr_t)psx_hle_CdReadyCallback },
    { "psx_hle_CdControl",       (const void *)(uintptr_t)psx_hle_CdControl },
    { "psx_hle_CdGetSector",     (const void *)(uintptr_t)psx_hle_CdGetSector },
    { "psx_hle_CdInit",          (const void *)(uintptr_t)psx_hle_CdInit },
    { "psx_hle_CdSearchFile",    (const void *)(uintptr_t)psx_hle_CdSearchFile },
    { "psx_hle_CdRead",          (const void *)(uintptr_t)psx_hle_CdRead },
    { "psx_hle_CdReadSync",      (const void *)(uintptr_t)psx_hle_CdReadSync },
    { "psx_is_ovl_dirty",        (const void *)(uintptr_t)psx_is_ovl_dirty },
    { "psx_exec_overlay",        (const void *)(uintptr_t)psx_exec_overlay },
};

static int file_exists(const char *path) {
    struct stat st;
    return path && path[0] && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int ends_with_ci(const char *s, const char *ext) {
    size_t sl = strlen(s), el = strlen(ext);
    return sl >= el && strcasecmp(s + sl - el, ext) == 0;
}

static int iso_find_file_root(const char *bin_path, const char *iso_name,
                              uint32_t *out_lba, uint32_t *out_sz) {
    FILE *f = fopen(bin_path, "rb");
    if (!f) return 0;
    uint8_t sec[2352];
    if (fseek(f, 16L * 2352L, SEEK_SET) != 0 || fread(sec, 1, 2352, f) != 2352 ||
        memcmp(sec + 24 + 1, "CD001", 5) != 0) {
        fclose(f);
        return 0;
    }
    uint32_t root_lba = 0, root_sz = 0;
    memcpy(&root_lba, sec + 24 + 156 + 2, 4);
    memcpy(&root_sz,  sec + 24 + 156 + 10, 4);
    size_t target_len = strlen(iso_name);
    uint32_t sectors = (root_sz + 2047u) / 2048u;
    int found = 0;
    for (uint32_t s = 0; s < sectors && !found; s++) {
        if (fseek(f, (long)(root_lba + s) * 2352L, SEEK_SET) != 0) break;
        if (fread(sec, 1, 2352, f) != 2352) break;
        const uint8_t *p = sec + 24;
        uint32_t off = 0;
        while (off < 2048 && p[off] != 0) {
            uint8_t rlen = p[off];
            uint8_t nlen = p[off + 32];
            if (rlen == 0 || off + rlen > 2048) break;
            char name[64];
            size_t cl = 0;
            for (uint8_t i = 0; i < nlen && cl < 63; i++) {
                char c = (char)p[off + 33 + i];
                if (c == ';') break;
                name[cl++] = c;
            }
            name[cl] = '\0';
            if (cl == target_len && strcasecmp(name, iso_name) == 0) {
                uint32_t lba = 0, sz = 0;
                memcpy(&lba, p + off + 2, 4);
                memcpy(&sz,  p + off + 10, 4);
                if (out_lba) *out_lba = lba;
                if (out_sz)  *out_sz  = sz;
                found = 1;
                break;
            }
            off += rlen;
        }
    }
    fclose(f);
    return found;
}

static int extract_iso_exe(const char *bin_path, const char *iso_name, const char *out_path) {
    uint32_t lba = 0, sz = 0;
    if (!iso_find_file_root(bin_path, iso_name, &lba, &sz) || sz == 0) return -1;
    FILE *f = fopen(bin_path, "rb");
    if (!f) return -2;
    FILE *out = fopen(out_path, "wb");
    if (!out) { fclose(f); return -3; }
    uint8_t sec[2352];
    uint32_t rem = sz, cur = lba;
    while (rem > 0) {
        if (fseek(f, (long)cur * 2352L, SEEK_SET) != 0 || fread(sec, 1, 2352, f) != 2352) break;
        uint32_t chunk = rem > 2048u ? 2048u : rem;
        if(fwrite(sec + 24, 1, chunk, out)!=chunk)break;
        rem -= chunk;
        cur++;
    }
    int closed=fclose(out);
    fclose(f);
    return rem == 0 && closed==0 ? 0 : -4;
}

#define KH_MAX_DIRS 256
static char scan_dirs[KH_MAX_DIRS][1024];
static const char *scan_ptrs[KH_MAX_DIRS];
static int scan_n;
static int add_dir(const char *p){
    if(scan_n>=KH_MAX_DIRS||strlen(p)>=sizeof(scan_dirs[0]))return 0;
    for(int i=0;i<scan_n;i++)if(!strcmp(scan_dirs[i],p))return 0;
    snprintf(scan_dirs[scan_n],sizeof(scan_dirs[0]),"%s",p);
    scan_ptrs[scan_n]=scan_dirs[scan_n];scan_n++;return 1;
}
static int cmp_dir(const void *a,const void *b){
    return strcmp(*(const char *const *)a,*(const char *const *)b);
}
static void walk_default(const char *root,int depth){
    if(depth>8||scan_n>=KH_MAX_DIRS)return;
    if(!add_dir(root))return;
    DIR *d=opendir(root);if(!d)return;struct dirent *ent;int checked=0;
    while((ent=readdir(d))&&scan_n<KH_MAX_DIRS&&checked++<4096){
        if(ent->d_name[0]=='.'||!strcasecmp(ent->d_name,"kh_game_cache"))continue;
        char child[1024];int n=snprintf(child,sizeof(child),"%s/%s",root,ent->d_name);
        if(n<0||n>=(int)sizeof(child))continue;
        struct stat st;if(lstat(child,&st)==0&&S_ISDIR(st.st_mode))walk_default(child,depth+1);
    }
    closedir(d);
}
static int build_dirs(const char *root){
    scan_n=0;int custom=kh_folder_scan();
    if(custom){
        for(int i=0;i<kh_folder_count();i++){
            const char *s=kh_folder_file(i);char p[1024];
            const char *slash=strrchr(s,'/');if(!slash||slash-s>=1023)continue;
            size_t len=(size_t)(slash-s);memcpy(p,s,len);p[len]=0;add_dir(p);
        }
    }else walk_default(root,0);
    if(scan_n>1)qsort(scan_ptrs,scan_n,sizeof(scan_ptrs[0]),cmp_dir);
    return custom;
}
static int under_dir(const char *file,const char *dir){
    size_t n=strlen(dir);return !strncmp(file,dir,n)&&file[n]=='/'&&!strchr(file+n+1,'/');
}
static int find_in_dirs(const char *const *dirs,int ndirs,const char *name,char *out,size_t out_sz){
    for(int i=0;i<ndirs;i++){
        if(!dirs[i]||!dirs[i][0])continue;
        int n=snprintf(out,out_sz,"%s/%s",dirs[i],name);
        if(n>0&&n<(int)out_sz&&file_exists(out))return 1;
    }
    out[0]=0;return 0;
}
static void consider_disc(const char *full,const char *marker,char *out,size_t out_sz,long long *best_sz){
    if(!ends_with_ci(full,".bin")&&!ends_with_ci(full,".img"))return;
    struct stat st;if(stat(full,&st)!=0||!S_ISREG(st.st_mode)||st.st_size<=0)return;
    if(marker&&!iso_find_file_root(full,marker,NULL,NULL))return;
    if(!marker&&st.st_size<16LL*1024*1024)return;
    if((long long)st.st_size>*best_sz||((long long)st.st_size==*best_sz&&strcmp(full,out)<0)){
        *best_sz=(long long)st.st_size;snprintf(out,out_sz,"%s",full);
    }
}
static int find_disc_by_marker(const char *const *dirs,int ndirs,const char *marker,char *out,size_t out_sz){
    long long best_sz=-1;out[0]=0;
    for(int i=0;i<ndirs;i++){
        if(kh_folder_is_virtual(dirs[i])||!strcmp(dirs[i],"kh-saf:")){
            for(int j=0;j<kh_folder_count();j++){const char *f=kh_folder_file(j);if(under_dir(f,dirs[i]))consider_disc(f,marker,out,out_sz,&best_sz);}
            continue;
        }
        DIR *d=opendir(dirs[i]);if(!d)continue;struct dirent *ent;int checked=0;
        while((ent=readdir(d))&&checked++<4096){
            if(ent->d_name[0]=='.')continue;
            char full[1024];int n=snprintf(full,sizeof(full),"%s/%s",dirs[i],ent->d_name);
            if(n<0||n>=(int)sizeof(full))continue;
            struct stat st;if(lstat(full,&st)!=0||!S_ISREG(st.st_mode))continue;
            consider_disc(full,marker,out,out_sz,&best_sz);
        }
        closedir(d);
    }
    return best_sz>0;
}
static int find_arc_set(const char *const *dirs,int ndirs,const char *main,const char *prg,char *exe,char *data,char *program){
    for(int i=0;i<ndirs;i++){
        if(find_in_dirs(dirs+i,1,main,exe,1024)&&
           find_in_dirs(dirs+i,1,"souledge_banked16m.bin",data,1024)&&
           find_in_dirs(dirs+i,1,prg,program,1024))return 1;
    }
    return 0;
}
typedef struct GameEntry {
    const char *label;
    const char *title;
    const char *profile;
    int         is_arcade;
    char        exe_path[1024];
    char        data1_path[1024];
    char        data2_path[1024];
    char        mcd_path[1024];
} GameEntry;

static int detect_versions(const char *ext, GameEntry *out, int max_out) {
    const char *const *dirs=scan_ptrs;
    int ndirs=scan_n;
    char cache[1024];
    if(snprintf(cache,sizeof(cache),"%s/kh_game_cache",ext)>=(int)sizeof(cache))return 0;
    mkdir(cache,0700);
    int count = 0;

    if (count < max_out) {
        char bin_p[1024], exe_p[1024];
        int has_bin = find_disc_by_marker(dirs,ndirs,"SLUS_002.40",bin_p,sizeof(bin_p));
        int has_exe=0;
        if(has_bin){
            if(snprintf(exe_p,sizeof(exe_p),"%s/SLUS_002.40",cache)>=(int)sizeof(exe_p))return 0;
            if(extract_iso_exe(bin_p,"SLUS_002.40",exe_p)==0&&file_exists(exe_p))has_exe=1;
            if (has_exe) {
                GameEntry *e = &out[count++];
                memset(e, 0, sizeof(*e));
                e->label = "Soul Blade (PS1 USA)";
                e->title = "KLRS-013: Soul Blade (PS1 USA Rev 1)";
                e->profile = "slus_soulblade";
                e->is_arcade = 0;
                snprintf(e->exe_path, sizeof(e->exe_path), "%s", exe_p);
                snprintf(e->data1_path, sizeof(e->data1_path), "%s", bin_p);
                snprintf(e->mcd_path, sizeof(e->mcd_path), "%s/mc_slot1.mcd", ext);
            }
        }
    }

    char banked_p[1024];
    if (count < max_out) {
        char exe_p[1024], prg_p[1024];
        if (find_arc_set(dirs,ndirs,"souledge_v2_so4.exe","souledge_v2_so4_prg.bin",exe_p,banked_p,prg_p)) {
            GameEntry *e = &out[count++];
            memset(e, 0, sizeof(*e));
            e->label = "Soul Edge Ver. II (SO4)";
            e->title = "KLRS-013: Soul Edge Ver. II (SO4/VER.C)";
            e->profile = "so4";
            e->is_arcade = 1;
            snprintf(e->exe_path, sizeof(e->exe_path), "%s", exe_p);
            snprintf(e->data1_path, sizeof(e->data1_path), "%s", prg_p);
            snprintf(e->data2_path, sizeof(e->data2_path), "%s", banked_p);
        }
    }
    if (count < max_out) {
        char ram_p[1024], prg_p[1024];
        if (find_arc_set(dirs,ndirs,"souledge_v1_us_so3_ram.bin","souledge_v1_us_so3_prg.bin",ram_p,banked_p,prg_p)) {
            GameEntry *e = &out[count++];
            memset(e, 0, sizeof(*e));
            e->label = "Soul Edge Ver. I US (SO3)";
            e->title = "KLRS-013: Soul Edge Ver. I (SO3/VER.A US)";
            e->profile = "so1";
            e->is_arcade = 1;
            snprintf(e->exe_path, sizeof(e->exe_path), "%s", ram_p);
            snprintf(e->data1_path, sizeof(e->data1_path), "%s", prg_p);
            snprintf(e->data2_path, sizeof(e->data2_path), "%s", banked_p);
        }
    }
    if (count < max_out) {
        char ram_p[1024], prg_p[1024];
        if (find_arc_set(dirs,ndirs,"souledge_v1_jp_so1_ram.bin","souledge_v1_jp_so1_prg.bin",ram_p,banked_p,prg_p)) {
            GameEntry *e = &out[count++];
            memset(e, 0, sizeof(*e));
            e->label = "Soul Edge Ver. I JP (SO1)";
            e->title = "KLRS-013: Soul Edge Ver. I (SO1/VER.A Japan)";
            e->profile = "so1";
            e->is_arcade = 1;
            snprintf(e->exe_path, sizeof(e->exe_path), "%s", ram_p);
            snprintf(e->data1_path, sizeof(e->data1_path), "%s", prg_p);
            snprintf(e->data2_path, sizeof(e->data2_path), "%s", banked_p);
        }
    }
    return count;
}

static int pick_version(const GameEntry *entries, int count) {
    if (count == 1) return 0;
    SDL_MessageBoxButtonData btns[8];
    for (int i = 0; i < count; i++) {
        btns[i].flags = (i == 0) ? SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT : 0;
        btns[i].buttonid = i;
        btns[i].text = entries[i].label;
    }
    SDL_MessageBoxData mbd;
    memset(&mbd, 0, sizeof(mbd));
    mbd.flags = SDL_MESSAGEBOX_INFORMATION;
    mbd.title = "Soul Blade - Choose Version";
    mbd.message = "Compiles your own game files on-device with TinyCC (zero game code in APK):";
    mbd.numbuttons = count;
    mbd.buttons = btns;
    int picked = -1;
    if (SDL_ShowMessageBox(&mbd, &picked) != 0 || picked < 0 || picked >= count) return -1;
    return picked;
}

static char g_ext_path[1024] = {0};

static void *game_thread_main(void *arg) {
    (void)arg;
    const char *ext = g_ext_path[0] ? g_ext_path : SDL_AndroidGetExternalStoragePath();
    if (!ext || !ext[0]) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Soul Blade",
                                 "External storage path unavailable.", NULL);
        return (void *)(intptr_t)1;
    }

    char cfg_path[1024], nvram_path[1024];
    snprintf(cfg_path, sizeof(cfg_path), "%s/kh_settings.cfg", ext);
    snprintf(nvram_path, sizeof(nvram_path), "%s/s11_eeprom.bin", ext);
    PsxLauncherConfig lcfg;
    psx_launcher_load(&lcfg, cfg_path);
    if (lcfg.fps_cap == 2) lcfg.fps_cap = 1;

    PsxDisplayCfg cfg;
    cfg.scale = lcfg.scale; cfg.win_w = 960; cfg.win_h = 720; cfg.fullscreen = 1;
    cfg.aspect_mode = lcfg.aspect_mode; cfg.filter_linear = lcfg.filter_linear;
    cfg.fps_cap = lcfg.fps_cap; cfg.show_fps = 1;
    cfg.title = "Soul Blade / Soul Edge";
    psx_win32_configure(&cfg);
    psx_set_headless(0, 0);
    if (psx_win32_init(cfg.win_w, cfg.win_h) != 0) {
        SDL_Delay(150);
        if (psx_win32_init(cfg.win_w, cfg.win_h) != 0) {
            __android_log_print(ANDROID_LOG_ERROR, "KH_BYO", "SDL init failed after retry");
            return (void *)(intptr_t)1;
        }
    }

    GameEntry entries[4];
    int custom=build_dirs(ext);
    int count=detect_versions(ext,entries,4);
    const char *labels[4] = {0};

    psx_sdl_apply_output_mode(lcfg.output_mode);
    psx_win32_show_splash(splash_16x9_png, sizeof(splash_16x9_png),
                          splash_4x3_png, sizeof(splash_4x3_png));

    const char *help =
        "PS1: .BIN/.IMG WITH SLUS_002.40\n"
        "ARCADE SO4: SOULEDGE_V2_SO4.EXE, _PRG.BIN, BANKED16M.BIN\n"
        "ARCADE SO3/SO1: _RAM.BIN, _PRG.BIN, BANKED16M.BIN\n"
        "AUDIO ROMS: C76.BIN, SO1WAVE.8K, SO1SPROG(C).6D";
    for (;;) {
        for(int i=0;i<count;i++)labels[i]=entries[i].label;
        int idx = psx_launcher_run("SOUL BLADE",
                                   "Soul Blade / Soul Edge",
                                   labels,count,custom?"SELECTED GAME FOLDER":ext,nvram_path,cfg_path,help,&lcfg);
        if(idx==-2||idx==-3||idx==-4){
            if(idx==-2){
                int result=kh_folder_choose();
                if(result<0){
                    if(result==-2)SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING,"Game folder","Choose a readable local folder on internal storage or SD card.",NULL);
                    continue;
                }
            }else if(idx==-3)kh_folder_default();
            psx_launcher_show_status("SOUL BLADE","GAME FOLDER","Scanning game files...");
            custom=build_dirs(ext);count=detect_versions(ext,entries,4);
            lcfg.selected_version=0;
            continue;
        }
        if (idx < 0 || idx >= count) break;
        const GameEntry *sel = &entries[idx];
        __android_log_print(ANDROID_LOG_INFO, "KH_BYO", "Selected %s (%s)", sel->title, sel->profile);
        psx_launcher_show_status("SOUL BLADE", sel->label, "Compiling on-device with TinyCC...");

        cfg.scale = lcfg.scale; cfg.aspect_mode = lcfg.aspect_mode;
        cfg.filter_linear = lcfg.filter_linear; cfg.fps_cap = lcfg.fps_cap;
        cfg.title = sel->title;
        psx_win32_configure(&cfg);
        psx_sdl_set_touch_mode(lcfg.touch_mode);
        psx_sdl_set_bindings(&lcfg.bindings);
        psx_audio_set_options(lcfg.audio_mute, lcfg.master_vol, lcfg.bgm_vol, lcfg.sfx_vol);
        psx_set_arcade_options(lcfg.arc_free_play, lcfg.arc_start_credits, lcfg.arc_test_mode, nvram_path);

        char err[512] = {0};
        PsxTccModule *mod = psx_tcc_compile_exe(sel->exe_path, sel->profile,
                                                SE_HOOKS, sizeof(SE_HOOKS) / sizeof(SE_HOOKS[0]),
                                                err, sizeof(err));
        if (!mod) {
            __android_log_print(ANDROID_LOG_ERROR, "KH_BYO", "Compile failed: %s", err[0] ? err : "(unknown)");
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Soul Blade - Compile Error",
                                     err[0] ? err : "Failed to lift/compile game executable on-device.", NULL);
            return (void *)(intptr_t)1;
        }
        __android_log_print(ANDROID_LOG_INFO, "KH_BYO", "Compiled OK: entry=0x%08X funcs=%zu lifted=%.2f MB",
                            mod->entry_pc, mod->dispatch_count, (double)mod->lifted_bytes / (1024.0 * 1024.0));

        PsxCpu *cpu = &g_cpu;
        psx_init(cpu);
        psx_register_dispatch(mod->dispatch, mod->dispatch_count);
        if (sel->is_arcade) {
            psx_mount_s11_roms(sel->data1_path, sel->data2_path);
        } else if (psx_mount_iso(sel->data1_path) != 0) {
            __android_log_print(ANDROID_LOG_ERROR, "KH_BYO", "Failed to mount ISO: %s", sel->data1_path);
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Soul Blade",
                                     "Failed to mount PS1 disc image.", NULL);
            psx_tcc_destroy(mod);
            return (void *)(intptr_t)1;
        }
        if (psx_load_exe(cpu, sel->exe_path) != 0) {
            __android_log_print(ANDROID_LOG_ERROR, "KH_BYO", "Failed to load EXE: %s", sel->exe_path);
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Soul Blade",
                                     "Failed to load game executable.", NULL);
            psx_tcc_destroy(mod);
            return (void *)(intptr_t)1;
        }
        if (!sel->is_arcade && sel->mcd_path[0]) psx_memcard_init(sel->mcd_path);

        psx_audio_init(0, NULL);
        psx_win32_reset_vblank_clock();
        __android_log_print(ANDROID_LOG_INFO, "KH_BYO", "Launching %s", sel->title);
        printf("[ANDROID-BYO] Running %s (entry=0x%08X, funcs=%zu, lifted=%.2f MB)\n",
               sel->title, mod->entry_pc, mod->dispatch_count, (double)mod->lifted_bytes / (1024.0 * 1024.0));
        fflush(stdout);
        psx_call_with_exec(cpu, mod->entry_pc);
        psx_save_arcade_nvram();
        psx_audio_shutdown();
        psx_tcc_destroy(mod);
        if (psx_return_to_launcher_requested()) {
            psx_clear_return_to_launcher();
            continue;
        }
        break;
    }
    return (void *)(intptr_t)0;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    const char *ext = SDL_AndroidGetExternalStoragePath();
    if (ext && ext[0]) snprintf(g_ext_path, sizeof(g_ext_path), "%s", ext);
    pthread_t th;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) == 0) {
        pthread_attr_setstacksize(&attr, 32u * 1024u * 1024u);
        if (pthread_create(&th, &attr, game_thread_main, NULL) == 0) {
            void *res = NULL;
            pthread_join(th, &res);
            pthread_attr_destroy(&attr);
            return (int)(intptr_t)res;
        }
        pthread_attr_destroy(&attr);
    }
    __android_log_print(ANDROID_LOG_WARN, "KH_BYO", "32MB pthread fallback to direct call");
    return (int)(intptr_t)game_thread_main(NULL);
}
