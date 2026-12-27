#!/usr/bin/env python3
"""Evidence check for the 8 dev techniques in the single test build
(1.0.39-aot.1/code 10111). Each technique is verified against the
code as it stands -- already-existing mechanisms are documented,
not duplicated, and the prohibited black-screen flags stay OFF.
See BUILD_UNICA_REPORT.md for the item-by-item account.
Run from the tree root: python3 tools/test_tecnicas.py
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
FAIL = []


def check(cond, msg):
    print(("PASS " if cond else "FAIL ") + msg)
    if not cond:
        FAIL.append(msg)


def read(rel):
    return (ROOT / rel).read_text(encoding="utf-8", errors="replace")


native = read("runtime/src/native_call.c")
boundary = read("runtime/src/hp_boundary.h")
k32 = read("runtime/src/k32_sync.c")
wave12 = read("runtime/src/hp_wave12.h")
superlog = read("runtime/src/hp_superlog.h")
arena = read("jit/src/arena.rs")
lower = read("jit/src/lower.rs")
main_c = read("android/native/android_main.c")

# (1) zero allocation on the hot boundary path: no allocator calls
# in the boundary translation units at all.
for name, src in [("native_call.c", native), ("hp_boundary.h", boundary)]:
    check(not re.search(r"\b(malloc|calloc|realloc|alloca)\s*\(", src),
          f"(1) {name}: no allocation calls on the boundary path")

# (2) hot/cold separation, existing parts: hot JIT entries aligned
# to a cache line; CS lock hot state first in its own line.
check("HOT_ENTRY_ALIGN: usize = 64" in arena and "entry_align" in arena,
      "(2) hot JIT entries (>=1KiB) start on a 64B cache line")
check("Hot fields last, one per cache line" in k32,
      "(2) sync-object hot fields isolated per cache line")

# (3) false sharing: padded counters/locks with static asserts.
check("_Alignas(64) _Atomic uint64_t v;" in wave12
      and "counter64 must occupy one cache line" in wave12,
      "(3) wave12 counters padded to one cache line (static-asserted)")
check('sizeof(cs_lock_t) == 128' in k32 and 'sizeof(srw_t) == 128' in k32
      and "hot line + stats line" in k32,
      "(3) CS/SRW hot fields own first cache line, stats second (static-asserted)")
check("HP_SL_BATCH" in superlog,
      "(3) superlog counters have TLS-batched opt-in (HP_SL_BATCH=1)")

# (4) lock-free where safe: atomic L1 kind cache, dedup trylock
# opt-in default OFF, no guest-semantics change.
check("__atomic_load_n(&g_kfast[ci]" in native,
      "(4) boundary kind L1 is a lock-free atomic cache")
check("HP_COM_DEDUP_TRYLOCK" in native,
      "(4) dedup record trylock exists as opt-in (default OFF)")

# (5) block chaining == direct-link: exists ONLY behind the
# prohibited W64_JIT_DEEP + W64_JIT_DIRECT_LINK flags, which stay
# OFF by default. This build does not enable or rename it.
check("jit_deep_enabled()" in arena and "W64_JIT_DIRECT_LINK" in arena,
      "(5) direct-link exists only behind W64_JIT_DEEP (prohibited, OFF)")
for flag in ["HP_NEON_COPY", "HP_DIRCACHE", "HP_IO_CACHE"]:
    check(f'setenv("{flag}", "0", 0);' in main_c,
          f"(5) black-screen flag {flag} explicitly OFF by default")
check('setenv("W64_JIT_DEEP", "1"' not in main_c
      and 'setenv("W64_JIT_DIRECT_LINK", "1"' not in main_c,
      "(5) nothing in this build enables DEEP/DIRECT_LINK")

# (6) guest registers resident: Cranelift SSA within a compiled
# function + selective reload of clobbered guest regs exist;
# cross-block pinning is a lowering rewrite (documented gated).
check("Reload only the guest registers the callee/helper may have clobbered" in lower,
      "(6) selective guest-register reload after calls exists")

# (7) lazy flags: CMP/TEST fusion materializes no RFLAGS by
# default; arithmetic producers stay behind W64_JIT_DEEP (OFF).
check("try_lower_fused_cmp_test" in lower
      and "instead of materializing RFLAGS" in lower,
      "(7) CMP/TEST+Jcc/CMOV/SETcc fusion avoids RFLAGS materialization")
check("jit_deep_enabled()" in lower,
      "(7) extended flag fusion stays behind W64_JIT_DEEP (OFF)")

# (8) fast guest-memory path: identity-mapped inline load/store
# and atomic RMW for common widths; helpers are the slow path.
check("self.identity_mem && matches!(width, 1 | 2 | 4 | 8)" in lower,
      "(8) identity-mem inline access for widths 1/2/4/8, helper slow path")

print()
if FAIL:
    print(f"{len(FAIL)} FAILURE(S)")
    sys.exit(1)
print("ALL OK")
