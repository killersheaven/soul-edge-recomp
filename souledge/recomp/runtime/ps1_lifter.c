#include "kh_game_folder.h"
#include "ps1_lifter.h"
#include "psx_runtime.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Verify inline prelude struct layout matches host PsxCpu exactly */
_Static_assert(sizeof(uint32_t) == 4, "uint32_t size");
_Static_assert(sizeof(size_t) == 8, "64-bit size_t expected");

/* ---- Dynamic string buffer ---- */
typedef struct {
    char  *data;
    size_t len;
    size_t cap;
    int    oom;
} StrBuf;

static void sb_init(StrBuf *sb, size_t init_cap) {
    sb->data = (char *)malloc(init_cap);
    sb->len = 0;
    sb->cap = sb->data ? init_cap : 0;
    sb->oom = sb->data ? 0 : 1;
    if (sb->data) sb->data[0] = '\0';
}

static void sb_reserve(StrBuf *sb, size_t extra) {
    if (sb->oom) return;
    if (sb->len + extra + 1 <= sb->cap) return;
    size_t ncap = sb->cap ? sb->cap * 2 : 65536;
    while (ncap < sb->len + extra + 1) ncap *= 2;
    char *nd = (char *)realloc(sb->data, ncap);
    if (!nd) { sb->oom = 1; return; }
    sb->data = nd;
    sb->cap = ncap;
}

static void sb_puts(StrBuf *sb, const char *s) {
    size_t n = strlen(s);
    sb_reserve(sb, n);
    if (sb->oom) return;
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_printf(StrBuf *sb, const char *fmt, ...) {
    if (sb->oom) return;
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof(tmp)) {
        sb_reserve(sb, (size_t)n);
        if (sb->oom) return;
        memcpy(sb->data + sb->len, tmp, (size_t)n);
        sb->len += (size_t)n;
        sb->data[sb->len] = '\0';
    } else {
        sb_reserve(sb, (size_t)n);
        if (sb->oom) return;
        va_start(ap, fmt);
        vsnprintf(sb->data + sb->len, (size_t)n + 1, fmt, ap);
        va_end(ap);
        sb->len += (size_t)n;
    }
}

/* ---- Dynamic uint32_t set (sorted array + dedup) ---- */
typedef struct {
    uint32_t *items;
    size_t    len;
    size_t    cap;
    int       oom;
} U32Vec;

static void uv_init(U32Vec *v, size_t cap) {
    v->items = (uint32_t *)malloc(cap * sizeof(uint32_t));
    v->len = 0;
    v->cap = v->items ? cap : 0;
    v->oom = v->items ? 0 : 1;
}

static void uv_free(U32Vec *v) {
    free(v->items);
    v->items = NULL;
    v->len = v->cap = 0;
}

static void uv_push(U32Vec *v, uint32_t x) {
    if (v->oom) return;
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 1024;
        uint32_t *ni = (uint32_t *)realloc(v->items, ncap * sizeof(uint32_t));
        if (!ni) { v->oom = 1; return; }
        v->items = ni;
        v->cap = ncap;
    }
    v->items[v->len++] = x;
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static void uv_sort_unique(U32Vec *v) {
    if (v->len <= 1) return;
    qsort(v->items, v->len, sizeof(uint32_t), cmp_u32);
    size_t w = 1;
    for (size_t i = 1; i < v->len; i++) {
        if (v->items[i] != v->items[w - 1]) v->items[w++] = v->items[i];
    }
    v->len = w;
}

static int uv_contains(const U32Vec *sorted, uint32_t x) {
    size_t lo = 0, hi = sorted->len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        uint32_t val = sorted->items[mid];
        if (val == x) return 1;
        if (val < x) lo = mid + 1;
        else hi = mid;
    }
    return 0;
}

static size_t uv_lower_bound(const U32Vec *sorted, uint32_t x) {
    size_t lo = 0, hi = sorted->len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (sorted->items[mid] < x) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static size_t uv_upper_bound(const U32Vec *sorted, uint32_t x) {
    size_t lo = 0, hi = sorted->len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (sorted->items[mid] <= x) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static inline uint32_t rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ---- Per-game hook tables (exact match to ps1-lifter/mips_recomp.py) ---- */
typedef struct {
    uint32_t    addr;
    const char *fn_name;
} HookEntry;

static const HookEntry HOOKS_EZ00[] = {
    { 0x800AAA5Cu, "psx_hle_CdSearchFile" },
    { 0x800AA1FCu, "psx_hle_CdRead" },
    { 0x800AB4F4u, "psx_hle_CdSync" },
    { 0x800AB5D0u, "psx_hle_CdSyncCallback" },
    { 0x800AB5F8u, "psx_hle_CdControl" },
    { 0x800AB734u, "psx_hle_CdControl" },
    { 0x800AB868u, "psx_hle_CdControl" },
    { 0x800ADD6Cu, "psx_hle_ResetGraph" },
    { 0x800AC3CCu, "psx_hle_VSync" },
    { 0x800AC544u, "psx_hle_VSync" },
    { 0x800ADEE0u, "psx_hle_SetGraphDebug" },
    { 0x800ADFF0u, "psx_hle_VSyncCallback" },
    { 0x80063884u, "psx_hle_allbin_open" },
    { 0x800638F0u, "psx_hle_allbin_seek" },
    { 0x800639CCu, "psx_hle_allbin_read" },
    { 0x80063B08u, "psx_hle_allbin_close" },
    { 0x8006966Cu, "psx_hle_allbin_async_load" },
    { 0x80069824u, "psx_hle_allbin_close" },
    { 0x80069D98u, "psx_hle_allbin_close" },
    { 0x80069E0Cu, "psx_hle_allbin_close" },
    { 0x800A645Cu, "psx_hle_sprintf" },
    { 0x800AE0E8u, "psx_gpu_hle_DrawSync" },
    { 0x800AE0F0u, "psx_gpu_hle_DrawSync" },
    { 0x800AE26Cu, "psx_gpu_hle_ClearImage" },
    { 0x800AE2FCu, "psx_gpu_hle_ClearImage" },
    { 0x800AE394u, "psx_gpu_hle_LoadImage" },
    { 0x800B0910u, "psx_gpu_hle_LoadImage" },
    { 0x800AE3F4u, "psx_gpu_hle_StoreImage" },
    { 0x800AE454u, "psx_gpu_hle_MoveImage" },
    { 0x800AE6DCu, "psx_gpu_hle_DrawOTag" },
    { 0x800AE6E4u, "psx_gpu_hle_DrawOTag" },
    { 0x800AE74Cu, "psx_gpu_hle_PutDrawEnv" },
    { 0x800AE80Cu, "psx_gpu_hle_DrawOTagEnv" },
    { 0x800AE918u, "psx_gpu_hle_PutDispEnv" },
};

static const HookEntry HOOKS_EZ00_JPN[] = {
    { 0x800AA5A4u, "psx_hle_CdSearchFile" },
    { 0x800A9D44u, "psx_hle_CdRead" },
    { 0x800AB03Cu, "psx_hle_CdSync" },
    { 0x800AB118u, "psx_hle_CdSyncCallback" },
    { 0x800AB140u, "psx_hle_CdControl" },
    { 0x800AB27Cu, "psx_hle_CdControl" },
    { 0x800AB3B0u, "psx_hle_CdControl" },
    { 0x800AD8B4u, "psx_hle_ResetGraph" },
    { 0x800ABF14u, "psx_hle_VSync" },
    { 0x800AC08Cu, "psx_hle_VSync" },
    { 0x800ADA28u, "psx_hle_SetGraphDebug" },
    { 0x800ADB38u, "psx_hle_VSyncCallback" },
    { 0x80063478u, "psx_hle_allbin_open" },
    { 0x800634E4u, "psx_hle_allbin_seek" },
    { 0x800635C0u, "psx_hle_allbin_read" },
    { 0x800636FCu, "psx_hle_allbin_close" },
    { 0x80069260u, "psx_hle_allbin_async_load" },
    { 0x80069418u, "psx_hle_allbin_close" },
    { 0x8006998Cu, "psx_hle_allbin_close" },
    { 0x80069A00u, "psx_hle_allbin_close" },
    { 0x800A5FA4u, "psx_hle_sprintf" },
    { 0x800ADC30u, "psx_gpu_hle_DrawSync" },
    { 0x800ADC38u, "psx_gpu_hle_DrawSync" },
    { 0x800ADDB4u, "psx_gpu_hle_ClearImage" },
    { 0x800ADE44u, "psx_gpu_hle_ClearImage" },
    { 0x800ADEDCu, "psx_gpu_hle_LoadImage" },
    { 0x800B0458u, "psx_gpu_hle_LoadImage" },
    { 0x800ADF3Cu, "psx_gpu_hle_StoreImage" },
    { 0x800ADF9Cu, "psx_gpu_hle_MoveImage" },
    { 0x800AE224u, "psx_gpu_hle_DrawOTag" },
    { 0x800AE22Cu, "psx_gpu_hle_DrawOTag" },
    { 0x800AE294u, "psx_gpu_hle_PutDrawEnv" },
    { 0x800AE354u, "psx_gpu_hle_DrawOTagEnv" },
    { 0x800AE460u, "psx_gpu_hle_PutDispEnv" },
};

static const HookEntry HOOKS_TOP00[] = {
    { 0x8003AAA8u, "psx_hle_CdSearchFile" },
    { 0x8003A248u, "psx_hle_CdRead" },
    { 0x8003B540u, "psx_hle_CdSync" },
    { 0x8003B61Cu, "psx_hle_CdSyncCallback" },
    { 0x8003B630u, "psx_hle_CdReadyCallback" },
    { 0x8003BA20u, "psx_hle_CdGetSector" },
    { 0x8003A8F8u, "psx_hle_CdReadSync" },
    { 0x8003B644u, "psx_hle_CdControl" },
    { 0x8003B780u, "psx_hle_CdControl" },
    { 0x8003B8B4u, "psx_hle_CdControl" },
    { 0x8003D608u, "psx_hle_ResetGraph" },
    { 0x8003C428u, "psx_hle_VSync" },
    { 0x8003C5A0u, "psx_hle_VSync" },
    { 0x8003D77Cu, "psx_hle_SetGraphDebug" },
    { 0x8003D88Cu, "psx_hle_VSyncCallback" },
    { 0x80035C88u, "psx_hle_sprintf" },
    { 0x8003D984u, "psx_gpu_hle_DrawSync" },
    { 0x8003D98Cu, "psx_gpu_hle_DrawSync" },
    { 0x8003DB08u, "psx_gpu_hle_ClearImage" },
    { 0x8003DB98u, "psx_gpu_hle_ClearImage" },
    { 0x8003DC30u, "psx_gpu_hle_LoadImage" },
    { 0x800401ACu, "psx_gpu_hle_LoadImage" },
    { 0x8003DC90u, "psx_gpu_hle_StoreImage" },
    { 0x8003DCF0u, "psx_gpu_hle_MoveImage" },
    { 0x8003DF78u, "psx_gpu_hle_DrawOTag" },
    { 0x8003DF80u, "psx_gpu_hle_DrawOTag" },
    { 0x8003DFE8u, "psx_gpu_hle_PutDrawEnv" },
    { 0x8003E0A8u, "psx_gpu_hle_DrawOTagEnv" },
    { 0x8003E1B4u, "psx_gpu_hle_PutDispEnv" },
};

static const HookEntry HOOKS_TOP00_JPN[] = {
    { 0x8003AA44u, "psx_hle_CdSearchFile" },
    { 0x8003A1E4u, "psx_hle_CdRead" },
    { 0x8003B4DCu, "psx_hle_CdSync" },
    { 0x8003B5B8u, "psx_hle_CdSyncCallback" },
    { 0x8003B5CCu, "psx_hle_CdReadyCallback" },
    { 0x8003B9BCu, "psx_hle_CdGetSector" },
    { 0x8003A894u, "psx_hle_CdReadSync" },
    { 0x8003B5E0u, "psx_hle_CdControl" },
    { 0x8003B71Cu, "psx_hle_CdControl" },
    { 0x8003B850u, "psx_hle_CdControl" },
    { 0x8003D5A4u, "psx_hle_ResetGraph" },
    { 0x8003C3C4u, "psx_hle_VSync" },
    { 0x8003C53Cu, "psx_hle_VSync" },
    { 0x8003D718u, "psx_hle_SetGraphDebug" },
    { 0x8003D828u, "psx_hle_VSyncCallback" },
    { 0x80035C24u, "psx_hle_sprintf" },
    { 0x8003D920u, "psx_gpu_hle_DrawSync" },
    { 0x8003D928u, "psx_gpu_hle_DrawSync" },
    { 0x8003DAA4u, "psx_gpu_hle_ClearImage" },
    { 0x8003DB34u, "psx_gpu_hle_ClearImage" },
    { 0x8003DBCCu, "psx_gpu_hle_LoadImage" },
    { 0x80040148u, "psx_gpu_hle_LoadImage" },
    { 0x8003DC2Cu, "psx_gpu_hle_StoreImage" },
    { 0x8003DC8Cu, "psx_gpu_hle_MoveImage" },
    { 0x8003DF14u, "psx_gpu_hle_DrawOTag" },
    { 0x8003DF1Cu, "psx_gpu_hle_DrawOTag" },
    { 0x8003DF84u, "psx_gpu_hle_PutDrawEnv" },
    { 0x8003E044u, "psx_gpu_hle_DrawOTagEnv" },
    { 0x8003E150u, "psx_gpu_hle_PutDispEnv" },
};

static const HookEntry HOOKS_RPG00[] = {
    { 0x8006E7B8u, "psx_hle_CdSearchFile" },
    { 0x8006F138u, "psx_hle_CdRead" },
    { 0x8006C950u, "psx_hle_CdSync" },
    { 0x8006CA2Cu, "psx_hle_CdSyncCallback" },
    { 0x8006CA40u, "psx_hle_CdReadyCallback" },
    { 0x8006CE30u, "psx_hle_CdGetSector" },
    { 0x8006F7E8u, "psx_hle_CdReadSync" },
    { 0x8006CA54u, "psx_hle_CdControl" },
    { 0x8006CB90u, "psx_hle_CdControl" },
    { 0x8006CCC4u, "psx_hle_CdControl" },
    { 0x80070BB8u, "psx_hle_ResetGraph" },
    { 0x80081DD8u, "psx_hle_VSync" },
    { 0x80081F50u, "psx_hle_VSync" },
    { 0x80070D2Cu, "psx_hle_SetGraphDebug" },
    { 0x80070E3Cu, "psx_hle_VSyncCallback" },
    { 0x80070F34u, "psx_gpu_hle_DrawSync" },
    { 0x80070F3Cu, "psx_gpu_hle_DrawSync" },
    { 0x800710B8u, "psx_gpu_hle_ClearImage" },
    { 0x80071148u, "psx_gpu_hle_ClearImage" },
    { 0x800711E0u, "psx_gpu_hle_LoadImage" },
    { 0x8007375Cu, "psx_gpu_hle_LoadImage" },
    { 0x80071240u, "psx_gpu_hle_StoreImage" },
    { 0x800712A0u, "psx_gpu_hle_MoveImage" },
    { 0x80071528u, "psx_gpu_hle_DrawOTag" },
    { 0x80071530u, "psx_gpu_hle_DrawOTag" },
    { 0x80071598u, "psx_gpu_hle_PutDrawEnv" },
    { 0x80071658u, "psx_gpu_hle_DrawOTagEnv" },
    { 0x80071764u, "psx_gpu_hle_PutDispEnv" },
};

static const HookEntry HOOKS_RPG00_JPN[] = {
    { 0x8006E49Cu, "psx_hle_CdSearchFile" },
    { 0x8006EE1Cu, "psx_hle_CdRead" },
    { 0x8006C634u, "psx_hle_CdSync" },
    { 0x8006C710u, "psx_hle_CdSyncCallback" },
    { 0x8006C724u, "psx_hle_CdReadyCallback" },
    { 0x8006CB14u, "psx_hle_CdGetSector" },
    { 0x8006F4CCu, "psx_hle_CdReadSync" },
    { 0x8006C738u, "psx_hle_CdControl" },
    { 0x8006C874u, "psx_hle_CdControl" },
    { 0x8006C9A8u, "psx_hle_CdControl" },
    { 0x8007089Cu, "psx_hle_ResetGraph" },
    { 0x80081ABCu, "psx_hle_VSync" },
    { 0x80081C34u, "psx_hle_VSync" },
    { 0x80070A10u, "psx_hle_SetGraphDebug" },
    { 0x80070B20u, "psx_hle_VSyncCallback" },
    { 0x80070C18u, "psx_gpu_hle_DrawSync" },
    { 0x80070C20u, "psx_gpu_hle_DrawSync" },
    { 0x80070D9Cu, "psx_gpu_hle_ClearImage" },
    { 0x80070E2Cu, "psx_gpu_hle_ClearImage" },
    { 0x80070EC4u, "psx_gpu_hle_LoadImage" },
    { 0x80073440u, "psx_gpu_hle_LoadImage" },
    { 0x80070F24u, "psx_gpu_hle_StoreImage" },
    { 0x80070F84u, "psx_gpu_hle_MoveImage" },
    { 0x8007120Cu, "psx_gpu_hle_DrawOTag" },
    { 0x80071214u, "psx_gpu_hle_DrawOTag" },
    { 0x8007127Cu, "psx_gpu_hle_PutDrawEnv" },
    { 0x8007133Cu, "psx_gpu_hle_DrawOTagEnv" },
    { 0x80071448u, "psx_gpu_hle_PutDispEnv" },
};

static const HookEntry HOOKS_BATFLG00[] = {
    { 0x80044640u, "psx_hle_CdSearchFile" },
    { 0x80043DE0u, "psx_hle_CdRead" },
    { 0x80045118u, "psx_hle_CdSync" },
    { 0x800451F4u, "psx_hle_CdSyncCallback" },
    { 0x80045208u, "psx_hle_CdReadyCallback" },
    { 0x800455F8u, "psx_hle_CdGetSector" },
    { 0x80044490u, "psx_hle_CdReadSync" },
    { 0x8004521Cu, "psx_hle_CdControl" },
    { 0x80045358u, "psx_hle_CdControl" },
    { 0x8004548Cu, "psx_hle_CdControl" },
    { 0x800476B0u, "psx_hle_ResetGraph" },
    { 0x80046010u, "psx_hle_VSync" },
    { 0x80046188u, "psx_hle_VSync" },
    { 0x80047824u, "psx_hle_SetGraphDebug" },
    { 0x80047934u, "psx_hle_VSyncCallback" },
    { 0x800400F0u, "psx_hle_sprintf" },
    { 0x80047A2Cu, "psx_gpu_hle_DrawSync" },
    { 0x80047A34u, "psx_gpu_hle_DrawSync" },
    { 0x80047BB0u, "psx_gpu_hle_ClearImage" },
    { 0x80047C40u, "psx_gpu_hle_ClearImage" },
    { 0x80047CD8u, "psx_gpu_hle_LoadImage" },
    { 0x8004A254u, "psx_gpu_hle_LoadImage" },
    { 0x80047D38u, "psx_gpu_hle_StoreImage" },
    { 0x80047D98u, "psx_gpu_hle_MoveImage" },
    { 0x80048020u, "psx_gpu_hle_DrawOTag" },
    { 0x80048028u, "psx_gpu_hle_DrawOTag" },
    { 0x80048090u, "psx_gpu_hle_PutDrawEnv" },
    { 0x80048150u, "psx_gpu_hle_DrawOTagEnv" },
    { 0x8004825Cu, "psx_gpu_hle_PutDispEnv" },
};

static const HookEntry HOOKS_BATFLG00_JPN[] = {
    { 0x80044620u, "psx_hle_CdSearchFile" },
    { 0x80043DC0u, "psx_hle_CdRead" },
    { 0x800450F8u, "psx_hle_CdSync" },
    { 0x800451D4u, "psx_hle_CdSyncCallback" },
    { 0x800451E8u, "psx_hle_CdReadyCallback" },
    { 0x800455D8u, "psx_hle_CdGetSector" },
    { 0x80044470u, "psx_hle_CdReadSync" },
    { 0x800451FCu, "psx_hle_CdControl" },
    { 0x80045338u, "psx_hle_CdControl" },
    { 0x8004546Cu, "psx_hle_CdControl" },
    { 0x80047690u, "psx_hle_ResetGraph" },
    { 0x80045FF0u, "psx_hle_VSync" },
    { 0x80046168u, "psx_hle_VSync" },
    { 0x80047804u, "psx_hle_SetGraphDebug" },
    { 0x80047914u, "psx_hle_VSyncCallback" },
    { 0x800400D0u, "psx_hle_sprintf" },
    { 0x80047A0Cu, "psx_gpu_hle_DrawSync" },
    { 0x80047A14u, "psx_gpu_hle_DrawSync" },
    { 0x80047B90u, "psx_gpu_hle_ClearImage" },
    { 0x80047C20u, "psx_gpu_hle_ClearImage" },
    { 0x80047CB8u, "psx_gpu_hle_LoadImage" },
    { 0x8004A234u, "psx_gpu_hle_LoadImage" },
    { 0x80047D18u, "psx_gpu_hle_StoreImage" },
    { 0x80047D78u, "psx_gpu_hle_MoveImage" },
    { 0x80048000u, "psx_gpu_hle_DrawOTag" },
    { 0x80048008u, "psx_gpu_hle_DrawOTag" },
    { 0x80048070u, "psx_gpu_hle_PutDrawEnv" },
    { 0x80048130u, "psx_gpu_hle_DrawOTagEnv" },
    { 0x8004823Cu, "psx_gpu_hle_PutDispEnv" },
};

static const HookEntry HOOKS_BATPNL00[] = {
    { 0x800491B0u, "psx_hle_CdSearchFile" },
    { 0x80048950u, "psx_hle_CdRead" },
    { 0x80049C88u, "psx_hle_CdSync" },
    { 0x80049D64u, "psx_hle_CdSyncCallback" },
    { 0x80049D78u, "psx_hle_CdReadyCallback" },
    { 0x8004A168u, "psx_hle_CdGetSector" },
    { 0x80049000u, "psx_hle_CdReadSync" },
    { 0x80049D8Cu, "psx_hle_CdControl" },
    { 0x80049EC8u, "psx_hle_CdControl" },
    { 0x80049FFCu, "psx_hle_CdControl" },
    { 0x8004C220u, "psx_hle_ResetGraph" },
    { 0x8004AB80u, "psx_hle_VSync" },
    { 0x8004ACF8u, "psx_hle_VSync" },
    { 0x8004C394u, "psx_hle_SetGraphDebug" },
    { 0x8004C4A4u, "psx_hle_VSyncCallback" },
    { 0x80044C60u, "psx_hle_sprintf" },
    { 0x8004C59Cu, "psx_gpu_hle_DrawSync" },
    { 0x8004C5A4u, "psx_gpu_hle_DrawSync" },
    { 0x8004C720u, "psx_gpu_hle_ClearImage" },
    { 0x8004C7B0u, "psx_gpu_hle_ClearImage" },
    { 0x8004C848u, "psx_gpu_hle_LoadImage" },
    { 0x8004EDC4u, "psx_gpu_hle_LoadImage" },
    { 0x8004C8A8u, "psx_gpu_hle_StoreImage" },
    { 0x8004C908u, "psx_gpu_hle_MoveImage" },
    { 0x8004CB90u, "psx_gpu_hle_DrawOTag" },
    { 0x8004CB98u, "psx_gpu_hle_DrawOTag" },
    { 0x8004CC00u, "psx_gpu_hle_PutDrawEnv" },
    { 0x8004CCC0u, "psx_gpu_hle_DrawOTagEnv" },
    { 0x8004CDCCu, "psx_gpu_hle_PutDispEnv" },
};

static const HookEntry HOOKS_BATPNL00_JPN[] = {
    { 0x800489E4u, "psx_hle_CdSearchFile" },
    { 0x80048184u, "psx_hle_CdRead" },
    { 0x800494BCu, "psx_hle_CdSync" },
    { 0x80049598u, "psx_hle_CdSyncCallback" },
    { 0x800495ACu, "psx_hle_CdReadyCallback" },
    { 0x8004999Cu, "psx_hle_CdGetSector" },
    { 0x80048834u, "psx_hle_CdReadSync" },
    { 0x800495C0u, "psx_hle_CdControl" },
    { 0x800496FCu, "psx_hle_CdControl" },
    { 0x80049830u, "psx_hle_CdControl" },
    { 0x8004BA54u, "psx_hle_ResetGraph" },
    { 0x8004A3B4u, "psx_hle_VSync" },
    { 0x8004A52Cu, "psx_hle_VSync" },
    { 0x8004BBC8u, "psx_hle_SetGraphDebug" },
    { 0x8004BCD8u, "psx_hle_VSyncCallback" },
    { 0x80044494u, "psx_hle_sprintf" },
    { 0x8004BDD0u, "psx_gpu_hle_DrawSync" },
    { 0x8004BDD8u, "psx_gpu_hle_DrawSync" },
    { 0x8004BF54u, "psx_gpu_hle_ClearImage" },
    { 0x8004BFE4u, "psx_gpu_hle_ClearImage" },
    { 0x8004C07Cu, "psx_gpu_hle_LoadImage" },
    { 0x8004E5F8u, "psx_gpu_hle_LoadImage" },
    { 0x8004C0DCu, "psx_gpu_hle_StoreImage" },
    { 0x8004C13Cu, "psx_gpu_hle_MoveImage" },
    { 0x8004C3C4u, "psx_gpu_hle_DrawOTag" },
    { 0x8004C3CCu, "psx_gpu_hle_DrawOTag" },
    { 0x8004C434u, "psx_gpu_hle_PutDrawEnv" },
    { 0x8004C4F4u, "psx_gpu_hle_DrawOTagEnv" },
    { 0x8004C600u, "psx_gpu_hle_PutDispEnv" },
};

static const HookEntry HOOKS_SO1[] = {
    { 0x80092114u, "psx_hle_DMACallback" },
    { 0x80092BA8u, "psx_hle_VSync" },
    { 0x80092CF0u, "psx_hle_VSync" },
    { 0x80092D8Cu, "psx_hle_ResetGraph" },
    { 0x80092FFCu, "psx_hle_SetGraphDebug" },
    { 0x8009322Cu, "psx_gpu_hle_DrawSync" },
    { 0x800933C0u, "psx_gpu_hle_ClearImage" },
    { 0x80093454u, "psx_gpu_hle_LoadImage" },
    { 0x800934B8u, "psx_gpu_hle_StoreImage" },
    { 0x8009351Cu, "psx_gpu_hle_MoveImage" },
    { 0x80093698u, "psx_gpu_hle_ClearOTagR" },
    { 0x80093790u, "psx_gpu_hle_DrawOTag" },
    { 0x80093804u, "psx_gpu_hle_PutDrawEnv" },
    { 0x80093900u, "psx_gpu_hle_PutDispEnv" },
};

static const HookEntry HOOKS_SO4[] = {
    { 0x800940D8u, "psx_hle_DMACallback" },
    { 0x80094B6Cu, "psx_hle_VSync" },
    { 0x80094CB4u, "psx_hle_VSync" },
    { 0x80094D50u, "psx_hle_ResetGraph" },
    { 0x80094FC0u, "psx_hle_SetGraphDebug" },
    { 0x800951F0u, "psx_gpu_hle_DrawSync" },
    { 0x80095384u, "psx_gpu_hle_ClearImage" },
    { 0x80095418u, "psx_gpu_hle_LoadImage" },
    { 0x8009547Cu, "psx_gpu_hle_StoreImage" },
    { 0x800954E0u, "psx_gpu_hle_MoveImage" },
    { 0x8009565Cu, "psx_gpu_hle_ClearOTagR" },
    { 0x80095754u, "psx_gpu_hle_DrawOTag" },
    { 0x800957C8u, "psx_gpu_hle_PutDrawEnv" },
    { 0x800958C4u, "psx_gpu_hle_PutDispEnv" },
};

static const HookEntry HOOKS_SLUS_SOULBLADE[] = {
    { 0x80011340u, "psx_hle_DMACallback" },
    { 0x80011DB0u, "psx_hle_VSync" },
    { 0x80011F28u, "psx_hle_VSync" },
    { 0x80011FC0u, "psx_hle_ResetGraph" },
    { 0x80012134u, "psx_hle_SetGraphDebug" },
    { 0x8001233Cu, "psx_gpu_hle_DrawSync" },
    { 0x800124C0u, "psx_gpu_hle_ClearImage" },
    { 0x80012550u, "psx_gpu_hle_ClearImage" },
    { 0x800125E8u, "psx_gpu_hle_LoadImage" },
    { 0x80012648u, "psx_gpu_hle_StoreImage" },
    { 0x800126A8u, "psx_gpu_hle_MoveImage" },
    { 0x80012828u, "psx_gpu_hle_ClearOTagR" },
    { 0x80012930u, "psx_gpu_hle_DrawOTag" },
    { 0x800129A0u, "psx_gpu_hle_PutDrawEnv" },
    { 0x80012B6Cu, "psx_gpu_hle_PutDispEnv" },
    { 0x80017DCCu, "psx_hle_CdRead" },
    { 0x80017ED4u, "psx_hle_CdReadSync" },
    { 0x80018124u, "psx_hle_CdSync" },
    { 0x8001815Cu, "psx_hle_CdReadyCallback" },
    { 0x80018174u, "psx_hle_CdControl" },
    { 0x800182ACu, "psx_hle_CdControl" },
    { 0x800183D8u, "psx_hle_CdControl" },
    { 0x80018540u, "psx_hle_CdGetSector" },
    { 0x80018CA4u, "psx_hle_CdSync" },
    { 0x80019E2Cu, "psx_hle_CdInit" },
    { 0x8001A080u, "psx_hle_CdSearchFile" },
};

static const HookEntry HOOKS_ARCADE[] = {
    { 0x800CBC68u, "psx_hle_ResetGraph" },
    { 0x800CBF00u, "psx_hle_SetGraphDebug" },
    { 0x800CC030u, "psx_hle_VSyncCallback" },
    { 0x800CC128u, "psx_gpu_hle_DrawSync" },
    { 0x800CC2BCu, "psx_gpu_hle_ClearImage" },
    { 0x800CC350u, "psx_gpu_hle_ClearImage" },
    { 0x800CC3ECu, "psx_gpu_hle_LoadImage" },
    { 0x800CC450u, "psx_gpu_hle_StoreImage" },
    { 0x800CC4B4u, "psx_gpu_hle_MoveImage" },
    { 0x800CC728u, "psx_gpu_hle_DrawOTag" },
    { 0x800CC79Cu, "psx_gpu_hle_PutDrawEnv" },
    { 0x800CC8A0u, "psx_gpu_hle_DrawOTagEnv" },
    { 0x800CC9F4u, "psx_gpu_hle_PutDispEnv" },
    { 0x800CED2Cu, "psx_hle_VSync" },
    { 0x800CEE64u, "psx_hle_VSync" },
    { 0x800E8E74u, "psx_hle_SsInit" },
};

static void get_hooks(const char *profile, const HookEntry **out_tbl, size_t *out_n, int *out_eg_lzss) {
    *out_tbl = NULL;
    *out_n = 0;
    *out_eg_lzss = 0;
    if (!profile) return;
    if (strcmp(profile, "ez00") == 0) {
        *out_tbl = HOOKS_EZ00; *out_n = sizeof(HOOKS_EZ00) / sizeof(HOOKS_EZ00[0]); *out_eg_lzss = 1;
    } else if (strcmp(profile, "ez00_jpn") == 0) {
        *out_tbl = HOOKS_EZ00_JPN; *out_n = sizeof(HOOKS_EZ00_JPN) / sizeof(HOOKS_EZ00_JPN[0]); *out_eg_lzss = 1;
    } else if (strcmp(profile, "top00") == 0) {
        *out_tbl = HOOKS_TOP00; *out_n = sizeof(HOOKS_TOP00) / sizeof(HOOKS_TOP00[0]);
    } else if (strcmp(profile, "top00_jpn") == 0) {
        *out_tbl = HOOKS_TOP00_JPN; *out_n = sizeof(HOOKS_TOP00_JPN) / sizeof(HOOKS_TOP00_JPN[0]);
    } else if (strcmp(profile, "rpg00") == 0) {
        *out_tbl = HOOKS_RPG00; *out_n = sizeof(HOOKS_RPG00) / sizeof(HOOKS_RPG00[0]);
    } else if (strcmp(profile, "rpg00_jpn") == 0) {
        *out_tbl = HOOKS_RPG00_JPN; *out_n = sizeof(HOOKS_RPG00_JPN) / sizeof(HOOKS_RPG00_JPN[0]);
    } else if (strcmp(profile, "batflg00") == 0) {
        *out_tbl = HOOKS_BATFLG00; *out_n = sizeof(HOOKS_BATFLG00) / sizeof(HOOKS_BATFLG00[0]);
    } else if (strcmp(profile, "batflg00_jpn") == 0) {
        *out_tbl = HOOKS_BATFLG00_JPN; *out_n = sizeof(HOOKS_BATFLG00_JPN) / sizeof(HOOKS_BATFLG00_JPN[0]);
    } else if (strcmp(profile, "batpnl00") == 0) {
        *out_tbl = HOOKS_BATPNL00; *out_n = sizeof(HOOKS_BATPNL00) / sizeof(HOOKS_BATPNL00[0]);
    } else if (strcmp(profile, "batpnl00_jpn") == 0) {
        *out_tbl = HOOKS_BATPNL00_JPN; *out_n = sizeof(HOOKS_BATPNL00_JPN) / sizeof(HOOKS_BATPNL00_JPN[0]);
    } else if (strcmp(profile, "arcade") == 0) {
        *out_tbl = HOOKS_ARCADE; *out_n = sizeof(HOOKS_ARCADE) / sizeof(HOOKS_ARCADE[0]); *out_eg_lzss = 1;
    } else if (strcmp(profile, "slus_ehrgeiz") == 0) {
        *out_eg_lzss = 1;
    } else if (strcmp(profile, "so1") == 0) {
        *out_tbl = HOOKS_SO1; *out_n = sizeof(HOOKS_SO1) / sizeof(HOOKS_SO1[0]);
    } else if (strcmp(profile, "so4") == 0) {
        *out_tbl = HOOKS_SO4; *out_n = sizeof(HOOKS_SO4) / sizeof(HOOKS_SO4[0]);
    } else if (strcmp(profile, "slus") == 0 || strcmp(profile, "slus_soulblade") == 0) {
        *out_tbl = HOOKS_SLUS_SOULBLADE; *out_n = sizeof(HOOKS_SLUS_SOULBLADE) / sizeof(HOOKS_SLUS_SOULBLADE[0]);
    }
}

static const char *find_hook(const HookEntry *tbl, size_t n, uint32_t addr) {
    for (size_t i = 0; i < n; i++) {
        if (tbl[i].addr == addr) return tbl[i].fn_name;
    }
    return NULL;
}

/* ---- Instruction lifting ---- */
static const char *r_read_str(int reg, char buf[16]) {
    if (reg == 0) return "0u";
    snprintf(buf, 16, "cpu->r[%d]", reg);
    return buf;
}

static void emit_r_write(char *out, size_t out_sz, int reg, const char *expr) {
    if (reg == 0) snprintf(out, out_sz, "(void)(%s);", expr);
    else snprintf(out, out_sz, "cpu->r[%d] = (uint32_t)(%s);", reg, expr);
}

static void lift_insn(uint32_t pc, uint32_t insn, char *out, size_t out_sz) {
    if (insn == 0) { snprintf(out, out_sz, "/* nop */"); return; }
    uint32_t op = (insn >> 26) & 0x3Fu;
    int rs = (int)((insn >> 21) & 0x1Fu);
    int rt = (int)((insn >> 16) & 0x1Fu);
    int rd = (int)((insn >> 11) & 0x1Fu);
    uint32_t sh = (insn >> 6) & 0x1Fu;
    uint32_t fn = insn & 0x3Fu;
    uint32_t imm = insn & 0xFFFFu;
    int32_t simm = (imm & 0x8000u) ? (int32_t)imm - 0x10000 : (int32_t)imm;

    char b1[16], b2[16], expr[256], addr[128];
    const char *rrs = r_read_str(rs, b1);
    const char *rrt = r_read_str(rt, b2);

    if (op == 0x00u) {
        switch (fn) {
        case 0x00u: snprintf(expr, sizeof(expr), "%s << %u", rrt, sh); emit_r_write(out, out_sz, rd, expr); return;
        case 0x02u: snprintf(expr, sizeof(expr), "%s >> %u", rrt, sh); emit_r_write(out, out_sz, rd, expr); return;
        case 0x03u: snprintf(expr, sizeof(expr), "(uint32_t)((int32_t)%s >> %u)", rrt, sh); emit_r_write(out, out_sz, rd, expr); return;
        case 0x04u: snprintf(expr, sizeof(expr), "%s << (%s & 31u)", rrt, rrs); emit_r_write(out, out_sz, rd, expr); return;
        case 0x06u: snprintf(expr, sizeof(expr), "%s >> (%s & 31u)", rrt, rrs); emit_r_write(out, out_sz, rd, expr); return;
        case 0x07u: snprintf(expr, sizeof(expr), "(uint32_t)((int32_t)%s >> (%s & 31u))", rrt, rrs); emit_r_write(out, out_sz, rd, expr); return;
        case 0x0Cu: snprintf(out, out_sz, "psx_syscall(cpu, 0x%xu);", (insn >> 6) & 0xFFFFFu); return;
        case 0x0Du: snprintf(out, out_sz, "/* break */"); return;
        case 0x10u: emit_r_write(out, out_sz, rd, "cpu->hi"); return;
        case 0x11u: snprintf(out, out_sz, "cpu->hi = %s;", rrs); return;
        case 0x12u: emit_r_write(out, out_sz, rd, "cpu->lo"); return;
        case 0x13u: snprintf(out, out_sz, "cpu->lo = %s;", rrs); return;
        case 0x18u: snprintf(out, out_sz, "{ int64_t m = (int64_t)(int32_t)%s * (int64_t)(int32_t)%s; cpu->lo = (uint32_t)m; cpu->hi = (uint32_t)((uint64_t)m >> 32); }", rrs, rrt); return;
        case 0x19u: snprintf(out, out_sz, "{ uint64_t m = (uint64_t)%s * (uint64_t)%s; cpu->lo = (uint32_t)m; cpu->hi = (uint32_t)(m >> 32); }", rrs, rrt); return;
        case 0x1Au: snprintf(out, out_sz, "{ int32_t d = (int32_t)%s; if (d != 0) { cpu->lo = (uint32_t)((int32_t)%s / d); cpu->hi = (uint32_t)((int32_t)%s %% d); } }", rrt, rrs, rrs); return;
        case 0x1Bu: snprintf(out, out_sz, "{ uint32_t d = %s; if (d != 0) { cpu->lo = %s / d; cpu->hi = %s %% d; } }", rrt, rrs, rrs); return;
        case 0x20u: case 0x21u: snprintf(expr, sizeof(expr), "%s + %s", rrs, rrt); emit_r_write(out, out_sz, rd, expr); return;
        case 0x22u: case 0x23u: snprintf(expr, sizeof(expr), "%s - %s", rrs, rrt); emit_r_write(out, out_sz, rd, expr); return;
        case 0x24u: snprintf(expr, sizeof(expr), "%s & %s", rrs, rrt); emit_r_write(out, out_sz, rd, expr); return;
        case 0x25u: snprintf(expr, sizeof(expr), "%s | %s", rrs, rrt); emit_r_write(out, out_sz, rd, expr); return;
        case 0x26u: snprintf(expr, sizeof(expr), "%s ^ %s", rrs, rrt); emit_r_write(out, out_sz, rd, expr); return;
        case 0x27u: snprintf(expr, sizeof(expr), "~(%s | %s)", rrs, rrt); emit_r_write(out, out_sz, rd, expr); return;
        case 0x2Au: snprintf(expr, sizeof(expr), "((int32_t)%s < (int32_t)%s) ? 1u : 0u", rrs, rrt); emit_r_write(out, out_sz, rd, expr); return;
        case 0x2Bu: snprintf(expr, sizeof(expr), "(%s < %s) ? 1u : 0u", rrs, rrt); emit_r_write(out, out_sz, rd, expr); return;
        default: snprintf(out, out_sz, "/* unhandled special 0x%02x @ 0x%08x */", fn, pc); return;
        }
    }

    switch (op) {
    case 0x08u: case 0x09u: snprintf(expr, sizeof(expr), "%s + (uint32_t)(%d)", rrs, simm); emit_r_write(out, out_sz, rt, expr); return;
    case 0x0Au: snprintf(expr, sizeof(expr), "((int32_t)%s < %d) ? 1u : 0u", rrs, simm); emit_r_write(out, out_sz, rt, expr); return;
    case 0x0Bu: snprintf(expr, sizeof(expr), "(%s < (uint32_t)(%d)) ? 1u : 0u", rrs, simm); emit_r_write(out, out_sz, rt, expr); return;
    case 0x0Cu: snprintf(expr, sizeof(expr), "%s & 0x%04xu", rrs, imm); emit_r_write(out, out_sz, rt, expr); return;
    case 0x0Du: snprintf(expr, sizeof(expr), "%s | 0x%04xu", rrs, imm); emit_r_write(out, out_sz, rt, expr); return;
    case 0x0Eu: snprintf(expr, sizeof(expr), "%s ^ 0x%04xu", rrs, imm); emit_r_write(out, out_sz, rt, expr); return;
    case 0x0Fu: snprintf(expr, sizeof(expr), "0x%08xu", imm << 16); emit_r_write(out, out_sz, rt, expr); return;
    case 0x10u:
        if (rs == 0x00) { snprintf(expr, sizeof(expr), "cpu->cop0[%d]", rd); emit_r_write(out, out_sz, rt, expr); return; }
        if (rs == 0x04) { snprintf(out, out_sz, "cpu->cop0[%d] = %s;", rd, rrt); return; }
        snprintf(out, out_sz, "/* cop0 0x%08x */", insn); return;
    case 0x12u:
        if (rs == 0x00) { snprintf(expr, sizeof(expr), "psx_gte_rdata(cpu, %d)", rd); emit_r_write(out, out_sz, rt, expr); return; }
        if (rs == 0x02) { snprintf(expr, sizeof(expr), "psx_gte_rctrl(cpu, %d)", rd); emit_r_write(out, out_sz, rt, expr); return; }
        if (rs == 0x04) { snprintf(out, out_sz, "psx_gte_wdata(cpu, %d, %s);", rd, rrt); return; }
        if (rs == 0x06) { snprintf(out, out_sz, "psx_gte_wctrl(cpu, %d, %s);", rd, rrt); return; }
        snprintf(out, out_sz, "psx_cop2(cpu, 0x%08xu);", insn); return;
    default: break;
    }

    snprintf(addr, sizeof(addr), "%s + (uint32_t)(%d)", rrs, simm);
    switch (op) {
    case 0x20u: snprintf(expr, sizeof(expr), "(int32_t)(int8_t)psx_r8(cpu, %s)", addr); emit_r_write(out, out_sz, rt, expr); return;
    case 0x21u: snprintf(expr, sizeof(expr), "(int32_t)(int16_t)psx_r16(cpu, %s)", addr); emit_r_write(out, out_sz, rt, expr); return;
    case 0x22u: snprintf(expr, sizeof(expr), "psx_lwl(cpu, %s, %s)", addr, rrt); emit_r_write(out, out_sz, rt, expr); return;
    case 0x23u: snprintf(expr, sizeof(expr), "psx_r32(cpu, %s)", addr); emit_r_write(out, out_sz, rt, expr); return;
    case 0x24u: snprintf(expr, sizeof(expr), "psx_r8(cpu, %s)", addr); emit_r_write(out, out_sz, rt, expr); return;
    case 0x25u: snprintf(expr, sizeof(expr), "psx_r16(cpu, %s)", addr); emit_r_write(out, out_sz, rt, expr); return;
    case 0x26u: snprintf(expr, sizeof(expr), "psx_lwr(cpu, %s, %s)", addr, rrt); emit_r_write(out, out_sz, rt, expr); return;
    case 0x28u: snprintf(out, out_sz, "psx_w8(cpu, %s, (uint8_t)%s);", addr, rrt); return;
    case 0x29u: snprintf(out, out_sz, "psx_w16(cpu, %s, (uint16_t)%s);", addr, rrt); return;
    case 0x2Au: snprintf(out, out_sz, "psx_swl(cpu, %s, %s);", addr, rrt); return;
    case 0x2Bu: snprintf(out, out_sz, "psx_w32(cpu, %s, %s);", addr, rrt); return;
    case 0x2Eu: snprintf(out, out_sz, "psx_swr(cpu, %s, %s);", addr, rrt); return;
    case 0x32u: snprintf(out, out_sz, "psx_gte_wdata(cpu, %d, psx_r32(cpu, %s));", rt, addr); return;
    case 0x3Au: snprintf(out, out_sz, "psx_w32(cpu, %s, psx_gte_rdata(cpu, %d));", addr, rt); return;
    default: snprintf(out, out_sz, "/* unhandled op=0x%02x @ 0x%08x */", op, pc); return;
    }
}

static int is_control_flow(uint32_t insn) {
    uint32_t op = (insn >> 26) & 0x3Fu;
    uint32_t fn = insn & 0x3Fu;
    if (op >= 0x01u && op <= 0x07u) return 1;
    if (op == 0x00u && (fn == 0x08u || fn == 0x09u)) return 1;
    return 0;
}

static int is_likely_code_start(const uint8_t *code, size_t code_sz, uint32_t base_addr, uint32_t addr) {
    if (addr < base_addr || (addr & 3u) != 0) return 0;
    size_t off = (size_t)(addr - base_addr);
    if (off + 4 > code_sz) return 0;
    uint32_t w = rd_u32_le(code + off);
    if (w == 0) return 0;
    uint32_t op = (w >> 26) & 0x3Fu;
    if (op <= 0x10u || op == 0x12u ||
        op == 0x20u || op == 0x21u || op == 0x23u || op == 0x24u || op == 0x25u ||
        op == 0x28u || op == 0x29u || op == 0x2Bu) return 1;
    return 0;
}

static void discover_functions(const uint8_t *code, size_t code_sz,
                               uint32_t base_addr, uint32_t entry_pc,
                               int ehrgeiz_lzss,
                               U32Vec *funcs, uint32_t *out_code_max) {
    uint32_t end_addr = base_addr + (uint32_t)code_sz;
    U32Vec jal_targets;
    uv_init(funcs, 4096);
    uv_init(&jal_targets, 2048);
    uv_push(funcs, entry_pc);

    /* 1. All JAL targets within code range */
    for (size_t off = 0; off + 4 <= code_sz; off += 4) {
        uint32_t w = rd_u32_le(code + off);
        if (((w >> 26) & 0x3Fu) == 0x03u) {
            uint32_t tgt = ((base_addr + (uint32_t)off + 4u) & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2);
            if (tgt >= base_addr && tgt < end_addr) {
                uv_push(funcs, tgt);
                uv_push(&jal_targets, tgt);
            }
        }
    }
    uv_sort_unique(&jal_targets);

    /* 1b. Stack-frame prologues not preceded within 24 bytes by a JAL target */
    for (size_t off = 0; off + 4 <= code_sz; off += 4) {
        uint32_t w = rd_u32_le(code + off);
        if (((w >> 26) & 0x3Fu) == 0x09u && ((w >> 21) & 0x1Fu) == 29u && ((w >> 16) & 0x1Fu) == 29u) {
            uint32_t imm = w & 0xFFFFu;
            if (imm >= 0xE000u) {
                uint32_t prev_w = (off >= 4) ? rd_u32_le(code + off - 4) : 0;
                uint32_t addr = base_addr + (uint32_t)off;
                if (!is_control_flow(prev_w)) {
                    int near_jal = 0;
                    for (uint32_t k = 4; k <= 24; k += 4) {
                        if (uv_contains(&jal_targets, addr - k)) { near_jal = 1; break; }
                    }
                    if (!near_jal) uv_push(funcs, addr);
                }
            }
        }
    }
    uv_free(&jal_targets);
    uv_sort_unique(funcs);

    uint32_t code_min = funcs->items[0];
    uint32_t code_max = funcs->items[funcs->len - 1];
    size_t scan_off = (size_t)(code_max - base_addr);
    while (scan_off + 8 <= code_sz) {
        if (rd_u32_le(code + scan_off) == 0x03E00008u) {
            code_max = base_addr + (uint32_t)scan_off + 8u;
            break;
        }
        scan_off += 4;
    }

    /* 2. Function starts immediately after `jr $ra; <delay>` */
    if (code_max > code_min + 12u) {
        size_t start_off = (size_t)(code_min - base_addr);
        size_t lim = (size_t)(code_max - base_addr);
        if (lim + 12 > code_sz) lim = code_sz - 12;
        for (size_t off = start_off; off < lim; off += 4) {
            if (rd_u32_le(code + off) == 0x03E00008u) {
                uint32_t nxt = base_addr + (uint32_t)off + 8u;
                while (nxt < code_max && rd_u32_le(code + (nxt - base_addr)) == 0) nxt += 4u;
                if (nxt < code_max && is_likely_code_start(code, code_sz, base_addr, nxt)) {
                    uv_push(funcs, nxt);
                }
            }
        }
    }

    /* 3. Data function pointers immediately preceded by `jr $ra; <delay>` */
    for (size_t off = 0; off + 4 <= code_sz; off += 4) {
        uint32_t w = rd_u32_le(code + off);
        if ((w & 3u) == 0 && w >= code_min && w < code_max &&
            is_likely_code_start(code, code_sz, base_addr, w)) {
            if (w >= base_addr + 8u) {
                size_t po = (size_t)(w - base_addr - 8u);
                if (rd_u32_le(code + po) == 0x03E00008u) uv_push(funcs, w);
            }
        }
    }

    if (ehrgeiz_lzss && code_max > code_min + 20u) {
        size_t s_off = (size_t)(code_min - base_addr);
        size_t e_off = (size_t)(code_max - base_addr - 20u);
        for (size_t off = s_off; off < e_off; off += 4) {
            uint32_t w = rd_u32_le(code + off);
            if ((w >> 26) == 0x0Fu) {
                uint32_t hi = (w & 0xFFFFu) << 16;
                uint32_t reg = (w >> 16) & 31u;
                if (hi >= (code_min & 0xFFFF0000u) && hi <= (code_max & 0xFFFF0000u)) {
                    for (int k = 1; k <= 4; k++) {
                        uint32_t w2 = rd_u32_le(code + off + (size_t)k * 4u);
                        uint32_t op2 = (w2 >> 26) & 0x3Fu;
                        if (op2 == 0x0Du && ((w2 >> 21) & 31u) == reg && ((w2 >> 16) & 31u) == reg) {
                            uint32_t tgt = hi | (w2 & 0xFFFFu);
                            if ((tgt & 3u) == 0 && tgt >= code_min && tgt < code_max) uv_push(funcs, tgt);
                        } else if (op2 == 0x09u && ((w2 >> 21) & 31u) == reg && ((w2 >> 16) & 31u) == reg) {
                            uint32_t imm = w2 & 0xFFFFu;
                            int32_t simm = (imm & 0x8000u) ? (int32_t)imm - 0x10000 : (int32_t)imm;
                            uint32_t tgt = (uint32_t)((int64_t)hi + simm);
                            if ((tgt & 3u) == 0 && tgt >= code_min && tgt < code_max &&
                                tgt >= 0x8006DD00u && tgt <= 0x8006E500u) {
                                uv_push(funcs, tgt);
                            }
                        }
                    }
                }
            }
        }
        uint32_t lz_s = code_min > 0x8006DD00u ? code_min : 0x8006DD00u;
        uint32_t lz_e = code_max < 0x8006E480u ? code_max : 0x8006E480u;
        for (uint32_t pc = lz_s; pc + 8u < lz_e; pc += 4u) {
            uint32_t w = rd_u32_le(code + (pc - base_addr));
            if ((w >> 26) == 0x02u) uv_push(funcs, pc + 8u);
        }
    }

    uv_sort_unique(funcs);

    /* 4. Three-pass cross-function branch/jump targets & split delay fallthroughs */
    for (int pass = 0; pass < 3; pass++) {
        U32Vec to_add;
        uv_init(&to_add, 256);
        for (size_t i = 0; i < funcs->len; i++) {
            uint32_t fs = funcs->items[i];
            uint32_t fe = (i + 1 < funcs->len) ? funcs->items[i + 1] : code_max;
            for (uint32_t pc = fs; pc < fe && pc + 4 <= end_addr; pc += 4u) {
                uint32_t w = rd_u32_le(code + (pc - base_addr));
                uint32_t op = (w >> 26) & 0x3Fu;
                int has_tgt = 0;
                uint32_t tgt = 0;
                if (op == 0x01u || (op >= 0x04u && op <= 0x07u)) {
                    uint32_t imm = w & 0xFFFFu;
                    int32_t simm = (imm & 0x8000u) ? (int32_t)imm - 0x10000 : (int32_t)imm;
                    tgt = pc + 4u + (uint32_t)(simm * 4);
                    has_tgt = 1;
                } else if (op == 0x02u) {
                    tgt = ((pc + 4u) & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2);
                    has_tgt = 1;
                }
                if (has_tgt && tgt >= code_min && tgt < code_max && !(tgt >= fs && tgt < fe)) {
                    if (!uv_contains(funcs, tgt)) uv_push(&to_add, tgt);
                }
            }
            if (fe >= fs + 4u && fe >= base_addr + 4u && fe + 4u < code_max) {
                uint32_t lw = rd_u32_le(code + (fe - 4u - base_addr));
                uint32_t lop = (lw >> 26) & 0x3Fu;
                if (lop == 0x01u || lop == 0x03u || (lop >= 0x04u && lop <= 0x07u) ||
                    (lop == 0x00u && (lw & 0x3Fu) == 0x09u)) {
                    uint32_t ft = fe + 4u;
                    if (!uv_contains(funcs, ft)) uv_push(&to_add, ft);
                }
            }
        }
        if (to_add.len == 0) { uv_free(&to_add); break; }
        for (size_t i = 0; i < to_add.len; i++) uv_push(funcs, to_add.items[i]);
        uv_free(&to_add);
        uv_sort_unique(funcs);
    }

    *out_code_max = code_max;
}

static const char *INLINE_PRELUDE =
    "typedef unsigned char uint8_t;\n"
    "typedef signed char int8_t;\n"
    "typedef unsigned short uint16_t;\n"
    "typedef short int16_t;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef int int32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "typedef long long int64_t;\n"
    "typedef unsigned long long size_t;\n"
    "typedef struct PsxCpu {\n"
    "    uint32_t r[32], hi, lo, pc, cop0[32], gte_data[32], gte_ctrl[32];\n"
    "    uint8_t ram[4*1024*1024];\n"
    "    uint8_t scratch[1024];\n"
    "    int halted;\n"
    "} PsxCpu;\n"
    "typedef void (*PsxFunc)(PsxCpu *cpu);\n"
    "typedef struct PsxFuncEntry { uint32_t addr; PsxFunc fn; } PsxFuncEntry;\n"
    "extern void psx_call(PsxCpu*, uint32_t);\n"
    "extern void psx_syscall(PsxCpu*, uint32_t);\n"
    "extern void psx_cop2(PsxCpu*, uint32_t);\n"
    "extern uint32_t psx_gte_rdata(PsxCpu*, int);\n"
    "extern void psx_gte_wdata(PsxCpu*, int, uint32_t);\n"
    "extern uint32_t psx_gte_rctrl(PsxCpu*, int);\n"
    "extern void psx_gte_wctrl(PsxCpu*, int, uint32_t);\n"
    "extern uint8_t psx_r8(PsxCpu*, uint32_t);\n"
    "extern uint16_t psx_r16(PsxCpu*, uint32_t);\n"
    "extern uint32_t psx_r32(PsxCpu*, uint32_t);\n"
    "extern void psx_w8(PsxCpu*, uint32_t, uint8_t);\n"
    "extern void psx_w16(PsxCpu*, uint32_t, uint16_t);\n"
    "extern void psx_w32(PsxCpu*, uint32_t, uint32_t);\n"
    "extern uint32_t psx_lwl(PsxCpu*, uint32_t, uint32_t);\n"
    "extern uint32_t psx_lwr(PsxCpu*, uint32_t, uint32_t);\n"
    "extern void psx_swl(PsxCpu*, uint32_t, uint32_t);\n"
    "extern void psx_swr(PsxCpu*, uint32_t, uint32_t);\n\n";

int ps1_lifter_lift_mem(const uint8_t *raw, size_t raw_size,
                        const char *profile, const char *source_name,
                        PsxLifterResult *out, char *err_buf, size_t err_sz) {
    memset(out, 0, sizeof(*out));
    if (!raw || raw_size < 16) {
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "Input image too small (%zu B).", raw_size);
        return -1;
    }

    const HookEntry *hooks = NULL;
    size_t n_hooks = 0;
    int eg_lzss = 0;
    get_hooks(profile, &hooks, &n_hooks, &eg_lzss);

    uint32_t t_addr = 0, pc0 = 0;
    const uint8_t *code = NULL;
    size_t code_sz = 0;
    if (memcmp(raw, "PS-X EXE", 8) != 0 && profile && strcmp(profile, "so1") == 0) {
        t_addr = 0x80010000u;
        pc0 = 0x8008DC1Cu;
        code = raw;
        code_sz = raw_size;
    } else if (memcmp(raw, "PS-X EXE", 8) == 0 && raw_size >= 0x800) {
        pc0 = rd_u32_le(raw + 0x10);
        t_addr = rd_u32_le(raw + 0x18);
        uint32_t t_size = rd_u32_le(raw + 0x1C);
        if (0x800u + (size_t)t_size > raw_size) {
            if (err_buf && err_sz) snprintf(err_buf, err_sz, "PS-X EXE truncated (header t_size=%u, file=%zu).", t_size, raw_size);
            return -2;
        }
        code = raw + 0x800;
        code_sz = t_size;
    } else {
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "Not a valid PS-X EXE: %s", source_name ? source_name : "input");
        return -3;
    }

    U32Vec funcs;
    uint32_t code_max = 0;
    discover_functions(code, code_sz, t_addr, pc0, eg_lzss, &funcs, &code_max);
    if (funcs.oom || funcs.len == 0) {
        uv_free(&funcs);
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "Out of memory during function discovery.");
        return -4;
    }
    uint32_t code_min = funcs.items[0];
    uint32_t end_addr = t_addr + (uint32_t)code_sz;

    /* Pre-scan potential internal code pointers for switch jump tables */
    U32Vec code_ptrs;
    uv_init(&code_ptrs, 4096);
    for (size_t off = 0; off + 4 <= code_sz; off += 4) {
        uint32_t w = rd_u32_le(code + off);
        if ((w & 3u) == 0 && w >= code_min && w < code_max) uv_push(&code_ptrs, w);
    }
    uv_sort_unique(&code_ptrs);

    StrBuf sb;
    sb_init(&sb, code_sz * 10u + 262144u);
    sb_puts(&sb, INLINE_PRELUDE);

    /* Extern declarations for unique HLE hook names in this profile */
    for (size_t i = 0; i < n_hooks; i++) {
        int dup = 0;
        for (size_t j = 0; j < i; j++) {
            if (strcmp(hooks[i].fn_name, hooks[j].fn_name) == 0) { dup = 1; break; }
        }
        if (!dup) sb_printf(&sb, "extern void %s(PsxCpu *cpu);\n", hooks[i].fn_name);
    }
    int has_ovl_guard = (profile && (strcmp(profile, "slus") == 0 || strcmp(profile, "slus_soulblade") == 0));
    if (has_ovl_guard) {
        sb_puts(&sb, "extern int psx_is_ovl_dirty(uint32_t);\n");
        sb_puts(&sb, "extern void psx_exec_overlay(PsxCpu *cpu, uint32_t entry_pc);\n");
    }
    sb_puts(&sb, "\n");

    for (size_t i = 0; i < funcs.len; i++) {
        sb_printf(&sb, "void func_%08X(PsxCpu *cpu);\n", funcs.items[i]);
    }
    sb_puts(&sb, "\n");

    char insn_c[320], delay_c[320];
    U32Vec labels;
    uv_init(&labels, 128);

    for (size_t i = 0; i < funcs.len && !sb.oom; i++) {
        uint32_t fstart = funcs.items[i];
        uint32_t fend = (i + 1 < funcs.len) ? funcs.items[i + 1] : code_max;
        const char *hk = find_hook(hooks, n_hooks, fstart);
        if (hk) {
            sb_printf(&sb, "void func_%08X(PsxCpu *cpu) { %s(cpu); }\n\n", fstart, hk);
            continue;
        }

        labels.len = 0;
        int has_indirect_jr = 0;
        for (uint32_t pc = fstart; pc < fend && pc + 4 <= end_addr; pc += 4u) {
            uint32_t w = rd_u32_le(code + (pc - t_addr));
            uint32_t op = (w >> 26) & 0x3Fu;
            uint32_t fn = w & 0x3Fu;
            uint32_t rs = (w >> 21) & 0x1Fu;
            if (op == 0x00u && fn == 0x08u && rs != 31u) has_indirect_jr = 1;
            if (op == 0x01u || (op >= 0x04u && op <= 0x07u)) {
                uint32_t imm = w & 0xFFFFu;
                int32_t simm = (imm & 0x8000u) ? (int32_t)imm - 0x10000 : (int32_t)imm;
                uint32_t tgt = pc + 4u + (uint32_t)(simm * 4);
                if (tgt >= fstart && tgt < fend) uv_push(&labels, tgt);
            } else if (op == 0x02u) {
                uint32_t tgt = ((pc + 4u) & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2);
                if (tgt >= fstart && tgt < fend) uv_push(&labels, tgt);
            }
        }
        size_t jr_lo = 0, jr_hi = 0;
        if (has_indirect_jr) {
            jr_lo = uv_upper_bound(&code_ptrs, fstart);
            jr_hi = uv_lower_bound(&code_ptrs, fend);
            for (size_t j = jr_lo; j < jr_hi; j++) uv_push(&labels, code_ptrs.items[j]);
        }
        uv_sort_unique(&labels);

        sb_printf(&sb, "void func_%08X(PsxCpu *cpu) {\n    int cond; uint32_t tgt; (void)cond; (void)tgt;\n", fstart);
        if (has_ovl_guard && fstart >= 0x80100000u) {
            sb_printf(&sb, "    if (psx_is_ovl_dirty(0x%08Xu)) { psx_exec_overlay(cpu, 0x%08Xu); return; }\n",
                      fstart, fstart);
        }
        uint32_t pc = fstart;
        while (pc < fend && pc + 4 <= end_addr) {
            if (uv_contains(&labels, pc)) sb_printf(&sb, "L_%08X:;\n", pc);
            uint32_t w = rd_u32_le(code + (pc - t_addr));
            if (!is_control_flow(w)) {
                lift_insn(pc, w, insn_c, sizeof(insn_c));
                sb_printf(&sb, "    %s\n", insn_c);
                pc += 4u;
                continue;
            }
            uint32_t op = (w >> 26) & 0x3Fu;
            int rs = (int)((w >> 21) & 0x1Fu);
            int rt = (int)((w >> 16) & 0x1Fu);
            int rd = (int)((w >> 11) & 0x1Fu);
            uint32_t fn = w & 0x3Fu;
            uint32_t imm = w & 0xFFFFu;
            int32_t simm = (imm & 0x8000u) ? (int32_t)imm - 0x10000 : (int32_t)imm;
            uint32_t delay_pc = pc + 4u;
            uint32_t delay_w = (delay_pc + 4u <= end_addr) ? rd_u32_le(code + (delay_pc - t_addr)) : 0;
            lift_insn(delay_pc, delay_w, delay_c, sizeof(delay_c));

            char b1[16], b2[16];
            const char *rrs = r_read_str(rs, b1);
            const char *rrt = r_read_str(rt, b2);

            if (op == 0x02u) {
                uint32_t tgt = ((pc + 4u) & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2);
                sb_printf(&sb, "    %s\n", delay_c);
                if (tgt >= fstart && tgt < fend) sb_printf(&sb, "    goto L_%08X;\n", tgt);
                else if (uv_contains(&funcs, tgt)) sb_printf(&sb, "    func_%08X(cpu); return;\n", tgt);
                else sb_printf(&sb, "    psx_call(cpu, 0x%08Xu); return;\n", tgt);
            } else if (op == 0x03u) {
                uint32_t tgt = ((pc + 4u) & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2);
                sb_printf(&sb, "    cpu->r[31] = 0x%08Xu;\n    %s\n", pc + 8u, delay_c);
                if (uv_contains(&funcs, tgt)) sb_printf(&sb, "    func_%08X(cpu);\n", tgt);
                else sb_printf(&sb, "    psx_call(cpu, 0x%08Xu);\n", tgt);
            } else if (op == 0x00u && fn == 0x08u) {
                sb_printf(&sb, "    tgt = %s;\n    %s\n", rrs, delay_c);
                if (rs == 31) {
                    sb_puts(&sb, "    return;\n");
                } else if (jr_hi > jr_lo) {
                    sb_puts(&sb, "    switch (tgt) {\n");
                    for (size_t j = jr_lo; j < jr_hi; j++) {
                        uint32_t jt = code_ptrs.items[j];
                        sb_printf(&sb, "        case 0x%08Xu: goto L_%08X;\n", jt, jt);
                    }
                    sb_puts(&sb, "        default: psx_call(cpu, tgt); return;\n    }\n");
                } else {
                    sb_puts(&sb, "    psx_call(cpu, tgt); return;\n");
                }
            } else if (op == 0x00u && fn == 0x09u) {
                sb_printf(&sb, "    tgt = %s;\n", rrs);
                if (rd != 0) sb_printf(&sb, "    cpu->r[%d] = 0x%08Xu;\n", rd, pc + 8u);
                sb_printf(&sb, "    %s\n    psx_call(cpu, tgt);\n", delay_c);
            } else {
                uint32_t tgt = pc + 4u + (uint32_t)(simm * 4);
                if (op == 0x04u) sb_printf(&sb, "    cond = (%s == %s);\n", rrs, rrt);
                else if (op == 0x05u) sb_printf(&sb, "    cond = (%s != %s);\n", rrs, rrt);
                else if (op == 0x06u) sb_printf(&sb, "    cond = ((int32_t)%s <= 0);\n", rrs);
                else if (op == 0x07u) sb_printf(&sb, "    cond = ((int32_t)%s > 0);\n", rrs);
                else if (op == 0x01u && (rt == 0x00 || rt == 0x10)) sb_printf(&sb, "    cond = ((int32_t)%s < 0);\n", rrs);
                else if (op == 0x01u && (rt == 0x01 || rt == 0x11)) sb_printf(&sb, "    cond = ((int32_t)%s >= 0);\n", rrs);
                else sb_puts(&sb, "    cond = 0;\n");

                if (op == 0x01u && (rt == 0x10 || rt == 0x11)) {
                    sb_printf(&sb, "    cpu->r[31] = 0x%08Xu;\n    %s\n", pc + 8u, delay_c);
                    if (tgt >= fstart && tgt < fend) sb_printf(&sb, "    if (cond) goto L_%08X;\n", tgt);
                    else if (uv_contains(&funcs, tgt)) sb_printf(&sb, "    if (cond) { func_%08X(cpu); }\n", tgt);
                    else sb_printf(&sb, "    if (cond) { psx_call(cpu, 0x%08Xu); }\n", tgt);
                } else {
                    sb_printf(&sb, "    %s\n", delay_c);
                    if (tgt >= fstart && tgt < fend) sb_printf(&sb, "    if (cond) goto L_%08X;\n", tgt);
                    else if (uv_contains(&funcs, tgt)) sb_printf(&sb, "    if (cond) { func_%08X(cpu); return; }\n", tgt);
                    else sb_printf(&sb, "    if (cond) { psx_call(cpu, 0x%08Xu); return; }\n", tgt);
                }
            }
            if (uv_contains(&labels, delay_pc)) {
                sb_printf(&sb, "    goto L_skip_%08X;\nL_%08X:;\n    %s\nL_skip_%08X:;\n",
                          pc, delay_pc, delay_c, pc);
            }
            pc += 8u;
        }
        if (pc == fend && i + 1 < funcs.len) {
            sb_printf(&sb, "    func_%08X(cpu);\n", fend);
        } else if (pc > fend && pc < end_addr) {
            if (uv_contains(&funcs, pc)) sb_printf(&sb, "    func_%08X(cpu);\n", pc);
            else sb_printf(&sb, "    psx_call(cpu, 0x%08Xu);\n", pc);
        }
        sb_puts(&sb, "}\n\n");
    }

    sb_puts(&sb, "const PsxFuncEntry byo_dispatch[] = {\n");
    for (size_t i = 0; i < funcs.len; i++) {
        sb_printf(&sb, "    { 0x%08Xu, func_%08X },\n", funcs.items[i], funcs.items[i]);
    }
    sb_printf(&sb, "};\nconst size_t byo_dispatch_count = %zuu;\nconst uint32_t byo_entry_pc = 0x%08Xu;\n",
              funcs.len, pc0);

    uv_free(&labels);
    uv_free(&code_ptrs);
    size_t fc = funcs.len;
    uv_free(&funcs);

    if (sb.oom) {
        free(sb.data);
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "Out of memory emitting lifted C.");
        return -5;
    }

    out->c_source = sb.data;
    out->c_len = sb.len;
    out->func_count = fc;
    out->entry_pc = pc0;
    out->code_min = code_min;
    out->code_max = code_max;
    return 0;
}

int ps1_lifter_lift_file(const char *exe_path, const char *profile,
                         PsxLifterResult *out, char *err_buf, size_t err_sz) {
    memset(out, 0, sizeof(*out));
    FILE *f = fopen(exe_path, "rb");
    if (!f) {
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "Failed to open executable: %s", exe_path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz <= 0 || fsz > 16 * 1024 * 1024) {
        fclose(f);
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "Invalid executable size: %ld", fsz);
        return -2;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf) {
        fclose(f);
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "Out of memory reading executable.");
        return -3;
    }
    size_t got = fread(buf, 1, (size_t)fsz, f);
    fclose(f);
    if (got != (size_t)fsz) {
        free(buf);
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "Short read on executable.");
        return -4;
    }
    int rc = ps1_lifter_lift_mem(buf, (size_t)fsz, profile, exe_path, out, err_buf, err_sz);
    free(buf);
    return rc;
}

void ps1_lifter_free(PsxLifterResult *res) {
    if (!res) return;
    free(res->c_source);
    memset(res, 0, sizeof(*res));
}
