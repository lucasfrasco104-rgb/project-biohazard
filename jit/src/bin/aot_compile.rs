//! Clean-room parallel ARM64 AOT cross-compiler for RE Engine (2019) (`re7.exe`).
//!
//! Maps the user's legally owned Win64 PE32+ `re7.exe` (Steam DX11 non-RT branch) at its exact
//! runtime base (`0x140000000`), harvests all `.pdata` functions (+ SteamStub 3.1 OEP), compiles
//! them in parallel across host CPU cores into an ASLR-safe relocatable `aarch64-linux-android`
//! code bundle (`re2jit-v4-aarch64-aot-c<caps>-t<tso>-<sha16>.bin`) streamed directly to disk
//! (< 2 GB RAM), and pairs seamlessly with the embedded `re2jit-v4` Cranelift Lazy-JIT fallback
//! for any unharvested functions or older-CPU fallback.

use re2jit::cache::{aot_codegen_marker, AotBundleWriter, CACHE_VERSION, FLAG_EH};
use re2jit::decoder::{decode_function, MappedPe};
use re2jit::lower::{
    aarch64_android_isa_with_caps, compile_function_for_isa_with_opts_all, narrow_reload_enabled,
    CompiledCode,
};
use re2jit::sha256::sha256_hex_prefix;
use std::collections::BTreeSet;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Mutex;
use std::time::Instant;

const RE2_BASE: u64 = 0x14000_0000;

fn rd16(b: &[u8], off: usize) -> u16 {
    u16::from_le_bytes(b[off..off + 2].try_into().unwrap())
}
fn rd32(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes(b[off..off + 4].try_into().unwrap())
}
fn rd64(b: &[u8], off: usize) -> u64 {
    u64::from_le_bytes(b[off..off + 8].try_into().unwrap())
}
fn wr32(b: &mut [u8], off: usize, v: u32) {
    b[off..off + 4].copy_from_slice(&v.to_le_bytes());
}
fn wr64(b: &mut [u8], off: usize, v: u64) {
    b[off..off + 8].copy_from_slice(&v.to_le_bytes());
}

fn find_file_case_insensitive(dir: &Path, name: &str) -> Option<PathBuf> {
    let exact = dir.join(name);
    if exact.is_file() {
        return Some(exact);
    }
    let want = name.to_ascii_lowercase();
    if let Ok(rd) = std::fs::read_dir(dir) {
        for ent in rd.flatten() {
            if let Some(s) = ent.file_name().to_str() {
                if s.to_ascii_lowercase() == want && ent.path().is_file() {
                    return Some(ent.path());
                }
            }
        }
    }
    None
}

/// Map a Win64 PE32+ image identically to `runtime/src/modules.c::map_module()` and compute
/// the exact `.text` SHA-256 prefix matching `w64_jit_init()`.
fn map_pe64(path: &Path, target_base: u64) -> Result<(Vec<u8>, String, u64), String> {
    let raw = std::fs::read(path)
        .map_err(|e| format!("failed to read {}: {e}", path.display()))?;
    if raw.len() < 0x100 || &raw[0..2] != b"MZ" {
        return Err(format!("{} is not a PE image", path.display()));
    }
    let pe_off = rd32(&raw, 0x3C) as usize;
    if pe_off + 24 > raw.len() || &raw[pe_off..pe_off + 4] != b"PE\0\0" {
        return Err(format!("{} has invalid PE header", path.display()));
    }
    let nsec = rd16(&raw, pe_off + 6) as usize;
    let opt_sz = rd16(&raw, pe_off + 20) as usize;
    let opt = pe_off + 24;
    if opt + opt_sz > raw.len() || rd16(&raw, opt) != 0x020B {
        return Err(format!("{} is not a PE32+ (x86-64) image", path.display()));
    }
    let entry_rva = rd32(&raw, opt + 16) as u64;
    let linked_base = rd64(&raw, opt + 24);
    let img_sz = rd32(&raw, opt + 56) as usize;
    let hdr_sz = rd32(&raw, opt + 60) as usize;

    let mut img = vec![0u8; img_sz];
    let hc = hdr_sz.min(raw.len()).min(img_sz);
    img[..hc].copy_from_slice(&raw[..hc]);

    let sec_off = opt + opt_sz;
    let mut hash_slice_range: Option<(usize, usize)> = None;
    for i in 0..nsec {
        let s = sec_off + i * 40;
        if s + 40 > raw.len() {
            break;
        }
        let vsz = rd32(&raw, s + 8) as usize;
        let va = rd32(&raw, s + 12) as usize;
        let rsz = rd32(&raw, s + 16) as usize;
        let roff = rd32(&raw, s + 20) as usize;
        let ch = rd32(&raw, s + 36);
        let n = if vsz == 0 || rsz < vsz { rsz } else { vsz }
            .min(raw.len().saturating_sub(roff))
            .min(img_sz.saturating_sub(va));
        if roff != 0 && n > 0 {
            img[va..va + n].copy_from_slice(&raw[roff..roff + n]);
        }
        if hash_slice_range.is_none() && (ch & 0x2000_0000) != 0 {
            let end = va.saturating_add(vsz).min(img_sz);
            if end > va {
                hash_slice_range = Some((va, end));
            }
        }
    }

    // Apply base relocations if target_base != linked_base.
    let delta = target_base.wrapping_sub(linked_base);
    if delta != 0 && opt + 112 + 5 * 8 + 8 <= opt + opt_sz {
        let rrva = rd32(&img, opt + 112 + 5 * 8) as usize;
        let rsz = rd32(&img, opt + 112 + 5 * 8 + 4) as usize;
        if rrva != 0 && rrva + rsz <= img.len() {
            let mut p = rrva;
            let end = rrva + rsz;
            while p + 8 <= end {
                let page = rd32(&img, p) as usize;
                let bsz = rd32(&img, p + 4) as usize;
                if bsz < 8 || p + bsz > end {
                    break;
                }
                let mut k = 8;
                while k + 2 <= bsz {
                    let e = rd16(&img, p + k);
                    let typ = e >> 12;
                    let a = page + (e & 0xFFF) as usize;
                    if typ == 10 && a + 8 <= img.len() {
                        let v = rd64(&img, a).wrapping_add(delta);
                        wr64(&mut img, a, v);
                    } else if typ == 3 && a + 4 <= img.len() {
                        let v = rd32(&img, a).wrapping_add(delta as u32);
                        wr32(&mut img, a, v);
                    }
                    k += 2;
                }
                p += bsz;
            }
            wr64(&mut img, opt + 24, target_base);
        }
    }

    // Transparent SteamStub 3.1 OEP detection (matches runtime/src/modules.c:125-145).
    let mut entry_va = if entry_rva != 0 { target_base + entry_rva } else { 0 };
    if entry_rva >= 0xF0 && (entry_rva as usize) < img.len() {
        let off0 = (entry_rva - 0xF0) as usize;
        let w0 = rd32(&img, off0);
        let mut key = w0 ^ 0xC0DE_C0DF;
        let mut hdr = [0u8; 0xF0];
        for off in (0..0xF0).step_by(4) {
            let c = rd32(&img, off0 + off);
            let d = c ^ key;
            hdr[off..off + 4].copy_from_slice(&d.to_le_bytes());
            key = c;
        }
        if rd32(&hdr, 0) == 0xC0DE_C0DF && rd32(&hdr, 4) == 0xC0DE_C0DF {
            let oep_rva = rd32(&hdr, 0x20) as u64;
            if oep_rva != 0 && (oep_rva as usize) < img.len() {
                entry_va = target_base + oep_rva;
            }
        }
    }

    let hash_slice = match hash_slice_range {
        Some((s, e)) => &img[s..e],
        None => &img[..],
    };
    let pe_sha16 = sha256_hex_prefix(hash_slice, 8);
    Ok((img, pe_sha16, entry_va))
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 3 {
        eprintln!(
            "Usage: {} <RE2_game_dir_or_re7.exe> <out_dir> [--jobs N] [--caps 0..7] [--tso 0..4] [--limit N] [--pause fence|nop] [--flags default|live]",
            args[0]
        );
        std::process::exit(2);
    }
    let input = PathBuf::from(&args[1]);
    let out_dir = PathBuf::from(&args[2]);

    let mut jobs = std::thread::available_parallelism()
        .map(|n| n.get())
        .unwrap_or(4);
    let mut caps: u32 = 0; // Portable baseline ARMv8-A by default (runs on 100% of ARM64 devices)
    let mut tso: u32 = 3;  // Full x86-TSO LDAR/STLR (matches Android ARM64 default SE64_JIT_TSO=3)
    // --tso 4 emits LDAPR/STLR (FEAT_LRCPC) instead; the bundle is named
    // -t4- and a device only looks for it when SE64_JIT_TSO=4 resolves to
    // mode 4, which arm_tso_mode() gates on HWCAP_LRCPC (else mode 3/-t3-).
    let mut limit: Option<usize> = None;
    // Codegen markers: default bundle (no suffix) keeps PAUSE fence and the
    // 0.5.13 dead-flag gating. `--pause nop` / `--flags live` write the
    // matching `-p1` / `-f1` suffix into the bundle name; a device only looks
    // for those bundles when HP_JIT_PAUSE=nop / HP_JIT_FLAGS=live is set.
    let mut pause_nop = false;
    let mut flags_live = false;
    let mut tso_rmw_merge = false;
    let mut gpr32 = false;

    let mut i = 3;
    while i < args.len() {
        match args[i].as_str() {
            "--jobs" if i + 1 < args.len() => {
                jobs = args[i + 1].parse().unwrap_or(jobs).max(1);
                i += 2;
            }
            "--caps" if i + 1 < args.len() => {
                caps = args[i + 1].parse::<u32>().unwrap_or(0) & 7;
                i += 2;
            }
            "--tso" if i + 1 < args.len() => {
                tso = args[i + 1].parse::<u32>().unwrap_or(3).min(4);
                i += 2;
            }
            "--limit" if i + 1 < args.len() => {
                limit = args[i + 1].parse().ok();
                i += 2;
            }
            "--pause" if i + 1 < args.len() => {
                match args[i + 1].trim().to_ascii_lowercase().as_str() {
                    "nop" => pause_nop = true,
                    "fence" | "default" => pause_nop = false,
                    other => {
                        eprintln!("Unknown --pause value: {other} (expected fence|nop)");
                        std::process::exit(2);
                    }
                }
                i += 2;
            }
            "--flags" if i + 1 < args.len() => {
                match args[i + 1].trim().to_ascii_lowercase().as_str() {
                    "live" => flags_live = true,
                    "default" | "off" => flags_live = false,
                    other => {
                        eprintln!("Unknown --flags value: {other} (expected default|live)");
                        std::process::exit(2);
                    }
                }
                i += 2;
            }
            "--tso-rmw" if i + 1 < args.len() => {
                match args[i + 1].trim().to_ascii_lowercase().as_str() {
                    "merge" => tso_rmw_merge = true,
                    "default" | "off" => tso_rmw_merge = false,
                    other => {
                        eprintln!("Unknown --tso-rmw value: {other} (expected default|merge)");
                        std::process::exit(2);
                    }
                }
                i += 2;
            }
            "--gpr32" if i + 1 < args.len() => {
                match args[i + 1].trim().to_ascii_lowercase().as_str() {
                    "on" | "1" => gpr32 = true,
                    "default" | "off" | "0" => gpr32 = false,
                    other => {
                        eprintln!("Unknown --gpr32 value: {other} (expected default|on)");
                        std::process::exit(2);
                    }
                }
                i += 2;
            }
            other => {
                eprintln!("Unknown argument: {other}");
                std::process::exit(2);
            }
        }
    }
    // W64_JIT_DEEP is a device bisect flag (one of the black-screen suspects)
    // and has no bundle-name marker; parts of the lowering (fusion, direct
    // link, Imul 1-op) still read it directly from the environment. Refuse to
    // build so a bundle never carries deep code under a default-looking name.
    if re2jit::lower::jit_deep_enabled() {
        eprintln!(
            "[re2-aot] ERROR: W64_JIT_DEEP=1 is set in the build environment; AOT bundles are never deep-compiled (unset it and rebuild)"
        );
        std::process::exit(2);
    }

    let exe_path = if input.is_dir() {
        find_file_case_insensitive(&input, "re7.exe").unwrap_or_else(|| {
            eprintln!("[re2-aot] ERROR: re7.exe not found in {}", input.display());
            std::process::exit(1);
        })
    } else if input.is_file() {
        input
    } else {
        eprintln!("[re2-aot] ERROR: path does not exist: {}", input.display());
        std::process::exit(1);
    };

    let t0 = Instant::now();
    let (img, pe_sha16, entry_va) = map_pe64(&exe_path, RE2_BASE).unwrap_or_else(|e| {
        eprintln!("[re2-aot] ERROR: {e}");
        std::process::exit(1);
    });
    let pe_size = img.len() as u64;
    let pe = unsafe { MappedPe::from_memory(RE2_BASE, img.as_ptr(), img.len()) };

    let mut target_set: BTreeSet<u64> = BTreeSet::new();
    for &(lo, _) in &pe.pdata {
        if pe.contains_code(lo) {
            target_set.insert(lo);
        }
    }
    if entry_va != 0 && pe.contains_code(entry_va) {
        target_set.insert(entry_va);
    }
    let mut targets: Vec<u64> = target_set.into_iter().collect();
    if let Some(lim) = limit {
        targets.truncate(lim);
    }
    let total = targets.len();
    let marker = aot_codegen_marker(pause_nop, flags_live, tso_rmw_merge, gpr32);
    eprintln!(
        "[re2-aot] mapped re7.exe base=0x{:x} size=0x{:x} code=0x{:x}..0x{:x} pdata={} eh={} sha16={} caps={} tso={} pause={} flags={} tso_rmw={} gpr32={} marker={} targets={} jobs={}",
        pe.base,
        pe.size,
        pe.code_lo,
        pe.code_hi,
        pe.pdata.len(),
        pe.eh_funcs.len(),
        pe_sha16,
        caps,
        tso,
        if pause_nop { "nop" } else { "fence" },
        if flags_live { "live" } else { "default" },
        if tso_rmw_merge { "merge" } else { "default" },
        if gpr32 { "on" } else { "default" },
        if marker.is_empty() { "none" } else { &marker },
        total,
        jobs
    );

    let out_file = out_dir.join(if marker.is_empty() {
        format!(
            "re2jit-v{CACHE_VERSION}-aarch64-aot-c{caps}-t{tso}-r{}-{pe_sha16}.bin",
            u32::from(narrow_reload_enabled())
        )
    } else {
        format!(
            "re2jit-v{CACHE_VERSION}-aarch64-aot-c{caps}-t{tso}-r{}-{marker}-{pe_sha16}.bin",
            u32::from(narrow_reload_enabled())
        )
    });
    let writer = Mutex::new(AotBundleWriter::create(&out_file, pe_size).unwrap_or_else(|e| {
        eprintln!("[re2-aot] ERROR creating {}: {e}", out_file.display());
        std::process::exit(1);
    }));

    let isa_arc = aarch64_android_isa_with_caps(caps);
    let isa = isa_arc.as_ref();
    let next_idx = AtomicUsize::new(0);
    let ok_count = AtomicUsize::new(0);
    let skip_count = AtomicUsize::new(0);

    std::thread::scope(|s| {
        for _ in 0..jobs {
            s.spawn(|| {
                let mut local: Vec<(u64, u32, CompiledCode)> = Vec::with_capacity(512);
                let flush_local = |local: &mut Vec<(u64, u32, CompiledCode)>| {
                    if local.is_empty() {
                        return;
                    }
                    let mut w = writer.lock().unwrap();
                    for (va, flags, code) in local.drain(..) {
                        if let Err(e) = w.write_record(va, flags, &code) {
                            eprintln!("[re2-aot] ERROR writing record 0x{va:x}: {e}");
                            std::process::exit(1);
                        }
                    }
                };
                loop {
                    let start = next_idx.fetch_add(128, Ordering::Relaxed);
                    if start >= total {
                        break;
                    }
                    let end = (start + 128).min(total);
                    for &va in &targets[start..end] {
                        let Ok(decoded) = decode_function(&pe, va, 0) else {
                            skip_count.fetch_add(1, Ordering::Relaxed);
                            continue;
                        };
                        // Codegen policy comes only from the explicit CLI flags
                        // (default: PAUSE fence kept, extended dead-flag gating
                        // off), independent of HP_JIT_PAUSE / HP_JIT_FLAGS in
                        // the build shell's environment. A non-default policy
                        // writes p1/f1/p1f1 into the bundle name.
                        match compile_function_for_isa_with_opts_all(
                            &decoded,
                            0,
                            true,
                            isa,
                            tso,
                            pause_nop,
                            flags_live,
                            tso_rmw_merge,
                            gpr32,
                        ) {
                            Ok(code) => {
                                let flags = if pe.is_eh_entry(va) { FLAG_EH } else { 0 };
                                local.push((va, flags, code));
                                let done = ok_count.fetch_add(1, Ordering::Relaxed) + 1;
                                if done % 25_000 == 0 {
                                    eprintln!(
                                        "[re2-aot] progress: {done}/{total} ({:.1}%) in {:.1}s",
                                        (done as f64) * 100.0 / (total as f64),
                                        t0.elapsed().as_secs_f64()
                                    );
                                }
                            }
                            Err(_) => {
                                skip_count.fetch_add(1, Ordering::Relaxed);
                            }
                        }
                    }
                    if local.len() >= 512 {
                        flush_local(&mut local);
                    }
                }
                flush_local(&mut local);
            });
        }
    });

    let (written_recs, bytes) = writer
        .into_inner()
        .unwrap()
        .finish()
        .unwrap_or_else(|e| {
            eprintln!("[re2-aot] ERROR finalizing {}: {e}", out_file.display());
            std::process::exit(1);
        });

    let (pause_sites, pause_skipped) = re2jit::lower::pause_stats();
    let (flag_total, flag_dead) = re2jit::lower::flag_dead_stats();
    let (tso_align_br, tso_rmw_merged) = re2jit::lower::tso_align_stats();
    eprintln!(
        "[re2-aot] DONE: compiled={} skipped={} (Lazy-JIT fallback) size={:.2} MiB time={:.1}s pause={}/{} flags_dead={}/{} tso_align_br={} rmw_merged={} marker={} -> {}",
        written_recs,
        skip_count.load(Ordering::Relaxed),
        (bytes as f64) / (1024.0 * 1024.0),
        t0.elapsed().as_secs_f64(),
        pause_skipped,
        pause_sites,
        flag_dead,
        flag_total,
        tso_align_br,
        tso_rmw_merged,
        if marker.is_empty() { "none" } else { &marker },
        out_file.display()
    );
}
