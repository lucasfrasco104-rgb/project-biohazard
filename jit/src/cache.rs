//! Persistent ASLR-safe on-device relocatable JIT code cache (`<userdir>/jit_cache/`).
//!
//! Format: append-only binary log `<cache_dir>/re2jit-v1-<arch>-<pe_sha16>.bin`.
//! Each record stores the unpatched relocatable machine code + `(offset, helper_id)` table.
//! On reload, `patch_relocs` fills in current-process helper addresses so cached code is
//! 100% ASLR-safe across restarts, and truncated tail records are safely ignored.

use crate::arena::{CodeTable, WxArena};
use crate::cpu::SeNtFn64;
use crate::lower::{arm_tso_mode, host_arm64_caps, patch_relocs, CompiledCode};
use crate::memory::HELPER_COUNT;
use std::fs::{self, File, OpenOptions};
use std::io::{BufReader, BufWriter, Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::Mutex;

pub const CACHE_MAGIC: &[u8; 8] = b"RE2JIT04";
pub const CACHE_VERSION: u32 = 4;
pub const RECORD_MAGIC: u32 = 0x5245_4331; // "REC1"

/// On-disk cap for the mutable Lazy-JIT cache file. The cache grew
/// 110 MiB -> 128 MiB in a single session with no bound; past the cap the
/// JIT keeps working, it just stops persisting new functions (see `append`).
pub const CACHE_MAX_BYTES: u64 = 256 * 1024 * 1024;

pub const FLAG_EH: u32 = 4;

/// Streaming writer for large ASLR-safe relocatable ARM64 AOT bundles so even 300k+
/// functions (e.g. full `re2.exe`) build in < 2 GB RAM on modest host machines.
pub struct AotBundleWriter {
    tmp_path: PathBuf,
    final_path: PathBuf,
    writer: BufWriter<File>,
    total_bytes: u64,
    record_count: usize,
}

impl AotBundleWriter {
    pub fn create(out_path: &Path, pe_size: u64) -> std::io::Result<Self> {
        if let Some(parent) = out_path.parent() {
            fs::create_dir_all(parent)?;
        }
        let tmp_path = out_path.with_extension("bin.tmp");
        let file = File::create(&tmp_path)?;
        let mut writer = BufWriter::with_capacity(4 * 1024 * 1024, file);
        let mut hdr = [0u8; 24];
        hdr[0..8].copy_from_slice(CACHE_MAGIC);
        hdr[8..12].copy_from_slice(&CACHE_VERSION.to_le_bytes());
        hdr[12..16].copy_from_slice(&(HELPER_COUNT as u32).to_le_bytes());
        hdr[16..24].copy_from_slice(&pe_size.to_le_bytes());
        writer.write_all(&hdr)?;
        Ok(Self {
            tmp_path,
            final_path: out_path.to_path_buf(),
            writer,
            total_bytes: 24,
            record_count: 0,
        })
    }

    pub fn write_record(&mut self, va: u64, flags: u32, compiled: &CompiledCode) -> std::io::Result<()> {
        let mut rh = [0u8; 24];
        rh[0..4].copy_from_slice(&RECORD_MAGIC.to_le_bytes());
        rh[4..12].copy_from_slice(&va.to_le_bytes());
        rh[12..16].copy_from_slice(&flags.to_le_bytes());
        rh[16..20].copy_from_slice(&(compiled.bytes.len() as u32).to_le_bytes());
        rh[20..24].copy_from_slice(&(compiled.relocs.len() as u32).to_le_bytes());
        self.writer.write_all(&rh)?;
        for &(off, id) in &compiled.relocs {
            let mut rb = [0u8; 8];
            rb[0..4].copy_from_slice(&off.to_le_bytes());
            rb[4..6].copy_from_slice(&id.to_le_bytes());
            self.writer.write_all(&rb)?;
        }
        self.writer.write_all(&compiled.bytes)?;
        self.total_bytes += 24 + (compiled.relocs.len() as u64) * 8 + (compiled.bytes.len() as u64);
        self.record_count += 1;
        Ok(())
    }

    pub fn finish(mut self) -> std::io::Result<(usize, u64)> {
        self.writer.flush()?;
        drop(self.writer);
        fs::rename(&self.tmp_path, &self.final_path)?;
        Ok((self.record_count, self.total_bytes))
    }
}

/// Write a complete ASLR-safe relocatable ARM64 AOT bundle in one call.
pub fn write_aot_bundle(
    out_path: &Path,
    pe_size: u64,
    records: &[(u64, u32, CompiledCode)],
) -> std::io::Result<u64> {
    let mut w = AotBundleWriter::create(out_path, pe_size)?;
    for (va, flags, compiled) in records {
        w.write_record(*va, *flags, compiled)?;
    }
    let (_, bytes) = w.finish()?;
    Ok(bytes)
}

struct LoadResult {
    header_ok: bool,
    loaded: usize,
    valid_len: u64,
    skipped_dups: usize,
    kept_raw: Vec<u8>,
    /// `emit_batch` (arena `mmap`) failed mid-load: the file on disk is
    /// intact, only this session ran out of memory. Must never be treated
    /// like a bad header (which truncates the file).
    arena_failed: bool,
}

fn load_cache_file(
    path: &Path,
    pe_size: u64,
    arena: &WxArena,
    nt_table: &CodeTable,
    skip_existing: bool,
) -> LoadResult {
    let mut loaded = 0usize;
    let mut valid_len = 0u64;
    let mut header_ok = false;
    let mut skipped_dups = 0usize;
    let mut kept_raw: Vec<u8> = Vec::new();

    // Buffered reads: without this, the per-record `read_exact` calls below
    // cost ~3 `read` syscalls per record (~128k syscalls for a 42k-function
    // cache at boot). 1 MiB keeps the boot-time peak low.
    if let Ok(file) = File::open(path) {
        let mut f = std::io::BufReader::with_capacity(1024 * 1024, file);
        let mut hdr = [0u8; 24];
        if f.read_exact(&mut hdr).is_ok()
            && &hdr[0..8] == CACHE_MAGIC
            && u32::from_le_bytes(hdr[8..12].try_into().unwrap()) == CACHE_VERSION
            && u32::from_le_bytes(hdr[12..16].try_into().unwrap()) == HELPER_COUNT as u32
            && u64::from_le_bytes(hdr[16..24].try_into().unwrap()) == pe_size
        {
            header_ok = true;
            valid_len = 24;
            let mut rec_hdr = [0u8; 24];
            // Batch-emit in ~16 MiB chunks to bound peak RAM while keeping mprotect count minimal.
            let mut pending_meta: Vec<(u64, u32)> = Vec::new();
            let mut pending_code: Vec<Vec<u8>> = Vec::new();
            let mut pending_bytes = 0usize;
            let flush_batch = |meta: &mut Vec<(u64, u32)>,
                               code: &mut Vec<Vec<u8>>,
                               bytes: &mut usize,
                               loaded: &mut usize| -> bool {
                if code.is_empty() {
                    return true;
                }
                let slices: Vec<&[u8]> = code.iter().map(|v| v.as_slice()).collect();
                let Ok(ptrs) = arena.emit_batch(&slices) else {
                    return false;
                };
                for ((va, flags), ptr) in meta.drain(..).zip(ptrs.into_iter()) {
                    let func: SeNtFn64 = unsafe { core::mem::transmute(ptr) };
                    let has_eh = (flags & FLAG_EH) != 0;
                    nt_table.insert_tagged(va, func, has_eh);
                    *loaded += 1;
                }
                code.clear();
                *bytes = 0;
                true
            };
            // Reused across records: the old code allocated 2 fresh Vecs per
            // record (~85k allocations for the test-2 cache).
            let mut rel_buf: Vec<u8> = Vec::new();
            let mut code_buf: Vec<u8> = Vec::new();
            while f.read_exact(&mut rec_hdr).is_ok() {
                let rmagic = u32::from_le_bytes(rec_hdr[0..4].try_into().unwrap());
                if rmagic != RECORD_MAGIC {
                    break;
                }
                let va = u64::from_le_bytes(rec_hdr[4..12].try_into().unwrap());
                let flags = u32::from_le_bytes(rec_hdr[12..16].try_into().unwrap());
                let code_len = u32::from_le_bytes(rec_hdr[16..20].try_into().unwrap()) as usize;
                let reloc_count = u32::from_le_bytes(rec_hdr[20..24].try_into().unwrap()) as usize;
                if code_len == 0 || code_len > 4 * 1024 * 1024 || reloc_count > 65536 {
                    break;
                }
                rel_buf.resize(reloc_count * 8, 0);
                if f.read_exact(&mut rel_buf).is_err() {
                    break;
                }
                code_buf.resize(code_len, 0);
                if f.read_exact(&mut code_buf).is_err() {
                    break;
                }
                // Only count this record as valid AFTER its relocs patch
                // successfully: a record with a bad helper id fails the patch
                // deterministically on every boot, and counting it here would
                // preserve it forever (via `set_len(valid_len)`) while hiding
                // every function after it from the cache.
                let rec_len = 24 + (reloc_count as u64) * 8 + (code_len as u64);
                if skip_existing && nt_table.get_tagged(va).is_some() {
                    skipped_dups += 1;
                    valid_len += rec_len;
                    continue;
                }
                let mut relocs = Vec::with_capacity(reloc_count);
                for i in 0..reloc_count {
                    let off = u32::from_le_bytes(rel_buf[i * 8..i * 8 + 4].try_into().unwrap());
                    let id = u16::from_le_bytes(rel_buf[i * 8 + 4..i * 8 + 6].try_into().unwrap());
                    relocs.push((off, id));
                }
                if patch_relocs(&mut code_buf, &relocs).is_err() {
                    break;
                }
                valid_len += rec_len;
                if skip_existing {
                    kept_raw.extend_from_slice(&rec_hdr);
                    kept_raw.extend_from_slice(&rel_buf);
                    kept_raw.extend_from_slice(&code_buf);
                }
                pending_bytes += code_buf.len();
                pending_meta.push((va, flags));
                // take() leaves an empty Vec with its capacity behind, so the
                // next record reuses the same allocation.
                pending_code.push(std::mem::take(&mut code_buf));
                if pending_bytes >= 16 * 1024 * 1024 {
                    if !flush_batch(&mut pending_meta, &mut pending_code, &mut pending_bytes, &mut loaded) {
                        return LoadResult { header_ok: false, loaded, valid_len: 0, skipped_dups, kept_raw: Vec::new(), arena_failed: true };
                    }
                }
            }
            if !flush_batch(&mut pending_meta, &mut pending_code, &mut pending_bytes, &mut loaded) {
                return LoadResult { header_ok: false, loaded, valid_len: 0, skipped_dups, kept_raw: Vec::new(), arena_failed: true };
            }
        }
    }
    LoadResult { header_ok, loaded, valid_len, skipped_dups, kept_raw, arena_failed: false }
}

/// Find the highest-capability compatible bundled AOT file in `dir`:
/// `re2jit-v{CACHE_VERSION}-{arch}-aot-c{aot_caps}-t{tso}-{pe_sha16}.bin`
/// where `(aot_caps & host_caps) == aot_caps` (so portable `c0` bundles load on all ARM64 devices,
/// while `c7` bundles load on LSE+FP16+DotProd devices and fall back cleanly on older CPUs).
fn find_compatible_aot_bundle(
    dir: &Path,
    arch: &str,
    host_caps: u32,
    tso: u32,
    pe_sha16: &str,
) -> Option<PathBuf> {
    let prefix = format!("re2jit-v{CACHE_VERSION}-{arch}-aot-c");
    let suffix = format!("-t{tso}-{pe_sha16}.bin");
    let mut best: Option<(u32, PathBuf)> = None;
    if let Ok(entries) = fs::read_dir(dir) {
        for entry in entries.flatten() {
            let name = entry.file_name();
            let Some(s) = name.to_str() else { continue };
            if !s.starts_with(&prefix) || !s.ends_with(&suffix) {
                continue;
            }
            let mid = &s[prefix.len()..s.len() - suffix.len()];
            let Ok(aot_caps) = mid.parse::<u32>() else { continue };
            if (aot_caps & host_caps) == aot_caps {
                if best.as_ref().map(|(c, _)| aot_caps.count_ones() >= c.count_ones()).unwrap_or(true) {
                    best = Some((aot_caps, entry.path()));
                }
            }
        }
    }
    best.map(|(_, p)| p)
}

pub struct DiskCache {
    path: PathBuf,
    writer: Mutex<Option<BufWriter<File>>>,
    /// Bytes already in the file (set to its size at open, then grown per append).
    written: AtomicU64,
    /// Whether the "cache full" warning was already logged once.
    full_logged: AtomicBool,
    /// Bytes buffered (not yet flushed) in the BufWriter.
    since_flush: Mutex<u64>,
}

impl DiskCache {
    pub fn open_and_load(
        cache_dir: &str,
        pe_sha16: &str,
        pe_size: u64,
        arena: &WxArena,
        nt_table: &CodeTable,
    ) -> (Option<Self>, usize) {
        if cache_dir.is_empty() {
            return (None, 0);
        }
        let dir = PathBuf::from(cache_dir);
        if fs::create_dir_all(&dir).is_err() {
            return (None, 0);
        }
        let arch = if cfg!(target_arch = "aarch64") {
            "aarch64"
        } else if cfg!(target_arch = "x86_64") {
            "x86_64"
        } else {
            "other"
        };
        let caps = host_arm64_caps();
        let tso = arm_tso_mode();
        // Remove stale older-version cache files so upgrades don't leave hundreds of MB behind.
        if let Ok(entries) = fs::read_dir(&dir) {
            let cur_prefix = format!("re2jit-v{CACHE_VERSION}-");
            for entry in entries.flatten() {
                let name = entry.file_name();
                if let Some(s) = name.to_str() {
                    if s.starts_with("re2jit-v") && s.ends_with(".bin") && !s.starts_with(&cur_prefix) {
                        let _ = fs::remove_file(entry.path());
                    }
                }
            }
        }

        // 1. Load optional read-only Self-Build AOT bundle first (if seeded from APK assets/aot/).
        let aot_loaded = if let Some(aot_path) = find_compatible_aot_bundle(&dir, arch, caps, tso, pe_sha16) {
            let res = load_cache_file(&aot_path, pe_size, arena, nt_table, false);
            if res.loaded > 0 {
                eprintln!(
                    "[jit] aot bundle path={} loaded={} bytes={}",
                    aot_path.display(),
                    res.loaded,
                    res.valid_len
                );
            }
            res.loaded
        } else {
            0
        };

        // 2. Load mutable Lazy-JIT cache on top (skipping any VAs already covered by AOT so old
        //    Lazy-JIT code never overwrites AOT or wastes hundreds of MiB of RWX RAM / swap).
        let path = dir.join(format!("re2jit-v{CACHE_VERSION}-{arch}-c{caps}-t{tso}-{pe_sha16}.bin"));
        let res = load_cache_file(&path, pe_size, arena, nt_table, aot_loaded > 0);
        let loaded = aot_loaded + res.loaded;
        let mut valid_len = res.valid_len;

        let writer_file = if res.arena_failed {
            // Arena OOM mid-load: the file on disk is intact (only this
            // session ran out of RAM while emitting). Never truncate it:
            // open append-only at the end; records past the loaded prefix
            // stay in place and load normally on the next boot.
            eprintln!("[jit] cache load stopped early (arena out of memory); keeping file intact");
            let mut f = OpenOptions::new().read(true).write(true).open(&path).ok();
            if let Some(ref mut file) = f {
                let _ = file.seek(SeekFrom::End(0));
                valid_len = fs::metadata(&path).map(|m| m.len()).unwrap_or(0);
            }
            f
        } else if res.header_ok && res.skipped_dups == 0 {
            let mut f = OpenOptions::new().read(true).write(true).open(&path).ok();
            if let Some(ref mut file) = f {
                let _ = file.set_len(valid_len);
                let _ = file.seek(SeekFrom::End(0));
            }
            f
        } else {
            // Fresh cache or compacting an old Lazy-JIT cache that had AOT-covered duplicates.
            let mut f = OpenOptions::new()
                .create(true)
                .truncate(true)
                .write(true)
                .open(&path)
                .ok();
            if let Some(ref mut file) = f {
                let mut hdr = [0u8; 24];
                hdr[0..8].copy_from_slice(CACHE_MAGIC);
                hdr[8..12].copy_from_slice(&CACHE_VERSION.to_le_bytes());
                hdr[12..16].copy_from_slice(&(HELPER_COUNT as u32).to_le_bytes());
                hdr[16..24].copy_from_slice(&pe_size.to_le_bytes());
                if file.write_all(&hdr).is_err() || (!res.kept_raw.is_empty() && file.write_all(&res.kept_raw).is_err()) {
                    f = None;
                } else {
                    let new_len = 24u64 + (res.kept_raw.len() as u64);
                    if res.skipped_dups > 0 {
                        eprintln!(
                            "[jit] compacted overlay cache: dropped {} AOT-covered duplicates ({} -> {} bytes)",
                            res.skipped_dups, valid_len, new_len
                        );
                    }
                    valid_len = new_len;
                }
            }
            f
        };

        // Buffer appends: the old code did one unbuffered write() syscall per
        // lazily compiled function (~19.7k ~1 KiB writes during test 1, on
        // the compiling game thread). Flush at most once per MiB; a kill
        // loses at most the buffered tail, and the loader ignores a truncated
        // tail record, so this cannot corrupt the cache.
        let writer = writer_file.map(|file| BufWriter::with_capacity(256 * 1024, file));

        eprintln!(
            "[jit] cache path={} loaded={} bytes={}",
            path.display(),
            loaded,
            valid_len
        );

        (
            Some(Self {
                path,
                writer: Mutex::new(writer),
                written: AtomicU64::new(valid_len),
                full_logged: AtomicBool::new(false),
                since_flush: Mutex::new(0),
            }),
            loaded,
        )
    }

    pub fn append(&self, va: u64, flags: u32, unpatched: &CompiledCode) {
        // Disk cap: stop persisting new functions instead of growing the
        // file without bound. The JIT keeps compiling and running; only the
        // on-disk cache stops growing until it is cleared or the cap raised.
        let rec_len = 24u64 + (unpatched.relocs.len() as u64) * 8 + (unpatched.bytes.len() as u64);
        if self.written.load(Ordering::Relaxed) + rec_len > CACHE_MAX_BYTES {
            if !self.full_logged.swap(true, Ordering::Relaxed) {
                eprintln!(
                    "[jit] cache full ({} MiB), append disabled",
                    CACHE_MAX_BYTES / (1024 * 1024)
                );
            }
            return;
        }
        let Ok(mut guard) = self.writer.lock() else {
            return;
        };
        let Some(ref mut f) = *guard else {
            return;
        };
        let mut buf = Vec::with_capacity(24 + unpatched.relocs.len() * 8 + unpatched.bytes.len());
        buf.extend_from_slice(&RECORD_MAGIC.to_le_bytes());
        buf.extend_from_slice(&va.to_le_bytes());
        buf.extend_from_slice(&flags.to_le_bytes());
        buf.extend_from_slice(&(unpatched.bytes.len() as u32).to_le_bytes());
        buf.extend_from_slice(&(unpatched.relocs.len() as u32).to_le_bytes());
        for &(off, id) in &unpatched.relocs {
            buf.extend_from_slice(&off.to_le_bytes());
            buf.extend_from_slice(&id.to_le_bytes());
            buf.extend_from_slice(&0u16.to_le_bytes());
        }
        buf.extend_from_slice(&unpatched.bytes);
        if f.write_all(&buf).is_err() {
            *guard = None;
            return;
        } else {
            self.written.fetch_add(rec_len, Ordering::Relaxed);
        }
        if let Ok(mut n) = self.since_flush.lock() {
            *n += buf.len() as u64;
            if *n >= 1024 * 1024 {
                if f.flush().is_err() {
                    *guard = None;
                    return;
                }
                *n = 0;
            }
        }
    }

    pub fn path(&self) -> &PathBuf {
        &self.path
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::lower::CompiledCode;

    #[test]
    fn aot_bundle_caps_compat_and_lazy_overlay() {
        let dir = std::env::temp_dir().join(format!("re2_aot_test_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();

        let arch = if cfg!(target_arch = "aarch64") {
            "aarch64"
        } else if cfg!(target_arch = "x86_64") {
            "x86_64"
        } else {
            "other"
        };
        let tso = arm_tso_mode();
        let sha16 = "766387df4077a58c";
        let pe_size = 0x9bba000u64;
        let mk_dummy = || CompiledCode {
            bytes: vec![0xC3, 0x90, 0x90, 0x90],
            relocs: vec![],
        };

        // Portable c0 AOT bundle matches any host_caps (0, 1, 7, ...)
        let aot_c0 = dir.join(format!("re2jit-v{CACHE_VERSION}-{arch}-aot-c0-t{tso}-{sha16}.bin"));
        let written = write_aot_bundle(
            &aot_c0,
            pe_size,
            &[(0x14000_1000, 0, mk_dummy()), (0x14000_2000, FLAG_EH, mk_dummy())],
        )
        .unwrap();
        assert!(written > 24);

        // Caps compatibility logic: c7 requires host_caps & 7 == 7, c0 matches any host_caps
        let aot_c7 = dir.join(format!("re2jit-v{CACHE_VERSION}-{arch}-aot-c7-t{tso}-{sha16}.bin"));
        write_aot_bundle(&aot_c7, pe_size, &[(0x14000_3000, 0, mk_dummy())]).unwrap();
        assert_eq!(find_compatible_aot_bundle(&dir, arch, 0, tso, sha16), Some(aot_c0.clone()));
        assert_eq!(find_compatible_aot_bundle(&dir, arch, 7, tso, sha16), Some(aot_c7.clone()));
        let _ = fs::remove_file(&aot_c7);

        let arena = WxArena::new();
        let table = CodeTable::new();
        let (dc, loaded) = DiskCache::open_and_load(dir.to_str().unwrap(), sha16, pe_size, &arena, &table);
        assert!(dc.is_some());
        assert_eq!(loaded, 2);
        assert_eq!(table.get_tagged(0x14000_1000).map(|(_, eh)| eh), Some(false));
        assert_eq!(table.get_tagged(0x14000_2000).map(|(_, eh)| eh), Some(true));
        // Appending a new Lazy-JIT function writes to mutable cache, not AOT bundle
        let aot_len_before = fs::metadata(&aot_c0).unwrap().len();
        dc.as_ref().unwrap().append(0x14000_4000, 0, &mk_dummy());
        assert_eq!(fs::metadata(&aot_c0).unwrap().len(), aot_len_before);
        let _ = fs::remove_dir_all(&dir);
    }
}
