/*
 * prefetch.c - async posix_fadvise(WILLNEED) warm-up (night-sprint A1).
 *
 * Why: on the target phone the game dir and user dir live on FUSE/emulated
 * storage, and the boot path reads the JIT cache (~176 MiB), DXVK state /
 * pipeline caches, pak table-of-contents and the save in sequence while
 * the Vulkan driver + DXVK backend load leaves storage mostly idle.
 * Issuing WILLNEED hints for those files from a detached low-priority
 * thread at SDL_main entry overlaps kernel readahead with driver load.
 * The JIT cache loader already fadvise()s its own fd at open time
 * (jit/src/cache.rs); this only moves the hint earlier and extends it to
 * the other boot files.
 *
 * Safety bounds (this is a hint, never a requirement):
 *  - Detached thread, nice +10, caller never waits; one-shot.
 *  - Byte budgets per category (see prefetch.h), conservative since
 *    0.5.14-exp: caches share HP_PREFETCH_MAX_MB (default 448 MiB --
 *    the ~382 MiB JIT cache plus DXVK/Mesa headroom, largest file first
 *    so the active cache wins), pak files get head-only hints
 *    (HP_PREFETCH_PAK_MB total, default 32 MiB, half per file) because
 *    the 96 MiB pak readahead competed with the JIT cache load on FUSE
 *    storage, saves get 32 MiB newest-first. Per-category file caps
 *    keep the hint thread from opening hundreds of tiny cache files
 *    (0.5.13-exp log: dxvk_cache files=512, the collect cap).
 *  - Hints in adaptive chunks (wave10 item 6, HP_BATCH_ADAPT=0
 *    restores fixed 16 MiB; 1-32 MiB by latency/frame pressure).
 *  - If the filesystem rejects
 *    fadvise (EINVAL/ENOSYS, possible on FUSE), that category stops and
 *    the errno is logged instead of hammering every file.
 *  - Read-only opens (O_RDONLY); .tmp files and non-regular files are
 *    skipped. Nothing here touches resolution, swapchain, the game
 *    executable or any protection path.
 *  - Kill-switch HP_PREFETCH=0.
 *
 * Proof is the [prefetch] log lines on device: files/bytes advised,
 * failures + first errno, elapsed ms per category. Whether FUSE honours
 * WILLNEED and whether boot actually gets faster is unproven until that
 * log exists; no FPS claim is made here.
 */
#define _GNU_SOURCE
#include "prefetch.h"
#include "aux_gate.h"
#include "hp_wave8.h" /* wave8 item 6: burst pacing decision */
#include "hp_wave10.h" /* wave10 item 6: adaptive chunk sizing */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Provided by runtime/src/k32_file.c and runtime/src/core.c. Declared
 * here instead of including w64.h so this file stays self-contained and
 * host-syntax-checkable on its own. */
extern char w64_gamedir[1024];
extern char w64_userdir[1024];
void w64_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void w64_thread_affinity_pref(int big_pref, const char *role);
void hp_spike_set_prefetch(int active); /* runtime/src/native_call.c */
/* Wave7 item 6 (runtime/src/hp_wave7.h, gate in core.c): adaptive cap on
 * concurrent auxiliary workers during frame spikes. Declared here, like
 * the two above, to keep this file self-contained. HP_AUX_CONC=0 = no-op. */
void hp_aux_conc_acquire(const char *what, int max_wait_ms);
void hp_aux_conc_release(const char *what);

#define PF_PATH_MAX 1400
#define PF_MAX_FILES 512
#define PF_CHUNK (16ull << 20)
#define PF_SAVE_BUDGET (32ull << 20)

typedef struct {
    char path[PF_PATH_MAX];
    uint64_t size;
    int64_t mtime;
} pf_file_t;

typedef struct {
    pf_file_t *v;
    size_t n, cap;
} pf_list_t;

typedef struct {
    const char *name;
    uint64_t budget;      /* bytes this category may advise */
    uint64_t per_file;    /* per-file cap, 0 = whole file */
    size_t max_files;     /* files to advise at most, 0 = no cap */
    size_t files_seen;
    size_t files_advised;
    uint64_t bytes_advised;
    uint64_t bytes_skipped; /* over budget / over per-file cap */
    size_t failures;
    uint64_t gate_held_ms;   /* wave5: time deferred by hp_aux_gate_wait */
    uint64_t *gate_budget_ms; /* shared deferral budget, NULL = ungated */
    int first_errno;
    int unsupported;      /* fadvise rejected by the filesystem */
} pf_cat_t;

typedef struct {
    char gamedir[1024];
    char userdir[1024];
    char savedir[1200]; /* userdir + "/steam_saves" fallback */
    /* Resolved Mesa shader-cache dir, snapshotted in hp_prefetch_start()
     * (env must not be read from the worker thread: setenv elsewhere is
     * not thread-safe against getenv). This is the dir the driver
     * actually writes: Re7Activity sets RE2_MESA_CACHE_DIR to
     * getCacheDir()/mesa_cache (internal cache) and SDL_main mirrors it
     * into MESA_SHADER_CACHE_DIR/XDG_CACHE_HOME. Warming the legacy
     * <userdir>/mesa_cache instead (the original A1 code) advised a
     * stale/empty dir and missed the real cache entirely. */
    char mesadir[1200];
    const char *mesa_src; /* static label for the log line */
    uint64_t cache_budget;
    uint64_t pak_budget;
    uint64_t gate_budget_ms; /* wave5: total aux-gate deferral budget */
    /* Wave8 item 6: burst pacing state (env snapshotted in
     * hp_prefetch_start, like the budgets). Bounds how many advised
     * bytes are queued back-to-back before a brief yield+sleep, so the
     * readahead queue depth we create stays shallow while the boot /
     * load path is competing for storage. No hint is ever dropped;
     * past the total-delay cap pacing fails open (see hp_wave8.h).
     * Kill-switch HP_W8_PF_PACE=0. */
    hp_w8_pace_t pace;
    /* Wave10 item 6: adaptive fadvise chunk size, shared across
     * categories so what one category learns carries to the next.
     * batch_adapt is snapshotted in hp_prefetch_start() (env must not
     * be read from the worker thread). */
    int batch_adapt;
    hp_w10_batch_t batch;
} pf_job_t;

/* Memshed cancel: set by hp_prefetch_shed() from the cache-save tick,
 * polled by the prefetch thread per chunk/file/category. */
static volatile int g_pf_active;
static volatile int g_pf_cancel;
static volatile unsigned long long g_pf_advised;

unsigned long hp_prefetch_shed(void)
{
    if (!__atomic_load_n(&g_pf_active, __ATOMIC_RELAXED)) {
        w64_log("[prefetch] memshed: not running (done or disabled), advised_total=%llu MiB, nothing to cut",
                (unsigned long long)(__atomic_load_n(&g_pf_advised, __ATOMIC_RELAXED) >> 20));
        return 0;
    }
    __atomic_store_n(&g_pf_cancel, 1, __ATOMIC_RELAXED);
    w64_log("[prefetch] memshed: cancel requested, advised_so_far=%llu MiB (remaining hints dropped)",
            (unsigned long long)(__atomic_load_n(&g_pf_advised, __ATOMIC_RELAXED) >> 20));
    return 0;   /* thread frees its own job/list; no fake bytes */
}

static uint64_t pf_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static uint64_t pf_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static uint64_t pf_env_mb(const char *name, uint64_t dflt, uint64_t lo, uint64_t hi)
{
    const char *v = getenv(name);
    if (!v || !*v) return dflt << 20;
    char *end = NULL;
    long mb = strtol(v, &end, 10);
    if (end == v || mb < 0) return dflt << 20;
    if ((uint64_t)mb < lo) mb = (long)lo;
    if ((uint64_t)mb > hi) mb = (long)hi;
    return (uint64_t)mb << 20;
}

static int pf_has_suffix(const char *name, const char *suffix)
{
    size_t ln = strlen(name), ls = strlen(suffix);
    return ln >= ls && strcasecmp(name + ln - ls, suffix) == 0;
}

enum pf_filter { PF_ANY, PF_PAK_ONLY, PF_DXVK_ROOT };

static int pf_name_wanted(const char *name, enum pf_filter filter)
{
    if (name[0] == '.') return 0;                 /* hidden / . / .. */
    if (pf_has_suffix(name, ".tmp")) return 0;     /* incomplete writes */
    switch (filter) {
    case PF_PAK_ONLY:
        return pf_has_suffix(name, ".pak");
    case PF_DXVK_ROOT:
        return strcmp(name, "vk_pipeline.cache") == 0 ||
               pf_has_suffix(name, ".dxvk-cache");
    case PF_ANY:
    default:
        return 1;
    }
}

static void pf_list_push(pf_list_t *l, const char *path, uint64_t size, int64_t mtime)
{
    if (l->n >= PF_MAX_FILES) return;
    if (l->n == l->cap) {
        size_t ncap = l->cap ? l->cap * 2 : 64;
        pf_file_t *nv = realloc(l->v, ncap * sizeof *nv);
        if (!nv) return;
        l->v = nv;
        l->cap = ncap;
    }
    pf_file_t *f = &l->v[l->n++];
    snprintf(f->path, sizeof f->path, "%s", path);
    f->size = size;
    f->mtime = mtime;
}

/* Collect regular files under dir; recurse into subdirs while depth > 0. */
static void pf_collect(pf_list_t *l, const char *dir, int depth, enum pf_filter filter)
{
    if (__atomic_load_n(&g_pf_cancel, __ATOMIC_RELAXED)) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.' &&
            (de->d_name[1] == '\0' ||
             (de->d_name[1] == '.' && de->d_name[2] == '\0')))
            continue;
        char path[PF_PATH_MAX];
        int w = snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        if (w < 0 || (size_t)w >= sizeof path) continue;
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth > 0) pf_collect(l, path, depth - 1, filter);
            continue;
        }
        if (!S_ISREG(st.st_mode) || st.st_size <= 0) continue;
        if (!pf_name_wanted(de->d_name, filter)) continue;
        pf_list_push(l, path, (uint64_t)st.st_size, (int64_t)st.st_mtime);
    }
    closedir(d);
}

static int pf_cmp_size_desc(const void *a, const void *b)
{
    const pf_file_t *fa = a, *fb = b;
    if (fa->size != fb->size) return fa->size < fb->size ? 1 : -1;
    if (fa->mtime != fb->mtime) return fa->mtime < fb->mtime ? 1 : -1;
    return strcmp(fa->path, fb->path);
}

static int pf_cmp_mtime_desc(const void *a, const void *b)
{
    const pf_file_t *fa = a, *fb = b;
    if (fa->mtime != fb->mtime) return fa->mtime < fb->mtime ? 1 : -1;
    if (fa->size != fb->size) return fa->size < fb->size ? 1 : -1;
    return strcmp(fa->path, fb->path);
}

/* Advise one file; returns 0 normally, 1 if the filesystem rejected the
 * hint outright (caller stops the category). */
static int pf_advise_file(pf_job_t *job, pf_cat_t *cat, const pf_file_t *f, uint64_t want)
{
    int fd = open(f->path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        cat->failures++;
        if (!cat->first_errno) cat->first_errno = errno;
        return 0;
    }
    int unsupported = 0;
    uint64_t done = 0;
    while (done < want) {
        if (__atomic_load_n(&g_pf_cancel, __ATOMIC_RELAXED)) break;
        /* Wave5 items 3+6: WILLNEED hints are non-immediate prep work.
         * Under a present-rate spike or high thermal headroom, defer the
         * next chunk (bounded per call and by the shared job budget);
         * the hint is best-effort, so proceeding late or not at all is
         * always safe. Boot (no presents yet) never holds. */
        if (cat->gate_budget_ms && *cat->gate_budget_ms > 0) {
            uint64_t cap = *cat->gate_budget_ms;
            if (cap > 2000) cap = 2000;
            uint64_t held = hp_aux_gate_wait("prefetch", cap);
            cat->gate_held_ms += held;
            *cat->gate_budget_ms -= held < *cat->gate_budget_ms
                                         ? held : *cat->gate_budget_ms;
        }
        uint64_t len = want - done;
        uint64_t chunk = job->batch_adapt ? job->batch.cur : PF_CHUNK;
        if (len > chunk) len = chunk;
        uint64_t t0 = job->batch_adapt ? pf_now_us() : 0;
        int rc = posix_fadvise(fd, (off_t)done, (off_t)len, POSIX_FADV_WILLNEED);
        if (rc != 0) {
            cat->failures++;
            if (!cat->first_errno) cat->first_errno = rc;
            if (rc == EINVAL || rc == ENOSYS) unsupported = 1;
            break;
        }
        done += len;
        /* Wave8 item 6: space bursts of hints (see pf_job_t.pace).
         * Runs on this detached low-priority thread only; the caller
         * never waits and every chunk is still advised. */
        uint32_t nap_ms = hp_w8_pace_note(&job->pace, len);
        if (nap_ms) {
            sched_yield();
            struct timespec ts = { .tv_sec = nap_ms / 1000,
                                   .tv_nsec = (long)(nap_ms % 1000) * 1000000L };
            nanosleep(&ts, NULL);
        }
        /* Wave10 item 6: adapt the next slice from this slice's latency
         * and current frame pressure/slack. Only the slice size moves;
         * the loop still advises every byte of `want`. */
        if (job->batch_adapt)
            hp_w10_batch_observe(&job->batch, len, pf_now_us() - t0,
                                 hp_w10_frame_pressure());
    }
    close(fd);
    if (done > 0) {
        cat->files_advised++;
        cat->bytes_advised += done;
        __atomic_add_fetch(&g_pf_advised, done, __ATOMIC_RELAXED);
    }
    if (done < want) cat->bytes_skipped += want - done;
    return unsupported;
}

static void pf_run_category(pf_job_t *job, pf_cat_t *cat, pf_list_t *l, int newest_first)
{
    uint64_t t0 = pf_now_ms();
    cat->files_seen = l->n;
    if (l->n > 1)
        qsort(l->v, l->n, sizeof *l->v,
              newest_first ? pf_cmp_mtime_desc : pf_cmp_size_desc);
    uint64_t remaining = cat->budget;
    for (size_t i = 0; i < l->n; i++) {
        if (__atomic_load_n(&g_pf_cancel, __ATOMIC_RELAXED)) {
            cat->bytes_skipped += l->v[i].size;
            continue;
        }
        if (cat->max_files && cat->files_advised >= cat->max_files) {
            cat->bytes_skipped += l->v[i].size;
            continue;
        }
        const pf_file_t *f = &l->v[i];
        uint64_t want = f->size;
        if (cat->per_file && want > cat->per_file) want = cat->per_file;
        if (want > remaining) want = remaining;
        cat->bytes_skipped += f->size - want;
        if (want == 0) continue;
        remaining -= want;
        hp_aux_conc_acquire("prefetch", 20);   /* wave7 item 6: per-file slot, fail-open */
        int advise_rc = pf_advise_file(job, cat, f, want); /* wave8 pace + wave10 batch */
        hp_aux_conc_release("prefetch");
        if (advise_rc) {
            cat->unsupported = 1;
            break;
        }
    }
    /* Rate-limited by construction: one line per category per boot.
     * batch/sh/gr are the wave10 item 6 telemetry (16/0/0 when
     * HP_BATCH_ADAPT=0, i.e. the pre-wave10 fixed chunk). */
    w64_log("[prefetch] %s: files=%zu advised=%zu bytes=%llu MiB skipped=%llu MiB "
            "fail=%zu errno=%d%s gate_held=%llu ms elapsed=%llu ms batch=%llu MiB sh=%llu gr=%llu",
            cat->name, cat->files_seen, cat->files_advised,
            (unsigned long long)(cat->bytes_advised >> 20),
            (unsigned long long)(cat->bytes_skipped >> 20),
            cat->failures, cat->first_errno,
            cat->unsupported ? " (fadvise unsupported, category stopped)" : "",
            (unsigned long long)cat->gate_held_ms,
            (unsigned long long)(pf_now_ms() - t0),
            (unsigned long long)(job->batch.cur >> 20),
            (unsigned long long)job->batch.shrinks,
            (unsigned long long)job->batch.grows);
    free(l->v);
    l->v = NULL;
    l->n = l->cap = 0;
}

static void *pf_thread(void *arg)
{
    pf_job_t *job = arg;
    /* Yield storage/CPU to the boot path; hints are best-effort. */
    setpriority(PRIO_PROCESS, 0, 10);
    w64_thread_affinity_pref(0, "prefetch");
    uint64_t t0 = pf_now_ms();
    __atomic_store_n(&g_pf_active, 1, __ATOMIC_RELAXED);
    hp_spike_set_prefetch(1);
    w64_log("[prefetch] start cache_budget=%llu MiB pak_budget=%llu MiB",
            (unsigned long long)(job->cache_budget >> 20),
            (unsigned long long)(job->pak_budget >> 20));

    char dir[PF_PATH_MAX];
    pf_list_t list = {0};
    uint64_t cache_left = job->cache_budget;

    /* 1. JIT cache: read first, in full, by w64_load. Largest first so
     * the active cache file wins if stale variants share the dir. */
    pf_cat_t jit = { .name = "jit_cache", .budget = cache_left, .max_files = 8, .gate_budget_ms = &job->gate_budget_ms };
    snprintf(dir, sizeof dir, "%s/jit_cache", job->userdir);
    pf_collect(&list, dir, 0, PF_ANY);
    pf_run_category(job, &jit, &list, 0);
    cache_left -= jit.bytes_advised < cache_left ? jit.bytes_advised : cache_left;

    /* 2. Pak heads: TOC + first assets, capped (see header comment). */
    if (job->pak_budget > 0) {
        pf_cat_t pak = { .name = "pak_head", .budget = job->pak_budget,
                         .per_file = job->pak_budget / 2, .max_files = 8, .gate_budget_ms = &job->gate_budget_ms };
        if (pak.per_file < (16ull << 20)) pak.per_file = 16ull << 20;
        pf_collect(&list, job->gamedir, 0, PF_PAK_ONLY);
        pf_run_category(job, &pak, &list, 0);
    } else {
        w64_log("[prefetch] pak_head: skipped (HP_PREFETCH_PAK_MB=0)");
    }

    /* 3. DXVK state/pipeline caches (all backend variants; only the
     * loaded backend's dir is read, the rest are small) + Mesa cache. */
    pf_cat_t dxvk = { .name = "dxvk_cache", .budget = cache_left, .max_files = 96, .gate_budget_ms = &job->gate_budget_ms };
    static const char *const dxvk_dirs[] = {
        "dxvk269_cache", "dxvk1103_cache", "dxvk321_cache", "dxvk271_cache", "dxvk311_cache", "dxvk173_cache", "dxvk172_cache", "dxvk155_cache", "dxvkpan_cache", "dxvk320_cache", "dxvk310_cache", "dxvk270_cache", "dxvk262_cache", "dxvk_cache",
    };
    for (size_t i = 0; i < sizeof dxvk_dirs / sizeof dxvk_dirs[0]; i++) {
        snprintf(dir, sizeof dir, "%s/%s", job->userdir, dxvk_dirs[i]);
        pf_collect(&list, dir, 1, PF_ANY);
    }
    pf_collect(&list, job->userdir, 0, PF_DXVK_ROOT);
    /* Mesa cache: only the resolved dir (see pf_job_t). The legacy
     * <userdir>/mesa_cache is deliberately NOT also collected when the
     * env points elsewhere: the driver no longer writes there, so
     * advising it would burn cache budget on stale files. */
    w64_log("[prefetch] mesa_cache dir=%s (src=%s)", job->mesadir, job->mesa_src);
    pf_collect(&list, job->mesadir, 3, PF_ANY);
    pf_run_category(job, &dxvk, &list, 0);

    /* 4. Saves: small, newest first (the Continue slot). */
    pf_cat_t save = { .name = "save", .budget = PF_SAVE_BUDGET, .max_files = 8, .gate_budget_ms = &job->gate_budget_ms };
    pf_collect(&list, job->savedir, 1, PF_ANY);
    pf_run_category(job, &save, &list, 1);

    w64_log("[prefetch] %s elapsed=%llu ms pace_yields=%llu pace_delayed=%llu ms%s",
            __atomic_load_n(&g_pf_cancel, __ATOMIC_RELAXED) ? "aborted (memshed)" : "done",
            (unsigned long long)(pf_now_ms() - t0),
            (unsigned long long)job->pace.yields,
            (unsigned long long)job->pace.delayed_ms,
            job->pace.capped ? " pace_capped=1 (fail-open)" : "");
    __atomic_store_n(&g_pf_active, 0, __ATOMIC_RELAXED);
    hp_spike_set_prefetch(0);
    free(job);
    return NULL;
}

void hp_prefetch_start(void)
{
    static int started;
    if (__atomic_exchange_n(&started, 1, __ATOMIC_RELAXED)) return;

    const char *off = getenv("HP_PREFETCH");
    if (off && *off && atoi(off) == 0) {
        w64_log("[prefetch] disabled (HP_PREFETCH=0)");
        return;
    }

    pf_job_t *job = calloc(1, sizeof *job);
    if (!job) {
        w64_log("[prefetch] alloc failed, skipped");
        return;
    }
    snprintf(job->gamedir, sizeof job->gamedir, "%s", w64_gamedir);
    snprintf(job->userdir, sizeof job->userdir, "%s", w64_userdir);
    const char *sd = getenv("W64_SAVEDIR");
    if (sd && *sd)
        snprintf(job->savedir, sizeof job->savedir, "%s", sd);
    else
        snprintf(job->savedir, sizeof job->savedir, "%s/steam_saves", w64_userdir);
    /* Mesa cache dir, same resolution order as SDL_main: an explicitly
     * preset MESA_SHADER_CACHE_DIR wins (SDL_main setenvs it with
     * overwrite=0 from RE2_MESA_CACHE_DIR, so by the time we run it
     * already holds the final value), then RE2_MESA_CACHE_DIR itself
     * (in case this is ever called before that mirroring), then the
     * legacy <userdir>/mesa_cache fallback. An over-long env value is
     * rejected rather than silently truncated to a wrong path. */
    job->mesa_src = "userdir-fallback";
    snprintf(job->mesadir, sizeof job->mesadir, "%s/mesa_cache", w64_userdir);
    const char *mesa_env = getenv("MESA_SHADER_CACHE_DIR");
    const char *mesa_src = "MESA_SHADER_CACHE_DIR";
    if (!mesa_env || !*mesa_env) {
        mesa_env = getenv("RE2_MESA_CACHE_DIR");
        mesa_src = "RE2_MESA_CACHE_DIR";
    }
    if (mesa_env && *mesa_env) {
        if (strlen(mesa_env) < sizeof job->mesadir) {
            snprintf(job->mesadir, sizeof job->mesadir, "%s", mesa_env);
            job->mesa_src = mesa_src;
        } else {
            w64_log("[prefetch] %s too long (%zu bytes), using %s",
                    mesa_src, strlen(mesa_env), job->mesadir);
        }
    }
    /* Wave5: total time prefetch may be deferred by the aux gate across
     * all categories (default 30 s, 0 = never defer). After the budget
     * is spent, hints proceed ungated so warm-up cannot starve. */
    {
        const char *gb = getenv("HP_PREFETCH_GATE_MAX_MS");
        long v = (gb && *gb) ? strtol(gb, NULL, 10) : 30000;
        if (v < 0) v = 0;
        if (v > 120000) v = 120000;
        job->gate_budget_ms = (uint64_t)v;
    }
    job->cache_budget = pf_env_mb("HP_PREFETCH_MAX_MB", 448, 64, 2048);
    /* Wave8 item 6 pacing knobs, snapshotted here (env must not be
     * read from the worker thread). Defaults: yield+2 ms every 32 MiB
     * advised, at most 1500 ms of added spacing in total. */
    job->pace.enabled = hp_w8_flag_on(getenv("HP_W8_PF_PACE"), 1);
    job->pace.burst_bytes = hp_w8_env_u64(getenv("HP_W8_PF_BURST_MB"), 32, 16, 512) << 20;
    job->pace.sleep_ms = (uint32_t)hp_w8_env_u64(getenv("HP_W8_PF_SLEEP_MS"), 2, 0, 20);
    job->pace.max_delay_ms = hp_w8_env_u64(getenv("HP_W8_PF_MAX_DELAY_MS"), 1500, 0, 10000);
    job->pak_budget = pf_env_mb("HP_PREFETCH_PAK_MB", 32, 0, 512);
    job->batch_adapt = hp_w10_env_on("HP_BATCH_ADAPT");
    hp_w10_batch_init(&job->batch, HP_W10_BATCH_MIN_BYTES,
                      HP_W10_BATCH_MAX_BYTES, PF_CHUNK);
    pthread_t th;
    if (pthread_create(&th, NULL, pf_thread, job) != 0) {
        w64_log("[prefetch] thread create failed, skipped");
        free(job);
        return;
    }
    pthread_detach(th);
}
