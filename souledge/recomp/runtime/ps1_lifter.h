#ifndef PS1_LIFTER_H
#define PS1_LIFTER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PsxLifterResult {
    char    *c_source;      /* Heap-allocated C source (free with free()) */
    size_t   c_len;
    size_t   func_count;
    uint32_t entry_pc;
    uint32_t code_min;
    uint32_t code_max;
} PsxLifterResult;

/* Lift a PS-X EXE (or flat unpacked RAM image for profile "so1") in memory
 * into self-contained C source suitable for TinyCC (-nostdinc -nostdlib).
 * Emits: byo_dispatch[], byo_dispatch_count, byo_entry_pc.
 * Returns 0 on success, non-zero on error (message written to err_buf). */
int ps1_lifter_lift_file(const char *exe_path,
                         const char *profile,
                         PsxLifterResult *out,
                         char *err_buf,
                         size_t err_sz);

int ps1_lifter_lift_mem(const uint8_t *raw,
                        size_t raw_size,
                        const char *profile,
                        const char *source_name,
                        PsxLifterResult *out,
                        char *err_buf,
                        size_t err_sz);

void ps1_lifter_free(PsxLifterResult *res);

#ifdef __cplusplus
}
#endif

#endif /* PS1_LIFTER_H */
