#ifndef PS1_TCC_H
#define PS1_TCC_H

#include "psx_runtime.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PsxTccSym {
    const char *name;
    const void *addr;
} PsxTccSym;

typedef struct PsxTccModule {
    void               *tcc_state;
    const PsxFuncEntry *dispatch;
    size_t              dispatch_count;
    uint32_t            entry_pc;
    size_t              lifted_bytes;
} PsxTccModule;

/* Lift exe_path using profile, compile in memory via libtcc (TinyCC),
 * bind runtime + extra_syms, relocate into RX/RO memory, and resolve
 * dispatch table & entry PC. Returns NULL on failure (message in err_buf). */
PsxTccModule *psx_tcc_compile_exe(const char *exe_path,
                                  const char *profile,
                                  const PsxTccSym *extra_syms,
                                  size_t n_extra,
                                  char *err_buf,
                                  size_t err_sz);

void psx_tcc_destroy(PsxTccModule *mod);

#ifdef __cplusplus
}
#endif

#endif /* PS1_TCC_H */
