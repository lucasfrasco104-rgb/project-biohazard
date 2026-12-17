/*
 * hp_sched.h - pure policy for the scheduling/parallelism experiments
 * (2026-12-17 queue). Each experiment is gated by env (exact "1"):
 * unset/anything else reproduces the 0.5.24 behaviour. Since 6.0.0
 * (owner order 2026-12-17 night) android_main.c defaults_on_600()
 * sets HP_TOPO/HP_SPIN32/HP_ADPF_MULTI/HP_UCLAMP/HP_SWAPCHAIN_MAX3
 * to "1" unless debug.re7recomp.env already set them -- NAME=0 there
 * is the per-gate kill-switch, no rebuild needed to bisect.
 *
 * Item 1 (HP_ADPF_MULTI=1): the ADPF hint session today is keyed to the
 * single present-submit tid (native_call.c) and already reports
 * reportActualWorkDuration per frame. Multi mode additionally calls
 * APerformanceHint_setThreads (API 33+, dlsym, absent = keep single)
 * with game-main + present-submit (dynprio protected list) + active
 * RE Engine guest workers (dynprio registry), refreshed at most every
 * HP_SCHED_ADPF_REFRESH_NS. DXVK-internal compiler threads are NOT
 * included: their tids live inside the DXVK plugin and are not exposed
 * to the runtime; inventing them (e.g. scanning /proc) would race tid
 * reuse. Risk: every listed thread gets the hint boost, so listing
 * ~25 workers can raise A55 clocks/heat; that is why it is opt-in and
 * capped, and why no FPS gain is claimed.
 *
 * Nothing here touches resolution/ResizeBuffers/swapchain/SurfaceView,
 * re7.exe, samplerLodBias/useEarlyDiscard, VRAM, gplAsyncCache,
 * minSwapchainLatency, the MP4 path or mali_crash_log.txt.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Exact "1" (surrounding blanks tolerated, matching the JIT suspect
 * gates). NULL/empty/"0"/"true"/"10" are all OFF: an experiment must
 * never turn on by a typo'd value. */
static inline int hp_sched_env_on(const char *e)
{
    if (!e) return 0;
    while (*e == ' ' || *e == '\t') e++;
    if (e[0] != '1') return 0;
    e++;
    while (*e == ' ' || *e == '\t') e++;
    return *e == '\0';
}

#define HP_SCHED_ADPF_MAX_TIDS 32
#define HP_SCHED_ADPF_REFRESH_NS 2000000000ull /* 2 s, dynprio-note cadence */

/* Append tid if positive, not already present and cap allows.
 * Returns the new count. Pure, host-tested. */
static inline int hp_sched_tid_add(int32_t *tids, int n, int cap, int32_t tid)
{
    if (!tids || tid <= 0 || n < 0 || n >= cap) return n;
    for (int i = 0; i < n; i++)
        if (tids[i] == tid) return n;
    tids[n] = tid;
    return n + 1;
}

/* Refresh decision: first call (last==0) always refreshes; afterwards
 * at most once per interval. Unsigned delta is wrap-safe. */
static inline int hp_sched_refresh_due(uint64_t now_ns, uint64_t last_ns,
                                       uint64_t interval_ns)
{
    if (!last_ns) return 1;
    return now_ns - last_ns >= interval_ns;
}

/* ---- item 2: topology masks (HP_TOPO=1) ----
 * Legacy placement keeps one escape core from the other cluster
 * (big={6,7,5}=0xe0, little={0..5,6}=0x7f on the G99), so a worker can
 * spill onto an A76 and game-main can spill onto CPU5. HP_TOPO=1 is
 * the disjoint experiment from the prompt: big={6,7}=0xc0,
 * workers/JIT-bg={2,3,4,5}=0x3c, audio/IO={0,1}=0x03. Hard masks can
 * trap a class on a saturated cluster (that is the risk being A/B'd),
 * so default stays legacy. Masks are derived from cpu_capacity, never
 * hard-coded cpu numbers, and intersected with the allowed mask. */
enum { HP_TOPO_BIG = 0, HP_TOPO_WORKER = 1, HP_TOPO_AUDIO_IO = 2 };

static inline uint64_t hp_topo_mask(const long *cap, int ncpu,
                                    uint64_t allowed, int cls)
{
    long mn = -1, mx = -1;
    int nlittle = 0;
    if (!cap || ncpu <= 0 || ncpu > 64) return 0;
    for (int cpu = 0; cpu < ncpu; cpu++) {
        if (cap[cpu] <= 0 || !(allowed & (1ull << cpu))) continue;
        if (mn < 0 || cap[cpu] < mn) mn = cap[cpu];
        if (cap[cpu] > mx) mx = cap[cpu];
    }
    if (mn < 0 || mn == mx) return 0; /* homogeneous: no topology */
    for (int cpu = 0; cpu < ncpu; cpu++)
        if (cap[cpu] == mn && (allowed & (1ull << cpu))) nlittle++;
    uint64_t mask = 0;
    int little_idx = 0;
    for (int cpu = 0; cpu < ncpu; cpu++) {
        if (cap[cpu] <= 0 || !(allowed & (1ull << cpu))) continue;
        if (cls == HP_TOPO_BIG) {
            if (cap[cpu] == mx) mask |= 1ull << cpu;
        } else if (cap[cpu] == mn) {
            int take = (cls == HP_TOPO_AUDIO_IO)
                ? (little_idx < 2)
                : (nlittle <= 2 || little_idx >= 2);
            if (take) mask |= 1ull << cpu;
            little_idx++;
        }
    }
    return mask;
}

/* ---- item 3: lock-holder preemption (HP_SPIN32=1 / HP_UCLAMP=1) ----
 * Legacy spin before futex: CS/SRW 64 retries, event 256 (32 when
 * waiters already queued), semaphore WFE window ~250 us (hardware
 * standby, not busy spin -- left alone). SwitchToThread/Sleep(0)
 * already have the wave12 bounded pause + guaranteed sched_yield.
 * HP_SPIN32=1 caps CS/SRW/event spin at 32 so a preempted holder is
 * not waited on by burning a big core; the futex fallback and all
 * lock semantics are unchanged. Risk: more futex syscalls/wakeups if
 * holds really last 32..64 retries -- spin acq/futex counters in the
 * profiler [sys] line are the A/B evidence. Default stays legacy.
 *
 * HP_UCLAMP=1 sets sched_util_min (default 768/1024, override
 * HP_UCLAMP_MIN clamped 0..1024) on guest workers via sched_setattr
 * at registration. Android may deny uclamp to apps (EPERM/EINVAL):
 * failure is logged once and execution continues unclamped. Risk:
 * util_min=768 on A55 workers can pin clocks high -> heat/throttle;
 * opt-in only, no FPS claim. */
static inline int hp_sched_spin_limit(const char *e, int legacy)
{
    return hp_sched_env_on(e) ? 32 : legacy;
}

static inline int hp_sched_uclamp_min(const char *on_env,
                                      const char *min_env)
{
    if (!hp_sched_env_on(on_env)) return -1; /* off */
    if (!min_env || !*min_env) return 768;
    long v = 0;
    const char *p = min_env;
    int neg = 0;
    if (*p == '-') { neg = 1; p++; }
    if (!*p) return 768;
    for (; *p; p++) {
        if (*p < '0' || *p > '9') return 768; /* invalid -> default */
        v = v * 10 + (*p - '0');
        if (v > 100000) break;
    }
    if (neg) v = -v;
    if (v < 0) v = 0;
    if (v > 1024) v = 1024;
    return (int)v;
}

/* ---- swapchain image-count cap (HP_SWAPCHAIN_MAX3=1) ----
 * Owner-authorized 2026-12-17 20:27, this point only: cap the
 * swapchain image count at 3 keeping MAILBOX (present-mode selection
 * untouched; ResizeBuffers/resolution/SurfaceView still forbidden).
 * The count is chosen inside DXVK's Presenter (gfx/dxvk/
 * prepare_269.py patch, play backend 2.6.9 only); this pure helper
 * mirrors that arithmetic for host tests. Vulkan floor: the create
 * count must be >= surface minImageCount, so when minImageCount > 3
 * the cap is skipped (logged) instead of requesting an invalid
 * count -- an old log showed image counts 7/8/8, so this case is
 * real on this stack. Default off = previous count formula. */
static inline uint32_t hp_swapchain_count(uint32_t legacy_count,
                                          uint32_t min_image_count,
                                          int max3_on)
{
    if (max3_on && legacy_count > 3u && min_image_count <= 3u)
        return 3u;
    return legacy_count;
}

#ifdef __cplusplus
}
#endif
