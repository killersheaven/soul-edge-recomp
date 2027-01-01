#include "kh_game_folder.h"
#include "psx_runtime.h"
#include "psx_gpu.h"
#include "psx_win32.h"
#include "psx_audio.h"
#include "psx_c352.h"
#include "psx_m37710.h"
#include "psx_mdec.h"
#include "psx_memcard.h"
#ifdef PSX_USE_SDL
#include "psx_launcher.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

static const PsxFuncEntry *g_dispatch_table = NULL;
static size_t g_dispatch_count = 0;
static FILE *g_iso_file = NULL;
static uint8_t *g_s12_prog_rom = NULL;  /* 4 MB System 12 Program ROM @ 0x1FC00000 */
static size_t   g_s12_prog_size = 0;
static uint8_t *g_s12_data_rom = NULL;  /* 28 MB System 12 Data ROM @ 0x1F080000 (banked) */
static size_t   g_s12_data_size = 0;
static uint32_t g_s12_rom_bank = 0;
static uint8_t  g_s12_h8_ram[128 * 1024]; /* H8/3002 Shared Dual-Port RAM @ 0x1F000000 */
static uint8_t  g_s12_nvram[64 * 1024];   /* NVRAM/EEPROM @ 0x1F140000 */
/* Namco System 11 (Soul Edge) Hardware State */
static int      g_s11_active = 0;
static uint8_t *g_s11_prog_rom = NULL;    /* 4 MB System 11 Main PRG @ 0x1FC00000 */
static size_t   g_s11_prog_size = 0;
static uint8_t *g_s11_banked_rom = NULL;  /* 16 MB System 11 ROM8 banked data */
static size_t   g_s11_banked_size = 0;
static uint32_t g_s11_banks[8] = {0, 0, 0, 0, 0, 0, 0, 0};
static uint8_t  g_s11_c76_ram[64 * 1024]; /* C76 Shared RAM @ 0x1FA00000..0x1FA0FFFF */
static uint8_t  g_s11_eeprom[4096];       /* AT28C16 EEPROM @ 0x1FA30000..0x1FA30FFF */
static uint16_t g_s11_c409[16];           /* KEYCUS C409 @ 0x1FA20000..0x1FA2001F */
static int      g_arc_free_play = 0;
static int      g_arc_start_credits = 0;
static int      g_arc_test_mode = 0;
static int      g_arc_credits_applied = 0;
static int      g_arc_nvram_dirty = 0;
static char     g_arc_nvram_path[1024] = {0};

void psx_set_arcade_options(int free_play, int start_credits, int test_mode, const char *nvram_path) {
    g_arc_free_play = free_play ? 1 : 0;
    g_arc_start_credits = start_credits < 0 ? 0 : (start_credits > 99 ? 99 : start_credits);
    g_arc_test_mode = test_mode ? 1 : 0;
    g_arc_credits_applied = 0;
    if (nvram_path && nvram_path[0]) {
        snprintf(g_arc_nvram_path, sizeof(g_arc_nvram_path), "%s", nvram_path);
    } else {
        g_arc_nvram_path[0] = '\0';
    }
}

void psx_save_arcade_nvram(void) {
    if (!g_s11_active || !g_arc_nvram_path[0] || !g_arc_nvram_dirty) return;
    char tmp[1040];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_arc_nvram_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    size_t w = fwrite(g_s11_eeprom, 1, sizeof(g_s11_eeprom), f);
    fflush(f);
    fclose(f);
    if (w == sizeof(g_s11_eeprom)) {
        remove(g_arc_nvram_path);
        rename(tmp, g_arc_nvram_path);
        g_arc_nvram_dirty = 0;
    } else {
        remove(tmp);
    }
}
static uint32_t g_next_event_id = 0xF1000001u;
static uint32_t g_vblank_counter = 0;
static uint64_t g_last_vsync_tick = 0;
static uint64_t g_last_audio_tick = 0;
static uint16_t g_timer1 = 0; /* PS1 Root Counter 1 (0x1F801110) */
static uint16_t g_timer1_base = 0;
static uint64_t g_timer1_t0_us = 0;
static uint16_t g_timer1_last_val = 0;
static uint32_t g_timer1_spin = 0;

static int      g_headless = 0;
#ifdef SO1_COUNTER_TRACE
static int g_so1_probe_idle;
static int g_so1_probe_wall_timer;
#endif

static uint16_t psx_read_timer1(void) {
    int wall_timer = !g_headless && psx_win32_is_fps_capped();
#ifdef SO1_COUNTER_TRACE
    wall_timer |= g_so1_probe_wall_timer;
#endif
    if (wall_timer) {
        uint64_t now_us = psx_win32_now_us();
        if (g_timer1_t0_us == 0) g_timer1_t0_us = now_us;
        uint64_t dt_us = (now_us >= g_timer1_t0_us) ? (now_us - g_timer1_t0_us) : 0;
        /* PS1 NTSC horizontal scan rate = 15,734.2657 Hz */
        uint64_t hblanks = (dt_us * 1573427ULL) / 100000000ULL;
        uint16_t val = (uint16_t)((g_timer1_base + hblanks) & 0xFFFFu);
        if (val == g_timer1_last_val) {
            if (++g_timer1_spin >= 16u) {
                g_timer1_spin = 0;
                psx_win32_sleep_ms(1);
            }
        } else {
            g_timer1_last_val = val;
            g_timer1_spin = 0;
        }
        return val;
    }
    ++g_timer1;
    /* System 11 games use the full 16-bit counter, including in attract mode. */
    return g_s11_active ? g_timer1 : (uint16_t)(g_timer1 & 0x1FFu);
}

static void psx_write_timer1(uint16_t val) {
    g_timer1 = val;
    g_timer1_base = val;
    g_timer1_last_val = val;
    g_timer1_spin = 0;
    g_timer1_t0_us = g_headless ? 0 : psx_win32_now_us();
}
static uint32_t g_dpcr = 0x07654321u; /* PS1 DMA Control Register (0x1F8010F0) */
static uint32_t g_dicr = 0u;           /* PS1 DMA Interrupt Register (0x1F8010F4) */
static uint32_t g_dma_cb[7] = {0};     /* PsyQ DMACallback(ch, fn) table */
static uint32_t g_s11_mdec_pending_chcr;
static uint8_t  g_cd_mode = 0u;
static int      g_cd_str_streaming = 0;
static uint64_t g_last_cd_tick = 0;
static uint32_t g_cd_sec_accum = 0;
static uint32_t g_fmv_vs_polls = 0;
static uint8_t  g_cd_dma_buf[2352];
static uint32_t g_cd_dma_pos = 0u;
static uint32_t g_cd_dma3_madr = 0u, g_cd_dma3_bcr = 0u;
static int      g_in_cd_pump = 0;
static int      g_dma3_cb_pending = 0;
static uint32_t g_call_count = 0;
static uint16_t g_vram[1024 * 512]; /* 1 MB PSX VRAM (1024x512x16bpp) */
static uint32_t g_gpu_otag_count = 0;
static uint32_t g_gpu_loadimg_count = 0;
static uint32_t g_gpu_cb_log = 0;
static uint32_t g_drawsync_cb = 0;
static uint32_t g_headless_max_frames = 0;
static uint16_t g_pad1_override = 0;
static uint32_t g_allbin_base_lba = 1212u;
static uint32_t g_ps1_allbin_tbl  = 0x800E5B98u;
static uint32_t g_ps1_allbin_id   = 0x80101270u;
static uint32_t g_ps1_allbin_pos  = 0x80101284u;
static uint32_t g_ps1_lzss_gp_off = 0x050Cu;
static uint32_t g_ps1_lzss_read   = 0x8006DD8Cu;
static uint32_t g_ps1_pad_raw     = 0x801F9750u;
static uint32_t g_ps1_pad_gp0     = 0x0A64u;
static uint32_t g_ps1_pad_gp1     = 0x0A6Cu;
static uint32_t g_ps1_pad_gp2     = 0x0A70u;
static uint32_t g_ps1_gpu_cb      = 0x80029514u; /* Soul Blade SLUS_002.40 GPU_cb */
static int      g_is_ps1_jpn      = 0;
static jmp_buf  g_exec_jmp;
static int      g_exec_jmp_active    = 0;
static int      g_return_to_launcher = 0;

/* State reset across relaunches (promoted from function-local statics & later globals) */
static uint32_t g_ovl_dirty_lo = 0, g_ovl_dirty_hi = 0;
static uint32_t g_cd_cur_lba = 0;
static uint32_t g_allbin_stream_id = 0;
static uint32_t g_allbin_stream_lba = 0;
static uint32_t g_allbin_stream_size = 0;
static uint32_t g_allbin_stream_pos = 0;
static uint32_t g_cd_ready_cb = 0;
static int      g_cd_reading = 0;
static uint32_t g_cd_sync_cb = 0;
static int      g_in_pump = 0;
static uint32_t g_vsync_cb = 0;
static uint32_t g_last_present_ot = 0xFFFFFFFFu;
static uint32_t g_stale_vsyncs = 0;
static uint16_t g_s11_coin_count = 0;
static uint32_t g_s11_last_ot = 0xFFFFFFFFu;
static uint16_t g_s11_prev_sel = 0;
static uint16_t g_s12_coin_count = 0;
static uint32_t g_s12_last_ot = 0xFFFFFFFFu;
static uint16_t g_s12_prev_pad1 = 0;
static uint32_t g_sb_last_ot = 0xFFFFFFFFu;
static uint32_t g_s11_vsync_frames = 0;
static int      g_in_cd_pump_r32 = 0;

void psx_request_return_to_launcher(void) {
    g_return_to_launcher = 1;
    if (g_exec_jmp_active) longjmp(g_exec_jmp, 2);
}

int psx_return_to_launcher_requested(void) {
    return g_return_to_launcher;
}

void psx_clear_return_to_launcher(void) {
    g_return_to_launcher = 0;
}

void psx_set_headless(int headless, uint32_t max_frames) {
#ifdef SO1_COUNTER_TRACE
    g_so1_probe_idle = headless && getenv("SO1_PROBE_IDLE") != NULL;
    g_so1_probe_wall_timer = g_so1_probe_idle && getenv("SO1_PROBE_WALL_TIMER") != NULL;
#endif
    g_headless = headless;
    g_headless_max_frames = max_frames;
}

void psx_set_pad1(uint16_t buttons) {
    g_pad1_override = buttons;
}

void psx_init(PsxCpu *cpu) {
    memset(cpu, 0, sizeof(*cpu));
    cpu->r[29] = 0x801FFF00u; /* Default PSX stack */
    /* Close previous disc handle and release arcade ROM/sub-CPU state on relaunch */
    if (g_iso_file) { fclose(g_iso_file); g_iso_file = NULL; }
    psx_audio_set_iso(NULL);
    psx_m37710_shutdown();
    psx_c352_shutdown();
    if (g_s11_prog_rom) { free(g_s11_prog_rom); g_s11_prog_rom = NULL; }
    if (g_s11_banked_rom) { free(g_s11_banked_rom); g_s11_banked_rom = NULL; }
    if (g_s12_prog_rom) { free(g_s12_prog_rom); g_s12_prog_rom = NULL; }
    if (g_s12_data_rom) { free(g_s12_data_rom); g_s12_data_rom = NULL; }
    g_s11_active = 0;
    g_s11_prog_size = 0; g_s11_banked_size = 0;
    memset(g_s11_banks, 0, sizeof(g_s11_banks));
    memset(g_s11_c76_ram, 0, sizeof(g_s11_c76_ram));
    memset(g_s11_c409, 0, sizeof(g_s11_c409));
    g_s12_prog_size = 0; g_s12_data_size = 0; g_s12_rom_bank = 0;
    memset(g_s12_h8_ram, 0, sizeof(g_s12_h8_ram));
    g_arc_credits_applied = 0;
    g_arc_nvram_dirty = 0;
    /* Clear all stale callbacks, DMA, CD, VSync, and dispatch state */
    g_dispatch_table = NULL;
    g_dispatch_count = 0;
    g_next_event_id = 0xF1000001u;
    g_call_count = 0;
    g_return_to_launcher = 0;
    g_last_cd_tick = 0;
    g_last_vsync_tick = 0;
    g_last_audio_tick = 0;
    g_vblank_counter = 0;
    g_timer1 = 0; g_timer1_base = 0; g_timer1_last_val = 0;
    g_timer1_t0_us = 0; g_timer1_spin = 0;
    g_dpcr = 0x07654321u; g_dicr = 0u;
    memset(g_dma_cb, 0, sizeof(g_dma_cb));
    g_s11_mdec_pending_chcr = 0;
    psx_mdec_reset();
    g_cd_mode = 0u; g_cd_str_streaming = 0;
    g_cd_sec_accum = 0; g_fmv_vs_polls = 0;
    g_cd_dma_pos = 0; g_cd_dma3_madr = 0; g_cd_dma3_bcr = 0;
    g_in_cd_pump = 0; g_dma3_cb_pending = 0;
    g_cd_cur_lba = 0;
    g_allbin_stream_id = 0; g_allbin_stream_lba = 0;
    g_allbin_stream_size = 0; g_allbin_stream_pos = 0;
    g_cd_ready_cb = 0; g_cd_sync_cb = 0; g_cd_reading = 0;
    g_in_pump = 0; g_in_cd_pump_r32 = 0;
    g_ovl_dirty_lo = 0; g_ovl_dirty_hi = 0;
    g_gpu_otag_count = 0; g_gpu_loadimg_count = 0;
    g_drawsync_cb = 0; g_vsync_cb = 0;
    g_last_present_ot = 0xFFFFFFFFu;
    g_stale_vsyncs = 0;
    g_s11_coin_count = 0; g_s11_last_ot = 0xFFFFFFFFu; g_s11_prev_sel = 0;
    g_s12_coin_count = 0; g_s12_last_ot = 0xFFFFFFFFu; g_s12_prev_pad1 = 0;
    g_sb_last_ot = 0xFFFFFFFFu;
    g_s11_vsync_frames = 0;
    psx_gpu_set_vram_2mb(0);
    psx_gpu_init();
}

int psx_mount_iso(const char *bin_path) {
    if (g_iso_file) { fclose(g_iso_file); g_iso_file = NULL; }
    g_iso_file = fopen(bin_path, "rb");
    if (!g_iso_file) {
        fprintf(stderr, "[PSX-ISO] Failed to open ISO: %s\n", bin_path);
        return -1;
    }
    printf("[PSX-ISO] Mounted Mode2/2352 disc image: %s\n", bin_path);
    psx_audio_set_iso(g_iso_file);
    return 0;
}

static int s11_file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f) { fclose(f); return 1; }
    return 0;
}

static int s11_find_aux(const char *ref_path, const char *filename, char *out, size_t out_sz) {
    if (ref_path && ref_path[0]) {
        const char *slash = strrchr(ref_path, '\\');
        const char *fslash = strrchr(ref_path, '/');
        if (fslash && (!slash || fslash > slash)) slash = fslash;
        if (slash) {
            size_t dlen = (size_t)(slash - ref_path + 1);
            if (dlen + strlen(filename) + 1 <= out_sz) {
                memcpy(out, ref_path, dlen);
                strcpy(out + dlen, filename);
                if (s11_file_exists(out)) return 1;
            }
        }
    }
    if(kh_folder_is_virtual(ref_path))return 0;
    if (snprintf(out, out_sz, "souledge/arcade/%s", filename) < (int)out_sz && s11_file_exists(out)) {
        return 1;
    }
    if (snprintf(out, out_sz, "../arcade/%s", filename) < (int)out_sz && s11_file_exists(out)) {
        return 1;
    }
    return 0;
}

int psx_mount_s11_roms(const char *prog_rom_path, const char *banked_rom_path) {
    g_s11_active = 1;
    psx_gpu_set_vram_2mb(1);
    memset(g_s11_banks, 0, sizeof(g_s11_banks));
    memset(g_s11_c76_ram, 0, sizeof(g_s11_c76_ram));
    memset(g_s11_eeprom, 0xFF, sizeof(g_s11_eeprom));
    g_arc_nvram_dirty = 0;
    if (g_arc_nvram_path[0]) {
        FILE *nf = fopen(g_arc_nvram_path, "rb");
        if (nf) {
            size_t got = fread(g_s11_eeprom, 1, sizeof(g_s11_eeprom), nf);
            fclose(nf);
            if (got == sizeof(g_s11_eeprom)) {
                printf("[SYS11-NVRAM] Loaded %zu B from %s\n", got, g_arc_nvram_path);
            }
        }
    }
    memset(g_s11_c409, 0, sizeof(g_s11_c409));
    if (prog_rom_path) {
        FILE *f = fopen(prog_rom_path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            g_s11_prog_size = (size_t)ftell(f);
            fseek(f, 0, SEEK_SET);
            g_s11_prog_rom = (uint8_t *)malloc(g_s11_prog_size);
            if (g_s11_prog_rom) {
                g_s11_prog_size = fread(g_s11_prog_rom, 1, g_s11_prog_size, f);
                printf("[SYS11] Mounted Main PRG ROM (%zu KB): %s\n", g_s11_prog_size / 1024u, prog_rom_path);
            }
            fclose(f);
        }
    }
    if (banked_rom_path) {
        FILE *f = fopen(banked_rom_path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            g_s11_banked_size = (size_t)ftell(f);
            fseek(f, 0, SEEK_SET);
            g_s11_banked_rom = (uint8_t *)malloc(g_s11_banked_size);
            if (g_s11_banked_rom) {
                g_s11_banked_size = fread(g_s11_banked_rom, 1, g_s11_banked_size, f);
                printf("[SYS11] Mounted ROM8 Banked Data (%zu KB): %s\n", g_s11_banked_size / 1024u, banked_rom_path);
            }
            fclose(f);
        }
    }
    /* Auto-discover System 11 C76 BIOS + C352 wave ROM + revision sound program ROM */
    char c76_path[1024], wave_path[1024], sprog_path[1024];
    const char *prg_leaf=prog_rom_path?strrchr(prog_rom_path,'/'):NULL;
    prg_leaf=prg_leaf?prg_leaf+1:prog_rom_path;
    int is_v2=prg_leaf&&(strstr(prg_leaf,"so4")||strstr(prg_leaf,"SO4")||
                        strstr(prg_leaf,"v2")||strstr(prg_leaf,"V2"));
    const char *sprog_name = is_v2 ? "so1sprogc.6d" : "so1sprog.6d";
    int has_c76   = s11_find_aux(prog_rom_path, "c76.bin", c76_path, sizeof(c76_path));
    int has_wave  = s11_find_aux(prog_rom_path, "so1wave.8k", wave_path, sizeof(wave_path));
    int has_sprog = s11_find_aux(prog_rom_path, sprog_name, sprog_path, sizeof(sprog_path));
    if (has_wave) {
        psx_c352_init(44100u, 25401600u, 288u);
        if (psx_c352_load_wave_rom(wave_path) == 0) {
            printf("[SYS11-C352] Loaded Wave ROM: %s\n", wave_path);
        }
    }
    if (has_c76) {
        psx_m37710_init(c76_path, has_sprog ? sprog_path : NULL, g_s11_c76_ram);
    } else {
        printf("[SYS11-C76] Note: c76.bin not found near %s (audio disabled).\n",
               prog_rom_path ? prog_rom_path : "(null)");
    }
    fflush(stdout);
    return 0;
}

int psx_mount_s12_roms(const char *prog_rom_path, const char *data_rom_path) {
    memset(g_s12_h8_ram, 0, sizeof(g_s12_h8_ram));
    memset(g_s12_nvram, 0, sizeof(g_s12_nvram));
    /* Namco System 12 H8/3002 JVS I/O Ready handshake @ 0x1F083002 = 0x7601, 0x1F083004 = 1 JVS board */
    g_s12_h8_ram[0x3002] = 0x01; g_s12_h8_ram[0x3003] = 0x76;
    g_s12_h8_ram[0x3004] = 0x01; g_s12_h8_ram[0x3005] = 0x00;
    memcpy(g_s12_h8_ram + 0x2076, "NAMCO LTD.;I/O PCB-1000;ver1.0", 31);
    memcpy(g_s12_h8_ram + 0x20F6, "NAMCO LTD.;JVS I/O;ver1.0", 26);
    if (prog_rom_path) {
        FILE *f = fopen(prog_rom_path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            g_s12_prog_size = (size_t)ftell(f);
            fseek(f, 0, SEEK_SET);
            g_s12_prog_rom = (uint8_t *)malloc(g_s12_prog_size);
            if (g_s12_prog_rom) {
                g_s12_prog_size = fread(g_s12_prog_rom, 1, g_s12_prog_size, f);
                printf("[SYS12] Mounted Program ROM (%zu KB): %s\n", g_s12_prog_size / 1024u, prog_rom_path);
            }
            fclose(f);
        }
    }
    if (data_rom_path) {
        FILE *f = fopen(data_rom_path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            g_s12_data_size = (size_t)ftell(f);
            fseek(f, 0, SEEK_SET);
            g_s12_data_rom = (uint8_t *)malloc(g_s12_data_size);
            if (g_s12_data_rom) {
                g_s12_data_size = fread(g_s12_data_rom, 1, g_s12_data_size, f);
                printf("[SYS12] Mounted Data ROM (%zu KB): %s\n", g_s12_data_size / 1024u, data_rom_path);
            }
            fclose(f);
        }
    }
    fflush(stdout);
    return 0;
}

static int psx_read_iso_raw_sector(uint32_t lba, uint8_t out2352[2352]) {
    if (!g_iso_file) return -1;
#ifdef _WIN32
    if (_fseeki64(g_iso_file, (long long)lba * 2352LL, SEEK_SET) != 0) return -2;
#else
    if (fseeko(g_iso_file, (off_t)lba * (off_t)2352, SEEK_SET) != 0) return -2;
#endif
    return (fread(out2352, 1, 2352, g_iso_file) == 2352) ? 0 : -3;
}

int psx_read_iso_sector(uint32_t lba, uint8_t *dst2048) {
    if (!g_iso_file) return -1;
    if (fseek(g_iso_file, (long)(lba * 2352u + 24u), SEEK_SET) != 0) return -2;
    return (fread(dst2048, 1, 2048, g_iso_file) == 2048) ? 0 : -3;
}

int psx_load_exe(PsxCpu *cpu, const char *exe_path) {
    FILE *f = fopen(exe_path, "rb");
    if (!f) {
        fprintf(stderr, "[PSX] Failed to open EXE: %s\n", exe_path);
        return -1;
    }
    uint8_t hdr[0x800];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
        fclose(f);
        return -2;
    }
    if (memcmp(hdr, "PS-X EXE", 8) != 0) {
        /* Raw unpacked RAM image fallback (e.g., Soul Edge Ver. I SO1/SO3 main @ 0x80010000) */
        if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -3; }
        long fsize = ftell(f);
        if (fsize <= 0 || (uint64_t)0x10000u + (uint64_t)fsize > PSX_RAM_SIZE) {
            fprintf(stderr, "[PSX] Invalid raw RAM image size: %ld\n", fsize);
            fclose(f);
            return -4;
        }
        if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return -3; }
        size_t nread = fread(cpu->ram + 0x10000u, 1, (size_t)fsize, f);
        fclose(f);
        if (nread != (size_t)fsize) {
            fprintf(stderr, "[PSX] Short read on raw RAM image: %zu / %ld\n", nread, fsize);
            return -5;
        }
        cpu->pc = 0x8008DC1Cu;
        cpu->r[29] = 0x801FFFF0u;
        printf("[PSX] Loaded raw RAM image %s: TEXT=0x80010000 (0x%zX bytes) PC=0x%08X SP=0x%08X\n",
               exe_path, nread, cpu->pc, cpu->r[29]);
        return 0;
    }
    uint32_t pc0, gp0, t_addr, t_size, sp_base, sp_off;
    memcpy(&pc0,    hdr + 0x10, 4);
    memcpy(&gp0,    hdr + 0x14, 4);
    memcpy(&t_addr, hdr + 0x18, 4);
    memcpy(&t_size, hdr + 0x1C, 4);
    memcpy(&sp_base,hdr + 0x30, 4);
    memcpy(&sp_off, hdr + 0x34, 4);

    uint32_t phys = t_addr & PSX_RAM_MASK;
    if (phys + t_size > PSX_RAM_SIZE) {
        fprintf(stderr, "[PSX] EXE too large for RAM: 0x%x + 0x%x\n", phys, t_size);
        fclose(f);
        return -4;
    }
    size_t nread = fread(cpu->ram + phys, 1, t_size, f);
    fclose(f);
    if (nread != t_size) {
        fprintf(stderr, "[PSX] Short read: %zu / %u\n", nread, t_size);
        return -5;
    }
    cpu->pc = pc0;
    cpu->r[28] = gp0;
    if (sp_base != 0) cpu->r[29] = sp_base + sp_off;
    if (pc0 == 0x8001C938u) {
        /* Ehrgeiz PS1 Japan Retail (SLPS-01750 EZ00.EXE) */
        g_is_ps1_jpn      = 1;
        g_ps1_allbin_tbl  = 0x800E4EF0u;
        g_ps1_allbin_id   = 0x80100EB0u;
        g_ps1_allbin_pos  = 0x80100EB4u;
        g_ps1_lzss_gp_off = 0x0500u;
        g_ps1_lzss_read   = 0x8006D980u;
        g_ps1_pad_raw     = 0x801F9380u;
        g_ps1_pad_gp0     = 0x0A54u;
        g_ps1_pad_gp1     = 0x0A5Cu;
        g_ps1_pad_gp2     = 0x0A60u;
        g_ps1_gpu_cb      = 0x800FCE54u;
        printf("[PSX] Detected JPN Retail (SLPS-01750) runtime profile.\n");
    }
    printf("[PSX] Loaded %s: PC=0x%08X TEXT=0x%08X (0x%X bytes) SP=0x%08X\n",
           exe_path, pc0, t_addr, t_size, cpu->r[29]);
    return 0;
}

const char *psx_get_next_exec(void) { return NULL; }
void psx_clear_next_exec(void) {}
int psx_call_with_exec(PsxCpu *cpu, uint32_t addr) {
    g_return_to_launcher = 0;
    g_exec_jmp_active = 1;
    int j = setjmp(g_exec_jmp);
    if (j != 0) {
        g_exec_jmp_active = 0;
        return j;
    }
    psx_call(cpu, addr);
    g_exec_jmp_active = 0;
    return 0;
}

void psx_register_dispatch(const PsxFuncEntry *table, size_t count) {
    g_dispatch_table = table;
    g_dispatch_count = count;
}

static int psx_read_card_path(PsxCpu *cpu, uint32_t addr, char path[26]) {
    for (uint32_t i = 0; i < 26; i++) {
        path[i] = (char)psx_r8(cpu, addr + i);
        if (path[i] == '\0') return 1;
    }
    return 0;
}

static void psx_bios_hle(PsxCpu *cpu, uint32_t vector) {
    uint32_t fn = cpu->r[9]; /* $t1 */
    if (vector == 0xA0) {
        switch (fn) {
            case 0x15: { /* strcat(dst, src) */
                uint32_t d = cpu->r[4], s = cpu->r[5], dl = 0;
                while (dl < 4096 && psx_r8(cpu, d + dl) != 0) dl++;
                for (uint32_t i = 0; i < 4096; i++) {
                    uint8_t c = psx_r8(cpu, s + i);
                    psx_w8(cpu, d + dl + i, c);
                    if (c == 0) break;
                }
                cpu->r[2] = d; return;
            }
            case 0x19: { /* strcpy(dst, src) */
                uint32_t d = cpu->r[4], s = cpu->r[5];
                for (uint32_t i = 0; i < 4096; i++) {
                    uint8_t c = psx_r8(cpu, s + i);
                    psx_w8(cpu, d + i, c);
                    if (c == 0) break;
                }
                cpu->r[2] = d; return;
            }
            case 0x1B: { /* strlen(s) */
                uint32_t s = cpu->r[4], n = 0;
                while (n < 4096 && psx_r8(cpu, s + n) != 0) n++;
                cpu->r[2] = n; return;
            }
            case 0x2A: { /* memcpy(dst, src, n) */
                uint32_t d = cpu->r[4], s = cpu->r[5], n = cpu->r[6];
                for (uint32_t i = 0; i < n; i++) psx_w8(cpu, d + i, psx_r8(cpu, s + i));
                cpu->r[2] = d; return;
            }
            case 0x2B: { /* memset(dst, val, n) */
                uint32_t d = cpu->r[4], n = cpu->r[6];
                uint8_t v = (uint8_t)cpu->r[5];
                for (uint32_t i = 0; i < n; i++) psx_w8(cpu, d + i, v);
                cpu->r[2] = d; return;
            }
            case 0x2F: { /* rand() */
                static uint32_t rng = 1u;
                rng = rng * 1103515245u + 12345u;
                cpu->r[2] = (rng >> 16) & 0x7FFFu;
                return;
            }
            case 0x39: /* InitHeap(addr, size) */
                printf("[BIOS A0:39 InitHeap] base=0x%08X size=0x%08X\n", cpu->r[4], cpu->r[5]);
                cpu->r[2] = 0; return;
            case 0x3C: /* putchar */
                putchar((int)(cpu->r[4] & 0xFF)); fflush(stdout); return;
            case 0x3F: { /* printf */
                const char *fmt = (const char *)&cpu->ram[cpu->r[4] & PSX_RAM_MASK];
                printf("[PSX printf] %s", fmt); fflush(stdout);
                cpu->r[2] = 0; return;
            }
            case 0x44: /* FlushCache */
                return;
            case 0x70: /* _bu_init */
                cpu->r[2] = psx_mc_bu_init(); return;
            case 0x9F: /* SetMem(mb) */
                printf("[BIOS A0:9F SetMem] %u MB\n", cpu->r[4]); return;
            case 0xAB: /* _card_info(chan) */
                cpu->r[2] = psx_mc_card_info(cpu, cpu->r[4]); return;
            case 0xAC: /* _card_load(chan) */
                cpu->r[2] = psx_mc_card_load(cpu, cpu->r[4]); return;
            case 0xAD: /* _card_auto(flag) */
                cpu->r[2] = psx_mc_card_auto(cpu->r[4]); return;
            case 0xB4: /* GetSystemInfo */
                cpu->r[2] = 0x19980213u; return;
            default:
                printf("[BIOS A0:0x%02X] a0=0x%08X a1=0x%08X a2=0x%08X\n", fn, cpu->r[4], cpu->r[5], cpu->r[6]);
                cpu->r[2] = 0; return;
        }
    } else if (vector == 0xB0) {
        switch (fn) {
            case 0x07: /* DeliverEvent */
                psx_mc_deliver_event(cpu, cpu->r[4], cpu->r[5]);
                cpu->r[2] = 0; return;
            case 0x08: /* OpenEvent */
                cpu->r[2] = psx_mc_open_event(cpu->r[4], cpu->r[5], cpu->r[6], cpu->r[7]);
                printf("[BIOS B0:08 OpenEvent] class=0x%08X spec=0x%04X mode=0x%04X cb=0x%08X -> id=0x%08X\n",
                       cpu->r[4], cpu->r[5], cpu->r[6], cpu->r[7], cpu->r[2]);
                return;
            case 0x09: /* CloseEvent */
                cpu->r[2] = psx_mc_close_event(cpu->r[4]); return;
            case 0x0A: /* WaitEvent */
                cpu->r[2] = psx_mc_wait_event(cpu->r[4]); return;
            case 0x0B: /* TestEvent */
                cpu->r[2] = psx_mc_test_event(cpu->r[4]); return;
            case 0x0C: /* EnableEvent */
                cpu->r[2] = psx_mc_enable_event(cpu->r[4]); return;
            case 0x0D: /* DisableEvent */
                cpu->r[2] = psx_mc_disable_event(cpu->r[4]); return;
            case 0x17: /* ReturnFromException */
            case 0x18: /* SetDefaultExitFromException */
            case 0x19: /* SetCustomExitFromException */
                cpu->r[2] = 0; return;
            case 0x32: { /* open(filename, mode) */
                const char *p = (const char *)&cpu->ram[cpu->r[4] & PSX_RAM_MASK];
                cpu->r[2] = psx_mc_is_bu_path(p) ? psx_mc_open(p, cpu->r[5]) : 0xFFFFFFFFu;
                return;
            }
            case 0x33: /* lseek(fd, offset, whence) */
                cpu->r[2] = psx_mc_lseek(cpu->r[4], (int32_t)cpu->r[5], cpu->r[6]);
                return;
            case 0x34: /* read(fd, dst, len) */
                cpu->r[2] = psx_mc_read(cpu, cpu->r[4], cpu->r[5], cpu->r[6]);
                return;
            case 0x35: /* write(fd, src, len) */
                cpu->r[2] = psx_mc_write(cpu, cpu->r[4], cpu->r[5], cpu->r[6]);
                return;
            case 0x36: /* close(fd) */
                cpu->r[2] = psx_mc_close(cpu->r[4]);
                return;
            case 0x3F: { /* puts */
                const char *s = (const char *)&cpu->ram[cpu->r[4] & PSX_RAM_MASK];
                printf("[PSX puts] %s\n", s); fflush(stdout);
                cpu->r[2] = 0; return;
            }
            case 0x41: { /* format(dev) */
                const char *d = (const char *)&cpu->ram[cpu->r[4] & PSX_RAM_MASK];
                cpu->r[2] = psx_mc_bios_format(d); return;
            }
            case 0x42: { /* firstfile(pattern, dirent) */
                const char *pat = (const char *)&cpu->ram[cpu->r[4] & PSX_RAM_MASK];
                cpu->r[2] = psx_mc_firstfile(cpu, pat, cpu->r[5]); return;
            }
            case 0x43: /* nextfile(dirent) */
                cpu->r[2] = psx_mc_nextfile(cpu, cpu->r[4]); return;
            case 0x44: { /* rename(old, new) */
                char old_path[26], new_path[26];
                cpu->r[2] = 0;
                if (psx_read_card_path(cpu, cpu->r[4], old_path) &&
                    psx_read_card_path(cpu, cpu->r[5], new_path)) {
                    cpu->r[2] = psx_mc_rename(old_path, new_path);
                }
                return;
            }
            case 0x45: { /* erase(filename) */
                const char *p = (const char *)&cpu->ram[cpu->r[4] & PSX_RAM_MASK];
                cpu->r[2] = psx_mc_erase(p); return;
            }
            case 0x4A: /* InitCARD */
                cpu->r[2] = psx_mc_init_card(cpu->r[4]); return;
            case 0x4B: /* StartCARD */
                cpu->r[2] = psx_mc_start_card(); return;
            case 0x4C: /* StopCARD */
                cpu->r[2] = psx_mc_stop_card(); return;
            case 0x4E: /* _card_write(chan, sector, buf) */
                cpu->r[2] = psx_mc_card_write(cpu, cpu->r[4], cpu->r[5], cpu->r[6]); return;
            case 0x4F: /* _card_read(chan, sector, buf) */
                cpu->r[2] = psx_mc_card_read(cpu, cpu->r[4], cpu->r[5], cpu->r[6]); return;
            case 0x50: /* _new_card */
                cpu->r[2] = psx_mc_new_card(); return;
            case 0x51: /* Krom2RawAdd */
                cpu->r[2] = 0xBFC66000u; return;
            case 0x5B: /* ChangeClearPAD */
                cpu->r[2] = 0; return;
            default:
                printf("[BIOS B0:0x%02X] a0=0x%08X a1=0x%08X a2=0x%08X\n", fn, cpu->r[4], cpu->r[5], cpu->r[6]);
                cpu->r[2] = 1; return;
        }
    } else if (vector == 0xC0) {
        switch (fn) {
            case 0x0A: /* ChangeClearRCnt */
                cpu->r[2] = 0; return;
            default:
                printf("[BIOS C0:0x%02X] a0=0x%08X a1=0x%08X\n", fn, cpu->r[4], cpu->r[5]);
                cpu->r[2] = 1; return;
        }
    }
}



int psx_is_ovl_dirty(uint32_t addr) {
    return (g_ovl_dirty_hi > g_ovl_dirty_lo && addr >= g_ovl_dirty_lo && addr < g_ovl_dirty_hi) ? 1 : 0;
}

int psx_has_func(uint32_t addr) {
    if (psx_is_ovl_dirty(addr)) return 0;
    size_t lo = 0, hi = g_dispatch_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (g_dispatch_table[mid].addr < addr) lo = mid + 1;
        else hi = mid;
    }
    return (lo < g_dispatch_count && g_dispatch_table[lo].addr == addr) ? 1 : 0;
}

void psx_call(PsxCpu *cpu, uint32_t addr) {
    if (cpu->halted) return;
    g_call_count++;
    uint32_t masked = addr & 0x1FFFFFFFu;
    if (masked == 0xA0 || masked == 0xB0 || masked == 0xC0) {
        psx_bios_hle(cpu, masked);
        return;
    }
    /* Synthetic GPU_cb vtable dispatch (0x8000F000 + slot*4) */
    if ((addr & 0xFFFFFF00u) == 0x8000F000u) {
        uint32_t slot = (addr - 0x8000F000u) / 4u;
        if (++g_gpu_cb_log <= 40) {
            printf("[GPU_cb slot=%u] a0=0x%08X a1=0x%08X a2=0x%08X ra=0x%08X\n",
                   slot, cpu->r[4], cpu->r[5], cpu->r[6], cpu->r[31]);
            fflush(stdout);
        }
        if (slot == 4) { /* +16: GPU GP1 cmd or DrawOTag */
            uint32_t gp1_op = cpu->r[4] >> 24;
            if (gp1_op == 0x03u || gp1_op == 0x05u || gp1_op == 0x08u || gp1_op == 0x00u || gp1_op == 0x01u) {
                psx_gpu_mmio_w32(cpu, 0x1F801814u, cpu->r[4]);
                cpu->r[2] = 0;
                return;
            }
            g_gpu_otag_count++;
            if (g_drawsync_cb != 0) {
                uint32_t saved_ra = cpu->r[31];
                uint32_t saved_a0 = cpu->r[4];
                psx_call(cpu, g_drawsync_cb);
                cpu->r[31] = saved_ra;
                cpu->r[4] = saved_a0;
            }
        } else if (slot == 5) { /* +20: GPU queue cmd */
            uint32_t cmd = cpu->r[4];
            if (cmd == 4) {
                g_drawsync_cb = cpu->r[5];
            } else if (cmd == 3) {
                g_gpu_loadimg_count++;
            }
        }
        cpu->r[2] = 0;
        return;
    }
    /* If a CD overlay overwrote this code address, execute live RAM via overlay interpreter */
    if (g_ovl_dirty_hi > g_ovl_dirty_lo && addr >= g_ovl_dirty_lo && addr < g_ovl_dirty_hi && (addr & 3u) == 0) {
        psx_exec_overlay(cpu, addr);
        return;
    }
    /* Binary search dispatch table */
    size_t lo = 0, hi = g_dispatch_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (g_dispatch_table[mid].addr < addr) lo = mid + 1;
        else hi = mid;
    }
    if (lo < g_dispatch_count && g_dispatch_table[lo].addr == addr) {
        g_dispatch_table[lo].fn(cpu);
        return;
    }
    if (addr >= 0x80010000u && addr < 0x80400000u && (addr & 3u) == 0) {
        psx_exec_overlay(cpu, addr);
        return;
    }
    fprintf(stderr, "[PSX] Unmapped indirect call to 0x%08X (ra=0x%08X, calls=%u) [0x800139DC]=0x%08X\n",
            addr, cpu->r[31], g_call_count, psx_r32(cpu, 0x800139DCu));
    fflush(stderr);
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_ERROR, "KH_PSX",
                        "Unmapped indirect call to 0x%08X (ra=0x%08X, calls=%u) [0x800139DC]=0x%08X",
                        addr, cpu->r[31], g_call_count, psx_r32(cpu, 0x800139DCu));
#endif
    cpu->halted = 1;
    exit(0);
}

void psx_syscall(PsxCpu *cpu, uint32_t code) {
    uint32_t fn = cpu->r[4]; /* $a0 */
    if (fn == 1) { /* EnterCriticalSection */
        cpu->r[2] = 1; return;
    }
    if (fn == 2) { /* ExitCriticalSection */
        cpu->r[2] = 0; return;
    }
    printf("[PSX] SYSCALL code=0x%X a0=0x%08X\n", code, fn);
    fflush(stdout);
}

/* psx_cop2 is implemented in psx_gte.c */

/* ---- PsyQ HLE Overrides (CD-ROM ISO-9660 + GPU/VSync) ---- */


static uint8_t to_bcd(uint32_t v) {
    return (uint8_t)(((v / 10u) << 4) | (v % 10u));
}

static int iso_find_file(const char *path, uint32_t *out_lba, uint32_t *out_size) {
    if (!g_iso_file) return -1;
    /* Strip leading backslash and trailing ;1 */
    const char *name = path;
    while (*name == '\\' || *name == '/') name++;
    char target[64];
    size_t n = 0;
    while (name[n] && name[n] != ';' && n < sizeof(target) - 1) {
        char c = name[n];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        target[n++] = c;
    }
    target[n] = '\0';

    uint8_t sec[2048];
    if (psx_read_iso_sector(16, sec) != 0) return -2;
    uint32_t root_lba, root_sz;
    memcpy(&root_lba, sec + 158, 4);
    memcpy(&root_sz,  sec + 166, 4);

    uint32_t num_secs = (root_sz + 2047u) / 2048u;
    for (uint32_t s = 0; s < num_secs; s++) {
        if (psx_read_iso_sector(root_lba + s, sec) != 0) return -3;
        uint32_t pos = 0;
        while (pos < 2048) {
            uint8_t rl = sec[pos];
            if (rl == 0) break;
            uint8_t nl = sec[pos + 32];
            char entry[64];
            size_t en = 0;
            for (uint8_t i = 0; i < nl && en < sizeof(entry) - 1; i++) {
                char c = (char)sec[pos + 33 + i];
                if (c == ';') break;
                if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
                entry[en++] = c;
            }
            entry[en] = '\0';
            if (strcmp(entry, target) == 0) {
                memcpy(out_lba,  sec + pos + 2, 4);
                memcpy(out_size, sec + pos + 10, 4);
                return 0;
            }
            pos += rl;
        }
    }
    return -4;
}



static uint32_t from_bcd(uint8_t b) {
    return (uint32_t)((b >> 4) * 10u + (b & 0x0Fu));
}

void psx_hle_CdInit(PsxCpu *cpu) {
    g_cd_ready_cb = 0;
    g_cd_reading = 0;
    printf("[PsyQ CdInit] OK (ra=0x%08X)\n", cpu->r[31]);
    fflush(stdout);
    cpu->r[2] = 1;
}



void psx_hle_CdReadyCallback(PsxCpu *cpu) {
    uint32_t old = g_cd_ready_cb;
    g_cd_ready_cb = cpu->r[4];
    if (g_cd_ready_cb == 0u) g_cd_str_streaming = 0;
    cpu->r[2] = old;
}

void psx_hle_CdSyncCallback(PsxCpu *cpu) {
    uint32_t old = g_cd_sync_cb;
    g_cd_sync_cb = cpu->r[4];
    cpu->r[2] = old;
}

void psx_hle_CdGetSector(PsxCpu *cpu) {
    uint32_t dst_addr = cpu->r[4];
    uint32_t size_words = cpu->r[5];
    uint32_t nbytes = size_words * 4u;
    if (g_cd_str_streaming) {
        uint32_t dst = dst_addr & PSX_RAM_MASK;
        if (dst + nbytes <= PSX_RAM_SIZE && g_cd_dma_pos < sizeof(g_cd_dma_buf)) {
            uint32_t avail = (uint32_t)sizeof(g_cd_dma_buf) - g_cd_dma_pos;
            uint32_t take = (nbytes < avail) ? nbytes : avail;
            memcpy(cpu->ram + dst, g_cd_dma_buf + g_cd_dma_pos, take);
            g_cd_dma_pos += take;
        }
        cpu->r[2] = 1;
        return;
    }
    if (nbytes > 2048u) nbytes = 2048u;
    uint8_t sec[2048];
    if (psx_read_iso_sector(g_cd_cur_lba, sec) == 0) {
        uint32_t dst = dst_addr & PSX_RAM_MASK;
        if (dst + nbytes <= PSX_RAM_SIZE) {
            memcpy(cpu->ram + dst, sec, nbytes);
        }
    }
    g_cd_cur_lba++;
    cpu->r[2] = 1;
}

static void psx_pump_cd_stream(PsxCpu *cpu, int n_sectors) {
    if (!g_cd_str_streaming || g_cd_ready_cb == 0u || !g_iso_file) return;
    if (g_in_pump) return;
    g_in_pump = 1;
    uint8_t raw[2352];
    while (g_cd_str_streaming && g_cd_ready_cb != 0u && n_sectors-- > 0) {
        if (psx_read_iso_raw_sector(g_cd_cur_lba, raw) != 0) {
            g_cd_str_streaming = 0;
            break;
        }
        g_cd_cur_lba++;
        uint8_t submode = raw[18];
        if ((submode & 0x04u) != 0u) {
            psx_xa_feed_raw_sector(raw);
            if (submode & 0x80u) g_cd_str_streaming = 0;
            continue;
        }
        if ((g_cd_mode & 0x20u) != 0u) {
            /* CdlModeSize1 whole-sector 2340 bytes: 4B header + 8B subheader + 2328B data */
            memcpy(g_cd_dma_buf, raw + 12, 2340u);
        } else {
            memcpy(g_cd_dma_buf, raw + 24, 2048u);
        }
        g_cd_dma_pos = 0u;
        uint32_t saved_r[32];
        uint32_t saved_hi = cpu->hi, saved_lo = cpu->lo;
        memcpy(saved_r, cpu->r, sizeof(saved_r));
        psx_w8(cpu, 0x80000900u, 0x22u);
        cpu->r[4] = 1u; /* CdlDataReady */
        cpu->r[5] = 0x80000900u;
        g_in_cd_pump = 1;
        psx_call(cpu, g_cd_ready_cb);
        g_in_cd_pump = 0;
        if (g_dma3_cb_pending) {
            g_dma3_cb_pending = 0;
            if (g_dma_cb[3] != 0u && (g_dicr & (1u << 19))) {
                uint32_t d3_r[32];
                uint32_t d3_hi = cpu->hi, d3_lo = cpu->lo;
                memcpy(d3_r, cpu->r, sizeof(d3_r));
                psx_call(cpu, g_dma_cb[3]);
                memcpy(cpu->r, d3_r, sizeof(d3_r));
                cpu->hi = d3_hi;
                cpu->lo = d3_lo;
            }
        }
        memcpy(cpu->r, saved_r, sizeof(saved_r));
        cpu->hi = saved_hi;
        cpu->lo = saved_lo;
    }
    g_in_pump = 0;
}

void psx_hle_CdControl(PsxCpu *cpu) {
    uint32_t com = cpu->r[4] & 0xFFu;
    uint32_t param = cpu->r[5];
    uint32_t result = cpu->r[6];
    if ((com == 0x02u || com == 0x06u || com == 0x15u || com == 0x16u || com == 0x1Bu) && param != 0) { /* CdlSetloc / CdlReadN / CdlSeekL / CdlSeekP / CdlReadS */
        uint32_t m = from_bcd(psx_r8(cpu, param + 0));
        uint32_t s = from_bcd(psx_r8(cpu, param + 1));
        uint32_t f = from_bcd(psx_r8(cpu, param + 2));
        uint32_t total = (m * 60u + s) * 75u + f;
        g_cd_cur_lba = (total >= 150u) ? (total - 150u) : 0u;
    } else if (com == 0x0Du && param != 0) { /* CdlSetfilter */
        psx_xa_set_filter(psx_r8(cpu, param + 0), psx_r8(cpu, param + 1));
    } else if (com == 0x0Eu && param != 0) { /* CdlSetmode */
        g_cd_mode = psx_r8(cpu, param + 0);
        psx_xa_set_mode(g_cd_mode);
    } else if (com == 0x09u || com == 0x08u) { /* CdlPause / CdlStop */
        g_cd_reading = 0;
        g_cd_str_streaming = 0;
        g_in_cd_pump = 0;
        g_dma3_cb_pending = 0;
        g_last_cd_tick = 0;
        g_cd_sec_accum = 0;
        g_fmv_vs_polls = 0;
        psx_xa_stop();
    }
    if (result != 0) psx_w8(cpu, result, 0x02u);
    if ((com == 0x06u || com == 0x1Bu) && psx_xa_is_mode_enabled() && g_cd_ready_cb == 0) {
        psx_xa_start(g_cd_cur_lba);
    }
    if ((com == 0x06u || com == 0x1Bu) && g_cd_ready_cb != 0) { /* CdlReadN / CdlReadS */
        g_cd_reading = 1;
        if (g_cd_ready_cb == 0x8007A00Cu) {
            /* Soul Blade async multi-buffer streaming: pump 1 sector per poll of 0x8009BBD8 */
            cpu->r[2] = 1;
            return;
        }
        if (((g_cd_mode & 0x40u) != 0u) || g_cd_ready_cb == 0x80019FD8u) {
            /* Real-time STR/XA streaming: ensure uninitialized pad buffers don't look like Start held */
            if (psx_r8(cpu, 0x800A47D1u) == 0u) {
                psx_w8(cpu, 0x800A47D0u, 0x00u);
                psx_w8(cpu, 0x800A47D1u, 0x41u);
                psx_w8(cpu, 0x800A47D2u, 0xFFu);
                psx_w8(cpu, 0x800A47D3u, 0xFFu);
                psx_w8(cpu, 0x800A47F4u, 0x00u);
                psx_w8(cpu, 0x800A47F5u, 0x41u);
                psx_w8(cpu, 0x800A47F6u, 0xFFu);
                psx_w8(cpu, 0x800A47F7u, 0xFFu);
            }
            /* Pre-pump 8 sectors so Frame 0 is ready before first StGetNext */
            g_cd_str_streaming = 1;
            g_last_cd_tick = 0;
            g_cd_sec_accum = 0;
            g_fmv_vs_polls = 0;
            psx_pump_cd_stream(cpu, 8);
            cpu->r[2] = 1;
            return;
        }
        uint32_t saved_ra = cpu->r[31];
        uint32_t saved_a0 = cpu->r[4];
        uint32_t saved_a1 = cpu->r[5];
        uint32_t saved_s[8];
        for (int i = 0; i < 8; i++) saved_s[i] = cpu->r[16 + i];
        int guard = 0;
        while (g_cd_reading && g_cd_ready_cb != 0 && guard++ < 4096) {
            psx_w8(cpu, 0x80000900u, 0x22u); /* status: motor on + reading */
            cpu->r[4] = 1u; /* CdlDataReady */
            cpu->r[5] = 0x80000900u;
            psx_call(cpu, g_cd_ready_cb);
        }
        for (int i = 0; i < 8; i++) cpu->r[16 + i] = saved_s[i];
        cpu->r[31] = saved_ra;
        cpu->r[4] = saved_a0;
        cpu->r[5] = saved_a1;
    }
    cpu->r[2] = 1;
}

void psx_hle_CdSync(PsxCpu *cpu) {
    uint32_t result = cpu->r[5];
    if (result != 0) psx_w8(cpu, result, 0x02u);
    cpu->r[2] = 2; /* CdlComplete */
}

void psx_hle_CdReadSync(PsxCpu *cpu) {
    uint32_t result = cpu->r[5];
    if (result != 0) psx_w8(cpu, result, 0x02u);
    cpu->r[2] = 0; /* 0 remaining sectors */
}

void psx_hle_CdSearchFile(PsxCpu *cpu) {
    /* CdlFILE *CdSearchFile(CdlFILE *fp, char *name) */
    uint32_t fp_addr = cpu->r[4];
    const char *name = (const char *)&cpu->ram[cpu->r[5] & PSX_RAM_MASK];
    uint32_t lba = 0, sz = 0;
    if (iso_find_file(name, &lba, &sz) == 0) {
        /* CdlLOC: minute, second, sector (BCD, +150 pregap), track */
        uint32_t total = lba + 150u;
        uint32_t m = total / (75u * 60u);
        uint32_t s = (total / 75u) % 60u;
        uint32_t f = total % 75u;
        psx_w8(cpu, fp_addr + 0, to_bcd(m));
        psx_w8(cpu, fp_addr + 1, to_bcd(s));
        psx_w8(cpu, fp_addr + 2, to_bcd(f));
        psx_w8(cpu, fp_addr + 3, 0);
        psx_w32(cpu, fp_addr + 4, sz);
        g_cd_cur_lba = lba;
        if (strstr(name, "ALLBIN") != NULL) g_allbin_base_lba = lba;
        printf("[PsyQ CdSearchFile] FOUND '%s' -> LBA=%u size=%u bytes\n", name, lba, sz);
        fflush(stdout);
        cpu->r[2] = fp_addr;
    } else {
        printf("[PsyQ CdSearchFile] NOT FOUND '%s'\n", name);
        fflush(stdout);
        cpu->r[2] = 0;
    }
}

void psx_hle_CdRead(PsxCpu *cpu) {
    /* int CdRead(int sectors, u_long *buf, int mode) */
    uint32_t sectors = cpu->r[4];
    uint32_t buf_addr = cpu->r[5];
    uint32_t mode = cpu->r[6];
    printf("[PsyQ CdRead] sectors=%u dst=0x%08X mode=0x%X (cur_lba=%u)\n",
           sectors, buf_addr, mode, g_cd_cur_lba);
    fflush(stdout);
    uint8_t sec[2048];
    for (uint32_t i = 0; i < sectors; i++) {
        if (psx_read_iso_sector(g_cd_cur_lba + i, sec) == 0) {
            uint32_t dst = (buf_addr + i * 2048u) & PSX_RAM_MASK;
            if (dst + 2048u <= PSX_RAM_SIZE) {
                memcpy(cpu->ram + dst, sec, 2048);
            }
        }
    }
    if (buf_addr >= 0x80100000u && buf_addr < 0x80110000u) {
        uint32_t end = buf_addr + sectors * 2048u;
        if (g_ovl_dirty_hi == 0 || buf_addr < g_ovl_dirty_lo) g_ovl_dirty_lo = buf_addr;
        if (end > g_ovl_dirty_hi) g_ovl_dirty_hi = end;
        printf("[PSX-OVL] Marked 0x%08X..0x%08X as live overlay\n", g_ovl_dirty_lo, g_ovl_dirty_hi);
        fflush(stdout);
    }
    g_cd_cur_lba += sectors;
    cpu->r[2] = 1;
}

static uint32_t g_resetgraph_log = 0;

void psx_hle_ResetGraph(PsxCpu *cpu) {
    if (++g_resetgraph_log <= 6) {
        printf("[PsyQ ResetGraph] mode=%u (installing synthetic GPU_cb vtable @ 0x80000800)\n", cpu->r[4]);
        fflush(stdout);
    }
    /* Populate synthetic GPU_cb vtable at 0x80000800 with 0x8000F000 + slot*4 */
    uint32_t vtbl = 0x80000800u;
    for (uint32_t i = 0; i < 16; i++) {
        psx_w32(cpu, vtbl + i * 4u, 0x8000F000u + i * 4u);
    }
    /* Point GPU_cb global to our synthetic vtable */
    if (g_s12_prog_rom) psx_w32(cpu, 0x8013AE0Cu, vtbl);
    else {
        psx_w32(cpu, g_ps1_gpu_cb, vtbl);
        if (g_is_ps1_jpn) psx_w32(cpu, 0x800ECBACu, vtbl);
        if (!g_s11_active) {
            /* PsyQ libgpu GPU_MAX_W / GPU_MAX_H used by SetDrawArea/DR_AREA (SLUS_002.40 Rev 1) */
            psx_w16(cpu, 0x80029520u, 1024u);
            psx_w16(cpu, 0x80029522u, 512u);
        }
    }
    (void)g_vram;
    cpu->r[2] = 0;
}

void psx_hle_VSyncCallback(PsxCpu *cpu) {
    uint32_t old = g_vsync_cb;
    g_vsync_cb = cpu->r[4];
    printf("[PsyQ VSyncCallback] cb=0x%08X (old=0x%08X, ra=0x%08X)\n", g_vsync_cb, old, cpu->r[31]);
    fflush(stdout);
    cpu->r[2] = old;
}

void psx_hle_DMACallback(PsxCpu *cpu) {
    uint32_t ch = cpu->r[4];
    uint32_t cb = cpu->r[5];
    uint32_t old = (ch < 7u) ? g_dma_cb[ch] : 0u;
    if (ch < 7u) {
        g_dma_cb[ch] = cb;
        if (cb != 0u) g_dicr |= (1u << (16u + ch)) | (1u << 23u);
        else          g_dicr &= ~(1u << (16u + ch));
    }
    printf("[PsyQ DMACallback] ch=%u cb=0x%08X (old=0x%08X, dicr=0x%08X, ra=0x%08X)\n", ch, cb, old, g_dicr, cpu->r[31]);
    fflush(stdout);
    if (ch == 1u && cb != 0u && g_s11_mdec_pending_chcr != 0u) {
        uint32_t pending = g_s11_mdec_pending_chcr;
        g_s11_mdec_pending_chcr = 0;
        psx_mdec_dma1_w32(cpu, 0x1F801098u, pending, g_dicr, cb);
    }
    cpu->r[2] = old;
}

void psx_hle_load_allbin(PsxCpu *cpu) {
    /* void *load_allbin(int file_id, void *dst_ram, int flag) */
    uint32_t file_id = cpu->r[4];
    uint32_t dst_ram = cpu->r[5];
    uint32_t tbl = g_ps1_allbin_tbl + file_id * 8u;
    uint32_t w0 = psx_r32(cpu, tbl);
    uint32_t sz = psx_r32(cpu, tbl + 4u);
    uint32_t lba = w0 >> 8;
    uint32_t flg = w0 & 0xFFu;
    printf("[ALLBIN Load] id=%3u lba=%5u flg=%u size=%7u -> RAM 0x%08X\n",
           file_id, lba, flg, sz, dst_ram);
    fflush(stdout);
    uint32_t rem = sz;
    uint32_t cur_lba = lba;
    uint32_t cur_dst = dst_ram & PSX_RAM_MASK;
    uint8_t sec[2048];
    while (rem > 0) {
        if (psx_read_iso_sector(cur_lba, sec) != 0) break;
        uint32_t take = (rem < 2048u) ? rem : 2048u;
        if (cur_dst + take <= PSX_RAM_SIZE) {
            memcpy(cpu->ram + cur_dst, sec, take);
        }
        cur_dst += take;
        rem -= take;
        cur_lba++;
    }
    cpu->r[2] = dst_ram + sz;
}

void psx_hle_allbin_open(PsxCpu *cpu) {
    /* void allbin_open(int file_id) */
    uint32_t file_id = cpu->r[4];
    uint32_t tbl = g_ps1_allbin_tbl + file_id * 8u;
    uint32_t w0 = psx_r32(cpu, tbl);
    uint32_t sz = psx_r32(cpu, tbl + 4u);
    g_allbin_stream_id   = file_id;
    g_allbin_stream_lba  = w0 >> 8;
    g_allbin_stream_size = sz;
    g_allbin_stream_pos  = 0;
    psx_w32(cpu, g_ps1_allbin_id, file_id);
    psx_w32(cpu, g_ps1_allbin_pos, 0);
    printf("[ALLBIN Open] id=%3u lba=%u size=%7u (ra=0x%08X)\n",
           file_id, g_allbin_stream_lba, sz, cpu->r[31]);
    fflush(stdout);
    cpu->r[2] = 0;
}

void psx_hle_allbin_seek(PsxCpu *cpu) {
    /* void allbin_seek(uint32_t offset) @ 0x800638F0 */
    g_allbin_stream_pos = cpu->r[4];
    psx_w32(cpu, g_ps1_allbin_pos, g_allbin_stream_pos);
    cpu->r[2] = 0;
}

void psx_hle_allbin_read(PsxCpu *cpu) {
    /* int allbin_read(void *dst, uint32_t len) @ 0x800639CC */
    uint32_t dst_addr = cpu->r[4];
    uint32_t len = cpu->r[5];
    if (psx_r32(cpu, cpu->r[28] + g_ps1_lzss_gp_off) != 0) {
        /* LZSS memory-stream mode: delegate to native lifted lzss_read(0, dst, len) */
        uint32_t saved_ra = cpu->r[31];
        cpu->r[4] = 0u;
        cpu->r[5] = dst_addr;
        cpu->r[6] = len;
        psx_call(cpu, g_ps1_lzss_read);
        cpu->r[31] = saved_ra;
        return;
    }
    if (g_allbin_stream_pos == 0 || len > 10000) {
        printf("  [ALLBIN Read] id=%u pos=%u len=%u -> dst=0x%08X\n",
               g_allbin_stream_id, g_allbin_stream_pos, len, dst_addr);
        fflush(stdout);
    }
    uint32_t done = 0;
    if (dst_addr < 0x1F800000u) {
        g_allbin_stream_pos += len;
        psx_w32(cpu, g_ps1_allbin_pos, g_allbin_stream_pos);
        cpu->r[2] = len;
        return;
    }
    uint8_t sec[2048];
    while (done < len) {
        uint32_t abs_pos = g_allbin_stream_pos + done;
        uint32_t sec_idx = abs_pos / 2048u;
        uint32_t sec_off = abs_pos % 2048u;
        uint32_t take = 2048u - sec_off;
        if (take > len - done) take = len - done;
        if (psx_read_iso_sector(g_allbin_stream_lba + sec_idx, sec) != 0) break;
        uint32_t cur_dst = dst_addr + done;
        if ((cur_dst & 0x1FFFFFFFu) >= 0x1F800000u && (cur_dst & 0x1FFFFFFFu) < 0x1F800400u) {
            uint32_t sp_off = (cur_dst & 0x1FFFFFFFu) - 0x1F800000u;
            if (sp_off + take <= 1024u) {
                memcpy(cpu->scratch + sp_off, sec + sec_off, take);
            }
        } else {
            uint32_t dst_phys = cur_dst & PSX_RAM_MASK;
            if (dst_phys + take <= PSX_RAM_SIZE) {
                memcpy(cpu->ram + dst_phys, sec + sec_off, take);
            }
        }
        done += take;
    }
    g_allbin_stream_pos += done;
    psx_w32(cpu, g_ps1_allbin_pos, g_allbin_stream_pos);
    cpu->r[2] = done;
}

void psx_hle_allbin_async_load(PsxCpu *cpu) {
    /* handle = allbin_async_load(file_id, dst_ram, sec_off, num_secs) */
    uint32_t file_id  = cpu->r[4];
    uint32_t dst_ram  = cpu->r[5];
    uint32_t sec_off  = cpu->r[6];
    uint32_t num_secs = cpu->r[7];
    uint32_t tbl = g_ps1_allbin_tbl + file_id * 8u;
    uint32_t w0 = psx_r32(cpu, tbl);
    uint32_t sz = psx_r32(cpu, tbl + 4u);
    uint32_t lba = (w0 >> 8) + sec_off;
    uint32_t bytes = (num_secs != 0) ? (num_secs * 2048u) : sz;
    printf("[ALLBIN Async] id=%3u lba=%5u bytes=%7u -> RAM 0x%08X (ra=0x%08X)\n",
           file_id, lba, bytes, dst_ram, cpu->r[31]);
    fflush(stdout);
    if (dst_ram >= 0x80000000u) {
        uint32_t rem = bytes;
        uint32_t cur_lba = lba;
        uint32_t cur_dst = dst_ram & PSX_RAM_MASK;
        uint8_t sec[2048];
        while (rem > 0) {
            if (psx_read_iso_sector(cur_lba, sec) != 0) break;
            uint32_t take = (rem < 2048u) ? rem : 2048u;
            if (cur_dst + take <= PSX_RAM_SIZE) {
                memcpy(cpu->ram + cur_dst, sec, take);
            }
            cur_dst += take;
            rem -= take;
            cur_lba++;
        }
    }
    /* Return valid non-zero handle */
    cpu->r[2] = 0x80000900u;
}

void psx_hle_allbin_close(PsxCpu *cpu) {
    printf("[ALLBIN Close] id=%3u pos=%u/%u (ra=0x%08X)\n",
           g_allbin_stream_id, g_allbin_stream_pos, g_allbin_stream_size, cpu->r[31]);
    fflush(stdout);
    cpu->r[2] = 0;
}

void psx_hle_SsVabOpenHead(PsxCpu *cpu) {
    /* short SsVabOpenHead(u_char *addr, short vabid) -> returns vabid (0) */
    cpu->r[2] = 0;
}

void psx_hle_SsVabTransBody(PsxCpu *cpu) {
    /* short SsVabTransBody(u_char *addr, short vabid) -> returns vabid */
    cpu->r[2] = cpu->r[5];
}

void psx_hle_SsVabTransCompleted(PsxCpu *cpu) {
    /* short SsVabTransCompleted(short immediateFlag) -> 1 = completed */
    cpu->r[2] = 1;
}

void psx_notify_drawsync(PsxCpu *cpu) {
    if (g_drawsync_cb != 0) {
        uint32_t saved_ra = cpu->r[31];
        uint32_t saved_a0 = cpu->r[4];
        psx_call(cpu, g_drawsync_cb);
        cpu->r[31] = saved_ra;
        cpu->r[4] = saved_a0;
    }
}

void psx_hle_VSync(PsxCpu *cpu) {
    int mode = (int)cpu->r[4];
    uint32_t ot_f = psx_gpu_get_ot_count();
    int is_new_ot = (ot_f != g_last_present_ot);
    if (mode < 0 && (!is_new_ot || g_cd_str_streaming)) {
        if (g_cd_str_streaming) {
            if (!g_headless && psx_win32_is_fps_capped()) {
                uint64_t now_tick = psx_win32_vblank_tick();
                if (g_last_cd_tick == 0) {
                    g_last_cd_tick = now_tick;
                    g_last_audio_tick = now_tick;
                }
                if (now_tick <= g_last_cd_tick) {
                    if (++g_fmv_vs_polls >= 2u) {
                        g_fmv_vs_polls = 0;
                        now_tick = psx_win32_wait_vblank(g_last_cd_tick + 1u);
                        if (psx_win32_should_quit()) {
                            psx_audio_shutdown();
                            printf("[PSX-Win32] Window closed cleanly after %u frames.\n", ot_f);
                            fflush(stdout);
                            exit(0);
                        }
                        uint16_t p1 = psx_win32_poll_pad1();
                        uint16_t p2 = psx_win32_poll_pad2();
#ifdef PSX_USE_SDL
                        if (psx_win32_poll_menu()) {
                            int mres = psx_launcher_open_ingame();
                            if (mres == 1) {
                                psx_sdl_request_quit();
                            } else if (mres == 2) {
                                psx_request_return_to_launcher();
                            }
                            psx_win32_reset_vblank_clock();
                            g_last_cd_tick = 0;
                            g_last_vsync_tick = 0;
                            g_last_audio_tick = 0;
                            now_tick = psx_win32_vblank_tick();
                        }
#endif
                        psx_w8(cpu, 0x800A47D0u, 0x00u);
                        psx_w8(cpu, 0x800A47D1u, 0x41u);
                        psx_w8(cpu, 0x800A47D2u, (uint8_t)(~(p1 >> 8) & 0xFFu));
                        psx_w8(cpu, 0x800A47D3u, (uint8_t)(~(p1 & 0xFFu) & 0xFFu));
                        psx_w8(cpu, 0x800A47F4u, 0x00u);
                        psx_w8(cpu, 0x800A47F5u, 0x41u);
                        psx_w8(cpu, 0x800A47F6u, (uint8_t)(~(p2 >> 8) & 0xFFu));
                        psx_w8(cpu, 0x800A47F7u, (uint8_t)(~(p2 & 0xFFu) & 0xFFu));
                    }
                } else {
                    g_fmv_vs_polls = 0;
                }
                if (now_tick > g_last_cd_tick) {
                    uint64_t d = now_tick - g_last_cd_tick;
                    if (d > 4u) d = 4u;
                    g_last_cd_tick = now_tick;
                    g_cd_sec_accum += (uint32_t)(d * 5u);
                    int pump_n = (int)(g_cd_sec_accum / 2u);
                    g_cd_sec_accum %= 2u;
                    if (pump_n > 0) psx_pump_cd_stream(cpu, pump_n);
                    for (uint64_t ti = 0; ti < d; ti++) {
                        psx_audio_step_frame();
                    }
                    g_last_audio_tick = now_tick;
                }
                g_vblank_counter = (uint32_t)now_tick;
                cpu->r[2] = (uint32_t)now_tick;
                return;
            }
            if (++g_fmv_vs_polls >= 2u) {
                g_fmv_vs_polls = 0;
                ++g_vblank_counter;
                g_cd_sec_accum += 5u;
                int pump_n = (int)(g_cd_sec_accum / 2u);
                g_cd_sec_accum %= 2u;
                if (pump_n > 0) psx_pump_cd_stream(cpu, pump_n);
                psx_audio_step_frame();
            }
            cpu->r[2] = g_vblank_counter;
            return;
        }
        if (!g_headless && psx_win32_is_fps_capped()) {
            cpu->r[2] = (uint32_t)psx_win32_vblank_tick();
        } else {
            cpu->r[2] = ++g_vblank_counter;
        }
        return;
    }
    g_fmv_vs_polls = 0;
    uint32_t wait_v = (mode >= 2) ? (uint32_t)(mode > 60 ? 60 : mode) : 1u;
    int should_present = 0;
    if (is_new_ot) {
        g_last_present_ot = ot_f;
        g_stale_vsyncs = 0;
        should_present = 1;
    } else if (g_cd_str_streaming) {
        should_present = 1;
    } else if (mode >= 0 && ++g_stale_vsyncs >= 2) {
        g_stale_vsyncs = 0;
        should_present = 1;
    }
    uint16_t pad1 = g_pad1_override;
    uint16_t pad2 = 0;
    uint64_t dt_ticks = is_new_ot ? 1u : 0u;
    if (!g_headless) {
        if (should_present) {
            const uint16_t *vram = NULL;
            int dx = 0, dy = 0, dw = 360, dh = 480;
            psx_gpu_get_display(&vram, &dx, &dy, &dw, &dh);
            psx_win32_present(vram, dx, dy, dw, dh);
        }
        pad1 = psx_win32_poll_pad1();
        pad2 = psx_win32_poll_pad2();
#ifdef PSX_USE_SDL
        if (psx_win32_poll_menu()) {
            int mres = psx_launcher_open_ingame();
            if (mres == 1) {
                psx_sdl_request_quit();
            } else if (mres == 2) {
                psx_request_return_to_launcher();
            }
            psx_win32_reset_vblank_clock();
            g_last_cd_tick = 0;
            g_last_vsync_tick = 0;
            g_last_audio_tick = 0;
        }
#endif
        if (psx_win32_should_quit()) {
            psx_audio_shutdown();
            printf("[PSX-Win32] Window closed cleanly after %u frames.\n", ot_f);
            fflush(stdout);
            exit(0);
        }
        if (mode >= 0 && psx_win32_is_fps_capped()) {
            uint64_t cur = psx_win32_vblank_tick();
            if (g_last_vsync_tick == 0) {
                g_last_vsync_tick = cur;
                g_last_audio_tick = cur;
            }
            uint64_t target = (mode >= 2) ? (g_last_vsync_tick + wait_v) : (cur + 1u);
            if (target <= cur) target = cur + 1u;
            uint64_t now_tick = psx_win32_wait_vblank(target);
            if (psx_win32_should_quit()) {
                psx_audio_shutdown();
                printf("[PSX-Win32] Window closed cleanly after %u frames.\n", ot_f);
                fflush(stdout);
                exit(0);
            }
            dt_ticks = (now_tick > g_last_audio_tick) ? (now_tick - g_last_audio_tick) : 1u;
            if (dt_ticks > 8u) dt_ticks = 8u;
            g_last_vsync_tick = now_tick;
            g_last_audio_tick = now_tick;
            g_vblank_counter = (uint32_t)now_tick;
        } else if (psx_win32_is_fps_capped()) {
            uint64_t now_tick = psx_win32_vblank_tick();
            dt_ticks = (now_tick > g_last_audio_tick) ? (now_tick - g_last_audio_tick) : 0u;
            if (dt_ticks > 8u) dt_ticks = 8u;
            if (dt_ticks > 0u) g_last_audio_tick = now_tick;
            g_vblank_counter = (uint32_t)now_tick;
        } else {
            g_vblank_counter += (mode >= 0) ? wait_v : 1u;
        }
    } else {
        g_vblank_counter += (mode >= 0) ? wait_v : 1u;
    }
    if (1) {
        if (g_s11_active) {
            /* Namco System 11 (Soul Edge Ver. II SO4/VER.C): C76 Coin + P1/P2 Input Injection */
            int new_frame = (ot_f != g_s11_last_ot);
            g_s11_last_ot = ot_f;
            if (!g_headless) {
                if (!g_arc_credits_applied && g_arc_start_credits > 0) {
                    g_s11_coin_count = (uint16_t)g_arc_start_credits;
                    g_arc_credits_applied = 1;
                }
                if (g_arc_free_play && g_s11_coin_count < 9) {
                    g_s11_coin_count = 9;
                }
                /* Key '5' OR XInput Select/Back (bit 0x0100 on P1/P2) inserts a coin */
                uint16_t sel_now = (pad1 | pad2) & 0x0100u;
                if (psx_win32_poll_arcade_coin() || (sel_now && !g_s11_prev_sel)) {
                    g_s11_coin_count++;
                }
                g_s11_prev_sel = sel_now;
            } else {
#ifdef SO1_COUNTER_TRACE
                if (!g_so1_probe_idle) {
#endif
                if (new_frame && ot_f == 140) g_s11_coin_count += 4; /* SO4/VER.C default EEPROM is 3 coins/credit */
                if (ot_f >= 165 && ot_f <= 173) pad1 |= 0x0800u; /* P1 Start */
                if (new_frame && ot_f == 250) {
                    psx_gpu_dump_ppm("souledge/recomp/build/so4_vram_charsel.ppm", "souledge/recomp/build/so4_frame_charsel.ppm");
                }
                if (ot_f >= 270 && ot_f <= 278) pad1 |= 0x0080u; /* Confirm fighter (Btn 1 / A) */
#ifdef SO1_COUNTER_TRACE
                }
#endif
            }
            /* Translate PsyQ pad1/pad2 bitmask -> System 11 C76 shared RAM (0x1FA0BD02..0x1FA0BD08) */
            uint16_t p1_c76 = 0, p2_c76 = 0, p3_c76 = 0, p4_c76 = 0;
            if (pad1 & 0x2000u) p1_c76 |= 0x0100u; /* Right */
            if (pad1 & 0x8000u) p1_c76 |= 0x0200u; /* Left */
            if (pad1 & 0x4000u) p1_c76 |= 0x0400u; /* Down */
            if (pad1 & 0x1000u) p1_c76 |= 0x0800u; /* Up */
            if (pad1 & 0x0080u) p1_c76 |= 0x1000u; /* Btn1 (A / Horizontal) */
            if (pad1 & 0x0040u) p1_c76 |= 0x2000u; /* Btn2 (B / Vertical) */
            if (pad1 & 0x0020u) p1_c76 |= 0x4000u; /* Btn3 (K / Kick) */
            if (pad1 & 0x0800u) p1_c76 |= 0x8000u; /* P1 Start */
            if (pad1 & 0x0018u) p3_c76 |= 0x1000u; /* Btn4 (G / Guard: Triangle or R1) */

            if (pad2 & 0x2000u) p2_c76 |= 0x0100u;
            if (pad2 & 0x8000u) p2_c76 |= 0x0200u;
            if (pad2 & 0x4000u) p2_c76 |= 0x0400u;
            if (pad2 & 0x1000u) p2_c76 |= 0x0800u;
            if (pad2 & 0x0080u) p2_c76 |= 0x1000u;
            if (pad2 & 0x0040u) p2_c76 |= 0x2000u;
            if (pad2 & 0x0020u) p2_c76 |= 0x4000u;
            if (pad2 & 0x0800u) p2_c76 |= 0x8000u;
            if (pad2 & 0x0018u) p4_c76 |= 0x1000u;
            if (!g_headless && psx_win32_poll_arcade_service()) p1_c76 |= 0x0004u; /* Service switch (func_8009ADE0) */

            /* Step C76 M37710 + audio once per 59.94 Hz VBlank tick (2x ticks for 30 FPS frames) */
            for (uint64_t ti = 0; ti < dt_ticks; ti++) {
                if (psx_m37710_is_active()) {
                    psx_m37710_step_cycles(282240);
                    psx_m37710_vblank_irq();
                }
                psx_audio_step_frame();
            }
            memcpy(g_s11_c76_ram + 0xBD02u, &p1_c76, 2);
            memcpy(g_s11_c76_ram + 0xBD04u, &p2_c76, 2);
            memcpy(g_s11_c76_ram + 0xBD06u, &p3_c76, 2);
            memcpy(g_s11_c76_ram + 0xBD08u, &p4_c76, 2);
            memcpy(g_s11_c76_ram + 0xBD1Eu, &g_s11_coin_count, 2);
            {
                uint16_t sys_sw = 0;
                /* arcade_so4.c L_8009E080: bit 2 (0x0004) / bit 1 (0x0002) enter Test Mode; bit 0 is freeze */
                if (g_arc_test_mode || (!g_headless && psx_win32_poll_arcade_test())) sys_sw |= 0x0004u;
                if (!g_headless && psx_win32_poll_arcade_service()) sys_sw |= 0x0008u;
                uint16_t cur_sys = 0;
                memcpy(&cur_sys, g_s11_c76_ram + 0xBD00u, 2);
                cur_sys = (uint16_t)((cur_sys & 0xFFF0u) | sys_sw);
                memcpy(g_s11_c76_ram + 0xBD00u, &cur_sys, 2);
            }
            if (new_frame && g_arc_nvram_dirty && (ot_f % 180u) == 0u) {
                psx_save_arcade_nvram();
            }
        } else if (g_s12_prog_rom != NULL) {
            /* Namco System 12 (Arcade EG3/Ver.A) JVS Coin + P1 Input Injection */
            int new_frame = (ot_f != g_s12_last_ot);
            g_s12_last_ot = ot_f;
            if (!g_headless) {
                if (psx_win32_poll_arcade_coin()) {
                    g_s12_coin_count++;
                }
            } else {
                if (new_frame && ot_f == 660) g_s12_coin_count += 2; /* Insert 2 coins */
                if (ot_f >= 680 && ot_f <= 688) pad1 |= 0x0800u; /* P1 Start */
                if (new_frame && ot_f == 760) {
                    psx_gpu_dump_ppm("recomp/build/vram_arcade_cs.ppm", "recomp/build/frame_arcade_cs.ppm");
                }
                if (ot_f >= 780 && ot_f <= 788) pad1 |= 0x0040u; /* Button 1 (Confirm Fighter) */
            }
            /* Translate standard PsyQ pad1 bitmask -> Namco System 12 JVS 0x1F083140 */
            uint16_t jvs_p1 = 0;
            if (pad1 & 0x1000u) jvs_p1 |= 0x2000u; /* Up */
            if (pad1 & 0x4000u) jvs_p1 |= 0x1000u; /* Down */
            if (pad1 & 0x8000u) jvs_p1 |= 0x0800u; /* Left */
            if (pad1 & 0x2000u) jvs_p1 |= 0x0400u; /* Right */
            if (pad1 & 0x0040u) jvs_p1 |= 0x0200u; /* Btn1 / Cross / Low */
            if (pad1 & 0x0010u) jvs_p1 |= 0x0100u; /* Btn2 / Triangle / High */
            if (pad1 & 0x0080u) jvs_p1 |= 0x0080u; /* Btn3 / Square / Special */
            if (pad1 & 0x0008u) jvs_p1 |= 0x0040u; /* Btn4 / R1 / Guard */
            if (pad1 & 0x0100u) jvs_p1 |= 0x0020u; /* Select */
            if (pad1 & 0x0001u) jvs_p1 |= 0x0010u; /* L2 */
            if (pad1 & 0x0004u) jvs_p1 |= 0x0008u; /* L1 */
            if (pad1 & 0x0002u) jvs_p1 |= 0x0004u; /* R2 */
            if (pad1 & 0x0800u) jvs_p1 |= 0x8000u; /* P1 Start */
            g_s12_h8_ram[0x3140] = (uint8_t)(jvs_p1 & 0xFFu);
            g_s12_h8_ram[0x3141] = (uint8_t)(jvs_p1 >> 8);
            g_s12_h8_ram[0x3382] = (uint8_t)(jvs_p1 & 0xFFu);
            g_s12_h8_ram[0x3383] = (uint8_t)(jvs_p1 >> 8);
            g_s12_h8_ram[0x3900] = (uint8_t)(g_s12_coin_count & 0xFFu);
            g_s12_h8_ram[0x3901] = (uint8_t)(g_s12_coin_count >> 8);
            /* Also inject directly into Arcade EG3 processed P1 pad struct (0x80155410 / 0x801B16F8) */
            if (new_frame) {
                uint16_t trig1 = pad1 & (uint16_t)(~g_s12_prev_pad1);
                g_s12_prev_pad1 = pad1;
                psx_w16(cpu, 0x80155410u, pad1);
                psx_w16(cpu, 0x801B16F8u, pad1);
                psx_w16(cpu, 0x801B16FAu, trig1);
                psx_w16(cpu, 0x801B1700u, pad1);
            }
        } else {
            /* PS1 Soul Blade (SLUS_002.40) raw controller packets @ 0x800A47D0 (P1) & 0x800A47F4 (P2) */
            if (g_headless) {
                int new_f = (ot_f != g_sb_last_ot);
                g_sb_last_ot = ot_f;
                if (ot_f >= 130 && ot_f <= 136) pad1 |= 0x0800u; /* START on Title Screen */
                if (new_f && ot_f == 220) {
                    psx_gpu_dump_ppm("souledge/recomp/build/psx_vram_menu.ppm", "souledge/recomp/build/psx_frame_menu.ppm");
                }
                if (ot_f >= 240 && ot_f <= 246) pad1 |= 0x0860u; /* START/CROSS/CIRCLE on Main Menu (Arcade) */
                if (new_f && ot_f == 360) {
                    psx_gpu_dump_ppm("souledge/recomp/build/psx_vram_charsel.ppm", "souledge/recomp/build/psx_frame_charsel.ppm");
                }
                if (ot_f >= 380 && ot_f <= 386) pad1 |= 0x0860u; /* START/CROSS/CIRCLE on Character Select */
            }
            psx_w8(cpu, 0x800A47D0u, 0x00u); /* P1 connected */
            psx_w8(cpu, 0x800A47D1u, 0x41u); /* 16-button digital controller */
            psx_w8(cpu, 0x800A47D2u, (uint8_t)(~(pad1 >> 8) & 0xFFu));
            psx_w8(cpu, 0x800A47D3u, (uint8_t)(~(pad1 & 0xFFu) & 0xFFu));
            psx_w8(cpu, 0x800A47F4u, 0x00u); /* P2 connected */
            psx_w8(cpu, 0x800A47F5u, 0x41u);
            psx_w8(cpu, 0x800A47F6u, (uint8_t)(~(pad2 >> 8) & 0xFFu));
            psx_w8(cpu, 0x800A47F7u, (uint8_t)(~(pad2 & 0xFFu) & 0xFFu));
            if (g_cd_str_streaming) {
                if (!g_headless && psx_win32_is_fps_capped()) {
                    uint64_t cur_t = g_last_vsync_tick;
                    uint64_t d = (cur_t > g_last_cd_tick) ? (cur_t - g_last_cd_tick) : 0u;
                    if (d > 4u) d = 4u;
                    g_last_cd_tick = cur_t;
                    g_cd_sec_accum += (uint32_t)(d * 5u);
                } else {
                    uint64_t d = (dt_ticks > 0u) ? dt_ticks : 1u;
                    g_cd_sec_accum += (uint32_t)(d * 5u);
                }
                int pump_n = (int)(g_cd_sec_accum / 2u);
                g_cd_sec_accum %= 2u;
                if (pump_n > 0) psx_pump_cd_stream(cpu, pump_n);
                if (g_headless && psx_mdec_get_mb_count() >= 2500u) {
                    /* Skip rest of intro movie into title screen during headless verification */
                    psx_w8(cpu, 0x800A47D2u, (uint8_t)(~(0x0800u >> 8) & 0xFFu));
                }
            }
            for (uint64_t ti = 0; ti < dt_ticks; ti++) {
                psx_audio_step_frame();
            }
        }

        if (g_vsync_cb != 0) {
            uint32_t saved_ra = cpu->r[31];
            uint32_t saved_a0 = cpu->r[4];
            psx_call(cpu, g_vsync_cb);
            cpu->r[31] = saved_ra;
            cpu->r[4] = saved_a0;
        }
        if (g_s11_active) g_s11_vsync_frames++;
        if (g_headless && g_headless_max_frames > 0 &&
            (ot_f >= g_headless_max_frames || (g_s11_active && g_arc_test_mode && g_s11_vsync_frames >= g_headless_max_frames))) {
            if (g_s11_active && psx_m37710_is_active()) {
                uint64_t insns = 0;
                uint32_t c352w = 0, unimpl = 0;
                psx_m37710_get_stats(&insns, &c352w, &unimpl);
                printf("[SYS11-C76] Final: pc=%06X insns=%llu c352_writes=%u unimpl=%u\n",
                       psx_m37710_get_pc(), (unsigned long long)insns, c352w, unimpl);
                fflush(stdout);
            }
            psx_audio_shutdown();
            printf("[PsyQ VSync] Reached %u rendered DrawOTag frames (vsync=%u) — dumping VRAM & Display framebuffer!\n", ot_f, g_s11_vsync_frames);
            printf("[VIDEO] MDEC macroblocks since last decoder reset: %u\n", psx_mdec_get_mb_count());
            fflush(stdout);
            if (g_s11_active && g_arc_test_mode) {
                psx_gpu_dump_ppm("souledge/recomp/build/so4_test_vram.ppm", "souledge/recomp/build/so4_test_frame.ppm");
            } else if (g_s11_active) {
                psx_gpu_dump_ppm("souledge/recomp/build/so4_vram.ppm", "souledge/recomp/build/so4_frame.ppm");
            } else {
                psx_gpu_dump_ppm("souledge/recomp/build/psx_vram_final.ppm", "souledge/recomp/build/psx_frame_final.ppm");
            }
            exit(0);
        }
    }
    cpu->r[2] = g_vblank_counter;
}

static uint32_t g_ssinit_log = 0;

void psx_hle_SsInit(PsxCpu *cpu) {
    if (++g_ssinit_log <= 3) {
        printf("[PsyQ SsInit/SpuInit] stubbed OK (ra=0x%08X)\n", cpu->r[31]);
        fflush(stdout);
    }
    cpu->r[2] = 0;
}

void psx_hle_sprintf(PsxCpu *cpu) {
    /* int sprintf(char *dst, const char *fmt, ...) */
    uint32_t dst_addr = cpu->r[4];
    const char *fmt = (const char *)&cpu->ram[cpu->r[5] & PSX_RAM_MASK];
    char out[512];
    size_t oi = 0;
    int arg_idx = 0;
    for (size_t fi = 0; fmt[fi] && oi + 1 < sizeof(out); fi++) {
        if (fmt[fi] != '%') {
            out[oi++] = fmt[fi];
            continue;
        }
        fi++;
        if (fmt[fi] == '%') { out[oi++] = '%'; continue; }
        char spec[16];
        size_t si = 0;
        spec[si++] = '%';
        while (fmt[fi] && si + 2 < sizeof(spec) &&
               (fmt[fi] == '-' || fmt[fi] == '+' || fmt[fi] == ' ' || fmt[fi] == '0' ||
                (fmt[fi] >= '0' && fmt[fi] <= '9') || fmt[fi] == '.' || fmt[fi] == 'l')) {
            spec[si++] = fmt[fi++];
        }
        char conv = fmt[fi];
        if (!conv) break;
        spec[si++] = conv;
        spec[si] = '\0';

        uint32_t val = 0;
        if (arg_idx == 0) val = cpu->r[6];
        else if (arg_idx == 1) val = cpu->r[7];
        else val = psx_r32(cpu, cpu->r[29] + 16u + (uint32_t)(arg_idx - 2) * 4u);
        arg_idx++;

        char tmp[128];
        if (conv == 's') {
            const char *s = (val != 0) ? (const char *)&cpu->ram[val & PSX_RAM_MASK] : "(null)";
            snprintf(tmp, sizeof(tmp), spec, s);
        } else if (conv == 'c') {
            snprintf(tmp, sizeof(tmp), spec, (int)(val & 0xFFu));
        } else if (conv == 'd' || conv == 'i') {
            snprintf(tmp, sizeof(tmp), spec, (int32_t)val);
        } else {
            snprintf(tmp, sizeof(tmp), spec, (uint32_t)val);
        }
        for (size_t k = 0; tmp[k] && oi + 1 < sizeof(out); k++) out[oi++] = tmp[k];
    }
    out[oi] = '\0';
    for (size_t k = 0; k <= oi; k++) psx_w8(cpu, dst_addr + (uint32_t)k, (uint8_t)out[k]);
    cpu->r[2] = (uint32_t)oi;
}

void psx_hle_SetGraphDebug(PsxCpu *cpu) {
    printf("[PsyQ SetGraphDebug] level=%u\n", cpu->r[4]);
    fflush(stdout);
    cpu->r[2] = 0;
}

static inline uint32_t phys_addr(uint32_t addr) {
    return addr & 0x1FFFFFFFu;
}

static inline uint16_t s11_c409_read(uint32_t reg) {
    if (reg == 7 && g_s11_c409[1] == 6 && g_s11_c409[3] == 0 && g_s11_c409[7] == 0x13) {
        return 0x000Fu; /* Soul Edge C409 protection check @ 0x8006BA14 */
    }
    return g_s11_c409[reg & 15u];
}

uint8_t psx_r8(PsxCpu *cpu, uint32_t addr) {
    uint32_t p = phys_addr(addr);
    if (p < PSX_RAM_SIZE) return cpu->ram[p];
    if (p >= 0x1F800000u && p < 0x1F800400u) return cpu->scratch[p - 0x1F800000u];
    if (p >= 0x1F8010F0u && p <= 0x1F8010F3u) return (uint8_t)((g_dpcr >> ((p - 0x1F8010F0u) * 8u)) & 0xFFu);
    if (p >= 0x1F8010F4u && p <= 0x1F8010F7u) return (uint8_t)((g_dicr >> ((p - 0x1F8010F4u) * 8u)) & 0xFFu);
    if (p == 0x1F801800u) return 0x58u; /* CD-ROM status: DRQSTS | PRMWRDY | PRMEMPT */
    if (p == 0x1F801802u) {
        if (g_cd_str_streaming || g_cd_dma_pos < sizeof(g_cd_dma_buf)) {
            return (g_cd_dma_pos < sizeof(g_cd_dma_buf)) ? g_cd_dma_buf[g_cd_dma_pos++] : 0u;
        }
        return 0u;
    }
    if (g_s11_active) {
        if (g_s11_prog_rom && p >= 0x1FC00000u && (p - 0x1FC00000u) < g_s11_prog_size)
            return g_s11_prog_rom[p - 0x1FC00000u];
        if (g_s11_banked_rom && p >= 0x1F000000u && p < 0x1F800000u) {
            uint32_t bank = (p - 0x1F000000u) >> 20;
            size_t off = (size_t)g_s11_banks[bank] * 0x100000u + (p & 0xFFFFFu);
            return (off < g_s11_banked_size) ? g_s11_banked_rom[off] : 0;
        }
        if (p >= 0x1FA00000u && p < 0x1FA10000u) return g_s11_c76_ram[p - 0x1FA00000u];
        if (p >= 0x1FA30000u && p < 0x1FA31000u) return g_s11_eeprom[p - 0x1FA30000u];
        return 0;
    }
    if (g_s12_prog_rom && p >= 0x1FC00000u && (p - 0x1FC00000u) < g_s12_prog_size)
        return g_s12_prog_rom[p - 0x1FC00000u];
    if (p >= 0x1F080000u && p < 0x1F0A0000u) return g_s12_h8_ram[p - 0x1F080000u];
    if (p >= 0x1F140000u && p < 0x1F150000u) return g_s12_nvram[p - 0x1F140000u];
    if (g_s12_data_rom && p >= 0x1FA00000u && p < 0x1FC00000u) {
        size_t off = (size_t)g_s12_rom_bank * 0x200000u + (p - 0x1FA00000u);
        return (off < g_s12_data_size) ? g_s12_data_rom[off] : 0;
    }
    return 0;
}

uint16_t psx_r16(PsxCpu *cpu, uint32_t addr) {
    uint32_t p = phys_addr(addr);
    if (p + 1 < PSX_RAM_SIZE) {
        uint16_t v; memcpy(&v, cpu->ram + p, 2); return v;
    }
    if (p >= 0x1F800000u && p + 1 < 0x1F800400u) {
        uint16_t v; memcpy(&v, cpu->scratch + (p - 0x1F800000u), 2); return v;
    }
    if (p == 0x1F8010F0u || p == 0x1F8010F2u) return (uint16_t)((g_dpcr >> ((p - 0x1F8010F0u) * 8u)) & 0xFFFFu);
    if (p == 0x1F8010F4u || p == 0x1F8010F6u) return (uint16_t)((g_dicr >> ((p - 0x1F8010F4u) * 8u)) & 0xFFFFu);
    if (g_s11_active) {
        if (g_s11_prog_rom && p >= 0x1FC00000u && (p - 0x1FC00000u) + 1 < g_s11_prog_size) {
            uint16_t v; memcpy(&v, g_s11_prog_rom + (p - 0x1FC00000u), 2); return v;
        }
        if (g_s11_banked_rom && p >= 0x1F000000u && p + 1 < 0x1F800000u) {
            uint32_t bank = (p - 0x1F000000u) >> 20;
            size_t off = (size_t)g_s11_banks[bank] * 0x100000u + (p & 0xFFFFFu);
            if (off + 1 < g_s11_banked_size) { uint16_t v; memcpy(&v, g_s11_banked_rom + off, 2); return v; }
            return 0;
        }
        if (p >= 0x1FA00000u && p + 1 < 0x1FA10000u) {
            uint16_t v; memcpy(&v, g_s11_c76_ram + (p - 0x1FA00000u), 2); return v;
        }
        if (p >= 0x1FA20000u && p < 0x1FA20020u) {
            return s11_c409_read((p - 0x1FA20000u) >> 1);
        }
        if (p >= 0x1FA30000u && p + 1 < 0x1FA31000u) {
            uint16_t v; memcpy(&v, g_s11_eeprom + (p - 0x1FA30000u), 2); return v;
        }
        if (p == 0x1F801110u) {
            uint16_t value = psx_read_timer1();
#ifdef SO1_COUNTER_TRACE
            static uint32_t last_ot = UINT32_MAX, reads = 0;
            if (cpu->r[31] == 0x80014C78u || cpu->r[31] == 0x80014D70u) {
                uint32_t ot = psx_gpu_get_ot_count();
                if (ot != last_ot) { last_ot = ot; reads = 0; }
                ++reads;
                if (reads == 1024 || reads == 65536) {
                    fprintf(stderr, "[SO1 counter] ot=%u return=%08x gp=%08x count=%u threshold=%u reads=%u\n",
                            ot, cpu->r[31], cpu->r[28], value,
                            psx_r32(cpu, cpu->r[28] + 3296u), reads);
                }
            }
#endif
            return value;
        }
        if (p == 0x1F801DAEu) return 0x0000u;
        return 0;
    }
    if (g_s12_prog_rom && p >= 0x1FC00000u && (p - 0x1FC00000u) + 1 < g_s12_prog_size) {
        uint16_t v; memcpy(&v, g_s12_prog_rom + (p - 0x1FC00000u), 2); return v;
    }
    if (p == 0x1F083002u) return 0x7601u; /* System 12 H8/3002 JVS Ready */
    if (p == 0x1F083040u || p == 0x1F0830F0u || p == 0x1F083800u || p == 0x1F083A00u) return 0x0000u; /* System 12 H8/3002 Command ACK */
    if (p >= 0x1F080000u && p + 1 < 0x1F0A0000u) {
        uint16_t v; memcpy(&v, g_s12_h8_ram + (p - 0x1F080000u), 2); return v;
    }
    if (p >= 0x1F140000u && p + 1 < 0x1F150000u) {
        uint16_t v; memcpy(&v, g_s12_nvram + (p - 0x1F140000u), 2); return v;
    }
    if (g_s12_data_rom && p >= 0x1FA00000u && p + 1 < 0x1FC00000u) {
        size_t off = (size_t)g_s12_rom_bank * 0x200000u + (p - 0x1FA00000u);
        if (off + 1 < g_s12_data_size) { uint16_t v; memcpy(&v, g_s12_data_rom + off, 2); return v; }
        return 0;
    }
    if (p == 0x1F801110u) return psx_read_timer1(); /* Timer 1 (real-time NTSC HBlank) */
    if (p >= 0x1F801C00u && p < 0x1F801E00u) return psx_spu_r16(p);
    return 0;
}

uint32_t psx_r32(PsxCpu *cpu, uint32_t addr) {
    uint32_t p = phys_addr(addr);
    if (p == 0x0009BBD8u && g_cd_reading && g_cd_ready_cb == 0x8007A00Cu) {
        if (!g_in_cd_pump_r32) {
            g_in_cd_pump_r32 = 1;
            uint32_t saved_r[32];
            memcpy(saved_r, cpu->r, sizeof(saved_r));
            psx_w8(cpu, 0x80000900u, 0x22u);
            cpu->r[4] = 1u; /* CdlDataReady */
            cpu->r[5] = 0x80000900u;
            psx_call(cpu, g_cd_ready_cb);
            memcpy(cpu->r, saved_r, sizeof(saved_r));
            g_in_cd_pump_r32 = 0;
        }
    }
    if (p + 3 < PSX_RAM_SIZE) {
        uint32_t v; memcpy(&v, cpu->ram + p, 4); return v;
    }
    if (p >= 0x1F800000u && p + 3 < 0x1F800400u) {
        uint32_t v; memcpy(&v, cpu->scratch + (p - 0x1F800000u), 4); return v;
    }
    if (p == 0x1F801820u || p == 0x1F801824u) return psx_mdec_r32(p);
    if (p == 0x1F8010F0u) return g_dpcr;  /* DPCR */
    if (p == 0x1F8010F4u) return g_dicr;  /* DICR */
    if (g_s11_active) {
        if (g_s11_prog_rom && p >= 0x1FC00000u && (p - 0x1FC00000u) + 3 < g_s11_prog_size) {
            uint32_t v; memcpy(&v, g_s11_prog_rom + (p - 0x1FC00000u), 4); return v;
        }
        if (g_s11_banked_rom && p >= 0x1F000000u && p + 3 < 0x1F800000u) {
            uint32_t bank = (p - 0x1F000000u) >> 20;
            size_t off = (size_t)g_s11_banks[bank] * 0x100000u + (p & 0xFFFFFu);
            if (off + 3 < g_s11_banked_size) { uint32_t v; memcpy(&v, g_s11_banked_rom + off, 4); return v; }
            return 0;
        }
        if (p >= 0x1FA00000u && p + 3 < 0x1FA10000u) {
            uint32_t v; memcpy(&v, g_s11_c76_ram + (p - 0x1FA00000u), 4); return v;
        }
        if (p >= 0x1FA30000u && p + 3 < 0x1FA31000u) {
            uint32_t v; memcpy(&v, g_s11_eeprom + (p - 0x1FA30000u), 4); return v;
        }
        if (p == 0x1F801814u) return 0x1C000000u | ((++g_vblank_counter & 1u) << 31);
        if (p == 0x1F801110u) return psx_read_timer1();
        if (p == 0x1F801070u) return 0x0001u;
        if (p >= 0x1F801080u && p <= 0x1F8010ECu) return 0u;
        return 0;
    }
    if (g_s12_prog_rom && p >= 0x1FC00000u && (p - 0x1FC00000u) + 3 < g_s12_prog_size) {
        uint32_t v; memcpy(&v, g_s12_prog_rom + (p - 0x1FC00000u), 4); return v;
    }
    if (p >= 0x1F080000u && p + 3 < 0x1F0A0000u) {
        uint32_t v; memcpy(&v, g_s12_h8_ram + (p - 0x1F080000u), 4); return v;
    }
    if (p >= 0x1F140000u && p + 3 < 0x1F150000u) {
        uint32_t v; memcpy(&v, g_s12_nvram + (p - 0x1F140000u), 4); return v;
    }
    if (g_s12_data_rom && p >= 0x1FA00000u && p + 3 < 0x1FC00000u) {
        size_t off = (size_t)g_s12_rom_bank * 0x200000u + (p - 0x1FA00000u);
        if (off + 3 < g_s12_data_size) { uint32_t v; memcpy(&v, g_s12_data_rom + off, 4); return v; }
        return 0;
    }
    if (p == 0x1F801814u) {
        /* GPUSTAT: ready for cmd/VRAM/DMA, toggle even/odd interlace bit */
        return 0x1C000000u | ((++g_vblank_counter & 1u) << 31);
    }
    if (p == 0x1F801110u) return psx_read_timer1();
    if (p == 0x1F801070u) return 0x0001u; /* I_STAT: VBLANK pending */
    if (p >= 0x1F801080u && p <= 0x1F8010ECu) return 0u; /* DMA CHCR: transfer complete */
    return 0;
}

void psx_w8(PsxCpu *cpu, uint32_t addr, uint8_t val) {
    uint32_t p = phys_addr(addr);
    if (p < PSX_RAM_SIZE) {
        if ((p == 0x00102E60u || p == 0x00102E7Cu) && g_ovl_dirty_hi == 0) {
            g_ovl_dirty_lo = 0x80102E60u;
            g_ovl_dirty_hi = 0x8010C000u;
            printf("[PSX-OVL] RAM overlay write @ 0x%08X -> marked 0x80102E60..0x8010C000 live\n", addr);
            fflush(stdout);
        }
        cpu->ram[p] = val; return;
    }
    if (p >= 0x1F800000u && p < 0x1F800400u) { cpu->scratch[p - 0x1F800000u] = val; return; }
    if (p >= 0x1F8010F0u && p <= 0x1F8010F3u) {
        uint32_t sh = (p - 0x1F8010F0u) * 8u;
        g_dpcr = (g_dpcr & ~(0xFFu << sh)) | ((uint32_t)val << sh);
        return;
    }
    if (p >= 0x1F8010F4u && p <= 0x1F8010F7u) {
        uint32_t sh = (p - 0x1F8010F4u) * 8u;
        if (p == 0x1F8010F7u) g_dicr &= ~(((uint32_t)val & 0x7Fu) << 24);
        else g_dicr = (g_dicr & ~(0xFFu << sh)) | ((uint32_t)val << sh);
        return;
    }    if (g_s11_active) {
        if (p >= 0x1FA00000u && p < 0x1FA10000u) { g_s11_c76_ram[p - 0x1FA00000u] = val; return; }
        if (p >= 0x1FA30000u && p < 0x1FA31000u) { g_s11_eeprom[p - 0x1FA30000u] = val; g_arc_nvram_dirty = 1; return; }
        return;
    }
    if (p >= 0x1F080000u && p < 0x1F0A0000u) { g_s12_h8_ram[p - 0x1F080000u] = val; return; }
    if (p >= 0x1F140000u && p < 0x1F150000u) { g_s12_nvram[p - 0x1F140000u] = val; return; }

}

void psx_w16(PsxCpu *cpu, uint32_t addr, uint16_t val) {
    uint32_t p = phys_addr(addr);
    if (p + 1 < PSX_RAM_SIZE) { memcpy(cpu->ram + p, &val, 2); return; }
    if (p >= 0x1F800000u && p + 1 < 0x1F800400u) { memcpy(cpu->scratch + (p - 0x1F800000u), &val, 2); return; }
    if (p == 0x1F8010F0u || p == 0x1F8010F2u) {
        uint32_t sh = (p - 0x1F8010F0u) * 8u;
        g_dpcr = (g_dpcr & ~(0xFFFFu << sh)) | ((uint32_t)val << sh);
        return;
    }
    if (p == 0x1F8010F4u) { g_dicr = (g_dicr & 0xFFFF0000u) | (uint32_t)val; return; }
    if (p == 0x1F8010F6u) {
        g_dicr = (g_dicr & 0xFF00FFFFu) | (((uint32_t)val & 0xFFu) << 16);
        g_dicr &= ~((((uint32_t)val >> 8) & 0x7Fu) << 24);
        return;
    }
    if (g_s11_active) {
        if (p >= 0x1FA00000u && p + 1 < 0x1FA10000u) { memcpy(g_s11_c76_ram + (p - 0x1FA00000u), &val, 2); return; }
        if (p >= 0x1FA10020u && p < 0x1FA10030u) {
            uint32_t bank = (p - 0x1FA10020u) >> 1;
            g_s11_banks[bank & 7u] = (((val & 0xC0u) >> 4) + (val & 0x03u)) & 0x0Fu;
            return;
        }
        if (p >= 0x1FA20000u && p < 0x1FA20020u) {
            g_s11_c409[((p - 0x1FA20000u) >> 1) & 15u] = val;
            return;
        }
        if (p >= 0x1FA30000u && p + 1 < 0x1FA31000u) { memcpy(g_s11_eeprom + (p - 0x1FA30000u), &val, 2); g_arc_nvram_dirty = 1; return; }
        if (p == 0x1F801110u) { psx_write_timer1((uint16_t)val); return; }
        return;
    }
    if (p >= 0x1F080000u && p + 1 < 0x1F0A0000u) { memcpy(g_s12_h8_ram + (p - 0x1F080000u), &val, 2); return; }
    if (p >= 0x1F140000u && p + 1 < 0x1F150000u) { memcpy(g_s12_nvram + (p - 0x1F140000u), &val, 2); return; }
    if (p == 0x1F801110u) { psx_write_timer1((uint16_t)val); return; }
    if (p >= 0x1F801C00u && p < 0x1F801E00u) { psx_spu_w16(p, val); return; }
    if (p == 0x1F000000u) { g_s12_rom_bank = val & 0x3Fu; return; }
    if (p == 0x1F1BFF0Eu || p == 0x1F1BFF0Cu || p == 0x1F1BFF0Au) { return; }
}

void psx_w32(PsxCpu *cpu, uint32_t addr, uint32_t val) {
    uint32_t p = phys_addr(addr);
#ifdef SO1_COUNTER_TRACE
    static unsigned movie_dma_writes;
    if (g_s11_active && movie_dma_writes < 60
            && ((p >= 0x1F801080u && p <= 0x1F80109Cu)
                || (p >= 0x1F801820u && p <= 0x1F801824u) || p == 0x1F8010F4u)) {
        ++movie_dma_writes;
        fprintf(stderr, "[MOVIE-MMIO] addr=%08x value=%08x return=%08x dicr=%08x blocks=%u\n",
                p, val, cpu->r[31], g_dicr, psx_mdec_get_mb_count());
    }
#endif
    if (p + 3 < PSX_RAM_SIZE) {
        if ((p == 0x00102E60u || p == 0x00102E7Cu) && g_ovl_dirty_hi == 0) {
            g_ovl_dirty_lo = 0x80102E60u;
            g_ovl_dirty_hi = 0x8010C000u;
            printf("[PSX-OVL] RAM overlay write @ 0x%08X -> marked 0x80102E60..0x8010C000 live\n", addr);
            fflush(stdout);
        }
        memcpy(cpu->ram + p, &val, 4); return;
    }
    if (p >= 0x1F800000u && p + 3 < 0x1F800400u) { memcpy(cpu->scratch + (p - 0x1F800000u), &val, 4); return; }
    if (p == 0x1F8010F0u) { g_dpcr = val; return; }
    if (p == 0x1F8010F4u) {
        g_dicr = (val & 0x00FFFFFFu) | (g_dicr & ~(val & 0x7F000000u));
        return;
    }
    if (p == 0x1F801820u || p == 0x1F801824u) {
        psx_mdec_w32(cpu, p, val);
        return;
    }
    if (p >= 0x1F801080u && p <= 0x1F80108Cu) {
        psx_mdec_dma0_w32(cpu, p, val, g_dicr, g_dma_cb[0]);
        return;
    }
    if (p >= 0x1F801090u && p <= 0x1F80109Cu) {
        if (g_s11_active && p == 0x1F801098u && g_dma_cb[1] == 0u) {
            /* The attract player starts output DMA before installing its callback. */
            g_s11_mdec_pending_chcr = (val & 0x01000000u) ? val : 0u;
            return;
        }
        psx_mdec_dma1_w32(cpu, p, val, g_dicr, g_dma_cb[1]);
        return;
    }
    if (g_s11_active) {
        if (p >= 0x1FA00000u && p + 3 < 0x1FA10000u) { memcpy(g_s11_c76_ram + (p - 0x1FA00000u), &val, 4); return; }
        if (p >= 0x1FA30000u && p + 3 < 0x1FA31000u) { memcpy(g_s11_eeprom + (p - 0x1FA30000u), &val, 4); g_arc_nvram_dirty = 1; return; }
        if (p == 0x1F801110u) { psx_write_timer1((uint16_t)val); return; }
        if ((p >= 0x1F8010A0u && p <= 0x1F8010ACu) ||
            (p >= 0x1F8010E0u && p <= 0x1F8010ECu) ||
            p == 0x1F801810u || p == 0x1F801814u) {
            psx_gpu_mmio_w32(cpu, p, val);
        }
        return;
    }
    if (p >= 0x1F080000u && p + 3 < 0x1F0A0000u) { memcpy(g_s12_h8_ram + (p - 0x1F080000u), &val, 4); return; }
    if (p >= 0x1F140000u && p + 3 < 0x1F150000u) { memcpy(g_s12_nvram + (p - 0x1F140000u), &val, 4); return; }
    if (p == 0x1F801110u) { psx_write_timer1((uint16_t)val); return; }
    if (p >= 0x1F8010B0u && p <= 0x1F8010BCu) {
        if (p == 0x1F8010B0u) { g_cd_dma3_madr = val; return; }
        if (p == 0x1F8010B4u) { g_cd_dma3_bcr = val; return; }
        if (p == 0x1F8010B8u && (val & 0x01000000u)) {
            uint32_t sync_mode = (val >> 9) & 3u;
            uint32_t bs = g_cd_dma3_bcr & 0xFFFFu;
            uint32_t ba = (sync_mode == 1u) ? (g_cd_dma3_bcr >> 16) : 1u;
            if (bs == 0u) bs = 0x10000u;
            if (ba == 0u) ba = 1u;
            uint32_t bytes = bs * ba * 4u;
            uint32_t dst = g_cd_dma3_madr & PSX_RAM_MASK;
            for (uint32_t i = 0; i < bytes; i++) {
                uint8_t b = (g_cd_dma_pos < sizeof(g_cd_dma_buf)) ? g_cd_dma_buf[g_cd_dma_pos++] : 0u;
                if (dst + i < PSX_RAM_SIZE) cpu->ram[dst + i] = b;
            }
            if (g_dma_cb[3] != 0u && (g_dicr & (1u << 19))) {
                if (g_in_cd_pump) {
                    g_dma3_cb_pending = 1;
                } else {
                    uint32_t saved_r[32];
                    uint32_t saved_hi = cpu->hi, saved_lo = cpu->lo;
                    memcpy(saved_r, cpu->r, sizeof(saved_r));
                    psx_call(cpu, g_dma_cb[3]);
                    memcpy(cpu->r, saved_r, sizeof(saved_r));
                    cpu->hi = saved_hi;
                    cpu->lo = saved_lo;
                }
            }
        }
        return;
    }
    if (p >= 0x1F8010C0u && p <= 0x1F8010CCu) { psx_spu_dma4_w32(cpu, p, val); return; }
    if (p >= 0x1F801C00u && p < 0x1F801E00u) {
        psx_spu_w16(p, (uint16_t)(val & 0xFFFFu));
        psx_spu_w16(p + 2u, (uint16_t)(val >> 16));
        return;
    }
    if ((p >= 0x1F8010A0u && p <= 0x1F8010ACu) ||
        (p >= 0x1F8010E0u && p <= 0x1F8010ECu) ||
        p == 0x1F801810u || p == 0x1F801814u) {
        psx_gpu_mmio_w32(cpu, p, val);
    }
}

uint32_t psx_lwl(PsxCpu *cpu, uint32_t addr, uint32_t rt) {
    uint32_t aligned = psx_r32(cpu, addr & ~3u);
    switch (addr & 3u) {
        case 0: return (rt & 0x00FFFFFFu) | (aligned << 24);
        case 1: return (rt & 0x0000FFFFu) | (aligned << 16);
        case 2: return (rt & 0x000000FFu) | (aligned << 8);
        default: return aligned;
    }
}

uint32_t psx_lwr(PsxCpu *cpu, uint32_t addr, uint32_t rt) {
    uint32_t aligned = psx_r32(cpu, addr & ~3u);
    switch (addr & 3u) {
        case 0: return aligned;
        case 1: return (rt & 0xFF000000u) | (aligned >> 8);
        case 2: return (rt & 0xFFFF0000u) | (aligned >> 16);
        default: return (rt & 0xFFFFFF00u) | (aligned >> 24);
    }
}

void psx_swl(PsxCpu *cpu, uint32_t addr, uint32_t rt) {
    uint32_t a = addr & ~3u;
    uint32_t mem = psx_r32(cpu, a);
    switch (addr & 3u) {
        case 0: mem = (mem & 0xFFFFFF00u) | (rt >> 24); break;
        case 1: mem = (mem & 0xFFFF0000u) | (rt >> 16); break;
        case 2: mem = (mem & 0xFF000000u) | (rt >> 8);  break;
        default: mem = rt; break;
    }
    psx_w32(cpu, a, mem);
}

void psx_swr(PsxCpu *cpu, uint32_t addr, uint32_t rt) {
    uint32_t a = addr & ~3u;
    uint32_t mem = psx_r32(cpu, a);
    switch (addr & 3u) {
        case 0: mem = rt; break;
        case 1: mem = (mem & 0x000000FFu) | (rt << 8);  break;
        case 2: mem = (mem & 0x0000FFFFu) | (rt << 16); break;
        default: mem = (mem & 0x00FFFFFFu) | (rt << 24); break;
    }
    psx_w32(cpu, a, mem);
}
