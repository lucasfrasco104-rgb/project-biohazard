/*
 * w64.h - Win64 guest runtime (House Party static recompilation; derived from the Mewgenics port).
 *
 * The lifted code (gen/) runs on a CPU struct and calls everything through
 * dispatch(). Calls that leave the game - IAT imports, functions handed out by
 * GetProcAddress, the SDL3 dynapi jump table and OpenGL entry points - land on
 * "host functions": C functions with the signature `void fn(CPU *c)` that read
 * their arguments with the Win64 calling convention and return like a guest
 * `ret` does (pop the return address).
 *
 * Memory is identity mapped: a guest pointer is a host pointer.
 */
#pragma once
#include "cpu64.h"
#include "w64_gen.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*w64_fn)(CPU *c);

/* ---- arguments / return (valid at host-function entry: [rsp] = return address) ---- */
static inline uint64_t w64_arg(CPU *c, int i)
{
    switch (i) {
    case 0: return c->rcx;
    case 1: return c->rdx;
    case 2: return c->r8;
    case 3: return c->r9;
    }
    return rd64(c->rsp + 8 + 8 * (uint64_t)i);
}
static inline float w64_argf(CPU *c, int i)
{
    if (i < 4) return c->xmm[i].f32[0];
    uint32_t b = rd32(c->rsp + 8 + 8 * (uint64_t)i); float f; memcpy(&f, &b, 4); return f;
}
static inline double w64_argd(CPU *c, int i)
{
    if (i < 4) return c->xmm[i].f64[0];
    uint64_t b = rd64(c->rsp + 8 + 8 * (uint64_t)i); double d; memcpy(&d, &b, 8); return d;
}
#define A(i)   w64_arg(c, (i))
#define AP(i)  ((void *)(uintptr_t)w64_arg(c, (i)))
#define AS(i)  ((const char *)(uintptr_t)w64_arg(c, (i)))
#define AW(i)  ((const uint16_t *)(uintptr_t)w64_arg(c, (i)))
#define AI(i)  ((int32_t)w64_arg(c, (i)))
#define AU(i)  ((uint32_t)w64_arg(c, (i)))
#define AF(i)  w64_argf(c, (i))
#define AD(i)  w64_argd(c, (i))

#define RET(v)   do { c->rax = (uint64_t)(v); c->rsp += 8; return; } while (0)
#define RETV()   do { c->rsp += 8; return; } while (0)
#define RETF(v)  do { c->xmm[0].f32[0] = (float)(v); c->xmm[0].f32[1] = 0; c->xmm[0].u64[1] = 0; c->rsp += 8; return; } while (0)
#define RETD(v)  do { c->xmm[0].f64[0] = (double)(v); c->xmm[0].u64[1] = 0; c->rsp += 8; return; } while (0)

/* ---- host-function registry ---- */
typedef struct { const char *dll; const char *name; w64_fn fn; } w64_export_t;
/* Each HLE module defines a table terminated by {0}. */
void w64_register(const w64_export_t *tab);
w64_fn w64_find(const char *dll, const char *name);          /* dll may be NULL = any */
/* Sentinel guest address for a host function (allocated once per fn). */
uint64_t w64_hostfn(const char *name, w64_fn fn);
uint64_t w64_hostfn_named(const char *dll, const char *name); /* 0 if not implemented */
const char *w64_hostfn_name(uint64_t va);

#define W64_SENT_SLOTS 0x10000u                 /* imports + dynamic host functions */
#define W64_IS_SENTINEL(va) ((uint64_t)(va) - HLE_BASE < (uint64_t)W64_SENT_SLOTS * HLE_STRIDE)

/* Zero-copy SeCpu HLE fast-path kinds (populated at slot registration in core.c) */
enum {
    W64_HLE_FAST_NONE = 0,
    W64_HLE_FAST_MEMSET,
    W64_HLE_FAST_MEMCPY,
    W64_HLE_FAST_MEMMOVE,
    W64_HLE_FAST_MEMCMP,
    W64_HLE_FAST_SQRTF,
    W64_HLE_FAST_POWF,
    W64_HLE_FAST_FLOORF,
    W64_HLE_FAST_CEILF,
    W64_HLE_FAST_EXPF,
    W64_HLE_FAST_LOGF,
    W64_HLE_FAST_SINF,
    W64_HLE_FAST_COSF,
    W64_HLE_FAST_ATAN2F,
    W64_HLE_FAST_FMODF,
    W64_HLE_FAST_ENTER_CS,
    W64_HLE_FAST_LEAVE_CS,
    W64_HLE_FAST_ACQ_SRW_S,
    W64_HLE_FAST_REL_SRW_S,
    W64_HLE_FAST_ACQ_SRW_X,
    W64_HLE_FAST_REL_SRW_X,
    W64_HLE_FAST_WAKE_CV,
    W64_HLE_FAST_WAKE_ALL_CV,
    W64_HLE_FAST_GET_TID,
    W64_HLE_FAST_QPC,
    W64_HLE_FAST_LDIV,
    W64_HLE_FAST_RAND,
    W64_HLE_FAST_ASINF,
    W64_HLE_FAST_ACOSF,
    W64_HLE_FAST_TANF,
    W64_HLE_FAST_ATANF,
    W64_HLE_FAST_FABSF,
    W64_HLE_FAST_SQRT,
    W64_HLE_FAST_SIN,
    W64_HLE_FAST_COS,
    W64_HLE_FAST_TLS_GET,
    W64_HLE_FAST_STRCAT_S,
    W64_HLE_FAST_STRCPY_S,
    W64_HLE_FAST_STRNCPY_S,
    W64_HLE_FAST_STRLEN,
    W64_HLE_FAST_WCSLEN,
    W64_HLE_FAST_WCSCPY_S,
    W64_HLE_FAST_YIELD,
    W64_HLE_FAST_GET_TICK,      /* GetTickCount / timeGetTime */
    W64_HLE_FAST_GET_TICK64,    /* GetTickCount64 */
    W64_HLE_FAST_QPF,           /* QueryPerformanceFrequency */
    W64_HLE_FAST_TLS_SET,       /* TlsSetValue */
    W64_HLE_FAST_GET_LAST_ERROR,
    W64_HLE_FAST_SET_LAST_ERROR,
    /* HLE extra (2026-12-17 queue): semantics mirror the existing
     * k32_sync.c HLE exactly; HP_HLE_EXTRA=0 unclassifies them. */
    W64_HLE_FAST_GET_PID,       /* GetCurrentProcessId -> 0x100 */
    W64_HLE_FAST_GET_PROCESS,   /* GetCurrentProcess -> -1 */
    W64_HLE_FAST_GET_THREAD,    /* GetCurrentThread -> -2 */
    W64_HLE_FAST_FLS_GET,       /* FlsGetValue */
    W64_HLE_FAST_FLS_SET,       /* FlsSetValue */
    W64_HLE_FAST_TRY_ENTER_CS,  /* TryEnterCriticalSection */
    W64_HLE_FAST_PEEK_MSG,      /* PeekMessageW/A, empty-queue only */
    /* HLE extra (superlog build): leaf event/semaphore signalling,
     * exact mirrors of SetEvent_/ResetEvent_/ReleaseSemaphore_ via
     * shared helpers in k32_sync.c; HP_HLE_EXTRA=0 unclassifies. */
    W64_HLE_FAST_SET_EVENT,     /* SetEvent / WSASetEvent */
    W64_HLE_FAST_RESET_EVENT,   /* ResetEvent / WSAResetEvent */
    W64_HLE_FAST_REL_SEM,       /* ReleaseSemaphore */
    /* 10104: TryAcquireSRWLock* (+ Rtl* aliases), exact mirrors of
     * the slow entry points via shared helpers in k32_sync.c;
     * same always-on class as Acquire/ReleaseSRWLock* above. */
    W64_HLE_FAST_TRY_ACQ_SRW_X,
    W64_HLE_FAST_TRY_ACQ_SRW_S,
};
extern uint8_t g_w64_hle_fast[W64_SENT_SLOTS];
void w64_reset_prof_slot(void);
/* k32_sync.c shared leaf helpers: the slow HLE entry points
 * (SetEvent_/ResetEvent_/ReleaseSemaphore_) and the SeCpu fast
 * path both call these, so semantics cannot drift. Return is the
 * Win32 BOOL (1 ok, 0 invalid/wrong-type handle or add<=0). */
int w64_event_set_fast(uint64_t h);
int w64_event_reset_fast(uint64_t h);
int w64_sem_release_fast(uint64_t h, int32_t add, uint64_t prev_out);

/* ---- host -> guest calls ---- */
uint64_t w64_call(CPU *c, uint64_t fn, int n, ...);           /* integer/pointer args */
uint64_t w64_callv(CPU *c, uint64_t fn, int n, const uint64_t *args, unsigned float_mask);
CPU *w64_cpu(void);                  /* this host thread's guest CPU (created on demand) */

/* ---- modules (modules.c) ---- */
#define W64_MAX_MODULES 16
typedef struct {
    const w64_modspec_t *spec;
    uint64_t base, size, entry;
    int mapped, attached, is_dll, tls_index, load_order, no_thread_calls;
    uint64_t tls_start, tls_end, tls_zero, tls_index_va, tls_callbacks;
    uint32_t exp_rva, exp_size, pdata_rva, pdata_size;
} w64_module_t;
extern w64_module_t g_mods[W64_MAX_MODULES];
extern int g_nmods;
w64_module_t *w64_module_find(const char *name);
w64_module_t *w64_module_by_va(uint64_t va);
w64_module_t *w64_module_by_base(uint64_t base);
uint64_t w64_module_export(w64_module_t *m, const char *name);   /* name may be an ordinal (< 0x10000) */
int  w64_module_attach(w64_module_t *m);
int  w64_modules_init(const char *gamedir);
void w64_modules_thread_attach(CPU *c);
uint64_t w64_tls_array_new(void);
void w64_tls_array_free(uint64_t arr);

/* ---- image (the executable, g_mods[0]) ---- */
extern uint64_t w64_image_base, w64_image_size, w64_entry;
int  w64_load(const char *gamedir);
int  w64_run_entry(void);
void w64_thread_attach(CPU *c);      /* TEB + TLS for the calling host thread */
void w64_thread_detach(void);        /* free them again when a guest thread ends */
uint64_t w64_thread_id(void);        /* guest thread id (TEB) */

/* ---- printf with Win64 argument passing (fmt.c): the remaining register/stack arguments of the
 * current host-function call, or a Win64 va_list (a pointer to consecutive 8-byte slots) ---- */
typedef struct { CPU *c; int idx; uint64_t va; } w64_va;
static inline uint64_t w64_va_next(w64_va *v)
{
    if (v->c) return w64_arg(v->c, v->idx++);
    uint64_t r = rd64(v->va); v->va += 8; return r;
}
int w64_vformat(char *out, size_t cap, const char *fmt, w64_va *v);   /* returns full length like vsnprintf */

/* ---- logging ---- */
extern int w64_trace;                /* W64_TRACE: 1 = imports, 2 = + SDL/GL */
void w64_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Wave7 item 5: guarded logging whose arguments are NOT evaluated when
 * the guard/rate says no (plain w64_log args always are). W64_LOG_IF is
 * for level/flag-gated sites (e.g. w64_trace); W64_LOG_EVERY(n, ...) fires
 * on calls 0, n, 2n, ... of that call site, for rate-limited telemetry. */
#define W64_LOG_IF(cond, ...) do { if (cond) w64_log(__VA_ARGS__); } while (0)
#define W64_LOG_EVERY(n, ...) do { \
    static uint64_t hp_w7_ctr_; \
    uint64_t hp_w7_i_ = __atomic_fetch_add(&hp_w7_ctr_, 1, __ATOMIC_RELAXED); \
    if ((n) <= 1 || (hp_w7_i_ % (uint64_t)(n)) == 0) w64_log(__VA_ARGS__); \
} while (0)
void w64_fatal(CPU *c, const char *fmt, ...) __attribute__((format(printf, 2, 3), noreturn));
void w64_backtrace(CPU *c);

/* ---- strings ---- */
size_t w16len(const uint16_t *s);
char  *w16_to_utf8(const uint16_t *s, int len);               /* malloc'd; len<0 = NUL-terminated */
/* wave4 item 4: borrowed per-thread scratch conversion (hp_wave4.c).
 * The result is valid until hp_scratch_release(); nested borrows take
 * different slots, oversized/exhausted/kill-switch fall back to malloc
 * (release frees it). Never store the pointer or hand it to the guest. */
typedef struct { char *ptr; int slot; } hp_scratch_t;
char *hp_scratch_w16(const uint16_t *s, int len, hp_scratch_t *tok);
char *hp_scratch_dup(const char *s, hp_scratch_t *tok);
void  hp_scratch_release(hp_scratch_t *tok);
/* wave4 items 6/7 (hp_wave4.c): fed from the 2 s cache-save tick. */
void hp_wave4_note_presents(uint64_t presents, int paused);
int  hp_wave4_frame_pressure(void);     /* item 6: relieve our telemetry only */
void hp_wave4_note_deferred(void);
int  hp_wave4_cleanup_on(void);         /* item 7 kill-switch, for k32_file.c pool */
int  hp_wave4_relief_on(void);          /* item 6 kill-switch */
int  hp_wave4_scratch_on(void);         /* item 4 kill-switch */
int  w64_fileobj_pool_step(int budget); /* k32_file.c: staged pool shrink */
int    utf8_to_w16(const char *s, uint16_t *out, int cap);    /* returns units written incl. NUL */
uint16_t *utf8_to_w16_dup(const char *s);

/* ---- paths ---- */
extern char w64_gamedir[1024];       /* host directory holding resources.gpak */
extern char w64_userdir[1024];       /* host directory for saves/config (C:\ maps here) */
void w64_host_path(const char *win, char *out, size_t cap);   /* Windows path -> host path */

/* ---- handles ---- */
enum { H_FREE, H_FILE, H_EVENT, H_MUTEX, H_SEM, H_THREAD, H_FIND, H_MAPPING, H_HEAP, H_MODULE, H_OTHER };
typedef struct w64_obj w64_obj;
uint64_t w64_handle_new(int type, void *obj);
/* native_call.c: calls from guest code into native (DXVK) object methods */
int w64_native_code(uint64_t va);
void w64_native_call(CPU *c, uint64_t fn);
void    *w64_handle_get(uint64_t h, int type);
int      w64_handle_type(uint64_t h);
void     w64_handle_close(uint64_t h);

/* last error lives in the TEB like on Windows */
void     w64_set_last_error(uint32_t e);
uint32_t w64_get_last_error(void);

/* time */
uint64_t w64_now_ns(void);
/* wave12: GetTickCount/GetTickCount64/timeGetTime milliseconds from
 * CNTVCT_EL0 at the QPC rate, CLOCK_MONOTONIC epoch (k32_sync.c;
 * HP_TICK_CNTVCT=0 = old clock_gettime path). */
uint64_t w64_tick_ms(void);
/* wave12: Sleep(0)/SleepEx(0)/SwitchToThread bounded pause backoff
 * with a guaranteed periodic sched_yield (HP_YIELD_BACKOFF=0 = old
 * unconditional sched_yield). */
void w64_yield_backoff(void);

/* Preferential CPU placement for host-owned threads (core.c): big_pref=1
 * prefers the highest-capacity cores (A76 on Helio G99), big_pref=0 the
 * lowest (A55). Never a hard pin: the mask always keeps one escape core
 * from the other cluster and is intersected with the affinity the process
 * already has, so a cpuset restriction is never widened and a busy cluster
 * can still spill. Best-effort: any failure is logged and execution
 * continues unpinned. Kill-switch HP_AFFINITY=0. Guest threads are NOT
 * placed by this (their parallelism is the game's job system). */
void w64_thread_affinity_pref(int big_pref, const char *role);
/* Restore the affinity captured before the first pref call. Affinity is
 * inherited by pthread_create, so every guest/callback thread entry calls
 * this first: placing game-main/present must not trap the game's job
 * workers (children of those threads) on the preferred mask. */
void w64_thread_affinity_reset(void);
/* HP_TOPO=1 only (core.c/hp_sched.h): place a guest worker on the
 * worker mask; no-op otherwise (workers stay unrestricted). */
void w64_thread_affinity_topo_worker(const char *role);
/* HP_CPUSET_FOLLOW only (core.c): background host threads (timer
 * pools, wait dispatch) take the audio/IO mask (first two little
 * cores) so they never compete with main/present on the big cores
 * when the system cpuset opens. No-op without the switch. */
void w64_thread_affinity_follow_bg(const char *role);
/* HP_CPUSET_FOLLOW + HP_CPUSET_FOLLOW_DXVK (opt-in, default OFF, core.c):
 * on the first present, place the DXVK plugin threads (comm "dxvk-*":
 * dxvk-submit, dxvk-queue, dxvk-cs) on the worker class mask (same class
 * as the guest workers, always inside the cpuset of the moment). Runs
 * once per process; no-op unless both HP_CPUSET_FOLLOW=1 and
 * HP_CPUSET_FOLLOW_DXVK=1. */
void w64_follow_place_dxvk_once(void);
/* HP_CPUSET_FOLLOW_LITTLE escape (10120, opt-in: only inside the
 * little-only button, default OFF, core.c): called from the existing
 * 2 s tick. A guest worker that used >= HP_LITTLE_ESCAPE_PCT of one
 * core over the interval gets the workers|big class 0xfc as its own
 * mask (effective = own AND cpuset); hysteresis, never narrowed back,
 * no-op when the worker's effective mask already has the A76. No new
 * thread/timer/flag. */
void w64_follow_little_escape_tick(void);
/* HP_TOPO_ADAPT (core.c/hp_sched.h, launcher pref topo_adapt,
 * default ON since 1.0.0): adaptive worker spill on proven 2+6 topologies.
 * boost_self runs the game-main/present-submit nice ladder (-12,
 * fallback -8/-4, achieved value logged) and decides the session
 * on game-main: main above -8, non-2+6, HP_TOPO/HP_AFFINITY off
 * all disable the session (normal worker mask, no cap). While the
 * session is on, worker-class affinity widens to workers|big and
 * k32_sync caps worker nice at w64_topo_adapt_worker_cap()
 * (achieved+4, floored -8). Toggle off = 6.0.4 behaviour exactly;
 * the pref is read at game-process boot, so it applies from the
 * next game start, never live to already-created threads. */
int w64_topo_adapt_requested(void);
int w64_topo_adapt_session_on(void);
int w64_topo_adapt_worker_cap(void); /* HP_TOPO_ADAPT_NO_CAP when off */
void w64_topo_adapt_boost_self(const char *role);
/* Ladder-achieved nice for game-main/present-submit (1000 =
 * undecided); protect-self records this value. */
int w64_topo_adapt_achieved_for(const char *role);
/* Bound the calling thread's inherited nice to the worker cap
 * (threads spawned by boosted main/present inherit -12). No-op
 * with the adapt session off. */
void w64_topo_adapt_clamp_self(void);

/* Wave2 item 6 (k32_sync.c): dynamic guest-worker priority. Demotion
 * is OFF by default (0.5.22 log: 25 workers demoted, fps 20 -> ~6-8,
 * priority inversion vs game-main's synchronous frame-end wait):
 * protect-only registry/restore, protect_self marks game-main /
 * present-submit as never demoted (their pref=big affinity above is
 * separate and unchanged). HP_DYNPRIO=1 re-enables demotion for
 * bisect; HP_DYNPRIO=0 disables the registry (previous
 * SetThreadPriority-only behaviour). */
void w64_dynprio_note(unsigned long long presents, int paused);
void w64_dynprio_protect_self(const char *role);
/* HP_ADPF_MULTI=1 (hp_sched.h, k32_sync.c): snapshot protected
 * (game-main/present-submit) + active guest-worker ktids for
 * APerformanceHint_setThreads. Returns count written (<= cap). */
int w64_adpf_tids_snapshot(int32_t *tids, int cap);
/* 10119 (log only): active guest-worker ktids for the [sys] affinity probe. */
int w64_dynprio_worker_tids(pid_t *out, int cap);
/* 6.0.4 PeekMessageW/A empty-queue fast path (user32.c): returns 1
 * only when the queue is provably empty (atomic mirrors), no quit
 * is pending, no live WM_TIMER exists and no host pump is installed
 * (Android), so PeekMessage may return 0 without the lock, the
 * pump or the SeCpu<->CPU sync. Any doubt returns 0 and the full
 * HLE path runs unchanged. Kill-switch HP_PEEK_FAST=0. */
int w64_user32_peek_empty_fast(void);
/* Wave9 item 6 (hp_wave9.c): adaptive spacing of secondary telemetry
 * collectors under thermal pressure. android_main feeds the Android
 * thermal status; profiler/memreport read the multiplier (1 = normal,
 * up to 8 = spaced, hysteresis in hp_wave9.h). Kill-switch
 * HP_TELEM_ADAPT=0. Crash logging never consults this. */
void hp_w9_thermal_note(int status);
int  hp_w9_thermal_status(void); /* last noted status, -1 unknown */
int  hp_w9_telem_mult(void);
int  hp_w9_telem_adapt_on(void);

/* the TEB of the calling thread */
extern __thread uint8_t *w64_teb;
#define TEB_STACK_BASE   0x08
#define TEB_STACK_LIMIT  0x10
#define TEB_SELF         0x30
#define TEB_PID          0x40
#define TEB_TID          0x48
#define TEB_TLS_PTR      0x58
#define TEB_PEB          0x60
#define TEB_LAST_ERROR   0x68
#define TEB_TLS_SLOTS    0x1480
#define TEB_TLS_EXP      0x1780
#define TEB_SIZE         0x2000
