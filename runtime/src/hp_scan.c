/*
 * hp_scan.c - read-only guest-memory scanner (see hp_scan.h).
 *
 * Flow (one phone test): scanner toggle ON in Cheats & Mods before
 * launch -> in game, Quick Menu (Captures tab) "mark" button:
 *   mark 1  snapshot: collect every plausible health/ammo value
 *   mark 2  after taking damage AND spending ammo (decreased)
 *   mark 3  after healing AND reloading (increased)
 *   marks 4-6 repeat decreased/increased if the list is still big
 * Each mark logs counts + duration; the surviving candidates
 * (guest VA, module RVA or region+offset, values at each mark)
 * are logged once the list is short, for analysis and a second
 * confirmation session. Nothing becomes a cheat profile here.
 *
 * Memory safety on a phone already at ~3.3 GB RSS + swap:
 *  - Candidates live in a DISK file (userdir/cheat_scan_*.bin),
 *    streamed in both directions; RAM use is bounded buffers
 *    (~1.5 MiB) plus the region table (<= 512 KiB). The whole
 *    guest memory is never copied.
 *  - Only RESIDENT pages are read (mincore): the 48 GiB memfd heap
 *    arena and NORESERVE VirtualAlloc reservations are mostly
 *    untouched holes, and reading them would fault in / swap in
 *    pages for nothing. A swapped-out page is skipped (the player
 *    object being hunted is hot while playing, so resident).
 *  - Reads go through pread(/proc/self/mem), never a direct
 *    dereference: a region unmapped mid-scan (game freeing memory
 *    on another thread) yields a short read, not a SIGSEGV.
 *  - Hard caps on candidates / regions / resident bytes / time /
 *    free disk; hitting one aborts loudly in the log.
 *  - Work runs on its own low-priority thread (little cores),
 *    only on a mark tap; off = no thread, no file, no cost.
 *
 * Region selection (no layout guessing): /proc/self/maps entries
 * that are rw and not executable, and are anonymous / [heap] /
 * the w64heap memfd arena (guest heap + VirtualAlloc + module
 * image, which is mapped RW anon by modules.c). File-backed
 * mappings (.so data, APK), stacks, kgsl/dmabuf GPU memory and
 * other memfds are excluded; the JIT code arena is RX, so the
 * not-executable rule excludes it. Host-side anon memory (Java
 * heap, DXVK host allocations) cannot be told apart from guest
 * anon memory in maps and is scanned too -- it only adds noise
 * candidates that the decreased/increased filter then removes.
 *
 * READ-ONLY: the only guest-memory access is pread on
 * /proc/self/mem. The only writes are the candidate file in the
 * user dir and log lines. Cheats stay writes=off.
 */
#define _GNU_SOURCE
#include "w64.h"
#include "hp_cheats.h"
#include "hp_scan.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

static atomic_int g_state = HP_SCAN_OFF;
static atomic_int g_marks = 0;
static atomic_ullong g_candidates = 0;
static int g_enabled;

typedef struct {
    uint64_t lo, hi;
    uint64_t resident; /* resident bytes found at mark 1 */
    int kind;          /* 0 anon, 1 module image, 2 w64heap arena */
} scan_region_t;

static scan_region_t *g_regions;
static int g_nregions;

static char g_cand_path[1200];
static char g_tmp_path[1200];

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

int hp_scan_state(void) { return atomic_load(&g_state); }
int hp_scan_marks_done(void) { return atomic_load(&g_marks); }
uint64_t hp_scan_candidates(void) { return atomic_load(&g_candidates); }

void hp_scan_init(void)
{
    static int done;
    if (done) return;
    done = 1;
    snprintf(g_cand_path, sizeof g_cand_path, "%s/cheat_scan_candidates.bin",
             w64_userdir);
    snprintf(g_tmp_path, sizeof g_tmp_path, "%s/cheat_scan_candidates.tmp",
             w64_userdir);
    /* Always drop a previous session's candidate file (up to
     * ~288 MiB), even when the scanner is off or kill-switched:
     * two unlinks at boot, no perceptible cost, no orphan. */
    unlink(g_cand_path);
    unlink(g_tmp_path);
    if (!hp_cheats_master_allows(getenv("HP_CHEATS"))) return;
    if (!hp_cheat_env_on(getenv("HP_CHEAT_SCAN"))) return;
    g_enabled = 1;
    atomic_store(&g_state, HP_SCAN_READY);
    w64_log("[scan] armed read-only writes=off (mark1=snapshot,"
            " mark2=after damage/spend, mark3=after heal/reload;"
            " Quick Menu > Captures; candidates file %s)",
            g_cand_path);
    w64_log("[scan] module image base=%#llx size=%#llx entry=%#llx",
            (unsigned long long)w64_image_base,
            (unsigned long long)w64_image_size,
            (unsigned long long)w64_entry);
}

/* ---------------- region enumeration ---------------- */

static int region_eligible(const char *perms, const char *path,
                           uint64_t lo, uint64_t hi, int *kind_out)
{
    if (perms[0] != 'r' || perms[1] != 'w' || perms[2] == 'x')
        return 0;
    *kind_out = 0;
    /* Module image(s): mapped RW anon at a fixed base (modules.c). */
    for (int i = 0; i < g_nmods; i++) {
        if (g_mods[i].mapped && lo < g_mods[i].base + g_mods[i].size &&
            hi > g_mods[i].base) {
            *kind_out = 1;
            return 1;
        }
    }
    if (path && strstr(path, "memfd:w64heap")) {
        *kind_out = 2; /* guest big-heap / VirtualAlloc arena */
        return 1;
    }
    if (perms[3] == 's') return 0; /* other shared: GPU/ashmem/etc */
    if (!path || !*path) return 1; /* anonymous */
    if (!strcmp(path, "[heap]")) return 1;
    if (!strncmp(path, "[anon", 5)) return 1;
    return 0; /* file-backed, [stack], kgsl, dmabuf, ... */
}

static int collect_regions(void)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return -1;
    /* 10107 (audit B7): reuse the region table across mark-1
     * retries instead of leaking up to 512 KiB per retry. It is
     * allocated once and kept for the process; g_nregions is
     * reset before refilling, so a failed retry can never leave
     * a stale count pointing at freed memory. */
    if (!g_regions) {
        g_regions = malloc(sizeof(scan_region_t) * HP_SCAN_MAX_REGIONS);
        if (!g_regions) { fclose(f); g_nregions = 0; return -1; }
    }
    g_nregions = 0;
    char line[1024];
    int overflow = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long long lo, hi;
        char perms[8];
        int off = 0;
        if (sscanf(line, "%llx-%llx %7s %*s %*s %*s %n",
                   &lo, &hi, perms, &off) < 3)
            continue;
        char *path = off > 0 ? line + off : (char *)"";
        path[strcspn(path, "\n")] = 0;
        while (*path == ' ') path++;
        int kind;
        if (!region_eligible(perms, path, lo, hi, &kind)) continue;
        if (g_nregions >= HP_SCAN_MAX_REGIONS) { overflow = 1; break; }
        g_regions[g_nregions].lo = lo;
        g_regions[g_nregions].hi = hi;
        g_regions[g_nregions].resident = 0;
        g_regions[g_nregions].kind = kind;
        g_nregions++;
    }
    fclose(f);
    if (overflow) {
        w64_log("[scan] ABORT: more than %d eligible regions",
                HP_SCAN_MAX_REGIONS);
        g_nregions = 0; /* table kept for reuse, see above */
        return -2;
    }
    return 0;
}

/* ---------------- candidate file streaming ---------------- */

#define SCAN_BUF_RECORDS 8192
typedef struct {
    FILE *f;
    hp_scan_candidate_t buf[SCAN_BUF_RECORDS];
    int n;
    uint64_t total;
    int err;
} cand_writer_t;

static void cand_flush(cand_writer_t *w)
{
    if (w->err || !w->n) return;
    if (fwrite(w->buf, sizeof(hp_scan_candidate_t), (size_t)w->n, w->f)
            != (size_t)w->n)
        w->err = errno ? errno : EIO;
    w->n = 0;
}

static void cand_push(cand_writer_t *w, const hp_scan_candidate_t *c)
{
    if (w->err) return;
    w->buf[w->n++] = *c;
    w->total++;
    if (w->n == SCAN_BUF_RECORDS) cand_flush(w);
}

/* Windowed current-value reader for filter steps: candidates are
 * addr-sorted, so one 256 KiB pread window serves many of them. */
typedef struct {
    int memfd;
    uint8_t *buf;
    uint64_t base;   /* VA of buf[0] */
    size_t valid;    /* bytes actually read */
    uint64_t unreadable;
} value_reader_t;

#define SCAN_WINDOW (256u << 10)
static int reader_u32(value_reader_t *r, uint64_t addr, uint32_t *out)
{
    if (addr < r->base || addr + 4 > r->base + r->valid) {
        uint64_t base = addr & ~0xFFFFull;
        ssize_t n = pread(r->memfd, r->buf, SCAN_WINDOW, (off_t)base);
        r->base = base;
        r->valid = n > 0 ? (size_t)n : 0;
        if (addr + 4 > r->base + r->valid) {
            /* An unmapped hole between the window start and the
             * candidate makes the window pread fail/short even
             * though the candidate itself is readable. Fall back
             * to an exact 4-byte read before giving up: dropping
             * a readable candidate here is a systematic false
             * negative for anything living just past a hole. */
            uint32_t v;
            if (pread(r->memfd, &v, 4, (off_t)addr) == 4) {
                *out = v;
                return 1;
            }
            r->unreadable++;
            return 0;
        }
    }
    memcpy(out, r->buf + (addr - r->base), 4);
    return 1;
}

/* ---------------- mark 1: snapshot ---------------- */

static int scan_initial(int memfd)
{
    struct statvfs sv;
    if (statvfs(w64_userdir, &sv) == 0) {
        uint64_t free_b = (uint64_t)sv.f_bavail * sv.f_frsize;
        if (free_b < HP_SCAN_MIN_FREE_BYTES) {
            w64_log("[scan] ABORT mark1: only %llu MiB free in user dir"
                    " (need %llu MiB headroom for candidate file)",
                    (unsigned long long)(free_b >> 20),
                    (unsigned long long)(HP_SCAN_MIN_FREE_BYTES >> 20));
            return -1;
        }
    }
    int regions_rc = collect_regions();
    if (regions_rc != 0) {
        if (regions_rc == -1)
            w64_log("[scan] ABORT mark1: cannot enumerate regions (%s)",
                    strerror(errno));
        return -1; /* -2 already logged its reason (region cap) */
    }
    FILE *out = fopen(g_tmp_path, "wb");
    if (!out) {
        w64_log("[scan] ABORT mark1: cannot open %s (%s)",
                g_tmp_path, strerror(errno));
        return -1;
    }
    cand_writer_t w = { .f = out };
    uint8_t *buf = malloc(1u << 20);
    uint8_t *vec = malloc(65536);
    if (!buf || !vec) {
        w64_log("[scan] ABORT mark1: out of memory for scan buffers");
        fclose(out); free(buf); free(vec);
        unlink(g_tmp_path);
        return -1;
    }
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) page = 4096;
    uint64_t t0 = now_ms(), resident_total = 0, scanned = 0;
    uint64_t skipped_mincore = 0, skipped_pread = 0;
    uint64_t next_progress = 256ull << 20;
    int abort_reason = 0; /* 1 candidates, 2 resident, 3 time, 4 io */
    for (int ri = 0; ri < g_nregions && !abort_reason; ri++) {
        scan_region_t *reg = &g_regions[ri];
        uint64_t pos = reg->lo & ~(uint64_t)(page - 1);
        while (pos < reg->hi && !abort_reason) {
            uint64_t chunk = reg->hi - pos;
            uint64_t max_chunk = 65536ull * (uint64_t)page;
            if (chunk > max_chunk) chunk = max_chunk;
            size_t npages = (size_t)((chunk + page - 1) / page);
            if (mincore((void *)(uintptr_t)pos, (size_t)chunk, vec) != 0) {
                skipped_mincore += chunk; /* unmapped meanwhile */
                pos += chunk; /* skip, no crash, but counted */
                continue;
            }
            size_t i = 0;
            while (i < npages && !abort_reason) {
                if (!(vec[i] & 1)) { i++; continue; }
                size_t j = i;
                while (j < npages && (vec[j] & 1)) j++;
                uint64_t run_lo = pos + (uint64_t)i * page;
                uint64_t run_hi = pos + (uint64_t)j * page;
                if (run_lo < reg->lo) run_lo = reg->lo;
                if (run_hi > reg->hi) run_hi = reg->hi;
                reg->resident += run_hi - run_lo;
                resident_total += run_hi - run_lo;
                if (resident_total > HP_SCAN_MAX_RESIDENT_BYTES) {
                    abort_reason = 2;
                    break;
                }
                uint64_t p = run_lo;
                while (p < run_hi && !abort_reason) {
                    size_t want = (size_t)((run_hi - p) > (1u << 20)
                                           ? (1u << 20) : (run_hi - p));
                    ssize_t n = pread(memfd, buf, want, (off_t)p);
                    if (n <= 0) { /* freed mid-scan: skip rest */
                        skipped_pread += run_hi - p;
                        break;
                    }
                    scanned += (uint64_t)n;
                    for (size_t o = 0; o + 4 <= (size_t)n; o += 4) {
                        uint32_t raw;
                        memcpy(&raw, buf + o, 4);
                        uint32_t mask = hp_scan_plausible(raw);
                        if (!mask) continue;
                        if (w.total >= HP_SCAN_MAX_CANDIDATES) {
                            abort_reason = 1;
                            break;
                        }
                        hp_scan_candidate_t c = {
                            .addr = p + o, .v_init = raw, .v_prev = raw,
                            .region = (uint16_t)ri,
                            .kind_mask = (uint8_t)mask,
                        };
                        cand_push(&w, &c);
                        if (w.err) { abort_reason = 4; break; }
                    }
                    /* Advance on the 4-byte grid: a short pread
                     * whose length is not a multiple of 4 must
                     * not shift every later slot off alignment.
                     * The tail bytes are re-read next iteration;
                     * if nothing aligned remains, count the skip. */
                    uint64_t adv = (uint64_t)n & ~3ull;
                    if (!adv) {
                        skipped_pread += run_hi - p;
                        break;
                    }
                    p += adv;
                    if (scanned >= next_progress) {
                        next_progress += 256ull << 20;
                        w64_log("[scan] mark1 progress scanned=%llu MiB"
                                " candidates=%llu elapsed=%llu ms",
                                (unsigned long long)(scanned >> 20),
                                (unsigned long long)w.total,
                                (unsigned long long)(now_ms() - t0));
                    }
                }
                i = j;
            }
            pos += chunk;
            if (now_ms() - t0 > HP_SCAN_MAX_SECONDS * 1000ull)
                abort_reason = 3;
        }
    }
    cand_flush(&w);
    int close_err = fclose(out) != 0;
    free(buf);
    free(vec);
    if (abort_reason || w.err || close_err) {
        unlink(g_tmp_path);
        w64_log("[scan] ABORT mark1 reason=%s candidates=%llu"
                " resident=%llu MiB scanned=%llu MiB duration=%llu ms"
                " skipped_mincore=%llu MiB skipped_pread=%llu B"
                " (nothing written to guest memory)",
                abort_reason == 1 ? "candidate_cap" :
                abort_reason == 2 ? "resident_cap" :
                abort_reason == 3 ? "time_cap" : "io_error",
                (unsigned long long)w.total,
                (unsigned long long)(resident_total >> 20),
                (unsigned long long)(scanned >> 20),
                (unsigned long long)(now_ms() - t0),
                (unsigned long long)(skipped_mincore >> 20),
                (unsigned long long)skipped_pread);
        return -1;
    }
    if (rename(g_tmp_path, g_cand_path) != 0) {
        w64_log("[scan] ABORT mark1: rename candidate file failed (%s)",
                strerror(errno));
        unlink(g_tmp_path);
        return -1;
    }
    atomic_store(&g_candidates, w.total);
    int nmod = 0, narena = 0;
    uint64_t res_mod = 0, res_arena = 0;
    for (int ri = 0; ri < g_nregions; ri++) {
        if (g_regions[ri].kind == 1) { nmod++; res_mod += g_regions[ri].resident; }
        if (g_regions[ri].kind == 2) { narena++; res_arena += g_regions[ri].resident; }
    }
    w64_log("[scan] mark1 snapshot done candidates=%llu regions=%d"
            " (module=%d arena=%d) resident=%llu MiB"
            " (module=%llu arena=%llu anon=%llu) scanned=%llu MiB"
            " duration=%llu ms skipped_mincore=%llu MiB"
            " skipped_pread=%llu B file=%s",
            (unsigned long long)w.total, g_nregions, nmod, narena,
            (unsigned long long)(resident_total >> 20),
            (unsigned long long)(res_mod >> 20),
            (unsigned long long)(res_arena >> 20),
            (unsigned long long)((resident_total - res_mod - res_arena) >> 20),
            (unsigned long long)(scanned >> 20),
            (unsigned long long)(now_ms() - t0),
            (unsigned long long)(skipped_mincore >> 20),
            (unsigned long long)skipped_pread, g_cand_path);
    w64_log("[scan] next: take damage AND spend ammo, then mark2");
    return 0;
}

/* ---------------- marks 2..6: filter ---------------- */

static void log_candidates(int memfd, uint64_t total)
{
    FILE *in = fopen(g_cand_path, "rb");
    if (!in) return;
    value_reader_t r = { .memfd = memfd, .buf = malloc(SCAN_WINDOW) };
    if (!r.buf) { fclose(in); return; }
    uint64_t shown = 0;
    hp_scan_candidate_t c;
    while (shown < 512 && fread(&c, sizeof c, 1, in) == 1) {
        uint32_t cur = 0;
        int have_cur = reader_u32(&r, c.addr, &cur);
        const char *where = "anon";
        uint64_t base = 0;
        w64_module_t *m = w64_module_by_va(c.addr);
        if (m) { where = "module"; base = m->base; }
        else if (c.region < g_nregions) {
            base = g_regions[c.region].lo;
            where = g_regions[c.region].kind == 2 ? "arena" : "anon";
        }
        w64_log("[scan-cand] va=%#llx %s+%#llx kind=%s"
                " init_f=%.4g init_i=%d prev_f=%.4g prev_i=%d"
                " cur_f=%.4g cur_i=%d%s",
                (unsigned long long)c.addr, where,
                (unsigned long long)(base ? c.addr - base : 0),
                (c.kind_mask & HP_SCAN_KIND_F32) &&
                (c.kind_mask & HP_SCAN_KIND_I32) ? "f32+i32" :
                (c.kind_mask & HP_SCAN_KIND_F32) ? "f32" : "i32",
                (double)hp_scan_as_f32(c.v_init), hp_scan_as_i32(c.v_init),
                (double)hp_scan_as_f32(c.v_prev), hp_scan_as_i32(c.v_prev),
                have_cur ? (double)hp_scan_as_f32(cur) : 0.0,
                have_cur ? hp_scan_as_i32(cur) : 0,
                have_cur ? "" : " cur=unreadable");
        shown++;
    }
    if (total > shown)
        w64_log("[scan-cand] ... %llu more in %s (log capped at 512)",
                (unsigned long long)(total - shown), g_cand_path);
    free(r.buf);
    fclose(in);
}

static int scan_filter(int memfd, int mark)
{
    int direction = hp_scan_direction_for_mark(mark);
    FILE *in = fopen(g_cand_path, "rb");
    FILE *out = fopen(g_tmp_path, "wb");
    if (!in || !out) {
        w64_log("[scan] ABORT mark%d: candidate file io (%s)",
                mark, strerror(errno));
        if (in) fclose(in);
        if (out) fclose(out);
        return -1;
    }
    /* 10107 (audit B7): a candidate file truncated mid-record
     * (crash/power loss during the previous mark) must abort the
     * filter and keep the previous file, not silently drop the
     * partial tail record and rename over it. fread of a partial
     * final record does not set ferror, so check the size. */
    {
        struct stat st;
        long long cand_size = fstat(fileno(in), &st) == 0
                                  ? (long long)st.st_size : -1;
        if (cand_size < 0 ||
            cand_size % (long long)sizeof(hp_scan_candidate_t) != 0) {
            w64_log("[scan] ABORT mark%d: candidate file truncated"
                    " (size %lld, record %zu; previous file kept)",
                    mark, cand_size, sizeof(hp_scan_candidate_t));
            fclose(in); fclose(out); unlink(g_tmp_path);
            return -1;
        }
    }
    cand_writer_t w = { .f = out };
    value_reader_t r = { .memfd = memfd, .buf = malloc(SCAN_WINDOW) };
    hp_scan_candidate_t *inbuf = malloc(sizeof(hp_scan_candidate_t) *
                                        SCAN_BUF_RECORDS);
    if (!r.buf || !inbuf) {
        w64_log("[scan] ABORT mark%d: out of memory for scan buffers", mark);
        fclose(in); fclose(out); free(r.buf); free(inbuf);
        unlink(g_tmp_path);
        return -1;
    }
    uint64_t t0 = now_ms(), seen = 0, deferred = 0;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) page = 4096;
    uint64_t cached_page = ~0ull;
    int cached_resident = 1;
    size_t got;
    int abort_reason = 0;
    while (!abort_reason &&
           (got = fread(inbuf, sizeof(hp_scan_candidate_t),
                        SCAN_BUF_RECORDS, in)) > 0) {
        for (size_t i = 0; i < got; i++) {
            hp_scan_candidate_t *c = &inbuf[i];
            seen++;
            /* Do not fault swapped pages back in just to filter:
             * a non-resident candidate is kept unchanged (kind
             * and v_prev intact) and rechecked next mark. It can
             * only add noise to the final list, never kill the
             * real value for being in swap. Page result cached:
             * candidates are addr-sorted, so runs share a page. */
            uint64_t pg = c->addr & ~(uint64_t)(page - 1);
            if (pg != cached_page) {
                unsigned char vec = 1;
                cached_page = pg;
                cached_resident =
                    mincore((void *)(uintptr_t)pg, (size_t)page,
                            &vec) != 0 || (vec & 1);
                /* mincore failure = unmapped: let the reader
                 * decide (exact-read fallback, then drop). */
            }
            if (!cached_resident) {
                deferred++;
                cand_push(&w, c);
                if (w.err) { abort_reason = 4; break; }
                continue;
            }
            uint32_t cur;
            if (!reader_u32(&r, c->addr, &cur)) continue;
            uint32_t mask = hp_scan_filter(c->kind_mask, direction,
                                           c->v_prev, cur);
            if (!mask) continue;
            c->kind_mask = (uint8_t)mask;
            c->v_prev = cur;
            cand_push(&w, c);
            if (w.err) { abort_reason = 4; break; }
        }
        if (now_ms() - t0 > HP_SCAN_MAX_SECONDS * 1000ull)
            abort_reason = 3;
    }
    if (ferror(in)) abort_reason = 4;
    cand_flush(&w);
    int close_err = fclose(out) != 0;
    fclose(in);
    free(r.buf);
    free(inbuf);
    if (abort_reason || w.err || close_err) {
        unlink(g_tmp_path);
        w64_log("[scan] ABORT mark%d reason=%s seen=%llu survivors=%llu"
                " duration=%llu ms (previous candidate file kept)",
                mark, abort_reason == 3 ? "time_cap" : "io_error",
                (unsigned long long)seen,
                (unsigned long long)w.total,
                (unsigned long long)(now_ms() - t0));
        return -1;
    }
    if (rename(g_tmp_path, g_cand_path) != 0) {
        w64_log("[scan] ABORT mark%d: rename candidate file failed (%s)",
                mark, strerror(errno));
        unlink(g_tmp_path);
        return -1;
    }
    atomic_store(&g_candidates, w.total);
    w64_log("[scan] mark%d %s done seen=%llu survivors=%llu"
            " unreadable=%llu deferred_swap=%llu duration=%llu ms",
            mark, direction == HP_SCAN_DECREASED ? "decreased" : "increased",
            (unsigned long long)seen, (unsigned long long)w.total,
            (unsigned long long)r.unreadable,
            (unsigned long long)deferred,
            (unsigned long long)(now_ms() - t0));
    if (w.total == 0) {
        w64_log("[scan] zero survivors: the value moved the other way,"
                " was outside the plausibility windows"
                " (f32 %.4g..%.4g / i32 %d..%d), or its page was not"
                " resident at mark1; restart the game and retry",
                (double)HP_SCAN_F32_MIN, (double)HP_SCAN_F32_MAX,
                HP_SCAN_I32_MIN, HP_SCAN_I32_MAX);
    } else if (mark >= 3 && w.total <= 512) {
        log_candidates(memfd, w.total);
    }
    if (mark < HP_SCAN_MAX_MARKS && w.total > 0)
        w64_log("[scan] next: %s, then mark%d",
                direction == HP_SCAN_DECREASED
                    ? "heal AND reload" : "take damage AND spend ammo",
                mark + 1);
    return 0;
}

/* ---------------- mark dispatch ---------------- */

static void *scan_thread(void *arg)
{
    (void)arg;
    w64_thread_affinity_pref(0, "cheat-scan");
    /* Best-effort low priority: this must never starve the game. */
    syscall(SYS_setpriority, PRIO_PROCESS, (int)syscall(SYS_gettid), 10);
    int mark = atomic_load(&g_marks) + 1;
    int memfd = open("/proc/self/mem", O_RDONLY);
    int rc;
    if (memfd < 0) {
        w64_log("[scan] ABORT mark%d: cannot open /proc/self/mem (%s);"
                " scanner cannot read guest memory safely", mark,
                strerror(errno));
        rc = -1;
    } else {
        rc = mark == 1 ? scan_initial(memfd) : scan_filter(memfd, mark);
        close(memfd);
    }
    if (rc != 0) {
        atomic_store(&g_state, HP_SCAN_ERROR);
        return NULL;
    }
    atomic_store(&g_marks, mark);
    if (mark >= HP_SCAN_MAX_MARKS || atomic_load(&g_candidates) == 0) {
        if (mark >= HP_SCAN_MAX_MARKS &&
            atomic_load(&g_candidates) > 512) {
            int fd = open("/proc/self/mem", O_RDONLY);
            if (fd >= 0) {
                log_candidates(fd, atomic_load(&g_candidates));
                close(fd);
            }
        }
        w64_log("[scan] done marks=%d candidates=%llu file=%s"
                " (confirm in a second session before any profile;"
                " cheats still writes=off)",
                mark, (unsigned long long)atomic_load(&g_candidates),
                g_cand_path);
        atomic_store(&g_state, HP_SCAN_DONE);
    } else {
        atomic_store(&g_state, HP_SCAN_READY);
    }
    return NULL;
}

int hp_scan_mark(void)
{
    if (!g_enabled) return HP_SCAN_OFF;
    /* READY starts the next mark; ERROR retries the same mark
     * (mark 1 redoes the snapshot, a filter mark redoes the
     * filter against the kept previous candidate file). DONE and
     * BUSY ignore the tap. */
    int cur = atomic_load(&g_state);
    if (cur != HP_SCAN_READY && cur != HP_SCAN_ERROR) return cur;
    if (!atomic_compare_exchange_strong(&g_state, &cur, HP_SCAN_BUSY))
        return atomic_load(&g_state);
    pthread_t th;
    int rc = pthread_create(&th, NULL, scan_thread, NULL);
    if (rc != 0) {
        w64_log("[scan] ABORT: cannot start scanner thread (%s)",
                strerror(rc));
        atomic_store(&g_state, HP_SCAN_ERROR);
        return HP_SCAN_ERROR;
    }
    pthread_detach(th);
    return HP_SCAN_BUSY;
}
