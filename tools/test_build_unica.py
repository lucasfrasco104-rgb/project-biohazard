#!/usr/bin/env python3
"""Host check for the single test build 1.0.36-aot.1/code 10108
(owner order 2026-12-27: everything testable in one build).

Covers items 2/3/5 wiring (item 1, the v3.7.0 driver, has
tools/test_driver370.py; item 4, the .pak mod, is gated with no
code by design -- see BUILD_UNICA_REPORT.md):
  * light in-game profile: default ON toggle, env export, seed
    signature includes the flag (toggle reseeds, off restores the
    preset seed), only known keys forced, resolution/IQR and
    Interlaced AA untouched;
  * light-shader swap: default OFF toggle, env export, zero
    candidates registered, logged no-op;
  * build-time fixes outside the workflow: ninja jobs default
    nproc+2 (not fixed -j14), Gradle build cache on;
  * version 1.0.36-aot.1/code 10108, string-key parity (612).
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

# item 2: light profile
check('PREF_LIGHT_PROFILE = "light_profile"' in launcher
      and "getBoolean(PREF_LIGHT_PROFILE, true)" in launcher,
      "light profile toggle exists, default ON")
check("addSettingRow(pages[0], lightProfileBtn, R.string.caption_light_profile)" in launcher,
      "light profile button reachable in settings (Graphics page)")
check('nativeSetenv("HP_RE7_LIGHT_PROFILE", lightProfile ? "1" : "0")' in activity,
      "light profile exported to native")
check('getenv("HP_RE7_LIGHT_PROFILE")' in main_c and ":light%d" in main_c,
      "seed reads the flag and the config signature includes it (toggle reseeds)")
light_block = main_c[main_c.index("if (light_profile) {"):]
light_block = light_block[:light_block.index("Interlaced checkerboard")]
for frag in ['tex = "LOW"', 'samp = "Anisotropic2"', 'mesh = "LOW"', 'shd = "LOW"',
             'ao = "NONE"', 'ssr = "OFF"', 'ssss = "OFF"', 'bloom = "false"',
             'flare = "false"', 'dof = "false"', 'if (!rmethod) aa = "FXAA"']:
    check(frag in light_block, f"light set forces {frag}")
# (the block comment names the unverified keys to warn against
# them; what must never appear is an assignment/emission)
for banned in ["ImageQualityRate", "FullScreenDisplayMode", "RenderingMethod"]:
    check(banned not in light_block, f"light set does not touch {banned}")
template = main_c[main_c.index('"[Render]'):]
template = template[:template.index("HDRMode=0")]
for banned in ["FilmGrain", "LensDistortion", "ContactShadow", "Particle",
               "Volumetric", "EffectVolume=0.0"]:
    check(banned not in template, f"seed template emits no invented key {banned}")

# item 3: shader-light infrastructure, default OFF, no candidates
check('PREF_SHADER_LIGHT = "shader_light_swap"' in launcher
      and "getBoolean(PREF_SHADER_LIGHT, false)" in launcher,
      "shader-light toggle exists, default OFF")
check("addSettingRow(pages[1], shaderLightBtn, R.string.caption_shader_light)" in launcher,
      "shader-light button reachable in settings (Performance page)")
check('nativeSetenv("HP_SHADER_LIGHT_SWAP", shaderLight ? "1" : "0")' in activity,
      "shader-light exported to native")
check("hp_shader_light_candidates[] = { NULL }" in main_c
      and "[shader-light] swap=%s candidates=%d" in main_c,
      "zero candidates registered, state logged (explicit no-op)")

# item 5: build-time fixes outside the workflow
so = read("tools/build_android_so.sh")
check('JOBS:-14' not in so and "nproc" in so and '-j"$JOBS"' in so,
      "ninja jobs default nproc+2 capped, not fixed -j14")
check("org.gradle.caching=true" in read("android/gradle.properties")
      and "--build-cache" in read("tools/build.sh"),
      "Gradle build cache enabled")

# version + locales
gradle = read("android/app/build.gradle.kts")
check("versionCode = 10108" in gradle and 'versionName = "1.0.36-aot.1"' in gradle,
      "version 1.0.36-aot.1 / code 10108")
locales = ["values", "values-de", "values-pt-rBR", "values-zh-rCN", "values-es"]
keysets = []
for loc in locales:
    tree = ET.parse(ROOT / f"android/app/src/main/res/{loc}/strings.xml")
    keys = {e.get("name") for e in tree.getroot() if e.tag == "string"}
    keysets.append(keys)
    for k in ["setting_light_profile", "caption_light_profile",
              "setting_shader_light", "caption_shader_light", "drv_frist370"]:
        check(k in keys, f"{loc}: {k} present")
check(all(k == keysets[0] for k in keysets),
      f"identical string keys in all 5 locales ({len(keysets[0])} keys)")

print()
if FAIL:
    print(f"{len(FAIL)} FAILURE(S)")
    sys.exit(1)
print("ALL OK")
