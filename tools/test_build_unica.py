#!/usr/bin/env python3
"""Host check for the 10110 cleanup (owner order 2026-12-27),
extended for the 10111 worker-yield opt-in (weeks-plan item 2).

The single test build 10108/10109 was tested worse on the
phone, so its two new features were REMOVED and behaviour
returns to 10106/10104:
  * light in-game profile: no pref/button/extra/env/seed
    forcing/strings anywhere in app or native code; the seed
    signature is back to the pre-10108 form (a light-seeded
    config reseeds once with the preset config);
  * light-shader swap infra: no pref/button/extra/env/
    candidate registry/log/strings;
  * kept from that build: FristOneRR v3.7.0 TEST driver
    (tools/test_driver370.py) and the build-time fixes
    outside the workflow (ninja jobs, Gradle build cache);
  * 10110 lock-dispute measurement wiring: HP_CS_STATS
    exported from the perf_log toggle (default OFF), native
    counters present behind the gate;
  * 10111 worker busy-wait nap wiring: HP_WORKER_YIELD opt-in
    (Performance toggle, default OFF, pref/extra/env), native
    policy header + counters behind the exact-"1" gate;
  * version 1.0.39-aot.1 / code 10111, string-key parity
    across the 5 locales with the 4 removed keys absent.
Run from the tree root: python3 tools/test_build_unica.py
"""
import pathlib
import sys
import xml.etree.ElementTree as ET

ROOT = pathlib.Path(__file__).resolve().parent.parent
FAIL = []


def check(cond, msg):
    print(("PASS " if cond else "FAIL ") + msg)
    if not cond:
        FAIL.append(msg)


def read(rel):
    return (ROOT / rel).read_text(encoding="utf-8", errors="replace")


launcher = read("android/app/src/main/java/ch/plum/re7recomp/Launcher.java")
activity = read("android/app/src/main/java/ch/plum/re7recomp/Re7Activity.java")
main_c = read("android/native/android_main.c")
sync_c = read("runtime/src/k32_sync.c")

# removed: light profile + shader-light, every layer
for token in ["PREF_LIGHT_PROFILE", "lightProfileBtn",
              "setting_light_profile", "caption_light_profile",
              "PREF_SHADER_LIGHT", "shaderLightBtn",
              "setting_shader_light", "caption_shader_light"]:
    check(token not in launcher, f"launcher has no {token}")
for token in ["light_profile", "shader_light_swap",
              "HP_RE7_LIGHT_PROFILE", "HP_SHADER_LIGHT_SWAP"]:
    check(token not in activity, f"activity has no {token}")
for token in ["HP_RE7_LIGHT_PROFILE", "light_profile",
              "HP_SHADER_LIGHT_SWAP", "hp_shader_light_candidates",
              "[shader-light]", ":light%d"]:
    check(token not in main_c, f"android_main.c has no {token}")
check('"%s:%d:%dx%d:r%d:m%d:mali1\\n"' in main_c,
      "seed signature back to pre-10108 form (light config reseeds once)")

# kept: build-time fixes outside the workflow
so = read("tools/build_android_so.sh")
check('JOBS:-14' not in so and "nproc" in so and '-j"$JOBS"' in so,
      "ninja jobs default nproc+2 capped, not fixed -j14")
check("org.gradle.caching=true" in read("android/gradle.properties")
      and "--build-cache" in read("tools/build.sh"),
      "Gradle build cache enabled")

# 10110 measurement wiring (opt-in, default OFF)
check('nativeSetenv("HP_CS_STATS", perfLog ? "1" : "0")' in activity,
      "HP_CS_STATS exported from perf_log toggle (default OFF)")
for token in ["entries_x", "entries_s", "wait_ns", "futex_ns",
              "try_fail", "cs_stats_on_fast", "[cs-stats] d_cs",
              "[cs-stats] top cs wait"]:
    check(token in sync_c, f"k32_sync.c has {token}")

# 10111 worker-yield wiring (opt-in, default OFF)
check('PREF_WORKER_YIELD = "worker_yield"' in launcher
      and "workerYieldBtn" in launcher
      and 'i.putExtra("worker_yield", p.getBoolean(PREF_WORKER_YIELD, false))' in launcher
      and "addSettingRow(pages[1], workerYieldBtn, R.string.caption_worker_yield)" in launcher,
      "launcher: worker_yield pref/button/extra, Performance page, default OFF")
check('nativeSetenv("HP_WORKER_YIELD", workerYield ? "1" : "0")' in activity
      and "Launcher.PREF_WORKER_YIELD, false" in activity,
      "HP_WORKER_YIELD exported from toggle (default OFF, debug env wins natively)")
wy_h = read("runtime/src/hp_worker_yield.h")
for token in ["HP_WY_YIELD_LIMIT 32u", "HP_WY_SLEEP_NS 100000ull",
              "hp_wy_decide_at", "HP_WY_SLEEP"]:
    check(token in wy_h, f"hp_worker_yield.h has {token}")
for token in ['hp_sched_env_on(getenv("HP_WORKER_YIELD"))',
              "[worker-yield] on", "[worker-yield] slept=%llu",
              "g_worker_yield_stats", "hp_wy_decide_at(&t_wy, now_ms)"]:
    check(token in sync_c, f"k32_sync.c has {token}")

# version + locales
gradle = read("android/app/build.gradle.kts")
check("versionCode = 10111" in gradle and 'versionName = "1.0.39-aot.1"' in gradle,
      "version 1.0.39-aot.1 / code 10111")
locales = ["values", "values-de", "values-pt-rBR", "values-zh-rCN", "values-es"]
keysets = []
for loc in locales:
    tree = ET.parse(ROOT / f"android/app/src/main/res/{loc}/strings.xml")
    keys = {e.get("name") for e in tree.getroot() if e.tag == "string"}
    keysets.append(keys)
    for k in ["setting_light_profile", "caption_light_profile",
              "setting_shader_light", "caption_shader_light"]:
        check(k not in keys, f"{loc}: {k} removed")
    check("drv_frist370" in keys, f"{loc}: drv_frist370 kept")
    check("setting_worker_yield" in keys and "caption_worker_yield" in keys,
          f"{loc}: worker_yield strings present")
check(all(k == keysets[0] for k in keysets),
      f"identical string keys in all 5 locales ({len(keysets[0])} keys)")

print()
if FAIL:
    print(f"{len(FAIL)} FAILURE(S)")
    sys.exit(1)
print("ALL OK")
