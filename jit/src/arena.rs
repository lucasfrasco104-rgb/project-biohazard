//! W^X executable code arena (Android 10-15 SELinux & 16 KiB page safe) +
//! lock-free compiled-function lookup table.

use crate::cpu::SeNtFn64;
use std::collections::HashMap;
use std::ptr;
use std::sync::atomic::{AtomicBool, AtomicPtr, AtomicU64, Ordering};
use std::sync::Mutex;

const CACHE_SLOTS: usize = 1 << 19; // 524,288 slots (~8 MiB, holds full 314k-function RE2 AOT bundle)
const CACHE_MASK: usize = CACHE_SLOTS - 1;
const L1_SLOTS: usize = 4096; // 64 KiB per-thread direct-mapped L1d cache
const L1_MASK: usize = L1_SLOTS - 1;
const CHUNK_SIZE: usize = 4 * 1024 * 1024; // 4 MiB W^X slabs

/// One-time logs for which arena backend is active (dual-map vs legacy).
static DUAL_MAP_LOGGED: AtomicBool = AtomicBool::new(false);
static DUAL_MAP_FAILED_LOGGED: AtomicBool = AtomicBool::new(false);

struct ThreadL1 {
    gen: u64,
    entries: [(u64, usize); L1_SLOTS],
}

thread_local! {
    static L1_CACHE: core::cell::UnsafeCell<ThreadL1> = const {
        core::cell::UnsafeCell::new(ThreadL1 {
            gen: 0,
            entries: [(0, 0); L1_SLOTS],
        })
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
        let cur_gen = self.gen.load(Ordering::Relaxed);
        let idx = Self::l1_idx(target);
        if let Some(hit) = L1_CACHE.with(|cell| unsafe {
            let l1 = &mut *cell.get();
            if l1.gen == cur_gen {
                let (k, raw) = *l1.entries.get_unchecked(idx);
                if k == target && raw != 0 {
                    return Some(Self::unpack(raw));
                }
            } else {
                l1.entries.fill((0, 0));
                l1.gen = cur_gen;
            }
            None
        }) {
            self.l1_hits.fetch_add(1, Ordering::Relaxed);
            return Some(hit);
        }
        self.l1_miss.fetch_add(1, Ordering::Relaxed);

        let h = Self::hash(target);
        let slot0 = unsafe { self.slots.get_unchecked(h) };
        let k0 = slot0.target.load(Ordering::Relaxed);
        let raw = if k0 == target {
            let p = slot0.fn_ptr.load(Ordering::Acquire) as usize;
            if p != 0 { p } else { return None; }
        } else if k0 == 0 {
            return None;
        } else {
            self.get_slow_raw(target, h)?
        };
        L1_CACHE.with(|cell| unsafe {
            let l1 = &mut *cell.get();
            *l1.entries.get_unchecked_mut(idx) = (target, raw);
        });
        Some(Self::unpack(raw))
    }

    #[cold]
    #[inline(never)]
    fn get_slow_raw(&self, target: u64, h: usize) -> Option<usize> {
        self.slow_probes.fetch_add(1, Ordering::Relaxed);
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
        self.fallback.lock().unwrap().get(&target).copied()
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
        (
            self.l1_hits.load(Ordering::Relaxed),
            self.l1_miss.load(Ordering::Relaxed),
            self.slow_probes.load(Ordering::Relaxed),
        )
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
    /// RW alias of the same memfd backing (`base` is the RX alias), or null
    /// on legacy anonymous slabs (see `alloc_dual_slab`).
    rw: *mut u8,
    len: usize,
    used: usize,
}
unsafe impl Send for Slab {}

/// Strict W^X arena: dual-mapped slabs are written through an RW alias and
/// executed through an RX alias of the same memfd backing (no `mprotect` on
/// live code, functions packed 16-byte aligned); legacy slabs fall back to
/// RX -> RW -> copy -> RX + icache flush. Never maps a page
/// PROT_WRITE|PROT_EXEC simultaneously (Android SELinux safe).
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

    /// Try to allocate a dual-mapped slab: one memfd mapped twice, once RX
    /// (executed) and once RW (written), sharing the same backing pages.
    /// This is the same design ART uses for its JIT code cache on Android.
    /// Returns `None` on any failure; the caller falls back to an anonymous
    /// RX slab (old behaviour). The fd is closed once both mappings exist:
    /// the mappings keep the backing alive, so no fd leaks.
    #[cfg(target_os = "linux")]
    fn alloc_dual_slab(size: usize) -> Option<Slab> {
        let fd = unsafe {
            libc::syscall(
                libc::SYS_memfd_create,
                b"re2jit\0".as_ptr() as *const libc::c_char,
                libc::MFD_CLOEXEC,
            )
        };
        if fd < 0 {
            return None;
        }
        let fd = fd as libc::c_int;
        if unsafe { libc::ftruncate(fd, size as libc::off_t) } != 0 {
            unsafe { libc::close(fd) };
            return None;
        }
        let rx = unsafe {
            libc::mmap(
                ptr::null_mut(),
                size,
                libc::PROT_READ | libc::PROT_EXEC,
                libc::MAP_SHARED,
                fd,
                0,
            )
        };
        if rx == libc::MAP_FAILED {
            unsafe { libc::close(fd) };
            return None;
        }
        let rw = unsafe {
            libc::mmap(
                ptr::null_mut(),
                size,
                libc::PROT_READ | libc::PROT_WRITE,
                libc::MAP_SHARED,
                fd,
                0,
            )
        };
        unsafe { libc::close(fd) };
        if rw == libc::MAP_FAILED {
            unsafe { libc::munmap(rx, size) };
            return None;
        }
        Some(Slab {
            base: rx as *mut u8,
            rw: rw as *mut u8,
            len: size,
            used: 0,
        })
    }

    #[cfg(not(target_os = "linux"))]
    fn alloc_dual_slab(_size: usize) -> Option<Slab> {
        None
    }

    fn alloc_slab(&self, min_size: usize) -> Result<Slab, String> {
        let size = (min_size.max(CHUNK_SIZE) + self.page_size - 1) & !(self.page_size - 1);
        if let Some(slab) = Self::alloc_dual_slab(size) {
            if !DUAL_MAP_LOGGED.swap(true, Ordering::Relaxed) {
                eprintln!("[jit] arena: dual-map memfd active (packed emit_live, no mprotect)");
            }
            return Ok(slab);
        }
        if !DUAL_MAP_FAILED_LOGGED.swap(true, Ordering::Relaxed) {
            eprintln!("[jit] arena: memfd dual-map unavailable, using page-per-function emit_live");
        }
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
        Ok(Slab {
            base: p as *mut u8,
            rw: ptr::null_mut(),
            len: size,
            used: 0,
        })
    }

    /// Batch-emit many compiled functions at startup (single RW -> RX mprotect per 4 MiB slab).
    /// Eliminates hundreds of thousands of mprotect syscalls when loading large AOT bundles.
    pub fn emit_batch(&self, slices: &[&[u8]]) -> Result<Vec<*const u8>, String> {
        let mut out = Vec::with_capacity(slices.len());
        if slices.is_empty() {
            return Ok(out);
        }
        let mut slabs = self.slabs.lock().unwrap();
        let mut idx = 0usize;
        while idx < slices.len() {
            let first_need = (slices[idx].len() + 15) & !15;
            if first_need == 0 {
                return Err("empty machine code in batch".into());
            }
            let has_room = slabs
                .last()
                .map(|s| s.used + first_need <= s.len)
                .unwrap_or(false);
            if !has_room {
                let slab = self.alloc_slab(first_need)?;
                slabs.push(slab);
            }
            let slab = slabs.last_mut().unwrap();
            let batch_start = slab.used;
            let mut cursor = batch_start;
            let mut end_idx = idx;
            while end_idx < slices.len() {
                let need = (slices[end_idx].len() + 15) & !15;
                if need == 0 || cursor + need > slab.len {
                    break;
                }
                cursor += need;
                end_idx += 1;
            }
            let page_start = batch_start & !(self.page_size - 1);
            let page_end = (cursor + self.page_size - 1) & !(self.page_size - 1);
            let prot_ptr = unsafe { slab.base.add(page_start) };
            let prot_len = page_end - page_start;
            let dual = !slab.rw.is_null();
            if !dual {
                if unsafe { libc::mprotect(prot_ptr as *mut _, prot_len, libc::PROT_READ | libc::PROT_WRITE) } != 0 {
                    return Err("batch mprotect RW failed".into());
                }
            }
            let mut off = batch_start;
            for code in &slices[idx..end_idx] {
                let need = (code.len() + 15) & !15;
                let dst = unsafe { slab.base.add(off) };
                // Dual-mapped slab: copy through the RW alias at the same offset.
                let wdst = if dual { unsafe { slab.rw.add(off) } } else { dst };
                unsafe {
                    ptr::copy_nonoverlapping(code.as_ptr(), wdst, code.len());
                    if need > code.len() {
                        fill_pad(wdst.add(code.len()), need - code.len());
                    }
                }
                out.push(dst as *const u8);
                off += need;
            }
            if !dual {
                if unsafe { libc::mprotect(prot_ptr as *mut _, prot_len, libc::PROT_READ | libc::PROT_EXEC) } != 0 {
                    return Err("batch mprotect RX failed".into());
                }
            }
            clear_icache(unsafe { slab.base.add(batch_start) }, cursor - batch_start);
            slab.used = cursor;
            idx = end_idx;
        }
        Ok(out)
    }

    /// Concurrent-safe W^X emit for multi-threaded Unity runtime. On dual-mapped
    /// slabs, functions are packed 16-byte aligned and written through the RW
    /// alias, so no live thread executing earlier code can ever hit an RW
    /// transition and no page is wasted per function (H1: ~308 MB RSS in test 1).
    /// On legacy (anonymous) slabs, keeps the old one-fresh-page-per-function
    /// behaviour. Never maps PROT_WRITE|PROT_EXEC simultaneously.
    pub fn emit_live(&self, code: &[u8]) -> Result<*const u8, String> {
        if code.is_empty() {
            return Err("empty machine code".into());
        }
        let mut slabs = self.slabs.lock().unwrap();
        let need = (code.len() + 15) & !15;
        // Packed path: dual-mapped slab with room.
        let packed_ok = slabs
            .last()
            .map(|s| !s.rw.is_null() && s.used + need <= s.len)
            .unwrap_or(false);
        // Legacy path: anonymous slab with room for one fresh page.
        // (A dual slab never takes this path: mprotecting its RX alias would
        // drop PROT_EXEC on a page that may hold packed live code.)
        let need_page = (code.len() + self.page_size - 1) & !(self.page_size - 1);
        let legacy_ok = slabs
            .last()
            .map(|s| {
                s.rw.is_null()
                    && {
                        let aligned = (s.used + self.page_size - 1) & !(self.page_size - 1);
                        aligned + need_page <= s.len
                    }
            })
            .unwrap_or(false);
        if !packed_ok && !legacy_ok {
            let slab = self.alloc_slab(need_page)?;
            slabs.push(slab);
        }
        let slab = slabs.last_mut().unwrap();
        if !slab.rw.is_null() {
            let start_off = slab.used;
            let wdst = unsafe { slab.rw.add(start_off) };
            let dst = unsafe { slab.base.add(start_off) };
            unsafe {
                ptr::copy_nonoverlapping(code.as_ptr(), wdst, code.len());
                if need > code.len() {
                    fill_pad(wdst.add(code.len()), need - code.len());
                }
            }
            // Flush before publishing: the pointer only reaches the CodeTable
            // after this returns, so no thread can execute it unflushed.
            // Flush everything written, including the trap padding.
            clear_icache(dst, need);
            slab.used = start_off + need;
            return Ok(dst);
        }
        let start_off = (slab.used + self.page_size - 1) & !(self.page_size - 1);
        let dst = unsafe { slab.base.add(start_off) };
        if unsafe { libc::mprotect(dst as *mut _, need_page, libc::PROT_READ | libc::PROT_WRITE) } != 0 {
            return Err("mprotect RW failed".into());
        }
        unsafe {
            ptr::copy_nonoverlapping(code.as_ptr(), dst, code.len());
            if need_page > code.len() {
                fill_pad(dst.add(code.len()), need_page - code.len());
            }
        }
        if unsafe { libc::mprotect(dst as *mut _, need_page, libc::PROT_READ | libc::PROT_EXEC) } != 0 {
            return Err("mprotect RX failed".into());
        }
        // Flush everything written, including the trap padding.
        clear_icache(dst, need_page);
        slab.used = start_off + need_page;
        Ok(dst)
    }
}

/// Fill `len` alignment-pad bytes with a trapping instruction so a
/// fall-through past the last real instruction faults loudly at the exact
/// spot, instead of executing zero bytes (on AArch64, 0x00000000 is UDF,
/// not a NOP) or sliding into the next function (NOP fill). On AArch64
/// `len` is a multiple of 4 in practice (fixed 4-byte instructions); a
/// short tail, if any, is left as zeros.
unsafe fn fill_pad(dst: *mut u8, mut len: usize) {
    #[cfg(target_arch = "aarch64")]
    {
        let mut p = dst;
        while len >= 4 {
            // BRK #0 (0xD4200000).
            ptr::write_unaligned(p as *mut u32, 0xD420_0000);
            p = p.add(4);
            len -= 4;
        }
    }
    #[cfg(target_arch = "x86_64")]
    {
        // INT3.
        ptr::write_bytes(dst, 0xCC, len);
        len = 0;
    }
    if len > 0 {
        ptr::write_bytes(dst, 0, len);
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
    // x86_64 has a coherent instruction cache: no explicit flush is needed.
    #[cfg(all(not(target_arch = "aarch64"), target_arch = "x86_64"))]
    {
        let _ = (start, len);
    }
}

// Any other target (e.g. 32-bit ARM) has no icache flush implemented here:
// fail the build loudly instead of silently executing stale instructions.
#[cfg(all(not(target_arch = "aarch64"), not(target_arch = "x86_64")))]
compile_error!("WxArena::clear_icache: no icache flush implemented for this target");
