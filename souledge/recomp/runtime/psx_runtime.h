#ifndef PSX_RUNTIME_H
#define PSX_RUNTIME_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PSX_RAM_SIZE       (4 * 1024 * 1024)
#define PSX_RAM_MASK       (PSX_RAM_SIZE - 1)
#define PSX_SCRATCH_SIZE   1024

typedef struct PsxCpu {
    uint32_t r[32];
    uint32_t hi;
    uint32_t lo;
    uint32_t pc;
    uint32_t cop0[32];
    uint32_t gte_data[32];
    uint32_t gte_ctrl[32];
    uint8_t  ram[PSX_RAM_SIZE];
    uint8_t  scratch[PSX_SCRATCH_SIZE];
    int      halted;
} PsxCpu;

typedef void (*PsxFunc)(PsxCpu *cpu);

typedef struct PsxFuncEntry {
    uint32_t addr;
    PsxFunc  fn;
} PsxFuncEntry;

void psx_init(PsxCpu *cpu);
int  psx_mount_iso(const char *bin_path);
int  psx_mount_s11_roms(const char *prog_rom_path, const char *banked_rom_path);
int  psx_mount_s12_roms(const char *prog_rom_path, const char *data_rom_path);
int  psx_read_iso_sector(uint32_t lba, uint8_t *dst2048);
int  psx_load_exe(PsxCpu *cpu, const char *exe_path);
void psx_register_dispatch(const PsxFuncEntry *table, size_t count);
void psx_call(PsxCpu *cpu, uint32_t addr);
int  psx_call_with_exec(PsxCpu *cpu, uint32_t addr);
const char *psx_get_next_exec(void);
void psx_clear_next_exec(void);
void psx_request_return_to_launcher(void);
int  psx_return_to_launcher_requested(void);
void psx_clear_return_to_launcher(void);
int  psx_has_func(uint32_t addr);
int  psx_is_ovl_dirty(uint32_t addr);
void psx_exec_overlay(PsxCpu *cpu, uint32_t entry_pc);
void psx_syscall(PsxCpu *cpu, uint32_t code);
void psx_cop2(PsxCpu *cpu, uint32_t insn);
uint32_t psx_gte_rdata(PsxCpu *cpu, int reg);
void     psx_gte_wdata(PsxCpu *cpu, int reg, uint32_t val);
uint32_t psx_gte_rctrl(PsxCpu *cpu, int reg);
void     psx_gte_wctrl(PsxCpu *cpu, int reg, uint32_t val);

/* Host frontend / input / arcade operator hooks */
void psx_set_headless(int headless, uint32_t max_frames);
void psx_set_pad1(uint16_t buttons);
void psx_set_arcade_options(int free_play, int start_credits, int test_mode, const char *nvram_path);
void psx_save_arcade_nvram(void);

/* PsyQ HLE overrides */
void psx_hle_CdInit(PsxCpu *cpu);
void psx_hle_CdControl(PsxCpu *cpu);
void psx_hle_CdSync(PsxCpu *cpu);
void psx_hle_CdReadyCallback(PsxCpu *cpu);
void psx_hle_CdSyncCallback(PsxCpu *cpu);
void psx_hle_CdGetSector(PsxCpu *cpu);
void psx_hle_CdReadSync(PsxCpu *cpu);
void psx_hle_CdSearchFile(PsxCpu *cpu);
void psx_hle_CdRead(PsxCpu *cpu);
void psx_hle_ResetGraph(PsxCpu *cpu);
void psx_hle_VSync(PsxCpu *cpu);
void psx_hle_SetGraphDebug(PsxCpu *cpu);
void psx_hle_VSyncCallback(PsxCpu *cpu);
void psx_hle_DMACallback(PsxCpu *cpu);
void psx_hle_load_allbin(PsxCpu *cpu);
void psx_hle_allbin_open(PsxCpu *cpu);
void psx_hle_allbin_seek(PsxCpu *cpu);
void psx_hle_allbin_read(PsxCpu *cpu);
void psx_hle_allbin_close(PsxCpu *cpu);
void psx_hle_allbin_async_load(PsxCpu *cpu);
void psx_hle_SsInit(PsxCpu *cpu);
void psx_hle_SsVabOpenHead(PsxCpu *cpu);
void psx_hle_SsVabTransBody(PsxCpu *cpu);
void psx_hle_SsVabTransCompleted(PsxCpu *cpu);
void psx_hle_sprintf(PsxCpu *cpu);

/* PsyQ libgpu HLE overrides (implemented in psx_gpu.c) */
void psx_gpu_hle_DrawSync(PsxCpu *cpu);
void psx_gpu_hle_ClearImage(PsxCpu *cpu);
void psx_gpu_hle_LoadImage(PsxCpu *cpu);
void psx_gpu_hle_StoreImage(PsxCpu *cpu);
void psx_gpu_hle_MoveImage(PsxCpu *cpu);
void psx_gpu_hle_ClearOTag(PsxCpu *cpu);
void psx_gpu_hle_ClearOTagR(PsxCpu *cpu);
void psx_gpu_hle_DrawOTag(PsxCpu *cpu);
void psx_gpu_hle_PutDrawEnv(PsxCpu *cpu);
void psx_gpu_hle_DrawOTagEnv(PsxCpu *cpu);
void psx_gpu_hle_PutDispEnv(PsxCpu *cpu);
void psx_notify_drawsync(PsxCpu *cpu);

/* Memory accessors (handle KUSEG/KSEG0/KSEG1 + scratchpad + HW MMIO) */
uint8_t  psx_r8(PsxCpu *cpu, uint32_t addr);
uint16_t psx_r16(PsxCpu *cpu, uint32_t addr);
uint32_t psx_r32(PsxCpu *cpu, uint32_t addr);
void     psx_w8(PsxCpu *cpu, uint32_t addr, uint8_t val);
void     psx_w16(PsxCpu *cpu, uint32_t addr, uint16_t val);
void     psx_w32(PsxCpu *cpu, uint32_t addr, uint32_t val);

/* Unaligned MIPS loads/stores (lwl, lwr, swl, swr) */
uint32_t psx_lwl(PsxCpu *cpu, uint32_t addr, uint32_t rt);
uint32_t psx_lwr(PsxCpu *cpu, uint32_t addr, uint32_t rt);
void     psx_swl(PsxCpu *cpu, uint32_t addr, uint32_t rt);
void     psx_swr(PsxCpu *cpu, uint32_t addr, uint32_t rt);

#ifdef __cplusplus
}
#endif

#endif /* PSX_RUNTIME_H */
