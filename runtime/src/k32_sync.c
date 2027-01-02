/*
 * k32_sync.c - kernel32: heaps, virtual memory, critical sections, SRW locks,
 * condition variables, init-once, events/mutexes/semaphores, waits, threads,
 * TLS/FLS, SLists, thread pool work, time.
 */
#define _GNU_SOURCE
#include "w64.h"
#include "hp_wave2.h"
#include "hp_wave12.h"
#include "hp_worker_yield.h"
#include "hp_sched.h"
#include "hp_superlog.h" /* mapa do peso: wait-by-type categories */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#define TRUE_ 1
#define WAIT_OBJECT_0   0u
#define WAIT_TIMEOUT    0x102u
#define WAIT_FAILED     0xFFFFFFFFu
#define INFINITE_       0xFFFFFFFFu
#define ERROR_INVALID_HANDLE 6
#define ERROR_NOT_ENOUGH_MEMORY 8
#define ERROR_INVALID_PARAMETER 87
#define ERROR_TOO_MANY_POSTS 298

/* 10107 (audit B9): lock/object allocators have no CPU* for
 * w64_fatal and no caller that can recover -- the object is
 * required to proceed at all. Log the cause and abort instead
 * of dereferencing NULL (SIGSEGV with no context in the log). */
static void oom_abort(const char *what)
{
    w64_log("[oom] %s allocation failed; aborting instead of dereferencing NULL", what);
    abort();
}
#define ERROR_ALREADY_EXISTS 183

uint64_t w64_thread_id(void);

/* ------------------------------------------------------------------ heap */
/* 16-byte header holding the size, so HeapSize/HeapReAlloc are exact and the
 * returned block stays 16-aligned like the Win64 heap. */
#define HHDR 16
/* Tail slack: guest code reads a few bytes past its buffers (bit readers fetching whole words).
 * Harmless on the Windows heap; Android's allocator puts guard pages behind large blocks. */
#define HTAIL(n) ((n) >= 1024 ? 64 : 0)
/* ---- big blocks in a memfd arena (W64_LOWMEM; default on Android) ----
 * Samsung kills a foreground app above ~4 GB of *anonymous* memory; shared memory pages are
 * accounted separately, are still swappable, and never touch the flash like a file would.
 * Page runs of 64 KB granules, first fit, coalescing free list; freed runs are punched out so
 * the pages go back to the system at once. */
#include <sys/syscall.h>
#include <sys/prctl.h>
#include <signal.h>
#include <linux/falloc.h>
#include <linux/futex.h>
#include <fcntl.h>
#define BIG_MIN   (64u << 10)
#define GRAN      (64u << 10)
#define ARENA     (48ull << 30)
static uint8_t *g_arena;
static size_t g_arena_off;
static int g_arena_fd = -1, g_arena_state;      /* 0 = untried, 1 = on, -1 = off */
static int g_va_memfd_state;                    /* 0 = untried, 1 = on, -1 = off */
static struct run { uint64_t start, len; } *g_free;
static int g_nfree, g_capfree;
static pthread_mutex_t g_arena_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_arena_live;

static int arena_on(void)
{
    if (g_arena_state) return g_arena_state > 0;
    pthread_mutex_lock(&g_arena_mu);
    if (!g_arena_state) {
        const char *e = getenv("W64_LOWMEM");
#ifdef __ANDROID__
        int want = !e || atoi(e) != 0;
#else
        int want = e && atoi(e) != 0;
#endif
        g_arena_state = -1;
        if (want) {
            int fd = (int)syscall(__NR_memfd_create, "w64heap", 0u);
            if (fd >= 0 && ftruncate(fd, (off_t)(ARENA + GRAN)) == 0) {
                uint8_t *q = mmap(NULL, ARENA + GRAN, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, fd, 0);
                if (q != MAP_FAILED) {
                    /* Align base to 64 KB (GRAN) so VirtualAlloc regions in the arena keep Win64 granularity. */
                    uint8_t *a = (uint8_t *)(((uintptr_t)q + GRAN - 1) & ~(uintptr_t)(GRAN - 1));
                    size_t off = (size_t)(a - q);
                    if (off) munmap(q, off);
                    if (GRAN - off) munmap(a + ARENA, GRAN - off);
                    g_free = malloc(sizeof *g_free * 1024);
                    if (!g_free) {
                        /* No free list, no arena: fall back to plain
                         * malloc heap instead of dereferencing NULL. */
                        w64_log("[lowmem] arena free-list allocation failed; arena off");
                        munmap(a, ARENA);
                        close(fd);
                    } else {
                        g_arena = a; g_arena_off = off; g_arena_fd = fd; g_arena_state = 1;
                        g_capfree = 1024;
                        g_free[0].start = 0; g_free[0].len = ARENA / GRAN; g_nfree = 1;
                    }
                    if (g_arena_state > 0) w64_log("[lowmem] big allocations (>= %u KB) in a %llu GB memfd arena", BIG_MIN >> 10, (unsigned long long)(ARENA >> 30));
                }
            }
            if (g_arena_state < 0) w64_log("[lowmem] memfd arena unavailable (%s)", strerror(errno));
        }
    }
    pthread_mutex_unlock(&g_arena_mu);
    return g_arena_state > 0;
}
static int va_memfd_on(void)
{
    if (g_va_memfd_state) return g_va_memfd_state > 0;
    const char *e = getenv("W64_LOWMEM_VA");
    uint64_t ram = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
#ifdef __ANDROID__
    int want = e ? (atoi(e) != 0) : (ram > 0 && ram <= (9ull << 30));
#else
    int want = e && atoi(e) != 0;
#endif
    if (want && arena_on()) {
        g_va_memfd_state = 1;
        w64_log("[lowmem] VirtualAlloc (>= %u KB) backed by memfd arena (RAM %llu MB)", GRAN >> 10, (unsigned long long)(ram >> 20));
    } else {
        g_va_memfd_state = -1;
    }
    return g_va_memfd_state > 0;
}
static int in_arena(const void *p) { return g_arena && (const uint8_t *)p >= g_arena && (const uint8_t *)p < g_arena + ARENA; }
static void *arena_alloc(size_t bytes)
{
    uint64_t need = (bytes + GRAN - 1) / GRAN;
    pthread_mutex_lock(&g_arena_mu);
    for (int i = 0; i < g_nfree; i++)
        if (g_free[i].len >= need) {
            uint64_t st = g_free[i].start;
            g_free[i].start += need; g_free[i].len -= need;
            if (!g_free[i].len) { memmove(&g_free[i], &g_free[i + 1], sizeof *g_free * (size_t)(g_nfree - i - 1)); g_nfree--; }
            g_arena_live += need * GRAN;
            pthread_mutex_unlock(&g_arena_mu);
            return g_arena + st * GRAN;
        }
    pthread_mutex_unlock(&g_arena_mu);
    return NULL;
}
static void arena_free(void *p, size_t bytes)
{
    uint64_t st = (uint64_t)((uint8_t *)p - g_arena) / GRAN, len = (bytes + GRAN - 1) / GRAN;
    fallocate(g_arena_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(g_arena_off + st * GRAN), (off_t)(len * GRAN));
    pthread_mutex_lock(&g_arena_mu);
    g_arena_live -= len * GRAN;
    int i = 0;
    while (i < g_nfree && g_free[i].start < st) i++;
    if (g_nfree + 1 > g_capfree) {
        /* 10107 (audit B8): capacity only rises after realloc
         * succeeds. On failure the freed run is simply lost (its
         * pages were already punched out above); the old list
         * stays valid and nothing is written out of bounds. */
        int ncap = g_capfree ? g_capfree * 2 : 64;
        struct run *nf = realloc(g_free, sizeof *g_free * (size_t)ncap);
        if (!nf) {
            w64_log("[lowmem] arena free-list grow failed; freed run lost");
            pthread_mutex_unlock(&g_arena_mu);
            return;
        }
        g_free = nf; g_capfree = ncap;
    }
    memmove(&g_free[i + 1], &g_free[i], sizeof *g_free * (size_t)(g_nfree - i));
    g_free[i].start = st; g_free[i].len = len; g_nfree++;
    if (i + 1 < g_nfree && g_free[i].start + g_free[i].len == g_free[i + 1].start) {
        g_free[i].len += g_free[i + 1].len;
        memmove(&g_free[i + 1], &g_free[i + 2], sizeof *g_free * (size_t)(g_nfree - i - 2)); g_nfree--;
    }
    if (i > 0 && g_free[i - 1].start + g_free[i - 1].len == g_free[i].start) {
        g_free[i - 1].len += g_free[i].len;
        memmove(&g_free[i], &g_free[i + 1], sizeof *g_free * (size_t)(g_nfree - i - 1)); g_nfree--;
    }
    pthread_mutex_unlock(&g_arena_mu);
}
uint64_t w64_arena_live(void) { return g_arena_live; }

static void *heap_alloc(size_t n, int zero)
{
    /* 10107 (audit B3): n comes from the guest. Near SIZE_MAX the
     * header/tail addition wrapped and a tiny block was returned
     * for a giant request; fail cleanly with NULL instead. */
    if (n > SIZE_MAX - HHDR - 64) return NULL;
    if (n >= BIG_MIN && arena_on()) {
        uint8_t *a = arena_alloc(n + HHDR + HTAIL(n));       /* fresh/punched pages read as zero */
        if (a) { memcpy(a, &n, sizeof n); memset(a + 8, 0, 8); return a + HHDR; }
    }
    uint8_t *p = zero ? calloc(1, n + HHDR + HTAIL(n)) : malloc(n + HHDR + HTAIL(n));
    if (!p) return NULL;
    memcpy(p, &n, sizeof n);
    memset(p + 8, 0, 8);
    return p + HHDR;
}
static size_t heap_size(void *q) { size_t n; memcpy(&n, (uint8_t *)q - HHDR, sizeof n); return n; }
/* live accounting per guest caller (W64_ALLOCLOG): callers in the header's spare 8 bytes */
#define LIVE_N 8192
static struct { uint64_t ra; int64_t bytes, count; } g_live[LIVE_N];
static pthread_mutex_t g_live_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_live_on = -1;
static void live_add(uint64_t ra, int64_t n)
{
    pthread_mutex_lock(&g_live_mu);
    uint32_t h = (uint32_t)((ra * 0x9E3779B97F4A7C15ull) >> 51) % LIVE_N;
    for (int k = 0; k < LIVE_N; k++, h = (h + 1) % LIVE_N)
        if (g_live[h].ra == ra || !g_live[h].ra) { g_live[h].ra = ra; g_live[h].bytes += n; g_live[h].count += n > 0 ? 1 : -1; break; }
    pthread_mutex_unlock(&g_live_mu);
}
void w64_live_dump(void)
{
    int64_t tot = 0;
    int idx[LIVE_N], m = 0;
    pthread_mutex_lock(&g_live_mu);
    for (int i = 0; i < LIVE_N; i++) if (g_live[i].ra) { idx[m++] = i; tot += g_live[i].bytes; }
    for (int i = 0; i < m; i++) for (int j = i + 1; j < m; j++) if (g_live[idx[j]].bytes > g_live[idx[i]].bytes) { int t = idx[i]; idx[i] = idx[j]; idx[j] = t; }
    extern uint64_t w64_vmem_live;
    w64_log("[live] heap total %lld MB in %d callers; VirtualAlloc live %llu MB; memfd arena %llu MB", (long long)(tot >> 20), m,
            (unsigned long long)(w64_vmem_live >> 20), (unsigned long long)(g_arena_live >> 20));
    for (int i = 0; i < m && i < 15; i++)
        w64_log("[live] %6lld MB %8lld blocks  caller %#llx", (long long)(g_live[idx[i]].bytes >> 20), (long long)g_live[idx[i]].count, (unsigned long long)g_live[idx[i]].ra);
    pthread_mutex_unlock(&g_live_mu);
}
static void heap_free(void *q)
{
    if (!q) return;
    if (g_live_on > 0) { uint64_t ra; memcpy(&ra, (uint8_t *)q - 8, 8); if (ra) live_add(ra, -(int64_t)heap_size(q)); }
    if (in_arena(q)) { size_t n = heap_size(q); arena_free((uint8_t *)q - HHDR, n + HHDR + HTAIL(n)); return; }
    free((uint8_t *)q - HHDR);
}
static void *heap_realloc(void *q, size_t n, int zero)
{
    if (n > SIZE_MAX - HHDR - 64) return NULL; /* audit B3, see heap_alloc */
    if (!q) return heap_alloc(n, zero);
    size_t old = heap_size(q);
    if (in_arena(q) || (n >= BIG_MIN && arena_on())) {
        uint8_t *nq = heap_alloc(n, zero);
        if (!nq) return NULL;
        memcpy(nq - 8, (uint8_t *)q - 8, 8);                    /* keep the caller tag */
        memcpy(nq, q, old < n ? old : n);
        if (zero && n > old) memset(nq + old, 0, n - old);
        uint64_t ra = 0;
        memcpy((uint8_t *)q - 8, &ra, 8);                       /* moved: no live accounting on the old block */
        heap_free(q);
        return nq;
    }
    uint8_t *p = realloc((uint8_t *)q - HHDR, n + HHDR + HTAIL(n));
    if (!p) return NULL;
    memcpy(p, &n, sizeof n);
    if (zero && n > old) memset(p + HHDR + old, 0, n - old);
    return p + HHDR;
}
void *w64_heap_alloc(size_t n) { return heap_alloc(n, 0); }
void  w64_heap_free(void *p) { heap_free(p); }

#define PROCESS_HEAP 0x0000000000150000ull
static void GetProcessHeap_(CPU *c) { RET(PROCESS_HEAP); }
static void HeapCreate_(CPU *c) { RET(w64_handle_new(H_HEAP, NULL)); }
static void HeapDestroy_(CPU *c) { w64_handle_close(A(0)); RET(1); }
static size_t g_alloclog = (size_t)-1;
static uint64_t g_big_total;
static void alloclog(CPU *c, const char *fn, size_t n)
{
    if (g_alloclog == (size_t)-1) g_alloclog = getenv("W64_ALLOCLOG") ? (size_t)atoll(getenv("W64_ALLOCLOG")) : 0;
    if (!g_alloclog || n < g_alloclog) return;
    g_big_total += n;
    /* guest return address chain: [rsp] is the caller of HeapAlloc (usually malloc), walk a little */
    uint64_t ra[4] = { 0 };
    int k = 0;
    uint64_t top = w64_teb ? rd64((uint64_t)(uintptr_t)w64_teb + TEB_STACK_BASE) : 0;
    for (uint64_t p = c->rsp; k < 4 && p < c->rsp + 0x2000 && p + 8 <= top; p += 8) {
        uint64_t v = rd64(p);
        w64_module_t *m = w64_module_by_va(v);
        if (m && v > m->base + 0x1000) ra[k++] = v;
    }
    w64_log("[alloc] %s %zu MB (total big %llu MB) from %llx %llx %llx %llx", fn, n >> 20, (unsigned long long)(g_big_total >> 20),
            (unsigned long long)ra[0], (unsigned long long)ra[1], (unsigned long long)ra[2], (unsigned long long)ra[3]);
}
/* the guest code that asked: first image return address above the CRT allocator frames */
static uint64_t stack_top(void) { return w64_teb ? rd64((uint64_t)(uintptr_t)w64_teb + TEB_STACK_BASE) : 0; }
static uint64_t guest_caller(CPU *c)
{
    int k = 0;
    uint64_t top = stack_top();
    for (uint64_t p = c->rsp; p < c->rsp + 0x300 && p + 8 <= top; p += 8) {
        uint64_t v = rd64(p);
        w64_module_t *m = w64_module_by_va(v);
        if (m && v > m->base + 0x1000) return v;
        if (++k > 96) break;
    }
    return rd64(c->rsp);
}
static void HeapAlloc_(CPU *c)
{
    alloclog(c, "HeapAlloc", (size_t)A(2));
    if (g_live_on < 0) g_live_on = getenv("W64_ALLOCLOG") != NULL;
    void *p = heap_alloc((size_t)A(2), (AU(1) & 8) != 0);
    if (p && g_live_on > 0) { uint64_t ra = guest_caller(c); memcpy((uint8_t *)p - 8, &ra, 8); live_add(ra, (int64_t)A(2)); }
    if (!p) w64_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    RET((uintptr_t)p);
}
static void HeapFree_(CPU *c) { heap_free(AP(2)); RET(1); }
static void HeapReAlloc_(CPU *c)
{
    uint32_t fl = AU(1);
    void *q = AP(2);
    size_t n = (size_t)A(3);
    if ((fl & 0x10) && q && n > heap_size(q)) RET(0);     /* HEAP_REALLOC_IN_PLACE_ONLY */
    if (g_live_on > 0 && q) { uint64_t ra; memcpy(&ra, (uint8_t *)q - 8, 8); if (ra) live_add(ra, (int64_t)n - (int64_t)heap_size(q)); }
    RET((uintptr_t)heap_realloc(q, n, (fl & 8) != 0));
}
static void HeapSize_(CPU *c) { void *q = AP(2); RET(q ? heap_size(q) : (uint64_t)-1); }
static void HeapValidate_(CPU *c) { RET(1); }
static void HeapCompact_(CPU *c) { RET(1 << 20); }

static void GlobalAlloc_(CPU *c) { RET((uintptr_t)heap_alloc((size_t)A(1), (AU(0) & 0x40) != 0)); }
static void GlobalFree_(CPU *c) { heap_free(AP(0)); RET(0); }
static void GlobalLock_(CPU *c) { RET(A(0)); }
static void GlobalUnlock_(CPU *c) { RET(1); }
static void GlobalSize_(CPU *c) { RET(A(0) ? heap_size(AP(0)) : 0); }
static void LocalFree_(CPU *c) { heap_free(AP(0)); RET(0); }
void *w64_local_alloc(size_t n) { return heap_alloc(n, 1); }

/* ------------------------------------------------------------------ virtual memory */
typedef struct vreg { uint64_t base, size; struct vreg *next; } vreg_t;
uint64_t w64_vmem_live;
static vreg_t *g_vregs;
static pthread_mutex_t g_vmu = PTHREAD_MUTEX_INITIALIZER;

static void VirtualAlloc_(CPU *c)
{
    uint64_t addr = A(0), size = (A(1) + 0xFFF) & ~0xFFFull;
    uint32_t type = AU(2);
    if (addr) {
        /* commit inside an existing reservation: already readable/writable */
        pthread_mutex_lock(&g_vmu);
        for (vreg_t *r = g_vregs; r; r = r->next)
            if (addr >= r->base && addr < r->base + r->size) { pthread_mutex_unlock(&g_vmu); RET(addr & ~0xFFFull); }
        pthread_mutex_unlock(&g_vmu);
    }
    if (!(type & 0x3000)) RET(0);
    alloclog(c, "VirtualAlloc", (size_t)size);
    void *p;
    if (addr) {
        p = mmap((void *)(uintptr_t)addr, size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    } else if (size >= GRAN && va_memfd_on()) {
        p = arena_alloc((size_t)size);
        if (!p) p = MAP_FAILED;
    } else {
        /* Windows hands out regions on the 64 KB allocation granularity; Unity's allocators find
         * their block headers by masking pointers, so a 4 KB-aligned mmap makes regions overlap. */
        const uint64_t G = 0x10000;
        uint8_t *q = mmap(NULL, size + G, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        p = q;
        if (q != MAP_FAILED) {
            uint8_t *a = (uint8_t *)(((uintptr_t)q + G - 1) & ~(uintptr_t)(G - 1));
            if (a > q) munmap(q, (size_t)(a - q));
            if (a + size < q + size + G) munmap(a + size, (size_t)(q + size + G - (a + size)));
            p = a;
        }
    }
    if (p == MAP_FAILED) { w64_set_last_error(ERROR_NOT_ENOUGH_MEMORY); RET(0); }
    if (g_alloclog && g_alloclog != (size_t)-1 && size >= g_alloclog)
        w64_log("[alloc]   -> %p..%p type %#x", p, (void *)((uint8_t *)p + size), type);
    vreg_t *r = malloc(sizeof *r);
    r->base = (uint64_t)(uintptr_t)p; r->size = size;
    w64_vmem_live += size;
    pthread_mutex_lock(&g_vmu);
    r->next = g_vregs; g_vregs = r;
    pthread_mutex_unlock(&g_vmu);
    RET((uintptr_t)p);
}

static void VirtualFree_(CPU *c)
{
    uint64_t addr = A(0);
    uint32_t type = AU(2);
    if (!(type & 0x8000)) {                 /* MEM_DECOMMIT: zero the pages */
        uint64_t a0 = addr & ~0xFFFull;
        uint64_t sz = (A(1) + (addr - a0) + 0xFFF) & ~0xFFFull;
        if (sz) {
            if (in_arena((void *)(uintptr_t)a0)) {
                uint64_t off = g_arena_off + (a0 - (uint64_t)(uintptr_t)g_arena);
                fallocate(g_arena_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)off, (off_t)sz);
            } else {
                madvise((void *)(uintptr_t)a0, sz, MADV_DONTNEED);
            }
        }
        RET(1);
    }
    pthread_mutex_lock(&g_vmu);
    for (vreg_t **pp = &g_vregs; *pp; pp = &(*pp)->next)
        if ((*pp)->base == addr) {
            vreg_t *r = *pp; *pp = r->next;
            pthread_mutex_unlock(&g_vmu);
            if (in_arena((void *)(uintptr_t)r->base)) arena_free((void *)(uintptr_t)r->base, r->size);
            else munmap((void *)(uintptr_t)r->base, r->size);
            w64_vmem_live -= r->size;
            free(r);
            RET(1);
        }
    pthread_mutex_unlock(&g_vmu);
    RET(0);
}

/* All guest memory stays readable and writable (lifted code never executes guest pages), so a
 * protection change only has to report the previous protection. */
static void VirtualProtect_(CPU *c) { if (A(3)) wr32(A(3), 0x04 /* PAGE_READWRITE */); RET(1); }
/* VirtualQuery: fast path checks loaded modules and VirtualAlloc regions; fallback parses
 * /proc/self/maps (stack-bottom searches by Boehm GC need gaps to show up as MEM_FREE). */
static const char *parse_hex(const char *p, uint64_t *out)
{
    uint64_t v = 0;
    int any = 0;
    for (; *p; p++) {
        unsigned d;
        if (*p >= '0' && *p <= '9') d = (unsigned)(*p - '0');
        else if (*p >= 'a' && *p <= 'f') d = (unsigned)(*p - 'a' + 10);
        else if (*p >= 'A' && *p <= 'F') d = (unsigned)(*p - 'A' + 10);
        else break;
        v = (v << 4) | d;
        any = 1;
    }
    if (!any) return NULL;
    *out = v;
    return p;
}
static int maps_find(uint64_t a, uint64_t *lo, uint64_t *hi, int *rw)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return -1;
    char line[512];
    uint64_t prev_hi = 0, l, h;
    int r = 0;
    while (fgets(line, sizeof line, f)) {
        const char *p = parse_hex(line, &l);
        if (!p || *p != '-') continue;
        p = parse_hex(p + 1, &h);
        if (!p || *p != ' ') continue;
        p++;
        if (a < l) { *lo = prev_hi; *hi = l; r = 0; goto done; }     /* in the gap before this mapping */
        if (a < h) { *lo = l; *hi = h; *rw = (p[0] == 'r') | ((p[1] == 'w') << 1); r = 1; goto done; }
        prev_hi = h;
    }
    *lo = prev_hi; *hi = 0x800000000000ull; r = 0;
done:
    fclose(f);
    return r;
}
static void VirtualQuery_(CPU *c)                       /* MEMORY_BASIC_INFORMATION (48 bytes) */
{
    uint64_t a = A(0) & ~0xFFFull;
    uint8_t *mbi = AP(1);
    if (AU(2) < 48) RET(0);
    memset(mbi, 0, 48);
    uint64_t lo = 0, hi = 0, size, base;
    uint32_t state, prot, type;
    w64_module_t *m = w64_module_by_va(a);
    if (m) {
        state = 0x1000; prot = 0x04; type = 0x1000000;
        base = m->base; size = (m->base + m->size) - a;
    } else {
        int hit = 0;
        pthread_mutex_lock(&g_vmu);
        for (vreg_t *r = g_vregs; r; r = r->next)
            if (a >= r->base && a < r->base + r->size) { lo = r->base; hi = r->base + r->size; hit = 1; break; }
        pthread_mutex_unlock(&g_vmu);
        if (hit) {
            state = 0x1000; prot = 0x04; type = 0x20000;
            base = lo; size = hi - a;
        } else {
            int rw = 3, found = maps_find(a, &lo, &hi, &rw);
            if (found == 1) {
                state = 0x1000;                                   /* MEM_COMMIT */
                prot = (rw & 2) ? 0x04 : (rw & 1) ? 0x02 : 0x01;  /* READWRITE / READONLY / NOACCESS */
                type = 0x20000;                                   /* MEM_PRIVATE */
                base = lo;
                size = hi - a;
            } else {
                state = 0x10000; prot = 0x01; type = 0;           /* MEM_FREE */
                base = 0;
                size = hi > a ? hi - a : 0x1000;
            }
        }
    }
    memcpy(mbi, &a, 8); memcpy(mbi + 8, &base, 8); memcpy(mbi + 16, &prot, 4);
    memcpy(mbi + 24, &size, 8); memcpy(mbi + 32, &state, 4); memcpy(mbi + 36, &prot, 4); memcpy(mbi + 40, &type, 4);
    RET(48);
}

/* ------------------------------------------------------------------ spin backoff */
/* Staggered spin backoff shared by CS/SRW/event waits: the first 8 retries
 * are a bare re-check (the holder is usually running on another core and
 * releases within nanoseconds; a yield hint that early only delays the
 * re-check), then 1 yield hint per retry, then 4. Iteration counts and
 * the futex fallback are unchanged -- this only stops contenders from
 * hammering the lock cache line / burning a big core while waiting.
 * Contention counters are touched only on the contended path (never on
 * uncontended acquire) and surface in the profiler [sys] line, next to
 * the CPU-frequency/thermal snapshot that already lives there. */
static inline void spin_backoff(int spin)
{
    if (spin < 8) return;
    int n = spin < 32 ? 1 : 4;
    while (n--) w64_cpu_relax();
}
/* HP_SPIN32=1 (hp_sched.h item 3): cap contended spin at 32 retries
 * before the existing futex fallback. Parsed once; legacy limits are
 * passed in so default behaviour is exactly the old constants. */
static int spin_limit(int legacy)
{
    static _Atomic int on = -1;
    int v = atomic_load_explicit(&on, memory_order_relaxed);
    if (v < 0) {
        v = hp_sched_env_on(getenv("HP_SPIN32"));
        int expected = -1;
        if (atomic_compare_exchange_strong_explicit(&on, &expected, v,
                                                    memory_order_relaxed,
                                                    memory_order_relaxed))
            w64_log("[spin] cap=%s (HP_SPIN32=1 caps CS/SRW/event spin at 32 before futex; legacy CS/SRW=64 event=256/32)",
                    v ? "32" : "legacy");
        else
            v = expected;
    }
    return v ? 32 : legacy;
}
/* 10105: per-lock adaptive spin budget. 10106: OPT-IN
 * (HP_CS_SPIN_ADAPT=1 exactly); unset/0 = legacy fixed 64, the
 * 10104 behaviour -- in the 10105 log it was inert anyway
 * (HP_SPIN32 cap wins in spin_budget_get) with no proof of
 * lower ms. HP_SPIN32 cap still wins when opted in. A lock whose
 * contenders keep acquiring late in the spin grows its budget
 * (64 -> 512: futex wake latency on Android dwarfs a few
 * hundred yield-hint iterations when the holder is running);
 * a lock whose contenders keep falling to futex shrinks it
 * (512 -> 16: holder is not releasing soon, stop burning a
 * little core the holder may need). Semantics unchanged: spin
 * is only a delay before the same futex wait. */
static int spin_adapt_on(void)
{
    static _Atomic int on = -1;
    int v = atomic_load_explicit(&on, memory_order_relaxed);
    if (v < 0) {
        v = hp_sched_env_on(getenv("HP_CS_SPIN_ADAPT"));
        int expected = -1;
        if (atomic_compare_exchange_strong_explicit(
                &on, &expected, v, memory_order_relaxed,
                memory_order_relaxed))
            w64_log("[spin] adaptive per-lock budget %s (default off/legacy; HP_CS_SPIN_ADAPT=1 opts in; HP_SPIN32 cap wins)",
                    v ? "on 16..512" : "off");
        else
            v = expected;
    }
    return v;
}
static int spin_budget_get(_Atomic uint32_t *budget)
{
    /* 10107 (audit M3, provably neutral cleanup): read each cached
     * gate once. Both values are immutable after first parse, so
     * the returned budget is identical in every case; the old code
     * loaded spin_limit(64) up to twice per contended enter. */
    int adapt = spin_adapt_on();
    int limit = spin_limit(64);
    if (!adapt || limit == 32)
        return limit;
    uint32_t b = atomic_load_explicit(budget, memory_order_relaxed);
    return b ? (int)b : 64;
}
static void spin_budget_note(_Atomic uint32_t *budget, int iters,
                             int acquired)
{
    if (!spin_adapt_on()) return;
    uint32_t b = atomic_load_explicit(budget, memory_order_relaxed);
    if (!b) b = 64;
    uint32_t nb = b;
    if (acquired && iters > (int)(b / 2) && b < 512) nb = b * 2;
    else if (!acquired && b > 16) nb = b / 2;
    if (nb != b)
        atomic_store_explicit(budget, nb, memory_order_relaxed);
}
/* wave12 item 4: one counter per cache line. These are incremented by
 * contended threads on different cores/clusters (CS vs SRW vs event,
 * acquire vs futex fallback); packed 8-byte neighbours false-shared
 * one line, so a CS contention bump invalidated the SRW/event
 * counters on every other core. Host-only, 384 B total. */
static hp_w12_counter64_t g_spin_cs_acq, g_spin_cs_futex;
static hp_w12_counter64_t g_spin_srw_acq, g_spin_srw_futex;
static hp_w12_counter64_t g_spin_ev_acq, g_spin_ev_futex;
void w64_spin_stats(uint64_t out[6])
{
    out[0] = atomic_load_explicit(&g_spin_cs_acq.v, memory_order_relaxed);
    out[1] = atomic_load_explicit(&g_spin_cs_futex.v, memory_order_relaxed);
    out[2] = atomic_load_explicit(&g_spin_srw_acq.v, memory_order_relaxed);
    out[3] = atomic_load_explicit(&g_spin_srw_futex.v, memory_order_relaxed);
    out[4] = atomic_load_explicit(&g_spin_ev_acq.v, memory_order_relaxed);
    out[5] = atomic_load_explicit(&g_spin_ev_futex.v, memory_order_relaxed);
}

/* ------------------------------------------------------------------ critical sections */
/* 10105: per-lock CS/SRW contention dump, called from the
 * profiler [sys] snapshot (core.c). Totals + top contended
 * locks (guest address) so the next optimisation targets a
 * named lock instead of a family average. Plain/atomic relaxed
 * reads: telemetry, never logic. 10106: OPT-IN
 * (HP_CS_STATS=1 exactly); unset/0 silences the dump AND gates
 * every per-lock counter increment below, the 10104 behaviour
 * -- instrumentation with atomics and no proof of lower ms
 * does not stay default. The pre-existing global g_spin_*
 * counters (w64_spin_stats) are not gated: they predate 10105
 * and other [sys] consumers read them.
 *
 * 10110 (weeks plan item 1, measurement only): the 10105 dump
 * counted contended/spin/futex/recursive but had no entry
 * denominator and no wait TIME, so it could not answer
 * "dispute vs repeated call" nor convert contention to ms.
 * Added, all behind the same HP_CS_STATS=1 gate (exported by
 * Re7Activity from the perf_log toggle, default OFF;
 * debug.re7recomp.env HP_CS_STATS=0/1 wins natively):
 * per-lock entries (CS total; SRW split exclusive/shared),
 * try_fail, wait_ns (spin+futex, contended path only) and
 * futex_ns (the slept subset), window deltas in the dump and
 * top locks ranked by wait time. Guest semantics unchanged:
 * counters/clock reads only, no spin/futex behaviour change.
 * OFF cost: one __thread load + predictable branch per enter
 * (cs_stats_on_fast), no atomic RMW, no clock read. ON cost:
 * 29f samples the CS `entries` 1 in every 8 enters per thread
 * (per-thread counter indexed by the guest tid in a static array,
 * no TLS: on Android a __thread access is a TLSDESC call, more
 * expensive than the RMW it replaces; the 8th enter adds 8 to the
 * CS being entered, so each lock gets its share in expectation and
 * entries is an estimate, a multiple of 8 per thread, remainder up
 * to 7 never flushed). SRW entries_x/entries_s stay exact (1 per
 * call, as before 29f). contended, futex, wait_ns, recursive and
 * try_fail stay exact. That drops the per-enter atomic RMW on the
 * CS stats line for 7 of 8 enters; contended enters still pay 2-3
 * monotonic clock reads. Ratios and wait-ms are the product, FPS
 * in a stats session is NOT comparable to a stats-off session. */
static int cs_stats_on(void)
{
    static _Atomic int on = -1;
    int v = atomic_load_explicit(&on, memory_order_relaxed);
    if (v < 0) {
        v = hp_sched_env_on(getenv("HP_CS_STATS"));
        int expected = -1;
        if (!atomic_compare_exchange_strong_explicit(
                &on, &expected, v, memory_order_relaxed,
                memory_order_relaxed))
            v = expected;
        else if (v)
            w64_log("[cs-stats] on (HP_CS_STATS=1 opt-in; CS entries sampled 1/8 per thread x8 = estimate, SRW entries_x/entries_s exact, contended/wait-time exact; dump with [sys]; measurement session FPS is not comparable to stats-off)");
    }
    return v;
}
/* Hot-path gate: the env value is immutable after first parse
 * (cs_stats_on caches globally), so a process-wide relaxed load is
 * exact and avoids the per-access TLSDESC resolver call that a
 * __thread cache costs on Android. */
static inline int cs_stats_on_fast(void)
{
    static int on = -1;
    int v = __atomic_load_n(&on, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0)) {
        int want = cs_stats_on();
        int expected = -1;
        if (!__atomic_compare_exchange_n(&on, &expected, want, 0,
                                         __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            v = expected;
        else
            v = want;
    }
    return v;
}
/* 29f: per-thread sampling counter for the CS `entries` estimate,
 * stats path only. Indexed by the guest tid (me) that cs_enter
 * already receives: runtime tids step by 4 from 0x1000, so
 * (me >> 2) & 255 gives 256 threads their own 64-byte slot (no
 * false sharing between cores); a 52-thread session has no
 * collision, and if two ever share a slot the worst case is a
 * skewed estimate, never corruption. Atomic because me == 0 (no
 * TEB) maps every such thread to slot 0. No TLS: on Android
 * (-fPIC, dlopened libmain.so) a __thread access compiles to a
 * TLSDESC resolver call, costlier than the RMW it replaces. The
 * 8th enter of a thread adds 8 to the CS it is entering right
 * now, so entries is an estimate (multiple of 8 per thread,
 * remainder of up to 7 enters per thread never flushed). */
static _Atomic uint32_t g_cs_n[256][16]; /* 16 KB, 64 B per slot */
static inline int cs_stats_sample(uint64_t me)
{
    return (atomic_fetch_add_explicit(&g_cs_n[(me >> 2) & 255u][0], 1,
                                      memory_order_relaxed) & 7u) == 0;
}
/* 10119 [cs-stats] leave sampling (stats on only): same per-thread
 * 1/8 scheme as cs_stats_sample, own counter so the `entries`
 * estimate is untouched. Slot: [0]=leave counter, [1]=guest tid
 * low 32 bits, [2]=host ktid (read once when the slot changes
 * owner). 256 slots x 64 B, same shape as g_cs_n. */
static _Atomic uint32_t g_cs_lv[256][16];
static inline int cs_leave_sample(uint64_t me)
{
    uint32_t s = (uint32_t)((me >> 2) & 255u);
    uint32_t c = atomic_fetch_add_explicit(&g_cs_lv[s][0], 1,
                                           memory_order_relaxed);
    if (atomic_load_explicit(&g_cs_lv[s][1], memory_order_relaxed) != (uint32_t)me ||
        !atomic_load_explicit(&g_cs_lv[s][2], memory_order_relaxed)) {
        atomic_store_explicit(&g_cs_lv[s][2],
                              (uint32_t)syscall(SYS_gettid),
                              memory_order_relaxed);
        atomic_store_explicit(&g_cs_lv[s][1], (uint32_t)me,
                              memory_order_relaxed);
    }
    return (c & 7u) == 0;
}
/* Monotonic ns for contended-wait timing (stats path only). */
static inline uint64_t lock_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
/* Record one contended acquire: total wait since the first
 * failed CAS (t0) and, when the enter fell to futex
 * (t_futex != 0), the slept subset. Called only when stats
 * are on and only on the contended path. */
static inline void lock_stats_note_wait(_Atomic uint64_t *wait_ns,
                                        _Atomic uint64_t *futex_ns,
                                        uint64_t t0, uint64_t t_futex)
{
    uint64_t now = lock_now_ns();
    if (now > t0)
        atomic_fetch_add_explicit(wait_ns, now - t0,
                                  memory_order_relaxed);
    if (t_futex && now > t_futex)
        atomic_fetch_add_explicit(futex_ns, now - t_futex,
                                  memory_order_relaxed);
}
/* ---- mapa do peso (10112): wait-by-type measurement ----
 * Behind the existing perf_log telemetry gate: the launcher
 * exports HP_SUPERLOG=1/0 from the "Log de telemetria" toggle
 * (default OFF; debug.re7recomp.env wins natively, same contract
 * as HP_CS_STATS). OFF cost at each wait entry point below: one
 * __thread load + predictable branch, no atomic RMW, no clock
 * read, guest semantics bit-identical. ON cost by design: one
 * relaxed atomic increment per wait call (shared line per
 * category) plus, on 1-in-64 calls per thread/category, two
 * monotonic clock reads -- never a clock per call on a polling
 * path. Lock wait and yield are NOT re-counted here: the snapshot
 * (hp_waitmap_snapshot, after w64_yield_backoff) reads the
 * existing [cs-stats] registries and wave12/worker-yield counters,
 * so the mapa can never disagree with those dumps. Categories and
 * the snapshot struct live in hp_superlog.h. */
static _Atomic uint64_t g_wm_calls[HP_WM_N];
static _Atomic uint64_t g_wm_sampled_n[HP_WM_N];
static _Atomic uint64_t g_wm_sampled_ns[HP_WM_N];
static _Atomic uint64_t g_wm_sleep_req_ms;
static _Atomic uint64_t g_wm_sleep_inf_calls;
static inline int wm_on_fast(void)
{
    static int on = -1;
    int v = __atomic_load_n(&on, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0)) {
        int want = hp_sl_env_on();
        int expected = -1;
        if (!__atomic_compare_exchange_n(&on, &expected, want, 0,
                                         __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            v = expected;
        else
            v = want;
    }
    return v;
}
/* Begin one wait call: counts it and returns the sample start
 * timestamp when this call is the 1-in-64 timed sample, else 0.
 * Returns 0 immediately when telemetry is off. */
static inline uint64_t wm_begin(int cat)
{
    if (!wm_on_fast())
        return 0;
    atomic_fetch_add_explicit(&g_wm_calls[cat], 1,
                              memory_order_relaxed);
    static __thread uint32_t seq[HP_WM_N];
    return ((++seq[cat] & 63u) == 0) ? lock_now_ns() : 0;
}
static inline void wm_end(int cat, uint64_t t0)
{
    if (!t0)
        return;
    uint64_t now = lock_now_ns();
    atomic_fetch_add_explicit(&g_wm_sampled_n[cat], 1,
                              memory_order_relaxed);
    if (now > t0)
        atomic_fetch_add_explicit(&g_wm_sampled_ns[cat], now - t0,
                                  memory_order_relaxed);
}

/* Lock-free 3-state atomic + Linux futex recursive CRITICAL_SECTION (Ulrich Drepper protocol:
 * 0 = unlocked, 1 = locked uncontended, 2 = locked with waiters). Uncontended Enter/Leave costs
 * 1 atomic op with zero pthread_mutex_lock overhead, plus a short 64-yield spin on contention.
 * CRITICAL_SECTION (40 bytes): DebugInfo slot holds cs_lock_t*, RecursionCount (+0xC) and
 * OwningThread (+0x10) mirrored for guest code that peeks. */
/* Hot fields in the first 64-byte cache line: distinct
 * CRITICAL_SECTIONs allocated back-to-back must not false-share
 * it (state is CASed/spun on by contenders on other cores).
 * 10110 stats fields (entries/wait_ns/futex_ns/try_fail) live
 * in a second line so the sampled entries RMW (stats on only,
 * 29f: 1 in 8 enters per thread adds 8 to entries) never bounces
 * the state line; sizeof rounds to 128.
 * Allocation is host-only (guest sees only the pointer in the
 * DebugInfo slot), so the size change is guest-invisible. */
typedef struct {
    _Alignas(64) _Atomic uint32_t state;
    _Atomic uint32_t spin_budget; /* 10105 adaptive spin, 0 = 64 */
    _Atomic uint64_t owner;
    uint32_t rec;
    uint32_t recursive;           /* owner-written plain counter */
    uint64_t guest_cs;            /* for the [cs-stats] dump */
    _Atomic uint64_t contended;   /* enters that missed first CAS */
    _Atomic uint64_t spin_iters;  /* total spin iterations spent */
    _Atomic uint64_t futex_waits; /* enters that fell to futex */
    _Atomic uint64_t spin_acq;    /* enters acquired inside spin */
    /* second line: 10110 dispute measurement (stats on only) */
    _Atomic uint64_t entries;     /* Enter calls, 29f sampled 1/8 (x8) */
    _Atomic uint64_t wait_ns;     /* contended spin+futex wait total */
    _Atomic uint64_t futex_ns;    /* slept subset of wait_ns */
    _Atomic uint64_t try_fail;    /* TryEnter calls that failed */
    _Atomic uint64_t wakes;       /* 10119 leave wakes (state was 2) */
    _Atomic uint64_t leaves;      /* 10119 Leave calls, sampled 1/8 (x8) */
} cs_lock_t;
_Static_assert(sizeof(cs_lock_t) == 128, "cs_lock_t: hot line + stats line");
static pthread_mutex_t g_cs_init_mu = PTHREAD_MUTEX_INITIALIZER;
/* 10105 [cs-stats] registry: every allocated CS lock, removed
 * on DeleteCriticalSection before free. Overflow only loses
 * dump coverage, never correctness. */
#define CS_REG_N 8192
static cs_lock_t *g_cs_reg[CS_REG_N];
static int g_cs_reg_n, g_cs_reg_overflow;
/* 10116 (secao 28a): the one-time allocation moved out of line
 * (cold). The inline fast path is exactly the single acquire load
 * the old cs_lock_of did first, so Enter/LeaveCriticalSection
 * (33.5% of all HLE fast boundaries in the 03:12 log) no longer
 * pay a call + 32-byte frame just to read the pointer. Same
 * mutex, same registry, same release store; NULL and ~0 still
 * take the slow path. */
static __attribute__((noinline, cold)) cs_lock_t *cs_lock_of_slow(uint64_t cs)
{
    pthread_mutex_lock(&g_cs_init_mu);
    cs_lock_t *m = (cs_lock_t *)(uintptr_t)rd64(cs);
    if (!m || (uint64_t)(uintptr_t)m == ~0ull) {
        if (posix_memalign((void **)&m, 64, sizeof *m) != 0) m = calloc(1, sizeof *m);
        else memset(m, 0, sizeof *m);
        if (!m) { pthread_mutex_unlock(&g_cs_init_mu); oom_abort("critical-section lock"); }
        m->guest_cs = cs;
        if (g_cs_reg_n < CS_REG_N) g_cs_reg[g_cs_reg_n++] = m;
        else g_cs_reg_overflow++;
        __atomic_store_n((uint64_t *)(uintptr_t)cs, (uint64_t)(uintptr_t)m, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_cs_init_mu);
    return m;
}
static inline cs_lock_t *cs_lock_of(uint64_t cs)
{
    cs_lock_t *m = (cs_lock_t *)(uintptr_t)__atomic_load_n((uint64_t *)(uintptr_t)cs, __ATOMIC_ACQUIRE);
    if (__builtin_expect(m != NULL && (uint64_t)(uintptr_t)m != ~0ull, 1)) return m;
    return cs_lock_of_slow(cs);
}
/* 10116 (secao 28a): contended path out of line (cold). Only the
 * first failed CAS gets here, so the inline enter keeps just the
 * recursive check and the one uncontended CAS; the spin/futex body
 * and its frame stay out of every caller. Order of counters is the
 * same as before (entries first, then contended). */
static __attribute__((noinline, cold)) void cs_enter_slow(cs_lock_t *m, uint64_t me, int stats)
{
    /* Contended: dispute measurement starts here (stats only).
     * t0 is taken after the first failed CAS, so wait_ns is the
     * spin+futex wait, never the uncontended fast path. */
    uint64_t t0 = stats ? lock_now_ns() : 0;
    if (stats)
        atomic_fetch_add_explicit(&m->contended, 1, memory_order_relaxed);
    for (int spin = 0, lim = spin_budget_get(&m->spin_budget);
         spin < lim; spin++) {
        if (atomic_load_explicit(&m->state, memory_order_relaxed) == 0) {
            uint32_t zero = 0;
            if (atomic_compare_exchange_weak_explicit(
                    &m->state, &zero, 1, memory_order_acquire, memory_order_relaxed)) {
                atomic_store_explicit(&m->owner, me, memory_order_relaxed);
                m->rec = 1;
                atomic_fetch_add_explicit(&g_spin_cs_acq.v, 1, memory_order_relaxed);
                if (stats) {
                    atomic_fetch_add_explicit(&m->spin_acq, 1, memory_order_relaxed);
                    atomic_fetch_add_explicit(&m->spin_iters, (uint64_t)spin,
                                              memory_order_relaxed);
                    lock_stats_note_wait(&m->wait_ns, &m->futex_ns, t0, 0);
                }
                spin_budget_note(&m->spin_budget, spin, 1);
                return;
            }
        }
        spin_backoff(spin);
    }
    atomic_fetch_add_explicit(&g_spin_cs_futex.v, 1, memory_order_relaxed);
    if (stats)
        atomic_fetch_add_explicit(&m->futex_waits, 1, memory_order_relaxed);
    spin_budget_note(&m->spin_budget, 0, 0);
    uint64_t t_futex = stats ? lock_now_ns() : 0;
    uint32_t prev = atomic_exchange_explicit(&m->state, 2, memory_order_acquire);
    while (prev != 0) {
        syscall(SYS_futex, (uint32_t *)&m->state, FUTEX_WAIT_PRIVATE, 2, NULL, NULL, 0);
        prev = atomic_exchange_explicit(&m->state, 2, memory_order_acquire);
    }
    atomic_store_explicit(&m->owner, me, memory_order_relaxed);
    m->rec = 1;
    if (stats)
        lock_stats_note_wait(&m->wait_ns, &m->futex_ns, t0, t_futex);
}
static inline void cs_enter(cs_lock_t *m, uint64_t me)
{
    int stats = cs_stats_on_fast();
    if (stats && cs_stats_sample(me))
        atomic_fetch_add_explicit(&m->entries, 8, memory_order_relaxed);
    /* 10107 (audit B6): me == 0 (no TEB / guest-zeroed tid) must
     * not match a free lock's owner == 0 and "enter" recursively
     * without acquiring anything. */
    if (__builtin_expect(me && atomic_load_explicit(&m->owner, memory_order_relaxed) == me, 0)) {
        m->rec++;
        if (stats) m->recursive++;
        return;
    }
    uint32_t zero = 0;
    if (__builtin_expect(atomic_compare_exchange_strong_explicit(
            &m->state, &zero, 1, memory_order_acquire, memory_order_relaxed), 1)) {
        atomic_store_explicit(&m->owner, me, memory_order_relaxed);
        m->rec = 1;
        return;
    }
    cs_enter_slow(m, me, stats);
}
static inline int cs_tryenter(cs_lock_t *m, uint64_t me)
{
    if (me && atomic_load_explicit(&m->owner, memory_order_relaxed) == me) {
        m->rec++;
        if (cs_stats_on_fast()) m->recursive++;
        return 1;
    }
    uint32_t zero = 0;
    if (atomic_compare_exchange_strong_explicit(
            &m->state, &zero, 1, memory_order_acquire, memory_order_relaxed)) {
        atomic_store_explicit(&m->owner, me, memory_order_relaxed);
        m->rec = 1;
        return 1;
    }
    /* A failed try is dispute evidence without a wait (polling
     * guests show up here); stats only, semantics unchanged. */
    if (cs_stats_on_fast())
        atomic_fetch_add_explicit(&m->try_fail, 1, memory_order_relaxed);
    return 0;
}
static __attribute__((noinline, cold)) void cs_leave_wake(cs_lock_t *m)
{
    syscall(SYS_futex, (uint32_t *)&m->state, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
}
static inline void cs_leave(cs_lock_t *m)
{
    if (__builtin_expect(m->rec > 1, 0)) {
        m->rec--;
        return;
    }
    m->rec = 0;
    atomic_store_explicit(&m->owner, 0, memory_order_relaxed);
    if (__builtin_expect(atomic_exchange_explicit(&m->state, 0, memory_order_release) == 2, 0)) {
        if (cs_stats_on_fast())
            atomic_fetch_add_explicit(&m->wakes, 1, memory_order_relaxed);
        cs_leave_wake(m);
    }
}
static void InitializeCriticalSection_(CPU *c) { memset(AP(0), 0, 40); cs_lock_of(A(0)); RETV(); }
static void InitializeCriticalSectionAndSpinCount_(CPU *c) { memset(AP(0), 0, 40); cs_lock_of(A(0)); RET(1); }
static void InitializeCriticalSectionEx_(CPU *c) { memset(AP(0), 0, 40); cs_lock_of(A(0)); RET(1); }
/* 10104: caller passes the guest tid (the SeCpu bridge reads it
 * from gs_base+TEB_TID, no cross-TU call + __thread load; the
 * slow entry point passes w64_thread_id()). Recursive enter
 * (rec > 1) skips rewriting OwningThread: it already holds me
 * from the first enter, matching RtlEnterCriticalSection, and
 * saves a store to the guest CS cache line on the hottest
 * recursive path. RecursionCount mirror is still written. */
void w64_cs_enter_fast(uint64_t cs, uint64_t me)
{
    cs_lock_t *m = cs_lock_of(cs);
    cs_enter(m, me);
    wr32(cs + 0xC, m->rec);
    if (m->rec <= 1) wr64(cs + 0x10, me);
}
void w64_cs_leave_fast(uint64_t cs)
{
    cs_lock_t *m = cs_lock_of(cs);
    if (cs_stats_on_fast()) {
        if (cs_leave_sample(w64_thread_id()))
            atomic_fetch_add_explicit(&m->leaves, 8, memory_order_relaxed);
    }
    uint32_t r = m->rec;
    wr32(cs + 0xC, r > 0 ? r - 1 : 0);
    if (r <= 1) wr64(cs + 0x10, 0);
    cs_leave(m);
}
/* HLE extra fast path: mirrors TryEnterCriticalSection_ exactly
 * (guest-visible RecursionCount/OwningThread mirrors included). */
int w64_cs_tryenter_fast(uint64_t cs, uint64_t me)
{
    cs_lock_t *m = cs_lock_of(cs);
    if (!cs_tryenter(m, me)) return 0;
    wr32(cs + 0xC, m->rec);
    if (m->rec <= 1) wr64(cs + 0x10, me);
    return 1;
}
static void EnterCriticalSection_(CPU *c)
{
    w64_cs_enter_fast(A(0), w64_thread_id());
    RETV();
}
static void TryEnterCriticalSection_(CPU *c)
{
    RET(w64_cs_tryenter_fast(A(0), w64_thread_id()));
}
static void LeaveCriticalSection_(CPU *c)
{
    w64_cs_leave_fast(A(0));
    RETV();
}
static void DeleteCriticalSection_(CPU *c)
{
    cs_lock_t *m = (cs_lock_t *)(uintptr_t)rd64(A(0));
    if (m && (uint64_t)(uintptr_t)m != ~0ull) {
        pthread_mutex_lock(&g_cs_init_mu);
        for (int i = 0; i < g_cs_reg_n; i++)
            if (g_cs_reg[i] == m) {
                g_cs_reg[i] = g_cs_reg[--g_cs_reg_n];
                break;
            }
        pthread_mutex_unlock(&g_cs_init_mu);
        free(m);
    }
    wr64(A(0), 0);
    RETV();
}

/* ------------------------------------------------------------------ SRW locks + condition variables */
/* Lock-free atomic + Linux futex SRW lock: uncontended Acquire/Release costs 1 atomic CAS/store
 * with zero pthread_mutex overhead and zero spurious FUTEX_WAKE broadcasts.
 * state layout: 0 = unlocked, SRW_WRITER = exclusive lock, 1..0x3FFFFFFF = shared reader count. */
#define SRW_WRITER 0x80000000u
/* Hot fields in the first cache line, 10110 stats in a second
 * line, same reasoning as cs_lock_t. */
typedef struct {
    _Alignas(64) _Atomic uint32_t state;
    _Atomic uint32_t waiters;   /* threads entering/in FUTEX_WAIT(&state, ...) */
    _Atomic uint32_t wwait;     /* writers waiting to acquire (writer preference) */
    _Atomic uint32_t spin_budget; /* 10105 adaptive spin, 0 = 64 */
    uint64_t guest;             /* for the [cs-stats] dump */
    _Atomic uint64_t contended;
    _Atomic uint64_t spin_iters;
    _Atomic uint64_t futex_waits;
    _Atomic uint64_t spin_acq;
    uint64_t _pad;                /* keep stats on the second line */
    _Atomic uint64_t entries_x;   /* AcquireSRWLockExclusive calls */
    _Atomic uint64_t entries_s;   /* AcquireSRWLockShared calls */
    _Atomic uint64_t wait_ns;     /* contended spin+futex wait total */
    _Atomic uint64_t futex_ns;    /* slept subset of wait_ns */
    _Atomic uint64_t try_fail;    /* TryAcquire calls that failed */
} srw_t;
#define SRW_REG_N 4096
static srw_t *g_srw_reg[SRW_REG_N];
static int g_srw_reg_n, g_srw_reg_overflow;
_Static_assert(sizeof(srw_t) == 128, "srw_t: hot line + stats line");
/* waiters: threads between taking cv->m and leaving the wait loop
 * (SleepConditionVariableSRW_/CS_). Maintained always (relaxed RMW
 * on the wait path only, never on the wake path when stats are
 * off); read only by the 10119 wake probe below. */
typedef struct {
    pthread_mutex_t m;
    pthread_cond_t cv;
    uint64_t seq;
    _Atomic uint32_t waiters;
    /* 10120: guest handle (the address InitializeConditionVariable
     * was called on), so the d_cvaddr probe can print the game's
     * address instead of the host heap pointer. Set once in
     * cond_of before the pointer is published. */
    uint64_t guest;
} cond_t;
/* 10119 [cs-stats] condvar wake probe (only with HP_CS_STATS=1):
 * counts wakes and how many found a waiter registered, and on 1 in
 * 64 wakes times lock(cv->m), signal/broadcast and unlock
 * separately (plus the worst sample of each, to spot preemption).
 * OFF: w64_wake_cv_fast/w64_wake_all_cv_fast take the same
 * cs_stats_on_fast() gate as the rest of the stats and run the
 * original three calls unchanged. */
static _Atomic uint64_t g_cvw_calls, g_cvw_has_waiter, g_cvw_sampled;
static _Atomic uint64_t g_cvw_ns_lock, g_cvw_ns_sig, g_cvw_ns_unlock;
static _Atomic uint64_t g_cvw_max_lock, g_cvw_max_sig, g_cvw_max_unlock,
                       g_cvw_max_tot;
static inline void cvwake_max(_Atomic uint64_t *p, uint64_t v)
{
    uint64_t cur = atomic_load_explicit(p, memory_order_relaxed);
    while (v > cur &&
           !atomic_compare_exchange_weak_explicit(p, &cur, v,
                                                  memory_order_relaxed,
                                                  memory_order_relaxed)) {
    }
}
/* 10120 [cs-stats] d_cv2 (only with HP_CS_STATS=1): splits single vs
 * broadcast wakes (all_waiters sums cv->waiters read at each
 * broadcast) and ranks wakes by caller ktid and by cond_t pointer.
 * The ktid and cv tables keep their tags for the whole session and
 * only the counters are zeroed by each dump. The wait path is not
 * touched. OFF: none of this is called. */
#define CVW_TID_SLOTS 256
#define CVW_TID_PROBE 16
#define CVW_CV_SLOTS  1024
#define CVW_CV_PROBE  32
static _Atomic uint64_t g_cvw_all_calls, g_cvw_all_waiters;
static _Atomic uint64_t g_cvw_tid_drop, g_cvw_cv_drop;
static _Atomic uint64_t g_cond_alloc;   /* cond_t created by cond_of */
typedef struct {
    _Atomic uint32_t ktid;      /* 0 = free */
    _Atomic uint64_t n, all_n;  /* single wakes, broadcast wakes */
} cvw_tid_t;
static cvw_tid_t g_cvw_tid[CVW_TID_SLOTS];
typedef struct {
    _Atomic(uintptr_t) cv;      /* 0 = free; cond_of never frees */
    _Atomic uint64_t n, all_n;
} cvw_cv_t;
static cvw_cv_t g_cvw_cv[CVW_CV_SLOTS];
static inline uint32_t cvw_cur_ktid(void)
{
    static __thread uint32_t t;
    if (!t) t = (uint32_t)syscall(SYS_gettid);
    return t;
}
static __attribute__((noinline)) void cvw_note_caller(cond_t *cv, int all)
{
    /* Same open-addressing scheme as the cv table: tags stay for
     * the session, a slot whose tag differs is skipped (tid_drop /
     * cv_drop count the wakes that found no slot). */
    uint32_t kt = cvw_cur_ktid();
    size_t th = (size_t)(((uint64_t)kt * 0x9E3779B97F4A7C15ull) >> 56)
                & (CVW_TID_SLOTS - 1);
    int placed = 0;
    for (int p = 0; p < CVW_TID_PROBE; p++) {
        cvw_tid_t *ts = &g_cvw_tid[(th + (size_t)p) & (CVW_TID_SLOTS - 1)];
        uint32_t cur = atomic_load_explicit(&ts->ktid, memory_order_relaxed);
        if (cur == 0) {
            uint32_t z = 0;
            if (atomic_compare_exchange_strong_explicit(&ts->ktid, &z, kt,
                                                        memory_order_relaxed,
                                                        memory_order_relaxed))
                cur = kt;
            else
                cur = z;
        }
        if (cur == kt) {
            if (all)
                atomic_fetch_add_explicit(&ts->all_n, 1, memory_order_relaxed);
            else
                atomic_fetch_add_explicit(&ts->n, 1, memory_order_relaxed);
            placed = 1;
            break;
        }
    }
    if (!placed)
        atomic_fetch_add_explicit(&g_cvw_tid_drop, 1, memory_order_relaxed);
    /* Tag on the guest handle when known (cond_of always sets it
     * before publishing), so d_cvaddr prints an address the game
     * uses; the host pointer is only a fallback. */
    uintptr_t key = cv->guest ? (uintptr_t)cv->guest : (uintptr_t)cv;
    size_t h = (size_t)(((uint64_t)key >> 4) * 0x9E3779B97F4A7C15ull >> 54)
               & (CVW_CV_SLOTS - 1);
    for (int p = 0; p < CVW_CV_PROBE; p++) {
        cvw_cv_t *e = &g_cvw_cv[(h + (size_t)p) & (CVW_CV_SLOTS - 1)];
        uintptr_t ec = atomic_load_explicit(&e->cv, memory_order_relaxed);
        if (ec == 0) {
            uintptr_t z = 0;
            if (atomic_compare_exchange_strong_explicit(&e->cv, &z, key,
                                                        memory_order_relaxed,
                                                        memory_order_relaxed))
                ec = key;
            else
                ec = z;
        }
        if (ec == key) {
            if (all)
                atomic_fetch_add_explicit(&e->all_n, 1, memory_order_relaxed);
            else
                atomic_fetch_add_explicit(&e->n, 1, memory_order_relaxed);
            return;
        }
    }
    atomic_fetch_add_explicit(&g_cvw_cv_drop, 1, memory_order_relaxed);
}
static void cvw_top3_push(uint64_t v, uint64_t a, uint64_t tag,
                          uint64_t top[3], uint64_t topa[3],
                          uint64_t topid[3])
{
    for (int k = 0; k < 3; k++)
        if (v > top[k]) {
            for (int j = 2; j > k; j--) {
                top[j] = top[j - 1];
                topa[j] = topa[j - 1];
                topid[j] = topid[j - 1];
            }
            top[k] = v;
            topa[k] = a;
            topid[k] = tag;
            return;
        }
}
static __attribute__((noinline)) void cvwake_stats_wake(cond_t *cv, int all)
{
    uint32_t w = atomic_load_explicit(&cv->waiters, memory_order_relaxed);
    int hw = w != 0;
    uint64_t n = atomic_fetch_add_explicit(&g_cvw_calls, 1,
                                           memory_order_relaxed);
    if (hw)
        atomic_fetch_add_explicit(&g_cvw_has_waiter, 1,
                                  memory_order_relaxed);
    if (all) {
        atomic_fetch_add_explicit(&g_cvw_all_calls, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_cvw_all_waiters, w, memory_order_relaxed);
    }
    cvw_note_caller(cv, all);
    if ((n & 63u) == 0) {
        uint64_t t0 = lock_now_ns();
        pthread_mutex_lock(&cv->m);
        uint64_t t1 = lock_now_ns();
        cv->seq++;
        if (all) pthread_cond_broadcast(&cv->cv);
        else pthread_cond_signal(&cv->cv);
        uint64_t t2 = lock_now_ns();
        pthread_mutex_unlock(&cv->m);
        uint64_t t3 = lock_now_ns();
        uint64_t dl = t1 - t0, ds = t2 - t1, du = t3 - t2;
        atomic_fetch_add_explicit(&g_cvw_sampled, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_cvw_ns_lock, dl, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_cvw_ns_sig, ds, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_cvw_ns_unlock, du, memory_order_relaxed);
        cvwake_max(&g_cvw_max_lock, dl);
        cvwake_max(&g_cvw_max_sig, ds);
        cvwake_max(&g_cvw_max_unlock, du);
        cvwake_max(&g_cvw_max_tot, t3 - t0);
        return;
    }
    pthread_mutex_lock(&cv->m);
    cv->seq++;
    if (all) pthread_cond_broadcast(&cv->cv);
    else pthread_cond_signal(&cv->cv);
    pthread_mutex_unlock(&cv->m);
}
static pthread_mutex_t g_lazy_mu = PTHREAD_MUTEX_INITIALIZER;

/* 10116 (secao 28b): same split as cs_lock_of (28a). The inline
 * fast path is the one acquire load srw_of already did first; the
 * allocation (and its 64-byte frame) is cold. Every SRW fast
 * wrapper (Acquire/ReleaseSRWLockShared/Exclusive, 5.1% of HLE
 * fast boundaries in the 03:12 log) previously paid bl srw_of +
 * frame just to read the pointer. */
static __attribute__((noinline, cold)) srw_t *srw_of_slow(uint64_t p)
{
    pthread_mutex_lock(&g_lazy_mu);
    srw_t *s = (srw_t *)(uintptr_t)rd64(p);
    if (!s) {
        if (posix_memalign((void **)&s, 64, sizeof *s) != 0) s = calloc(1, sizeof *s);
        else memset(s, 0, sizeof *s);
        if (!s) { pthread_mutex_unlock(&g_lazy_mu); oom_abort("SRW lock"); }
        s->guest = p;
        if (g_srw_reg_n < SRW_REG_N) g_srw_reg[g_srw_reg_n++] = s;
        else g_srw_reg_overflow++;
        __atomic_store_n((uint64_t *)(uintptr_t)p, (uint64_t)(uintptr_t)s, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_lazy_mu);
    return s;
}
static inline srw_t *srw_of(uint64_t p)
{
    srw_t *s = (srw_t *)(uintptr_t)__atomic_load_n((uint64_t *)(uintptr_t)p, __ATOMIC_ACQUIRE);
    if (__builtin_expect(s != NULL, 1)) return s;
    return srw_of_slow(p);
}
static cond_t *cond_of(uint64_t p)
{
    cond_t *s = (cond_t *)(uintptr_t)__atomic_load_n((uint64_t *)(uintptr_t)p, __ATOMIC_ACQUIRE);
    if (__builtin_expect(s != NULL, 1)) return s;
    pthread_mutex_lock(&g_lazy_mu);
    s = (cond_t *)(uintptr_t)rd64(p);
    if (!s) {
        s = calloc(1, sizeof *s);
        if (!s) { pthread_mutex_unlock(&g_lazy_mu); oom_abort("condition variable"); }
        pthread_mutex_init(&s->m, NULL);
        pthread_cond_init(&s->cv, NULL);
        s->guest = p;
        atomic_fetch_add_explicit(&g_cond_alloc, 1, memory_order_relaxed);
        __atomic_store_n((uint64_t *)(uintptr_t)p, (uint64_t)(uintptr_t)s, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_lazy_mu);
    return s;
}
/* 10116 (secao 28c): SRW contended paths moved out of line (cold),
 * same split as cs_enter (28a). AcquireSRWLockShared was 2.55% of
 * the HLE fast boundaries in the 03:12 log with only 172 contended
 * entries out of 265.7k in the whole session (0.06%), so the inline
 * body keeps just the shared fast CAS; the spin/futex loops, their
 * 64/80-byte frames and the stats clocks no longer ride in every
 * call. Counter order is unchanged (entries first, then contended). */
static __attribute__((noinline, cold)) void srw_lock_x_slow(srw_t *s, int stats)
{
    atomic_fetch_add_explicit(&s->wwait, 1, memory_order_relaxed);
    uint64_t t0 = stats ? lock_now_ns() : 0;
    if (stats)
        atomic_fetch_add_explicit(&s->contended, 1, memory_order_relaxed);
    for (int spin = 0, lim = spin_budget_get(&s->spin_budget);
         spin < lim; spin++) {
        /* Load first: CASing a held lock every retry just bounces the
         * cache line between contenders and delays the holder's release. */
        if (atomic_load_explicit(&s->state, memory_order_relaxed) == 0) {
            uint32_t z = 0;
            if (atomic_compare_exchange_weak_explicit(
                    &s->state, &z, SRW_WRITER, memory_order_acquire, memory_order_relaxed)) {
                atomic_fetch_sub_explicit(&s->wwait, 1, memory_order_relaxed);
                atomic_fetch_add_explicit(&g_spin_srw_acq.v, 1, memory_order_relaxed);
                if (stats) {
                    atomic_fetch_add_explicit(&s->spin_acq, 1, memory_order_relaxed);
                    atomic_fetch_add_explicit(&s->spin_iters, (uint64_t)spin,
                                              memory_order_relaxed);
                    lock_stats_note_wait(&s->wait_ns, &s->futex_ns, t0, 0);
                }
                spin_budget_note(&s->spin_budget, spin, 1);
                return;
            }
        }
        spin_backoff(spin);
    }
    atomic_fetch_add_explicit(&g_spin_srw_futex.v, 1, memory_order_relaxed);
    if (stats)
        atomic_fetch_add_explicit(&s->futex_waits, 1, memory_order_relaxed);
    spin_budget_note(&s->spin_budget, 0, 0);
    uint64_t t_futex = stats ? lock_now_ns() : 0;
    atomic_fetch_add_explicit(&s->waiters, 1, memory_order_seq_cst);
    for (;;) {
        uint32_t cur = atomic_load_explicit(&s->state, memory_order_acquire);
        if (cur == 0) {
            if (atomic_compare_exchange_weak_explicit(
                    &s->state, &cur, SRW_WRITER, memory_order_acquire, memory_order_relaxed)) {
                atomic_fetch_sub_explicit(&s->waiters, 1, memory_order_relaxed);
                atomic_fetch_sub_explicit(&s->wwait, 1, memory_order_relaxed);
                if (stats)
                    lock_stats_note_wait(&s->wait_ns, &s->futex_ns, t0, t_futex);
                return;
            }
            continue;
        }
        syscall(SYS_futex, (uint32_t *)&s->state, FUTEX_WAIT_PRIVATE, cur, NULL, NULL, 0);
    }
}
static inline void srw_lock_x(srw_t *s)
{
    int stats = cs_stats_on_fast();
    if (stats)
        atomic_fetch_add_explicit(&s->entries_x, 1, memory_order_relaxed);
    uint32_t z = 0;
    if (__builtin_expect(atomic_compare_exchange_strong_explicit(
            &s->state, &z, SRW_WRITER, memory_order_acquire, memory_order_relaxed), 1))
        return;
    srw_lock_x_slow(s, stats);
}
static __attribute__((noinline, cold)) void srw_lock_s_slow(srw_t *s, int stats)
{
    /* Note: a weak-CAS spurious failure in the inline fast path also
     * lands here and counts as contended (pre-existing 10105
     * semantics); wait_ns then measures the retry, which is the honest
     * cost either way. */
    uint64_t t0 = stats ? lock_now_ns() : 0;
    if (stats)
        atomic_fetch_add_explicit(&s->contended, 1, memory_order_relaxed);
    for (int spin = 0, lim = spin_budget_get(&s->spin_budget);
         spin < lim; spin++) {
        uint32_t cur = atomic_load_explicit(&s->state, memory_order_relaxed);
        if ((cur & SRW_WRITER) == 0 && atomic_load_explicit(&s->wwait, memory_order_relaxed) == 0) {
            if (atomic_compare_exchange_weak_explicit(
                    &s->state, &cur, cur + 1, memory_order_acquire, memory_order_relaxed)) {
                atomic_fetch_add_explicit(&g_spin_srw_acq.v, 1, memory_order_relaxed);
                if (stats) {
                    atomic_fetch_add_explicit(&s->spin_acq, 1, memory_order_relaxed);
                    atomic_fetch_add_explicit(&s->spin_iters, (uint64_t)spin,
                                              memory_order_relaxed);
                    lock_stats_note_wait(&s->wait_ns, &s->futex_ns, t0, 0);
                }
                spin_budget_note(&s->spin_budget, spin, 1);
                return;
            }
            continue;
        }
        spin_backoff(spin);
    }
    atomic_fetch_add_explicit(&g_spin_srw_futex.v, 1, memory_order_relaxed);
    if (stats)
        atomic_fetch_add_explicit(&s->futex_waits, 1, memory_order_relaxed);
    spin_budget_note(&s->spin_budget, 0, 0);
    uint64_t t_futex = stats ? lock_now_ns() : 0;
    atomic_fetch_add_explicit(&s->waiters, 1, memory_order_seq_cst);
    for (;;) {
        uint32_t cur = atomic_load_explicit(&s->state, memory_order_acquire);
        if ((cur & SRW_WRITER) == 0) {
            if (atomic_load_explicit(&s->wwait, memory_order_relaxed) == 0) {
                if (atomic_compare_exchange_weak_explicit(
                        &s->state, &cur, cur + 1, memory_order_acquire, memory_order_relaxed)) {
                    atomic_fetch_sub_explicit(&s->waiters, 1, memory_order_relaxed);
                    if (stats)
                        lock_stats_note_wait(&s->wait_ns, &s->futex_ns, t0, t_futex);
                    return;
                }
                continue;
            }
            /* Writer waiting while state==0: yield instead of FUTEX_WAIT(&state, 0) to avoid ABA. */
            if (cur == 0) {
                sched_yield();
                continue;
            }
        }
        syscall(SYS_futex, (uint32_t *)&s->state, FUTEX_WAIT_PRIVATE, cur, NULL, NULL, 0);
    }
}
static inline void srw_lock_s(srw_t *s)
{
    int stats = cs_stats_on_fast();
    if (stats)
        atomic_fetch_add_explicit(&s->entries_s, 1, memory_order_relaxed);
    uint32_t cur = atomic_load_explicit(&s->state, memory_order_relaxed);
    if (__builtin_expect((cur & SRW_WRITER) == 0 &&
                         atomic_load_explicit(&s->wwait, memory_order_relaxed) == 0, 1)) {
        if (__builtin_expect(atomic_compare_exchange_weak_explicit(
                &s->state, &cur, cur + 1, memory_order_acquire, memory_order_relaxed), 1))
            return;
    }
    srw_lock_s_slow(s, stats);
}
static void srw_unlock_x(srw_t *s)
{
    atomic_store_explicit(&s->state, 0, memory_order_release);
    atomic_thread_fence(memory_order_seq_cst);
    if (__builtin_expect(atomic_load_explicit(&s->waiters, memory_order_relaxed) != 0, 0))
        syscall(SYS_futex, (uint32_t *)&s->state, FUTEX_WAKE_PRIVATE, INT32_MAX, NULL, NULL, 0);
}
static void srw_unlock_s(srw_t *s)
{
    uint32_t cur = atomic_load_explicit(&s->state, memory_order_relaxed);
    while ((cur & SRW_WRITER) == 0 && cur > 0) {
        if (atomic_compare_exchange_weak_explicit(
                &s->state, &cur, cur - 1, memory_order_release, memory_order_relaxed)) {
            if (cur == 1) {
                atomic_thread_fence(memory_order_seq_cst);
                if (__builtin_expect(atomic_load_explicit(&s->waiters, memory_order_relaxed) != 0, 0))
                    syscall(SYS_futex, (uint32_t *)&s->state, FUTEX_WAKE_PRIVATE, INT32_MAX, NULL, NULL, 0);
            }
            return;
        }
    }
}
/* 10104: shared TryAcquire helpers; slow and fast entry points
 * call these, so semantics cannot drift. Writer-preference
 * (wwait) check in the shared try mirrors srw_lock_s exactly. */
int w64_srw_try_lock_x_fast(uint64_t p)
{
    srw_t *s = srw_of(p);
    uint32_t z = 0;
    int ok = atomic_compare_exchange_strong_explicit(
        &s->state, &z, SRW_WRITER, memory_order_acquire,
        memory_order_relaxed);
    if (!ok && cs_stats_on_fast())
        atomic_fetch_add_explicit(&s->try_fail, 1, memory_order_relaxed);
    return ok;
}
int w64_srw_try_lock_s_fast(uint64_t p)
{
    srw_t *s = srw_of(p);
    uint32_t cur = atomic_load_explicit(&s->state, memory_order_relaxed);
    while ((cur & SRW_WRITER) == 0 &&
           atomic_load_explicit(&s->wwait, memory_order_relaxed) == 0) {
        if (atomic_compare_exchange_weak_explicit(
                &s->state, &cur, cur + 1, memory_order_acquire,
                memory_order_relaxed))
            return 1;
    }
    if (cs_stats_on_fast())
        atomic_fetch_add_explicit(&s->try_fail, 1, memory_order_relaxed);
    return 0;
}
void w64_srw_lock_x_fast(uint64_t p) { srw_lock_x(srw_of(p)); }
void w64_srw_lock_s_fast(uint64_t p) { srw_lock_s(srw_of(p)); }
void w64_srw_unlock_x_fast(uint64_t p) { srw_unlock_x(srw_of(p)); }
void w64_srw_unlock_s_fast(uint64_t p) { srw_unlock_s(srw_of(p)); }
static void AcquireSRWLockExclusive_(CPU *c) { srw_lock_x(srw_of(A(0))); RETV(); }
static void AcquireSRWLockShared_(CPU *c) { srw_lock_s(srw_of(A(0))); RETV(); }
static void ReleaseSRWLockExclusive_(CPU *c) { srw_unlock_x(srw_of(A(0))); RETV(); }
static void ReleaseSRWLockShared_(CPU *c) { srw_unlock_s(srw_of(A(0))); RETV(); }
static void TryAcquireSRWLockExclusive_(CPU *c)
{
    RET(w64_srw_try_lock_x_fast(A(0)));
}
static void TryAcquireSRWLockShared_(CPU *c)
{
    RET(w64_srw_try_lock_s_fast(A(0)));
}

/* [cs-stats] dump (10105, extended 10110). Called from the
 * profiler [sys] snapshot (core.c, ~30 s cadence). Snapshot
 * under the init mutexes so DeleteCriticalSection cannot free
 * a lock mid-scan; counters read relaxed. SRW locks are never
 * freed. Holding g_cs_init_mu during the scan blocks only
 * first-touch CS allocation, ~8192 relaxed loads worst case,
 * once per profiler window, stats on only.
 *
 * Lines (all cumulative unless prefixed d_ = delta since the
 * previous dump; first dump delta == cumulative):
 *   [cs-stats] win_ms=.. cs locks=.. entries=.. recursive=..
 *     contended=.. (x.xx% of entries) spin_acq=.. futex=..
 *     try_fail=.. wait_ms=.. futex_ms=.. avg_wait_us=..
 *   [cs-stats] d_cs entries=.. recursive=.. contended=..
 *     spin_acq=.. futex=.. try_fail=.. wait_ms=.. futex_ms=..
 *   [cs-stats] srw locks=.. entries_x=.. entries_s=..
 *     contended=.. spin_acq=.. futex=.. try_fail=..
 *     wait_ms=.. futex_ms=.. avg_wait_us=..
 *   [cs-stats] d_srw entries=.. contended=.. spin_acq=..
 *     futex=.. try_fail=.. wait_ms=.. futex_ms=..
 *   [cs-stats] top cs wait: addr e=.. c=.. wait_ms=.. x3
 *   [cs-stats] top srw wait: addr e=.. c=.. wait_ms=.. x3
 * wait_ms sums thread wait time (parallel waits add up), so
 * d_wait_ms / presents-in-window is thread-ms per frame, not
 * wall frame ms -- compare it against frame ms as an upper
 * bound on what removing dispute could ever return. */
void w64_cs_srw_stats_log(void)
{
    if (!cs_stats_on()) return;
    static uint64_t prev_cs[10], prev_srw[7], prev_t;
    uint64_t now = lock_now_ns();
    uint64_t win_ms = prev_t ? (now - prev_t) / 1000000ull : 0;
    prev_t = now;

    uint64_t cs_ent = 0, cs_rec = 0, cs_cont = 0, cs_spin = 0;
    uint64_t cs_futex = 0, cs_try = 0, cs_wait = 0, cs_fwait = 0;
    uint64_t cs_lv = 0, cs_wk = 0;
    uint64_t top_wait[3] = { 0 }, top_addr[3] = { 0 };
    uint64_t top_ent[3] = { 0 }, top_cont[3] = { 0 };
    uint64_t top_lv[3] = { 0 }, top_wk[3] = { 0 };
    pthread_mutex_lock(&g_cs_init_mu);
    int ncs = g_cs_reg_n;
    for (int i = 0; i < ncs; i++) {
        cs_lock_t *m = g_cs_reg[i];
        uint64_t ent = atomic_load_explicit(&m->entries, memory_order_relaxed);
        uint64_t cont = atomic_load_explicit(&m->contended, memory_order_relaxed);
        uint64_t wait = atomic_load_explicit(&m->wait_ns, memory_order_relaxed);
        uint64_t lv = atomic_load_explicit(&m->leaves, memory_order_relaxed);
        uint64_t wk = atomic_load_explicit(&m->wakes, memory_order_relaxed);
        cs_ent += ent;
        cs_rec += m->recursive;
        cs_cont += cont;
        cs_spin += atomic_load_explicit(&m->spin_acq, memory_order_relaxed);
        cs_futex += atomic_load_explicit(&m->futex_waits, memory_order_relaxed);
        cs_try += atomic_load_explicit(&m->try_fail, memory_order_relaxed);
        cs_wait += wait;
        cs_fwait += atomic_load_explicit(&m->futex_ns, memory_order_relaxed);
        cs_lv += lv;
        cs_wk += wk;
        for (int k = 0; k < 3; k++)
            if (wait > top_wait[k]) {
                for (int j = 2; j > k; j--) {
                    top_wait[j] = top_wait[j - 1];
                    top_addr[j] = top_addr[j - 1];
                    top_ent[j] = top_ent[j - 1];
                    top_cont[j] = top_cont[j - 1];
                    top_lv[j] = top_lv[j - 1];
                    top_wk[j] = top_wk[j - 1];
                }
                top_wait[k] = wait;
                top_addr[k] = m->guest_cs;
                top_ent[k] = ent;
                top_cont[k] = cont;
                top_lv[k] = lv;
                top_wk[k] = wk;
                break;
            }
    }
    pthread_mutex_unlock(&g_cs_init_mu);

    uint64_t srw_ex = 0, srw_es = 0, srw_cont = 0, srw_spin = 0;
    uint64_t srw_futex = 0, srw_try = 0, srw_wait = 0, srw_fwait = 0;
    uint64_t stop_wait[3] = { 0 }, stop_addr[3] = { 0 };
    uint64_t stop_ent[3] = { 0 }, stop_cont[3] = { 0 };
    pthread_mutex_lock(&g_lazy_mu);
    int nsrw = g_srw_reg_n;
    for (int i = 0; i < nsrw; i++) {
        srw_t *m = g_srw_reg[i];
        uint64_t ent = atomic_load_explicit(&m->entries_x, memory_order_relaxed)
                     + atomic_load_explicit(&m->entries_s, memory_order_relaxed);
        uint64_t cont = atomic_load_explicit(&m->contended, memory_order_relaxed);
        uint64_t wait = atomic_load_explicit(&m->wait_ns, memory_order_relaxed);
        srw_ex += atomic_load_explicit(&m->entries_x, memory_order_relaxed);
        srw_es += atomic_load_explicit(&m->entries_s, memory_order_relaxed);
        srw_cont += cont;
        srw_spin += atomic_load_explicit(&m->spin_acq, memory_order_relaxed);
        srw_futex += atomic_load_explicit(&m->futex_waits, memory_order_relaxed);
        srw_try += atomic_load_explicit(&m->try_fail, memory_order_relaxed);
        srw_wait += wait;
        srw_fwait += atomic_load_explicit(&m->futex_ns, memory_order_relaxed);
        for (int k = 0; k < 3; k++)
            if (wait > stop_wait[k]) {
                for (int j = 2; j > k; j--) {
                    stop_wait[j] = stop_wait[j - 1];
                    stop_addr[j] = stop_addr[j - 1];
                    stop_ent[j] = stop_ent[j - 1];
                    stop_cont[j] = stop_cont[j - 1];
                }
                stop_wait[k] = wait;
                stop_addr[k] = m->guest;
                stop_ent[k] = ent;
                stop_cont[k] = cont;
                break;
            }
    }
    pthread_mutex_unlock(&g_lazy_mu);

    uint64_t cur_cs[10] = { cs_ent, cs_rec, cs_cont, cs_spin,
                            cs_futex, cs_try, cs_wait, cs_fwait,
                            cs_lv, cs_wk };
    uint64_t srw_ent = srw_ex + srw_es;
    uint64_t cur_srw[7] = { srw_ent, srw_cont, srw_spin, srw_futex,
                            srw_try, srw_wait, srw_fwait };
    /* Deleted CS locks take their counters with them, so a
     * total can shrink between dumps; clamp deltas at 0
     * instead of printing a wrapped huge number. */
    uint64_t d_cs[10], d_srw[7];
    for (int i = 0; i < 10; i++) {
        d_cs[i] = cur_cs[i] >= prev_cs[i] ? cur_cs[i] - prev_cs[i] : 0;
        prev_cs[i] = cur_cs[i];
    }
    for (int i = 0; i < 7; i++) {
        d_srw[i] = cur_srw[i] >= prev_srw[i] ? cur_srw[i] - prev_srw[i] : 0;
        prev_srw[i] = cur_srw[i];
    }

    w64_log("[cs-stats] win_ms=%llu cs locks=%d(+%d) entries=%llu recursive=%llu contended=%llu (%.2f%% of entries) spin_acq=%llu futex=%llu try_fail=%llu wait_ms=%.1f futex_ms=%.1f avg_wait_us=%llu (HP_CS_STATS=1 opt-in)",
            (unsigned long long)win_ms, ncs, g_cs_reg_overflow,
            (unsigned long long)cs_ent, (unsigned long long)cs_rec,
            (unsigned long long)cs_cont,
            cs_ent ? 100.0 * (double)cs_cont / (double)cs_ent : 0.0,
            (unsigned long long)cs_spin, (unsigned long long)cs_futex,
            (unsigned long long)cs_try,
            (double)cs_wait / 1e6, (double)cs_fwait / 1e6,
            (unsigned long long)(cs_cont ? cs_wait / cs_cont / 1000ull : 0));
    w64_log("[cs-stats] d_cs entries=%llu recursive=%llu contended=%llu spin_acq=%llu futex=%llu try_fail=%llu wait_ms=%.1f futex_ms=%.1f",
            (unsigned long long)d_cs[0], (unsigned long long)d_cs[1],
            (unsigned long long)d_cs[2], (unsigned long long)d_cs[3],
            (unsigned long long)d_cs[4], (unsigned long long)d_cs[5],
            (double)d_cs[6] / 1e6, (double)d_cs[7] / 1e6);
    w64_log("[cs-stats] d_lv leaves=%llu wakes=%llu (leaves sampled 1/8 x8, wakes exact; top locks by wait, cumulative: 0x%llx lv=%llu wk=%llu, 0x%llx lv=%llu wk=%llu, 0x%llx lv=%llu wk=%llu)",
            (unsigned long long)d_cs[8], (unsigned long long)d_cs[9],
            (unsigned long long)top_addr[0], (unsigned long long)top_lv[0],
            (unsigned long long)top_wk[0],
            (unsigned long long)top_addr[1], (unsigned long long)top_lv[1],
            (unsigned long long)top_wk[1],
            (unsigned long long)top_addr[2], (unsigned long long)top_lv[2],
            (unsigned long long)top_wk[2]);
    {
        /* 10119: top 4 tids by Leave calls in this window. The
         * slot counter is exact (every Leave increments it; only
         * the per-lock m->leaves estimate is 1/8 x8) and is
         * exchanged to 0 on each dump. */
        uint32_t lv_top[4] = { 0 }, lv_tid[4] = { 0 }, lv_kt[4] = { 0 };
        for (int s = 0; s < 256; s++) {
            uint32_t n = atomic_exchange_explicit(&g_cs_lv[s][0], 0,
                                                  memory_order_relaxed);
            if (!n)
                continue;
            uint32_t gt = atomic_load_explicit(&g_cs_lv[s][1], memory_order_relaxed);
            uint32_t kt = atomic_load_explicit(&g_cs_lv[s][2], memory_order_relaxed);
            for (int k = 0; k < 4; k++)
                if (n > lv_top[k]) {
                    for (int j = 3; j > k; j--) {
                        lv_top[j] = lv_top[j - 1];
                        lv_tid[j] = lv_tid[j - 1];
                        lv_kt[j] = lv_kt[j - 1];
                    }
                    lv_top[k] = n;
                    lv_tid[k] = gt;
                    lv_kt[k] = kt;
                    break;
                }
        }
        w64_log("[cs-stats] lvtop gtid=0x%x ktid=%u leaves=%llu, gtid=0x%x ktid=%u leaves=%llu, gtid=0x%x ktid=%u leaves=%llu, gtid=0x%x ktid=%u leaves=%llu",
                lv_tid[0], lv_kt[0], (unsigned long long)lv_top[0],
                lv_tid[1], lv_kt[1], (unsigned long long)lv_top[1],
                lv_tid[2], lv_kt[2], (unsigned long long)lv_top[2],
                lv_tid[3], lv_kt[3], (unsigned long long)lv_top[3]);
    }
    w64_log("[cs-stats] srw locks=%d(+%d) entries_x=%llu entries_s=%llu contended=%llu (%.2f%% of entries) spin_acq=%llu futex=%llu try_fail=%llu wait_ms=%.1f futex_ms=%.1f avg_wait_us=%llu",
            nsrw, g_srw_reg_overflow,
            (unsigned long long)srw_ex, (unsigned long long)srw_es,
            (unsigned long long)srw_cont,
            srw_ent ? 100.0 * (double)srw_cont / (double)srw_ent : 0.0,
            (unsigned long long)srw_spin, (unsigned long long)srw_futex,
            (unsigned long long)srw_try,
            (double)srw_wait / 1e6, (double)srw_fwait / 1e6,
            (unsigned long long)(srw_cont ? srw_wait / srw_cont / 1000ull : 0));
    w64_log("[cs-stats] d_srw entries=%llu contended=%llu spin_acq=%llu futex=%llu try_fail=%llu wait_ms=%.1f futex_ms=%.1f",
            (unsigned long long)d_srw[0], (unsigned long long)d_srw[1],
            (unsigned long long)d_srw[2], (unsigned long long)d_srw[3],
            (unsigned long long)d_srw[4],
            (double)d_srw[5] / 1e6, (double)d_srw[6] / 1e6);
    w64_log("[cs-stats] top cs wait: %#llx e=%llu c=%llu wait_ms=%.1f, %#llx e=%llu c=%llu wait_ms=%.1f, %#llx e=%llu c=%llu wait_ms=%.1f",
            (unsigned long long)top_addr[0], (unsigned long long)top_ent[0],
            (unsigned long long)top_cont[0], (double)top_wait[0] / 1e6,
            (unsigned long long)top_addr[1], (unsigned long long)top_ent[1],
            (unsigned long long)top_cont[1], (double)top_wait[1] / 1e6,
            (unsigned long long)top_addr[2], (unsigned long long)top_ent[2],
            (unsigned long long)top_cont[2], (double)top_wait[2] / 1e6);
    w64_log("[cs-stats] top srw wait: %#llx e=%llu c=%llu wait_ms=%.1f, %#llx e=%llu c=%llu wait_ms=%.1f, %#llx e=%llu c=%llu wait_ms=%.1f",
            (unsigned long long)stop_addr[0], (unsigned long long)stop_ent[0],
            (unsigned long long)stop_cont[0], (double)stop_wait[0] / 1e6,
            (unsigned long long)stop_addr[1], (unsigned long long)stop_ent[1],
            (unsigned long long)stop_cont[1], (double)stop_wait[1] / 1e6,
            (unsigned long long)stop_addr[2], (unsigned long long)stop_ent[2],
            (unsigned long long)stop_cont[2], (double)stop_wait[2] / 1e6);
    {
        /* 10119 condvar wake probe: per-window counters (exchanged
         * to 0 each dump). calls/has_waiter exact; the ns split is
         * 1 in 64 wakes, max is the worst single sample. */
        uint64_t calls = atomic_exchange_explicit(&g_cvw_calls, 0,
                                                  memory_order_relaxed);
        uint64_t hw = atomic_exchange_explicit(&g_cvw_has_waiter, 0,
                                               memory_order_relaxed);
        uint64_t sn = atomic_exchange_explicit(&g_cvw_sampled, 0,
                                               memory_order_relaxed);
        uint64_t nl = atomic_exchange_explicit(&g_cvw_ns_lock, 0,
                                               memory_order_relaxed);
        uint64_t ns = atomic_exchange_explicit(&g_cvw_ns_sig, 0,
                                               memory_order_relaxed);
        uint64_t nu = atomic_exchange_explicit(&g_cvw_ns_unlock, 0,
                                               memory_order_relaxed);
        uint64_t ml = atomic_exchange_explicit(&g_cvw_max_lock, 0,
                                               memory_order_relaxed);
        uint64_t ms = atomic_exchange_explicit(&g_cvw_max_sig, 0,
                                               memory_order_relaxed);
        uint64_t mu = atomic_exchange_explicit(&g_cvw_max_unlock, 0,
                                               memory_order_relaxed);
        uint64_t mt = atomic_exchange_explicit(&g_cvw_max_tot, 0,
                                               memory_order_relaxed);
        w64_log("[cs-stats] d_cv wake=%llu has_waiter=%llu sampled=%llu avg_ns lock=%llu sig=%llu unlock=%llu max_ns lock=%llu sig=%llu unlock=%llu tot=%llu",
                (unsigned long long)calls, (unsigned long long)hw,
                (unsigned long long)sn,
                (unsigned long long)(sn ? nl / sn : 0),
                (unsigned long long)(sn ? ns / sn : 0),
                (unsigned long long)(sn ? nu / sn : 0),
                (unsigned long long)ml, (unsigned long long)ms,
                (unsigned long long)mu, (unsigned long long)mt);
        /* 10120 d_cv2: single vs broadcast and the top 3 callers
         * (ktid) / cond vars by wakes. single = calls - all_calls,
         * where calls was exchanged first; a broadcast in between
         * can only make calls the larger of the two, and the clamp
         * is a guard. */
        uint64_t allc = atomic_exchange_explicit(&g_cvw_all_calls, 0,
                                                 memory_order_relaxed);
        uint64_t allw = atomic_exchange_explicit(&g_cvw_all_waiters, 0,
                                                 memory_order_relaxed);
        uint64_t ncond = atomic_load_explicit(&g_cond_alloc,
                                              memory_order_relaxed);
        uint64_t tdrop = atomic_exchange_explicit(&g_cvw_tid_drop, 0,
                                                  memory_order_relaxed);
        uint64_t cdrop = atomic_exchange_explicit(&g_cvw_cv_drop, 0,
                                                  memory_order_relaxed);
        uint64_t ttop[3] = { 0 }, tall[3] = { 0 }, tid[3] = { 0 };
        for (int i = 0; i < CVW_TID_SLOTS; i++) {
            cvw_tid_t *ts = &g_cvw_tid[i];
            uint64_t n = atomic_exchange_explicit(&ts->n, 0,
                                                  memory_order_relaxed);
            uint64_t a = atomic_exchange_explicit(&ts->all_n, 0,
                                                  memory_order_relaxed);
            if (n + a)
                cvw_top3_push(n + a, a, atomic_load_explicit(&ts->ktid,
                                                             memory_order_relaxed),
                              ttop, tall, tid);
        }
        uint64_t ctop[3] = { 0 }, call[3] = { 0 }, cid[3] = { 0 };
        for (int i = 0; i < CVW_CV_SLOTS; i++) {
            cvw_cv_t *e = &g_cvw_cv[i];
            uint64_t n = atomic_exchange_explicit(&e->n, 0,
                                                  memory_order_relaxed);
            uint64_t a = atomic_exchange_explicit(&e->all_n, 0,
                                                  memory_order_relaxed);
            if (n + a)
                cvw_top3_push(n + a, a,
                              (uint64_t)atomic_load_explicit(&e->cv,
                                                             memory_order_relaxed),
                              ctop, call, cid);
        }
        w64_log("[cs-stats] d_cv2 all_calls=%llu all_waiters=%llu single=%llu tid_drop=%llu cv_drop=%llu conds=%llu",
                (unsigned long long)allc, (unsigned long long)allw,
                (unsigned long long)(calls >= allc ? calls - allc : 0),
                (unsigned long long)tdrop, (unsigned long long)cdrop,
                (unsigned long long)ncond);
        w64_log("[cs-stats] d_cvtop ktid=%u n=%llu all=%llu, ktid=%u n=%llu all=%llu, ktid=%u n=%llu all=%llu",
                (unsigned)tid[0], (unsigned long long)ttop[0],
                (unsigned long long)tall[0],
                (unsigned)tid[1], (unsigned long long)ttop[1],
                (unsigned long long)tall[1],
                (unsigned)tid[2], (unsigned long long)ttop[2],
                (unsigned long long)tall[2]);
        w64_log("[cs-stats] d_cvaddr cv=%#llx n=%llu all=%llu, cv=%#llx n=%llu all=%llu, cv=%#llx n=%llu all=%llu",
                (unsigned long long)cid[0], (unsigned long long)ctop[0],
                (unsigned long long)call[0],
                (unsigned long long)cid[1], (unsigned long long)ctop[1],
                (unsigned long long)call[1],
                (unsigned long long)cid[2], (unsigned long long)ctop[2],
                (unsigned long long)call[2]);
    }
}

static int timed_wait(pthread_cond_t *cv, pthread_mutex_t *m, uint32_t ms)
{
    if (ms == INFINITE_) return pthread_cond_wait(cv, m);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(cv, m, &ts);
}

static void SleepConditionVariableSRW_(CPU *c)
{
    uint64_t wm_t0 = wm_begin(HP_WM_CONDVAR);
    cond_t *cv = cond_of(A(0));
    srw_t *s = srw_of(A(1));
    uint32_t ms = AU(2), shared = AU(3) & 1;
    pthread_mutex_lock(&cv->m);
    atomic_fetch_add_explicit(&cv->waiters, 1, memory_order_relaxed);
    uint64_t seq = cv->seq;
    if (shared) srw_unlock_s(s); else srw_unlock_x(s);
    int to = 0;
    while (cv->seq == seq && !to) to = timed_wait(&cv->cv, &cv->m, ms) == ETIMEDOUT;
    atomic_fetch_sub_explicit(&cv->waiters, 1, memory_order_relaxed);
    pthread_mutex_unlock(&cv->m);
    if (shared) srw_lock_s(s); else srw_lock_x(s);
    wm_end(HP_WM_CONDVAR, wm_t0);
    if (to) { w64_set_last_error(1460 /* ERROR_TIMEOUT */); RET(0); }
    RET(1);
}
void w64_wake_cv_fast(uint64_t p)
{
    cond_t *cv = cond_of(p);
    if (__builtin_expect(cs_stats_on_fast(), 0)) {
        cvwake_stats_wake(cv, 0);
        return;
    }
    pthread_mutex_lock(&cv->m); cv->seq++; pthread_cond_signal(&cv->cv); pthread_mutex_unlock(&cv->m);
}
void w64_wake_all_cv_fast(uint64_t p)
{
    cond_t *cv = cond_of(p);
    if (__builtin_expect(cs_stats_on_fast(), 0)) {
        cvwake_stats_wake(cv, 1);
        return;
    }
    pthread_mutex_lock(&cv->m); cv->seq++; pthread_cond_broadcast(&cv->cv); pthread_mutex_unlock(&cv->m);
}
static void WakeConditionVariable_(CPU *c)
{
    w64_wake_cv_fast(A(0));
    RETV();
}
static void WakeAllConditionVariable_(CPU *c)
{
    w64_wake_all_cv_fast(A(0));
    RETV();
}

/* CONDITION_VARIABLE with a CRITICAL_SECTION: the section may be held recursively - release it
 * completely while waiting and restore the count. */
static void SleepConditionVariableCS_(CPU *c)
{
    uint64_t wm_t0 = wm_begin(HP_WM_CONDVAR);
    cond_t *cv = cond_of(A(0));
    uint64_t cs = A(1);
    uint32_t ms = AU(2);
    cs_lock_t *m = cs_lock_of(cs);
    uint64_t me = w64_thread_id();
    uint32_t rec = m->rec ? m->rec : 1;
    pthread_mutex_lock(&cv->m);
    atomic_fetch_add_explicit(&cv->waiters, 1, memory_order_relaxed);
    uint64_t seq = cv->seq;
    wr32(cs + 0xC, 0); wr64(cs + 0x10, 0);
    m->rec = 1;
    cs_leave(m);
    int to = 0;
    while (cv->seq == seq && !to) to = timed_wait(&cv->cv, &cv->m, ms) == ETIMEDOUT;
    atomic_fetch_sub_explicit(&cv->waiters, 1, memory_order_relaxed);
    pthread_mutex_unlock(&cv->m);
    cs_enter(m, me);
    m->rec = rec;
    wr32(cs + 0xC, rec); wr64(cs + 0x10, me);
    wm_end(HP_WM_CONDVAR, wm_t0);
    if (to) { w64_set_last_error(1460 /* ERROR_TIMEOUT */); RET(0); }
    RET(1);
}
static void InitializeConditionVariable_(CPU *c) { wr64(A(0), 0); RETV(); }
static void InitializeSRWLock_(CPU *c) { wr64(A(0), 0); RETV(); }

/* Wave2 item 8 kill-switch, shared name across runtime files:
 * HP_IDLE_POLL=0 restores the fixed short polling slices. */
static int idle_poll_enabled(void)
{
    static int cfg = -1;
    if (cfg < 0) {
        const char *e = getenv("HP_IDLE_POLL");
        cfg = (!e || !*e || atoi(e) != 0) ? 1 : 0;
    }
    return cfg;
}
static _Atomic uint64_t g_initonce_waits;
static _Atomic uint64_t g_initonce_backed_off;
/* Wait for another thread's INIT_ONCE to finish. Old code polled the
 * atomic every 50 us (20k wakeups/s per waiter) for as long as the
 * initializer ran; back off 50 us -> 1 ms cap instead. Completion
 * latency grows by at most the current slice (<=1 ms), once per
 * contended init. This is sleep-poll backoff, distinct from the
 * existing spin_backoff on lock acquisition. */
static void initonce_wait(uint32_t *slice_us)
{
    atomic_fetch_add_explicit(&g_initonce_waits, 1, memory_order_relaxed);
    if (!idle_poll_enabled()) { usleep(50); return; }
    if (*slice_us > 50)
        atomic_fetch_add_explicit(&g_initonce_backed_off, 1, memory_order_relaxed);
    usleep(*slice_us);
    *slice_us = hp_poll_next_ms(*slice_us, 0, 50, 1000);
}
void w64_idle_poll_sync_stats(uint64_t out[2])
{
    out[0] = atomic_load_explicit(&g_initonce_waits, memory_order_relaxed);
    out[1] = atomic_load_explicit(&g_initonce_backed_off, memory_order_relaxed);
}

/* INIT_ONCE: 0 = fresh, 1 = running, 2 = done (low bits; context pointers are not stored) */
static void InitOnceExecuteOnce_(CPU *c)                 /* (initonce, fn, param, *context) */
{
    uint64_t *p = (uint64_t *)AP(0);
    uint32_t slice_us = 50;
    for (;;) {
        uint64_t v = __atomic_load_n(p, __ATOMIC_ACQUIRE);
        if (v == 2) { if (A(3)) wr64(A(3), 0); RET(1); }
        uint64_t z = 0;
        if (v == 0 && __atomic_compare_exchange_n(p, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            uint64_t fn = A(1), io = A(0), prm = A(2), ctx = A(3);
            uint32_t ok = (uint32_t)w64_call(c, fn, 3, io, prm, ctx);
            __atomic_store_n(p, ok ? 2 : 0, __ATOMIC_RELEASE);
            RET(ok);
        }
        initonce_wait(&slice_us);
    }
}
static void InitOnceBeginInitialize_(CPU *c)
{
    uint64_t *p = (uint64_t *)AP(0);
    uint32_t fl = AU(1);
    uint64_t pend = A(2);
    uint32_t slice_us = 50;
    for (;;) {
        uint64_t v = __atomic_load_n(p, __ATOMIC_ACQUIRE);
        if (v == 2) { if (pend) wr32(pend, 0); if (A(3)) wr64(A(3), 0); RET(1); }
        if (fl & 1) { w64_set_last_error(31); RET(0); }     /* INIT_ONCE_CHECK_ONLY, not done */
        uint64_t z = 0;
        if (v == 0 && __atomic_compare_exchange_n(p, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (pend) wr32(pend, 1);
            RET(1);
        }
        initonce_wait(&slice_us);
    }
}
static void InitOnceComplete_(CPU *c)
{
    uint64_t *p = (uint64_t *)AP(0);
    __atomic_store_n(p, (AU(1) & 4) ? 0 : 2, __ATOMIC_RELEASE);   /* INIT_ONCE_INIT_FAILED */
    RET(1);
}

/* ------------------------------------------------------------------ waitable objects */
typedef struct {
    int kind;                    /* H_EVENT, H_MUTEX, H_SEM, H_THREAD */
    int manual;                  /* event manual-reset flag */
    int32_t max;                 /* semaphore max */
    uint64_t owner; int rec;     /* mutex */
    int exited; uint32_t code;   /* thread */
    pthread_t th;
    uint64_t tid;                /* thread: guest thread id */
    pid_t linux_tid;             /* thread: Linux kernel TID for setpriority */
    int want_nice, has_nice;     /* thread: requested nice value from SetThreadPriority */
    int start_hold;              /* thread: CREATE_SUSPENDED count not yet resumed */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    /* Hot fields last, one per cache line (wave12 item 4; count/
     * waiters already were). _Alignas alone only pads BEFORE a field,
     * so hot fields must be trailing/consecutive-aligned or the cold
     * fields after them refill the line: signaled used to share with
     * owner/mu/cv (mutex/cond writes invalidated event spinners on
     * other cores), and spinners/multi_waiters shared the waiters
     * line that wakers read on every post/set. Host-only struct,
     * never freed, no guest/ABI layout. */
    _Alignas(64) _Atomic int32_t signaled;    /* event state (lock-free atomic + futex) */
    /* Dedicated cache line for semaphore count so ARM64 LDAXR+WFE monitors on `count` are
     * never spuriously woken by unrelated writes to waiters/spinners on other cores. */
    _Alignas(64) _Atomic int32_t count;
    _Alignas(64) _Atomic uint32_t waiters;       /* WaitForSingleObject / CREATE_SUSPENDED waiters */
    _Alignas(64) _Atomic uint32_t spinners;      /* threads waiting in ARM64 WFE / user-space poll */
    _Alignas(64) _Atomic uint32_t multi_waiters; /* WaitForMultipleObjects waiters watching THIS object */
} wobj_t;
/* wave12 item 4 layout proof: each hot field starts its own line
 * (wobj_alloc 64-aligns the base), no two share a line. */
_Static_assert(offsetof(wobj_t, signaled) % 64 == 0, "signaled line");
_Static_assert(offsetof(wobj_t, count) % 64 == 0, "count line");
_Static_assert(offsetof(wobj_t, waiters) % 64 == 0, "waiters line");
_Static_assert(offsetof(wobj_t, spinners) % 64 == 0, "spinners line");
_Static_assert(offsetof(wobj_t, multi_waiters) % 64 == 0, "multi_waiters line");
_Static_assert(sizeof(wobj_t) % 64 == 0, "wobj size multiple of line");
/* Strict lock hierarchy: g_multi_mu (only held by WaitForMultipleObjects or multi-wake)
 * -> o->mu (in ascending pointer order if locking >1). Wakers ALWAYS release o->mu BEFORE
 * signaling o->cv or acquiring g_multi_mu (wobj_t is never freed), eliminating lock inversion
 * AND 90-thread thundering-herd futex storms on Bionic! */
static pthread_mutex_t g_multi_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wcv = PTHREAD_COND_INITIALIZER;

static wobj_t *wobj_alloc(int kind)
{
    wobj_t *o = NULL;
    if (posix_memalign((void **)&o, 64, sizeof *o) != 0 || !o) o = calloc(1, sizeof *o);
    else memset(o, 0, sizeof *o);
    if (!o) oom_abort("waitable object");
    o->kind = kind;
    pthread_mutex_init(&o->mu, NULL);
    pthread_cond_init(&o->cv, NULL);
    return o;
}
static inline void wobj_wake_unlock(wobj_t *o, int32_t count, int all)
{
    uint32_t w = atomic_load_explicit(&o->waiters, memory_order_relaxed);
    uint32_t mw = atomic_load_explicit(&o->multi_waiters, memory_order_relaxed);
    pthread_mutex_unlock(&o->mu);
    if (w) {
        if (all || (count > 1 && (uint32_t)count >= w)) pthread_cond_broadcast(&o->cv);
        else if (count <= 1) pthread_cond_signal(&o->cv);
        else { for (int32_t i = 0; i < count; i++) pthread_cond_signal(&o->cv); }
    }
    if (__builtin_expect(mw != 0, 0)) {
        pthread_mutex_lock(&g_multi_mu);
        pthread_cond_broadcast(&g_wcv);
        pthread_mutex_unlock(&g_multi_mu);
    }
}

/* 10107 (audit B4): guest ReleaseSemaphore must FAIL without
 * changing the count when prev + add would pass the maximum
 * (Windows ERROR_TOO_MANY_POSTS); the old code clamped and
 * reported success, and prev + add in int32 could overflow
 * outright. The sum is computed in 64 bits. The internal host
 * path (w64_sem_release, +1 for DXVK) keeps the old clamp: it
 * must never start failing silently. Returns 1 and stores the
 * previous count on success, 0 (count untouched) on guest
 * overflow. */
static inline int sem_post_fast(wobj_t *o, int32_t add, int guest,
                                int32_t *prev_out)
{
    int32_t prev, next;
    do {
        prev = atomic_load_explicit(&o->count, memory_order_relaxed);
        int64_t sum = (int64_t)prev + (int64_t)add;
        if (sum > (int64_t)o->max) {
            if (guest) return 0;
            next = o->max;
        } else {
            next = (int32_t)sum;
        }
    } while (!atomic_compare_exchange_weak_explicit(&o->count, &prev, next,
                                                    memory_order_acq_rel, memory_order_relaxed));
    atomic_thread_fence(memory_order_seq_cst);
    if (__builtin_expect(atomic_load_explicit(&o->waiters, memory_order_relaxed) != 0, 0))
        syscall(SYS_futex, (int32_t *)&o->count, FUTEX_WAKE_PRIVATE, add, NULL, NULL, 0);
    if (__builtin_expect(atomic_load_explicit(&o->multi_waiters, memory_order_relaxed) != 0, 0)) {
        pthread_mutex_lock(&g_multi_mu);
        pthread_cond_broadcast(&g_wcv);
        pthread_mutex_unlock(&g_multi_mu);
    }
    if (prev_out) *prev_out = prev;
    return 1;
}

static inline uint32_t sem_wait_fast(wobj_t *x, uint32_t ms)
{
    /* Fast lock-free acquire */
    int32_t v = atomic_load_explicit(&x->count, memory_order_relaxed);
    while (v > 0) {
        if (atomic_compare_exchange_weak_explicit(&x->count, &v, v - 1,
                                                  memory_order_acq_rel, memory_order_relaxed))
            return WAIT_OBJECT_0;
    }
    if (ms == 0) return WAIT_TIMEOUT;

    /* ARM64 hardware event-wait (LDAXR + WFE, ~250 us window): puts up to 4 waiting workers
     * into ultra-low-power WFE standby with zero busy-spin heat, waking in <100 ns in hardware
     * when the producer writes x->count (eliminating FUTEX_WAKE!). */
    if (ms == INFINITE_ || ms >= 4u) {
        uint32_t sp = atomic_load_explicit(&x->spinners, memory_order_relaxed);
        if (sp < 4 && atomic_compare_exchange_strong_explicit(&x->spinners, &sp, sp + 1,
                                                              memory_order_acq_rel, memory_order_relaxed)) {
#if defined(__aarch64__)
            static uint64_t g_wfe_ticks = 0;
            uint64_t ticks = __atomic_load_n(&g_wfe_ticks, __ATOMIC_RELAXED);
            if (__builtin_expect(!ticks, 0)) {
                uint64_t freq = 0;
                __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(freq));
                ticks = (freq >= 1000000ull) ? (freq * 250ull) / 1000000ull : 4800ull;
                __atomic_store_n(&g_wfe_ticks, ticks, __ATOMIC_RELAXED);
            }
            uint64_t t0 = 0, now = 0;
            __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(t0));
            do {
                __asm__ __volatile__(
                    "ldaxr %w0, [%1]\n\t"
                    "cbnz %w0, 1f\n\t"
                    "wfe\n\t"
                    "1:"
                    : "=&r"(v)
                    : "r"(&x->count)
                    : "memory");
                while (v > 0) {
                    if (atomic_compare_exchange_weak_explicit(&x->count, &v, v - 1,
                                                              memory_order_acq_rel, memory_order_relaxed)) {
                        atomic_fetch_sub_explicit(&x->spinners, 1, memory_order_relaxed);
                        return WAIT_OBJECT_0;
                    }
                }
                __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(now));
            } while ((now - t0) < ticks);
            __asm__ __volatile__("clrex" ::: "memory");
#else
            for (int spin = 0; spin < 2048; spin++) {
                v = atomic_load_explicit(&x->count, memory_order_relaxed);
                while (v > 0) {
                    if (atomic_compare_exchange_weak_explicit(&x->count, &v, v - 1,
                                                              memory_order_acq_rel, memory_order_relaxed)) {
                        atomic_fetch_sub_explicit(&x->spinners, 1, memory_order_relaxed);
                        return WAIT_OBJECT_0;
                    }
                }
            }
#endif
            atomic_fetch_sub_explicit(&x->spinners, 1, memory_order_seq_cst);
        }
    }

    uint64_t deadline = (ms == INFINITE_) ? 0 : (w64_now_ns() + (uint64_t)ms * 1000000ull);
    atomic_fetch_add_explicit(&x->waiters, 1, memory_order_seq_cst);
    for (;;) {
        v = atomic_load_explicit(&x->count, memory_order_acquire);
        while (v > 0) {
            if (atomic_compare_exchange_weak_explicit(&x->count, &v, v - 1,
                                                      memory_order_acq_rel, memory_order_acquire)) {
                atomic_fetch_sub_explicit(&x->waiters, 1, memory_order_relaxed);
                return WAIT_OBJECT_0;
            }
        }
        struct timespec ts, *tsp = NULL;
        if (ms != INFINITE_) {
            uint64_t now = w64_now_ns();
            if (now >= deadline) {
                atomic_fetch_sub_explicit(&x->waiters, 1, memory_order_relaxed);
                return WAIT_TIMEOUT;
            }
            uint64_t rem = deadline - now;
            ts.tv_sec = (time_t)(rem / 1000000000ull);
            ts.tv_nsec = (long)(rem % 1000000000ull);
            tsp = &ts;
        }
        syscall(SYS_futex, (int32_t *)&x->count, FUTEX_WAIT_PRIVATE, 0, tsp, NULL, 0);
    }
}

static inline int event_try_take(wobj_t *o)
{
    if (o->manual) return atomic_load_explicit(&o->signaled, memory_order_acquire) != 0;
    int32_t one = 1;
    return atomic_compare_exchange_strong_explicit(&o->signaled, &one, 0,
                                                   memory_order_acq_rel, memory_order_acquire);
}
static inline void event_set_fast(wobj_t *o)
{
    atomic_store_explicit(&o->signaled, 1, memory_order_release);
    atomic_thread_fence(memory_order_seq_cst);
    if (__builtin_expect(atomic_load_explicit(&o->waiters, memory_order_relaxed) != 0, 0))
        syscall(SYS_futex, (int32_t *)&o->signaled, FUTEX_WAKE_PRIVATE, o->manual ? INT32_MAX : 1, NULL, NULL, 0);
    if (__builtin_expect(atomic_load_explicit(&o->multi_waiters, memory_order_relaxed) != 0, 0)) {
        pthread_mutex_lock(&g_multi_mu);
        pthread_cond_broadcast(&g_wcv);
        pthread_mutex_unlock(&g_multi_mu);
    }
}
static inline void event_reset_fast(wobj_t *o)
{
    atomic_store_explicit(&o->signaled, 0, memory_order_release);
}
static inline uint32_t event_wait_fast(wobj_t *x, uint32_t ms)
{
    int max_spin = spin_limit((atomic_load_explicit(&x->waiters, memory_order_relaxed) == 0) ? 256 : 32);
    for (int spin = 0; ; spin++) {
        /* After the first try, load before the auto-reset CAS take so a
         * crowd of spinners polls a shared line instead of CAS-hammering it. */
        if (spin == 0 || atomic_load_explicit(&x->signaled, memory_order_relaxed) != 0) {
            if (event_try_take(x)) {
                if (spin > 0)
                    atomic_fetch_add_explicit(&g_spin_ev_acq.v, 1, memory_order_relaxed);
                return WAIT_OBJECT_0;
            }
        }
        if (ms == 0) return WAIT_TIMEOUT;
        if (spin < max_spin) {
            spin_backoff(spin);
            continue;
        }
        break;
    }
    atomic_fetch_add_explicit(&g_spin_ev_futex.v, 1, memory_order_relaxed);
    uint64_t deadline = (ms == INFINITE_) ? 0 : (w64_now_ns() + (uint64_t)ms * 1000000ull);
    atomic_fetch_add_explicit(&x->waiters, 1, memory_order_seq_cst);
    for (;;) {
        if (event_try_take(x)) {
            atomic_fetch_sub_explicit(&x->waiters, 1, memory_order_relaxed);
            return WAIT_OBJECT_0;
        }
        struct timespec ts, *tsp = NULL;
        if (ms != INFINITE_) {
            uint64_t now = w64_now_ns();
            if (now >= deadline) {
                atomic_fetch_sub_explicit(&x->waiters, 1, memory_order_relaxed);
                return WAIT_TIMEOUT;
            }
            uint64_t rem = deadline - now;
            ts.tv_sec = (time_t)(rem / 1000000000ull);
            ts.tv_nsec = (long)(rem % 1000000000ull);
            tsp = &ts;
        }
        syscall(SYS_futex, (int32_t *)&x->signaled, FUTEX_WAIT_PRIVATE, 0, tsp, NULL, 0);
    }
}

static wobj_t *wobj(uint64_t h)
{
    int t = w64_handle_type(h);
    if (t == H_EVENT || t == H_MUTEX || t == H_SEM || t == H_THREAD) return w64_handle_get(h, t);
    return NULL;
}

static void CreateEventW_(CPU *c)
{
    wobj_t *o = wobj_alloc(H_EVENT);
    o->manual = AI(1) != 0;
    atomic_store_explicit(&o->signaled, AI(2) != 0 ? 1 : 0, memory_order_relaxed);
    RET(w64_handle_new(H_EVENT, o));
}
static void CreateEventExW_(CPU *c)     /* (sa, name, flags, access): 1 = manual reset, 2 = initially set */
{
    wobj_t *o = wobj_alloc(H_EVENT);
    o->manual = (AU(2) & 1) != 0;
    atomic_store_explicit(&o->signaled, (AU(2) & 2) != 0 ? 1 : 0, memory_order_relaxed);
    RET(w64_handle_new(H_EVENT, o));
}
/* Shared leaf helpers (slow HLE + SeCpu fast path call the same
 * code, so the fast path is an exact semantic mirror by
 * construction). Note wobj() accepts EVENT/MUTEX/SEM/THREAD
 * handles and SetEvent on a wrong-type waitable still returns 1
 * and sets its signaled flag -- preserved exactly, not "fixed".
 * No guest callback, no last-error write on failure, same as the
 * original entry points. event_set_fast wakes futex/multi waiters
 * exactly as before. */
int w64_event_set_fast(uint64_t h)
{
    wobj_t *o = wobj(h);
    if (!o) return 0;
    event_set_fast(o);
    return 1;
}
int w64_event_reset_fast(uint64_t h)
{
    wobj_t *o = wobj(h);
    if (!o) return 0;
    event_reset_fast(o);
    return 1;
}
int w64_sem_release_fast(uint64_t h, int32_t add, uint64_t prev_out)
{
    wobj_t *o = wobj(h);
    if (!o || o->kind != H_SEM) return 0;
    if (add <= 0) return 0;
    int32_t prev;
    if (!sem_post_fast(o, add, 1, &prev)) {
        w64_set_last_error(ERROR_TOO_MANY_POSTS);
        return 0;
    }
    if (prev_out) wr32(prev_out, (uint32_t)prev);
    return 1;
}
static void SetEvent_(CPU *c) { RET(w64_event_set_fast(A(0))); }
static void ResetEvent_(CPU *c) { RET(w64_event_reset_fast(A(0))); }
static void WSACreateEvent_k32_(CPU *c)
{
    wobj_t *o = wobj_alloc(H_EVENT);
    o->manual = 1;
    atomic_store_explicit(&o->signaled, 0, memory_order_relaxed);
    RET(w64_handle_new(H_EVENT, o));
}
static void WSACloseEvent_k32_(CPU *c) { w64_handle_close(A(0)); RET(1); }
uint32_t w64_wait_objs(int n, const uint64_t *hs, int all, uint32_t ms);
static void WSAWaitForMultipleEvents_k32_(CPU *c)
{
    uint32_t n = AU(0);
    if (n > 64) n = 64;
    uint64_t hs[64];
    for (uint32_t i = 0; i < n; i++) hs[i] = rd64(A(1) + 8 * i);
    RET(w64_wait_objs((int)n, hs, AI(2) != 0, AU(3)));
}
static void CreateMutexW_(CPU *c)
{
    wobj_t *o = wobj_alloc(H_MUTEX);
    if (AI(1)) { o->owner = w64_thread_id(); o->rec = 1; }
    RET(w64_handle_new(H_MUTEX, o));
}
static void ReleaseMutex_(CPU *c)
{
    wobj_t *o = wobj(A(0));
    if (!o || o->kind != H_MUTEX) RET(0);
    pthread_mutex_lock(&o->mu);
    if (o->owner == w64_thread_id() && o->rec > 0) {
        if (--o->rec == 0) {
            o->owner = 0;
            wobj_wake_unlock(o, 1, 0);
            RET(1);
        }
    }
    pthread_mutex_unlock(&o->mu);
    RET(1);
}
/* 10107 (audit B4): Windows rejects initial < 0, max <= 0 and
 * initial > max with ERROR_INVALID_PARAMETER; accepting them
 * left a count no release/wait pair could ever satisfy sanely. */
static uint64_t create_semaphore_guest(int32_t initial, int32_t max)
{
    if (initial < 0 || max <= 0 || initial > max) {
        w64_set_last_error(ERROR_INVALID_PARAMETER);
        return 0;
    }
    wobj_t *o = wobj_alloc(H_SEM);
    atomic_store_explicit(&o->count, initial, memory_order_relaxed);
    o->max = max;
    return w64_handle_new(H_SEM, o);
}
static void CreateSemaphoreW_(CPU *c)
{
    RET(create_semaphore_guest(AI(1), AI(2)));
}
static void CreateSemaphoreExW_(CPU *c)  /* (sa, initial, max, name, flags, access) */
{
    RET(create_semaphore_guest(AI(1), AI(2)));
}
static void ReleaseSemaphore_(CPU *c)
{
    RET(w64_sem_release_fast(A(0), AI(1), A(2)));
}

/* Host-side waitable objects (DXVK's frame latency semaphore, Flush1 events): guest handles. */
uint64_t w64_sem_create(int32_t initial, int32_t max)
{
    /* Host/DXVK path: never fail creation. A non-positive max
     * meant "unclamped" in the old code, so it becomes INT32_MAX;
     * initial is clamped into [0, max]. */
    if (max <= 0) max = INT32_MAX;
    if (initial < 0) initial = 0;
    if (initial > max) initial = max;
    wobj_t *o = wobj_alloc(H_SEM);
    atomic_store_explicit(&o->count, initial, memory_order_relaxed);
    o->max = max;
    return w64_handle_new(H_SEM, o);
}
void w64_sem_release(uint64_t h)
{
    wobj_t *o = wobj(h);
    if (!o) return;
    if (o->kind == H_SEM) { sem_post_fast(o, 1, 0, NULL); return; }
    if (o->kind == H_EVENT) { event_set_fast(o); return; }
    pthread_mutex_lock(&o->mu);
    wobj_wake_unlock(o, 1, 0);
}
void w64_event_signal(uint64_t h)
{
    if (!h || w64_handle_type(h) != H_EVENT) return;
    wobj_t *o = w64_handle_get(h, H_EVENT);
    if (o) event_set_fast(o);
}

static int w_ready(wobj_t *o, uint64_t me)
{
    switch (o->kind) {
    case H_EVENT: return atomic_load_explicit(&o->signaled, memory_order_acquire) != 0;
    case H_SEM: return atomic_load_explicit(&o->count, memory_order_acquire) > 0;
    case H_MUTEX: return !o->rec || o->owner == me;
    case H_THREAD: return o->exited;
    }
    return 1;
}
static int w_try_take(wobj_t *o, uint64_t me)
{
    switch (o->kind) {
    case H_EVENT: return event_try_take(o);
    case H_SEM: {
        int32_t v = atomic_load_explicit(&o->count, memory_order_acquire);
        while (v > 0) {
            if (atomic_compare_exchange_weak_explicit(&o->count, &v, v - 1,
                                                      memory_order_acq_rel, memory_order_acquire))
                return 1;
        }
        return 0;
    }
    case H_MUTEX: if (o->rec && o->owner != me) return 0; o->owner = me; o->rec++; return 1;
    case H_THREAD: return o->exited != 0;
    }
    return 1;
}

static uint32_t w64_wait_objs_inner(int n, const uint64_t *hs, int all, uint32_t ms)
{
    wobj_t *o[64];
    if (n <= 0 || n > 64) return WAIT_FAILED;
    for (int i = 0; i < n; i++) {
        o[i] = wobj(hs[i]);
        if (!o[i]) {
            if (hs[i] == (uint64_t)-1 || hs[i] == (uint64_t)-2) { if (ms == INFINITE_) for (;;) sleep(1000); usleep(ms * 1000); return WAIT_TIMEOUT; }
            w64_set_last_error(ERROR_INVALID_HANDLE);
            return WAIT_FAILED;
        }
    }
    /* Fast lock-free atomic + futex paths for single-semaphore / single-event WaitForSingleObject */
    if (n == 1 && o[0]->kind == H_SEM) return sem_wait_fast(o[0], ms);
    if (n == 1 && o[0]->kind == H_EVENT) return event_wait_fast(o[0], ms);
    uint64_t me = w64_thread_id();
    /* Per-object mutex + condvar for WaitForSingleObject (n == 1): zero global lock contention! */
    if (n == 1) {
        wobj_t *x = o[0];
        pthread_mutex_lock(&x->mu);
        for (;;) {
            if (w_try_take(x, me)) { pthread_mutex_unlock(&x->mu); return WAIT_OBJECT_0; }
            if (ms == 0) break;
            atomic_fetch_add_explicit(&x->waiters, 1, memory_order_relaxed);
            int r = timed_wait(&x->cv, &x->mu, ms);
            atomic_fetch_sub_explicit(&x->waiters, 1, memory_order_relaxed);
            if (r == ETIMEDOUT) {
                if (w_try_take(x, me)) { pthread_mutex_unlock(&x->mu); return WAIT_OBJECT_0; }
                break;
            }
        }
        pthread_mutex_unlock(&x->mu);
        return WAIT_TIMEOUT;
    }
    /* Multi-object path (WaitForMultipleObjects, n > 1): lock g_multi_mu then unique o[] sorted by addr. */
    wobj_t *u[64];
    int nu = 0;
    for (int i = 0; i < n; i++) {
        int dup = 0;
        for (int j = 0; j < nu; j++) if (u[j] == o[i]) { dup = 1; break; }
        if (!dup) u[nu++] = o[i];
    }
    for (int i = 1; i < nu; i++) {
        wobj_t *key = u[i]; int j = i - 1;
        while (j >= 0 && (uintptr_t)u[j] > (uintptr_t)key) { u[j + 1] = u[j]; j--; }
        u[j + 1] = key;
    }
    pthread_mutex_lock(&g_multi_mu);
    for (int i = 0; i < nu; i++) {
        pthread_mutex_lock(&u[i]->mu);
        atomic_fetch_add_explicit(&u[i]->multi_waiters, 1, memory_order_seq_cst);
    }
    uint32_t res = WAIT_TIMEOUT;
    for (;;) {
        if (all) {
            int ok = 1;
            for (int i = 0; i < n; i++) if (!w_ready(o[i], me)) { ok = 0; break; }
            if (ok) {
                int taken = 0;
                for (int i = 0; i < n; i++) {
                    if (!w_try_take(o[i], me)) {
                        for (int j = 0; j < taken; j++) {
                            if (o[j]->kind == H_SEM) sem_post_fast(o[j], 1, 0, NULL); /* rollback of a take */
                            else if (o[j]->kind == H_EVENT && !o[j]->manual) event_set_fast(o[j]);
                        }
                        ok = 0;
                        break;
                    }
                    taken++;
                }
                if (ok) { res = WAIT_OBJECT_0; break; }
            }
        } else {
            int hit = -1;
            for (int i = 0; i < n; i++)
                if (w_try_take(o[i], me)) { hit = i; break; }
            if (hit >= 0) { res = WAIT_OBJECT_0 + (uint32_t)hit; break; }
        }
        if (ms == 0) break;
        for (int i = nu - 1; i >= 0; i--) pthread_mutex_unlock(&u[i]->mu);
        int r = timed_wait(&g_wcv, &g_multi_mu, ms);
        for (int i = 0; i < nu; i++) pthread_mutex_lock(&u[i]->mu);
        if (r == ETIMEDOUT) {
            for (int i = 0; i < n && !all; i++)
                if (w_try_take(o[i], me)) { res = WAIT_OBJECT_0 + (uint32_t)i; break; }
            break;
        }
    }
    for (int i = nu - 1; i >= 0; i--) {
        atomic_fetch_sub_explicit(&u[i]->multi_waiters, 1, memory_order_relaxed);
        pthread_mutex_unlock(&u[i]->mu);
    }
    pthread_mutex_unlock(&g_multi_mu);
    return res;
}
/* Mapa do peso wrapper: counts every object wait (event/sem/
 * mutex/thread/multi, including MsgWait slices and the
 * RegisterWait host thread, which call w64_wait_objs too) and
 * times 1-in-64. Semantics are the inner function's, untouched. */
uint32_t w64_wait_objs(int n, const uint64_t *hs, int all, uint32_t ms)
{
    uint64_t wm_t0 = wm_begin(HP_WM_OBJ);
    uint32_t r = w64_wait_objs_inner(n, hs, all, ms);
    wm_end(HP_WM_OBJ, wm_t0);
    return r;
}
static void WaitForSingleObject_(CPU *c) { uint64_t h = A(0); RET(w64_wait_objs(1, &h, 0, AU(1))); }
static void WaitForSingleObjectEx_(CPU *c) { uint64_t h = A(0); RET(w64_wait_objs(1, &h, 0, AU(1))); }
static void WaitForMultipleObjects_(CPU *c)
{
    uint32_t n = AU(0);
    uint64_t hs[64];
    if (n > 64) RET(WAIT_FAILED);
    for (uint32_t i = 0; i < n; i++) hs[i] = rd64(A(1) + 8 * i);
    RET(w64_wait_objs((int)n, hs, AI(2) != 0, AU(3)));
}
static void wtimer_disarm_handle(uint64_t h);
int w64_close_waitable(uint64_t h)
{
    wobj_t *o = wobj(h);
    if (!o) return 0;
    wtimer_disarm_handle(h);
    w64_handle_close(h);     /* the object leaks deliberately: threads may still signal it */
    return 1;
}

/* ------------------------------------------------------------------ threads */
extern __thread uint64_t w64_preset_tid;
uint64_t w64_alloc_tid(void);
typedef struct {
    uint64_t start, param, tid;
    wobj_t *obj;
    jmp_buf exit_jb;
    uint32_t exit_code;
} thr_t;
static __thread thr_t *t_thr;

/* FLS: index space shared with TLS bookkeeping but values kept per thread here */
#define FLS_MAX 128
static uint64_t g_fls_cb[FLS_MAX];
static int g_fls_used[FLS_MAX];
static __thread uint64_t t_fls[FLS_MAX];
static pthread_mutex_t g_fls_mu = PTHREAD_MUTEX_INITIALIZER;

static void fls_run_callbacks(CPU *c)
{
    for (int i = 0; i < FLS_MAX; i++)
        if (g_fls_used[i] && g_fls_cb[i] && t_fls[i]) {
            uint64_t v = t_fls[i];
            t_fls[i] = 0;
            w64_call(c, g_fls_cb[i], 1, v);
        }
}

/* ---- wave2 item 6: dynamic worker priority (HP_DYNPRIO) ----
 * DEMOTION OFF BY DEFAULT (0.5.22 phone log): dynprio demoted 25 RE
 * Engine workers (state=demote reason=slow_frame changed=25,
 * demoted_total_ms=44080) and fps fell 20 -> 5.6-8.1 with
 * cpu_other=80.2%. game-main spin/waits synchronously on those
 * workers at frame end, so raising their nice (cap 12) starves the
 * very work the frame waits on: priority inversion, not headroom.
 * There is no evidence any guest worker is non-critical (the whole
 * registry is RE Engine CreateThread workers), so no subset is
 * demoted either. Default (HP_DYNPRIO unset) is protect-only:
 * registry + exact base-nice apply/restore + protected
 * game-main/present-submit marking; their pref=big affinity
 * (w64_thread_affinity_pref, core.c) is separate and unchanged.
 * Every phase note also sweeps the registry and immediately
 * restores any entry whose applied nice differs from its base
 * (stale/failed apply, inherited nice), so nothing stays demoted.
 * HP_DYNPRIO=1 re-enables the old demoting state machine for
 * bisect only (sustained <20 fps after 1800 presents demotes by
 * HP_DYNPRIO_DELTA, default 5, cap nice 12; recovery/pause/12 s
 * relief restores; above-normal base nice < 0 and protected
 * main/submit never demoted). HP_DYNPRIO=0 disables the registry
 * entirely, restoring the pre-wave2 behaviour exactly (nice only
 * from SetThreadPriority, inherited otherwise). Decision logic is
 * pure hp_wave2.h; this block owns the registry + setpriority.
 * Fed by the existing ~2 s cache-save phase signal
 * (w64_dynprio_note), no new polling thread. DXVK-internal compiler
 * threads, the JIT precompile workers (already nice 10) and the audio
 * mixer (nice -16) are not guest threads and are never touched.
 *
 * Locking invariant (review fix): EVERY setpriority() on a guest
 * worker -- spawn register, guest SetThreadPriority, protect-self
 * restore, and demote/restore transitions -- runs while holding
 * g_dynp_mu, and applied_nice is updated only on success, under the
 * same lock. Applying outside the lock raced a concurrent transition:
 * e.g. register-while-demoted computed applied=+5, a restore then set
 * nice 0 and recorded applied_nice=0, and the spawner's late
 * setpriority(+5) left the worker demoted forever with the registry
 * believing it restored (later transitions skip want==applied).
 * Serialising compute+apply+record under one lock makes that
 * interleaving impossible; a failed apply leaves applied_nice stale/
 * unknown so the next transition retries instead of skipping. */
#define DYNP_MAX 256
/* applied_nice sentinel: no successful apply recorded yet (fresh slot
 * or last apply failed). Outside the valid nice range [-20,19], so a
 * transition's want != applied check always retries the apply. */
#define DYNP_APPLIED_UNKNOWN 1000
typedef struct {
    pid_t ktid;
    int base_nice;      /* guest-requested nice (0 = NORMAL default) */
    int applied_nice;   /* last nice we set on this thread           */
    int active;
} dynp_ent_t;
static dynp_ent_t g_dynp[DYNP_MAX];
/* Overflow registry: workers beyond DYNP_MAX stay tracked here so a
 * later cap tightening (present-submit landing worse than game-main)
 * is re-applied to them by the dynprio sweep too, not only to the
 * first DYNP_MAX. Same entry shape/locking as g_dynp. */
#define DYNP_OVERFLOW_MAX 128
static dynp_ent_t g_dynp_overflow[DYNP_OVERFLOW_MAX];
static pid_t g_dynp_protected[8];
/* HP_TOPO_ADAPT: nice achieved by each protected thread
 * (game-main/present-submit ladder, core.c), recorded at
 * protect-self time. While the adapt session is on this is the
 * value re-applied on the protected path, immune to guest
 * SetThreadPriority overwriting the -12 hierarchy. Unused with
 * the toggle off. 1000 = not recorded. */
static int g_dynp_protected_nice[8] = { 1000, 1000, 1000, 1000,
                                        1000, 1000, 1000, 1000 };
static pthread_mutex_t g_dynp_mu = PTHREAD_MUTEX_INITIALIZER;
static hp_dynp_t g_dynp_machine;
static int g_dynp_cfg = -1;        /* -1 unknown, else enum hp_dynp_mode */
static int g_dynp_delta = HP_DYNP_DELTA_DEFAULT;
static int g_dynp_logged;
static int g_dynp_sweep_failed_logged;   /* under g_dynp_mu */
/* 6.0.4 worker nice boost: set under g_dynp_mu on the first
 * EPERM/EACCES applying nice -8 (unprivileged negative nice can be
 * denied); afterwards targets fall back to the exact guest base
 * and no further boost attempt is made. */
static int g_worker_boost_denied;        /* under g_dynp_mu */
static int g_worker_boost_logged;        /* under g_dynp_mu */

static void dynp_cfg_init(void)
{
    /* Unset = protect-only (demote OFF); =1 demote (bisect); =0 off. */
    g_dynp_cfg = hp_dynp_parse_mode(getenv("HP_DYNPRIO"));
    const char *d = getenv("HP_DYNPRIO_DELTA");
    if (d && *d) {
        g_dynp_delta = atoi(d);
        if (g_dynp_delta < 1) g_dynp_delta = 1;
        if (g_dynp_delta > 8) g_dynp_delta = 8;
    }
    hp_dynp_init(&g_dynp_machine);
}
/* Registry/protection/restore active (protect-only or demote mode). */
static int dynp_enabled(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, dynp_cfg_init);
    return g_dynp_cfg != HP_DYNP_MODE_OFF;
}
/* Demotion itself: only when explicitly re-enabled for bisect. */
static int dynp_demote_enabled(void)
{
    (void)dynp_enabled();   /* ensure cfg parsed */
    return g_dynp_cfg == HP_DYNP_MODE_DEMOTE;
}
static int dynp_is_protected_locked(pid_t ktid)
{
    for (int i = 0; i < 8; i++)
        if (g_dynp_protected[i] == ktid) return 1;
    return 0;
}
static int dynp_protected_nice_locked(pid_t ktid)
{
    for (int i = 0; i < 8; i++)
        if (g_dynp_protected[i] == ktid)
            return g_dynp_protected_nice[i] != 1000
                ? g_dynp_protected_nice[i]
                : HP_TOPO_ADAPT_MAIN_NICE;
    return HP_TOPO_ADAPT_MAIN_NICE;
}
/* Worker nice target: 6.0.4 boost, plus the HP_TOPO_ADAPT cap
 * while the adapt session is on (NO_CAP when off, so the default
 * target is bit-identical). capped base = guest base held at the
 * cap, used as the EPERM fallback so a denied boost can never
 * land a TIME_CRITICAL worker below the cap. */
static int worker_want_nice(int base_nice)
{
    return hp_worker_nice_adapt(base_nice, getenv("HP_WORKER_BOOST"),
                                w64_topo_adapt_worker_cap());
}
static int worker_capped_base(int base_nice)
{
    return hp_worker_nice_adapt(base_nice, "0",
                                w64_topo_adapt_worker_cap());
}
static int ktid_nice_now(pid_t ktid)
{
    errno = 0;
    int v = getpriority(PRIO_PROCESS, (id_t)ktid);
    return (v == -1 && errno != 0) ? 20 : v;
}
/* Nice to apply to an entry right now, given machine state. In the
 * default protect-only mode this is always the exact base nice, so
 * spawn / SetThreadPriority / protect / phase-note sweep can never
 * leave a worker demoted (and undo any inherited demoted nice). */
static int dynp_applied_for_locked(const dynp_ent_t *e)
{
    /* g_dynp_cfg is already parsed: every registry caller checked
     * dynp_enabled() first, so no pthread_once under g_dynp_mu.
     * Protect-only (default): guest base boosted to nice -8 for
     * normal-or-above workers (hp_worker_nice, HP_WORKER_BOOST=0
     * kill-switch, permission denial falls back to base). Demote
     * bisect mode keeps its exact previous base-based targets. */
    /* HP_TOPO_ADAPT protected path: a registered game-main/
     * present-submit entry keeps its achieved ladder nice; guest
     * SetThreadPriority (recorded as base) never overwrites it
     * while the adapt session is on. */
    if (w64_topo_adapt_session_on() && dynp_is_protected_locked(e->ktid))
        return dynp_protected_nice_locked(e->ktid);
    if (g_dynp_cfg != HP_DYNP_MODE_DEMOTE)
        return g_worker_boost_denied ? worker_capped_base(e->base_nice)
            : worker_want_nice(e->base_nice);
    if (g_dynp_machine.state != HP_DYNP_DEMOTED)
        return worker_capped_base(e->base_nice);
    if (dynp_is_protected_locked(e->ktid))
        return worker_capped_base(e->base_nice);
    int t = hp_dynp_target_nice(e->base_nice, g_dynp_delta);
    return worker_capped_base(t == HP_DYNP_PROTECTED ? e->base_nice : t);
}
/* Apply `want` to a tracked entry. Caller holds g_dynp_mu (see the
 * locking invariant above). applied_nice moves only on success; on
 * ESRCH the thread is gone, so drop the entry before its tid can be
 * reused by an unrelated thread. */
static void dynp_apply_locked(dynp_ent_t *e, int want)
{
    if (setpriority(PRIO_PROCESS, (id_t)e->ktid, want) == 0) {
        e->applied_nice = want;
        if ((want < e->base_nice || w64_topo_adapt_session_on())
                && !g_worker_boost_logged) {
            g_worker_boost_logged = 1;
            int cap = w64_topo_adapt_worker_cap();
            char cap_buf[16];
            if (cap == HP_TOPO_ADAPT_NO_CAP) snprintf(cap_buf, sizeof cap_buf, "none");
            else snprintf(cap_buf, sizeof cap_buf, "%d", cap);
            w64_log("[worker-boost] guest workers adapt=%s nice=%d nice_achieved=%d worker_cap=%s (base %d, mask %s via HP_TOPO; HP_WORKER_BOOST=0 disables boost, cap vale com adapt ligado)",
                    w64_topo_adapt_session_on() ? "on" : "off",
                    want, ktid_nice_now(e->ktid), cap_buf,
                    e->base_nice,
                    w64_topo_adapt_session_on() ? "workers|big (2+6) ou 0xc0 (so-big)" : "0x3c");
        }
        return;
    }
    if (errno == ESRCH) { e->active = 0; return; }
    if (want < e->base_nice && (errno == EPERM || errno == EACCES)) {
        /* Negative nice denied: disable boost process-wide, log
         * once, and apply the exact guest base instead. Never
         * crash, never retry the denied boost per worker. */
        if (!g_worker_boost_denied) {
            g_worker_boost_denied = 1;
            w64_log("[worker-boost] setpriority(%d) denied errno=%d; boost disabled for process, workers keep guest base nice",
                    want, errno);
        }
        int fb = worker_capped_base(e->base_nice);
        if (setpriority(PRIO_PROCESS, (id_t)e->ktid, fb) == 0)
            e->applied_nice = fb;
    }
}
/* Register a guest worker and apply its current nice (covers
 * spawn-while-demoted and inherited demoted nice from a demoted
 * creator: base is always the guest-requested value). Compute, apply
 * and record all happen under g_dynp_mu so a concurrent demote/
 * restore transition cannot interleave and strand this worker at a
 * stale nice. Untracked overflow workers still get their base applied
 * (undoing any inherited demoted nice) under the same lock. */
static void dynp_register_and_apply(pid_t ktid, int base_nice)
{
    pthread_mutex_lock(&g_dynp_mu);
    dynp_ent_t *slot = NULL;
    int fresh = 1;
    for (int i = 0; i < DYNP_MAX; i++) {
        if (g_dynp[i].active && g_dynp[i].ktid == ktid) { slot = &g_dynp[i]; fresh = 0; break; }
        if (!slot && !g_dynp[i].active) slot = &g_dynp[i];
    }
    if (!slot) {
        for (int i = 0; i < DYNP_OVERFLOW_MAX; i++) {
            if (g_dynp_overflow[i].active && g_dynp_overflow[i].ktid == ktid) { slot = &g_dynp_overflow[i]; fresh = 0; break; }
            if (!slot && !g_dynp_overflow[i].active) slot = &g_dynp_overflow[i];
        }
    }
    if (slot) {
        slot->ktid = ktid;
        slot->base_nice = base_nice;
        slot->active = 1;
        if (fresh) slot->applied_nice = DYNP_APPLIED_UNKNOWN;
        dynp_apply_locked(slot, dynp_applied_for_locked(slot));
    } else {
        int want = g_worker_boost_denied ? worker_capped_base(base_nice)
            : worker_want_nice(base_nice);
        if (setpriority(PRIO_PROCESS, (id_t)ktid, want) != 0
                && want < base_nice && (errno == EPERM || errno == EACCES)) {
            if (!g_worker_boost_denied) {
                g_worker_boost_denied = 1;
                w64_log("[worker-boost] setpriority(%d) denied errno=%d; boost disabled for process, workers keep guest base nice (adapt cap still applies)",
                        want, errno);
            }
            setpriority(PRIO_PROCESS, (id_t)ktid, worker_capped_base(base_nice));
        }
    }
    /* HP_UCLAMP=1 (hp_sched.h item 3): sched_util_min on the worker,
     * applied under g_dynp_mu with the nice apply above so it cannot
     * race a restore. Best-effort: Android may deny uclamp to apps. */
    {
        static int uclamp_logged;
        static int uclamp_disabled; /* first EPERM/EACCES/EINVAL */
        int umin = uclamp_disabled ? -1
            : hp_sched_uclamp_min(getenv("HP_UCLAMP"),
                                  getenv("HP_UCLAMP_MIN"));
        if (umin >= 0) {
            struct hp_sched_attr {
                uint32_t size, policy;
                uint64_t flags;
                int32_t nice;
                uint32_t priority;
                uint64_t runtime, deadline, period;
                uint32_t util_min, util_max;
            } attr;
            memset(&attr, 0, sizeof attr);
            attr.size = sizeof attr;
            attr.policy = 0; /* SCHED_OTHER */
            attr.flags = 0x20; /* SCHED_FLAG_UTIL_CLAMP_MIN */
            /* sched_setattr also applies attr.nice for SCHED_OTHER:
             * it must be the capped/boosted target, never the raw
             * guest base (a TIME_CRITICAL base would undo the
             * HP_TOPO_ADAPT cap and the registry would believe the
             * capped value was still applied). */
            attr.nice = slot ? dynp_applied_for_locked(slot)
                        : (g_worker_boost_denied
                               ? worker_capped_base(base_nice)
                               : worker_want_nice(base_nice));
            attr.util_min = (uint32_t)umin;
            attr.util_max = 1024;
#ifdef SYS_sched_setattr
            long rc = syscall(SYS_sched_setattr, ktid, &attr, 0u);
#else
            long rc = -1; errno = ENOSYS;
#endif
            if (rc != 0 && (errno == EPERM || errno == EACCES || errno == EINVAL))
                uclamp_disabled = 1;
            if (!uclamp_logged) {
                uclamp_logged = 1;
                w64_log("[uclamp] workers util_min=%d first_apply rc=%ld errno=%d (HP_UCLAMP=1; failure = unclamped%s, execution continues)",
                        umin, rc, rc ? errno : 0,
                        uclamp_disabled ? ", uclamp disabled for process" : "");
            }
        }
    }
    pthread_mutex_unlock(&g_dynp_mu);
    if (!slot) {
        static int warned;
        if (!warned) { warned = 1; w64_log("[dynprio] registry+overflow full (%d+%d), extra workers untracked", DYNP_MAX, DYNP_OVERFLOW_MAX); }
    }
}
static void dynp_unregister(pid_t ktid)
{
    /* Runs before exit is published (thread_main), so the ktid
     * cannot have been reused yet. Also drop any protected marking:
     * a present-submit thread that exits must not leave a stale
     * protected slot that a later worker reusing the ktid would
     * inherit (under HP_TOPO_ADAPT that meant nice -12 uncapped).
     * Protected cleanup runs even with HP_DYNPRIO=0, where
     * protect-self still marks when adapt is requested. */
    pthread_mutex_lock(&g_dynp_mu);
    for (int i = 0; i < DYNP_MAX; i++)
        if (g_dynp[i].active && g_dynp[i].ktid == ktid) g_dynp[i].active = 0;
    for (int i = 0; i < DYNP_OVERFLOW_MAX; i++)
        if (g_dynp_overflow[i].active && g_dynp_overflow[i].ktid == ktid)
            g_dynp_overflow[i].active = 0;
    for (int i = 0; i < 8; i++)
        if (g_dynp_protected[i] == ktid) {
            g_dynp_protected[i] = 0;
            g_dynp_protected_nice[i] = 1000;
        }
    pthread_mutex_unlock(&g_dynp_mu);
}
/* Guest SetThreadPriority: record the new base and apply the nice for
 * the current machine state (demoted target while demoted, base
 * otherwise; a new above-normal base takes effect immediately, never
 * demoted). Record+apply under g_dynp_mu: applying after unlocking
 * could overwrite a restore transition that ran in between and strand
 * the worker demoted. Untracked threads (registry full, not yet
 * registered, protected main) get the base applied under the same
 * lock; a later register re-applies from the recorded base. With
 * HP_DYNPRIO=0 this is exactly the old direct setpriority. */
static void dynp_set_base_and_apply(pid_t ktid, int base_nice)
{
    /* HP_TOPO_ADAPT protected path, checked before the registry
     * branches (and before the HP_DYNPRIO=0 direct path): guest
     * SetThreadPriority on game-main/present-submit must not
     * overwrite the achieved ladder nice while the adapt session
     * is on -- that would silently break the hierarchy the spill
     * depends on. The guest base is still recorded on a tracked
     * entry, and protect-only sweep keeps re-applying the stored
     * value. With adapt off this block never runs. */
    if (w64_topo_adapt_session_on()) {
        pthread_mutex_lock(&g_dynp_mu);
        if (dynp_is_protected_locked(ktid)) {
            int want = dynp_protected_nice_locked(ktid);
            dynp_ent_t *pent = NULL;
            for (int i = 0; i < DYNP_MAX && !pent; i++)
                if (g_dynp[i].active && g_dynp[i].ktid == ktid) pent = &g_dynp[i];
            for (int i = 0; i < DYNP_OVERFLOW_MAX && !pent; i++)
                if (g_dynp_overflow[i].active && g_dynp_overflow[i].ktid == ktid) pent = &g_dynp_overflow[i];
            if (pent) {
                pent->base_nice = base_nice;
                dynp_apply_locked(pent, want);
            }
            if (ktid_nice_now(ktid) != want)
                setpriority(PRIO_PROCESS, (id_t)ktid, want);
            static int adapt_protect_logged;
            int log_it = !adapt_protect_logged;
            adapt_protect_logged = 1;
            int achieved = ktid_nice_now(ktid);
            pthread_mutex_unlock(&g_dynp_mu);
            if (log_it)
                w64_log("[dynprio] protected ktid=%d adapt=on guest SetThreadPriority base=%d ignored, nice_achieved=%d (hierarquia HP_TOPO_ADAPT)",
                        (int)ktid, base_nice, achieved);
            return;
        }
        pthread_mutex_unlock(&g_dynp_mu);
    }
    if (!dynp_enabled()) {
        int want = worker_want_nice(base_nice);
        if (setpriority(PRIO_PROCESS, (id_t)ktid, want) != 0
                && want < base_nice && (errno == EPERM || errno == EACCES))
            setpriority(PRIO_PROCESS, (id_t)ktid, worker_capped_base(base_nice));
        return;
    }
    pthread_mutex_lock(&g_dynp_mu);
    dynp_ent_t *ent = NULL;
    for (int i = 0; i < DYNP_MAX; i++)
        if (g_dynp[i].active && g_dynp[i].ktid == ktid) { ent = &g_dynp[i]; break; }
    if (!ent)
        for (int i = 0; i < DYNP_OVERFLOW_MAX; i++)
            if (g_dynp_overflow[i].active && g_dynp_overflow[i].ktid == ktid) { ent = &g_dynp_overflow[i]; break; }
    if (ent) {
        ent->base_nice = base_nice;
        dynp_apply_locked(ent, dynp_applied_for_locked(ent));
    } else {
        int want = g_worker_boost_denied ? worker_capped_base(base_nice)
            : worker_want_nice(base_nice);
        if (setpriority(PRIO_PROCESS, (id_t)ktid, want) != 0
                && want < base_nice && (errno == EPERM || errno == EACCES)) {
            if (!g_worker_boost_denied) {
                g_worker_boost_denied = 1;
                w64_log("[worker-boost] setpriority(%d) denied errno=%d; boost disabled for process, workers keep guest base nice (adapt cap still applies)",
                        want, errno);
            }
            setpriority(PRIO_PROCESS, (id_t)ktid, worker_capped_base(base_nice));
        }
    }
    pthread_mutex_unlock(&g_dynp_mu);
}
/* Mark the calling thread (game-main / present-submit) as never to be
 * demoted, even if it is also a registered guest worker. */
void w64_dynprio_protect_self(const char *role)
{
    /* HP_TOPO_ADAPT needs the protected marking (and the achieved
     * nice recorded below) even with HP_DYNPRIO=0, or guest
     * SetThreadPriority could overwrite the ladder nice through
     * the direct path. Adapt off + dynprio off = old early return. */
    if (!dynp_enabled() && !w64_topo_adapt_requested()) return;
    pid_t ktid = (pid_t)syscall(SYS_gettid);
    int self_nice = ktid_nice_now(ktid);
    /* Under an active adapt session record the ladder-achieved
     * nice, not the current one: a guest SetThreadPriority between
     * the present ladder and this marking would otherwise be
     * recorded as the hierarchy value and re-applied forever. */
    if (w64_topo_adapt_session_on()) {
        int achieved = w64_topo_adapt_achieved_for(role);
        if (achieved != 1000) self_nice = achieved;
    }
    pthread_mutex_lock(&g_dynp_mu);
    int slot = -1;
    for (int i = 0; i < 8; i++)
        if (g_dynp_protected[i] == ktid) { slot = i; break; }
    if (slot < 0)
        for (int i = 0; i < 8; i++)
            if (!g_dynp_protected[i]) { g_dynp_protected[i] = ktid; slot = i; break; }
    if (slot >= 0) g_dynp_protected_nice[slot] = self_nice;
    /* If it was already demoted as a worker, restore it now -- under
     * the lock, so a concurrent SetThreadPriority/transition cannot
     * be overwritten by a stale restore value. On apply failure
     * applied_nice stays demoted and the next transition retries
     * (protected entries want base). */
    if (dynp_enabled()) {
        for (int i = 0; i < DYNP_MAX; i++)
            if (g_dynp[i].active && g_dynp[i].ktid == ktid &&
                g_dynp[i].applied_nice != dynp_applied_for_locked(&g_dynp[i]))
                dynp_apply_locked(&g_dynp[i], dynp_applied_for_locked(&g_dynp[i]));
        for (int i = 0; i < DYNP_OVERFLOW_MAX; i++)
            if (g_dynp_overflow[i].active && g_dynp_overflow[i].ktid == ktid &&
                g_dynp_overflow[i].applied_nice != dynp_applied_for_locked(&g_dynp_overflow[i]))
                dynp_apply_locked(&g_dynp_overflow[i], dynp_applied_for_locked(&g_dynp_overflow[i]));
    }
    /* Restore the ladder nice if a guest SetThreadPriority landed
     * before the marking (no registry entry needed for this). */
    if (w64_topo_adapt_session_on() && ktid_nice_now(ktid) != self_nice)
        setpriority(PRIO_PROCESS, (id_t)ktid, self_nice);
    pthread_mutex_unlock(&g_dynp_mu);
    w64_log("[dynprio] protected role=%s ktid=%d adapt=%s nice_achieved=%d demote=%s", role,
            (int)ktid, w64_topo_adapt_session_on() ? "on" : "off",
            ktid_nice_now(ktid),
            dynp_demote_enabled() ? "on(bisect)" : "off");
}
/* HP_ADPF_MULTI=1 snapshot (hp_sched.h): protected threads first
 * (game-main/present-submit), then active guest workers, deduped and
 * capped. Taken under g_dynp_mu; a worker may still exit before the
 * caller hands the list to setThreads -- that call then fails, is
 * logged, and the next 2 s refresh retries with a fresh snapshot. */
int w64_adpf_tids_snapshot(int32_t *tids, int cap)
{
    int n = 0;
    if (!tids || cap <= 0) return 0;
    pthread_mutex_lock(&g_dynp_mu);
    for (int i = 0; i < 8; i++)
        n = hp_sched_tid_add(tids, n, cap, (int32_t)g_dynp_protected[i]);
    for (int i = 0; i < DYNP_MAX && n < cap; i++)
        if (g_dynp[i].active)
            n = hp_sched_tid_add(tids, n, cap, (int32_t)g_dynp[i].ktid);
    pthread_mutex_unlock(&g_dynp_mu);
    return n;
}

/* 10119 (log only): active guest-worker kernel tids, in registry order,
 * for the `[sys]` affinity probe. Under g_dynp_mu; a worker may exit
 * right after, so the caller's sched_getaffinity can still fail (ESRCH)
 * and must print "?" for that slot. Never used for placement. */
int w64_dynprio_worker_tids(pid_t *out, int cap)
{
    int n = 0;
    if (!out || cap <= 0) return 0;
    pthread_mutex_lock(&g_dynp_mu);
    for (int i = 0; i < DYNP_MAX && n < cap; i++)
        if (g_dynp[i].active && g_dynp[i].ktid > 0)
            out[n++] = g_dynp[i].ktid;
    for (int i = 0; i < DYNP_OVERFLOW_MAX && n < cap; i++)
        if (g_dynp_overflow[i].active && g_dynp_overflow[i].ktid > 0)
            out[n++] = g_dynp_overflow[i].ktid;
    pthread_mutex_unlock(&g_dynp_mu);
    return n;
}
/* Phase feed from cache_save_thread (~2 s) and lifecycle events.
 * Protect-only (default): no state machine, no demotion; each note
 * sweeps the registry and immediately restores any entry whose
 * applied nice is not its exact base (stale/failed apply or an
 * inherited demoted nice), logging the decision once and any
 * restore sweep that actually changed a thread.
 * Demote mode (HP_DYNPRIO=1, bisect): applies at most one
 * transition per call and logs only transitions (rate-limited by
 * construction: >=2 s between state changes). */
void w64_dynprio_note(unsigned long long presents, int paused)
{
    (void)presents; (void)paused;   /* only the demote machine uses them */
    if (!dynp_enabled()) {
        pthread_mutex_lock(&g_dynp_mu);
        int log_off = !g_dynp_logged;
        g_dynp_logged = 1;
        pthread_mutex_unlock(&g_dynp_mu);
        if (log_off) w64_log("[dynprio] off (HP_DYNPRIO=0)");
        return;
    }
    if (!dynp_demote_enabled()) {
        int workers = 0, restored = 0, protected_n = 0, failed = 0;
        pthread_mutex_lock(&g_dynp_mu);
        int log_first = !g_dynp_logged;
        g_dynp_logged = 1;
        for (int pass = 0; pass < 2; pass++) {
            dynp_ent_t *reg = pass ? g_dynp_overflow : g_dynp;
            int nreg = pass ? DYNP_OVERFLOW_MAX : DYNP_MAX;
            for (int i = 0; i < nreg; i++) {
                if (!reg[i].active) continue;
                workers++;
                if (reg[i].base_nice < 0 ||
                    dynp_is_protected_locked(reg[i].ktid)) protected_n++;
                int want = dynp_applied_for_locked(&reg[i]);
                if (reg[i].applied_nice == want) continue;
                /* dynp_apply_locked handles ESRCH + boost denial. */
                int before = reg[i].applied_nice;
                dynp_apply_locked(&reg[i], want);
                if (!reg[i].active) continue;
                if (reg[i].applied_nice != before) restored++;
                else failed++;   /* applied stays stale: next note retries */
            }
        }
        int log_sweep = restored > 0 ||
                        failed != g_dynp_sweep_failed_logged;
        g_dynp_sweep_failed_logged = failed;
        pthread_mutex_unlock(&g_dynp_mu);
        if (log_first)
            w64_log("[dynprio] demote=off workers protegidos workers=%d protected=%d restored=%d failed=%d (HP_DYNPRIO=1 reativa demote p/ bisect, =0 desliga registry)",
                    workers, protected_n, restored, failed);
        else if (log_sweep)
            w64_log("[dynprio] demote=off restore-sweep workers=%d restored=%d failed=%d",
                    workers, restored, failed);
        return;
    }
    int reason = HP_DYNP_R_NONE;
    pthread_mutex_lock(&g_dynp_mu);
    int log_on = !g_dynp_logged;
    g_dynp_logged = 1;
    int action = hp_dynp_note(&g_dynp_machine, w64_now_ns() / 1000000ull,
                              presents, paused, &reason);
    int workers = 0, changed = 0, demoted = 0, protected_n = 0, failed = 0;
    uint32_t fps_x10 = g_dynp_machine.fps_x10;
    uint64_t demotes = g_dynp_machine.demotes, reliefs = g_dynp_machine.reliefs;
    uint64_t demoted_ms = g_dynp_machine.demoted_total_ms;
    /* Sweep on a demote/restore transition, and also on every note
     * while HP_TOPO_ADAPT is on: a present-submit landing worse
     * than game-main tightens the worker cap between transitions,
     * and workers must not stay below the new cap until the next
     * demote state change. */
    if (action != HP_DYNP_NONE || w64_topo_adapt_session_on()) {
        for (int pass = 0; pass < 2; pass++) {
            dynp_ent_t *reg = pass ? g_dynp_overflow : g_dynp;
            int nreg = pass ? DYNP_OVERFLOW_MAX : DYNP_MAX;
            for (int i = 0; i < nreg; i++) {
                if (!reg[i].active) continue;
                workers++;
                int want = dynp_applied_for_locked(&reg[i]);
                if (want != reg[i].base_nice) demoted++;
                else if (reg[i].base_nice < 0 ||
                         dynp_is_protected_locked(reg[i].ktid)) protected_n++;
                if (want == reg[i].applied_nice) continue;
                if (setpriority(PRIO_PROCESS, (id_t)reg[i].ktid, want) == 0) {
                    reg[i].applied_nice = want;
                    changed++;
                } else if (errno == ESRCH) {
                    reg[i].active = 0;   /* thread already gone */
                } else {
                    failed++;
                }
            }
        }
    }
    pthread_mutex_unlock(&g_dynp_mu);
    if (log_on)
        w64_log("[dynprio] demote=on(bisect HP_DYNPRIO=1) delta=%d slow<%.1ffps fast>=%.1ffps min_presents=%llu cap_nice=%d (unset=demote off, HP_DYNPRIO=0 registry off)",
                g_dynp_delta, HP_DYNP_SLOW_FPS_X10 / 10.0,
                HP_DYNP_FAST_FPS_X10 / 10.0,
                (unsigned long long)HP_DYNP_MIN_PRESENTS, HP_DYNP_NICE_CAP);
    if (action != HP_DYNP_NONE)
        w64_log("[dynprio] state=%s reason=%s fps=%.1f presents=%llu workers=%d changed=%d demoted=%d protected=%d failed=%d demotes=%llu reliefs=%llu demoted_total_ms=%llu",
                action == HP_DYNP_DEMOTE ? "demote" : "restore",
                hp_dynp_reason_str(reason), fps_x10 / 10.0, presents,
                workers, changed, demoted, protected_n, failed,
                (unsigned long long)demotes, (unsigned long long)reliefs,
                (unsigned long long)demoted_ms);
}

static void *thread_main(void *arg)
{
    w64_thread_affinity_reset();   /* do not inherit game-main/present placement */
    w64_thread_affinity_topo_worker("guest-worker"); /* HP_TOPO=1 only */
    thr_t *t = arg;
    pid_t ktid = (pid_t)syscall(SYS_gettid);
    char tname[16];
    snprintf(tname, sizeof tname, "g_%llx", (unsigned long long)(t->start & 0xFFFFFFFFull));
    prctl(PR_SET_NAME, tname, 0, 0, 0);
    pthread_mutex_lock(&t->obj->mu);
    t->obj->linux_tid = ktid;
    int apply_nice = t->obj->has_nice;
    int nice_val = t->obj->want_nice;
    while (t->obj->start_hold > 0) {
        atomic_fetch_add_explicit(&t->obj->waiters, 1, memory_order_relaxed);
        pthread_cond_wait(&t->obj->cv, &t->obj->mu);   /* CREATE_SUSPENDED */
        atomic_fetch_sub_explicit(&t->obj->waiters, 1, memory_order_relaxed);
        apply_nice = t->obj->has_nice;
        nice_val = t->obj->want_nice;
    }
    pthread_mutex_unlock(&t->obj->mu);
    if (dynp_enabled()) {
        /* Base = guest-requested nice (NORMAL 0 when never set, as on
         * Windows); applied may be the demoted target if spawning
         * mid-demotion, and always undoes a demoted nice inherited
         * from the creating thread when not demoted. Register+apply
         * are atomic under g_dynp_mu (no late setpriority here). */
        dynp_register_and_apply(ktid, apply_nice ? nice_val : 0);
    } else {
        /* Registry off (HP_DYNPRIO=0): worker boost still applies;
         * EPERM falls back to the exact guest base. */
        int base_nice = apply_nice ? nice_val : 0;
        int want = worker_want_nice(base_nice);
        if (setpriority(PRIO_PROCESS, 0, want) != 0
                && want < base_nice && (errno == EPERM || errno == EACCES))
            setpriority(PRIO_PROCESS, 0, worker_capped_base(base_nice));
    }
    t_thr = t;
    w64_preset_tid = t->tid;
    CPU *c = w64_cpu();          /* guest stack, TEB, TLS, DLL_THREAD_ATTACH callbacks */
    if (!_setjmp(t->exit_jb)) {
        uint64_t r = w64_call(c, t->start, 1, t->param);
        t->exit_code = (uint32_t)r;
    }
    fls_run_callbacks(c);
    w64_thread_detach();
    dynp_unregister(ktid);   /* before exit is published: no tid reuse race */
    pthread_mutex_lock(&t->obj->mu);
    t->obj->exited = 1;
    t->obj->code = t->exit_code;
    wobj_wake_unlock(t->obj, 1, 1);
    t_thr = NULL;
    free(t);
    return NULL;
}

/* 10107 (audit B1/B2): one checked spawn for the guest-callback
 * host threads (threadpool timer/work, registered waits, timer
 * queues, waitable-timer dispatcher). Always detached -- every
 * owner here closes cooperatively or never joins, and a joinable
 * thread that is never joined retains its descriptor and stack
 * for the life of the process. The attr is always destroyed and
 * a failed pthread_create is logged and returned, never ignored
 * (the old sites detached an uninitialised pthread_t on failure
 * or left a pending counter that no thread would decrement).
 * stack_bytes 0 = platform default stack. */
static int spawn_detached_thread(void *(*fn)(void *), void *arg,
                                 size_t stack_bytes, const char *what)
{
    pthread_attr_t at;
    pthread_attr_init(&at);
    if (stack_bytes) pthread_attr_setstacksize(&at, stack_bytes);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int err = pthread_create(&th, &at, fn, arg);
    pthread_attr_destroy(&at);
    if (err)
        w64_log("[thread] %s pthread_create failed: err=%d (%s)",
                what, err, strerror(err));
    return err;
}

static void CreateThread_(CPU *c)
{
    thr_t *t = calloc(1, sizeof *t);
    if (!t) { w64_set_last_error(ERROR_NOT_ENOUGH_MEMORY); RET(0); }
    t->start = A(2); t->param = A(3); t->tid = w64_alloc_tid();
    t->obj = wobj_alloc(H_THREAD);
    t->obj->tid = t->tid;
    if (AU(4) & 4) t->obj->start_hold = 1;          /* CREATE_SUSPENDED */
    uint64_t h = w64_handle_new(H_THREAD, t->obj);
    pthread_attr_t at;
    pthread_attr_init(&at);
#ifdef W64_LAZY_JIT
    pthread_attr_setstacksize(&at, 8u << 20);
#else
    pthread_attr_setstacksize(&at, 64u << 20);      /* lifted frames live on the host stack */
#endif
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int perr = pthread_create(&t->obj->th, &at, thread_main, t);
    pthread_attr_destroy(&at);
    if (perr) { w64_log("[thread] pthread_create failed: err=%d (%s)", perr, strerror(perr)); w64_handle_close(h); free(t); w64_set_last_error(ERROR_NOT_ENOUGH_MEMORY); RET(0); }
    if (A(5)) wr32(A(5), (uint32_t)t->tid);
    if (w64_trace) w64_log("[thread] start %#llx param %#llx", (unsigned long long)t->start, (unsigned long long)t->param);
    RET(h);
}
/* ---- thread pool timers: a host thread per timer calls fn(instance, context, timer) ---- */
typedef struct { uint64_t fn, ctx; pthread_mutex_t m; pthread_cond_t cv; uint64_t due_ns; uint32_t period; int armed, closing, running; } tptimer_t;
static void *tptimer_main(void *arg)
{
    w64_thread_affinity_reset();
    w64_thread_affinity_follow_bg("tp-timer"); /* HP_CPUSET_FOLLOW only */
    w64_topo_adapt_clamp_self(); /* inherited main/present -12 -> cap */
    tptimer_t *t = arg;
    pthread_mutex_lock(&t->m);
    while (!t->closing) {
        if (!t->armed) { pthread_cond_wait(&t->cv, &t->m); continue; }
        uint64_t now = w64_now_ns();
        if (now < t->due_ns) {
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            uint64_t d = t->due_ns - now;
            ts.tv_sec += (time_t)(d / 1000000000ull); ts.tv_nsec += (long)(d % 1000000000ull);
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&t->cv, &t->m, &ts);
            continue;
        }
        if (t->period) t->due_ns += (uint64_t)t->period * 1000000ull; else t->armed = 0;
        t->running = 1;
        pthread_mutex_unlock(&t->m);
        CPU *c = w64_cpu();
        w64_call(c, t->fn, 3, 0ull, t->ctx, (uint64_t)(uintptr_t)t);
        pthread_mutex_lock(&t->m);
        t->running = 0;
        pthread_cond_broadcast(&t->cv);
    }
    pthread_mutex_unlock(&t->m);
    return NULL;
}
static void CreateThreadpoolTimer_(CPU *c)
{
    tptimer_t *t = calloc(1, sizeof *t);
    if (!t) { w64_set_last_error(ERROR_NOT_ENOUGH_MEMORY); RET(0); }
    t->fn = A(0); t->ctx = A(1);
    pthread_mutex_init(&t->m, NULL); pthread_cond_init(&t->cv, NULL);
    /* Detached, not joined at close: CloseThreadpoolTimer is
     * cooperative (closing flag) and may run inside the timer's
     * own callback, where a join would deadlock. */
    if (spawn_detached_thread(tptimer_main, t, 64u << 20,
                              "threadpool timer")) {
        pthread_mutex_destroy(&t->m);
        pthread_cond_destroy(&t->cv);
        free(t);
        w64_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        RET(0);
    }
    RET((uintptr_t)t);
}
static void SetThreadpoolTimer_(CPU *c)                  /* (timer, FILETIME *due, period ms, window) */
{
    tptimer_t *t = AP(0);
    pthread_mutex_lock(&t->m);
    if (!A(1)) t->armed = 0;
    else {
        int64_t due = (int64_t)rd64(A(1));
        uint64_t now = w64_now_ns();
        if (due < 0) t->due_ns = now + (uint64_t)(-due) * 100ull;
        else {                                            /* absolute FILETIME */
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            int64_t ft_now = 116444736000000000ll + (int64_t)ts.tv_sec * 10000000ll + ts.tv_nsec / 100;
            t->due_ns = now + (due > ft_now ? (uint64_t)(due - ft_now) * 100ull : 0);
        }
        t->period = AU(2); t->armed = 1;
    }
    pthread_cond_broadcast(&t->cv);
    pthread_mutex_unlock(&t->m);
    RETV();
}
static void WaitForThreadpoolTimerCallbacks_(CPU *c)
{
    tptimer_t *t = AP(0);
    pthread_mutex_lock(&t->m);
    if (AU(1)) t->armed = 0;
    while (t->running) pthread_cond_wait(&t->cv, &t->m);
    pthread_mutex_unlock(&t->m);
    RETV();
}
static void CloseThreadpoolTimer_(CPU *c)
{
    tptimer_t *t = AP(0);
    pthread_mutex_lock(&t->m); t->closing = 1; t->armed = 0; pthread_cond_broadcast(&t->cv); pthread_mutex_unlock(&t->m);
    RETV();                                               /* the thread exits on its own; t is leaked */
}
static void GetTickCount64_(CPU *c) { RET(w64_tick_ms()); }   /* wave12 item 2: CNTVCT fast path */
static void GetCurrentProcessorNumber_(CPU *c) { int n = sched_getcpu(); RET(n < 0 ? 0 : (uint32_t)n); }
static void FlushProcessWriteBuffers_(CPU *c) { __atomic_thread_fence(__ATOMIC_SEQ_CST); RETV(); }
static void GetCurrentPackageId_(CPU *c) { RET(15700); }            /* APPMODEL_ERROR_NO_PACKAGE */
static void CreateSymbolicLinkW_(CPU *c) { w64_set_last_error(1314); RET(0); }

/* ---- WaitOnAddress / WakeByAddress* ----
 * Unity's baselib futex (job system workers, semaphores) and the MSVC STL atomic waits. 4- and
 * 8-byte waits are Linux futexes on the (identity-mapped) address itself - an 8-byte wait sleeps
 * on its low word; every value change is followed by a wake on the same address, so a change of
 * the high word alone still wakes it. Other sizes share one condition variable. One condition
 * for everything woke all ~20 job workers for every single wake (sys time, latency). */
#include <linux/futex.h>
static pthread_mutex_t g_woa_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_woa_cv = PTHREAD_COND_INITIALIZER;
static int g_woa_slow_waiters;
/* wave12 item 4: one bucket per cache line (4 KiB). Adjacent buckets
 * are unrelated addresses; packed 4-byte buckets meant a waiter
 * registering on one address invalidated 15 neighbouring buckets
 * that wakers on other cores were reading. */
static hp_w12_counter32_t g_woa_fast_waiters[64];
static inline unsigned woa_bucket(const void *addr) {
    return (unsigned)(((uintptr_t)addr >> 2) * 2654435761u >> 26) & 63u;
}
static long futex_op(void *addr, int op, uint32_t val, const struct timespec *ts)
{
    return syscall(SYS_futex, addr, op | FUTEX_PRIVATE_FLAG, val, ts, NULL, 0);
}
static uint32_t wait_on_address_inner(CPU *c)
{
    const void *addr = AP(0), *cmp = AP(1);
    size_t n = (size_t)A(2);
    uint32_t ms = AU(3);
    if (n > 8) n = 8;
    if ((n == 4 || n == 8) && !((uintptr_t)addr & (n - 1))) {
        if (memcmp(addr, cmp, n)) return 1;
        uint32_t expect; memcpy(&expect, cmp, 4);
        struct timespec ts, *tp = NULL;
        if (ms != 0xFFFFFFFFu) { ts.tv_sec = ms / 1000; ts.tv_nsec = (long)(ms % 1000) * 1000000; tp = &ts; }
        unsigned b = woa_bucket(addr);
        atomic_fetch_add_explicit(&g_woa_fast_waiters[b].v, 1, memory_order_seq_cst);
        if (memcmp(addr, cmp, n)) {
            atomic_fetch_sub_explicit(&g_woa_fast_waiters[b].v, 1, memory_order_relaxed);
            return 1;
        }
        long r = futex_op((void *)addr, FUTEX_WAIT, expect, tp);
        atomic_fetch_sub_explicit(&g_woa_fast_waiters[b].v, 1, memory_order_relaxed);
        if (r < 0 && errno == ETIMEDOUT) { w64_set_last_error(1460 /* ERROR_TIMEOUT */); return 0; }
        return 1;                                   /* woken, value changed (EAGAIN) or signal */
    }
    pthread_mutex_lock(&g_woa_mu);
    if (memcmp(addr, cmp, n)) { pthread_mutex_unlock(&g_woa_mu); return 1; }
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t add = ms == 0xFFFFFFFFu ? 50ull * 1000000 : (uint64_t)ms * 1000000;   /* re-check at least every 50 ms */
    ts.tv_sec += (time_t)(add / 1000000000); ts.tv_nsec += (long)(add % 1000000000);
    if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    g_woa_slow_waiters++;
    int r = pthread_cond_timedwait(&g_woa_cv, &g_woa_mu, &ts);
    g_woa_slow_waiters--;
    pthread_mutex_unlock(&g_woa_mu);
    if (r && ms != 0xFFFFFFFFu) { w64_set_last_error(1460 /* ERROR_TIMEOUT */); return 0; }
    return 1;
}
static void WaitOnAddress_(CPU *c)
{
    uint64_t wm_t0 = wm_begin(HP_WM_WOA);
    uint32_t r = wait_on_address_inner(c);
    wm_end(HP_WM_WOA, wm_t0);
    RET(r);
}
static void wake_by_address(const void *addr, int all)
{
    if (!((uintptr_t)addr & 3)) {
        atomic_thread_fence(memory_order_seq_cst);
        if (__builtin_expect(atomic_load_explicit(&g_woa_fast_waiters[woa_bucket(addr)].v, memory_order_relaxed) != 0, 0))
            futex_op((void *)addr, FUTEX_WAKE, all ? 0x7FFFFFFF : 1, NULL);
    }
    if (__atomic_load_n(&g_woa_slow_waiters, __ATOMIC_RELAXED)) {
        pthread_mutex_lock(&g_woa_mu); pthread_cond_broadcast(&g_woa_cv); pthread_mutex_unlock(&g_woa_mu);
    }
}
static void WakeByAddressSingle_(CPU *c) { wake_by_address(AP(0), 0); RETV(); }
static void WakeByAddressAll_(CPU *c) { wake_by_address(AP(0), 1); RETV(); }

/* ---- SuspendThread / ResumeThread / GetThreadContext (core.c parks threads at import calls) ---- */
int w64_thread_suspend(uint64_t tid);
int w64_thread_resume(uint64_t tid);
CPU *w64_thread_cpu(uint64_t tid);
static uint64_t thread_tid(uint64_t h)
{
    if (h == (uint64_t)-2) return w64_thread_id();
    wobj_t *o = wobj(h);
    return o && o->kind == H_THREAD ? o->tid : 0;
}
static void SuspendThread_(CPU *c)
{
    wobj_t *o = A(0) == (uint64_t)-2 ? NULL : wobj(A(0));
    if (o && o->kind == H_THREAD && o->start_hold > 0) { pthread_mutex_lock(&o->mu); int p = o->start_hold++; pthread_mutex_unlock(&o->mu); RET((uint32_t)p); }
    int r = w64_thread_suspend(thread_tid(A(0)));
    RET(r < 0 ? 0xFFFFFFFFu : (uint32_t)r);
}
static void ResumeThread_(CPU *c)
{
    wobj_t *o = A(0) == (uint64_t)-2 ? NULL : wobj(A(0));
    if (o && o->kind == H_THREAD && o->start_hold > 0) {
        pthread_mutex_lock(&o->mu);
        int p = o->start_hold--;
        wobj_wake_unlock(o, 1, 1);
        RET((uint32_t)p);
    }
    int r = w64_thread_resume(thread_tid(A(0)));
    RET(r < 0 ? 0xFFFFFFFFu : (uint32_t)r);
}
/* CONTEXT (x64): Rax at 0x78 ... R15 at 0xF0, Rip 0xF8, MxCsr 0x34, EFlags 0x44, Xmm0 at 0x1A0 */
static void GetThreadContext_(CPU *c)
{
    CPU *t = w64_thread_cpu(thread_tid(A(0)));
    if (!t) { w64_set_last_error(6); RET(0); }
    uint8_t *ctx = AP(1);
    uint64_t regs[16] = { t->rax, t->rcx, t->rdx, t->rbx, t->rsp, t->rbp, t->rsi, t->rdi,
                          t->r8, t->r9, t->r10, t->r11, t->r12, t->r13, t->r14, t->r15 };
    memcpy(ctx + 0x78, regs, sizeof regs);
    memcpy(ctx + 0xF8, &t->rip, 8);
    memcpy(ctx + 0x34, &t->mxcsr, 4);
    for (int i = 0; i < 16; i++) memcpy(ctx + 0x1A0 + 16 * i, &t->xmm[i], 16);
    RET(1);
}
static void GetThreadId_(CPU *c) { RET(thread_tid(A(0))); }
/* DuplicateHandle(GetCurrentThread()) is how threads hand out a real handle to themselves. */
static void DuplicateHandle_(CPU *c)
{
    uint64_t src = A(1), out = A(3);
    if (src == (uint64_t)-2) {
        wobj_t *o = wobj_alloc(H_THREAD);
        o->tid = w64_thread_id();
        if (out) wr64(out, w64_handle_new(H_THREAD, o));
        RET(1);
    }
    if (out) wr64(out, src);
    RET(1);
}

static void ExitThread_(CPU *c)
{
    if (t_thr) { t_thr->exit_code = AU(0); _longjmp(t_thr->exit_jb, 1); }
    w64_log("ExitThread on a thread not created by CreateThread");
    pthread_exit(NULL);
}
static void FreeLibraryAndExitThread_(CPU *c)
{
    if (t_thr) { t_thr->exit_code = AU(1); _longjmp(t_thr->exit_jb, 1); }
    pthread_exit(NULL);
}
static void GetExitCodeThread_(CPU *c)
{
    wobj_t *o = wobj(A(0));
    if (!o) RET(0);
    wr32(A(1), o->exited ? o->code : 259 /* STILL_ACTIVE */);
    RET(1);
}
static void GetCurrentThread_(CPU *c) { RET((uint64_t)-2); }
static void GetCurrentThreadId_(CPU *c) { RET((uint32_t)w64_thread_id()); }
static void GetCurrentProcess_(CPU *c) { RET((uint64_t)-1); }
static void GetCurrentProcessId_(CPU *c) { RET(0x100); }
static int win_prio_to_nice(int p)
{
    if (p >= 15) return -16; /* THREAD_PRIORITY_TIME_CRITICAL (audio) */
    if (p >= 2)  return -10; /* THREAD_PRIORITY_HIGHEST */
    if (p >= 1)  return -6;  /* THREAD_PRIORITY_ABOVE_NORMAL */
    if (p == 0)  return 0;   /* THREAD_PRIORITY_NORMAL */
    if (p >= -1) return 4;   /* THREAD_PRIORITY_BELOW_NORMAL */
    return 10;               /* THREAD_PRIORITY_LOWEST / IDLE */
}
static void SetThreadPriority_(CPU *c)
{
    uint64_t h = A(0);
    int nice_val = win_prio_to_nice(AI(1));
    if (h == (uint64_t)-2) {
        pid_t self = (pid_t)syscall(SYS_gettid);
        dynp_set_base_and_apply(self, nice_val);
        RET(1);
    }
    wobj_t *o = wobj(h);
    if (!o || o->kind != H_THREAD) RET(0);
    pthread_mutex_lock(&o->mu);
    o->want_nice = nice_val;
    o->has_nice = 1;
    pid_t ktid = o->linux_tid;
    pthread_mutex_unlock(&o->mu);
    /* dynp_set_base_and_apply records the guest base and applies
     * under g_dynp_mu; while demoted the applied value is the demoted
     * target (above-normal bases apply at once). Not-yet-started
     * threads pick the base up in thread_main. */
    if (ktid > 0) dynp_set_base_and_apply(ktid, nice_val);
    RET(1);
}
/* wave12 item 6: bounded pause backoff for Sleep(0)/SleepEx(0)/
 * SwitchToThread (policy in hp_wave12.h). At most 3 consecutive
 * calls pause (16/64/256 relax hints) instead of sched_yield; the
 * next always yields, so a ready thread that must make progress on
 * this core is delayed by a bounded pause, never held. Counts are
 * TLS-batched (flush every 1024 events) into one line -- paused and
 * yielded are written together by the same flush, true sharing --
 * and logged rate-limited per ~1M paused calls. HP_YIELD_BACKOFF=0
 * restores unconditional sched_yield. Sleep(>=1) below is unchanged:
 * shortening a real sleep would break frame pacing and starve the
 * producer the sleeper is waiting for. */
static struct {
    _Alignas(64) _Atomic uint64_t paused;   /* yielded shares this line */
    _Atomic uint64_t yielded;
} g_yield_stats;
_Static_assert(sizeof(g_yield_stats) == 64, "yield stats one cache line");
static _Atomic int g_yield_on = -1;   /* -1 unknown, 0 off, 1 on */
/* Weeks-plan item 2 (10111, opt-in, default OFF): worker
 * busy-wait nap, policy in hp_worker_yield.h. HP_WORKER_YIELD=1
 * exactly (hp_sched_env_on, same contract as HP_CS_STATS:
 * exported by Re7Activity from the Performance toggle, default
 * OFF; debug.re7recomp.env HP_WORKER_YIELD=0/1 wins natively).
 * The wave12 backoff still leaves 1 sched_yield per 4 poll
 * calls forever (owner log 2026-12-27: sched_yield 22-32% of
 * sampler samples, worker fn 0x1421b6a38 pct_guest 5-15%,
 * main_n=0); when on, the HP_WY_YIELD_LIMIT-th consecutive tight
 * would-be yield naps HP_WY_SLEEP_NS instead. Isolated yields
 * (gap > 2 ms) never sleep; Sleep(>=1) untouched; guest return
 * values untouched. OFF cost: one relaxed atomic load + branch,
 * no extra clock read (the tick below is the one the wave12
 * gate already read; it is read when either gate is on, and
 * when both are off nothing is read, exactly as before), no
 * RMW. Counts are TLS-batched into their own cache line and
 * logged rate-limited, same spirit as [yield]. */
static struct {
    _Alignas(64) _Atomic uint64_t slept;   /* yielded shares this line */
    _Atomic uint64_t yielded;
} g_worker_yield_stats;
_Static_assert(sizeof(g_worker_yield_stats) == 64,
               "worker-yield stats one cache line");
static _Atomic int g_worker_yield_on = -1;   /* -1 unknown, 0 off, 1 on */
/* HP_YIELD_FUTEX=1 (opt-in, default OFF; lulu's proposal): the
 * would-be sched_yield() of a tight poll burst (gap <= 2 ms, same
 * burst gate as wave12 item 6 and HP_WORKER_YIELD) waits on a
 * per-thread futex word with FUTEX_WAIT_PRIVATE and a bounded
 * HP_YF_TIMEOUT_NS (200 us) instead of calling sched_yield().
 * Isolated yields (gap > 2 ms, first call, backwards clock) still
 * sched_yield() exactly as before; the futex word is never changed,
 * so the wait always ends by timeout/EINTR and the guest re-polls,
 * never a lock. OFF cost: one relaxed atomic load + branch; the
 * tick read is the one the other gates already pay for. Counts are
 * TLS-batched into their own cache line and logged rate-limited
 * like [worker-yield]. Nothing here touches D3D/swapchain,
 * resolution, re7.exe or the black-screen flags. */
static struct {
    _Alignas(64) _Atomic uint64_t slept;   /* yielded shares this line */
    _Atomic uint64_t yielded;
} g_yield_futex_stats;
_Static_assert(sizeof(g_yield_futex_stats) == 64,
               "yield-futex stats one cache line");
static _Atomic int g_yield_futex_on = -1;   /* -1 unknown, 0 off, 1 on */
void w64_yield_backoff(void)
{
    int on = atomic_load_explicit(&g_yield_on, memory_order_relaxed);
    if (__builtin_expect(on < 0, 0)) {
        const char *e = getenv("HP_YIELD_BACKOFF");
        int want = !(e && *e && atoi(e) == 0);
        int expected = -1;
        if (atomic_compare_exchange_strong_explicit(
                &g_yield_on, &expected, want,
                memory_order_relaxed, memory_order_relaxed)) {
            on = want;
            w64_log("[yield] backoff=%s max_pause_burst=%u",
                    on ? "on" : "off(HP_YIELD_BACKOFF=0)",
                    HP_W12_YIELD_MAX_PAUSE);
        } else {
            on = expected;
        }
    }
    int wy = atomic_load_explicit(&g_worker_yield_on,
                                  memory_order_relaxed);
    if (__builtin_expect(wy < 0, 0)) {
        int want = hp_sched_env_on(getenv("HP_WORKER_YIELD"));
        int expected = -1;
        if (atomic_compare_exchange_strong_explicit(
                &g_worker_yield_on, &expected, want,
                memory_order_relaxed, memory_order_relaxed)) {
            wy = want;
            if (wy)
                w64_log("[worker-yield] on (HP_WORKER_YIELD=1 opt-in; every %uth tight yield naps %llu us instead of sched_yield, isolated yields never sleep; measure frame ms, no FPS claim)",
                        HP_WY_YIELD_LIMIT,
                        (unsigned long long)(HP_WY_SLEEP_NS / 1000ull));
        } else {
            wy = expected;
        }
    }
    int yf = atomic_load_explicit(&g_yield_futex_on,
                                  memory_order_relaxed);
    if (__builtin_expect(yf < 0, 0)) {
        int want = hp_sched_env_on(getenv("HP_YIELD_FUTEX"));
        int expected = -1;
        if (atomic_compare_exchange_strong_explicit(
                &g_yield_futex_on, &expected, want,
                memory_order_relaxed, memory_order_relaxed)) {
            yf = want;
            if (yf)
                w64_log("[yield-futex] on (HP_YIELD_FUTEX=1 opt-in; tight yield gap <= %llu ms waits FUTEX_WAIT_PRIVATE up to %llu us instead of sched_yield, isolated yields never wait; measure frame ms, no FPS claim)",
                        (unsigned long long)HP_WY_GAP_MS,
                        (unsigned long long)(HP_YF_TIMEOUT_NS / 1000ull));
        } else {
            yf = expected;
        }
    }
    /* One TLS block for every yield-gate counter: with -fPIC on Android
     * each separate __thread access is a TLSDESC resolver call, while
     * one struct is resolved once per call (clang-18 disassembly). */
    static __thread struct {
        hp_w12_yield_t yield;
        hp_wy_t wy;
        hp_yf_t yf;
        uint32_t paused, yielded;
        uint32_t wy_slept, wy_yielded;
        uint32_t yf_slept, yf_yielded;
    } t;
    /* Per-thread futex word for HP_YIELD_FUTEX: 4-byte aligned,
     * never written, so FUTEX_WAIT can only end by timeout or
     * signal (EAGAIN never happens). Private to this thread. */
    static __thread uint32_t t_yf_word;
    /* Burst gate: only tight poll loops pause; an isolated yield
     * (gap > 2 ms, e.g. once per frame) sched_yields as before.
     * w64_tick_ms is the cntvct fast path, still far cheaper than
     * the sched_yield syscall it can avoid. One tick read serves
     * both gates. */
    uint64_t now_ms = (on || wy || yf) ? w64_tick_ms() : 0;
    uint32_t pause = on ? hp_w12_yield_decide_at(&t.yield, now_ms) : 0;
    if (pause) {
        while (pause--) w64_cpu_relax();
        t.paused++;
    } else if (wy && hp_wy_decide_at(&t.wy, now_ms) == HP_WY_SLEEP) {
        /* Bounded nap instead of this sched_yield. EINTR just
         * returns early and the guest re-polls; never loop to
         * make up the full nap. */
        struct timespec ts = { 0, (long)HP_WY_SLEEP_NS };
        nanosleep(&ts, NULL);
        t.wy_slept++;
    } else {
        if (yf && hp_yf_tight_at(&t.yf, now_ms)) {
            /* Bounded futex wait replacing this tight sched_yield.
             * The word never changes, so this always returns at
             * the 200 us timeout (or EINTR); never a loop. */
            struct timespec ts = { 0, (long)HP_YF_TIMEOUT_NS };
            futex_op(&t_yf_word, FUTEX_WAIT, 0, &ts);
            t.yf_slept++;
        } else {
            sched_yield();
            t.yielded++;
            if (wy) t.wy_yielded++;
            if (yf) t.yf_yielded++;
        }
    }
    if (__builtin_expect(t.paused + t.yielded + t.wy_slept + t.yf_slept +
                             t.yf_yielded >= 1024, 0)) {
        uint64_t prev = atomic_fetch_add_explicit(&g_yield_stats.paused,
                                                  t.paused, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_yield_stats.yielded,
                                  t.yielded, memory_order_relaxed);
        if ((prev >> 20) != ((prev + t.paused) >> 20))
            w64_log("[yield] paused=%llu yielded=%llu",
                    (unsigned long long)(prev + t.paused),
                    (unsigned long long)atomic_load_explicit(
                        &g_yield_stats.yielded, memory_order_relaxed));
        t.paused = t.yielded = 0;
        if (t.wy_slept | t.wy_yielded) {
            uint64_t prev_slept = atomic_fetch_add_explicit(
                &g_worker_yield_stats.slept, t.wy_slept,
                memory_order_relaxed);
            atomic_fetch_add_explicit(&g_worker_yield_stats.yielded,
                                      t.wy_yielded, memory_order_relaxed);
            /* First flushed sleep proves it engaged; then one
             * line per 32768 sleeps (sleeps are <=1/32 of yields,
             * so this is rarer than the [yield] line). */
            if ((prev_slept == 0 && t.wy_slept) ||
                (prev_slept >> 15) != ((prev_slept + t.wy_slept) >> 15))
                w64_log("[worker-yield] slept=%llu yielded=%llu sleep_us=%llu (HP_WORKER_YIELD=1 opt-in)",
                        (unsigned long long)(prev_slept + t.wy_slept),
                        (unsigned long long)atomic_load_explicit(
                            &g_worker_yield_stats.yielded,
                            memory_order_relaxed),
                        (unsigned long long)(HP_WY_SLEEP_NS / 1000ull));
            t.wy_slept = t.wy_yielded = 0;
        }
        if (t.yf_slept | t.yf_yielded) {
            uint64_t prev_yf = atomic_fetch_add_explicit(
                &g_yield_futex_stats.slept, t.yf_slept,
                memory_order_relaxed);
            atomic_fetch_add_explicit(&g_yield_futex_stats.yielded,
                                      t.yf_yielded, memory_order_relaxed);
            /* First flushed wait proves it engaged; then one line
             * per 32768 waits, same cadence as [worker-yield]. */
            if ((prev_yf == 0 && t.yf_slept) ||
                (prev_yf >> 15) != ((prev_yf + t.yf_slept) >> 15))
                w64_log("[yield-futex] slept=%llu yielded=%llu timeout_us=%llu (HP_YIELD_FUTEX=1 opt-in)",
                        (unsigned long long)(prev_yf + t.yf_slept),
                        (unsigned long long)atomic_load_explicit(
                            &g_yield_futex_stats.yielded,
                            memory_order_relaxed),
                        (unsigned long long)(HP_YF_TIMEOUT_NS / 1000ull));
            t.yf_slept = t.yf_yielded = 0;
        }
    }
}
/* Mapa do peso snapshot for the superlog thread (once per
 * 150-present window, never per frame): cumulative wait counters
 * above + lock totals from the [cs-stats] registries (same scan
 * and mutexes as w64_cs_srw_stats_log; valid only with
 * HP_CS_STATS=1) + the pre-existing yield counters. Deleted CS
 * locks take their counters with them, so lock totals can shrink
 * between snapshots; the superlog clamps deltas at 0 and labels
 * them. Returns 1 when telemetry counting is on. */
int hp_waitmap_snapshot(hp_waitmap_t *out)
{
    if (!out)
        return 0;
    memset(out, 0, sizeof *out);
    for (int i = 0; i < HP_WM_N; i++) {
        out->calls[i] = atomic_load_explicit(&g_wm_calls[i],
                                             memory_order_relaxed);
        out->sampled_n[i] = atomic_load_explicit(&g_wm_sampled_n[i],
                                                 memory_order_relaxed);
        out->sampled_ns[i] = atomic_load_explicit(&g_wm_sampled_ns[i],
                                                  memory_order_relaxed);
    }
    out->sleep_req_ms = atomic_load_explicit(&g_wm_sleep_req_ms,
                                             memory_order_relaxed);
    out->sleep_inf_calls = atomic_load_explicit(&g_wm_sleep_inf_calls,
                                                memory_order_relaxed);
    out->yield_paused = atomic_load_explicit(&g_yield_stats.paused,
                                             memory_order_relaxed);
    out->yield_yielded = atomic_load_explicit(&g_yield_stats.yielded,
                                              memory_order_relaxed);
    out->yield_napped = atomic_load_explicit(&g_worker_yield_stats.slept,
                                             memory_order_relaxed);
    out->yield_futex_slept = atomic_load_explicit(
        &g_yield_futex_stats.slept, memory_order_relaxed);
    out->yield_futex_yielded = atomic_load_explicit(
        &g_yield_futex_stats.yielded, memory_order_relaxed);
    if (cs_stats_on()) {
        out->lock_valid = 1;
        pthread_mutex_lock(&g_cs_init_mu);
        for (int i = 0; i < g_cs_reg_n; i++) {
            cs_lock_t *m = g_cs_reg[i];
            out->lock_entries +=
                atomic_load_explicit(&m->entries, memory_order_relaxed);
            out->lock_contended +=
                atomic_load_explicit(&m->contended, memory_order_relaxed);
            out->lock_wait_ns +=
                atomic_load_explicit(&m->wait_ns, memory_order_relaxed);
            out->lock_futex_ns +=
                atomic_load_explicit(&m->futex_ns, memory_order_relaxed);
        }
        pthread_mutex_unlock(&g_cs_init_mu);
        pthread_mutex_lock(&g_lazy_mu);
        for (int i = 0; i < g_srw_reg_n; i++) {
            srw_t *m = g_srw_reg[i];
            out->lock_entries +=
                atomic_load_explicit(&m->entries_x, memory_order_relaxed) +
                atomic_load_explicit(&m->entries_s, memory_order_relaxed);
            out->lock_contended +=
                atomic_load_explicit(&m->contended, memory_order_relaxed);
            out->lock_wait_ns +=
                atomic_load_explicit(&m->wait_ns, memory_order_relaxed);
            out->lock_futex_ns +=
                atomic_load_explicit(&m->futex_ns, memory_order_relaxed);
        }
        pthread_mutex_unlock(&g_lazy_mu);
    }
    return hp_sl_env_on();
}

/* Mapa memory categories: live gauges that already exist (memfd
 * big-block arena + VirtualAlloc). Read once per window by the
 * superlog thread; plain relaxed reads, telemetry only. */
void hp_memmap_totals(hp_memmap_t *out)
{
    if (!out)
        return;
    out->arena_bytes = g_arena_live;
    out->vmem_bytes = w64_vmem_live;
}

static void Sleep_(CPU *c)
{
    uint32_t ms = AU(0);
    if (ms == 0) { w64_yield_backoff(); RETV(); }
    /* Mapa: finite sleep counts + requested ms + 1-in-64 actual
     * duration (Sleep(0) is yield, counted by the yield counters).
     * Sleep(INFINITE) is not a finite sleep: count it with the
     * SleepEx(INFINITE) calls so req_ms/est stay finite-sleep
     * only; the usleep below is unchanged. */
    if (ms == INFINITE_ && wm_on_fast())
        atomic_fetch_add_explicit(&g_wm_sleep_inf_calls, 1,
                                  memory_order_relaxed);
    uint64_t wm_t0 = ms == INFINITE_ ? 0 : wm_begin(HP_WM_SLEEP);
    if (ms != INFINITE_ && wm_on_fast())
        atomic_fetch_add_explicit(&g_wm_sleep_req_ms, ms,
                                  memory_order_relaxed);
    usleep((useconds_t)ms * 1000);
    wm_end(HP_WM_SLEEP, wm_t0);
    RETV();
}

/* ------------------------------------------------------------------ TLS / FLS */
static int g_tls_used[1088];
static pthread_mutex_t g_tls_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t tls_slot_addr(uint32_t i)
{
    uint64_t teb = (uint64_t)(uintptr_t)w64_teb;
    if (i < 64) return teb + TEB_TLS_SLOTS + 8 * i;
    uint64_t ex = rd64(teb + TEB_TLS_EXP);
    if (!ex) { ex = (uint64_t)(uintptr_t)calloc(1024, 8); wr64(teb + TEB_TLS_EXP, ex); }
    return ex + 8 * (uint64_t)(i - 64);
}
static void TlsAlloc_(CPU *c)
{
    pthread_mutex_lock(&g_tls_mu);
    for (uint32_t i = 0; i < 1088; i++)
        if (!g_tls_used[i]) { g_tls_used[i] = 1; pthread_mutex_unlock(&g_tls_mu); RET(i); }
    pthread_mutex_unlock(&g_tls_mu);
    RET(0xFFFFFFFFu);
}
static void TlsFree_(CPU *c) { uint32_t i = AU(0); if (i < 1088) g_tls_used[i] = 0; RET(1); }
static void TlsGetValue_(CPU *c) { uint32_t i = AU(0); w64_set_last_error(0); RET(i < 1088 ? rd64(tls_slot_addr(i)) : 0); }
static void TlsSetValue_(CPU *c) { uint32_t i = AU(0); if (i >= 1088) RET(0); wr64(tls_slot_addr(i), A(1)); RET(1); }

static void FlsAlloc_(CPU *c)
{
    pthread_mutex_lock(&g_fls_mu);
    for (uint32_t i = 1; i < FLS_MAX; i++)
        if (!g_fls_used[i]) { g_fls_used[i] = 1; g_fls_cb[i] = A(0); pthread_mutex_unlock(&g_fls_mu); RET(i); }
    pthread_mutex_unlock(&g_fls_mu);
    RET(0xFFFFFFFFu);
}
static void FlsFree_(CPU *c) { uint32_t i = AU(0); if (i < FLS_MAX) { g_fls_used[i] = 0; g_fls_cb[i] = 0; } RET(1); }
static void FlsGetValue_(CPU *c) { uint32_t i = AU(0); RET(i < FLS_MAX ? t_fls[i] : 0); }
static void FlsSetValue_(CPU *c) { uint32_t i = AU(0); if (i >= FLS_MAX) RET(0); t_fls[i] = A(1); RET(1); }
/* HLE extra fast paths: mirror FlsGetValue_/FlsSetValue_ exactly. */
uint64_t w64_fls_get_fast(uint32_t i) { return i < FLS_MAX ? t_fls[i] : 0; }
int w64_fls_set_fast(uint32_t i, uint64_t v)
{
    if (i >= FLS_MAX) return 0;
    t_fls[i] = v;
    return 1;
}

/* ------------------------------------------------------------------ SList (global lock is enough) */
static pthread_mutex_t g_sl_mu = PTHREAD_MUTEX_INITIALIZER;
static void InitializeSListHead_(CPU *c) { memset(AP(0), 0, 16); RETV(); }
static void InterlockedPushEntrySList_(CPU *c)
{
    pthread_mutex_lock(&g_sl_mu);
    uint64_t head = A(0), e = A(1), old = rd64(head);
    wr64(e, old);
    wr64(head, e);
    wr16(head + 8, (uint16_t)(rd16(head + 8) + 1));
    pthread_mutex_unlock(&g_sl_mu);
    RET(old);
}

static void InterlockedPopEntrySList_(CPU *c)
{
    pthread_mutex_lock(&g_sl_mu);
    uint64_t head = A(0), e = rd64(head);
    if (e) { wr64(head, rd64(e)); wr16(head + 8, (uint16_t)(rd16(head + 8) - 1)); }
    pthread_mutex_unlock(&g_sl_mu);
    RET(e);
}
static void InterlockedFlushSList_(CPU *c)
{
    pthread_mutex_lock(&g_sl_mu);
    uint64_t head = A(0), e = rd64(head);
    wr64(head, 0); wr16(head + 8, 0);
    pthread_mutex_unlock(&g_sl_mu);
    RET(e);
}
static void QueryDepthSList_(CPU *c) { RET(rd16(A(0) + 8)); }

/* ------------------------------------------------------------------ more waiting */
static void SleepEx_(CPU *c)
{
    uint32_t ms = AU(0);
    if (ms == INFINITE_) {
        /* Counted, never timed: it does not return. */
        if (wm_on_fast())
            atomic_fetch_add_explicit(&g_wm_sleep_inf_calls, 1,
                                      memory_order_relaxed);
        for (;;) sleep(1000);
    }
    if (!ms) { w64_yield_backoff(); RET(0); }
    uint64_t wm_t0 = wm_begin(HP_WM_SLEEP);
    if (wm_on_fast())
        atomic_fetch_add_explicit(&g_wm_sleep_req_ms, ms,
                                  memory_order_relaxed);
    usleep(ms * 1000u);
    wm_end(HP_WM_SLEEP, wm_t0);
    RET(0);
}
/* RET(1) kept on both paths: the old code always claimed a switch;
 * returning 0 for a paused call would change caller-visible
 * behaviour for no proven benefit. */
static void SwitchToThread_(CPU *c) { w64_yield_backoff(); RET(1); }
static void WaitForMultipleObjectsEx_(CPU *c)
{
    uint32_t n = AU(0);
    uint64_t hs[64];
    if (n > 64) RET(WAIT_FAILED);
    for (uint32_t i = 0; i < n; i++) hs[i] = rd64(A(1) + 8 * i);
    RET(w64_wait_objs((int)n, hs, AI(2) != 0, AU(3)));
}
static void SetEvent_(CPU *c);
static void ReleaseSemaphore_(CPU *c);
static void SignalObjectAndWait_(CPU *c)                  /* (signal, wait, ms, alertable) */
{
    wobj_t *o = wobj(A(0));
    if (o) {
        if (o->kind == H_SEM) {
            if (!sem_post_fast(o, 1, 1, NULL)) {
                w64_set_last_error(ERROR_TOO_MANY_POSTS);
                RET(WAIT_FAILED);
            }
        } else if (o->kind == H_EVENT) {
            event_set_fast(o);
        } else {
            pthread_mutex_lock(&o->mu);
            if (o->kind == H_MUTEX && o->rec > 0 && --o->rec == 0) o->owner = 0;
            wobj_wake_unlock(o, 1, 0);
        }
    }
    uint64_t h = A(1);
    RET(w64_wait_objs(1, &h, 0, AU(2)));
}
static void OpenEventA_(CPU *c) { w64_set_last_error(2); RET(0); }

/* waitable timer = auto/manual event driven by one persistent host thread per timer */
/* Shared single-thread waitable-timer dispatcher (zero per-timer thread leaks, supports high-rate GMS2 frame pacing). */
#define WTIM_MAX 256
typedef struct {
    uint64_t h, due_ns;
    uint32_t period;
    int armed;
} wtim_t;
static wtim_t g_wtims[WTIM_MAX];
static pthread_mutex_t g_wtim_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wtim_cv;
static int g_wtim_started;

static void wtimer_disarm_handle(uint64_t h)
{
    pthread_mutex_lock(&g_wtim_mu);
    for (int i = 0; i < WTIM_MAX; i++) {
        if (g_wtims[i].h == h) { g_wtims[i].h = 0; g_wtims[i].armed = 0; break; }
    }
    pthread_mutex_unlock(&g_wtim_mu);
}

static void *wtimer_dispatch_main(void *arg)
{
    (void)arg;
    w64_thread_affinity_reset();
    w64_thread_affinity_follow_bg("wtimer"); /* HP_CPUSET_FOLLOW only */
    setpriority(PRIO_PROCESS, 0, -12);
    pthread_mutex_lock(&g_wtim_mu);
    for (;;) {
        uint64_t now = w64_now_ns();
        uint64_t earliest = UINT64_MAX;
        uint64_t fire[WTIM_MAX];
        int nfire = 0;
        for (int i = 0; i < WTIM_MAX; i++) {
            wtim_t *t = &g_wtims[i];
            if (!t->armed || !t->h) continue;
            if (t->due_ns <= now) {
                fire[nfire++] = t->h;
                if (t->period) {
                    uint64_t pns = (uint64_t)t->period * 1000000ull;
                    uint64_t next_due = t->due_ns + pns;
                    if (next_due < now) next_due = now + pns;
                    t->due_ns = next_due;
                    if (t->due_ns < earliest) earliest = t->due_ns;
                } else {
                    t->armed = 0;
                }
            } else if (t->due_ns < earliest) {
                earliest = t->due_ns;
            }
        }
        if (nfire > 0) {
            pthread_mutex_unlock(&g_wtim_mu);
            for (int k = 0; k < nfire; k++) {
                wobj_t *o = wobj(fire[k]);
                if (!o) { wtimer_disarm_handle(fire[k]); continue; }
                event_set_fast(o);
            }
            pthread_mutex_lock(&g_wtim_mu);
            continue;
        }
        if (earliest == UINT64_MAX) {
            pthread_cond_wait(&g_wtim_cv, &g_wtim_mu);
        } else {
            struct timespec ts = { (time_t)(earliest / 1000000000ull), (long)(earliest % 1000000000ull) };
            pthread_cond_timedwait(&g_wtim_cv, &g_wtim_mu, &ts);
        }
    }
    return NULL;
}

static void wtimer_ensure_started_locked(void)
{
    if (g_wtim_started) return;
    g_wtim_started = 1;
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&g_wtim_cv, &ca);
    pthread_condattr_destroy(&ca);
    if (spawn_detached_thread(wtimer_dispatch_main, NULL, 0,
                              "waitable-timer dispatcher"))
        g_wtim_started = 0; /* retry on the next timer call */
}

static void create_wtimer(CPU *c, int manual)
{
    wobj_t *o = wobj_alloc(H_EVENT);
    o->manual = manual;
    uint64_t h = w64_handle_new(H_EVENT, o);
    pthread_mutex_lock(&g_wtim_mu);
    wtimer_ensure_started_locked();
    int slot = -1;
    for (int i = 0; i < WTIM_MAX; i++) if (!g_wtims[i].h) { slot = i; break; }
    if (slot < 0) {
        for (int i = 0; i < WTIM_MAX; i++) if (!g_wtims[i].armed) { slot = i; break; }
    }
    if (slot >= 0) { g_wtims[slot].h = h; g_wtims[slot].armed = 0; g_wtims[slot].period = 0; g_wtims[slot].due_ns = 0; }
    pthread_mutex_unlock(&g_wtim_mu);
    RET(h);
}
static void CreateWaitableTimerExW_(CPU *c) { create_wtimer(c, (AU(2) & 1) != 0); }   /* CREATE_WAITABLE_TIMER_MANUAL_RESET */
static void CreateWaitableTimerA_(CPU *c) { create_wtimer(c, AI(1) != 0); }
/* SetWaitableTimer(h, LARGE_INTEGER *due (100 ns, < 0 relative), period ms, apc, arg, resume) */
static void SetWaitableTimer_(CPU *c)
{
    uint64_t h = A(0);
    wobj_t *o = wobj(h);
    if (!o) RET(0);
    int64_t due = (int64_t)rd64(A(1));
    event_reset_fast(o);
    uint64_t now = w64_now_ns(), target;
    if (due < 0) target = now + (uint64_t)(-due) * 100ull;
    else {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        int64_t ft_now = 116444736000000000ll + (int64_t)ts.tv_sec * 10000000ll + ts.tv_nsec / 100;
        target = now + (due > ft_now ? (uint64_t)(due - ft_now) * 100ull : 0);
    }
    pthread_mutex_lock(&g_wtim_mu);
    wtimer_ensure_started_locked();
    wtim_t *t = NULL;
    for (int i = 0; i < WTIM_MAX; i++) if (g_wtims[i].h == h) { t = &g_wtims[i]; break; }
    if (!t) {
        for (int i = 0; i < WTIM_MAX; i++) if (!g_wtims[i].h || !g_wtims[i].armed) { t = &g_wtims[i]; t->h = h; break; }
    }
    if (t) {
        t->due_ns = target;
        t->period = AU(2);
        t->armed = 1;
        pthread_cond_signal(&g_wtim_cv);
    }
    pthread_mutex_unlock(&g_wtim_mu);
    RET(t ? 1 : 0);
}

/* RegisterWaitForSingleObject(*out, handle, cb, ctx, ms, flags): cb(ctx, timedOut) on a host thread */
typedef struct { uint64_t h, cb, ctx; uint32_t ms, flags; volatile int stop; } rwait_t;
static void *rwait_main(void *arg)
{
    w64_thread_affinity_reset();
    w64_thread_affinity_follow_bg("rwait"); /* HP_CPUSET_FOLLOW only */
    w64_topo_adapt_clamp_self(); /* inherited main/present -12 -> cap */
    rwait_t *w = arg;
    CPU *c = w64_cpu();
    while (!w->stop) {
        uint32_t r = w64_wait_objs(1, &w->h, 0, w->ms == INFINITE_ ? 100 : w->ms);
        if (w->stop) break;
        if (r == WAIT_TIMEOUT && w->ms == INFINITE_) continue;
        w64_call(c, w->cb, 2, w->ctx, (uint64_t)(r == WAIT_TIMEOUT));
        if (w->flags & 8) break;                          /* WT_EXECUTEONLYONCE */
    }
    return NULL;
}
static void RegisterWaitForSingleObject_(CPU *c)
{
    rwait_t *w = calloc(1, sizeof *w);
    if (!w) { w64_set_last_error(ERROR_NOT_ENOUGH_MEMORY); RET(0); }
    w->h = A(1); w->cb = A(2); w->ctx = A(3); w->ms = AU(4); w->flags = (uint32_t)w64_arg(c, 5);
    if (spawn_detached_thread(rwait_main, w, 64u << 20,
                              "registered wait")) {
        free(w);
        if (A(0)) wr64(A(0), 0);
        w64_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        RET(0);
    }
    wr64(A(0), (uint64_t)(uintptr_t)w);
    RET(1);
}
static void UnregisterWait_(CPU *c) { rwait_t *w = AP(0); if (w) w->stop = 1; RET(1); }

/* timer queues: CreateTimerQueueTimer(*out, queue, cb, param, due ms, period ms, flags) -> cb(param, TRUE) */
typedef struct { uint64_t cb, prm; uint32_t due, period; volatile int stop; } tqt_t;
static void *tqt_main(void *arg)
{
    w64_thread_affinity_reset();
    w64_thread_affinity_follow_bg("tqt"); /* HP_CPUSET_FOLLOW only */
    w64_topo_adapt_clamp_self(); /* inherited main/present -12 -> cap */
    tqt_t *t = arg;
    CPU *c = w64_cpu();
    usleep(t->due * 1000u);
    while (!t->stop) {
        w64_call(c, t->cb, 2, t->prm, 1ull);
        if (!t->period) break;
        usleep(t->period * 1000u);
    }
    return NULL;
}
static void CreateTimerQueue_(CPU *c) { RET(0x7E0Eull); }
static void CreateTimerQueueTimer_(CPU *c)
{
    tqt_t *t = calloc(1, sizeof *t);
    if (!t) { w64_set_last_error(ERROR_NOT_ENOUGH_MEMORY); RET(0); }
    t->cb = A(2); t->prm = A(3); t->due = (uint32_t)w64_arg(c, 4); t->period = (uint32_t)w64_arg(c, 5);
    if (spawn_detached_thread(tqt_main, t, 64u << 20,
                              "timer queue timer")) {
        free(t);
        if (A(0)) wr64(A(0), 0);
        w64_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        RET(0);
    }
    wr64(A(0), (uint64_t)(uintptr_t)t);
    RET(1);
}
static void ChangeTimerQueueTimer_(CPU *c) { tqt_t *t = AP(1); if (t) t->period = AU(3); RET(1); }
static void DeleteTimerQueueTimer_(CPU *c) { tqt_t *t = AP(1); if (t) t->stop = 1; RET(1); }

static void OpenThread_(CPU *c)                           /* (access, inherit, tid) */
{
    wobj_t *o = wobj_alloc(H_THREAD);
    o->tid = AU(2);
    RET(w64_handle_new(H_THREAD, o));
}
static void SetThreadAffinityMask_(CPU *c) { RET(0xFF); }
static void SetThreadErrorMode_(CPU *c) { if (A(1)) wr32(A(1), 0); RET(1); }
static void LocalAlloc_(CPU *c) { RET((uintptr_t)heap_alloc(A(1) ? A(1) : 1, (AU(0) & 0x40) != 0)); }

/* ------------------------------------------------------------------ thread pool work */
typedef struct { uint64_t cb, ctx; int pending; pthread_mutex_t m; pthread_cond_t cv; } tpw_t;
static void *tp_main(void *arg)
{
    w64_thread_affinity_reset();
    w64_thread_affinity_topo_worker("tp-worker"); /* HP_TOPO=1 only */
    tpw_t *w = arg;
    CPU *c = w64_cpu();
    w64_call(c, w->cb, 3, 0ull, w->ctx, (uint64_t)(uintptr_t)w);
    fls_run_callbacks(c);
    w64_thread_detach();
    pthread_mutex_lock(&w->m); w->pending--; pthread_cond_broadcast(&w->cv); pthread_mutex_unlock(&w->m);
    return NULL;
}
static void CreateThreadpoolWork_(CPU *c)
{
    tpw_t *w = calloc(1, sizeof *w);
    if (!w) { w64_set_last_error(ERROR_NOT_ENOUGH_MEMORY); RET(0); }
    w->cb = A(0); w->ctx = A(1);
    pthread_mutex_init(&w->m, NULL); pthread_cond_init(&w->cv, NULL);
    RET((uintptr_t)w);
}
static void SubmitThreadpoolWork_(CPU *c)
{
    tpw_t *w = AP(0);
    pthread_mutex_lock(&w->m); w->pending++; pthread_mutex_unlock(&w->m);
    if (spawn_detached_thread(tp_main, w, 64u << 20,
                              "threadpool work")) {
        /* No thread will run tp_main's pending--: undo it here or
         * WaitForThreadpoolWorkCallbacks waits forever. The
         * callback is dropped (logged by the helper); a frozen
         * game would be strictly worse. */
        pthread_mutex_lock(&w->m);
        w->pending--;
        pthread_cond_broadcast(&w->cv);
        pthread_mutex_unlock(&w->m);
    }
    RETV();
}
static void WaitForThreadpoolWorkCallbacks_(CPU *c)
{
    tpw_t *w = AP(0);
    pthread_mutex_lock(&w->m); while (w->pending) pthread_cond_wait(&w->cv, &w->m); pthread_mutex_unlock(&w->m);
    RETV();
}
static void CloseThreadpoolWork_(CPU *c) { RETV(); }
static void FreeLibraryWhenCallbackReturns_(CPU *c) { RETV(); }

/* ------------------------------------------------------------------ time */
#define EPOCH_DIFF_100NS 116444736000000000ull
static uint64_t filetime_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return EPOCH_DIFF_100NS + (uint64_t)ts.tv_sec * 10000000ull + (uint64_t)ts.tv_nsec / 100;
}
/* 10 MHz ticks since process start, offset by one hour like a freshly booted PC.
 * On ARM64, read CNTVCT_EL0 directly (2 cycles, zero vDSO/syscall overhead),
 * scaled by a fixed-point multiplier to exactly the 10 MHz that
 * QueryPerformanceFrequency reports, so counter/frequency can never drift
 * apart. The scale is initialised once under a mutex and published with a
 * release store: the previous lazy statics raced when two guest threads
 * made their first QPC call together (cnt0 could jump forward and the
 * counter step backwards at boot). Call volume is counted per-thread and
 * flushed to one atomic every 8192 calls (same TLS-batch pattern as the
 * JIT lookup counters), logging one [qpc] line per ~4M calls so the rate
 * is measurable from log timestamps without a hot-path atomic.
 *
 * wave12 item 2: GetTickCount/GetTickCount64/timeGetTime now share this
 * path (w64_tick_ms below) instead of clock_gettime. anchor_ms is
 * CLOCK_MONOTONIC ms bracket-sampled around cnt0 at init, preserving
 * the old epoch; afterwards tick advances at exactly the QPC rate
 * (hp_w12_tick_ms), so tick and QPC can never drift apart and tick is
 * monotonic. HP_TICK_CNTVCT=0 restores the old clock_gettime tick.
 * wave12 item 4: the read-mostly config (read on every QPC/tick call
 * on every core) is one cache line; the call counters, RMW-flushed by
 * many threads, each get their own line instead of invalidating the
 * config line. */
static struct {
    _Alignas(64) uint64_t cnt0;   /* rest of the line: read-mostly */
    uint64_t mul, freq, t0_ns, anchor_ms;
    _Atomic int ready;
    int tick_on;   /* HP_TICK_CNTVCT != 0, set once at init */
} g_qpc_cfg;
_Static_assert(sizeof(g_qpc_cfg) == 64, "qpc config must be one cache line");
static hp_w12_counter64_t g_qpc_calls, g_tick_calls;
static pthread_mutex_t g_qpc_init_mu = PTHREAD_MUTEX_INITIALIZER;
static void qpc_init_once(void)
{
    pthread_mutex_lock(&g_qpc_init_mu);
    if (!atomic_load_explicit(&g_qpc_cfg.ready, memory_order_relaxed)) {
        const char *e = getenv("HP_TICK_CNTVCT");
        g_qpc_cfg.tick_on = !(e && *e && atoi(e) == 0);
        uint64_t ns_before = w64_now_ns();
        g_qpc_cfg.t0_ns = ns_before;
#if defined(__aarch64__)
        uint64_t freq = 0, cnt = 0;
        __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(freq));
        __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(cnt));
        if (freq > 0) {
            g_qpc_cfg.freq = freq;
            g_qpc_cfg.cnt0 = cnt;
            g_qpc_cfg.mul = hp_w12_qpc_mul(freq);
        }
#endif
        /* Bracket: anchor is the midpoint of the monotonic samples
         * around cnt0, so tick starts within <1 ms (truncation) of
         * the old clock_gettime value and never jumps at init. */
        uint64_t ns_after = w64_now_ns();
        g_qpc_cfg.anchor_ms = (ns_before + (ns_after - ns_before) / 2) / 1000000ull;
        w64_log("[qpc] source=%s cntfrq=%llu scale=10000000 tick=%s",
                g_qpc_cfg.mul ? "cntvct_el0" : "clock_gettime",
                (unsigned long long)g_qpc_cfg.freq,
                (g_qpc_cfg.tick_on && g_qpc_cfg.mul) ? "cntvct_el0"
                    : "clock_gettime(HP_TICK_CNTVCT=0 or no cntfrq)");
        atomic_store_explicit(&g_qpc_cfg.ready, 1, memory_order_release);
    }
    pthread_mutex_unlock(&g_qpc_init_mu);
}
uint64_t w64_qpc(void)
{
    if (__builtin_expect(!atomic_load_explicit(&g_qpc_cfg.ready, memory_order_acquire), 0))
        qpc_init_once();
    static __thread uint32_t t_pending;
    if (__builtin_expect(++t_pending >= 8192, 0)) {
        t_pending = 0;
        uint64_t prev = atomic_fetch_add_explicit(&g_qpc_calls.v, 8192, memory_order_relaxed);
        /* wave4: skip telemetry fflush under frame pressure */
        if ((prev >> 22) != ((prev + 8192) >> 22) && !hp_wave4_frame_pressure())
            w64_log("[qpc] calls=%llu cntfrq=%llu scale=10000000",
                    (unsigned long long)(prev + 8192),
                    (unsigned long long)g_qpc_cfg.freq);
    }
#if defined(__aarch64__)
    if (__builtin_expect(g_qpc_cfg.mul != 0, 1)) {
        uint64_t cnt;
        __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(cnt));
        return hp_w12_qpc_elapsed(cnt, g_qpc_cfg.cnt0, g_qpc_cfg.mul)
             + 36000000000ull;
    }
#endif
    return (w64_now_ns() - g_qpc_cfg.t0_ns) / 100 + 36000000000ull;
}
/* wave12 item 2: milliseconds for GetTickCount (low 32 bits, wraps
 * like Windows), GetTickCount64 and timeGetTime -- one value, one
 * epoch, QPC rate. Hot path: ready-flag acquire load + cntvct read +
 * fixed-point scale; no syscall, no lock. TLS-batched counting like
 * w64_qpc, one [tick] log per ~4M calls. */
uint64_t w64_tick_ms(void)
{
    if (__builtin_expect(!atomic_load_explicit(&g_qpc_cfg.ready, memory_order_acquire), 0))
        qpc_init_once();
    static __thread uint32_t t_pending;
    if (__builtin_expect(++t_pending >= 8192, 0)) {
        t_pending = 0;
        uint64_t prev = atomic_fetch_add_explicit(&g_tick_calls.v, 8192, memory_order_relaxed);
        if ((prev >> 22) != ((prev + 8192) >> 22))
            w64_log("[tick] calls=%llu source=%s",
                    (unsigned long long)(prev + 8192),
                    (g_qpc_cfg.tick_on && g_qpc_cfg.mul) ? "cntvct_el0" : "clock_gettime");
    }
#if defined(__aarch64__)
    if (__builtin_expect(g_qpc_cfg.tick_on && g_qpc_cfg.mul != 0, 1)) {
        uint64_t cnt;
        __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(cnt));
        return hp_w12_tick_ms(g_qpc_cfg.anchor_ms, cnt,
                              g_qpc_cfg.cnt0, g_qpc_cfg.mul);
    }
#endif
    return w64_now_ns() / 1000000ull;
}
static void QueryPerformanceCounter_(CPU *c) { wr64(A(0), w64_qpc()); RET(1); }
static void QueryPerformanceFrequency_(CPU *c) { wr64(A(0), 10000000ull); RET(1); }
static void GetTickCount_(CPU *c) { RET((uint32_t)w64_tick_ms()); }
static void GetSystemTimeAsFileTime_(CPU *c) { wr64(A(0), filetime_now()); RETV(); }

static void ft_to_st(uint64_t ft, uint64_t st)
{
    time_t t = (time_t)((ft - EPOCH_DIFF_100NS) / 10000000ull);
    struct tm tm;
    gmtime_r(&t, &tm);
    uint16_t v[8] = { (uint16_t)(tm.tm_year + 1900), (uint16_t)(tm.tm_mon + 1), (uint16_t)tm.tm_wday, (uint16_t)tm.tm_mday,
                      (uint16_t)tm.tm_hour, (uint16_t)tm.tm_min, (uint16_t)tm.tm_sec, (uint16_t)((ft / 10000) % 1000) };
    memcpy((void *)(uintptr_t)st, v, 16);
}
static uint64_t st_to_ft(uint64_t st)
{
    uint16_t v[8];
    memcpy(v, (void *)(uintptr_t)st, 16);
    struct tm tm = { 0 };
    tm.tm_year = v[0] - 1900; tm.tm_mon = v[1] - 1; tm.tm_mday = v[3];
    tm.tm_hour = v[4]; tm.tm_min = v[5]; tm.tm_sec = v[6];
    time_t t = timegm(&tm);
    return EPOCH_DIFF_100NS + (uint64_t)t * 10000000ull + (uint64_t)v[7] * 10000ull;
}
static void GetSystemTime_(CPU *c) { ft_to_st(filetime_now(), A(0)); RETV(); }
static void FileTimeToSystemTime_(CPU *c) { ft_to_st(rd64(A(0)), A(1)); RET(1); }
static void SystemTimeToFileTime_(CPU *c) { wr64(A(1), st_to_ft(A(0))); RET(1); }
static void SystemTimeToTzSpecificLocalTime_(CPU *c) { memcpy(AP(2), AP(1), 16); RET(1); }
static void GetTimeZoneInformation_(CPU *c) { memset(AP(0), 0, 172); RET(0); }
static void timeBeginPeriod_(CPU *c) { RET(0); }
static void timeEndPeriod_(CPU *c) { RET(0); }

static const w64_export_t k32_sync_exports[] = {
    { "KERNEL32.dll", "GetProcessHeap", GetProcessHeap_ },
    { "KERNEL32.dll", "HeapCreate", HeapCreate_ },
    { "KERNEL32.dll", "HeapDestroy", HeapDestroy_ },
    { "KERNEL32.dll", "HeapAlloc", HeapAlloc_ },
    { "KERNEL32.dll", "HeapFree", HeapFree_ },
    { "KERNEL32.dll", "HeapReAlloc", HeapReAlloc_ },
    { "KERNEL32.dll", "HeapSize", HeapSize_ },
    { "KERNEL32.dll", "HeapValidate", HeapValidate_ },
    { "KERNEL32.dll", "HeapCompact", HeapCompact_ },
    { "KERNEL32.dll", "GlobalAlloc", GlobalAlloc_ },
    { "KERNEL32.dll", "GlobalFree", GlobalFree_ },
    { "KERNEL32.dll", "GlobalLock", GlobalLock_ },
    { "KERNEL32.dll", "GlobalUnlock", GlobalUnlock_ },
    { "KERNEL32.dll", "GlobalSize", GlobalSize_ },
    { "KERNEL32.dll", "LocalFree", LocalFree_ },
    { "KERNEL32.dll", "VirtualAlloc", VirtualAlloc_ },
    { "KERNEL32.dll", "VirtualFree", VirtualFree_ },
    { "KERNEL32.dll", "InitializeCriticalSection", InitializeCriticalSection_ },
    { "KERNEL32.dll", "InitializeCriticalSectionAndSpinCount", InitializeCriticalSectionAndSpinCount_ },
    { "KERNEL32.dll", "InitializeCriticalSectionEx", InitializeCriticalSectionEx_ },
    { "VCRUNTIME140.dll", "__vcrt_InitializeCriticalSectionEx", InitializeCriticalSectionEx_ },
    { "KERNEL32.dll", "EnterCriticalSection", EnterCriticalSection_ },
    { "KERNEL32.dll", "TryEnterCriticalSection", TryEnterCriticalSection_ },
    { "KERNEL32.dll", "LeaveCriticalSection", LeaveCriticalSection_ },
    { "KERNEL32.dll", "DeleteCriticalSection", DeleteCriticalSection_ },
    { "KERNEL32.dll", "AcquireSRWLockExclusive", AcquireSRWLockExclusive_ },
    { "KERNEL32.dll", "AcquireSRWLockShared", AcquireSRWLockShared_ },
    { "KERNEL32.dll", "ReleaseSRWLockExclusive", ReleaseSRWLockExclusive_ },
    { "KERNEL32.dll", "ReleaseSRWLockShared", ReleaseSRWLockShared_ },
    { "KERNEL32.dll", "TryAcquireSRWLockExclusive", TryAcquireSRWLockExclusive_ },
    { "KERNEL32.dll", "TryAcquireSRWLockShared", TryAcquireSRWLockShared_ },
    { "ntdll.dll", "RtlTryAcquireSRWLockExclusive", TryAcquireSRWLockExclusive_ },
    { "ntdll.dll", "RtlTryAcquireSRWLockShared", TryAcquireSRWLockShared_ },
    { "KERNEL32.dll", "SleepConditionVariableSRW", SleepConditionVariableSRW_ },
    { "KERNEL32.dll", "WakeConditionVariable", WakeConditionVariable_ },
    { "KERNEL32.dll", "WakeAllConditionVariable", WakeAllConditionVariable_ },
    { "KERNEL32.dll", "InitOnceBeginInitialize", InitOnceBeginInitialize_ },
    { "KERNEL32.dll", "InitOnceComplete", InitOnceComplete_ },
    { "KERNEL32.dll", "CreateEventW", CreateEventW_ },
    { "KERNEL32.dll", "CreateEventA", CreateEventW_ },
    { "KERNEL32.dll", "CreateEventExW", CreateEventExW_ },
    { "KERNEL32.dll", "CreateEventExA", CreateEventExW_ },
    { "KERNEL32.dll", "CreateMutexA", CreateMutexW_ },
    { "KERNEL32.dll", "CreateSemaphoreExW", CreateSemaphoreExW_ },
    { "KERNEL32.dll", "SetEvent", SetEvent_ },
    { "KERNEL32.dll", "ResetEvent", ResetEvent_ },
    { "WS2_32.dll", "WSACreateEvent", WSACreateEvent_k32_ },
    { "WS2_32.dll", "WSACloseEvent", WSACloseEvent_k32_ },
    { "WS2_32.dll", "WSASetEvent", SetEvent_ },
    { "WS2_32.dll", "WSAResetEvent", ResetEvent_ },
    { "WS2_32.dll", "WSAWaitForMultipleEvents", WSAWaitForMultipleEvents_k32_ },
    { "KERNEL32.dll", "CreateMutexW", CreateMutexW_ },
    { "KERNEL32.dll", "ReleaseMutex", ReleaseMutex_ },
    { "KERNEL32.dll", "CreateSemaphoreW", CreateSemaphoreW_ },
    { "KERNEL32.dll", "CreateSemaphoreA", CreateSemaphoreW_ },
    { "KERNEL32.dll", "ReleaseSemaphore", ReleaseSemaphore_ },
    { "KERNEL32.dll", "WaitForSingleObject", WaitForSingleObject_ },
    { "KERNEL32.dll", "WaitForSingleObjectEx", WaitForSingleObjectEx_ },
    { "KERNEL32.dll", "WaitForMultipleObjects", WaitForMultipleObjects_ },
    { "KERNEL32.dll", "CreateThread", CreateThread_ },
    { "KERNEL32.dll", "ExitThread", ExitThread_ },
    { "KERNEL32.dll", "FreeLibraryAndExitThread", FreeLibraryAndExitThread_ },
    { "KERNEL32.dll", "GetExitCodeThread", GetExitCodeThread_ },
    { "KERNEL32.dll", "GetCurrentThread", GetCurrentThread_ },
    { "KERNEL32.dll", "SuspendThread", SuspendThread_ },
    { "KERNEL32.dll", "InterlockedPopEntrySList", InterlockedPopEntrySList_ },
    { "KERNEL32.dll", "InterlockedFlushSList", InterlockedFlushSList_ },
    { "KERNEL32.dll", "QueryDepthSList", QueryDepthSList_ },
    { "KERNEL32.dll", "SleepEx", SleepEx_ },
    { "KERNEL32.dll", "SwitchToThread", SwitchToThread_ },
    { "KERNEL32.dll", "WaitForMultipleObjectsEx", WaitForMultipleObjectsEx_ },
    { "KERNEL32.dll", "SignalObjectAndWait", SignalObjectAndWait_ },
    { "KERNEL32.dll", "OpenEventA", OpenEventA_ },
    { "KERNEL32.dll", "CreateWaitableTimerExW", CreateWaitableTimerExW_ },
    { "KERNEL32.dll", "CreateWaitableTimerA", CreateWaitableTimerA_ },
    { "KERNEL32.dll", "CreateWaitableTimerW", CreateWaitableTimerA_ },
    { "KERNEL32.dll", "SetWaitableTimer", SetWaitableTimer_ },
    { "KERNEL32.dll", "RegisterWaitForSingleObject", RegisterWaitForSingleObject_ },
    { "KERNEL32.dll", "UnregisterWait", UnregisterWait_ },
    { "KERNEL32.dll", "UnregisterWaitEx", UnregisterWait_ },
    { "KERNEL32.dll", "CreateTimerQueue", CreateTimerQueue_ },
    { "KERNEL32.dll", "CreateTimerQueueTimer", CreateTimerQueueTimer_ },
    { "KERNEL32.dll", "ChangeTimerQueueTimer", ChangeTimerQueueTimer_ },
    { "KERNEL32.dll", "DeleteTimerQueueTimer", DeleteTimerQueueTimer_ },
    { "KERNEL32.dll", "OpenThread", OpenThread_ },
    { "KERNEL32.dll", "SetThreadAffinityMask", SetThreadAffinityMask_ },
    { "KERNEL32.dll", "SetThreadErrorMode", SetThreadErrorMode_ },
    { "KERNEL32.dll", "LocalAlloc", LocalAlloc_ },
    { "KERNEL32.dll", "VirtualProtect", VirtualProtect_ },
    { "KERNEL32.dll", "VirtualQuery", VirtualQuery_ },
    { "KERNEL32.dll", "SleepConditionVariableCS", SleepConditionVariableCS_ },
    { "KERNEL32.dll", "InitializeConditionVariable", InitializeConditionVariable_ },
    { "KERNEL32.dll", "InitializeSRWLock", InitializeSRWLock_ },
    { "KERNEL32.dll", "InitOnceExecuteOnce", InitOnceExecuteOnce_ },
    { "KERNEL32.dll", "CreateThreadpoolTimer", CreateThreadpoolTimer_ },
    { "KERNEL32.dll", "SetThreadpoolTimer", SetThreadpoolTimer_ },
    { "KERNEL32.dll", "WaitForThreadpoolTimerCallbacks", WaitForThreadpoolTimerCallbacks_ },
    { "KERNEL32.dll", "CloseThreadpoolTimer", CloseThreadpoolTimer_ },
    { "KERNEL32.dll", "GetTickCount64", GetTickCount64_ },
    { "KERNEL32.dll", "GetCurrentProcessorNumber", GetCurrentProcessorNumber_ },
    { "KERNEL32.dll", "FlushProcessWriteBuffers", FlushProcessWriteBuffers_ },
    { "KERNEL32.dll", "GetCurrentPackageId", GetCurrentPackageId_ },
    { "KERNEL32.dll", "CreateSymbolicLinkW", CreateSymbolicLinkW_ },
    { "KERNEL32.dll", "WaitOnAddress", WaitOnAddress_ },
    { "KERNEL32.dll", "WakeByAddressSingle", WakeByAddressSingle_ },
    { "KERNEL32.dll", "WakeByAddressAll", WakeByAddressAll_ },
    { "KERNEL32.dll", "ResumeThread", ResumeThread_ },
    { "KERNEL32.dll", "GetThreadContext", GetThreadContext_ },
    { "KERNEL32.dll", "GetThreadId", GetThreadId_ },
    { "KERNEL32.dll", "DuplicateHandle", DuplicateHandle_ },
    { "KERNEL32.dll", "GetCurrentThreadId", GetCurrentThreadId_ },
    { "KERNEL32.dll", "GetCurrentProcess", GetCurrentProcess_ },
    { "KERNEL32.dll", "GetCurrentProcessId", GetCurrentProcessId_ },
    { "KERNEL32.dll", "SetThreadPriority", SetThreadPriority_ },
    { "KERNEL32.dll", "Sleep", Sleep_ },
    { "KERNEL32.dll", "TlsAlloc", TlsAlloc_ },
    { "KERNEL32.dll", "TlsFree", TlsFree_ },
    { "KERNEL32.dll", "TlsGetValue", TlsGetValue_ },
    { "KERNEL32.dll", "TlsSetValue", TlsSetValue_ },
    { "KERNEL32.dll", "FlsAlloc", FlsAlloc_ },
    { "KERNEL32.dll", "FlsFree", FlsFree_ },
    { "KERNEL32.dll", "FlsGetValue", FlsGetValue_ },
    { "KERNEL32.dll", "FlsSetValue", FlsSetValue_ },
    { "KERNEL32.dll", "InitializeSListHead", InitializeSListHead_ },
    { "KERNEL32.dll", "InterlockedPushEntrySList", InterlockedPushEntrySList_ },
    { "KERNEL32.dll", "CreateThreadpoolWork", CreateThreadpoolWork_ },
    { "KERNEL32.dll", "SubmitThreadpoolWork", SubmitThreadpoolWork_ },
    { "KERNEL32.dll", "WaitForThreadpoolWorkCallbacks", WaitForThreadpoolWorkCallbacks_ },
    { "KERNEL32.dll", "CloseThreadpoolWork", CloseThreadpoolWork_ },
    { "KERNEL32.dll", "FreeLibraryWhenCallbackReturns", FreeLibraryWhenCallbackReturns_ },
    { "KERNEL32.dll", "QueryPerformanceCounter", QueryPerformanceCounter_ },
    { "KERNEL32.dll", "QueryPerformanceFrequency", QueryPerformanceFrequency_ },
    { "KERNEL32.dll", "GetTickCount", GetTickCount_ },
    { "KERNEL32.dll", "GetSystemTimeAsFileTime", GetSystemTimeAsFileTime_ },
    { "KERNEL32.dll", "GetSystemTimePreciseAsFileTime", GetSystemTimeAsFileTime_ },
    { "KERNEL32.dll", "GetSystemTime", GetSystemTime_ },
    { "KERNEL32.dll", "FileTimeToSystemTime", FileTimeToSystemTime_ },
    { "KERNEL32.dll", "SystemTimeToFileTime", SystemTimeToFileTime_ },
    { "KERNEL32.dll", "SystemTimeToTzSpecificLocalTime", SystemTimeToTzSpecificLocalTime_ },
    { "KERNEL32.dll", "GetTimeZoneInformation", GetTimeZoneInformation_ },
    { "WINMM.dll", "timeBeginPeriod", timeBeginPeriod_ },
    { "WINMM.dll", "timeEndPeriod", timeEndPeriod_ },
    { 0 }
};

__attribute__((constructor)) static void k32_sync_init(void) { w64_register(k32_sync_exports); }
