/*
 * test_boundary.c - host harness for the 10104 safe boundary
 * fast-paths: small memcpy/memmove/memset inline, exact hardware
 * sqrtf/sqrt, TID/TLS classify + TEB contents, recursive
 * CriticalSection, TryAcquireSRWLock fast kinds, symbol
 * resolution cache (positive + negative + late registration),
 * COM redundant-setter dedup cache, and the approximate-math
 * rejection proof (bit-mismatch rate of an rsqrt approximation).
 *
 * Build & run (from repo root):
 *   gcc -g -fsanitize=address,undefined -Iruntime/src \
 *       -Iruntime/include tools/test_boundary.c \
 *       -o /tmp/test_boundary -lpthread -lm
 *   /tmp/test_boundary
 *   HP_NEON_COPY=0 HP_SYM_CACHE=0 /tmp/test_boundary
 * Both runs must pass (small copies are not NEON and must work
 * with HP_NEON_COPY=0; HP_SYM_CACHE=0 restores the old scans
 * with identical results).
 */
#define _GNU_SOURCE
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "w64.h"
#include "hp_boundary.h"
#include "hp_wave13.h"

/* ---- host stubs for core.c/k32_sync.c externs ---- */
uint64_t es3_eh_image_base;
w64_module_t g_mods[W64_MAX_MODULES];
int g_nmods;
const w64_modspec_t w64_modspecs[1] = { { 0 } };
const int w64_nmodspecs = 0;
char w64_gamedir[1024] = ".";
char w64_userdir[1024] = "./user";
void w64_fonts_init(void) {}
void w64_memreport_start(void) {}
int w64_module_attach(w64_module_t *m) { (void)m; return 0; }
w64_module_t *w64_module_by_va(uint64_t va) { (void)va; return NULL; }
w64_module_t *w64_module_find(const char *name) { (void)name; return NULL; }
w64_module_t *w64_module_by_base(uint64_t base) { (void)base; return NULL; }
uint64_t w64_module_export(w64_module_t *m, const char *name)
{ (void)m; (void)name; return 0; }
int w64_modules_init(const char *gamedir) { (void)gamedir; return 0; }
void w64_modules_thread_attach(CPU *c) { (void)c; }
int w64_native_code(uint64_t va) { (void)va; return 0; }
void w64_native_call(CPU *c, uint64_t fn) { (void)c; (void)fn; }
int w64_reported_cpus(void) { return 8; }
uint64_t w64_tls_array_new(void)
{ return (uint64_t)(uintptr_t)calloc(1, 4096); }
void w64_tls_array_free(uint64_t arr) { free((void *)(uintptr_t)arr); }
void hp_guest_sample_start(void) {}
void hp_guest_sample_unblock_self(void) {}
void hp_superlog_start(void) {}
void hp_cheats_init(void) {}
void hp_scan_init(void) {}
int hp_w9_telem_mult(void) { return 1; }
int hp_wave4_frame_pressure(void) { return 0; }

#include "../runtime/src/core.c"
#include "../runtime/src/k32_sync.c"

static uint64_t call_hle(void (*fn)(CPU *), uint64_t a0, uint64_t a1,
                         uint64_t a2, uint64_t a3)
{
    static uint64_t stack[64];
    CPU c;
    memset(&c, 0, sizeof c);
    stack[8] = 0xDEAD0000ull;
    c.rsp = (uint64_t)(uintptr_t)&stack[8];
    c.rcx = a0; c.rdx = a1; c.r8 = a2; c.r9 = a3;
    fn(&c);
    assert(c.rsp == (uint64_t)(uintptr_t)&stack[9]);
    return c.rax;
}

/* ---------------- small copies/fills ---------------- */
static void test_small_mem(void)
{
    uint8_t src[128], dst[128], ref[128];
    for (int i = 0; i < 128; i++) src[i] = (uint8_t)(i * 37 + 11);
    for (size_t n = 0; n <= 64; n++) {
        for (int off = 0; off < 8; off++) {
            memset(dst, 0xA5, sizeof dst);
            memset(ref, 0xA5, sizeof ref);
            memcpy(ref + off, src + off, n);
            hp_w13_memcpy(dst + off, src + off, n);
            assert(!memcmp(dst, ref, sizeof dst));
            memset(dst, 0xA5, sizeof dst);
            memset(ref, 0xA5, sizeof ref);
            memset(ref + off, 0x3C, n);
            hp_w13_memset(dst + off, 0x13C, n); /* value masked to byte */
            assert(!memcmp(dst, ref, sizeof dst));
        }
    }
    /* overlap: every shift, small and medium, vs memmove */
    for (int shift = -32; shift <= 32; shift++) {
        for (size_t n = 1; n <= 48; n++) {
            uint8_t a[128], b[128];
            for (int i = 0; i < 128; i++) a[i] = b[i] = (uint8_t)(i * 13 + 7);
            memmove(b + 48 + shift, b + 48, n);
            hp_w13_memmove(a + 48 + shift, a + 48, n);
            assert(!memcmp(a, b, sizeof a));
            for (int i = 0; i < 128; i++) a[i] = b[i] = (uint8_t)(i * 13 + 7);
            memmove(b + 48 + shift, b + 48, n);
            hp_w13_memcpy(a + 48 + shift, a + 48, n); /* overlap = memmove */
            assert(!memcmp(a, b, sizeof a));
        }
    }
    /* guard bytes: nothing outside [dst, dst+n) is touched */
    for (size_t n = 1; n <= 16; n++) {
        uint8_t buf[64];
        memset(buf, 0xEE, sizeof buf);
        hp_bnd_memset_small(buf + 24, 0x11, n);
        for (int i = 0; i < 64; i++)
            assert(buf[i] == (i >= 24 && i < 24 + (int)n ? 0x11 : 0xEE));
        memset(buf, 0xEE, sizeof buf);
        uint8_t s2[16];
        memset(s2, 0x22, sizeof s2);
        hp_bnd_memcpy_small(buf + 24, s2, n);
        for (int i = 0; i < 64; i++)
            assert(buf[i] == (i >= 24 && i < 24 + (int)n ? 0x22 : 0xEE));
    }
    assert(hp_bnd_memcpy_small(dst, src, 17) == 0);
    assert(hp_bnd_memset_small(dst, 0, 17) == 0);
    printf("small mem ok\n");
}

/* ---------------- exact sqrt + approx proof ---------------- */
static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static uint64_t dbits(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
static uint64_t rng_state = 0x123456789abcdef0ull;
static uint64_t rng(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}
static void test_sqrt_exact(void)
{
    const float specials[] = { 0.0f, -0.0f, 1.0f, 2.0f, 4.0f, 0.25f,
        1e-45f, 1e-40f, 1e-30f, 1e30f, 3.4028235e38f, INFINITY,
        -1.0f, -INFINITY, NAN };
    for (size_t i = 0; i < sizeof specials / sizeof specials[0]; i++) {
        float x = specials[i];
        float a = hp_bnd_sqrtf_exact(x), b = sqrtf(x);
        if (isnan(a) || isnan(b)) {
            assert(isnan(a) && isnan(b));
            assert(signbit(a) == signbit(b));
        } else {
            assert(fbits(a) == fbits(b));
        }
    }
    long nan_payload_diff = 0;
    for (int i = 0; i < 2000000; i++) {
        uint32_t u = (uint32_t)rng();
        float x; memcpy(&x, &u, 4);
        float a = hp_bnd_sqrtf_exact(x), b = sqrtf(x);
        if (isnan(a) || isnan(b)) {
            assert(isnan(a) && isnan(b));
            if (fbits(a) != fbits(b)) nan_payload_diff++;
        } else {
            assert(fbits(a) == fbits(b));
        }
        double xd; uint64_t ud = rng(); memcpy(&xd, &ud, 8);
        double da = hp_bnd_sqrt_exact(xd), db = sqrt(xd);
        if (isnan(da) || isnan(db)) assert(isnan(da) && isnan(db));
        else assert(dbits(da) == dbits(db));
    }
    printf("sqrt exact ok (nan payload diffs vs libm: %ld)\n",
           nan_payload_diff);

    /* Approximate-math rejection proof: classic rsqrt bit hack +
     * one Newton iteration, sqrt(x) ~= x * rsqrt(x). Count how
     * often the result differs in bits from the exact sqrtf over
     * positive finite floats. Anything but ~0 mismatches means
     * guest-visible results change, so it stays out. */
    long total = 0, mismatch = 0;
    uint32_t max_ulp = 0;
    for (int i = 0; i < 1000000; i++) {
        uint32_t u = (uint32_t)rng() & 0x7F7FFFFFu; /* positive finite */
        if (!u || ((u >> 23) & 0xFFu) == 0) continue; /* normals only: fair to the approx */
        float x; memcpy(&x, &u, 4);
        uint32_t iu = 0x5f3759dfu - (u >> 1);
        float y; memcpy(&y, &iu, 4);
        y = y * (1.5f - 0.5f * x * y * y);
        float approx = x * y;
        float exact = hp_bnd_sqrtf_exact(x);
        total++;
        if (fbits(approx) != fbits(exact)) {
            mismatch++;
            uint32_t d = fbits(approx) > fbits(exact)
                       ? fbits(approx) - fbits(exact)
                       : fbits(exact) - fbits(approx);
            if (d > max_ulp) max_ulp = d;
        }
    }
    printf("approx rsqrt sqrtf: %ld/%ld bit mismatches (%.1f%%), "
           "max %u ulp -- rejected\n",
           mismatch, total, 100.0 * (double)mismatch / (double)total,
           max_ulp);
    assert(mismatch > total / 2);
}

/* ---------------- CS recursive + SRW try ---------------- */
static uint8_t g_cs[64];
static void *cs_try_main(void *arg)
{
    (void)arg;
    CPU *c = calloc(1, sizeof *c); /* detach frees it */
    w64_thread_attach(c);
    int ok = w64_cs_tryenter_fast((uint64_t)(uintptr_t)g_cs,
                                  w64_thread_id());
    if (ok) w64_cs_leave_fast((uint64_t)(uintptr_t)g_cs);
    w64_thread_detach();
    return (void *)(uintptr_t)ok;
}
static void test_cs_srw(void)
{
    CPU *c = calloc(1, sizeof *c); /* detach frees it */
    w64_thread_attach(c);
    uint64_t me = w64_thread_id();
    assert(me != 0);
    assert(classify_hle_fast("GetCurrentThreadId") == W64_HLE_FAST_GET_TID);
    assert(classify_hle_fast("TlsGetValue") == W64_HLE_FAST_TLS_GET);
    assert(classify_hle_fast("TlsSetValue") == W64_HLE_FAST_TLS_SET);
    /* TEB contents the bridge reads through gs_base */
    assert(rd64((uint64_t)(uintptr_t)w64_teb + TEB_TID) == me);
    uint32_t tls_idx = (uint32_t)call_hle(TlsAlloc_, 0, 0, 0, 0);
    assert(tls_idx < 1088);
    assert(call_hle(TlsSetValue_, tls_idx, 0x1122334455667788ull, 0, 0) == 1);
    assert(call_hle(TlsGetValue_, tls_idx, 0, 0, 0) ==
           0x1122334455667788ull);
    assert(rd64((uint64_t)(uintptr_t)w64_teb + TEB_LAST_ERROR) == 0);

    memset(g_cs, 0, sizeof g_cs);
    call_hle(InitializeCriticalSection_, (uint64_t)(uintptr_t)g_cs, 0, 0, 0);
    for (int i = 1; i <= 3; i++) {
        w64_cs_enter_fast((uint64_t)(uintptr_t)g_cs, me);
        assert(rd32((uint64_t)(uintptr_t)g_cs + 0xC) == (uint32_t)i);
        assert(rd64((uint64_t)(uintptr_t)g_cs + 0x10) == me);
    }
    assert(w64_cs_tryenter_fast((uint64_t)(uintptr_t)g_cs, me) == 1);
    assert(rd32((uint64_t)(uintptr_t)g_cs + 0xC) == 4);
    /* another thread cannot try-enter while held */
    pthread_t th;
    assert(pthread_create(&th, NULL, cs_try_main, NULL) == 0);
    void *res = NULL;
    assert(pthread_join(th, &res) == 0);
    assert((uintptr_t)res == 0);
    for (int i = 0; i < 4; i++)
        w64_cs_leave_fast((uint64_t)(uintptr_t)g_cs);
    assert(rd32((uint64_t)(uintptr_t)g_cs + 0xC) == 0);
    assert(rd64((uint64_t)(uintptr_t)g_cs + 0x10) == 0);
    /* now the other thread can take it */
    assert(pthread_create(&th, NULL, cs_try_main, NULL) == 0);
    assert(pthread_join(th, &res) == 0);
    assert((uintptr_t)res == 1);
    /* slow entry points agree */
    call_hle(EnterCriticalSection_, (uint64_t)(uintptr_t)g_cs, 0, 0, 0);
    call_hle(EnterCriticalSection_, (uint64_t)(uintptr_t)g_cs, 0, 0, 0);
    assert(rd32((uint64_t)(uintptr_t)g_cs + 0xC) == 2);
    call_hle(LeaveCriticalSection_, (uint64_t)(uintptr_t)g_cs, 0, 0, 0);
    call_hle(LeaveCriticalSection_, (uint64_t)(uintptr_t)g_cs, 0, 0, 0);
    assert(call_hle(TryEnterCriticalSection_,
                    (uint64_t)(uintptr_t)g_cs, 0, 0, 0) == 1);
    call_hle(LeaveCriticalSection_, (uint64_t)(uintptr_t)g_cs, 0, 0, 0);
    call_hle(DeleteCriticalSection_, (uint64_t)(uintptr_t)g_cs, 0, 0, 0);
    printf("cs recursive ok\n");

    /* SRW try fast kinds + semantics */
    assert(classify_hle_fast("TryAcquireSRWLockExclusive") ==
           W64_HLE_FAST_TRY_ACQ_SRW_X);
    assert(classify_hle_fast("TryAcquireSRWLockShared") ==
           W64_HLE_FAST_TRY_ACQ_SRW_S);
    assert(classify_hle_fast("RtlTryAcquireSRWLockExclusive") ==
           W64_HLE_FAST_TRY_ACQ_SRW_X);
    assert(classify_hle_fast("RtlTryAcquireSRWLockShared") ==
           W64_HLE_FAST_TRY_ACQ_SRW_S);
    assert(classify_hle_fast("TryAcquireSRWLockExclusiveEx") ==
           W64_HLE_FAST_NONE);
    static uint64_t srw_slot;
    srw_slot = 0;
    uint64_t p = (uint64_t)(uintptr_t)&srw_slot;
    assert(w64_srw_try_lock_x_fast(p) == 1);
    assert(w64_srw_try_lock_x_fast(p) == 0); /* not recursive */
    assert(w64_srw_try_lock_s_fast(p) == 0); /* writer held */
    w64_srw_unlock_x_fast(p);
    assert(w64_srw_try_lock_s_fast(p) == 1);
    assert(w64_srw_try_lock_s_fast(p) == 1);
    assert(w64_srw_try_lock_x_fast(p) == 0); /* readers held */
    w64_srw_unlock_s_fast(p);
    assert(w64_srw_try_lock_x_fast(p) == 0);
    w64_srw_unlock_s_fast(p);
    /* slow entry points share the helpers */
    assert(call_hle(TryAcquireSRWLockExclusive_, p, 0, 0, 0) == 1);
    assert(call_hle(TryAcquireSRWLockShared_, p, 0, 0, 0) == 0);
    call_hle(ReleaseSRWLockExclusive_, p, 0, 0, 0);
    assert(call_hle(TryAcquireSRWLockShared_, p, 0, 0, 0) == 1);
    call_hle(ReleaseSRWLockShared_, p, 0, 0, 0);
    printf("srw try ok\n");
    w64_thread_detach();
}

/* ---------------- symbol cache ---------------- */
static void fake_fn_a(CPU *c) { (void)c; }
static void fake_fn_b(CPU *c) { (void)c; }
static const w64_export_t fake_tab_a[] = {
    { "KERNEL32.dll", "BoundaryFakeA", fake_fn_a },
    { "api-ms-win-core-synch-l1-2-0.dll", "BoundaryFakeApi", fake_fn_b },
    { 0 }
};
static const w64_export_t fake_tab_b[] = {
    { "KERNEL32.dll", "BoundaryLateSymbol", fake_fn_b },
    { 0 }
};
static void test_sym_cache(void)
{
    const char *e = getenv("HP_SYM_CACHE");
    int cache_on = !(e && *e && atoi(e) == 0);
    w64_register(fake_tab_a);
    assert(w64_find("kernel32", "BoundaryFakeA") == fake_fn_a);
    assert(w64_find("KERNEL32.DLL", "BoundaryFakeA") == fake_fn_a);
    /* NULL dll (wildcard) vs present-but-empty dll ("" / ".dll",
     * normalises to empty, matches no named dll): distinct cache
     * keys, neither direction may poison the other. Empty first,
     * then NULL must still find it... */
    assert(w64_find("", "BoundaryFakeA") == NULL);
    assert(w64_find(".dll", "BoundaryFakeA") == NULL);
    assert(w64_find(NULL, "BoundaryFakeA") == fake_fn_a);
    assert(w64_find("", "BoundaryFakeA") == NULL);
    /* ...and NULL first, then empty must still miss. */
    assert(w64_find(NULL, "BoundaryFakeApi") == fake_fn_b);
    assert(w64_find("", "BoundaryFakeApi") == NULL);
    assert(w64_find(".dll", "BoundaryFakeApi") == NULL);
    assert(w64_hostfn_named(NULL, "BoundaryFakeApi") != 0);
    assert(w64_hostfn_named("", "BoundaryFakeApi") == 0);
    assert(w64_hostfn_named(".dll", "BoundaryFakeApi") == 0);
    assert(w64_find("user32.dll", "BoundaryFakeA") == NULL);
    assert(w64_find("api-ms-win-core-synch-l1-2-0.dll",
                    "BoundaryFakeApi") == fake_fn_b);
    /* api-ms fallback to kernel32 entries */
    assert(w64_find("api-ms-win-core-file-l1-1-0.dll",
                    "BoundaryFakeA") == fake_fn_a);
    /* unknown: repeat probes, negative cache hits */
    uint64_t neg0 = atomic_load(&g_sym_neg_hits);
    for (int i = 0; i < 100; i++)
        assert(w64_find("kernel32.dll", "BoundaryNoSuchSymbol") == NULL);
    if (cache_on)
        assert(atomic_load(&g_sym_neg_hits) > neg0);
    /* hostfn_named: stable sentinel, unknown = 0 */
    uint64_t s1 = w64_hostfn_named("kernel32.dll", "BoundaryFakeA");
    uint64_t s2 = w64_hostfn_named("KERNEL32", "BoundaryFakeA");
    assert(s1 != 0 && s1 == s2);
    assert(W64_IS_SENTINEL(s1));
    for (int i = 0; i < 100; i++)
        assert(w64_hostfn_named("kernel32.dll",
                                "BoundaryNoSuchSymbol") == 0);
    /* late registration must defeat a cached negative */
    assert(w64_find("kernel32.dll", "BoundaryLateSymbol") == NULL);
    assert(w64_hostfn_named("kernel32.dll", "BoundaryLateSymbol") == 0);
    w64_register(fake_tab_b);
    assert(w64_find("kernel32.dll", "BoundaryLateSymbol") == fake_fn_b);
    assert(w64_hostfn_named("kernel32.dll", "BoundaryLateSymbol") != 0);
    printf("sym cache ok (cache %s, hits %llu neg %llu miss %llu)\n",
           cache_on ? "on" : "off",
           (unsigned long long)atomic_load(&g_sym_hits),
           (unsigned long long)atomic_load(&g_sym_neg_hits),
           (unsigned long long)atomic_load(&g_sym_misses));
}

/* ---------------- COM dedup cache ---------------- */
static hp_bnd_com_cache_t g_test_cache;
static pthread_mutex_t g_test_mu = PTHREAD_MUTEX_INITIALIZER;
static void *com_writer_main(void *arg)
{
    (void)arg;
    for (int i = 0; i < 200000; i++) {
        uint64_t v = (i & 1) ? 2 : 1;
        pthread_mutex_lock(&g_test_mu);
        hp_bnd_com_store(&g_test_cache, 0x1000, 0x2000, 0, v, v, 0, NULL);
        pthread_mutex_unlock(&g_test_mu);
    }
    return NULL;
}
static void test_com_dedup(void)
{
    static hp_bnd_com_cache_t cache;
    uint32_t factor[4] = { 0x3F800000u, 0x3F000000u, 0, 0 };
    uint32_t factor2[4] = { 0x3F800000u, 0x3F000001u, 0, 0 };
    assert(!hp_bnd_com_hit(&cache, 0x1000, 0x2000, 0, 7, 0, 0, NULL));
    hp_bnd_com_store(&cache, 0x1000, 0x2000, 0, 7, 0, 0, NULL);
    assert(hp_bnd_com_hit(&cache, 0x1000, 0x2000, 0, 7, 0, 0, NULL));
    assert(!hp_bnd_com_hit(&cache, 0x1000, 0x2000, 0, 8, 0, 0, NULL));
    assert(!hp_bnd_com_hit(&cache, 0x1000, 0x2008, 0, 7, 0, 0, NULL));
    assert(!hp_bnd_com_hit(&cache, 0x1008, 0x2000, 0, 7, 0, 0, NULL));
    /* blend factor compared by content */
    hp_bnd_com_store(&cache, 0x1000, 0x3000, 0, 9, 0xFF, 0, factor);
    assert(hp_bnd_com_hit(&cache, 0x1000, 0x3000, 0, 9, 0xFF, 0, factor));
    assert(!hp_bnd_com_hit(&cache, 0x1000, 0x3000, 0, 9, 0xFF, 0, factor2));
    assert(!hp_bnd_com_hit(&cache, 0x1000, 0x3000, 0, 9, 0xFE, 0, factor));
    /* invalidate by bound object (Release to zero / ABA) */
    hp_bnd_com_invalidate_obj(&cache, 7);
    assert(!hp_bnd_com_hit(&cache, 0x1000, 0x2000, 0, 7, 0, 0, NULL));
    assert(hp_bnd_com_hit(&cache, 0x1000, 0x3000, 0, 9, 0xFF, 0, factor));
    /* invalidate by context (ClearState) */
    hp_bnd_com_invalidate_ctx(&cache, 0x1000);
    assert(!hp_bnd_com_hit(&cache, 0x1000, 0x3000, 0, 9, 0xFF, 0, factor));
    /* seqlock: readers never see a torn (1,2)/(2,1) tuple */
    hp_bnd_com_store(&g_test_cache, 0x1000, 0x2000, 0, 1, 1, 0, NULL);
    pthread_t th;
    assert(pthread_create(&th, NULL, com_writer_main, NULL) == 0);
    for (int i = 0; i < 200000; i++) {
        assert(!hp_bnd_com_hit(&g_test_cache, 0x1000, 0x2000, 0, 1, 2, 0, NULL));
        assert(!hp_bnd_com_hit(&g_test_cache, 0x1000, 0x2000, 0, 2, 1, 0, NULL));
    }
    assert(pthread_join(th, NULL) == 0);
    /* 10107 (audit H1): same fn address, different vtable slot in
     * the key top byte = different entry, never a hit. */
    hp_bnd_com_store(&cache, 0x1000, 0x2000 | (30ull << 56), 0,
                     7, 0, 0, NULL);
    assert(hp_bnd_com_hit(&cache, 0x1000, 0x2000 | (30ull << 56), 0,
                          7, 0, 0, NULL));
    assert(!hp_bnd_com_hit(&cache, 0x1000, 0x2000 | (31ull << 56), 0,
                           7, 0, 0, NULL));
    /* 10107 (audit M1): an entry recorded under an older epoch
     * (a trylock-dropped record bumped it) must never hit. */
    assert(!hp_bnd_com_hit(&cache, 0x1000, 0x2000 | (30ull << 56), 1,
                           7, 0, 0, NULL));
    hp_bnd_com_store(&cache, 0x1000, 0x2000 | (30ull << 56), 1,
                     7, 0, 0, NULL);
    assert(hp_bnd_com_hit(&cache, 0x1000, 0x2000 | (30ull << 56), 1,
                          7, 0, 0, NULL));
    printf("com dedup cache ok\n");
}

/* ---------------- COM array dedup cache (10105) ---------------- */
static hp_bnd_com_arr_cache_t g_test_arr_cache;
static void *com_arr_writer_main(void *arg)
{
    (void)arg;
    for (int i = 0; i < 100000; i++) {
        uint64_t v = (i & 1) ? 2 : 1;
        uint64_t elems[HP_BND_COM_ARR_ELEMS] = { v, v, 0 };
        uint64_t aux[HP_BND_COM_ARR_ELEMS] = { v, 0 };
        pthread_mutex_lock(&g_test_mu);
        hp_bnd_com_arr_store(&g_test_arr_cache, 0x1000, 0x2000,
                             0, 7, HP_BND_CLS_NONE, 2, elems, aux);
        pthread_mutex_unlock(&g_test_mu);
    }
    return NULL;
}
static void test_com_arr_dedup(void)
{
    static hp_bnd_com_arr_cache_t cache;
    uint64_t e1[HP_BND_COM_ARR_ELEMS] = { 0xA0, 0xB0, 0 };
    uint64_t e2[HP_BND_COM_ARR_ELEMS] = { 0xA0, 0xC0, 0 };
    uint64_t a1[HP_BND_COM_ARR_ELEMS] = { 16, 32, 0 };
    uint64_t a2[HP_BND_COM_ARR_ELEMS] = { 16, 64, 0 };
    uint64_t zero[HP_BND_COM_ARR_ELEMS] = { 0 };
    assert(!hp_bnd_com_arr_hit(&cache, 0x1000, 0x2000, 0, 7, 2, e1, a1));
    hp_bnd_com_arr_store(&cache, 0x1000, 0x2000, 0, 7, HP_BND_CLS_NONE, 2, e1, a1);
    assert(hp_bnd_com_arr_hit(&cache, 0x1000, 0x2000, 0, 7, 2, e1, a1));
    /* contents behind same array pointer changed: miss */
    assert(!hp_bnd_com_arr_hit(&cache, 0x1000, 0x2000, 0, 7, 2, e2, a1));
    /* aux (stride/offset) differs: miss */
    assert(!hp_bnd_com_arr_hit(&cache, 0x1000, 0x2000, 0, 7, 2, e1, a2));
    /* start slot differs: miss */
    assert(!hp_bnd_com_arr_hit(&cache, 0x1000, 0x2000, 1, 7, 2, e1, a1));
    /* hazard generation moved: miss (SRV/RT unbind guard) */
    assert(!hp_bnd_com_arr_hit(&cache, 0x1000, 0x2000, 0, 8, 2, e1, a1));
    /* count differs: miss; poisoned entry never hits */
    assert(!hp_bnd_com_arr_hit(&cache, 0x1000, 0x2000, 0, 7, 3, e1, a1));
    hp_bnd_com_arr_store(&cache, 0x1000, 0x2000, 0, 7, HP_BND_CLS_NONE, ~0u, zero, zero);
    assert(!hp_bnd_com_arr_hit(&cache, 0x1000, 0x2000, 0, 7, 2, e1, a1));
    assert(!hp_bnd_com_arr_hit(&cache, 0x1000, 0x2000, 0, 7, ~0u, zero, zero));
    /* invalidate by element object (Release to zero / ABA) */
    hp_bnd_com_arr_store(&cache, 0x1000, 0x2000, 0, 7, HP_BND_CLS_NONE, 2, e1, a1);
    hp_bnd_com_arr_store(&cache, 0x1000, 0x3000, 0xD0, 7, HP_BND_CLS_NONE, 1, e2, zero);
    hp_bnd_com_arr_invalidate_obj(&cache, 0xB0);
    assert(!hp_bnd_com_arr_hit(&cache, 0x1000, 0x2000, 0, 7, 2, e1, a1));
    assert(hp_bnd_com_arr_hit(&cache, 0x1000, 0x3000, 0xD0, 7, 1, e2, zero));
    /* invalidate by DSV (start field) and by context */
    hp_bnd_com_arr_invalidate_obj(&cache, 0xD0);
    assert(!hp_bnd_com_arr_hit(&cache, 0x1000, 0x3000, 0xD0, 7, 1, e2, zero));
    hp_bnd_com_arr_store(&cache, 0x1000, 0x2000, 0, 7, HP_BND_CLS_NONE, 2, e1, a1);
    hp_bnd_com_arr_invalidate_ctx(&cache, 0x1000);
    assert(!hp_bnd_com_arr_hit(&cache, 0x1000, 0x2000, 0, 7, 2, e1, a1));
    /* seqlock: readers never see torn elems/aux mix */
    {
        uint64_t elems[HP_BND_COM_ARR_ELEMS] = { 1, 1, 0 };
        uint64_t aux[HP_BND_COM_ARR_ELEMS] = { 1, 0 };
        hp_bnd_com_arr_store(&g_test_arr_cache, 0x1000, 0x2000,
                             0, 7, HP_BND_CLS_NONE, 2, elems, aux);
    }
    pthread_t th;
    assert(pthread_create(&th, NULL, com_arr_writer_main, NULL) == 0);
    for (int i = 0; i < 100000; i++) {
        uint64_t bad_e[HP_BND_COM_ARR_ELEMS] = { 1, 2, 0 };
        uint64_t ok_a[HP_BND_COM_ARR_ELEMS] = { 1, 0 };
        uint64_t bad_a[HP_BND_COM_ARR_ELEMS] = { 2, 0 };
        uint64_t ok_e[HP_BND_COM_ARR_ELEMS] = { 1, 1, 0 };
        assert(!hp_bnd_com_arr_hit(&g_test_arr_cache, 0x1000, 0x2000,
                                   0, 7, 2, bad_e, ok_a));
        assert(!hp_bnd_com_arr_hit(&g_test_arr_cache, 0x1000, 0x2000,
                                   0, 7, 2, ok_e, bad_a));
    }
    assert(pthread_join(th, NULL) == 0);
    printf("com array dedup cache ok\n");
}


/* ---- 10105 integration sequences (review blockers) ----
 * Drives the exact native_call.c sequence on the header
 * primitives: skip-check = hp_bnd_com_arr_hit under
 * hp_bnd_gen_for_class, forward+record = hp_bnd_gen_forwarded
 * + hp_bnd_com_arr_store, CB1 = hp_bnd_com_arr_invalidate_class
 * (CB), UAV = hp_bnd_gen_bump_uav. native_call.c mirrors these
 * transitions in atomics (com_gen_for/com_gen_forwarded/
 * com_gen_bump_uav/com_dedup_invalidate_cb); the classify
 * wiring itself is gfx/hp_d3d11.cpp (not host-compilable). */
static int sim_arr_skip(const hp_bnd_com_arr_cache_t *cache,
                        const hp_bnd_hazard_gen_t *gens,
                        uint64_t ctx, uint64_t fn, uint32_t cls,
                        uint64_t start, uint32_t count,
                        const uint64_t elems[HP_BND_COM_ARR_ELEMS])
{
    uint64_t aux[HP_BND_COM_ARR_ELEMS] = { 0 };
    return hp_bnd_com_arr_hit(cache, ctx, fn, start,
                              hp_bnd_gen_for_class(cls, gens),
                              count, elems, aux);
}
static void sim_arr_forward(hp_bnd_com_arr_cache_t *cache,
                            hp_bnd_hazard_gen_t *gens,
                            uint64_t ctx, uint64_t fn, uint32_t cls,
                            uint64_t start, uint32_t count,
                            const uint64_t elems[HP_BND_COM_ARR_ELEMS])
{
    uint64_t aux[HP_BND_COM_ARR_ELEMS] = { 0 };
    uint64_t gen = hp_bnd_gen_forwarded(gens, cls);
    hp_bnd_com_arr_store(cache, ctx, fn, start, gen, cls, count,
                         elems, aux);
}
static void test_com_dedup_integration(void)
{
    static hp_bnd_com_arr_cache_t cache;
    hp_bnd_hazard_gen_t gens = { 0, 0 };
    const uint64_t ctx = 0x1000;
    const uint64_t fn_vs_cb = 0x2100, fn_ps_cb = 0x2180;
    const uint64_t fn_vs_smp = 0x2200, fn_vs_srv = 0x2300;
    const uint64_t fn_ps_srv = 0x2380, fn_rt = 0x2400;
    uint64_t cb_a[HP_BND_COM_ARR_ELEMS] = { 0xA0, 0 };
    uint64_t smp[HP_BND_COM_ARR_ELEMS] = { 0xB0, 0 };
    uint64_t tex1[HP_BND_COM_ARR_ELEMS] = { 0xC0, 0 };
    uint64_t tex2[HP_BND_COM_ARR_ELEMS] = { 0xD0, 0 };
    uint64_t rtv[HP_BND_COM_ARR_ELEMS] = { 0xE0, 0 };

    /* CB -> CB1 -> CB: the CB1 set (same slots, window state
     * the plain tuple cannot see) must force the next plain CB
     * set to forward, without evicting sampler/SRV entries. */
    sim_arr_forward(&cache, &gens, ctx, fn_vs_cb, HP_BND_CLS_CB,
                    0, 1, cb_a);
    sim_arr_forward(&cache, &gens, ctx, fn_ps_cb, HP_BND_CLS_CB,
                    0, 1, cb_a);
    sim_arr_forward(&cache, &gens, ctx, fn_vs_smp, HP_BND_CLS_NONE,
                    0, 1, smp);
    sim_arr_forward(&cache, &gens, ctx, fn_vs_srv, HP_BND_CLS_SRV,
                    0, 1, tex1);
    assert(sim_arr_skip(&cache, &gens, ctx, fn_vs_cb, HP_BND_CLS_CB,
                        0, 1, cb_a));
    /* forwarded *SetConstantBuffers1 (NK_CB1) */
    hp_bnd_com_arr_invalidate_class(&cache, ctx, HP_BND_CLS_CB);
    assert(!sim_arr_skip(&cache, &gens, ctx, fn_vs_cb, HP_BND_CLS_CB,
                         0, 1, cb_a));   /* must forward again */
    assert(!sim_arr_skip(&cache, &gens, ctx, fn_ps_cb, HP_BND_CLS_CB,
                         0, 1, cb_a));   /* every stage's CB drops */
    assert(sim_arr_skip(&cache, &gens, ctx, fn_vs_smp, HP_BND_CLS_NONE,
                        0, 1, smp));     /* sampler survives CB1 */
    assert(sim_arr_skip(&cache, &gens, ctx, fn_vs_srv, HP_BND_CLS_SRV,
                        0, 1, tex1));    /* SRV survives CB1 */
    sim_arr_forward(&cache, &gens, ctx, fn_vs_cb, HP_BND_CLS_CB,
                    0, 1, cb_a);
    assert(sim_arr_skip(&cache, &gens, ctx, fn_vs_cb, HP_BND_CLS_CB,
                        0, 1, cb_a));    /* re-recorded: hits again */

    /* VS+PS SRV repeated: with the old single generation each
     * forwarded SRV set evicted the other stage and neither
     * ever hit. Directional gens: SRV forwards bump gen_rt
     * only, so both stages keep hitting round after round. */
    sim_arr_forward(&cache, &gens, ctx, fn_ps_srv, HP_BND_CLS_SRV,
                    0, 1, tex2);
    for (int round = 0; round < 3; round++) {
        assert(sim_arr_skip(&cache, &gens, ctx, fn_vs_srv,
                            HP_BND_CLS_SRV, 0, 1, tex1));
        assert(sim_arr_skip(&cache, &gens, ctx, fn_ps_srv,
                            HP_BND_CLS_SRV, 0, 1, tex2));
    }
    /* RT forward bumps gen_srv only: SRV entries miss (hazard
     * unbind guard), gen-0 CB/sampler entries keep hitting. */
    sim_arr_forward(&cache, &gens, ctx, fn_rt, HP_BND_CLS_RT,
                    0xF0, 1, rtv);
    assert(sim_arr_skip(&cache, &gens, ctx, fn_rt, HP_BND_CLS_RT,
                        0xF0, 1, rtv));
    assert(!sim_arr_skip(&cache, &gens, ctx, fn_vs_srv,
                         HP_BND_CLS_SRV, 0, 1, tex1));
    assert(!sim_arr_skip(&cache, &gens, ctx, fn_ps_srv,
                         HP_BND_CLS_SRV, 0, 1, tex2));
    assert(sim_arr_skip(&cache, &gens, ctx, fn_vs_cb, HP_BND_CLS_CB,
                        0, 1, cb_a));
    assert(sim_arr_skip(&cache, &gens, ctx, fn_vs_smp, HP_BND_CLS_NONE,
                        0, 1, smp));
    /* SRV re-forward bumps gen_rt: RT entry now misses, the
     * other SRV stage (re-recorded after it) hits again. */
    sim_arr_forward(&cache, &gens, ctx, fn_vs_srv, HP_BND_CLS_SRV,
                    0, 1, tex1);
    assert(!sim_arr_skip(&cache, &gens, ctx, fn_rt, HP_BND_CLS_RT,
                         0xF0, 1, rtv));
    sim_arr_forward(&cache, &gens, ctx, fn_ps_srv, HP_BND_CLS_SRV,
                    0, 1, tex2);
    assert(sim_arr_skip(&cache, &gens, ctx, fn_vs_srv, HP_BND_CLS_SRV,
                        0, 1, tex1));
    assert(sim_arr_skip(&cache, &gens, ctx, fn_ps_srv, HP_BND_CLS_SRV,
                        0, 1, tex2));
    /* UAV forward bumps both: SRV and RT miss, gen-0 survives. */
    sim_arr_forward(&cache, &gens, ctx, fn_rt, HP_BND_CLS_RT,
                    0xF0, 1, rtv);
    hp_bnd_gen_bump_uav(&gens);
    assert(!sim_arr_skip(&cache, &gens, ctx, fn_vs_srv,
                         HP_BND_CLS_SRV, 0, 1, tex1));
    assert(!sim_arr_skip(&cache, &gens, ctx, fn_rt, HP_BND_CLS_RT,
                         0xF0, 1, rtv));
    assert(sim_arr_skip(&cache, &gens, ctx, fn_vs_cb, HP_BND_CLS_CB,
                        0, 1, cb_a));
    printf("com dedup integration (CB->CB1->CB, VS+PS SRV) ok\n");
}

/* ---- 10105 CS/SRW contention stress (adaptive spin) ---- */
static uint8_t g_cs2[64] __attribute__((aligned(8)));
static uint64_t g_srw2;
static long g_counter;
static void *cs_stress_main(void *arg)
{
    (void)arg;
    CPU *c = calloc(1, sizeof *c);
    w64_thread_attach(c);
    uint64_t me = w64_thread_id();
    for (int i = 0; i < 50000; i++) {
        w64_cs_enter_fast((uint64_t)(uintptr_t)g_cs2, me);
        if ((i & 0x3FF) == 0) /* recursive re-enter under contention */
            w64_cs_enter_fast((uint64_t)(uintptr_t)g_cs2, me);
        g_counter++;
        if ((i & 0x3FF) == 0)
            w64_cs_leave_fast((uint64_t)(uintptr_t)g_cs2);
        w64_cs_leave_fast((uint64_t)(uintptr_t)g_cs2);
    }
    return NULL;
}
static void *srw_stress_main(void *arg)
{
    (void)arg;
    for (int i = 0; i < 50000; i++) {
        w64_srw_lock_x_fast((uint64_t)(uintptr_t)&g_srw2);
        g_counter++;
        w64_srw_unlock_x_fast((uint64_t)(uintptr_t)&g_srw2);
        w64_srw_lock_s_fast((uint64_t)(uintptr_t)&g_srw2);
        w64_srw_unlock_s_fast((uint64_t)(uintptr_t)&g_srw2);
    }
    return NULL;
}
static void test_cs_srw_contention(void)
{
    memset(g_cs2, 0, sizeof g_cs2);
    g_counter = 0;
    pthread_t th[4];
    for (int i = 0; i < 4; i++)
        assert(pthread_create(&th[i], NULL, cs_stress_main, NULL) == 0);
    for (int i = 0; i < 4; i++)
        assert(pthread_join(th[i], NULL) == 0);
    assert(g_counter == 200000);
    g_srw2 = 0;
    g_counter = 0;
    for (int i = 0; i < 4; i++)
        assert(pthread_create(&th[i], NULL, srw_stress_main, NULL) == 0);
    for (int i = 0; i < 4; i++)
        assert(pthread_join(th[i], NULL) == 0);
    assert(g_counter == 200000);
    /* HP_CS_STATS gate (10106 opt-in =1; unset/0 = off, the
     * 10104 default): per-lock counters move only when on.
     * Recursive count is deterministic: 49 re-enters/thread
     * (i = 0,1024,...,49152) x 4 threads = 196. */
    {
        const char *e = getenv("HP_CS_STATS");
        int stats_on = e && e[0] == '1' && e[1] == '\0';
        cs_lock_t *m = (cs_lock_t *)(uintptr_t)rd64(
            (uint64_t)(uintptr_t)g_cs2);
        srw_t *srw = (srw_t *)(uintptr_t)g_srw2;
        assert(m && srw);
        if (stats_on) {
            assert(m->recursive == 196);
            /* 10110 dispute measurement: entries is the exact
             * denominator (4 threads x 50000 enters + 196
             * recursive re-enters), SRW entries split x/s, and
             * contended enters recorded real wait time with
             * the futex subset never exceeding the total. */
            /* 29f: entries is sampled 1/8 per thread x8, so each
             * thread rounds its 50049 enters up to a multiple of
             * 8: exact 200196 .. 200196+28. */
            {
                uint64_t e = atomic_load(&m->entries);
                assert(e >= 200196 && e <= 200196 + 28 && (e % 8) == 0);
            }
            /* 10119: leave sampling and exact leave wakes. */
            {
                uint64_t lv = atomic_load(&m->leaves);
                assert(lv >= 200196 && lv <= 200196 + 28 && (lv % 8) == 0);
                /* A woken waiter re-arms state=2 for the next
                 * handoff (Drepper protocol), so one wake can be
                 * followed by a wake with no new sleeper: wakes is
                 * not bounded by futex_waits, only > 0 here. */
                assert(atomic_load(&m->wakes) > 0);
            }
            /* contended / wait_ns / futex_ns are no longer asserted
             * from the 4-thread stress: on a 2-core host the threads
             * can finish one after the other and leave contended==0
             * (seen 1 in 30 runs with HP_CS_STATS=1, lulu, 02/01).
             * test_cs_srw_contended_det below forces a real wait on a
             * lock the main thread holds, which is deterministic. */
            assert(atomic_load(&m->futex_ns) <=
                   atomic_load(&m->wait_ns));
            assert(atomic_load(&m->try_fail) == 0);
            assert(atomic_load(&srw->entries_x) == 200000);
            assert(atomic_load(&srw->entries_s) == 200000);
            assert(atomic_load(&srw->futex_ns) <=
                   atomic_load(&srw->wait_ns));
            assert(atomic_load(&srw->try_fail) == 0);
        } else {
            assert(m->recursive == 0);
            assert(atomic_load(&m->contended) == 0);
            assert(atomic_load(&m->spin_acq) == 0);
            assert(atomic_load(&m->spin_iters) == 0);
            assert(atomic_load(&m->futex_waits) == 0);
            assert(atomic_load(&srw->contended) == 0);
            assert(atomic_load(&srw->spin_acq) == 0);
            assert(atomic_load(&srw->spin_iters) == 0);
            assert(atomic_load(&srw->futex_waits) == 0);
            /* 10110 counters are equally gated: OFF means no
             * entries/wait/try accounting at all. */
            assert(atomic_load(&m->entries) == 0);
            assert(atomic_load(&m->leaves) == 0);
            assert(atomic_load(&m->wakes) == 0);
            assert(atomic_load(&m->wait_ns) == 0);
            assert(atomic_load(&m->futex_ns) == 0);
            assert(atomic_load(&m->try_fail) == 0);
            assert(atomic_load(&srw->entries_x) == 0);
            assert(atomic_load(&srw->entries_s) == 0);
            assert(atomic_load(&srw->wait_ns) == 0);
            assert(atomic_load(&srw->futex_ns) == 0);
            assert(atomic_load(&srw->try_fail) == 0);
        }
        printf("cs stats gate ok (HP_CS_STATS %s)\n",
               stats_on ? "on" : "off");
    }
    extern void w64_cs_srw_stats_log(void);
    w64_cs_srw_stats_log();
    w64_cs_srw_stats_log(); /* second dump: window-delta path */
    printf("cs/srw contention stress ok\n");
}

/* Mapa do peso (10112): wait-by-type counters. Run twice:
 *   /tmp/test_boundary                    (telemetry OFF: all zero)
 *   HP_SUPERLOG=1 /tmp/test_boundary      (ON: exact call counts,
 *                                          1-in-64 sampled timing)
 * Guest-visible returns must be identical in both modes. */
static void test_waitmap(void)
{
    const char *e = getenv("HP_SUPERLOG");
    int on = e && atoi(e) != 0;
    hp_waitmap_t before, after;
    hp_waitmap_snapshot(&before);

    uint64_t ev = call_hle(CreateEventW_, 0, 1, 1, 0);
    assert(ev);
    for (int i = 0; i < 128; i++)
        assert(call_hle(WaitForSingleObject_, ev, 0, 0, 0) == 0);
    for (int i = 0; i < 64; i++)
        call_hle(Sleep_, 1, 0, 0, 0);
    static uint32_t woa_val = 7, woa_cmp = 9;
    for (int i = 0; i < 64; i++)
        assert(call_hle(WaitOnAddress_,
                        (uint64_t)(uintptr_t)&woa_val,
                        (uint64_t)(uintptr_t)&woa_cmp, 4, 0) == 1);
    static uint8_t cv_mem[64] __attribute__((aligned(8)));
    static uint8_t cs_mem[64] __attribute__((aligned(8)));
    memset(cv_mem, 0, sizeof cv_mem);
    memset(cs_mem, 0, sizeof cs_mem);
    call_hle(InitializeConditionVariable_,
             (uint64_t)(uintptr_t)cv_mem, 0, 0, 0);
    call_hle(InitializeCriticalSection_,
             (uint64_t)(uintptr_t)cs_mem, 0, 0, 0);
    for (int i = 0; i < 64; i++) {
        call_hle(EnterCriticalSection_,
                 (uint64_t)(uintptr_t)cs_mem, 0, 0, 0);
        assert(call_hle(SleepConditionVariableCS_,
                        (uint64_t)(uintptr_t)cv_mem,
                        (uint64_t)(uintptr_t)cs_mem, 1, 0) == 0);
        call_hle(LeaveCriticalSection_,
                 (uint64_t)(uintptr_t)cs_mem, 0, 0, 0);
    }

    hp_waitmap_snapshot(&after);
    if (on) {
        assert(after.calls[HP_WM_OBJ] - before.calls[HP_WM_OBJ] ==
               128);
        assert(after.sampled_n[HP_WM_OBJ] -
                   before.sampled_n[HP_WM_OBJ] == 2);
        assert(after.calls[HP_WM_SLEEP] -
                   before.calls[HP_WM_SLEEP] == 64);
        assert(after.sleep_req_ms - before.sleep_req_ms == 64);
        assert(after.sampled_n[HP_WM_SLEEP] -
                   before.sampled_n[HP_WM_SLEEP] == 1);
        assert(after.sampled_ns[HP_WM_SLEEP] >
               before.sampled_ns[HP_WM_SLEEP]);
        assert(after.calls[HP_WM_WOA] - before.calls[HP_WM_WOA] ==
               64);
        assert(after.sampled_n[HP_WM_WOA] -
                   before.sampled_n[HP_WM_WOA] == 1);
        assert(after.calls[HP_WM_CONDVAR] -
                   before.calls[HP_WM_CONDVAR] == 64);
        assert(after.sampled_n[HP_WM_CONDVAR] -
                   before.sampled_n[HP_WM_CONDVAR] == 1);
        assert(after.sampled_ns[HP_WM_CONDVAR] >
               before.sampled_ns[HP_WM_CONDVAR]);
    } else {
        for (int i = 0; i < HP_WM_N; i++) {
            assert(after.calls[i] == before.calls[i]);
            assert(after.sampled_n[i] == before.sampled_n[i]);
            assert(after.sampled_ns[i] == before.sampled_ns[i]);
        }
        assert(after.sleep_req_ms == before.sleep_req_ms);
    }
    printf("waitmap ok (HP_SUPERLOG %s)\n", on ? "on" : "off");
}

/* ---- deterministic contended CS / SRW (HP_CS_STATS=1 only) ----
 * The main thread holds a fresh lock; a worker thread enters it, so
 * it must land on the slow path (contended++, spin, futex). Main
 * waits until the worker is parked in FUTEX_WAIT (state==2 for the
 * CS, futex_waits>=1 for the SRW) and only then releases, so
 * contended, wait_ns and futex_waits are > 0 on any scheduler. */
static uint8_t g_cs4[64] __attribute__((aligned(8)));
static uint64_t g_srw4;
static void *cs4_waiter_main(void *arg)
{
    (void)arg;
    CPU *c = calloc(1, sizeof *c);
    w64_thread_attach(c);
    w64_cs_enter_fast((uint64_t)(uintptr_t)g_cs4, w64_thread_id());
    w64_cs_leave_fast((uint64_t)(uintptr_t)g_cs4);
    return NULL;
}
static void *srw4_waiter_main(void *arg)
{
    (void)arg;
    w64_srw_lock_x_fast((uint64_t)(uintptr_t)&g_srw4);
    w64_srw_unlock_x_fast((uint64_t)(uintptr_t)&g_srw4);
    return NULL;
}
static void test_cs_srw_contended_det(void)
{
    const char *e = getenv("HP_CS_STATS");
    if (!(e && e[0] == '1' && e[1] == '\0'))
        return;
    /* CS */
    memset(g_cs4, 0, sizeof g_cs4);
    call_hle(InitializeCriticalSection_,
             (uint64_t)(uintptr_t)g_cs4, 0, 0, 0);
    cs_lock_t *m = (cs_lock_t *)(uintptr_t)rd64((uint64_t)(uintptr_t)g_cs4);
    assert(m);
    uint64_t me = w64_thread_id();
    if (!me) {
        /* main has no TEB yet in this harness; attach it like the
         * worker threads do so the tid is a real guest tid. */
        CPU *mc = calloc(1, sizeof *mc);
        w64_thread_attach(mc);
        me = w64_thread_id();
    }
    assert(me != 0);
    w64_cs_enter_fast((uint64_t)(uintptr_t)g_cs4, me);
    pthread_t th;
    assert(pthread_create(&th, NULL, cs4_waiter_main, NULL) == 0);
    int parked = 0;
    for (int i = 0; i < 20000; i++) {
        if (atomic_load_explicit(&m->state, memory_order_relaxed) == 2) {
            parked = 1;
            break;
        }
        usleep(100);
    }
    assert(parked);
    assert(atomic_load(&m->contended) >= 1);
    assert(atomic_load(&m->futex_waits) >= 1);
    /* wait_ns is noted only when the waiter finally acquires, so it
     * is checked after the join. */
    w64_cs_leave_fast((uint64_t)(uintptr_t)g_cs4);
    assert(pthread_join(th, NULL) == 0);
    assert(atomic_load(&m->wakes) >= 1);
    assert(atomic_load(&m->wait_ns) > 0);
    assert(atomic_load(&m->futex_ns) <= atomic_load(&m->wait_ns));
    /* SRW exclusive */
    g_srw4 = 0;
    w64_srw_lock_x_fast((uint64_t)(uintptr_t)&g_srw4);
    srw_t *s = (srw_t *)(uintptr_t)g_srw4;
    assert(s);
    assert(pthread_create(&th, NULL, srw4_waiter_main, NULL) == 0);
    parked = 0;
    for (int i = 0; i < 20000; i++) {
        if (atomic_load_explicit(&s->futex_waits, memory_order_relaxed) >= 1) {
            parked = 1;
            break;
        }
        usleep(100);
    }
    assert(parked);
    assert(atomic_load(&s->contended) >= 1);
    w64_srw_unlock_x_fast((uint64_t)(uintptr_t)&g_srw4);
    assert(pthread_join(th, NULL) == 0);
    assert(atomic_load(&s->wait_ns) > 0);
    assert(atomic_load(&s->futex_ns) <= atomic_load(&s->wait_ns));
    printf("cs/srw contended deterministic ok (contended cs=%llu srw=%llu)\n",
           (unsigned long long)atomic_load(&m->contended),
           (unsigned long long)atomic_load(&s->contended));
}

/* ---- 10119/10120 condvar wake probe (HP_CS_STATS only) ----
 * A thread waits on a condition variable; the main thread wakes it
 * and the wake must see waiters!=0. A wake with nobody waiting
 * must count as has_waiter=0. The probe must not change the wake
 * semantics (seq++ and signal still release the sleeper).
 * 10120 d_cv2: single vs broadcast (all_waiters = waiters seen at
 * the broadcast), the caller/cv top tables (cv keyed on the guest
 * handle stored in cond_t.guest), the cond_t allocation count, and
 * the dump zeroing the per-window counters while keeping the table
 * tags. */
static uint8_t g_cv3[64] __attribute__((aligned(8)));
static uint8_t g_cs3[64] __attribute__((aligned(8)));
static uint32_t g_cv3_ms;
static void *cv_waiter_main(void *arg)
{
    (void)arg;
    CPU *c = calloc(1, sizeof *c);
    w64_thread_attach(c);
    w64_cs_enter_fast((uint64_t)(uintptr_t)g_cs3, w64_thread_id());
    call_hle(SleepConditionVariableCS_,
             (uint64_t)(uintptr_t)g_cv3,
             (uint64_t)(uintptr_t)g_cs3, g_cv3_ms, 0);
    w64_cs_leave_fast((uint64_t)(uintptr_t)g_cs3);
    return NULL;
}
static void cv3_start_waiter(pthread_t *th, uint32_t ms, cond_t *cv)
{
    g_cv3_ms = ms;
    assert(pthread_create(th, NULL, cv_waiter_main, NULL) == 0);
    for (int i = 0; i < 2000 &&
         atomic_load_explicit(&cv->waiters, memory_order_relaxed) == 0;
         i++)
        usleep(1000);
    assert(atomic_load_explicit(&cv->waiters, memory_order_relaxed) == 1);
    /* Give the waiter time to actually block inside pthread_cond_wait. */
    usleep(5000);
}
static cvw_tid_t *cv3_tid_slot(uint32_t kt)
{
    for (int i = 0; i < CVW_TID_SLOTS; i++)
        if (atomic_load(&g_cvw_tid[i].ktid) == kt)
            return &g_cvw_tid[i];
    return NULL;
}
static void test_condvar_wake(void)
{
    const char *e = getenv("HP_CS_STATS");
    int stats_on = e && e[0] == '1' && e[1] == '\0';
    memset(g_cv3, 0, sizeof g_cv3);
    memset(g_cs3, 0, sizeof g_cs3);
    call_hle(InitializeConditionVariable_,
             (uint64_t)(uintptr_t)g_cv3, 0, 0, 0);
    call_hle(InitializeCriticalSection_,
             (uint64_t)(uintptr_t)g_cs3, 0, 0, 0);
    if (!stats_on) {
        /* Stats off: the probe counters must stay untouched. */
        uint64_t before = atomic_load(&g_cvw_calls);
        uint64_t before_all = atomic_load(&g_cvw_all_calls);
        w64_wake_cv_fast((uint64_t)(uintptr_t)g_cv3);
        w64_wake_all_cv_fast((uint64_t)(uintptr_t)g_cv3);
        assert(atomic_load(&g_cvw_calls) == before);
        assert(atomic_load(&g_cvw_all_calls) == before_all);
        return;
    }
    cond_t *cv = cond_of((uint64_t)(uintptr_t)g_cv3);
    assert(cv);
    uint64_t before = atomic_load(&g_cvw_calls);
    uint64_t before_hw = atomic_load(&g_cvw_has_waiter);
    uint64_t before_all = atomic_load(&g_cvw_all_calls);
    uint64_t before_allw = atomic_load(&g_cvw_all_waiters);
    /* Wake with no waiter. */
    w64_wake_cv_fast((uint64_t)(uintptr_t)g_cv3);
    assert(atomic_load(&g_cvw_calls) == before + 1);
    assert(atomic_load(&g_cvw_has_waiter) == before_hw);
    assert(atomic_load(&g_cvw_all_calls) == before_all);
    /* Broadcast with no waiter: counts in all_calls, 0 waiters. */
    w64_wake_all_cv_fast((uint64_t)(uintptr_t)g_cv3);
    assert(atomic_load(&g_cvw_calls) == before + 2);
    assert(atomic_load(&g_cvw_all_calls) == before_all + 1);
    assert(atomic_load(&g_cvw_all_waiters) == before_allw);
    assert(atomic_load(&g_cvw_has_waiter) == before_hw);
    /* Caller table: this thread's ktid got 2 wakes (1 single, 1 all). */
    {
        uint32_t kt = cvw_cur_ktid();
        cvw_tid_t *ts = cv3_tid_slot(kt);
        assert(ts && atomic_load(&ts->ktid) == kt);
        assert(atomic_load(&ts->n) == 1);
        assert(atomic_load(&ts->all_n) == 1);
    }
    /* cv table: keyed on the guest handle (what the game passes to
     * InitializeConditionVariable), and cond_of recorded it. */
    assert(cv->guest == (uint64_t)(uintptr_t)g_cv3);
    assert(atomic_load(&g_cond_alloc) >= 1);
    {
        int found = 0;
        for (int i = 0; i < CVW_CV_SLOTS; i++)
            if (atomic_load(&g_cvw_cv[i].cv) == (uintptr_t)g_cv3) {
                assert(atomic_load(&g_cvw_cv[i].n) == 1);
                assert(atomic_load(&g_cvw_cv[i].all_n) == 1);
                found = 1;
                break;
            }
        assert(found);
    }
    /* Single wake with one waiter: ok. */
    pthread_t th;
    cv3_start_waiter(&th, 0xFFFFFFFFu, cv);
    w64_wake_cv_fast((uint64_t)(uintptr_t)g_cv3);
    assert(atomic_load(&g_cvw_calls) == before + 3);
    assert(atomic_load(&g_cvw_has_waiter) == before_hw + 1);
    pthread_join(th, NULL);
    assert(atomic_load_explicit(&cv->waiters, memory_order_relaxed) == 0);
    /* Broadcast with two waiters: all_waiters += 2. */
    pthread_t th2;
    cv3_start_waiter(&th, 0xFFFFFFFFu, cv);
    cv3_start_waiter(&th2, 0x30, cv);
    assert(atomic_load_explicit(&cv->waiters, memory_order_relaxed) == 2);
    w64_wake_all_cv_fast((uint64_t)(uintptr_t)g_cv3);
    assert(atomic_load(&g_cvw_all_calls) == before_all + 2);
    assert(atomic_load(&g_cvw_all_waiters) == before_allw + 2);
    pthread_join(th, NULL);
    pthread_join(th2, NULL);
    /* Dump: per-window counters go to 0, table tags stay, and the
     * next wake from this thread lands on the same slot again. */
    w64_cs_srw_stats_log();
    assert(atomic_load(&g_cvw_calls) == 0);
    assert(atomic_load(&g_cvw_all_calls) == 0);
    assert(atomic_load(&g_cvw_all_waiters) == 0);
    assert(atomic_load(&g_cvw_has_waiter) == 0);
    assert(atomic_load(&g_cond_alloc) >= 1); /* cumulative, not zeroed */
    {
        uint32_t kt = cvw_cur_ktid();
        cvw_tid_t *ts = cv3_tid_slot(kt);
        assert(ts && atomic_load(&ts->ktid) == kt);
        assert(atomic_load(&ts->n) == 0 && atomic_load(&ts->all_n) == 0);
        w64_wake_cv_fast((uint64_t)(uintptr_t)g_cv3);
        assert(atomic_load(&ts->n) == 1);
    }
    w64_cs_srw_stats_log();
    assert(atomic_load(&g_cvw_calls) == 0);
}

int main(void)
{
    test_small_mem();
    test_sqrt_exact();
    test_cs_srw();
    test_sym_cache();
    test_com_dedup();
    test_com_arr_dedup();
    test_com_dedup_integration();
    test_cs_srw_contention();
    test_cs_srw_contended_det();
    test_waitmap();
    test_condvar_wake();
    printf("test_boundary PASS\n");
    return 0;
}
