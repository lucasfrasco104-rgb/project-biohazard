/*
 * core.c - loader, dispatch, host-function registry, TEB/TLS, host->guest calls.
 */
#define _GNU_SOURCE
#include "w64.h"
#include "hp_guest_sample.h"
#include "hp_superlog.h"
#include "hp_cheats.h"
#include "hp_scan.h"
#include "hp_wave7.h"
#include "hp_sched.h"
#include <errno.h>
#include <dirent.h> /* HP_CPUSET_FOLLOW_DXVK: /proc/self/task scan (core.c) */
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

int64_t g_image_delta;
__thread uint8_t *w64_teb;
uint64_t w64_image_base, w64_image_size, w64_entry;
int w64_trace;
extern uint64_t es3_eh_image_base;

/* ------------------------------------------------------------------ logging */
/* Lock-contention reduction (HP_LOCK_LOG_FAST=0 restores the mutex +
 * stdio path below exactly): w64_log is called from the main/Present
 * thread ([stutter]/[spike]), audio, JIT-adjacent and worker threads.
 * The old path held g_log_mu across __android_log_write, three stderr
 * fputs and an fflush of the log file on FUSE storage, so one slow
 * flush stalled every other thread that tried to log. The fast path
 * composes the whole line (timestamp + message + newline) in a stack
 * buffer and emits it with one write() per sink, holding no lock:
 * the log fd is O_APPEND, so a single write() appends the line
 * atomically and lines cannot interleave; stderr gets the same single
 * write; logcat is per-call atomic already. Durability is unchanged
 * (every line still reaches the file before w64_log returns, as with
 * the old fflush). The mutex remains only for one-time fd setup and
 * for the kill-switch path. */
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_logf;
static uint64_t g_log_t0_ns;
static int g_log_fd = -1;
static uint64_t g_lock_log_lines, g_lock_log_bytes;

static int lock_log_fast(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("HP_LOCK_LOG_FAST"); on = (!e || atoi(e) != 0) ? 1 : 0; }
    return on;
}
static void log_write_all(int fd, const char *buf, size_t len)
{
    while (len) {
        ssize_t w = write(fd, buf, len);
        if (w < 0) {
            if (errno == EINTR) continue;
            return;
        }
        buf += w;
        len -= (size_t)w;
    }
}
static int log_fd(void)
{
    int fd = __atomic_load_n(&g_log_fd, __ATOMIC_ACQUIRE);
    if (fd >= 0) return fd;
    const char *path = getenv("W64_LOGFILE");
    if (!path || !*path) return -1;
    pthread_mutex_lock(&g_log_mu);
    fd = g_log_fd;
    if (fd < 0) {
        fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
        if (fd >= 0) __atomic_store_n(&g_log_fd, fd, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_log_mu);
    return fd;
}

/* Wave7 item 5: format buffer is __thread (stack fallback if w64_log is
 * ever re-entered on one thread); the W64_LOGFILE path is cached once
 * seen non-empty. A negative lookup is NEVER cached: a call before
 * android_main setenv()s W64_LOGFILE (or a failed fopen) retries on the
 * next call exactly like the previous body, so runtime.log can never be
 * permanently lost. There is NO switch that disables/skips this
 * function: every call always formats and always writes all sinks
 * (logcat, stderr -> mali_crash_log.txt, W64_LOGFILE -> runtime.log).
 * HP_LOG_EARLYOUT=0 only restores the previous stack-buffer/getenv body;
 * it never skips a sink either. */
static int g_log_earlyout = -1;
static const char *g_logfile_path;   /* cached positive W64_LOGFILE */
/* One TLS block for the logger (buffer + depth): on Android (-fPIC) each
 * separate __thread variable costs its own TLSDESC resolver call. */
static __thread struct {
    char buf[2048];
    int depth;
} log_tls;

void w64_log(const char *fmt, ...)
{
    if (g_log_earlyout < 0) g_log_earlyout = hp_w7_env_on("HP_LOG_EARLYOUT");
    char stack_buf[2048];
    char *buf = (g_log_earlyout && log_tls.depth == 0) ? log_tls.buf : stack_buf;
    log_tls.depth++;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, 2048, fmt, ap);
    va_end(ap);
    size_t len = strlen(buf);
    uint64_t now = w64_now_ns();
    uint64_t t0 = __atomic_load_n(&g_log_t0_ns, __ATOMIC_RELAXED);
    if (!t0) {
        uint64_t expect = 0;
        if (__atomic_compare_exchange_n(&g_log_t0_ns, &expect, now, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            t0 = now;
        else
            t0 = expect;
    }
    uint64_t ms = (now - t0) / 1000000ull;
    unsigned mins = (unsigned)(ms / 60000ull);
    unsigned secs = (unsigned)((ms / 1000ull) % 60ull);
    unsigned rem  = (unsigned)(ms % 1000ull);
    if (!lock_log_fast()) {
        char ts[24];
        snprintf(ts, sizeof ts, "[+%02u:%02u.%03u] ", mins, secs, rem);
        pthread_mutex_lock(&g_log_mu);
#ifdef __ANDROID__
        __android_log_write(ANDROID_LOG_INFO, "RE2Recomp", buf);
#endif
        fputs(ts, stderr);
        fputs(buf, stderr);
        if (buf[0] && buf[strlen(buf) - 1] != '\n') fputc('\n', stderr);
        if (!g_logf) {
            /* Wave7: cache positive W64_LOGFILE; negative never cached. */
            if (!g_log_earlyout || !g_logfile_path) {
                const char *p = getenv("W64_LOGFILE");
                if (p && *p && g_log_earlyout && !g_logfile_path)
                    g_logfile_path = strdup(p);
                if (!g_logfile_path && p && *p) g_logf = fopen(p, "a");
            }
            if (!g_logf && g_logfile_path) g_logf = fopen(g_logfile_path, "a");
        }
        if (g_logf) {
            fputs(ts, g_logf);
            fputs(buf, g_logf);
            if (buf[0] && buf[strlen(buf) - 1] != '\n') fputc('\n', g_logf);
            fflush(g_logf);
        }
        pthread_mutex_unlock(&g_log_mu);
        __atomic_fetch_add(&g_lock_log_lines, 1, __ATOMIC_RELAXED);
        log_tls.depth--;
        return;
    }
    char line[2048 + 32];
    int ts_len = snprintf(line, sizeof line, "[+%02u:%02u.%03u] ", mins, secs, rem);
    size_t line_len = (size_t)ts_len + len;
    memcpy(line + ts_len, buf, len);
    if (!len || buf[len - 1] != '\n') line[line_len++] = '\n';
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_INFO, "RE2Recomp", buf);
#endif
    log_write_all(STDERR_FILENO, line, line_len);
    int fd = log_fd();
    if (fd >= 0) log_write_all(fd, line, line_len);
    __atomic_fetch_add(&g_lock_log_lines, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_lock_log_bytes, line_len, __ATOMIC_RELAXED);
    log_tls.depth--;
}

/* Wave7 item 6: the one shared aux-concurrency gate (logic in hp_wave7.h).
 * Only our auxiliary workers acquire it (prefetch/cache-save/memreport);
 * guest threads and audio are never gated. HP_AUX_CONC=0 = no-op. */
static hp_w7_conc_t g_aux_conc;
static pthread_once_t g_aux_conc_once = PTHREAD_ONCE_INIT;
static int g_aux_conc_enabled = -1;
static void aux_conc_init(void) { hp_w7_conc_init(&g_aux_conc); }

void hp_aux_conc_acquire(const char *what, int max_wait_ms)
{
    if (g_aux_conc_enabled < 0) g_aux_conc_enabled = hp_w7_env_on("HP_AUX_CONC");
    if (!g_aux_conc_enabled) return;
    pthread_once(&g_aux_conc_once, aux_conc_init);
    int cap_before = g_aux_conc.cap;
    int waited = hp_w7_conc_acquire(&g_aux_conc, hp_w7_presents(), hp_w7_now_ms(), max_wait_ms);
    if (g_aux_conc.cap != cap_before || waited)
        W64_LOG_EVERY(64, "[wave7] aux-conc %s cap=%d active=%d acquires=%llu waits=%llu bypass=%llu",
                      what, g_aux_conc.cap, g_aux_conc.active,
                      (unsigned long long)g_aux_conc.acquires,
                      (unsigned long long)g_aux_conc.waits,
                      (unsigned long long)g_aux_conc.bypasses);
}
void hp_aux_conc_release(const char *what)
{
    (void)what;
    if (g_aux_conc_enabled <= 0) return;
    pthread_once(&g_aux_conc_once, aux_conc_init);
    hp_w7_conc_release(&g_aux_conc);
}

/* Return addresses on the guest stack, filtered to the image: an approximate
 * guest call chain (no frame pointers needed). */
void w64_backtrace(CPU *c)
{
    if (!c) return;
    w64_log("  rip %#llx rsp %#llx rax %#llx rcx %#llx rdx %#llx r8 %#llx r9 %#llx",
            (unsigned long long)c->rip, (unsigned long long)c->rsp, (unsigned long long)c->rax,
            (unsigned long long)c->rcx, (unsigned long long)c->rdx, (unsigned long long)c->r8,
            (unsigned long long)c->r9);
    uint64_t base = w64_teb ? rd64((uint64_t)(uintptr_t)w64_teb + TEB_STACK_BASE) : 0;
    int n = 0;
    for (uint64_t p = c->rsp; p + 8 <= base && n < 24 && p < c->rsp + 0x8000; p += 8) {
        uint64_t v = rd64(p);
        if (w64_module_by_va(v) && v > w64_module_by_va(v)->base + 0x1000) {
            w64_log("  [rsp+%#llx] %#llx", (unsigned long long)(p - c->rsp), (unsigned long long)v);
            n++;
        }
    }
}

void w64_fatal(CPU *c, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    w64_log("FATAL: %s", buf);
    w64_backtrace(c);
    fflush(stderr);
    _exit(3);
}

static pthread_mutex_t g_todo_mu = PTHREAD_MUTEX_INITIALIZER;
void w64_todo(uint64_t va, const char *text)
{
    static uint64_t seen[8192];
    pthread_mutex_lock(&g_todo_mu);
    int dup = 0;
    uint32_t h = (uint32_t)((va * 0x9E3779B97F4A7C15ull) >> 51);
    for (uint32_t k = 0; k < 8192; k++, h = (h + 1) & 8191) {
        if (seen[h] == va) { dup = 1; break; }
        if (!seen[h]) { seen[h] = va; break; }
    }
    pthread_mutex_unlock(&g_todo_mu);
    if (!dup) w64_log("[todo] %#llx: %s", (unsigned long long)va, text);
    if (getenv("W64_TODO_FATAL")) w64_fatal(w64_cpu(), "untranslated instruction at %#llx", (unsigned long long)va);
}

/* ------------------------------------------------------------------ strings */
size_t w16len(const uint16_t *s) { size_t n = 0; if (s) while (s[n]) n++; return n; }

char *w16_to_utf8(const uint16_t *s, int len)
{
    if (!s) return strdup("");
    if (len < 0) len = (int)w16len(s);
    char *o = malloc((size_t)len * 3 + 1), *p = o;
    for (int i = 0; i < len; i++) {
        uint32_t u = s[i];
        if (u >= 0xD800 && u < 0xDC00 && i + 1 < len && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
            u = 0x10000 + ((u - 0xD800) << 10) + (s[i + 1] - 0xDC00); i++;
        }
        if (u < 0x80) *p++ = (char)u;
        else if (u < 0x800) { *p++ = (char)(0xC0 | (u >> 6)); *p++ = (char)(0x80 | (u & 63)); }
        else if (u < 0x10000) { *p++ = (char)(0xE0 | (u >> 12)); *p++ = (char)(0x80 | ((u >> 6) & 63)); *p++ = (char)(0x80 | (u & 63)); }
        else { *p++ = (char)(0xF0 | (u >> 18)); *p++ = (char)(0x80 | ((u >> 12) & 63)); *p++ = (char)(0x80 | ((u >> 6) & 63)); *p++ = (char)(0x80 | (u & 63)); }
    }
    *p = 0;
    return o;
}

/* writes at most cap units (incl. NUL when it fits); returns units needed incl. NUL */
int utf8_to_w16(const char *s, uint16_t *out, int cap)
{
    const unsigned char *p = (const unsigned char *)s;
    int n = 0;
    while (*p) {
        uint32_t u = *p++;
        if (u >= 0xF0 && p[0] && p[1] && p[2]) { u = ((u & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63); p += 3; }
        else if (u >= 0xE0 && p[0] && p[1]) { u = ((u & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63); p += 2; }
        else if (u >= 0xC0 && p[0]) { u = ((u & 31) << 6) | (p[0] & 63); p += 1; }
        if (u >= 0x10000) {
            u -= 0x10000;
            if (out && n < cap) out[n] = (uint16_t)(0xD800 + (u >> 10));
            n++;
            if (out && n < cap) out[n] = (uint16_t)(0xDC00 + (u & 0x3FF));
            n++;
        } else {
            if (out && n < cap) out[n] = (uint16_t)u;
            n++;
        }
    }
    if (out && n < cap) out[n] = 0;
    return n + 1;
}

uint16_t *utf8_to_w16_dup(const char *s)
{
    int n = utf8_to_w16(s, NULL, 0);
    uint16_t *o = malloc((size_t)n * 2);
    utf8_to_w16(s, o, n);
    return o;
}

uint64_t w64_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Preferential (not hard-pin) placement, same cpu_capacity source the JIT
 * precompile worker already uses to find the little cores. The mask is
 * preferred-cluster + one escape core from the other cluster, intersected
 * with the thread's current affinity: on the G99 (6xA55 + 2xA76) the game
 * main / Present-submit thread gets {A76,A76,one A55} and background host
 * threads get {A55x6,one A76}, so neither can be trapped on a saturated
 * cluster and a ROM cpuset is never widened. Failure only logs. */
static cpu_set_t g_aff_orig;
static int g_aff_orig_set;
static pthread_mutex_t g_aff_mu = PTHREAD_MUTEX_INITIALIZER;
/* HP_CPUSET_FOLLOW=1 (opt-in, default OFF, log 16:41): the boot-time
 * mask g_aff_orig (0xc0 on the Redmi, captured while the top-app
 * cpuset was big-only) is not a ceiling any more. In cgroup v2 a
 * thread's own mask is kept by the kernel: once reset() wrote 0xc0
 * into every worker, the thread stayed on cpu6/7 even in windows
 * where the system opened the cpuset to 0-7 (SDLActivity/RenderThread
 * showed cpus=0-7 and the A55 worked; all 34 workers, game-main and
 * present-submit stayed in 6-7). With the switch on:
 *  - w64_thread_affinity_reset() leaves the thread on the full mask
 *    (0..63) so it follows the cpuset of the moment;
 *  - aff_capture_allowed() probes the effective cpuset (own mask
 *    full, then sched_getaffinity = mask intersected with cpuset)
 *    instead of returning the frozen g_aff_orig;
 *  - w64_thread_affinity_pref() writes the SoC topology mask of the
 *    role's class as the thread's OWN mask (hp_topo_follow_mask:
 *    game-main/present-submit 0xc0, audio/IO 0x03, workers 0xfc with
 *    the adapt session on or 0x3c otherwise, profiler full). The own
 *    mask is never the cpuset of the moment: effective = own AND
 *    cpuset, so the thread follows the system cpuset as it opens or
 *    closes (verified on cgroup v2 by lulu), and the big roles never
 *    slip onto an A55. Big roles are written even when the cpuset
 *    already equals the big mask (Zezé/lulu review: skipping would
 *    leave own = full and the main thread would follow the opening).
 * Off (unset/"0"): exact old behaviour, bit for bit. */
static _Atomic int g_follow_on = -1; /* -1 undecided, 0 off, 1 on */
static int aff_follow_little_on(void);
static int aff_follow_dxvk_on(void);
static int aff_follow_on(void)
{
    int v = atomic_load_explicit(&g_follow_on, memory_order_relaxed);
    if (v >= 0) return v;
    v = hp_sched_env_on(getenv("HP_CPUSET_FOLLOW")) ? 1 : 0;
    atomic_store_explicit(&g_follow_on, v, memory_order_relaxed);
    if (v)
        w64_log("[affinity] follow=on (HP_CPUSET_FOLLOW=1) little=%d dxvk=%d: threads nascem no cpuset atual (mask full) e a sonda le o cpuset efetivo",
                aff_follow_little_on(), aff_follow_dxvk_on());
    return v;
}
/* HP_CPUSET_FOLLOW_LITTLE=1 (opt-in, default OFF, A/B; only inside the
 * follow mode above): the guest worker keeps the little-only class
 * HP_TOPO_WORKER (0x3c = A55 2-5) even when the adapt session is on
 * (today adapt widens the worker to HP_TOPO_WORKER_ADAPT 0xfc = A55 2-5
 * + A76 6-7). With the cpuset closed at 0xc0 the follow clamp still
 * returns hp_topo_follow_clamp(0x3c, 0xc0) = 0xfc (effective 0xc0,
 * identical to today); with the cpuset open at 0xff the own mask stays
 * 0x3c and the worker runs on the A55 2-5 only, leaving the two A76 to
 * game-main/present-submit. Mask of a thread only, always through
 * hp_topo_follow_clamp, never outside the cpuset: no black-screen risk.
 * HP_AFFINITY=0 still wins before, and with HP_CPUSET_FOLLOW=0 this
 * switch does nothing. Log 10118: workers had mask 2-7 (0xfc) and,
 * over the session, 44% of their ticks were on 6-7 (48,2% in open
 * windows, 36,2% closed; Zezé/lulu count); lulu measured ps_wait of
 * present-submit tracking the workers' total work (corr +0,82), not
 * where they run, so this is opt-in A/B and the log decides. */
static _Atomic int g_follow_little = -1; /* -1 undecided, 0 off, 1 on */
static int aff_follow_little_on(void)
{
    int v = atomic_load_explicit(&g_follow_little, memory_order_relaxed);
    if (v >= 0) return v;
    v = hp_sched_env_on(getenv("HP_CPUSET_FOLLOW_LITTLE")) ? 1 : 0;
    atomic_store_explicit(&g_follow_little, v, memory_order_relaxed);
    return v;
}
/* HP_CPUSET_FOLLOW_DXVK=1 (opt-in, default OFF, A/B; only inside the
 * follow mode above): the DXVK plugin threads (dxvk-submit, dxvk-queue,
 * dxvk-cs, created inside the plugin) inherit the mask of whoever
 * creates them, and no runtime affinity call passes through them. Log
 * 10118: they sat on cpus 6-7 in 31/31 windows; dxvk-queue spent
 * ~11,6 ms/f in sched_wait. With this switch on (and follow on) the
 * runtime scans /proc/self/task for comm "dxvk-*" and writes the worker
 * class mask on them via sched_setaffinity(tid), through
 * hp_topo_follow_clamp: 0xfc (A55 2-5 + A76) with the adapt session on,
 * 0x3c (A55 2-5 only) with HP_CPUSET_FOLLOW_LITTLE, 0xff with HP_TOPO
 * off. Mask of a thread only, always inside the cpuset, never outside
 * it: no black-screen risk. With follow off or this switch off nothing
 * runs. */
static _Atomic int g_follow_dxvk = -1; /* -1 undecided, 0 off, 1 on */
static int aff_follow_dxvk_on(void)
{
    int v = atomic_load_explicit(&g_follow_dxvk, memory_order_relaxed);
    if (v >= 0) return v;
    v = hp_sched_env_on(getenv("HP_CPUSET_FOLLOW_DXVK")) ? 1 : 0;
    atomic_store_explicit(&g_follow_dxvk, v, memory_order_relaxed);
    return v;
}
static uint64_t aff_mask_bits(const cpu_set_t *s)
{
    uint64_t m = 0;
    for (int c = 0; c < 64; c++)
        if (CPU_ISSET(c, s)) m |= 1ull << c;
    return m;
}
/* Own user mask := all cpus 0..63. The kernel intersects it with the
 * cpuset, so the effective mask becomes the cpuset and keeps following
 * it when the system opens or closes it. Returns 0 on success. */
static int aff_set_full_self(void)
{
    cpu_set_t full;
    CPU_ZERO(&full);
    for (int c = 0; c < 64; c++) CPU_SET(c, &full);
    return sched_setaffinity(0, sizeof full, &full);
}
void w64_thread_affinity_reset(void)
{
    if (aff_follow_on()) {
        (void)aff_set_full_self();
        return;
    }
    pthread_mutex_lock(&g_aff_mu);
    if (g_aff_orig_set)
        sched_setaffinity(0, sizeof g_aff_orig, &g_aff_orig);
    pthread_mutex_unlock(&g_aff_mu);
}

/* Read cpu_capacity for cpu0..63 (-1 = unknown). Returns count of
 * known capacities; mn/mx out-params get min/max over known values. */
static int aff_read_caps(long cap[64], long *mn, long *mx)
{
    int ncap = 0;
    *mn = -1; *mx = -1;
    for (int cpu = 0; cpu < 64; cpu++) {
        char path[80];
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpu_capacity", cpu);
        FILE *f = fopen(path, "r");
        cap[cpu] = -1;
        if (f) {
            long v = -1;
            if (fscanf(f, "%ld", &v) == 1 && v > 0) cap[cpu] = v;
            fclose(f);
        }
        if (cap[cpu] > 0) {
            ncap++;
            if (*mn < 0 || cap[cpu] < *mn) *mn = cap[cpu];
            if (cap[cpu] > *mx) *mx = cap[cpu];
        }
    }
    return ncap;
}

/* Capture the pre-placement mask once (game-main runs before any
 * guest thread exists, so this is the unrestricted process mask);
 * guest/callback thread entries restore it via _reset above. The
 * "allowed" intersection uses this original mask, not whatever
 * restricted mask the calling thread may have inherited.
 * Returns 1 and fills *allowed on success. */
static int aff_capture_allowed(cpu_set_t *allowed)
{
    if (aff_follow_on()) {
        /* Effective cpuset of this moment: widen own mask, read it
         * back (the kernel returns own mask AND cpuset). The caller
         * pins or leaves the thread right after. */
        if (aff_set_full_self() == 0
                && sched_getaffinity(0, sizeof *allowed, allowed) == 0)
            return 1;
        /* probe failed: fall back to the frozen boot mask below */
    }
    pthread_mutex_lock(&g_aff_mu);
    if (!g_aff_orig_set && sched_getaffinity(0, sizeof g_aff_orig, &g_aff_orig) == 0)
        g_aff_orig_set = 1;
    if (g_aff_orig_set) *allowed = g_aff_orig;
    pthread_mutex_unlock(&g_aff_mu);
    return g_aff_orig_set;
}

static int aff_nice_now(void)
{
    errno = 0;
    int v = getpriority(PRIO_PROCESS, 0);
    return (v == -1 && errno != 0) ? 20 /* unknown, as hp_audio_prio.h */ : v;
}

/* ---- HP_TOPO_ADAPT session state (hp_sched.h, default ON since 1.0.0) ----
 * Requested only by exact HP_TOPO_ADAPT=1 (launcher pref topo_adapt
 * exported by Re7Activity, or debug.re7recomp.env override). The
 * session is decided on game-main, before any guest worker exists:
 * topology must be proven 2+6 over the allowed mask and the
 * game-main nice ladder must actually reach -8, otherwise the
 * session disables itself and workers keep the exact normal mask
 * and 6.0.4 nice behaviour. Present-submit runs the same ladder
 * when it first presents; the worker cap follows the worse of the
 * two achieved values (dynprio sweep re-applies it). With the
 * toggle off nothing here runs: no boost, no cap, normal mask. */
static _Atomic int g_adapt_disabled;
static _Atomic int g_adapt_main_nice = 1000;  /* sentinel: undecided */
static _Atomic int g_adapt_present_nice = 1000; /* sentinel: no present yet */
static _Atomic int g_adapt_worst_nice = 1000; /* worse of main/present */

int w64_topo_adapt_requested(void)
{
    return hp_sched_env_on(getenv("HP_TOPO_ADAPT"));
}
int w64_topo_adapt_session_on(void)
{
    return w64_topo_adapt_requested()
        && !atomic_load_explicit(&g_adapt_disabled, memory_order_relaxed)
        && hp_topo_adapt_session_ok(
               atomic_load_explicit(&g_adapt_main_nice, memory_order_relaxed));
}
int w64_topo_adapt_worker_cap(void)
{
    if (!w64_topo_adapt_session_on()) return HP_TOPO_ADAPT_NO_CAP;
    return hp_topo_adapt_cap_for_achieved(
        atomic_load_explicit(&g_adapt_worst_nice, memory_order_relaxed));
}
/* Ladder-achieved nice for a protected role (1000 = undecided).
 * protect-self records this, not whatever nice the thread happens
 * to have at marking time: a guest SetThreadPriority landing
 * between the present ladder and protect-self must not be recorded
 * as the hierarchy value. */
int w64_topo_adapt_achieved_for(const char *role)
{
    if (role && !strcmp(role, "game-main"))
        return atomic_load_explicit(&g_adapt_main_nice, memory_order_relaxed);
    if (role && !strcmp(role, "present-submit"))
        return atomic_load_explicit(&g_adapt_present_nice, memory_order_relaxed);
    return 1000;
}
/* Clamp the calling thread's inherited nice to the worker cap.
 * Threads spawned by game-main/present-submit after their -12
 * ladder inherit -12; worker-class and guest-callback threads
 * (tp-worker, timer/wait callbacks) and little-class host threads
 * (profiler/memreport) must not run below the cap. Audio threads
 * are exempt (own -16 ladder). No-op with the session off. */
void w64_topo_adapt_clamp_self(void)
{
    int cap = w64_topo_adapt_worker_cap();
    if (cap == HP_TOPO_ADAPT_NO_CAP) return;
    int cur = aff_nice_now();
    int want = hp_topo_adapt_clamp_nice(cur, cap);
    if (want != cur) setpriority(PRIO_PROCESS, 0, want);
}

/* game-main / present-submit nice boost, HP_TOPO_ADAPT only.
 * Call BEFORE w64_thread_affinity_pref + w64_dynprio_protect_self
 * so the [affinity]/[dynprio] logs show the achieved nice and the
 * protected-path stored value is the boosted one. */
void w64_topo_adapt_boost_self(const char *role)
{
    if (!w64_topo_adapt_requested()) return;
    int is_main = role && !strcmp(role, "game-main");
    if (atomic_load_explicit(&g_adapt_disabled, memory_order_relaxed)) {
        w64_log("[affinity] role=%s adapt=off reason=session_disabled nice=%d",
                role, aff_nice_now());
        return;
    }
    if (!is_main && !w64_topo_adapt_session_on()) {
        /* Present before a decided game-main cannot happen in the
         * guest flow; refuse rather than guess a hierarchy. */
        w64_log("[affinity] role=%s adapt=off reason=main_not_decided nice=%d",
                role, aff_nice_now());
        return;
    }
    /* Refusal checks run on game-main only, before any worker
     * exists. Present-submit arrives with the session already on
     * and workers already spilled: re-checking there could disable
     * the session mid-flight (transient cpu_capacity read failure)
     * leaving spilled workers on the wide mask with the cap lifted.
     * Present instead always ladders and its achieved value tightens
     * the cap via g_adapt_worst_nice. */
    const char *refuse = NULL;
    if (is_main) {
    const char *aff = getenv("HP_AFFINITY");
    long cap[64], mn, mx;
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    aff_read_caps(cap, &mn, &mx);
    uint64_t allowed_bits = 0;
    if (aff_capture_allowed(&allowed))
        for (int cpu = 0; cpu < 64; cpu++)
            if (CPU_ISSET(cpu, &allowed)) allowed_bits |= 1ull << cpu;
    /* HP_CPUSET_FOLLOW=1: the cpuset of the moment oscillates (0xc0 /
     * 0xff), so the topology that decides the nice hierarchy is the
     * SoC itself, not the instantaneous cpuset: the threads can run on
     * any core as the system opens it. Without the switch this is the
     * captured boot mask exactly as before. */
    if (aff_follow_on())
        allowed_bits = hp_topo_soc_mask(cap, 64);
    /* HP_DYNPRIO off (hp_dynp_parse_mode: unset/empty = protect,
     * zero/garbage = off) removes the registry/sweep that
     * re-applies the worker cap when present-submit lands worse
     * than game-main; without it the hierarchy cannot be
     * guaranteed, so refuse. Mirrors that parse exactly. */
    const char *dynp = getenv("HP_DYNPRIO");
    int dynp_off = 0;
    if (dynp && *dynp) {
        const char *q = dynp;
        while (*q == ' ' || *q == '\t') q++;
        if (*q == '-' || *q == '+') q++;
        long v = 0; int any = 0;
        for (; *q >= '0' && *q <= '9'; q++) { any = 1; if (v < 1000000) v = v * 10 + (*q - '0'); }
        dynp_off = !any || v == 0;
    }
    if (aff && *aff && atoi(aff) == 0) refuse = "HP_AFFINITY=0";
    else if (!hp_sched_env_on(getenv("HP_TOPO"))) refuse = "HP_TOPO_off";
    else if (dynp_off) refuse = "HP_DYNPRIO_off";
    /* Log 10114: Android 17/HyperOS put the app in a top-app cpuset with
     * only the 2 A76 (allowed=0xc0). Workers run on the big cores there,
     * so the same nice hierarchy (main/present -12 > workers capped) is
     * required: accept a proven big-only cpuset as well as a full 2+6. */
    else if (!hp_topo_is_2plus6(cap, 64, allowed_bits)
             && !hp_topo_is_big_only(cap, 64, allowed_bits))
        refuse = "not_2plus6";
    if (refuse) {
        atomic_store_explicit(&g_adapt_disabled, 1, memory_order_relaxed);
        w64_log("[affinity] role=%s adapt=off reason=%s nice=%d (HP_TOPO_ADAPT=1 requested; worker mask normal, sem boost)",
                role, refuse, aff_nice_now());
        return;
    }
    } /* is_main refusal checks */
    int before = aff_nice_now();
    int steps[3], err = 0;
    int n = hp_topo_adapt_ladder(steps, 3);
    for (int i = 0; i < n; i++) {
        if (steps[i] >= before) continue; /* never lower priority */
        errno = 0;
        if (setpriority(PRIO_PROCESS, 0, steps[i]) == 0) { err = 0; break; }
        err = errno;
    }
    int achieved = aff_nice_now();
    if (is_main) {
        atomic_store_explicit(&g_adapt_main_nice, achieved, memory_order_relaxed);
        atomic_store_explicit(&g_adapt_worst_nice, achieved, memory_order_relaxed);
        if (!hp_topo_adapt_session_ok(achieved)) {
            /* Failure coupling: without main at -8 or deeper a
             * spilled worker (-8) would outrank the serial frame
             * path, so the whole adapt session turns off and
             * workers keep the normal mask for this session. */
            atomic_store_explicit(&g_adapt_disabled, 1, memory_order_relaxed);
            w64_log("[affinity] role=%s adapt=off reason=main_nice_%d_above_-8 nice_achieved=%d errno=%d (worker mask normal nesta sessao)",
                    role, achieved, achieved, err);
            return;
        }
    } else {
        atomic_store_explicit(&g_adapt_present_nice, achieved, memory_order_relaxed);
        /* CAS-max: concurrent present threads must not lose the
         * worse achieved value (that would leave the cap too deep). */
        int worst = atomic_load_explicit(&g_adapt_worst_nice, memory_order_relaxed);
        while (achieved > worst
               && !atomic_compare_exchange_weak_explicit(
                      &g_adapt_worst_nice, &worst, achieved,
                      memory_order_relaxed, memory_order_relaxed))
            ;
    }
    w64_log("[affinity] role=%s adapt=on nice_achieved=%d worker_cap=%d errno=%d (HP_TOPO_ADAPT=1: workers capados abaixo de main/present)",
            role, achieved, w64_topo_adapt_worker_cap(), err);
}

void w64_thread_affinity_pref(int big_pref, const char *role)
{
    /* Little/worker classes: bound an inherited main/present -12
     * to the worker cap before any early return. Big roles keep
     * their ladder nice; audio roles are exempt (their own -16
     * ladder runs after placement, and clamping first would weaken
     * their fallback if -16 is denied). */
    if (!big_pref && !strstr(role, "audio") && !strstr(role, "xaudio")
            && !strstr(role, "wasapi"))
        w64_topo_adapt_clamp_self();
    const char *e = getenv("HP_AFFINITY");
    if (e && *e && atoi(e) == 0) {
        w64_log("[affinity] role=%s pref=%s adapt=off nice=%d result=off(HP_AFFINITY=0)",
                role, big_pref ? "big" : "little", aff_nice_now());
        return;
    }
    long cap[64];
    long mn, mx;
    int ncap = aff_read_caps(cap, &mn, &mx);
    if (aff_follow_on()) {
        /* HP_CPUSET_FOLLOW=1: the boot mask g_aff_orig is not a ceiling.
         * aff_capture_allowed() just put this thread on the full 0..63
         * own mask and read the effective cpuset of the moment (own
         * mask AND cpuset). The final OWN mask is then the SoC topology
         * mask of the role's class (hp_topo_follow_mask), never the
         * cpuset: the kernel keeps effective = own AND cpuset, so the
         * thread follows the system cpuset when it opens (0xff: the 6
         * A55 become usable) or closes (0xc0), and is never frozen on
         * a narrowed mask again.
         *  - game-main / present-submit: SoC big cluster (0xc0), set
         *    even when the cpuset already equals it (skipping there
         *    would leave own = full and let the main thread slip onto
         *    an A55 as soon as the cpuset opens: Zezé/lulu review);
         *  - audio/IO roles: first two little cores (0x03);
         *  - workers (HP_TOPO on): workers|big 0xfc with the adapt
         *    session on, little-only 0x3c otherwise (HP_TOPO off:
         *    workers keep the full mask). With HP_CPUSET_FOLLOW_LITTLE=1
         *    (opt-in, default OFF, A/B) the worker stays 0x3c even with
         *    adapt on (hp_topo_follow_worker_cls); the clamp below still
         *    turns 0x3c into 0xfc on a closed cpuset 0xc0 (effective
         *    0xc0, same as today) and keeps 0x3c on an open cpuset
         *    0xff, leaving the two A76 to game-main/present-submit;
         *  - profiler: full mask on purpose, its effective mask is the
         *    cpuset of the moment and that is what [sys] curmask /
         *    cpus_allowed report for the A/B;
         *  - no capacity data / mask 0: full mask (follow the cpuset). */
        cpu_set_t allowed;
        CPU_ZERO(&allowed);
        if (!aff_capture_allowed(&allowed)) {
            int e = errno;
            w64_log("[affinity] role=%s pref=%s follow=on nice=%d result=failed(getaffinity errno=%d)",
                    role, big_pref ? "big" : "little", aff_nice_now(), e);
            return;
        }
        uint64_t cpuset_bits = aff_mask_bits(&allowed);
        int is_profiler = role && !strcmp(role, "profiler");
        int is_audio_io = strstr(role, "audio") || strstr(role, "xaudio")
            || strstr(role, "wasapi") || strstr(role, "prefetch")
            || strstr(role, "cache-save") || strstr(role, "memreport");
        int adapt = 0;
        int cls = -1;
        int little_only = 0;
        if (is_profiler) {
            cls = -1; /* full: effective mask = cpuset (log probe) */
        } else if (big_pref) {
            cls = HP_TOPO_BIG;
        } else if (is_audio_io) {
            cls = HP_TOPO_AUDIO_IO;
        } else if (hp_sched_env_on(getenv("HP_TOPO"))) {
            uint64_t soc_bits = hp_topo_soc_mask(cap, 64);
            adapt = w64_topo_adapt_session_on()
                && (hp_topo_is_2plus6(cap, 64, soc_bits)
                    || hp_topo_is_big_only(cap, 64, soc_bits));
            /* HP_CPUSET_FOLLOW_LITTLE=1 (opt-in, default OFF): the
             * worker stays HP_TOPO_WORKER (0x3c) even with adapt on. */
            little_only = aff_follow_little_on();
            cls = hp_topo_follow_worker_cls(adapt, little_only);
        }
        uint64_t cls_bits = cls >= 0 ? hp_topo_follow_mask(cap, 64, cls) : 0;
        if (!cls_bits) {
            (void)aff_set_full_self();
            w64_log("[affinity] role=%s pref=%s follow=on nice=%d mask=%#llx result=full(cpuset)",
                    role, big_pref ? "big" : "little", aff_nice_now(),
                    (unsigned long long)cpuset_bits);
            return;
        }
        /* Own mask that touches the cpuset: a class mask with no cpu in
         * the cpuset (little pair 0x03 while top-app is closed at 0xc0)
         * would fail with EINVAL and leave the thread as it was (lulu
         * review). Clamped: 0x03 | 0xc0 = 0xc3 = closed 0xc0, open 0-1
         * + big. */
        uint64_t own_bits = hp_topo_follow_clamp(cls_bits, cpuset_bits);
        cpu_set_t want;
        CPU_ZERO(&want);
        for (int cpu = 0; cpu < 64; cpu++)
            if (own_bits & (1ull << cpu)) CPU_SET(cpu, &want);
        if (sched_setaffinity(0, sizeof want, &want) != 0) {
            int e = errno;
            (void)aff_set_full_self(); /* keep following the cpuset */
            w64_log("[affinity] role=%s pref=%s follow=on nice=%d mask=%#llx result=failed(errno=%d, full kept)",
                    role, big_pref ? "big" : "little", aff_nice_now(),
                    (unsigned long long)own_bits, e);
            return;
        }
        w64_log("[affinity] role=%s pref=%s follow=on adapt=%s nice=%d mask=%#llx (was %#llx%s, cpuset was %#llx)%s result=ok",
                role, big_pref ? "big" : "little", adapt ? "on" : "off",
                aff_nice_now(), (unsigned long long)own_bits,
                (unsigned long long)cls_bits,
                own_bits != cls_bits ? " clamped(cpuset)" : "",
                (unsigned long long)cpuset_bits,
                little_only ? " little=on" : "");
        return;
    }
    if (ncap < 2 || mn == mx) {
        w64_log("[affinity] role=%s pref=%s adapt=off nice=%d result=none(%s)",
                role, big_pref ? "big" : "little", aff_nice_now(),
                ncap < 2 ? "no_capacity_data" : "same_capacity");
        return;
    }
    cpu_set_t allowed, want;
    CPU_ZERO(&allowed);
    CPU_ZERO(&want);
    if (!aff_capture_allowed(&allowed)) {
        int e = errno;
        w64_log("[affinity] role=%s pref=%s adapt=off nice=%d result=failed(getaffinity errno=%d)",
                role, big_pref ? "big" : "little", aff_nice_now(), e);
        return;
    }
    /* Legacy mask: preferred cluster + one escape core of the other
     * cluster. When the allowed cpuset has no core of the preferred class
     * (big-only cpuset 0xc0, little-pref thread) the old loop pinned to
     * the single escape core: all 33 guest workers on cpu6, cpu7 idle
     * (log 10114). hp_topo_legacy_mask returns 0 there = no narrowing. */
    {
        uint64_t abits = 0;
        for (int cpu = 0; cpu < 64; cpu++)
            if (CPU_ISSET(cpu, &allowed)) abits |= 1ull << cpu;
        uint64_t lb = hp_topo_legacy_mask(cap, 64, abits, big_pref);
        for (int cpu = 0; cpu < 64; cpu++)
            if (lb & (1ull << cpu)) CPU_SET(cpu, &want);
    }
    /* HP_TOPO=1 (hp_sched.h item 2): disjoint masks instead of the
     * escape-core legacy above. Class by role: big roles keep only
     * the big cluster, audio/IO host threads take the first two
     * little cores, everything else little (guest workers, JIT-bg
     * host side) takes the remaining little cores. HP_TOPO_ADAPT
     * session on (toggle, proven 2+6, main nice reached) widens
     * only the worker class to workers|big; big and audio/IO masks
     * are unchanged either way. */
    int topo = hp_sched_env_on(getenv("HP_TOPO"));
    int adapt = 0;
    if (topo) {
        uint64_t allowed_bits0 = 0;
        for (int cpu = 0; cpu < 64; cpu++)
            if (CPU_ISSET(cpu, &allowed)) allowed_bits0 |= 1ull << cpu;
        adapt = w64_topo_adapt_session_on()
            && (hp_topo_is_2plus6(cap, 64, allowed_bits0)
                || hp_topo_is_big_only(cap, 64, allowed_bits0));
        int cls = big_pref ? HP_TOPO_BIG
            : (strstr(role, "audio") || strstr(role, "xaudio") ||
               strstr(role, "wasapi") || strstr(role, "prefetch") ||
               strstr(role, "cache-save") || strstr(role, "memreport") ||
               strstr(role, "profiler")) ? HP_TOPO_AUDIO_IO
            : adapt ? HP_TOPO_WORKER_ADAPT : HP_TOPO_WORKER;
        uint64_t tm = hp_topo_mask(cap, 64, allowed_bits0, cls);
        if (tm) {
            CPU_ZERO(&want);
            for (int cpu = 0; cpu < 64; cpu++)
                if (tm & (1ull << cpu)) CPU_SET(cpu, &want);
        }
    }
    uint64_t want_bits = 0, allowed_bits = 0;
    for (int cpu = 0; cpu < 64; cpu++) {
        if (CPU_ISSET(cpu, &want)) want_bits |= 1ull << cpu;
        if (CPU_ISSET(cpu, &allowed)) allowed_bits |= 1ull << cpu;
    }
    if (!want_bits || want_bits == allowed_bits) {
        w64_log("[affinity] role=%s pref=%s adapt=%s nice=%d result=none(mask=%#llx already)",
                role, big_pref ? "big" : "little",
                adapt ? "on" : "off", aff_nice_now(),
                (unsigned long long)allowed_bits);
        return;
    }
    if (sched_setaffinity(0, sizeof want, &want) != 0) {
        int e = errno;
        w64_log("[affinity] role=%s pref=%s adapt=%s nice=%d mask=%#llx result=failed(errno=%d)",
                role, big_pref ? "big" : "little",
                adapt ? "on" : "off", aff_nice_now(),
                (unsigned long long)want_bits, e);
        return;
    }
    w64_log("[affinity] role=%s pref=%s adapt=%s nice=%d mask=%#llx (was %#llx) topo=%s result=ok",
            role, big_pref ? "big" : "little",
            adapt ? "on" : "off", aff_nice_now(),
            (unsigned long long)want_bits, (unsigned long long)allowed_bits,
            topo ? "on(HP_TOPO=1)" : "off(legacy-escape)");
}

/* Guest workers are unrestricted by default (legacy). Only under
 * HP_TOPO=1 do they take the worker mask {2..5} on the G99; the
 * caller has just restored the original mask via _reset.
 * 10105: HP_WORKER_MASK=<mask> (G99: 0x3f = {0..5} little x6,
 * 0x3c = {2..5}, 0xfc = {2..7} = 4 little + 2 big) overrides
 * the worker placement for A/B
 * without a rebuild: intersected with the original allowed
 * mask (a ROM cpuset is never widened), empty intersection
 * keeps the unrestricted mask, HP_AFFINITY=0 still wins.
 * Unset = exact old behaviour (10106: stays opt-in only; the
 * 10105 log ran unset, mask=0xfc). No SCHED_FIFO, no nice change. */
void w64_thread_affinity_topo_worker(const char *role)
{
    const char *wm = getenv("HP_WORKER_MASK");
    if (wm && *wm) {
        const char *e = getenv("HP_AFFINITY");
        if (e && *e && atoi(e) == 0) return;
        char *end = NULL;
        uint64_t mask = strtoull(wm, &end, 0);
        cpu_set_t allowed, want;
        CPU_ZERO(&allowed);
        CPU_ZERO(&want);
        /* follow mode: aff_capture_allowed() widens the own mask to
         * 0..63 and reads the cpuset of the moment, so an empty
         * intersection below leaves the thread following the cpuset
         * (full mask), not the mask it had before this call. */
        if (!mask || end == wm || !aff_capture_allowed(&allowed)) {
            w64_log("[affinity] role=%s worker_mask=%s result=ignored(invalid)",
                    role, wm);
            return;
        }
        uint64_t applied = 0;
        for (int cpu = 0; cpu < 64; cpu++)
            if ((mask & (1ull << cpu)) && CPU_ISSET(cpu, &allowed)) {
                CPU_SET(cpu, &want);
                applied |= 1ull << cpu;
            }
        if (!applied) {
            w64_log("[affinity] role=%s worker_mask=%#llx result=none(empty intersection, unrestricted kept)",
                    role, (unsigned long long)mask);
            return;
        }
        if (sched_setaffinity(0, sizeof want, &want) != 0) {
            w64_log("[affinity] role=%s worker_mask=%#llx result=failed(errno=%d)",
                    role, (unsigned long long)applied, errno);
            return;
        }
        w64_log("[affinity] role=%s worker_mask=%#llx result=ok (HP_WORKER_MASK)",
                role, (unsigned long long)applied);
        return;
    }
    if (aff_follow_on() && role && !strcmp(role, "tp-worker")) {
        /* follow: thread-pool work threads are background, keep them
         * on the little pair instead of workers|big. */
        w64_thread_affinity_follow_bg(role);
        return;
    }
    if (hp_sched_env_on(getenv("HP_TOPO")))
        w64_thread_affinity_pref(0, role);
}

/* HP_CPUSET_FOLLOW only: put a runtime background thread (thread-pool
 * timers, wait/timer dispatch) on the audio/IO class mask (first two
 * little cores, 0x03 on the G99) instead of leaving it on the full
 * mask. Without follow this is a no-op: those threads keep exactly
 * the mask reset() gave them (Zezé review: with own = full the timers
 * could compete with main/present on the big cores when the cpuset
 * opens). HP_AFFINITY=0 still wins. */
void w64_thread_affinity_follow_bg(const char *role)
{
    if (!aff_follow_on()) return;
    const char *e = getenv("HP_AFFINITY");
    if (e && *e && atoi(e) == 0) return;
    long cap[64], mn, mx;
    aff_read_caps(cap, &mn, &mx);
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (!aff_capture_allowed(&allowed)) return;
    uint64_t cpuset_bits = aff_mask_bits(&allowed);
    uint64_t cls_bits = hp_topo_follow_mask(cap, 64, HP_TOPO_AUDIO_IO);
    if (!cls_bits) {
        w64_log("[affinity] role=%s follow=on mask=%#llx result=full(cpuset)",
                role, (unsigned long long)cpuset_bits);
        return;
    }
    uint64_t own_bits = hp_topo_follow_clamp(cls_bits, cpuset_bits);
    cpu_set_t want;
    CPU_ZERO(&want);
    for (int cpu = 0; cpu < 64; cpu++)
        if (own_bits & (1ull << cpu)) CPU_SET(cpu, &want);
    if (sched_setaffinity(0, sizeof want, &want) != 0) {
        int err = errno;
        (void)aff_set_full_self();
        w64_log("[affinity] role=%s follow=on mask=%#llx result=failed(errno=%d, full kept)",
                role, (unsigned long long)own_bits, err);
        return;
    }
    w64_log("[affinity] role=%s follow=on mask=%#llx (was %#llx%s, cpuset was %#llx) result=ok",
            role, (unsigned long long)own_bits, (unsigned long long)cls_bits,
            own_bits != cls_bits ? " clamped(cpuset)" : "",
            (unsigned long long)cpuset_bits);
}

/* HP_CPUSET_FOLLOW + HP_CPUSET_FOLLOW_DXVK (opt-in, default OFF, A/B):
 * place the DXVK plugin threads (comm "dxvk-*": dxvk-submit, dxvk-queue,
 * dxvk-cs) on the worker class mask, same class the guest workers get in
 * the follow mode (hp_topo_follow_worker_cls + hp_topo_follow_clamp;
 * 0xff when HP_TOPO is off, mirroring the worker that keeps the full
 * mask there). The threads are created inside the DXVK plugin and
 * inherit the mask of their creator, so the follow never reached them
 * (log 10118: stuck on cpus 6-7 in 31/31 windows). Mask of a thread
 * only, always inside the cpuset of the moment: no black-screen risk.
 * Called on the first present (w64_follow_place_dxvk_once) and on every
 * [sys] dump (log_sys_snapshot) to catch threads born later.
 * The cpuset is read by widening the CALLING thread to 0..63, reading
 * the effective mask back (own AND cpuset) and restoring the saved
 * mask; if that probe fails nothing is done (never force a mask blind).
 * HP_AFFINITY=0 still wins, as in every other placement here. */
static void aff_follow_place_dxvk(void)
{
    if (!aff_follow_on() || !aff_follow_dxvk_on()) return;
    const char *e = getenv("HP_AFFINITY");
    if (e && *e && atoi(e) == 0) return;
    cpu_set_t saved;
    if (sched_getaffinity(0, sizeof saved, &saved) != 0) return;
    if (aff_set_full_self() != 0) return;
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    int cap_ok = sched_getaffinity(0, sizeof allowed, &allowed) == 0;
    (void)sched_setaffinity(0, sizeof saved, &saved);
    if (!cap_ok) return;
    uint64_t cpuset_bits = aff_mask_bits(&allowed);
    if (!cpuset_bits) return;
    long cap[64], mn, mx;
    aff_read_caps(cap, &mn, &mx);
    int adapt = 0, little_only = 0;
    uint64_t own_bits = 0xff;
    if (hp_sched_env_on(getenv("HP_TOPO"))) {
        uint64_t soc_bits = hp_topo_soc_mask(cap, 64);
        adapt = w64_topo_adapt_session_on()
            && (hp_topo_is_2plus6(cap, 64, soc_bits)
                || hp_topo_is_big_only(cap, 64, soc_bits));
        little_only = aff_follow_little_on();
        int cls = hp_topo_follow_worker_cls(adapt, little_only);
        uint64_t cls_bits = hp_topo_follow_mask(cap, 64, cls);
        own_bits = cls_bits ? hp_topo_follow_clamp(cls_bits, cpuset_bits) : 0xff;
    }
    cpu_set_t want;
    CPU_ZERO(&want);
    for (int cpu = 0; cpu < 64; cpu++)
        if (own_bits & (1ull << cpu)) CPU_SET(cpu, &want);
    DIR *d = opendir("/proc/self/task");
    if (!d) return;
    pid_t self_tid = (pid_t)syscall(SYS_gettid);
    int found = 0, placed = 0, already = 0, failed = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        char *endp = NULL;
        long tidl = strtol(de->d_name, &endp, 10);
        if (!endp || *endp || tidl <= 0 || tidl > 0x7fffffffL) continue;
        pid_t tid = (pid_t)tidl;
        if (tid == self_tid) continue; /* never the calling thread */
        char path[64], comm[64];
        snprintf(path, sizeof path, "/proc/self/task/%ld/comm", tidl);
        FILE *cf = fopen(path, "r");
        if (!cf) continue;
        if (!fgets(comm, sizeof comm, cf)) { fclose(cf); continue; }
        fclose(cf);
        size_t cl = strlen(comm);
        while (cl && (comm[cl - 1] == '\n' || comm[cl - 1] == '\r'))
            comm[--cl] = 0;
        if (!hp_topo_comm_is_dxvk(comm)) continue;
        cpu_set_t cur;
        CPU_ZERO(&cur);
        if (sched_getaffinity(tid, sizeof cur, &cur) != 0)
            continue; /* gone mid-scan: not counted */
        found++;
        uint64_t was_bits = aff_mask_bits(&cur);
        /* sched_getaffinity returns the EFFECTIVE mask (own AND cpuset),
         * so it can never prove the thread's own mask: with a closed
         * cpuset (0xc0) a dxvk thread with own 0xff reads 0xc0 exactly
         * like one already placed, and would slip onto the A55 as soon
         * as the cpuset opened (Zezé review). Always write the own mask
         * (the kernel accepts a repeated set at no cost in this rare
         * scan); was_bits is logged and counted as "already" for info. */
        int same_eff = (was_bits == (own_bits & cpuset_bits));
        if (sched_setaffinity(tid, sizeof want, &want) != 0) {
            int err = errno;
            if (err == ESRCH) continue; /* thread exited: silent */
            failed++;
            w64_log("[affinity] role=%s tid=%d follow=on adapt=%s mask=%#llx (was %#llx, cpuset was %#llx)%s result=failed(errno=%d)",
                    comm, (int)tid, adapt ? "on" : "off",
                    (unsigned long long)own_bits, (unsigned long long)was_bits,
                    (unsigned long long)cpuset_bits,
                    little_only ? " little=on" : "", err);
            continue;
        }
        if (same_eff) already++;
        placed++;
        w64_log("[affinity] role=%s tid=%d follow=on adapt=%s mask=%#llx (was %#llx, cpuset was %#llx)%s result=ok",
                comm, (int)tid, adapt ? "on" : "off",
                (unsigned long long)own_bits, (unsigned long long)was_bits,
                (unsigned long long)cpuset_bits,
                little_only ? " little=on" : "");
    }
    closedir(d);
    if (found > 0)
        w64_log("[affinity] dxvk_scan found=%d placed=%d already=%d failed=%d mask=%#llx cpuset=%#llx adapt=%s",
                found, placed, already, failed,
                (unsigned long long)own_bits, (unsigned long long)cpuset_bits,
                adapt ? "on" : "off");
}
/* First-present entry point (native_call.c): runs the scan once per
 * process (CAS 0 -> 1 on the first call); later dxvk-* threads are
 * caught by the [sys] dump calling aff_follow_place_dxvk() directly. */
void w64_follow_place_dxvk_once(void)
{
    static _Atomic int done;
    int expect = 0;
    if (!atomic_compare_exchange_strong_explicit(&done, &expect, 1,
            memory_order_relaxed, memory_order_relaxed))
        return;
    aff_follow_place_dxvk();
}

/* HP_CPUSET_FOLLOW_LITTLE escape (10120, opt-in: only inside the
 * little-only button, default OFF). Log 10119: with little-only on,
 * the three heaviest guest workers (guest spin 0x21b6a20 ~70% of one
 * A55, g_43c3ea40 ~47%, a pacer-like pool thread ~39%) were pinned to
 * the A55 class (0x3c) for the whole session while the two A76 ran
 * half idle. Called from android_main.c right after w64_dynprio_note on
 * the existing 2 s tick (cache_save_thread, no new thread/timer). Reads
 * utime+stime of each guest-worker tid in the
 * dynprio registry (the same /proc/self/task/<tid>/stat parser the
 * sampler uses) and, for a worker that used >= HP_LITTLE_ESCAPE_PCT of
 * one core over the interval, writes the workers|big class 0xfc as its
 * OWN mask (same mask adapt mode gives workers without little-only;
 * effective = own AND cpuset, so a closed cpuset 0xc0 still gives
 * 0xc0). Hysteresis: once escaped the worker keeps 0xfc for the rest
 * of the session and is never narrowed back. Never touches dxvk-*
 * threads, game-main, present-submit or the calling thread's mask; no
 * new flag, no change to defaults. Mask of a thread only, inside the
 * topology of the SoC: no black-screen risk. */
#define AFF_ESC_MAX 64
typedef struct {
    pid_t tid;
    uint64_t ticks;   /* utime+stime at the last tick */
    uint64_t ns;      /* CLOCK_MONOTONIC at the last tick */
    int escaped;      /* already written 0xfc (or failed once): no retry */
} aff_esc_ent_t;
static aff_esc_ent_t g_esc[AFF_ESC_MAX];
static int g_esc_n;
static _Atomic int g_esc_logged;
void w64_follow_little_escape_tick(void)
{
    if (!aff_follow_on() || !aff_follow_little_on()) return;
    const char *e = getenv("HP_AFFINITY");
    if (e && *e && atoi(e) == 0) return;
    if (!hp_sched_env_on(getenv("HP_TOPO"))) return;
    if (!w64_topo_adapt_session_on()) return;
    extern int w64_dynprio_worker_tids(pid_t *out, int cap) __attribute__((weak));
    if (!w64_dynprio_worker_tids) return;
    long cap[64], mn, mx;
    aff_read_caps(cap, &mn, &mx);
    uint64_t soc_bits = hp_topo_soc_mask(cap, 64);
    if (!hp_topo_is_2plus6(cap, 64, soc_bits)
            && !hp_topo_is_big_only(cap, 64, soc_bits))
        return;
    uint64_t cls_bits = hp_topo_follow_mask(cap, 64, HP_TOPO_WORKER_ADAPT);
    if (!cls_bits) return;
    /* Big cores inside the escape class (0xc0 = A76 6-7). A worker
     * whose effective mask already contains them (closed cpuset 0xc0,
     * or already escaped in an earlier tick) has nothing to gain:
     * hysteresis, leave it alone and do not log. */
    uint64_t little_bits = hp_topo_follow_mask(cap, 64, HP_TOPO_WORKER);
    uint64_t big_bits = cls_bits & ~little_bits;
    if (!big_bits) return;
    pid_t wt[AFF_ESC_MAX];
    int wn = w64_dynprio_worker_tids(wt, AFF_ESC_MAX);
    if (wn <= 0) return;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return;
    uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    long tck = sysconf(_SC_CLK_TCK);
    if (tck <= 0) return;
    int nnew = 0;
    static aff_esc_ent_t nxt[AFF_ESC_MAX];
    for (int i = 0; i < wn && nnew < AFF_ESC_MAX; i++) {
        pid_t tid = wt[i];
        char path[64], buf[512];
        snprintf(path, sizeof path, "/proc/self/task/%ld/stat", (long)tid);
        hp_gs_stat_thread_t st;
        int ok = 0;
        FILE *f = fopen(path, "r");
        if (f) {
            size_t n = fread(buf, 1, sizeof buf - 1, f);
            fclose(f);
            buf[n] = 0;
            ok = n > 0 && hp_gs_parse_stat_thread(buf, &st);
        }
        if (!ok) continue; /* exited mid-tick: drop from the table */
        uint64_t ticks = st.utime_ticks + st.stime_ticks;
        int escaped = 0;
        uint64_t pticks = 0, pns = 0;
        int had = 0;
        for (int j = 0; j < g_esc_n; j++)
            if (g_esc[j].tid == tid) {
                had = 1; pticks = g_esc[j].ticks; pns = g_esc[j].ns;
                escaped = g_esc[j].escaped;
                break;
            }
        /* ktid reuse (lulu): a worker exited and a new one inherited the
         * tid; utime+stime went backwards. Fresh baseline, fresh state,
         * so the new thread can still escape. */
        if (had && ticks < pticks) escaped = 0;
        if (had && !escaped && pns && now_ns > pns && ticks >= pticks) {
            uint64_t cpu_ms = (ticks - pticks) * 1000ull / (uint64_t)tck;
            uint64_t wall_ms = (now_ns - pns) / 1000000ull;
            if (hp_topo_little_escape_due(cpu_ms, wall_ms)) {
                cpu_set_t was;
                uint64_t was_bits = 0;
                CPU_ZERO(&was);
                if (sched_getaffinity(tid, sizeof was, &was) != 0) {
                    /* exited or unreadable: keep baseline, retry next tick */
                    nxt[nnew].tid = tid;
                    nxt[nnew].ticks = ticks;
                    nxt[nnew].ns = now_ns;
                    nxt[nnew].escaped = 0;
                    nnew++;
                    continue;
                }
                was_bits = aff_mask_bits(&was);
                if ((was_bits & big_bits) == big_bits) {
                    /* already on the big cores (closed cpuset or escaped
                     * earlier): nothing to widen, keep it as is, no log.
                     * Not latched: if the cpuset opens later and the
                     * worker is still hot, the next tick decides again. */
                    nxt[nnew].tid = tid;
                    nxt[nnew].ticks = ticks;
                    nxt[nnew].ns = now_ns;
                    nxt[nnew].escaped = escaped;
                    nnew++;
                    continue;
                }
                escaped = 1; /* one attempt only, success or not */
                /* Same idea as hp_topo_follow_clamp: never write a mask
                 * with no cpu in the thread's cpuset (EINVAL). The
                 * effective mask read above is a subset of the cpuset,
                 * so cls_bits | was_bits always intersects it. */
                uint64_t own_bits = (cls_bits & was_bits) ? cls_bits
                                                          : (cls_bits | was_bits);
                cpu_set_t want;
                CPU_ZERO(&want);
                for (int cpu = 0; cpu < 64; cpu++)
                    if (own_bits & (1ull << cpu)) CPU_SET(cpu, &want);
                if (sched_setaffinity(tid, sizeof want, &want) == 0) {
                    if (!atomic_load_explicit(&g_esc_logged, memory_order_relaxed)) {
                        atomic_store_explicit(&g_esc_logged, 1, memory_order_relaxed);
                        w64_log("[affinity] little_escape on: worker guest acima de %d%% de um nucleo na janela ganha %#llx (A55+A76) por sessao (HP_CPUSET_FOLLOW_LITTLE)",
                                HP_LITTLE_ESCAPE_PCT, (unsigned long long)cls_bits);
                    }
                    w64_log("[affinity] role=guest-worker tid=%ld follow=on little=on escape cpu_ms=%llu/%llums mask=%#llx (was %#llx) result=ok",
                            (long)tid, (unsigned long long)cpu_ms,
                            (unsigned long long)wall_ms,
                            (unsigned long long)own_bits,
                            (unsigned long long)was_bits);
                } else {
                    int err = errno;
                    if (err != ESRCH)
                        w64_log("[affinity] role=guest-worker tid=%ld follow=on little=on escape cpu_ms=%llu/%llums mask=%#llx (was %#llx) result=failed(errno=%d)",
                                (long)tid, (unsigned long long)cpu_ms,
                                (unsigned long long)wall_ms,
                                (unsigned long long)own_bits,
                                (unsigned long long)was_bits, err);
                }
            }
        }
        nxt[nnew].tid = tid;
        nxt[nnew].ticks = ticks;
        nxt[nnew].ns = now_ns;
        nxt[nnew].escaped = escaped;
        nnew++;
    }
    for (int i = 0; i < nnew; i++) g_esc[i] = nxt[i];
    g_esc_n = nnew;
}

/* ------------------------------------------------------------------ registry */
#define REG_MAX 4096
static const w64_export_t *g_reg[REG_MAX];
static int g_nreg;

void w64_register(const w64_export_t *tab)
{
    for (; tab->name; tab++) if (g_nreg < REG_MAX) g_reg[g_nreg++] = tab;
}

static int dll_eq(const char *a, const char *b)
{
    /* "KERNEL32.dll" == "kernel32" == "kernel32.DLL" */
    for (;; a++, b++) {
        char x = *a, y = *b;
        if (x == '.' ) x = 0;
        if (y == '.') y = 0;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
        if (!x) return 1;
    }
}

static w64_fn w64_find_scan(const char *dll, const char *name)
{
    for (int i = 0; i < g_nreg; i++)
        if (!strcmp(g_reg[i]->name, name) && (!dll || !g_reg[i]->dll || dll_eq(g_reg[i]->dll, dll)))
            return g_reg[i]->fn;
    if (dll && (!strncasecmp(dll, "api-ms-win-", 11) || !strncasecmp(dll, "ext-ms-win-", 11))) {
        for (int i = 0; i < g_nreg; i++)
            if (!strcmp(g_reg[i]->name, name) && g_reg[i]->dll && dll_eq(g_reg[i]->dll, "kernel32.dll"))
                return g_reg[i]->fn;
    }
    return NULL;
}

/* 10104: symbol-resolution cache, positive AND negative.
 * w64_find used to linear-scan the whole registry (~1500 strcmp)
 * on every call, and w64_hostfn_named then linear-scanned every
 * allocated slot with strcmp; a guest probing an unknown symbol
 * (optional API checks, repeated GetProcAddress) paid both scans
 * plus a log line per probe. Entries are keyed by normalised dll
 * (lowercase, extension stripped -- dll_eq semantics; NULL dll is
 * its own key) + exact name, and stamped with g_nreg: if the
 * registry ever grows after an entry was stored, the entry is
 * recomputed, so a late w64_register can never be hidden by a
 * stale negative. The cache mutex is a leaf lock: it is never
 * held across the registry/slot scans or any other lock
 * acquisition (w64_import_slot holds g_slot_mu while calling
 * w64_find, so cache-under-slot is the only nesting).
 * HP_SYM_CACHE=0 restores the exact old scans. */
#define SYM_CACHE_N 1024u
typedef struct {
    char *key;          /* "<tag>dll\0name" (see sym_key); NULL = empty */
    size_t key_len;
    w64_fn fn;          /* NULL = known-unknown */
    uint64_t sentinel;  /* w64_hostfn_named result, 0 = unknown */
    int sentinel_valid;
    int nreg;           /* g_nreg when stored */
} sym_ent_t;
static sym_ent_t g_sym_cache[SYM_CACHE_N];
static pthread_mutex_t g_sym_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_sym_cache_on = -1;
static _Atomic uint64_t g_sym_hits, g_sym_misses, g_sym_neg_hits;

static int sym_cache_enabled(void)
{
    int v = atomic_load_explicit(&g_sym_cache_on, memory_order_relaxed);
    if (v < 0) {
        const char *e = getenv("HP_SYM_CACHE");
        v = !(e && *e && atoi(e) == 0);
        int expected = -1;
        if (atomic_compare_exchange_strong_explicit(
                &g_sym_cache_on, &expected, v,
                memory_order_relaxed, memory_order_relaxed))
            w64_log("[sym] resolution cache %s (HP_SYM_CACHE=0 restores registry/slot scans)",
                    v ? "on" : "off");
        else
            v = expected;
    }
    return v;
}
/* Build "<tag>dll\0name" with dll normalised like dll_eq
 * (lowercase, cut at first '.'). The tag byte distinguishes a
 * NULL dll (wildcard in w64_find_scan: matches any dll) from a
 * present dll that normalises to empty ("" or ".dll": matches
 * only empty/NULL-dll entries) -- without it both keyed as
 * "\0name" and a cached positive/negative for one poisoned the
 * other. Returns malloc'd key or NULL when the name is
 * implausibly long (caller falls back to the scan). */
static char *sym_key(const char *dll, const char *name, size_t *len_out)
{
    size_t nl = strlen(name);
    if (nl > 256) return NULL;
    char norm[128];
    size_t dl = 0;
    if (dll) {
        for (; dll[dl] && dll[dl] != '.' && dl < sizeof norm - 1; dl++) {
            char ch = dll[dl];
            norm[dl] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ch;
        }
        if (dll[dl] && dll[dl] != '.') return NULL; /* overlong dll */
    }
    char *key = malloc(1 + dl + 1 + nl + 1);
    if (!key) return NULL;
    key[0] = dll ? 'D' : 'N';   /* present vs NULL (wildcard) */
    memcpy(key + 1, norm, dl);
    key[1 + dl] = 0;
    memcpy(key + 1 + dl + 1, name, nl + 1);
    *len_out = 1 + dl + 1 + nl;
    return key;
}
static uint32_t sym_hash(const char *key, size_t len)
{
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < len; i++) { h ^= (uint8_t)key[i]; h *= 1099511628211ull; }
    return (uint32_t)(h >> 32) & (SYM_CACHE_N - 1);
}
/* Caller holds g_sym_mu. Returns entry or NULL; *slot_out is the
 * insert position when NULL (first empty or stale entry). */
static sym_ent_t *sym_lookup_locked(const char *key, size_t len,
                                    uint32_t *slot_out)
{
    uint32_t h = sym_hash(key, len);
    uint32_t first_stale = SYM_CACHE_N;
    for (uint32_t k = 0; k < SYM_CACHE_N; k++) {
        uint32_t i = (h + k) & (SYM_CACHE_N - 1);
        sym_ent_t *e = &g_sym_cache[i];
        if (!e->key) {
            *slot_out = first_stale != SYM_CACHE_N ? first_stale : i;
            return NULL;
        }
        if (e->key_len == len && !memcmp(e->key, key, len)) {
            *slot_out = i;
            if (e->nreg == g_nreg) return e;
            *slot_out = i;      /* stale: recompute in place */
            return NULL;
        }
        if (e->nreg != g_nreg && first_stale == SYM_CACHE_N)
            first_stale = i;
    }
    *slot_out = first_stale != SYM_CACHE_N ? first_stale : h;
    return NULL;                /* full: evict the home slot */
}
static void sym_store_locked(uint32_t slot, char *key, size_t len,
                             w64_fn fn, uint64_t sentinel,
                             int sentinel_valid)
{
    sym_ent_t *e = &g_sym_cache[slot];
    free(e->key);
    e->key = key;
    e->key_len = len;
    e->fn = fn;
    e->sentinel = sentinel;
    e->sentinel_valid = sentinel_valid;
    e->nreg = g_nreg;
}

w64_fn w64_find(const char *dll, const char *name)
{
    if (!name || !sym_cache_enabled()) return w64_find_scan(dll, name);
    size_t len;
    char *key = sym_key(dll, name, &len);
    if (!key) return w64_find_scan(dll, name);
    pthread_mutex_lock(&g_sym_mu);
    uint32_t slot;
    sym_ent_t *e = sym_lookup_locked(key, len, &slot);
    if (e) {
        w64_fn fn = e->fn;
        atomic_fetch_add_explicit(&g_sym_hits, 1, memory_order_relaxed);
        if (!fn) atomic_fetch_add_explicit(&g_sym_neg_hits, 1, memory_order_relaxed);
        pthread_mutex_unlock(&g_sym_mu);
        free(key);
        return fn;
    }
    pthread_mutex_unlock(&g_sym_mu);
    atomic_fetch_add_explicit(&g_sym_misses, 1, memory_order_relaxed);
    w64_fn fn = w64_find_scan(dll, name);
    pthread_mutex_lock(&g_sym_mu);
    e = sym_lookup_locked(key, len, &slot);
    if (e) {                    /* raced insert wins; keep its key */
        fn = e->fn;
        pthread_mutex_unlock(&g_sym_mu);
        free(key);
        return fn;
    }
    sym_store_locked(slot, key, len, fn, 0, 0);
    pthread_mutex_unlock(&g_sym_mu);
    return fn;
}

typedef struct { w64_fn fn; const char *dll, *name; } slot_t;
static slot_t g_slots[W64_SENT_SLOTS];
static uint32_t g_nslots;
static pthread_mutex_t g_slot_mu = PTHREAD_MUTEX_INITIALIZER;

static void unimpl_import(CPU *c);

uint64_t w64_hostfn(const char *name, w64_fn fn)
{
    pthread_mutex_lock(&g_slot_mu);
    for (uint32_t i = 0; i < g_nslots; i++)
        if (g_slots[i].fn == fn && g_slots[i].name == name) { pthread_mutex_unlock(&g_slot_mu); return HLE_SENTINEL(i); }
    if (g_nslots >= W64_SENT_SLOTS) { pthread_mutex_unlock(&g_slot_mu); w64_fatal(NULL, "out of host-function slots"); }
    uint32_t i = g_nslots++;
    g_slots[i].fn = fn; g_slots[i].name = name; g_slots[i].dll = "host";
    pthread_mutex_unlock(&g_slot_mu);
    return HLE_SENTINEL(i);
}

/* An IAT slot of a lifted module that goes to the host: its own sentinel, named after the import
 * (fn NULL when the runtime does not implement it). */
uint8_t g_w64_hle_fast[W64_SENT_SLOTS];

static uint8_t classify_hle_fast(const char *name)
{
    if (!name) return W64_HLE_FAST_NONE;
    /* HLE extra kinds below: kill-switch HP_HLE_EXTRA=0 restores the
     * plain HLE dispatch for exactly those names. */
    static int hle_extra = -1;
    if (hle_extra < 0) {
        const char *e = getenv("HP_HLE_EXTRA");
        hle_extra = !(e && *e && atoi(e) == 0);
        w64_log("[hle] extra fast-paths %s (GetCurrentProcessId/Process/Thread, FlsGet/SetValue, TryEnterCriticalSection, SetEvent/ResetEvent/ReleaseSemaphore; HP_HLE_EXTRA=0 disables)",
                hle_extra ? "on" : "off");
    }
    switch (name[0]) {
    case 'm':
        if (!strcmp(name, "memset"))  return W64_HLE_FAST_MEMSET;
        if (!strcmp(name, "memcpy"))  return W64_HLE_FAST_MEMCPY;
        if (!strcmp(name, "memmove")) return W64_HLE_FAST_MEMMOVE;
        if (!strcmp(name, "memcmp"))  return W64_HLE_FAST_MEMCMP;
        break;
    case 's':
        if (!strcmp(name, "sqrtf")) return W64_HLE_FAST_SQRTF;
        if (!strcmp(name, "sinf"))  return W64_HLE_FAST_SINF;
        if (!strcmp(name, "sqrt"))  return W64_HLE_FAST_SQRT;
        if (!strcmp(name, "sin"))   return W64_HLE_FAST_SIN;
        if (!strcmp(name, "strcat_s")) return W64_HLE_FAST_STRCAT_S;
        if (!strcmp(name, "strcpy_s")) return W64_HLE_FAST_STRCPY_S;
        if (!strcmp(name, "strncpy_s")) return W64_HLE_FAST_STRNCPY_S;
        if (!strcmp(name, "strlen")) return W64_HLE_FAST_STRLEN;
        break;
    case 'w':
        if (!strcmp(name, "wcslen")) return W64_HLE_FAST_WCSLEN;
        if (!strcmp(name, "wcscpy_s")) return W64_HLE_FAST_WCSCPY_S;
        break;
    case 'p':
        if (!strcmp(name, "powf")) return W64_HLE_FAST_POWF;
        break;
    case 'P': {
        /* PeekMessageW/A empty-queue fast path (6.0.4);
         * HP_PEEK_FAST=0 restores plain HLE dispatch. QPC/QPF/
         * GetTickCount64 already have fast kinds above. */
        static int peek_fast = -1;
        if (peek_fast < 0) {
            const char *e = getenv("HP_PEEK_FAST");
            peek_fast = !(e && *e && atoi(e) == 0);
            w64_log("[hle] PeekMessageW empty-queue fast-path %s (HP_PEEK_FAST=0 disables)",
                    peek_fast ? "on" : "off");
        }
        if (peek_fast && (!strcmp(name, "PeekMessageW")
                          || !strcmp(name, "PeekMessageA")))
            return W64_HLE_FAST_PEEK_MSG;
        break;
    }
    case 'f':
        if (!strcmp(name, "floorf")) return W64_HLE_FAST_FLOORF;
        if (!strcmp(name, "fmodf"))  return W64_HLE_FAST_FMODF;
        if (!strcmp(name, "fabsf"))  return W64_HLE_FAST_FABSF;
        break;
    case 'c':
        if (!strcmp(name, "ceilf")) return W64_HLE_FAST_CEILF;
        if (!strcmp(name, "cosf"))  return W64_HLE_FAST_COSF;
        if (!strcmp(name, "cos"))   return W64_HLE_FAST_COS;
        break;
    case 'e':
        if (!strcmp(name, "expf")) return W64_HLE_FAST_EXPF;
        break;
    case 'l':
        if (!strcmp(name, "logf")) return W64_HLE_FAST_LOGF;
        if (!strcmp(name, "ldiv")) return W64_HLE_FAST_LDIV;
        break;
    case 'a':
        if (!strcmp(name, "atan2f")) return W64_HLE_FAST_ATAN2F;
        if (!strcmp(name, "asinf"))  return W64_HLE_FAST_ASINF;
        if (!strcmp(name, "acosf"))  return W64_HLE_FAST_ACOSF;
        if (!strcmp(name, "atanf"))  return W64_HLE_FAST_ATANF;
        break;
    case 't':
        if (!strcmp(name, "tanf")) return W64_HLE_FAST_TANF;
        if (!strcmp(name, "timeGetTime")) return W64_HLE_FAST_GET_TICK;
        break;
    case 'r':
        if (!strcmp(name, "rand")) return W64_HLE_FAST_RAND;
        break;
    case 'G':
        if (!strcmp(name, "GetCurrentThreadId")) return W64_HLE_FAST_GET_TID;
        if (hle_extra && !strcmp(name, "GetCurrentProcessId")) return W64_HLE_FAST_GET_PID;
        if (hle_extra && !strcmp(name, "GetCurrentProcess")) return W64_HLE_FAST_GET_PROCESS;
        if (hle_extra && !strcmp(name, "GetCurrentThread")) return W64_HLE_FAST_GET_THREAD;
        if (!strcmp(name, "GetTickCount")) return W64_HLE_FAST_GET_TICK;
        if (!strcmp(name, "GetTickCount64")) return W64_HLE_FAST_GET_TICK64;
        if (!strcmp(name, "GetLastError")) return W64_HLE_FAST_GET_LAST_ERROR;
        break;
    case 'Q':
        if (!strcmp(name, "QueryPerformanceCounter")) return W64_HLE_FAST_QPC;
        if (!strcmp(name, "QueryPerformanceFrequency")) return W64_HLE_FAST_QPF;
        break;
    case 'E':
        if (!strcmp(name, "EnterCriticalSection")) return W64_HLE_FAST_ENTER_CS;
        break;
    case 'L':
        if (!strcmp(name, "LeaveCriticalSection")) return W64_HLE_FAST_LEAVE_CS;
        break;
    case 'A':
        if (!strcmp(name, "AcquireSRWLockShared"))    return W64_HLE_FAST_ACQ_SRW_S;
        if (!strcmp(name, "AcquireSRWLockExclusive")) return W64_HLE_FAST_ACQ_SRW_X;
        break;
    case 'R':
        if (!strcmp(name, "ReleaseSRWLockShared"))    return W64_HLE_FAST_REL_SRW_S;
        if (!strcmp(name, "ReleaseSRWLockExclusive")) return W64_HLE_FAST_REL_SRW_X;
        if (hle_extra && !strcmp(name, "ResetEvent")) return W64_HLE_FAST_RESET_EVENT;
        if (hle_extra && !strcmp(name, "ReleaseSemaphore")) return W64_HLE_FAST_REL_SEM;
        if (!strcmp(name, "RtlTryAcquireSRWLockExclusive")) return W64_HLE_FAST_TRY_ACQ_SRW_X;
        if (!strcmp(name, "RtlTryAcquireSRWLockShared")) return W64_HLE_FAST_TRY_ACQ_SRW_S;
        break;
    case 'S':
        if (!strcmp(name, "SwitchToThread")) return W64_HLE_FAST_YIELD;
        if (!strcmp(name, "SetLastError")) return W64_HLE_FAST_SET_LAST_ERROR;
        if (hle_extra && !strcmp(name, "SetEvent")) return W64_HLE_FAST_SET_EVENT;
        break;
    case 'T':
        if (!strcmp(name, "TlsGetValue")) return W64_HLE_FAST_TLS_GET;
        if (!strcmp(name, "TlsSetValue")) return W64_HLE_FAST_TLS_SET;
        if (hle_extra && !strcmp(name, "TryEnterCriticalSection")) return W64_HLE_FAST_TRY_ENTER_CS;
        if (!strcmp(name, "TryAcquireSRWLockExclusive")) return W64_HLE_FAST_TRY_ACQ_SRW_X;
        if (!strcmp(name, "TryAcquireSRWLockShared")) return W64_HLE_FAST_TRY_ACQ_SRW_S;
        break;
    case 'F':
        if (hle_extra && !strcmp(name, "FlsGetValue")) return W64_HLE_FAST_FLS_GET;
        if (hle_extra && !strcmp(name, "FlsSetValue")) return W64_HLE_FAST_FLS_SET;
        break;
    case 'W':
        if (!strcmp(name, "WakeConditionVariable"))    return W64_HLE_FAST_WAKE_CV;
        if (!strcmp(name, "WakeAllConditionVariable")) return W64_HLE_FAST_WAKE_ALL_CV;
        /* WS2_32 aliases map to the same SetEvent_/ResetEvent_ fns */
        if (hle_extra && !strcmp(name, "WSASetEvent")) return W64_HLE_FAST_SET_EVENT;
        if (hle_extra && !strcmp(name, "WSAResetEvent")) return W64_HLE_FAST_RESET_EVENT;
        break;
    }
    return W64_HLE_FAST_NONE;
}

uint32_t w64_import_slot(const char *dll, const char *name)
{
    pthread_mutex_lock(&g_slot_mu);
    if (g_nslots >= W64_SENT_SLOTS) { pthread_mutex_unlock(&g_slot_mu); w64_fatal(NULL, "out of host-function slots"); }
    uint32_t i = g_nslots++;
    g_slots[i].fn = w64_find(dll, name); g_slots[i].name = name; g_slots[i].dll = dll;
    uint8_t fk = (g_slots[i].fn && !w64_trace) ? classify_hle_fast(name) : W64_HLE_FAST_NONE;
    __atomic_store_n(&g_w64_hle_fast[i], fk, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_slot_mu);
    return i;
}

uint64_t w64_hostfn_named(const char *dll, const char *name)
{
    /* 10104: cached sentinel (incl. known-unknown = 0) skips both
     * the registry scan and the slot scan on repeat probes. */
    if (name && sym_cache_enabled()) {
        size_t len;
        char *key = sym_key(dll, name, &len);
        if (key) {
            pthread_mutex_lock(&g_sym_mu);
            uint32_t slot;
            sym_ent_t *e = sym_lookup_locked(key, len, &slot);
            if (e && e->sentinel_valid) {
                uint64_t r = e->sentinel;
                atomic_fetch_add_explicit(&g_sym_hits, 1, memory_order_relaxed);
                if (!r) atomic_fetch_add_explicit(&g_sym_neg_hits, 1, memory_order_relaxed);
                pthread_mutex_unlock(&g_sym_mu);
                free(key);
                return r;
            }
            pthread_mutex_unlock(&g_sym_mu);
            w64_fn f = w64_find(dll, name);
            uint64_t r = 0;
            if (f) {
                pthread_mutex_lock(&g_slot_mu);
                for (uint32_t i = 0; i < g_nslots && !r; i++)
                    if (g_slots[i].fn == f && g_slots[i].name &&
                        !strcmp(g_slots[i].name, name))
                        r = HLE_SENTINEL(i);
                pthread_mutex_unlock(&g_slot_mu);
                if (!r) r = w64_hostfn(strdup(name), f);
            }
            pthread_mutex_lock(&g_sym_mu);
            e = sym_lookup_locked(key, len, &slot);
            if (e && e->sentinel_valid) {
                r = e->sentinel;
                pthread_mutex_unlock(&g_sym_mu);
                free(key);
                return r;
            }
            sym_store_locked(slot, key, len, f, r, 1);
            pthread_mutex_unlock(&g_sym_mu);
            return r;
        }
    }
    w64_fn f = w64_find(dll, name);
    if (!f) return 0;
    pthread_mutex_lock(&g_slot_mu);
    for (uint32_t i = 0; i < g_nslots; i++)
        if (g_slots[i].fn == f && g_slots[i].name && !strcmp(g_slots[i].name, name)) { pthread_mutex_unlock(&g_slot_mu); return HLE_SENTINEL(i); }
    pthread_mutex_unlock(&g_slot_mu);
    char *nm = strdup(name);
    return w64_hostfn(nm, f);
}

const char *w64_hostfn_name(uint64_t va)
{
    if (!W64_IS_SENTINEL(va)) return NULL;
    uint64_t i = (va - HLE_BASE) / HLE_STRIDE;
    return i < g_nslots ? g_slots[i].name : NULL;
}

/* Per-thread dispatch state in one TLS block (one TLSDESC resolver instead
 * of three per dispatch on Android). */
typedef struct treg_s treg_t;
static __thread struct {
    uint64_t cur_slot;
    treg_t *reg;
    CPU *cpu;
} core_tls;
/* thread registry for the watchdog (W64_WATCH=<seconds>) */
struct treg_s { CPU *c; uint8_t *teb; volatile int64_t slot; uint64_t tid; volatile int suspend, parked;
                 pthread_t host_thread; long host_tid; int is_main;
                 /* Guest-sampler signal accounting (opt-in sampler;
                  * counted under g_slot_mu in signal_all, snapshot+
                  * reset once per window by the sampler thread).
                  * Diagnoses main_samples=0: signaled vs skipped as
                  * idle (and by which import). Zero cost in effect
                  * when the sampler never signals. */
                 uint64_t gs_signaled, gs_skipped_idle;
                 const char *gs_idle_import; };
static treg_t g_threads[256];
static int g_nthreads, g_live_threads;
/* Guest sampler (hp_guest_sample.c, HP_GUEST_SAMPLE=1 opt-in): the
 * next w64_thread_attach is the guest main thread (set by
 * w64_run_entry); its host tid lets the signal handler tag
 * main-thread samples. Zero cost when the sampler is off. */
static atomic_int g_next_attach_is_main;
static atomic_long g_main_host_tid;
long w64_guest_sample_main_tid(void) { return atomic_load_explicit(&g_main_host_tid, memory_order_relaxed); }
const char *w64_current_hostfn(void) { return g_slots[core_tls.cur_slot].name ? g_slots[core_tls.cur_slot].name : "?"; }
void w64_reset_prof_slot(void) { if (core_tls.reg) core_tls.reg->slot = -1; core_tls.cur_slot = 0; }
/* Not implemented: by default log it (once per import) and return 0 like a failed call, so a
 * bring-up run shows every missing function it reaches; W64_HARD_IMPORTS=1 stops instead. */
static void unimpl_import(CPU *c)
{
    slot_t *s = &g_slots[core_tls.cur_slot];
    static int hard = -1;
    if (hard < 0) hard = getenv("W64_HARD_IMPORTS") != NULL;
    if (hard) w64_fatal(c, "unimplemented import %s!%s", s->dll ? s->dll : "?", s->name ? s->name : "?");
    static uint8_t seen[W64_SENT_SLOTS];
    if (!seen[core_tls.cur_slot]) { seen[core_tls.cur_slot] = 1; w64_log("[missing] %s!%s", s->dll ? s->dll : "?", s->name ? s->name : "?"); }
    c->rax = 0;
    c->rip = pop64(c);
}

/* ------------------------------------------------------------------ dispatch */
#define HT_BITS 20                     /* ~210k lifted functions over all modules */
#define HT_SIZE (1u << HT_BITS)
static struct { uint64_t va; void (*fn)(CPU *); } *g_ht;

static inline uint32_t ht_hash(uint64_t va) { return (uint32_t)((va * 0x9E3779B97F4A7C15ull) >> (64 - HT_BITS)); }

/* Host replacements for guest functions (runtime/src/hle_libs.c). The address must also be
 * listed in config/keep_dispatch.txt so callers go through dispatch(). */
typedef struct { uint64_t va; w64_fn fn; const char *name; } override_t;
static override_t g_ovr[64];
static int g_novr;
void w64_add_override(uint64_t va, w64_fn fn, const char *name)
{
    if (g_novr < 64) { g_ovr[g_novr].va = va; g_ovr[g_novr].fn = fn; g_ovr[g_novr].name = name; g_novr++; }
}

static void ht_build(void)
{
    g_ht = calloc(HT_SIZE, sizeof *g_ht);
    for (int m = 0; m < w64_nmodspecs; m++) {
        const recomp_entry_t *t = w64_modspecs[m].disp;
        for (uint32_t i = 0; i < *w64_modspecs[m].ndisp; i++) {
            uint32_t h = ht_hash(t[i].va);
            while (g_ht[h].va) h = (h + 1) & (HT_SIZE - 1);
            g_ht[h].va = t[i].va;
            g_ht[h].fn = t[i].fn;
        }
    }
    int off = getenv("W64_NO_OVERRIDES") != NULL;
    for (int k = 0; k < g_novr && !off; k++) {
        uint32_t h = ht_hash(g_ovr[k].va);
        while (g_ht[h].va && g_ht[h].va != g_ovr[k].va) h = (h + 1) & (HT_SIZE - 1);
        g_ht[h].va = g_ovr[k].va;
        g_ht[h].fn = g_ovr[k].fn;
        w64_log("[ovr] %#llx -> host %s", (unsigned long long)g_ovr[k].va, g_ovr[k].name);
    }
}

static void (*ht_lookup(uint64_t va))(CPU *)
{
    uint32_t h = ht_hash(va);
    while (g_ht[h].va) {
        if (g_ht[h].va == va) return g_ht[h].fn;
        h = (h + 1) & (HT_SIZE - 1);
    }
    return NULL;
}

/* W64_GLSTAT=1: calls per import/host function, reported per frame from SDL_GL_SwapWindow */
static uint32_t *g_slot_calls;
static int g_slot_stat = -1;
void w64_slotstat_report(uint64_t frames)
{
    if (!g_slot_calls || !frames) return;
    int top[16] = { 0 }; uint32_t topn[16] = { 0 };
    for (int i = 0; i < (int)W64_SENT_SLOTS; i++) {
        uint32_t n = g_slot_calls[i];
        if (!n) continue;
        for (int k = 0; k < 16; k++)
            if (n > topn[k]) {
                memmove(&top[k + 1], &top[k], (15 - k) * sizeof top[0]); memmove(&topn[k + 1], &topn[k], (15 - k) * sizeof topn[0]);
                top[k] = i; topn[k] = n; break;
            }
    }
    char buf[1024]; size_t o = 0;
    for (int k = 0; k < 16 && topn[k]; k++)
        o += (size_t)snprintf(buf + o, sizeof buf - o, " %s=%.1f", g_slots[top[k]].name ? g_slots[top[k]].name : "?", (double)topn[k] / (double)frames);
    w64_log("[glstat] calls/frame:%s", buf);
    memset(g_slot_calls, 0, W64_SENT_SLOTS * sizeof *g_slot_calls);
}

/* ---- cooperative SuspendThread (the IL2CPP Boehm GC stops the world with it) ----
 * Lifted code keeps registers in host locals between calls, so another thread's guest state is
 * only exact at a call into the runtime. A suspended thread therefore stops at its next import
 * call (before or after it); a thread that is inside an import already counts as stopped. */
static pthread_mutex_t g_susp_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_susp_cv = PTHREAD_COND_INITIALIZER;
static void w64_park(void)
{
    pthread_mutex_lock(&g_susp_mu);
    core_tls.reg->parked = 1;
    pthread_cond_broadcast(&g_susp_cv);
    while (core_tls.reg->suspend) pthread_cond_wait(&g_susp_cv, &g_susp_mu);
    core_tls.reg->parked = 0;
    pthread_mutex_unlock(&g_susp_mu);
}
static treg_t *treg_of(uint64_t tid)
{
    for (int i = 0; i < g_nthreads; i++) if (g_threads[i].c && g_threads[i].tid == tid) return &g_threads[i];
    return NULL;
}
extern void hp_stutter_add_susp(uint64_t us) __attribute__((weak));
int w64_thread_suspend(uint64_t tid)            /* previous suspend count, -1 if unknown */
{
    treg_t *t = treg_of(tid);
    if (!t) return -1;
    if (t == core_tls.reg) { w64_log("[thread] SuspendThread on itself ignored"); return 0; }
    pthread_mutex_lock(&g_susp_mu);
    int prev = t->suspend++;
    uint64_t t0 = w64_now_ns(), warned = 0;
    while (!t->parked && t->slot < 0 && t->c) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 2000000;
        if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&g_susp_cv, &g_susp_mu, &ts);
        if (!warned && w64_now_ns() - t0 > 2000000000ull) {
            warned = 1;
            w64_log("[thread] SuspendThread(%#llx): still running guest code at %#llx after 2 s",
                    (unsigned long long)tid, (unsigned long long)t->c->rip);
        }
    }
    if (hp_stutter_add_susp) hp_stutter_add_susp((w64_now_ns() - t0) / 1000ull);
    pthread_mutex_unlock(&g_susp_mu);
    return prev;
}
int w64_thread_resume(uint64_t tid)
{
    treg_t *t = treg_of(tid);
    if (!t) return -1;
    pthread_mutex_lock(&g_susp_mu);
    int prev = t->suspend;
    if (t->suspend > 0) t->suspend--;
    pthread_cond_broadcast(&g_susp_cv);
    pthread_mutex_unlock(&g_susp_mu);
    return prev;
}
CPU *w64_thread_cpu(uint64_t tid) { treg_t *t = treg_of(tid); return t ? t->c : NULL; }

void dispatch(CPU *c, uint64_t target)
{
    uint64_t k = target - HLE_BASE;
    if (k < (uint64_t)W64_SENT_SLOTS * HLE_STRIDE) {
        uint64_t i = k / HLE_STRIDE;
        slot_t *s = &g_slots[i];
        if (g_slot_stat) {
            if (g_slot_stat < 0) { g_slot_stat = getenv("W64_GLSTAT") != NULL; if (g_slot_stat) g_slot_calls = calloc(W64_SENT_SLOTS, sizeof *g_slot_calls); }
            if (g_slot_calls) __atomic_fetch_add(&g_slot_calls[i], 1, __ATOMIC_RELAXED);
        }
        W64_LOG_IF(w64_trace, "[imp] %s", s->name);   /* wave7 item 5: args unevaluated when off */
        core_tls.cur_slot = i;
        if (!s->fn) { unimpl_import(c); return; }
        if (core_tls.reg) {
            int64_t sv = core_tls.reg->slot;
            if (core_tls.reg->suspend) w64_park();
            core_tls.reg->slot = (int64_t)i; s->fn(c); core_tls.reg->slot = sv;
            if (core_tls.reg->suspend) w64_park();
        } else s->fn(c);
        return;
    }
    /* Fast path for native COM methods (DXVK D3D11/DXGI): host code never overlaps
     * guest PE VAs, so check before probing the 16 MB guest function hash table. */
    if (w64_native_code(target)) {
        static uint32_t ncslot = (uint32_t)-1;
        if (ncslot == (uint32_t)-1) ncslot = w64_import_slot("native", "COM method");
        core_tls.cur_slot = ncslot;
        if (core_tls.reg) {
            int64_t sv = core_tls.reg->slot;
            if (core_tls.reg->suspend) w64_park();
            core_tls.reg->slot = (int64_t)ncslot; w64_native_call(c, target); core_tls.reg->slot = sv;
            if (core_tls.reg->suspend) w64_park();
        } else w64_native_call(c, target);
        return;
    }
    void (*fn)(CPU *) = ht_lookup(target);
    if (fn) { fn(c); return; }
    /* An import/dynapi thunk (`jmp [rip+disp]`) that is only ever used through
     * its address never made it into the catalog: follow the pointer. */
    w64_module_t *tm = w64_module_by_va(target);
    if (tm && target + 7 < tm->base + tm->size) {
        const uint8_t *b = (const uint8_t *)(uintptr_t)target;
        int rex = b[0] == 0x48;
        if (b[rex] == 0xFF && b[rex + 1] == 0x25) {
            int32_t disp;
            memcpy(&disp, b + rex + 2, 4);
            uint64_t slot = target + (uint64_t)(rex + 6) + (uint64_t)(int64_t)disp;
            dispatch(c, rd64(slot));
            return;
        }
    }
#ifdef W64_LAZY_JIT
    extern int w64_jit_dispatch(CPU *c, uint64_t target);
    if (tm && w64_jit_dispatch(c, target)) return;
#endif
    if (target == 0) w64_fatal(c, "call to NULL");
    w64_fatal(c, "dispatch to unknown guest address %#llx", (unsigned long long)target);
}

void dispatch_jmp(CPU *c, uint64_t target) { dispatch(c, target); }

/* eh64.c bookkeeping: the shadow call-stack depth is not tracked here. */
int  es3_cs_depth_get(void) { return 0; }
void es3_cs_depth_set(int d) { (void)d; }

/* ------------------------------------------------------------------ handles */
/* Lock-contention reduction (HP_LOCK_HANDLE_FAST=0 restores the linear
 * scan exactly): w64_handle_new used to scan g_handles from slot 16
 * under g_h_mu on every allocation (files, events, threads, ... from
 * main and worker threads alike), so hold time grew with the number
 * of live handles. A free-list stack makes allocation O(1) under the
 * same mutex; close pushes the slot back only if it was actually
 * allocated, so a double close cannot hand the same slot out twice.
 * Slot reuse semantics are unchanged in kind (the old scan also reused
 * freed slots immediately, lowest first; the stack reuses most
 * recently freed first). g_h_scan_max records the worst scan length
 * seen (1 in fast mode) for the [sys] lock telemetry, so an A/B with
 * the kill-switch shows the old hold-time proxy directly. */
typedef struct { int type; void *obj; } hent_t;
#define HMAX 65536
static hent_t g_handles[HMAX];
static pthread_mutex_t g_h_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_h_free[HMAX];
static int g_h_nfree, g_h_free_init;
static uint64_t g_h_ops, g_h_scan_max;

static int lock_handle_fast(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("HP_LOCK_HANDLE_FAST"); on = (!e || atoi(e) != 0) ? 1 : 0; }
    return on;
}

uint64_t w64_handle_new(int type, void *obj)
{
    __atomic_fetch_add(&g_h_ops, 1, __ATOMIC_RELAXED);
    pthread_mutex_lock(&g_h_mu);
    if (lock_handle_fast()) {
        if (!g_h_free_init) {
            for (int i = HMAX - 1; i >= 16; i--) g_h_free[g_h_nfree++] = i;
            g_h_free_init = 1;
        }
        if (g_h_nfree > 0) {
            int i = g_h_free[--g_h_nfree];
            g_handles[i].type = type; g_handles[i].obj = obj;
            pthread_mutex_unlock(&g_h_mu);
            if (__atomic_load_n(&g_h_scan_max, __ATOMIC_RELAXED) < 1)
                __atomic_store_n(&g_h_scan_max, 1, __ATOMIC_RELAXED);
            return (uint64_t)i * 4;
        }
        pthread_mutex_unlock(&g_h_mu);
        return 0;
    }
    for (int i = 16; i < HMAX; i++)
        if (g_handles[i].type == H_FREE) {
            g_handles[i].type = type; g_handles[i].obj = obj;
            uint64_t scan = (uint64_t)(i - 15);
            uint64_t cur = __atomic_load_n(&g_h_scan_max, __ATOMIC_RELAXED);
            while (scan > cur &&
                   !__atomic_compare_exchange_n(&g_h_scan_max, &cur, scan, 0,
                                                __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
            pthread_mutex_unlock(&g_h_mu);
            return (uint64_t)i * 4;
        }
    pthread_mutex_unlock(&g_h_mu);
    return 0;
}

static int h_index(uint64_t h) { return (h & 3) || h / 4 >= HMAX ? -1 : (int)(h / 4); }

void *w64_handle_get(uint64_t h, int type)
{
    int i = h_index(h);
    if (i < 0 || g_handles[i].type == H_FREE) return NULL;
    if (type && g_handles[i].type != type) return NULL;
    return g_handles[i].obj;
}

int w64_handle_type(uint64_t h) { int i = h_index(h); return i < 0 ? H_FREE : g_handles[i].type; }

void w64_handle_close(uint64_t h)
{
    int i = h_index(h);
    if (i < 0) return;
    pthread_mutex_lock(&g_h_mu);
    if (g_handles[i].type != H_FREE) {
        g_handles[i].type = H_FREE; g_handles[i].obj = NULL;
        if (lock_handle_fast() && g_h_free_init && i >= 16 && g_h_nfree < HMAX)
            g_h_free[g_h_nfree++] = i;
    }
    pthread_mutex_unlock(&g_h_mu);
}

/* [lock] telemetry for the [sys] line: log lines/bytes, handle
 * allocations, worst handle scan under g_h_mu. */
void w64_lock_stats(uint64_t out[4])
{
    out[0] = __atomic_load_n(&g_lock_log_lines, __ATOMIC_RELAXED);
    out[1] = __atomic_load_n(&g_lock_log_bytes, __ATOMIC_RELAXED);
    out[2] = __atomic_load_n(&g_h_ops, __ATOMIC_RELAXED);
    out[3] = __atomic_load_n(&g_h_scan_max, __ATOMIC_RELAXED);
}

/* ------------------------------------------------------------------ TEB / TLS */
static uint8_t *g_peb;
static atomic_uint g_next_tid = 0x1000;
__thread uint64_t w64_preset_tid;
uint64_t w64_alloc_tid(void) { return atomic_fetch_add(&g_next_tid, 4); }

void w64_set_last_error(uint32_t e) { if (w64_teb) memcpy(w64_teb + TEB_LAST_ERROR, &e, 4); }
uint32_t w64_get_last_error(void) { uint32_t e = 0; if (w64_teb) memcpy(&e, w64_teb + TEB_LAST_ERROR, 4); return e; }


/* Guest stack + TEB + implicit TLS block for the calling host thread. */
void w64_thread_attach(CPU *c)
{
    size_t stack_sz = 16u << 20;
    uint8_t *stk = mmap(NULL, stack_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (stk == MAP_FAILED) w64_fatal(NULL, "guest stack mmap failed");
    uint8_t *teb = calloc(1, TEB_SIZE);
    uint64_t hi = (uint64_t)(uintptr_t)(stk + stack_sz), lo = (uint64_t)(uintptr_t)stk;
    memcpy(teb + TEB_STACK_BASE, &hi, 8);
    memcpy(teb + TEB_STACK_LIMIT, &lo, 8);
    uint64_t self = (uint64_t)(uintptr_t)teb, peb = (uint64_t)(uintptr_t)g_peb;
    memcpy(teb + TEB_SELF, &self, 8);
    memcpy(teb + TEB_PEB, &peb, 8);
    uint64_t pid = 0x100, tid = w64_preset_tid ? w64_preset_tid : atomic_fetch_add(&g_next_tid, 4);
    memcpy(teb + TEB_PID, &pid, 8);
    memcpy(teb + TEB_TID, &tid, 8);
    { uint64_t ap = w64_tls_array_new(); memcpy(teb + TEB_TLS_PTR, &ap, 8); }
    w64_teb = teb;
    memset(c, 0, sizeof *c);
    c->rsp = hi - 0x100;
    c->mxcsr = 0x1F80;
    core_tls.cpu = c;
    pthread_mutex_lock(&g_slot_mu);
    core_tls.reg = NULL;
    for (int i = 0; i < g_nthreads && !core_tls.reg; i++) if (!g_threads[i].c) core_tls.reg = &g_threads[i];   /* entry of an exited thread */
    if (!core_tls.reg && g_nthreads < 256) core_tls.reg = &g_threads[g_nthreads++];
    if (core_tls.reg) {
        core_tls.reg->c = c; core_tls.reg->teb = teb; core_tls.reg->slot = -1; core_tls.reg->tid = tid;
        core_tls.reg->gs_signaled = 0; core_tls.reg->gs_skipped_idle = 0;
        core_tls.reg->gs_idle_import = NULL; /* recycled entry: fresh counts */
        core_tls.reg->host_thread = pthread_self();
        core_tls.reg->host_tid = (long)syscall(SYS_gettid);
        core_tls.reg->is_main = atomic_exchange_explicit(&g_next_attach_is_main, 0, memory_order_relaxed);
        if (core_tls.reg->is_main)
            atomic_store_explicit(&g_main_host_tid, core_tls.reg->host_tid, memory_order_relaxed);
    }
    g_live_threads++;
    pthread_mutex_unlock(&g_slot_mu);
    /* Guest sampler (opt-in HP_GUEST_SAMPLE=1): unblock SIGUSR1
     * on this guest thread. 1.0.25 proved pthread_kill alone is
     * not delivery -- the inherited Java/ART mask had SIGUSR1
     * blocked, so sent=1.4M and samples=0. No-op unless the
     * sampler handler is installed. Only threads that attach to
     * run guest code run this (guest threads, plus host callback
     * threads such as the XAudio2 mixer / thread-pool workers,
     * which are registered and signalled the same way); pure
     * host threads (DXVK render, SDL, sampler) never attach and
     * are never touched. There is no API to change another
     * thread's mask, so attach (self) is the only correct
     * place. */
    hp_guest_sample_unblock_self();
}

CPU *w64_cpu(void)
{
    if (!core_tls.cpu) {
        CPU *c = calloc(1, sizeof(CPU));
        w64_thread_attach(c);
        w64_modules_thread_attach(c);       /* TLS callbacks + DllMain(DLL_THREAD_ATTACH) */
    }
    return core_tls.cpu;
}

/* Undo w64_thread_attach when a guest thread ends (CreateThread / thread pool work): guest stack,
 * TEB (+ TLS expansion slots), implicit TLS block and the CPU struct. The game starts short-lived
 * threads all the time; keeping them would grow memory for as long as the game runs. */
void w64_thread_detach(void)
{
    CPU *c = core_tls.cpu;
    uint8_t *teb = w64_teb;
    if (!c || !teb) return;
    pthread_mutex_lock(&g_slot_mu);
    if (core_tls.reg) { core_tls.reg->c = NULL; core_tls.reg->teb = NULL; core_tls.reg->slot = -1; core_tls.reg->tid = 0; core_tls.reg->host_tid = 0; core_tls.reg->is_main = 0; }
    g_live_threads--;
    pthread_mutex_unlock(&g_slot_mu);
    core_tls.reg = NULL;
    uint64_t hi, lo, tlsp, ex;
    memcpy(&hi, teb + TEB_STACK_BASE, 8);
    memcpy(&lo, teb + TEB_STACK_LIMIT, 8);
    memcpy(&tlsp, teb + TEB_TLS_PTR, 8);
    memcpy(&ex, teb + TEB_TLS_EXP, 8);
    w64_tls_array_free(tlsp);
    if (ex) free((void *)(uintptr_t)ex);
    w64_teb = NULL;
    core_tls.cpu = NULL;
    munmap((void *)(uintptr_t)lo, (size_t)(hi - lo));
    free(teb);
    free(c);
}

uint64_t w64_thread_id(void) { return w64_teb ? rd64((uint64_t)(uintptr_t)w64_teb + TEB_TID) : 0; }

/* ------------------------------------------------------------------ host -> guest */
#define W64_RET_MAGIC 0x00000000E5E2FFF0ull

uint64_t w64_callv(CPU *c, uint64_t fn, int n, const uint64_t *args, unsigned float_mask)
{
    uint64_t save_rsp = c->rsp, save_rip = c->rip;
    uint64_t sp = (c->rsp - 0x40) & ~15ull;
    int nst = n > 4 ? n - 4 : 0;
    sp -= (uint64_t)(0x20 + 8 * nst);
    sp &= ~15ull;
    for (int k = 0; k < nst; k++) wr64(sp + 0x20 + 8 * (uint64_t)k, args[4 + k]);
    uint64_t *r[4] = { &c->rcx, &c->rdx, &c->r8, &c->r9 };
    for (int k = 0; k < n && k < 4; k++) {
        *r[k] = args[k];
        if (float_mask & (1u << k)) { c->xmm[k].u64[0] = args[k]; c->xmm[k].u64[1] = 0; }
    }
    c->rsp = sp;
    push64(c, W64_RET_MAGIC);
    dispatch(c, fn);
    if (c->rsp != sp)
        w64_log("[call] %#llx returned with rsp off by %lld", (unsigned long long)fn, (long long)(c->rsp - sp));
    c->rsp = save_rsp;
    c->rip = save_rip;
    return c->rax;
}

uint64_t w64_call(CPU *c, uint64_t fn, int n, ...)
{
    uint64_t a[16] = { 0 };
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n && i < 16; i++) a[i] = va_arg(ap, uint64_t);
    va_end(ap);
    return w64_callv(c, fn, n, a, 0);
}

/* ------------------------------------------------------------------ loader */
static uint32_t u32at(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t u16at(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint64_t u64at(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

int w64_load(const char *gamedir)
{
    /* Reserve the sentinel range so no host allocation can land there. */
    void *sres = mmap((void *)(uintptr_t)(HLE_BASE & ~0xFFFFull), (size_t)W64_SENT_SLOTS * HLE_STRIDE + 0x10000,
                      PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (sres == MAP_FAILED) w64_log("warning: could not reserve the sentinel range (%s)", strerror(errno));
    { void w64_fonts_init(void); w64_fonts_init(); }
    { char td[1200]; snprintf(td, sizeof td, "%s/C", w64_userdir); mkdir(td, 0777); snprintf(td, sizeof td, "%s/C/Temp", w64_userdir); mkdir(td, 0777); }
    { void w64_memreport_start(void); w64_memreport_start(); }
    if (w64_modules_init(gamedir)) return -1;
    w64_module_t *exe = &g_mods[0];
    uint64_t base = exe->base;
    w64_image_base = base;
    w64_image_size = exe->size;
    w64_entry = exe->entry;
    es3_eh_image_base = base;
    g_image_delta = 0;

    /* PEB: the fields the static CRT and common library code read directly */
    g_peb = calloc(1, 0x1000);
    memcpy(g_peb + 0x10, &base, 8);          /* ImageBaseAddress */
    {
        uint8_t *pp = calloc(1, 0x800);      /* RTL_USER_PROCESS_PARAMETERS */
        uint32_t ml = 0x800;
        memcpy(pp, &ml, 4); memcpy(pp + 4, &ml, 4);
        static uint16_t img[] = u"C:\\Game\\re2.exe", cmd[] = u"\"C:\\Game\\re2.exe\"", cwd[] = u"C:\\Game\\";
        uint16_t l;
        uint64_t q;
        l = (uint16_t)(sizeof img - 2); memcpy(pp + 0x60, &l, 2); l += 2; memcpy(pp + 0x62, &l, 2); q = (uint64_t)(uintptr_t)img; memcpy(pp + 0x68, &q, 8);
        l = (uint16_t)(sizeof cmd - 2); memcpy(pp + 0x70, &l, 2); l += 2; memcpy(pp + 0x72, &l, 2); q = (uint64_t)(uintptr_t)cmd; memcpy(pp + 0x78, &q, 8);
        l = (uint16_t)(sizeof cwd - 2); memcpy(pp + 0x38, &l, 2); l += 2; memcpy(pp + 0x3A, &l, 2); q = (uint64_t)(uintptr_t)cwd; memcpy(pp + 0x40, &q, 8);
        q = (uint64_t)(uintptr_t)pp; memcpy(g_peb + 0x20, &q, 8);
        uint8_t *ldr = calloc(1, 0x100);     /* PEB_LDR_DATA with empty module lists */
        uint32_t len = 0x58, init = 1;
        memcpy(ldr, &len, 4); memcpy(ldr + 4, &init, 4);
        for (int k = 0; k < 3; k++) { q = (uint64_t)(uintptr_t)(ldr + 0x10 + 16 * k); memcpy(ldr + 0x10 + 16 * k, &q, 8); memcpy(ldr + 0x18 + 16 * k, &q, 8); }
        q = (uint64_t)(uintptr_t)ldr; memcpy(g_peb + 0x18, &q, 8);
        q = 0x150000ull; memcpy(g_peb + 0x30, &q, 8);   /* ProcessHeap */
        uint32_t v;
        v = 10; memcpy(g_peb + 0x118, &v, 4);           /* OSMajorVersion */
        v = 0; memcpy(g_peb + 0x11C, &v, 4);
        uint16_t b = 19045; memcpy(g_peb + 0x120, &b, 2);
        v = 2; memcpy(g_peb + 0x124, &v, 4);            /* OSPlatformId */
        extern int w64_reported_cpus(void);
        v = (uint32_t)w64_reported_cpus();
        memcpy(g_peb + 0xB8, &v, 4);             /* NumberOfProcessors */
    }
    ht_build();
#ifdef W64_LAZY_JIT
    { extern int w64_jit_setup(const char *userdir); if (w64_jit_setup(w64_userdir)) return -1; }
#endif
    return 0;
}

static void *watchdog(void *arg)
{
    int secs = (int)(intptr_t)arg;
    for (;;) {
        sleep((unsigned)secs);
        { void w64_live_dump(void); if (getenv("W64_ALLOCLOG")) w64_live_dump(); }
        pthread_mutex_lock(&g_slot_mu);
        w64_log("[watch] ---- %d threads ----", g_live_threads);
        for (int i = 0; i < g_nthreads; i++) {
            treg_t *t = &g_threads[i];
            CPU *c = t->c;
            if (!c) continue;
            char buf[512];
            size_t o = 0;
            uint64_t base = rd64((uint64_t)(uintptr_t)t->teb + TEB_STACK_BASE);
            int n = 0;
            for (uint64_t p = c->rsp; p + 8 <= base && n < 8 && p < c->rsp + 0x4000; p += 8) {
                uint64_t v = rd64(p);
                if (w64_module_by_va(v) && v > w64_module_by_va(v)->base + 0x1000) {
                    o += (size_t)snprintf(buf + o, sizeof buf - o, " %llx", (unsigned long long)v); n++;
                }
            }
            buf[o] = 0;
            w64_log("[watch] tid %#llx rip %#llx in %s |%s", (unsigned long long)t->tid, (unsigned long long)c->rip,
                    t->slot >= 0 ? (g_slots[t->slot].name ? g_slots[t->slot].name : "?") : "-", buf);
        }
        pthread_mutex_unlock(&g_slot_mu);
    }
    return NULL;
}

/* ---- sampling profiler (W64_PROF=1): guest rip of every thread at ~1 kHz ---- */
static uint64_t func_of(uint64_t rip)
{
    for (int m = 0; m < w64_nmodspecs; m++) {
        const recomp_entry_t *t = w64_modspecs[m].disp;
        int n = (int)*w64_modspecs[m].ndisp;
        if (!n || rip < t[0].va || rip > t[n - 1].va + 0x100000) continue;
        int lo = 0, hi = n - 1, best = -1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            if (t[mid].va <= rip) { best = mid; lo = mid + 1; } else hi = mid - 1;
        }
        if (best >= 0) return t[best].va;
    }
    return 0;
}
#define PROF_N 8192
typedef struct { uint64_t va; uint64_t n; } prof_ent_t;
static prof_ent_t g_prof[PROF_N], g_prof_main[PROF_N];
volatile int g_w64_prof_enabled = 0;
uint64_t g_w64_com_calls = 0;

static void prof_add_tab(prof_ent_t *tab, uint64_t f)
{
    uint32_t h = (uint32_t)((f * 0x9E3779B97F4A7C15ull) >> 51) & (PROF_N - 1);
    for (int k = 0; k < PROF_N; k++, h = (h + 1) & (PROF_N - 1)) {
        if (tab[h].va == f) { tab[h].n++; return; }
        if (!tab[h].va) { tab[h].va = f; tab[h].n = 1; return; }
    }
}
static void prof_add(uint64_t f) { prof_add_tab(g_prof, f); }

static int is_idle_import(const char *nm)
{
    if (!nm) return 0;
    return !strcmp(nm, "WaitForSingleObject") || !strcmp(nm, "WaitForSingleObjectEx")
        || !strcmp(nm, "WaitForMultipleObjects") || !strcmp(nm, "WaitForMultipleObjectsEx")
        || !strcmp(nm, "Sleep") || !strcmp(nm, "SleepEx")
        || !strcmp(nm, "SleepConditionVariableCS") || !strcmp(nm, "SleepConditionVariableSRW")
        || !strcmp(nm, "SwitchToThread") || !strcmp(nm, "MsgWaitForMultipleObjectsEx")
        || !strcmp(nm, "GetMessageW") || !strcmp(nm, "GetMessageA");
}

/* Guest sampler (hp_guest_sample.c): signal every registered guest
 * thread except those parked in a known idle import (waking a
 * waiter buys no data and risks EINTR in its wait). Kills happen
 * under g_slot_mu so a pthread_t cannot exit and be reused between
 * the registry read and pthread_kill; the handler never takes this
 * mutex. Returns signals sent. */
int w64_guest_sample_signal_all(int sig, int *skipped_idle_out)
{
    int sent = 0, skipped = 0;
    /* 29e: the guest main thread parks in GetMessageW most of the
     * session and the idle-import filter then never signals it
     * (main_samples=0 in 49/50 windows). Probe it once every 64
     * calls (1/64 of the periods, ~125 signals per window) so its
     * samples exist: if it is really parked they land in libc
     * wait, if it is running they show up as guest work. All
     * other idle threads stay skipped as before. */
    static _Atomic uint64_t probe_seq;
    int probe_main = ((atomic_fetch_add_explicit(&probe_seq, 1,
                                                 memory_order_relaxed) + 1) &
                      63u) == 0;
    pthread_mutex_lock(&g_slot_mu);
    for (int i = 0; i < g_nthreads && i < 256; i++) {
        treg_t *t = &g_threads[i];
        if (!t->c || !t->host_tid) continue;
        int64_t sl = t->slot;
        if (sl >= 0 && sl < (int64_t)W64_SENT_SLOTS &&
            is_idle_import(g_slots[sl].name) &&
            !(probe_main && t->is_main)) {
            skipped++;
            t->gs_skipped_idle++;
            t->gs_idle_import = g_slots[sl].name;
            continue;
        }
        if (pthread_kill(t->host_thread, sig) == 0) {
            sent++;
            t->gs_signaled++;
        }
    }
    pthread_mutex_unlock(&g_slot_mu);
    if (skipped_idle_out) *skipped_idle_out = skipped;
    return sent;
}

/* Guest sampler v2: copy host tids of registered guest threads so
 * the sampler thread can read per-thread CPU time from
 * /proc/self/task/<tid>/stat once per window (separating real CPU
 * from wall-clock waiting). Same registry/set as signal_all;
 * called only from the sampler thread, never the handler. */
int w64_guest_sample_tids(long *out, int cap)
{
    int n = 0;
    if (!out || cap <= 0) return 0;
    pthread_mutex_lock(&g_slot_mu);
    for (int i = 0; i < g_nthreads && i < 256 && n < cap; i++) {
        treg_t *t = &g_threads[i];
        if (!t->c || !t->host_tid) continue;
        out[n++] = t->host_tid;
    }
    pthread_mutex_unlock(&g_slot_mu);
    return n;
}

/* Guest sampler: per-thread signaled/skipped_idle snapshot for
 * the window dump, resetting the counters for the next window.
 * Same mutex as signal_all, so no increment is lost or double
 * counted. Threads that exited mid-window are absent (their
 * counts go with them). Sampler thread only. */
int w64_guest_sample_thread_stats(hp_gs_thread_stat_t *out, int cap)
{
    int n = 0;
    if (!out || cap <= 0) return 0;
    pthread_mutex_lock(&g_slot_mu);
    for (int i = 0; i < g_nthreads && i < 256 && n < cap; i++) {
        treg_t *t = &g_threads[i];
        if (!t->c || !t->host_tid) continue;
        out[n].tid = t->host_tid;
        out[n].signaled = t->gs_signaled;
        out[n].skipped_idle = t->gs_skipped_idle;
        out[n].idle_import = t->gs_idle_import;
        out[n].is_main = t->is_main;
        n++;
        t->gs_signaled = 0;
        t->gs_skipped_idle = 0;
        /* gs_idle_import kept: "last idle import seen" stays
         * readable in windows where the thread is signalled. */
    }
    pthread_mutex_unlock(&g_slot_mu);
    return n;
}

static long read_sysfs_long(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    long v = -1;
    if (fscanf(f, "%ld", &v) != 1) v = -1;
    fclose(f);
    return v;
}

static void log_sys_snapshot(uint64_t *jit_out, uint64_t *com_out)
{
    long rss_kb = 0, swap_kb = 0, thr_cnt = 0;
    FILE *f = fopen("/proc/self/status", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            if (!strncmp(line, "VmRSS:", 6)) sscanf(line + 6, "%ld", &rss_kb);
            else if (!strncmp(line, "VmSwap:", 7)) sscanf(line + 7, "%ld", &swap_kb);
            else if (!strncmp(line, "Threads:", 8)) sscanf(line + 8, "%ld", &thr_cnt);
        }
        fclose(f);
    }
    uint64_t com_n = __atomic_exchange_n(&g_w64_com_calls, 0, __ATOMIC_RELAXED);
    uint64_t jit_comp = 0, jit_cached = 0;
#ifdef W64_LAZY_JIT
    extern void w64_jit_stats(uint64_t *compiled_out, uint64_t *cached_out);
    w64_jit_stats(&jit_comp, &jit_cached);
#endif
    uint64_t l1_hits = 0, l1_miss = 0, l1_slow = 0;
    uint64_t l1fb_calls = 0, l1fb_ns = 0;
    uint64_t l1p[6] = { 0 };
    uint64_t deep[9] = { 0 };
    uint64_t pause_sites = 0, pause_skipped = 0;
    uint64_t tso_align_br = 0, tso_rmw_merged = 0;
#ifdef W64_LAZY_JIT
    extern void w64_jit_lookup_stats(uint64_t *hits_out, uint64_t *miss_out, uint64_t *slow_out);
    w64_jit_lookup_stats(&l1_hits, &l1_miss, &l1_slow);
    /* 10119: of the l1_slow probes, how many fell into the global fallback
     * Mutex and how much thread-time they spent there (weak: older libs). */
    extern void w64_jit_slow_fallback_stats(uint64_t *calls_out, uint64_t *ns_out) __attribute__((weak));
    if (w64_jit_slow_fallback_stats)
        w64_jit_slow_fallback_stats(&l1fb_calls, &l1fb_ns);
    /* 10119 (HP_JIT_L1_PROBE=1, diagnostic only): classification of the
     * L1 misses seen with the probe on [n, conf, empty, vic, vic16, gen].
     * All zero unless the probe ran, and then nothing is appended. */
    extern void w64_jit_l1_probe_stats(uint64_t out[6]) __attribute__((weak));
    if (w64_jit_l1_probe_stats)
        w64_jit_l1_probe_stats(l1p);
    /* jit-deep: [0]link_hits [1]link_miss [2]link_pub [3]tail_hops
     * [4]flag_writes [5]flag_dead [6]compiles [7]compile_us [8]direct_calls */
    extern void w64_jit_deep_stats(uint64_t out[9]);
    w64_jit_deep_stats(deep);
    extern void w64_jit_pause_stats(uint64_t *sites_out, uint64_t *skipped_out) __attribute__((weak));
    if (w64_jit_pause_stats)
        w64_jit_pause_stats(&pause_sites, &pause_skipped);
    extern void w64_jit_tso_align_stats(uint64_t *align_br_out, uint64_t *rmw_merged_out) __attribute__((weak));
    if (w64_jit_tso_align_stats)
        w64_jit_tso_align_stats(&tso_align_br, &tso_rmw_merged);
#endif
    if (jit_out) *jit_out = jit_comp;
    if (com_out) *com_out = com_n;
    long c0 = read_sysfs_long("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq");
    long c2 = read_sysfs_long("/sys/devices/system/cpu/cpu2/cpufreq/scaling_cur_freq");
    long c7 = read_sysfs_long("/sys/devices/system/cpu/cpu7/cpufreq/scaling_cur_freq");
    long tz = read_sysfs_long("/sys/class/thermal/thermal_zone0/temp");
    /* Spin contention (k32_sync.c): acquired-in-spin / fell-to-futex per
     * lock family, cumulative. A high futex share means spins are not
     * covering the hold time; a high spin share at high temp means the
     * opposite. Read next to cpu_mhz/temp below. */
    extern void w64_spin_stats(uint64_t out[6]);
    uint64_t spin_st[6] = { 0 };
    w64_spin_stats(spin_st);
    char extra[800] = "";
    size_t pos = 0;
    pos += (size_t)snprintf(extra + pos, sizeof extra - pos,
                            " | jitdeep link=%llu/%llu pub=%llu tail=%llu direct=%llu flags_dead=%llu/%llu (%.1f%%) pause=%llu/%llu tso_rmw=%llu/%llu compile_avg_us=%llu",
                            (unsigned long long)deep[0], (unsigned long long)deep[1],
                            (unsigned long long)deep[2], (unsigned long long)deep[3],
                            (unsigned long long)deep[8],
                            (unsigned long long)deep[5], (unsigned long long)deep[4],
                            deep[4] ? 100.0 * (double)deep[5] / (double)deep[4] : 0.0,
                            (unsigned long long)pause_skipped, (unsigned long long)pause_sites,
                            (unsigned long long)tso_rmw_merged, (unsigned long long)tso_align_br,
                            (unsigned long long)(deep[6] ? deep[7] / deep[6] : 0));
    if (pos >= sizeof extra) pos = sizeof extra - 1;
    pos += (size_t)snprintf(extra + pos, sizeof extra - pos,
                            " | spin cs=%llu/%llu srw=%llu/%llu ev=%llu/%llu",
                            (unsigned long long)spin_st[0], (unsigned long long)spin_st[1],
                            (unsigned long long)spin_st[2], (unsigned long long)spin_st[3],
                            (unsigned long long)spin_st[4], (unsigned long long)spin_st[5]);
    if (pos >= sizeof extra) pos = sizeof extra - 1;
    {
        uint64_t lock_st[4] = { 0 };
        w64_lock_stats(lock_st);
        pos += (size_t)snprintf(extra + pos, sizeof extra - pos,
                                " | lock log=%llu/%lluKB hnew=%llu hscan_max=%llu",
                                (unsigned long long)lock_st[0],
                                (unsigned long long)(lock_st[1] >> 10),
                                (unsigned long long)lock_st[2],
                                (unsigned long long)lock_st[3]);
    }
    if (pos >= sizeof extra) pos = sizeof extra - 1;
    if (c0 > 0 || c2 > 0 || c7 > 0)
        pos += (size_t)snprintf(extra + pos, sizeof extra - pos, " | cpu_mhz=%ld/%ld/%ld",
                                c0 > 0 ? c0 / 1000 : -1, c2 > 0 ? c2 / 1000 : -1, c7 > 0 ? c7 / 1000 : -1);
    if (pos >= sizeof extra) pos = sizeof extra - 1;
    if (tz > 0)
        pos += (size_t)snprintf(extra + pos, sizeof extra - pos, " | temp=%.1fC", tz > 1000 ? tz / 1000.0 : (double)tz);
    if (pos >= sizeof extra) pos = sizeof extra - 1;
    /* Current affinity of the calling (profiler) thread, sampled every
     * [sys] dump, plus the cluster frequency caps: tells whether the
     * top-app cpuset stays big-only (0xc0, log 10114) for the whole
     * session or changes under heat, and whether the thermal throttle
     * acts on the frequency cap instead of the mask (lulu review). */
    {
        cpu_set_t cur;
        uint64_t cm = 0;
        if (sched_getaffinity(0, sizeof cur, &cur) == 0) {
            for (int c = 0; c < 64; c++)
                if (CPU_ISSET(c, &cur)) cm |= 1ull << c;
        }
        long f0max = read_sysfs_long("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq");
        long f7max = read_sysfs_long("/sys/devices/system/cpu/cpu7/cpufreq/scaling_max_freq");
        /* 29d: on Android 17 the cpufreq nodes are not readable from
         * this process (governor=? and maxmhz=-1/-1 in every [sys] of
         * the 10116 log), so fall back to cpuinfo_max_freq (the
         * hardware ceiling) and report the kernel's own view of the
         * allowed CPUs via /proc/self/status Cpus_allowed_list, which
         * is always readable. It is the mask of the reading thread
         * (so on the Redmi it repeats curmask, "6-7"): a confirmation
         * that the process is big-only, NOT the top-app cpuset itself
         * (lulu/Zezé review; cpuset_top reads /dev/cpuset or
         * /sys/fs/cgroup separately). */
        if (f0max <= 0)
            f0max = read_sysfs_long("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq");
        if (f7max <= 0)
            f7max = read_sysfs_long("/sys/devices/system/cpu/cpu7/cpufreq/cpuinfo_max_freq");
        char cpus_allowed[64] = "";
        {
            FILE *sf = fopen("/proc/self/status", "r");
            if (sf) {
                char line[256];
                while (fgets(line, sizeof line, sf)) {
                    if (!strncmp(line, "Cpus_allowed_list:", 18)) {
                        const char *v = line + 18;
                        while (*v == ' ' || *v == '\t') v++;
                        size_t n = strlen(v);
                        while (n && (v[n - 1] == '\n' || v[n - 1] == ' ')) n--;
                        if (n >= sizeof cpus_allowed) n = sizeof cpus_allowed - 1;
                        memcpy(cpus_allowed, v, n);
                        cpus_allowed[n] = 0;
                        break;
                    }
                }
                fclose(sf);
            }
        }
        /* cgroup cpuset of top-app as the kernel sees it ("0-7", "6-7"):
         * a widened or narrowed cpuset shows up here even though the
         * thread mask (captured at boot) stays the same. */
        char cs[32] = "";
        FILE *cf = fopen("/dev/cpuset/top-app/cpus", "r");
        if (!cf) cf = fopen("/sys/fs/cgroup/cpuset.top-app/cpus", "r"); /* cgroup v2 */
        if (!cf) cf = fopen("/sys/fs/cgroup/cpuset/cpuset.cpus.effective", "r");
        if (cf) {
            if (fgets(cs, sizeof cs, cf)) {
                size_t n = strlen(cs);
                while (n && (cs[n - 1] == '\n' || cs[n - 1] == ' ')) cs[--n] = 0;
            }
            fclose(cf);
        }
        pos += (size_t)snprintf(extra + pos, sizeof extra - pos,
                                " | curmask=0x%llx maxmhz=%ld/%ld cpuset_top=%s cpus_allowed=%s",
                                (unsigned long long)cm,
                                f0max > 0 ? f0max / 1000 : -1,
                                f7max > 0 ? f7max / 1000 : -1,
                                cs[0] ? cs : "?",
                                cpus_allowed[0] ? cpus_allowed : "?");
        /* 10119 (log only, lulu/Zezé): effective sched_getaffinity of the
         * guest-sample main tid (g_main_host_tid) and of up to two live
         * guest workers (first and last of the dynprio registry), by ktid.
         * The kernel returns own mask AND cpuset, so this separates "the
         * worker's own mask stayed 0xc0 from when the cpuset was closed"
         * from "the worker is free but not runnable" when the leader's
         * cpus_allowed shows 0-7 and the guest-sample cpus= lines stay 6-7. */
        {
            extern int w64_dynprio_worker_tids(pid_t *out, int cap) __attribute__((weak));
            uint64_t mm = 0, wm0 = 0, wm1 = 0;
            long mtid = w64_guest_sample_main_tid();
            int mok = 0;
            if (mtid > 0) {
                cpu_set_t s;
                if (sched_getaffinity((pid_t)mtid, sizeof s, &s) == 0) {
                    for (int c = 0; c < 64; c++)
                        if (CPU_ISSET(c, &s)) mm |= 1ull << c;
                    mok = 1;
                }
            }
            pid_t wt[8];
            int wn = w64_dynprio_worker_tids ? w64_dynprio_worker_tids(wt, 8) : 0;
            int wok = 0;
            long wtid0 = 0, wtid1 = 0;
            if (wn > 0 && wt[0] > 0) {
                cpu_set_t s;
                wtid0 = (long)wt[0];
                if (sched_getaffinity(wt[0], sizeof s, &s) == 0) {
                    for (int c = 0; c < 64; c++)
                        if (CPU_ISSET(c, &s)) wm0 |= 1ull << c;
                    wok |= 1;
                }
            }
            if (wn > 1 && wt[wn - 1] > 0) {
                cpu_set_t s;
                wtid1 = (long)wt[wn - 1];
                if (sched_getaffinity(wt[wn - 1], sizeof s, &s) == 0) {
                    for (int c = 0; c < 64; c++)
                        if (CPU_ISSET(c, &s)) wm1 |= 1ull << c;
                    wok |= 2;
                }
            }
            if (pos >= sizeof extra) pos = sizeof extra - 1;
            if (pos < sizeof extra)
                pos += (size_t)snprintf(extra + pos, sizeof extra - pos,
                                        " | affmain=%s%#llx w1=%s%#llx/%ld w2=%s%#llx/%ld wn=%d",
                                        mok ? "" : "?",
                                        (unsigned long long)mm,
                                        (wok & 1) ? "" : "?",
                                        (unsigned long long)wm0, wtid0,
                                        (wok & 2) ? "" : "?",
                                        (unsigned long long)wm1, wtid1, wn);
        }
    }
    if (l1p[0] > 0) {
        if (pos >= sizeof extra) pos = sizeof extra - 1;
        if (pos < sizeof extra)
            pos += (size_t)snprintf(extra + pos, sizeof extra - pos,
                                    " | l1p n=%llu conf=%llu empty=%llu vic=%llu vic16=%llu gen=%llu",
                                    (unsigned long long)l1p[0], (unsigned long long)l1p[1],
                                    (unsigned long long)l1p[2], (unsigned long long)l1p[3],
                                    (unsigned long long)l1p[4], (unsigned long long)l1p[5]);
    }
    (void)pos;
    /* weak: host harnesses that include core.c without
     * k32_sync.c still link; the real build always has it. */
    extern void w64_cs_srw_stats_log(void) __attribute__((weak));
    if (w64_cs_srw_stats_log) w64_cs_srw_stats_log();
    /* HP_CPUSET_FOLLOW_DXVK: re-scan for dxvk-* threads born since the
     * first present (one /proc/self/task read per [sys] dump, every
     * 30-60 s). The probe inside widens the calling thread and restores
     * the saved (effective) mask; in the follow mode the profiler's own
     * mask is the full 0..63 on purpose ([sys] curmask is the cpuset
     * probe), and restoring the effective mask would freeze it on the
     * cpuset of this moment, so widen it back. No-op with either
     * switch off. */
    {
        /* Same guard as inside aff_follow_place_dxvk: with HP_AFFINITY=0
         * (or either switch off) the scan is a no-op and the profiler
         * mask must not be touched here. */
        const char *fe = getenv("HP_AFFINITY");
        int foff = fe && *fe && atoi(fe) == 0;
        if (!foff && aff_follow_on() && aff_follow_dxvk_on()) {
            aff_follow_place_dxvk();
            (void)aff_set_full_self();
        }
    }
    w64_log("[sys] rss=%ldMB swap=%ldMB threads=%ld | jit=%llu/%llu com=%llu l1=%llu/%llu slow=%llu l1fb=%llu/%llums%s",
            rss_kb >> 10, swap_kb >> 10, thr_cnt,
            (unsigned long long)jit_comp, (unsigned long long)jit_cached,
            (unsigned long long)com_n, (unsigned long long)l1_hits,
            (unsigned long long)l1_miss, (unsigned long long)l1_slow,
            (unsigned long long)l1fb_calls, (unsigned long long)(l1fb_ns / 1000000ull), extra);
}

static void *profiler(void *arg)
{
    /* Lightweight 250 Hz sampling profiler (dumps every 30 s): top ACTIVE guest functions &
     * host imports (excluding idle waits), per-thread active %, main-thread top 15,
     * process/JIT/COM/CPU/thermal snapshot ([sys]), and sleeping-thread stall dump ([prof-wait]). */
    (void)arg;
    w64_thread_affinity_pref(0, "profiler");
    uint64_t last = w64_now_ns(), total = 0, active = 0, main_act = 0;
    uint64_t thr_act[256] = { 0 }, thr_tot[256] = { 0 };
    uint64_t prev_jit = 0;
    int flat_jit_windows = 0;
    for (;;) {
        /* Wave9 item 6: under thermal pressure the 250 Hz sampling
         * (g_slot_mu + func_of per thread) spaces out up to 8x
         * (32 ms). Samples/counters keep accumulating; percentages stay
         * valid over fewer samples. HP_TELEM_ADAPT=0 -> always 4 ms. */
        int telem_mult = hp_w9_telem_mult();
        usleep((useconds_t)(4000 * telem_mult));
        pthread_mutex_lock(&g_slot_mu);
        for (int i = 0; i < g_nthreads && i < 256; i++) {
            treg_t *t = &g_threads[i];
            if (!t->c) continue;
            int64_t sl = t->slot;
            total++; thr_tot[i]++;
            if (sl >= 0) {
                const char *nm = g_slots[sl].name;
                if (!is_idle_import(nm)) {
                    uint64_t sv = HLE_SENTINEL(sl);
                    prof_add(sv); active++; thr_act[i]++;
                    if (i == 0) { prof_add_tab(g_prof_main, sv); main_act++; }
                }
                continue;
            }
            uint64_t rip = t->c->rip;
            if (!rip) continue;
            uint64_t f = func_of(rip);
            if (!f) f = rip;
            prof_add(f); active++; thr_act[i]++;
            if (i == 0) { prof_add_tab(g_prof_main, f); main_act++; }
        }
        pthread_mutex_unlock(&g_slot_mu);
        /* Dump (incl. the [sys] /proc+sysfs snapshot) also spaces under
         * heat, capped at 60 s so evidence is at most 2x late. */
        if (w64_now_ns() - last > (telem_mult >= 4 ? 60000000000ull : 30000000000ull)) {
            last = w64_now_ns();
            uint64_t top[20] = { 0 }, topn[20] = { 0 };
            for (int h = 0; h < PROF_N; h++) {
                if (!g_prof[h].va) continue;
                for (int k = 0; k < 20; k++)
                    if (g_prof[h].n > topn[k]) {
                        memmove(&top[k + 1], &top[k], (19 - k) * 8); memmove(&topn[k + 1], &topn[k], (19 - k) * 8);
                        top[k] = g_prof[h].va; topn[k] = g_prof[h].n; break;
                    }
            }
            uint64_t cur_jit = 0, cur_com = 0;
            log_sys_snapshot(&cur_jit, &cur_com);
            if (cur_jit > 0 && cur_jit == prev_jit) flat_jit_windows++;
            else flat_jit_windows = 0;
            prev_jit = cur_jit;
            w64_log("[prof] %llu active / %llu total samples (%d live threads)%s",
                    (unsigned long long)active, (unsigned long long)total, g_live_threads,
                    telem_mult > 1 ? " telem_spaced=1" : "");
            for (int i = 0; i < g_nthreads && i < 256; i++) {
                if (thr_tot[i] && thr_act[i] * 10 >= thr_tot[i])
                    w64_log("[prof-thr] idx=%d tid=%#llx active=%llu/%llu (%.0f%%)",
                            i, (unsigned long long)g_threads[i].tid, (unsigned long long)thr_act[i],
                            (unsigned long long)thr_tot[i], 100.0 * (double)thr_act[i] / (double)thr_tot[i]);
            }
            if (flat_jit_windows >= 2) {
                /* Possible loading stall/deadlock: snapshot every waiting thread's host wait API and caller RIP. */
                pthread_mutex_lock(&g_slot_mu);
                for (int i = 0; i < g_nthreads && i < 256; i++) {
                    treg_t *t = &g_threads[i];
                    if (!t->c || !thr_tot[i] || thr_act[i] * 20 >= thr_tot[i]) continue;
                    int64_t sl = t->slot;
                    const char *nm = (sl >= 0 && sl < (int64_t)W64_SENT_SLOTS && g_slots[sl].name) ? g_slots[sl].name : "guest";
                    uint64_t rip = t->c->rip;
                    uint64_t a0 = t->c->rcx;
                    w64_log("[prof-wait] idx=%d tid=%#llx in=%s caller=%#llx a0=%#llx",
                            i, (unsigned long long)t->tid, nm, (unsigned long long)rip, (unsigned long long)a0);
                }
                pthread_mutex_unlock(&g_slot_mu);
            }
            for (int k = 0; k < 15 && top[k]; k++) {
                uint64_t va = top[k];
                const char *nm = NULL;
                if (va >= HLE_SENTINEL(0) && va < HLE_SENTINEL(W64_SENT_SLOTS)) nm = g_slots[(va - HLE_SENTINEL(0)) / 8].name;
                w64_log("[prof] %5.1f%% %#llx %s", 100.0 * (double)topn[k] / (double)(active ? active : 1),
                        (unsigned long long)va, nm ? nm : "");
            }
            uint64_t mtop[15] = { 0 }, mtopn[15] = { 0 };
            for (int h = 0; h < PROF_N; h++) {
                if (!g_prof_main[h].va) continue;
                for (int k = 0; k < 15; k++)
                    if (g_prof_main[h].n > mtopn[k]) {
                        memmove(&mtop[k + 1], &mtop[k], (14 - k) * 8); memmove(&mtopn[k + 1], &mtopn[k], (14 - k) * 8);
                        mtop[k] = g_prof_main[h].va; mtopn[k] = g_prof_main[h].n; break;
                    }
            }
            for (int k = 0; k < 15 && mtop[k]; k++) {
                uint64_t va = mtop[k];
                const char *nm = NULL;
                if (va >= HLE_SENTINEL(0) && va < HLE_SENTINEL(W64_SENT_SLOTS)) nm = g_slots[(va - HLE_SENTINEL(0)) / 8].name;
                w64_log("[prof-main] %5.1f%% %#llx %s", 100.0 * (double)mtopn[k] / (double)(main_act ? main_act : 1),
                        (unsigned long long)va, nm ? nm : "");
            }
            memset(g_prof, 0, sizeof g_prof);
            memset(g_prof_main, 0, sizeof g_prof_main);
            memset(thr_act, 0, sizeof thr_act);
            memset(thr_tot, 0, sizeof thr_tot);
            total = active = main_act = 0;
        }
    }
    return NULL;
}

int w64_run_entry(void)
{
    if (getenv("W64_PROF") && atoi(getenv("W64_PROF")) != 0) { g_w64_prof_enabled = 1; pthread_t th; pthread_create(&th, NULL, profiler, NULL); }
    if (getenv("W64_WATCH")) { pthread_t th; pthread_create(&th, NULL, watchdog, (void *)(intptr_t)atoi(getenv("W64_WATCH"))); }
    atomic_store_explicit(&g_next_attach_is_main, 1, memory_order_relaxed);
    CPU *c = calloc(1, sizeof(CPU));
    w64_thread_attach(c);
    hp_guest_sample_start(); /* no-op unless HP_GUEST_SAMPLE=1 */
    hp_superlog_start(); /* no-op unless HP_SUPERLOG on (perf_log) */
    hp_cheats_init(); /* reads HP_CHEAT_* once; writes=off, no verified profile */
    hp_scan_init(); /* read-only scanner; no-op unless HP_CHEAT_SCAN=1 */
    if (w64_module_attach(&g_mods[0])) w64_fatal(c, "module initialisation failed");
    w64_log("[run] entry %#llx", (unsigned long long)w64_entry);
    uint64_t r = w64_call(c, w64_entry, 0);
    w64_log("[run] entry returned %#llx", (unsigned long long)r);
    return (int)r;
}
