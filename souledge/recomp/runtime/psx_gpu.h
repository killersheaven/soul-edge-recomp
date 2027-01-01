#ifndef PSX_GPU_H
#define PSX_GPU_H

#include "psx_runtime.h"
#include <stdint.h>

void     psx_gpu_init(void);
void     psx_gpu_set_vram_2mb(int enable);
void     psx_gpu_set_scale(int scale);
int      psx_gpu_get_scale(void);
void     psx_gpu_set_tween(int enable);
int      psx_gpu_get_tween(void);
void     psx_gpu_reset_tween(void);
int      psx_gpu_render_tween_frame(void);
void     psx_gpu_set_present_tween(int use_tween);
int      psx_gpu_get_present_scale(void);
void     psx_gpu_mmio_w32(PsxCpu *cpu, uint32_t phys_addr, uint32_t val);
uint32_t psx_gpu_mmio_r32(uint32_t phys_addr);
uint32_t psx_gpu_get_ot_count(void);
uint32_t psx_gpu_get_vram_uploads(void);
uint32_t psx_gpu_get_prim_count(void);
void     psx_gpu_dump_ppm(const char *vram_path, const char *disp_path);
void     psx_gpu_get_display(const uint16_t **out_vram, int *x, int *y, int *w, int *h);
int      psx_gpu_get_hires_display(const uint32_t **out_bgra, int *w, int *h, int *stride_px, int *ox, int *oy);
int      psx_gpu_is_disp_disabled(void);
int      psx_gpu_is_rgb24(void);
int      psx_gpu_get_vram_h(void);
void     psx_gpu_write_vram_rect(int x, int y, int w, int h, const uint16_t *src);

/* PsyQ libgpu HLE functions */
void     psx_gpu_hle_DrawSync(PsxCpu *cpu);
void     psx_gpu_hle_ClearImage(PsxCpu *cpu);
void     psx_gpu_hle_LoadImage(PsxCpu *cpu);
void     psx_gpu_hle_StoreImage(PsxCpu *cpu);
void     psx_gpu_hle_MoveImage(PsxCpu *cpu);
void     psx_gpu_hle_ClearOTag(PsxCpu *cpu);
void     psx_gpu_hle_ClearOTagR(PsxCpu *cpu);
void     psx_gpu_hle_DrawOTag(PsxCpu *cpu);
void     psx_gpu_hle_PutDrawEnv(PsxCpu *cpu);
void     psx_gpu_hle_DrawOTagEnv(PsxCpu *cpu);
void     psx_gpu_hle_PutDispEnv(PsxCpu *cpu);

#endif /* PSX_GPU_H */
