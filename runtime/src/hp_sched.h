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
enum { HP_TOPO_BIG = 0, HP_TOPO_WORKER = 1, HP_TOPO_AUDIO_IO = 2,
       HP_TOPO_WORKER_ADAPT = 3 };

/* HP_TOPO_ADAPT=1 (launcher toggle "topo_adapt", default ON since 1.0.0):
 * adaptive worker spill for 2+6 SoCs without uclamp. The disjoint
 * HP_TOPO worker mask traps guest workers on the little cluster
 * even when the big cores are momentarily idle (frame-end join /
 * present wait); the adapt class widens the worker mask to
 * workers|big (Helio G99: 0x3c|0xc0 = 0xfc) so EAS may spill a
 * worker onto a free A76. Audio/IO stays on its own little pair
 * (0x03). The spill is only safe together with the nice hierarchy
 * audio -16 > game-main/present-submit -12 > workers capped -8
 * (today workers at -8 outrank game-main at ~0, so an uncapped
 * spill would preempt the serial frame path on the big cores);
 * core.c/k32_sync.c enforce that hierarchy and disable the adapt
 * session when game-main cannot reach nice -8. Everything here is
 * pure/host-tested; with HP_TOPO_ADAPT unset/0 none of it runs and
 * behaviour is exactly the 6.0.4 default.
 *
 * Exactly 2 big + >=4 little, counted over the ALLOWED mask only
 * (a cpuset without one A76 must not adapt), and any intermediate
 * cluster refuses: hp_topo_mask() only sees min/max capacity, so a
 * 2+2+4 part would silently fold the middle cluster into neither
 * mask. Missing capacity data on an allowed cpu also refuses --
 * the topology is then unproven, not 2+6. */
static inline int hp_topo_is_2plus6(const long *cap, int ncpu,
                                    uint64_t allowed)
{
    long mn = -1, mx = -1;
    int nbig = 0, nlittle = 0, nother = 0;
    if (!cap || ncpu <= 0 || ncpu > 64 || !allowed) return 0;
    for (int cpu = 0; cpu < ncpu; cpu++) {
        if (!(allowed & (1ull << cpu))) continue;
        if (cap[cpu] <= 0) return 0; /* allowed cpu, unknown capacity */
        if (mn < 0 || cap[cpu] < mn) mn = cap[cpu];
        if (cap[cpu] > mx) mx = cap[cpu];
    }
    if (mn < 0 || mn == mx) return 0;
    for (int cpu = 0; cpu < ncpu; cpu++) {
        if (!(allowed & (1ull << cpu))) continue;
        if (cap[cpu] == mx) nbig++;
        else if (cap[cpu] == mn) nlittle++;
        else nother++; /* intermediate cluster: refuse */
    }
    return nbig == 2 && nlittle >= 4 && nother == 0;
}

/* Allowed cpuset holds a single capacity class (e.g. the top-app cpuset
 * restricted to the 2 big cores of the G99: allowed=0xc0, log 10114).
 * There is no little cluster inside it, so no placement may narrow the
 * mask: every thread keeps the whole allowed set. */
/* Test-only helper: asserted in tools/test_sched.c to document the
 * single-class cpuset detection; the runtime never calls it (it uses
 * hp_topo_is_big_only / hp_topo_legacy_mask below). */
static inline int hp_topo_allowed_single_class(const long *cap, int ncpu,
                                               uint64_t allowed)
{
    long c0 = -1;
    if (!cap || ncpu <= 0 || ncpu > 64 || !allowed) return 0;
    for (int cpu = 0; cpu < ncpu; cpu++) {
        if (!(allowed & (1ull << cpu)) || cap[cpu] <= 0) continue;
        if (c0 < 0) c0 = cap[cpu];
        else if (cap[cpu] != c0) return 0;
    }
    return c0 > 0;
}
/* Allowed cpuset is a homogeneous slice of the BIG cluster: every allowed
 * core has the SoC's maximum capacity and the SoC has slower cores outside
 * the cpuset. Same purpose as hp_topo_is_2plus6 for the adapt session:
 * when guest workers run on the big cores, game-main/present-submit must
 * ladder deeper (-12) and workers must be capped (achieved+4) so they
 * never outrank the serial frame path they share a core with. */
static inline int hp_topo_is_big_only(const long *cap, int ncpu,
                                      uint64_t allowed)
{
    long mx = -1, c0 = -1;
    int n = 0, slower = 0;
    if (!cap || ncpu <= 0 || ncpu > 64 || !allowed) return 0;
    for (int cpu = 0; cpu < ncpu; cpu++)
        if (cap[cpu] > mx) mx = cap[cpu];
    if (mx <= 0) return 0;
    for (int cpu = 0; cpu < ncpu; cpu++) {
        if (cap[cpu] > 0 && cap[cpu] < mx) slower = 1;
        if (!(allowed & (1ull << cpu))) continue;
        if (cap[cpu] <= 0 || cap[cpu] != mx) return 0;
        c0 = cap[cpu];
        n++;
    }
    return n > 0 && c0 == mx && slower;
}
/* HP_CPUSET_FOLLOW=1 (log 16:41): the top-app cpuset of the system
 * oscillates between big-only (0xc0) and full (0xff). A thread whose
 * own mask is the full 0..63 follows that cpuset by itself; these two
 * helpers look at the SoC layout (cpu_capacity, independent of the
 * cpuset of the moment):
 *  - hp_topo_soc_mask: every cpu with known capacity (the whole SoC);
 *    the adapt topology check uses it in follow mode because the
 *    thread can run on any core as the cpuset opens/closes.
 *  - hp_topo_big_mask_all: every cpu at the SoC's maximum capacity
 *    (the big cluster: 0xc0 on the G99). Big roles (game-main,
 *    present-submit) are pinned to it intersected with the cpuset so
 *    they never spill onto an A55 when the cpuset opens. 0 when no
 *    capacity data. */
static inline uint64_t hp_topo_soc_mask(const long *cap, int ncpu)
{
    uint64_t m = 0;
    if (!cap || ncpu <= 0 || ncpu > 64) return 0;
    for (int cpu = 0; cpu < ncpu; cpu++)
        if (cap[cpu] > 0) m |= 1ull << cpu;
    return m;
}
static inline uint64_t hp_topo_big_mask_all(const long *cap, int ncpu)
{
    long mx = -1;
    uint64_t m = 0;
    if (!cap || ncpu <= 0 || ncpu > 64) return 0;
    for (int cpu = 0; cpu < ncpu; cpu++)
        if (cap[cpu] > mx) mx = cap[cpu];
    if (mx <= 0) return 0;
    for (int cpu = 0; cpu < ncpu; cpu++)
        if (cap[cpu] == mx) m |= 1ull << cpu;
    return m;
}
/* Legacy (HP_TOPO off) preferential mask: preferred cluster + one escape
 * core of the other cluster. When the allowed cpuset has no core of the
 * preferred class (big-only cpuset, little-pref thread), return 0 = "do
 * not narrow": the old loop still pinned to the single escape core,
 * trapping all 33 guest workers on one A76 while the other idled
 * (log 10114: mask=0x40 was 0xc0; cpu6 28.9 s vs cpu7 2.9 s). */
static inline uint64_t hp_topo_legacy_mask(const long *cap, int ncpu,
                                           uint64_t allowed, int big_pref)
{
    long mn = -1, mx = -1;
    if (!cap || ncpu <= 0 || ncpu > 64 || !allowed) return 0;
    for (int cpu = 0; cpu < ncpu; cpu++) {
        if (!(allowed & (1ull << cpu)) || cap[cpu] <= 0) continue;
        if (mn < 0 || cap[cpu] < mn) mn = cap[cpu];
        if (cap[cpu] > mx) mx = cap[cpu];
    }
    if (mn < 0 || mn == mx) return 0; /* homogeneous: nothing to prefer */
    long pref = big_pref ? mx : mn;
    uint64_t want = 0;
    int hit = 0, escape = -1;
    for (int cpu = 0; cpu < ncpu; cpu++) {
        if (!(allowed & (1ull << cpu)) || cap[cpu] <= 0) continue;
        if (cap[cpu] == pref) { want |= 1ull << cpu; hit = 1; }
        else if (escape < 0 || big_pref) escape = cpu;
    }
    if (!hit || escape < 0) return 0; /* nothing to add: no narrowing */
    want |= 1ull << escape;
    return want;
}

static inline uint64_t hp_topo_mask(const long *cap, int ncpu,
                                    uint64_t allowed, int cls)
{
    long mn = -1, mx = -1;
    int nlittle = 0;
    if (!cap || ncpu <= 0 || ncpu > 64) return 0;
    if (cls == HP_TOPO_WORKER_ADAPT) {
        /* Spill mask only on a proven 2+6; anything else is the
         * exact normal worker mask (no widening, no narrowing). */
        if (!hp_topo_is_2plus6(cap, ncpu, allowed))
            return hp_topo_mask(cap, ncpu, allowed, HP_TOPO_WORKER);
        return hp_topo_mask(cap, ncpu, allowed, HP_TOPO_WORKER)
             | hp_topo_mask(cap, ncpu, allowed, HP_TOPO_BIG);
    }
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

/* HP_CPUSET_FOLLOW placement mask for a class: the SoC topology mask
 * itself (independent of the cpuset of the moment), written as the
 * thread's OWN mask. The kernel keeps effective = own AND cpuset, so
 * the thread follows the cpuset when the system opens or closes it
 * (log 16:41: top-app 0xc0 / 0xff) and never stays frozen on a
 * narrowed mask. Deliberately NOT intersected with the cpuset: writing
 * a narrowed mask as own is what trapped every worker on 0xc0. */
static inline uint64_t hp_topo_follow_mask(const long *cap, int ncpu, int cls)
{
    uint64_t soc = hp_topo_soc_mask(cap, ncpu);
    if (!soc) return 0;
    if (cls == HP_TOPO_BIG) return hp_topo_big_mask_all(cap, ncpu);
    return hp_topo_mask(cap, ncpu, soc, cls);
}
/* HP_CPUSET_FOLLOW own-mask clamp: sched_setaffinity with a mask that
 * has no cpu in common with the thread's cpuset fails with EINVAL
 * (lulu, measured on cgroup v2: cpuset {1}, set {0} -> errno 22, own
 * mask unchanged). A thread created while the top-app cpuset is
 * closed (0xc0) with a little-only class mask (0x03 audio/IO, 0x3c
 * workers without adapt) would therefore keep whatever it had. The
 * follow own mask is want when it touches the cpuset, otherwise
 * want | cpuset (0x03 with cpuset 0xc0 -> 0xc3: effective 0xc0 while
 * closed, and the wanted little cores plus the big cores once the
 * system opens the cpuset). Never an empty or out-of-cpuset mask. */
static inline uint64_t hp_topo_follow_clamp(uint64_t want, uint64_t cpuset)
{
    if (!want) return 0;
    if (want & cpuset) return want;
    return want | cpuset;
}

/* HP_CPUSET_FOLLOW_LITTLE=1 (opt-in, default OFF, A/B): worker class in
 * the follow mode. With little_only off this is exactly today's choice
 * (adapt session on -> HP_TOPO_WORKER_ADAPT 0xfc, off -> HP_TOPO_WORKER
 * 0x3c). With little_only on the worker stays HP_TOPO_WORKER (0x3c =
 * A55 2-5 only) even when adapt is on, so on an open cpuset (0xff) the
 * A76 stay free for game-main/present-submit; on a closed cpuset (0xc0)
 * hp_topo_follow_clamp(0x3c, 0xc0) = 0xfc and the effective mask is
 * 0xc0, identical to today. Pure, host-tested. */
static inline int hp_topo_follow_worker_cls(int adapt, int little_only)
{
    if (little_only) return HP_TOPO_WORKER;
    return adapt ? HP_TOPO_WORKER_ADAPT : HP_TOPO_WORKER;
}
/* HP_CPUSET_FOLLOW_LITTLE escape (10120, inside the little-only button,
 * default OFF): with little-only on every guest worker is pinned to the
 * A55 class (0x3c) for the whole session. Log 10119: the three heaviest
 * guest threads (the guest spin 0x21b6a20 ~70% of a core, the
 * g_43c3ea40 worker ~47% and a pacer-like pool thread ~39%) sat on the
 * A55 while the A76 ran half idle. A worker that uses at least
 * HP_LITTLE_ESCAPE_PCT percent of one core over the sampling interval
 * (the existing 2 s tick; intervals shorter than
 * HP_LITTLE_ESCAPE_MIN_WALL_MS never trigger) is allowed back onto the
 * workers|big class 0xfc (A55 2-5 + A76) for the rest of the session
 * (hysteresis: never narrowed back). Pure, host-tested in
 * tools/test_sched.c. */
#define HP_LITTLE_ESCAPE_PCT 20
#define HP_LITTLE_ESCAPE_MIN_WALL_MS 1000ull
static inline int hp_topo_little_escape_due(uint64_t cpu_ms, uint64_t wall_ms)
{
    if (wall_ms < HP_LITTLE_ESCAPE_MIN_WALL_MS) return 0;
    return cpu_ms * 100ull >= wall_ms * (uint64_t)HP_LITTLE_ESCAPE_PCT;
}

/* HP_CPUSET_FOLLOW_DXVK=1 (opt-in, default OFF, A/B; only inside the
 * follow mode): the DXVK plugin creates its own threads (dxvk-submit,
 * dxvk-queue, dxvk-cs, ...) inside the plugin, so they inherit the mask
 * of whoever created them and the follow never passes through them
 * (log 10118: stuck on cpus 6-7 in 31/31 windows, dxvk-queue ~11,6
 * ms/f in sched_wait). The /proc/self/task scan matches them by comm
 * prefix "dxvk-": "dxvk-" exact and any "dxvk-..." match; "dxvk", ""
 * and NULL do not. Pure, host-tested (tools/test_sched.c). */
static inline int hp_topo_comm_is_dxvk(const char *comm)
{
    if (!comm) return 0;
    return strncmp(comm, "dxvk-", 5) == 0;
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
 * at registration. Since 6.0.4 it defaults OFF (android_main sets
 * HP_UCLAMP=0): on the owner's Android 16 it always failed EPERM.
 * Re-enabled manually, the first EPERM/EACCES/EINVAL disables it
 * for the process (k32_sync.c) instead of retrying per worker.
 *
 * Worker nice boost (6.0.4, replaces uclamp): guest workers with a
 * normal-or-above guest base nice (<= 0) are applied at nice -8
 * (mask 0x3c CPUs 2..5 already comes from HP_TOPO) so the frame's
 * synchronous worker join is not starved by background work.
 * Below-normal/idle guest bases (> 0) are respected exactly -- the
 * game asked for those threads to be deprioritised. Kill-switch
 * HP_WORKER_BOOST=0; a permission failure (EPERM/EACCES) disables
 * the boost for the process and falls back to the base nice. */
static inline int hp_sched_spin_limit(const char *e, int legacy)
{
    return hp_sched_env_on(e) ? 32 : legacy;
}

#define HP_WORKER_BOOST_NICE (-8)
static inline int hp_worker_nice(int base_nice, const char *boost_env)
{
    if (boost_env && boost_env[0] == '0' && boost_env[1] == '\0')
        return base_nice; /* HP_WORKER_BOOST=0 kill-switch */
    if (base_nice > 0) return base_nice; /* guest asked lower: respect */
    return base_nice < HP_WORKER_BOOST_NICE ? base_nice
                                            : HP_WORKER_BOOST_NICE;
}

/* HP_TOPO_ADAPT nice hierarchy (see hp_topo_is_2plus6 above):
 * game-main/present-submit target -12 via a verified ladder
 * (-12 -> -8 -> -4, same shape as the audio ladder); the adapt
 * session only stays on when game-main actually reaches -8.
 * Workers are then capped at achieved+4, never below -8: a guest
 * HIGHEST (-10) / TIME_CRITICAL (-16) worker must not outrank the
 * serial frame path on a big core it spilled onto. NO_CAP means
 * "adapt off": hp_worker_nice_adapt() is then hp_worker_nice()
 * exactly, so the default path is bit-identical. */
#define HP_TOPO_ADAPT_MAIN_NICE (-12)
#define HP_TOPO_ADAPT_MIN_MAIN_NICE (-8)
#define HP_TOPO_ADAPT_NO_CAP 1000 /* outside [-20,19]: no cap */

static inline int hp_topo_adapt_ladder(int *out, int cap)
{
    static const int steps[3] = { -12, -8, -4 };
    if (!out || cap <= 0) return 0;
    int n = cap < 3 ? cap : 3;
    for (int i = 0; i < n; i++) out[i] = steps[i];
    return n;
}

/* Session gate: game-main achieved nice must be at least -8. */
static inline int hp_topo_adapt_session_ok(int main_achieved_nice)
{
    return main_achieved_nice <= HP_TOPO_ADAPT_MIN_MAIN_NICE;
}

/* Worker cap for a given achieved main/present nice (the worse of
 * the two): achieved+4, floored at -8 so workers never go below
 * the 6.0.4 boost level even if main inherited something deeper. */
static inline int hp_topo_adapt_cap_for_achieved(int achieved_nice)
{
    int cap = achieved_nice + 4;
    return cap < HP_WORKER_BOOST_NICE ? HP_WORKER_BOOST_NICE : cap;
}

static inline int hp_worker_nice_adapt(int base_nice,
                                       const char *boost_env, int cap)
{
    int v = hp_worker_nice(base_nice, boost_env);
    if (cap != HP_TOPO_ADAPT_NO_CAP && v < cap) v = cap;
    return v;
}

/* Clamp an inherited nice to the adapt cap: threads created by
 * game-main/present-submit after their -12 ladder inherit -12, and
 * worker-class/callback threads among them (tp-worker, timer/wait
 * callbacks, profiler) must not run below the worker cap on the
 * widened mask. Only ever lowers priority (raises nice); NO_CAP
 * (adapt off) and already-at-or-above-cap values pass through. */
static inline int hp_topo_adapt_clamp_nice(int current_nice, int cap)
{
    if (cap == HP_TOPO_ADAPT_NO_CAP || current_nice >= cap)
        return current_nice;
    return cap;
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
