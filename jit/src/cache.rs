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
use std::time::{Duration, Instant};
use std::path::{Path, PathBuf};
use std::sync::Mutex;

pub const CACHE_MAGIC: &[u8; 8] = b"RE2JIT04";
pub const CACHE_VERSION: u32 = 4;
pub const RECORD_MAGIC: u32 = 0x5245_4331; // "REC1"
/// Bump when helper semantics change without HELPER_COUNT changing. The mutable
/// cache filename carries both values so incompatible caches never share a file.
pub const HELPER_ABI: u32 = 1;
/// Stop persisting new functions past this size instead of growing without bound.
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
        self.writer.get_ref().sync_all()?;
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
    file_len: u64,
    skipped_dups: usize,
    skipped_patch: usize,
    kept_raw: Vec<u8>,
    stop_reason: &'static str,
    stop_offset: u64,
    detail: String,
    /// Arena OOM mid-load: file is intact, only this session ran out of memory.
    /// Caller must not truncate/rewrite it.
    preserve_only: bool,
}

impl LoadResult {
    fn empty(stop_reason: &'static str, file_len: u64, detail: String) -> Self {
        Self {
            header_ok: false,
            loaded: 0,
            valid_len: 0,
            file_len,
            skipped_dups: 0,
            skipped_patch: 0,
            kept_raw: Vec::new(),
            stop_reason,
            stop_offset: 0,
            detail,
            preserve_only: false,
        }
    }
}

fn load_cache_file(
    path: &Path,
    pe_size: u64,
    arena: &WxArena,
    nt_table: &CodeTable,
    skip_existing: bool,
) -> LoadResult {
    let file_len = fs::metadata(path).map(|m| m.len()).unwrap_or(0);
    let file = match File::open(path) {
        Ok(f) => f,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => {
            return LoadResult::empty("absent", 0, String::new());
        }
        Err(e) => {
            return LoadResult::empty("open_error", file_len, format!("{e}"));
        }
    };
    // Buffered reads: per-record read_exact on a raw File costs ~3 syscalls/record.
    let mut f = BufReader::with_capacity(1024 * 1024, file);
    let mut hdr = [0u8; 24];
    if let Err(e) = f.read_exact(&mut hdr) {
        let reason = if file_len == 0 { "empty" } else { "short_header" };
        return LoadResult::empty(reason, file_len, format!("{e}"));
    }
    let got_version = u32::from_le_bytes(hdr[8..12].try_into().unwrap());
    let got_helpers = u32::from_le_bytes(hdr[12..16].try_into().unwrap());
    let got_pe_size = u64::from_le_bytes(hdr[16..24].try_into().unwrap());
    if &hdr[0..8] != CACHE_MAGIC
        || got_version != CACHE_VERSION
        || got_helpers != HELPER_COUNT as u32
        || got_pe_size != pe_size
    {
        return LoadResult::empty(
            "header_mismatch",
            file_len,
            format!(
                "magic_ok={} version={} (want {}) helpers={} (want {}) pe_size={} (want {})",
                &hdr[0..8] == CACHE_MAGIC,
                got_version,
                CACHE_VERSION,
                got_helpers,
                HELPER_COUNT,
                got_pe_size,
                pe_size
            ),
        );
    }

    let mut loaded = 0usize;
    let mut valid_len = 24u64;
    let mut skipped_dups = 0usize;
    let mut skipped_patch = 0usize;
    let mut kept_raw: Vec<u8> = Vec::new();
    let mut stop_reason = "eof";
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

    loop {
        let rec_offset = valid_len;
        if f.read_exact(&mut rec_hdr).is_err() {
            stop_reason = if rec_offset >= file_len { "eof" } else { "truncated_tail" };
            break;
        }
        let rmagic = u32::from_le_bytes(rec_hdr[0..4].try_into().unwrap());
        if rmagic != RECORD_MAGIC {
            stop_reason = "bad_record_magic";
            break;
        }
        let va = u64::from_le_bytes(rec_hdr[4..12].try_into().unwrap());
        let flags = u32::from_le_bytes(rec_hdr[12..16].try_into().unwrap());
        let code_len = u32::from_le_bytes(rec_hdr[16..20].try_into().unwrap()) as usize;
        let reloc_count = u32::from_le_bytes(rec_hdr[20..24].try_into().unwrap()) as usize;
        if code_len == 0 || code_len > 4 * 1024 * 1024 || reloc_count > 65536 {
            stop_reason = "bad_record_size";
            break;
        }
        let mut rel_buf = vec![0u8; reloc_count * 8];
        if f.read_exact(&mut rel_buf).is_err() {
            stop_reason = "truncated_tail";
            break;
        }
        let mut code_buf = vec![0u8; code_len];
        if f.read_exact(&mut code_buf).is_err() {
            stop_reason = "truncated_tail";
            break;
        }
        let rec_len = 24 + (reloc_count as u64) * 8 + (code_len as u64);
        if skip_existing && nt_table.get_tagged(va).is_some() {
            skipped_dups += 1;
            valid_len += rec_len;
            continue;
        }
        // Keep the unpatched bytes aside; only records that patch cleanly may
        // enter kept_raw (compaction must never perpetuate a poison record).
        let raw_code = if skip_existing { Some(code_buf.clone()) } else { None };
        let mut relocs = Vec::with_capacity(reloc_count);
        for i in 0..reloc_count {
            let off = u32::from_le_bytes(rel_buf[i * 8..i * 8 + 4].try_into().unwrap());
            let id = u16::from_le_bytes(rel_buf[i * 8 + 4..i * 8 + 6].try_into().unwrap());
            relocs.push((off, id));
        }
        if let Err(e) = patch_relocs(&mut code_buf, &relocs) {
            // Framing is intact, so the next record offset is known exactly:
            // skip this record and keep loading instead of hiding the rest.
            skipped_patch += 1;
            if skipped_patch <= 5 {
                eprintln!("[jit] cache skip bad-patch record va=0x{va:x} offset={rec_offset} err={e}");
            }
            valid_len += rec_len;
            continue;
        }
        valid_len += rec_len;
        if let Some(raw) = raw_code {
            kept_raw.extend_from_slice(&rec_hdr);
            kept_raw.extend_from_slice(&rel_buf);
            kept_raw.extend_from_slice(&raw);
        }
        pending_bytes += code_buf.len();
        pending_meta.push((va, flags));
        pending_code.push(code_buf);
        if pending_bytes >= 16 * 1024 * 1024
            && !flush_batch(&mut pending_meta, &mut pending_code, &mut pending_bytes, &mut loaded)
        {
            return LoadResult {
                header_ok: true,
                loaded,
                valid_len,
                file_len,
                skipped_dups,
                skipped_patch,
                kept_raw: Vec::new(),
                stop_reason: "arena_failed",
                stop_offset: valid_len,
                detail: String::new(),
                preserve_only: true,
            };
        }
    }
    if !flush_batch(&mut pending_meta, &mut pending_code, &mut pending_bytes, &mut loaded) {
        return LoadResult {
            header_ok: true,
            loaded,
            valid_len,
            file_len,
            skipped_dups,
            skipped_patch,
            kept_raw: Vec::new(),
            stop_reason: "arena_failed",
            stop_offset: valid_len,
            detail: String::new(),
            preserve_only: true,
        };
    }
    LoadResult {
        header_ok: true,
        loaded,
        valid_len,
        file_len,
        skipped_dups,
        skipped_patch,
        kept_raw,
        stop_reason,
        stop_offset: valid_len,
        detail: String::new(),
        preserve_only: false,
    }
}

fn sync_parent_dir(path: &Path) {
    if let Some(parent) = path.parent() {
        if let Ok(dir) = File::open(parent) {
            let _ = dir.sync_all();
        }
    }
}

fn bad_path(path: &Path) -> PathBuf {
    let mut s = path.as_os_str().to_os_string();
    s.push(".bad");
    PathBuf::from(s)
}

/// Preserve an incompatible/corrupt cache as `<name>.bad` (one generation)
/// instead of truncating it in silence. Returns false if preservation failed,
/// in which case the caller must not touch the original file.
fn preserve_as_bad(path: &Path, why: &str) -> bool {
    let bad = bad_path(path);
    match fs::rename(path, &bad) {
        Ok(()) => {
            sync_parent_dir(path);
            eprintln!("[jit] cache preserved {} -> {} ({why})", path.display(), bad.display());
            true
        }
        Err(e) => {
            eprintln!("[jit] cache preserve failed {} ({why}): {e}; keeping original untouched", path.display());
            false
        }
    }
}

/// Copy only the unreadable tail `[valid_len..file_len]` to `<name>.bad`
/// before the caller truncates it away. False = do not truncate.
fn preserve_tail(path: &Path, valid_len: u64, file_len: u64) -> bool {
    if file_len <= valid_len {
        return true;
    }
    let bad = bad_path(path);
    let tmp = bad.with_extension("bad.tmp");
    let copied = (|| -> std::io::Result<()> {
        let mut src = File::open(path)?;
        src.seek(SeekFrom::Start(valid_len))?;
        let mut dst = File::create(&tmp)?;
        std::io::copy(&mut src.take(file_len - valid_len), &mut dst)?;
        dst.sync_all()?;
        drop(dst);
        fs::rename(&tmp, &bad)?;
        Ok(())
    })();
    match copied {
        Ok(()) => {
            sync_parent_dir(path);
            eprintln!(
                "[jit] cache tail preserved {} bytes -> {}",
                file_len - valid_len,
                bad.display()
            );
            true
        }
        Err(e) => {
            let _ = fs::remove_file(&tmp);
            eprintln!("[jit] cache tail preserve failed {}: {e}; keeping original untouched", path.display());
            false
        }
    }
}

fn write_cache_header(file: &mut File, pe_size: u64) -> std::io::Result<()> {
    let mut hdr = [0u8; 24];
    hdr[0..8].copy_from_slice(CACHE_MAGIC);
    hdr[8..12].copy_from_slice(&CACHE_VERSION.to_le_bytes());
    hdr[12..16].copy_from_slice(&(HELPER_COUNT as u32).to_le_bytes());
    hdr[16..24].copy_from_slice(&pe_size.to_le_bytes());
    file.write_all(&hdr)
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

struct WriterState {
    file: File,
    written: u64,
    bytes_since_sync: u64,
    last_sync: Instant,
    full_logged: bool,
    sync_error_logged: bool,
    write_error_logged: bool,
}

impl WriterState {
    fn new(file: File, written: u64) -> Self {
        Self {
            file,
            written,
            bytes_since_sync: 0,
            last_sync: Instant::now(),
            full_logged: false,
            sync_error_logged: false,
            write_error_logged: false,
        }
    }

    fn sync_now(&mut self) {
        if self.bytes_since_sync == 0 {
            return;
        }
        match self.file.sync_data() {
            Ok(()) => {
                self.bytes_since_sync = 0;
                self.last_sync = Instant::now();
            }
            Err(e) => {
                if !self.sync_error_logged {
                    eprintln!("[jit] cache sync_data failed: {e}");
                    self.sync_error_logged = true;
                }
            }
        }
    }
}

pub struct DiskCache {
    path: PathBuf,
    writer: Mutex<Option<WriterState>>,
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
                        let len = entry.metadata().map(|m| m.len()).unwrap_or(0);
                        eprintln!("[jit] cache removing stale {s} ({len} bytes)");
                        let _ = fs::remove_file(entry.path());
                    }
                }
            }
        }

        // 1. Load optional read-only Self-Build AOT bundle first (if seeded from APK assets/aot/).
        let aot_loaded = if let Some(aot_path) = find_compatible_aot_bundle(&dir, arch, caps, tso, pe_sha16) {
            let res = load_cache_file(&aot_path, pe_size, arena, nt_table, false);
            if res.loaded > 0 || res.stop_reason != "eof" {
                eprintln!(
                    "[jit] aot bundle path={} loaded={} bytes={} file_len={} stop={}@{} {}",
                    aot_path.display(),
                    res.loaded,
                    res.valid_len,
                    res.file_len,
                    res.stop_reason,
                    res.stop_offset,
                    res.detail
                );
            }
            res.loaded
        } else {
            0
        };

        // 2. Load mutable Lazy-JIT cache on top (skipping any VAs already covered by AOT so old
        //    Lazy-JIT code never overwrites AOT or wastes hundreds of MiB of RWX RAM / swap).
        //    The filename carries HELPER_COUNT/HELPER_ABI: a build with different helpers
        //    gets its own file instead of truncating the previous cache to 24 bytes.
        let mut path = dir.join(format!(
            "re2jit-v{CACHE_VERSION}-{arch}-c{caps}-t{tso}-h{HELPER_COUNT}a{HELPER_ABI}-{pe_sha16}.bin"
        ));
        let legacy_path = dir.join(format!("re2jit-v{CACHE_VERSION}-{arch}-c{caps}-t{tso}-{pe_sha16}.bin"));
        let skip_existing = aot_loaded > 0;
        let res = if !path.exists() && legacy_path.exists() {
            // One-time migration from the pre-helper-count filename. A compatible
            // legacy cache is renamed so the warm cache survives the update; an
            // incompatible one is preserved as .bad, never silently truncated.
            let legacy_res = load_cache_file(&legacy_path, pe_size, arena, nt_table, skip_existing);
            if legacy_res.header_ok {
                match fs::rename(&legacy_path, &path) {
                    Ok(()) => {
                        sync_parent_dir(&path);
                        eprintln!(
                            "[jit] cache migrated {} -> {} ({} bytes)",
                            legacy_path.display(),
                            path.display(),
                            legacy_res.file_len
                        );
                    }
                    Err(e) => {
                        eprintln!("[jit] cache migration rename failed: {e}; using legacy path this session");
                        path = legacy_path.clone();
                    }
                }
                legacy_res
            } else {
                eprintln!(
                    "[jit] cache legacy incompatible stop={} {}",
                    legacy_res.stop_reason, legacy_res.detail
                );
                if legacy_res.file_len > 0 {
                    preserve_as_bad(&legacy_path, "legacy header incompatible");
                }
                load_cache_file(&path, pe_size, arena, nt_table, skip_existing)
            }
        } else {
            if legacy_path.exists() {
                let len = fs::metadata(&legacy_path).map(|m| m.len()).unwrap_or(0);
                eprintln!(
                    "[jit] cache legacy file ignored (new-name cache exists): {} ({len} bytes)",
                    legacy_path.display()
                );
            }
            load_cache_file(&path, pe_size, arena, nt_table, skip_existing)
        };
        let loaded = aot_loaded + res.loaded;
        let mut valid_len = res.valid_len;

        let writer_file: Option<File> = if res.preserve_only {
            eprintln!(
                "[jit] cache load stopped early (arena out of memory); keeping {} intact, writer disabled this session",
                path.display()
            );
            valid_len = res.file_len;
            None
        } else if res.header_ok && res.skipped_dups == 0 {
            if res.file_len > res.valid_len && !preserve_tail(&path, res.valid_len, res.file_len) {
                None
            } else {
                match OpenOptions::new().read(true).write(true).open(&path) {
                    Ok(mut file) => {
                        let ok = file.set_len(res.valid_len).is_ok()
                            && file.seek(SeekFrom::Start(res.valid_len)).is_ok()
                            && file.sync_all().is_ok();
                        if ok {
                            Some(file)
                        } else {
                            eprintln!("[jit] cache open/truncate failed for {}; writer disabled", path.display());
                            None
                        }
                    }
                    Err(e) => {
                        eprintln!("[jit] cache reopen failed {}: {e}", path.display());
                        None
                    }
                }
            }
        } else if res.header_ok {
            // Compaction (AOT-covered duplicates dropped): write tmp + sync + rename
            // so a kill mid-rewrite cannot lose the whole cache.
            let tmp_path = path.with_extension("bin.tmp");
            let compacted = (|| -> std::io::Result<File> {
                {
                    let mut tmp = File::create(&tmp_path)?;
                    write_cache_header(&mut tmp, pe_size)?;
                    tmp.write_all(&res.kept_raw)?;
                    tmp.sync_all()?;
                }
                fs::rename(&tmp_path, &path)?;
                sync_parent_dir(&path);
                let mut file = OpenOptions::new().read(true).write(true).open(&path)?;
                file.seek(SeekFrom::End(0))?;
                Ok(file)
            })();
            match compacted {
                Ok(file) => {
                    let new_len = 24u64 + (res.kept_raw.len() as u64);
                    eprintln!(
                        "[jit] compacted overlay cache: dropped {} AOT-covered duplicates ({} -> {} bytes)",
                        res.skipped_dups, valid_len, new_len
                    );
                    valid_len = new_len;
                    Some(file)
                }
                Err(e) => {
                    let _ = fs::remove_file(&tmp_path);
                    eprintln!("[jit] cache compaction failed {}: {e}; original kept, writer disabled", path.display());
                    None
                }
            }
        } else {
            // Absent/empty/incompatible header. Preserve any existing bytes as .bad
            // first; only then create a fresh cache. Never truncate in silence.
            let preserved = res.file_len == 0 || preserve_as_bad(&path, res.stop_reason);
            if !preserved {
                None
            } else {
                let created = (|| -> std::io::Result<File> {
                    let mut file = OpenOptions::new().create(true).truncate(true).write(true).open(&path)?;
                    write_cache_header(&mut file, pe_size)?;
                    file.sync_all()?;
                    sync_parent_dir(&path);
                    Ok(file)
                })();
                match created {
                    Ok(file) => {
                        valid_len = 24;
                        Some(file)
                    }
                    Err(e) => {
                        eprintln!("[jit] cache create failed {}: {e}", path.display());
                        None
                    }
                }
            }
        };

        eprintln!(
            "[jit] cache path={} loaded={} bytes={} file_len={} valid_len={} stop={}@{} skipped_dups={} skipped_patch={} {}",
            path.display(),
            loaded,
            valid_len,
            res.file_len,
            res.valid_len,
            res.stop_reason,
            res.stop_offset,
            res.skipped_dups,
            res.skipped_patch,
            res.detail
        );

        (
            Some(Self {
                path,
                writer: Mutex::new(writer_file.map(|f| WriterState::new(f, valid_len))),
            }),
            loaded,
        )
    }

    pub fn append(&self, va: u64, flags: u32, unpatched: &CompiledCode) {
        let rec_len = 24u64 + (unpatched.relocs.len() as u64) * 8 + (unpatched.bytes.len() as u64);
        let Ok(mut guard) = self.writer.lock() else {
            return;
        };
        let Some(state) = guard.as_mut() else {
            return;
        };
        if state.written + rec_len > CACHE_MAX_BYTES {
            if !state.full_logged {
                eprintln!(
                    "[jit] cache full ({} MiB), append disabled",
                    CACHE_MAX_BYTES / (1024 * 1024)
                );
                state.full_logged = true;
            }
            return;
        }
        let mut buf = Vec::with_capacity(rec_len as usize);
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
        match state.file.write_all(&buf) {
            Ok(()) => {
                state.written += rec_len;
                state.bytes_since_sync += rec_len;
                if state.bytes_since_sync >= 4 * 1024 * 1024
                    || state.last_sync.elapsed() >= Duration::from_secs(5)
                {
                    state.sync_now();
                }
            }
            Err(e) => {
                if !state.write_error_logged {
                    eprintln!("[jit] cache append failed: {e}; writer disabled");
                    state.write_error_logged = true;
                }
                *guard = None;
            }
        }
    }

    /// Force pending appends to stable storage (background/exit/periodic host hook).
    pub fn sync(&self) {
        if let Ok(mut guard) = self.writer.lock() {
            if let Some(state) = guard.as_mut() {
                state.sync_now();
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

    fn test_arch() -> &'static str {
        if cfg!(target_arch = "aarch64") {
            "aarch64"
        } else if cfg!(target_arch = "x86_64") {
            "x86_64"
        } else {
            "other"
        }
    }

    fn write_manual_cache(path: &Path, pe_size: u64, records: &[(u64, u32, CompiledCode)]) {
        let mut f = File::create(path).unwrap();
        write_cache_header(&mut f, pe_size).unwrap();
        for (va, flags, compiled) in records {
            let mut rh = [0u8; 24];
            rh[0..4].copy_from_slice(&RECORD_MAGIC.to_le_bytes());
            rh[4..12].copy_from_slice(&va.to_le_bytes());
            rh[12..16].copy_from_slice(&flags.to_le_bytes());
            rh[16..20].copy_from_slice(&(compiled.bytes.len() as u32).to_le_bytes());
            rh[20..24].copy_from_slice(&(compiled.relocs.len() as u32).to_le_bytes());
            f.write_all(&rh).unwrap();
            for &(off, id) in &compiled.relocs {
                let mut rb = [0u8; 8];
                rb[0..4].copy_from_slice(&off.to_le_bytes());
                rb[4..6].copy_from_slice(&id.to_le_bytes());
                f.write_all(&rb).unwrap();
            }
            f.write_all(&compiled.bytes).unwrap();
        }
    }

    #[test]
    fn legacy_cache_migrates_and_bad_patch_record_is_skipped() {
        let dir = std::env::temp_dir().join(format!("re2_cache_migrate_test_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let sha16 = "0123456789abcdef";
        let pe_size = 0x1234_5000u64;
        let good = || CompiledCode { bytes: vec![0xC3, 0x90, 0x90, 0x90], relocs: vec![] };
        let bad = CompiledCode { bytes: vec![0xC3, 0x90, 0x90, 0x90], relocs: vec![(0, 999)] };
        let legacy = dir.join(format!(
            "re2jit-v{CACHE_VERSION}-{}-c{}-t{}-{sha16}.bin",
            test_arch(),
            host_arm64_caps(),
            arm_tso_mode()
        ));
        write_manual_cache(
            &legacy,
            pe_size,
            &[(0x14000_1000, 0, good()), (0x14000_2000, 0, bad), (0x14000_3000, 0, good())],
        );
        let arena = WxArena::new();
        let table = CodeTable::new();
        let (dc, loaded) = DiskCache::open_and_load(dir.to_str().unwrap(), sha16, pe_size, &arena, &table);
        assert_eq!(loaded, 2);
        assert!(table.get_tagged(0x14000_1000).is_some());
        assert!(table.get_tagged(0x14000_3000).is_some());
        assert!(!legacy.exists());
        assert!(dc.as_ref().unwrap().path().exists());
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn header_mismatch_preserves_bad_file() {
        let dir = std::env::temp_dir().join(format!("re2_cache_bad_test_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let sha16 = "fedcba9876543210";
        let pe_size = 0x1234_5000u64;
        let path = dir.join(format!(
            "re2jit-v{CACHE_VERSION}-{}-c{}-t{}-h{HELPER_COUNT}a{HELPER_ABI}-{sha16}.bin",
            test_arch(),
            host_arm64_caps(),
            arm_tso_mode()
        ));
        fs::write(&path, b"not a cache at all, preserve me").unwrap();
        let arena = WxArena::new();
        let table = CodeTable::new();
        let (dc, loaded) = DiskCache::open_and_load(dir.to_str().unwrap(), sha16, pe_size, &arena, &table);
        assert_eq!(loaded, 0);
        assert!(dc.is_some());
        assert_eq!(fs::metadata(&path).unwrap().len(), 24);
        assert_eq!(
            fs::read(bad_path(&path)).unwrap(),
            b"not a cache at all, preserve me"
        );
        let _ = fs::remove_dir_all(&dir);
    }
}
