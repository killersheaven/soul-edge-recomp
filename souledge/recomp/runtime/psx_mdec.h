#ifndef PSX_MDEC_H
#define PSX_MDEC_H

#include <stdint.h>
#include "psx_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

void     psx_mdec_reset(void);
uint32_t psx_mdec_r32(uint32_t p);
void     psx_mdec_w32(PsxCpu *cpu, uint32_t p, uint32_t val);
void     psx_mdec_dma0_w32(PsxCpu *cpu, uint32_t p, uint32_t val, uint32_t dicr, uint32_t dma0_cb);
void     psx_mdec_dma1_w32(PsxCpu *cpu, uint32_t p, uint32_t val, uint32_t dicr, uint32_t dma1_cb);
uint32_t psx_mdec_get_mb_count(void);

#ifdef __cplusplus
}
#endif

#endif /* PSX_MDEC_H */
