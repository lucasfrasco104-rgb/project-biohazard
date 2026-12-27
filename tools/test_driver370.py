#!/usr/bin/env python3
"""Host check for the FristOneRR v3.7.0 TEST driver option (2026-12-27).

Proves, from the tree alone (no javac/Android SDK needed):
  * the embedded base64 asset parts decode to the exact official
    v3.7.0 release zip (published sha256), whose library matches the
    pinned size/sha256 in VulkanDriverManager, with meta.json
    (minApi 28, libvulkan_panfrost.so) and the MIT LICENSE-Mesa.txt;
  * the v3.7.0 library contains no Kraid compiler code (the
    kfail470 panic class is Kraid-only), unlike v4.0.1;
  * v3.7.0 is reachable in the driver selector and labelled TEST in
    all five locales, with identical string keys everywhere;
  * the defaults did NOT move: DXVK 3.2.1, driver Auto (which
    resolves to FristOneRR v4.0.1 on Mali), rc17 fallback intact;
  * the app-side kfail470 guard still covers v3.7.0: its effective
    driver name contains "FristOneRR", which is what android_main.c
    gates the R11G11B10->RGBA16F remap on;
  * version is 1.0.39-aot.1 / code 10111 (10110 cleanup kept the v3.7.0 test option; 10111 adds the HP_WORKER_YIELD opt-in; nothing uploaded yet).
Run from the tree root: python3 tools/test_driver370.py
"""
import base64
import hashlib
import io
import json
import pathlib
import re
import sys
import zipfile
import xml.etree.ElementTree as ET

ROOT = pathlib.Path(__file__).resolve().parent.parent
FAIL = []


def check(cond, msg):
    print(("PASS " if cond else "FAIL ") + msg)
    if not cond:
        FAIL.append(msg)


def read(rel):
    return (ROOT / rel).read_text(encoding="utf-8", errors="replace")


# --- embedded package -------------------------------------------------
assets = ROOT / "android/app/src/main/assets"
parts = [assets / f"panvk_frist370.adpkg.zip.b64.part0{i}" for i in range(1, 6)]
check(all(p.is_file() and p.stat().st_size < 2 * 1024 * 1024 for p in parts),
      "5 base64 asset parts present, each < 2 MiB (audit_clean_tree limit)")
zip_bytes = base64.b64decode(b"".join(p.read_bytes() for p in parts))
check(len(zip_bytes) == 6259246, f"decoded zip is 6259246 bytes (got {len(zip_bytes)})")
check(hashlib.sha256(zip_bytes).hexdigest()
      == "6e9129a3b9db5204c315df2ba5836fb88dea063686a0d11426de992e9e2409c5",
      "decoded zip sha256 == published official v3.7.0 hash")
zf = zipfile.ZipFile(io.BytesIO(zip_bytes))
check(sorted(zf.namelist()) == ["LICENSE-Mesa.txt", "libvulkan_panfrost.so", "meta.json"],
      f"zip file set is lib+meta+license (got {zf.namelist()})")
lib = zf.read("libvulkan_panfrost.so")
check(len(lib) == 24195096, f"library is 24195096 bytes (got {len(lib)})")
check(hashlib.sha256(lib).hexdigest()
      == "e6e92930cc70f3fae6d7157c5de71598f27b4b1fdfce89504f6c8b6aeda12801",
      "library sha256 == published hash")
check(lib[:4] == b"\x7fELF" and lib[4] == 2 and lib[18] + (lib[19] << 8) == 183,
      "library is an ARM64 ELF")
meta = json.loads(zf.read("meta.json"))
check(meta.get("libraryName") == "libvulkan_panfrost.so" and meta.get("minApi") == 28
      and "3.7.0" in meta.get("name", ""),
      f"meta.json libraryName/minApi/name ok ({meta})")
check(b"MIT License" in zf.read("LICENSE-Mesa.txt"), "LICENSE-Mesa.txt (MIT) in package")
check(b"kraid" not in lib.lower() and b"kfail" not in lib.lower(),
      "v3.7.0 library has no Kraid/kfail code (pre-Kraid compiler)")

# contrast: the bundled v4.0.1 does contain Kraid
p401 = [assets / f"panvk_frist401.adpkg.zip.b64.part0{i}" for i in range(1, 8)]
lib401 = zipfile.ZipFile(io.BytesIO(
    base64.b64decode(b"".join(p.read_bytes() for p in p401)))).read("libvulkan_panfrost.so")
check(b"kraid" in lib401.lower() and b"kfail470" in lib401.lower(),
      "v4.0.1 library contains Kraid + kfail470 strings (contrast)")

# --- wiring -------------------------------------------------------------
vdm = read("android/app/src/main/java/ch/plum/re7recomp/VulkanDriverManager.java")
check('MODE_BUNDLED_FRIST370 = "bundled:fristonerr-v3.7.0-test"' in vdm,
      "explicit test mode constant exists")
check("ensureBundledFrist370" in vdm and "panvk_frist370.adpkg.zip.b64.part05" in vdm,
      "extraction entry + asset list wired")
check("24195096L" in vdm and "e6e92930cc70f3fae6d7157c5de71598f27b4b1fdfce89504f6c8b6aeda12801" in vdm,
      "pinned library size/sha256 in manager")
m = re.search(r'BUNDLED_FRIST370_NAME =\s*"([^"]+)"', vdm)
check(bool(m) and "FristOneRR" in m.group(1) and "v3.7.0" in m.group(1)
      and "teste" in m.group(1),
      f"effective name labelled test and keeps FristOneRR (remap gate): {m.group(1) if m else None}")

launcher = read("android/app/src/main/java/ch/plum/re7recomp/Launcher.java")
check("modes.add(VulkanDriverManager.MODE_BUNDLED_FRIST370)" in launcher,
      "v3.7.0 reachable in cycleDriver selector")
check("R.string.drv_frist370" in launcher, "selector label uses drv_frist370 string")
check("ensureBundledFrist370" in launcher, "launcher pre-warms v3.7.0 when selected")

activity = read("android/app/src/main/java/ch/plum/re7recomp/Re7Activity.java")
check("MODE_BUNDLED_FRIST370.equals(effectiveVkMode)" in activity
      and "ensureBundledFrist370(this)" in activity,
      "launch path handles the test mode")
check("mesa_cache_frist370" in activity, "separate Mesa cache dir for v3.7.0")

vk = read("android/native/vk_driver.cpp")
check("fixMesaCacheForEffectiveDriver" in vk
      and 'std::strstr(effectiveName, "v3.7.0")' in vk
      and '"mesa_cache_frist370"' in vk and '"mesa_cache"' in vk,
      "native guard: non-v3.7.0 effective driver leaves mesa_cache_frist370")
eff = vk.index('setenv("RE2_VK_EFFECTIVE_NAME", cand.name.c_str(), 1);')
check(vk.index("fixMesaCacheForEffectiveDriver(cand.name.c_str());") > eff,
      "guard runs right after RE2_VK_EFFECTIVE_NAME is written (chosen candidate)")
check(vk.count('fixMesaCacheForEffectiveDriver("System Vulkan");') == 2,
      "guard also covers terminal System paths (preflight + no-adrenotools)")

main_c = read("android/native/android_main.c")
check('strstr(eff_drv, "FristOneRR")' in main_c
      and 'setenv("HP_R11G11B10_RGBA16F", "1", 0)' in main_c,
      "kfail470 R11G11B10->RGBA16F remap gate present (covers v3.7.0 by name)")

# --- defaults unchanged ---------------------------------------------------
check('p.getString(PREF_DXVK_VER, "3.2.1")' in launcher, "DXVK default stays 3.2.1")
preset = read("android/app/src/main/java/ch/plum/re7recomp/MaliPreset.java")
check(preset.count('DRIVER = "auto"') == 3, "preset driver stays auto (v4.0.1 on Mali)")
check('MODE_BUNDLED_FRIST = "bundled:fristonerr-v4.0.1"' in vdm
      and 'MODE_BUNDLED_RC17 = "bundled:panvk-faux123-rc17"' in vdm,
      "v4.0.1 default mode and rc17 fallback mode intact")
# Auto chain still offers v4.0.1 primary, never v3.7.0
auto_block = activity[activity.index('"auto".equals(effectiveVkMode)'):]
check("ensureBundledFristOneRR(this)" in auto_block
      and "ensureBundledFrist370" not in auto_block.split("nativeSetenv(\"RE2_VK_BUNDLED_PANVK_DIR\"")[0],
      "Auto chain primary stays v4.0.1 (v3.7.0 never in Auto)")

gradle = read("android/app/build.gradle.kts")
check("versionCode = 10111" in gradle and 'versionName = "1.0.39-aot.1"' in gradle,
      "version 1.0.39-aot.1 / code 10111 (worker-yield opt-in, v3.7.0 kept)")

# --- locales ---------------------------------------------------------------
locales = ["values", "values-de", "values-pt-rBR", "values-zh-rCN", "values-es"]
keysets = []
for loc in locales:
    tree = ET.parse(ROOT / f"android/app/src/main/res/{loc}/strings.xml")
    keys = {e.get("name") for e in tree.getroot() if e.tag == "string"}
    keysets.append(keys)
    check("drv_frist370" in keys, f"{loc}: drv_frist370 present")
check(all(k == keysets[0] for k in keysets),
      f"identical string keys in all 5 locales ({len(keysets[0])} keys)")

print()
if FAIL:
    print(f"{len(FAIL)} FAILURE(S)")
    sys.exit(1)
print("ALL OK")
