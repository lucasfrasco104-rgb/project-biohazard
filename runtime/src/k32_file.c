/*
 * k32_file.c - kernel32 files, directories, find, mappings, console handles, paths.
 *
 * Path model: the game sees itself installed at C:\Game (GetModuleFileName,
 * current directory). C:\Game\... maps to w64_gamedir, every other C:\ path to
 * w64_userdir/C/..., and an absolute host path ("/...", which SDL_GetBasePath /
 * SDL_GetPrefPath hand out) is used as is. Lookups fall back to a
 * case-insensitive walk, as NTFS would match.
 */
#define _GNU_SOURCE
#include "w64.h"
#include "hp_spike_prof.h"
#include "hp_wave4.h"
#include "hp_dir_merge.h"
#include "io_cache.h"
#define HP_W13_CACHE_IMPL 1   /* wave13 item 3: cache state lives in this TU */
#include "hp_wave13.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

char w64_gamedir[1024] = ".";
char w64_userdir[1024] = "./user";
static const char *VGAME = "C:\\Game";
static char g_cwd[1024] = "C:\\Game";
static pthread_mutex_t g_cwd_mu = PTHREAD_MUTEX_INITIALIZER;
static void full_path(const char *in, char *out, size_t cap);

#define INVALID_HANDLE ((uint64_t)-1)
#define ERROR_FILE_NOT_FOUND 2
#define ERROR_PATH_NOT_FOUND 3
#define ERROR_ACCESS_DENIED 5
#define ERROR_INVALID_HANDLE 6
#define ERROR_NO_MORE_FILES 18
#define ERROR_FILE_EXISTS 80
#define ERROR_ALREADY_EXISTS 183
#define ERROR_DIR_NOT_EMPTY 145

/* ------------------------------------------------------------------ paths */
static int ieq_prefix(const char *s, const char *p)
{
    for (; *p; s++, p++) {
        char a = *s, b = *p;
        if (a == '\\') a = '/';
        if (b == '\\') b = '/';
        if (a >= 'A' && a <= 'Z') a += 32;
        if (b >= 'A' && b <= 'Z') b += 32;
        if (a != b) return 0;
    }
    return 1;
}

/* resolve each component case-insensitively when the exact path does not exist */
static void ci_resolve(char *p)
{
    struct stat st;
    if (!*p || hp_w13_lstat(p, &st) == 0) return;
    char out[2048];
    size_t on = 0;
    const char *s = p;
    if (*s == '/') { out[on++] = '/'; s++; }
    out[on] = 0;
    while (*s) {
        const char *e = strchr(s, '/');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        char comp[512];
        if (n >= sizeof comp) return;
        memcpy(comp, s, n); comp[n] = 0;
        char trial[2048];
        snprintf(trial, sizeof trial, "%s%s", out, comp);
        if (hp_w13_lstat(trial, &st) != 0) {
            DIR *d = opendir(on ? out : ".");
            int found = 0;
            if (d) {
                struct dirent *de;
                while ((de = readdir(d)))
                    if (!strcasecmp(de->d_name, comp)) { snprintf(comp, sizeof comp, "%s", de->d_name); found = 1; break; }
                closedir(d);
            }
            if (!found) return;     /* leave the original; caller gets ENOENT */
        }
        on += (size_t)snprintf(out + on, sizeof out - on, "%s%s", comp, e ? "/" : "");
        if (!e) break;
        s = e + 1;
    }
    snprintf(p, 1024, "%s", out);
}

void w64_host_path(const char *win, char *out, size_t cap)
{
    char tmp[1024], norm[1024];
    const char *s = win;
    if (!strncmp(s, "\\\\?\\", 4) || !strncmp(s, "//?/", 4)) s += 4;
    if (s[0] == '/' && s[1] != '/') {
        snprintf(tmp, sizeof tmp, "%s", s);
    } else {
        full_path(s, norm, sizeof norm);
        if (norm[0] == '/') {
            snprintf(tmp, sizeof tmp, "%s", norm);
        } else if (ieq_prefix(norm, VGAME) && (norm[7] == 0 || norm[7] == '\\' || norm[7] == '/')) {
            snprintf(tmp, sizeof tmp, "%s%s", w64_gamedir, norm + 7);
        } else if (norm[0] && norm[1] == ':') {
            snprintf(tmp, sizeof tmp, "%s/%c%s", w64_userdir, (norm[0] & ~32), norm + 2);
        } else {
            snprintf(tmp, sizeof tmp, "%s/%s", w64_gamedir, norm);
        }
    }
    for (char *p = tmp; *p; p++) if (*p == '\\') *p = '/';
    /* collapse "//" and "/./" */
    char *w = tmp;
    for (char *r = tmp; *r; ) {
        if (r[0] == '/' && r[1] == '/') { r++; continue; }
        if (r[0] == '/' && r[1] == '.' && (r[2] == '/' || !r[2])) { r += 2; continue; }
        *w++ = *r++;
    }
    *w = 0;
    ci_resolve(tmp);
    /* Overlay check: any file previously written under C:\Game\... lives in <userdir>/game_overlay/ */
    if (w64_userdir[0] && w64_gamedir[0]) {
        size_t gl = strlen(w64_gamedir);
        if (!strncmp(tmp, w64_gamedir, gl) && (tmp[gl] == '/' || tmp[gl] == 0)) {
            char ov[1400];
            snprintf(ov, sizeof ov, "%s/game_overlay%s", w64_userdir, tmp + gl);
            struct stat ovst;
            if (hp_w13_lstat(ov, &ovst) == 0) {
                snprintf(out, cap, "%s", ov);
                return;
            }
        }
    }
    snprintf(out, cap, "%s", tmp);
}

static void host_path_w(const uint16_t *wn, char *out, size_t cap)
{
    hp_scratch_t tok;
    char *u = hp_scratch_w16(wn, -1, &tok);
    w64_host_path(u ? u : "", out, cap);
    hp_scratch_release(&tok);
}

static void mkdirs_for(const char *path)
{
    char t[1024];
    snprintf(t, sizeof t, "%s", path);
    for (char *p = t + 1; *p; p++)
        if (*p == '/') { *p = 0; if (mkdir(t, 0777) == 0) hp_w13_invalidate_path(t); *p = '/'; }
}

static uint32_t errno_to_win(int e)
{
    switch (e) {
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES: case EPERM: case EROFS: return ERROR_ACCESS_DENIED;
    case EEXIST: return ERROR_FILE_EXISTS;
    case ENOTEMPTY: return ERROR_DIR_NOT_EMPTY;
    }
    return 31; /* ERROR_GEN_FAILURE */
}

/* ------------------------------------------------------------------ file objects */
typedef struct {
    int fd; int is_dir; int std; char path[1024]; DIR *dirp;
    /* Cheats & Mods: merged game+overlay snapshot for
     * NtQueryDirectoryFile when path is in the game tree
     * (hp_dir_merge.h); NULL = old streaming dirp behaviour. */
    hp_dir_entry_t *nt_snap; int nt_n, nt_i;
    /* io_cache: pak_path = *.pak (any mode), is_pak = read-only .pak
     * eligible for the block LRU, writable = opened with write access. */
    uint64_t dev, ino, file_size;
    int is_pak, pak_path, writable;
    /* Per-handle sequential-read lock (pak cache path only): makes
     * position->read->advance atomic for this handle without a global
     * lock serializing I/O across handles/files. */
    pthread_mutex_t seq_mu;
} fobj_t;
#define STD_IN  0x00000000F0000010ull
#define STD_OUT 0x00000000F0000014ull
#define STD_ERR 0x00000000F0000018ull

static fobj_t g_std[3] = {
    { .fd = 0, .std = 1, .path = "stdin" },
    { .fd = 1, .std = 1, .path = "stdout" },
    { .fd = 2, .std = 1, .path = "stderr" },
};

/* wave4 item 7: bounded recycling pool for file/find objects. Loads open
 * and close files in bursts; each fobj_t/findobj_t is ~1-1.3 KiB of
 * calloc/free churn. The pool caps retained structs (64 fobj + 16 find,
 * ~90 KiB worst case); overflow frees for real, empty pool callocs (old
 * path). After a load transition hp_wave4 arms a budget and
 * w64_fileobj_pool_step() returns a few pooled structs to the heap per
 * 2 s tick down to a floor, instead of retaining the load peak forever
 * or freeing it in one burst. HP_TRANSITION_CLEANUP=0: calloc/free. */
#define FOBJ_POOL_CAP 64
#define FOBJ_POOL_FLOOR 8
#define FIND_POOL_CAP 16
static fobj_t *g_fobj_pool[FOBJ_POOL_CAP]; static int g_fobj_pool_n;
static pthread_mutex_t g_fobj_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_fobj_reuses, g_fobj_recycled, g_fobj_dropped;
static fobj_t *fobj_new(void)
{
    if (hp_wave4_cleanup_on()) {
        pthread_mutex_lock(&g_fobj_pool_mu);
        if (g_fobj_pool_n > 0) {
            fobj_t *o = g_fobj_pool[--g_fobj_pool_n];
            pthread_mutex_unlock(&g_fobj_pool_mu);
            memset(o, 0, sizeof *o);    /* calloc semantics */
            pthread_mutex_init(&o->seq_mu, NULL); /* io-lru per-handle lock */
            atomic_fetch_add_explicit(&g_fobj_reuses, 1, memory_order_relaxed);
            return o;
        }
        pthread_mutex_unlock(&g_fobj_pool_mu);
    }
    fobj_t *o = calloc(1, sizeof(fobj_t));
    if (o) pthread_mutex_init(&o->seq_mu, NULL);
    return o;
}
static void fobj_recycle(fobj_t *o)
{
    if (!o) return;
    free(o->nt_snap); o->nt_snap = NULL; o->nt_n = o->nt_i = 0;
    pthread_mutex_destroy(&o->seq_mu); /* re-init on pool reuse */
    if (hp_wave4_cleanup_on()) {
        pthread_mutex_lock(&g_fobj_pool_mu);
        if (g_fobj_pool_n < FOBJ_POOL_CAP) {
            g_fobj_pool[g_fobj_pool_n++] = o;
            int pooled = g_fobj_pool_n;
            pthread_mutex_unlock(&g_fobj_pool_mu);
            uint64_t n = atomic_fetch_add_explicit(&g_fobj_recycled, 1, memory_order_relaxed) + 1;
            if ((n & 0x3FFFu) == 0)
                w64_log("[wave4] fileobj pool recycled=%llu reuses=%llu dropped=%llu pooled=%d",
                        (unsigned long long)n,
                        (unsigned long long)atomic_load_explicit(&g_fobj_reuses, memory_order_relaxed),
                        (unsigned long long)atomic_load_explicit(&g_fobj_dropped, memory_order_relaxed),
                        pooled);
            return;
        }
        pthread_mutex_unlock(&g_fobj_pool_mu);
        atomic_fetch_add_explicit(&g_fobj_dropped, 1, memory_order_relaxed);
    }
    free(o);
}

static fobj_t *fobj(uint64_t h)
{
    if (h == STD_IN) return &g_std[0];
    if (h == STD_OUT) return &g_std[1];
    if (h == STD_ERR) return &g_std[2];
    return w64_handle_get(h, H_FILE);
}

/* Drop cached data for a file about to be / just mutated outside the
 * steam shim (delete, rename, copy-over, truncate, writable mmap):
 * pak blocks by dev/ino, save memcache by path when it looks like a
 * save. Identity rules (review blockers): a known dev/ino from the open
 * handle or captured BEFORE the mutation is used both before and after,
 * so the after-call still hits the right blocks once the path no
 * longer resolves to them (unlinked/renamed); when a .pak identity is
 * unknown, the pak generation is still bumped and all pak blocks are
 * dropped instead of silently keeping stale data. */
static void invalidate_path_caches(const char *path, const char *why)
{
    hp_io_cache_invalidate_path(path, why);
}
static void invalidate_known_caches(const char *path, uint64_t dev,
                                    uint64_t ino, int have_id,
                                    int pak_relevant, const char *why)
{
    hp_io_cache_invalidate_mutation(path, dev, ino, have_id,
                                    pak_relevant, why);
}
static void invalidate_handle_caches(fobj_t *o, const char *why)
{
    if (!o || o->std) return;
    invalidate_known_caches(o->path, o->dev, o->ino, o->ino != 0,
                            o->pak_path, why);
}

static uint64_t ft_from_ts(struct timespec ts) { return 116444736000000000ull + (uint64_t)ts.tv_sec * 10000000ull + (uint64_t)ts.tv_nsec / 100; }

static uint32_t attrs_of(const struct stat *st, const char *name)
{
    uint32_t a = S_ISDIR(st->st_mode) ? 0x10 : 0x80;         /* DIRECTORY : NORMAL */
    if (name) { const char *b = strrchr(name, '/'); b = b ? b + 1 : name; if (b[0] == '.' && b[1] && b[1] != '.') a |= 2; }
    return a;
}

/* Memory-saving defaults for phones and tablets (W64_LOWMEM, on by default on Android): the game
 * keeps ~4.7 GB on the heap at full quality, above what Android lets a foreground app hold.
 * Its own settings texture_scale_* (bitmap resolution) and curve_resolution (vector tessellation)
 * bring that down; missing keys are added to settings.txt before the game reads it. */
static int lowmem(void)
{
    const char *e = getenv("W64_LOWMEM");
#ifdef __ANDROID__
    return !e || atoi(e) != 0;
#else
    return e && atoi(e) != 0;
#endif
}
static void settings_defaults(const char *path)
{
    /* values forced on every start; none of them is in the game's settings menu */
    static const char *keys[][2] = {
        { "texture_scale_big", "0.5" }, { "curve_resolution", "2.5" }, { "soundeffect_cache_size_mb", "64" },
        { "antialias", "0" }, { NULL, NULL }
    };
    static char buf[65536], out[66000];
    FILE *f = fopen(path, "rb");
    size_t n = 0, o = 0;
    if (f) { n = fread(buf, 1, sizeof buf - 1, f); fclose(f); }
    buf[n] = 0;
    int done[8] = { 0 }, changed = 0;
    const char *eol = strstr(buf, "\r\n") ? "\r\n" : "\n";
    for (char *line = buf; *line; ) {
        char *e = strchr(line, '\n');
        size_t len = e ? (size_t)(e - line + 1) : strlen(line);
        int k;
        for (k = 0; keys[k][0]; k++) {
            size_t kl = strlen(keys[k][0]);
            if (!strncmp(line, keys[k][0], kl) && line[kl] == ' ') break;
        }
        if (keys[k][0]) {
            char want[128];
            snprintf(want, sizeof want, "%s %s%s", keys[k][0], keys[k][1], eol);
            if (strncmp(line, want, len) || strlen(want) != len) changed = 1;
            o += (size_t)snprintf(out + o, sizeof out - o, "%s", want);
            done[k] = 1;
        } else if (o + len < sizeof out) { memcpy(out + o, line, len); o += len; }
        line += len;
    }
    if (o && out[o - 1] != '\n') o += (size_t)snprintf(out + o, sizeof out - o, "%s", eol);
    for (int k = 0; keys[k][0]; k++)
        if (!done[k]) { o += (size_t)snprintf(out + o, sizeof out - o, "%s %s%s", keys[k][0], keys[k][1], eol); changed = 1; }
    if (!changed) return;
    mkdirs_for(path);
    f = fopen(path, "wb");
    if (!f) return;
    fwrite(out, 1, o, f);
    fclose(f);
    hp_w13_invalidate_path(path);
    w64_log("[lowmem] %s: texture_scale_big 0.5, curve_resolution 2.5, soundeffect_cache 64 MB, antialias 0", path);
}

static uint64_t open_file(const char *path, uint32_t access, uint32_t disp, uint32_t flags)
{
    const char *orig_path = path;   /* wave13: overlay redirect invalidates both */
    size_t pl = strlen(path);
    (void)pl; (void)access;
    if (!strcasecmp(path + (strlen(path) > 4 ? strlen(path) - 4 : 0), "/nul") ) {
        int fd = open("/dev/null", O_RDWR);
        fobj_t *o = fobj_new(); if (!o) { close(fd); w64_set_last_error(8); return INVALID_HANDLE; } o->fd = fd;
        return w64_handle_new(H_FILE, o);
    }
    struct stat st;
    int exists = stat(path, &st) == 0;
    if (exists && S_ISDIR(st.st_mode)) {
        if (!(flags & 0x02000000)) { w64_set_last_error(ERROR_ACCESS_DENIED); return INVALID_HANDLE; }   /* BACKUP_SEMANTICS */
        int fd = open(path, O_RDONLY | O_DIRECTORY);
        if (fd < 0) { w64_set_last_error(errno_to_win(errno)); return INVALID_HANDLE; }
        fobj_t *o = fobj_new(); if (!o) { close(fd); w64_set_last_error(8); return INVALID_HANDLE; } o->fd = fd; o->is_dir = 1; snprintf(o->path, sizeof o->path, "%s", path);
        { struct stat dst; if (fstat(fd, &dst) == 0) { o->dev = (uint64_t)dst.st_dev; o->ino = (uint64_t)dst.st_ino; } }
        return w64_handle_new(H_FILE, o);
    }
    int wr = (access & 0x40000000) || (access & 0x10000000) || (access & 0x2) || (access & 0x4);
    int rd = (access & 0x80000000) || (access & 0x10000000) || (access & 0x1) || !wr;
    char ov_buf[1400];
    if (wr && w64_userdir[0] && w64_gamedir[0]) {
        size_t gl = strlen(w64_gamedir);
        if (!strncmp(path, w64_gamedir, gl) && path[gl] == '/') {
            snprintf(ov_buf, sizeof ov_buf, "%s/game_overlay%s", w64_userdir, path + gl);
            mkdirs_for(ov_buf);
            /* Copy-on-write if opening an existing read-only game file for in-place modification */
            struct stat ovst;
            if (exists && stat(ov_buf, &ovst) != 0 && disp != 2 && disp != 5) {
                invalidate_path_caches(ov_buf, "open-cow-copy");
                FILE *src = fopen(path, "rb");
                FILE *dst = src ? fopen(ov_buf, "wb") : NULL;
                if (src && dst) {
                    char cbuf[8192]; size_t cn;
                    while ((cn = fread(cbuf, 1, sizeof cbuf, src)) > 0) fwrite(cbuf, 1, cn, dst);
                }
                if (dst) fclose(dst);
                if (src) fclose(src);
                invalidate_path_caches(ov_buf, "open-cow-copy-done");
            }
            path = ov_buf;
            exists = stat(path, &st) == 0;
        }
    }
    int of = (rd && wr) ? O_RDWR : wr ? O_WRONLY : O_RDONLY;
    switch (disp) {
    case 1: if (exists) { w64_set_last_error(ERROR_FILE_EXISTS); return INVALID_HANDLE; } of |= O_CREAT | O_EXCL; break;
    case 2: of |= O_CREAT | O_TRUNC; break;
    case 3: if (!exists) { w64_set_last_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; } break;
    case 4: of |= O_CREAT; break;
    case 5: if (!exists) { w64_set_last_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; } of |= O_TRUNC; break;
    }
    if (of & O_CREAT) mkdirs_for(path);
    if (wr && exists && (disp == 2 || disp == 5))
        invalidate_path_caches(path, "open-truncate-begin");
    int fd = open(path, of | O_CLOEXEC, 0666);
    if (fd < 0 && (of & O_ACCMODE) == O_RDWR && errno == EACCES) fd = open(path, (of & ~O_ACCMODE) | O_RDONLY | O_CLOEXEC, 0666);
    if (fd < 0) { w64_set_last_error(errno_to_win(errno)); return INVALID_HANDLE; }
    fobj_t *o = fobj_new(); if (!o) { close(fd); w64_set_last_error(8); return INVALID_HANDLE; } o->fd = fd; snprintf(o->path, sizeof o->path, "%s", path);
    o->writable = wr;
    o->pak_path = hp_pakcache_is_pak_path(path);
    o->is_pak = o->pak_path && !wr;
    if (fstat(fd, &st) == 0) {
        o->dev = (uint64_t)st.st_dev;
        o->ino = (uint64_t)st.st_ino;
        o->file_size = st.st_size > 0 ? (uint64_t)st.st_size : 0;
    }
    if (wr && (disp == 2 || disp == 5))   /* CREATE_ALWAYS / TRUNCATE_EXISTING */
        invalidate_handle_caches(o, "open-truncate");
    if (wr || (of & (O_CREAT | O_TRUNC))) {
        hp_w13_invalidate_path(path);
        if (path != orig_path) hp_w13_invalidate_path(orig_path);
    }
    w64_set_last_error(exists && (disp == 2 || disp == 4) ? ERROR_ALREADY_EXISTS : 0);
    if (w64_trace) w64_log("[file] open %s -> fd %d", path, fd);
    return w64_handle_new(H_FILE, o);
}

static void CreateFileW_(CPU *c)
{
    hp_scratch_t tok;
    char *u = hp_scratch_w16(AW(0), -1, &tok);
    if (!u) { w64_set_last_error(8); RET(INVALID_HANDLE); }
    char p[1024];
    if (!strcmp(u, "CONOUT$")) { hp_scratch_release(&tok); RET(STD_OUT); }
    if (!strcmp(u, "CONIN$")) { hp_scratch_release(&tok); RET(STD_IN); }
    w64_host_path(u, p, sizeof p);
    uint64_t h = open_file(p, AU(1), AU(4), AU(5));
    static int ftrace = -1;
    if (ftrace < 0) ftrace = getenv("W64_FILES") != NULL;
    if (ftrace) w64_log("[file] CreateFileW %s acc %#x disp %u -> %#llx", u, AU(1), AU(4), (unsigned long long)h);
    else if (h == INVALID_HANDLE && w64_trace) w64_log("[file] CreateFileW %s (%s) failed %u", u, p, w64_get_last_error());
    hp_scratch_release(&tok);
    RET(h);
}
static void CreateFileA_(CPU *c)
{
    char p[1024];
    w64_host_path(AS(0), p, sizeof p);
    RET(open_file(p, AU(1), AU(4), AU(5)));
}

extern void w64_event_signal(uint64_t h);
static void ReadFile_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    if (!o) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    uint64_t spk_t0 = (hp_spike_prof_on() && !o->std) ? w64_now_ns() : 0;
    uint64_t ov = A(4);
    ssize_t n;
    /* Kill-switch: HP_PAK_CACHE=0 restores the original pread/read
     * below exactly, with no sequential lock at all. */
    int pak_cached = o->is_pak && hp_pakcache_enabled();
    if (pak_cached && ov) {
        off_t off = (off_t)(rd32(ov + 16) | ((uint64_t)rd32(ov + 20) << 32));
        n = hp_pakcache_read(o->fd, o->dev, o->ino, o->file_size,
                             AP(1), AU(2), (uint64_t)off);
        if (n >= 0) {
            wr64(ov, 0); wr64(ov + 8, (uint64_t)n);
            uint64_t hev = rd64(ov + 24) & ~1ull;
            if (hev) w64_event_signal(hev);
        }
    } else if (pak_cached) {
        /* Sequential read through the block cache, atomic under this
         * handle's own seq_mu (not a global lock): other handles and
         * files keep reading in parallel. */
        n = hp_pakcache_read_sequential(o->fd, o->dev, o->ino,
                                        o->file_size, AP(1), AU(2),
                                        &o->seq_mu);
    } else if (ov) {
        off_t off = (off_t)(rd32(ov + 16) | ((uint64_t)rd32(ov + 20) << 32));
        n = pread(o->fd, AP(1), AU(2), off);
        if (n >= 0) {
            wr64(ov, 0); wr64(ov + 8, (uint64_t)n);
            uint64_t hev = rd64(ov + 24) & ~1ull;
            if (hev) w64_event_signal(hev);
        }
    } else {
        n = read(o->fd, AP(1), AU(2));
    }
    if (spk_t0) hp_spike_add(HP_SPIKE_IO, (w64_now_ns() - spk_t0) / 1000ull,
                             n > 0 ? (uint64_t)n : 0);
    if (n < 0) { w64_set_last_error(errno_to_win(errno)); if (A(3)) wr32(A(3), 0); RET(0); }
    if (A(3)) wr32(A(3), (uint32_t)n);
    if (ov && n == 0 && AU(2)) { w64_set_last_error(38 /* ERROR_HANDLE_EOF */); RET(0); }
    RET(1);
}
/* W64_LOGTRAP="text": when the game writes a line containing it (its log file), the guest call
 * stack goes to the runtime log - the first few times. */
static void logtrap(CPU *c, const void *buf, size_t n)
{
    static const char *trap = (const char *)1;
    static int hits;
    if (trap == (const char *)1) trap = getenv("W64_LOGTRAP");
    if (!trap || hits >= 4 || n == 0) return;
    char b[512]; size_t k = n < sizeof b - 1 ? n : sizeof b - 1;
    memcpy(b, buf, k); b[k] = 0;
    if (!strstr(b, trap)) return;
    hits++;
    w64_log("[logtrap] %s", b);
    /* deeper than w64_backtrace: the C# caller sits under Unity's logging and marshalling frames */
    int k2 = 0;
    for (uint64_t p = c->rsp; k2 < 64 && p < c->rsp + 0x40000; p += 8) {
        uint64_t v = rd64(p);
        w64_module_t *m = w64_module_by_va(v);
        if (m && v > m->base + 0x1000) { w64_log("[logtrap]   +%#llx %#llx", (unsigned long long)(p - c->rsp), (unsigned long long)v); k2++; }
    }
}
static void WriteFile_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    if (!o) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    logtrap(c, AP(1), AU(2));
    uint64_t spk_t0 = (hp_spike_prof_on() && !o->std) ? w64_now_ns() : 0;
    uint64_t ov = A(4);
    ssize_t n;
    if (o->std) {
        if (o->fd == 1 || o->fd == 2) { char b[4096]; size_t k = AU(2) < sizeof b - 1 ? AU(2) : sizeof b - 1; memcpy(b, AP(1), k); b[k] = 0; w64_log("[guest] %s", b); }
        n = AU(2);
    } else if (ov) {
        off_t off = (off_t)(rd32(ov + 16) | ((uint64_t)rd32(ov + 20) << 32));
        n = pwrite(o->fd, AP(1), AU(2), off);
        if (n >= 0) {
            wr64(ov, 0); wr64(ov + 8, (uint64_t)n);
            uint64_t hev = rd64(ov + 24) & ~1ull;
            if (hev) w64_event_signal(hev);
        }
    } else {
        n = write(o->fd, AP(1), AU(2));
    }
    if (spk_t0) hp_spike_add(HP_SPIKE_IO, (w64_now_ns() - spk_t0) / 1000ull,
                             n > 0 ? (uint64_t)n : 0);
    if (n < 0) { w64_set_last_error(errno_to_win(errno)); RET(0); }
    if (!o->std && n > 0) invalidate_handle_caches(o, "WriteFile");
    if (n > 0 && !o->std) hp_w13_invalidate_path(o->path);   /* wave13: size/mtime changed */
    if (A(3)) wr32(A(3), (uint32_t)n);
    RET(1);
}
static void SetFilePointer_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    if (!o) RET(0xFFFFFFFFu);
    int64_t d = AI(1);
    if (A(2)) d = (int64_t)(((uint64_t)rd32(A(2)) << 32) | AU(1));
    int seq_lock = o->is_pak && hp_pakcache_enabled();
    if (seq_lock) pthread_mutex_lock(&o->seq_mu);
    off_t r = lseek(o->fd, d, AU(3) == 0 ? SEEK_SET : AU(3) == 1 ? SEEK_CUR : SEEK_END);
    if (seq_lock) pthread_mutex_unlock(&o->seq_mu);
    if (r < 0) { w64_set_last_error(131); RET(0xFFFFFFFFu); }
    if (A(2)) wr32(A(2), (uint32_t)((uint64_t)r >> 32));
    w64_set_last_error(0);
    RET((uint32_t)r);
}
static void SetFilePointerEx_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    if (!o) RET(0);
    int seq_lock = o->is_pak && hp_pakcache_enabled();
    if (seq_lock) pthread_mutex_lock(&o->seq_mu);
    off_t r = lseek(o->fd, (off_t)(int64_t)A(1), AU(3) == 0 ? SEEK_SET : AU(3) == 1 ? SEEK_CUR : SEEK_END);
    if (seq_lock) pthread_mutex_unlock(&o->seq_mu);
    if (r < 0) { w64_set_last_error(131); RET(0); }
    if (A(2)) wr64(A(2), (uint64_t)r);
    RET(1);
}
static void GetFileSize_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    struct stat st;
    if (!o || fstat(o->fd, &st)) RET(0xFFFFFFFFu);
    if (A(1)) wr32(A(1), (uint32_t)((uint64_t)st.st_size >> 32));
    RET((uint32_t)st.st_size);
}
static void GetFileSizeEx_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    struct stat st;
    if (!o || fstat(o->fd, &st)) RET(0);
    wr64(A(1), (uint64_t)st.st_size);
    RET(1);
}
static void GetFileType_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    if (!o) RET(0);
    RET(o->std ? 2 /* CHAR */ : 1 /* DISK */);
}
static void SetEndOfFile_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    if (!o) RET(0);
    off_t p = lseek(o->fd, 0, SEEK_CUR);
    int ok = p >= 0 && ftruncate(o->fd, p) == 0;
    /* Known dev/ino from the handle: still invalidates the right
     * blocks after the file was renamed/deleted under this handle. */
    if (ok) invalidate_handle_caches(o, "SetEndOfFile");
    if (ok) hp_w13_invalidate_path(o->path);
    RET(ok);
}
static void FlushFileBuffers_(CPU *c) { fobj_t *o = fobj(A(0)); if (o && !o->std) fsync(o->fd); RET(1); }
static void GetFileTime_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    struct stat st;
    if (!o || fstat(o->fd, &st)) RET(0);
    if (A(1)) wr64(A(1), ft_from_ts(st.st_ctim));
    if (A(2)) wr64(A(2), ft_from_ts(st.st_atim));
    if (A(3)) wr64(A(3), ft_from_ts(st.st_mtim));
    RET(1);
}
static void GetFileInformationByHandleEx_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    struct stat st;
    if (!o || fstat(o->fd, &st)) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    uint32_t cls = AU(1);
    uint8_t *b = AP(2);
    uint32_t n = AU(3);
    memset(b, 0, n);
    if (cls == 0 && n >= 40) {           /* FileBasicInfo */
        uint64_t t;
        t = ft_from_ts(st.st_ctim); memcpy(b, &t, 8);
        t = ft_from_ts(st.st_atim); memcpy(b + 8, &t, 8);
        t = ft_from_ts(st.st_mtim); memcpy(b + 16, &t, 8); memcpy(b + 24, &t, 8);
        uint32_t a = attrs_of(&st, o->path); memcpy(b + 32, &a, 4);
        RET(1);
    }
    if (cls == 1 && n >= 24) {           /* FileStandardInfo */
        uint64_t sz = (uint64_t)st.st_size, al = (sz + 4095) & ~4095ull;
        uint32_t links = (uint32_t)st.st_nlink;
        memcpy(b, &al, 8); memcpy(b + 8, &sz, 8); memcpy(b + 16, &links, 4);
        b[21] = S_ISDIR(st.st_mode);
        RET(1);
    }
    if (cls == 9 && n >= 8) {            /* FileAttributeTagInfo */
        uint32_t a = attrs_of(&st, o->path); memcpy(b, &a, 4);
        RET(1);
    }
    if (cls == 18 && n >= 24) {          /* FileIdInfo */
        uint64_t vs = (uint64_t)st.st_dev, id = (uint64_t)st.st_ino;
        memcpy(b, &vs, 8); memcpy(b + 8, &id, 8);
        RET(1);
    }
    w64_set_last_error(87);
    RET(0);
}
static void SetFileInformationByHandle_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    if (!o) RET(0);
    uint32_t cls = AU(1);
    uint8_t *b = AP(2);
    if (cls == 4 || cls == 21) {         /* FileDispositionInfo(Ex): delete */
        if (b[0] & 1) {
            invalidate_handle_caches(o, "FileDispositionInfo");
            if (o->is_dir) rmdir(o->path); else unlink(o->path);
            /* Same known dev/ino after unlink: stat(path) would fail. */
            invalidate_handle_caches(o, "FileDispositionInfo-done");
        }
        if (b[0] & 1) { if (o->is_dir) rmdir(o->path); else unlink(o->path); hp_w13_invalidate_path(o->path); }
        RET(1);
    }
    if (cls == 3 || cls == 22) {         /* FileRenameInfo(Ex) */
        uint32_t len; memcpy(&len, b + 16, 4);
        hp_scratch_t tok;
        char *u = hp_scratch_w16((const uint16_t *)(b + 20), (int)(len / 2), &tok);
        char np[1024];
        w64_host_path(u ? u : "", np, sizeof np);
        hp_scratch_release(&tok);
        uint64_t ddev = 0, dino = 0;
        int have_dest = hp_io_cache_capture_id(np, &ddev, &dino);
        int pak_rel = o->pak_path || hp_pakcache_is_pak_path(np);
        invalidate_handle_caches(o, "FileRenameInfo");
        invalidate_known_caches(np, ddev, dino, have_dest,
                                hp_pakcache_is_pak_path(np),
                                "FileRenameInfo-dest");
        if (rename(o->path, np)) { w64_set_last_error(errno_to_win(errno)); RET(0); }
        /* Source identity now lives at np; old destination identity is
         * gone from the path. Invalidate both by known dev/ino. */
        invalidate_known_caches(np, o->dev, o->ino, o->ino != 0, pak_rel,
                                "FileRenameInfo-done");
        invalidate_known_caches(np, ddev, dino, have_dest,
                                hp_pakcache_is_pak_path(np),
                                "FileRenameInfo-dest-done");
        hp_w13_invalidate_path(o->path);
        hp_w13_invalidate_path(np);
        snprintf(o->path, sizeof o->path, "%s", np);
        o->pak_path = hp_pakcache_is_pak_path(np);
        o->is_pak = o->pak_path && !o->writable;
        RET(1);
    }
    RET(1);
}

/* ------------------------------------------------------------------ mappings */
typedef struct { int fd; uint64_t size; uint32_t prot; char path[1024];
                 uint64_t dev, ino; } mapobj_t;
/* A view remembers which file it maps and whether it is writable, so
 * FlushViewOfFile/UnmapViewOfFile can invalidate the caches after the
 * guest's mmap writes land (invalidating only at MapView time left a
 * window where a refill cached pre-write data for good). */
typedef struct { uintptr_t addr; uint64_t len; char path[1024];
                 uint64_t dev, ino; int writable; } view_t;
static view_t *g_views; static int g_nview, g_capview;
static pthread_mutex_t g_view_mu = PTHREAD_MUTEX_INITIALIZER;
static void CreateFileMappingW_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    mapobj_t *m = calloc(1, sizeof *m);
    m->fd = o ? o->fd : -1;
    if (o) {
        snprintf(m->path, sizeof m->path, "%s", o->path);
        m->dev = o->dev; m->ino = o->ino;
    }
    m->size = ((uint64_t)AU(3) << 32) | AU(4);
    m->prot = AU(2);
    if (m->fd >= 0 && m->size) {
        struct stat st;
        if (!fstat(m->fd, &st) && (uint64_t)st.st_size < m->size && (m->prot & 0x04)) {
            /* Growing the file via ftruncate is a mutation: invalidate
             * by known dev/ino before and after. */
            int pak_rel = hp_pakcache_is_pak_path(m->path);
            invalidate_known_caches(m->path, m->dev, m->ino, m->ino != 0,
                                    pak_rel, "CreateFileMappingW-ftruncate");
            if (ftruncate(m->fd, (off_t)m->size) == 0)
                invalidate_known_caches(m->path, m->dev, m->ino,
                                        m->ino != 0, pak_rel,
                                        "CreateFileMappingW-ftruncate-done");
        }
            if (ftruncate(m->fd, (off_t)m->size) == 0 && o) hp_w13_invalidate_path(o->path);
    }
    RET(w64_handle_new(H_MAPPING, m));
}
static void MapViewOfFile_(CPU *c)
{
    mapobj_t *m = w64_handle_get(A(0), H_MAPPING);
    if (!m) RET(0);
    uint64_t off = ((uint64_t)AU(2) << 32) | AU(3), n = A(4);
    if (!n) {
        if (m->fd >= 0) { struct stat st; fstat(m->fd, &st); n = (uint64_t)st.st_size - off; }
        else n = m->size;
    }
    int prot = PROT_READ | ((AU(1) & 2) ? PROT_WRITE : 0);
    void *p = m->fd >= 0 ? mmap(NULL, n, prot, (AU(1) & 1) ? MAP_PRIVATE : MAP_SHARED, m->fd, (off_t)off)
                         : mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) RET(0);
    int writable = (AU(1) & 2) != 0;    /* FILE_MAP_WRITE / ALL_ACCESS */
    if (hp_pakcache_is_pak_path(m->path))
        hp_pakcache_note_mmap_bypass(m->path, n);
    if (writable && m->path[0])
        invalidate_known_caches(m->path, m->dev, m->ino, m->ino != 0,
                                hp_pakcache_is_pak_path(m->path),
                                "MapViewOfFile-write");
    pthread_mutex_lock(&g_view_mu);
    if (g_nview == g_capview) {
        /* 10107 (audit B8): capacity only after realloc success;
         * on OOM unmap and fail instead of writing through NULL. */
        int ncap = g_capview ? g_capview * 2 : 64;
        view_t *nv = realloc(g_views, sizeof *g_views * (size_t)ncap);
        if (!nv) {
            pthread_mutex_unlock(&g_view_mu);
            munmap(p, n);
            w64_log("[file] view registry grow failed (OOM)");
            w64_set_last_error(8); /* ERROR_NOT_ENOUGH_MEMORY */
            RET(0);
        }
        g_views = nv; g_capview = ncap;
    }
    view_t *v = &g_views[g_nview++];
    memset(v, 0, sizeof *v);
    v->addr = (uintptr_t)p; v->len = n;
    snprintf(v->path, sizeof v->path, "%s", m->path);
    v->dev = m->dev; v->ino = m->ino; v->writable = writable;
    pthread_mutex_unlock(&g_view_mu);
    RET((uintptr_t)p);
}
/* views are unmapped for real: Unity maps and unmaps asset data while it loads */
static void invalidate_view_caches(const view_t *v, const char *why)
{
    if (!v->writable || !v->path[0]) return;
    invalidate_known_caches(v->path, v->dev, v->ino, v->ino != 0,
                            hp_pakcache_is_pak_path(v->path), why);
}
static void UnmapViewOfFile_(CPU *c)
{
    uintptr_t a = (uintptr_t)A(0);
    view_t v; int found = 0;
    pthread_mutex_lock(&g_view_mu);
    for (int i = 0; i < g_nview; i++)
        if (g_views[i].addr == a) { v = g_views[i]; found = 1; g_views[i] = g_views[--g_nview]; break; }
    pthread_mutex_unlock(&g_view_mu);
    if (found) {
        /* Writable mmap writes are only guaranteed visible now:
         * invalidate before munmap (discard in-flight fills) and after
         * (evict anything refilled from the half-written file). */
        invalidate_view_caches(&v, "UnmapViewOfFile-write");
        munmap((void *)a, v.len);
        invalidate_view_caches(&v, "UnmapViewOfFile-write-done");
    }
    RET(1);
}
static void FlushViewOfFile_(CPU *c)
{
    /* Guest says mmap writes up to here must be visible: drop cached
     * copies of the underlying file. The address may be interior to
     * the view. (No msync: MAP_SHARED writes are already in the page
     * cache a refill would read; durability semantics unchanged.) */
    uintptr_t a = (uintptr_t)A(0);
    view_t v; int found = 0;
    pthread_mutex_lock(&g_view_mu);
    for (int i = 0; i < g_nview; i++)
        if (a >= g_views[i].addr && a < g_views[i].addr + g_views[i].len) {
            v = g_views[i]; found = 1; break;
        }
    pthread_mutex_unlock(&g_view_mu);
    if (found) invalidate_view_caches(&v, "FlushViewOfFile-write");
    RET(1);
}

/* ------------------------------------------------------------------ attributes, dirs */
static void fill_attr_from_stat(const struct stat *stp, const char *p, uint8_t *b)
{
    struct stat st = *stp;
    uint32_t a = attrs_of(&st, p);
    uint64_t t;
    memcpy(b, &a, 4);
    t = ft_from_ts(st.st_ctim); memcpy(b + 4, &t, 8);
    t = ft_from_ts(st.st_atim); memcpy(b + 12, &t, 8);
    t = ft_from_ts(st.st_mtim); memcpy(b + 20, &t, 8);
    uint32_t hi = (uint32_t)((uint64_t)st.st_size >> 32), lo = (uint32_t)st.st_size;
    if (S_ISDIR(st.st_mode)) hi = lo = 0;
    memcpy(b + 28, &hi, 4); memcpy(b + 32, &lo, 4);
}
static int fill_attr_data(const char *p, uint8_t *b)
{
    struct stat st;
    if (hp_w13_stat(p, &st)) return 0;
    fill_attr_from_stat(&st, p, b);
    return 1;
}
static void GetFileAttributesW_(CPU *c)
{
    char p[1024]; struct stat st;
    host_path_w(AW(0), p, sizeof p);
    if (hp_w13_stat(p, &st)) { w64_set_last_error(errno_to_win(errno)); RET(0xFFFFFFFFu); }
    RET(attrs_of(&st, p));
}
static void GetFileAttributesA_(CPU *c)
{
    char p[1024]; struct stat st;
    w64_host_path(AS(0), p, sizeof p);
    if (hp_w13_stat(p, &st)) { w64_set_last_error(errno_to_win(errno)); RET(0xFFFFFFFFu); }
    RET(attrs_of(&st, p));
}
static void GetFileAttributesExW_(CPU *c)
{
    char p[1024];
    host_path_w(AW(0), p, sizeof p);
    if (!fill_attr_data(p, AP(2))) { w64_set_last_error(errno_to_win(errno)); RET(0); }
    RET(1);
}
static void CreateDirectoryW_(CPU *c)
{
    char p[1024];
    host_path_w(AW(0), p, sizeof p);
    struct stat st;
    /* first: on a read-only mount (the game folder on Android) mkdir says EACCES even when it exists */
    if (stat(p, &st) == 0) { w64_set_last_error(ERROR_ALREADY_EXISTS); RET(0); }
    mkdirs_for(p);
    if (mkdir(p, 0777)) { w64_set_last_error(errno == EEXIST ? ERROR_ALREADY_EXISTS : errno_to_win(errno)); RET(0); }
    hp_w13_invalidate_path(p);
    RET(1);
}
static void RemoveDirectoryW_(CPU *c)
{
    char p[1024];
    host_path_w(AW(0), p, sizeof p);
    if (rmdir(p)) { w64_set_last_error(errno_to_win(errno)); RET(0); }
    hp_w13_invalidate_path(p);
    RET(1);
}
static void delete_file_cached(CPU *c, const char *p, const char *why,
                               const char *why_done)
{
    /* Capture dev/ino BEFORE unlink; after it, stat(p) fails and a
     * path-only invalidation would silently keep stale pak blocks.
     * If capture itself fails on a .pak, have_id=0 still bumps the pak
     * generation and drops all pak blocks. */
    uint64_t dev = 0, ino = 0;
    int have_id = hp_io_cache_capture_id(p, &dev, &ino);
    int pak_rel = hp_pakcache_is_pak_path(p);
    invalidate_known_caches(p, dev, ino, have_id, pak_rel, why);
    if (unlink(p)) { w64_set_last_error(errno_to_win(errno)); RET(0); }
    invalidate_known_caches(p, dev, ino, have_id, pak_rel, why_done);
    RET(1);
}
static void DeleteFileW_(CPU *c)
{
    char p[1024];
    host_path_w(AW(0), p, sizeof p);
    delete_file_cached(c, p, "DeleteFileW", "DeleteFileW-done");
    hp_w13_invalidate_path(p);
}
static void DeleteFileA_(CPU *c)
{
    char p[1024];
    w64_host_path(AS(0), p, sizeof p);
    delete_file_cached(c, p, "DeleteFileA", "DeleteFileA-done");
    hp_w13_invalidate_path(p);
}
static void MoveFileExW_(CPU *c)
{
    char a[1024], b[1024];
    host_path_w(AW(0), a, sizeof a);
    host_path_w(AW(1), b, sizeof b);
    if (!(AU(2) & 1) && access(b, F_OK) == 0) { w64_set_last_error(ERROR_ALREADY_EXISTS); RET(0); }
    uint64_t adev = 0, aino = 0, bdev = 0, bino = 0;
    int have_a = hp_io_cache_capture_id(a, &adev, &aino);
    int have_b = hp_io_cache_capture_id(b, &bdev, &bino);
    int pak_a = hp_pakcache_is_pak_path(a), pak_b = hp_pakcache_is_pak_path(b);
    invalidate_known_caches(a, adev, aino, have_a, pak_a, "MoveFileExW");
    invalidate_known_caches(b, bdev, bino, have_b, pak_b, "MoveFileExW-dest");
    if (rename(a, b)) { w64_set_last_error(errno_to_win(errno)); RET(0); }
    /* Source identity now at b; old destination identity unlinked by
     * the rename-over. Both invalidated by known dev/ino. */
    invalidate_known_caches(b, adev, aino, have_a, pak_a || pak_b,
                            "MoveFileExW-done");
    invalidate_known_caches(b, bdev, bino, have_b, pak_b,
                            "MoveFileExW-dest-done");
    hp_w13_invalidate_path(a);
    hp_w13_invalidate_path(b);
    RET(1);
}
static void CopyFileExW_(CPU *c)
{
    char a[1024], b[1024];
    host_path_w(AW(0), a, sizeof a);
    host_path_w(AW(1), b, sizeof b);
    int in = open(a, O_RDONLY);
    if (in < 0) { w64_set_last_error(errno_to_win(errno)); RET(0); }
    if ((AU(5) & 1) && access(b, F_OK) == 0) { close(in); w64_set_last_error(ERROR_FILE_EXISTS); RET(0); }
    uint64_t odev = 0, oino = 0;
    int have_old = hp_io_cache_capture_id(b, &odev, &oino);
    int pak_b = hp_pakcache_is_pak_path(b);
    invalidate_known_caches(b, odev, oino, have_old, pak_b, "CopyFile-dest");
    int out = open(b, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) { close(in); w64_set_last_error(errno_to_win(errno)); RET(0); }
    struct stat ost; uint64_t ndev = 0, nino = 0; int have_new = 0;
    if (fstat(out, &ost) == 0) {
        ndev = (uint64_t)ost.st_dev; nino = (uint64_t)ost.st_ino;
        have_new = 1;
    }
    invalidate_known_caches(b, ndev, nino, have_new, pak_b,
                            "CopyFile-dest-trunc");
    char buf[65536]; ssize_t n;
    while ((n = read(in, buf, sizeof buf)) > 0) if (write(out, buf, (size_t)n) != n) break;
    close(in); close(out);
    invalidate_known_caches(b, ndev, nino, have_new, pak_b, "CopyFile-done");
    invalidate_known_caches(b, odev, oino, have_old, pak_b,
                            "CopyFile-dest-done");
    hp_w13_invalidate_path(b);
    RET(1);
}


/* Cheats & Mods: merged enumeration of a game-tree directory.
 * Imported mod .pak files live only in <userdir>/game_overlay;
 * opening one by name already prefers the overlay, but listing
 * C:\Game must also SEE it or the guest patch scan misses it.
 * When dir has a game<->overlay counterpart, both sides are read
 * fresh (never the wave13 cache: HP_DIRCACHE stays OFF) and merged
 * with overlay-wins dedupe. No counterpart = NULL, and callers keep
 * their exact old path. Returns malloc'd entries (caller frees),
 * or NULL when there is no counterpart / neither side opens /
 * allocation fails; *count_out and *any_side_out describe it. */
static hp_dir_entry_t *read_dir_entries(const char *dir, int from_overlay,
                                        int *count_out, int *opened_out)
{
    *count_out = 0;
    *opened_out = 0;
    DIR *d = opendir(dir);
    if (!d) return NULL;
    *opened_out = 1;
    int cap = 64, n = 0;
    hp_dir_entry_t *ents = malloc(sizeof *ents * (size_t)cap);
    if (!ents) { closedir(d); *count_out = -1; return NULL; } /* OOM */
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strlen(de->d_name) >= sizeof ents[0].name) continue;
        if (n >= cap) {
            cap *= 2;
            hp_dir_entry_t *grown = realloc(ents, sizeof *ents * (size_t)cap);
            if (!grown) { free(ents); closedir(d); *count_out = -1; return NULL; }
            ents = grown;
        }
        memset(&ents[n], 0, sizeof ents[n]);
        snprintf(ents[n].name, sizeof ents[n].name, "%s", de->d_name);
        char full[2048];
        snprintf(full, sizeof full, "%s/%s", dir, de->d_name);
        ents[n].has_stat = stat(full, &ents[n].st) == 0;
        ents[n].from_overlay = from_overlay;
        n++;
    }
    closedir(d);
    *count_out = n;
    return ents;
}

static hp_dir_entry_t *merged_dir_snapshot(const char *dir, int *count_out,
                                           int *any_side_out)
{
    *count_out = 0;
    *any_side_out = 0;
    char counterpart[1400];
    int dir_is_overlay = 0;
    if (!hp_overlay_counterpart(dir, w64_gamedir, w64_userdir,
                                counterpart, sizeof counterpart,
                                &dir_is_overlay))
        return NULL;
    const char *base_dir = dir_is_overlay ? counterpart : dir;
    const char *overlay_dir = dir_is_overlay ? dir : counterpart;
    int n_base = 0, n_overlay = 0, opened_base = 0, opened_overlay = 0;
    hp_dir_entry_t *base = read_dir_entries(base_dir, 0, &n_base, &opened_base);
    hp_dir_entry_t *overlay = read_dir_entries(overlay_dir, 1, &n_overlay,
                                               &opened_overlay);
    *any_side_out = opened_base || opened_overlay;
    if (!*any_side_out) { free(base); free(overlay); return NULL; }
    /* One side missing (no overlay yet / game subdir only in the
     * overlay) still merges: the present side is the listing. An
     * allocation failure (count -1) on a side that DID open must
     * not silently drop its entries: fall back to the old path. */
    if (n_base < 0 || n_overlay < 0) {
        free(base); free(overlay); *any_side_out = 0; return NULL;
    }
    int cap = n_base + n_overlay;
    hp_dir_entry_t *out = malloc(sizeof *out * (size_t)(cap ? cap : 1));
    if (!out) { free(base); free(overlay); *any_side_out = 0; return NULL; }
    int n = hp_dir_merge(base, n_base, overlay, n_overlay, out, cap);
    free(base);
    free(overlay);
    if (n < 0) { free(out); *any_side_out = 0; return NULL; }
    *count_out = n;
    return out;
}

/* ------------------------------------------------------------------ find */
typedef struct { DIR *d; char dir[1024]; char pat[256];
                 hp_w13_dirent_t *snap; int snap_n, snap_i;  /* wave13 item 3 */
                 hp_dir_entry_t *merged; int merged_n, merged_i; } findobj_t;
static findobj_t *g_find_pool[FIND_POOL_CAP]; static int g_find_pool_n;
static findobj_t *findobj_new(void)
{
    if (hp_wave4_cleanup_on()) {
        pthread_mutex_lock(&g_fobj_pool_mu);
        if (g_find_pool_n > 0) {
            findobj_t *f = g_find_pool[--g_find_pool_n];
            pthread_mutex_unlock(&g_fobj_pool_mu);
            memset(f, 0, sizeof *f);
            return f;
        }
        pthread_mutex_unlock(&g_fobj_pool_mu);
    }
    return calloc(1, sizeof(findobj_t));
}
static void findobj_recycle(findobj_t *f)
{
    if (!f) return;
    free(f->snap); f->snap = NULL; f->snap_n = f->snap_i = 0; /* wave13 */
    free(f->merged); f->merged = NULL; f->merged_n = f->merged_i = 0;
    if (hp_wave4_cleanup_on()) {
        pthread_mutex_lock(&g_fobj_pool_mu);
        if (g_find_pool_n < FIND_POOL_CAP) {
            g_find_pool[g_find_pool_n++] = f;
            pthread_mutex_unlock(&g_fobj_pool_mu);
            return;
        }
        pthread_mutex_unlock(&g_fobj_pool_mu);
    }
    free(f);
}
/* wave4 item 7 staged step, called from the 2 s tick with the armed
 * budget: return at most HP_CLEANUP_STEPS_PER_TICK pooled structs to the
 * heap (find objects first, then fobj above the floor). Frees happen
 * outside the pool lock; returns how many were freed. */
int w64_fileobj_pool_step(int budget)
{
    void *victims[HP_CLEANUP_STEPS_PER_TICK];
    int n = 0;
    pthread_mutex_lock(&g_fobj_pool_mu);
    int want = hp_cleanup_step(budget, g_fobj_pool_n + g_find_pool_n, FOBJ_POOL_FLOOR);
    while (n < want && g_find_pool_n > 0) victims[n++] = g_find_pool[--g_find_pool_n];
    while (n < want && g_fobj_pool_n > FOBJ_POOL_FLOOR) victims[n++] = g_fobj_pool[--g_fobj_pool_n];
    pthread_mutex_unlock(&g_fobj_pool_mu);
    for (int i = 0; i < n; i++) free(victims[i]);
    return n;
}

/* Memshed step 1: free ALL retained file/find structs (own inactive
 * pool, incl. the wave4 floor -- under <12% MemAvailable the floor is
 * a luxury; next open callocs, the old path). Pooled structs are
 * closed/recycled already, never guest-visible. Frees outside the
 * pool lock like w64_fileobj_pool_step. Returns real bytes freed. */
unsigned long hp_fileobj_pool_shed(void)
{
    void *victims[FOBJ_POOL_CAP + FIND_POOL_CAP];
    unsigned long freed = 0;
    int n = 0;
    pthread_mutex_lock(&g_fobj_pool_mu);
    while (g_find_pool_n > 0) {
        victims[n++] = g_find_pool[--g_find_pool_n];
        freed += sizeof(findobj_t);
    }
    while (g_fobj_pool_n > 0) {
        victims[n++] = g_fobj_pool[--g_fobj_pool_n];
        freed += sizeof(fobj_t);
    }
    pthread_mutex_unlock(&g_fobj_pool_mu);
    for (int i = 0; i < n; i++) free(victims[i]);
    if (freed)
        w64_log("[wave4] fileobj pool memshed shed structs=%d freed=%lu bytes", n, freed);
    return freed;
}

static int wild(const char *p, const char *s)
{
    if (!strcmp(p, "*.*")) return 1;
    for (; *p; p++, s++) {
        if (*p == '*') { for (; *s; s++) if (wild(p + 1, s)) return 1; return wild(p + 1, s); }
        if (!*s) return 0;
        if (*p != '?' && ((*p | 32) != (*s | 32))) return 0;
    }
    return !*s;
}
static int find_fill(findobj_t *f, uint8_t *b)
{
    if (f->merged) {            /* game+overlay merged listing */
        while (f->merged_i < f->merged_n) {
            hp_dir_entry_t *e = &f->merged[f->merged_i++];
            if (!wild(f->pat, e->name) || !e->has_stat) continue;
            memset(b, 0, 592);
            fill_attr_from_stat(&e->st, e->name, b);
            utf8_to_w16(e->name, (uint16_t *)(b + 44), 260);
            return 1;
        }
        return 0;
    }
    if (f->snap) {              /* wave13: cached listing snapshot, no readdir/stat */
        while (f->snap_i < f->snap_n) {
            hp_w13_dirent_t *e = &f->snap[f->snap_i++];
            if (!wild(f->pat, e->name) || !e->has_stat) continue;
            memset(b, 0, 592);
            fill_attr_from_stat(&e->st, e->name, b);
            utf8_to_w16(e->name, (uint16_t *)(b + 44), 260);
            return 1;
        }
        return 0;
    }
    struct dirent *de;
    while ((de = readdir(f->d))) {
        if (!wild(f->pat, de->d_name)) continue;
        char full[2048];
        snprintf(full, sizeof full, "%s/%s", f->dir, de->d_name);
        memset(b, 0, 592);
        uint8_t ad[36];
        if (!fill_attr_data(full, ad)) continue;
        memcpy(b, ad, 36);
        uint16_t *wn = (uint16_t *)(b + 44);
        utf8_to_w16(de->d_name, wn, 260);
        return 1;
    }
    return 0;
}
static uint64_t find_first(const char *win, uint8_t *data)
{
    char p[1024];
    w64_host_path(win, p, sizeof p);
    findobj_t *f = findobj_new(); if (!f) { w64_set_last_error(8); return INVALID_HANDLE; }
    char *sl = strrchr(p, '/');
    if (sl) { *sl = 0; snprintf(f->dir, sizeof f->dir, "%s", p[0] ? p : "/"); snprintf(f->pat, sizeof f->pat, "%s", sl + 1); }
    else { snprintf(f->dir, sizeof f->dir, "."); snprintf(f->pat, sizeof f->pat, "%s", p); }
    /* the pattern component went through the case resolver too; take it from the original */
    const char *ow = win + strlen(win);
    while (ow > win && ow[-1] != '\\' && ow[-1] != '/') ow--;
    snprintf(f->pat, sizeof f->pat, "%s", ow);
    /* Game-tree dirs list game+overlay merged so overlay-only mod
     * .pak files are visible to the guest patch scan. Only when a
     * side actually opened; otherwise the old paths below decide
     * the error exactly as before. */
    {
        int any_side = 0;
        f->merged = merged_dir_snapshot(f->dir, &f->merged_n, &any_side);
        if (f->merged && any_side) {
            if (!find_fill(f, data)) { findobj_recycle(f); w64_set_last_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; }
            return w64_handle_new(H_FIND, f);
        }
        free(f->merged); f->merged = NULL; f->merged_n = f->merged_i = 0;
    }
    f->snap = hp_w13_list_snapshot(f->dir, &f->snap_n);   /* NULL -> streaming fallback */
    if (f->snap) {
        if (!find_fill(f, data)) { findobj_recycle(f); w64_set_last_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; }
        return w64_handle_new(H_FIND, f);
    }
    f->d = opendir(f->dir);
    if (!f->d) { findobj_recycle(f); w64_set_last_error(ERROR_PATH_NOT_FOUND); return INVALID_HANDLE; }
    if (!find_fill(f, data)) { closedir(f->d); f->d = NULL; findobj_recycle(f); w64_set_last_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; }
    return w64_handle_new(H_FIND, f);
}
static void FindFirstFileExW_(CPU *c) { hp_scratch_t t; char *u = hp_scratch_w16(AW(0), -1, &t); uint64_t h = u ? find_first(u, AP(2)) : INVALID_HANDLE; hp_scratch_release(&t); RET(h); }
static void FindFirstFileW_(CPU *c) { hp_scratch_t t; char *u = hp_scratch_w16(AW(0), -1, &t); uint64_t h = u ? find_first(u, AP(1)) : INVALID_HANDLE; hp_scratch_release(&t); RET(h); }
static void FindNextFileW_(CPU *c)
{
    findobj_t *f = w64_handle_get(A(0), H_FIND);
    if (!f) RET(0);
    if (!find_fill(f, AP(1))) { w64_set_last_error(ERROR_NO_MORE_FILES); RET(0); }
    RET(1);
}
static void FindClose_(CPU *c)
{
    findobj_t *f = w64_handle_get(A(0), H_FIND);
    if (f) { if (f->d) closedir(f->d); f->d = NULL; w64_handle_close(A(0)); findobj_recycle(f); }
    RET(1);
}

/* ------------------------------------------------------------------ ntdll directory listing */
/* NtQueryDirectoryFile(handle, event, apc, apcctx, IO_STATUS_BLOCK*, buf, len, class, single,
 * UNICODE_STRING* mask, restart): .NET's FileSystemEnumerator lists directories with it
 * (FileFullDirectoryInformation). Entries 8-byte aligned, linked by NextEntryOffset. */
static int wild_match(const char *p, const char *s)
{
    for (; *p; p++, s++) {
        if (*p == '*') { for (p++; ; s++) { if (wild_match(p, s)) return 1; if (!*s) return 0; } }
        if (!*s) return 0;
        if (*p != '?' && tolower((unsigned char)*p) != tolower((unsigned char)*s)) return 0;
    }
    return !*s;
}
static void NtQueryDirectoryFile_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    uint64_t iosb = A(4), buf = A(5);
    uint32_t len = AU(6), cls = AU(7);
    int single = (uint8_t)A(8), restart = (uint8_t)A(10);
    uint64_t umask = A(9);
    if (!o || !o->is_dir) RET(0xC0000008u);                         /* STATUS_INVALID_HANDLE */
    uint32_t name_off;
    switch (cls) {
    case 1: name_off = 64; break;                                   /* FileDirectoryInformation */
    case 2: name_off = 68; break;                                   /* FileFullDirectoryInformation */
    case 3: name_off = 94; break;                                   /* FileBothDirectoryInformation */
    case 12: name_off = 12; break;                                  /* FileNamesInformation */
    case 37: name_off = 104; break;                                 /* FileIdBothDirectoryInformation */
    case 38: name_off = 80; break;                                  /* FileIdFullDirectoryInformation */
    default: w64_log("[ntdll] NtQueryDirectoryFile class %u not supported", cls); RET(0xC0000003u);
    }
    char mask[512] = "";
    if (umask && rd64(umask + 8)) {
        hp_scratch_t tok;
        char *m = hp_scratch_w16((const uint16_t *)(uintptr_t)rd64(umask + 8), rd16(umask) / 2, &tok);
        snprintf(mask, sizeof mask, "%s", m ? m : ""); hp_scratch_release(&tok);
    }
    /* Cheats & Mods: a game-tree directory enumerates game+overlay
     * merged (same snapshot as FindFirstFile), so overlay-only mod
     * .pak files are visible here too. o->path may be either side
     * (name translation prefers an existing overlay dir); the
     * counterpart logic sorts out which is base and which overlay.
     * No counterpart (outside C:\Game) keeps the streaming path. */
    int first = !o->dirp && !o->nt_snap;
    if (restart) {
        free(o->nt_snap); o->nt_snap = NULL; o->nt_n = o->nt_i = 0;
        if (o->dirp) { closedir(o->dirp); o->dirp = NULL; }
    }
    if (!o->nt_snap && !o->dirp) {
        int any_side = 0;
        o->nt_snap = merged_dir_snapshot(o->path, &o->nt_n, &any_side);
        o->nt_i = 0;
        if (o->nt_snap && !any_side) {
            free(o->nt_snap); o->nt_snap = NULL; o->nt_n = 0;
        }
    }
    uint32_t off = 0, prev = (uint32_t)-1, n = 0;
    if (o->nt_snap) {
        while (o->nt_i < o->nt_n) {
            hp_dir_entry_t *de = &o->nt_snap[o->nt_i];
            if (mask[0] && strcmp(mask, "*") && !wild_match(mask, de->name)) {
                o->nt_i++;
                continue;
            }
            uint16_t wname[520];
            utf8_to_w16(de->name, wname, 520);
            uint32_t nl = (uint32_t)w16len(wname) * 2;
            uint32_t need = (name_off + nl + 7) & ~7u;
            if (off + name_off + nl > len) break; /* not consumed */
            struct stat st;
            if (de->has_stat) st = de->st; else memset(&st, 0, sizeof st);
            uint64_t e = buf + off;
            memset((void *)(uintptr_t)e, 0, name_off);
            if (cls == 12) { wr32(e + 8, nl); }
            else {
                uint64_t ct = ft_from_ts(st.st_ctim), at = ft_from_ts(st.st_atim), mt = ft_from_ts(st.st_mtim);
                wr64(e + 8, mt); wr64(e + 16, at); wr64(e + 24, mt); wr64(e + 32, ct);
                uint64_t size = S_ISDIR(st.st_mode) ? 0 : (uint64_t)st.st_size;
                wr64(e + 40, size); wr64(e + 48, (size + 4095) & ~4095ull);
                wr32(e + 56, attrs_of(&st, de->name)); wr32(e + 60, nl);
                if (cls == 37 || cls == 38) wr64(e + (cls == 38 ? 72 : 96), (uint64_t)st.st_ino);
            }
            memcpy((void *)(uintptr_t)(e + name_off), wname, nl);
            if (prev != (uint32_t)-1) wr32(buf + prev, off - prev);
            prev = off; off += need; n++;
            o->nt_i++;
            if (single) break;
        }
    } else {
        if (!o->dirp) o->dirp = opendir(o->path);
        if (!o->dirp) RET(0xC0000034u);                             /* STATUS_OBJECT_NAME_NOT_FOUND */
        for (;;) {
            long pos = telldir(o->dirp);
            struct dirent *de = readdir(o->dirp);
            if (!de) break;
            if (mask[0] && strcmp(mask, "*") && !wild_match(mask, de->d_name)) continue;
            uint16_t wname[520];
            utf8_to_w16(de->d_name, wname, 520);
            uint32_t nl = (uint32_t)w16len(wname) * 2;
            uint32_t need = (name_off + nl + 7) & ~7u;
            if (off + name_off + nl > len) { seekdir(o->dirp, pos); break; }
            char full[2048];
            snprintf(full, sizeof full, "%s/%s", o->path, de->d_name);
            struct stat st;
            if (hp_w13_stat(full, &st)) memset(&st, 0, sizeof st);
            uint64_t e = buf + off;
            memset((void *)(uintptr_t)e, 0, name_off);
            if (cls == 12) { wr32(e + 8, nl); }
            else {
                uint64_t ct = ft_from_ts(st.st_ctim), at = ft_from_ts(st.st_atim), mt = ft_from_ts(st.st_mtim);
                wr64(e + 8, mt); wr64(e + 16, at); wr64(e + 24, mt); wr64(e + 32, ct);
                uint64_t size = S_ISDIR(st.st_mode) ? 0 : (uint64_t)st.st_size;
                wr64(e + 40, size); wr64(e + 48, (size + 4095) & ~4095ull);
                wr32(e + 56, attrs_of(&st, de->d_name)); wr32(e + 60, nl);
                if (cls == 37 || cls == 38) wr64(e + (cls == 38 ? 72 : 96), (uint64_t)st.st_ino);
            }
            memcpy((void *)(uintptr_t)(e + name_off), wname, nl);
            if (prev != (uint32_t)-1) wr32(buf + prev, off - prev);
            prev = off; off += need; n++;
            if (single) break;
        }
    }
    uint32_t status = 0;
    if (!n) status = (first && !mask[0]) ? 0xC000000Fu /* NO_SUCH_FILE */ : 0x80000006u /* NO_MORE_FILES */;
    if (!n && off == 0 && len < name_off + 2) status = 0x80000005u;            /* BUFFER_OVERFLOW */
    if (iosb) { wr64(iosb, status); wr64(iosb + 8, prev == (uint32_t)-1 ? 0 : off); }
    RET(status);
}
/* NtCreateFile(PHANDLE, access, OBJECT_ATTRIBUTES*, IO_STATUS_BLOCK*, allocsize, attrs, share,
 * disposition, options, ea, ealen): .NET opens directories for enumeration with it. NT path
 * "\??\C:\..." (optionally relative to OBJECT_ATTRIBUTES.RootDirectory). */
static void NtCreateFile_(CPU *c)
{
    uint64_t oa = A(2), iosb = A(3);
    uint32_t access = AU(1), disp = (uint32_t)w64_arg(c, 7), opts = (uint32_t)w64_arg(c, 8);
    uint64_t us = rd64(oa + 16), root = rd64(oa + 8);
    if (!us) RET(0xC000000Du);                                       /* STATUS_INVALID_PARAMETER */
    hp_scratch_t tok;
    char *u = hp_scratch_w16((const uint16_t *)(uintptr_t)rd64(us + 8), rd16(us) / 2, &tok);
    if (!u) RET(0xC0000017u);                                       /* STATUS_NO_MEMORY */
    char *win = u;
    if (!strncmp(win, "\\??\\", 4) || !strncmp(win, "\\\\?\\", 4)) win += 4;
    char p[1024];
    fobj_t *r = root ? fobj(root) : NULL;
    if (r) snprintf(p, sizeof p, "%s/%s", r->path, win);
    else w64_host_path(win, p, sizeof p);
    for (char *q = p; *q; q++) if (*q == '\\') *q = '/';
    static const uint32_t w32disp[] = { 2, 3, 1, 4, 5, 2 };    /* SUPERSEDE..OVERWRITE_IF -> Win32 */
    uint32_t flags = (opts & 0x1) ? 0x02000000 : 0;               /* FILE_DIRECTORY_FILE: open dirs */
    uint64_t h = open_file(p, access, disp <= 5 ? w32disp[disp] : 3, flags);
    uint32_t st = 0;
    if (h == INVALID_HANDLE) {
        uint32_t e = w64_get_last_error();
        st = e == 2 ? 0xC0000034u : e == 3 ? 0xC000003Au : e == 5 ? 0xC0000022u : e == 80 ? 0xC0000035u : 0xC0000001u;
    } else if ((opts & 0x1) && !fobj(h)->is_dir) {                /* wanted a directory */
        fobj_t *o = fobj(h); close(o->fd); fobj_recycle(o); w64_handle_close(h); h = 0; st = 0xC0000103u;  /* NOT_A_DIRECTORY */
    }
    if (st == 0) wr64(A(0), h);
    if (iosb) { wr64(iosb, st); wr64(iosb + 8, st ? 0 : 1 /* FILE_OPENED */); }
    if (w64_trace || st) w64_log("[ntdll] NtCreateFile %s (%s) -> %#x", u, p, st);
    hp_scratch_release(&tok);
    RET(st);
}
static void NtClose_(CPU *c)
{
    uint64_t h = A(0);
    fobj_t *o = w64_handle_get(h, H_FILE);
    if (o) {
        /* Known dev/ino: correct even if renamed/deleted while open. */
        if (o->writable && !o->std) invalidate_handle_caches(o, "NtClose-write");
        if (o->dirp) closedir(o->dirp);
        close(o->fd); fobj_recycle(o); w64_handle_close(h); RET(0);
    }
    if (w64_handle_type(h) != H_FREE) w64_handle_close(h);
    RET(0);
}
static void RtlNtStatusToDosError_(CPU *c)
{
    uint32_t s = AU(0);
    switch (s) {
    case 0: RET(0);
    case 0x80000006u: RET(18);              /* ERROR_NO_MORE_FILES */
    case 0xC000000Fu: case 0xC0000034u: RET(2);
    case 0xC000003Au: RET(3);
    case 0xC0000022u: RET(5);
    case 0xC0000008u: RET(6);
    case 0x80000005u: RET(234);
    }
    RET(317);                               /* ERROR_MR_MID_NOT_FOUND */
}

/* ------------------------------------------------------------------ CloseHandle */
int w64_close_waitable(uint64_t h);
static void CloseHandle_(CPU *c)
{
    uint64_t h = A(0);
    fobj_t *o = w64_handle_get(h, H_FILE);
    if (o) {
        if (o->writable && !o->std) invalidate_handle_caches(o, "CloseHandle-write");
        if (o->dirp) closedir(o->dirp);
        close(o->fd); fobj_recycle(o); w64_handle_close(h); RET(1);
    }
    mapobj_t *m = w64_handle_get(h, H_MAPPING);
    if (m) { free(m); w64_handle_close(h); RET(1); }
    if (w64_close_waitable(h)) RET(1);
    if (w64_handle_type(h) != H_FREE) { w64_handle_close(h); RET(1); }
    RET(1);
}

/* ------------------------------------------------------------------ paths & dirs */
static uint16_t g_cwd_w[260];
static int put_w(uint64_t buf, uint32_t cap, const char *s)
{
    int need = utf8_to_w16(s, NULL, 0);
    if ((uint32_t)need > cap) return need;
    utf8_to_w16(s, (uint16_t *)(uintptr_t)buf, (int)cap);
    return need - 1;
}
static int put_a(uint64_t buf, uint32_t cap, const char *s)
{
    size_t n = strlen(s);
    if (n + 1 > cap) return (int)n + 1;
    memcpy((void *)(uintptr_t)buf, s, n + 1);
    return (int)n;
}
static void GetCurrentDirectoryW_(CPU *c)
{
    (void)g_cwd_w;
    char cur[1024];
    pthread_mutex_lock(&g_cwd_mu);
    snprintf(cur, sizeof cur, "%s", g_cwd);
    pthread_mutex_unlock(&g_cwd_mu);
    RET(put_w(A(1), AU(0), cur));
}
static void GetCurrentDirectoryA_(CPU *c)
{
    char cur[1024];
    pthread_mutex_lock(&g_cwd_mu);
    snprintf(cur, sizeof cur, "%s", g_cwd);
    pthread_mutex_unlock(&g_cwd_mu);
    RET(put_a(A(1), AU(0), cur));
}
static int set_cwd_utf8(const char *in)
{
    if (!in || !*in) return 0;
    char norm[1024];
    full_path(in, norm, sizeof norm);
    size_t l = strlen(norm);
    while (l > 3 && (norm[l - 1] == '\\' || norm[l - 1] == '/')) norm[--l] = 0;
    pthread_mutex_lock(&g_cwd_mu);
    snprintf(g_cwd, sizeof g_cwd, "%s", norm);
    pthread_mutex_unlock(&g_cwd_mu);
    return 1;
}
static void SetCurrentDirectoryW_(CPU *c)
{
    hp_scratch_t tok;
    char *u = hp_scratch_w16(AW(0), -1, &tok);
    int ok = u ? set_cwd_utf8(u) : 0;
    hp_scratch_release(&tok);
    RET(ok);
}
static void SetCurrentDirectoryA_(CPU *c) { RET(set_cwd_utf8(AS(0))); }
static void GetTempPathW_(CPU *c) { RET(put_w(A(1), AU(0), "C:\\Temp\\")); }
static void GetTempPathA_(CPU *c) { RET(put_a(A(1), AU(0), "C:\\Temp\\")); }

static void full_path(const char *in, char *out, size_t cap)
{
    char t[1024];
    if (in[0] && in[1] == ':') snprintf(t, sizeof t, "%s", in);
    else if (in[0] == '\\' || in[0] == '/') {
        if (in[0] == '/' && in[1] != '/') snprintf(t, sizeof t, "%s", in);     /* host absolute */
        else snprintf(t, sizeof t, "C:%s", in);
    } else {
        pthread_mutex_lock(&g_cwd_mu);
        snprintf(t, sizeof t, "%s\\%s", g_cwd, in);
        pthread_mutex_unlock(&g_cwd_mu);
    }
    /* normalise separators (keep host paths with '/') and resolve . and .. */
    int host = t[0] == '/';
    char *parts[256]; int np = 0;
    char buf[1024]; snprintf(buf, sizeof buf, "%s", host ? t + 1 : t + 3);
    char *save = NULL;
    for (char *s = strtok_r(buf, "\\/", &save); s; s = strtok_r(NULL, "\\/", &save)) {
        if (!strcmp(s, ".")) continue;
        if (!strcmp(s, "..")) { if (np) np--; continue; }
        if (np < 256) parts[np++] = s;
    }
    size_t o = 0;
    if (host) o += (size_t)snprintf(out + o, cap - o, "/");
    else o += (size_t)snprintf(out + o, cap - o, "%c:\\", t[0]);
    for (int i = 0; i < np && o < cap; i++) o += (size_t)snprintf(out + o, cap - o, "%s%s", parts[i], i + 1 < np ? (host ? "/" : "\\") : "");
    size_t l = strlen(in);
    if (l && (in[l - 1] == '\\' || in[l - 1] == '/') && o + 1 < cap && np) { out[o++] = host ? '/' : '\\'; out[o] = 0; }
}
static void GetFullPathNameW_(CPU *c)
{
    hp_scratch_t tok;
    char *u = hp_scratch_w16(AW(0), -1, &tok);
    char o[1024];
    full_path(u ? u : "", o, sizeof o);
    hp_scratch_release(&tok);
    int r = put_w(A(2), AU(1), o);
    if (A(3) && r < (int)AU(1)) {
        uint16_t *w = (uint16_t *)AP(2);
        int last = -1;
        for (int i = 0; w[i]; i++) if (w[i] == '\\' || w[i] == '/') last = i;
        wr64(A(3), w[last + 1] ? A(2) + 2 * (uint64_t)(last + 1) : 0);
    }
    RET(r);
}
static void GetFullPathNameA_(CPU *c)
{
    char o[1024];
    full_path(AS(0), o, sizeof o);
    int r = put_a(A(2), AU(1), o);
    if (A(3) && r < (int)AU(1)) {
        const char *s = AS(2), *l = strrchr(s, '\\');
        wr64(A(3), l && l[1] ? (uint64_t)(uintptr_t)(l + 1) : 0);
    }
    RET(r);
}
static void GetDiskFreeSpaceW_(CPU *c)
{
    if (A(1)) wr32(A(1), 8);
    if (A(2)) wr32(A(2), 512);
    if (A(3)) wr32(A(3), 0x01000000);
    if (A(4)) wr32(A(4), 0x02000000);
    RET(1);
}
static void GetLogicalDrives_(CPU *c) { RET(1u << 2); }

/* ------------------------------------------------------------------ console / std handles */
static void GetStdHandle_(CPU *c)
{
    int32_t n = AI(0);
    RET(n == -10 ? STD_IN : n == -11 ? STD_OUT : n == -12 ? STD_ERR : INVALID_HANDLE);
}
static void SetStdHandle_(CPU *c) { RET(1); }
static void GetConsoleMode_(CPU *c) { RET(0); }
static void GetConsoleOutputCP_(CPU *c) { RET(65001); }
static void AttachConsole_(CPU *c) { RET(0); }
static void SetConsoleCtrlHandler_(CPU *c) { RET(1); }
static void WriteConsoleW_(CPU *c)
{
    hp_scratch_t tok;
    char *u = hp_scratch_w16(AW(1), (int)AU(2), &tok);
    if (u) w64_log("[guest] %s", u);
    hp_scratch_release(&tok);
    if (A(3)) wr32(A(3), AU(2));
    RET(1);
}
static void ReadConsoleW_(CPU *c) { if (A(3)) wr32(A(3), 0); RET(0); }
static void LockFile_(CPU *c) { RET(1); }
static void UnlockFile_(CPU *c) { RET(1); }
static void LockFileEx_(CPU *c) { RET(1); }
static void UnlockFileEx_(CPU *c) { RET(1); }
static void AreFileApisANSI_(CPU *c) { RET(1); }
static void DeviceIoControl_(CPU *c) { w64_set_last_error(1); RET(0); }
static void GetOverlappedResult_(CPU *c) { if (A(2)) wr32(A(2), (uint32_t)rd64(A(1) + 8)); RET(1); }
static void CancelIo_(CPU *c) { RET(1); }

/* CopyFileW(src, dst, failIfExists) -> CopyFileExW semantics */
static void CopyFileW_(CPU *c)
{
    char a[1024], b[1024];
    host_path_w(AW(0), a, sizeof a);
    host_path_w(AW(1), b, sizeof b);
    int in = open(a, O_RDONLY);
    if (in < 0) { w64_set_last_error(errno_to_win(errno)); RET(0); }
    if (AU(2) && access(b, F_OK) == 0) { close(in); w64_set_last_error(ERROR_FILE_EXISTS); RET(0); }
    uint64_t odev = 0, oino = 0;
    int have_old = hp_io_cache_capture_id(b, &odev, &oino);
    int pak_b = hp_pakcache_is_pak_path(b);
    invalidate_known_caches(b, odev, oino, have_old, pak_b, "CopyFile-dest");
    int out = open(b, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) { close(in); w64_set_last_error(errno_to_win(errno)); RET(0); }
    struct stat ost; uint64_t ndev = 0, nino = 0; int have_new = 0;
    if (fstat(out, &ost) == 0) {
        ndev = (uint64_t)ost.st_dev; nino = (uint64_t)ost.st_ino;
        have_new = 1;
    }
    invalidate_known_caches(b, ndev, nino, have_new, pak_b,
                            "CopyFile-dest-trunc");
    char buf[65536]; ssize_t n;
    while ((n = read(in, buf, sizeof buf)) > 0) if (write(out, buf, (size_t)n) != n) break;
    close(in); close(out);
    invalidate_known_caches(b, ndev, nino, have_new, pak_b, "CopyFile-done");
    invalidate_known_caches(b, odev, oino, have_old, pak_b,
                            "CopyFile-dest-done");
    hp_w13_invalidate_path(b);
    RET(1);
}
/* ReplaceFileW(replaced, replacement, backup, flags, ...): rename replacement over replaced */
static void ReplaceFileW_(CPU *c)
{
    char a[1024], b[1024];
    host_path_w(AW(0), a, sizeof a);
    host_path_w(AW(1), b, sizeof b);
    uint64_t adev = 0, aino = 0, bdev = 0, bino = 0;
    int have_a = hp_io_cache_capture_id(a, &adev, &aino);
    int have_b = hp_io_cache_capture_id(b, &bdev, &bino);
    int pak_a = hp_pakcache_is_pak_path(a), pak_b = hp_pakcache_is_pak_path(b);
    invalidate_known_caches(a, adev, aino, have_a, pak_a, "ReplaceFileW");
    invalidate_known_caches(b, bdev, bino, have_b, pak_b,
                            "ReplaceFileW-src");
    if (A(2)) { char k[1024]; host_path_w(AW(2), k, sizeof k); rename(a, k); }
    if (rename(b, a)) { w64_set_last_error(errno_to_win(errno)); RET(0); }
    invalidate_known_caches(a, bdev, bino, have_b, pak_a || pak_b,
                            "ReplaceFileW-done");
    invalidate_known_caches(a, adev, aino, have_a, pak_a,
                            "ReplaceFileW-old-done");
    if (A(2)) { char k[1024]; host_path_w(AW(2), k, sizeof k); rename(a, k); hp_w13_invalidate_path(k); }
    hp_w13_invalidate_path(a);
    hp_w13_invalidate_path(b);
    RET(1);
}
static void SetFileAttributesW_(CPU *c) { RET(1); }
static void SetFileTime_(CPU *c) { RET(1); }
/* BY_HANDLE_FILE_INFORMATION: attrs 0, ctime 4, atime 12, mtime 20, serial 28, sizeHi 32, sizeLo 36, links 40, idxHi 44, idxLo 48 */
static void GetFileInformationByHandle_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    struct stat st;
    if (!o || fstat(o->fd, &st)) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    uint8_t *b = AP(1);
    memset(b, 0, 52);
    uint32_t a = attrs_of(&st, o->path); memcpy(b, &a, 4);
    uint64_t t = ft_from_ts(st.st_ctim); memcpy(b + 4, &t, 8);
    t = ft_from_ts(st.st_atim); memcpy(b + 12, &t, 8);
    t = ft_from_ts(st.st_mtim); memcpy(b + 20, &t, 8);
    uint32_t v = (uint32_t)st.st_dev; memcpy(b + 28, &v, 4);
    v = (uint32_t)((uint64_t)st.st_size >> 32); memcpy(b + 32, &v, 4);
    v = (uint32_t)st.st_size; memcpy(b + 36, &v, 4);
    v = (uint32_t)st.st_nlink; memcpy(b + 40, &v, 4);
    v = (uint32_t)((uint64_t)st.st_ino >> 32); memcpy(b + 44, &v, 4);
    v = (uint32_t)st.st_ino; memcpy(b + 48, &v, 4);
    RET(1);
}
/* GetTempFileNameW(dir, prefix, unique, out): <dir>\<pre><hex>.tmp, created empty when unique == 0 */
static void GetTempFileNameW_(CPU *c)
{
    hp_scratch_t td, tp;
    char *d = hp_scratch_w16(AW(0), -1, &td);
    char *p = A(1) ? hp_scratch_w16(AW(1), -1, &tp) : hp_scratch_dup("tmp", &tp);
    if (!d || !p) { hp_scratch_release(&td); hp_scratch_release(&tp); RET(0); }
    static unsigned ctr;
    unsigned u = AU(2) ? AU(2) : ((unsigned)getpid() * 31u + ++ctr) & 0xFFFF;
    char win[1200];
    snprintf(win, sizeof win, "%s%s%.3s%X.tmp", d, (*d && d[strlen(d) - 1] == '\\') ? "" : "\\", p, u);
    if (!AU(2)) { char hp[1200]; w64_host_path(win, hp, sizeof hp); int fd = open(hp, O_WRONLY | O_CREAT, 0666); if (fd >= 0) { close(fd); hp_w13_invalidate_path(hp); } }
    utf8_to_w16(win, (uint16_t *)AP(3), 260);
    hp_scratch_release(&td); hp_scratch_release(&tp);
    RET(u);
}
static const w64_export_t k32_file_exports[] = {
    { "KERNEL32.dll", "CopyFileW", CopyFileW_ },
    { "KERNEL32.dll", "ReplaceFileW", ReplaceFileW_ },
    { "KERNEL32.dll", "SetFileAttributesW", SetFileAttributesW_ },
    { "KERNEL32.dll", "SetFileTime", SetFileTime_ },
    { "KERNEL32.dll", "GetFileInformationByHandle", GetFileInformationByHandle_ },
    { "KERNEL32.dll", "GetTempFileNameW", GetTempFileNameW_ },
    { "KERNEL32.dll", "CreateFileW", CreateFileW_ },
    { "KERNEL32.dll", "CreateFileA", CreateFileA_ },
    { "KERNEL32.dll", "ReadFile", ReadFile_ },
    { "KERNEL32.dll", "WriteFile", WriteFile_ },
    { "KERNEL32.dll", "SetFilePointer", SetFilePointer_ },
    { "KERNEL32.dll", "SetFilePointerEx", SetFilePointerEx_ },
    { "KERNEL32.dll", "GetFileSize", GetFileSize_ },
    { "KERNEL32.dll", "GetFileSizeEx", GetFileSizeEx_ },
    { "KERNEL32.dll", "GetFileType", GetFileType_ },
    { "KERNEL32.dll", "SetEndOfFile", SetEndOfFile_ },
    { "KERNEL32.dll", "FlushFileBuffers", FlushFileBuffers_ },
    { "KERNEL32.dll", "GetFileTime", GetFileTime_ },
    { "KERNEL32.dll", "GetFileInformationByHandleEx", GetFileInformationByHandleEx_ },
    { "KERNEL32.dll", "SetFileInformationByHandle", SetFileInformationByHandle_ },
    { "KERNEL32.dll", "CreateFileMappingW", CreateFileMappingW_ },
    { "KERNEL32.dll", "MapViewOfFile", MapViewOfFile_ },
    { "KERNEL32.dll", "UnmapViewOfFile", UnmapViewOfFile_ },
    { "KERNEL32.dll", "FlushViewOfFile", FlushViewOfFile_ },
    { "KERNEL32.dll", "GetFileAttributesW", GetFileAttributesW_ },
    { "KERNEL32.dll", "GetFileAttributesA", GetFileAttributesA_ },
    { "KERNEL32.dll", "GetFileAttributesExW", GetFileAttributesExW_ },
    { "KERNEL32.dll", "CreateDirectoryW", CreateDirectoryW_ },
    { "KERNEL32.dll", "RemoveDirectoryW", RemoveDirectoryW_ },
    { "KERNEL32.dll", "DeleteFileW", DeleteFileW_ },
    { "KERNEL32.dll", "DeleteFileA", DeleteFileA_ },
    { "KERNEL32.dll", "MoveFileExW", MoveFileExW_ },
    { "KERNEL32.dll", "CopyFileExW", CopyFileExW_ },
    { "KERNEL32.dll", "FindFirstFileExW", FindFirstFileExW_ },
    { "KERNEL32.dll", "FindFirstFileW", FindFirstFileW_ },
    { "KERNEL32.dll", "FindNextFileW", FindNextFileW_ },
    { "KERNEL32.dll", "FindClose", FindClose_ },
    { "KERNEL32.dll", "CloseHandle", CloseHandle_ },
    { "KERNEL32.dll", "GetCurrentDirectoryW", GetCurrentDirectoryW_ },
    { "KERNEL32.dll", "GetCurrentDirectoryA", GetCurrentDirectoryA_ },
    { "KERNEL32.dll", "SetCurrentDirectoryW", SetCurrentDirectoryW_ },
    { "KERNEL32.dll", "SetCurrentDirectoryA", SetCurrentDirectoryA_ },
    { "KERNEL32.dll", "GetTempPathW", GetTempPathW_ },
    { "KERNEL32.dll", "GetTempPathA", GetTempPathA_ },
    { "KERNEL32.dll", "GetFullPathNameW", GetFullPathNameW_ },
    { "KERNEL32.dll", "GetFullPathNameA", GetFullPathNameA_ },
    { "KERNEL32.dll", "GetDiskFreeSpaceW", GetDiskFreeSpaceW_ },
    { "KERNEL32.dll", "GetDiskFreeSpaceA", GetDiskFreeSpaceW_ },
    { "KERNEL32.dll", "GetLogicalDrives", GetLogicalDrives_ },
    { "KERNEL32.dll", "GetStdHandle", GetStdHandle_ },
    { "KERNEL32.dll", "SetStdHandle", SetStdHandle_ },
    { "KERNEL32.dll", "GetConsoleMode", GetConsoleMode_ },
    { "KERNEL32.dll", "GetConsoleOutputCP", GetConsoleOutputCP_ },
    { "KERNEL32.dll", "AttachConsole", AttachConsole_ },
    { "KERNEL32.dll", "SetConsoleCtrlHandler", SetConsoleCtrlHandler_ },
    { "KERNEL32.dll", "WriteConsoleW", WriteConsoleW_ },
    { "KERNEL32.dll", "ReadConsoleW", ReadConsoleW_ },
    { "KERNEL32.dll", "LockFile", LockFile_ },
    { "KERNEL32.dll", "UnlockFile", UnlockFile_ },
    { "KERNEL32.dll", "LockFileEx", LockFileEx_ },
    { "KERNEL32.dll", "UnlockFileEx", UnlockFileEx_ },
    { "KERNEL32.dll", "AreFileApisANSI", AreFileApisANSI_ },
    { "KERNEL32.dll", "DeviceIoControl", DeviceIoControl_ },
    { "KERNEL32.dll", "GetOverlappedResult", GetOverlappedResult_ },
    { "KERNEL32.dll", "CancelIo", CancelIo_ },
    { "ntdll.dll", "NtQueryDirectoryFile", NtQueryDirectoryFile_ },
    { "ntdll.dll", "NtCreateFile", NtCreateFile_ }, { "ntdll.dll", "NtClose", NtClose_ }, { "ntdll.dll", "RtlNtStatusToDosError", RtlNtStatusToDosError_ },
    { 0 }
};

static void hp_w13_log_adapter(const char *s) { w64_log("%s", s); }
__attribute__((constructor)) static void k32_file_init(void)
{
    hp_w13_cache_set_logger(hp_w13_log_adapter);
    w64_register(k32_file_exports);
}
