/*
 * hp_boundary.h - safe guest/host boundary fast-path helpers
 * (10104 scalar COM dedup, 10105 array COM dedup). Pure,
 * header-only, C11; the host
 * harness is tools/test_boundary.c. Nothing here touches
 * resolution/ResizeBuffers/swapchain, re7.exe, the five
 * black-screen suspect flags, TSO, samplerLodBias/useEarlyDiscard
 * or the re2jit-v8 cache.
 *
 * 1. Small memcpy/memmove/memset (1..16 B) inlined with
 *    overlapping head/tail accesses that stay strictly inside
 *    [dst, dst+n) / [src, src+n): no libc call, no NEON (so the
 *    HP_NEON_COPY=0 black-screen gate does not disable this),
 *    and every load completes before any store, which gives
 *    exact memmove semantics even for overlapping ranges
 *    (memcpy overlap is UB in C; the guest gets memmove
 *    semantics, same policy as hp_wave13.h).
 * 2. Exact sqrtf/sqrt: the hardware instruction (AArch64 fsqrt,
 *    x86-64 sqrtss/sqrtsd), IEEE-754 correctly rounded, bit
 *    identical to a correctly rounded libm sqrtf/sqrt for every
 *    input incl. -0, subnormals, +inf and NaN (sNaN is quieted,
 *    as sqrtss does). This only drops the libm call and its
 *    errno branch: guest errno was never written by either the
 *    old fast path or the slow CRT entry points, and guest
 *    MXCSR exception flags were never updated either, so no
 *    guest-visible behaviour changes. Approximate math
 *    (rsqrt estimates, polynomial sin/cos/pow) is deliberately
 *    NOT here: tools/test_boundary.c measures how often a
 *    typical rsqrt approximation differs in bits from the exact
 *    result -- that is the proof it stays out.
 * 3. COM redundant-setter dedup cache (native_call.c): direct-
 *    mapped, seqlock-read entries keyed by (context, method)
 *    storing the exact argument tuple of the last forwarded
 *    call. Only scalar/pointer setters whose whole state is the
 *    argument tuple are classified dedup-able here
 *    (gfx/hp_d3d11.cpp); array setters live in section 4, keyed
 *    by array contents. Invalidation: ClearState /
 *    ExecuteCommandList / FinishCommandList /
 *    SwapDeviceContextState / SOSetTargets drop the context's
 *    entries; a Release returning 0 drops entries naming that
 *    object as context or bound argument (ABA guard). Writers
 *    serialise on the caller's mutex; readers are lock-free and
 *    can never observe a torn tuple (seqlock retry). Same
 *    context+method from two threads at once is outside the
 *    D3D11 contract (immediate contexts are single-threaded,
 *    deferred contexts are per-thread), and even then the worst
 *    outcome is one redundant or one skipped identical set.
 *    HP_COM_DEDUP=0 in native_call.c restores forwarding every
 *    call exactly as before.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdatomic.h>
#include <math.h>

/* ------------------------------------------------------------------ */
/* 1. Small copies/fills                                               */
/* ------------------------------------------------------------------ */
static inline uint64_t hp_bnd_ld64(const uint8_t *p)
{ uint64_t v; memcpy(&v, p, 8); return v; }
static inline uint32_t hp_bnd_ld32(const uint8_t *p)
{ uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint16_t hp_bnd_ld16(const uint8_t *p)
{ uint16_t v; memcpy(&v, p, 2); return v; }
static inline void hp_bnd_st64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static inline void hp_bnd_st32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline void hp_bnd_st16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }

/* n in 1..16. All loads first, then stores: overlap-safe. */
static inline void hp_bnd_small_copy(uint8_t *d, const uint8_t *s, size_t n)
{
    if (n >= 8) {
        uint64_t a = hp_bnd_ld64(s);
        uint64_t b = hp_bnd_ld64(s + n - 8);
        hp_bnd_st64(d, a);
        hp_bnd_st64(d + n - 8, b);
    } else if (n >= 4) {
        uint32_t a = hp_bnd_ld32(s);
        uint32_t b = hp_bnd_ld32(s + n - 4);
        hp_bnd_st32(d, a);
        hp_bnd_st32(d + n - 4, b);
    } else if (n >= 2) {
        uint16_t a = hp_bnd_ld16(s);
        uint8_t b = s[n - 1];
        hp_bnd_st16(d, a);
        d[n - 1] = b;
    } else {
        d[0] = s[0];
    }
}

/* Returns 1 when handled inline (n <= 16), 0 when the caller must
 * take its existing medium/large path. n == 0 is handled (no-op),
 * matching the old guards that skipped the copy but returned dst. */
static inline int hp_bnd_memcpy_small(void *dst, const void *src, size_t n)
{
    if (n > 16) return 0;
    if (n) hp_bnd_small_copy((uint8_t *)dst, (const uint8_t *)src, n);
    return 1;
}
static inline int hp_bnd_memmove_small(void *dst, const void *src, size_t n)
{
    return hp_bnd_memcpy_small(dst, src, n); /* load-all-first = memmove */
}
static inline int hp_bnd_memset_small(void *dst, int v, size_t n)
{
    if (n > 16) return 0;
    if (!n) return 1;
    uint8_t *d = (uint8_t *)dst;
    uint64_t pat = (uint8_t)v;
    pat |= pat << 8; pat |= pat << 16; pat |= pat << 32;
    if (n >= 8) {
        hp_bnd_st64(d, pat);
        hp_bnd_st64(d + n - 8, pat);
    } else if (n >= 4) {
        hp_bnd_st32(d, (uint32_t)pat);
        hp_bnd_st32(d + n - 4, (uint32_t)pat);
    } else if (n >= 2) {
        hp_bnd_st16(d, (uint16_t)pat);
        d[n - 1] = (uint8_t)v;
    } else {
        d[0] = (uint8_t)v;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* 2. Exact sqrt                                                       */
/* ------------------------------------------------------------------ */
static inline float hp_bnd_sqrtf_exact(float x)
{
#if defined(__aarch64__)
    float r;
    __asm__("fsqrt %s0, %s1" : "=w"(r) : "w"(x));
    return r;
#elif defined(__x86_64__) && defined(__SSE__)
    float r;
    __asm__("sqrtss %1, %0" : "=x"(r) : "x"(x));
    return r;
#else
    return sqrtf(x);
#endif
}
static inline double hp_bnd_sqrt_exact(double x)
{
#if defined(__aarch64__)
    double r;
    __asm__("fsqrt %d0, %d1" : "=w"(r) : "w"(x));
    return r;
#elif defined(__x86_64__) && defined(__SSE2__)
    double r;
    __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(x));
    return r;
#else
    return sqrt(x);
#endif
}

/* ------------------------------------------------------------------ */
/* 3. COM redundant-setter dedup cache                                 */
/* ------------------------------------------------------------------ */
#define HP_BND_COM_N 256u /* direct-mapped entries, collisions evict */

typedef struct {
    _Atomic uint64_t seq; /* seqlock: odd = writer active */
    uint64_t ctx, fn;     /* key; ctx == 0 = empty. fn carries the
                           * vtable slot in its top byte (10107,
                           * audit H1: native_call.c com_dedup_key),
                           * so two methods can never share an entry
                           * even if the linker folded their code. */
    uint64_t epoch;       /* 10107 (audit M1): writer epoch the
                           * entry was recorded under. A record
                           * dropped by the opt-in trylock path bumps
                           * the epoch, so a stale entry left behind
                           * can never hit after state moved on. */
    uint64_t a, b, c;     /* exact argument tuple (shape per kind) */
    uint32_t factor[4];   /* OMSetBlendState factor bits, else 0 */
} hp_bnd_com_ent_t;

typedef struct {
    hp_bnd_com_ent_t ent[HP_BND_COM_N];
} hp_bnd_com_cache_t;

static inline uint32_t hp_bnd_com_index(uint64_t ctx, uint64_t fn)
{
    uint64_t h = (ctx >> 4) ^ (fn >> 4);
    h *= 0x9E3779B97F4A7C15ull;
    return (uint32_t)(h >> 56) & (HP_BND_COM_N - 1);
}

/* Lock-free reader: 1 only when a complete, untorn entry proves
 * the identical (ctx, fn, a, b, c, factor) call was the last one
 * forwarded for that slot. Any doubt returns 0 (forward). */
static inline int hp_bnd_com_hit(const hp_bnd_com_cache_t *cache,
                                 uint64_t ctx, uint64_t fn, uint64_t epoch,
                                 uint64_t a, uint64_t b, uint64_t c,
                                 const uint32_t factor[4])
{
    const hp_bnd_com_ent_t *e = &cache->ent[hp_bnd_com_index(ctx, fn)];
    for (int tries = 0; tries < 4; tries++) {
        uint64_t s1 = atomic_load_explicit(&e->seq, memory_order_acquire);
        if (s1 & 1) continue;
        uint64_t ectx = e->ctx, efn = e->fn, eepoch = e->epoch;
        uint64_t ea = e->a, eb = e->b, ec = e->c;
        uint32_t f0 = e->factor[0], f1 = e->factor[1];
        uint32_t f2 = e->factor[2], f3 = e->factor[3];
        atomic_thread_fence(memory_order_acquire);
        uint64_t s2 = atomic_load_explicit(&e->seq, memory_order_relaxed);
        if (s1 != s2) continue;
        if (!ectx || ectx != ctx || efn != fn || eepoch != epoch) return 0;
        if (ea != a || eb != b || ec != c) return 0;
        if (factor && (f0 != factor[0] || f1 != factor[1] ||
                       f2 != factor[2] || f3 != factor[3]))
            return 0;
        return 1;
    }
    return 0; /* writer kept winning: forward, never guess */
}

/* Writer side: caller holds its writer mutex (native_call.c) so
 * seq transitions never interleave between writers. */
static inline void hp_bnd_com_store(hp_bnd_com_cache_t *cache,
                                    uint64_t ctx, uint64_t fn, uint64_t epoch,
                                    uint64_t a, uint64_t b, uint64_t c,
                                    const uint32_t factor[4])
{
    hp_bnd_com_ent_t *e = &cache->ent[hp_bnd_com_index(ctx, fn)];
    uint64_t s = atomic_load_explicit(&e->seq, memory_order_relaxed);
    atomic_store_explicit(&e->seq, s + 1, memory_order_release);
    /* seq_cst fence: a release store alone does not stop the plain
     * tuple writes below from being reordered before the odd-seq
     * store (compiler/ARM store-store), which would let a reader
     * accept a torn tuple under the old even seq. */
    atomic_thread_fence(memory_order_seq_cst);
    e->ctx = ctx; e->fn = fn; e->epoch = epoch; e->a = a; e->b = b; e->c = c;
    e->factor[0] = factor ? factor[0] : 0;
    e->factor[1] = factor ? factor[1] : 0;
    e->factor[2] = factor ? factor[2] : 0;
    e->factor[3] = factor ? factor[3] : 0;
    atomic_store_explicit(&e->seq, s + 2, memory_order_release);
}

/* Drop every entry for one context (ClearState / Execute /
 * Finish), or every entry naming obj as context or bound
 * argument (Release to zero). Writer mutex held by caller. */
static inline void hp_bnd_com_invalidate_ctx(hp_bnd_com_cache_t *cache,
                                             uint64_t ctx)
{
    for (uint32_t i = 0; i < HP_BND_COM_N; i++) {
        hp_bnd_com_ent_t *e = &cache->ent[i];
        if (e->ctx != ctx) continue;
        uint64_t s = atomic_load_explicit(&e->seq, memory_order_relaxed);
        atomic_store_explicit(&e->seq, s + 1, memory_order_release);
        atomic_thread_fence(memory_order_seq_cst); /* see hp_bnd_com_store */
        e->ctx = 0; e->fn = 0; e->epoch = 0; e->a = e->b = e->c = 0;
        atomic_store_explicit(&e->seq, s + 2, memory_order_release);
    }
}
static inline void hp_bnd_com_invalidate_obj(hp_bnd_com_cache_t *cache,
                                             uint64_t obj)
{
    if (!obj) return;
    for (uint32_t i = 0; i < HP_BND_COM_N; i++) {
        hp_bnd_com_ent_t *e = &cache->ent[i];
        if (!e->ctx) continue;
        if (e->ctx != obj && e->a != obj && e->b != obj && e->c != obj)
            continue;
        uint64_t s = atomic_load_explicit(&e->seq, memory_order_relaxed);
        atomic_store_explicit(&e->seq, s + 1, memory_order_release);
        atomic_thread_fence(memory_order_seq_cst); /* see hp_bnd_com_store */
        e->ctx = 0; e->fn = 0; e->epoch = 0; e->a = e->b = e->c = 0;
        atomic_store_explicit(&e->seq, s + 2, memory_order_release);
    }
}

/* ------------------------------------------------------------------ */
/* 4. COM array-setter dedup cache (10105)                             */
/* ------------------------------------------------------------------ */
/* Same seqlock discipline as section 3, for setters whose state
 * is an array of pointers / small structs: *SetConstantBuffers,
 * *SetShaderResources, *SetSamplers, OMSetRenderTargets,
 * RSSetViewports, RSSetScissorRects, IASetVertexBuffers.
 * The stored tuple is the array CONTENTS (native_call.c copies
 * them out of guest memory, count-capped), never the array
 * pointer: contents changing behind the same pointer is a miss,
 * and binding the identical pointers again is redundant in
 * DXVK regardless of resource contents (Map/Update dirty
 * tracking does not go through the bind call).
 *
 * Hazard rule (two directional generations per context):
 * DXVK internally unbinds a resource bound as SRV when it is
 * bound as RT/UAV and vice versa. SRV entries carry gen_srv,
 * RT entries carry gen_rt. A forwarded SRV set bumps only
 * gen_rt (it may have unbound an RT, never another SRV -- so
 * repeated VS+PS SRV sets both hit); a forwarded RT set bumps
 * only gen_srv; a forwarded UAV set (NK_HAZARD in
 * native_call.c: CSSetUnorderedAccessViews /
 * OMSetRenderTargetsAndUnorderedAccessViews) bumps both.
 * CB/sampler/VB/viewport/scissor binds are never
 * hazard-unbound: they record gen 0 and never bump, so hazard
 * traffic cannot evict them. A skipped call reaches no DXVK
 * code, so it cannot trigger an unbind either -- a generation
 * only moves on forwarded hazard-capable calls, which is
 * exactly when DXVK state may have diverged from the tuples.
 * Other invalidators (native_call.c classify): a forwarded
 * *SetConstantBuffers1 drops the context's CB-class entries
 * (same slots, different window state the plain CB tuple does
 * not capture; SRV/sampler/etc. entries survive);
 * SwapDeviceContextState and SOSetTargets drop every entry of
 * the context (whole-state swap / stream-output write hazard).
 * 10106: opt-in HP_COM_DEDUP_ARR=1 only; unset/0 (or
 * HP_COM_DEDUP=0) forwards everything, as in 10104. */
#define HP_BND_COM_ARR_N 256u
#define HP_BND_COM_ARR_ELEMS 8u

/* Array-setter classes: which hazard generation (if any) an
 * entry carries, and which invalidator can drop it. */
enum {
    HP_BND_CLS_NONE = 0, /* sampler/VB/viewport/scissor: gen 0 */
    HP_BND_CLS_CB   = 1, /* *SetConstantBuffers: gen 0, dropped by *SetConstantBuffers1 */
    HP_BND_CLS_SRV  = 2, /* *SetShaderResources: gen_srv */
    HP_BND_CLS_RT   = 3  /* OMSetRenderTargets: gen_rt */
};

/* Per-context directional hazard generations (see above).
 * native_call.c keeps one per context slot in atomics and
 * mirrors these transitions; the pure form here is what
 * tools/test_boundary.c drives in its integration sequences. */
typedef struct {
    uint64_t gen_srv; /* bumped by forwarded RT and UAV sets */
    uint64_t gen_rt;  /* bumped by forwarded SRV and UAV sets */
} hp_bnd_hazard_gen_t;

/* Generation an entry of this class is recorded/checked under. */
static inline uint64_t hp_bnd_gen_for_class(uint32_t cls,
                                            const hp_bnd_hazard_gen_t *g)
{
    if (cls == HP_BND_CLS_SRV) return g->gen_srv;
    if (cls == HP_BND_CLS_RT) return g->gen_rt;
    return 0; /* CB/sampler/VB/viewport/scissor: never unbound */
}

/* A set of this class was forwarded: bump the opposite side's
 * generation (this bind may have hazard-unbound it) and return
 * the generation to record this entry under. */
static inline uint64_t hp_bnd_gen_forwarded(hp_bnd_hazard_gen_t *g,
                                            uint32_t cls)
{
    if (cls == HP_BND_CLS_SRV) g->gen_rt++;
    else if (cls == HP_BND_CLS_RT) g->gen_srv++;
    return hp_bnd_gen_for_class(cls, g);
}

/* A UAV set was forwarded (never deduped itself): it may have
 * hazard-unbound both SRV and RT binds. */
static inline void hp_bnd_gen_bump_uav(hp_bnd_hazard_gen_t *g)
{
    g->gen_srv++;
    g->gen_rt++;
}

typedef struct {
    _Atomic uint64_t seq;
    uint64_t ctx, fn;
    uint64_t start;   /* start slot, or DSV pointer for OMSetRenderTargets */
    uint64_t gen;     /* directional hazard gen at record time, 0 = none */
    uint32_t count;   /* element count; ~0u = poisoned, never hits */
    uint32_t cls;     /* HP_BND_CLS_* */
    uint64_t elems[HP_BND_COM_ARR_ELEMS];
    uint64_t aux[HP_BND_COM_ARR_ELEMS]; /* VB stride|offset, VP tail */
} hp_bnd_com_arr_ent_t;

typedef struct {
    hp_bnd_com_arr_ent_t ent[HP_BND_COM_ARR_N];
} hp_bnd_com_arr_cache_t;

static inline int hp_bnd_com_arr_hit(const hp_bnd_com_arr_cache_t *cache,
                                     uint64_t ctx, uint64_t fn,
                                     uint64_t start, uint64_t gen,
                                     uint32_t count,
                                     const uint64_t elems[HP_BND_COM_ARR_ELEMS],
                                     const uint64_t aux[HP_BND_COM_ARR_ELEMS])
{
    if (count == ~0u) return 0; /* poison marker never hits */
    const hp_bnd_com_arr_ent_t *e =
        &cache->ent[hp_bnd_com_index(ctx, fn) & (HP_BND_COM_ARR_N - 1)];
    for (int tries = 0; tries < 4; tries++) {
        uint64_t s1 = atomic_load_explicit(&e->seq, memory_order_acquire);
        if (s1 & 1) continue;
        uint64_t ectx = e->ctx, efn = e->fn;
        uint64_t estart = e->start, egen = e->gen;
        uint32_t ecount = e->count;
        uint64_t ee[HP_BND_COM_ARR_ELEMS], ea[HP_BND_COM_ARR_ELEMS];
        for (uint32_t i = 0; i < HP_BND_COM_ARR_ELEMS; i++) {
            ee[i] = e->elems[i];
            ea[i] = e->aux[i];
        }
        atomic_thread_fence(memory_order_acquire);
        uint64_t s2 = atomic_load_explicit(&e->seq, memory_order_relaxed);
        if (s1 != s2) continue;
        if (!ectx || ectx != ctx || efn != fn) return 0;
        if (estart != start || egen != gen || ecount != count) return 0;
        for (uint32_t i = 0; i < HP_BND_COM_ARR_ELEMS; i++)
            if (ee[i] != elems[i] || ea[i] != aux[i]) return 0;
        return 1;
    }
    return 0;
}

static inline void hp_bnd_com_arr_store(hp_bnd_com_arr_cache_t *cache,
                                        uint64_t ctx, uint64_t fn,
                                        uint64_t start, uint64_t gen,
                                        uint32_t cls, uint32_t count,
                                        const uint64_t elems[HP_BND_COM_ARR_ELEMS],
                                        const uint64_t aux[HP_BND_COM_ARR_ELEMS])
{
    hp_bnd_com_arr_ent_t *e =
        &cache->ent[hp_bnd_com_index(ctx, fn) & (HP_BND_COM_ARR_N - 1)];
    uint64_t s = atomic_load_explicit(&e->seq, memory_order_relaxed);
    atomic_store_explicit(&e->seq, s + 1, memory_order_release);
    atomic_thread_fence(memory_order_seq_cst); /* see hp_bnd_com_store */
    e->ctx = ctx; e->fn = fn; e->start = start; e->gen = gen;
    e->cls = cls; e->count = count;
    for (uint32_t i = 0; i < HP_BND_COM_ARR_ELEMS; i++) {
        e->elems[i] = elems ? elems[i] : 0;
        e->aux[i] = aux ? aux[i] : 0;
    }
    atomic_store_explicit(&e->seq, s + 2, memory_order_release);
}

static inline void hp_bnd_com_arr_invalidate_ctx(hp_bnd_com_arr_cache_t *cache,
                                                 uint64_t ctx)
{
    for (uint32_t i = 0; i < HP_BND_COM_ARR_N; i++) {
        hp_bnd_com_arr_ent_t *e = &cache->ent[i];
        if (e->ctx != ctx) continue;
        uint64_t s = atomic_load_explicit(&e->seq, memory_order_relaxed);
        atomic_store_explicit(&e->seq, s + 1, memory_order_release);
        atomic_thread_fence(memory_order_seq_cst);
        e->ctx = 0; e->fn = 0; e->cls = HP_BND_CLS_NONE; e->count = ~0u;
        atomic_store_explicit(&e->seq, s + 2, memory_order_release);
    }
}
static inline void hp_bnd_com_arr_invalidate_obj(hp_bnd_com_arr_cache_t *cache,
                                                 uint64_t obj)
{
    if (!obj) return;
    for (uint32_t i = 0; i < HP_BND_COM_ARR_N; i++) {
        hp_bnd_com_arr_ent_t *e = &cache->ent[i];
        if (!e->ctx) continue;
        int match = (e->ctx == obj || e->start == obj);
        for (uint32_t j = 0; !match && j < HP_BND_COM_ARR_ELEMS; j++)
            match = (e->elems[j] == obj);
        if (!match) continue;
        uint64_t s = atomic_load_explicit(&e->seq, memory_order_relaxed);
        atomic_store_explicit(&e->seq, s + 1, memory_order_release);
        atomic_thread_fence(memory_order_seq_cst);
        e->ctx = 0; e->fn = 0; e->cls = HP_BND_CLS_NONE; e->count = ~0u;
        atomic_store_explicit(&e->seq, s + 2, memory_order_release);
    }
}

/* Drop only one class of one context (forwarded
 * *SetConstantBuffers1 -> HP_BND_CLS_CB): the plain CB tuple
 * cannot see the CB1 window state, but SRV/sampler/etc. state
 * is untouched by a CB1 set and keeps hitting. Writer mutex
 * held by caller. */
static inline void hp_bnd_com_arr_invalidate_class(hp_bnd_com_arr_cache_t *cache,
                                                   uint64_t ctx, uint32_t cls)
{
    for (uint32_t i = 0; i < HP_BND_COM_ARR_N; i++) {
        hp_bnd_com_arr_ent_t *e = &cache->ent[i];
        if (e->ctx != ctx || e->cls != cls) continue;
        uint64_t s = atomic_load_explicit(&e->seq, memory_order_relaxed);
        atomic_store_explicit(&e->seq, s + 1, memory_order_release);
        atomic_thread_fence(memory_order_seq_cst);
        e->ctx = 0; e->fn = 0; e->cls = HP_BND_CLS_NONE; e->count = ~0u;
        atomic_store_explicit(&e->seq, s + 2, memory_order_release);
    }
}
