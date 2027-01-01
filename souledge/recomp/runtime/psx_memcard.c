#include "psx_memcard.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

/* ============================================================================
 * Standard 128 KB PS1 Memory Card (.mcd) Persistence + BIOS HLE
 * Compatible with DuckStation / Mednafen / MemCard Pro / real PS1 cards.
 * ============================================================================ */

static uint8_t g_mcd[PSX_MCD_SIZE];
static char    g_mcd_path[1024] = "mc_slot1.mcd";
static int     g_mcd_inited = 0;
static int     g_mcd_dirty  = 0;
static int     g_card_started = 0;
static int     g_card_new_flag = 1; /* First _card_info reports formatted card ready */

/* BIOS Event Table */
#define MAX_BIOS_EVENTS 64
typedef struct {
    int      used;
    uint32_t id;
    uint32_t ev_class;
    uint32_t spec;
    uint32_t mode;   /* 0x1000 = callback, 0x2000 = flag/poll */
    uint32_t cb;
    int      enabled;
    int      delivered;
} PsxBiosEvent;

static PsxBiosEvent g_events[MAX_BIOS_EVENTS];
static uint32_t     g_next_ev_id = 0xF1000001u;

/* Open File Descriptor Table (PS1 BIOS uses fds 3..15) */
#define MIN_MC_FD 3
#define MAX_MC_FD 16
typedef struct {
    int      used;
    int      first_blk;   /* 1..15 physical block */
    uint32_t file_size;   /* bytes (multiple of 8192) */
    uint32_t pos;
    uint32_t mode;
    int      dirty;
} PsxMcFd;

static PsxMcFd g_fds[MAX_MC_FD];

/* Search state for firstfile/nextfile */
static char g_find_pattern[32];
static int  g_find_idx = 1; /* next block index 1..15 */

static uint8_t frame_xor(const uint8_t *f) {
    uint8_t x = 0;
    for (int i = 0; i < 127; i++) x ^= f[i];
    return x;
}

static void frame_update_xor(uint8_t *f) {
    f[127] = frame_xor(f);
}

static uint32_t r32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void w32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint16_t r16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void w16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static int ci_prefix(const char *s, const char *pfx) {
    while (*pfx) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*pfx)) return 0;
        s++; pfx++;
    }
    return 1;
}

static int match_wildcard(const char *pat, const char *str) {
    if (!pat || pat[0] == '\0') return 1;
    while (*pat && *str) {
        if (*pat == '*') {
            pat++;
            if (!*pat) return 1;
            while (*str) {
                if (match_wildcard(pat, str)) return 1;
                str++;
            }
            return 0;
        }
        if (*pat == '?' || tolower((unsigned char)*pat) == tolower((unsigned char)*str)) {
            pat++; str++;
        } else {
            return 0;
        }
    }
    while (*pat == '*') pat++;
    return (*pat == '\0' && *str == '\0');
}

static void format_in_memory(void) {
    memset(g_mcd, 0, sizeof(g_mcd));
    /* Frame 0: Superblock "MC" */
    uint8_t *f0 = &g_mcd[0];
    f0[0] = 'M';
    f0[1] = 'C';
    frame_update_xor(f0);
    /* Frames 1..15: Free directory entries (0xA0) */
    for (int i = 1; i <= 15; i++) {
        uint8_t *d = &g_mcd[i * PSX_MCD_FRAME_SIZE];
        w32_le(d + 0, 0x000000A0u);
        w16_le(d + 8, 0xFFFFu);
        frame_update_xor(d);
    }
    /* Frames 16..35: Broken sector list (none = 0xFFFFFFFF) */
    for (int i = 16; i <= 35; i++) {
        uint8_t *b = &g_mcd[i * PSX_MCD_FRAME_SIZE];
        w32_le(b + 0, 0xFFFFFFFFu);
        frame_update_xor(b);
    }
    /* Frame 63: Backup superblock */
    memcpy(&g_mcd[63 * PSX_MCD_FRAME_SIZE], f0, PSX_MCD_FRAME_SIZE);
    g_mcd_dirty = 1;
}

/* Preserve unreadable or damaged images. Create a new sibling exclusively;
 * never truncate an existing backup or the active image. A partial sibling
 * on failure is deliberately retained for diagnosis/recovery. */
static FILE *new_sibling(const char *kind, char *path, size_t cap) {
    for (unsigned i = 0; i < 10000; ++i) {
        int n = snprintf(path, cap, "%s.%s-%u", g_mcd_path, kind, i);
        if (n < 0 || (size_t)n >= cap) return NULL;
        FILE *out = fopen(path, "wbx");
        if (out) return out;
        if (errno != EEXIST) return NULL;
    }
    return NULL;
}

static int finish_sibling(FILE *f) {
    int ok = fflush(f) == 0;
#ifdef _WIN32
    if (ok && _commit(_fileno(f)) != 0) ok = 0;
#else
    if (ok && fsync(fileno(f)) != 0) ok = 0;
#endif
    if (fclose(f) != 0) ok = 0;
    return ok ? 0 : -1;
}

static int backup_bad_card(FILE *in) {
    char backup[1100];
    unsigned char buf[4096];
    if (fseek(in, 0, SEEK_SET) != 0) return -1;
    FILE *out = new_sibling("damaged", backup, sizeof(backup));
    if (!out) return -1;
    size_t n;
    int ok = 1;
    while ((n = fread(buf, 1, sizeof(buf), in)) != 0) {
        if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
    }
    if (ferror(in)) ok = 0;
    if (finish_sibling(out) != 0) ok = 0;
    return ok ? 0 : -1;
}

int psx_memcard_flush(void) {
    if (!g_mcd_inited) return -1;
    char temp[1100];
    FILE *f = new_sibling("pending", temp, sizeof(temp));
    if (!f) {
        fprintf(stderr, "[PSX-MCD] Cannot create a temporary save. Existing card retained.\n");
        return -1;
    }
    size_t n = fwrite(g_mcd, 1, PSX_MCD_SIZE, f);
    int close_result = finish_sibling(f);
    if (n != PSX_MCD_SIZE || close_result != 0) {
        fprintf(stderr, "[PSX-MCD] Incomplete save. Existing card retained.\n");
        return -2;
    }
#ifdef _WIN32
    if (!MoveFileExA(temp, g_mcd_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
#else
    if (rename(temp, g_mcd_path) != 0) {
#endif
        fprintf(stderr, "[PSX-MCD] Cannot replace card. Existing card and pending copy retained.\n");
        return -3;
    }
    g_mcd_dirty = 0;
    return 0;
}

int psx_memcard_format(void) {
    if (!g_mcd_inited) return -1;
    memset(g_fds, 0, sizeof(g_fds));
    format_in_memory();
    return psx_memcard_flush();
}

int psx_memcard_init(const char *mcd_path) {
    g_mcd_inited = 0;
    if (mcd_path && mcd_path[0]) {
        if (strlen(mcd_path) >= sizeof(g_mcd_path)) {
            fprintf(stderr, "[PSX-MCD] Card path too long. No card changed.\n");
            return -1;
        }
        if (mcd_path != g_mcd_path)
            snprintf(g_mcd_path, sizeof(g_mcd_path), "%s", mcd_path);
    }
    memset(g_fds, 0, sizeof(g_fds));
    g_find_idx = 1;
    g_find_pattern[0] = '\0';

    errno = 0;
    FILE *f = fopen(g_mcd_path, "rb");
    if (f) {
        size_t n = fread(g_mcd, 1, PSX_MCD_SIZE, f);
        int extra = fgetc(f);
        if (ferror(f)) {
            fclose(f);
            fprintf(stderr, "[PSX-MCD] Card read failed. No card changed.\n");
            return -1;
        }
        if (n == PSX_MCD_SIZE && extra == EOF && g_mcd[0] == 'M' && g_mcd[1] == 'C' &&
            g_mcd[127] == frame_xor(&g_mcd[0])) {
            fclose(f);
            g_mcd_inited = 1;
            g_mcd_dirty = 0;
            printf("[PSX-MCD] Loaded existing 128 KB PS1 memory card.\n");
            return 0;
        }
        if (backup_bad_card(f) != 0) {
            fclose(f);
            fprintf(stderr, "[PSX-MCD] Cannot preserve damaged card. No card changed.\n");
            return -1;
        }
        fclose(f);
        printf("[PSX-MCD] Damaged card preserved in a .damaged-* sibling; creating a fresh card.\n");
    } else if (errno != ENOENT) {
        fprintf(stderr, "[PSX-MCD] Cannot open card. No card changed.\n");
        return -1;
    } else {
        printf("[PSX-MCD] Creating new formatted 128 KB PS1 memory card.\n");
    }
    format_in_memory();
    g_mcd_inited = 1;
    int rc = psx_memcard_flush();
    if (rc != 0) g_mcd_inited = 0;
    return rc;
}

const char *psx_memcard_path(void) {
    return g_mcd_path;
}

static void ensure_init(void) {
    if (!g_mcd_inited) psx_memcard_init(g_mcd_path);
}

/* ============================================================================
 * BIOS Event Subsystem
 * ============================================================================ */

static int is_card_class(uint32_t ev_class) {
    return (ev_class == PSX_EV_SW_CARD || ev_class == PSX_EV_HW_CARD);
}

uint32_t psx_mc_open_event(uint32_t ev_class, uint32_t spec, uint32_t mode, uint32_t cb) {
    uint32_t id = g_next_ev_id++;
    for (int i = 0; i < MAX_BIOS_EVENTS; i++) {
        if (!g_events[i].used) {
            g_events[i].used      = 1;
            g_events[i].id        = id;
            g_events[i].ev_class  = ev_class;
            g_events[i].spec      = spec;
            g_events[i].mode      = mode;
            g_events[i].cb        = cb;
            g_events[i].enabled   = 0;
            g_events[i].delivered = 0;
            break;
        }
    }
    return id;
}

static PsxBiosEvent *find_event(uint32_t id) {
    for (int i = 0; i < MAX_BIOS_EVENTS; i++) {
        if (g_events[i].used && g_events[i].id == id) return &g_events[i];
    }
    return NULL;
}

uint32_t psx_mc_close_event(uint32_t id) {
    PsxBiosEvent *e = find_event(id);
    if (e) e->used = 0;
    return 1u;
}

uint32_t psx_mc_enable_event(uint32_t id) {
    PsxBiosEvent *e = find_event(id);
    if (e) e->enabled = 1;
    return 1u;
}

uint32_t psx_mc_disable_event(uint32_t id) {
    PsxBiosEvent *e = find_event(id);
    if (e) e->enabled = 0;
    return 1u;
}

uint32_t psx_mc_test_event(uint32_t id) {
    PsxBiosEvent *e = find_event(id);
    if (!e) return 1u;
    if (!is_card_class(e->ev_class)) return 1u; /* Preserve legacy behavior for non-card events */
    if (e->enabled && e->delivered) {
        e->delivered = 0;
        return 1u;
    }
    return 0u;
}

uint32_t psx_mc_wait_event(uint32_t id) {
    PsxBiosEvent *e = find_event(id);
    if (e) e->delivered = 0;
    return 1u;
}

void psx_mc_deliver_event(PsxCpu *cpu, uint32_t ev_class, uint32_t spec) {
    for (int i = 0; i < MAX_BIOS_EVENTS; i++) {
        PsxBiosEvent *e = &g_events[i];
        if (!e->used || !e->enabled) continue;
        if (e->ev_class != ev_class || e->spec != spec) continue;
        if (e->mode == 0x1000u && e->cb != 0 && cpu != NULL) {
            uint32_t saved_ra = cpu->r[31];
            uint32_t saved_a0 = cpu->r[4];
            uint32_t saved_a1 = cpu->r[5];
            uint32_t saved_a2 = cpu->r[6];
            uint32_t saved_a3 = cpu->r[7];
            psx_call(cpu, e->cb);
            cpu->r[31] = saved_ra;
            cpu->r[4]  = saved_a0;
            cpu->r[5]  = saved_a1;
            cpu->r[6]  = saved_a2;
            cpu->r[7]  = saved_a3;
        } else {
            e->delivered = 1;
        }
    }
}

/* ============================================================================
 * Card Control API
 * ============================================================================ */

uint32_t psx_mc_bu_init(void) {
    ensure_init();
    return 0u;
}

uint32_t psx_mc_init_card(uint32_t pad_enable) {
    (void)pad_enable;
    ensure_init();
    g_card_started = 0;
    return 1u;
}

uint32_t psx_mc_start_card(void) {
    ensure_init();
    g_card_started = 1;
    return 1u;
}

uint32_t psx_mc_stop_card(void) {
    g_card_started = 0;
    return 1u;
}

uint32_t psx_mc_new_card(void) {
    g_card_new_flag = 1;
    return 0u;
}

uint32_t psx_mc_card_info(PsxCpu *cpu, uint32_t chan) {
    ensure_init();
    if ((chan & 0xF0u) == 0x00u) {
        uint32_t spec = PSX_EV_SPEC_IOE;
        (void)g_card_new_flag;
        psx_mc_deliver_event(cpu, PSX_EV_SW_CARD, spec);
        psx_mc_deliver_event(cpu, PSX_EV_HW_CARD, spec);
    } else {
        psx_mc_deliver_event(cpu, PSX_EV_SW_CARD, PSX_EV_SPEC_TIMOUT);
        psx_mc_deliver_event(cpu, PSX_EV_HW_CARD, PSX_EV_SPEC_TIMOUT);
    }
    return 1u;
}

uint32_t psx_mc_card_load(PsxCpu *cpu, uint32_t chan) {
    ensure_init();
    if ((chan & 0xF0u) == 0x00u) {
        psx_mc_deliver_event(cpu, PSX_EV_SW_CARD, PSX_EV_SPEC_IOE);
        psx_mc_deliver_event(cpu, PSX_EV_HW_CARD, PSX_EV_SPEC_IOE);
    } else {
        psx_mc_deliver_event(cpu, PSX_EV_SW_CARD, PSX_EV_SPEC_TIMOUT);
        psx_mc_deliver_event(cpu, PSX_EV_HW_CARD, PSX_EV_SPEC_TIMOUT);
    }
    return 1u;
}

uint32_t psx_mc_card_auto(uint32_t flag) {
    (void)flag;
    ensure_init();
    return 1u;
}

uint32_t psx_mc_card_write(PsxCpu *cpu, uint32_t chan, uint32_t sector, uint32_t buf_addr) {
    ensure_init();
    if (g_mcd_inited && (chan & 0xF0u) == 0x00u && sector < PSX_MCD_NUM_FRAMES) {
        uint8_t *dst = &g_mcd[sector * PSX_MCD_FRAME_SIZE];
        for (uint32_t i = 0; i < PSX_MCD_FRAME_SIZE; i++) dst[i] = psx_r8(cpu, buf_addr + i);
        g_mcd_dirty = 1;
        if (psx_memcard_flush() != 0) {
            psx_mc_deliver_event(cpu, PSX_EV_HW_CARD, PSX_EV_SPEC_ERROR);
            return 0u;
        }
        psx_mc_deliver_event(cpu, PSX_EV_HW_CARD, PSX_EV_SPEC_IOE);
        return 1u;
    }
    psx_mc_deliver_event(cpu, PSX_EV_HW_CARD, PSX_EV_SPEC_TIMOUT);
    return 0u;
}

uint32_t psx_mc_card_read(PsxCpu *cpu, uint32_t chan, uint32_t sector, uint32_t buf_addr) {
    ensure_init();
    if (g_mcd_inited && (chan & 0xF0u) == 0x00u && sector < PSX_MCD_NUM_FRAMES) {
        const uint8_t *src = &g_mcd[sector * PSX_MCD_FRAME_SIZE];
        for (uint32_t i = 0; i < PSX_MCD_FRAME_SIZE; i++) psx_w8(cpu, buf_addr + i, src[i]);
        psx_mc_deliver_event(cpu, PSX_EV_HW_CARD, PSX_EV_SPEC_IOE);
        return 1u;
    }
    psx_mc_deliver_event(cpu, PSX_EV_HW_CARD, PSX_EV_SPEC_TIMOUT);
    return 0u;
}

/* ============================================================================
 * BIOS bu00: Filesystem API
 * ============================================================================ */

int psx_mc_is_bu_path(const char *path) {
    if (!path) return 0;
    return ci_prefix(path, "bu00:") || ci_prefix(path, "bu10:");
}

static int find_entry_by_name(const char *name) {
    for (int blk = 1; blk <= 15; blk++) {
        const uint8_t *d = &g_mcd[blk * PSX_MCD_FRAME_SIZE];
        if (d[0] != 0x51u) continue;
        char entry_name[21];
        memcpy(entry_name, d + 10, 20);
        entry_name[20] = '\0';
        if (strcmp(entry_name, name) == 0) return blk;
    }
    return -1;
}

static int block_at_offset(int first_blk, uint32_t block_idx) {
    int cur = first_blk;
    for (uint32_t i = 0; i < block_idx; i++) {
        if (cur < 1 || cur > 15) return -1;
        const uint8_t *d = &g_mcd[cur * PSX_MCD_FRAME_SIZE];
        uint16_t nxt = r16_le(d + 8);
        if (nxt == 0xFFFFu || nxt >= 15u) return -1;
        cur = (int)nxt + 1;
    }
    return (cur >= 1 && cur <= 15) ? cur : -1;
}

static int is_dir_free(int blk) {
    uint8_t st = g_mcd[blk * PSX_MCD_FRAME_SIZE];
    return (st == 0xA0u || st == 0xA1u || st == 0xA2u || st == 0xA3u || st == 0x00u);
}

uint32_t psx_mc_open(const char *path, uint32_t mode) {
    ensure_init();
    if (!g_mcd_inited || !path || !ci_prefix(path, "bu00:")) return 0xFFFFFFFFu;
    const char *name = path + 5;
    if (!name[0] || strlen(name)>20u) return 0xFFFFFFFFu;

    int fd = -1;
    for (int i = MIN_MC_FD; i < MAX_MC_FD; i++) {
        if (!g_fds[i].used) { fd = i; break; }
    }
    if (fd < 0) return 0xFFFFFFFFu;

    int first_blk = find_entry_by_name(name);
    if (first_blk < 0) {
        if (!(mode & 0x0200u)) return 0xFFFFFFFFu; /* Not O_CREAT */
        uint32_t nblocks = (mode >> 16) & 0xFFFFu;
        if (nblocks == 0) nblocks = 1u;
        if (nblocks > PSX_MCD_NUM_BLOCKS) return 0xFFFFFFFFu;

        int picked[15];
        uint32_t found = 0;
        for (int b = 1; b <= 15 && found < nblocks; b++) {
            if (is_dir_free(b)) picked[found++] = b;
        }
        if (found < nblocks) return 0xFFFFFFFFu; /* Card full */

        uint8_t *before = (uint8_t *)malloc(PSX_MCD_SIZE);
        if (!before) return 0xFFFFFFFFu;
        memcpy(before,g_mcd,PSX_MCD_SIZE);
        int was_dirty = g_mcd_dirty;
        uint32_t total_sz = nblocks * PSX_MCD_BLOCK_SIZE;
        for (uint32_t i = 0; i < nblocks; i++) {
            int b = picked[i];
            uint8_t *d = &g_mcd[b * PSX_MCD_FRAME_SIZE];
            memset(d, 0, PSX_MCD_FRAME_SIZE);
            if (nblocks == 1)        d[0] = 0x51u;
            else if (i == 0)         d[0] = 0x51u;
            else if (i + 1 < nblocks) d[0] = 0x52u;
            else                     d[0] = 0x53u;
            w32_le(d + 4, (i == 0) ? total_sz : 0u);
            w16_le(d + 8, (i + 1 < nblocks) ? (uint16_t)(picked[i + 1] - 1) : 0xFFFFu);
            if (i == 0) {
                size_t nl = strlen(name);
                if (nl > 20) nl = 20;
                memcpy(d + 10, name, nl);
            }
            frame_update_xor(d);
            memset(&g_mcd[b * PSX_MCD_BLOCK_SIZE], 0, PSX_MCD_BLOCK_SIZE);
        }
        first_blk = picked[0];
        g_mcd_dirty = 1;
        if (psx_memcard_flush() != 0) {
            memcpy(g_mcd,before,PSX_MCD_SIZE);
            g_mcd_dirty=was_dirty;
            free(before);
            return 0xFFFFFFFFu;
        }
        free(before);
        printf("[PSX-MCD] Created %u block%s (head=%d)\n",
               nblocks, nblocks == 1 ? "" : "s", first_blk - 1);
        fflush(stdout);
    }

    const uint8_t *d0 = &g_mcd[first_blk * PSX_MCD_FRAME_SIZE];
    g_fds[fd].used      = 1;
    g_fds[fd].first_blk = first_blk;
    g_fds[fd].file_size = r32_le(d0 + 4);
    g_fds[fd].pos       = 0;
    g_fds[fd].mode      = mode;
    g_fds[fd].dirty     = 0;
    return (uint32_t)fd;
}

uint32_t psx_mc_lseek(uint32_t fd, int32_t offset, uint32_t whence) {
    if (fd < MIN_MC_FD || fd >= MAX_MC_FD || !g_fds[fd].used) return 0xFFFFFFFFu;
    int64_t new_pos = (int64_t)g_fds[fd].pos;
    if (whence == 0u)      new_pos = offset;
    else if (whence == 1u) new_pos = (int64_t)g_fds[fd].pos + offset;
    else if (whence == 2u) new_pos = (int64_t)g_fds[fd].file_size + offset;
    else return 0xFFFFFFFFu;
    if (new_pos < 0) new_pos = 0;
    if ((uint64_t)new_pos > (uint64_t)g_fds[fd].file_size) new_pos = (int64_t)g_fds[fd].file_size;
    g_fds[fd].pos = (uint32_t)new_pos;
    return g_fds[fd].pos;
}

uint32_t psx_mc_read(PsxCpu *cpu, uint32_t fd, uint32_t dst_addr, uint32_t len) {
    if (fd < MIN_MC_FD || fd >= MAX_MC_FD || !g_fds[fd].used) return 0xFFFFFFFFu;
    PsxMcFd *f = &g_fds[fd];
    if (f->pos >= f->file_size) return 0u;
    uint32_t rem = len;
    if (rem > f->file_size - f->pos) rem = f->file_size - f->pos;
    uint32_t total = 0;
    while (rem > 0) {
        uint32_t bi = f->pos / PSX_MCD_BLOCK_SIZE;
        uint32_t bo = f->pos % PSX_MCD_BLOCK_SIZE;
        int phys = block_at_offset(f->first_blk, bi);
        if (phys < 0) break;
        uint32_t take = PSX_MCD_BLOCK_SIZE - bo;
        if (take > rem) take = rem;
        const uint8_t *src = &g_mcd[(uint32_t)phys * PSX_MCD_BLOCK_SIZE + bo];
        for (uint32_t i = 0; i < take; i++) psx_w8(cpu, dst_addr + total + i, src[i]);
        f->pos += take;
        total += take;
        rem -= take;
    }
    return total;
}

uint32_t psx_mc_write(PsxCpu *cpu, uint32_t fd, uint32_t src_addr, uint32_t len) {
    if (fd < MIN_MC_FD || fd >= MAX_MC_FD || !g_fds[fd].used) return 0xFFFFFFFFu;
    PsxMcFd *f = &g_fds[fd];
    if (f->pos >= f->file_size || len == 0u) return 0u;
    uint32_t rem = len;
    if (rem > f->file_size - f->pos) rem = f->file_size - f->pos;
    uint8_t *before = (uint8_t *)malloc(PSX_MCD_SIZE);
    if (!before) return 0xFFFFFFFFu;
    memcpy(before,g_mcd,PSX_MCD_SIZE);
    PsxMcFd old_fd=*f;
    int was_dirty=g_mcd_dirty;
    uint32_t total = 0;
    while (rem > 0) {
        uint32_t bi = f->pos / PSX_MCD_BLOCK_SIZE;
        uint32_t bo = f->pos % PSX_MCD_BLOCK_SIZE;
        int phys = block_at_offset(f->first_blk, bi);
        if (phys < 0) break;
        uint32_t take = PSX_MCD_BLOCK_SIZE - bo;
        if (take > rem) take = rem;
        uint8_t *dst = &g_mcd[(uint32_t)phys * PSX_MCD_BLOCK_SIZE + bo];
        for (uint32_t i = 0; i < take; i++) dst[i] = psx_r8(cpu, src_addr + total + i);
        f->pos += take;
        total += take;
        rem -= take;
    }
    if (total > 0) {
        f->dirty = 1;
        g_mcd_dirty = 1;
        if (psx_memcard_flush() != 0) {
            memcpy(g_mcd,before,PSX_MCD_SIZE);
            *f=old_fd; g_mcd_dirty=was_dirty;
            free(before);
            return 0xFFFFFFFFu;
        }
        f->dirty=0;
    }
    free(before);
    return total;
}

uint32_t psx_mc_close(uint32_t fd) {
    if (fd < MIN_MC_FD || fd >= MAX_MC_FD || !g_fds[fd].used) return 0xFFFFFFFFu;
    if ((g_fds[fd].dirty || g_mcd_dirty) && psx_memcard_flush() != 0) return 0xFFFFFFFFu;
    g_fds[fd].used = 0;
    return fd;
}

uint32_t psx_mc_bios_format(const char *dev) {
    ensure_init();
    if (!dev || !ci_prefix(dev, "bu00:")) return 0u;
    return (psx_memcard_format() == 0) ? 1u : 0u;
}

uint32_t psx_mc_firstfile(PsxCpu *cpu, const char *pattern, uint32_t dirent_addr) {
    ensure_init();
    if (!g_mcd_inited || !pattern || !ci_prefix(pattern, "bu00:")) return 0u;
    snprintf(g_find_pattern, sizeof(g_find_pattern), "%s", pattern + 5);
    g_find_idx = 1;
    return psx_mc_nextfile(cpu, dirent_addr);
}

uint32_t psx_mc_nextfile(PsxCpu *cpu, uint32_t dirent_addr) {
    ensure_init();
    while (g_find_idx <= 15) {
        int blk = g_find_idx++;
        const uint8_t *d = &g_mcd[blk * PSX_MCD_FRAME_SIZE];
        if (d[0] != 0x51u) continue;
        char name[21];
        memcpy(name, d + 10, 20);
        name[20] = '\0';
        if (!match_wildcard(g_find_pattern, name)) continue;

        /* Write 40-byte PS1 struct DIRENTRY */
        for (uint32_t i = 0; i < 40u; i++) psx_w8(cpu, dirent_addr + i, 0u);
        for (uint32_t i = 0; i < 20u; i++) psx_w8(cpu, dirent_addr + i, (uint8_t)name[i]);
        psx_w32(cpu, dirent_addr + 20u, 0u);                      /* attr */
        psx_w32(cpu, dirent_addr + 24u, r32_le(d + 4));           /* size */
        psx_w32(cpu, dirent_addr + 28u, 0u);                      /* next */
        psx_w32(cpu, dirent_addr + 32u, (uint32_t)(blk - 1));     /* head */
        return dirent_addr;
    }
    return 0u;
}

uint32_t psx_mc_rename(const char *old_path, const char *new_path) {
    if (!old_path || !new_path || !ci_prefix(old_path, "bu00:") ||
        !ci_prefix(new_path, "bu00:")) return 0u;

    const char *old_name = old_path + 5;
    const char *new_name = new_path + 5;
    size_t new_len = strlen(new_name);
    if (!old_name[0] || new_len == 0 || new_len > 20) return 0u;

    ensure_init();
    if (!g_mcd_inited) return 0u;
    int source = find_entry_by_name(old_name);
    if (source < 0 || find_entry_by_name(new_name) >= 0) return 0u;

    uint8_t *entry = &g_mcd[source * PSX_MCD_FRAME_SIZE];
    uint8_t original[PSX_MCD_FRAME_SIZE];
    memcpy(original, entry, sizeof(original));
    int was_dirty = g_mcd_dirty;

    memset(entry + 10, 0, 20);
    memcpy(entry + 10, new_name, new_len);
    frame_update_xor(entry);
    g_mcd_dirty = 1;
    if (psx_memcard_flush() == 0) return 1u;

    memcpy(entry, original, sizeof(original));
    g_mcd_dirty = was_dirty;
    return 0u;
}

uint32_t psx_mc_erase(const char *path) {
    ensure_init();
    if (!g_mcd_inited || !path || !ci_prefix(path, "bu00:")) return 0u;
    int cur = find_entry_by_name(path + 5);
    if (cur < 0) return 0u;
    uint8_t *before=(uint8_t *)malloc(PSX_MCD_SIZE);
    if (!before) return 0u;
    memcpy(before,g_mcd,PSX_MCD_SIZE);
    int was_dirty=g_mcd_dirty;
    int guard = 0;
    while (cur >= 1 && cur <= 15 && guard++ < 16) {
        uint8_t *d = &g_mcd[cur * PSX_MCD_FRAME_SIZE];
        uint16_t nxt = r16_le(d + 8);
        if (d[0] == 0x51u)      d[0] = 0xA1u;
        else if (d[0] == 0x52u) d[0] = 0xA2u;
        else if (d[0] == 0x53u) d[0] = 0xA3u;
        else                    d[0] = 0xA0u;
        frame_update_xor(d);
        if (nxt == 0xFFFFu || nxt >= 15u) break;
        cur = (int)nxt + 1;
    }
    g_mcd_dirty = 1;
    if (psx_memcard_flush() != 0) {
        memcpy(g_mcd,before,PSX_MCD_SIZE);
        g_mcd_dirty=was_dirty;
        free(before);
        return 0u;
    }
    free(before);
    return 1u;
}
