#ifndef PSX_AUDIO_H
#define PSX_AUDIO_H

#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

struct PsxCpu;

void     psx_audio_init(int headless, const char *wav_path);
void     psx_audio_set_options(int mute, int master_pct, int bgm_pct, int sfx_pct);
void     psx_audio_shutdown(void);
void     psx_audio_set_iso(FILE *iso_file);

/* SPU MMIO (0x1F801C00..0x1F801DFF) & DMA4 (0x1F8010C0..0x1F8010CC) */
uint16_t psx_spu_r16(uint32_t p);
void     psx_spu_w16(uint32_t p, uint16_t val);
void     psx_spu_dma4_w32(struct PsxCpu *cpu, uint32_t p, uint32_t val);

/* CD-XA ADPCM Streaming Hooks (called from psx_hle_CdControl) */
void     psx_xa_set_mode(uint8_t mode);
void     psx_xa_set_filter(uint8_t file, uint8_t chan);
void     psx_xa_start(uint32_t start_lba);
void     psx_xa_stop(void);
void     psx_xa_feed_raw_sector(const uint8_t *raw2352);
int      psx_xa_is_mode_enabled(void);
uint32_t psx_xa_get_lba(void);

/* Mix 1 frame (~735 stereo samples @ 44100 Hz) and submit to waveOut / WAV */
void     psx_audio_step_frame(void);

#ifdef __cplusplus
}
#endif

#endif /* PSX_AUDIO_H */
