#include "kh_game_folder.h"
#include "psx_c352.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Original clean-room 32-voice Namco C352 synthesizer (Killers' Heaven, 2026). */

typedef struct C352Voice {
    uint16_t vol_f;
    uint16_t vol_r;
    uint16_t freq;
    uint16_t flags;
    uint16_t wave_bank;
    uint16_t wave_start;
    uint16_t wave_end;
    uint16_t wave_loop;

    /* Internal playback state */
    uint32_t pos;       /* Current byte offset in wave ROM */
    uint32_t counter;   /* 16-bit fractional phase accumulator */
    uint32_t step_acc;  /* Host->chip sample-rate accumulator (16.16 fixed) */
    int16_t  sample;    /* Current decoded 16-bit sample */
    int16_t  last_samp; /* Previous sample for basic interpolation */
    int      reverse;   /* 1 when stepping backwards */
} C352Voice;

static C352Voice      g_voices[C352_VOICES];
static int16_t        g_mulaw_lut[256];
static const uint8_t *g_wave_rom = NULL;
static uint8_t       *g_wave_owned = NULL;
static size_t         g_wave_size = 0;
static uint32_t       g_sample_rate = 44100u;
static uint32_t       g_chip_rate = 44100u;
static uint32_t       g_step_ratio_q16 = 65536u;
static uint16_t       g_regs_misc[0x300];
static uint32_t       g_lfsr = 0x55AAu;
static int            g_inited = 0;

static void build_mulaw_lut(void) {
    /* Namco C352 8-bit sign-magnitude piecewise mu-law expansion. */
    for (int i = 0; i < 256; i++) {
        int sign = (i & 0x80) ? -1 : 1;
        int mag = i & 0x7F;
        int val;
        if (mag == 0) {
            val = 0;
        } else {
            int exp = (mag >> 4) & 0x07;
            int mant = mag & 0x0F;
            val = ((mant << 1) + 33) << exp;
            val -= 33;
            val <<= 2;
            if (val > 32767) val = 32767;
        }
        g_mulaw_lut[i] = (int16_t)(sign * val);
    }
}

static uint32_t next_lfsr(void) {
    uint32_t bit = ((g_lfsr >> 0) ^ (g_lfsr >> 1)) & 1u;
    g_lfsr = (g_lfsr >> 1) | (bit << 14);
    return g_lfsr;
}

static uint8_t read_wave_byte(uint32_t addr) {
    if (!g_wave_rom || g_wave_size == 0u) return 0u;
    return g_wave_rom[addr % g_wave_size];
}

static void key_on_voice(C352Voice *v) {
    uint32_t bank = ((uint32_t)v->wave_bank) << 16;
    v->pos = bank | (uint32_t)v->wave_start;
    v->counter = 0xFFFFu;
    v->step_acc = 0u;
    v->sample = 0;
    v->last_samp = 0;
    v->reverse = (v->flags & C352_FLG_LDIR) ? 1 : 0;
    v->flags |= C352_FLG_BUSY;
    v->flags &= (uint16_t)~(C352_FLG_KEYON | C352_FLG_KEYOFF | C352_FLG_LOOPHIST);
}

static void key_off_voice(C352Voice *v) {
    v->flags &= (uint16_t)~(C352_FLG_BUSY | C352_FLG_KEYON | C352_FLG_KEYOFF);
    v->sample = 0;
    v->last_samp = 0;
}

static void latch_key_events(void) {
    for (int i = 0; i < C352_VOICES; i++) {
        C352Voice *v = &g_voices[i];
        if (v->flags & C352_FLG_KEYOFF) {
            key_off_voice(v);
        } else if (v->flags & C352_FLG_KEYON) {
            key_on_voice(v);
        }
    }
}

static void advance_voice_tick(C352Voice *v) {
    if (!(v->flags & C352_FLG_BUSY)) return;

    uint32_t prev = v->counter;
    v->counter = (v->counter + (uint32_t)v->freq) & 0xFFFFu;
    if (v->counter >= prev && v->freq != 0u) return;
    if (v->freq == 0u) return;

    v->last_samp = v->sample;

    if (v->flags & C352_FLG_NOISE) {
        uint32_t n = next_lfsr();
        v->sample = (int16_t)((int32_t)(n & 0x7FFFu) - 16384);
        return;
    }

    uint32_t bank = ((uint32_t)v->wave_bank) << 16;
    uint32_t end   = bank | (uint32_t)v->wave_end;
    uint32_t loop  = bank | (uint32_t)v->wave_loop;

    uint8_t b = read_wave_byte(v->pos);
    if (v->flags & C352_FLG_MULAW) {
        v->sample = g_mulaw_lut[b];
    } else {
        v->sample = (int16_t)((int32_t)(int8_t)b << 8);
    }

    if (!v->reverse) {
        if ((v->pos & 0xFFFFu) == v->wave_end) {
            if (v->flags & C352_FLG_REVLOOP) {
                v->reverse = 1;
                v->flags |= C352_FLG_LOOPHIST;
                if (v->pos > loop) v->pos--;
            } else if (v->flags & C352_FLG_LOOP) {
                v->pos = loop;
                v->flags |= C352_FLG_LOOPHIST;
            } else {
                v->flags &= (uint16_t)~C352_FLG_BUSY;
                v->sample = 0;
            }
        } else {
            v->pos++;
        }
    } else {
        if ((v->pos & 0xFFFFu) == v->wave_start || (v->pos & 0xFFFFu) == v->wave_loop) {
            if (v->flags & C352_FLG_REVLOOP) {
                v->reverse = 0;
                v->flags |= C352_FLG_LOOPHIST;
                v->pos++;
            } else if (v->flags & C352_FLG_LOOP) {
                v->pos = end;
                v->flags |= C352_FLG_LOOPHIST;
            } else {
                v->flags &= (uint16_t)~C352_FLG_BUSY;
                v->sample = 0;
            }
        } else {
            v->pos--;
        }
    }
}

void psx_c352_init(uint32_t sample_rate_hz, uint32_t chip_clock_hz, uint32_t divider) {
    memset(g_voices, 0, sizeof(g_voices));
    memset(g_regs_misc, 0, sizeof(g_regs_misc));
    build_mulaw_lut();
    g_sample_rate = sample_rate_hz ? sample_rate_hz : 44100u;
    if (chip_clock_hz == 0u || divider == 0u) {
        g_chip_rate = g_sample_rate;
    } else {
        g_chip_rate = chip_clock_hz / divider;
        if (g_chip_rate == 0u) g_chip_rate = g_sample_rate;
    }
    uint64_t ratio = ((uint64_t)g_chip_rate << 16) / (uint64_t)g_sample_rate;
    if (ratio == 0u) ratio = 65536u;
    if (ratio > (8u << 16)) ratio = (8u << 16);
    g_step_ratio_q16 = (uint32_t)ratio;
    g_lfsr = 0x55AAu;
    g_inited = 1;
}

int psx_c352_load_wave_rom(const char *path) {
    if (!path || !path[0]) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long sz = ftell(f);
    if (sz <= 0 || sz > 32 * 1024 * 1024L) { fclose(f); return -1; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return -1; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return -1; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return -1;
    }
    fclose(f);
    if (g_wave_owned) {
        free(g_wave_owned);
        g_wave_owned = NULL;
    }
    g_wave_owned = buf;
    g_wave_rom = buf;
    g_wave_size = (size_t)sz;
    return 0;
}

void psx_c352_set_wave_rom(const uint8_t *data, size_t size) {
    if (g_wave_owned) {
        free(g_wave_owned);
        g_wave_owned = NULL;
    }
    g_wave_rom = data;
    g_wave_size = data ? size : 0u;
}

uint16_t psx_c352_r16(uint32_t reg_index) {
    if (reg_index < C352_VOICES * 8u) {
        const C352Voice *v = &g_voices[reg_index >> 3];
        switch (reg_index & 7u) {
            case 0: return v->vol_f;
            case 1: return v->vol_r;
            case 2: return v->freq;
            case 3: return v->flags;
            case 4: return v->wave_bank;
            case 5: return v->wave_start;
            case 6: return v->wave_end;
            case 7: return v->wave_loop;
        }
    }
    if (reg_index < 0x300u) return g_regs_misc[reg_index];
    return 0u;
}

void psx_c352_w16(uint32_t reg_index, uint16_t val) {
    if (reg_index < C352_VOICES * 8u) {
        C352Voice *v = &g_voices[reg_index >> 3];
        switch (reg_index & 7u) {
            case 0: v->vol_f = val; break;
            case 1: v->vol_r = val; break;
            case 2: v->freq = val; break;
            case 3: v->flags = (uint16_t)((v->flags & C352_FLG_BUSY) | (val & ~C352_FLG_BUSY)); break;
            case 4: v->wave_bank = val; break;
            case 5: v->wave_start = val; break;
            case 6: v->wave_end = val; break;
            case 7: v->wave_loop = val; break;
        }
        return;
    }
    if (reg_index < 0x300u) {
        g_regs_misc[reg_index] = val;
        if (reg_index == 0x202u) {
            latch_key_events();
        }
    }
}

void psx_c352_mix_add(int32_t *accum_lr, int frames) {
    if (!g_inited || !accum_lr || frames <= 0 || !g_wave_rom || g_wave_size == 0u) return;

    for (int f = 0; f < frames; f++) {
        int32_t mix_l = 0;
        int32_t mix_r = 0;

        for (int i = 0; i < C352_VOICES; i++) {
            C352Voice *v = &g_voices[i];
            if (!(v->flags & C352_FLG_BUSY)) continue;

            v->step_acc += g_step_ratio_q16;
            while (v->step_acc >= 65536u) {
                v->step_acc -= 65536u;
                advance_voice_tick(v);
                if (!(v->flags & C352_FLG_BUSY)) break;
            }
            if (!(v->flags & C352_FLG_BUSY)) continue;

            int32_t s = (int32_t)v->sample;
            int32_t vl = (int32_t)((v->vol_f >> 8) & 0xFFu);
            int32_t vr = (int32_t)(v->vol_f & 0xFFu);
            int32_t sl = (s * vl) >> 9;
            int32_t sr = (s * vr) >> 9;
            if (v->flags & C352_FLG_PHASEFL) sl = -sl;
            if (v->flags & C352_FLG_PHASEFR) sr = -sr;
            mix_l += sl;
            mix_r += sr;
        }

        accum_lr[f * 2 + 0] += mix_l;
        accum_lr[f * 2 + 1] += mix_r;
    }
}

void psx_c352_shutdown(void) {
    if (g_wave_owned) {
        free(g_wave_owned);
        g_wave_owned = NULL;
    }
    g_wave_rom = NULL;
    g_wave_size = 0u;
    memset(g_voices, 0, sizeof(g_voices));
    g_inited = 0;
}
