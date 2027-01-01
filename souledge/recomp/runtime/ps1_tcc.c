#include "ps1_tcc.h"
#include "ps1_lifter.h"
#include "libtcc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char  *buf;
    size_t sz;
} TccErrCtx;

static void tcc_err_cb(void *opaque, const char *msg) {
    TccErrCtx *c = (TccErrCtx *)opaque;
    if (c && c->buf && c->sz > 0 && c->buf[0] == '\0') {
        snprintf(c->buf, c->sz, "%s", msg ? msg : "TinyCC error");
    }
    fprintf(stderr, "[PS1-TCC] %s\n", msg ? msg : "(null)");
}

PsxTccModule *psx_tcc_compile_exe(const char *exe_path,
                                  const char *profile,
                                  const PsxTccSym *extra_syms,
                                  size_t n_extra,
                                  char *err_buf,
                                  size_t err_sz) {
    if (err_buf && err_sz) err_buf[0] = '\0';

    PsxLifterResult lifted;
    if (ps1_lifter_lift_file(exe_path, profile, &lifted, err_buf, err_sz) != 0) {
        return NULL;
    }
    printf("[PS1-TCC] Lifted %s (%s): %zu functions, %.2f MB C source\n",
           profile, exe_path, lifted.func_count, (double)lifted.c_len / (1024.0 * 1024.0));
    fflush(stdout);

    TCCState *s = tcc_new();
    if (!s) {
        ps1_lifter_free(&lifted);
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "tcc_new() failed.");
        return NULL;
    }
    TccErrCtx ectx = { err_buf, err_sz };
    tcc_set_error_func(s, &ectx, tcc_err_cb);

    if (tcc_set_options(s, "-nostdinc -nostdlib") < 0 ||
        tcc_set_output_type(s, TCC_OUTPUT_MEMORY) < 0) {
        tcc_delete(s);
        ps1_lifter_free(&lifted);
        return NULL;
    }

    /* Core PS1 runtime symbols required by every lifted image */
    static const PsxTccSym core_syms[] = {
        { "psx_call",      (const void *)(uintptr_t)psx_call },
        { "psx_syscall",   (const void *)(uintptr_t)psx_syscall },
        { "psx_cop2",      (const void *)(uintptr_t)psx_cop2 },
        { "psx_gte_rdata", (const void *)(uintptr_t)psx_gte_rdata },
        { "psx_gte_wdata", (const void *)(uintptr_t)psx_gte_wdata },
        { "psx_gte_rctrl", (const void *)(uintptr_t)psx_gte_rctrl },
        { "psx_gte_wctrl", (const void *)(uintptr_t)psx_gte_wctrl },
        { "psx_r8",        (const void *)(uintptr_t)psx_r8 },
        { "psx_r16",       (const void *)(uintptr_t)psx_r16 },
        { "psx_r32",       (const void *)(uintptr_t)psx_r32 },
        { "psx_w8",        (const void *)(uintptr_t)psx_w8 },
        { "psx_w16",       (const void *)(uintptr_t)psx_w16 },
        { "psx_w32",       (const void *)(uintptr_t)psx_w32 },
        { "psx_lwl",       (const void *)(uintptr_t)psx_lwl },
        { "psx_lwr",       (const void *)(uintptr_t)psx_lwr },
        { "psx_swl",       (const void *)(uintptr_t)psx_swl },
        { "psx_swr",       (const void *)(uintptr_t)psx_swr },
    };
    for (size_t i = 0; i < sizeof(core_syms) / sizeof(core_syms[0]); i++) {
        tcc_add_symbol(s, core_syms[i].name, core_syms[i].addr);
    }
    if (extra_syms) {
        for (size_t i = 0; i < n_extra; i++) {
            tcc_add_symbol(s, extra_syms[i].name, extra_syms[i].addr);
        }
    }

    int crc = tcc_compile_string(s, lifted.c_source);
    size_t c_bytes = lifted.c_len;
    /* Free lifted C source immediately to keep peak RAM low on handhelds */
    ps1_lifter_free(&lifted);
    if (crc < 0) {
        tcc_delete(s);
        if (err_buf && err_sz && err_buf[0] == '\0')
            snprintf(err_buf, err_sz, "tcc_compile_string() failed.");
        return NULL;
    }

    if (tcc_relocate(s) < 0) {
        tcc_delete(s);
        if (err_buf && err_sz && err_buf[0] == '\0')
            snprintf(err_buf, err_sz, "tcc_relocate() failed.");
        return NULL;
    }

    const PsxFuncEntry *disp = (const PsxFuncEntry *)tcc_get_symbol(s, "byo_dispatch");
    const size_t *dcnt = (const size_t *)tcc_get_symbol(s, "byo_dispatch_count");
    const uint32_t *epc = (const uint32_t *)tcc_get_symbol(s, "byo_entry_pc");
    if (!disp || !dcnt || !epc) {
        tcc_delete(s);
        if (err_buf && err_sz)
            snprintf(err_buf, err_sz, "Missing dispatch symbols after TinyCC relocate.");
        return NULL;
    }

    PsxTccModule *mod = (PsxTccModule *)calloc(1, sizeof(PsxTccModule));
    if (!mod) {
        tcc_delete(s);
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "Out of memory allocating PsxTccModule.");
        return NULL;
    }
    mod->tcc_state = s;
    mod->dispatch = disp;
    mod->dispatch_count = *dcnt;
    mod->entry_pc = *epc;
    mod->lifted_bytes = c_bytes;
    printf("[PS1-TCC] Relocated OK: %zu functions, entry=0x%08X\n",
           mod->dispatch_count, mod->entry_pc);
    fflush(stdout);
    return mod;
}

void psx_tcc_destroy(PsxTccModule *mod) {
    if (!mod) return;
    if (mod->tcc_state) tcc_delete((TCCState *)mod->tcc_state);
    free(mod);
}
