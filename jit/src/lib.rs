//! Clean-room `libre2jit.a` entrypoint: on-device x86-64 -> ARM64/x86-64 Cranelift JIT
//! for multi-module Win64 PE images (zero copyrighted game bytes).

pub mod arena;
pub mod cache;
pub mod cpu;
pub mod decoder;
pub mod lower;
pub mod lower_ext;
pub mod memory;
pub mod precompile;
pub mod sha256;

use crate::arena::{CodeTable, WxArena};
use crate::cache::{DiskCache, FLAG_EH};
use crate::cpu::*;
use crate::decoder::MappedPe;
use core::ffi::{c_char, c_void, CStr};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex, OnceLock, RwLock};
use std::time::Instant;

/// Staging batch caps (see `find_or_compile`): bound the extra stall a
/// single demand-miss can add while filling one packed page with
/// not-yet-compiled `.pdata` neighbors. Whichever cap hits first flushes
/// the batch; the demanded function is always first in the batch and is
/// published by that same flush, so it never waits for a later one.
const STAGING_MAX_FUNCS: usize = 24;
const STAGING_MAX_SCAN: usize = 256;
const STAGING_MAX_SPEC_INSNS: usize = 8192;
const STAGING_MAX_SPEC_ONE_INSNS: usize = 1024;
const STAGING_SPEC_BUDGET_MS: u128 = 3;

/// Speculative-neighbor budget under demand bursts. The demanded function
/// always compiles on its (blocking) guest thread -- pinning that thread to
/// little cores would slow the demanded compile and leak affinity into
/// guest execution after return. The speculative neighbors are the
/// background-like part: when several guest threads demand-compile at once
/// (new-area burst, log 0.4.12: compiled 16386/32768, staging 32 MiB, fps
/// 4.2-6.7 while background precompile was off/no_manifest), they stop
/// adding neighbor work that competes with render on the big cores.
/// active<=1: full budget; active==2: 1 ms; active>=3: no speculation.
/// W64_JIT_STAGING_SPEC_MS overrides the base budget (0..=3).
fn spec_budget_ms(active: u64, base: u128) -> u128 {
    match active {
        0 | 1 => base,
        2 => base.min(1),
        _ => 0,
    }
}

fn staging_spec_base_ms() -> u128 {
    static BASE: OnceLock<u128> = OnceLock::new();
    *BASE.get_or_init(|| {
        let raw = std::env::var("W64_JIT_STAGING_SPEC_MS").unwrap_or_default();
        let base = raw
            .trim()
            .parse::<u128>()
            .map(|v| v.min(STAGING_SPEC_BUDGET_MS))
            .unwrap_or(STAGING_SPEC_BUDGET_MS);
        eprintln!(
            "[jit] staging spec budget base_ms={base} burst_gate=active>=3:0,active==2:min(1) (W64_JIT_STAGING_SPEC_MS={raw:?})"
        );
        base
    })
}

/// Staging target in bytes, from `W64_JIT_STAGING` (read once, logged once):
/// unset/`1` = one host page (16 KiB on the target device, so a full batch
/// packs into a single page instead of one page per function), `0` = off
/// (exact old `emit_live` page-per-function path), any other number =
/// explicit byte target clamped to [4 KiB, 256 KiB].
pub(crate) fn staging_target_bytes(page_size: usize) -> usize {
    static TARGET: OnceLock<usize> = OnceLock::new();
    *TARGET.get_or_init(|| {
        let raw = std::env::var("W64_JIT_STAGING").unwrap_or_default();
        let target = match raw.trim() {
            "" | "1" => page_size,
            "0" => 0,
            other => other
                .parse::<usize>()
                .map(|v| v.clamp(4096, 256 * 1024))
                .unwrap_or(page_size),
        };
        eprintln!(
            "[jit] staging mode={} target_bytes={} page_size={} (W64_JIT_STAGING={raw:?}; 0=emit_live page-per-function)",
            if target == 0 { "off" } else { "batch" },
            target,
            page_size
        );
        target
    })
}

/// One function staged in heap (RW, non-executable) waiting for the batch
/// publish. `unpatched` is kept only for speculative neighbors so their
/// disk-cache record is appended after a successful publish, in the exact
/// same record format as a demanded compile (cache format unchanged).
pub(crate) struct StagedFn {
    pub(crate) va: u64,
    pub(crate) has_eh: bool,
    pub(crate) patched: Vec<u8>,
    pub(crate) unpatched: Option<lower::CompiledCode>,
}

/// Why a single-function compile did not produce code. Demand logs it;
/// background precompilation only counts it (no per-function log spam).
pub(crate) enum CompileFail {
    Decode(String),
    Compile(String),
    Reloc(String),
    /// Decoded fine but over the speculative instruction cap: skip quietly.
    TooBig,
}

pub(crate) struct CompiledOne {
    pub(crate) staged: StagedFn,
    pub(crate) insns: usize,
}

/// Decode + Cranelift + reloc-patch one function. Pure with respect to
/// engine state: touches no lock, table, arena or cache, so demand and
/// background threads may run it concurrently (compile_function builds a
/// fresh Cranelift Context per call; its only globals are immutable
/// OnceLocks -- ISA, caps, TSO, narrow-reload mode). Publishing is the
/// caller's job, under compile_lock, via publish_batch_locked.
/// Compile-time telemetry (jit-deep): every compile_one (demand,
/// speculative neighbor, background precompile) timed once here, the
/// single choke point. Cache-load hits are not compiles and are counted
/// separately (cache_loaded_count), so avg compile time and cache hit
/// share are both derivable in the `[sys]` line.
static COMPILE_COUNT_ALL: AtomicU64 = AtomicU64::new(0);
static COMPILE_US_TOTAL: AtomicU64 = AtomicU64::new(0);

pub(crate) fn compile_one(
    pe: &MappedPe,
    va: u64,
    max_insns: Option<usize>,
) -> Result<CompiledOne, CompileFail> {
    let t0 = Instant::now();
    let out = compile_one_inner(pe, va, max_insns);
    if out.is_ok() {
        COMPILE_COUNT_ALL.fetch_add(1, Ordering::Relaxed);
        COMPILE_US_TOTAL.fetch_add(t0.elapsed().as_micros() as u64, Ordering::Relaxed);
    }
    out
}

fn compile_one_inner(
    pe: &MappedPe,
    va: u64,
    max_insns: Option<usize>,
) -> Result<CompiledOne, CompileFail> {
    let decoded = decoder::decode_function(pe, va, 0)
        .map_err(|e| CompileFail::Decode(format!("{e}")))?;
    let insns = decoded.instructions.len();
    if let Some(cap) = max_insns {
        if insns > cap {
            return Err(CompileFail::TooBig);
        }
    }
    let compiled = lower::compile_function(&decoded, 0, true)
        .map_err(|e| CompileFail::Compile(format!("{e}")))?;
    let mut patched = compiled.bytes.clone();
    lower::patch_relocs(&mut patched, &compiled.relocs)
        .map_err(|e| CompileFail::Reloc(format!("{e}")))?;
    Ok(CompiledOne {
        staged: StagedFn {
            va,
            has_eh: pe.is_eh_entry(va),
            patched,
            unpatched: Some(compiled),
        },
        insns,
    })
}

pub(crate) struct JitEngine {
    // Arc so a background precompile thread can hold the main image
    // without holding the RwLock (which would block w64_jit_add_image).
    pub(crate) images: RwLock<Vec<Arc<MappedPe>>>,
    pub(crate) nt_table: CodeTable,
    pub(crate) arena: WxArena,
    pub(crate) compile_lock: Mutex<()>,
    pub(crate) cache: RwLock<Option<DiskCache>>,
    /// Demand + staging compiles only (background precompile counts
    /// separately, so comparisons with pre-0.4.6 logs stay valid).
    pub(crate) compiled_count: AtomicU64,
    pub(crate) cache_loaded_count: AtomicU64,
    staging_batches: AtomicU64,
    staging_funcs: AtomicU64,
    staging_spec_funcs: AtomicU64,
    staging_bytes: AtomicU64,
    staging_pages_saved_est: AtomicU64,
    /// Demand-side compile_lock wait telemetry (0.4.6): proves whether
    /// background publishing ever stalls a demanded compile.
    pub(crate) demand_lock_wait_total_us: AtomicU64,
    pub(crate) demand_lock_wait_max_us: AtomicU64,
    pub(crate) demand_lock_wait_over5ms: AtomicU64,
    /// Concurrent demand compiles right now / peak, and batches whose
    /// speculative neighbors were skipped by the burst gate.
    demand_active: AtomicU64,
    demand_active_max: AtomicU64,
    staging_spec_skipped_burst: AtomicU64,
    /// Bumped on every w64_jit_init; stale precompile workers stop.
    pub(crate) pre_gen: AtomicU64,
}

impl JitEngine {
    fn new() -> Self {
        Self {
            images: RwLock::new(Vec::new()),
            nt_table: CodeTable::new(),
            arena: WxArena::new(),
            compile_lock: Mutex::new(()),
            cache: RwLock::new(None),
            compiled_count: AtomicU64::new(0),
            cache_loaded_count: AtomicU64::new(0),
            staging_batches: AtomicU64::new(0),
            staging_funcs: AtomicU64::new(0),
            staging_spec_funcs: AtomicU64::new(0),
            staging_bytes: AtomicU64::new(0),
            staging_pages_saved_est: AtomicU64::new(0),
            demand_lock_wait_total_us: AtomicU64::new(0),
            demand_lock_wait_max_us: AtomicU64::new(0),
            demand_lock_wait_over5ms: AtomicU64::new(0),
            demand_active: AtomicU64::new(0),
            demand_active_max: AtomicU64::new(0),
            staging_spec_skipped_burst: AtomicU64::new(0),
            pre_gen: AtomicU64::new(0),
        }
    }

    /// 10105: `slot` = &mut SeCpu.l1_cache of the calling guest
    /// thread (null = TLS L1 fallback, e.g. host/precompile).
    #[inline(always)]
    pub(crate) fn nt_fast_lookup(
        &self,
        target: u64,
        slot: *mut *mut core::ffi::c_void,
    ) -> Option<(SeNtFn64, bool)> {
        if let Some(hit) = self.nt_table.get_tagged_l1(target, slot) {
            return Some(hit);
        }
        self.find_or_compile(target, slot)
    }

    /// 10112+: lookup with the caller's already-resolved ThreadL1
    /// (HP_JIT_L1_ONCE=1; no second l1_for/pthread_getspecific).
    #[inline(always)]
    pub(crate) unsafe fn nt_fast_lookup_at(
        &self,
        target: u64,
        l1: *mut crate::arena::ThreadL1,
        slot: *mut *mut core::ffi::c_void,
    ) -> Option<(SeNtFn64, bool)> {
        if let Some(hit) = self.nt_table.get_tagged_at(target, l1) {
            return Some(hit);
        }
        // Slow path (compile): keep the original slot semantics so a
        // post-compile hit lands in the same L1 the next lookup reads.
        self.find_or_compile(target, slot)
    }
    /// 10118 (HP_JIT_L1_EARLY=1): same lookup with the ThreadL1 entry
    /// already read early by `arena::l1_probe_early`; the generation
    /// check in `get_tagged_at_pre` still decides whether it is valid.
    #[inline(always)]
    pub(crate) unsafe fn nt_fast_lookup_at_pre(
        &self,
        target: u64,
        l1: *mut crate::arena::ThreadL1,
        slot: *mut *mut core::ffi::c_void,
        pre: (u64, usize),
    ) -> Option<(SeNtFn64, bool)> {
        if let Some(hit) = self.nt_table.get_tagged_at_pre(target, l1, pre) {
            return Some(hit);
        }
        self.find_or_compile(target, slot)
    }
    fn find_or_compile(
        &self,
        target: u64,
        slot: *mut *mut core::ffi::c_void,
    ) -> Option<(SeNtFn64, bool)> {
        if let Some(hit) = self.nt_table.get_tagged_l1(target, slot) {
            return Some(hit);
        }

        // Boot-latency fix: demand compilation used to run entirely under
        // compile_lock, so on a cold/invalidated cache every guest thread
        // queued behind one Cranelift compile at a time (the 5-10 min
        // first-boot / version-change stall; warm cache loads in ~1 s).
        // compile_one is pure (see its doc: fresh Cranelift Context, only
        // immutable OnceLock globals) and background precompilation already
        // relies on that, so demand now compiles OUTSIDE the lock too and
        // takes it only for the batch publish (memcpy + mprotect + insert).
        // Duplicate work is possible when two threads demand the same VA;
        // publish_batch_locked drops the loser and it reads the winner from
        // the table. Cache appends happen after publish, outside the lock,
        // winners only -- FUSE sync_data stalls never queue other threads.
        // Kill-switch: W64_JIT_DEMAND_PARALLEL=0 restores serial compiles.
        static PARALLEL: OnceLock<bool> = OnceLock::new();
        let parallel = *PARALLEL.get_or_init(|| {
            let on = std::env::var("W64_JIT_DEMAND_PARALLEL")
                .map(|v| v.trim() != "0")
                .unwrap_or(true);
            eprintln!("[jit] demand compile parallel={on} (W64_JIT_DEMAND_PARALLEL)");
            on
        });
        let _serial_guard = if parallel {
            None
        } else {
            Some(self.compile_lock.lock().unwrap())
        };
        struct DemandGuard<'a>(&'a AtomicU64);
        impl Drop for DemandGuard<'_> {
            fn drop(&mut self) {
                self.0.fetch_sub(1, Ordering::Relaxed);
            }
        }
        let active_now = self.demand_active.fetch_add(1, Ordering::Relaxed) + 1;
        self.demand_active_max
            .fetch_max(active_now, Ordering::Relaxed);
        let _demand_guard = DemandGuard(&self.demand_active);
        if let Some(hit) = self.nt_table.get_tagged_l1(target, slot) {
            return Some(hit);
        }

        // Clone the Arc so the images RwLock is not held across compilation.
        let pe = {
            let imgs = self.images.read().unwrap();
            Arc::clone(imgs.iter().find(|p| p.contains_code(target))?)
        };
        let has_eh = pe.is_eh_entry(target);

        let one = match compile_one(&pe, target, None) {
            Ok(o) => o,
            Err(CompileFail::Decode(e)) => {
                eprintln!("[jit] decode_err target=0x{target:x} err={e}");
                return None;
            }
            Err(CompileFail::Compile(e)) => {
                eprintln!("[jit] compile_err target=0x{target:x} err={e}");
                return None;
            }
            Err(CompileFail::Reloc(e)) => {
                eprintln!("[jit] reloc_err target=0x{target:x} err={e}");
                return None;
            }
            Err(CompileFail::TooBig) => return None,
        };
        let insns = one.insns;
        let demanded = one.staged;
        let patched_len = demanded.patched.len();

        // Staging batch publish (default) vs page-per-function emit_live.
        // The batch is filled speculatively with the next not-yet-compiled
        // `.pdata` neighbors of the demanded function, then flushed
        // immediately: the demanded function never waits for a future batch.
        let target_bytes = staging_target_bytes(self.arena.page_size());
        if target_bytes == 0 || patched_len >= target_bytes {
            // Kill-switch off, or the function already fills the target on
            // its own: publish under the lock (unless already holding it in
            // serial mode), re-checking for a concurrent winner first.
            let _guard = if parallel {
                let wait_start = Instant::now();
                let g = self.compile_lock.lock().unwrap();
                self.note_demand_lock_wait(wait_start);
                Some(g)
            } else {
                None
            };
            if let Some(hit) = self.nt_table.get_tagged_l1(target, slot) {
                return Some(hit);
            }
            let out = self.publish_live(target, has_eh, &demanded.patched, insns);
            drop(_guard);
            drop(_serial_guard);
            if out.is_some() {
                self.append_cache_winners(std::slice::from_ref(&demanded), &[true]);
            }
            return out;
        }

        // Placement accounting mirrors arena::entry_need (64 B for large
        // entries); pre-entry padding is <=48 B and inside the batch cap slack.
        let aligned = crate::arena::entry_need;
        let mut batch: Vec<StagedFn> = vec![demanded];
        let mut batch_bytes = aligned(batch[0].patched.len());
        let spec_start = Instant::now();
        let active_at_spec = self.demand_active.load(Ordering::Relaxed);
        let spec_budget = spec_budget_ms(active_at_spec, staging_spec_base_ms());
        if spec_budget == 0 {
            self.staging_spec_skipped_burst
                .fetch_add(1, Ordering::Relaxed);
        }
        let mut spec_insns = 0usize;
        let mut scanned = 0usize;
        // First `.pdata` entry strictly after the demanded VA; ranges are
        // sorted and non-overlapping, so these are distinct functions.
        let start_idx = pe.pdata.partition_point(|&(lo, _)| lo <= target);
        for &(va, _hi) in pe.pdata.iter().skip(start_idx) {
            if batch.len() >= STAGING_MAX_FUNCS
                || batch_bytes >= target_bytes
                || scanned >= STAGING_MAX_SCAN
                || spec_start.elapsed().as_millis() >= spec_budget
            {
                break;
            }
            scanned += 1;
            if va == target || self.nt_table.contains_quiet(va) {
                continue;
            }
            let Ok(one) = compile_one(&pe, va, Some(STAGING_MAX_SPEC_ONE_INSNS)) else {
                continue;
            };
            if spec_insns + one.insns > STAGING_MAX_SPEC_INSNS {
                continue;
            }
            spec_insns += one.insns;
            batch_bytes += aligned(one.staged.patched.len());
            batch.push(one.staged);
        }

        // Publish under compile_lock only (in serial mode the guard is
        // already held for the whole compile, the old behavior). No table
        // entry points into a page in transition: insert_tagged runs only
        // after emit_batch's RX flip, so lock-free lookup sees either
        // nothing or a complete executable pointer.
        let ptrs = {
            let _guard = if parallel {
                let wait_start = Instant::now();
                let g = self.compile_lock.lock().unwrap();
                self.note_demand_lock_wait(wait_start);
                Some(g)
            } else {
                None
            };
            match self.publish_batch_locked(&batch) {
                Ok(p) => p,
                Err(e) => {
                    eprintln!(
                        "[jit] staging emit_batch failed target=0x{target:x} batch={} err={e}; falling back to emit_live",
                        batch.len()
                    );
                    if let Some(hit) = self.nt_table.get_tagged_l1(target, slot) {
                        return Some(hit);
                    }
                    let out = self.publish_live(target, has_eh, &batch[0].patched, insns);
                    drop(_guard);
                    drop(_serial_guard);
                    if out.is_some() {
                        self.append_cache_winners(std::slice::from_ref(&batch[0]), &[true]);
                    }
                    return out;
                }
            }
        };
        drop(_serial_guard);

        // Persist winners (demanded + speculative neighbors) in the
        // unchanged cache format, now that they are published. Losers of a
        // duplicate-compile race append nothing.
        let winners: Vec<bool> = ptrs.iter().map(|p| p.is_some()).collect();
        self.append_cache_winners(&batch, &winners);

        let published = ptrs.iter().filter(|p| p.is_some()).count() as u64;
        let page = self.arena.page_size() as u64;
        let live_pages: u64 = batch
            .iter()
            .zip(ptrs.iter())
            .filter(|(_, p)| p.is_some())
            .map(|(f, _)| (f.patched.len() as u64 + page - 1) / page)
            .sum();
        let packed_bytes: usize = batch
            .iter()
            .zip(ptrs.iter())
            .filter(|(_, p)| p.is_some())
            .map(|(f, _)| aligned(f.patched.len()))
            .sum();
        let packed_pages = (packed_bytes as u64 + page - 1) / page;
        self.staging_batches.fetch_add(1, Ordering::Relaxed);
        self.staging_funcs
            .fetch_add(published, Ordering::Relaxed);
        self.staging_spec_funcs
            .fetch_add(published.saturating_sub(u64::from(ptrs[0].is_some())), Ordering::Relaxed);
        self.staging_bytes
            .fetch_add(packed_bytes as u64, Ordering::Relaxed);
        self.staging_pages_saved_est.fetch_add(
            live_pages.saturating_sub(packed_pages),
            Ordering::Relaxed,
        );
        let prev = self
            .compiled_count
            .fetch_add(published, Ordering::Relaxed);
        let n = prev + published;
        if published > 0 && (n <= 8 || prev == 0 || prev.leading_zeros() != n.leading_zeros()) {
            eprintln!(
                "[jit] compiled count={n} target=0x{target:x} insns={} bytes={} eh={} staging_batches={} staging_funcs={} staging_spec={} staging_bytes={} staging_pages_saved_est={} demand_lock_wait_max_ms={:.2} demand_active_max={} spec_skipped_burst={}",
                insns,
                batch[0].patched.len(),
                has_eh as u8,
                self.staging_batches.load(Ordering::Relaxed),
                self.staging_funcs.load(Ordering::Relaxed),
                self.staging_spec_funcs.load(Ordering::Relaxed),
                self.staging_bytes.load(Ordering::Relaxed),
                self.staging_pages_saved_est.load(Ordering::Relaxed),
                self.demand_lock_wait_max_us.load(Ordering::Relaxed) as f64 / 1000.0,
                self.demand_active_max.load(Ordering::Relaxed),
                self.staging_spec_skipped_burst.load(Ordering::Relaxed),
            );
        }
        match ptrs[0] {
            Some(ptr) => {
                let func: SeNtFn64 = unsafe { core::mem::transmute(ptr) };
                Some((func, has_eh))
            }
            // A concurrent compile of the same VA won; use its entry.
            None => self.nt_table.get_tagged_l1(target, slot),
        }
    }

    fn note_demand_lock_wait(&self, start: Instant) {
        let wait_us = start.elapsed().as_micros() as u64;
        self.demand_lock_wait_total_us
            .fetch_add(wait_us, Ordering::Relaxed);
        self.demand_lock_wait_max_us
            .fetch_max(wait_us, Ordering::Relaxed);
        if wait_us > 5000 {
            self.demand_lock_wait_over5ms
                .fetch_add(1, Ordering::Relaxed);
        }
    }

    /// Append disk-cache records for publish winners only. Caller must NOT
    /// hold compile_lock: append may sync_data on FUSE storage.
    fn append_cache_winners(&self, batch: &[StagedFn], winners: &[bool]) -> usize {
        let mut failed = 0usize;
        if let Ok(cache_guard) = self.cache.read() {
            if let Some(ref dc) = *cache_guard {
                for (f, winner) in batch.iter().zip(winners.iter()) {
                    if *winner {
                        if let Some(comp) = &f.unpatched {
                            if !dc.append(f.va, if f.has_eh { FLAG_EH } else { 0 }, comp) {
                                failed += 1;
                            }
                        }
                    }
                }
            } else {
                failed = winners.iter().filter(|&&w| w).count();
            }
        } else {
            failed = winners.iter().filter(|&&w| w).count();
        }
        failed
    }

    /// Publish a staged batch. Caller must hold compile_lock. Functions
    /// already in the table (a concurrent demand/background compile won
    /// the race) are dropped and reported as None; the rest are packed
    /// via emit_batch and inserted only after the RX flip, so lock-free
    /// lookup sees either nothing or a complete executable pointer.
    /// Returns one slot per input function, in order.
    pub(crate) fn publish_batch_locked(
        &self,
        batch: &[StagedFn],
    ) -> Result<Vec<Option<*const u8>>, String> {
        let mut out: Vec<Option<*const u8>> = vec![None; batch.len()];
        let winner_idx: Vec<usize> = batch
            .iter()
            .enumerate()
            .filter(|(_, f)| !self.nt_table.contains_quiet(f.va))
            .map(|(i, _)| i)
            .collect();
        if winner_idx.is_empty() {
            return Ok(out);
        }
        let slices: Vec<&[u8]> = winner_idx
            .iter()
            .map(|&i| batch[i].patched.as_slice())
            .collect();
        let ptrs = self.arena.emit_batch(&slices)?;
        for (&i, ptr) in winner_idx.iter().zip(ptrs.iter()) {
            let f = &batch[i];
            let func: SeNtFn64 = unsafe { core::mem::transmute(*ptr) };
            self.nt_table.insert_tagged(f.va, func, f.has_eh);
            out[i] = Some(*ptr);
        }
        Ok(out)
    }

    /// Background-precompile publish: take compile_lock only for the
    /// batch publish (memcpy + mprotect + insert, sub-ms for <=128 KiB),
    /// then append cache records for the winners AFTER releasing it, so
    /// FUSE I/O never sits on the demand path. Only the winner appends:
    /// a demand that arrives after publish finds the table entry and does
    /// not append a duplicate. Crash between publish and append only
    /// loses the record (recompiled next boot). Returns
    /// (published, dup_dropped, published_bytes, publish_lock_hold_us,
    /// cache_append_failed).
    pub(crate) fn publish_precompiled(
        &self,
        batch: Vec<StagedFn>,
    ) -> Result<(usize, usize, u64, u64, usize), String> {
        let (ptrs, hold_us) = {
            let _guard = self.compile_lock.lock().unwrap();
            let start = Instant::now();
            let ptrs = self.publish_batch_locked(&batch)?;
            (ptrs, start.elapsed().as_micros() as u64)
        };
        let mut published = 0usize;
        let mut bytes = 0u64;
        let winners: Vec<bool> = ptrs.iter().map(|p| p.is_some()).collect();
        let cache_failed = self.append_cache_winners(&batch, &winners);
        for (f, ptr) in batch.iter().zip(ptrs.iter()) {
            if ptr.is_some() {
                published += 1;
                bytes += f.patched.len() as u64;
            }
        }
        Ok((published, batch.len() - published, bytes, hold_us, cache_failed))
    }

    /// Old page-per-function publish, kept as kill-switch/fallback path.
    /// Concurrent-safe W^X emit: never toggles PROT_EXEC off any page with
    /// live code (emit_live always starts on an unused page).
    fn publish_live(
        &self,
        target: u64,
        has_eh: bool,
        patched: &[u8],
        insns: usize,
    ) -> Option<(SeNtFn64, bool)> {
        let ptr = match self.arena.emit_live(patched) {
            Ok(p) => p,
            Err(e) => {
                eprintln!("[jit] arena_err target=0x{target:x} err={e}");
                return None;
            }
        };
        let func: SeNtFn64 = unsafe { core::mem::transmute(ptr) };
        self.nt_table.insert_tagged(target, func, has_eh);
        let n = self.compiled_count.fetch_add(1, Ordering::Relaxed) + 1;
        if n <= 8 || (n & (n - 1)) == 0 {
            eprintln!(
                "[jit] compiled count={n} target=0x{target:x} insns={insns} bytes={} eh={}",
                patched.len(),
                has_eh as u8
            );
        }
        Some((func, has_eh))
    }
}

static ENGINE: OnceLock<JitEngine> = OnceLock::new();

fn engine() -> &'static JitEngine {
    ENGINE.get_or_init(JitEngine::new)
}

/// 10116 (secao 27): lookup through the per-thread cached engine
/// pointer (same table as nt_fast_lookup_global_at, no OnceLock load).
#[inline(always)]
pub(crate) unsafe fn nt_fast_lookup_engine_at(
    eng: *const JitEngine,
    entry: u64,
    l1: *mut crate::arena::ThreadL1,
    slot: *mut *mut core::ffi::c_void,
) -> Option<(SeNtFn64, bool)> {
    (*eng).nt_fast_lookup_at(entry, l1, slot)
}
/// 10118 (HP_JIT_L1_EARLY=1): lookup through the cached engine pointer
/// with the ThreadL1 entry pair already read early (validated by gen).
#[inline(always)]
pub(crate) unsafe fn nt_fast_lookup_engine_at_pre(
    eng: *const JitEngine,
    entry: u64,
    l1: *mut crate::arena::ThreadL1,
    slot: *mut *mut core::ffi::c_void,
    pre: (u64, usize),
) -> Option<(SeNtFn64, bool)> {
    (*eng).nt_fast_lookup_at_pre(entry, l1, slot, pre)
}
/// 10116 (secao 27): raw engine pointer for the per-thread hot config
/// (arena::ThreadL1.hot_engine). ENGINE is a OnceLock that is never
/// reset, so the pointer is valid for the whole process.
#[inline(always)]
pub(crate) fn engine_ptr() -> *const JitEngine {
    engine() as *const JitEngine
}

#[inline(always)]
pub(crate) fn nt_fast_lookup_global(
    entry: u64,
    slot: *mut *mut core::ffi::c_void,
) -> Option<(SeNtFn64, bool)> {
    engine().nt_fast_lookup(entry, slot)
}

/// 10112+: lookup using the caller's ThreadL1 (HP_JIT_L1_ONCE=1).
#[inline(always)]
pub(crate) unsafe fn nt_fast_lookup_global_at(
    entry: u64,
    l1: *mut crate::arena::ThreadL1,
    slot: *mut *mut core::ffi::c_void,
) -> Option<(SeNtFn64, bool)> {
    engine().nt_fast_lookup_at(entry, l1, slot)
}
/// 10112+: true when HP_JIT_L1_ONCE=1 is on and the direct-link site
/// cache is off. The combined flag lives in arena::l1_once_active
/// (single OnceLock, one load per call).
#[inline(always)]
pub(crate) fn l1_once_active() -> bool {
    // Single OnceLock load (arena::l1_once_active combines both flags).
    crate::arena::l1_once_active()
}
/// 10105: slot pointer for a SeCpu (null cpu = TLS fallback).
#[inline(always)]
pub(crate) unsafe fn l1_slot(c: *mut SeCpu) -> *mut *mut core::ffi::c_void {
    if c.is_null() {
        core::ptr::null_mut()
    } else {
        core::ptr::addr_of_mut!((*c).l1_cache)
    }
}

/// Constant-target CALL fast path: TLS direct-link site cache first,
/// then the normal lookup/compile, publishing the site on success.
#[inline(always)]
pub(crate) fn nt_direct_lookup_global(
    resume_pc: u64,
    target: u64,
    slot: *mut *mut core::ffi::c_void,
) -> Option<(SeNtFn64, bool)> {
    let eng = engine();
    if let Some(hit) = eng.nt_table.get_direct_link_l1(resume_pc, target, slot) {
        return Some(hit);
    }
    let hit = eng.nt_fast_lookup(target, slot)?;
    eng.nt_table
        .publish_direct_link_l1(resume_pc, target, hit.0, hit.1, slot);
    Some(hit)
}

// ============================================================================
// Clean-room C ABI (`runtime/src/w64_jit.h`)
// ============================================================================

#[no_mangle]
pub unsafe extern "C" fn w64_jit_lookup_host_pc(host_pc: usize, off_out: *mut usize) -> u64 {
    if let Some(eng) = ENGINE.get() {
        let (va, off) = eng.nt_table.lookup_host_pc(host_pc);
        if !off_out.is_null() {
            *off_out = off;
        }
        return va;
    }
    0
}

/// Guest sampling profiler (HP_GUEST_SAMPLE): snapshot the
/// compiled-code map as interleaved (host_ptr, guest_va) pairs.
/// Returns total occupied entries (may exceed cap_pairs).
/// See CodeTable::snapshot_code_map for the consistency contract.
#[no_mangle]
pub unsafe extern "C" fn w64_jit_snapshot_code_map(pairs: *mut u64, cap_pairs: usize) -> usize {
    if pairs.is_null() || cap_pairs == 0 {
        return 0;
    }
    if let Some(eng) = ENGINE.get() {
        let slice = std::slice::from_raw_parts_mut(pairs, cap_pairs * 2);
        return eng.nt_table.snapshot_code_map(slice);
    }
    0
}

#[no_mangle]
pub extern "C" fn w64_jit_lookup_stats(hits_out: *mut u64, miss_out: *mut u64, slow_out: *mut u64) {
    if let Some(eng) = ENGINE.get() {
        let (hits, miss, slow) = eng.nt_table.lookup_stats();
        unsafe {
            if !hits_out.is_null() {
                *hits_out = hits;
            }
            if !miss_out.is_null() {
                *miss_out = miss;
            }
            if !slow_out.is_null() {
                *slow_out = slow;
            }
        }
    }
}

/// 10119: l1_slow lookups that reached the global fallback Mutex and the
/// thread-time (ns) spent there. Separate FFI so the 3-arg lookup ABI
/// stays unchanged; weak-called from core.c `[sys]` (l1fb=).
#[no_mangle]
pub extern "C" fn w64_jit_slow_fallback_stats(calls_out: *mut u64, ns_out: *mut u64) {
    if let Some(eng) = ENGINE.get() {
        let (calls, ns) = eng.nt_table.slow_fallback_stats();
        unsafe {
            if !calls_out.is_null() {
                *calls_out = calls;
            }
            if !ns_out.is_null() {
                *ns_out = ns;
            }
        }
    }
}
/// 10119 (HP_JIT_L1_PROBE=1, diagnostic): cumulative classification of
/// the L1 misses seen with the probe on, out = [n, conf, empty, vic,
/// vic16, gen]. All zero unless the probe ran; weak-called from core.c
/// `[sys]` (l1p=), so the lookup ABI is unchanged.
#[no_mangle]
pub extern "C" fn w64_jit_l1_probe_stats(out: *mut u64) {
    if out.is_null() {
        return;
    }
    if let Some(eng) = ENGINE.get() {
        let st = eng.nt_table.l1_probe_stats();
        unsafe {
            for (i, v) in st.iter().enumerate() {
                *out.add(i) = *v;
            }
        }
    }
}
#[no_mangle]
pub unsafe extern "C" fn w64_jit_set_eh_hook(eh_call_fn: *mut c_void) {
    memory::EH_CALL_HOOK.store(eh_call_fn, Ordering::Release);
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_init(
    image_base: u64,
    image_bytes: *const u8,
    image_size: usize,
    cache_dir: *const c_char,
) -> i32 {
    if image_bytes.is_null() || image_size == 0 {
        return -1;
    }
    let eng = engine();
    let init_start = Instant::now();
    let pe = MappedPe::from_memory(image_base, image_bytes, image_size);
    let pdata_ms = init_start.elapsed().as_millis();
    let pe_slice = core::slice::from_raw_parts(image_bytes, image_size);
    /* Hash the first executable (.text) section only so runtime IAT patching with
     * host ASLR data-import addresses never invalidates the persistent disk cache. */
    let mut hash_slice = pe_slice;
    if pe_slice.len() >= 0x40 {
        let pe_off = u32::from_le_bytes([pe_slice[0x3c], pe_slice[0x3d], pe_slice[0x3e], pe_slice[0x3f]]) as usize;
        if pe_off + 24 <= pe_slice.len() {
            let nsecs = u16::from_le_bytes([pe_slice[pe_off + 6], pe_slice[pe_off + 7]]) as usize;
            let opt_sz = u16::from_le_bytes([pe_slice[pe_off + 20], pe_slice[pe_off + 21]]) as usize;
            let sec_base = pe_off + 24 + opt_sz;
            for i in 0..nsecs {
                let so = sec_base + i * 40;
                if so + 40 > pe_slice.len() { break; }
                let ch = u32::from_le_bytes([pe_slice[so + 36], pe_slice[so + 37], pe_slice[so + 38], pe_slice[so + 39]]);
                if (ch & 0x2000_0000) != 0 {
                    let vs = u32::from_le_bytes([pe_slice[so + 8], pe_slice[so + 9], pe_slice[so + 10], pe_slice[so + 11]]) as usize;
                    let va = u32::from_le_bytes([pe_slice[so + 12], pe_slice[so + 13], pe_slice[so + 14], pe_slice[so + 15]]) as usize;
                    let end = va.saturating_add(vs).min(pe_slice.len());
                    if end > va {
                        hash_slice = &pe_slice[va..end];
                        break;
                    }
                }
            }
        }
    }
    let sha_start = Instant::now();
    let hash_bytes = hash_slice.len();
    let pe_sha16 = sha256::sha256_hex_prefix(hash_slice, 8);
    let sha_ms = sha_start.elapsed().as_millis();

    eng.nt_table.clear();
    // Invalidate any precompile workers from a previous init.
    let pre_gen = eng.pre_gen.fetch_add(1, Ordering::Relaxed) + 1;
    let cache_dir_str = if !cache_dir.is_null() {
        CStr::from_ptr(cache_dir).to_str().unwrap_or("")
    } else {
        ""
    };
    let cache_start = Instant::now();
    let (dc, loaded) = DiskCache::open_and_load(
        cache_dir_str,
        &pe_sha16,
        image_size as u64,
        &eng.arena,
        &eng.nt_table,
    );
    let cache_ms = cache_start.elapsed().as_millis();
    eng.cache_loaded_count.store(loaded as u64, Ordering::Relaxed);
    let cache_path = dc.as_ref().map(|c| c.path().clone());
    *eng.cache.write().unwrap() = dc;

    eprintln!(
        "[jit] init base=0x{:x} size=0x{:x} code=0x{:x}..0x{:x} pdata={} eh={} cached={} sha16={}",
        pe.base,
        pe.size,
        pe.code_lo,
        pe.code_hi,
        pe.pdata.len(),
        pe.eh_funcs.len(),
        loaded,
        pe_sha16
    );
    eprintln!(
        "[boot] jit_init pdata_ms={pdata_ms} sha_ms={sha_ms} hash_bytes={hash_bytes} cache_load_ms={cache_ms} cached={loaded} total_ms={}",
        init_start.elapsed().as_millis()
    );
    let pe = Arc::new(pe);
    {
        let mut imgs = eng.images.write().unwrap();
        imgs.clear();
        imgs.push(Arc::clone(&pe));
    }
    // 0.4.6: background precompilation of the stale-cache demand manifest.
    // Auto-gated inside (warm cache / no manifest / kill-switch = zero
    // threads, one log line). Spawned before the game entry so the work
    // overlaps the rest of load + loading screens on little cores.
    precompile::maybe_spawn(
        eng,
        pe,
        cache_dir_str.to_string(),
        cache_path,
        pe_sha16,
        image_size as u64,
        loaded,
        pre_gen,
    );
    0
}

/// Phase signal for background precompilation duty-cycle, fed by the
/// Android cache-save thread (presents count + paused flag, ~every 2 s
/// for the first 600 s, plus immediately on background/foreground).
#[no_mangle]
pub extern "C" fn w64_jit_precompile_note(presents: u64, paused: i32) {
    precompile::note(presents, paused != 0);
}

#[no_mangle]
pub extern "C" fn w64_jit_cache_sync() {
    if let Some(eng) = ENGINE.get() {
        if let Ok(cache_guard) = eng.cache.read() {
            if let Some(ref dc) = *cache_guard {
                dc.sync();
            }
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_add_image(
    image_base: u64,
    image_bytes: *const u8,
    image_size: usize,
) -> i32 {
    if image_bytes.is_null() || image_size == 0 {
        return -1;
    }
    let eng = engine();
    let init_start = Instant::now();
    let pe = MappedPe::from_memory(image_base, image_bytes, image_size);
    let pdata_ms = init_start.elapsed().as_millis();
    eprintln!(
        "[jit] add_image base=0x{:x} size=0x{:x} code=0x{:x}..0x{:x} pdata={} eh={}",
        pe.base,
        pe.size,
        pe.code_lo,
        pe.code_hi,
        pe.pdata.len(),
        pe.eh_funcs.len()
    );
    eng.images.write().unwrap().push(Arc::new(pe));
    0
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_call(c: *mut SeCpu, mut target: u64) -> i32 {
    if c.is_null() {
        return SE_TARGET;
    }
    let eng = engine();
    // 10112+: with HP_JIT_L1_ONCE=1 the ThreadL1 is resolved once for the
    // whole entry loop (tail hops included) instead of once per hop.
    let l1_once = l1_once_active();
    let l1 = if l1_once { crate::arena::l1_for(l1_slot(c)) } else { core::ptr::null_mut() };
    loop {
        let hit = if l1_once {
            eng.nt_fast_lookup_at(target, l1, l1_slot(c))
        } else {
            eng.nt_fast_lookup(target, l1_slot(c))
        };
        let Some((func, has_eh)) = hit else {
            if let Some(disp) = (*c).dispatch {
                return disp(c, target);
            }
            (*c).rip = target;
            (*c).error = SE_TARGET;
            return SE_TARGET;
        };
        let rc = memory::invoke_jit(c, target, func, has_eh);
        if rc == SE_TAIL_PENDING && (*c).error == SE_OK {
            target = (*c).rip;
            continue;
        }
        return rc;
    }
}

/// Direct continuation entry (skips EH push since caller's landing pad is already active).
#[no_mangle]
pub unsafe extern "C" fn w64_jit_call_raw(c: *mut SeCpu, mut target: u64) -> i32 {
    if c.is_null() {
        return SE_TARGET;
    }
    let eng = engine();
    let l1_once = l1_once_active();
    let l1 = if l1_once { crate::arena::l1_for(l1_slot(c)) } else { core::ptr::null_mut() };
    let first = if l1_once {
        eng.nt_fast_lookup_at(target, l1, l1_slot(c))
    } else {
        eng.nt_fast_lookup(target, l1_slot(c))
    };
    let Some((func, _)) = first else {
        (*c).rip = target;
        (*c).error = SE_TARGET;
        return SE_TARGET;
    };
    let mut rc = func(c);
    while rc == SE_TAIL_PENDING && (*c).error == SE_OK {
        target = (*c).rip;
        let next = if l1_once {
            eng.nt_fast_lookup_at(target, l1, l1_slot(c))
        } else {
            eng.nt_fast_lookup(target, l1_slot(c))
        };
        let Some((f2, eh2)) = next else {
            if let Some(disp) = (*c).dispatch {
                return disp(c, target);
            }
            (*c).rip = target;
            (*c).error = SE_TARGET;
            return SE_TARGET;
        };
        rc = memory::invoke_jit(c, target, f2, eh2);
    }
    rc
}

/// Deep JIT telemetry for the `[sys]` runtime.log line (jit-deep).
/// `out` must hold 9 u64: [0]=direct-link hits [1]=direct-link misses
/// [2]=direct-link publishes [3]=tail-chain hops [4]=flag writes total
/// [5]=flag writes proven dead [6]=compiles (all paths) [7]=compile
/// microseconds total [8]=direct CALL helper entries. L1 hit rate stays
/// in w64_jit_lookup_stats; cache-loaded count in w64_jit_stats.
#[no_mangle]
pub extern "C" fn w64_jit_deep_stats(out: *mut u64) {
    if out.is_null() {
        return;
    }
    let eng = engine();
    let (lh, lm, lp) = eng.nt_table.link_stats();
    let (ft, fd) = lower::flag_dead_stats();
    let vals = [
        lh,
        lm,
        lp,
        memory::tail_hops(),
        ft,
        fd,
        COMPILE_COUNT_ALL.load(Ordering::Relaxed),
        COMPILE_US_TOTAL.load(Ordering::Relaxed),
        memory::direct_calls(),
    ];
    unsafe {
        core::ptr::copy_nonoverlapping(vals.as_ptr(), out, vals.len());
    }
}

/// Compile-time PAUSE telemetry for `[sys]` without changing the 9-element ABI
/// of `w64_jit_deep_stats`. Writes lowered PAUSE site count and the subset
/// whose `fence()` (`DMB ISH`) was skipped under `HP_JIT_PAUSE=nop`.
#[no_mangle]
pub extern "C" fn w64_jit_pause_stats(sites_out: *mut u64, skipped_out: *mut u64) {
    let (sites, skipped) = lower::pause_stats();
    if !sites_out.is_null() {
        unsafe { *sites_out = sites; }
    }
    if !skipped_out.is_null() {
        unsafe { *skipped_out = skipped; }
    }
}

/// Compile-time TSO RMW alignment telemetry for `[sys]` without changing the
/// 9-element ABI of `w64_jit_deep_stats`. Writes emitted alignment branches
/// and the subset of non-LOCK RMW sites merged under `HP_JIT_TSO_RMW=merge`.
#[no_mangle]
pub extern "C" fn w64_jit_tso_align_stats(align_br_out: *mut u64, rmw_merged_out: *mut u64) {
    let (align_br, rmw_merged) = lower::tso_align_stats();
    if !align_br_out.is_null() {
        unsafe { *align_br_out = align_br; }
    }
    if !rmw_merged_out.is_null() {
        unsafe { *rmw_merged_out = rmw_merged; }
    }
}

#[no_mangle]
pub extern "C" fn w64_jit_stats(compiled_out: *mut u64, cached_out: *mut u64) {
    let eng = engine();
    if !compiled_out.is_null() {
        unsafe { *compiled_out = eng.compiled_count.load(Ordering::Relaxed); }
    }
    if !cached_out.is_null() {
        unsafe { *cached_out = eng.cache_loaded_count.load(Ordering::Relaxed); }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::HashSet;

    fn synthetic_pe() -> MappedPe {
        // Four tiny x86-64 leaf/call functions at 0x1000..0x1040.
        let mut img = vec![0xCCu8; 0x2000];
        let put = |img: &mut Vec<u8>, off: usize, bytes: &[u8]| {
            img[off..off + bytes.len()].copy_from_slice(bytes);
        };
        put(&mut img, 0x1000, &[0x48, 0x89, 0xD8, 0xC3]); // mov rax,rbx; ret
        put(&mut img, 0x1010, &[0x89, 0xF8, 0x01, 0xD8, 0xC3]); // mov eax,edi; add eax,ebx; ret
        put(&mut img, 0x1020, &[0xE8, 0xDB, 0xFF, 0xFF, 0xFF, 0xC3]); // call 0x1000; ret
        put(&mut img, 0x1030, &[0x0F, 0x28, 0xC1, 0xC3]); // movaps xmm0,xmm1; ret
        let leaked: &'static [u8] = Box::leak(img.into_boxed_slice());
        let base = 0x1_4000_0000u64;
        MappedPe {
            base,
            bytes: leaked.as_ptr(),
            size: leaked.len(),
            pdata: vec![
                (base + 0x1000, base + 0x1010),
                (base + 0x1010, base + 0x1020),
                (base + 0x1020, base + 0x1030),
                (base + 0x1030, base + 0x1040),
            ],
            eh_funcs: HashSet::new(),
            ro_ranges: vec![(base + 0x1000, base + 0x1040)],
            code_lo: base + 0x1000,
            code_hi: base + 0x1040,
        }
    }

    #[test]
    fn spec_budget_gates_under_demand_burst() {
        assert_eq!(spec_budget_ms(0, 3), 3);
        assert_eq!(spec_budget_ms(1, 3), 3);
        assert_eq!(spec_budget_ms(2, 3), 1);
        assert_eq!(spec_budget_ms(3, 3), 0);
        assert_eq!(spec_budget_ms(8, 3), 0);
        assert_eq!(spec_budget_ms(1, 0), 0);
    }

    #[test]
    fn compile_one_parallel_is_byte_identical_to_serial() {
        // The precompile safety premise: compile_one is pure and may run
        // on background threads concurrently with demand compilation.
        let pe = synthetic_pe();
        let vas: Vec<u64> = (0..4).map(|i| pe.base + 0x1000 + i * 0x10).collect();
        let serial: Vec<(Vec<u8>, Vec<u8>, Vec<(u32, u16)>)> = vas
            .iter()
            .map(|&va| {
                let one = compile_one(&pe, va, None).ok().expect("serial compile");
                let unpatched = one.staged.unpatched.expect("unpatched kept");
                (one.staged.patched, unpatched.bytes, unpatched.relocs)
            })
            .collect();
        for _round in 0..8 {
            let parallel: Vec<(Vec<u8>, Vec<u8>, Vec<(u32, u16)>)> =
                std::thread::scope(|scope| {
                    let pe_ref = &pe;
                    let handles: Vec<_> = vas
                        .iter()
                        .map(|&va| {
                            scope.spawn(move || {
                                let one =
                                    compile_one(pe_ref, va, None).ok().expect("parallel compile");
                                let unpatched = one.staged.unpatched.expect("unpatched kept");
                                (one.staged.patched, unpatched.bytes, unpatched.relocs)
                            })
                        })
                        .collect();
                    handles.into_iter().map(|h| h.join().unwrap()).collect()
                });
            assert_eq!(parallel, serial);
        }
    }

    #[test]
    fn concurrent_precompile_publish_same_va_wins_once() {
        // Demand/background race on one VA: exactly one publish wins, the
        // loser is dup_dropped, and exactly one cache record is appended.
        let pe = synthetic_pe();
        let va = pe.base + 0x1000;
        let dir = std::env::temp_dir().join(format!("re2_pre_pub_test_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let eng = JitEngine::new();
        let sha16 = "0123456789abcdef";
        let (dc, loaded) = DiskCache::open_and_load(
            dir.to_str().unwrap(),
            sha16,
            pe.size as u64,
            &eng.arena,
            &eng.nt_table,
        );
        assert_eq!(loaded, 0);
        let cache_path = dc.as_ref().unwrap().path().clone();
        *eng.cache.write().unwrap() = dc;

        let mk_batch = || {
            vec![compile_one(&pe, va, None).ok().expect("compile").staged]
        };
        let (r1, r2) = std::thread::scope(|scope| {
            let a = scope.spawn(|| eng.publish_precompiled(mk_batch()));
            let b = scope.spawn(|| eng.publish_precompiled(mk_batch()));
            (a.join().unwrap(), b.join().unwrap())
        });
        let (p1, d1, _, _, _) = r1.expect("publish a");
        let (p2, d2, _, _, _) = r2.expect("publish b");
        assert_eq!(p1 + p2, 1, "exactly one winner");
        assert_eq!(d1 + d2, 1, "exactly one dup dropped");
        assert!(eng.nt_table.contains_quiet(va));
        if let Ok(guard) = eng.cache.read() {
            if let Some(dc) = &*guard {
                dc.sync();
            }
        }
        let (_, vas) = crate::cache::stale_manifest(
            &dir,
            sha16,
            pe.size as u64,
            std::path::Path::new("/nonexistent-exclude"),
            pe.code_lo,
            pe.code_hi,
        )
        .expect("manifest over written cache");
        assert_eq!(vas, vec![va], "exactly one appended record");
        assert!(cache_path.exists());
        let _ = std::fs::remove_dir_all(&dir);
    }
}
