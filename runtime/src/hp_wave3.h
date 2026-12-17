/*
 * hp_wave3.h - pure decision logic for wave3 items 3, 6 and 7.
 *
 * Item 3 (audio object/voice pool): retain-or-drop decision for a
 * recycled object under a hard byte/count cap. The pools themselves
 * live in xaudio2.c (voices, already a static array) and wasapi.c
 * (small COM objects that used to be calloc'd per Activate/GetService
 * and never freed). This header only decides caps, so it is
 * host-testable as-is (tools/test_wave3.c).
 *
 * Item 6 (menu/cutscene containment): a small state machine fed by
 * signals that really exist in this codebase - the present counter
 * and the paused flag (already fed every 2 s by cache_save_thread
 * for the JIT precompile duty-cycle) plus MF video activity
 * (hp_mf_video_active(), re2_compat.c: a source reader decoded a
 * frame in the last 3 s). There is NO reliable "in menu" signal:
 * presents flow in menus and gameplay alike, and stalled presents
 * mean loading (where background work should run, not stop). So
 * containment engages only on MF-active (cutscene video) or paused,
 * and only defers work we own: the periodic DXVK/JIT cache-save I/O
 * burst (bounded deferral) and idle audio-mixer wakeups. It never
 * touches guest threads, DXVK, resolution/swapchain or the game.
 *
 * Item 7 (gradual cache shedding under memory pressure): hysteresis
 * state machine over MemAvailable/MemTotal. Enter pressure only
 * after consecutive low samples, shed ONE step per tick (audio pool,
 * then MF frame pool + WASAPI stage, then heap purge - the actual
 * freeing lives in the owning .c files), exit only above a higher
 * threshold so it cannot flap. Only truly discardable/recreatable
 * caches are shed; JIT arena, DXVK pipelines, guest VirtualAlloc
 * and prefetched page cache are deliberately NOT touched.
 */
#ifndef HP_WAVE3_H
#define HP_WAVE3_H

#include <stdint.h>

/* ---------------------------------------------------------- item 3 -- */
/* Hard caps for retained (recycled, currently unused) audio objects.
 * Objects are tiny (tens of bytes); the cap exists so a pathological
 * Activate/Release loop can never grow the pool without bound. */
#define HP_APOOL_MAX_OBJECTS 64u
#define HP_APOOL_MAX_BYTES   (64u * 1024u)

enum hp_pool_decision {
    HP_POOL_DROP = 0,   /* pool full/oversized: free() it, old behaviour */
    HP_POOL_RETAIN = 1  /* keep it for the next allocation of its size  */
};

static inline enum hp_pool_decision hp_pool_decide(uint32_t retained_objects,
                                                    uint32_t retained_bytes,
                                                    uint32_t obj_bytes)
{
    if (obj_bytes == 0 || obj_bytes > HP_APOOL_MAX_BYTES) return HP_POOL_DROP;
    if (retained_objects >= HP_APOOL_MAX_OBJECTS) return HP_POOL_DROP;
    if (retained_bytes > HP_APOOL_MAX_BYTES - obj_bytes) return HP_POOL_DROP;
    return HP_POOL_RETAIN;
}

/* MF decoded-frame buffer pool (re2_compat.c): one NV12 frame is
 * w*h*3/2 bytes (up to ~3 MiB at 1080p), malloc/free'd per frame
 * before. Retain a few same-size buffers; cap total retained bytes
 * so the pool itself never becomes the memory problem, and item 7
 * can shed it whole under pressure. */
#define HP_MF_POOL_MAX_BUFS  4u
#define HP_MF_POOL_MAX_BYTES (16u * 1024u * 1024u)

static inline enum hp_pool_decision hp_mf_pool_decide(uint32_t retained_bufs,
                                                       uint32_t retained_bytes,
                                                       uint32_t buf_bytes)
{
    if (buf_bytes == 0 || buf_bytes > HP_MF_POOL_MAX_BYTES) return HP_POOL_DROP;
    if (retained_bufs >= HP_MF_POOL_MAX_BUFS) return HP_POOL_DROP;
    if (retained_bytes > HP_MF_POOL_MAX_BYTES - buf_bytes) return HP_POOL_DROP;
    return HP_POOL_RETAIN;
}

/* ---------------------------------------------------------- item 6 -- */
enum hp_contain_state {
    HP_CONTAIN_OFF = 0,     /* gameplay/loading/unknown: no containment */
    HP_CONTAIN_CUTSCENE = 1,/* MF video decoding: defer our bg bursts   */
    HP_CONTAIN_PAUSED = 2   /* backgrounded: lifecycle already handles  */
};

/* MF activity must be seen on this many consecutive 2 s samples
 * before containment engages, so a single stray frame (thumbnail,
 * logo sting shorter than one sample) does not defer a cache save.
 * Disengaging is immediate: the first sample without MF activity
 * ends containment, so a deferred save runs at the next tick. */
#define HP_CONTAIN_ENTER_SAMPLES 2u
/* A periodic cache save may be deferred at most this long while a
 * cutscene runs; after that it runs anyway (a very long cutscene
 * must not starve cache persistence). */
#define HP_CONTAIN_MAX_DEFER_MS 120000ull

typedef struct {
    enum hp_contain_state state;
    unsigned mf_streak;         /* consecutive MF-active samples     */
    uint64_t entered_ms;        /* when CUTSCENE was entered         */
    uint64_t defer_since_ms;    /* first deferred save tick, 0=none  */
    unsigned long deferrals;    /* saves deferred (telemetry)        */
    unsigned long entries;      /* cutscene entries (telemetry)      */
} hp_contain_t;

static inline void hp_contain_init(hp_contain_t *s)
{
    s->state = HP_CONTAIN_OFF;
    s->mf_streak = 0;
    s->entered_ms = 0;
    s->defer_since_ms = 0;
    s->deferrals = 0;
    s->entries = 0;
}

/* Feed one sample. presents is accepted for telemetry/future use but
 * deliberately does not drive the state: no present rate separates
 * menu from gameplay in this codebase (see header comment). */
static inline enum hp_contain_state hp_contain_feed(hp_contain_t *s,
                                                    uint64_t now_ms,
                                                    unsigned long long presents,
                                                    int paused,
                                                    int mf_active)
{
    (void)presents;
    if (paused) {
        s->state = HP_CONTAIN_PAUSED;
        s->mf_streak = 0;
        s->defer_since_ms = 0;
        return s->state;
    }
    if (mf_active) {
        if (s->mf_streak < HP_CONTAIN_ENTER_SAMPLES) s->mf_streak++;
        if (s->mf_streak >= HP_CONTAIN_ENTER_SAMPLES &&
            s->state != HP_CONTAIN_CUTSCENE) {
            s->state = HP_CONTAIN_CUTSCENE;
            s->entered_ms = now_ms;
            s->entries++;
        }
    } else {
        s->mf_streak = 0;
        if (s->state == HP_CONTAIN_CUTSCENE) s->state = HP_CONTAIN_OFF;
        else if (s->state == HP_CONTAIN_PAUSED) s->state = HP_CONTAIN_OFF;
        s->defer_since_ms = 0;
    }
    return s->state;
}

/* At a periodic cache-save tick: 1 = defer this save (cutscene and
 * the deferral budget is not exhausted), 0 = save now. Records the
 * first deferral so the budget is measured from the original tick. */
static inline int hp_contain_defer_save(hp_contain_t *s, uint64_t now_ms)
{
    if (s->state != HP_CONTAIN_CUTSCENE) {
        s->defer_since_ms = 0;
        return 0;
    }
    if (s->defer_since_ms == 0) s->defer_since_ms = now_ms;
    if (now_ms - s->defer_since_ms >= HP_CONTAIN_MAX_DEFER_MS) {
        s->defer_since_ms = 0;   /* budget spent: save now, re-arm */
        return 0;
    }
    s->deferrals++;
    return 1;
}

/* ---------------------------------------------------------- item 7 -- */
/* Thresholds are percent of MemTotal available. Defaults are
 * deliberately conservative for a phone already running this game:
 * shed only when the system is genuinely tight, stop well before
 * the enter threshold (hysteresis) so steps do not repeat. */
#define HP_MEMSHED_LOW_PCT_DEFAULT  12u
#define HP_MEMSHED_HIGH_PCT_DEFAULT 18u
#define HP_MEMSHED_ENTER_SAMPLES    2u  /* consecutive low samples   */
#define HP_MEMSHED_STEPS            3u  /* 1 pools+prefetch, 2 caches, 3 heap */
#define HP_MEMSHED_STEP_MIN_MS      2000ull /* one step per tick max */
/* Sustained pressure: pools/caches refill while availability never
 * recovers above high (0.5.22 log: 8% for minutes, steps exhausted,
 * freed=0 forever after). Re-arm the 3 steps after this long still
 * below low, so refilled own buffers are shed again; 60 s bounds the
 * heap-purge cadence. Recovery above high still ends the episode. */
#define HP_MEMSHED_REARM_MS         60000ull

typedef struct {
    int in_pressure;
    unsigned low_streak;
    unsigned steps_done;        /* steps already shed this episode   */
    uint64_t last_step_ms;
    unsigned long episodes;     /* telemetry                         */
    unsigned long steps_total;  /* telemetry                         */
} hp_memshed_t;

static inline void hp_memshed_init(hp_memshed_t *s)
{
    s->in_pressure = 0;
    s->low_streak = 0;
    s->steps_done = 0;
    s->last_step_ms = 0;
    s->episodes = 0;
    s->steps_total = 0;
}

/* Pause/background reset: samples stop while paused, so a low streak
 * or an exhausted episode from before the pause is stale evidence on
 * resume -- it could shed on the first post-resume sample without the
 * two fresh low samples, or never shed again because steps_done was
 * already maxed in a previous pressure episode. Telemetry survives;
 * the next episode must re-prove pressure from fresh samples and then
 * sheds gradually from step 1 again (re-shedding an already-empty
 * pool frees 0 and is harmless). */
static inline void hp_memshed_reset(hp_memshed_t *s)
{
    s->in_pressure = 0;
    s->low_streak = 0;
    s->steps_done = 0;
    s->last_step_ms = 0;
}

/* Feed one sample (avail_pct = MemAvailable*100/MemTotal, 0..100).
 * Returns the step to shed now (1..HP_MEMSHED_STEPS) or 0 for none.
 * Gradual by construction: at most one step per HP_MEMSHED_STEP_MIN_MS
 * and never more than HP_MEMSHED_STEPS per pressure episode; a new
 * episode can only start after availability recovered above the
 * high threshold. Unknown input (avail_pct > 100) never sheds.
 * rearm_on=0 (HP_MEMSHED_REAL=0 bisect): no sustained-pressure
 * re-arm either -- the old steps run once per episode, exactly as
 * before the real shed existed. */
static inline unsigned hp_memshed_feed(hp_memshed_t *s, uint64_t now_ms,
                                       unsigned avail_pct,
                                       unsigned low_pct, unsigned high_pct,
                                       int rearm_on)
{
    if (avail_pct > 100u) return 0;
    if (high_pct <= low_pct) high_pct = low_pct + 1u;

    if (!s->in_pressure) {
        if (avail_pct < low_pct) {
            if (++s->low_streak >= HP_MEMSHED_ENTER_SAMPLES) {
                s->in_pressure = 1;
                s->steps_done = 0;
                s->last_step_ms = 0;
                s->episodes++;
            }
        } else {
            s->low_streak = 0;
        }
        if (!s->in_pressure) return 0;
    } else if (avail_pct > high_pct) {
        s->in_pressure = 0;
        s->low_streak = 0;
        s->steps_done = 0;
        return 0;
    }

    if (s->steps_done >= HP_MEMSHED_STEPS) {
        if (rearm_on && avail_pct < low_pct && s->last_step_ms != 0 &&
            now_ms - s->last_step_ms >= HP_MEMSHED_REARM_MS)
            s->steps_done = 0;   /* re-shed refilled buffers, gradual */
        else
            return 0;
    }
    if (s->last_step_ms != 0 &&
        now_ms - s->last_step_ms < HP_MEMSHED_STEP_MIN_MS)
        return 0;
    s->last_step_ms = now_ms;
    s->steps_total++;
    return ++s->steps_done;
}

#endif /* HP_WAVE3_H */
