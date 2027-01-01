#include "psx_mdec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MDEC_IN_CAP_WORDS   (131072u)          /* 256 KB (halfwords) */
#define MDEC_OUT_CAP_BYTES  (1024u * 1024u)    /* 1 MB decoded pixel buffer */

static const uint8_t k_zagzig[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

static uint8_t  g_iq_y[64];
static uint8_t  g_iq_uv[64];
static int16_t  g_scale_tbl[64];
static int      g_tables_init = 0;

static uint32_t g_cmd_word = 0;
static int      g_cmd_op = 0;
static int      g_cmd_rem_words = 0;
static int      g_cmd_depth = 0;
static int      g_cmd_signed = 0;
static int      g_cmd_stp = 0;
static int      g_table_idx = 0;

static uint16_t g_in_buf[MDEC_IN_CAP_WORDS];
static uint32_t g_in_len = 0;
static uint32_t g_in_pos = 0;

static uint8_t  g_out_buf[MDEC_OUT_CAP_BYTES];
static uint32_t g_out_len = 0;
static uint32_t g_out_rd_pos = 0;

static uint32_t g_dma0_madr = 0, g_dma0_bcr = 0;
static uint32_t g_dma1_madr = 0, g_dma1_bcr = 0;
static int      g_dma1_in_cb = 0;
static int      g_dma1_pending = 0;
static uint32_t g_dma1_pending_chcr = 0;

static uint32_t g_mb_count = 0;

static void mdec_init_default_tables(void) {
    if (g_tables_init) return;
    /* Standard MPEG-1/PS1 fallback tables until guest uploads via cmd 2 / cmd 3 */
    static const int16_t def_scale[64] = {
         23170,  23170,  23170,  23170,  23170,  23170,  23170,  23170,
         32138,  27245,  18204,   6392,  -6392, -18204, -27245, -32138,
         30273,  12539, -12539, -30273, -30273, -12539,  12539,  30273,
         27245,  -6392, -32138, -18204,  18204,  32138,   6392, -27245,
         23170, -23170, -23170,  23170,  23170, -23170, -23170,  23170,
         18204, -32138,   6392,  27245, -27245,  -6392,  32138, -18204,
         12539, -30273,  30273, -12539, -12539,  30273, -30273,  12539,
          6392, -18204,  27245, -32138,  32138, -27245,  18204,  -6392
    };
    memcpy(g_scale_tbl, def_scale, sizeof(def_scale));
    for (int i = 0; i < 64; i++) { g_iq_y[i] = 16; g_iq_uv[i] = 16; }
    g_iq_y[0] = 2; g_iq_uv[0] = 2;
    g_tables_init = 1;
}

void psx_mdec_reset(void) {
    mdec_init_default_tables();
    g_cmd_word = 0;
    g_cmd_op = 0;
    g_cmd_rem_words = 0;
    g_cmd_depth = 0;
    g_cmd_signed = 0;
    g_cmd_stp = 0;
    g_table_idx = 0;
    g_in_len = 0;
    g_in_pos = 0;
    g_out_len = 0;
    g_out_rd_pos = 0;
}

uint32_t psx_mdec_get_mb_count(void) {
    return g_mb_count;
}

static inline int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static inline int32_t sign10(uint16_t v) {
    int32_t s = (int32_t)(v & 0x3FFu);
    return (s & 0x200) ? (s - 1024) : s;
}

static int rl_decode_block(int16_t blk[64], const uint8_t qt[64]) {
    memset(blk, 0, 64 * sizeof(int16_t));
    /* Skip leading 0xFE00 end-of-block padding halfwords */
    while (g_in_pos < g_in_len && g_in_buf[g_in_pos] == 0xFE00u) {
        g_in_pos++;
    }
    if (g_in_pos >= g_in_len) return 0;

    uint16_t n = g_in_buf[g_in_pos++];
    int32_t q_scale = (int32_t)((n >> 10) & 0x3Fu);
    int32_t val = sign10(n) * (int32_t)qt[0];
    if (q_scale == 0) {
        val = sign10(n) * 2;
    }
    blk[0] = (int16_t)clamp_i32(val, -1024, 1023);

    int k = 0;
    while (k < 63 && g_in_pos < g_in_len) {
        n = g_in_buf[g_in_pos++];
        if (n == 0xFE00u) break;
        k += (int)((n >> 10) & 0x3Fu) + 1;
        if (k >= 64) break;
        int32_t ac = sign10(n);
        if (q_scale == 0) {
            val = ac * 2;
        } else {
            val = (ac * (int32_t)qt[k] * q_scale + 4) / 8;
        }
        blk[k_zagzig[k]] = (int16_t)clamp_i32(val, -1024, 1023);
    }
    return 1;
}

static void idct_block(const int16_t src[64], int16_t dst[64]) {
    int32_t tmp[64];
    /* Pass 1: 1D IDCT across columns -> tmp (keeps 1 extra bit of precision: * sqrt(2)) */
    for (int x = 0; x < 8; x++) {
        for (int y = 0; y < 8; y++) {
            int64_t sum = 0;
            for (int u = 0; u < 8; u++) {
                int16_t c = src[u * 8 + x];
                if (c != 0) sum += (int64_t)c * (int64_t)g_scale_tbl[u * 8 + y];
            }
            tmp[y * 8 + x] = (int32_t)((sum + 0x2000LL) >> 14);
        }
    }
    /* Pass 2: 1D IDCT across rows -> dst (total scale /8 to map -1024..1022 -> -128..127) */
    for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 8; x++) {
            int64_t sum = 0;
            for (int v = 0; v < 8; v++) {
                int32_t c = tmp[y * 8 + v];
                if (c != 0) sum += (int64_t)c * (int64_t)g_scale_tbl[v * 8 + x];
            }
            int32_t pix = (int32_t)((sum + 0x20000LL) >> 18);
            dst[y * 8 + x] = (int16_t)clamp_i32(pix, -128, 127);
        }
    }
}

static inline void yuv_to_rgb(int32_t y, int32_t cb, int32_t cr,
                              uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    int32_t r = y + ((1435 * cr) >> 10);
    int32_t g = y - ((351 * cb + 731 * cr) >> 10);
    int32_t b = y + ((1814 * cb) >> 10);
    if (g_cmd_signed) {
        *out_r = (uint8_t)(int8_t)clamp_i32(r, -128, 127);
        *out_g = (uint8_t)(int8_t)clamp_i32(g, -128, 127);
        *out_b = (uint8_t)(int8_t)clamp_i32(b, -128, 127);
    } else {
        *out_r = (uint8_t)clamp_i32(r + 128, 0, 255);
        *out_g = (uint8_t)clamp_i32(g + 128, 0, 255);
        *out_b = (uint8_t)clamp_i32(b + 128, 0, 255);
    }
}

static void mdec_decode_all(void) {
    g_in_pos = 0;
    g_out_len = 0;
    g_out_rd_pos = 0;

    int16_t coef[64];
    int16_t cr_blk[64], cb_blk[64];
    int16_t y_blk[4][64];

    if (g_cmd_depth == 2 || g_cmd_depth == 3) {
        uint32_t mb_bytes = (g_cmd_depth == 2) ? 768u : 512u;
        while (g_in_pos < g_in_len && g_out_len + mb_bytes <= MDEC_OUT_CAP_BYTES) {
            if (!rl_decode_block(coef, g_iq_uv)) break;
            idct_block(coef, cr_blk);
            if (!rl_decode_block(coef, g_iq_uv)) break;
            idct_block(coef, cb_blk);
            for (int b = 0; b < 4; b++) {
                if (!rl_decode_block(coef, g_iq_y)) break;
                idct_block(coef, y_blk[b]);
            }
            uint8_t *dst = g_out_buf + g_out_len;
            if (g_cmd_depth == 2) {
                /* 24-bit RGB888 (16x16x3 = 768 bytes) */
                for (int py = 0; py < 16; py++) {
                    for (int px = 0; px < 16; px++) {
                        int bi = ((py >> 3) << 1) | (px >> 3);
                        int32_t yv = y_blk[bi][(py & 7) * 8 + (px & 7)];
                        int32_t cb = cb_blk[(py >> 1) * 8 + (px >> 1)];
                        int32_t cr = cr_blk[(py >> 1) * 8 + (px >> 1)];
                        yuv_to_rgb(yv, cb, cr, &dst[0], &dst[1], &dst[2]);
                        dst += 3;
                    }
                }
            } else {
                /* 15-bit RGB555 (16x16x2 = 512 bytes) */
                uint16_t stp_bit = g_cmd_stp ? 0x8000u : 0u;
                for (int py = 0; py < 16; py++) {
                    for (int px = 0; px < 16; px++) {
                        int bi = ((py >> 3) << 1) | (px >> 3);
                        int32_t yv = y_blk[bi][(py & 7) * 8 + (px & 7)];
                        int32_t cb = cb_blk[(py >> 1) * 8 + (px >> 1)];
                        int32_t cr = cr_blk[(py >> 1) * 8 + (px >> 1)];
                        uint8_t r, g, b;
                        yuv_to_rgb(yv, cb, cr, &r, &g, &b);
                        uint16_t c = (uint16_t)(((r >> 3) & 31u) | (((g >> 3) & 31u) << 5) | (((b >> 3) & 31u) << 10) | stp_bit);
                        dst[0] = (uint8_t)(c & 0xFFu);
                        dst[1] = (uint8_t)(c >> 8);
                        dst += 2;
                    }
                }
            }
            g_out_len += mb_bytes;
            g_mb_count++;
        }
    } else if (g_cmd_depth == 0 || g_cmd_depth == 1) {
        /* Monochrome 4-bit / 8-bit */
        uint32_t blk_bytes = (g_cmd_depth == 0) ? 32u : 64u;
        while (g_in_pos < g_in_len && g_out_len + blk_bytes <= MDEC_OUT_CAP_BYTES) {
            if (!rl_decode_block(coef, g_iq_y)) break;
            idct_block(coef, y_blk[0]);
            uint8_t *dst = g_out_buf + g_out_len;
            if (g_cmd_depth == 1) {
                for (int i = 0; i < 64; i++) {
                    int32_t v = g_cmd_signed ? clamp_i32(y_blk[0][i], -128, 127)
                                             : clamp_i32(y_blk[0][i] + 128, 0, 255);
                    dst[i] = (uint8_t)v;
                }
            } else {
                for (int i = 0; i < 32; i++) {
                    uint8_t p0 = (uint8_t)(clamp_i32(y_blk[0][i * 2 + 0] + 128, 0, 255) >> 4);
                    uint8_t p1 = (uint8_t)(clamp_i32(y_blk[0][i * 2 + 1] + 128, 0, 255) >> 4);
                    dst[i] = (uint8_t)(p0 | (p1 << 4));
                }
            }
            g_out_len += blk_bytes;
            g_mb_count++;
        }
    }
}

uint32_t psx_mdec_r32(uint32_t p) {
    mdec_init_default_tables();
    if (p == 0x1F801824u) {
        uint32_t st = 0x00040000u; /* data-in request bit */
        if (g_out_rd_pos >= g_out_len) st |= 0x80000000u; /* out FIFO empty */
        st |= ((uint32_t)(g_cmd_depth & 3) << 25);
        st |= ((uint32_t)(g_cmd_signed & 1) << 24);
        st |= ((uint32_t)(g_cmd_stp & 1) << 23);
        return st;
    }
    if (p == 0x1F801820u) {
        if (g_out_rd_pos + 4u <= g_out_len) {
            uint32_t w;
            memcpy(&w, g_out_buf + g_out_rd_pos, 4);
            g_out_rd_pos += 4u;
            return w;
        }
        return 0u;
    }
    return 0u;
}

void psx_mdec_w32(PsxCpu *cpu, uint32_t p, uint32_t val) {
    (void)cpu;
    mdec_init_default_tables();
    if (p == 0x1F801824u) {
        if (val & 0x80000000u) {
            psx_mdec_reset();
        }
        return;
    }
    if (p != 0x1F801820u) return;

    if (g_cmd_rem_words == 0) {
        g_cmd_word = val;
        g_cmd_op = (int)(val >> 29);
        g_cmd_depth  = (int)((val >> 27) & 3u);
        g_cmd_signed = (int)((val >> 26) & 1u);
        g_cmd_stp    = (int)((val >> 25) & 1u);
        g_table_idx = 0;
        if (g_cmd_op == 1) {
            uint32_t wc = val & 0xFFFFu;
            g_cmd_rem_words = (wc == 0u) ? 0x10000 : (int)wc;
            g_in_len = 0;
            g_in_pos = 0;
            g_out_len = 0;
            g_out_rd_pos = 0;
        } else if (g_cmd_op == 2) {
            g_cmd_rem_words = (val & 1u) ? 32 : 16;
        } else if (g_cmd_op == 3) {
            g_cmd_rem_words = 32;
        } else {
            g_cmd_rem_words = 0;
        }
        return;
    }

    if (g_cmd_op == 2) {
        for (int b = 0; b < 4; b++) {
            uint8_t byte = (uint8_t)((val >> (b * 8)) & 0xFFu);
            if (g_table_idx < 64) g_iq_y[g_table_idx] = byte;
            else if (g_table_idx < 128) g_iq_uv[g_table_idx - 64] = byte;
            g_table_idx++;
        }
        g_cmd_rem_words--;
    } else if (g_cmd_op == 3) {
        if (g_table_idx + 1 < 64) {
            g_scale_tbl[g_table_idx + 0] = (int16_t)(val & 0xFFFFu);
            g_scale_tbl[g_table_idx + 1] = (int16_t)(val >> 16);
            g_table_idx += 2;
        }
        g_cmd_rem_words--;
    } else if (g_cmd_op == 1) {
        if (g_in_len + 2u <= MDEC_IN_CAP_WORDS) {
            g_in_buf[g_in_len++] = (uint16_t)(val & 0xFFFFu);
            g_in_buf[g_in_len++] = (uint16_t)(val >> 16);
        }
        if (--g_cmd_rem_words == 0) {
            mdec_decode_all();
        }
    } else {
        g_cmd_rem_words = 0;
    }
}

void psx_mdec_dma0_w32(PsxCpu *cpu, uint32_t p, uint32_t val, uint32_t dicr, uint32_t dma0_cb) {
    if (p == 0x1F801080u) { g_dma0_madr = val; return; }
    if (p == 0x1F801084u) { g_dma0_bcr  = val; return; }
    if (p == 0x1F801088u) {
        if ((val & 0x01000000u) == 0u) return;
        uint32_t sync_mode = (val >> 9) & 3u;
        uint32_t bs = g_dma0_bcr & 0xFFFFu;
        uint32_t ba = (sync_mode == 1u) ? (g_dma0_bcr >> 16) : 1u;
        if (bs == 0u) bs = 0x10000u;
        if (ba == 0u) ba = 1u;
        uint32_t total = bs * ba;
        uint32_t addr = g_dma0_madr & PSX_RAM_MASK;
        int32_t step = (val & 2u) ? -4 : 4;
        for (uint32_t i = 0; i < total; i++) {
            uint32_t w = 0;
            if (addr + 3u < PSX_RAM_SIZE) memcpy(&w, cpu->ram + addr, 4);
            int finish_decode = (g_cmd_op == 1 && g_cmd_rem_words == 1);
            psx_mdec_w32(cpu, 0x1F801820u, w);
            if (finish_decode) break;
            addr = (addr + (uint32_t)step) & PSX_RAM_MASK;
        }
        if (dma0_cb != 0u && (dicr & (1u << 16))) {
            uint32_t saved_r[32];
            uint32_t saved_hi = cpu->hi, saved_lo = cpu->lo;
            memcpy(saved_r, cpu->r, sizeof(saved_r));
            psx_call(cpu, dma0_cb);
            memcpy(cpu->r, saved_r, sizeof(saved_r));
            cpu->hi = saved_hi;
            cpu->lo = saved_lo;
        }
    }
}

void psx_mdec_dma1_w32(PsxCpu *cpu, uint32_t p, uint32_t val, uint32_t dicr, uint32_t dma1_cb) {
    if (p == 0x1F801090u) { g_dma1_madr = val; return; }
    if (p == 0x1F801094u) { g_dma1_bcr  = val; return; }
    if (p == 0x1F801098u) {
        if ((val & 0x01000000u) == 0u) return;
        if (g_dma1_in_cb) {
            /* Queue chained DecDCTout started inside dma1_cb iteratively (O(1) stack) */
            g_dma1_pending = 1;
            g_dma1_pending_chcr = val;
            return;
        }
        g_dma1_in_cb = 1;
        uint32_t cur_chcr = val;
        int iter_guard = 0;
        for (;;) {
            uint32_t sync_mode = (cur_chcr >> 9) & 3u;
            uint32_t bs = g_dma1_bcr & 0xFFFFu;
            uint32_t ba = (sync_mode == 1u) ? (g_dma1_bcr >> 16) : 1u;
            if (bs == 0u) bs = 0x10000u;
            if (ba == 0u) ba = 1u;
            uint32_t total = bs * ba;
            uint32_t addr = g_dma1_madr & PSX_RAM_MASK;
            int32_t step = (cur_chcr & 2u) ? -4 : 4;
            for (uint32_t i = 0; i < total; i++) {
                uint32_t w = 0u;
                if (g_out_rd_pos + 4u <= g_out_len) {
                    memcpy(&w, g_out_buf + g_out_rd_pos, 4);
                    g_out_rd_pos += 4u;
                }
                if (addr + 3u < PSX_RAM_SIZE) memcpy(cpu->ram + addr, &w, 4);
                addr = (addr + (uint32_t)step) & PSX_RAM_MASK;
            }
            g_dma1_pending = 0;
            if (dma1_cb != 0u && (dicr & (1u << 17))) {
                uint32_t saved_r[32];
                uint32_t saved_hi = cpu->hi, saved_lo = cpu->lo;
                memcpy(saved_r, cpu->r, sizeof(saved_r));
                psx_call(cpu, dma1_cb);
                memcpy(cpu->r, saved_r, sizeof(saved_r));
                cpu->hi = saved_hi;
                cpu->lo = saved_lo;
            }
            if (!g_dma1_pending || ++iter_guard >= 128) break;
            cur_chcr = g_dma1_pending_chcr;
        }
        g_dma1_in_cb = 0;
    }
}
