/*
 * w64_jit.c - Clean-room bridge between the Win64 runtime (CPU / eh64 / HLE / DXVK COM)
 * and the on-device Cranelift ARM64/x86-64 JIT backend (libre2jit.a / jit/).
 *
 * Compiled when W64_LAZY_JIT=1 (zero statically lifted game code in the APK).
 */
#ifdef W64_LAZY_JIT
#define _GNU_SOURCE
#include "w64.h"
#include "hp_wave13.h"   /* wave13 item 6: NEON medium copy/fill */
#include "hp_boundary.h" /* 10104: small copy/fill, exact sqrt */
#include "hp_superlog.h" /* boundary counters (opt-in, perf_log) */
#include "eh64.h"
#include <math.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- exact C ABI matching jit/src/cpu.rs ---- */
#define SE_OK 0
#define SE_RETURN_PREDICTION_CAP64 256

typedef struct {
    uint64_t base, size;
    uint8_t *data;
    int32_t writable, _pad;
} SeRegion;

typedef struct {
    uint64_t guest_return, guest_rsp_after;
    void *host_continuation;
} SeReturnPrediction64;

typedef struct SeCpu SeCpu;
typedef int32_t (*SeDispatchFn64)(SeCpu *, uint64_t);
typedef int32_t (*SeNtFn64)(SeCpu *);
typedef int32_t (*SeCpuidFn64)(void *, uint32_t, uint32_t, uint32_t *);
typedef int32_t (*SeXgetbvFn64)(void *, uint32_t, uint64_t *);

struct SeCpu {
    uint64_t r[16];
    uint64_t rip;
    uint64_t flags;
    uint64_t defined_flags;
    uint8_t  xmm[16][16];
    SeRegion *regions;
    size_t   region_count;
    uint64_t steps;
    uint64_t step_limit;
    int32_t  error;
    int32_t  _pad0;
    SeDispatchFn64 dispatch;
    uint32_t call_depth;
    uint32_t call_limit;
    uint64_t gs_base;
    void    *platform_context;
    SeCpuidFn64  cpuid;
    SeXgetbvFn64 xgetbv;
    uint32_t last_error;
    uint32_t mxcsr;
    void    *execution_context;
    void    *safepoint;
    SeReturnPrediction64 return_predictions[SE_RETURN_PREDICTION_CAP64];
    uint32_t return_prediction_depth;
    uint32_t return_prediction_overflow;
    uint64_t return_prediction_hits;
    uint64_t return_prediction_misses;
    void    *region_gate;
    size_t  *region_count_shared;
    void    *l1_cache; /* 10105: Rust dispatcher ThreadL1 (arena.rs), appended last */
    uint8_t  _pad_l1[72]; /* 10112+: 64-byte align/pad (6784 B) so l1_cache never shares a cache line with the next thread's SeCpu.r[0..] */
} __attribute__((aligned(64)));
_Static_assert(sizeof(SeCpu) == 6784, "SeCpu size mismatch with jit/src/cpu.rs");
_Static_assert(_Alignof(SeCpu) == 64, "SeCpu must be 64-byte aligned");
_Static_assert(offsetof(SeCpu, l1_cache) == 6704, "SeCpu.l1_cache offset mismatch");
_Static_assert(offsetof(SeCpu, rip) == 128, "SeCpu.rip offset mismatch");
_Static_assert(offsetof(SeCpu, xmm) == 152, "SeCpu.xmm offset mismatch");
_Static_assert(offsetof(SeCpu, dispatch) == 448, "SeCpu.dispatch offset mismatch");
_Static_assert(offsetof(SeCpu, gs_base) == 464, "SeCpu.gs_base offset mismatch");
_Static_assert(offsetof(SeCpu, mxcsr) == 500, "SeCpu.mxcsr offset mismatch");

/* Rust exports from jit/src/lib.rs */
extern void w64_jit_set_eh_hook(void *eh_call_fn);
extern int32_t w64_jit_init(uint64_t image_base, const uint8_t *image_bytes, size_t image_size, const char *cache_dir);
extern int32_t w64_jit_add_image(uint64_t image_base, const uint8_t *image_bytes, size_t image_size);
extern int32_t w64_jit_call(SeCpu *c, uint64_t target);
extern int32_t w64_jit_call_raw(SeCpu *c, uint64_t target);
extern void w64_jit_stats(uint64_t *compiled_out, uint64_t *cached_out);

extern void dispatch(CPU *c, uint64_t target);
extern volatile int g_w64_prof_enabled;
extern volatile int g_w64_paused __attribute__((weak));
extern int w64_native_call_fast_r(uint64_t *r, uint8_t (*xmm)[16], uint64_t fn);
extern uint64_t w64_qpc(void);
extern uint32_t w64_ucrt_rand_fast(void);
extern void w64_cs_enter_fast(uint64_t cs, uint64_t me);
extern int w64_user32_peek_empty_fast(void);
extern int w64_cs_tryenter_fast(uint64_t cs, uint64_t me);
extern int w64_srw_try_lock_x_fast(uint64_t p);
extern int w64_srw_try_lock_s_fast(uint64_t p);
extern uint64_t w64_fls_get_fast(uint32_t i);
extern int w64_fls_set_fast(uint32_t i, uint64_t v);
extern void w64_cs_leave_fast(uint64_t cs);
extern void w64_srw_lock_s_fast(uint64_t p);
extern void w64_srw_unlock_s_fast(uint64_t p);
extern void w64_srw_lock_x_fast(uint64_t p);
extern void w64_srw_unlock_x_fast(uint64_t p);
extern void w64_wake_cv_fast(uint64_t p);
extern void w64_wake_all_cv_fast(uint64_t p);

/* ---- register sync between w64 CPU and Cranelift SeCpu ---- */
static inline void sync_w64_to_se(SeCpu *sc, const CPU *c)
{
    memcpy(sc->r, &c->rax, 16 * sizeof(uint64_t));
    sc->rip = c->rip;
    uint64_t fl = 2;
    if (c->cf) fl |= 1;
    if (c->pf) fl |= 4;
    if (c->af) fl |= 16;
    if (c->zf) fl |= 64;
    if (c->sf) fl |= 128;
    if (c->of) fl |= 2048;
    sc->flags = fl;
    sc->defined_flags = 0x8D5;
    memcpy(sc->xmm, c->xmm, 16 * 16);
    sc->mxcsr = c->mxcsr ? c->mxcsr : 0x1F80u;
    sc->gs_base = (uint64_t)(uintptr_t)w64_teb;
}

static inline void sync_se_to_w64(CPU *c, const SeCpu *sc)
{
    memcpy(&c->rax, sc->r, 16 * sizeof(uint64_t));
    c->rip = sc->rip;
    uint64_t fl = sc->flags;
    c->cf = (fl & 1) != 0;
    c->pf = (fl & 4) != 0;
    c->af = (fl & 16) != 0;
    c->zf = (fl & 64) != 0;
    c->sf = (fl & 128) != 0;
    c->of = (fl & 2048) != 0;
    memcpy(c->xmm, sc->xmm, 16 * 16);
    c->mxcsr = sc->mxcsr;
}

/* Match AOT do_cpuid() in cpu64.h (baseline x86-64 + SSE2, ECX=0) so Unity 6, IL2CPP,
 * CRT, and Burst take the exact verified baseline 128-bit SSE2 paths without SSE4.2/AVX. */
static int32_t se_cpuid_cb(void *ctx, uint32_t leaf, uint32_t subleaf, uint32_t *out)
{
    (void)ctx; (void)subleaf;
    out[0] = out[1] = out[2] = out[3] = 0;
    switch (leaf) {
    case 0:
        out[0] = 1;
        out[1] = 0x756e6547u; /* "Genu" */
        out[3] = 0x49656e69u; /* "ineI" */
        out[2] = 0x6c65746eu; /* "ntel" */
        break;
    case 1:
        out[0] = 0x000306A9u;
        out[1] = 0x00040800u;
        /* UE5.4 checks CPUID leaf 1 ECX bit 20 (SSE4.2) in FWindowsPlatformMisc::PlatformPreInit.
         * Keep SSSE3/SSE4.1/AVX disabled so libpng/zlib/CRT stay on verified SSE2 paths. */
        out[2] = (1u << 13) | (1u << 20);
        out[3] = (1u << 0) | (1u << 4) | (1u << 5) | (1u << 6) | (1u << 8) | (1u << 11)
               | (1u << 15) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26);
        break;
    case 0x80000000u:
        out[0] = 0x80000001u;
        break;
    case 0x80000001u:
        out[2] = 1u;
        out[3] = (1u << 29) | (1u << 20) | (1u << 11);
        break;
    default:
        break;
    }
    return 1;
}

static int32_t se_xgetbv_cb(void *ctx, uint32_t xcr, uint64_t *out)
{
    (void)ctx;
    *out = (xcr == 0) ? 0x3ull : 0ull; /* x87 + SSE */
    return 1;
}

/* wave13 item 6 telemetry: medium NEON copies/fills, one log line
 * per 8192 ops. Relaxed atomics; only the medium path pays. */
static _Atomic uint64_t hp_w13_neon_ops, hp_w13_neon_bytes;
static __attribute__((noinline, cold, unused)) void hp_w13_neon_note(uint64_t len)
{
    uint64_t ops = atomic_fetch_add_explicit(&hp_w13_neon_ops, 1, memory_order_relaxed) + 1;
    uint64_t bytes = atomic_fetch_add_explicit(&hp_w13_neon_bytes, len, memory_order_relaxed) + len;
    if ((ops & 8191) == 0)
        w64_log("[wave13 neon-copy] ops %llu bytes %llu (17..4096 B, HP_NEON_COPY=0 disables)",
                (unsigned long long)ops, (unsigned long long)bytes);
}

/* 10104: TEB pointer cached in SeCpu.gs_base by sync_w64_to_se
 * (set from w64_teb on every dispatch entry, nested callbacks
 * included; nothing in the JIT writes gs_base). Reading the tid /
 * TLS slots / last-error through it drops the cross-TU
 * w64_thread_id()/w64_set_last_error() calls and the __thread
 * w64_teb load from the hottest leaf imports. gs_base == 0 (never
 * attached) falls back to the exact old helpers. The values are
 * still read from the TEB itself, so guest gs: writes to TLS
 * slots / last-error stay visible -- only the pointer is cached,
 * never the contents. */
static __attribute__((noinline, cold)) uint64_t se_teb_fallback(void)
{
    return (uint64_t)(uintptr_t)w64_teb;
}
static inline uint64_t se_teb(const SeCpu *sc)
{
    return __builtin_expect(sc->gs_base != 0, 1) ? sc->gs_base : se_teb_fallback();
}
static inline uint64_t se_tid(const SeCpu *sc)
{
    uint64_t teb = se_teb(sc);
    return teb ? rd64(teb + TEB_TID) : 0;
}

/* Zero-copy HLE fast path directly on SeCpu (skips ~800-byte SeCpu<->CPU sync for hot
 * CRT, libm, and lock-free sync calls that together represent ~40% of active CPU time). */
static inline int se_hle_fast(SeCpu *sc, uint64_t target)
{
    uint64_t k = target - HLE_BASE;
    if (__builtin_expect(k >= (uint64_t)W64_SENT_SLOTS * HLE_STRIDE, 0)) return 0;
    uint32_t slot = (uint32_t)(k / HLE_STRIDE);
    uint8_t fk = g_w64_hle_fast[slot];
    if (__builtin_expect(!fk, 0)) return 0;
    switch (fk) {
    case W64_HLE_FAST_MEMSET:
        if (__builtin_expect(g_hp_superlog_enabled, 0))
            hp_sl_fast_mem_note(sc->r[8]);
        if (sc->r[1] && sc->r[8]) {
            if (hp_w13_memset_ex((void *)(uintptr_t)sc->r[1], (int)(sc->r[2] & 0xFFu), (size_t)sc->r[8]))
                hp_w13_neon_note(sc->r[8]);
        }
        sc->r[0] = sc->r[1];
        break;
    case W64_HLE_FAST_MEMCPY: {
        uint64_t dst = sc->r[1], src = sc->r[2], len = sc->r[8];
        if (__builtin_expect(g_hp_superlog_enabled, 0))
            hp_sl_fast_mem_note(len);
        /* 10104: <=16 B inlined inside hp_w13_memcpy_ex for every
         * size (was: only 4/8/16 inlined here, other small sizes
         * fell to a libc memcpy call); medium/large unchanged. */
        if (__builtin_expect(dst && src && len, 1)) {
            if (hp_w13_memcpy_ex((void *)(uintptr_t)dst,
                                 (const void *)(uintptr_t)src, (size_t)len))
                hp_w13_neon_note(len);
        }
        sc->r[0] = dst;
        break;
    }
    case W64_HLE_FAST_MEMMOVE: {
        uint64_t dst = sc->r[1], src = sc->r[2], len = sc->r[8];
        if (__builtin_expect(g_hp_superlog_enabled, 0))
            hp_sl_fast_mem_note(len);
        /* 10104: small sizes inlined inside hp_w13_memmove_ex
         * with load-all-first overlap semantics (the old
         * dst-src>=len test also admitted dst<src overlap into a
         * libc memcpy for sizes other than 4/8/16). */
        if (__builtin_expect(dst && src && len, 1)) {
            if (hp_w13_memmove_ex((void *)(uintptr_t)dst,
                                  (const void *)(uintptr_t)src, (size_t)len))
                hp_w13_neon_note(len);
        }
        sc->r[0] = dst;
        break;
    }
    case W64_HLE_FAST_MEMCMP:
        sc->r[0] = (uint32_t)(sc->r[8] ? memcmp((const void *)(uintptr_t)sc->r[1], (const void *)(uintptr_t)sc->r[2], (size_t)sc->r[8]) : 0);
        break;
    case W64_HLE_FAST_SQRTF: {
        /* 10104: hardware fsqrt, IEEE correctly rounded, bit
         * identical to libm sqrtf; drops the PLT call + errno
         * branch. Guest errno/MXCSR were never written by the
         * old path either (see hp_boundary.h). */
        float x; memcpy(&x, sc->xmm[0], 4);
        float r = hp_bnd_sqrtf_exact(x);
        uint32_t bits; memcpy(&bits, &r, 4);
        uint64_t lo = bits;
        memcpy(sc->xmm[0], &lo, 8);
        memset(sc->xmm[0] + 8, 0, 8);
        break;
    }
    case W64_HLE_FAST_POWF: {
        float x, y; memcpy(&x, sc->xmm[0], 4); memcpy(&y, sc->xmm[1], 4);
        float r = powf(x, y);
        memset(sc->xmm[0], 0, 16); memcpy(sc->xmm[0], &r, 4);
        break;
    }
    case W64_HLE_FAST_FLOORF: {
        float x; memcpy(&x, sc->xmm[0], 4);
        float r = floorf(x);
        memset(sc->xmm[0], 0, 16); memcpy(sc->xmm[0], &r, 4);
        break;
    }
    case W64_HLE_FAST_CEILF: {
        float x; memcpy(&x, sc->xmm[0], 4);
        float r = ceilf(x);
        memset(sc->xmm[0], 0, 16); memcpy(sc->xmm[0], &r, 4);
        break;
    }
    case W64_HLE_FAST_EXPF: {
        float x; memcpy(&x, sc->xmm[0], 4);
        float r = expf(x);
        memset(sc->xmm[0], 0, 16); memcpy(sc->xmm[0], &r, 4);
        break;
    }
    case W64_HLE_FAST_LOGF: {
        float x; memcpy(&x, sc->xmm[0], 4);
        float r = logf(x);
        memset(sc->xmm[0], 0, 16); memcpy(sc->xmm[0], &r, 4);
        break;
    }
    case W64_HLE_FAST_SINF: {
        float x; memcpy(&x, sc->xmm[0], 4);
        float r = sinf(x);
        memset(sc->xmm[0], 0, 16); memcpy(sc->xmm[0], &r, 4);
        break;
    }
    case W64_HLE_FAST_COSF: {
        float x; memcpy(&x, sc->xmm[0], 4);
        float r = cosf(x);
        memset(sc->xmm[0], 0, 16); memcpy(sc->xmm[0], &r, 4);
        break;
    }
    case W64_HLE_FAST_ATAN2F: {
        float y, x; memcpy(&y, sc->xmm[0], 4); memcpy(&x, sc->xmm[1], 4);
        float r = atan2f(y, x);
        memset(sc->xmm[0], 0, 16); memcpy(sc->xmm[0], &r, 4);
        break;
    }
    case W64_HLE_FAST_FMODF: {
        float x, y; memcpy(&x, sc->xmm[0], 4); memcpy(&y, sc->xmm[1], 4);
        float r = fmodf(x, y);
        memset(sc->xmm[0], 0, 16); memcpy(sc->xmm[0], &r, 4);
        break;
    }
    case W64_HLE_FAST_ENTER_CS:    w64_cs_enter_fast(sc->r[1], se_tid(sc)); break;
    case W64_HLE_FAST_LEAVE_CS:    w64_cs_leave_fast(sc->r[1]); break;
    case W64_HLE_FAST_ACQ_SRW_S:   w64_srw_lock_s_fast(sc->r[1]); break;
    case W64_HLE_FAST_REL_SRW_S:   w64_srw_unlock_s_fast(sc->r[1]); break;
    case W64_HLE_FAST_ACQ_SRW_X:   w64_srw_lock_x_fast(sc->r[1]); break;
    case W64_HLE_FAST_REL_SRW_X:   w64_srw_unlock_x_fast(sc->r[1]); break;
    case W64_HLE_FAST_WAKE_CV:     w64_wake_cv_fast(sc->r[1]); break;
    case W64_HLE_FAST_WAKE_ALL_CV: w64_wake_all_cv_fast(sc->r[1]); break;
    /* Leaf event/semaphore signalling: shared helpers with the
     * slow HLE entry points (k32_sync.c), exact mirror incl.
     * invalid/wrong-type handle -> 0. HP_HLE_EXTRA=0 unclassifies
     * back to the slow dispatch. Superlog counts fast uses; slow
     * is derived at dump from the per-slot boundary total. */
    case W64_HLE_FAST_SET_EVENT:
        sc->r[0] = (uint64_t)w64_event_set_fast(sc->r[1]);
        if (__builtin_expect(g_hp_superlog_enabled, 0))
            hp_sl_event_fast_note(HP_SL_EV_SET);
        break;
    case W64_HLE_FAST_RESET_EVENT:
        sc->r[0] = (uint64_t)w64_event_reset_fast(sc->r[1]);
        if (__builtin_expect(g_hp_superlog_enabled, 0))
            hp_sl_event_fast_note(HP_SL_EV_RESET);
        break;
    case W64_HLE_FAST_REL_SEM:
        sc->r[0] = (uint64_t)w64_sem_release_fast(
            sc->r[1], (int32_t)sc->r[2], sc->r[8]);
        if (__builtin_expect(g_hp_superlog_enabled, 0))
            hp_sl_event_fast_note(HP_SL_EV_RELSEM);
        break;
    case W64_HLE_FAST_GET_TID:     sc->r[0] = (uint32_t)se_tid(sc); break;
    case W64_HLE_FAST_GET_PID:     sc->r[0] = 0x100; break;
    case W64_HLE_FAST_GET_PROCESS: sc->r[0] = (uint64_t)-1; break;
    case W64_HLE_FAST_GET_THREAD:  sc->r[0] = (uint64_t)-2; break;
    case W64_HLE_FAST_FLS_GET:     sc->r[0] = w64_fls_get_fast((uint32_t)sc->r[1]); break;
    case W64_HLE_FAST_FLS_SET:     sc->r[0] = (uint64_t)w64_fls_set_fast((uint32_t)sc->r[1], sc->r[2]); break;
    case W64_HLE_FAST_TRY_ENTER_CS: sc->r[0] = (uint64_t)w64_cs_tryenter_fast(sc->r[1], se_tid(sc)); break;
    case W64_HLE_FAST_TRY_ACQ_SRW_X: sc->r[0] = (uint64_t)w64_srw_try_lock_x_fast(sc->r[1]); break;
    case W64_HLE_FAST_TRY_ACQ_SRW_S: sc->r[0] = (uint64_t)w64_srw_try_lock_s_fast(sc->r[1]); break;
    case W64_HLE_FAST_PEEK_MSG:
        /* Empty queue only: any message/quit/timer/host-pump doubt
         * falls through to the full HLE dispatch (return 0). */
        if (!w64_user32_peek_empty_fast()) return 0;
        sc->r[0] = 0;
        break;
    case W64_HLE_FAST_QPC:
        if (__builtin_expect(&g_w64_paused && g_w64_paused, 0))
            usleep(2000);
        if (sc->r[1]) wr64(sc->r[1], w64_qpc());
        sc->r[0] = 1;
        break;
    case W64_HLE_FAST_LDIV: {
        int32_t num = (int32_t)sc->r[1], den = (int32_t)sc->r[2];
        int32_t q = 0, r = 0;
        if (den == -1 && num == (-2147483647 - 1)) { q = num; r = 0; }
        else if (den) { q = num / den; r = num % den; }
        sc->r[0] = (uint64_t)(uint32_t)q | ((uint64_t)(uint32_t)r << 32);
        break;
    }
    case W64_HLE_FAST_RAND:        sc->r[0] = w64_ucrt_rand_fast(); break;
    case W64_HLE_FAST_ASINF: {
        float x; memcpy(&x, sc->xmm[0], 4);
        float r = asinf(x);
        memset(sc->xmm[0], 0, 16); memcpy(sc->xmm[0], &r, 4);
        break;
    }
    case W64_HLE_FAST_ACOSF: {
        float x; memcpy(&x, sc->xmm[0], 4);
        float r = acosf(x);
        memset(sc->xmm[0], 0, 16); memcpy(sc->xmm[0], &r, 4);
        break;
    }
    case W64_HLE_FAST_TANF: {
        float x; memcpy(&x, sc->xmm[0], 4);
        float r = tanf(x);
        memset(sc->xmm[0], 0, 16); memcpy(sc->xmm[0], &r, 4);
        break;
    }
    case W64_HLE_FAST_ATANF: {
        float x; memcpy(&x, sc->xmm[0], 4);
        float r = atanf(x);
        memset(sc->xmm[0], 0, 16); memcpy(sc->xmm[0], &r, 4);
        break;
    }
    case W64_HLE_FAST_FABSF: {
        float x; memcpy(&x, sc->xmm[0], 4);
        float r = fabsf(x);
        memset(sc->xmm[0], 0, 16); memcpy(sc->xmm[0], &r, 4);
        break;
    }
    case W64_HLE_FAST_SQRT: {
        double x; memcpy(&x, sc->xmm[0], 8);
        double r = hp_bnd_sqrt_exact(x);
        memcpy(sc->xmm[0], &r, 8);
        memset(sc->xmm[0] + 8, 0, 8);
        break;
    }
    case W64_HLE_FAST_SIN: {
        double x; memcpy(&x, sc->xmm[0], 8);
        double r = sin(x);
        memset(sc->xmm[0], 0, 16); memcpy(sc->xmm[0], &r, 8);
        break;
    }
    case W64_HLE_FAST_COS: {
        double x; memcpy(&x, sc->xmm[0], 8);
        double r = cos(x);
        memset(sc->xmm[0], 0, 16); memcpy(sc->xmm[0], &r, 8);
        break;
    }
    case W64_HLE_FAST_TLS_GET: {
        uint32_t idx = (uint32_t)sc->r[1];
        uint64_t teb = se_teb(sc);
        if (teb) wr32(teb + TEB_LAST_ERROR, 0);
        if (idx < 64u) {
            sc->r[0] = rd64(teb + TEB_TLS_SLOTS + 8ull * idx);
        } else if (idx < 1088u) {
            uint64_t ex = rd64(teb + TEB_TLS_EXP);
            sc->r[0] = ex ? rd64(ex + 8ull * (uint64_t)(idx - 64u)) : 0ull;
        } else {
            sc->r[0] = 0ull;
        }
        break;
    }
    case W64_HLE_FAST_STRCAT_S: {
        char *dst = (char *)(uintptr_t)sc->r[1];
        size_t cap = (size_t)sc->r[2];
        const char *src = (const char *)(uintptr_t)sc->r[8];
        if (!dst || !cap || !src) { sc->r[0] = 22; break; }
        size_t dl = strlen(dst), sl = strlen(src);
        if (dl + sl >= cap) { dst[0] = 0; sc->r[0] = 34; break; }
        memcpy(dst + dl, src, sl + 1);
        sc->r[0] = 0;
        break;
    }
    case W64_HLE_FAST_STRCPY_S: {
        char *dst = (char *)(uintptr_t)sc->r[1];
        size_t cap = (size_t)sc->r[2];
        const char *src = (const char *)(uintptr_t)sc->r[8];
        if (!dst || !cap || !src) { sc->r[0] = 22; break; }
        size_t sl = strlen(src);
        if (sl >= cap) { dst[0] = 0; sc->r[0] = 34; break; }
        memcpy(dst, src, sl + 1);
        sc->r[0] = 0;
        break;
    }
    case W64_HLE_FAST_STRNCPY_S: {
        char *dst = (char *)(uintptr_t)sc->r[1];
        size_t cap = (size_t)sc->r[2];
        const char *src = (const char *)(uintptr_t)sc->r[8];
        size_t cnt = (size_t)sc->r[9];
        if (!dst || !cap || (!src && cnt)) { sc->r[0] = 22; break; }
        if (!cnt) { dst[0] = 0; sc->r[0] = 0; break; }
        if (cnt == (size_t)-1) {
            size_t sl = strlen(src);
            size_t n = sl < cap - 1 ? sl : cap - 1;
            memcpy(dst, src, n); dst[n] = 0;
            sc->r[0] = (sl >= cap) ? 80 /* STRUNCATE */ : 0;
        } else {
            size_t sl = strnlen(src, cnt);
            if (sl >= cap) { dst[0] = 0; sc->r[0] = 34; break; }
            memcpy(dst, src, sl); dst[sl] = 0;
            sc->r[0] = 0;
        }
        break;
    }
    case W64_HLE_FAST_STRLEN: {
        const char *s = (const char *)(uintptr_t)sc->r[1];
        sc->r[0] = s ? (uint64_t)strlen(s) : 0;
        break;
    }
    case W64_HLE_FAST_WCSLEN: {
        const uint16_t *s = (const uint16_t *)(uintptr_t)sc->r[1];
        size_t n = 0;
        if (s) while (s[n]) n++;
        sc->r[0] = (uint64_t)n;
        break;
    }
    case W64_HLE_FAST_WCSCPY_S: {
        uint16_t *dst = (uint16_t *)(uintptr_t)sc->r[1];
        size_t cap = (size_t)sc->r[2];
        const uint16_t *src = (const uint16_t *)(uintptr_t)sc->r[8];
        if (!dst || !cap || !src) { sc->r[0] = 22; break; }
        size_t n = 0;
        while (n < cap && src[n]) n++;
        if (n >= cap) { dst[0] = 0; sc->r[0] = 34; break; }
        memcpy(dst, src, (n + 1) * 2);
        sc->r[0] = 0;
        break;
    }
    case W64_HLE_FAST_YIELD:   /* SwitchToThread: wave12 item 6 */
        w64_yield_backoff();
        sc->r[0] = 1;
        break;
    case W64_HLE_FAST_GET_TICK:   /* GetTickCount/timeGetTime: wave12 item 2 */
        sc->r[0] = (uint32_t)w64_tick_ms();
        break;
    case W64_HLE_FAST_GET_TICK64:
        sc->r[0] = w64_tick_ms();
        break;
    case W64_HLE_FAST_QPF:
        if (sc->r[1]) wr64(sc->r[1], 10000000ull);
        sc->r[0] = 1;
        break;
    case W64_HLE_FAST_TLS_SET: {
        uint32_t idx = (uint32_t)sc->r[1];
        if (idx >= 1088u) { sc->r[0] = 0; break; }
        uint64_t teb = se_teb(sc);
        if (idx < 64u) {
            wr64(teb + TEB_TLS_SLOTS + 8ull * idx, sc->r[2]);
        } else {
            uint64_t ex = rd64(teb + TEB_TLS_EXP);
            if (!ex) { ex = (uint64_t)(uintptr_t)calloc(1024, 8); wr64(teb + TEB_TLS_EXP, ex); }
            wr64(ex + 8ull * (uint64_t)(idx - 64u), sc->r[2]);
        }
        sc->r[0] = 1;
        break;
    }
    case W64_HLE_FAST_GET_LAST_ERROR: {
        uint64_t teb = se_teb(sc);
        sc->r[0] = teb ? rd32(teb + TEB_LAST_ERROR) : 0;
        break;
    }
    case W64_HLE_FAST_SET_LAST_ERROR: {
        uint64_t teb = se_teb(sc);
        if (teb) wr32(teb + TEB_LAST_ERROR, (uint32_t)sc->r[1]);
        break;
    }
    default: return 0;
    }
    sc->r[4] += 8;
    return 1;
}

/* Called by Cranelift JIT when a guest CALL/JMP lands outside PE images
 * (HLE sentinels 0xE5E3xxxx, DXVK native COM vtables, or return sentinel 0). */
/* 10116 (secao 27j): only for diagnostics -- the build uses
 * -fvisibility=hidden, so dladdr() in the guest sampler showed this
 * function as "? libmain". Default visibility + external linkage puts
 * the name in .dynsym so the next hosttop line names it. No hot-path
 * change (same code, same call through sc->dispatch). */
__attribute__((visibility("default")))
int32_t se_dispatch_bridge(SeCpu *sc, uint64_t target)
{
    uint64_t ret_addr = rd64(sc->r[4]);
    if (__builtin_expect(g_w64_prof_enabled, 0)) {
        CPU *pc = (CPU *)sc->execution_context;
        if (pc) pc->rip = ret_addr;
    }
    /* Superlog boundary accounting (opt-in): one volatile load
     * when off; when on, relaxed atomic counts + 1/1024 sampled
     * timing. Category/slot are recorded at the outcome site. */
    int sl_on = __builtin_expect(g_hp_superlog_enabled, 0);
    uint64_t sl_t0 = sl_on ? hp_sl_sample_begin() : 0;
    int64_t sl_slot = (sl_on && W64_IS_SENTINEL(target))
                          ? (int64_t)((target - HLE_BASE) / HLE_STRIDE)
                          : -1;
    if (W64_IS_SENTINEL(target)) {
        if (__builtin_expect(se_hle_fast(sc, target), 1)) {
            if (sl_on)
                hp_sl_boundary_note(HP_SL_B_HLE_FAST, sl_slot, sl_t0);
            sc->rip = ret_addr;
            return SE_OK;
        }
    } else if (__builtin_expect(w64_native_call_fast_r(sc->r, sc->xmm, target), 1)) {
        if (sl_on)
            hp_sl_boundary_note(HP_SL_B_COM_FAST, -1, sl_t0);
        sc->rip = ret_addr;
        return SE_OK;
    }
    CPU *c = (CPU *)sc->execution_context;
    if (!c) c = w64_cpu();
    sync_se_to_w64(c, sc);
    c->rip = ret_addr;
    dispatch(c, target);
    sync_w64_to_se(sc, c);
    if (sl_on)
        hp_sl_boundary_note(sl_slot >= 0 ? HP_SL_B_HLE_SLOW
                                         : HP_SL_B_SLOW,
                            sl_slot, sl_t0);
    sc->rip = ret_addr;
    return SE_OK;
}

/* C++ EH3/EH4 landing-pad wrapper invoked by Cranelift JIT ONLY for functions whose .pdata
 * unwind info has UNW_FLAG_EHANDLER or UNW_FLAG_UHANDLER (~3% of functions). */
static int32_t w64_jit_eh_call(SeCpu *sc, uint64_t func_va, SeNtFn64 func)
{
    es3_ehframe_t ef;
    jmp_buf jb;
    uint32_t saved_depth = sc->call_depth;
    uint64_t resume_pc = 0;
    es3_eh_push(&ef, func_va, &jb);
    for (;;) {
        if (_setjmp(jb) == 0) {
            int32_t rc = resume_pc ? w64_jit_call_raw(sc, resume_pc) : func(sc);
            es3_eh_pop(&ef);
            return rc;
        }
        /* es3_eh_throw caught an exception in func_va and unwound w64 CPU *c! */
        CPU *c = (CPU *)sc->execution_context;
        if (!c) c = w64_cpu();
        sc->call_depth = saved_depth;
        sc->error = SE_OK;
        sync_w64_to_se(sc, c);
        resume_pc = ef.resume;
    }
}

static int g_jit_ready;

int w64_jit_setup(const char *userdir)
{
    if (g_nmods <= 0) return -1;
    char cdir[1200];
    snprintf(cdir, sizeof cdir, "%s/jit_cache", userdir && *userdir ? userdir : ".");
    mkdir(cdir, 0777);
    w64_jit_set_eh_hook((void *)(uintptr_t)w64_jit_eh_call);
    if (w64_jit_init(g_mods[0].base, (const uint8_t *)(uintptr_t)g_mods[0].base,
                     (size_t)g_mods[0].size, cdir) != 0) {
        w64_log("[jit] w64_jit_init failed");
        return -1;
    }
    for (int i = 1; i < g_nmods; i++) {
        if (w64_jit_add_image(g_mods[i].base, (const uint8_t *)(uintptr_t)g_mods[i].base,
                              (size_t)g_mods[i].size) != 0) {
            w64_log("[jit] w64_jit_add_image failed for %s", g_mods[i].spec->name);
            return -1;
        }
    }
    uint64_t comp = 0, cached = 0;
    w64_jit_stats(&comp, &cached);
    w64_log("[jit] Lazy JIT ready (%d PE images, %llu cached functions from %s)",
            g_nmods, (unsigned long long)cached, cdir);
    g_jit_ready = 1;
    return 0;
}

typedef struct w64_sj_frame {
    struct w64_sj_frame *prev;
    jmp_buf jb;
    es3_ehframe_t *saved_eh;
    uint64_t resume_pc;
} w64_sj_frame_t;
/* One TLS block for the per-thread JIT state: on Android (-fPIC) each
 * separate __thread variable costs its own TLSDESC resolver call per
 * access, so the three pointers share one block resolved once. */
static __thread struct {
    SeCpu *secpu;
    SeCpu *active_secpu;
    w64_sj_frame_t *sj_frame;
} se_tls;

int w64_jit_longjmp(CPU *c, uint64_t target_rip)
{
    (void)c;
    if (!se_tls.sj_frame) return 0;
    se_tls.sj_frame->resume_pc = target_rip;
    _longjmp(se_tls.sj_frame->jb, 1);
    return 1;
}

void w64_jit_sync_fault(CPU *c)
{
    if (c && se_tls.active_secpu) sync_se_to_w64(c, se_tls.active_secpu);
}

int w64_jit_dispatch(CPU *c, uint64_t target)
{
    if (!g_jit_ready) return 0;
    SeCpu *sc = se_tls.secpu;
    SeCpu *volatile prev_active = se_tls.active_secpu;
    int nested = (sc != NULL);
    SeCpu local_sc;
    if (!sc) {
        /* SeCpu is 64-byte aligned (align(64), 6784 B): glibc calloc only
         * guarantees 16 B, so allocate with aligned_alloc and zero it. */
        sc = (SeCpu *)aligned_alloc(64, sizeof(SeCpu));
        if (!sc) { w64_log("[jit] SeCpu alloc failed"); return 0; }
        memset(sc, 0, sizeof(SeCpu));
        se_tls.secpu = sc;
    } else {
        /* Nested host->guest callback (e.g. WndProc, TLS callback, catch funclet):
         * use a fresh frame-local SeCpu so outer SeCpu call_depth/error stay intact. */
        memset(&local_sc, 0, sizeof local_sc);
        /* Same thread: share the outer SeCpu's dispatcher L1
         * (10105) instead of falling back to the TLS L1. */
        local_sc.l1_cache = se_tls.secpu->l1_cache;
        sc = &local_sc;
    }
    SeCpu *volatile sc_v = sc;
    CPU *volatile c_v = c;
    volatile uint64_t entry_ret = c->rsp ? rd64(c->rsp) : 0;

    sc->dispatch = se_dispatch_bridge;
    sc->cpuid = se_cpuid_cb;
    sc->xgetbv = se_xgetbv_cb;
    sc->call_limit = 16384;
    sc->step_limit = UINT64_MAX;
    sc->error = SE_OK;
    sc->execution_context = c;
    sync_w64_to_se(sc, c);
    se_tls.active_secpu = sc;

    w64_sj_frame_t sj;
    sj.prev = se_tls.sj_frame;
    sj.saved_eh = es3_eh_get_top();
    sj.resume_pc = 0;
    se_tls.sj_frame = &sj;

    int32_t rc;
    if (_setjmp(sj.jb) == 0) {
        rc = w64_jit_call(sc_v, target);
    } else {
        /* Guest longjmp() unwound across host/JIT stack frames: restore EH top,
         * reset profiler HLE slot (which was left on longjmp when _longjmp skipped dispatch epilogue),
         * sync restored Win64 regs into SeCpu, and resume guest execution cleanly
         * (including stepping back up guest callers on RET until entry_ret). */
        w64_reset_prof_slot();
        es3_eh_set_top(sj.saved_eh);
        sc_v->call_depth = 0;
        sc_v->error = SE_OK;
        sc_v->return_prediction_depth = 0;
        sync_w64_to_se(sc_v, c_v);
        se_tls.active_secpu = sc_v;
        uint64_t next_pc = sj.resume_pc;
        rc = SE_OK;
        while (rc == SE_OK && next_pc != entry_ret && next_pc != 0) {
            rc = w64_jit_call_raw(sc_v, next_pc);
            next_pc = sc_v->rip;
        }
    }

    se_tls.sj_frame = sj.prev;
    se_tls.active_secpu = prev_active;
    sync_se_to_w64(c_v, sc_v);
    /* 10105: if the dispatcher L1 was first allocated inside
     * this nested callback (outer slot was still null at entry,
     * so local_sc got the allocation), propagate it back to the
     * heap SeCpu instead of leaking it with the stack frame and
     * allocating a second, cold L1 on the next outer dispatch.
     * Never overwrite an outer slot filled meanwhile (deeper
     * nesting): that L1 stays canonical, this one is dropped
     * (telemetry pending in it is lost, as with a dying thread).
     * 10106 default (unset/0) leaves both slots null: no-op;
     * HP_JIT_L1_SECPU=1 (or 2, 64-byte aligned SeCpu) opts into the SeCpu L1. */
    if (nested && se_tls.secpu && local_sc.l1_cache && !se_tls.secpu->l1_cache)
        se_tls.secpu->l1_cache = local_sc.l1_cache;
    if (rc != SE_OK) {
        w64_fatal(c_v, "[jit] execution error rc=%d err=%d target=%#llx rip=%#llx",
                  rc, sc_v->error, (unsigned long long)target, (unsigned long long)sc_v->rip);
    }
    return 1;
}
#endif /* W64_LAZY_JIT */
