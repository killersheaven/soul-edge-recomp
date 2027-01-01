#ifndef PSX_MEMCARD_H
#define PSX_MEMCARD_H

#include "psx_runtime.h"
#include <stdint.h>

#define PSX_MCD_SIZE       (131072u) /* 128 KB standard PS1 memory card */
#define PSX_MCD_FRAME_SIZE (128u)
#define PSX_MCD_BLOCK_SIZE (8192u)
#define PSX_MCD_NUM_FRAMES (1024u)
#define PSX_MCD_NUM_BLOCKS (15u)     /* Data blocks 1..15 */

#define PSX_EV_SW_CARD     (0xF4000001u)
#define PSX_EV_HW_CARD     (0xF0000011u)
#define PSX_EV_SPEC_ERROR  (0x0001u)
#define PSX_EV_SPEC_IOE    (0x0004u)
#define PSX_EV_SPEC_TIMOUT (0x0100u)
#define PSX_EV_SPEC_NEW    (0x2000u)

/* Card backing image management */
int  psx_memcard_init(const char *mcd_path);
int  psx_memcard_format(void);
int  psx_memcard_flush(void);
const char *psx_memcard_path(void);

/* BIOS Event subsystem (B0:07..0D) */
uint32_t psx_mc_open_event(uint32_t ev_class, uint32_t spec, uint32_t mode, uint32_t cb);
uint32_t psx_mc_close_event(uint32_t id);
uint32_t psx_mc_enable_event(uint32_t id);
uint32_t psx_mc_disable_event(uint32_t id);
uint32_t psx_mc_test_event(uint32_t id);
uint32_t psx_mc_wait_event(uint32_t id);
void     psx_mc_deliver_event(PsxCpu *cpu, uint32_t ev_class, uint32_t spec);

/* BIOS Card control (A0:70/AB/AC/AD, B0:4A/4B/4C/4E/4F/50) */
uint32_t psx_mc_bu_init(void);
uint32_t psx_mc_init_card(uint32_t pad_enable);
uint32_t psx_mc_start_card(void);
uint32_t psx_mc_stop_card(void);
uint32_t psx_mc_new_card(void);
uint32_t psx_mc_card_info(PsxCpu *cpu, uint32_t chan);
uint32_t psx_mc_card_load(PsxCpu *cpu, uint32_t chan);
uint32_t psx_mc_card_auto(uint32_t flag);
uint32_t psx_mc_card_write(PsxCpu *cpu, uint32_t chan, uint32_t sector, uint32_t buf_addr);
uint32_t psx_mc_card_read(PsxCpu *cpu, uint32_t chan, uint32_t sector, uint32_t buf_addr);

/* BIOS bu00: file I/O (B0:32..36, 41..43, 45) */
int      psx_mc_is_bu_path(const char *path);
uint32_t psx_mc_open(const char *path, uint32_t mode);
uint32_t psx_mc_lseek(uint32_t fd, int32_t offset, uint32_t whence);
uint32_t psx_mc_read(PsxCpu *cpu, uint32_t fd, uint32_t dst_addr, uint32_t len);
uint32_t psx_mc_write(PsxCpu *cpu, uint32_t fd, uint32_t src_addr, uint32_t len);
uint32_t psx_mc_close(uint32_t fd);
uint32_t psx_mc_bios_format(const char *dev);
uint32_t psx_mc_firstfile(PsxCpu *cpu, const char *pattern, uint32_t dirent_addr);
uint32_t psx_mc_nextfile(PsxCpu *cpu, uint32_t dirent_addr);
uint32_t psx_mc_rename(const char *old_path, const char *new_path);
uint32_t psx_mc_erase(const char *path);

#endif /* PSX_MEMCARD_H */
