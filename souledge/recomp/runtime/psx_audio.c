#include "psx_audio.h"
#include "psx_c352.h"
#include "psx_runtime.h"
#if defined(_WIN32) && !defined(PSX_USE_SDL)
#include <windows.h>
#include <mmsystem.h>
#elif defined(PSX_USE_SDL)
#include <SDL.h>
#endif
#include <stdlib.h>
#include <string.h>

#define SPU_RAM_SIZE       (512 * 1024)
#define SPU_NUM_VOICES     24
#define AUDIO_SAMPLE_RATE  44100
#define AUDIO_FRAME_SAMPS  735  /* 44100 / 60 */
#define WAVEOUT_NUM_BUFS   6
#define XA_RING_CAP        (65536) /* stereo frames */

typedef enum { SPU_ENV_OFF, SPU_ENV_ATTACK, SPU_ENV_DECAY, SPU_ENV_SUSTAIN, SPU_ENV_RELEASE } SpuEnvPhase;

typedef struct {
    int16_t  vol_l;
    int16_t  vol_r;
    uint16_t pitch;
    uint16_t start_addr;  /* / 8 */
    uint16_t adsr_lo;
    uint16_t adsr_hi;
    uint16_t curr_env;
    uint16_t repeat_addr; /* / 8 */

    int      active;
    SpuEnvPhase env_phase;
    uint32_t env_wait; /* remaining native SPU clocks before the next envelope step */
    uint32_t cur_addr;    /* byte offset in SPU RAM */
    uint32_t loop_addr;   /* byte offset in SPU RAM */
    uint32_t frac;        /* 12-bit fixed point sample index within 28-sample block */
    int16_t  samples[28];
    int32_t  old1, old2;
    int      block_loaded;
    int      block_flags;
} SpuVoice;

static uint8_t  g_spu_ram[SPU_RAM_SIZE];
static SpuVoice g_voices[SPU_NUM_VOICES];
static uint16_t g_spu_regs[256]; /* 0x1F801C00..0x1F801DFF (halfword indexed) */
static uint32_t g_spu_tx_addr = 0;
static uint16_t g_spu_cnt = 0;
static int16_t  g_main_vol_l = 0x3FFF;
static int16_t  g_main_vol_r = 0x3FFF;
static int16_t  g_cd_vol_l   = 0x3FFF;
static int16_t  g_cd_vol_r   = 0x3FFF;
static uint32_t g_endx = 0;

/* DMA4 (SPU) registers */
static uint32_t g_dma4_madr = 0;
static uint32_t g_dma4_bcr  = 0;

/* CD-XA state */
static FILE    *g_xa_iso = NULL;
static uint8_t  g_cd_mode = 0;
static uint8_t  g_xa_file = 1;
static uint8_t  g_xa_chan = 0;
static int      g_xa_playing = 0;
static uint32_t g_xa_lba = 0;
static int32_t  g_xa_prev[2][2]; /* [ch][0..1] */
static int16_t  g_xa_ring[XA_RING_CAP * 2];
static uint32_t g_xa_rpos = 0;
static uint32_t g_xa_wpos = 0;
static uint32_t g_xa_src_rate = 37800;
static uint32_t g_xa_resamp_acc = 0;
static int16_t  g_xa_last_l = 0, g_xa_last_r = 0;

/* Output & stats */
static int      g_audio_headless = 1;
static int      g_audio_mute = 0;
static int      g_audio_master_pct = 100;
static int      g_audio_bgm_pct = 100;
static int      g_audio_sfx_pct = 100;

void psx_audio_set_options(int mute, int master_pct, int bgm_pct, int sfx_pct) {
    g_audio_mute = mute ? 1 : 0;
    if (master_pct < 0) master_pct = 0;
    if (master_pct > 200) master_pct = 200;
    if (bgm_pct < 0) bgm_pct = 0;
    if (bgm_pct > 150) bgm_pct = 150;
    if (sfx_pct < 0) sfx_pct = 0;
    if (sfx_pct > 150) sfx_pct = 150;
    g_audio_master_pct = master_pct;
    g_audio_bgm_pct = bgm_pct;
    g_audio_sfx_pct = sfx_pct;
}
#if defined(_WIN32) && !defined(PSX_USE_SDL)
static HWAVEOUT g_hwo = NULL;
static WAVEHDR  g_whdr[WAVEOUT_NUM_BUFS];
static int16_t  g_wbuf[WAVEOUT_NUM_BUFS][AUDIO_FRAME_SAMPS * 2];
static int      g_wbuf_idx = 0;
#elif defined(PSX_USE_SDL)
static SDL_AudioDeviceID g_sdl_adev = 0;
static int16_t  g_wbuf[1][AUDIO_FRAME_SAMPS * 2];
#else
static int16_t  g_wbuf[1][AUDIO_FRAME_SAMPS * 2];
#endif
static FILE    *g_wav_file = NULL;
static uint32_t g_wav_data_bytes = 0;

static uint32_t g_stat_dma4_bytes = 0;
static uint32_t g_stat_fifo_bytes = 0;
static uint32_t g_stat_kon_count  = 0;
static uint32_t g_stat_xa_sectors = 0;
static uint32_t g_stat_nonzero_spu = 0;
static uint32_t g_stat_nonzero_xa  = 0;
#if defined(PSX_USE_SDL)
static uint32_t g_audio_diag_last, g_audio_diag_frames, g_audio_diag_drops, g_audio_diag_deferred;
static uint32_t g_audio_diag_empty, g_audio_diag_min, g_audio_diag_max, g_audio_diag_clip;
static uint32_t g_audio_diag_xa_missing, g_audio_diag_xa_full;
static uint32_t g_audio_diag_kon, g_audio_diag_koff;
#endif

static const int32_t k_adpcm_f0[5] = { 0, 60, 115, 98, 122 };
static const int32_t k_adpcm_f1[5] = { 0,  0, -52, -55, -60 };

static inline int16_t clamp16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

static void spu_decode_block(SpuVoice *v) {
    uint32_t addr = v->cur_addr & (SPU_RAM_SIZE - 1u);
    uint8_t shift_filt = g_spu_ram[addr];
    uint8_t flags = g_spu_ram[(addr + 1u) & (SPU_RAM_SIZE - 1u)];
    int shift = shift_filt & 0x0F;
    int filt  = (shift_filt >> 4) & 0x07;
    if (shift > 12) shift = 9;
    if (filt > 4) filt = 0;

    if (flags & 0x04) {
        v->loop_addr = addr;
    }
    v->block_flags = flags;

    int32_t f0 = k_adpcm_f0[filt];
    int32_t f1 = k_adpcm_f1[filt];
    int32_t s1 = v->old1;
    int32_t s2 = v->old2;

    for (int i = 0; i < 14; i++) {
        uint8_t b = g_spu_ram[(addr + 2u + (uint32_t)i) & (SPU_RAM_SIZE - 1u)];
        for (int n = 0; n < 2; n++) {
            int32_t nib = (n == 0) ? (int32_t)(b & 0x0F) : (int32_t)(b >> 4);
            if (nib & 8) nib -= 16;
            int32_t samp = (nib * 4096) >> shift;
            samp += (s1 * f0 + s2 * f1 + 32) >> 6;
            samp = clamp16(samp);
            v->samples[i * 2 + n] = (int16_t)samp;
            s2 = s1;
            s1 = samp;
        }
    }
    v->old1 = s1;
    v->old2 = s2;
    v->block_loaded = 1;
}

/* SPU ADSR rate encoding: shift is the high five bits of a seven-bit
 * rate and step is the low two bits. Higher shift means a slower rate.
 * Attack/sustain have explicit step bits; decay/release use step zero.
 * The current volume is a 15-bit register, not a host-only float.
 * This runs at the native 44100 Hz rate, including zero-pitch voices. */
static void spu_env_set_phase(SpuVoice *v, SpuEnvPhase phase) {
    v->env_phase = phase;
    v->env_wait = 0;
}

static void spu_env_stop(SpuVoice *v) {
    v->curr_env = 0;
    v->active = 0;
    spu_env_set_phase(v, SPU_ENV_OFF);
}

static void spu_env_tick(SpuVoice *v) {
    unsigned rate;
    int decrease = 0, exponential = 0;
    switch (v->env_phase) {
        case SPU_ENV_ATTACK:
            rate = (v->adsr_lo >> 8) & 0x7Fu;
            if (rate == 0x7Fu) return; /* all-ones rate holds */
            exponential = (v->adsr_lo & 0x8000u) != 0;
            break;
        case SPU_ENV_DECAY: {
            unsigned target = ((v->adsr_lo & 0xFu) + 1u) << 11;
            if (target > 0x7FFFu) target = 0x7FFFu;
            if (v->curr_env <= target) { spu_env_set_phase(v, SPU_ENV_SUSTAIN); return; }
            rate = ((v->adsr_lo >> 4) & 0xFu) << 2;
            if (rate == 0x3Cu) return;
            decrease = exponential = 1;
            break;
        }
        case SPU_ENV_SUSTAIN:
            rate = (v->adsr_hi >> 6) & 0x7Fu;
            if (rate == 0x7Fu) return;
            decrease = (v->adsr_hi & 0x4000u) != 0;
            exponential = (v->adsr_hi & 0x8000u) != 0;
            /* Saturated sustain is silent or constant until guest changes it. */
            if ((decrease && v->curr_env == 0) ||
                (!decrease && v->curr_env == 0x7FFFu)) return;
            break;
        case SPU_ENV_RELEASE:
            rate = (v->adsr_hi & 0x1Fu) << 2;
            decrease = 1;
            exponential = (v->adsr_hi & 0x20u) != 0;
            if (v->curr_env == 0) { spu_env_stop(v); return; }
            if (rate == 0x7Cu) return;
            break;
        default:
            return;
    }
    if (v->env_wait != 0) { --v->env_wait; return; }
    unsigned shift = rate >> 2;
    unsigned shape = rate & 3u;
    uint32_t clocks = 1u << (shift > 11u ? shift - 11u : 0u);
    int32_t magnitude = (decrease ? 8 - (int32_t)shape : 7 - (int32_t)shape)
                        * (int32_t)(1u << (shift < 11u ? 11u - shift : 0u));
    if (exponential) {
        if (decrease) {
            /* Round down in the negative direction, so the final positive
             * envelope level reaches zero instead of sustaining forever. */
            magnitude = (magnitude * v->curr_env + 0x7FFF) >> 15;
        } else if (v->curr_env >= 0x6000u) {
            clocks *= 4u;
        }
    }
    int32_t next = (int32_t)v->curr_env + (decrease ? -magnitude : magnitude);
    if (next < 0) next = 0;
    if (next > 0x7FFF) next = 0x7FFF;
    v->curr_env = (uint16_t)next;
    v->env_wait = clocks - 1u;

    if (v->env_phase == SPU_ENV_ATTACK && next == 0x7FFF) {
        spu_env_set_phase(v, SPU_ENV_DECAY);
    } else if (v->env_phase == SPU_ENV_DECAY) {
        unsigned target = ((v->adsr_lo & 0xFu) + 1u) << 11;
        if (target > 0x7FFFu) target = 0x7FFFu;
        if ((unsigned)next <= target) spu_env_set_phase(v, SPU_ENV_SUSTAIN);
    } else if (v->env_phase == SPU_ENV_RELEASE && next == 0) {
        spu_env_stop(v);
    }
}

static void spu_key_on(uint32_t mask) {
#if defined(PSX_USE_SDL)
    g_audio_diag_kon |= mask;
#endif
    for (int i = 0; i < SPU_NUM_VOICES; i++) {
        if (mask & (1u << i)) {
            SpuVoice *v = &g_voices[i];
            v->cur_addr = ((uint32_t)v->start_addr << 3) & (SPU_RAM_SIZE - 1u);
            v->loop_addr = ((uint32_t)v->repeat_addr << 3) & (SPU_RAM_SIZE - 1u);
            v->frac = 0;
            v->old1 = 0;
            v->old2 = 0;
            v->block_loaded = 0;
            v->block_flags = 0;
            v->active = 1;
            v->curr_env = 0;
            spu_env_set_phase(v, SPU_ENV_ATTACK);
            g_endx &= ~(1u << i);
            g_stat_kon_count++;
        }
    }
}

static void spu_key_off(uint32_t mask) {
#if defined(PSX_USE_SDL)
    g_audio_diag_koff |= mask;
#endif
    for (int i = 0; i < SPU_NUM_VOICES; i++) {
        if (mask & (1u << i)) {
            SpuVoice *v = &g_voices[i];
            if (v->active && v->env_phase != SPU_ENV_RELEASE)
                spu_env_set_phase(v, SPU_ENV_RELEASE);
        }
    }
}

uint16_t psx_spu_r16(uint32_t p) {
    uint32_t off = (p - 0x1F801C00u) >> 1;
    if (off >= 256u) return 0;
    if (p == 0x1F801DAEu) return (uint16_t)(g_spu_cnt & 0x3Fu); /* SPUSTAT ready */
    if (p == 0x1F801DAAu) return g_spu_cnt;
    if (p == 0x1F801D9Cu) return (uint16_t)(g_endx & 0xFFFFu);
    if (p == 0x1F801D9Eu) return (uint16_t)(g_endx >> 16);
    if (p < 0x1F801D80u) {
        int vi = (int)((p - 0x1F801C00u) >> 4);
        uint32_t r = (p - 0x1F801C00u) & 0x0Fu;
        if (vi < SPU_NUM_VOICES && r == 0x0Cu) {
            return g_voices[vi].curr_env;
        }
    }
    return g_spu_regs[off];
}

void psx_spu_w16(uint32_t p, uint16_t val) {
    uint32_t off = (p - 0x1F801C00u) >> 1;
    if (off >= 256u) return;
    g_spu_regs[off] = val;

    if (p < 0x1F801D80u) {
        int vi = (int)((p - 0x1F801C00u) >> 4);
        uint32_t r = (p - 0x1F801C00u) & 0x0Fu;
        if (vi < SPU_NUM_VOICES) {
            SpuVoice *v = &g_voices[vi];
            switch (r) {
                case 0x00: v->vol_l       = (int16_t)val; break;
                case 0x02: v->vol_r       = (int16_t)val; break;
                case 0x04: v->pitch       = val; break;
                case 0x06: v->start_addr  = val; break;
                case 0x08: v->adsr_lo     = val; v->env_wait = 0; break;
                case 0x0A: v->adsr_hi     = val; v->env_wait = 0; break;
                case 0x0C: v->curr_env    = val & 0x7FFFu; break;
                case 0x0E: v->repeat_addr = val; v->loop_addr = ((uint32_t)val << 3) & (SPU_RAM_SIZE - 1u); break;
            }
        }
        return;
    }

    switch (p) {
        case 0x1F801D80u: g_main_vol_l = (int16_t)val; break;
        case 0x1F801D82u: g_main_vol_r = (int16_t)val; break;
        case 0x1F801D88u: spu_key_on((uint32_t)val); break;
        case 0x1F801D8Au: spu_key_on(((uint32_t)val & 0xFFu) << 16); break;
        case 0x1F801D8Cu: spu_key_off((uint32_t)val); break;
        case 0x1F801D8Eu: spu_key_off(((uint32_t)val & 0xFFu) << 16); break;
        case 0x1F801DA6u: g_spu_tx_addr = ((uint32_t)val << 3) & (SPU_RAM_SIZE - 1u); break;
        case 0x1F801DA8u:
            g_spu_ram[g_spu_tx_addr & (SPU_RAM_SIZE - 1u)] = (uint8_t)(val & 0xFFu);
            g_spu_ram[(g_spu_tx_addr + 1u) & (SPU_RAM_SIZE - 1u)] = (uint8_t)(val >> 8);
            g_spu_tx_addr = (g_spu_tx_addr + 2u) & (SPU_RAM_SIZE - 1u);
            g_stat_fifo_bytes += 2u;
            break;
        case 0x1F801DAAu: g_spu_cnt = val; break;
        case 0x1F801DB0u: g_cd_vol_l = (int16_t)val; break;
        case 0x1F801DB2u: g_cd_vol_r = (int16_t)val; break;
    }
}

void psx_spu_dma4_w32(PsxCpu *cpu, uint32_t p, uint32_t val) {
    if (p == 0x1F8010C0u) { g_dma4_madr = val; return; }
    if (p == 0x1F8010C4u) { g_dma4_bcr  = val; return; }
    if (p == 0x1F8010C8u) {
        if ((val & 0x01000000u) == 0) return; /* Not started */
        uint32_t bs = g_dma4_bcr & 0xFFFFu;
        uint32_t ba = (g_dma4_bcr >> 16) & 0xFFFFu;
        if (ba == 0) ba = 1;
        uint32_t bytes = bs * ba * 4u;
        if (bytes > SPU_RAM_SIZE) bytes = SPU_RAM_SIZE;
        uint32_t ram_addr = g_dma4_madr & PSX_RAM_MASK;
        int to_spu = (val & 1u) != 0;
        if (to_spu) {
            for (uint32_t i = 0; i < bytes; i++) {
                g_spu_ram[g_spu_tx_addr & (SPU_RAM_SIZE - 1u)] = cpu->ram[(ram_addr + i) & PSX_RAM_MASK];
                g_spu_tx_addr = (g_spu_tx_addr + 1u) & (SPU_RAM_SIZE - 1u);
            }
            g_stat_dma4_bytes += bytes;
        } else {
            for (uint32_t i = 0; i < bytes; i++) {
                cpu->ram[(ram_addr + i) & PSX_RAM_MASK] = g_spu_ram[g_spu_tx_addr & (SPU_RAM_SIZE - 1u)];
                g_spu_tx_addr = (g_spu_tx_addr + 1u) & (SPU_RAM_SIZE - 1u);
            }
        }
    }
}

/* ---- CD-XA ADPCM Streaming Decoder ---- */

void psx_audio_set_iso(FILE *iso_file) { g_xa_iso = iso_file; }
void psx_xa_set_mode(uint8_t mode) { g_cd_mode = mode; }
int  psx_xa_is_mode_enabled(void) { return (g_cd_mode & 0x40u) != 0; }

void psx_xa_set_filter(uint8_t file, uint8_t chan) {
    g_xa_file = file;
    g_xa_chan = chan;
}

void psx_xa_start(uint32_t start_lba) {
    g_xa_lba = start_lba;
    g_xa_playing = 1;
    g_xa_rpos = g_xa_wpos = 0;
    memset(g_xa_prev, 0, sizeof(g_xa_prev));
    g_xa_resamp_acc = 0;
    printf("[PSX-XA] Start stream LBA=%u (mode=0x%02X file=%u ch=%u)\n",
           start_lba, g_cd_mode, g_xa_file, g_xa_chan);
    fflush(stdout);
}

void psx_xa_stop(void) {
    g_xa_playing = 0;
}

uint32_t psx_xa_get_lba(void) {
    return g_xa_lba;
}

static void xa_push_sample(int16_t l, int16_t r) {
    uint32_t next = (g_xa_wpos + 1u) & (XA_RING_CAP - 1u);
    if (next == g_xa_rpos) {
#if defined(PSX_USE_SDL)
        g_audio_diag_xa_full++;
#endif
        return;
    }
    g_xa_ring[g_xa_wpos * 2 + 0] = l;
    g_xa_ring[g_xa_wpos * 2 + 1] = r;
    g_xa_wpos = next;
}

static uint32_t xa_ring_avail(void) {
    return (g_xa_wpos - g_xa_rpos) & (XA_RING_CAP - 1u);
}

static void xa_decode_sector(const uint8_t *sec2352) {
    uint8_t coding = sec2352[19];
    int stereo = (coding & 0x01) != 0;
    int rate   = (coding & 0x04) ? 18900 : 37800;
    int bits8  = (coding & 0x10) != 0;
    g_xa_src_rate = (uint32_t)rate;
    if (bits8) return; /* Soul Blade XA uses 4-bit ADPCM */

    const uint8_t *data = sec2352 + 24;
    for (int sg = 0; sg < 18; sg++) {
        const uint8_t *grp = data + sg * 128;
        int16_t block[8][28];
        for (int blk = 0; blk < 8; blk++) {
            uint8_t param = grp[4 + blk];
            int shift = 12 - (param & 0x0F);
            if (shift < 0) shift = 0;
            int filt = (param >> 4) & 0x03;
            int ch = stereo ? (blk & 1) : 0;
            int32_t f0 = k_adpcm_f0[filt];
            int32_t f1 = k_adpcm_f1[filt];
            int32_t s1 = g_xa_prev[ch][0];
            int32_t s2 = g_xa_prev[ch][1];

            for (int i = 0; i < 28; i++) {
                uint8_t b = grp[16 + i * 4 + (blk >> 1)];
                int32_t nib = (blk & 1) ? (int32_t)(b >> 4) : (int32_t)(b & 0x0F);
                if (nib & 8) nib -= 16;
                int32_t samp = (nib * (1 << shift)) + ((s1 * f0 + s2 * f1 + 32) >> 6);
                samp = clamp16(samp);
                block[blk][i] = (int16_t)samp;
                s2 = s1;
                s1 = samp;
            }
            g_xa_prev[ch][0] = s1;
            g_xa_prev[ch][1] = s2;
        }
        if (stereo) {
            for (int p = 0; p < 4; p++) {
                for (int i = 0; i < 28; i++) {
                    xa_push_sample(block[p * 2][i], block[p * 2 + 1][i]);
                }
            }
        } else {
            for (int p = 0; p < 8; p++) {
                for (int i = 0; i < 28; i++) {
                    xa_push_sample(block[p][i], block[p][i]);
                }
            }
        }
    }
    g_stat_xa_sectors++;
}

void psx_xa_feed_raw_sector(const uint8_t *raw2352) {
    if (!raw2352) return;
    uint8_t fnum = raw2352[16], cnum = raw2352[17], sm = raw2352[18];
    if ((sm & 0x04u) == 0u) return;
    if ((g_cd_mode & 0x08u) != 0u && (fnum != g_xa_file || cnum != g_xa_chan)) return;
    xa_decode_sector(raw2352);
}

static void xa_refill(void) {
    if (!g_xa_playing || !g_xa_iso) return;
    int scanned = 0;
    uint8_t raw[2352];
    while (xa_ring_avail() < 2048u && scanned < 32) {
        if (fseek(g_xa_iso, (long)((uint64_t)g_xa_lba * 2352u), SEEK_SET) != 0 ||
            fread(raw, 1, 2352, g_xa_iso) != 2352) {
            g_xa_playing = 0;
            break;
        }
        g_xa_lba++;
        scanned++;
        uint8_t fnum = raw[16], cnum = raw[17], sm = raw[18];
        int match = ((sm & 0x64u) == 0x64u);
        if (match && (g_cd_mode & 0x08u)) {
            if (fnum != g_xa_file || cnum != g_xa_chan) match = 0;
        }
        if (match) {
            xa_decode_sector(raw);
        }
        if (sm & 0x80u) { /* EOF */
            g_xa_playing = 0;
            break;
        }
    }
}

/* ---- Mix + WAV / waveOut ---- */

static void write_wav_header(FILE *f, uint32_t data_bytes) {
    uint32_t riff_sz = 36u + data_bytes;
    uint32_t fmt_sz = 16u;
    uint16_t audio_fmt = 1u, channels = 2u, block_align = 4u, bps = 16u;
    uint32_t rate = AUDIO_SAMPLE_RATE, byte_rate = AUDIO_SAMPLE_RATE * 4u;
    fseek(f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, f); fwrite(&riff_sz, 4, 1, f); fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f); fwrite(&fmt_sz, 4, 1, f); fwrite(&audio_fmt, 2, 1, f);
    fwrite(&channels, 2, 1, f); fwrite(&rate, 4, 1, f); fwrite(&byte_rate, 4, 1, f);
    fwrite(&block_align, 2, 1, f); fwrite(&bps, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&data_bytes, 4, 1, f);
}

void psx_audio_init(int headless, const char *wav_path) {
    memset(g_spu_ram, 0, sizeof(g_spu_ram));
    memset(g_voices, 0, sizeof(g_voices));
    memset(g_spu_regs, 0, sizeof(g_spu_regs));
    g_spu_tx_addr = 0;
    g_spu_cnt = 0;
    g_main_vol_l = g_main_vol_r = 0x3FFF;
    g_cd_vol_l   = g_cd_vol_r   = 0x3FFF;
    g_endx = 0;
    g_xa_playing = 0;
    g_audio_headless = headless;

    if (wav_path && wav_path[0]) {
        g_wav_file = fopen(wav_path, "wb");
        if (g_wav_file) {
            g_wav_data_bytes = 0;
            write_wav_header(g_wav_file, 0);
        }
    }
    if (!headless) {
#if defined(_WIN32) && !defined(PSX_USE_SDL)
        WAVEFORMATEX wfx = {0};
        wfx.wFormatTag      = WAVE_FORMAT_PCM;
        wfx.nChannels       = 2;
        wfx.nSamplesPerSec  = AUDIO_SAMPLE_RATE;
        wfx.wBitsPerSample  = 16;
        wfx.nBlockAlign     = 4;
        wfx.nAvgBytesPerSec = AUDIO_SAMPLE_RATE * 4;
        if (waveOutOpen(&g_hwo, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR) {
            memset(g_whdr, 0, sizeof(g_whdr));
            memset(g_wbuf, 0, sizeof(g_wbuf));
            for (int i = 0; i < WAVEOUT_NUM_BUFS; i++) {
                g_whdr[i].lpData = (LPSTR)g_wbuf[i];
                g_whdr[i].dwBufferLength = sizeof(g_wbuf[i]);
                waveOutPrepareHeader(g_hwo, &g_whdr[i], sizeof(WAVEHDR));
                g_whdr[i].dwFlags |= WHDR_DONE;
            }
            printf("[PSX-AUDIO] Win32 waveOut opened (44100 Hz 16-bit stereo)\n");
            fflush(stdout);
        } else {
            g_hwo = NULL;
        }
#elif defined(PSX_USE_SDL)
        SDL_AudioSpec want, have;
        memset(&want, 0, sizeof(want));
        want.freq = AUDIO_SAMPLE_RATE;
        want.format = AUDIO_S16SYS;
        want.channels = 2;
        want.samples = 1024;
        if (SDL_WasInit(SDL_INIT_AUDIO) == 0) SDL_InitSubSystem(SDL_INIT_AUDIO);
        g_sdl_adev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
        if (g_sdl_adev != 0) {
            g_audio_diag_last = SDL_GetTicks();
            g_audio_diag_frames = g_audio_diag_drops = g_audio_diag_deferred = g_audio_diag_empty = 0;
            g_audio_diag_clip = g_audio_diag_xa_missing = g_audio_diag_xa_full = 0;
            g_audio_diag_kon = g_audio_diag_koff = 0;
            g_audio_diag_min = UINT32_MAX; g_audio_diag_max = 0;
            SDL_PauseAudioDevice(g_sdl_adev, 0);
            printf("[PSX-AUDIO] SDL2 audio opened (%d Hz %d-ch)\n", have.freq, have.channels);
            fflush(stdout);
        }
#endif
    }
}

void psx_audio_shutdown(void) {
    if (g_wav_file) {
        write_wav_header(g_wav_file, g_wav_data_bytes);
        fclose(g_wav_file);
        g_wav_file = NULL;
    }
#if defined(_WIN32) && !defined(PSX_USE_SDL)
    if (g_hwo) {
        waveOutReset(g_hwo);
        for (int i = 0; i < WAVEOUT_NUM_BUFS; i++) {
            waveOutUnprepareHeader(g_hwo, &g_whdr[i], sizeof(WAVEHDR));
        }
        waveOutClose(g_hwo);
        g_hwo = NULL;
    }
#elif defined(PSX_USE_SDL)
    if (g_sdl_adev != 0) {
        SDL_CloseAudioDevice(g_sdl_adev);
        g_sdl_adev = 0;
    }
#endif
    printf("[PSX-AUDIO] Stats: DMA4=%u B, FIFO=%u B, KON=%u, XA_secs=%u, nonZero(SPU=%u, XA=%u)\n",
           g_stat_dma4_bytes, g_stat_fifo_bytes, g_stat_kon_count,
           g_stat_xa_sectors, g_stat_nonzero_spu, g_stat_nonzero_xa);
    fflush(stdout);
}

#if defined(PSX_USE_SDL)
/* Drain rate belongs to the host audio device, not the VSync/CD caller.
 * Refuse extra producer requests BEFORE advancing SPU or XA playback.
 * WAV/headless runs preserve their deterministic emulation time. */
static int audio_queue_full(uint32_t bytes) {
    return bytes >= (AUDIO_SAMPLE_RATE * 4u) / 10u;
}
static void audio_diag_report(void) {
    uint32_t now = SDL_GetTicks(), elapsed = now - g_audio_diag_last;
    if (elapsed < 2000u) return;
#ifdef __ANDROID__
    SDL_Log("[KH-PSX-AUDIO] ms=%u frames=%u deferred=%u queue_min_bytes=%u queue_max_bytes=%u empty=%u drops=%u clip=%u xa_under=%u xa_over=%u xa_ring=%u mode=%02x xa_sectors_total=%u spu_nonzero_total=%u xa_nonzero_total=%u\n",
           elapsed, g_audio_diag_frames, g_audio_diag_deferred, g_audio_diag_min, g_audio_diag_max,
           g_audio_diag_empty, g_audio_diag_drops, g_audio_diag_clip, g_audio_diag_xa_missing,
           g_audio_diag_xa_full, xa_ring_avail(), g_cd_mode, g_stat_xa_sectors, g_stat_nonzero_spu,
           g_stat_nonzero_xa);
#else
    printf("[KH-PSX-AUDIO] ms=%u frames=%u deferred=%u queue_min_bytes=%u queue_max_bytes=%u empty=%u drops=%u clip=%u xa_under=%u xa_over=%u xa_ring=%u mode=%02x xa_sectors_total=%u spu_nonzero_total=%u xa_nonzero_total=%u\n",
           elapsed, g_audio_diag_frames, g_audio_diag_deferred, g_audio_diag_min, g_audio_diag_max,
           g_audio_diag_empty, g_audio_diag_drops, g_audio_diag_clip, g_audio_diag_xa_missing,
           g_audio_diag_xa_full, xa_ring_avail(), g_cd_mode, g_stat_xa_sectors, g_stat_nonzero_spu,
           g_stat_nonzero_xa);
    fflush(stdout);
#endif
    uint32_t active = 0, release = 0, sustain = 0, loop = 0, silent = 0;
    for (int i = 0; i < SPU_NUM_VOICES; ++i) {
        const SpuVoice *v = &g_voices[i];
        if (!v->active) continue;
        uint32_t bit = 1u << i;
        active |= bit;
        if (v->env_phase == SPU_ENV_RELEASE) release |= bit;
        if (v->env_phase == SPU_ENV_SUSTAIN) sustain |= bit;
        if (v->block_flags & 2) loop |= bit;
        if (!v->curr_env || (!v->vol_l && !v->vol_r)) silent |= bit;
    }
#ifdef __ANDROID__
    SDL_Log("[KH-PSX-AUDIO] voices kon=%06x koff=%06x active=%06x release=%06x sustain=%06x loop=%06x silent=%06x",
            g_audio_diag_kon, g_audio_diag_koff, active, release, sustain, loop, silent);
#else
    printf("[KH-PSX-AUDIO] voices kon=%06x koff=%06x active=%06x release=%06x sustain=%06x loop=%06x silent=%06x\n",
           g_audio_diag_kon, g_audio_diag_koff, active, release, sustain, loop, silent);
    fflush(stdout);
#endif
    g_audio_diag_kon = g_audio_diag_koff = 0;
    g_audio_diag_last=now;
    g_audio_diag_frames=g_audio_diag_drops=g_audio_diag_deferred=g_audio_diag_empty=0;
    g_audio_diag_clip=g_audio_diag_xa_missing=g_audio_diag_xa_full=0;
    g_audio_diag_min=UINT32_MAX; g_audio_diag_max=0;
}
#endif

void psx_audio_step_frame(void) {
#if defined(PSX_USE_SDL)
    if (g_sdl_adev != 0) {
        uint32_t q = SDL_GetQueuedAudioSize(g_sdl_adev);
        if (q == 0) ++g_audio_diag_empty;
        if (q < g_audio_diag_min) g_audio_diag_min=q;
        if (q > g_audio_diag_max) g_audio_diag_max=q;
        if (!g_wav_file && audio_queue_full(q)) {
            ++g_audio_diag_deferred;
            audio_diag_report();
            return;
        }
    }
#endif
    xa_refill();

#if defined(_WIN32) && !defined(PSX_USE_SDL)
    int16_t *out = g_wbuf[g_wbuf_idx];
    if (g_hwo && !(g_whdr[g_wbuf_idx].dwFlags & WHDR_DONE)) {
        int16_t scratch[AUDIO_FRAME_SAMPS * 2];
        out = scratch;
    }
#else
    int16_t *out = g_wbuf[0];
#endif

    int32_t c352_buf[AUDIO_FRAME_SAMPS * 2];
    memset(c352_buf, 0, sizeof(c352_buf));
    psx_c352_mix_add(c352_buf, AUDIO_FRAME_SAMPS);

    int32_t mvl = (g_main_vol_l & 0x8000) ? 0x3FFF : (int32_t)(int16_t)(g_main_vol_l << 1);
    int32_t mvr = (g_main_vol_r & 0x8000) ? 0x3FFF : (int32_t)(int16_t)(g_main_vol_r << 1);

    for (int s = 0; s < AUDIO_FRAME_SAMPS; s++) {
        int32_t mix_l = 0, mix_r = 0;

        /* Mix 24 SPU voices */
        for (int vi = 0; vi < SPU_NUM_VOICES; vi++) {
            SpuVoice *v = &g_voices[vi];
            if (!v->active) continue;
            if (!v->block_loaded) spu_decode_block(v);

            uint32_t idx = v->frac >> 12;
            int32_t samp = v->samples[idx < 28u ? idx : 27u];
            spu_env_tick(v);
            if (!v->active) continue;
            int32_t scaled = (samp * (int32_t)v->curr_env) >> 15;
            int32_t vl = (v->vol_l & 0x8000) ? 0x3FFF : (int32_t)(int16_t)(v->vol_l << 1);
            int32_t vr = (v->vol_r & 0x8000) ? 0x3FFF : (int32_t)(int16_t)(v->vol_r << 1);
            mix_l += (scaled * vl) >> 16;
            mix_r += (scaled * vr) >> 16;

            /* Pitch zero holds the current sample; it does not mean unity pitch. */
            uint32_t step = v->pitch;
            if (step > 0x4000u) step = 0x4000u;
            v->frac += step;
            while (v->frac >= (28u << 12)) {
                v->frac -= (28u << 12);
                v->block_loaded = 0;
                if (v->block_flags & 0x01) { /* Loop end */
                    g_endx |= (1u << vi);
                    if (v->block_flags & 0x02) {
                        v->cur_addr = v->loop_addr;
                    } else {
                        spu_env_stop(v);
                        break;
                    }
                } else {
                    v->cur_addr = (v->cur_addr + 16u) & (SPU_RAM_SIZE - 1u);
                }
            }
        }
        if (mix_l != 0 || mix_r != 0) g_stat_nonzero_spu++;

        /* Mix CD-XA resampled to 44100 Hz */
        int32_t xa_l = 0, xa_r = 0;
        if (g_xa_playing || xa_ring_avail() > 0) {
            g_xa_resamp_acc += g_xa_src_rate;
            while (g_xa_resamp_acc >= AUDIO_SAMPLE_RATE) {
                g_xa_resamp_acc -= AUDIO_SAMPLE_RATE;
                if (g_xa_rpos != g_xa_wpos) {
                    g_xa_last_l = g_xa_ring[g_xa_rpos * 2 + 0];
                    g_xa_last_r = g_xa_ring[g_xa_rpos * 2 + 1];
                    g_xa_rpos = (g_xa_rpos + 1u) & (XA_RING_CAP - 1u);
                } else {
                    g_xa_last_l = g_xa_last_r = 0;
#if defined(PSX_USE_SDL)
                    g_audio_diag_xa_missing++;
#endif
                }
            }
            xa_l = ((int32_t)g_xa_last_l * g_cd_vol_l) >> 15;
            xa_r = ((int32_t)g_xa_last_r * g_cd_vol_r) >> 15;
            if (xa_l != 0 || xa_r != 0) g_stat_nonzero_xa++;
        }

        /* -3 dB master headroom (3/4) to prevent SPU+XA+C352 clipping, plus user volume/mute options */
        int32_t spu_l = (int32_t)(((int64_t)mix_l * mvl) >> 15) + c352_buf[s * 2 + 0];
        int32_t spu_r = (int32_t)(((int64_t)mix_r * mvr) >> 15) + c352_buf[s * 2 + 1];
        if (g_audio_sfx_pct != 100) {
            spu_l = (spu_l * g_audio_sfx_pct) / 100;
            spu_r = (spu_r * g_audio_sfx_pct) / 100;
        }
        if (g_audio_bgm_pct != 100) {
            xa_l = (xa_l * g_audio_bgm_pct) / 100;
            xa_r = (xa_r * g_audio_bgm_pct) / 100;
        }
        int32_t fl = ((spu_l + xa_l) * 3) >> 2;
        int32_t fr = ((spu_r + xa_r) * 3) >> 2;
        if (g_audio_mute) {
            fl = 0;
            fr = 0;
        } else if (g_audio_master_pct != 100) {
            fl = (fl * g_audio_master_pct) / 100;
            fr = (fr * g_audio_master_pct) / 100;
        }
        #if defined(PSX_USE_SDL)
        if (fl > 32767 || fl < -32768 || fr > 32767 || fr < -32768) g_audio_diag_clip++;
#endif
        out[s * 2 + 0] = clamp16(fl);
        out[s * 2 + 1] = clamp16(fr);
    }

    if (g_wav_file) {
        fwrite(out, 1, AUDIO_FRAME_SAMPS * 4, g_wav_file);
        g_wav_data_bytes += AUDIO_FRAME_SAMPS * 4;
    }
#if defined(_WIN32) && !defined(PSX_USE_SDL)
    if (g_hwo && out == g_wbuf[g_wbuf_idx]) {
        g_whdr[g_wbuf_idx].dwFlags &= ~WHDR_DONE;
        waveOutWrite(g_hwo, &g_whdr[g_wbuf_idx], sizeof(WAVEHDR));
        g_wbuf_idx = (g_wbuf_idx + 1) % WAVEOUT_NUM_BUFS;
    }
#elif defined(PSX_USE_SDL)
    if (g_sdl_adev != 0) {
        if (audio_queue_full(SDL_GetQueuedAudioSize(g_sdl_adev)) ||
            SDL_QueueAudio(g_sdl_adev, out, AUDIO_FRAME_SAMPS * 4) != 0) ++g_audio_diag_drops;
        ++g_audio_diag_frames;
        audio_diag_report();
    }
#endif
}
