//! W^X executable code arena (Android 10-15 SELinux & 16 KiB page safe) +
//! lock-free compiled-function lookup table.

use crate::cpu::SeNtFn64;
use std::collections::HashMap;
use std::ptr;
use std::sync::atomic::{AtomicPtr, AtomicU64, Ordering};
use std::sync::Mutex;
use std::time::Instant;

const CACHE_SLOTS: usize = 1 << 19; // 524,288 slots (~8 MiB, holds full 314k-function RE2 AOT bundle)
const CACHE_MASK: usize = CACHE_SLOTS - 1;
const L1_SLOTS: usize = 4096; // 64 KiB per-thread direct-mapped L1d cache
const L1_MASK: usize = L1_SLOTS - 1;
/// Direct-link call-site cache (jit-deep): per-thread, keyed by the guest
/// resume PC of a constant-target CALL site (unique per call instruction)
/// and validated against its constant target. This is the safe form of
/// "direct block linking" for this architecture: the Cranelift code bytes
/// carry no patchable call-site metadata (only Abs8 helper relocs) and
/// live pages are sealed RX with other threads executing in them, so an
/// in-place ARM64 B/BL patch would need a backend rewrite + thread
/// quiesce. A TLS site cache gives the monomorphic fast path with zero
/// atomics, zero W^X flips and no EH/call-depth bypass: the helper still
/// owns stack push, call_depth, EH hook and tail-chain semantics.
/// Kill-switch: W64_JIT_DIRECT_LINK=0.
const LINK_SLOTS: usize = 1024;
const LINK_MASK: usize = LINK_SLOTS - 1;
/// 10119 (HP_JIT_L1_PROBE=1, diagnostic opt-in): size of the per-thread
/// ring of keys evicted from the direct-mapped L1. Only written while
/// the probe flag is on; the ring is what lets the `[sys]` dump say how
/// many L1 misses were a target this thread itself evicted recently (a
/// conflict that a 2-way L1 would have kept).
const PROBE_RING: usize = 64;

fn direct_link_enabled() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| {
        // Suspect isolation: direct-link is jit-deep; off unless W64_JIT_DEEP=1
        // (see lower::jit_deep_enabled) and not explicitly disabled.
        let on = crate::lower::jit_deep_enabled()
            && std::env::var("W64_JIT_DIRECT_LINK")
                .map(|v| v.trim() != "0")
                .unwrap_or(true);
        eprintln!("[jit] direct-link site cache {} (W64_JIT_DIRECT_LINK)", if on { "on" } else { "off" });
        on
    })
}
const CHUNK_SIZE: usize = 4 * 1024 * 1024; // 4 MiB W^X slabs

/// Entry alignment policy (jit-deep): every entry keeps the historical
/// 16-byte alignment; large entries (>= 1 KiB, the ones whose hot loop
/// almost certainly lives in the first cache lines and which dominate
/// iTLB/icache footprint) start on a 64-byte cache-line boundary so the
/// entry/prologue never straddles two lines. Placement only: generated
/// bytes and the disk-cache format are unchanged, so an existing cache
/// (embedded or mutable) loads identically and just lands aligned.
pub const HOT_ENTRY_ALIGN: usize = 64;
pub const HOT_ENTRY_MIN_BYTES: usize = 1024;

#[inline]
pub fn entry_align(len: usize) -> usize {
    if len >= HOT_ENTRY_MIN_BYTES { HOT_ENTRY_ALIGN } else { 16 }
}

#[inline]
pub fn align_up(n: usize, align: usize) -> usize {
    (n + align - 1) & !(align - 1)
}

/// Bytes an entry occupies in a packed batch, excluding any alignment
/// padding *before* it (see `aligned_offset`).
#[inline]
pub fn entry_need(len: usize) -> usize {
    align_up(len, entry_align(len))
}

/// Offset at which an entry of `len` bytes may start at/after `cursor`.
#[inline]
pub fn aligned_offset(cursor: usize, len: usize) -> usize {
    align_up(cursor, entry_align(len))
}

#[repr(align(64))]
pub(crate) struct ThreadL1 {
    gen: u64,
    entries: [(u64, usize); L1_SLOTS],
    /// (resume_pc, target, tagged fn) direct-link entries; same gen
    /// invalidation as `entries` (cleared together on re-init).
    link_entries: [(u64, u64, usize); LINK_SLOTS],
    link_hits_pending: u64,
    link_miss_pending: u64,
    // 0.4.6: per-thread pending lookup counters, flushed to the global
    // atomics in batches. At 2.4-3.2M lookups/s across ~90 threads the old
    // fetch_add-per-lookup hammered one cache line; now the hot path only
    // touches TLS and one atomic per COUNTER_FLUSH_BATCH events. Totals
    // therefore lag by <batch per live thread (and a dying thread loses
    // its pending tail) -- acceptable for telemetry, never used for logic.
    // Kill-switch: W64_JIT_GLOBAL_COUNTERS=1 restores per-lookup atomics.
    hits_pending: u64,
    miss_pending: u64,
    slow_pending: u64,
    /// 10105: tail-hop / direct-call telemetry pending (memory.rs
    /// bump). Were two separate std thread_locals: on Android
    /// (no target_thread_local cfg) every .with() is a
    /// pthread_getspecific call, paid per guest transition.
    pub(crate) tail_pending: u64,
    pub(crate) direct_pending: u64,
    global_mode: bool,
    mode_known: bool,
    /// 10116 (secao 27): immutable process config cached per thread
    /// (engine OnceLock pointer + HP_JIT_L1_ONCE active flag). Both are
    /// OnceLock values that never change after first init, so a
    /// per-thread copy initialized once is exact. Same lazy pattern as
    /// global_mode: one byte test on the hot path instead of two
    /// acquire loads + two byte loads from globals per direct CALL.
    /// New fields: the order is chosen by rustc (repr(Rust)), so do
    /// not hardcode offsets for anything here (tail_pending/direct_pending
    /// keep their offsets; hot_engine landed in the old padding).
    hot_engine: *const crate::JitEngine,
    hot_l1_once: bool,
    hot_known: bool,
    /// 10119 (HP_JIT_L1_PROBE=1): evicted keys ring (see PROBE_RING) and
    /// its next write slot. repr(Rust): adding these fields lets rustc
    /// reorder ThreadL1 (the hot fields moved to new offsets in the
    /// 10119 build). That is safe because nothing hardcodes ThreadL1
    /// offsets: C only knows SeCpu.l1_cache (6704, asserted in cpu.rs
    /// and w64_jit.c) and every other access is a Rust field access
    /// compiled into the same lib. ~0.5 KB per thread, written only
    /// while the probe flag is on.
    probe_ring: [u64; PROBE_RING],
    probe_pos: u32,
    /// 10119: generation clears seen while the probe is on (cold path),
    /// drained into CodeTable::probe_gen on the next probed miss.
    probe_gen_pending: u64,
}

impl ThreadL1 {
    const fn new() -> Self {
        Self {
            gen: 0,
            entries: [(0, 0); L1_SLOTS],
            link_entries: [(0, 0, 0); LINK_SLOTS],
            link_hits_pending: 0,
            link_miss_pending: 0,
            hits_pending: 0,
            miss_pending: 0,
            slow_pending: 0,
            tail_pending: 0,
            direct_pending: 0,
            global_mode: false,
            mode_known: false,
            hot_engine: core::ptr::null(),
            hot_l1_once: false,
            hot_known: false,
            probe_ring: [0; PROBE_RING],
            probe_pos: 0,
            probe_gen_pending: 0,
        }
    }
}

/// 10119 (A/B opt-in): `HP_JIT_L1_PROBE=1`. Diagnostic only: on the L1
/// miss path (never on a hit) classifies the miss (slot held another key
/// = conflict, or was empty) and checks whether the target is in this
/// thread's ring of recently evicted keys. Default off: the miss path
/// does nothing and the ring is never written.
fn l1_probe_opt_in(v: Option<&str>) -> bool {
    matches!(v, Some(s) if s.trim() == "1")
}
pub(crate) fn l1_probe_enabled() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| {
        let on = l1_probe_opt_in(std::env::var("HP_JIT_L1_PROBE").ok().as_deref());
        if on {
            eprintln!("[jit] L1 probe on (HP_JIT_L1_PROBE=1; diagnostic only, miss path)");
        }
        on
    })
}
/// Cached probe flag (2 = not yet read). Only tested on the L1 miss path
/// and at the L1 entry write, never on a hit.
static L1_PROBE_ST: std::sync::atomic::AtomicU8 = std::sync::atomic::AtomicU8::new(2);
#[inline(always)]
fn l1_probe_fast() -> bool {
    let v = L1_PROBE_ST.load(Ordering::Relaxed);
    if v != 2 {
        return v == 1;
    }
    l1_probe_init()
}
#[cold]
#[inline(never)]
fn l1_probe_init() -> bool {
    let on = l1_probe_enabled();
    L1_PROBE_ST.store(on as u8, Ordering::Relaxed);
    on
}
/// 10119 (HP_JIT_L1_PROBE=1): note `old` as evicted from the direct-mapped
/// L1 (the slot was taken by another key). Ring of the last PROBE_RING
/// evicted keys of this thread.
#[inline(always)]
unsafe fn probe_note_evict(l1: *mut ThreadL1, old: u64) {
    let l = &mut *l1;
    let pos = (l.probe_pos as usize) & (PROBE_RING - 1);
    l.probe_ring[pos] = old;
    l.probe_pos = l.probe_pos.wrapping_add(1);
}
/// 10119: how recent the eviction of `target` is: 0 = not in the ring,
/// 1 = in the ring but older than the last 16 evictions, 2 = among the
/// last 16 evictions (a 2-way L1 would still hold it).
fn probe_ring_depth(l1: *const ThreadL1, target: u64) -> u8 {
    let l = unsafe { &*l1 };
    let pos = (l.probe_pos as usize) & (PROBE_RING - 1);
    for i in 0..PROBE_RING {
        if l.probe_ring[(pos + PROBE_RING - 1 - i) & (PROBE_RING - 1)] == target {
            return if i < 16 { 2 } else { 1 };
        }
    }
    0
}

/// 10116 (secao 27): per-thread cache of the immutable JIT config.
/// `l1` must be a resolved ThreadL1 (never null: l1_for always returns
/// the SeCpu slot or the TLS L1). Returns (engine, l1_once_active).
#[inline(always)]
pub(crate) unsafe fn hot_cfg(l1: *mut ThreadL1) -> (*const crate::JitEngine, bool) {
    let l = &mut *l1;
    if l.hot_known {
        (l.hot_engine, l.hot_l1_once)
    } else {
        hot_cfg_init(l1)
    }
}
#[cold]
#[inline(never)]
unsafe fn hot_cfg_init(l1: *mut ThreadL1) -> (*const crate::JitEngine, bool) {
    let l = &mut *l1;
    let eng = crate::engine_ptr();
    let once = l1_once_active();
    l.hot_engine = eng;
    l.hot_l1_once = once;
    l.hot_known = true;
    (eng, once)
}
/// 10118 (A/B opt-in): `HP_JIT_L1_EARLY=1`. Lets the direct CALL helper
/// issue the ThreadL1 entry load right after the L1 is resolved (before
/// the counter bump and the error/depth/rsp bookkeeping) so the load
/// latency overlaps that work instead of sitting at the end of the hot
/// path. Default off: every lookup takes the old late-load path.
/// Ignored while the direct-link site cache is active (l1_once off).
fn l1_early_opt_in(v: Option<&str>) -> bool {
    matches!(v, Some(s) if s.trim() == "1")
}
fn l1_early_enabled() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| {
        let on = l1_early_opt_in(std::env::var("HP_JIT_L1_EARLY").ok().as_deref());
        if on {
            eprintln!("[jit] L1 early probe on (HP_JIT_L1_EARLY=1; A/B opt-in)");
        }
        on
    })
}
/// True only when HP_JIT_L1_EARLY=1 AND the l1_once CALL path is active.
pub(crate) fn l1_early_active() -> bool {
    l1_early_enabled() && l1_once_enabled() && !direct_link_enabled()
}
/// Cheap per-call test for the exported CALL helper: one relaxed byte
/// load after the first use (2 = not yet initialized, cold path reads
/// the env once).
static L1_EARLY_ST: std::sync::atomic::AtomicU8 = std::sync::atomic::AtomicU8::new(2);
#[inline(always)]
pub(crate) fn l1_early_fast() -> bool {
    let v = L1_EARLY_ST.load(Ordering::Relaxed);
    if v != 2 {
        return v == 1;
    }
    l1_early_fast_init()
}
#[cold]
#[inline(never)]
fn l1_early_fast_init() -> bool {
    let on = l1_early_active();
    L1_EARLY_ST.store(on as u8, Ordering::Relaxed);
    on
}

/// 10118 (HP_JIT_L1_EARLY=1): early read of the ThreadL1 entry that
/// `get_tagged_at_pre` will validate. Two volatile loads pin them here
/// (the table is only ever written by the owning thread, so there is no
/// race; the generation check at validation is the barrier). `l1` must
/// be a resolved ThreadL1 of the calling thread.
#[inline(always)]
pub(crate) unsafe fn l1_probe_early(l1: *mut ThreadL1, target: u64) -> (u64, usize) {
    let l = &*l1;
    let idx = CodeTable::l1_idx(target);
    let e = l.entries.as_ptr().add(idx) as *const u8;
    #[cfg(target_arch = "aarch64")]
    {
        // No options(pure)/readonly here on purpose: a non-pure asm block
        // acts as a compiler barrier, so the two loads stay here (before
        // the bump and the error/depth/rsp bookkeeping) and cannot be sunk
        // back to the lookup site or hoisted above the L1 resolution.
        let k: u64;
        let raw: usize;
        core::arch::asm!(
            "ldr {k}, [{e}]",
            "ldr {r}, [{e}, #8]",
            e = in(reg) e,
            k = out(reg) k,
            r = out(reg) raw,
            options(nostack),
        );
        (k, raw)
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let p = e as *const (u64, usize);
        (ptr::read_volatile(ptr::addr_of!((*p).0)), ptr::read_volatile(ptr::addr_of!((*p).1)))
    }
}
/// 10105: resolve this thread's dispatcher L1. `slot` points
/// at SeCpu.l1_cache (null slot = caller has no SeCpu: TLS
/// path). First use on a SeCpu allocates the ThreadL1 once and
/// stores it in the slot; the SeCpu is per-guest-thread for
/// its whole life (runtime/src/w64_jit.c t_secpu, nested
/// callbacks share the pointer), so the L1 is only ever
/// touched by its owning thread -- exactly the old TLS
/// guarantee. The allocation is leaked like the SeCpu itself
/// (calloc, never freed today).
/// 10106: SeCpu L1 is OPT-IN (HP_JIT_L1_SECPU=1, or =2 with the
/// 64-byte aligned SeCpu from 10112+).
/// The 10105 phone log showed arena::l1_for at 13-30% of
/// sampler samples in every window and heavy-window p50 up
/// (77.9 -> 100.0 ms, draws>700) vs 10104, so the default is
/// back to the proven 10104 TLS L1: unset/0/anything else
/// never stores the pointer and every lookup takes the exact
/// old TLS path. The env is only read while the slot is null,
/// so the opt-in hot path is one load + null check.
fn l1_secpu_opt_in(v: Option<&str>) -> bool {
    matches!(v, Some(s) if s.trim() == "1" || s.trim() == "2")
}
/// 10112+: opt-in `HP_JIT_L1_ONCE=1`. The caller resolves the
/// ThreadL1 once per guest call (bump already needs it) and
/// passes it into the lookup, so the default TLS path pays one
/// pthread_getspecific per call instead of one per lookup.
/// Default (unset/0) keeps the old path untouched. Ignored while
/// the direct-link site cache is active (it owns its own lookup).
fn l1_once_opt_in(v: Option<&str>) -> bool {
    matches!(v, Some(s) if s.trim() == "1")
}
pub(crate) fn l1_once_enabled() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| {
        let on = l1_once_opt_in(std::env::var("HP_JIT_L1_ONCE").ok().as_deref());
        if on {
            eprintln!("[jit] L1 once-per-call lookup on (HP_JIT_L1_ONCE=1)");
        }
        on
    })
}
/// 10112+: combined flag for the hot CALL path: one OnceLock load
/// per call (HP_JIT_L1_ONCE=1 and the direct-link site cache off).
pub(crate) fn l1_once_active() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| l1_once_enabled() && !direct_link_enabled())
}

#[inline(always)]
pub(crate) unsafe fn l1_for(slot: *mut *mut core::ffi::c_void) -> *mut ThreadL1 {
    if !slot.is_null() {
        let cur = *slot;
        if !cur.is_null() {
            return cur as *mut ThreadL1;
        }
        let l1 = l1_slot_alloc(slot);
        if !l1.is_null() {
            return l1;
        }
    }
    L1_CACHE.with(|cell| cell.get())
}
/// 10116 (seção 26): first-use allocation of the SeCpu L1 slot. Kept
/// out of line and cold: with `ThreadL1::new()` (90_240 B) inlined in
/// `l1_for`, every caller (se_jit_call_nt_direct/guest, nt_finish_call,
/// nt_dispatch_one, w64_jit_call/raw) opened a 0x16060-byte stack frame
/// with a 22-page stack probe on every guest transition, even though
/// the allocation runs once per thread. Now the hot path is the slot
/// load + null check above and the TLS fallback only.
#[cold]
#[inline(never)]
unsafe fn l1_slot_alloc(slot: *mut *mut core::ffi::c_void) -> *mut ThreadL1 {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    let on = *ON.get_or_init(|| {
        let on = l1_secpu_opt_in(std::env::var("HP_JIT_L1_SECPU").ok().as_deref());
        eprintln!(
            "[jit] dispatcher L1 in SeCpu {} (default TLS L1; HP_JIT_L1_SECPU=1 or 2 opts in)",
            if on { "on" } else { "off" }
        );
        on
    });
    if on {
        let l1 = Box::leak(Box::new(ThreadL1::new()));
        *slot = l1 as *mut ThreadL1 as *mut core::ffi::c_void;
        return l1;
    }
    core::ptr::null_mut()
}

const COUNTER_FLUSH_BATCH: u64 = 8192;

fn global_counters_mode() -> bool {
    static MODE: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *MODE.get_or_init(|| {
        let on = std::env::var("W64_JIT_GLOBAL_COUNTERS")
            .map(|v| v.trim() == "1")
            .unwrap_or(false);
        eprintln!(
            "[jit] dispatcher counters mode={} (W64_JIT_GLOBAL_COUNTERS=1 restores per-lookup global atomics)",
            if on { "global" } else { "tls-batch" }
        );
        on
    })
}

thread_local! {
    static L1_CACHE: core::cell::UnsafeCell<ThreadL1> = const {
        core::cell::UnsafeCell::new(ThreadL1::new())
    };
}

struct Slot {
    target: AtomicU64,
    fn_ptr: AtomicPtr<u8>,
}

pub struct CodeTable {
    slots: Box<[Slot]>,
    gen: AtomicU64,
    fallback: Mutex<HashMap<u64, usize>>,
    /// Cumulative lookup telemetry (Relaxed: exact per-thread ordering is
    /// irrelevant, only the totals matter). Reported in the `[sys]` line.
    l1_hits: AtomicU64,
    l1_miss: AtomicU64,
    slow_probes: AtomicU64,
    /// 10119: l1_slow lookups that missed all 8 hash slots and reached the
    /// global fallback Mutex, and the thread-time (ns) spent in that
    /// lock+lookup. Cold path only: one relaxed add per fallback lookup.
    slow_mutex_calls: AtomicU64,
    slow_mutex_ns: AtomicU64,
    link_hits: AtomicU64,
    link_miss: AtomicU64,
    link_published: AtomicU64,
    /// 10119 (HP_JIT_L1_PROBE=1, diagnostic): L1 misses classified on the
    /// miss path only. `probe_n` total misses seen with the probe on;
    /// `probe_conf` slot idx held another key (a conflict would help a
    /// 2-way L1), `probe_empty` slot was empty (cold target, no policy
    /// helps); `probe_vic` target was in the 64-key evicted ring,
    /// `probe_vic16` in the last 16 evictions; `probe_gen` lookup landed
    /// on a generation clear (invalidation, not conflict).
    probe_n: AtomicU64,
    probe_conf: AtomicU64,
    probe_empty: AtomicU64,
    probe_vic: AtomicU64,
    probe_vic16: AtomicU64,
    probe_gen: AtomicU64,
}

impl CodeTable {
    pub fn new() -> Self {
        let mut v = Vec::with_capacity(CACHE_SLOTS);
        for _ in 0..CACHE_SLOTS {
            v.push(Slot {
                target: AtomicU64::new(0),
                fn_ptr: AtomicPtr::new(ptr::null_mut()),
            });
        }
        Self {
            slots: v.into_boxed_slice(),
            gen: AtomicU64::new(1),
            fallback: Mutex::new(HashMap::new()),
            l1_hits: AtomicU64::new(0),
            l1_miss: AtomicU64::new(0),
            slow_probes: AtomicU64::new(0),
            slow_mutex_calls: AtomicU64::new(0),
            slow_mutex_ns: AtomicU64::new(0),
            link_hits: AtomicU64::new(0),
            link_miss: AtomicU64::new(0),
            link_published: AtomicU64::new(0),
            probe_n: AtomicU64::new(0),
            probe_conf: AtomicU64::new(0),
            probe_empty: AtomicU64::new(0),
            probe_vic: AtomicU64::new(0),
            probe_vic16: AtomicU64::new(0),
            probe_gen: AtomicU64::new(0),
        }
    }

    #[inline(always)]
    fn hash(target: u64) -> usize {
        ((target.wrapping_mul(0x9E37_79B9_7F4A_7C15)) >> 45) as usize & CACHE_MASK
    }

    #[inline(always)]
    fn l1_idx(target: u64) -> usize {
        (((target >> 4) ^ (target >> 14)) as usize) & L1_MASK
    }

    #[inline(always)]
    fn unpack(raw: usize) -> (SeNtFn64, bool) {
        let has_eh = (raw & 1) != 0;
        let func: SeNtFn64 = unsafe { core::mem::transmute(raw & !1usize) };
        (func, has_eh)
    }

    #[inline(always)]
    pub fn get_tagged(&self, target: u64) -> Option<(SeNtFn64, bool)> {
        self.get_tagged_l1(target, core::ptr::null_mut())
    }

    /// 10105: `slot` = &mut SeCpu.l1_cache (null = TLS L1).
    #[inline(always)]
    pub fn get_tagged_l1(
        &self,
        target: u64,
        slot: *mut *mut core::ffi::c_void,
    ) -> Option<(SeNtFn64, bool)> {
        unsafe { self.get_tagged_at(target, l1_for(slot)) }
    }
    /// 10112+: same lookup with the caller's already-resolved ThreadL1
    /// (`l1_for` paid once per guest call instead of once per lookup;
    /// on Android each l1_for on the TLS path is a pthread_getspecific).
    ///
    /// SAFETY: `l1` must be non-null, valid for the duration of the
    /// call and owned by the calling thread (the same pointer `l1_for`
    /// returns for this thread); this method writes the L1 entry and
    /// the pending counters through it.
    #[inline(always)]
    pub(crate) unsafe fn get_tagged_at(
        &self,
        target: u64,
        l1: *mut ThreadL1,
    ) -> Option<(SeNtFn64, bool)> {
        self.get_tagged_at_gen::<false>(target, l1, (0, 0))
    }
    /// 10118 (HP_JIT_L1_EARLY=1): same lookup, but the (key, raw) pair
    /// was already read from `l1.entries[l1_idx(target)]` by
    /// `l1_probe_early` before the caller's bookkeeping. The generation
    /// check below is still the authority: a pair read before a
    /// re-init (or for another target) is discarded exactly like a
    /// late read would be, and the miss path re-reads the global table.
    #[inline(always)]
    pub(crate) unsafe fn get_tagged_at_pre(
        &self,
        target: u64,
        l1: *mut ThreadL1,
        pre: (u64, usize),
    ) -> Option<(SeNtFn64, bool)> {
        self.get_tagged_at_gen::<true>(target, l1, pre)
    }
    #[inline(always)]
    unsafe fn get_tagged_at_gen<const PRE: bool>(
        &self,
        target: u64,
        l1: *mut ThreadL1,
        pre: (u64, usize),
    ) -> Option<(SeNtFn64, bool)> {
        let cur_gen = self.gen.load(Ordering::Relaxed);
        let idx = Self::l1_idx(target);
        // Returns (hit, hits_to_flush, miss_to_flush): pending counters
        // are drained inside the same L1 access that did the probe.
        let (hit, flush_hits, flush_miss, global_mode) = {
            let l1 = &mut *l1;
            if !l1.mode_known {
                l1.global_mode = global_counters_mode();
                l1.mode_known = true;
            }
            let mut found = None;
            if l1.gen == cur_gen {
                let (k, raw) = if PRE { pre } else { *l1.entries.get_unchecked(idx) };
                if k == target && raw != 0 {
                    found = Some(Self::unpack(raw));
                }
            } else {
                l1.entries.fill((0, 0));
                l1.link_entries.fill((0, 0, 0));
                l1.gen = cur_gen;
                if l1_probe_fast() {
                    l1.probe_gen_pending += 1;
                    l1.probe_ring = [0; PROBE_RING];
                    l1.probe_pos = 0;
                }
            }
            if !l1.global_mode {
                if found.is_some() {
                    l1.hits_pending += 1;
                } else {
                    l1.miss_pending += 1;
                }
            }
            let mut fh = 0u64;
            let mut fm = 0u64;
            if l1.hits_pending >= COUNTER_FLUSH_BATCH {
                fh = l1.hits_pending;
                l1.hits_pending = 0;
            }
            if l1.miss_pending >= COUNTER_FLUSH_BATCH {
                fm = l1.miss_pending;
                l1.miss_pending = 0;
            }
            (found, fh, fm, l1.global_mode)
        };
        if global_mode {
            if hit.is_some() {
                self.l1_hits.fetch_add(1, Ordering::Relaxed);
            } else {
                self.l1_miss.fetch_add(1, Ordering::Relaxed);
            }
        } else {
            if flush_hits > 0 {
                self.l1_hits.fetch_add(flush_hits, Ordering::Relaxed);
            }
            if flush_miss > 0 {
                self.l1_miss.fetch_add(flush_miss, Ordering::Relaxed);
            }
        }
        if let Some(hit) = hit {
            return Some(hit);
        }

        // 10119 (HP_JIT_L1_PROBE=1): diagnostic classification of this L1
        // miss, miss path only (a hit never reaches here). Default off:
        // one relaxed byte test, nothing else changes.
        if l1_probe_fast() {
            self.probe_miss(target, idx, l1);
        }
        let h = Self::hash(target);
        let slot0 = unsafe { self.slots.get_unchecked(h) };
        let k0 = slot0.target.load(Ordering::Relaxed);
        let raw = if k0 == target {
            let p = slot0.fn_ptr.load(Ordering::Acquire) as usize;
            if p != 0 { p } else { return None; }
        } else if k0 == 0 {
            return None;
        } else {
            self.get_slow_raw_at(target, h, l1)?
        };
        if l1_probe_fast() {
            let old = (*l1).entries.get_unchecked(idx).0;
            if old != 0 && old != target {
                probe_note_evict(l1, old);
            }
        }
        {
            let l1 = &mut *l1;
            *l1.entries.get_unchecked_mut(idx) = (target, raw);
        }
        Some(Self::unpack(raw))
    }

    /// 10119 (HP_JIT_L1_PROBE=1): classify one L1 miss on the miss path.
    /// Never called on a hit. Counts into the global probe_* atomics
    /// (cold path: ~19k misses/frame, a few relaxed adds each).
    #[cold]
    #[inline(never)]
    unsafe fn probe_miss(&self, target: u64, idx: usize, l1: *mut ThreadL1) {
        let l = &mut *l1;
        let gen_cleared = l.probe_gen_pending;
        l.probe_gen_pending = 0;
        let (k, _raw) = *l.entries.get_unchecked(idx);
        self.probe_n.fetch_add(1, Ordering::Relaxed);
        if gen_cleared > 0 {
            self.probe_gen.fetch_add(gen_cleared, Ordering::Relaxed);
        }
        if k == 0 {
            self.probe_empty.fetch_add(1, Ordering::Relaxed);
        } else if k != target {
            self.probe_conf.fetch_add(1, Ordering::Relaxed);
        }
        match probe_ring_depth(l1, target) {
            2 => {
                self.probe_vic16.fetch_add(1, Ordering::Relaxed);
                self.probe_vic.fetch_add(1, Ordering::Relaxed);
            }
            1 => {
                self.probe_vic.fetch_add(1, Ordering::Relaxed);
            }
            _ => {}
        }
    }

    #[cold]
    #[inline(never)]
    fn get_slow_raw_at(&self, target: u64, h: usize, l1: *mut ThreadL1) -> Option<usize> {
        if global_counters_mode() {
            self.slow_probes.fetch_add(1, Ordering::Relaxed);
        } else {
            let flush = unsafe {
                let l1 = &mut *l1;
                l1.slow_pending += 1;
                if l1.slow_pending >= COUNTER_FLUSH_BATCH {
                    let n = l1.slow_pending;
                    l1.slow_pending = 0;
                    n
                } else {
                    0
                }
            };
            if flush > 0 {
                self.slow_probes.fetch_add(flush, Ordering::Relaxed);
            }
        }
        for probe in 1..8 {
            let slot = &self.slots[(h + probe) & CACHE_MASK];
            let k = slot.target.load(Ordering::Relaxed);
            if k == target {
                let p = slot.fn_ptr.load(Ordering::Acquire) as usize;
                if p != 0 {
                    return Some(p);
                }
            } else if k == 0 {
                return None;
            }
        }
        let t0 = Instant::now();
        let r = self.fallback.lock().unwrap().get(&target).copied();
        self.slow_mutex_calls.fetch_add(1, Ordering::Relaxed);
        self.slow_mutex_ns.fetch_add(t0.elapsed().as_nanos() as u64, Ordering::Relaxed);
        r
    }

    #[inline(always)]
    fn link_idx(resume_pc: u64) -> usize {
        (((resume_pc >> 4) ^ (resume_pc >> 15)) as usize) & LINK_MASK
    }

    /// Direct-link fast path for a constant-target CALL site. Returns the
    /// previously resolved callee for exactly this (resume_pc, target).
    #[inline(always)]
    pub fn get_direct_link(&self, resume_pc: u64, target: u64) -> Option<(SeNtFn64, bool)> {
        self.get_direct_link_l1(resume_pc, target, core::ptr::null_mut())
    }

    #[inline(always)]
    pub fn get_direct_link_l1(
        &self,
        resume_pc: u64,
        target: u64,
        slot: *mut *mut core::ffi::c_void,
    ) -> Option<(SeNtFn64, bool)> {
        if !direct_link_enabled() {
            return None;
        }
        let cur_gen = self.gen.load(Ordering::Relaxed);
        let idx = Self::link_idx(resume_pc);
        let (hit, fh, fm) = unsafe {
            let l1 = &mut *l1_for(slot);
            if l1.gen != cur_gen {
                l1.entries.fill((0, 0));
                l1.link_entries.fill((0, 0, 0));
                l1.gen = cur_gen;
            }
            let (k, t, raw) = *l1.link_entries.get_unchecked(idx);
            let found = if k == resume_pc && t == target && raw != 0 {
                Some(Self::unpack(raw))
            } else {
                None
            };
            if found.is_some() {
                l1.link_hits_pending += 1;
            } else {
                l1.link_miss_pending += 1;
            }
            let mut fh = 0u64;
            let mut fm = 0u64;
            if l1.link_hits_pending >= COUNTER_FLUSH_BATCH {
                fh = l1.link_hits_pending;
                l1.link_hits_pending = 0;
            }
            if l1.link_miss_pending >= COUNTER_FLUSH_BATCH {
                fm = l1.link_miss_pending;
                l1.link_miss_pending = 0;
            }
            (found, fh, fm)
        };
        if fh > 0 {
            self.link_hits.fetch_add(fh, Ordering::Relaxed);
        }
        if fm > 0 {
            self.link_miss.fetch_add(fm, Ordering::Relaxed);
        }
        hit
    }

    /// Publish a resolved constant-target CALL site into this thread's
    /// direct-link cache. Pure TLS store: no lock, no atomic RMW on the
    /// hot path, no code-page patch (see LINK_SLOTS doc).
    #[inline(always)]
    pub fn publish_direct_link(&self, resume_pc: u64, target: u64, func: SeNtFn64, has_eh: bool) {
        self.publish_direct_link_l1(resume_pc, target, func, has_eh, core::ptr::null_mut())
    }

    #[inline(always)]
    pub fn publish_direct_link_l1(
        &self,
        resume_pc: u64,
        target: u64,
        func: SeNtFn64,
        has_eh: bool,
        slot: *mut *mut core::ffi::c_void,
    ) {
        if !direct_link_enabled() || resume_pc == 0 {
            return;
        }
        let cur_gen = self.gen.load(Ordering::Relaxed);
        let idx = Self::link_idx(resume_pc);
        let raw = (func as usize) | (has_eh as usize);
        let is_new = unsafe {
            let l1 = &mut *l1_for(slot);
            if l1.gen != cur_gen {
                l1.entries.fill((0, 0));
                l1.link_entries.fill((0, 0, 0));
                l1.gen = cur_gen;
            }
            let slot = l1.link_entries.get_unchecked_mut(idx);
            let is_new = *slot != (resume_pc, target, raw);
            *slot = (resume_pc, target, raw);
            is_new
        };
        if is_new {
            self.link_published.fetch_add(1, Ordering::Relaxed);
        }
    }

    /// (link hits, link misses, link publishes); flushes this thread's
    /// pending TLS counters first (other threads lag by <batch).
    pub fn link_stats(&self) -> (u64, u64, u64) {
        let (fh, fm) = L1_CACHE.with(|cell| unsafe {
            let l1 = &mut *cell.get();
            let out = (l1.link_hits_pending, l1.link_miss_pending);
            l1.link_hits_pending = 0;
            l1.link_miss_pending = 0;
            out
        });
        if fh > 0 {
            self.link_hits.fetch_add(fh, Ordering::Relaxed);
        }
        if fm > 0 {
            self.link_miss.fetch_add(fm, Ordering::Relaxed);
        }
        (
            self.link_hits.load(Ordering::Relaxed),
            self.link_miss.load(Ordering::Relaxed),
            self.link_published.load(Ordering::Relaxed),
        )
    }

    /// Quiet membership probe for the staging neighbor scan: same slot walk
    /// as `get_tagged` but touches neither the thread L1 nor the lookup
    /// telemetry counters, so speculative checks never distort `[sys] l1=`.
    pub fn contains_quiet(&self, target: u64) -> bool {
        let h = Self::hash(target);
        for probe in 0..8 {
            let slot = &self.slots[(h + probe) & CACHE_MASK];
            let k = slot.target.load(Ordering::Relaxed);
            if k == target {
                return slot.fn_ptr.load(Ordering::Acquire) as usize != 0;
            }
            if k == 0 {
                return false;
            }
        }
        self.fallback.lock().unwrap().contains_key(&target)
    }

    pub fn insert_tagged(&self, target: u64, func: SeNtFn64, has_eh: bool) {
        let raw = (func as usize) | (has_eh as usize);
        let ptr_val = raw as *mut u8;
        let h = Self::hash(target);
        for probe in 0..8 {
            let slot = &self.slots[(h + probe) & CACHE_MASK];
            let cur = slot.target.load(Ordering::Relaxed);
            if cur == target {
                slot.fn_ptr.store(ptr_val, Ordering::Release);
                return;
            }
            if cur == 0
                && slot
                    .target
                    .compare_exchange(0, target, Ordering::AcqRel, Ordering::Relaxed)
                    .is_ok()
            {
                slot.fn_ptr.store(ptr_val, Ordering::Release);
                return;
            }
        }
        self.fallback.lock().unwrap().insert(target, raw);
    }

    /// Cumulative lookup counters: (L1 hits, L1 misses, slow-path probes).
    /// L1 hit rate = hits / (hits + misses). A low rate with a hot working
    /// set means the 4096-slot L1 is thrashing and the main-table probe
    /// (random access into an 8 MiB table) is on the hot path.
    pub fn lookup_stats(&self) -> (u64, u64, u64) {
        // Flush this thread's pending TLS counters so the dump includes at
        // least the reporting thread exactly; other threads lag by <batch.
        if !global_counters_mode() {
            let (fh, fm, fs) = L1_CACHE.with(|cell| unsafe {
                let l1 = &mut *cell.get();
                let out = (l1.hits_pending, l1.miss_pending, l1.slow_pending);
                l1.hits_pending = 0;
                l1.miss_pending = 0;
                l1.slow_pending = 0;
                out
            });
            if fh > 0 {
                self.l1_hits.fetch_add(fh, Ordering::Relaxed);
            }
            if fm > 0 {
                self.l1_miss.fetch_add(fm, Ordering::Relaxed);
            }
            if fs > 0 {
                self.slow_probes.fetch_add(fs, Ordering::Relaxed);
            }
        }
        (
            self.l1_hits.load(Ordering::Relaxed),
            self.l1_miss.load(Ordering::Relaxed),
            self.slow_probes.load(Ordering::Relaxed),
        )
    }

    /// 10119: (lookups that fell into the fallback Mutex, ns spent there).
    /// Cumulative; reported next to l1_slow in `[sys]` (l1fb).
    pub fn slow_fallback_stats(&self) -> (u64, u64) {
        (
            self.slow_mutex_calls.load(Ordering::Relaxed),
            self.slow_mutex_ns.load(Ordering::Relaxed),
        )
    }
    /// 10119 (HP_JIT_L1_PROBE=1): cumulative classification of the L1
    /// misses seen with the probe on: [n, conf, empty, vic, vic16, gen].
    /// All zero while the probe never ran.
    pub fn l1_probe_stats(&self) -> [u64; 6] {
        [
            self.probe_n.load(Ordering::Relaxed),
            self.probe_conf.load(Ordering::Relaxed),
            self.probe_empty.load(Ordering::Relaxed),
            self.probe_vic.load(Ordering::Relaxed),
            self.probe_vic16.load(Ordering::Relaxed),
            self.probe_gen.load(Ordering::Relaxed),
        ]
    }
    /// Snapshot of the compiled-code map for the guest sampling
    /// profiler (HP_GUEST_SAMPLE): writes interleaved
    /// (host_ptr, guest_va) pairs for occupied slots into `pairs`
    /// (capacity pairs.len()/2) and returns the total occupied
    /// count, which may exceed capacity. Unsorted; the caller
    /// sorts. Lock-free relaxed reads: a slot being published
    /// concurrently may appear with a stale target or be missed
    /// until the next snapshot -- acceptable for sampling, never
    /// used for execution. Fallback-map entries are not included
    /// (same blind spot as lookup_host_pc).
    pub fn snapshot_code_map(&self, pairs: &mut [u64]) -> usize {
        let cap = pairs.len() / 2;
        let mut total = 0usize;
        for slot in self.slots.iter() {
            let p = (slot.fn_ptr.load(Ordering::Relaxed) as usize) & !1usize;
            if p == 0 {
                continue;
            }
            let target = slot.target.load(Ordering::Relaxed);
            if target == 0 {
                continue;
            }
            if total < cap {
                pairs[total * 2] = p as u64;
                pairs[total * 2 + 1] = target;
            }
            total += 1;
        }
        total
    }

    pub fn clear(&self) {
        for slot in self.slots.iter() {
            slot.fn_ptr.store(ptr::null_mut(), Ordering::Release);
            slot.target.store(0, Ordering::Release);
        }
        self.fallback.lock().unwrap().clear();
        self.gen.fetch_add(1, Ordering::Release);
    }

    /// Lock-free reverse lookup (signal-handler safe): finds the compiled guest
    /// function VA whose native code address is closest <= `host_pc`.
    pub fn lookup_host_pc(&self, host_pc: usize) -> (u64, usize) {
        let mut best_va = 0u64;
        let mut best_off = usize::MAX;
        for slot in self.slots.iter() {
            let p = (slot.fn_ptr.load(Ordering::Relaxed) as usize) & !1usize;
            if p != 0 && host_pc >= p {
                let off = host_pc - p;
                if off < best_off && off < 0x100000 {
                    best_off = off;
                    best_va = slot.target.load(Ordering::Relaxed);
                }
            }
        }
        if best_va == 0 { (0, 0) } else { (best_va, best_off) }
    }
}

struct Slab {
    base: *mut u8,
    len: usize,
    used: usize,
}
unsafe impl Send for Slab {}

/// Strict W^X arena: switches current slab RW -> copy -> RX + icache flush.
/// Never maps a page PROT_WRITE|PROT_EXEC simultaneously (Android SELinux safe).
pub struct WxArena {
    slabs: Mutex<Vec<Slab>>,
    page_size: usize,
}

impl WxArena {
    pub fn new() -> Self {
        let ps = unsafe { libc::sysconf(libc::_SC_PAGESIZE) };
        let page_size = if ps > 0 { ps as usize } else { 4096 };
        Self {
            slabs: Mutex::new(Vec::new()),
            page_size,
        }
    }

    pub fn page_size(&self) -> usize {
        self.page_size
    }

    /// Read-only size telemetry (slab count, total mmap'd bytes, bytes
    /// consumed incl. alignment padding and sealed tail pages). The
    /// arena is append-only and never frees slabs, so mapped-used is
    /// the only reclaimable-in-theory figure -- and even that is the
    /// live slab's tail, not purgeable under memory pressure. Exists
    /// so boot logs can state the JIT's real RAM footprint next to the
    /// disk-cache size instead of guessing it during memshed episodes.
    pub fn stats(&self) -> (usize, usize, usize) {
        let slabs = self.slabs.lock().unwrap();
        let mapped: usize = slabs.iter().map(|s| s.len).sum();
        let used: usize = slabs.iter().map(|s| s.used).sum();
        (slabs.len(), mapped, used)
    }

    fn alloc_slab(&self, min_size: usize) -> Result<Slab, String> {
        let size = (min_size.max(CHUNK_SIZE) + self.page_size - 1) & !(self.page_size - 1);
        let p = unsafe {
            libc::mmap(
                ptr::null_mut(),
                size,
                libc::PROT_READ | libc::PROT_EXEC,
                libc::MAP_PRIVATE | libc::MAP_ANONYMOUS,
                -1,
                0,
            )
        };
        if p == libc::MAP_FAILED {
            return Err(format!("mmap W^X slab failed (size={size})"));
        }
        // Best-effort THP hint for the 4 MiB code slab: fewer iTLB entries
        // for a ~100+ MiB code cache when the kernel allows it (Android
        // often has THP off / 16 KiB pages, in which case this is a no-op
        // and must never fail slab allocation). MADV_HUGEPAGE=14 on
        // Linux/Android; logged once so a runtime.log proves whether the
        // hint was accepted, not assumed.
        #[cfg(any(target_os = "linux", target_os = "android"))]
        unsafe {
            let rc = libc::madvise(p, size, 14 /* MADV_HUGEPAGE */);
            static LOGGED: std::sync::Once = std::sync::Once::new();
            LOGGED.call_once(|| {
                eprintln!("[jit] code arena MADV_HUGEPAGE rc={rc} slab_bytes={size} (best-effort, THP may be off)");
            });
        }
        Ok(Slab {
            base: p as *mut u8,
            len: size,
            used: 0,
        })
    }

    /// Emit one function. Delegates to emit_live: the historical
    /// packed emit flipped the tail page (which can hold already
    /// published, executing code) RW->RX, so a concurrent thread
    /// could fetch from a non-executable page. No caller remains,
    /// but the API must not keep that hazard armed.
    pub fn emit(&self, code: &[u8]) -> Result<*const u8, String> {
        self.emit_live(code)
    }

    /// Batch-emit many compiled functions packed back-to-back (single
    /// RW -> RX mprotect per slab chunk). Used at startup for cache/AOT
    /// load and, since the staging change, for in-session lazy batches.
    ///
    /// Concurrent-safe in-session: every chunk starts on a fresh page
    /// boundary and the tail page is sealed (`used` rounded up to a page),
    /// so the RW flip only ever touches pages that hold no published code.
    /// A thread executing an earlier function can therefore never hit a
    /// page that lost PROT_EXEC. Cost vs the old boot-only packing: less
    /// than one page of tail waste per chunk (negligible for the ~16 MiB
    /// cache-load chunks, and exactly the waste the staging batch size is
    /// chosen to amortize in-session).
    pub fn emit_batch(&self, slices: &[&[u8]]) -> Result<Vec<*const u8>, String> {
        let mut out = Vec::with_capacity(slices.len());
        if slices.is_empty() {
            return Ok(out);
        }
        let mut slabs = self.slabs.lock().unwrap();
        let mut idx = 0usize;
        while idx < slices.len() {
            let first_need = entry_need(slices[idx].len());
            if first_need == 0 {
                return Err("empty machine code in batch".into());
            }
            // Fresh page boundary: never share a page with live code.
            let aligned_used = |used: usize| {
                (used + self.page_size - 1) & !(self.page_size - 1)
            };
            let has_room = slabs
                .last()
                .map(|s| aligned_used(s.used) + first_need <= s.len)
                .unwrap_or(false);
            if !has_room {
                let slab = self.alloc_slab(first_need)?;
                slabs.push(slab);
            }
            let slab = slabs.last_mut().unwrap();
            let batch_start = aligned_used(slab.used);
            let mut cursor = batch_start;
            let mut end_idx = idx;
            while end_idx < slices.len() {
                let len = slices[end_idx].len();
                let need = entry_need(len);
                let start = aligned_offset(cursor, len);
                if need == 0 || start + need > slab.len {
                    break;
                }
                cursor = start + need;
                end_idx += 1;
            }
            let page_start = batch_start & !(self.page_size - 1);
            let page_end = (cursor + self.page_size - 1) & !(self.page_size - 1);
            let prot_ptr = unsafe { slab.base.add(page_start) };
            let prot_len = page_end - page_start;
            if unsafe { libc::mprotect(prot_ptr as *mut _, prot_len, libc::PROT_READ | libc::PROT_WRITE) } != 0 {
                return Err("batch mprotect RW failed".into());
            }
            let mut off = batch_start;
            for code in &slices[idx..end_idx] {
                let need = entry_need(code.len());
                off = aligned_offset(off, code.len());
                let dst = unsafe { slab.base.add(off) };
                unsafe {
                    ptr::copy_nonoverlapping(code.as_ptr(), dst, code.len());
                    if need > code.len() {
                        ptr::write_bytes(dst.add(code.len()), 0, need - code.len());
                    }
                }
                out.push(dst as *const u8);
                off += need;
            }
            if unsafe { libc::mprotect(prot_ptr as *mut _, prot_len, libc::PROT_READ | libc::PROT_EXEC) } != 0 {
                return Err("batch mprotect RX failed".into());
            }
            clear_icache(unsafe { slab.base.add(batch_start) }, cursor - batch_start);
            // Seal the tail page: its remainder is never written again, so
            // no later emit can flip a page containing this live code to RW.
            slab.used = (cursor + self.page_size - 1) & !(self.page_size - 1);
            idx = end_idx;
        }
        Ok(out)
    }

    /// Concurrent-safe W^X emit for multi-threaded Unity runtime: always starts on an
    /// unused page so no live thread executing earlier code can ever hit an RW transition.
    pub fn emit_live(&self, code: &[u8]) -> Result<*const u8, String> {
        if code.is_empty() {
            return Err("empty machine code".into());
        }
        let mut slabs = self.slabs.lock().unwrap();
        let need = (code.len() + self.page_size - 1) & !(self.page_size - 1);
        let can_fit = slabs
            .last()
            .map(|s| {
                let aligned = (s.used + self.page_size - 1) & !(self.page_size - 1);
                aligned + need <= s.len
            })
            .unwrap_or(false);
        if !can_fit {
            let slab = self.alloc_slab(need)?;
            slabs.push(slab);
        }
        let slab = slabs.last_mut().unwrap();
        let start_off = (slab.used + self.page_size - 1) & !(self.page_size - 1);
        let dst = unsafe { slab.base.add(start_off) };
        if unsafe { libc::mprotect(dst as *mut _, need, libc::PROT_READ | libc::PROT_WRITE) } != 0 {
            return Err("mprotect RW failed".into());
        }
        unsafe {
            ptr::copy_nonoverlapping(code.as_ptr(), dst, code.len());
            if need > code.len() {
                ptr::write_bytes(dst.add(code.len()), 0, need - code.len());
            }
        }
        if unsafe { libc::mprotect(dst as *mut _, need, libc::PROT_READ | libc::PROT_EXEC) } != 0 {
            return Err("mprotect RX failed".into());
        }
        clear_icache(dst, code.len());
        slab.used = start_off + need;
        Ok(dst)
    }
}

#[inline]
fn clear_icache(start: *const u8, len: usize) {
    #[cfg(target_arch = "aarch64")]
    unsafe {
        // Explicit ARMv8 D-cache clean to PoU + I-cache invalidate to PoU.
        // Works on all Android ARM64 kernels without needing libgcc __clear_cache.
        let mut ctr: u64;
        core::arch::asm!("mrs {}, ctr_el0", out(reg) ctr, options(nomem, nostack, preserves_flags));
        let dline = 4usize << ((ctr >> 16) & 0xf);
        let iline = 4usize << (ctr & 0xf);
        let s = start as usize;
        let e = s + len;
        let mut p = s & !(dline - 1);
        while p < e {
            core::arch::asm!("dc cvau, {}", in(reg) p, options(nostack, preserves_flags));
            p += dline;
        }
        core::arch::asm!("dsb ish", options(nostack, preserves_flags));
        let mut q = s & !(iline - 1);
        while q < e {
            core::arch::asm!("ic ivau, {}", in(reg) q, options(nostack, preserves_flags));
            q += iline;
        }
        core::arch::asm!("dsb ish; isb", options(nostack, preserves_flags));
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let _ = (start, len);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn tls_counters_flush_into_lookup_stats() {
        let table = CodeTable::new();
        let func: SeNtFn64 = unsafe { core::mem::transmute(0x1000usize) };
        table.insert_tagged(0x14000_1000, func, false);
        // First lookup is an L1 miss (fills L1), the rest are hits.
        for _ in 0..100 {
            assert!(table.get_tagged(0x14000_1000).is_some());
        }
        assert!(table.get_tagged(0x14000_2000).is_none());
        let (hits, miss, _slow) = table.lookup_stats();
        // Global counters are shared across tests in this process, so only
        // lower bounds are meaningful; this thread's pending tail was
        // flushed by lookup_stats itself.
        assert!(hits >= 99, "hits={hits}");
        assert!(miss >= 2, "miss={miss}");
    }

    #[test]
    fn slow_path_fallback_mutex_is_counted() {
        // 10119: a lookup that misses the ThreadL1, misses slot0 and all
        // 7 overflow slots reaches the fallback Mutex; the counter and the
        // ns timer must advance for that path only.
        let table = CodeTable::new();
        let target = 0x14000_9000u64;
        let h = CodeTable::hash(target);
        // Occupy the 8 hash slots with other keys so the probe loop fails.
        for probe in 0..8 {
            let slot = &table.slots[(h + probe) & CACHE_MASK];
            slot.target.store(0xDEAD_0000 + probe as u64, Ordering::Relaxed);
            slot.fn_ptr.store(0x10 as *mut u8, Ordering::Relaxed);
        }
        let (c0, _n0) = table.slow_fallback_stats();
        table.fallback.lock().unwrap().insert(target, 0x2000usize);
        let got = table.get_tagged(target).expect("fallback entry must resolve");
        assert_eq!(got.0 as usize, 0x2000);
        let (c1, n1) = table.slow_fallback_stats();
        assert_eq!(c1, c0 + 1, "fallback mutex lookups must be counted once");
        let _ = n1;
        // A second lookup hits the ThreadL1 and must not touch the counter.
        assert!(table.get_tagged(target).is_some());
        let (c2, _n2) = table.slow_fallback_stats();
        assert_eq!(c2, c1, "L1 hit must not count as a fallback lookup");
    }
    #[test]
    fn secpu_l1_slot_allocates_once_and_hits() {
        // 10106: SeCpu L1 is opt-in (default = 10104 TLS L1).
        // Parse proof first, then opt in for the slot path.
        assert!(!l1_secpu_opt_in(None));
        assert!(!l1_secpu_opt_in(Some("0")));
        assert!(l1_secpu_opt_in(Some("2")));
        assert!(l1_secpu_opt_in(Some("1")));
        // 10112+: HP_JIT_L1_ONCE opt-in parser (default off).
        assert!(!l1_once_opt_in(None));
        assert!(!l1_once_opt_in(Some("0")));
        assert!(!l1_once_opt_in(Some("2")));
        assert!(l1_once_opt_in(Some("1")));
        assert!(l1_once_opt_in(Some(" 1 ")));
        // The env is read once per process (OnceLock in l1_for)
        // and this is the only test passing a non-null slot, so
        // setting it here deterministically opts this process in.
        std::env::set_var("HP_JIT_L1_SECPU", "1");
        // 10105: slot path (SeCpu.l1_cache) must allocate the
        // ThreadL1 once, reuse it, and serve hits from it --
        // independent of this thread's TLS L1.
        let table = CodeTable::new();
        let func: SeNtFn64 = unsafe { core::mem::transmute(0x1000usize) };
        table.insert_tagged(0x14000_3000, func, true);
        let mut slot: *mut core::ffi::c_void = core::ptr::null_mut();
        let slot_ptr = &mut slot as *mut *mut core::ffi::c_void;
        assert!(table.get_tagged_l1(0x14000_3000, slot_ptr).is_some());
        assert!(!slot.is_null(), "first use must store the L1");
        let stored = slot;
        for _ in 0..100 {
            let (f, eh) = table.get_tagged_l1(0x14000_3000, slot_ptr).unwrap();
            assert_eq!(f as usize, 0x1000);
            assert!(eh);
        }
        assert_eq!(slot, stored, "L1 pointer must be stable");
        assert!(table.get_tagged_l1(0x14000_4000, slot_ptr).is_none());
        // Tail/direct pending counters live in the same L1.
        let l1 = unsafe { &mut *l1_for(slot_ptr) };
        assert_eq!(l1 as *mut ThreadL1 as *mut core::ffi::c_void, stored);
        l1.tail_pending += 1;
        assert_eq!(l1.tail_pending, 1);
    }

    #[test]
    fn get_tagged_at_uses_the_given_l1_and_records_the_entry() {
        // 10112+: functional proof of the HP_JIT_L1_ONCE lookup path.
        // No env is touched here; the L1 is the TLS one, resolved once.
        let table = CodeTable::new();
        let func: SeNtFn64 = unsafe { core::mem::transmute(0x2000usize) };
        table.insert_tagged(0x14000_5000, func, false);
        let l1 = unsafe { l1_for(core::ptr::null_mut()) };
        assert!(!l1.is_null());
        // Cold L1: the call fills the entry for the target.
        let idx = CodeTable::l1_idx(0x14000_5000);
        unsafe {
            (*l1).entries[idx] = (0, 0);
            let hit = table.get_tagged_at(0x14000_5000, l1).unwrap();
            assert_eq!(hit.0 as usize, 0x2000);
            assert!(!hit.1);
            let (k, raw) = (*l1).entries[idx];
            assert_eq!(k, 0x14000_5000);
            assert_ne!(raw, 0);
            // Second call: hit straight from the L1 entry.
            let hit2 = table.get_tagged_at(0x14000_5000, l1).unwrap();
            assert_eq!(hit2.0 as usize, 0x2000);
            // Miss: None and the L1 is untouched for that target's slot
            // (the miss path must not write another entry's tag).
            let other = 0x14000_6000u64;
            let oidx = CodeTable::l1_idx(other);
            (*l1).entries[oidx] = (0, 0);
            assert!(table.get_tagged_at(other, l1).is_none());
            assert_eq!((*l1).entries[oidx], (0, 0));
            // Different L1 objects are independent: the hit entry of the
            // first L1 does not leak into a fresh one.
            let mut fresh = Box::new(ThreadL1::new());
            assert!(table.get_tagged_at(0x14000_5000, &mut *fresh as *mut ThreadL1).is_some());
            assert_eq!(fresh.entries[idx].0, 0x14000_5000);
        }
    }

    #[test]
    fn early_probe_pair_is_validated_by_gen_and_target() {
        // 10118: HP_JIT_L1_EARLY=1 path. The early pair is only a hint;
        // get_tagged_at_pre must validate it exactly like a late read.
        let table = CodeTable::new();
        let func: SeNtFn64 = unsafe { core::mem::transmute(0x2400usize) };
        let target = 0x14001_2000u64;
        table.insert_tagged(target, func, true);
        let l1 = unsafe { l1_for(core::ptr::null_mut()) };
        let idx = CodeTable::l1_idx(target);
        unsafe {
            (*l1).entries[idx] = (0, 0);
            // Early read of an empty slot misses the L1 and falls through
            // to the global table, which returns the compiled fn and
            // fills the L1 entry for the next call.
            let pre = l1_probe_early(l1, target);
            assert_eq!(pre, (0, 0));
            let hit = table.get_tagged_at_pre(target, l1, pre).unwrap();
            assert_eq!(hit.0 as usize, 0x2400);
            assert!(hit.1);
            assert_eq!((*l1).entries[idx].0, target);
            // Next call: early read hits, pre returns the tagged fn.
            let pre = l1_probe_early(l1, target);
            assert_eq!(pre.0, target);
            let hit = table.get_tagged_at_pre(target, l1, pre).unwrap();
            assert_eq!(hit.0 as usize, 0x2400);
            assert!(hit.1);
            // Pair for another target: the tag check rejects it and the
            // miss path leaves that slot untouched.
            let other = 0x14001_3000u64;
            let oidx = CodeTable::l1_idx(other);
            (*l1).entries[oidx] = (0, 0);
            assert!(table.get_tagged_at_pre(other, l1, pre).is_none());
            assert_eq!((*l1).entries[oidx], (0, 0));
            // Generation change: a pair read before the table was cleared
            // is discarded; the lookup falls back to the global table and
            // returns the new function, never the stale early pair.
            let func2: SeNtFn64 = unsafe { core::mem::transmute(0x2800usize) };
            table.clear();
            table.insert_tagged(target, func2, false);
            let stale = pre;
            let hit = table.get_tagged_at_pre(target, l1, stale).unwrap();
            assert_eq!(hit.0 as usize, 0x2800);
            assert!(!hit.1);
            // And the refilled L1 entry now serves the early path.
            let pre2 = l1_probe_early(l1, target);
            let hit2 = table.get_tagged_at_pre(target, l1, pre2).unwrap();
            assert_eq!(hit2.0 as usize, 0x2800);
            // Non-early path is unchanged.
            let late = table.get_tagged_at(target, l1).unwrap();
            assert_eq!(late.0 as usize, 0x2800);
        }
    }
    #[test]
    fn entry_alignment_policy_and_batch_placement() {
        assert_eq!(entry_align(16), 16);
        assert_eq!(entry_align(HOT_ENTRY_MIN_BYTES - 1), 16);
        assert_eq!(entry_align(HOT_ENTRY_MIN_BYTES), 64);
        assert_eq!(entry_need(20), 32);
        assert_eq!(entry_need(1025), 1088);
        assert_eq!(aligned_offset(48, 2048), 64);
        assert_eq!(aligned_offset(48, 20), 48);
        // A small entry first must not push a following large entry off
        // its 64-byte boundary (padding is inserted before it).
        let arena = WxArena::new();
        let small = vec![0xC3u8; 20];
        let large = vec![0xC3u8; 2048];
        let ptrs = arena.emit_batch(&[&small, &large]).unwrap();
        assert_eq!(ptrs[0] as usize % 16, 0);
        assert_eq!(ptrs[1] as usize % 64, 0, "large entry at {:p}", ptrs[1]);
        let live = arena.emit_live(&large).unwrap();
        assert_eq!(live as usize % 64, 0);
    }

    #[test]
    fn arena_stats_report_mapped_and_used() {
        let arena = WxArena::new();
        assert_eq!(arena.stats(), (0, 0, 0));
        let code = vec![0xC3u8; 2048];
        arena.emit_batch(&[&code, &code]).unwrap();
        let (slabs, mapped, used) = arena.stats();
        assert_eq!(slabs, 1);
        assert!(mapped >= CHUNK_SIZE, "mapped={mapped}");
        // Two 2048-byte entries plus sealed tail page, never past mapped.
        assert!(used >= 4096 && used <= mapped, "used={used} mapped={mapped}");
        arena.emit_live(&code).unwrap();
        let (slabs2, mapped2, used2) = arena.stats();
        assert!(slabs2 >= slabs && mapped2 >= mapped && used2 > used);
    }

    #[test]
    fn direct_link_site_cache_hit_miss_and_validation() {
        // Suspect isolation: direct-link only exists under W64_JIT_DEEP=1.
        if !direct_link_enabled() {
            return;
        }
        let table = CodeTable::new();
        let func: SeNtFn64 = unsafe { core::mem::transmute(0x2000usize) };
        // Unknown site misses; wrong target for a known site also misses
        // (a resume PC is one call instruction with one constant target,
        // anything else must never be served the cached callee).
        assert!(table.get_direct_link(0x14000_1010, 0x14000_2000).is_none());
        table.publish_direct_link(0x14000_1010, 0x14000_2000, func, true);
        let hit = table.get_direct_link(0x14000_1010, 0x14000_2000).expect("link hit");
        assert_eq!(hit.0 as usize, 0x2000);
        assert!(hit.1, "EH tag preserved through link cache");
        assert!(table.get_direct_link(0x14000_1010, 0x14000_3000).is_none());
        assert!(table.get_direct_link(0x14000_1020, 0x14000_2000).is_none());
        let (hits, miss, published) = table.link_stats();
        assert!(hits >= 1 && miss >= 3 && published >= 1, "link stats {hits}/{miss}/{published}");
        // Re-init clear invalidates site entries via gen.
        table.clear();
        assert!(table.get_direct_link(0x14000_1010, 0x14000_2000).is_none());
    }
    #[test]
    fn l1_probe_flag_parser_and_ring_helpers() {
        // 10119: HP_JIT_L1_PROBE=1 opt-in parser (default off).
        assert!(!l1_probe_opt_in(None));
        assert!(!l1_probe_opt_in(Some("0")));
        assert!(!l1_probe_opt_in(Some("2")));
        assert!(!l1_probe_opt_in(Some("on")));
        assert!(l1_probe_opt_in(Some("1")));
        assert!(l1_probe_opt_in(Some(" 1 ")));
        // Ring: newest first, depth 2 for the last 16 evictions, 1 for
        // older ones in the 64-key window, 0 once pushed out or absent.
        let mut l1 = Box::new(ThreadL1::new());
        let p = &mut *l1 as *mut ThreadL1;
        unsafe {
            for k in 1..=PROBE_RING as u64 {
                probe_note_evict(p, 0x14000_0000 + k);
            }
        }
        assert_eq!(probe_ring_depth(p, 0x14000_0000 + PROBE_RING as u64), 2, "newest is depth 2");
        assert_eq!(probe_ring_depth(p, 0x14000_0000 + PROBE_RING as u64 - 15), 2, "16th newest still 2");
        assert_eq!(probe_ring_depth(p, 0x14000_0000 + PROBE_RING as u64 - 16), 1, "17th newest is depth 1");
        assert_eq!(probe_ring_depth(p, 0x14000_0001), 1, "oldest in ring is depth 1");
        assert_eq!(probe_ring_depth(p, 0x14000_9999), 0, "absent key is 0");
        // One more eviction pushes key 1 out of the ring.
        unsafe { probe_note_evict(p, 0x14000_7777) };
        assert_eq!(probe_ring_depth(p, 0x14000_0001), 0, "pushed-out key is 0");
        assert_eq!(probe_ring_depth(p, 0x14000_7777), 2);
    }
    #[test]
    fn l1_probe_classifies_conflict_empty_victim_and_gen() {
        // 10119: with the probe on, an L1 miss is classified on the miss
        // path only; hits never touch the probe counters.
        // Force the cached flag (the env parser is covered by the test
        // above; the process-wide OnceLock cannot be re-read here, and
        // other tests may have initialized it to off first).
        let prev_flag = L1_PROBE_ST.swap(1, Ordering::Relaxed);
        assert!(l1_probe_fast(), "probe flag must be on");
        let table = CodeTable::new();
        let func: SeNtFn64 = unsafe { core::mem::transmute(0x3000usize) };
        // Two guest targets that share the direct-mapped L1 index.
        let a = 0x14002_0000u64;
        let mut b = a + 0x10;
        while CodeTable::l1_idx(b) != CodeTable::l1_idx(a) {
            b += 0x10;
        }
        assert_ne!(a, b);
        let c = 0x14003_0000u64;
        let mut c2 = c;
        while CodeTable::l1_idx(c2) == CodeTable::l1_idx(a) {
            c2 += 0x10;
        }
        table.insert_tagged(a, func, false);
        table.insert_tagged(b, func, false);
        let mut l1 = Box::new(ThreadL1::new());
        let p = &mut *l1 as *mut ThreadL1;
        let s0 = table.l1_probe_stats();
        unsafe {
            // Empty slot, cold target: empty, no conflict, no victim.
            assert!(table.get_tagged_at(a, p).is_some());
            let s = table.l1_probe_stats();
            assert_eq!(s[0], s0[0] + 1, "one miss");
            assert_eq!(s[1], s0[1], "empty slot is not a conflict");
            assert_eq!(s[2], s0[2] + 1, "empty slot counted");
            assert_eq!(s[3], s0[3], "cold target is not a victim");
            // Hit: no probe counter moves.
            let before_hit = table.l1_probe_stats();
            assert!(table.get_tagged_at(a, p).is_some());
            let s = table.l1_probe_stats();
            assert_eq!(s, before_hit, "hit must not count");
            assert_eq!(s[0], s0[0] + 1);
            // Same index, other key: conflict; a is evicted into the ring.
            assert!(table.get_tagged_at(b, p).is_some());
            let s = table.l1_probe_stats();
            assert_eq!(s[0], s0[0] + 2);
            assert_eq!(s[1], s0[1] + 1, "slot held another key = conflict");
            assert_eq!(s[3], s0[3], "b was never evicted before");
            // Back to a: it was just evicted by b -> conflict + recent victim.
            assert!(table.get_tagged_at(a, p).is_some());
            let s = table.l1_probe_stats();
            assert_eq!(s[1], s0[1] + 2);
            assert_eq!(s[3], s0[3] + 1, "a was in the evicted ring");
            assert_eq!(s[4], s0[4] + 1, "a was among the last 16 evictions");
            // Different index, never seen: empty slot again.
            assert!(table.get_tagged_at(c2, p).is_none());
            let s = table.l1_probe_stats();
            assert_eq!(s[2], s0[2] + 2);
            // Generation clear: the next probed miss counts it once.
            table.clear();
            table.insert_tagged(a, func, false);
            let before = table.l1_probe_stats();
            assert!(table.get_tagged_at(a, p).is_some());
            let after = table.l1_probe_stats();
            assert_eq!(after[5], before[5] + 1, "gen clear counted on next probed miss");
            // The clear wiped the ring too (fresh ThreadL1 not needed).
            let s = table.l1_probe_stats();
            assert_eq!(s[0], before[0] + 1);
            assert_eq!(probe_ring_depth(p, a), 0, "gen clear resets the evicted ring");
        }
        // L1_PROBE_ST is process-wide: put back what was there before so a
        // later test in the same binary does not see the probe switched on.
        L1_PROBE_ST.store(prev_flag, Ordering::Relaxed);
    }
}
