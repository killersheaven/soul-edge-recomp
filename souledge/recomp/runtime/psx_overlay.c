#include "psx_runtime.h"
#include <stdio.h>

/* ============================================================================
 * Compact MIPS R3000A Dynamic Overlay Executor
 * Handles code dynamically loaded into PSX high RAM (0x800E5000..0x801FFFFF)
 * while seamlessly calling back into statically recompiled x86-64 functions.
 * ============================================================================ */

static uint32_t g_ovl_log = 0;

static void exec_insn(PsxCpu *cpu, uint32_t w) {
    if (w == 0) return;
    uint32_t op = (w >> 26) & 0x3Fu;
    uint32_t rs = (w >> 21) & 0x1Fu;
    uint32_t rt = (w >> 16) & 0x1Fu;
    uint32_t rd = (w >> 11) & 0x1Fu;
    uint32_t sh = (w >> 6)  & 0x1Fu;
    uint32_t fn = w & 0x3Fu;
    uint32_t imm = w & 0xFFFFu;
    int32_t  simm = (int32_t)(int16_t)imm;
    uint32_t *r = cpu->r;

    if (op == 0x00) {
        switch (fn) {
            case 0x00: if (rd) r[rd] = r[rt] << sh; break;
            case 0x02: if (rd) r[rd] = r[rt] >> sh; break;
            case 0x03: if (rd) r[rd] = (uint32_t)((int32_t)r[rt] >> sh); break;
            case 0x04: if (rd) r[rd] = r[rt] << (r[rs] & 31u); break;
            case 0x06: if (rd) r[rd] = r[rt] >> (r[rs] & 31u); break;
            case 0x07: if (rd) r[rd] = (uint32_t)((int32_t)r[rt] >> (r[rs] & 31u)); break;
            case 0x0C: psx_syscall(cpu, (w >> 6) & 0xFFFFFu); break;
            case 0x10: if (rd) r[rd] = cpu->hi; break;
            case 0x11: cpu->hi = r[rs]; break;
            case 0x12: if (rd) r[rd] = cpu->lo; break;
            case 0x13: cpu->lo = r[rs]; break;
            case 0x18: { int64_t m = (int64_t)(int32_t)r[rs] * (int64_t)(int32_t)r[rt]; cpu->lo = (uint32_t)m; cpu->hi = (uint32_t)((uint64_t)m >> 32); break; }
            case 0x19: { uint64_t m = (uint64_t)r[rs] * (uint64_t)r[rt]; cpu->lo = (uint32_t)m; cpu->hi = (uint32_t)(m >> 32); break; }
            case 0x1A: { int32_t d = (int32_t)r[rt]; if (d) { cpu->lo = (uint32_t)((int32_t)r[rs] / d); cpu->hi = (uint32_t)((int32_t)r[rs] % d); } break; }
            case 0x1B: { uint32_t d = r[rt]; if (d) { cpu->lo = r[rs] / d; cpu->hi = r[rs] % d; } break; }
            case 0x20: case 0x21: if (rd) r[rd] = r[rs] + r[rt]; break;
            case 0x22: case 0x23: if (rd) r[rd] = r[rs] - r[rt]; break;
            case 0x24: if (rd) r[rd] = r[rs] & r[rt]; break;
            case 0x25: if (rd) r[rd] = r[rs] | r[rt]; break;
            case 0x26: if (rd) r[rd] = r[rs] ^ r[rt]; break;
            case 0x27: if (rd) r[rd] = ~(r[rs] | r[rt]); break;
            case 0x2A: if (rd) r[rd] = ((int32_t)r[rs] < (int32_t)r[rt]) ? 1u : 0u; break;
            case 0x2B: if (rd) r[rd] = (r[rs] < r[rt]) ? 1u : 0u; break;
        }
        return;
    }
    switch (op) {
        case 0x08: case 0x09: if (rt) r[rt] = r[rs] + (uint32_t)simm; break;
        case 0x0A: if (rt) r[rt] = ((int32_t)r[rs] < simm) ? 1u : 0u; break;
        case 0x0B: if (rt) r[rt] = (r[rs] < (uint32_t)simm) ? 1u : 0u; break;
        case 0x0C: if (rt) r[rt] = r[rs] & imm; break;
        case 0x0D: if (rt) r[rt] = r[rs] | imm; break;
        case 0x0E: if (rt) r[rt] = r[rs] ^ imm; break;
        case 0x0F: if (rt) r[rt] = imm << 16; break;
        case 0x10:
            if (rs == 0x00 && rt) r[rt] = cpu->cop0[rd];
            else if (rs == 0x04) cpu->cop0[rd] = r[rt];
            break;
        case 0x12:
            if (rs == 0x00) { if (rt) r[rt] = psx_gte_rdata(cpu, (int)rd); }
            else if (rs == 0x02) { if (rt) r[rt] = psx_gte_rctrl(cpu, (int)rd); }
            else if (rs == 0x04) psx_gte_wdata(cpu, (int)rd, r[rt]);
            else if (rs == 0x06) psx_gte_wctrl(cpu, (int)rd, r[rt]);
            else psx_cop2(cpu, w);
            break;
        case 0x20: if (rt) r[rt] = (uint32_t)(int32_t)(int8_t)psx_r8(cpu, r[rs] + (uint32_t)simm); break;
        case 0x21: if (rt) r[rt] = (uint32_t)(int32_t)(int16_t)psx_r16(cpu, r[rs] + (uint32_t)simm); break;
        case 0x22: if (rt) r[rt] = psx_lwl(cpu, r[rs] + (uint32_t)simm, r[rt]); break;
        case 0x23: if (rt) r[rt] = psx_r32(cpu, r[rs] + (uint32_t)simm); break;
        case 0x24: if (rt) r[rt] = psx_r8(cpu, r[rs] + (uint32_t)simm); break;
        case 0x25: if (rt) r[rt] = psx_r16(cpu, r[rs] + (uint32_t)simm); break;
        case 0x26: if (rt) r[rt] = psx_lwr(cpu, r[rs] + (uint32_t)simm, r[rt]); break;
        case 0x28: psx_w8(cpu, r[rs] + (uint32_t)simm, (uint8_t)r[rt]); break;
        case 0x29: psx_w16(cpu, r[rs] + (uint32_t)simm, (uint16_t)r[rt]); break;
        case 0x2A: psx_swl(cpu, r[rs] + (uint32_t)simm, r[rt]); break;
        case 0x2B: psx_w32(cpu, r[rs] + (uint32_t)simm, r[rt]); break;
        case 0x2E: psx_swr(cpu, r[rs] + (uint32_t)simm, r[rt]); break;
        case 0x32: psx_gte_wdata(cpu, (int)rt, psx_r32(cpu, r[rs] + (uint32_t)simm)); break;
        case 0x3A: psx_w32(cpu, r[rs] + (uint32_t)simm, psx_gte_rdata(cpu, (int)rt)); break;
        default:
            printf("[PSX-OVERLAY-UNHANDLED] w=0x%08X op=0x%02X fn=0x%02X\n", w, op, fn);
            fflush(stdout);
            break;
    }
    r[0] = 0;
}

static uint32_t g_ovl_seen[128];
static int g_ovl_seen_cnt = 0;

void psx_exec_overlay(PsxCpu *cpu, uint32_t entry_pc) {
    int found = 0;
    for (int i = 0; i < g_ovl_seen_cnt; i++) {
        if (g_ovl_seen[i] == entry_pc) { found = 1; break; }
    }
    if (!found && g_ovl_seen_cnt < 128) {
        g_ovl_seen[g_ovl_seen_cnt++] = entry_pc;
        printf("[PSX-OVERLAY] entry=0x%08X (ra=0x%08X, #%d)\n", entry_pc, cpu->r[31], g_ovl_seen_cnt);
        fflush(stdout);
    }
    (void)g_ovl_log;
    uint32_t return_ra = cpu->r[31];
    uint32_t pc = entry_pc;
    uint32_t *r = cpu->r;

    for (;;) {
        uint32_t w = psx_r32(cpu, pc);
        uint32_t op = (w >> 26) & 0x3Fu;
        uint32_t rs = (w >> 21) & 0x1Fu;
        uint32_t rt = (w >> 16) & 0x1Fu;
        uint32_t rd = (w >> 11) & 0x1Fu;
        uint32_t fn = w & 0x3Fu;
        int32_t  simm = (int32_t)(int16_t)(w & 0xFFFFu);

        int is_cf = (op >= 0x01 && op <= 0x07) || (op == 0x00 && (fn == 0x08 || fn == 0x09));
        if (!is_cf) {
            exec_insn(cpu, w);
            pc += 4u;
            continue;
        }
        uint32_t delay_w = psx_r32(cpu, pc + 4u);
        if (op == 0x02) { /* j */
            uint32_t tgt = ((pc + 4u) & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2);
            exec_insn(cpu, delay_w);
            if (psx_has_func(tgt)) { psx_call(cpu, tgt); return; }
            pc = tgt;
        } else if (op == 0x03) { /* jal */
            uint32_t tgt = ((pc + 4u) & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2);
            r[31] = pc + 8u;
            exec_insn(cpu, delay_w);
            psx_call(cpu, tgt);
            pc += 8u;
        } else if (op == 0x00 && fn == 0x08) { /* jr */
            uint32_t tgt = r[rs];
            exec_insn(cpu, delay_w);
            if (tgt == return_ra) return;
            if (psx_has_func(tgt)) { psx_call(cpu, tgt); return; }
            pc = tgt;
        } else if (op == 0x00 && fn == 0x09) { /* jalr */
            uint32_t tgt = r[rs];
            if (rd) r[rd] = pc + 8u;
            exec_insn(cpu, delay_w);
            psx_call(cpu, tgt);
            pc += 8u;
        } else { /* Conditional branch */
            int cond = 0;
            if (op == 0x04) cond = (r[rs] == r[rt]);
            else if (op == 0x05) cond = (r[rs] != r[rt]);
            else if (op == 0x06) cond = ((int32_t)r[rs] <= 0);
            else if (op == 0x07) cond = ((int32_t)r[rs] > 0);
            else if (op == 0x01 && (rt == 0x00 || rt == 0x10)) cond = ((int32_t)r[rs] < 0);
            else if (op == 0x01 && (rt == 0x01 || rt == 0x11)) cond = ((int32_t)r[rs] >= 0);
            int is_link = (op == 0x01 && (rt == 0x10 || rt == 0x11));
            if (is_link) r[31] = pc + 8u;
            exec_insn(cpu, delay_w);
            if (is_link && cond) {
                uint32_t tgt = pc + 4u + (uint32_t)(simm * 4);
                psx_call(cpu, tgt);
                pc += 8u;
            } else {
                pc = cond ? (pc + 4u + (uint32_t)(simm * 4)) : (pc + 8u);
            }
        }
    }
}
