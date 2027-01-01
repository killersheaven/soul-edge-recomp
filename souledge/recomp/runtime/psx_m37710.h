#ifndef PSX_M37710_H
#define PSX_M37710_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Clean-room Mitsubishi M37710 / M37702 (C76) sound sub-CPU core for Namco System 11. */

int      psx_m37710_init(const char *bios_path, const char *sprog_path, uint8_t *shared_ram_64k);
void     psx_m37710_step_cycles(int cycles);
void     psx_m37710_vblank_irq(void);
void     psx_m37710_get_stats(uint64_t *insns, uint32_t *c352_writes, uint32_t *unimpl_count);
uint32_t psx_m37710_get_pc(void);
int      psx_m37710_is_active(void);
void     psx_m37710_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* PSX_M37710_H */
