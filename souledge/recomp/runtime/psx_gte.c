#include "psx_runtime.h"
#include <stdio.h>
#include <stdint.h>

/* ============================================================================
 * PlayStation 1 GTE (Geometry Transformation Engine — COP2)
 * Complete hardware-accurate integer implementation for Ehrgeiz (EZ00.EXE).
 * ============================================================================ */

static inline int32_t s16(uint32_t v) { return (int32_t)(int16_t)(v & 0xFFFFu); }
static inline int32_t s16_hi(uint32_t v) { return (int32_t)(int16_t)(v >> 16); }

static inline int32_t clamp(int64_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return (int32_t)v;
}

static inline void gte_finalize_flag(PsxCpu *cpu) {
    if (cpu->gte_ctrl[31] & 0x7F87E000u) {
        cpu->gte_ctrl[31] |= 0x80000000u;
    }
}

static inline int32_t set_ir(PsxCpu *cpu, int idx, int64_t val, int lm) {
    int32_t lo = lm ? 0 : -0x8000;
    if (val < lo || val > 0x7FFF) {
        cpu->gte_ctrl[31] |= (1u << (25 - idx)); /* IR1=24, IR2=23, IR3=22 */
    }
    int32_t r = clamp(val, lo, 0x7FFF);
    cpu->gte_data[8 + idx] = (uint32_t)(int32_t)r;
    return r;
}

static inline int32_t set_ir0(PsxCpu *cpu, int64_t val) {
    if (val < 0 || val > 0x1000) {
        cpu->gte_ctrl[31] |= (1u << 12);
    }
    int32_t r = clamp(val, 0, 0x1000);
    cpu->gte_data[8] = (uint32_t)r;
    return r;
}

static inline void set_mac(PsxCpu *cpu, int idx, int64_t val) {
    if (val > 0x7FFFFFFFFFFLL) {
        cpu->gte_ctrl[31] |= (1u << (31 - idx)); /* MAC1=30, MAC2=29, MAC3=28 */
    } else if (val < -0x80000000000LL) {
        cpu->gte_ctrl[31] |= (1u << (28 - idx)); /* MAC1=27, MAC2=26, MAC3=25 */
    }
    cpu->gte_data[24 + idx] = (uint32_t)(int32_t)val;
}

static inline void set_mac0(PsxCpu *cpu, int64_t val) {
    if (val > 0x7FFFFFFFLL) {
        cpu->gte_ctrl[31] |= (1u << 16);
    } else if (val < -0x80000000LL) {
        cpu->gte_ctrl[31] |= (1u << 15);
    }
    cpu->gte_data[24] = (uint32_t)(int32_t)val;
}

static inline void push_sz(PsxCpu *cpu, int64_t z) {
    if (z < 0 || z > 0xFFFF) {
        cpu->gte_ctrl[31] |= (1u << 18);
    }
    uint32_t sz = (uint32_t)clamp(z, 0, 0xFFFF);
    cpu->gte_data[16] = cpu->gte_data[17];
    cpu->gte_data[17] = cpu->gte_data[18];
    cpu->gte_data[18] = cpu->gte_data[19];
    cpu->gte_data[19] = sz;
}

static inline void push_sxy(PsxCpu *cpu, int64_t x, int64_t y) {
    if (x < -0x400 || x > 0x3FF) {
        cpu->gte_ctrl[31] |= (1u << 14);
    }
    if (y < -0x400 || y > 0x3FF) {
        cpu->gte_ctrl[31] |= (1u << 13);
    }
    int32_t sx = clamp(x, -0x400, 0x3FF);
    int32_t sy = clamp(y, -0x400, 0x3FF);
    uint32_t packed = ((uint32_t)(sx & 0xFFFF)) | (((uint32_t)(sy & 0xFFFF)) << 16);
    cpu->gte_data[12] = cpu->gte_data[13];
    cpu->gte_data[13] = cpu->gte_data[14];
    cpu->gte_data[14] = packed;
}

static inline void push_rgb(PsxCpu *cpu, int64_t r, int64_t g, int64_t b) {
    if (r < 0 || r > 0xFF) cpu->gte_ctrl[31] |= (1u << 21);
    if (g < 0 || g > 0xFF) cpu->gte_ctrl[31] |= (1u << 20);
    if (b < 0 || b > 0xFF) cpu->gte_ctrl[31] |= (1u << 19);
    uint32_t cr = (uint32_t)clamp(r, 0, 0xFF);
    uint32_t cg = (uint32_t)clamp(g, 0, 0xFF);
    uint32_t cb = (uint32_t)clamp(b, 0, 0xFF);
    uint32_t code = cpu->gte_data[6] & 0xFF000000u;
    uint32_t packed = cr | (cg << 8) | (cb << 16) | code;
    cpu->gte_data[20] = cpu->gte_data[21];
    cpu->gte_data[21] = cpu->gte_data[22];
    cpu->gte_data[22] = packed;
}

static uint32_t count_leading_bits(uint32_t val) {
    uint32_t sign = (val >> 31) & 1u;
    uint32_t n = 0;
    for (int i = 31; i >= 0; i--) {
        if (((val >> i) & 1u) == sign) n++;
        else break;
    }
    return n;
}

/* PSX UNR division: computes (H * 0x10000) / sz3 clamped to 0x1FFFF */
static uint32_t gte_divide(PsxCpu *cpu, uint32_t h, uint32_t sz3) {
    if (sz3 * 2u <= h) {
        cpu->gte_ctrl[31] |= (1u << 17);
        return 0x1FFFFu;
    }
    uint64_t num = ((uint64_t)h << 17) + (uint64_t)sz3;
    uint64_t q = num / ((uint64_t)sz3 * 2u);
    if (q > 0x1FFFFu) q = 0x1FFFFu;
    return (uint32_t)q;
}

/* Matrix helpers: 0=RT(ctrl 0..4), 1=LLM(ctrl 8..12), 2=LCM(ctrl 16..20) */
static void get_matrix(const PsxCpu *cpu, int mx, int32_t m[3][3]) {
    if (mx == 3) {
        /* Garbage matrix */
        int32_t r = (int32_t)((cpu->gte_data[6] & 0xFFu) << 4);
        m[0][0] = -0x60; m[0][1] = 0x60; m[0][2] = s16(cpu->gte_data[8]);
        m[1][0] = s16(cpu->gte_ctrl[1]); m[1][1] = s16(cpu->gte_ctrl[1]); m[1][2] = s16(cpu->gte_ctrl[1]);
        m[2][0] = s16(cpu->gte_ctrl[2]); m[2][1] = s16(cpu->gte_ctrl[2]); m[2][2] = s16(cpu->gte_ctrl[2]);
        (void)r;
        return;
    }
    int base = mx * 8;
    m[0][0] = s16(cpu->gte_ctrl[base + 0]);    m[0][1] = s16_hi(cpu->gte_ctrl[base + 0]); m[0][2] = s16(cpu->gte_ctrl[base + 1]);
    m[1][0] = s16_hi(cpu->gte_ctrl[base + 1]); m[1][1] = s16(cpu->gte_ctrl[base + 2]);    m[1][2] = s16_hi(cpu->gte_ctrl[base + 2]);
    m[2][0] = s16(cpu->gte_ctrl[base + 3]);    m[2][1] = s16_hi(cpu->gte_ctrl[base + 3]); m[2][2] = s16(cpu->gte_ctrl[base + 4]);
}

static void get_tr(const PsxCpu *cpu, int tx, int64_t t[3]) {
    if (tx == 0) {
        t[0] = (int32_t)cpu->gte_ctrl[5];
        t[1] = (int32_t)cpu->gte_ctrl[6];
        t[2] = (int32_t)cpu->gte_ctrl[7];
    } else if (tx == 1) {
        t[0] = (int32_t)cpu->gte_ctrl[13];
        t[1] = (int32_t)cpu->gte_ctrl[14];
        t[2] = (int32_t)cpu->gte_ctrl[15];
    } else if (tx == 2) {
        t[0] = (int32_t)cpu->gte_ctrl[21];
        t[1] = (int32_t)cpu->gte_ctrl[22];
        t[2] = (int32_t)cpu->gte_ctrl[23];
    } else {
        t[0] = t[1] = t[2] = 0;
    }
}

static void get_vec(const PsxCpu *cpu, int v, int32_t out[3]) {
    if (v < 3) {
        out[0] = s16(cpu->gte_data[v * 2]);
        out[1] = s16_hi(cpu->gte_data[v * 2]);
        out[2] = s16(cpu->gte_data[v * 2 + 1]);
    } else {
        out[0] = s16(cpu->gte_data[9]);
        out[1] = s16(cpu->gte_data[10]);
        out[2] = s16(cpu->gte_data[11]);
    }
}

/* ---- Register Accessors (MFC2 / MTC2 / LWC2 / SWC2 / CFC2 / CTC2) ---- */

uint32_t psx_gte_rdata(PsxCpu *cpu, int reg) {
    switch (reg) {
        case 1: case 3: case 5: case 8: case 9: case 10: case 11:
            return (uint32_t)s16(cpu->gte_data[reg]);
        case 7: case 16: case 17: case 18: case 19:
            return cpu->gte_data[reg] & 0xFFFFu;
        case 15: /* SXYP mirrors SXY2 */
            return cpu->gte_data[14];
        case 28: case 29: { /* IRGB / ORGB */
            uint32_t r = (uint32_t)clamp(s16(cpu->gte_data[9])  >> 7, 0, 31);
            uint32_t g = (uint32_t)clamp(s16(cpu->gte_data[10]) >> 7, 0, 31);
            uint32_t b = (uint32_t)clamp(s16(cpu->gte_data[11]) >> 7, 0, 31);
            return r | (g << 5) | (b << 10);
        }
        default:
            return cpu->gte_data[reg];
    }
}

void psx_gte_wdata(PsxCpu *cpu, int reg, uint32_t val) {
    switch (reg) {
        case 1: case 3: case 5: case 8: case 9: case 10: case 11:
            cpu->gte_data[reg] = (uint32_t)s16(val);
            break;
        case 7: case 16: case 17: case 18: case 19:
            cpu->gte_data[reg] = val & 0xFFFFu;
            break;
        case 15: /* SXYP: push onto SXY FIFO */
            cpu->gte_data[12] = cpu->gte_data[13];
            cpu->gte_data[13] = cpu->gte_data[14];
            cpu->gte_data[14] = val;
            break;
        case 28: /* IRGB: unpack 5-5-5 into IR1..IR3 */
            cpu->gte_data[28] = val & 0x7FFFu;
            cpu->gte_data[9]  = (val & 0x1Fu) << 7;
            cpu->gte_data[10] = ((val >> 5) & 0x1Fu) << 7;
            cpu->gte_data[11] = ((val >> 10) & 0x1Fu) << 7;
            break;
        case 29: /* ORGB read-only */
            break;
        case 30: /* LZCS -> updates LZCR */
            cpu->gte_data[30] = val;
            cpu->gte_data[31] = count_leading_bits(val);
            break;
        case 31: /* LZCR read-only */
            break;
        default:
            cpu->gte_data[reg] = val;
            break;
    }
}

uint32_t psx_gte_rctrl(PsxCpu *cpu, int reg) {
    switch (reg) {
        case 4: case 12: case 20: case 27: case 29: case 30:
            return (uint32_t)s16(cpu->gte_ctrl[reg]);
        case 26: /* H (unsigned 16-bit, zero-extended on read in PsyQ) */
            return cpu->gte_ctrl[26] & 0xFFFFu;
        default:
            return cpu->gte_ctrl[reg];
    }
}

void psx_gte_wctrl(PsxCpu *cpu, int reg, uint32_t val) {
    switch (reg) {
        case 4: case 12: case 20: case 27: case 29: case 30:
            cpu->gte_ctrl[reg] = (uint32_t)s16(val);
            break;
        case 26:
            cpu->gte_ctrl[26] = val & 0xFFFFu;
            break;
        case 31: {
            uint32_t v = val & 0x7FFFF000u;
            if (v & 0x7F87E000u) v |= 0x80000000u;
            cpu->gte_ctrl[31] = v;
            break;
        }
        default:
            cpu->gte_ctrl[reg] = val;
            break;
    }
}

/* ---- Core GTE Operations ---- */

static void gte_rtp_vertex(PsxCpu *cpu, int vidx, int sf, int lm, int calc_dq) {
    int32_t m[3][3], v[3];
    int64_t t[3];
    get_matrix(cpu, 0, m);
    get_tr(cpu, 0, t);
    get_vec(cpu, vidx, v);

    int shift = sf ? 12 : 0;
    int64_t mx = ((t[0] << 12) + (int64_t)m[0][0] * v[0] + (int64_t)m[0][1] * v[1] + (int64_t)m[0][2] * v[2]) >> shift;
    int64_t my = ((t[1] << 12) + (int64_t)m[1][0] * v[0] + (int64_t)m[1][1] * v[1] + (int64_t)m[1][2] * v[2]) >> shift;
    int64_t mz = ((t[2] << 12) + (int64_t)m[2][0] * v[0] + (int64_t)m[2][1] * v[1] + (int64_t)m[2][2] * v[2]) >> shift;

    set_mac(cpu, 1, mx);
    set_mac(cpu, 2, my);
    set_mac(cpu, 3, mz);
    int32_t ir1 = set_ir(cpu, 1, mx, lm);
    int32_t ir2 = set_ir(cpu, 2, my, lm);
    int64_t sz_raw = ((t[2] << 12) + (int64_t)m[2][0] * v[0] + (int64_t)m[2][1] * v[1] + (int64_t)m[2][2] * v[2]) >> 12;
    set_ir(cpu, 3, mz, lm);
    push_sz(cpu, sz_raw);

    uint32_t h = cpu->gte_ctrl[26] & 0xFFFFu;
    uint32_t sz3 = cpu->gte_data[19] & 0xFFFFu;
    uint32_t div = gte_divide(cpu, h, sz3);

    int64_t ofx = (int32_t)cpu->gte_ctrl[24];
    int64_t ofy = (int32_t)cpu->gte_ctrl[25];
    int64_t sx = (ofx + (int64_t)ir1 * (int64_t)div) >> 16;
    int64_t sy = (ofy + (int64_t)ir2 * (int64_t)div) >> 16;
    push_sxy(cpu, sx, sy);

    if (calc_dq) {
        int64_t dqa = s16(cpu->gte_ctrl[27]);
        int64_t dqb = (int32_t)cpu->gte_ctrl[28];
        int64_t mac0 = dqb + dqa * (int64_t)div;
        set_mac0(cpu, mac0);
        set_ir0(cpu, mac0 >> 12);
    }
}

static void gte_mvmva(PsxCpu *cpu, int mx, int vx, int tx, int sf, int lm) {
    int32_t m[3][3], v[3];
    int64_t t[3];
    get_matrix(cpu, mx, m);
    get_vec(cpu, vx, v);
    get_tr(cpu, tx, t);
    int shift = sf ? 12 : 0;
    for (int i = 0; i < 3; i++) {
        int64_t acc = (t[i] << 12) + (int64_t)m[i][0] * v[0] + (int64_t)m[i][1] * v[1] + (int64_t)m[i][2] * v[2];
        int64_t res = acc >> shift;
        set_mac(cpu, i + 1, res);
        set_ir(cpu, i + 1, res, lm);
    }
}

static void gte_dpcs(PsxCpu *cpu, uint32_t rgb_word, int sf, int lm) {
    int shift = sf ? 12 : 0;
    int64_t ir0 = s16(cpu->gte_data[8]);
    int64_t fc[3] = { (int32_t)cpu->gte_ctrl[21], (int32_t)cpu->gte_ctrl[22], (int32_t)cpu->gte_ctrl[23] };
    int64_t c[3]  = { (int64_t)((rgb_word & 0xFFu) << 16),
                      (int64_t)(((rgb_word >> 8) & 0xFFu) << 16),
                      (int64_t)(((rgb_word >> 16) & 0xFFu) << 16) };
    int64_t out[3];
    for (int i = 0; i < 3; i++) {
        int64_t d = ((fc[i] << 12) - c[i]) >> shift;
        int32_t ir = set_ir(cpu, i + 1, d, 0);
        int64_t res = (c[i] + ir0 * ir) >> shift;
        set_mac(cpu, i + 1, res);
        set_ir(cpu, i + 1, res, lm);
        out[i] = res >> 4;
    }
    push_rgb(cpu, out[0], out[1], out[2]);
}

static void gte_nc(PsxCpu *cpu, int vidx, int sf, int lm, int mul_rgb, int depth_cue) {
    int shift = sf ? 12 : 0;
    /* Step 1: LLM * V[vidx] */
    gte_mvmva(cpu, 1, vidx, 3, sf, lm);
    /* Step 2: BK + LCM * IR */
    gte_mvmva(cpu, 2, 3, 1, sf, lm);
    int64_t mac[3] = { (int32_t)cpu->gte_data[25], (int32_t)cpu->gte_data[26], (int32_t)cpu->gte_data[27] };
    if (mul_rgb) {
        uint32_t rgbc = cpu->gte_data[6];
        int64_t col[3] = { (int64_t)((rgbc & 0xFFu) << 4),
                           (int64_t)(((rgbc >> 8) & 0xFFu) << 4),
                           (int64_t)(((rgbc >> 16) & 0xFFu) << 4) };
        int64_t ir[3]  = { s16(cpu->gte_data[9]), s16(cpu->gte_data[10]), s16(cpu->gte_data[11]) };
        int64_t fc[3]  = { (int32_t)cpu->gte_ctrl[21], (int32_t)cpu->gte_ctrl[22], (int32_t)cpu->gte_ctrl[23] };
        int64_t ir0    = s16(cpu->gte_data[8]);
        for (int i = 0; i < 3; i++) {
            int64_t base = col[i] * ir[i];
            if (depth_cue) {
                int64_t d = ((fc[i] << 12) - base) >> shift;
                int32_t tmp = set_ir(cpu, i + 1, d, 0);
                mac[i] = (base + ir0 * tmp) >> shift;
            } else {
                mac[i] = base >> shift;
            }
            set_mac(cpu, i + 1, mac[i]);
            set_ir(cpu, i + 1, mac[i], lm);
        }
    }
    push_rgb(cpu, mac[0] >> 4, mac[1] >> 4, mac[2] >> 4);
}

void psx_cop2(PsxCpu *cpu, uint32_t insn) {
    uint32_t fn = insn & 0x3Fu;
    int sf = (insn >> 19) & 1;
    int mx = (insn >> 17) & 3;
    int vx = (insn >> 15) & 3;
    int tx = (insn >> 13) & 3;
    int lm = (insn >> 10) & 1;
    cpu->gte_ctrl[31] = 0; /* clear FLAG */

    switch (fn) {
        case 0x01: /* RTPS */
            gte_rtp_vertex(cpu, 0, sf, lm, 1);
            break;
        case 0x30: /* RTPT */
            gte_rtp_vertex(cpu, 0, sf, lm, 0);
            gte_rtp_vertex(cpu, 1, sf, lm, 0);
            gte_rtp_vertex(cpu, 2, sf, lm, 1);
            break;
        case 0x06: { /* NCLIP */
            int64_t sx0 = s16(cpu->gte_data[12]), sy0 = s16_hi(cpu->gte_data[12]);
            int64_t sx1 = s16(cpu->gte_data[13]), sy1 = s16_hi(cpu->gte_data[13]);
            int64_t sx2 = s16(cpu->gte_data[14]), sy2 = s16_hi(cpu->gte_data[14]);
            int64_t mac0 = sx0 * (sy1 - sy2) + sx1 * (sy2 - sy0) + sx2 * (sy0 - sy1);
            set_mac0(cpu, mac0);
            break;
        }
        case 0x0C: { /* OP (outer product) */
            int shift = sf ? 12 : 0;
            int64_t d1 = s16(cpu->gte_ctrl[0]);
            int64_t d2 = s16(cpu->gte_ctrl[2]);
            int64_t d3 = s16(cpu->gte_ctrl[4]);
            int64_t ir1 = s16(cpu->gte_data[9]), ir2 = s16(cpu->gte_data[10]), ir3 = s16(cpu->gte_data[11]);
            int64_t m1 = (ir3 * d2 - ir2 * d3) >> shift;
            int64_t m2 = (ir1 * d3 - ir3 * d1) >> shift;
            int64_t m3 = (ir2 * d1 - ir1 * d2) >> shift;
            set_mac(cpu, 1, m1); set_mac(cpu, 2, m2); set_mac(cpu, 3, m3);
            set_ir(cpu, 1, m1, lm); set_ir(cpu, 2, m2, lm); set_ir(cpu, 3, m3, lm);
            break;
        }
        case 0x10: /* DPCS */
            gte_dpcs(cpu, cpu->gte_data[6], sf, lm);
            break;
        case 0x2A: /* DPCT */
            gte_dpcs(cpu, cpu->gte_data[20], sf, lm);
            gte_dpcs(cpu, cpu->gte_data[20], sf, lm);
            gte_dpcs(cpu, cpu->gte_data[20], sf, lm);
            break;
        case 0x11: { /* INTPL */
            int shift = sf ? 12 : 0;
            int64_t ir0 = s16(cpu->gte_data[8]);
            int64_t fc[3] = { (int32_t)cpu->gte_ctrl[21], (int32_t)cpu->gte_ctrl[22], (int32_t)cpu->gte_ctrl[23] };
            int64_t ir[3] = { s16(cpu->gte_data[9]), s16(cpu->gte_data[10]), s16(cpu->gte_data[11]) };
            int64_t out[3];
            for (int i = 0; i < 3; i++) {
                int64_t base = ir[i] << 12;
                int64_t d = ((fc[i] << 12) - base) >> shift;
                int32_t tmp = set_ir(cpu, i + 1, d, 0);
                int64_t res = (base + ir0 * tmp) >> shift;
                set_mac(cpu, i + 1, res);
                set_ir(cpu, i + 1, res, lm);
                out[i] = res >> 4;
            }
            push_rgb(cpu, out[0], out[1], out[2]);
            break;
        }
        case 0x12: /* MVMVA */
            gte_mvmva(cpu, mx, vx, tx, sf, lm);
            break;
        case 0x13: gte_nc(cpu, 0, sf, lm, 1, 1); break; /* NCDS */
        case 0x16: /* NCDT */
            gte_nc(cpu, 0, sf, lm, 1, 1);
            gte_nc(cpu, 1, sf, lm, 1, 1);
            gte_nc(cpu, 2, sf, lm, 1, 1);
            break;
        case 0x1B: gte_nc(cpu, 0, sf, lm, 1, 0); break; /* NCCS */
        case 0x3F: /* NCCT */
            gte_nc(cpu, 0, sf, lm, 1, 0);
            gte_nc(cpu, 1, sf, lm, 1, 0);
            gte_nc(cpu, 2, sf, lm, 1, 0);
            break;
        case 0x1E: gte_nc(cpu, 0, sf, lm, 0, 0); break; /* NCS */
        case 0x20: /* NCT */
            gte_nc(cpu, 0, sf, lm, 0, 0);
            gte_nc(cpu, 1, sf, lm, 0, 0);
            gte_nc(cpu, 2, sf, lm, 0, 0);
            break;
        case 0x14: case 0x1C: { /* CDP / CC */
            int shift = sf ? 12 : 0;
            gte_mvmva(cpu, 2, 3, 1, sf, lm);
            uint32_t rgbc = cpu->gte_data[6];
            int64_t col[3] = { (int64_t)((rgbc & 0xFFu) << 4), (int64_t)(((rgbc >> 8) & 0xFFu) << 4), (int64_t)(((rgbc >> 16) & 0xFFu) << 4) };
            int64_t ir[3]  = { s16(cpu->gte_data[9]), s16(cpu->gte_data[10]), s16(cpu->gte_data[11]) };
            int64_t fc[3]  = { (int32_t)cpu->gte_ctrl[21], (int32_t)cpu->gte_ctrl[22], (int32_t)cpu->gte_ctrl[23] };
            int64_t ir0    = s16(cpu->gte_data[8]);
            int64_t out[3];
            for (int i = 0; i < 3; i++) {
                int64_t base = col[i] * ir[i];
                int64_t res;
                if (fn == 0x14) {
                    int64_t d = ((fc[i] << 12) - base) >> shift;
                    int32_t tmp = set_ir(cpu, i + 1, d, 0);
                    res = (base + ir0 * tmp) >> shift;
                } else {
                    res = base >> shift;
                }
                set_mac(cpu, i + 1, res);
                set_ir(cpu, i + 1, res, lm);
                out[i] = res >> 4;
            }
            push_rgb(cpu, out[0], out[1], out[2]);
            break;
        }
        case 0x28: { /* SQR */
            int shift = sf ? 12 : 0;
            for (int i = 0; i < 3; i++) {
                int64_t ir = s16(cpu->gte_data[9 + i]);
                int64_t res = (ir * ir) >> shift;
                set_mac(cpu, i + 1, res);
                set_ir(cpu, i + 1, res, lm);
            }
            break;
        }
        case 0x29: { /* DCPL */
            int shift = sf ? 12 : 0;
            uint32_t rgbc = cpu->gte_data[6];
            int64_t col[3] = { (int64_t)((rgbc & 0xFFu) << 4), (int64_t)(((rgbc >> 8) & 0xFFu) << 4), (int64_t)(((rgbc >> 16) & 0xFFu) << 4) };
            int64_t ir[3]  = { s16(cpu->gte_data[9]), s16(cpu->gte_data[10]), s16(cpu->gte_data[11]) };
            int64_t fc[3]  = { (int32_t)cpu->gte_ctrl[21], (int32_t)cpu->gte_ctrl[22], (int32_t)cpu->gte_ctrl[23] };
            int64_t ir0    = s16(cpu->gte_data[8]);
            int64_t out[3];
            for (int i = 0; i < 3; i++) {
                int64_t base = col[i] * ir[i];
                int64_t d = ((fc[i] << 12) - base) >> shift;
                int32_t tmp = set_ir(cpu, i + 1, d, 0);
                int64_t res = (base + ir0 * tmp) >> shift;
                set_mac(cpu, i + 1, res);
                set_ir(cpu, i + 1, res, lm);
                out[i] = res >> 4;
            }
            push_rgb(cpu, out[0], out[1], out[2]);
            break;
        }
        case 0x2D: { /* AVSZ3 */
            int64_t zsf3 = s16(cpu->gte_ctrl[29]);
            int64_t sum = (int64_t)(cpu->gte_data[17] & 0xFFFFu) +
                          (int64_t)(cpu->gte_data[18] & 0xFFFFu) +
                          (int64_t)(cpu->gte_data[19] & 0xFFFFu);
            int64_t mac0 = zsf3 * sum;
            set_mac0(cpu, mac0);
            int64_t otz = mac0 >> 12;
            if (otz < 0 || otz > 0xFFFF) cpu->gte_ctrl[31] |= (1u << 18);
            cpu->gte_data[7] = (uint32_t)clamp(otz, 0, 0xFFFF);
            break;
        }
        case 0x2E: { /* AVSZ4 */
            int64_t zsf4 = s16(cpu->gte_ctrl[30]);
            int64_t sum = (int64_t)(cpu->gte_data[16] & 0xFFFFu) +
                          (int64_t)(cpu->gte_data[17] & 0xFFFFu) +
                          (int64_t)(cpu->gte_data[18] & 0xFFFFu) +
                          (int64_t)(cpu->gte_data[19] & 0xFFFFu);
            int64_t mac0 = zsf4 * sum;
            set_mac0(cpu, mac0);
            int64_t otz = mac0 >> 12;
            if (otz < 0 || otz > 0xFFFF) cpu->gte_ctrl[31] |= (1u << 18);
            cpu->gte_data[7] = (uint32_t)clamp(otz, 0, 0xFFFF);
            break;
        }
        case 0x3D: case 0x3E: { /* GPF / GPL */
            int shift = sf ? 12 : 0;
            int64_t ir0 = s16(cpu->gte_data[8]);
            int64_t out[3];
            for (int i = 0; i < 3; i++) {
                int64_t base = (fn == 0x3E) ? ((int64_t)(int32_t)cpu->gte_data[25 + i] << shift) : 0;
                int64_t ir = s16(cpu->gte_data[9 + i]);
                int64_t res = (base + ir0 * ir) >> shift;
                set_mac(cpu, i + 1, res);
                set_ir(cpu, i + 1, res, lm);
                out[i] = res >> 4;
            }
            push_rgb(cpu, out[0], out[1], out[2]);
            break;
        }
        default: {
            static int u_cnt = 0;
            if (++u_cnt <= 20) printf("[GTE-UNHANDLED] insn=0x%08X fn=0x%02X\n", insn, fn);
            break;
        }
    }
    gte_finalize_flag(cpu);
}
