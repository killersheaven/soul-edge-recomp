#include "kh_game_folder.h"
#include "psx_m37710.h"
#include "psx_c352.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Clean-room Mitsubishi M37710 / M37702 (Namco C76) emulator for System 11.
 *
 * Memory map (little-endian, 24-bit address space):
 *   0x000000..0x00007F : Internal I/O (ports, TA0-TA4 / TB0-TB2 timers, IRQ regs)
 *   0x000080..0x0007FF : Internal 2 KB RAM (includes stack at 0x027F & IRQ jump table 0x01DC..0x01F8)
 *   0x001000..0x001007 : JAMMA / cabinet I/O (active-low 0xFF)
 *   0x002000..0x0027FF : Namco C352 16-bit registers
 *   0x004000..0x00BFFF : Shared RAM with R3000A (0x1FA04000..0x1FA0BFFF)
 *   0x00C000..0x00FFFF : 16 KB C76 internal BIOS (c76.bin)
 *   0x200000..0x23FFFF : 256 KB sound program ROM (so1sprog.6d / so1sprogc.6d)
 *   0x240000..0x27FFFF : Mirror of sound program ROM
 *   0x800000..0x83FFFF : Mirror of sound program ROM
 */

#define M77_FLAG_C  0x01u
#define M77_FLAG_Z  0x02u
#define M77_FLAG_I  0x04u
#define M77_FLAG_D  0x08u
#define M77_FLAG_X  0x10u
#define M77_FLAG_M  0x20u
#define M77_FLAG_V  0x40u
#define M77_FLAG_N  0x80u

static uint8_t  g_bios[0x4000];
static int      g_bios_loaded = 0;
static uint8_t *g_sprog = NULL;
static size_t   g_sprog_size = 0;
static uint8_t *g_shared = NULL;
static uint8_t  g_io[0x80];
static uint8_t  g_iram[0x800]; /* uses [0x80..0x7FF] */

/* CPU registers */
static uint16_t rA = 0, rB = 0, rX = 0, rY = 0, rS = 0x027F, rDPR = 0, rPC = 0;
static uint8_t  rDT = 0, rPG = 0, rP = 0x34, rIPL = 0;
static int      g_active = 0;
static int      g_waiting = 0;
static int      g_use_b = 0;

/* Timer state (M37710: TA0..TA4 = $46..$4F, TB0..TB2 = $50..$55, TABSR = $40) */
static uint16_t g_tmr_reload[8];
static uint16_t g_tmr_cnt[8];
static uint32_t g_tmr_acc[8];
static int      g_pending_vblank_irq = 0;

/* Stats & diagnostics */
static uint64_t g_insns = 0;
static uint32_t g_c352_writes = 0;
static uint32_t g_unimpl = 0;
static uint32_t g_unimpl_logs = 0;

static inline uint32_t pc24(void) {
    return ((uint32_t)rPG << 16) | rPC;
}

static uint8_t m77_io_r8(uint8_t off) {
    if (off >= 0x46u && off <= 0x55u) {
        int idx = (off - 0x46u) >> 1;
        return (off & 1u) ? (uint8_t)(g_tmr_cnt[idx] >> 8) : (uint8_t)(g_tmr_cnt[idx] & 0xFFu);
    }
    /* UART0/UART1 transmit/status registers: always report TX buffer empty/ready */
    if (off == 0x31u || off == 0x32u || off == 0x39u || off == 0x3Au) {
        return (uint8_t)(g_io[off] | 0x0Eu);
    }
    return g_io[off];
}

static void m77_io_w8(uint8_t off, uint8_t v) {
    g_io[off] = v;
    if (off >= 0x46u && off <= 0x55u) {
        int idx = (off - 0x46u) >> 1;
        if ((off & 1u) == 0) {
            g_tmr_reload[idx] = (uint16_t)((g_tmr_reload[idx] & 0xFF00u) | v);
        } else {
            g_tmr_reload[idx] = (uint16_t)((g_tmr_reload[idx] & 0x00FFu) | ((uint16_t)v << 8));
            g_tmr_cnt[idx] = g_tmr_reload[idx];
        }
    }
}

static uint8_t m77_r8(uint32_t addr) {
    addr &= 0xFFFFFFu;
    if (addr < 0x000080u) return m77_io_r8((uint8_t)addr);
    if (addr < 0x000800u) return g_iram[addr];
    if (addr >= 0x001000u && addr <= 0x001007u) return 0xFFu;
    if (addr >= 0x002000u && addr < 0x002800u) {
        uint16_t w = psx_c352_r16((addr & 0x7FFu) >> 1);
        return (addr & 1u) ? (uint8_t)(w >> 8) : (uint8_t)(w & 0xFFu);
    }
    if (addr >= 0x004000u && addr < 0x00C000u) {
        return g_shared ? g_shared[addr] : 0u;
    }
    if (addr >= 0x00C000u && addr < 0x010000u) {
        return g_bios[addr - 0x00C000u];
    }
    if (g_sprog && addr >= 0x200000u && addr < 0x280000u) {
        size_t off = (addr - 0x200000u) & 0x3FFFFu;
        return (off < g_sprog_size) ? g_sprog[off] : 0xFFu;
    }
    if (g_sprog && addr >= 0x800000u && addr < 0x840000u) {
        size_t off = addr - 0x800000u;
        return (off < g_sprog_size) ? g_sprog[off] : 0xFFu;
    }
    return 0xFFu;
}

static uint16_t m77_r16(uint32_t addr) {
    addr &= 0xFFFFFFu;
    if (addr >= 0x002000u && addr < 0x002800u) {
        return psx_c352_r16((addr & 0x7FFu) >> 1);
    }
    return (uint16_t)m77_r8(addr) | ((uint16_t)m77_r8(addr + 1u) << 8);
}

static uint16_t m77_r16_wrap(uint32_t bank, uint16_t lo) {
    return (uint16_t)m77_r8((bank << 16) | lo) |
           ((uint16_t)m77_r8((bank << 16) | (uint16_t)(lo + 1u)) << 8);
}

static void m77_w8(uint32_t addr, uint8_t v) {
    addr &= 0xFFFFFFu;
    if (addr < 0x000080u) { m77_io_w8((uint8_t)addr, v); return; }
    if (addr < 0x000800u) { g_iram[addr] = v; return; }
    if (addr >= 0x002000u && addr < 0x002800u) {
        uint32_t reg = (addr & 0x7FFu) >> 1;
        uint16_t w = psx_c352_r16(reg);
        if (addr & 1u) w = (uint16_t)((w & 0x00FFu) | ((uint16_t)v << 8));
        else           w = (uint16_t)((w & 0xFF00u) | v);
        psx_c352_w16(reg, w);
        g_c352_writes++;
        return;
    }
    if (addr >= 0x004000u && addr < 0x00C000u) {
        if (g_shared) g_shared[addr] = v;
        return;
    }
}

static void m77_w16(uint32_t addr, uint16_t v) {
    addr &= 0xFFFFFFu;
    if (addr >= 0x002000u && addr < 0x002800u) {
        psx_c352_w16((addr & 0x7FFu) >> 1, v);
        g_c352_writes++;
        return;
    }
    m77_w8(addr, (uint8_t)(v & 0xFFu));
    m77_w8(addr + 1u, (uint8_t)(v >> 8));
}

static inline uint8_t fetch8(void) {
    uint8_t v = m77_r8(((uint32_t)rPG << 16) | rPC);
    rPC++;
    return v;
}

static inline uint16_t fetch16(void) {
    uint16_t lo = fetch8();
    uint16_t hi = fetch8();
    return (uint16_t)(lo | (hi << 8));
}

static inline uint32_t fetch24(void) {
    uint32_t lo = fetch16();
    uint32_t hi = fetch8();
    return lo | (hi << 16);
}

static inline void push8(uint8_t v) {
    m77_w8(rS, v);
    rS--;
}

static inline uint8_t pull8(void) {
    rS++;
    return m77_r8(rS);
}

static inline void push16(uint16_t v) {
    push8((uint8_t)(v >> 8));
    push8((uint8_t)(v & 0xFFu));
}

static inline uint16_t pull16(void) {
    uint16_t lo = pull8();
    uint16_t hi = pull8();
    return (uint16_t)(lo | (hi << 8));
}

static inline int m8(void) { return (rP & M77_FLAG_M) != 0; }
static inline int x8(void) { return (rP & M77_FLAG_X) != 0; }

static inline uint16_t get_acc(void) {
    uint16_t v = g_use_b ? rB : rA;
    return m8() ? (uint16_t)(v & 0xFFu) : v;
}

static inline uint16_t get_x(void) { return x8() ? (uint16_t)(rX & 0xFFu) : rX; }
static inline uint16_t get_y(void) { return x8() ? (uint16_t)(rY & 0xFFu) : rY; }
static inline void set_x(uint16_t v) { rX = x8() ? (uint16_t)((rX & 0xFF00u) | (v & 0xFFu)) : v; }
static inline void set_y(uint16_t v) { rY = x8() ? (uint16_t)((rY & 0xFF00u) | (v & 0xFFu)) : v; }

static inline void set_acc(uint16_t v) {
    if (m8()) {
        if (g_use_b) rB = (uint16_t)((rB & 0xFF00u) | (v & 0xFFu));
        else         rA = (uint16_t)((rA & 0xFF00u) | (v & 0xFFu));
    } else {
        if (g_use_b) rB = v;
        else         rA = v;
    }
}

static inline void set_nz8(uint8_t v) {
    rP = (uint8_t)((rP & ~(M77_FLAG_N | M77_FLAG_Z)) |
                   (v == 0 ? M77_FLAG_Z : 0) |
                   (v & 0x80u ? M77_FLAG_N : 0));
}

static inline void set_nz16(uint16_t v) {
    rP = (uint8_t)((rP & ~(M77_FLAG_N | M77_FLAG_Z)) |
                   (v == 0 ? M77_FLAG_Z : 0) |
                   (v & 0x8000u ? M77_FLAG_N : 0));
}

static inline void set_nzm(uint16_t v) {
    if (m8()) set_nz8((uint8_t)(v & 0xFFu));
    else      set_nz16(v);
}

static inline void set_nzx(uint16_t v) {
    if (x8()) set_nz8((uint8_t)(v & 0xFFu));
    else      set_nz16(v);
}

static inline uint16_t rd_m(uint32_t addr) {
    return m8() ? (uint16_t)m77_r8(addr) : m77_r16(addr);
}

static inline void wr_m(uint32_t addr, uint16_t v) {
    if (m8()) m77_w8(addr, (uint8_t)(v & 0xFFu));
    else      m77_w16(addr, v);
}

/* Addressing mode helpers (M37710: X=1 uses low byte of X/Y while preserving high byte) */
static inline uint32_t ea_dp(void) { return (uint32_t)((rDPR + fetch8()) & 0xFFFFu); }
static inline uint32_t ea_dpx(void) { return (uint32_t)((rDPR + fetch8() + get_x()) & 0xFFFFu); }
static inline uint32_t ea_dpy(void) { return (uint32_t)((rDPR + fetch8() + get_y()) & 0xFFFFu); }
static inline uint32_t ea_abs(void) { return ((uint32_t)rDT << 16) | fetch16(); }
static inline uint32_t ea_absx(void) { return (((uint32_t)rDT << 16) + fetch16() + get_x()) & 0xFFFFFFu; }
static inline uint32_t ea_absy(void) { return (((uint32_t)rDT << 16) + fetch16() + get_y()) & 0xFFFFFFu; }
static inline uint32_t ea_long(void) { return fetch24(); }
static inline uint32_t ea_longx(void) { return (fetch24() + get_x()) & 0xFFFFFFu; }
static inline uint32_t ea_sr(void) { return (uint32_t)((rS + fetch8()) & 0xFFFFu); }

static inline uint32_t ea_ind_x(void) {
    uint16_t dp = (uint16_t)(rDPR + fetch8() + get_x());
    return ((uint32_t)rDT << 16) | m77_r16_wrap(0, dp);
}

static inline uint32_t ea_ind_y(void) {
    uint16_t dp = (uint16_t)(rDPR + fetch8());
    return ((((uint32_t)rDT << 16) | m77_r16_wrap(0, dp)) + get_y()) & 0xFFFFFFu;
}

static inline uint32_t ea_ind(void) {
    uint16_t dp = (uint16_t)(rDPR + fetch8());
    return ((uint32_t)rDT << 16) | m77_r16_wrap(0, dp);
}

static inline uint32_t ea_indl(void) {
    uint16_t dp = (uint16_t)(rDPR + fetch8());
    uint32_t lo = m77_r16_wrap(0, dp);
    uint32_t bk = m77_r8((uint16_t)(dp + 2u));
    return (bk << 16) | lo;
}

static inline uint32_t ea_indly(void) {
    return (ea_indl() + get_y()) & 0xFFFFFFu;
}

static inline uint32_t ea_sry(void) {
    uint16_t sp = (uint16_t)(rS + fetch8());
    return ((((uint32_t)rDT << 16) | m77_r16_wrap(0, sp)) + get_y()) & 0xFFFFFFu;
}

static void do_adc(uint16_t op) {
    uint16_t a = get_acc();
    uint32_t c = (rP & M77_FLAG_C) ? 1u : 0u;
    if (m8()) {
        uint8_t av = (uint8_t)a, ov = (uint8_t)op;
        uint32_t res;
        if (rP & M77_FLAG_D) {
            uint32_t lo = (av & 0x0Fu) + (ov & 0x0Fu) + c;
            if (lo > 9u) lo += 6u;
            res = (av & 0xF0u) + (ov & 0xF0u) + lo;
            if (res > 0x99u) res += 0x60u;
        } else {
            res = (uint32_t)av + ov + c;
        }
        uint8_t r8 = (uint8_t)(res & 0xFFu);
        int ovf = (~(av ^ ov) & (av ^ r8) & 0x80u) != 0;
        rP = (uint8_t)((rP & ~(M77_FLAG_C | M77_FLAG_V)) | (res > 0xFFu ? M77_FLAG_C : 0) | (ovf ? M77_FLAG_V : 0));
        set_acc(r8);
        set_nz8(r8);
    } else {
        uint32_t res;
        if (rP & M77_FLAG_D) {
            uint32_t t = (a & 0x000Fu) + (op & 0x000Fu) + c;
            if (t > 0x0009u) t += 0x0006u;
            uint32_t t1 = (a & 0x00F0u) + (op & 0x00F0u) + t;
            if (t1 > 0x0099u) t1 += 0x0060u;
            uint32_t t2 = (a & 0x0F00u) + (op & 0x0F00u) + t1;
            if (t2 > 0x0999u) t2 += 0x0600u;
            res = (a & 0xF000u) + (op & 0xF000u) + t2;
            if (res > 0x9999u) res += 0x6000u;
        } else {
            res = (uint32_t)a + op + c;
        }
        uint16_t r16 = (uint16_t)(res & 0xFFFFu);
        int ovf = (~(a ^ op) & (a ^ r16) & 0x8000u) != 0;
        rP = (uint8_t)((rP & ~(M77_FLAG_C | M77_FLAG_V)) | (res > 0xFFFFu ? M77_FLAG_C : 0) | (ovf ? M77_FLAG_V : 0));
        set_acc(r16);
        set_nz16(r16);
    }
}

static void do_sbc(uint16_t op) {
    uint16_t a = get_acc();
    uint32_t borrow = (rP & M77_FLAG_C) ? 0u : 1u;
    if (m8()) {
        uint8_t av = (uint8_t)a, ov = (uint8_t)op;
        int32_t res = (int32_t)av - (int32_t)ov - (int32_t)borrow;
        uint8_t r8 = (uint8_t)(res & 0xFF);
        int ovf = ((av ^ ov) & (av ^ r8) & 0x80u) != 0;
        rP = (uint8_t)((rP & ~(M77_FLAG_C | M77_FLAG_V)) | (res >= 0 ? M77_FLAG_C : 0) | (ovf ? M77_FLAG_V : 0));
        set_acc(r8);
        set_nz8(r8);
    } else {
        int32_t res = (int32_t)a - (int32_t)op - (int32_t)borrow;
        uint16_t r16 = (uint16_t)(res & 0xFFFF);
        int ovf = ((a ^ op) & (a ^ r16) & 0x8000u) != 0;
        rP = (uint8_t)((rP & ~(M77_FLAG_C | M77_FLAG_V)) | (res >= 0 ? M77_FLAG_C : 0) | (ovf ? M77_FLAG_V : 0));
        set_acc(r16);
        set_nz16(r16);
    }
}

static void do_cmp(uint16_t reg, uint16_t op, int is8) {
    if (is8) {
        int32_t res = (int32_t)(reg & 0xFFu) - (int32_t)(op & 0xFFu);
        rP = (uint8_t)((rP & ~M77_FLAG_C) | (res >= 0 ? M77_FLAG_C : 0));
        set_nz8((uint8_t)(res & 0xFF));
    } else {
        int32_t res = (int32_t)reg - (int32_t)op;
        rP = (uint8_t)((rP & ~M77_FLAG_C) | (res >= 0 ? M77_FLAG_C : 0));
        set_nz16((uint16_t)(res & 0xFFFF));
    }
}

static uint16_t do_asl(uint16_t v) {
    if (m8()) {
        uint8_t b = (uint8_t)v;
        rP = (uint8_t)((rP & ~M77_FLAG_C) | ((b & 0x80u) ? M77_FLAG_C : 0));
        b <<= 1;
        set_nz8(b);
        return b;
    }
    rP = (uint8_t)((rP & ~M77_FLAG_C) | ((v & 0x8000u) ? M77_FLAG_C : 0));
    v <<= 1;
    set_nz16(v);
    return v;
}

static uint16_t do_lsr(uint16_t v) {
    if (m8()) {
        uint8_t b = (uint8_t)v;
        rP = (uint8_t)((rP & ~M77_FLAG_C) | ((b & 1u) ? M77_FLAG_C : 0));
        b >>= 1;
        set_nz8(b);
        return b;
    }
    rP = (uint8_t)((rP & ~M77_FLAG_C) | ((v & 1u) ? M77_FLAG_C : 0));
    v >>= 1;
    set_nz16(v);
    return v;
}

static uint16_t do_rol(uint16_t v) {
    uint16_t c = (rP & M77_FLAG_C) ? 1u : 0u;
    if (m8()) {
        uint8_t b = (uint8_t)v;
        rP = (uint8_t)((rP & ~M77_FLAG_C) | ((b & 0x80u) ? M77_FLAG_C : 0));
        b = (uint8_t)((b << 1) | c);
        set_nz8(b);
        return b;
    }
    rP = (uint8_t)((rP & ~M77_FLAG_C) | ((v & 0x8000u) ? M77_FLAG_C : 0));
    v = (uint16_t)((v << 1) | c);
    set_nz16(v);
    return v;
}

static uint16_t do_ror(uint16_t v) {
    uint16_t c = (rP & M77_FLAG_C) ? 1u : 0u;
    if (m8()) {
        uint8_t b = (uint8_t)v;
        rP = (uint8_t)((rP & ~M77_FLAG_C) | ((b & 1u) ? M77_FLAG_C : 0));
        b = (uint8_t)((b >> 1) | (c << 7));
        set_nz8(b);
        return b;
    }
    rP = (uint8_t)((rP & ~M77_FLAG_C) | ((v & 1u) ? M77_FLAG_C : 0));
    v = (uint16_t)((v >> 1) | (c << 15));
    set_nz16(v);
    return v;
}

static void do_mpy(uint16_t op) {
    if (m8()) {
        uint16_t prod = (uint16_t)(rA & 0xFFu) * (uint16_t)(op & 0xFFu);
        rA = (uint16_t)((rA & 0xFF00u) | (prod & 0xFFu));
        rB = (uint16_t)((rB & 0xFF00u) | (prod >> 8));
        set_nz8((uint8_t)(prod & 0xFFu));
    } else {
        uint32_t prod = (uint32_t)rA * (uint32_t)op;
        rA = (uint16_t)(prod & 0xFFFFu);
        rB = (uint16_t)(prod >> 16);
        set_nz16(rA);
    }
}

static void do_div(uint16_t op) {
    if (m8()) {
        uint16_t num = (uint16_t)(((rB & 0xFFu) << 8) | (rA & 0xFFu));
        uint8_t den = (uint8_t)(op & 0xFFu);
        if (den == 0 || (num / den) > 0xFFu) {
            rP |= M77_FLAG_V;
            return;
        }
        uint8_t q = (uint8_t)(num / den);
        uint8_t r = (uint8_t)(num % den);
        rA = (uint16_t)((rA & 0xFF00u) | q);
        rB = (uint16_t)((rB & 0xFF00u) | r);
        rP = (uint8_t)(rP & ~M77_FLAG_V);
        set_nz8(q);
    } else {
        uint32_t num = ((uint32_t)rB << 16) | rA;
        if (op == 0 || (num / op) > 0xFFFFu) {
            rP |= M77_FLAG_V;
            return;
        }
        rA = (uint16_t)(num / op);
        rB = (uint16_t)(num % op);
        rP = (uint8_t)(rP & ~M77_FLAG_V);
        set_nz16(rA);
    }
}

static void m77_take_irq(uint16_t vec_addr, uint8_t new_ipl) {
    /* M37710 pushes 24-bit return PC (PG, PC) and 16-bit PS (IPL, P) */
    push8(rPG);
    push16(rPC);
    push8(rIPL);
    push8(rP);
    rP |= M77_FLAG_I;
    rIPL = new_ipl;
    rPG = 0;
    rPC = m77_r16(vec_addr);
    g_waiting = 0;
}

static int exec_prefix89(void) {
    uint8_t sub = fetch8();
    switch (sub) {
        case 0xC2: /* LDT #imm8 */
            rDT = fetch8();
            return 4;
        case 0x28: { /* XAB: exchange A and B */
            if (m8()) {
                uint8_t ta = (uint8_t)(rA & 0xFFu), tb = (uint8_t)(rB & 0xFFu);
                rA = (uint16_t)((rA & 0xFF00u) | tb);
                rB = (uint16_t)((rB & 0xFF00u) | ta);
                set_nz8(tb);
            } else {
                uint16_t t = rA; rA = rB; rB = t;
                set_nz16(rA);
            }
            return 4;
        }
        case 0x49: { /* RLA #imm: rotate A left by imm bits */
            uint16_t cnt = m8() ? fetch8() : fetch16();
            if (m8()) {
                unsigned s = (unsigned)(cnt & 7u);
                uint8_t a = (uint8_t)(rA & 0xFFu);
                if (s) a = (uint8_t)((a << s) | (a >> (8u - s)));
                rA = (uint16_t)((rA & 0xFF00u) | a);
                set_nz8(a);
            } else {
                unsigned s = (unsigned)(cnt & 15u);
                if (s) rA = (uint16_t)((rA << s) | (rA >> (16u - s)));
                set_nz16(rA);
            }
            return 6;
        }
        /* MPY */
        case 0x01: do_mpy(rd_m(ea_ind_x())); return 20;
        case 0x03: do_mpy(rd_m(ea_sr()));    return 20;
        case 0x05: do_mpy(rd_m(ea_dp()));    return 20;
        case 0x07: do_mpy(rd_m(ea_indl()));  return 20;
        case 0x09: do_mpy(m8() ? fetch8() : fetch16()); return 20;
        case 0x0D: do_mpy(rd_m(ea_abs()));   return 20;
        case 0x0F: do_mpy(rd_m(ea_long()));  return 20;
        case 0x11: do_mpy(rd_m(ea_ind_y())); return 20;
        case 0x12: do_mpy(rd_m(ea_ind()));   return 20;
        case 0x13: do_mpy(rd_m(ea_sry()));   return 20;
        case 0x15: do_mpy(rd_m(ea_dpx()));   return 20;
        case 0x17: do_mpy(rd_m(ea_indly())); return 20;
        case 0x19: do_mpy(rd_m(ea_absy()));  return 20;
        case 0x1D: do_mpy(rd_m(ea_absx()));  return 20;
        case 0x1F: do_mpy(rd_m(ea_longx())); return 20;
        /* DIV */
        case 0x21: do_div(rd_m(ea_ind_x())); return 24;
        case 0x23: do_div(rd_m(ea_sr()));    return 24;
        case 0x25: do_div(rd_m(ea_dp()));    return 24;
        case 0x27: do_div(rd_m(ea_indl()));  return 24;
        case 0x29: do_div(m8() ? fetch8() : fetch16()); return 24;
        case 0x2D: do_div(rd_m(ea_abs()));   return 24;
        case 0x2F: do_div(rd_m(ea_long()));  return 24;
        case 0x31: do_div(rd_m(ea_ind_y())); return 24;
        case 0x32: do_div(rd_m(ea_ind()));   return 24;
        case 0x33: do_div(rd_m(ea_sry()));   return 24;
        case 0x35: do_div(rd_m(ea_dpx()));   return 24;
        case 0x37: do_div(rd_m(ea_indly())); return 24;
        case 0x39: do_div(rd_m(ea_absy()));  return 24;
        case 0x3D: do_div(rd_m(ea_absx()));  return 24;
        case 0x3F: do_div(rd_m(ea_longx())); return 24;
        /* SXY / EXTS / misc */
        case 0x86: { /* SXY? fallback log */
            g_unimpl++;
            if (g_unimpl_logs++ < 40) {
                printf("[M37710-UNIMPL] PC=%06X op=89 %02X P=%02X\n", (uint32_t)(pc24() - 2u), sub, rP);
                fflush(stdout);
            }
            return 4;
        }
        default:
            g_unimpl++;
            if (g_unimpl_logs++ < 40) {
                printf("[M37710-UNIMPL] PC=%06X op=89 %02X P=%02X\n", (uint32_t)(pc24() - 2u), sub, rP);
                fflush(stdout);
            }
            return 4;
    }
}

static int m77_step_one(void) {
    uint32_t op_pc = pc24();
    uint8_t op = fetch8();
    g_use_b = 0;

    if (op == 0x42u) {
        g_use_b = 1;
        op = fetch8();
    }
    if (op == 0x89u) {
        g_insns++;
        return exec_prefix89();
    }

    g_insns++;
    switch (op) {
        case 0x00: /* BRK */
            fetch8();
            m77_take_irq(0xFFFCu, rIPL);
            return 8;
        case 0xEA: /* NOP */
            return 2;
        case 0xCB: /* WAI / WIT */
            g_waiting = 1;
            return 3;
        case 0xDB: /* STP */
            g_waiting = 1;
            return 3;
        case 0x18: rP &= (uint8_t)~M77_FLAG_C; return 2; /* CLC */
        case 0x38: rP |= M77_FLAG_C; return 2;           /* SEC */
        case 0x58: rP &= (uint8_t)~M77_FLAG_I; return 2; /* CLI */
        case 0x78: rP |= M77_FLAG_I; return 2;           /* SEI */
        case 0xB8: rP &= (uint8_t)~M77_FLAG_V; return 2; /* CLV */
        case 0xD8: rP &= (uint8_t)~M77_FLAG_M; return 2; /* CLM (16-bit M) */
        case 0xF8: rP |= M77_FLAG_M; return 2;           /* SEM (8-bit M) */
        case 0xC2: /* CLP #imm8 (M37710 preserves X/Y high bytes) */
            rP &= (uint8_t)~fetch8();
            return 3;
        case 0xE2: /* SEP #imm8 (M37710 preserves X/Y high bytes) */
            rP |= fetch8();
            return 3;
        /* Flag branches */
        case 0x10: { int8_t r = (int8_t)fetch8(); if (!(rP & M77_FLAG_N)) { rPC = (uint16_t)(rPC + r); return 3; } return 2; } /* BPL */
        case 0x30: { int8_t r = (int8_t)fetch8(); if ( (rP & M77_FLAG_N)) { rPC = (uint16_t)(rPC + r); return 3; } return 2; } /* BMI */
        case 0x50: { int8_t r = (int8_t)fetch8(); if (!(rP & M77_FLAG_V)) { rPC = (uint16_t)(rPC + r); return 3; } return 2; } /* BVC */
        case 0x70: { int8_t r = (int8_t)fetch8(); if ( (rP & M77_FLAG_V)) { rPC = (uint16_t)(rPC + r); return 3; } return 2; } /* BVS */
        case 0x80: { int8_t r = (int8_t)fetch8(); rPC = (uint16_t)(rPC + r); return 3; } /* BRA */
        case 0x82: { int16_t r = (int16_t)fetch16(); rPC = (uint16_t)(rPC + r); return 4; } /* BRL */
        case 0x90: { int8_t r = (int8_t)fetch8(); if (!(rP & M77_FLAG_C)) { rPC = (uint16_t)(rPC + r); return 3; } return 2; } /* BCC */
        case 0xB0: { int8_t r = (int8_t)fetch8(); if ( (rP & M77_FLAG_C)) { rPC = (uint16_t)(rPC + r); return 3; } return 2; } /* BCS */
        case 0xD0: { int8_t r = (int8_t)fetch8(); if (!(rP & M77_FLAG_Z)) { rPC = (uint16_t)(rPC + r); return 3; } return 2; } /* BNE */
        case 0xF0: { int8_t r = (int8_t)fetch8(); if ( (rP & M77_FLAG_Z)) { rPC = (uint16_t)(rPC + r); return 3; } return 2; } /* BEQ */

        /* M37710 Bit ops: SEB (04/0C), CLB (14/1C), BBS (24/2C), BBC (34/3C) */
        case 0x04: { uint32_t ea = ea_dp(); uint16_t im = m8() ? fetch8() : fetch16(); wr_m(ea, (uint16_t)(rd_m(ea) | im)); return 5; }
        case 0x0C: { uint32_t ea = ea_abs(); uint16_t im = m8() ? fetch8() : fetch16(); wr_m(ea, (uint16_t)(rd_m(ea) | im)); return 6; }
        case 0x14: { uint32_t ea = ea_dp(); uint16_t im = m8() ? fetch8() : fetch16(); wr_m(ea, (uint16_t)(rd_m(ea) & ~im)); return 5; }
        case 0x1C: { uint32_t ea = ea_abs(); uint16_t im = m8() ? fetch8() : fetch16(); wr_m(ea, (uint16_t)(rd_m(ea) & ~im)); return 6; }
        case 0x24: { uint32_t ea = ea_dp(); uint16_t im = m8() ? fetch8() : fetch16(); int8_t rel = (int8_t)fetch8(); if (rd_m(ea) & im) rPC = (uint16_t)(rPC + rel); return 6; }
        case 0x2C: { uint32_t ea = ea_abs(); uint16_t im = m8() ? fetch8() : fetch16(); int8_t rel = (int8_t)fetch8(); if (rd_m(ea) & im) rPC = (uint16_t)(rPC + rel); return 7; }
        case 0x34: { uint32_t ea = ea_dp(); uint16_t im = m8() ? fetch8() : fetch16(); int8_t rel = (int8_t)fetch8(); if (!(rd_m(ea) & im)) rPC = (uint16_t)(rPC + rel); return 6; }
        case 0x3C: { uint32_t ea = ea_abs(); uint16_t im = m8() ? fetch8() : fetch16(); int8_t rel = (int8_t)fetch8(); if (!(rd_m(ea) & im)) rPC = (uint16_t)(rPC + rel); return 7; }

        /* M37710 LDM #imm, mem (64 dp, 74 dp,X, 9C abs, 9E abs,X) */
        case 0x64: { uint32_t ea = ea_dp(); uint16_t im = m8() ? fetch8() : fetch16(); wr_m(ea, im); return 4; }
        case 0x74: { uint32_t ea = ea_dpx(); uint16_t im = m8() ? fetch8() : fetch16(); wr_m(ea, im); return 5; }
        case 0x9C: { uint32_t ea = ea_abs(); uint16_t im = m8() ? fetch8() : fetch16(); wr_m(ea, im); return 5; }
        case 0x9E: { uint32_t ea = ea_absx(); uint16_t im = m8() ? fetch8() : fetch16(); wr_m(ea, im); return 6; }

        /* Stack */
        case 0x08: push8(rIPL); push8(rP); return 4; /* PHP (M37710 16-bit PS) */
        case 0x28: rP = pull8(); rIPL = pull8(); return 5; /* PLP */
        case 0x48: if (m8()) push8((uint8_t)get_acc()); else push16(get_acc()); return 3; /* PHA/PHB */
        case 0x68: { uint16_t v = m8() ? (uint16_t)pull8() : pull16(); set_acc(v); set_nzm(v); return 4; } /* PLA/PLB */
        case 0x5A: if (x8()) push8((uint8_t)rY); else push16(rY); return 3; /* PHY */
        case 0x7A: { uint16_t v = x8() ? (uint16_t)pull8() : pull16(); set_y(v); set_nzx(v); return 4; } /* PLY */
        case 0xDA: if (x8()) push8((uint8_t)rX); else push16(rX); return 3; /* PHX */
        case 0xFA: { uint16_t v = x8() ? (uint16_t)pull8() : pull16(); set_x(v); set_nzx(v); return 4; } /* PLX */
        case 0x0B: push16(rDPR); return 4; /* PHD */
        case 0x2B: rDPR = pull16(); set_nz16(rDPR); return 5; /* PLD */
        case 0x4B: push8(rPG); return 3; /* PHG */
        case 0x8B: push8(rDT); return 3; /* PHT */
        case 0xAB: rDT = pull8(); set_nz8(rDT); return 4; /* PLT */
        case 0x62: { int16_t rel = (int16_t)fetch16(); push16((uint16_t)(rPC + rel)); return 6; } /* PER */
        case 0xD4: { uint32_t ea = ea_dp(); push16(m77_r16(ea)); return 6; } /* PEI */
        case 0xF4: push16(fetch16()); return 5; /* PEA */

        /* Transfers (M37710: X=1 preserves X/Y high bytes; full 16-bit when target is 16-bit) */
        case 0x1B: rS = g_use_b ? rB : rA; return 2; /* TAS/TBS */
        case 0x3B: if (g_use_b) rB = rS; else rA = rS; set_nz16(rS); return 2; /* TSA/TSB */
        case 0x5B: rDPR = g_use_b ? rB : rA; set_nz16(rDPR); return 2; /* TAD/TBD */
        case 0x7B: if (g_use_b) rB = rDPR; else rA = rDPR; set_nz16(rDPR); return 2; /* TDA/TDB */
        case 0x9B: { uint16_t v = get_x(); set_y(v); set_nzx(v); return 2; } /* TXY */
        case 0xBB: { uint16_t v = get_y(); set_x(v); set_nzx(v); return 2; } /* TYX */
        case 0x8A: { uint16_t v = get_x(); set_acc(v); set_nzm(get_acc()); return 2; } /* TXA/TXB */
        case 0x98: { uint16_t v = get_y(); set_acc(v); set_nzm(get_acc()); return 2; } /* TYA/TYB */
        case 0xAA: { uint16_t src = g_use_b ? rB : rA; set_x(src); set_nzx(get_x()); return 2; } /* TAX/TBX */
        case 0xA8: { uint16_t src = g_use_b ? rB : rA; set_y(src); set_nzx(get_y()); return 2; } /* TAY/TBY */
        case 0x9A: rS = get_x(); return 2; /* TXS */
        case 0xBA: set_x(rS); set_nzx(get_x()); return 2; /* TSX */

        /* Jumps / Calls / Returns */
        case 0x4C: rPC = fetch16(); return 3; /* JMP abs */
        case 0x5C: { uint32_t a = fetch24(); rPG = (uint8_t)(a >> 16); rPC = (uint16_t)a; return 4; } /* JML */
        case 0x6C: { uint16_t ptr = fetch16(); rPC = m77_r16_wrap(0, ptr); return 5; } /* JMP (abs) */
        case 0x7C: { uint16_t ptr = (uint16_t)(fetch16() + get_x()); rPC = m77_r16_wrap(rPG, ptr); return 6; } /* JMP (abs,X) */
        case 0xDC: { uint16_t ptr = fetch16(); uint16_t lo = m77_r16_wrap(0, ptr); rPG = m77_r8((uint16_t)(ptr + 2u)); rPC = lo; return 6; } /* JML [abs] */
        case 0x20: { uint16_t tgt = fetch16(); push16(rPC); rPC = tgt; return 6; } /* JSR abs (M37710 pushes next PC) */
        case 0x22: { uint32_t tgt = fetch24(); push8(rPG); push16(rPC); rPG = (uint8_t)(tgt >> 16); rPC = (uint16_t)tgt; return 8; } /* JSL */
        case 0xFC: { uint16_t ptr = (uint16_t)(fetch16() + get_x()); push16(rPC); rPC = m77_r16_wrap(rPG, ptr); return 8; } /* JSR (abs,X) */
        case 0x60: rPC = pull16(); return 6; /* RTS (M37710 pulls exact PC) */
        case 0x6B: { rPC = pull16(); rPG = pull8(); return 6; } /* RTL */
        case 0x40: { rP = pull8(); rIPL = pull8(); rPC = pull16(); rPG = pull8(); return 8; } /* RTI (M37710 16-bit PS) */

        /* INC / DEC */
        case 0x1A: { uint16_t v = (uint16_t)(get_acc() - 1u); set_acc(v); set_nzm(get_acc()); return 2; } /* DEA (M37710: 0x1A = DEC A) */
        case 0x3A: { uint16_t v = (uint16_t)(get_acc() + 1u); set_acc(v); set_nzm(get_acc()); return 2; } /* INA (M37710: 0x3A = INC A) */
        case 0xE8: { uint16_t v = (uint16_t)(get_x() + 1u); set_x(v); set_nzx(get_x()); return 2; } /* INX */
        case 0xCA: { uint16_t v = (uint16_t)(get_x() - 1u); set_x(v); set_nzx(get_x()); return 2; } /* DEX */
        case 0xC8: { uint16_t v = (uint16_t)(get_y() + 1u); set_y(v); set_nzx(get_y()); return 2; } /* INY */
        case 0x88: { uint16_t v = (uint16_t)(get_y() - 1u); set_y(v); set_nzx(get_y()); return 2; } /* DEY */
        case 0xE6: { uint32_t ea = ea_dp();   uint16_t v = (uint16_t)(rd_m(ea) + 1u); wr_m(ea, v); set_nzm(v); return 5; }
        case 0xF6: { uint32_t ea = ea_dpx();  uint16_t v = (uint16_t)(rd_m(ea) + 1u); wr_m(ea, v); set_nzm(v); return 6; }
        case 0xEE: { uint32_t ea = ea_abs();  uint16_t v = (uint16_t)(rd_m(ea) + 1u); wr_m(ea, v); set_nzm(v); return 6; }
        case 0xFE: { uint32_t ea = ea_absx(); uint16_t v = (uint16_t)(rd_m(ea) + 1u); wr_m(ea, v); set_nzm(v); return 7; }
        case 0xC6: { uint32_t ea = ea_dp();   uint16_t v = (uint16_t)(rd_m(ea) - 1u); wr_m(ea, v); set_nzm(v); return 5; }
        case 0xD6: { uint32_t ea = ea_dpx();  uint16_t v = (uint16_t)(rd_m(ea) - 1u); wr_m(ea, v); set_nzm(v); return 6; }
        case 0xCE: { uint32_t ea = ea_abs();  uint16_t v = (uint16_t)(rd_m(ea) - 1u); wr_m(ea, v); set_nzm(v); return 6; }
        case 0xDE: { uint32_t ea = ea_absx(); uint16_t v = (uint16_t)(rd_m(ea) - 1u); wr_m(ea, v); set_nzm(v); return 7; }

        /* Shifts / Rotates */
        case 0x0A: set_acc(do_asl(get_acc())); return 2;
        case 0x06: { uint32_t ea = ea_dp();   wr_m(ea, do_asl(rd_m(ea))); return 5; }
        case 0x16: { uint32_t ea = ea_dpx();  wr_m(ea, do_asl(rd_m(ea))); return 6; }
        case 0x0E: { uint32_t ea = ea_abs();  wr_m(ea, do_asl(rd_m(ea))); return 6; }
        case 0x1E: { uint32_t ea = ea_absx(); wr_m(ea, do_asl(rd_m(ea))); return 7; }
        case 0x4A: set_acc(do_lsr(get_acc())); return 2;
        case 0x46: { uint32_t ea = ea_dp();   wr_m(ea, do_lsr(rd_m(ea))); return 5; }
        case 0x56: { uint32_t ea = ea_dpx();  wr_m(ea, do_lsr(rd_m(ea))); return 6; }
        case 0x4E: { uint32_t ea = ea_abs();  wr_m(ea, do_lsr(rd_m(ea))); return 6; }
        case 0x5E: { uint32_t ea = ea_absx(); wr_m(ea, do_lsr(rd_m(ea))); return 7; }
        case 0x2A: set_acc(do_rol(get_acc())); return 2;
        case 0x26: { uint32_t ea = ea_dp();   wr_m(ea, do_rol(rd_m(ea))); return 5; }
        case 0x36: { uint32_t ea = ea_dpx();  wr_m(ea, do_rol(rd_m(ea))); return 6; }
        case 0x2E: { uint32_t ea = ea_abs();  wr_m(ea, do_rol(rd_m(ea))); return 6; }
        case 0x3E: { uint32_t ea = ea_absx(); wr_m(ea, do_rol(rd_m(ea))); return 7; }
        case 0x6A: set_acc(do_ror(get_acc())); return 2;
        case 0x66: { uint32_t ea = ea_dp();   wr_m(ea, do_ror(rd_m(ea))); return 5; }
        case 0x76: { uint32_t ea = ea_dpx();  wr_m(ea, do_ror(rd_m(ea))); return 6; }
        case 0x6E: { uint32_t ea = ea_abs();  wr_m(ea, do_ror(rd_m(ea))); return 6; }
        case 0x7E: { uint32_t ea = ea_absx(); wr_m(ea, do_ror(rd_m(ea))); return 7; }

        /* ORA */
        case 0x01: set_acc((uint16_t)(get_acc() | rd_m(ea_ind_x()))); set_nzm(get_acc()); return 6;
        case 0x03: set_acc((uint16_t)(get_acc() | rd_m(ea_sr())));    set_nzm(get_acc()); return 4;
        case 0x05: set_acc((uint16_t)(get_acc() | rd_m(ea_dp())));    set_nzm(get_acc()); return 3;
        case 0x07: set_acc((uint16_t)(get_acc() | rd_m(ea_indl())));  set_nzm(get_acc()); return 6;
        case 0x09: set_acc((uint16_t)(get_acc() | (m8() ? fetch8() : fetch16()))); set_nzm(get_acc()); return 2;
        case 0x0D: set_acc((uint16_t)(get_acc() | rd_m(ea_abs())));   set_nzm(get_acc()); return 4;
        case 0x0F: set_acc((uint16_t)(get_acc() | rd_m(ea_long())));  set_nzm(get_acc()); return 5;
        case 0x11: set_acc((uint16_t)(get_acc() | rd_m(ea_ind_y()))); set_nzm(get_acc()); return 5;
        case 0x12: set_acc((uint16_t)(get_acc() | rd_m(ea_ind())));   set_nzm(get_acc()); return 5;
        case 0x13: set_acc((uint16_t)(get_acc() | rd_m(ea_sry())));   set_nzm(get_acc()); return 7;
        case 0x15: set_acc((uint16_t)(get_acc() | rd_m(ea_dpx())));   set_nzm(get_acc()); return 4;
        case 0x17: set_acc((uint16_t)(get_acc() | rd_m(ea_indly()))); set_nzm(get_acc()); return 6;
        case 0x19: set_acc((uint16_t)(get_acc() | rd_m(ea_absy())));  set_nzm(get_acc()); return 4;
        case 0x1D: set_acc((uint16_t)(get_acc() | rd_m(ea_absx())));  set_nzm(get_acc()); return 4;
        case 0x1F: set_acc((uint16_t)(get_acc() | rd_m(ea_longx()))); set_nzm(get_acc()); return 5;

        /* AND */
        case 0x21: set_acc((uint16_t)(get_acc() & rd_m(ea_ind_x()))); set_nzm(get_acc()); return 6;
        case 0x23: set_acc((uint16_t)(get_acc() & rd_m(ea_sr())));    set_nzm(get_acc()); return 4;
        case 0x25: set_acc((uint16_t)(get_acc() & rd_m(ea_dp())));    set_nzm(get_acc()); return 3;
        case 0x27: set_acc((uint16_t)(get_acc() & rd_m(ea_indl())));  set_nzm(get_acc()); return 6;
        case 0x29: set_acc((uint16_t)(get_acc() & (m8() ? fetch8() : fetch16()))); set_nzm(get_acc()); return 2;
        case 0x2D: set_acc((uint16_t)(get_acc() & rd_m(ea_abs())));   set_nzm(get_acc()); return 4;
        case 0x2F: set_acc((uint16_t)(get_acc() & rd_m(ea_long())));  set_nzm(get_acc()); return 5;
        case 0x31: set_acc((uint16_t)(get_acc() & rd_m(ea_ind_y()))); set_nzm(get_acc()); return 5;
        case 0x32: set_acc((uint16_t)(get_acc() & rd_m(ea_ind())));   set_nzm(get_acc()); return 5;
        case 0x33: set_acc((uint16_t)(get_acc() & rd_m(ea_sry())));   set_nzm(get_acc()); return 7;
        case 0x35: set_acc((uint16_t)(get_acc() & rd_m(ea_dpx())));   set_nzm(get_acc()); return 4;
        case 0x37: set_acc((uint16_t)(get_acc() & rd_m(ea_indly()))); set_nzm(get_acc()); return 6;
        case 0x39: set_acc((uint16_t)(get_acc() & rd_m(ea_absy())));  set_nzm(get_acc()); return 4;
        case 0x3D: set_acc((uint16_t)(get_acc() & rd_m(ea_absx())));  set_nzm(get_acc()); return 4;
        case 0x3F: set_acc((uint16_t)(get_acc() & rd_m(ea_longx()))); set_nzm(get_acc()); return 5;

        /* EOR */
        case 0x41: set_acc((uint16_t)(get_acc() ^ rd_m(ea_ind_x()))); set_nzm(get_acc()); return 6;
        case 0x43: set_acc((uint16_t)(get_acc() ^ rd_m(ea_sr())));    set_nzm(get_acc()); return 4;
        case 0x45: set_acc((uint16_t)(get_acc() ^ rd_m(ea_dp())));    set_nzm(get_acc()); return 3;
        case 0x47: set_acc((uint16_t)(get_acc() ^ rd_m(ea_indl())));  set_nzm(get_acc()); return 6;
        case 0x49: set_acc((uint16_t)(get_acc() ^ (m8() ? fetch8() : fetch16()))); set_nzm(get_acc()); return 2;
        case 0x4D: set_acc((uint16_t)(get_acc() ^ rd_m(ea_abs())));   set_nzm(get_acc()); return 4;
        case 0x4F: set_acc((uint16_t)(get_acc() ^ rd_m(ea_long())));  set_nzm(get_acc()); return 5;
        case 0x51: set_acc((uint16_t)(get_acc() ^ rd_m(ea_ind_y()))); set_nzm(get_acc()); return 5;
        case 0x52: set_acc((uint16_t)(get_acc() ^ rd_m(ea_ind())));   set_nzm(get_acc()); return 5;
        case 0x53: set_acc((uint16_t)(get_acc() ^ rd_m(ea_sry())));   set_nzm(get_acc()); return 7;
        case 0x55: set_acc((uint16_t)(get_acc() ^ rd_m(ea_dpx())));   set_nzm(get_acc()); return 4;
        case 0x57: set_acc((uint16_t)(get_acc() ^ rd_m(ea_indly()))); set_nzm(get_acc()); return 6;
        case 0x59: set_acc((uint16_t)(get_acc() ^ rd_m(ea_absy())));  set_nzm(get_acc()); return 4;
        case 0x5D: set_acc((uint16_t)(get_acc() ^ rd_m(ea_absx())));  set_nzm(get_acc()); return 4;
        case 0x5F: set_acc((uint16_t)(get_acc() ^ rd_m(ea_longx()))); set_nzm(get_acc()); return 5;

        /* ADC */
        case 0x61: do_adc(rd_m(ea_ind_x())); return 6;
        case 0x63: do_adc(rd_m(ea_sr()));    return 4;
        case 0x65: do_adc(rd_m(ea_dp()));    return 3;
        case 0x67: do_adc(rd_m(ea_indl()));  return 6;
        case 0x69: do_adc(m8() ? fetch8() : fetch16()); return 2;
        case 0x6D: do_adc(rd_m(ea_abs()));   return 4;
        case 0x6F: do_adc(rd_m(ea_long()));  return 5;
        case 0x71: do_adc(rd_m(ea_ind_y())); return 5;
        case 0x72: do_adc(rd_m(ea_ind()));   return 5;
        case 0x73: do_adc(rd_m(ea_sry()));   return 7;
        case 0x75: do_adc(rd_m(ea_dpx()));   return 4;
        case 0x77: do_adc(rd_m(ea_indly())); return 6;
        case 0x79: do_adc(rd_m(ea_absy()));  return 4;
        case 0x7D: do_adc(rd_m(ea_absx()));  return 4;
        case 0x7F: do_adc(rd_m(ea_longx())); return 5;

        /* STA */
        case 0x81: wr_m(ea_ind_x(), get_acc()); return 6;
        case 0x83: wr_m(ea_sr(),    get_acc()); return 4;
        case 0x85: wr_m(ea_dp(),    get_acc()); return 3;
        case 0x87: wr_m(ea_indl(),  get_acc()); return 6;
        case 0x8D: wr_m(ea_abs(),   get_acc()); return 4;
        case 0x8F: wr_m(ea_long(),  get_acc()); return 5;
        case 0x91: wr_m(ea_ind_y(), get_acc()); return 6;
        case 0x92: wr_m(ea_ind(),   get_acc()); return 5;
        case 0x93: wr_m(ea_sry(),   get_acc()); return 7;
        case 0x95: wr_m(ea_dpx(),   get_acc()); return 4;
        case 0x97: wr_m(ea_indly(), get_acc()); return 6;
        case 0x99: wr_m(ea_absy(),  get_acc()); return 5;
        case 0x9D: wr_m(ea_absx(),  get_acc()); return 5;
        case 0x9F: wr_m(ea_longx(), get_acc()); return 5;

        /* LDA */
        case 0xA1: set_acc(rd_m(ea_ind_x())); set_nzm(get_acc()); return 6;
        case 0xA3: set_acc(rd_m(ea_sr()));    set_nzm(get_acc()); return 4;
        case 0xA5: set_acc(rd_m(ea_dp()));    set_nzm(get_acc()); return 3;
        case 0xA7: set_acc(rd_m(ea_indl()));  set_nzm(get_acc()); return 6;
        case 0xA9: set_acc(m8() ? fetch8() : fetch16()); set_nzm(get_acc()); return 2;
        case 0xAD: set_acc(rd_m(ea_abs()));   set_nzm(get_acc()); return 4;
        case 0xAF: set_acc(rd_m(ea_long()));  set_nzm(get_acc()); return 5;
        case 0xB1: set_acc(rd_m(ea_ind_y())); set_nzm(get_acc()); return 5;
        case 0xB2: set_acc(rd_m(ea_ind()));   set_nzm(get_acc()); return 5;
        case 0xB3: set_acc(rd_m(ea_sry()));   set_nzm(get_acc()); return 7;
        case 0xB5: set_acc(rd_m(ea_dpx()));   set_nzm(get_acc()); return 4;
        case 0xB7: set_acc(rd_m(ea_indly())); set_nzm(get_acc()); return 6;
        case 0xB9: set_acc(rd_m(ea_absy()));  set_nzm(get_acc()); return 4;
        case 0xBD: set_acc(rd_m(ea_absx()));  set_nzm(get_acc()); return 4;
        case 0xBF: set_acc(rd_m(ea_longx())); set_nzm(get_acc()); return 5;

        /* CMP */
        case 0xC1: do_cmp(get_acc(), rd_m(ea_ind_x()), m8()); return 6;
        case 0xC3: do_cmp(get_acc(), rd_m(ea_sr()),    m8()); return 4;
        case 0xC5: do_cmp(get_acc(), rd_m(ea_dp()),    m8()); return 3;
        case 0xC7: do_cmp(get_acc(), rd_m(ea_indl()),  m8()); return 6;
        case 0xC9: do_cmp(get_acc(), m8() ? fetch8() : fetch16(), m8()); return 2;
        case 0xCD: do_cmp(get_acc(), rd_m(ea_abs()),   m8()); return 4;
        case 0xCF: do_cmp(get_acc(), rd_m(ea_long()),  m8()); return 5;
        case 0xD1: do_cmp(get_acc(), rd_m(ea_ind_y()), m8()); return 5;
        case 0xD2: do_cmp(get_acc(), rd_m(ea_ind()),   m8()); return 5;
        case 0xD3: do_cmp(get_acc(), rd_m(ea_sry()),   m8()); return 7;
        case 0xD5: do_cmp(get_acc(), rd_m(ea_dpx()),   m8()); return 4;
        case 0xD7: do_cmp(get_acc(), rd_m(ea_indly()), m8()); return 6;
        case 0xD9: do_cmp(get_acc(), rd_m(ea_absy()),  m8()); return 4;
        case 0xDD: do_cmp(get_acc(), rd_m(ea_absx()),  m8()); return 4;
        case 0xDF: do_cmp(get_acc(), rd_m(ea_longx()), m8()); return 5;

        /* SBC */
        case 0xE1: do_sbc(rd_m(ea_ind_x())); return 6;
        case 0xE3: do_sbc(rd_m(ea_sr()));    return 4;
        case 0xE5: do_sbc(rd_m(ea_dp()));    return 3;
        case 0xE7: do_sbc(rd_m(ea_indl()));  return 6;
        case 0xE9: do_sbc(m8() ? fetch8() : fetch16()); return 2;
        case 0xED: do_sbc(rd_m(ea_abs()));   return 4;
        case 0xEF: do_sbc(rd_m(ea_long()));  return 5;
        case 0xF1: do_sbc(rd_m(ea_ind_y())); return 5;
        case 0xF2: do_sbc(rd_m(ea_ind()));   return 5;
        case 0xF3: do_sbc(rd_m(ea_sry()));   return 7;
        case 0xF5: do_sbc(rd_m(ea_dpx()));   return 4;
        case 0xF7: do_sbc(rd_m(ea_indly())); return 6;
        case 0xF9: do_sbc(rd_m(ea_absy()));  return 4;
        case 0xFD: do_sbc(rd_m(ea_absx()));  return 4;
        case 0xFF: do_sbc(rd_m(ea_longx())); return 5;

        /* LDX / LDY / STX / STY / CPX / CPY */
        case 0xA2: { uint16_t v = x8() ? fetch8() : fetch16(); set_x(v); set_nzx(v); return 2; }
        case 0xA6: { uint32_t ea = ea_dp();   uint16_t v = x8() ? m77_r8(ea) : m77_r16(ea); set_x(v); set_nzx(v); return 3; }
        case 0xB6: { uint32_t ea = ea_dpy();  uint16_t v = x8() ? m77_r8(ea) : m77_r16(ea); set_x(v); set_nzx(v); return 4; }
        case 0xAE: { uint32_t ea = ea_abs();  uint16_t v = x8() ? m77_r8(ea) : m77_r16(ea); set_x(v); set_nzx(v); return 4; }
        case 0xBE: { uint32_t ea = ea_absy(); uint16_t v = x8() ? m77_r8(ea) : m77_r16(ea); set_x(v); set_nzx(v); return 4; }
        case 0xA0: { uint16_t v = x8() ? fetch8() : fetch16(); set_y(v); set_nzx(v); return 2; }
        case 0xA4: { uint32_t ea = ea_dp();   uint16_t v = x8() ? m77_r8(ea) : m77_r16(ea); set_y(v); set_nzx(v); return 3; }
        case 0xB4: { uint32_t ea = ea_dpx();  uint16_t v = x8() ? m77_r8(ea) : m77_r16(ea); set_y(v); set_nzx(v); return 4; }
        case 0xAC: { uint32_t ea = ea_abs();  uint16_t v = x8() ? m77_r8(ea) : m77_r16(ea); set_y(v); set_nzx(v); return 4; }
        case 0xBC: { uint32_t ea = ea_absx(); uint16_t v = x8() ? m77_r8(ea) : m77_r16(ea); set_y(v); set_nzx(v); return 4; }
        case 0x86: { uint32_t ea = ea_dp();  if (x8()) m77_w8(ea, (uint8_t)rX); else m77_w16(ea, rX); return 3; }
        case 0x96: { uint32_t ea = ea_dpy(); if (x8()) m77_w8(ea, (uint8_t)rX); else m77_w16(ea, rX); return 4; }
        case 0x8E: { uint32_t ea = ea_abs(); if (x8()) m77_w8(ea, (uint8_t)rX); else m77_w16(ea, rX); return 4; }
        case 0x84: { uint32_t ea = ea_dp();  if (x8()) m77_w8(ea, (uint8_t)rY); else m77_w16(ea, rY); return 3; }
        case 0x94: { uint32_t ea = ea_dpx(); if (x8()) m77_w8(ea, (uint8_t)rY); else m77_w16(ea, rY); return 4; }
        case 0x8C: { uint32_t ea = ea_abs(); if (x8()) m77_w8(ea, (uint8_t)rY); else m77_w16(ea, rY); return 4; }
        case 0xE0: do_cmp(get_x(), x8() ? fetch8() : fetch16(), x8()); return 2;
        case 0xE4: { uint32_t ea = ea_dp();  do_cmp(get_x(), x8() ? m77_r8(ea) : m77_r16(ea), x8()); return 3; }
        case 0xEC: { uint32_t ea = ea_abs(); do_cmp(get_x(), x8() ? m77_r8(ea) : m77_r16(ea), x8()); return 4; }
        case 0xC0: do_cmp(get_y(), x8() ? fetch8() : fetch16(), x8()); return 2;
        case 0xC4: { uint32_t ea = ea_dp();  do_cmp(get_y(), x8() ? m77_r8(ea) : m77_r16(ea), x8()); return 3; }
        case 0xCC: { uint32_t ea = ea_abs(); do_cmp(get_y(), x8() ? m77_r8(ea) : m77_r16(ea), x8()); return 4; }

        /* Block move MVN (0x54) / MVP (0x44) */
        case 0x54: {
            uint8_t dst_b = fetch8(), src_b = fetch8();
            rDT = dst_b;
            while (1) {
                uint8_t byte = m77_r8(((uint32_t)src_b << 16) | rX);
                m77_w8(((uint32_t)dst_b << 16) | rY, byte);
                rX++; rY++;
                rA--;
                if (rA == 0xFFFFu) break;
            }
            return 28;
        }
        case 0x44: {
            uint8_t dst_b = fetch8(), src_b = fetch8();
            rDT = dst_b;
            while (1) {
                uint8_t byte = m77_r8(((uint32_t)src_b << 16) | rX);
                m77_w8(((uint32_t)dst_b << 16) | rY, byte);
                rX--; rY--;
                rA--;
                if (rA == 0xFFFFu) break;
            }
            return 28;
        }

        case 0xEB: { /* PSH #imm8 (M37710 push register set) */
            uint8_t mask = fetch8();
            if (mask & 0x01u) { if (m8()) push8((uint8_t)rA); else push16(rA); }
            if (mask & 0x02u) { if (m8()) push8((uint8_t)rB); else push16(rB); }
            if (mask & 0x04u) { if (x8()) push8((uint8_t)rX); else push16(rX); }
            if (mask & 0x08u) { if (x8()) push8((uint8_t)rY); else push16(rY); }
            if (mask & 0x10u) { push16(rDPR); }
            if (mask & 0x20u) { push8(rDT); }
            if (mask & 0x40u) { push8(rPG); }
            if (mask & 0x80u) { push8(rP); }
            return 8;
        }
        case 0xFB: { /* PUL #imm8 (M37710 pull register set; preserves X/Y high bytes when X=1) */
            uint8_t mask = fetch8();
            if (mask & 0x80u) { rP = pull8(); }
            if (mask & 0x40u) { rPG = pull8(); }
            if (mask & 0x20u) { rDT = pull8(); }
            if (mask & 0x10u) { rDPR = pull16(); }
            if (mask & 0x08u) { uint16_t v = x8() ? (uint16_t)pull8() : pull16(); set_y(v); }
            if (mask & 0x04u) { uint16_t v = x8() ? (uint16_t)pull8() : pull16(); set_x(v); }
            if (mask & 0x02u) { if (m8()) rB = (uint16_t)((rB & 0xFF00u) | pull8()); else rB = pull16(); }
            if (mask & 0x01u) { if (m8()) rA = (uint16_t)((rA & 0xFF00u) | pull8()); else rA = pull16(); }
            return 8;
        }

        default:
            g_unimpl++;
            if (g_unimpl_logs++ < 40) {
                printf("[M37710-UNIMPL] PC=%06X op=%02X%s P=%02X\n",
                       op_pc, op, g_use_b ? " (B)" : "", rP);
                fflush(stdout);
            }
            return 2;
    }
}

static void tick_timers(int cycles) {
    uint8_t tabsr = g_io[0x40];
    for (int i = 0; i < 8; i++) {
        if (!(tabsr & (1u << i))) continue;
        g_tmr_acc[i] += (uint32_t)cycles;
        uint32_t period = g_tmr_reload[i] ? (uint32_t)g_tmr_reload[i] : 65536u;
        /* Approximate timer clock prescaler (f/8 or f/32 depending on mode) */
        uint32_t step = period * 8u;
        if (step < 512u) step = 512u;
        while (g_tmr_acc[i] >= step) {
            g_tmr_acc[i] -= step;
            g_tmr_cnt[i] = g_tmr_reload[i];
            /* M37710 timer IRQ regs/vectors: TA0..TA4 = $75..$79, TB0..TB2 = $7A..$7C */
            static const uint8_t k_irq_reg[8] = { 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x7B, 0x7C };
            static const uint16_t k_irq_vec[8] = { 0xFFEE, 0xFFEC, 0xFFEA, 0xFFE8, 0xFFE6, 0xFFE4, 0xFFE2, 0xFFE0 };
            uint8_t ic = g_io[k_irq_reg[i]];
            g_io[k_irq_reg[i]] = (uint8_t)(ic | 0x08u);
            uint8_t prio = ic & 0x07u;
            if (prio > rIPL && !(rP & M77_FLAG_I)) {
                m77_take_irq(k_irq_vec[i], prio);
            }
        }
    }
}

int psx_m37710_init(const char *bios_path, const char *sprog_path, uint8_t *shared_ram_64k) {
    psx_m37710_shutdown();
    memset(g_io, 0, sizeof(g_io));
    memset(g_iram, 0, sizeof(g_iram));
    memset(g_tmr_reload, 0, sizeof(g_tmr_reload));
    memset(g_tmr_cnt, 0, sizeof(g_tmr_cnt));
    memset(g_tmr_acc, 0, sizeof(g_tmr_acc));
    g_shared = shared_ram_64k;
    g_insns = 0;
    g_c352_writes = 0;
    g_unimpl = 0;
    g_unimpl_logs = 0;
    g_pending_vblank_irq = 0;
    g_waiting = 0;

    if (!bios_path) return -1;
    FILE *fb = fopen(bios_path, "rb");
    if (!fb) return -2;
    size_t nb = fread(g_bios, 1, sizeof(g_bios), fb);
    fclose(fb);
    if (nb != sizeof(g_bios)) return -3;
    g_bios_loaded = 1;

    if (sprog_path) {
        FILE *fs = fopen(sprog_path, "rb");
        if (fs) {
            fseek(fs, 0, SEEK_END);
            long sz = ftell(fs);
            fseek(fs, 0, SEEK_SET);
            if (sz > 0 && sz <= 0x100000) {
                g_sprog = (uint8_t *)malloc((size_t)sz);
                if (g_sprog) {
                    g_sprog_size = fread(g_sprog, 1, (size_t)sz, fs);
                }
            }
            fclose(fs);
        }
    }

    rA = rB = rX = rY = rDPR = 0;
    rS = 0x027Fu;
    rDT = 0;
    rPG = 0;
    rP = 0x34u;
    rIPL = 0;
    rPC = m77_r16(0xFFFEu);
    g_active = 1;
    /* Pre-boot C76 so shared RAM init (0x4000..0xBFFF) completes before R3000A writes commands */
    psx_m37710_step_cycles(400000);
    printf("[SYS11-C76] Initialized M37710: PC=%06X BIOS=16KB SPROG=%zuKB (pre-booted)\n",
           pc24(), g_sprog_size / 1024u);
    fflush(stdout);
    return 0;
}

void psx_m37710_step_cycles(int cycles) {
    if (!g_active || !g_bios_loaded) return;
    int left = cycles;
    while (left > 0) {
        if (g_pending_vblank_irq && !(rP & M77_FLAG_I)) {
            g_pending_vblank_irq = 0;
            m77_take_irq(0xFFE4u, rIPL); /* INT0 drives C76 main tick ($83 toggle) */
        }
        int c;
        if (g_waiting) {
            c = (left > 64) ? 64 : left;
        } else if (rPG == 0 && rPC == 0xC151u && g_iram[0x83] == 0 && !(rP & M77_FLAG_I)) {
            /* Fast-forward c76.bin idle loop (LDA $83; BEQ -4) until timer or VBlank IRQ fires */
            int skip = (left > 256) ? 256 : left;
            tick_timers(skip);
            left -= skip;
            continue;
        } else {
            c = m77_step_one();
        }
        tick_timers(c);
        left -= c;
    }
}

void psx_m37710_vblank_irq(void) {
    if (!g_active) return;
    g_pending_vblank_irq = 1;
    g_io[0x7D] |= 0x08u; /* INT2 pending */
}

void psx_m37710_get_stats(uint64_t *insns, uint32_t *c352_writes, uint32_t *unimpl_count) {
    if (insns) *insns = g_insns;
    if (c352_writes) *c352_writes = g_c352_writes;
    if (unimpl_count) *unimpl_count = g_unimpl;
}

uint32_t psx_m37710_get_pc(void) {
    return pc24();
}

int psx_m37710_is_active(void) {
    return g_active;
}

void psx_m37710_shutdown(void) {
    if (g_sprog) {
        free(g_sprog);
        g_sprog = NULL;
    }
    g_sprog_size = 0;
    g_bios_loaded = 0;
    g_active = 0;
}
