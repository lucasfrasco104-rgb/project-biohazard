/*
 * hp_wave4.c - wave4 items 4/6/7 stateful parts.
 *
 * Item 4 (HP_SCRATCH): per-thread scratch slots for short-lived UTF-8
 * conversions of paths/strings. Evidence: w16_to_utf8() mallocs and every
 * caller free()s, on paths the game hits constantly while streaming
 * (CreateFileW/NtCreateFile/FindFirstFileW/host_path_w, _wtoi/_wcstod
 * family, printf %ls). The malloc'd API stays for callers that store or
 * hand the string to the guest; converted call sites borrow a slot and
 * release it, so ownership is explicit and nested borrows take different
 * slots (exhaustion or >4 KiB falls back to the old malloc/free).
 * Thread-safe by construction: slots live in pthread-key TLS, freed by
 * the key destructor when a guest thread exits (no leak on thread churn
 * across loads). HP_SCRATCH=0 = always malloc, the old behaviour.
 *
 * Item 6 (HP_FRAME_RELIEF): frame-pressure state (hp_wave4.h) fed from
 * the existing 2 s cache-save tick presents counter. Only our own
 * telemetry/maintenance is relieved: the memreport smaps scan + peek are
 * deferred (bounded) and the periodic [qpc] log line is suppressed while
 * pressure is on. Guest timers (WM_TIMER, threadpool timers, Sleep),
 * audio cadence, ADPF reporting and the JIT precompile note feed are
 * never touched. HP_FRAME_RELIEF=0 = pressure never asserted.
 *
 * Item 7 (HP_TRANSITION_CLEANUP): on a load/area transition (presents
 * resume after a >=4 s stall) a bounded cleanup budget is armed; each
 * 2 s tick returns at most HP_CLEANUP_STEPS_PER_TICK pooled file objects
 * (k32_file.c) to the heap, down to a floor, instead of retaining the
 * load-peak pool for the whole session or freeing it in one burst.
 * A generation bump also lets each thread shrink one oversized idle
 * scratch slot on its next borrow. HP_TRANSITION_CLEANUP=0 = no pool,
 * no staged cleanup (calloc/free, the old behaviour).
 *
 * Env flags are read once and cached: env_from_property() runs before
 * the cache-save and game threads start, so the cached value is the
 * property value. FPS effect is unproven; telemetry is the proof path.
 */
#define _GNU_SOURCE
#include "w64.h"
#include "hp_wave4.h"
#include <pthread.h>
#include <stdatomic.h>

/* ------------------------------------------------------------------ env */
static int env_cached(_Atomic int *slot, const char *name)
{
    int v = atomic_load_explicit(slot, memory_order_relaxed);
    if (v < 0) {
        const char *e = getenv(name);
        v = (e && *e && atoi(e) == 0) ? 0 : 1;
        atomic_store_explicit(slot, v, memory_order_relaxed);
    }
    return v;
}
static _Atomic int g_scratch_on = -1, g_relief_on = -1, g_cleanup_on = -1;
int hp_wave4_scratch_on(void) { return env_cached(&g_scratch_on, "HP_SCRATCH"); }
int hp_wave4_relief_on(void) { return env_cached(&g_relief_on, "HP_FRAME_RELIEF"); }
int hp_wave4_cleanup_on(void) { return env_cached(&g_cleanup_on, "HP_TRANSITION_CLEANUP"); }

/* ------------------------------------------------------- item 4: scratch */
typedef struct {
    char *buf[HP_SCRATCH_SLOTS];
    size_t cap[HP_SCRATCH_SLOTS];
    unsigned inuse;
    uint64_t trim_gen;      /* last cleanup generation this thread applied */
} scratch_tls_t;

static pthread_key_t g_scratch_key;
static pthread_once_t g_scratch_once = PTHREAD_ONCE_INIT;
static __thread scratch_tls_t *t_scratch;
static _Atomic uint64_t g_trim_gen;
static _Atomic uint64_t g_scr_borrows, g_scr_fallbacks, g_scr_grows, g_scr_trims;

static void scratch_tls_free(void *p)
{
    scratch_tls_t *t = p;
    if (!t) return;
    for (int i = 0; i < HP_SCRATCH_SLOTS; i++) free(t->buf[i]);
    free(t);
}
static void scratch_key_init(void) { pthread_key_create(&g_scratch_key, scratch_tls_free); }

static scratch_tls_t *scratch_tls(void)
{
    if (t_scratch) return t_scratch;
    pthread_once(&g_scratch_once, scratch_key_init);
    scratch_tls_t *t = pthread_getspecific(g_scratch_key);
    if (!t) {
        t = calloc(1, sizeof *t);
        if (!t) return NULL;
        if (pthread_setspecific(g_scratch_key, t) != 0) { free(t); return NULL; }
    }
    t_scratch = t;
    return t;
}

/* Item 7, scratch side: after a transition, shrink ONE oversized idle
 * slot (above the 512 B floor) per borrow until this thread catches up
 * with the generation. Bounded work on the borrowing thread, never a
 * burst, never touches a slot currently borrowed (nested borrows). */
static void scratch_maybe_trim(scratch_tls_t *t)
{
    uint64_t gen = atomic_load_explicit(&g_trim_gen, memory_order_relaxed);
    if (t->trim_gen >= gen) return;
    for (int i = 0; i < HP_SCRATCH_SLOTS; i++) {
        if ((t->inuse & (1u << i)) || t->cap[i] <= HP_SCRATCH_MIN_CAP) continue;
        char *nb = realloc(t->buf[i], HP_SCRATCH_MIN_CAP);
        if (nb) { t->buf[i] = nb; t->cap[i] = HP_SCRATCH_MIN_CAP; }
        atomic_fetch_add_explicit(&g_scr_trims, 1, memory_order_relaxed);
        break;              /* one slot per borrow */
    }
    t->trim_gen = gen;
}

char *hp_scratch_w16(const uint16_t *s, int len, hp_scratch_t *tok)
{
    tok->ptr = NULL; tok->slot = -1;
    if (len < 0) len = s ? (int)w16len(s) : 0;
    size_t need = (size_t)len * 3 + 1;
    char *o = NULL;
    if (hp_wave4_scratch_on() && need <= HP_SCRATCH_MAX_CAP) {
        scratch_tls_t *t = scratch_tls();
        if (t) {
            scratch_maybe_trim(t);
            int i = hp_scratch_pick_slot(t->inuse);
            if (i >= 0) {
                size_t want = hp_scratch_want_cap(t->cap[i], need);
                if (want > t->cap[i]) {
                    char *nb = realloc(t->buf[i], want);
                    if (nb) {
                        t->buf[i] = nb; t->cap[i] = want;
                        atomic_fetch_add_explicit(&g_scr_grows, 1, memory_order_relaxed);
                    }
                }
                if (t->cap[i] >= need) {
                    t->inuse |= 1u << i;
                    tok->slot = i;
                    o = t->buf[i];
                }
            }
        }
    }
    if (!o) {               /* kill-switch, oversized, slots busy, OOM: old path */
        o = malloc(need);
        atomic_fetch_add_explicit(&g_scr_fallbacks, 1, memory_order_relaxed);
    } else {
        uint64_t n = atomic_fetch_add_explicit(&g_scr_borrows, 1, memory_order_relaxed) + 1;
        if ((n & 0xFFFFu) == 0)     /* one line per 64k borrows */
            w64_log("[wave4] scratch borrows=%llu fallbacks=%llu grows=%llu trims=%llu",
                    (unsigned long long)n,
                    (unsigned long long)atomic_load_explicit(&g_scr_fallbacks, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_scr_grows, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_scr_trims, memory_order_relaxed));
    }
    if (!o) { tok->ptr = NULL; return NULL; }
    char *p = o;
    for (int i = 0; s && i < len; i++) {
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
    tok->ptr = o;
    return o;
}

char *hp_scratch_dup(const char *s, hp_scratch_t *tok)
{
    if (!s) s = "";
    size_t n = strlen(s) + 1;
    tok->ptr = NULL; tok->slot = -1;
    char *o = NULL;
    if (hp_wave4_scratch_on() && n <= HP_SCRATCH_MAX_CAP) {
        scratch_tls_t *t = scratch_tls();
        if (t) {
            scratch_maybe_trim(t);
            int i = hp_scratch_pick_slot(t->inuse);
            if (i >= 0) {
                size_t want = hp_scratch_want_cap(t->cap[i], n);
                if (want > t->cap[i]) {
                    char *nb = realloc(t->buf[i], want);
                    if (nb) {
                        t->buf[i] = nb; t->cap[i] = want;
                        atomic_fetch_add_explicit(&g_scr_grows, 1, memory_order_relaxed);
                    }
                }
                if (t->cap[i] >= n) { t->inuse |= 1u << i; tok->slot = i; o = t->buf[i]; }
            }
        }
    }
    if (!o) {
        o = malloc(n);
        atomic_fetch_add_explicit(&g_scr_fallbacks, 1, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&g_scr_borrows, 1, memory_order_relaxed);
    }
    if (!o) return NULL;
    memcpy(o, s, n);
    tok->ptr = o;
    return o;
}

void hp_scratch_release(hp_scratch_t *tok)
{
    if (!tok || !tok->ptr) return;
    if (tok->slot >= 0) {
        scratch_tls_t *t = t_scratch;
        if (t) t->inuse &= ~(1u << tok->slot);
    } else {
        free(tok->ptr);     /* malloc fallback */
    }
    tok->ptr = NULL; tok->slot = -1;
}

/* ------------------------------------------- items 6/7: tick state machines */
static _Atomic int g_pressure_on;
static hp_pressure_t g_pressure;
static hp_transition_t g_transition;
static uint64_t g_prev_presents;
static int g_have_prev;
static int g_cleanup_budget;
static _Atomic uint64_t g_deferred_reports; /* memreport deferrals, for the OFF line */

int hp_wave4_frame_pressure(void)
{
    return atomic_load_explicit(&g_pressure_on, memory_order_relaxed);
}
void hp_wave4_note_deferred(void) { atomic_fetch_add_explicit(&g_deferred_reports, 1, memory_order_relaxed); }

/* Called from the existing 2 s cache-save tick (android_main.c) with the
 * presents counter and paused flag it already samples. Single caller
 * thread, so the state machines need no lock; only the published
 * pressure flag and trim generation are atomic for reader threads. */
void hp_wave4_note_presents(uint64_t presents, int paused)
{
    uint64_t delta = g_have_prev && presents >= g_prev_presents
                         ? presents - g_prev_presents : 0;
    g_prev_presents = presents;
    g_have_prev = 1;

    if (hp_wave4_relief_on()) {
        if (hp_pressure_update(&g_pressure, delta, paused, presents)) {
            atomic_store_explicit(&g_pressure_on, g_pressure.on, memory_order_relaxed);
            w64_log("[wave4] frame-pressure %s fps=%.1f deferred_reports=%llu",
                    g_pressure.on ? "ON" : "OFF", delta / 2.0,
                    (unsigned long long)atomic_load_explicit(&g_deferred_reports, memory_order_relaxed));
            if (!g_pressure.on) atomic_store_explicit(&g_deferred_reports, 0, memory_order_relaxed);
        }
    } else if (g_pressure.on) {
        g_pressure.on = 0;
        atomic_store_explicit(&g_pressure_on, 0, memory_order_relaxed);
    }

    if (!hp_wave4_cleanup_on()) { g_cleanup_budget = 0; return; }
    if (hp_transition_update(&g_transition, delta, paused, presents)) {
        g_cleanup_budget = HP_CLEANUP_BUDGET;
        atomic_fetch_add_explicit(&g_trim_gen, 1, memory_order_relaxed);
        w64_log("[wave4] transition detected (presents resumed after stall); staged cleanup armed budget=%d",
                g_cleanup_budget);
    }
    if (g_cleanup_budget > 0 && !paused) {
        int freed = w64_fileobj_pool_step(g_cleanup_budget);
        if (freed > 0) {
            g_cleanup_budget -= freed;
            w64_log("[wave4] staged cleanup freed=%d budget_left=%d", freed, g_cleanup_budget);
        } else {
            g_cleanup_budget = 0;   /* pool already at floor: done, no spin */
        }
    }
}
