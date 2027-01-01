#ifndef PSX_C352_H
#define PSX_C352_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Original clean-room 32-voice Namco C352 PCM / mu-law synthesizer.
 * Register interface uses 16-bit word offsets (byte offset >> 1):
 *   0x000..0x0FF : 32 voices x 8 words
 *     +0 vol_f     : front volume ((L << 8) | R, unsigned 8-bit each)
 *     +1 vol_r     : rear volume (stored for readback; rear DAC absent on S11/S12)
 *     +2 freq      : unsigned 16-bit pitch increment
 *     +3 flags     : C352_FLG_* control/status bits
 *     +4 wave_bank : upper address bits (shifted left 16)
 *     +5 wave_start: start address low 16 bits
 *     +6 wave_end  : end address low 16 bits
 *     +7 wave_loop : loop address low 16 bits
 *   0x202          : global control latch (triggers KEYON/KEYOFF across voices)
 */

#define C352_VOICES       32

#define C352_FLG_BUSY     0x8000u
#define C352_FLG_KEYON    0x4000u
#define C352_FLG_KEYOFF   0x2000u
#define C352_FLG_LOOPTRG  0x1000u
#define C352_FLG_LOOPHIST 0x0800u
#define C352_FLG_FM       0x0400u
#define C352_FLG_PHASERL  0x0200u
#define C352_FLG_PHASEFL  0x0100u
#define C352_FLG_PHASEFR  0x0080u
#define C352_FLG_LDIR     0x0040u
#define C352_FLG_LINK     0x0020u
#define C352_FLG_NOISE    0x0010u
#define C352_FLG_MULAW    0x0008u
#define C352_FLG_FILTER   0x0004u
#define C352_FLG_REVLOOP  0x0002u
#define C352_FLG_LOOP     0x0001u

void     psx_c352_init(uint32_t sample_rate_hz, uint32_t chip_clock_hz, uint32_t divider);
int      psx_c352_load_wave_rom(const char *path);
void     psx_c352_set_wave_rom(const uint8_t *data, size_t size);
uint16_t psx_c352_r16(uint32_t reg_index);
void     psx_c352_w16(uint32_t reg_index, uint16_t val);
void     psx_c352_mix_add(int32_t *accum_lr, int frames);
void     psx_c352_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* PSX_C352_H */
