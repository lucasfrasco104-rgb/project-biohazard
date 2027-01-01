//! 0.4.6: background JIT precompilation during loading.
//!
//! Target: the stale-cache demand manifest (see `cache::stale_manifest`).
//! When a build legitimately invalidates the JIT cache (codegen/helper
//! change), the previous cache file's record order is the previous
//! session's first-demand order -- almost exactly the sequence this boot
//! will request. Two little-core threads recompile those VAs ahead of
//! demand, overlapping loading I/O instead of serializing compilation on
//! the demand path behind `compile_lock`.
//!
//! Safety shape (the whole point):
//! - Compile OUTSIDE `compile_lock` (`compile_one` is pure: fresh Cranelift
//!   Context per call, only immutable OnceLock globals). Publish INSIDE
//!   the lock in batches of <=128 KiB / <=128 functions (memcpy + mprotect
//!   + insert, sub-ms). Cache appends happen after the lock is released,
//!   only by the publish winner. A demand can therefore only ever wait
//!   behind one small publish -- measured via `demand_lock_wait_*`.
//! - Default: only VAs that already compiled and executed in a previous
//!   version (the manifest). Explicit opt-in full mode
//!   (`W64_JIT_PRECOMPILE_ALL=1`, Launcher button) instead sweeps every
//!   deduplicated `.pdata` start when there is no manifest. That is a
//!   deliberate user choice: it can take tens of minutes, grows the cache
//!   and arena by hundreds of MiB, and a lowerer panic is `panic=abort`.
//!   Full mode therefore checkpoints each claimed chunk BEFORE compiling
//!   it, so a poison function cannot crash-loop every restart (at most
//!   one claimed chunk per worker is skipped; demand fallback remains),
//!   deduplicates against the loaded cache, runs only on little cores at
//!   half duty during gameplay (one thread at quarter duty in background,
//!   so an opted-in sweep can still finish while the game is parked), and
//!   can be cancelled via `precompile_all.cancel` in the cache dir.
//!   Progress is logged and written to `precompile_all.progress` for the
//!   Launcher. Opt-in "wait for full precompile"
//!   (`W64_JIT_PRECOMPILE_WAIT=1` + `precompile_wait.hold` in the cache
//!   dir, both managed by Re7Activity) holds game entry behind the
//!   loading overlay until this sweep completes; while the hold file
//!   exists the sweep runs at full duty instead of half, and removing
//!   it (user enters early) drops back to half duty without cancelling
//!   the sweep or invalidating its checkpoint. Wait mode also spawns
//!   boost workers (total capped at 6, all cores, nice +5) on top of
//!   the base little-core pair: the user is explicitly waiting behind
//!   the overlay, so the big cores are otherwise idle while two A55
//!   threads at nice +10 crawl the missing tail (measured 2026-12-16:
//!   ~311 queue entries/s full duty vs ~210 half duty, 2 threads).
//!   Boost workers only claim new chunks while the hold file exists;
//!   entering early lets them finish their in-flight chunk, then park,
//!   so gameplay keeps the exact base footprint. A ready cache still
//!   spawns zero workers (fast path below) -- boost never recompiles
//!   what is already cached. `HP_PRECOMPILE_WAIT_BOOST=0` restores
//!   the base-only wait sweep. Opt-in affinity partitioning
//!   (`HP_PRECOMPILE_PIN_PARTITION=1`, default off = the shared pin
//!   above, unchanged): base workers split the little cluster into
//!   disjoint round-robin subsets and boost workers split all cores
//!   the same way, so two compilers cannot migrate onto / contend for
//!   the same core while a sibling core idles. Each subset keeps
//!   >=2 cores whenever the pool allows it (a worker whose core is
//!   taken by a higher-priority game thread still has somewhere to
//!   run); fewer cores than workers falls back to the shared pin.
//! - Ready-cache fast path: full mode first measures actual coverage of
//!   the .pdata set in the loaded cache (`contains_quiet` per entry, on
//!   the spawner thread). A complete embedded/imported cache therefore
//!   records `verified=1` + `tag=complete` and spawns zero workers even
//!   when its state file is absent, stale, or unverified -- the cache is
//!   used directly, never re-swept. When entries are genuinely missing
//!   the sweep queue is exactly those missing VAs (progress starts at
//!   the covered count, ETA covers only the missing tail), not a
//!   tail+verification re-examination of every entry. Poison protection
//!   is preserved by persisting the in-flight claimed chunk VAs in the
//!   state file (`claimed=`) before compiling them: a crash leaves them
//!   skipped next session (demand fallback remains), a clean chunk
//!   finish unclaims only its own chunk. Claimed poison skips are
//!   carried through every later checkpoint and through the verified
//!   done state -- never cleared there -- so a poison VA is never
//!   re-enqueued in a later session. A verified state is trusted only
//!   while the missing count (which already excludes claimed skips) is
//!   accounted for exactly by recorded decode/compile/too-big failures,
//!   with no allowance; a cache that shrank under a verified state
//!   (replaced/truncated) re-sweeps its missing entries instead of
//!   claiming complete with holes. Every missing-mode sweep -- fresh,
//!   unverified resume, or stale-verified re-sweep -- seeds the
//!   decode/compile/too-big counters at zero: the queue re-examines
//!   every non-claimed missing entry, so it recounts those failures
//!   itself, and carrying a previous sweep's counts forward would
//!   stack duplicates into the accounted-missing budget and mask
//!   real holes as complete in a later session.
//! - Claim-ahead checkpointing means the checkpoint can run ahead of the
//!   durable cache (claimed-but-uncompiled chunks, unpublished batches,
//!   appends not yet synced when the process dies). Trusting it blindly
//!   left permanent holes: the sweep reached 100% while functions were
//!   still missing. Full mode therefore runs a verification pass after
//!   the resumed tail -- re-examining the already-checkpointed prefix,
//!   where `contains_quiet` makes cached entries a cheap skip and only
//!   the holes actually compile -- and only then records `verified=1`.
//!   A kill during verification resumes verification itself
//!   (`verify_next`), with the same claim-ahead poison protection.
//! - Auto-gate: warm cache (loaded >= half the manifest), no/small
//!   manifest, staging off (JIT Compat), or env off = zero threads.
//! - Hard caps: 240 s active, 120 CPU-s, 24_576 published functions
//!   (env-tunable), 600 s wall window. Duty-cycle by phase from the
//!   present counter: 100% before the first present, 50% while presents
//!   crawl (<15 fps, the measured loading window), parked at >=25 fps
//!   sustained, resumed (1 thread, 50%) if fps collapses again inside
//!   the window, paused immediately in background.
//! - Kill-switches: `W64_JIT_PRECOMPILE=0` (or the launcher toggle, which
//!   also forces off in JIT Compat), `W64_JIT_PRECOMPILE_CAP` for the
//!   function cap. Cache format is unchanged.
//! - Compile backpressure (`HP_COMPILE_BACKPRESSURE=0` disables, restoring
//!   the duty cycle above exactly): the duty cycle alone keeps the full
//!   .pdata sweep at half duty through heavy gameplay (8-13 fps in the
//!   house area) and the manifest sweep at half duty whenever presents
//!   crawl, loading or not. Backpressure defers this speculative work
//!   only -- demand JIT compilation is never deferred, the game is
//!   waiting on it. Signal is the existing phase fps estimate (presents
//!   fed every ~2 s by the host, no new hot-path measurement): below
//!   20 fps sustained 4 s, after 1800 presents (loading crawl before
//!   that is exactly when precompilation pays), workers pause for at
//!   most 12 s, then one worker drips at quarter duty for 4 s so
//!   progress is guaranteed, repeating while frames stay slow. Release
//!   needs >=23 fps sustained 2 s (hysteresis band 20-23), and pause /
//!   wait-hold / pre-present states never engage. Transitions and
//!   totals are logged as `[backpressure]` plus `bp_*` fields on the
//!   `[jit-pre]` progress/end lines.

use crate::cache;
use crate::decoder::MappedPe;
use crate::{compile_one, staging_target_bytes, CompileFail, JitEngine, StagedFn};
use std::io::Write;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::{Duration, Instant};

const BATCH_MAX_BYTES: usize = 128 * 1024;
const BATCH_MAX_FUNCS: usize = 128;
const SLICE_MS: u64 = 8;
const ACTIVE_CAP: Duration = Duration::from_secs(240);
const CPU_CAP_MS: u64 = 120_000;
const WALL_WINDOW: Duration = Duration::from_secs(600);
const DEFAULT_CAP_FUNCS: u64 = 24_576;
const MIN_MANIFEST: usize = 1000;
/// Wait-mode boost ceiling: base little-core workers plus boost
/// workers never exceed this, however many cores the device has.
/// One core stays out of the compile pool for the overlay/menu.
const WAIT_BOOST_MAX_WORKERS: usize = 6;

/// Extra boost workers for an explicit wait-for-precompile launch.
/// Pure decision (unit-tested): boost exists only in full mode with
/// the wait hold armed, is capped at `WAIT_BOOST_MAX_WORKERS` total
/// and at `cores - 1` total, and never shrinks the base pool.
fn wait_boost_extra(
    base_workers: usize,
    mode_all: bool,
    wait_requested: bool,
    cores: usize,
    boost_enabled: bool,
) -> usize {
    if !mode_all || !wait_requested || !boost_enabled {
        return 0;
    }
    let target = WAIT_BOOST_MAX_WORKERS.min(cores.saturating_sub(1));
    target.saturating_sub(base_workers)
}

/// A boost worker parks only at a chunk boundary once the wait hold
/// is gone: mid-chunk it keeps compiling (half duty) so its claimed
/// chunk is never stranded unprocessed for the rest of the session.
fn boost_should_park(is_boost: bool, wait_hold: bool, chunk_idx: usize, chunk_end: usize) -> bool {
    is_boost && !wait_hold && chunk_idx >= chunk_end
}

// ---------------------------------------------------------------------------
// Phase signal from the host (presents + paused), fed by w64_jit_precompile_note
// ---------------------------------------------------------------------------

struct PhaseState {
    presents: AtomicU64,
    paused: AtomicBool,
    /// fps estimate x10 from the last two note() samples (u64::MAX = unknown).
    fps_x10: AtomicU64,
    sample: Mutex<Option<(Instant, u64)>>,
    high_since: Mutex<Option<Instant>>,
    low_since: Mutex<Option<Instant>>,
    ever_parked: AtomicBool,
}

fn phase() -> &'static PhaseState {
    static PHASE: OnceLock<PhaseState> = OnceLock::new();
    PHASE.get_or_init(|| PhaseState {
        presents: AtomicU64::new(0),
        paused: AtomicBool::new(false),
        fps_x10: AtomicU64::new(u64::MAX),
        sample: Mutex::new(None),
        high_since: Mutex::new(None),
        low_since: Mutex::new(None),
        ever_parked: AtomicBool::new(false),
    })
}

/// Drop every rate/timer derived from samples: after a pause (or a
/// present-counter reset) the pre-pause fps and high/low timers are
/// stale evidence. Without this, a long background stay kept
/// `high_since` from before the pause, so the first duty check after
/// resume saw ">=25 fps for >=10 s" and parked precompilation
/// instantly; symmetrically the frozen present counter during pause
/// manufactured a 0 fps sample that poisoned `low_since`/backpressure
/// on resume. `ever_parked` is session history, not a timer: kept.
fn phase_reset_rate(ph: &PhaseState) {
    ph.fps_x10.store(u64::MAX, Ordering::Relaxed);
    *ph.sample.lock().unwrap() = None;
    *ph.high_since.lock().unwrap() = None;
    *ph.low_since.lock().unwrap() = None;
}

pub fn note(presents: u64, paused: bool) {
    note_on(phase(), presents, paused, Instant::now());
}

fn note_on(ph: &PhaseState, presents: u64, paused: bool, now: Instant) {
    ph.presents.store(presents, Ordering::Relaxed);
    ph.paused.store(paused, Ordering::Relaxed);
    if paused {
        phase_reset_rate(ph);
        return;
    }
    let mut sample = ph.sample.lock().unwrap();
    if let Some((t0, p0)) = *sample {
        if presents < p0 {
            // Counter reset (new session/run): the interval spanning
            // the reset proves nothing about frame rate.
            drop(sample);
            phase_reset_rate(ph);
            *ph.sample.lock().unwrap() = Some((now, presents));
            return;
        }
        let dt = now.duration_since(t0).as_secs_f64();
        if dt >= 0.5 {
            let fps = ((presents - p0) as f64) / dt;
            ph.fps_x10.store((fps * 10.0) as u64, Ordering::Relaxed);
            *sample = Some((now, presents));
            let mut high = ph.high_since.lock().unwrap();
            let mut low = ph.low_since.lock().unwrap();
            if fps >= 25.0 {
                if high.is_none() {
                    *high = Some(now);
                }
                *low = None;
            } else if fps < 10.0 {
                if low.is_none() {
                    *low = Some(now);
                }
                *high = None;
            } else {
                *high = None;
                *low = None;
            }
        }
    } else {
        *sample = Some((now, presents));
    }
}

#[derive(Clone, Copy, PartialEq, Debug)]
enum Duty {
    Full,       // before first present: game is in I/O/init
    Half,       // presents crawling: loading window
    Parked,     // healthy fps sustained: do not compete with gameplay
    Paused,     // background (manifest mode)
    Background, // background (full mode: 1 thread, quarter duty)
}

fn current_duty() -> Duty {
    duty_of(phase(), Instant::now())
}

fn duty_of(ph: &PhaseState, now: Instant) -> Duty {
    if ph.paused.load(Ordering::Relaxed) {
        return Duty::Paused;
    }
    if ph.presents.load(Ordering::Relaxed) == 0 {
        return Duty::Full;
    }
    let fps_x10 = ph.fps_x10.load(Ordering::Relaxed);
    if fps_x10 == u64::MAX {
        return Duty::Half; // presents flowing, rate unknown yet
    }
    if fps_x10 >= 250 {
        let high = ph.high_since.lock().unwrap();
        if let Some(t) = *high {
            if now.duration_since(t) >= Duration::from_secs(10) {
                ph.ever_parked.store(true, Ordering::Relaxed);
                return Duty::Parked;
            }
        }
        return Duty::Half;
    }
    // Crawling or mid-band: Half either way (if we had parked and fps
    // collapsed again, the caller restricts resumption to one thread).
    Duty::Half
}

fn resumed_after_park() -> bool {
    phase().ever_parked.load(Ordering::Relaxed)
}

// ---------------------------------------------------------------------------
// Compile backpressure: defer speculative background compilation while
// frames are slow (see module doc). Pure state machine, fed by worker 0
// from the existing phase signal; other workers read the atomic mode.
// Demand compilation never consults this.
// ---------------------------------------------------------------------------

/// Presents before backpressure may engage. Below this the game is
/// still in menu/loading, where a crawling present rate is the loading
/// window precompilation exists to overlap, not heavy gameplay.
const BP_MIN_PRESENTS: u64 = 1800;
const BP_ENGAGE_FPS_X10: u64 = 200; // engage below 20.0 fps ...
const BP_RELEASE_FPS_X10: u64 = 230; // ... release at >= 23.0 fps (hysteresis)
const BP_ENGAGE_SUSTAIN_MS: u64 = 4_000;
const BP_RELEASE_SUSTAIN_MS: u64 = 2_000;
/// Deferral ceiling: a pause never lasts longer than this before a
/// drip window guarantees minimum progress, however slow frames stay.
const BP_PAUSE_MAX_MS: u64 = 12_000;
const BP_DRIP_MS: u64 = 4_000;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum BpMode {
    Off,
    Pause, // all workers parked
    Drip,  // worker 0 at quarter duty, others parked
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum BpTransition {
    None,
    Engaged,  // Off/Drip -> Pause (slow frames)
    Drip,     // Pause -> Drip (deferral ceiling reached)
    Released, // Pause/Drip -> Off (fps recovered or blocked state)
}

struct BpMachine {
    mode: BpMode,
    mode_since_ms: u64,
    low_since_ms: Option<u64>,
    high_since_ms: Option<u64>,
    last_ms: Option<u64>,
    pauses: u64,
    drips: u64,
    releases: u64,
    paused_ms: u64,
}

impl BpMachine {
    fn new() -> Self {
        BpMachine {
            mode: BpMode::Off,
            mode_since_ms: 0,
            low_since_ms: None,
            high_since_ms: None,
            last_ms: None,
            pauses: 0,
            drips: 0,
            releases: 0,
            paused_ms: 0,
        }
    }

    /// `fps_x10` is the phase estimate (None = unknown yet). `blocked`
    /// covers paused / wait-hold / pre-`BP_MIN_PRESENTS`: backpressure
    /// never engages there, and releases immediately if it was on.
    fn update(
        &mut self,
        now_ms: u64,
        fps_x10: Option<u64>,
        blocked: bool,
    ) -> (BpMode, BpTransition) {
        // Clock is per-run elapsed; a re-init starts a new run at 0.
        // Reset the timers (counters stay cumulative) instead of
        // wedging in Pause until the new clock catches up.
        if let Some(last) = self.last_ms {
            if now_ms < last {
                self.mode = BpMode::Off;
                self.mode_since_ms = now_ms;
                self.low_since_ms = None;
                self.high_since_ms = None;
            }
        }
        if self.mode == BpMode::Pause {
            if let Some(last) = self.last_ms {
                self.paused_ms += now_ms.saturating_sub(last);
            }
        }
        self.last_ms = Some(now_ms);
        if blocked {
            self.low_since_ms = None;
            self.high_since_ms = None;
            if self.mode != BpMode::Off {
                self.mode = BpMode::Off;
                self.mode_since_ms = now_ms;
                self.releases += 1;
                return (self.mode, BpTransition::Released);
            }
            return (self.mode, BpTransition::None);
        }
        // Release check first in Pause/Drip so a recovered frame rate
        // wins over the pause/drip cycle timers.
        if self.mode != BpMode::Off {
            match fps_x10 {
                Some(f) if f >= BP_RELEASE_FPS_X10 => {
                    let since = *self.high_since_ms.get_or_insert(now_ms);
                    if now_ms.saturating_sub(since) >= BP_RELEASE_SUSTAIN_MS {
                        self.mode = BpMode::Off;
                        self.mode_since_ms = now_ms;
                        self.low_since_ms = None;
                        self.high_since_ms = None;
                        self.releases += 1;
                        return (self.mode, BpTransition::Released);
                    }
                }
                _ => self.high_since_ms = None,
            }
        }
        match self.mode {
            BpMode::Off => match fps_x10 {
                Some(f) if f < BP_ENGAGE_FPS_X10 => {
                    let since = *self.low_since_ms.get_or_insert(now_ms);
                    if now_ms.saturating_sub(since) >= BP_ENGAGE_SUSTAIN_MS {
                        self.mode = BpMode::Pause;
                        self.mode_since_ms = now_ms;
                        self.low_since_ms = None;
                        self.pauses += 1;
                        return (self.mode, BpTransition::Engaged);
                    }
                }
                _ => self.low_since_ms = None,
            },
            BpMode::Pause => {
                if now_ms.saturating_sub(self.mode_since_ms) >= BP_PAUSE_MAX_MS {
                    self.mode = BpMode::Drip;
                    self.mode_since_ms = now_ms;
                    self.drips += 1;
                    return (self.mode, BpTransition::Drip);
                }
            }
            BpMode::Drip => {
                if now_ms.saturating_sub(self.mode_since_ms) >= BP_DRIP_MS {
                    self.mode = BpMode::Pause;
                    self.mode_since_ms = now_ms;
                    self.pauses += 1;
                    return (self.mode, BpTransition::Engaged);
                }
            }
        }
        (self.mode, BpTransition::None)
    }
}

fn bp_enabled() -> bool {
    static ON: OnceLock<bool> = OnceLock::new();
    *ON.get_or_init(|| {
        std::env::var("HP_COMPILE_BACKPRESSURE")
            .map(|v| v.trim() != "0")
            .unwrap_or(true)
    })
}

struct BpShared {
    machine: Mutex<BpMachine>,
    mode: AtomicU64, // 0=Off 1=Pause 2=Drip, for workers other than 0
    deferred_slices: AtomicU64,
}

fn bp_shared() -> &'static BpShared {
    static BP: OnceLock<BpShared> = OnceLock::new();
    BP.get_or_init(|| BpShared {
        machine: Mutex::new(BpMachine::new()),
        mode: AtomicU64::new(0),
        deferred_slices: AtomicU64::new(0),
    })
}

fn bp_mode() -> BpMode {
    match bp_shared().mode.load(Ordering::Relaxed) {
        1 => BpMode::Pause,
        2 => BpMode::Drip,
        _ => BpMode::Off,
    }
}

/// Worker 0 only, once per outer loop iteration (8-250 ms cadence, off
/// the frame path): advance the state machine from the phase signal
/// and publish the mode. Transition logs are rate-limited by
/// construction (sustain + cycle timers keep them >=2 s apart).
fn bp_poll(run: &Run, wait_hold: bool) -> BpMode {
    if !bp_enabled() {
        return BpMode::Off;
    }
    let ph = phase();
    let presents = ph.presents.load(Ordering::Relaxed);
    let fps_raw = ph.fps_x10.load(Ordering::Relaxed);
    let fps_x10 = if fps_raw == u64::MAX { None } else { Some(fps_raw) };
    let blocked = ph.paused.load(Ordering::Relaxed) || wait_hold || presents < BP_MIN_PRESENTS;
    let now_ms = run.start.elapsed().as_millis() as u64;
    let shared = bp_shared();
    let (mode, transition, pauses, drips, releases, paused_ms) = {
        let mut m = shared.machine.lock().unwrap();
        let (mode, transition) = m.update(now_ms, fps_x10, blocked);
        (mode, transition, m.pauses, m.drips, m.releases, m.paused_ms)
    };
    shared.mode.store(
        match mode {
            BpMode::Off => 0,
            BpMode::Pause => 1,
            BpMode::Drip => 2,
        },
        Ordering::Relaxed,
    );
    if transition != BpTransition::None {
        let fps_txt = match fps_x10 {
            Some(f) => format!("{:.1}", f as f64 / 10.0),
            None => "n/a".to_string(),
        };
        eprintln!(
            "[backpressure] state={} reason={} fps={} presents={} pauses={} drips={} releases={} paused_total_ms={} deferred_slices={}",
            match mode {
                BpMode::Off => "off",
                BpMode::Pause => "pause",
                BpMode::Drip => "drip",
            },
            match transition {
                BpTransition::Engaged => "slow_frame",
                BpTransition::Drip => "deferral_ceiling",
                BpTransition::Released => {
                    if blocked { "blocked_state" } else { "fps_recovered" }
                }
                BpTransition::None => "-",
            },
            fps_txt,
            presents,
            pauses,
            drips,
            releases,
            paused_ms,
            shared.deferred_slices.load(Ordering::Relaxed),
        );
    }
    mode
}

/// (pauses, drips, releases, paused_ms, deferred_slices) for the
/// `[jit-pre]` progress/end lines.
fn bp_stats() -> (u64, u64, u64, u64, u64) {
    if !bp_enabled() {
        return (0, 0, 0, 0, 0);
    }
    let shared = bp_shared();
    let m = shared.machine.lock().unwrap();
    (
        m.pauses,
        m.drips,
        m.releases,
        m.paused_ms,
        shared.deferred_slices.load(Ordering::Relaxed),
    )
}

// ---------------------------------------------------------------------------
// Full-mode sweep queue + persisted state
// ---------------------------------------------------------------------------

/// Virtual claim queue for one session. Full mode examines every entry
/// exactly once: first the not-yet-checkpointed tail `[next, entries)`,
/// then a verification pass over the checkpointed prefix `[0, next)`
/// (cheap `skip_cached` for entries really in the cache, compiling only
/// holes left by claimed-but-unpublished chunks or unsynced appends).
/// If a previous session already finished the tail but died during
/// verification, the queue is just the remaining verification range
/// `[verify_next, entries)`. Manifest mode is a single plain segment.
#[derive(Clone, Copy)]
struct SweepQueue {
    /// (start, end, is_verify) segments in claim order; second may be empty.
    segments: [(usize, usize, bool); 2],
    total: usize,
}

impl SweepQueue {
    fn plain(entries: usize) -> Self {
        SweepQueue { segments: [(0, entries, false), (0, 0, false)], total: entries }
    }
    /// Legacy tail+verification queue shape, retained so checkpoint
    /// state transitions from older builds stay covered by tests; the
    /// spawn gate now queues missing entries only (see module doc).
    #[allow(dead_code)]
    fn full(entries: usize, next: usize, verify_next: usize) -> Self {
        let next = next.min(entries);
        if next >= entries {
            let v = verify_next.min(entries);
            SweepQueue { segments: [(v, entries, true), (0, 0, true)], total: entries - v }
        } else {
            SweepQueue {
                segments: [(next, entries, false), (0, next, true)],
                total: entries,
            }
        }
    }
    fn first_len(&self) -> usize {
        self.segments[0].1 - self.segments[0].0
    }
    fn verify_only(&self) -> bool {
        self.segments[0].2
    }
    /// Map a virtual claim position to a `vas` index.
    fn map(&self, virtual_idx: usize) -> usize {
        let (s0, e0, _) = self.segments[0];
        if virtual_idx < e0 - s0 {
            s0 + virtual_idx
        } else {
            self.segments[1].0 + (virtual_idx - (e0 - s0))
        }
    }
    /// Persisted (next, verify_next) for a claimed virtual end position.
    /// Claim-ahead: this is written BEFORE compiling the claimed chunk.
    fn checkpoint_state(&self, virtual_end: usize, entries: usize) -> (usize, usize) {
        let (s0, e0, verify0) = self.segments[0];
        let first = e0 - s0;
        if virtual_end <= first {
            if verify0 {
                (entries, (s0 + virtual_end).min(entries))
            } else {
                ((s0 + virtual_end).min(entries), 0)
            }
        } else {
            // Second segment is verification of the prefix [0, next).
            (entries, (virtual_end - first).min(entries))
        }
    }
}

/// Persisted full-mode state (`precompile_all-<sha16>.state`).
/// `published` / `skip_cached` are cumulative across sessions so
/// progress totals stay meaningful after a resume; the decode /
/// compile / too-big failure counters describe only the sweep that
/// wrote them and are zeroed in every missing-mode sweep seed (the
/// missing queue recounts non-claimed failures; see module doc).
/// Old state files without the newer keys
/// parse with verify_next=0 / verified=false / claimed empty, which
/// simply schedules a missing-entries sweep against actual cache
/// coverage -- exactly what a pre-verification cache needs. `claimed`
/// holds the in-flight chunk VAs persisted before compiling them
/// (poison protection for the missing-only queue; see module doc).
#[derive(Clone, Default)]
struct SweepState {
    entries: usize,
    next: usize,
    verify_next: usize,
    verified: bool,
    published: u64,
    skip_cached: u64,
    decode_err: u64,
    compile_err: u64,
    too_big: u64,
    claimed: Vec<u64>,
}

impl SweepState {
    fn parse(txt: &str) -> Self {
        let mut st = SweepState::default();
        for line in txt.lines() {
            let Some((k, v)) = line.split_once('=') else { continue };
            let v = v.trim();
            match k.trim() {
                "entries" => st.entries = v.parse().unwrap_or(0),
                "next" => st.next = v.parse().unwrap_or(0),
                "verify_next" => st.verify_next = v.parse().unwrap_or(0),
                "verified" => st.verified = v == "1",
                "published" => st.published = v.parse().unwrap_or(0),
                "skip_cached" => st.skip_cached = v.parse().unwrap_or(0),
                "decode_err" => st.decode_err = v.parse().unwrap_or(0),
                "compile_err" => st.compile_err = v.parse().unwrap_or(0),
                "too_big" => st.too_big = v.parse().unwrap_or(0),
                "claimed" => {
                    st.claimed = v
                        .split(',')
                        .filter_map(|h| u64::from_str_radix(h.trim(), 16).ok())
                        .collect();
                }
                _ => {}
            }
        }
        st
    }
    fn body(&self) -> String {
        let claimed: Vec<String> = self.claimed.iter().map(|va| format!("{va:x}")).collect();
        format!(
            "entries={}\nnext={}\nverify_next={}\nverified={}\npublished={}\nskip_cached={}\ndecode_err={}\ncompile_err={}\ntoo_big={}\nclaimed={}\n",
            self.entries,
            self.next,
            self.verify_next,
            self.verified as u8,
            self.published,
            self.skip_cached,
            self.decode_err,
            self.compile_err,
            self.too_big,
            claimed.join(","),
        )
    }
}

/// Split the full .pdata set into (covered_count, missing_vas) against
/// actual loaded-cache presence, excluding claimed poison-skip VAs from
/// the missing queue. Covered includes claimed skips: they are accounted
/// for (demand fallback), so progress starts past them.
fn partition_missing(
    vas: &[u64],
    claimed: &[u64],
    is_present: impl Fn(u64) -> bool,
) -> (usize, Vec<u64>) {
    let claimed_set: std::collections::HashSet<u64> = claimed.iter().copied().collect();
    let mut missing = Vec::new();
    for &va in vas {
        if !claimed_set.contains(&va) && !is_present(va) {
            missing.push(va);
        }
    }
    (vas.len() - missing.len(), missing)
}

/// Missing entries a verified state can account for: the recorded
/// decode/compile/too-big failures of the sweep that verified. Claimed
/// poison skips are NOT counted here -- `partition_missing` already
/// excludes them from the missing set, so counting them again would be
/// slack that lets real holes pass as complete. No allowance on top.
fn accounted_missing(state: &SweepState) -> u64 {
    state.decode_err + state.compile_err + state.too_big
}

/// Pure spawn-gate decision for full mode, extracted so the poison /
/// stale-verified transitions are unit-testable across sessions.
enum CompleteDecision {
    /// Cache is complete as loaded; spawn zero workers. `Some(done)`
    /// is the state to persist (claimed poison skips preserved);
    /// `None` means the on-disk state already is that done state and
    /// must not be rewritten just because claimed is non-empty.
    Complete(Option<SweepState>),
    /// Sweep the missing entries, seeding claimed (and the cumulative
    /// published/skip totals) from this state. The decode / compile /
    /// too-big counters always start zeroed -- fresh sweep, unverified
    /// resume, and stale-verified re-sweep alike: the missing queue
    /// contains every non-claimed failure from earlier sweeps, so this
    /// sweep recounts them, and seeding the old counts would stack
    /// duplicates into the accounted-missing budget and mask holes
    /// next session. Claimed poison skips are preserved either way.
    Sweep(SweepState),
}

fn decide_complete(state: &SweepState, entries: usize, missing_len: usize) -> CompleteDecision {
    let complete = missing_len == 0
        || (state.verified && (missing_len as u64) <= accounted_missing(state));
    if complete {
        if state.verified && state.next >= entries && state.verify_next >= entries {
            // Already the done state. In particular a non-empty claimed
            // set is not a reason to rewrite (and never to clear it):
            // those VAs stay skipped forever.
            CompleteDecision::Complete(None)
        } else {
            CompleteDecision::Complete(Some(SweepState {
                entries,
                next: entries,
                verify_next: entries,
                verified: true,
                ..state.clone()
            }))
        }
    } else {
        // Zero the failure counters in EVERY missing-mode sweep seed,
        // not just stale-verified: an unverified resume re-queues its
        // non-claimed decode/compile/too-big failures (they are still
        // missing), so this sweep recounts them; keeping the recorded
        // counts would double-count them into accounted_missing slack.
        let mut sweep = state.clone();
        sweep.decode_err = 0;
        sweep.compile_err = 0;
        sweep.too_big = 0;
        CompleteDecision::Sweep(sweep)
    }
}

// ---------------------------------------------------------------------------
// Shared run state / counters
// ---------------------------------------------------------------------------

struct Run {
    vas: Vec<u64>,
    next: AtomicUsize,
    published: AtomicU64,
    published_bytes: AtomicU64,
    dup_dropped: AtomicU64,
    skip_cached: AtomicU64,
    decode_err: AtomicU64,
    compile_err: AtomicU64,
    too_big: AtomicU64,
    cpu_ms: AtomicU64,
    publish_max_us: AtomicU64,
    workers_left: AtomicUsize,
    stop_reason: Mutex<Option<&'static str>>,
    start: Instant,
    cap_funcs: u64,
    manifest_name: String,
    /// Full .pdata entry count (progress denominator). In missing-only
    /// full mode `vas` holds only the missing subset.
    entries: usize,
    mode_all: bool,
    missing_mode: bool,
    /// Workers `[0, base_workers)` are the permanent little-core
    /// pool; `[base_workers, base_workers + boost_workers)` are
    /// wait-mode boost workers that park once the hold is released.
    base_workers: usize,
    boost_workers: usize,
    /// Claimed VAs (missing mode poison protection), snapshotted into
    /// the state file at every checkpoint: seeded with the previous
    /// sessions' poison skips (never re-enqueued, never dropped) plus
    /// this run's in-flight chunks, which a clean chunk finish
    /// unclaims again.
    inflight: Mutex<Vec<u64>>,
    resume_next: usize,
    processed: AtomicUsize,
    cache_failed: AtomicU64,
    state_path: Option<PathBuf>,
    cancel_path: Option<PathBuf>,
    wait_hold_path: Option<PathBuf>,
    wait_hold_cached: AtomicBool,
    wait_hold_checked_ms: AtomicU64,
    progress_path: Option<PathBuf>,
    checkpoint_lock: Mutex<()>,
    checkpointed: AtomicUsize,
    queue: SweepQueue,
    last_checkpoint_sync: Mutex<Option<Instant>>,
    last_progress_write: Mutex<Option<Instant>>,
}

impl Run {
    fn request_stop(&self, reason: &'static str) {
        let mut slot = self.stop_reason.lock().unwrap();
        if slot.is_none() {
            *slot = Some(reason);
        }
    }
    fn stop_requested(&self) -> bool {
        self.stop_reason.lock().unwrap().is_some()
    }
    fn claim_vas(&self, vas: &[u64]) {
        if !self.missing_mode { return; }
        let mut slot = self.inflight.lock().unwrap();
        for &va in vas {
            if !slot.contains(&va) { slot.push(va); }
        }
    }
    fn unclaim_vas(&self, vas: &[u64]) {
        if !self.missing_mode || vas.is_empty() { return; }
        let mut slot = self.inflight.lock().unwrap();
        slot.retain(|va| !vas.contains(va));
    }
    /// Persist the claim-ahead checkpoint for a virtual queue position.
    /// The rename is what a later process reads, and process death (the
    /// panic=abort poison case) preserves the page cache, so fsync on
    /// every 64-entry claim only bought power-loss durability at FUSE
    /// prices. Sync at most every 10 s, and when forced (pause/finish).
    fn checkpoint(&self, claimed_virtual: usize) -> bool {
        self.checkpoint_inner(claimed_virtual, false, false)
    }
    fn checkpoint_forced(&self, claimed_virtual: usize, verified: bool) -> bool {
        self.checkpoint_inner(claimed_virtual, true, verified)
    }
    fn checkpoint_inner(&self, claimed_virtual: usize, force_sync: bool, verified: bool) -> bool {
        let Some(path) = &self.state_path else { return true };
        let _guard = self.checkpoint_lock.lock().unwrap();
        let claimed_virtual = claimed_virtual
            .max(self.checkpointed.load(Ordering::Relaxed))
            .min(self.queue.total);
        self.checkpointed.store(claimed_virtual, Ordering::Relaxed);
        let (next, verify_next, claimed) = if verified && self.missing_mode {
            // Done state keeps the claimed poison skips: clearing them
            // here would re-enqueue a crashing VA next session.
            (self.entries, self.entries, self.inflight.lock().unwrap().clone())
        } else if verified {
            (self.entries, self.entries, Vec::new())
        } else if self.missing_mode {
            // Coverage is re-measured next session; only the in-flight
            // claimed chunks must survive a crash (poison protection).
            (0, 0, self.inflight.lock().unwrap().clone())
        } else {
            let (n, v) = self.queue.checkpoint_state(claimed_virtual, self.entries);
            (n, v, Vec::new())
        };
        let body = SweepState {
            entries: self.entries,
            next,
            verify_next,
            verified,
            published: self.published.load(Ordering::Relaxed),
            skip_cached: self.skip_cached.load(Ordering::Relaxed),
            decode_err: self.decode_err.load(Ordering::Relaxed),
            compile_err: self.compile_err.load(Ordering::Relaxed),
            too_big: self.too_big.load(Ordering::Relaxed),
            claimed,
        }
        .body();
        let sync = force_sync || {
            let mut last = self.last_checkpoint_sync.lock().unwrap();
            match *last {
                Some(t) if t.elapsed() < Duration::from_secs(10) => false,
                _ => {
                    *last = Some(Instant::now());
                    true
                }
            }
        };
        let tmp = path.with_extension("state.tmp");
        let ok = (|| -> std::io::Result<()> {
            let mut f = std::fs::File::create(&tmp)?;
            f.write_all(body.as_bytes())?;
            if sync {
                f.sync_all()?;
            }
            drop(f);
            std::fs::rename(&tmp, path)?;
            Ok(())
        })()
        .is_ok();
        if !ok {
            let _ = std::fs::remove_file(&tmp);
        } else {
            // Keep the Launcher-visible progress file at most ~2 s stale
            // instead of up to 15 s / 4096 publishes behind the state.
            let stale = {
                let mut last = self.last_progress_write.lock().unwrap();
                match *last {
                    Some(t) if t.elapsed() < Duration::from_secs(2) => false,
                    _ => {
                        *last = Some(Instant::now());
                        true
                    }
                }
            };
            if stale {
                self.write_progress_file("progress");
            }
        }
        ok
    }
    /// (display_processed, phase) for progress reporting. During the
    /// resumed tail this is the familiar cumulative index; during
    /// verification it stays at entries/100% with phase=verify, because
    /// the remaining work is re-examining the prefix, not new entries.
    fn display_progress(&self) -> (usize, &'static str) {
        let done = self.processed.load(Ordering::Relaxed).min(self.queue.total);
        if !self.mode_all {
            return (done.min(self.entries), "manifest");
        }
        if self.missing_mode {
            // resume_next is the covered count at spawn; the queue is
            // exactly the missing tail.
            return ((self.resume_next + done).min(self.entries), "sweep");
        }
        if self.queue.verify_only() || done > self.queue.first_len() {
            (self.entries, "verify")
        } else {
            ((self.resume_next + done).min(self.entries), "sweep")
        }
    }
    fn write_progress_file(&self, tag: &str) {
        let Some(path) = &self.progress_path else { return };
        let (processed, phase) = self.display_progress();
        let pct = if self.entries > 0 {
            processed as f64 * 100.0 / self.entries as f64
        } else { 100.0 };
        let done = self.processed.load(Ordering::Relaxed).min(self.queue.total);
        let elapsed = self.start.elapsed().as_secs_f64();
        // ETA covers only the compile-heavy tail; verification entries
        // are mostly cheap cache hits and would inflate it several-fold.
        let remaining_tail = if self.missing_mode {
            self.queue.total.saturating_sub(done)
        } else if self.mode_all && !self.queue.verify_only() {
            self.queue.first_len().saturating_sub(done)
        } else if self.mode_all {
            0
        } else {
            self.entries.saturating_sub(done)
        };
        let eta_s = if done >= 128 && elapsed > 1.0 && remaining_tail > 0 {
            let rate = done as f64 / elapsed;
            (remaining_tail as f64 / rate) as u64
        } else { 0 };
        let _ = std::fs::write(path, format!(
            "mode={} processed={} entries={} percent={:.1} published={} skip_cached={} decode_err={} compile_err={} cache_failed={} eta_s={} phase={} tag={}\n",
            if self.mode_all { "all_pdata" } else { "manifest" },
            processed, self.entries, pct,
            self.published.load(Ordering::Relaxed),
            self.skip_cached.load(Ordering::Relaxed),
            self.decode_err.load(Ordering::Relaxed),
            self.compile_err.load(Ordering::Relaxed),
            self.cache_failed.load(Ordering::Relaxed),
            eta_s, phase, tag,
        ));
    }
    fn cancelled(&self) -> bool {
        self.cancel_path.as_ref().map(|p| p.exists()).unwrap_or(false)
    }
    /// Entry is being held behind the loading overlay at the user's
    /// request: full duty is right, the game is only presenting its
    /// menu behind the overlay and the user is explicitly waiting.
    fn wait_hold_active(&self) -> bool {
        if !self.mode_all || self.wait_hold_path.is_none() {
            return false;
        }
        // Workers ask every ~8 ms slice; the hold file lives on FUSE
        // storage, so re-stat at most twice a second (release latency
        // of half a second is invisible next to a multi-minute sweep).
        let now_ms = self.start.elapsed().as_millis() as u64;
        let checked = self.wait_hold_checked_ms.load(Ordering::Relaxed);
        if now_ms.saturating_sub(checked) >= 500
            && self
                .wait_hold_checked_ms
                .compare_exchange(checked, now_ms, Ordering::Relaxed, Ordering::Relaxed)
                .is_ok()
        {
            let active = self
                .wait_hold_path
                .as_ref()
                .map(|p| p.exists())
                .unwrap_or(false);
            self.wait_hold_cached.store(active, Ordering::Relaxed);
            return active;
        }
        self.wait_hold_cached.load(Ordering::Relaxed)
    }
    fn progress(&self, eng: &JitEngine, tag: &str) {
        let (processed, sweep_phase) = self.display_progress();
        let pct = if self.entries > 0 {
            processed as f64 * 100.0 / self.entries as f64
        } else { 100.0 };
        self.write_progress_file(tag);
        {
            let mut last = self.last_progress_write.lock().unwrap();
            *last = Some(Instant::now());
        }
        let (bp_pauses, bp_drips, bp_releases, bp_paused_ms, bp_deferred) = bp_stats();
        eprintln!(
            "[jit-pre] {tag} mode={} processed={}/{} ({:.1}%) sweep_phase={} queue_done={}/{} t={}s published={} dup_dropped={} skip_cached={} decode_err={} compile_err={} cache_failed={} bytes={} cpu_ms={} publish_max_ms={:.2} demand_compiled={} demand_lock_wait_max_ms={:.2} demand_lock_wait_over5ms={} presents={} phase={} bp_pauses={} bp_drips={} bp_releases={} bp_paused_ms={} bp_deferred={}",
            if self.mode_all { "all_pdata" } else { "manifest" },
            processed, self.entries, pct, sweep_phase,
            self.processed.load(Ordering::Relaxed).min(self.queue.total), self.queue.total,
            self.start.elapsed().as_secs(),
            self.published.load(Ordering::Relaxed),
            self.dup_dropped.load(Ordering::Relaxed),
            self.skip_cached.load(Ordering::Relaxed),
            self.decode_err.load(Ordering::Relaxed),
            self.compile_err.load(Ordering::Relaxed),
            self.cache_failed.load(Ordering::Relaxed),
            self.published_bytes.load(Ordering::Relaxed),
            self.cpu_ms.load(Ordering::Relaxed),
            self.publish_max_us.load(Ordering::Relaxed) as f64 / 1000.0,
            eng.compiled_count.load(Ordering::Relaxed),
            eng.demand_lock_wait_max_us.load(Ordering::Relaxed) as f64 / 1000.0,
            eng.demand_lock_wait_over5ms.load(Ordering::Relaxed),
            phase().presents.load(Ordering::Relaxed),
            if self.wait_hold_active() {
                "wait_hold"
            } else {
                match current_duty() {
                    Duty::Full => "pre_present",
                    Duty::Half => "loading",
                    Duty::Parked => "parked",
                    Duty::Paused | Duty::Background => "background",
                }
            },
            bp_pauses, bp_drips, bp_releases, bp_paused_ms, bp_deferred,
        );
    }
}

// ---------------------------------------------------------------------------
// Thread placement: little cores + nice +10 (best effort, logged once)
// ---------------------------------------------------------------------------

#[cfg(any(target_os = "linux", target_os = "android"))]
fn read_cpu_caps() -> Vec<(usize, u64)> {
    // cpu_capacity is static per boot; the spawner, online_cores()
    // and every worker (base + boost, up to 8 threads) each used to
    // rescan up to 64 sysfs files. Scan once, clone the small vec.
    static CAPS: OnceLock<Vec<(usize, u64)>> = OnceLock::new();
    CAPS.get_or_init(|| {
        let mut caps: Vec<(usize, u64)> = Vec::new();
        for cpu in 0..64usize {
            let path = format!("/sys/devices/system/cpu/cpu{cpu}/cpu_capacity");
            if let Ok(txt) = std::fs::read_to_string(&path) {
                if let Ok(v) = txt.trim().parse::<u64>() {
                    caps.push((cpu, v));
                }
            }
        }
        caps
    })
    .clone()
}

/// Opt-in affinity partitioning (see module doc). Pure env parse so
/// the default is unit-testable: only an explicit `=1` enables it.
fn pin_partition_enabled_from(raw: Option<&str>) -> bool {
    matches!(raw, Some(v) if v.trim() == "1")
}

fn pin_partition_enabled() -> bool {
    pin_partition_enabled_from(std::env::var("HP_PRECOMPILE_PIN_PARTITION").ok().as_deref())
}

/// Disjoint round-robin subset of `cores` for worker `idx` of
/// `workers`. Falls back to the full shared set when partitioning
/// cannot help: a single worker, an out-of-range index, or fewer
/// cores than workers (some worker would get an empty mask, which
/// sched_setaffinity rejects). Pure decision, unit-tested.
fn partition_cores(cores: &[usize], workers: usize, idx: usize) -> Vec<usize> {
    if workers <= 1 || idx >= workers || cores.len() < workers {
        return cores.to_vec();
    }
    cores
        .iter()
        .enumerate()
        .filter(|(i, _)| i % workers == idx)
        .map(|(_, &c)| c)
        .collect()
}

/// Online core count for the wait-boost sizing: cpu_capacity entries
/// when the kernel exposes them (same source as the affinity pin),
/// else the std parallelism estimate.
fn online_cores() -> usize {
    #[cfg(any(target_os = "linux", target_os = "android"))]
    {
        let caps = read_cpu_caps();
        if !caps.is_empty() {
            return caps.len();
        }
    }
    std::thread::available_parallelism()
        .map(|n| n.get())
        .unwrap_or(1)
}

#[cfg(any(target_os = "linux", target_os = "android"))]
fn set_affinity(cpus: &[usize]) -> bool {
    unsafe {
        let mut set: libc::cpu_set_t = core::mem::zeroed();
        libc::CPU_ZERO(&mut set);
        for &c in cpus {
            libc::CPU_SET(c, &mut set);
        }
        libc::sched_setaffinity(0, core::mem::size_of::<libc::cpu_set_t>(), &set) == 0
    }
}

#[cfg(any(target_os = "linux", target_os = "android"))]
fn set_nice(nice: i32) -> bool {
    // nice is per-thread on Linux: setpriority needs our tid, not pid.
    let tid = unsafe { libc::syscall(libc::SYS_gettid) } as libc::id_t;
    unsafe { libc::setpriority(libc::PRIO_PROCESS, tid, nice) == 0 }
}

fn pin_little_and_nice() -> String {
    pin_little_partition(None)
}

/// `partition` = Some((workers, idx)) under
/// HP_PRECOMPILE_PIN_PARTITION=1: this base worker pins to its
/// disjoint subset of the little cluster instead of the whole
/// cluster. None (the default) is the exact previous shared pin.
fn pin_little_partition(partition: Option<(usize, usize)>) -> String {
    #[cfg(any(target_os = "linux", target_os = "android"))]
    {
        let caps = read_cpu_caps();
        let mut affinity = "none".to_string();
        if !caps.is_empty() {
            let min = caps.iter().map(|&(_, v)| v).min().unwrap();
            let max = caps.iter().map(|&(_, v)| v).max().unwrap();
            if min < max {
                let little: Vec<usize> =
                    caps.iter().filter(|&&(_, v)| v == min).map(|&(c, _)| c).collect();
                // HP_TOPO=1 (hp_sched.h item 2): JIT-bg base workers
                // take the worker mask (little minus the first two
                // audio/IO cores, {2..5} on the G99). Boost workers
                // (pin_all_and_nice, loading wait) are unchanged.
                let little: Vec<usize> =
                    if std::env::var("HP_TOPO").map(|v| v.trim() == "1").unwrap_or(false)
                        && little.len() > 2
                    {
                        little[2..].to_vec()
                    } else {
                        little
                    };
                let (set, label) = match partition {
                    Some((workers, idx)) => {
                        let sub = partition_cores(&little, workers, idx);
                        let label = if sub.len() < little.len() {
                            "little-part"
                        } else {
                            "little"
                        };
                        (sub, label)
                    }
                    None => (little, "little"),
                };
                if set_affinity(&set) {
                    affinity = format!("{label}({set:?})");
                } else {
                    affinity = "pin_failed".to_string();
                }
            } else {
                affinity = "none(same_capacity)".to_string();
            }
        }
        format!(
            "affinity={affinity} nice={}",
            if set_nice(10) { "10" } else { "failed" }
        )
    }
    #[cfg(not(any(target_os = "linux", target_os = "android")))]
    {
        let _ = partition;
        "affinity=none nice=none".to_string()
    }
}

/// Wait-boost placement: every core (the user is waiting behind the
/// overlay; big cores must not idle) at nice +5, so the overlay UI
/// and the menu behind it still preempt compilation. Boost workers
/// park as soon as the hold is released, so this placement never
/// competes with actual gameplay.
fn pin_all_and_nice(partition: Option<(usize, usize)>) -> String {
    #[cfg(any(target_os = "linux", target_os = "android"))]
    {
        let caps = read_cpu_caps();
        let affinity = if caps.is_empty() {
            "none".to_string()
        } else {
            let all: Vec<usize> = caps.iter().map(|&(c, _)| c).collect();
            let (set, label) = match partition {
                Some((workers, idx)) => {
                    let sub = partition_cores(&all, workers, idx);
                    let label = if sub.len() < all.len() { "all-part" } else { "all" };
                    (sub, label)
                }
                None => (all, "all"),
            };
            if set_affinity(&set) {
                format!("{label}({set:?})")
            } else {
                "pin_failed".to_string()
            }
        };
        format!(
            "affinity={affinity} nice={}",
            if set_nice(5) { "5" } else { "failed" }
        )
    }
    #[cfg(not(any(target_os = "linux", target_os = "android")))]
    {
        let _ = partition;
        "affinity=none nice=none".to_string()
    }
}

// ---------------------------------------------------------------------------
// Worker
// ---------------------------------------------------------------------------

fn worker(
    eng: &'static JitEngine,
    pe: Arc<MappedPe>,
    run: Arc<Run>,
    thread_idx: usize,
    gen: u64,
) {
    let is_boost = thread_idx >= run.base_workers;
    let partition = if pin_partition_enabled() {
        Some(if is_boost {
            (run.boost_workers, thread_idx - run.base_workers)
        } else {
            (run.base_workers, thread_idx)
        })
    } else {
        None
    };
    let placement = if is_boost {
        pin_all_and_nice(partition)
    } else {
        pin_little_partition(partition)
    };
    if thread_idx == 0 {
        eprintln!(
            "[jit-pre] start mode={} source={} entries={} resume_next={} queue_total={} verify_only={} threads={} cap={} {} duty={} backpressure={} base_workers={} boost_workers={}",
            if run.mode_all { "all_pdata" } else { "manifest" },
            run.manifest_name,
            run.entries,
            run.resume_next,
            run.queue.total,
            run.queue.verify_only(),
            run.workers_left.load(Ordering::Relaxed),
            run.cap_funcs,
            placement,
            if run.mode_all { "little_half_gameplay_quarter_background" } else { "phase" },
            if bp_enabled() { "on(HP_COMPILE_BACKPRESSURE)" } else { "off" },
            run.base_workers,
            run.boost_workers,
        );
    } else if is_boost {
        eprintln!("[jit-pre] boost worker {thread_idx} {placement} (parks when wait hold releases)");
    }
    let mut batch: Vec<StagedFn> = Vec::new();
    let mut batch_bytes = 0usize;
    let mut active = Duration::ZERO;
    let mut last_progress = Instant::now();
    let mut last_progress_published = 0u64;
    let mut last_progress_done = 0usize;
    let mut was_background = false;
    let mut chunk_idx = 0usize;
    let mut chunk_end = 0usize;
    let mut claimed_chunk: Vec<u64> = Vec::new();
    // Backpressure park unclaims the in-flight chunk (see below).
    let mut bp_unclaimed = false;
    let mut exhausted = false;

    let flush = |batch: &mut Vec<StagedFn>, batch_bytes: &mut usize| -> bool {
        if batch.is_empty() {
            return true;
        }
        let taken = core::mem::take(batch);
        *batch_bytes = 0;
        match eng.publish_precompiled(taken) {
            Ok((published, dup, bytes, hold_us, cache_failed)) => {
                run.published.fetch_add(published as u64, Ordering::Relaxed);
                run.dup_dropped.fetch_add(dup as u64, Ordering::Relaxed);
                run.published_bytes.fetch_add(bytes, Ordering::Relaxed);
                run.publish_max_us.fetch_max(hold_us, Ordering::Relaxed);
                if cache_failed > 0 {
                    run.cache_failed.fetch_add(cache_failed as u64, Ordering::Relaxed);
                    eprintln!("[jit-pre] cache append failed count={cache_failed}; stopping (cache full or writer disabled)");
                    run.request_stop("cache_full_or_write_failed");
                    return false;
                }
                true
            }
            Err(e) => {
                eprintln!("[jit-pre] publish failed err={e}; stopping precompile");
                run.request_stop("arena_failed");
                false
            }
        }
    };

    'outer: loop {
        if eng.pre_gen.load(Ordering::Relaxed) != gen {
            run.request_stop("reinit");
            break;
        }
        if run.stop_requested() {
            break;
        }
        if run.cancelled() {
            run.request_stop("cancelled");
            break;
        }
        if exhausted {
            break;
        }
        if !run.mode_all && run.start.elapsed() > WALL_WINDOW {
            run.request_stop("window_expired");
            break;
        }
        if !run.mode_all && active > ACTIVE_CAP {
            run.request_stop("active_cap");
            break;
        }
        if !run.mode_all && run.cpu_ms.load(Ordering::Relaxed) > CPU_CAP_MS {
            run.request_stop("cpu_cap");
            break;
        }
        // The function cap is a manifest-mode bound only. In full mode
        // `published` is cumulative across sessions and must never stop
        // the verification pass from compiling holes.
        if !run.mode_all && run.published.load(Ordering::Relaxed) >= run.cap_funcs {
            run.request_stop("func_cap");
            break;
        }
        let wait_hold = run.wait_hold_active();
        let duty = if run.mode_all {
            if phase().paused.load(Ordering::Relaxed) {
                // Opted-in sweep keeps cooking in background on one
                // little thread at quarter duty instead of parking
                // forever; if Android kills the process anyway, the
                // checkpoint + verification pass make it resumable.
                Duty::Background
            } else if phase().presents.load(Ordering::Relaxed) == 0 || wait_hold {
                Duty::Full
            } else {
                Duty::Half
            }
        } else {
            current_duty()
        };
        // Compile backpressure (speculative work only): worker 0
        // advances the state machine, the rest read the published mode.
        let bp = if thread_idx == 0 {
            bp_poll(&run, wait_hold)
        } else {
            bp_mode()
        };
        if bp == BpMode::Pause || (bp == BpMode::Drip && thread_idx > 0) {
            if !flush(&mut batch, &mut batch_bytes) {
                break;
            }
            // A pause can last 12 s; do not sit on a claimed chunk for
            // that long. If the process dies while parked, the claimed
            // set would skip this chunk's uncompiled remainder next
            // session. Unclaim + checkpoint now, re-claim on resume
            // (the claim-ahead checkpoint is rewritten before any
            // further compiling, so poison protection is unchanged).
            if run.missing_mode && !claimed_chunk.is_empty() && !bp_unclaimed {
                run.unclaim_vas(&claimed_chunk);
                let _ = run.checkpoint(run.next.load(Ordering::Relaxed).min(run.queue.total));
                bp_unclaimed = true;
            }
            bp_shared()
                .deferred_slices
                .fetch_add(1, Ordering::Relaxed);
            std::thread::sleep(Duration::from_millis(250));
            continue;
        }
        // Wait-boost park: the hold is gone (user entered early or
        // the wait timed out) and this worker is at a chunk boundary,
        // so it claims nothing new and gameplay keeps the base
        // footprint. Mid-chunk boost workers fall through and finish
        // their claimed chunk at half duty first. If every chunk is
        // already claimed, exit instead of parking forever: the base
        // workers finish the claimed tail and the last one out writes
        // tag=complete (or this worker does, if it is last).
        if boost_should_park(is_boost, wait_hold, chunk_idx, chunk_end) {
            if run.next.load(Ordering::Relaxed) >= run.queue.total {
                break;
            }
            if !flush(&mut batch, &mut batch_bytes) {
                break;
            }
            if !claimed_chunk.is_empty() {
                // Finished chunk: persist the smaller claimed set so
                // a process death while parked cannot skip it.
                run.unclaim_vas(&claimed_chunk);
                claimed_chunk.clear();
                if run.missing_mode {
                    let _ = run.checkpoint(
                        run.next.load(Ordering::Relaxed).min(run.queue.total),
                    );
                }
            }
            std::thread::sleep(Duration::from_millis(250));
            continue;
        }
        match duty {
            Duty::Paused | Duty::Parked => {
                if !flush(&mut batch, &mut batch_bytes) {
                    break;
                }
                std::thread::sleep(Duration::from_millis(250));
                continue;
            }
            Duty::Background if thread_idx > 0 => {
                if !flush(&mut batch, &mut batch_bytes) {
                    break;
                }
                // Boost workers unclaim before parking in background
                // (same pattern as the backpressure park): a kill
                // while backgrounded must not turn up to four extra
                // claimed chunks into permanent claimed-skips. The
                // chunk is re-claimed on resume, before compiling.
                if is_boost && run.missing_mode && !claimed_chunk.is_empty() && !bp_unclaimed {
                    run.unclaim_vas(&claimed_chunk);
                    let _ = run.checkpoint(run.next.load(Ordering::Relaxed).min(run.queue.total));
                    bp_unclaimed = true;
                }
                std::thread::sleep(Duration::from_millis(250));
                continue;
            }
            Duty::Background if !was_background => {
                // Entering background: publish what we have, force the
                // checkpoint + progress to disk, then keep going slowly.
                // A background kill after this point loses nothing that
                // verification cannot re-examine.
                was_background = true;
                if !flush(&mut batch, &mut batch_bytes) {
                    break;
                }
                if run.mode_all {
                    let _ = run.checkpoint_forced(
                        run.next.load(Ordering::Relaxed).min(run.queue.total), false);
                }
                if thread_idx == 0 {
                    run.progress(eng, "background");
                }
            }
            Duty::Half if !run.mode_all && thread_idx > 0 && resumed_after_park() => {
                // Resumption after a park is single-threaded by design.
                if !flush(&mut batch, &mut batch_bytes) {
                    break;
                }
                std::thread::sleep(Duration::from_millis(250));
                continue;
            }
            _ => {}
        }

        if bp_unclaimed {
            // Resuming after a backpressure park: re-claim the chunk
            // and persist the claim before compiling any of it.
            run.claim_vas(&claimed_chunk);
            bp_unclaimed = false;
            if run.mode_all && !run.checkpoint(chunk_end) {
                eprintln!("[jit-pre] checkpoint write failed; stopping full precompile");
                run.request_stop("checkpoint_failed");
                break;
            }
        }
        // One compile slice (<=8 ms of compilation), then duty sleep.
        let slice_start = Instant::now();
        loop {
            if batch_bytes >= BATCH_MAX_BYTES || batch.len() >= BATCH_MAX_FUNCS {
                if !flush(&mut batch, &mut batch_bytes) {
                    break 'outer;
                }
            }
            if !run.mode_all
                && run.published.load(Ordering::Relaxed) + batch.len() as u64 >= run.cap_funcs
            {
                break;
            }
            if chunk_idx >= chunk_end {
                const CLAIM: usize = 64;
                // Previous chunk finished cleanly in this process:
                // unclaim it before claiming the next, so the persisted
                // claimed set only ever holds in-flight chunks.
                if !claimed_chunk.is_empty() {
                    run.unclaim_vas(&claimed_chunk);
                    claimed_chunk.clear();
                }
                let start = run.next.fetch_add(CLAIM, Ordering::Relaxed);
                if start >= run.queue.total {
                    exhausted = true;
                    break;
                }
                chunk_idx = start;
                chunk_end = (start + CLAIM).min(run.queue.total);
                if run.missing_mode {
                    claimed_chunk = (chunk_idx..chunk_end)
                        .map(|v| run.vas[run.queue.map(v)])
                        .collect();
                    run.claim_vas(&claimed_chunk);
                }
                // Full mode: persist the claimed end / claimed VAs BEFORE
                // compiling any of it. A panic=abort lowerer crash then
                // resumes after this chunk instead of crash-looping on
                // the same VA.
                if run.mode_all && !run.checkpoint(chunk_end) {
                    eprintln!("[jit-pre] checkpoint write failed; stopping full precompile");
                    run.request_stop("checkpoint_failed");
                    break 'outer;
                }
            }
            let idx = run.queue.map(chunk_idx);
            chunk_idx += 1;
            let va = run.vas[idx];
            if eng.nt_table.contains_quiet(va) {
                run.skip_cached.fetch_add(1, Ordering::Relaxed);
            } else {
                match compile_one(&pe, va, None) {
                    Ok(one) => {
                        batch_bytes += (one.staged.patched.len() + 15) & !15;
                        batch.push(one.staged);
                    }
                    Err(CompileFail::Decode(_)) => {
                        run.decode_err.fetch_add(1, Ordering::Relaxed);
                    }
                    Err(CompileFail::Compile(_)) | Err(CompileFail::Reloc(_)) => {
                        run.compile_err.fetch_add(1, Ordering::Relaxed);
                    }
                    Err(CompileFail::TooBig) => {
                        run.too_big.fetch_add(1, Ordering::Relaxed);
                    }
                }
            }
            run.processed.fetch_add(1, Ordering::Relaxed);
            if slice_start.elapsed() >= Duration::from_millis(SLICE_MS) {
                break;
            }
        }
        let slice = slice_start.elapsed();
        active += slice;
        run.cpu_ms
            .fetch_add(slice.as_millis() as u64, Ordering::Relaxed);
        if batch_bytes >= BATCH_MAX_BYTES || batch.len() >= BATCH_MAX_FUNCS {
            if !flush(&mut batch, &mut batch_bytes) {
                break;
            }
        }
        if thread_idx == 0 {
            let published = run.published.load(Ordering::Relaxed);
            let done = run.processed.load(Ordering::Relaxed);
            if last_progress.elapsed() >= Duration::from_secs(15)
                || published.saturating_sub(last_progress_published) >= 4096
                || done.saturating_sub(last_progress_done) >= 8192
            {
                run.progress(eng, "progress");
                last_progress = Instant::now();
                last_progress_published = published;
                last_progress_done = done;
            }
        }
        if duty != Duty::Background {
            was_background = false;
        }
        if bp == BpMode::Drip {
            // Drip window: worker 0 only, quarter duty, so deferred
            // work always makes minimum progress.
            std::thread::sleep(Duration::from_millis(SLICE_MS * 3));
            active += Duration::from_millis(SLICE_MS * 3);
        } else {
            match duty {
                Duty::Half => {
                    std::thread::sleep(Duration::from_millis(SLICE_MS));
                    active += Duration::from_millis(SLICE_MS);
                }
                Duty::Background => {
                    std::thread::sleep(Duration::from_millis(SLICE_MS * 3));
                    active += Duration::from_millis(SLICE_MS * 3);
                }
                _ => {}
            }
        }
    }
    let _ = flush(&mut batch, &mut batch_bytes);
    if !claimed_chunk.is_empty() {
        // Clean worker exit (stop/cancel/exhausted): this chunk is not
        // poison, hand it back for the next session and persist the
        // smaller claimed set. A process death never reaches here, so
        // its in-flight chunk stays claimed -- the poison protection.
        run.unclaim_vas(&claimed_chunk);
        claimed_chunk.clear();
        if run.missing_mode {
            let _ = run.checkpoint(run.next.load(Ordering::Relaxed).min(run.queue.total));
        }
    }
    if run.workers_left.fetch_sub(1, Ordering::Relaxed) == 1 {
        // Verified-complete only when the whole queue (tail + verification
        // prefix) was examined with no stop and no cache-append failure.
        // Anything else persists the claim checkpoint unverified, so the
        // next session re-examines whatever may not have landed.
        let complete = run.mode_all
            && run.processed.load(Ordering::Relaxed) >= run.queue.total
            && !run.stop_requested()
            && run.cache_failed.load(Ordering::Relaxed) == 0;
        if run.mode_all {
            let _ = run.checkpoint_forced(
                run.next.load(Ordering::Relaxed).min(run.queue.total), complete);
        }
        run.progress(eng, if complete { "complete" } else { "end" });
        let reason = run
            .stop_reason
            .lock()
            .unwrap()
            .unwrap_or("queue_empty");
        eprintln!(
            "[jit-pre] end reason={reason} mode={} processed={}/{} elapsed={}s published={} dup_dropped={} skip_cached={} decode_err={} compile_err={} cache_failed={} bytes={} cpu_ms={} publish_max_ms={:.2} demand_compiled={} demand_lock_wait_max_ms={:.2} demand_lock_wait_over5ms={} bp_pauses={} bp_drips={} bp_releases={} bp_paused_ms={} bp_deferred={}",
            if run.mode_all { "all_pdata" } else { "manifest" },
            run.display_progress().0,
            run.entries,
            run.start.elapsed().as_secs(),
            run.published.load(Ordering::Relaxed),
            run.dup_dropped.load(Ordering::Relaxed),
            run.skip_cached.load(Ordering::Relaxed),
            run.decode_err.load(Ordering::Relaxed),
            run.compile_err.load(Ordering::Relaxed),
            run.cache_failed.load(Ordering::Relaxed),
            run.published_bytes.load(Ordering::Relaxed),
            run.cpu_ms.load(Ordering::Relaxed),
            run.publish_max_us.load(Ordering::Relaxed) as f64 / 1000.0,
            eng.compiled_count.load(Ordering::Relaxed),
            eng.demand_lock_wait_max_us.load(Ordering::Relaxed) as f64 / 1000.0,
            eng.demand_lock_wait_over5ms.load(Ordering::Relaxed),
            bp_stats().0, bp_stats().1, bp_stats().2, bp_stats().3, bp_stats().4,
        );
    }
}

// ---------------------------------------------------------------------------
// Spawn with auto-gate
// ---------------------------------------------------------------------------

/// Entry point: the auto-gate includes scanning stale cache files for the
/// demand manifest (reloc validation over potentially several ~176 MiB
/// files on FUSE storage). That scan used to run synchronously inside
/// w64_jit_init, delaying the game entry even when precompilation then
/// turned out to be off (reason=no_manifest / warm_cache). Run the whole
/// gate on a short-lived spawner thread so boot never waits for it; the
/// workers themselves are unchanged. A re-init during the scan is caught
/// by the generation check before workers spawn (and again in workers).
fn pdata_vas(pe: &MappedPe) -> Vec<u64> {
    let mut vas: Vec<u64> = pe
        .pdata
        .iter()
        .map(|&(lo, _)| lo)
        .filter(|&lo| pe.contains_code(lo))
        .collect();
    vas.sort_unstable();
    vas.dedup();
    vas
}

pub fn maybe_spawn(
    eng: &'static JitEngine,
    pe: Arc<MappedPe>,
    cache_dir: String,
    cache_path: Option<PathBuf>,
    pe_sha16: String,
    pe_size: u64,
    loaded: usize,
    gen: u64,
) {
    let spawned = std::thread::Builder::new()
        .name("jit-pre-spawn".to_string())
        .spawn(move || {
            // The gate scan (stale-manifest validation over ~176 MiB cache
            // files) is background work too: keep it off the big cores.
            let placement = pin_little_and_nice();
            eprintln!("[jit-pre] spawn gate {placement}");
            maybe_spawn_inner(eng, pe, cache_dir, cache_path, pe_sha16, pe_size, loaded, gen)
        });
    if let Err(e) = spawned {
        eprintln!("[jit-pre] off reason=spawn_gate_failed err={e}");
    }
}

fn maybe_spawn_inner(
    eng: &'static JitEngine,
    pe: Arc<MappedPe>,
    cache_dir: String,
    cache_path: Option<PathBuf>,
    pe_sha16: String,
    pe_size: u64,
    loaded: usize,
    gen: u64,
) {
    let raw = std::env::var("W64_JIT_PRECOMPILE").unwrap_or_default();
    let threads: usize = match raw.trim() {
        "0" => {
            eprintln!("[jit-pre] off reason=env_off (W64_JIT_PRECOMPILE=0)");
            return;
        }
        "" | "1" => 2,
        other => other.parse::<usize>().map(|v| v.clamp(1, 4)).unwrap_or(2),
    };
    if staging_target_bytes(eng.arena.page_size()) == 0 {
        eprintln!("[jit-pre] off reason=staging_off (JIT Compat / W64_JIT_STAGING=0)");
        return;
    }
    let Some(cache_path) = cache_path else {
        eprintln!("[jit-pre] off reason=no_cache");
        return;
    };
    if cache_dir.is_empty() {
        eprintln!("[jit-pre] off reason=no_cache_dir");
        return;
    }
    let cache_dir_path = PathBuf::from(&cache_dir);
    let cancel_path = cache_dir_path.join("precompile_all.cancel");
    let progress_path = cache_dir_path.join("precompile_all.progress");
    let mode_all = std::env::var("W64_JIT_PRECOMPILE_ALL")
        .map(|v| v.trim() == "1")
        .unwrap_or(false);
    let wait_hold_path = if mode_all
        && std::env::var("W64_JIT_PRECOMPILE_WAIT")
            .map(|v| v.trim() == "1")
            .unwrap_or(false)
    {
        Some(cache_dir_path.join("precompile_wait.hold"))
    } else {
        None
    };
    let (vas, manifest_name, cap_funcs, resume_next, state_path, queue, counters, entries, missing_mode) = if mode_all {
        if cancel_path.exists() {
            eprintln!("[jit-pre] off reason=all_cancelled loaded={loaded} cancel_file={}", cancel_path.display());
            return;
        }
        // Every deduplicated .pdata start inside the executable code range.
        let vas = pdata_vas(&pe);
        if vas.is_empty() {
            eprintln!("[jit-pre] off reason=all_no_pdata loaded={loaded}");
            return;
        }
        let entries = vas.len();
        let state_path = cache_dir_path.join(format!("precompile_all-{pe_sha16}.state"));
        // No loaded cache = nothing to resume against: a state file left
        // behind by a cleared/replaced cache must not skip entries.
        let mut state = SweepState::default();
        if loaded > 0 {
            if let Ok(txt) = std::fs::read_to_string(&state_path) {
                let parsed = SweepState::parse(&txt);
                if parsed.entries == entries {
                    state = parsed;
                }
            }
        }
        // Ready-cache coverage: measure what the loaded cache actually
        // covers instead of trusting checkpoint position. An embedded /
        // imported cache that is already complete (or complete except
        // recorded failures under a verified state; claimed poison
        // skips are already excluded from missing) is used directly:
        // verified + tag=complete, zero workers, and the wait overlay
        // releases on the fresh progress file. Only genuinely missing
        // entries are ever queued, and claimed poison skips are
        // preserved in the done state, never cleared or re-enqueued.
        let (covered, missing) = partition_missing(&vas, &state.claimed, |va| {
            eng.nt_table.contains_quiet(va)
        });
        let accounted = accounted_missing(&state);
        let state = match decide_complete(&state, entries, missing.len()) {
            CompleteDecision::Complete(done) => {
                if let Some(done) = done {
                    let _ = std::fs::write(&state_path, done.body());
                }
                eprintln!(
                    "[jit-pre] off reason=all_complete_cache_present entries={entries} covered={covered} missing={} claimed_skipped={} loaded={loaded} verified=1 state={} (ready cache used directly; clear JIT cache or delete state to redo)",
                    missing.len(), state.claimed.len(), state_path.display()
                );
                let _ = std::fs::write(&progress_path, format!(
                    "mode=all_pdata processed={} entries={} percent=100.0 published={} skip_cached={} decode_err={} compile_err={} cache_failed=0 eta_s=0 phase=verify tag=complete\n",
                    entries, entries, state.published, state.skip_cached,
                    state.decode_err, state.compile_err
                ));
                return;
            }
            CompleteDecision::Sweep(sweep) => {
                if state.verified {
                    // Verified state but more missing than recorded
                    // failures account for: the cache shrank under the
                    // state (replaced/truncated import). Re-sweep the
                    // missing tail instead of claiming complete with
                    // holes; decide_complete zeroed the failure
                    // counters so this sweep recounts its own.
                    eprintln!(
                        "[jit-pre] verified state stale: entries={entries} covered={covered} missing={} accounted_missing={accounted}; sweeping missing only, failure counters reset",
                        missing.len()
                    );
                }
                sweep
            }
        };
        let queue = SweepQueue::plain(missing.len());
        // Honest estimate from this device's own cache: current record
        // average projected over the missing entries, and a deliberately
        // wide little-core rate range. Progress lines refine ETA from the
        // measured rate; neither number is a promise.
        let cache_bytes = std::fs::metadata(&cache_path).map(|m| m.len()).unwrap_or(0);
        let avg_rec = if loaded > 0 { cache_bytes / loaded as u64 } else { 2048 };
        let remaining = missing.len();
        let projected_mib = (cache_bytes + remaining as u64 * avg_rec) / (1024 * 1024);
        eprintln!(
            "[jit-pre] all estimate entries={entries} loaded={loaded} covered={covered} missing={remaining} claimed_skipped={} queue_total={} avg_record_bytes={avg_rec} projected_cache_mib~{projected_mib} cache_cap_mib={} time_estimate_min~{}-{} at 50-100 funcs/s little-core half-duty wait={} (measured ETA in progress; wait boost, when armed, beats this range; ready cache entries are not re-examined)",
            state.claimed.len(),
            queue.total,
            cache::cache_max_bytes() / (1024 * 1024),
            remaining / 100 / 60,
            remaining / 50 / 60,
            wait_hold_path.is_some(),
        );
        (
            missing,
            format!("pdata-all-{pe_sha16}"),
            entries as u64,
            covered,
            Some(state_path),
            queue,
            state,
            entries,
            true,
        )
    } else {
        // Warm cache: a loaded count already at/above half of every
        // executable .pdata start can never pass the warm_cache gate
        // below (the manifest VAs are a deduped subset of pdata_vas).
        // Skip the stale-cache scan entirely instead of reading each
        // candidate file first: on the device (10115, 2.7.1) that scan
        // ran for the whole 4:21 session on a little core. Logged with
        // its own reason so a log can tell this apart from a scan that
        // ran and then hit warm_cache.
        let pdata = pdata_vas(&pe).len();
        if pdata > 0 && loaded.saturating_mul(2) >= pdata {
            eprintln!(
                "[jit-pre] off reason=warm_cache_pdata loaded={loaded} pdata={pdata}"
            );
            return;
        }
        let Some((manifest_path, vas)) = cache::stale_manifest(
            &cache_dir_path,
            &pe_sha16,
            pe_size,
            &cache_path,
            pe.code_lo,
            pe.code_hi,
        ) else {
            eprintln!("[jit-pre] off reason=no_manifest loaded={loaded} (arm Precompile Everything in Launcher for .pdata sweep)");
            return;
        };
        if vas.len() < MIN_MANIFEST {
            eprintln!(
                "[jit-pre] off reason=manifest_small entries={} loaded={loaded}",
                vas.len()
            );
            return;
        }
        if loaded * 2 >= vas.len() {
            eprintln!(
                "[jit-pre] off reason=warm_cache loaded={loaded} manifest={}",
                vas.len()
            );
            return;
        }
        let cap_funcs = std::env::var("W64_JIT_PRECOMPILE_CAP")
            .ok()
            .and_then(|v| v.trim().parse::<u64>().ok())
            .map(|v| v.clamp(1024, 65_536))
            .unwrap_or(DEFAULT_CAP_FUNCS);
        let manifest_name = manifest_path
            .file_name()
            .map(|n| n.to_string_lossy().into_owned())
            .unwrap_or_else(|| manifest_path.display().to_string());
        let queue = SweepQueue::plain(vas.len());
        let entries = vas.len();
        (vas, manifest_name, cap_funcs, 0, None, queue, SweepState::default(), entries, false)
    };
    // Wait-mode boost: only an explicit wait launch (hold armed)
    // gets extra all-core workers, and only over the missing tail
    // queued above -- a ready cache returned earlier with zero
    // workers, so boost can never recompile a ready cache.
    let boost_enabled = std::env::var("HP_PRECOMPILE_WAIT_BOOST")
        .map(|v| v.trim() != "0")
        .unwrap_or(true);
    let cores = online_cores();
    let wait_armed = wait_hold_path.is_some();
    let boost_workers = wait_boost_extra(threads, mode_all, wait_armed, cores, boost_enabled);
    if wait_armed {
        eprintln!(
            "[jit-pre] wait boost base={threads} boost={boost_workers} total={} cores={cores} enabled={boost_enabled} (HP_PRECOMPILE_WAIT_BOOST=0 disables)",
            threads + boost_workers
        );
    }
    let total_workers = threads + boost_workers;
    let run = Arc::new(Run {
        vas,
        next: AtomicUsize::new(0),
        published: AtomicU64::new(counters.published),
        published_bytes: AtomicU64::new(0),
        dup_dropped: AtomicU64::new(0),
        skip_cached: AtomicU64::new(counters.skip_cached),
        decode_err: AtomicU64::new(counters.decode_err),
        compile_err: AtomicU64::new(counters.compile_err),
        too_big: AtomicU64::new(counters.too_big),
        cpu_ms: AtomicU64::new(0),
        publish_max_us: AtomicU64::new(0),
        workers_left: AtomicUsize::new(total_workers),
        stop_reason: Mutex::new(None),
        start: Instant::now(),
        cap_funcs,
        manifest_name,
        entries,
        mode_all,
        missing_mode,
        base_workers: threads,
        boost_workers,
        // Seed with prior sessions' claimed poison skips so every
        // checkpoint of this run (including the verified done state)
        // keeps them; only this run's own clean chunks unclaim.
        inflight: Mutex::new(counters.claimed.clone()),
        resume_next,
        processed: AtomicUsize::new(0),
        cache_failed: AtomicU64::new(0),
        state_path,
        cancel_path: if mode_all { Some(cancel_path) } else { None },
        wait_hold_path,
        // Armed wait = hold file created before native start, so
        // seed the cache true: workers must not park / half-duty
        // for the first 500 ms until the first re-stat. If the
        // file is actually absent, that stat corrects it.
        wait_hold_cached: AtomicBool::new(wait_armed),
        wait_hold_checked_ms: AtomicU64::new(0),
        progress_path: Some(progress_path),
        checkpoint_lock: Mutex::new(()),
        checkpointed: AtomicUsize::new(0),
        queue,
        last_checkpoint_sync: Mutex::new(None),
        last_progress_write: Mutex::new(None),
    });
    if eng.pre_gen.load(Ordering::Relaxed) != gen {
        eprintln!("[jit-pre] off reason=reinit_during_scan");
        return;
    }
    for idx in 0..total_workers {
        let pe = Arc::clone(&pe);
        let run_thread = Arc::clone(&run);
        let spawned = std::thread::Builder::new()
            .name(format!("jit-pre-{idx}"))
            .spawn(move || worker(eng, pe, run_thread, idx, gen));
        if let Err(e) = spawned {
            eprintln!("[jit-pre] spawn failed thread={idx} err={e}");
            run.workers_left.fetch_sub(1, Ordering::Relaxed);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn phase_pause_and_counter_reset_drop_stale_rate() {
        let ph = PhaseState {
            presents: AtomicU64::new(0),
            paused: AtomicBool::new(false),
            fps_x10: AtomicU64::new(u64::MAX),
            sample: Mutex::new(None),
            high_since: Mutex::new(None),
            low_since: Mutex::new(None),
            ever_parked: AtomicBool::new(false),
        };
        let t0 = Instant::now();
        // Healthy 30 fps: high timer arms, duty parks after 10 s.
        note_on(&ph, 5000, false, t0);
        note_on(&ph, 5060, false, t0 + Duration::from_secs(2));
        assert_eq!(duty_of(&ph, t0 + Duration::from_secs(2)), Duty::Half);
        assert_eq!(duty_of(&ph, t0 + Duration::from_secs(12)), Duty::Parked);
        // Long pause: stale high timer/fps must not park on resume.
        note_on(&ph, 5060, true, t0 + Duration::from_secs(13));
        assert_eq!(duty_of(&ph, t0 + Duration::from_secs(13)), Duty::Paused);
        note_on(&ph, 5060, false, t0 + Duration::from_secs(600));
        assert_eq!(duty_of(&ph, t0 + Duration::from_secs(600)), Duty::Half);
        assert_eq!(ph.fps_x10.load(Ordering::Relaxed), u64::MAX);
        // Counter reset: no manufactured 0 fps sample.
        note_on(&ph, 5120, false, t0 + Duration::from_secs(602));
        note_on(&ph, 10, false, t0 + Duration::from_secs(604));
        assert_eq!(ph.fps_x10.load(Ordering::Relaxed), u64::MAX);
        assert!(ph.low_since.lock().unwrap().is_none());
    }

    #[test]
    fn pdata_vas_dedupes_and_filters_code_range() {
        let pe = MappedPe {
            base: 0x14000_0000,
            bytes: core::ptr::null(),
            size: 0x10_0000,
            pdata: vec![
                (0x14000_2000, 0x14000_2100),
                (0x14000_1000, 0x14000_1100),
                (0x14000_2000, 0x14000_2200),
                (0x13fff_0000, 0x13fff_0100),
            ],
            eh_funcs: Default::default(),
            ro_ranges: Vec::new(),
            code_lo: 0x14000_1000,
            code_hi: 0x14010_0000,
        };
        assert_eq!(pdata_vas(&pe), vec![0x14000_1000, 0x14000_2000]);
    }

    #[test]
    fn sweep_queue_tail_then_verify_covers_every_entry_once() {
        // Log-shaped resume: checkpoint ahead of the durable cache.
        let q = SweepQueue::full(270_706, 190_272, 0);
        assert_eq!(q.total, 270_706);
        assert!(!q.verify_only());
        assert_eq!(q.map(0), 190_272);
        assert_eq!(q.map(80_433), 270_705);
        assert_eq!(q.map(80_434), 0); // verification prefix starts
        assert_eq!(q.map(270_705), 190_271);
        let mut seen = vec![false; 270_706];
        for v in 0..q.total {
            let idx = q.map(v);
            assert!(!seen[idx], "entry {idx} examined twice");
            seen[idx] = true;
        }
        assert!(seen.iter().all(|&x| x));
    }

    #[test]
    fn sweep_queue_checkpoint_state_transitions() {
        let q = SweepQueue::full(1000, 700, 0);
        assert_eq!(q.checkpoint_state(0, 1000), (700, 0));
        assert_eq!(q.checkpoint_state(300, 1000), (1000, 0));
        assert_eq!(q.checkpoint_state(301, 1000), (1000, 1));
        assert_eq!(q.checkpoint_state(1000, 1000), (1000, 700));
        // Died during verification: resume verification where it stopped.
        let q = SweepQueue::full(1000, 1000, 700);
        assert!(q.verify_only());
        assert_eq!(q.total, 300);
        assert_eq!(q.map(0), 700);
        assert_eq!(q.checkpoint_state(64, 1000), (1000, 764));
        // Fresh sweep: no prefix to verify.
        let q = SweepQueue::full(1000, 0, 0);
        assert_eq!(q.total, 1000);
        assert_eq!(q.map(999), 999);
        assert_eq!(q.checkpoint_state(1000, 1000), (1000, 0));
    }

    #[test]
    fn sweep_state_old_format_parses_unverified_and_roundtrips() {
        // Pre-verification state file from the 0.5.1 log era.
        let old = "entries=270706\nnext=190272\npublished=19649\nskip_cached=3869\ndecode_err=0\ncompile_err=0\n";
        let st = SweepState::parse(old);
        assert_eq!(st.entries, 270_706);
        assert_eq!(st.next, 190_272);
        assert_eq!(st.verify_next, 0);
        assert!(!st.verified);
        assert_eq!(st.published, 19_649);
        assert_eq!(st.skip_cached, 3_869);
        let done = SweepState { verified: true, next: 270_706,
            verify_next: 270_706, ..st };
        let rt = SweepState::parse(&done.body());
        assert!(rt.verified);
        assert_eq!(rt.next, 270_706);
        assert_eq!(rt.verify_next, 270_706);
        assert_eq!(rt.published, 19_649);
        assert!(rt.claimed.is_empty());
    }

    #[test]
    fn sweep_state_claimed_and_too_big_roundtrip() {
        let st = SweepState {
            entries: 270_706,
            too_big: 41,
            claimed: vec![0x14000_1000, 0x14000_2000],
            ..Default::default()
        };
        let rt = SweepState::parse(&st.body());
        assert_eq!(rt.too_big, 41);
        assert_eq!(rt.claimed, vec![0x14000_1000, 0x14000_2000]);
    }

    #[test]
    fn partition_missing_ready_cache_and_claimed_skips() {
        let vas = vec![0x1000, 0x2000, 0x3000, 0x4000];
        // Complete ready cache: nothing queued, whatever the state file.
        let (covered, missing) = partition_missing(&vas, &[], |_| true);
        assert_eq!(covered, 4);
        assert!(missing.is_empty());
        // Partial cache: only genuinely missing VAs queue; a claimed
        // poison-skip counts as covered and is not re-queued.
        let (covered, missing) =
            partition_missing(&vas, &[0x3000], |va| va == 0x1000 || va == 0x4000);
        assert_eq!(covered, 3);
        assert_eq!(missing, vec![0x2000]);
        // Cold cache: everything queues.
        let (covered, missing) = partition_missing(&vas, &[], |_| false);
        assert_eq!(covered, 0);
        assert_eq!(missing, vas);
    }

    #[test]
    fn poison_claimed_survives_done_state_across_sessions() {
        // Session 1 died mid-chunk: the poison VA is claimed, every
        // other entry is already in the ready cache.
        let vas = vec![0x1000, 0x2000, 0x3000];
        let crashed = SweepState {
            entries: 3,
            claimed: vec![0x2000],
            ..Default::default()
        };
        let (_, missing) = partition_missing(&vas, &crashed.claimed, |va| va != 0x2000);
        assert!(missing.is_empty(), "poison VA must not re-enqueue");
        let done = match decide_complete(&crashed, 3, missing.len()) {
            CompleteDecision::Complete(Some(done)) => done,
            _ => panic!("expected complete with a done state to persist"),
        };
        assert!(done.verified);
        assert_eq!(done.claimed, vec![0x2000], "done state preserves claimed");

        // Session 2 reads that done state back: still complete, no
        // rewrite triggered by the non-empty claimed set, poison VA
        // still excluded from the queue.
        let reread = SweepState::parse(&done.body());
        let (_, missing) = partition_missing(&vas, &reread.claimed, |va| va != 0x2000);
        assert!(missing.is_empty());
        match decide_complete(&reread, 3, missing.len()) {
            CompleteDecision::Complete(None) => {}
            _ => panic!("done state with claimed must not be rewritten"),
        }
        assert_eq!(reread.claimed, vec![0x2000]);
    }

    #[test]
    fn poison_claimed_survives_a_sweep_then_done() {
        // Claimed poison plus genuinely missing entries: sweep only the
        // missing ones, claimed carried into the sweep seed (and from
        // there into every checkpoint / the verified done state).
        let state = SweepState {
            entries: 4,
            claimed: vec![0x2000],
            ..Default::default()
        };
        let sweep = match decide_complete(&state, 4, 2) {
            CompleteDecision::Sweep(sweep) => sweep,
            _ => panic!("expected sweep"),
        };
        assert_eq!(sweep.claimed, vec![0x2000]);
        // Unverified resume zeroes the failure counters (the missing
        // queue recounts non-claimed failures); only the cumulative
        // published/skip totals and claimed carry over.
        let state = SweepState {
            published: 7,
            skip_cached: 3,
            decode_err: 5,
            compile_err: 4,
            too_big: 2,
            ..state.clone()
        };
        match decide_complete(&state, 4, 2) {
            CompleteDecision::Sweep(sweep) => {
                assert_eq!(sweep.decode_err, 0);
                assert_eq!(sweep.compile_err, 0);
                assert_eq!(sweep.too_big, 0);
                assert_eq!(sweep.published, 7);
                assert_eq!(sweep.skip_cached, 3);
                assert_eq!(sweep.claimed, vec![0x2000]);
            }
            _ => panic!("expected sweep"),
        }
    }

    #[test]
    fn unverified_resume_recounts_failures_without_accounted_slack() {
        // Session 1 was interrupted unverified after recording 4
        // failures (2 decode + 1 compile + 1 too-big). Those VAs are
        // not claimed, so they are still missing and re-queued on
        // resume, alongside entries never reached: missing=10.
        let interrupted = SweepState {
            entries: 100,
            verified: false,
            decode_err: 2,
            compile_err: 1,
            too_big: 1,
            claimed: vec![0x2000],
            ..Default::default()
        };
        let seed = match decide_complete(&interrupted, 100, 10) {
            CompleteDecision::Sweep(seed) => seed,
            _ => panic!("expected resume sweep"),
        };
        // The seed carries no accounted budget at all: this sweep
        // recounts the 4 failures itself. Repeated interrupted
        // resumes likewise never stack.
        assert_eq!(accounted_missing(&seed), 0);
        assert_eq!(seed.claimed, vec![0x2000]);
        for _ in 0..3 {
            match decide_complete(&interrupted, 100, 10) {
                CompleteDecision::Sweep(seed) => assert_eq!(accounted_missing(&seed), 0),
                _ => panic!("expected resume sweep"),
            }
        }

        // Session 2 finishes the queue, recounting exactly those 4
        // failures once (seed 0 + recount), and verifies. Had the
        // seed kept session 1's counts, the done state would record
        // 8 accounted for 4 real failures -- 4 of slack.
        let done = SweepState {
            entries: 100,
            next: 100,
            verify_next: 100,
            verified: true,
            decode_err: seed.decode_err + 2,
            compile_err: seed.compile_err + 1,
            too_big: seed.too_big + 1,
            claimed: seed.claimed.clone(),
            ..Default::default()
        };
        assert_eq!(accounted_missing(&done), 4);
        // Missing exactly the 4 recounted failures: complete.
        match decide_complete(&done, 100, 4) {
            CompleteDecision::Complete(None) => {}
            _ => panic!("expected complete at exactly the recounted failures"),
        }
        // One extra hole (e.g. the cache shrank by one): no slack
        // from the unverified resume may absorb it -- re-sweep.
        match decide_complete(&done, 100, 5) {
            CompleteDecision::Sweep(sweep) => {
                assert_eq!(accounted_missing(&sweep), 0);
                assert_eq!(sweep.claimed, vec![0x2000]);
            }
            _ => panic!("extra hole must not pass on stacked failure counters"),
        }
    }

    #[test]
    fn verified_complete_has_no_allowance_and_stale_resets_counters() {
        let verified = SweepState {
            entries: 100,
            next: 100,
            verify_next: 100,
            verified: true,
            decode_err: 1,
            compile_err: 1,
            too_big: 1,
            claimed: vec![0x2000, 0x3000],
            ..Default::default()
        };
        // Missing exactly the 3 recorded failures: complete, claimed
        // preserved, no rewrite.
        match decide_complete(&verified, 100, 3) {
            CompleteDecision::Complete(None) => {}
            _ => panic!("expected complete without rewrite"),
        }
        // One hole beyond the recorded failures: stale, re-sweep with
        // failure counters zeroed (claimed is not slack either: it is
        // already excluded from missing, so it adds no budget).
        match decide_complete(&verified, 100, 4) {
            CompleteDecision::Sweep(sweep) => {
                assert_eq!(sweep.decode_err, 0);
                assert_eq!(sweep.compile_err, 0);
                assert_eq!(sweep.too_big, 0);
                assert_eq!(sweep.claimed, vec![0x2000, 0x3000]);
            }
            _ => panic!("expected stale re-sweep"),
        }
        // Claimed alone gives no budget: verified, no failures, one
        // real hole -> sweep.
        let no_failures = SweepState {
            decode_err: 0,
            compile_err: 0,
            too_big: 0,
            ..verified.clone()
        };
        match decide_complete(&no_failures, 100, 1) {
            CompleteDecision::Sweep(_) => {}
            _ => panic!("claimed must not account for a real hole"),
        }
    }

    #[test]
    fn backpressure_engages_only_after_sustained_slow_frames() {
        let mut m = BpMachine::new();
        // Unknown fps never engages.
        assert_eq!(m.update(0, None, false), (BpMode::Off, BpTransition::None));
        // 12 fps: sustain window must elapse first.
        assert_eq!(m.update(1_000, Some(120), false).0, BpMode::Off);
        assert_eq!(m.update(4_999, Some(120), false).0, BpMode::Off);
        assert_eq!(
            m.update(5_000, Some(120), false),
            (BpMode::Pause, BpTransition::Engaged)
        );
        assert_eq!(m.pauses, 1);
    }

    #[test]
    fn backpressure_hysteresis_band_neither_engages_nor_releases() {
        let mut m = BpMachine::new();
        // 21 fps is inside the 20-23 band: no engage however long.
        m.update(0, Some(210), false);
        assert_eq!(m.update(60_000, Some(210), false).0, BpMode::Off);
        // Engage at 10 fps, then 21 fps must not release.
        m.update(61_000, Some(100), false);
        assert_eq!(m.update(65_000, Some(100), false).0, BpMode::Pause);
        assert_eq!(m.update(70_000, Some(210), false).0, BpMode::Pause);
        // 25 fps releases only after the release sustain.
        assert_eq!(m.update(71_000, Some(250), false).0, BpMode::Pause);
        assert_eq!(
            m.update(73_000, Some(250), false),
            (BpMode::Off, BpTransition::Released)
        );
        assert_eq!(m.releases, 1);
    }

    #[test]
    fn backpressure_pause_is_bounded_by_drip_progress() {
        let mut m = BpMachine::new();
        m.update(0, Some(80), false);
        assert_eq!(m.update(4_000, Some(80), false).0, BpMode::Pause);
        // Still 8 fps at the deferral ceiling: drip, not forever-pause.
        assert_eq!(m.update(15_999, Some(80), false).0, BpMode::Pause);
        assert_eq!(
            m.update(16_000, Some(80), false),
            (BpMode::Drip, BpTransition::Drip)
        );
        assert_eq!(m.paused_ms, 12_000);
        // Drip window ends back in Pause while frames stay slow.
        assert_eq!(m.update(19_999, Some(80), false).0, BpMode::Drip);
        assert_eq!(
            m.update(20_000, Some(80), false),
            (BpMode::Pause, BpTransition::Engaged)
        );
        assert_eq!((m.pauses, m.drips), (2, 1));
    }

    #[test]
    fn backpressure_blocked_state_never_engages_and_releases() {
        let mut m = BpMachine::new();
        // Blocked (paused / wait-hold / loading presents): no engage.
        m.update(0, Some(50), true);
        assert_eq!(m.update(60_000, Some(50), true).0, BpMode::Off);
        // Engage, then entering a blocked state releases immediately.
        m.update(61_000, Some(50), false);
        assert_eq!(m.update(65_000, Some(50), false).0, BpMode::Pause);
        assert_eq!(
            m.update(66_000, Some(50), true),
            (BpMode::Off, BpTransition::Released)
        );
    }

    #[test]
    fn backpressure_clock_reset_on_reinit_does_not_wedge() {
        let mut m = BpMachine::new();
        m.update(100_000, Some(80), false);
        assert_eq!(m.update(104_000, Some(80), false).0, BpMode::Pause);
        // New run clock starts near 0: timers reset, counters kept.
        assert_eq!(m.update(10, Some(80), false).0, BpMode::Off);
        assert_eq!(m.pauses, 1);
        assert_eq!(m.update(4_010, Some(80), false).0, BpMode::Pause);
    }

    #[test]
    fn wait_boost_only_for_explicit_wait_full_sweep() {
        // Helio G99 shape: 8 cores, base pair -> 4 boost, 6 total.
        assert_eq!(wait_boost_extra(2, true, true, 8, true), 4);
        // No wait hold / manifest mode / kill-switch: base only,
        // exactly the pre-boost footprint during gameplay.
        assert_eq!(wait_boost_extra(2, true, false, 8, true), 0);
        assert_eq!(wait_boost_extra(2, false, true, 8, true), 0);
        assert_eq!(wait_boost_extra(2, true, true, 8, false), 0);
        // Caps: total <= 6 and <= cores - 1; base never shrinks.
        assert_eq!(wait_boost_extra(4, true, true, 8, true), 2);
        assert_eq!(wait_boost_extra(6, true, true, 16, true), 0);
        assert_eq!(wait_boost_extra(2, true, true, 16, true), 4);
        assert_eq!(wait_boost_extra(2, true, true, 4, true), 1);
        assert_eq!(wait_boost_extra(2, true, true, 3, true), 0);
        assert_eq!(wait_boost_extra(2, true, true, 1, true), 0);
        assert_eq!(wait_boost_extra(2, true, true, 0, true), 0);
    }

    #[test]
    fn boost_parks_only_at_chunk_boundary_after_hold_release() {
        // Hold active: boost compiles.
        assert!(!boost_should_park(true, true, 0, 0));
        assert!(!boost_should_park(true, true, 64, 64));
        // Hold released mid-chunk: finish the claimed chunk first.
        assert!(!boost_should_park(true, false, 10, 64));
        // Hold released at a boundary (incl. before first claim):
        // park, claim nothing new.
        assert!(boost_should_park(true, false, 64, 64));
        assert!(boost_should_park(true, false, 0, 0));
        // Base workers never park on hold release.
        assert!(!boost_should_park(false, false, 64, 64));
    }

    #[test]
    fn pin_partition_opt_in_and_disjoint_subsets() {
        // Default off: only an explicit =1 enables partitioning.
        assert!(!pin_partition_enabled_from(None));
        assert!(!pin_partition_enabled_from(Some("")));
        assert!(!pin_partition_enabled_from(Some("0")));
        assert!(!pin_partition_enabled_from(Some("true")));
        assert!(pin_partition_enabled_from(Some("1")));
        assert!(pin_partition_enabled_from(Some(" 1 ")));
        // Helio G99 shape: 6 little cores, 2 base workers ->
        // disjoint 3-core subsets covering the cluster exactly.
        let little: Vec<usize> = (0..6).collect();
        let a = partition_cores(&little, 2, 0);
        let b = partition_cores(&little, 2, 1);
        assert_eq!(a, vec![0, 2, 4]);
        assert_eq!(b, vec![1, 3, 5]);
        assert!(a.iter().all(|c| !b.contains(c)));
        // Wait-boost shape: 8 cores, 4 boost workers -> pairs, and
        // every worker still reaches a big core (6/7) or two littles.
        let all: Vec<usize> = (0..8).collect();
        let parts: Vec<Vec<usize>> = (0..4).map(|i| partition_cores(&all, 4, i)).collect();
        assert_eq!(parts, vec![vec![0, 4], vec![1, 5], vec![2, 6], vec![3, 7]]);
        // Fallbacks keep the exact previous shared pin: single
        // worker, fewer cores than workers, out-of-range index.
        assert_eq!(partition_cores(&little, 1, 0), little);
        assert_eq!(partition_cores(&[0, 1], 4, 0), vec![0, 1]);
        assert_eq!(partition_cores(&little, 2, 2), little);
        assert_eq!(partition_cores(&[], 2, 0), Vec::<usize>::new());
        // Uneven split stays disjoint and complete.
        let five: Vec<usize> = (0..5).collect();
        let mut union: Vec<usize> = (0..2)
            .flat_map(|i| partition_cores(&five, 2, i))
            .collect();
        union.sort_unstable();
        assert_eq!(union, five);
    }
}
