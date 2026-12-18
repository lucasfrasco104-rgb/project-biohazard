# Adreno drivers — Turnip v27.0.0-R3, Turnip v26.0.0 R8, Qualcomm v886.6 / v891.17 (1.0.13/code 85)

Owner request: add Turnip v27.0.0-R3, Turnip v26.0.0 R8 and Qualcomm
v886.6/v891.17 as driver options, without removing any Mali option
(FristOneRR / faux123 rc17 / System / Auto intact) and without changing
the default (DXVK 3.2.1 + FristOneRR on Mali). Adreno drivers must only
activate on Adreno; on Mali the selection must fall back, logged, with
no crash. Local only: no push, nothing to the public repo.

## Verdict per driver (source + licence checked 2026-12-18)

### Turnip v27.0.0-R3 — BUNDLED (explicit option)
- Exists: StevenMXZ/Adreno-Tools-Drivers release **v40** (2026-11-23),
  asset `Turnip_v27.0.0-R3.zip` (~2.6 MB, `meta.json` +
  `libvulkan_freedreno.so`), built from upstream Mesa, Vulkan 1.4.368,
  one driver for Adreno 6xx/7xx/8xx. It is a community Mesa build, not
  an official Mesa release artifact (Mesa itself publishes source, not
  AdrenoTools packages) — the name is the packager's, kept exact.
- Licence: Mesa Turnip is MIT; the StevenMXZ repository (build script +
  patch set) is GPL-3.0. Corresponding source = upstream Mesa
  (gitlab.freedesktop.org/mesa/mesa) + that repository. Recorded in
  `THIRD_PARTY_NOTICES.md`.
- How it ships: fetched at build time by `tools/fetch_deps.sh` from
  the pinned direct tag URL
  `https://github.com/StevenMXZ/Adreno-Tools-Drivers/releases/download/v40/Turnip_v27.0.0-R3.zip`
  (no GitHub API asset resolution), with fatal pin checks: zip sha256
  `3a3da776b614550fe8822363bfe7bacca8bc22a5e743d221c196333a54a07add`,
  extracted `libvulkan_freedreno.so` sha256
  `4d09d8615018c431896d192fff3fdd770356626e4e2273451df8829e6f637864`,
  meta.json name `Turnip v27.0.0-R3` / driverVersion `Vulkan 1.4.368`
  / packageVersion `R2` (sic — the real meta.json says R2) / vendor
  `Mesa` / libraryName `libvulkan_freedreno.so`, ARM64 ELF, exactly
  meta.json + that one library, and refusal of any entry named with
  `adreno`/`qcom`/`qualcomm` (e.g. `vulkan.adreno.so`). An
  already-fetched copy is re-verified against the library hash, so a
  stale/tampered file cannot bypass the pin. Packaged as
  `libvulkan_turnip27.so`. Never committed. CI gate refuses an APK
  missing it.
- Behaviour: explicit menu option only. Auto on Adreno stays on the
  proven v26 R8; Auto on Mali stays on FristOneRR. Load/probe failure
  falls back to bundled v26, then System (existing candidate chain,
  incl. the DXVK 3.x requirements probe).

### Turnip v26.0.0 R8 — ALREADY BUNDLED, now named exactly
- Already shipped before this change as the generic "Bundled Turnip"
  (`libvulkan_turnip.so`, mode `turnip`, Adreno Auto driver): K11MCH1/
  AdrenoToolsDrivers release `v26.0.0-rc08`, asset
  `Turnip_v26.0.0_R8_Gmem.zip` (Mesa 26.0.0-devel, base commit
  `e9a83d530cce`, Vulkan 1.4.335, Gmem variant — the variant the
  release notes recommend for non-Winlator apps).
- Licence: Mesa MIT. Caveat, honestly: the K11MCH1 packaging repo
  ships no license file (its Turnip is compiled Mesa; the a710/720
  descriptor hacks are the packager's). This pre-dates 1.0.13; nothing
  new is taken from there. Noted in `THIRD_PARTY_NOTICES.md`.
- Change in 1.0.13: menu label now says the exact version/variant
  ("Turnip v26.0.0 R8 Gmem"), fetch is fatal + pinned/validated like
  v27 (was warning-only, first-.so extraction): direct tag URL
  `.../releases/download/v26.0.0-rc08/Turnip_v26.0.0_R8_Gmem.zip`,
  zip sha256
  `b60bffe2844a271cd293011de307fe06d28549bd5b93d03749b7c9f39af4114b`,
  extracted `vulkan.ad07xx.so` (the real library name) sha256
  `3806560e0eb7f78f40265d6d0eb2ec26c6db62bfc7d22e43003ced250bd2f5ba`,
  meta.json name `Mesa Turnip driver v26.0.0 - R8 GMEM` /
  driverVersion `Vulkan 1.4.335` / packageVersion `1` / vendor
  `Mesa`, same Qualcomm-name refusal and existing-copy re-check.
  CI gate covers it. Saved `turnip` preferences keep meaning this
  driver.

### Qualcomm v886.6 (Adreno 7xx) / v891.17 (Adreno 8xx) — IMPORT-ONLY, NOT bundled
- Exist as AdrenoTools repacks (StevenMXZ releases, 2026-11-24) of
  Qualcomm's proprietary driver extracted from device firmware
  (credits in the release notes; sibling packs are explicitly
  "extracted from Xiaomi/Honor firmware", "Meta Ray-Ban Glasses",
  "Quest 3", etc.).
- Licence: proprietary Qualcomm. No redistribution licence was found,
  so **no Qualcomm binary is bundled, fetched, or linked** — embedding
  one would redistribute Qualcomm's proprietary code without a licence.
  The CI APK gate now refuses an APK containing a Qualcomm Vulkan
  library (`libvulkan_adreno*` / `vulkan.adreno*` / `libvulkan_qcom*`).
- What was implemented instead: import-only menu slots
  "Qualcomm v886.6 (Adreno 7xx, import only)" and "Qualcomm v891.17
  (Adreno 8xx, import only)", with an [imported] / [import the driver
  zip first] suffix. The user imports a package they lawfully have via
  the existing custom-driver import (the original file name is now
  preserved as `sourceName`, since these packs often carry a generic
  meta.json name); selecting the slot activates the matching import
  (version matched with punctuation stripped: `8866` / `89117`).
  No matching import → logged fallback to Auto (bundled Turnip v26 on
  Adreno 6xx/legacy 7xx, System otherwise; Mali chain on Mali).

## Adreno gating / Mali fallback (native, `vk_driver.cpp`)
- Vendor detection already existed (system Vulkan
  `vkGetPhysicalDeviceProperties`, Qualcomm `0x5143`, ARM/Mali
  `0x13B5`, plus KGSL model). Adreno selections (`turnip27`, `turnip`,
  `qualcomm886`, `qualcomm891`, and Adreno-named imported packages)
  are now gated: on a positively non-Adreno GPU (vendor known, not
  `0x5143`) the driver is never loaded; selection falls back, logged
  (logcat + stderr `[vk-driver] ... fallback to Auto`), to Auto —
  on Mali that is the unchanged FristOneRR > rc17 > System chain
  (the launcher now offers the bundled PanVK env for Adreno
  selections precisely so this fallback exists; native only adds the
  PanVK fallback candidate on Mali, so an Adreno phone never tries
  PanVK after a Qualcomm/Turnip import).
- Unknown vendor (detection failed) keeps the previous
  try-and-probe behaviour, so a detection hiccup on a real Adreno
  phone does not silently lose the selected driver.
- Defaults untouched: Mali Auto = FristOneRR v4.0.1 (rc17 fallback),
  Adreno Auto = Turnip v26 R8 (6xx / 7xx < Vulkan 1.3) else System,
  DXVK default 3.2.1. No ResizeBuffers/swapchain/resolution/re7.exe
  change; the 5 black-screen flags, `re2jit-v8`,
  `samplerLodBias=0.00`, `useEarlyDiscard=False` and VRAM 1800 are
  untouched (this change does not go near them).

## Files
- `VulkanDriverManager.java`: modes `turnip27` / `qualcomm886` /
  `qualcomm891`, `isAdrenoMode`, `isAdrenoDriver`,
  `findImportedQualcomm`, imported `sourceName` preserved.
- `Launcher.java`: driver cycle order (Auto, Turnip v27 R3, Turnip
  v26 R8, Qualcomm v886.6, Qualcomm v891.17, System, FristOneRR,
  rc17, imports), labels + hero pill.
- `Re7Activity.java`: Adreno modes accepted; bundled PanVK env offered
  for Adreno selections (Mali fallback).
- `android/native/vk_driver.cpp`: vendor gate, turnip27 candidate
  chain (v27 → v26 → System), Qualcomm import-only slot resolution,
  exact-version effective-driver name/summary.
- `tools/fetch_deps.sh`: fatal, pinned fetch of both Turnips (direct
  tag URLs, zip + library sha256 compared fatally, exact meta.json
  name/version/library, Qualcomm-named entries refused, existing
  copies re-verified); Qualcomm never fetched.
- `tools/build_android_so.sh`: copies both Turnip .so files.
- `android/app/build.gradle.kts`: 1.0.13/code 85, keepDebugSymbols
  for `libvulkan_turnip27.so` (same patchelf-alignment reason as v26).
- `.github/workflows/build-lazy-apk.yml`: APK gate for both bundled
  Turnips + refusal of any bundled Qualcomm Vulkan library.
- Strings in all five locales; `THIRD_PARTY_NOTICES.md`; `AGENTS.md`.

## Not proven / limits
- No Adreno phone test yet (owner's phone is Mali-G57): Turnip v27 R3
  and the Qualcomm slots are unproven in this game until an Adreno
  device runs them. On the owner's Mali phone the expected result of
  selecting any Adreno option is the logged fallback to FristOneRR.
- Both Turnip assets are pinned by direct tag URL + zip/library
  sha256 + exact meta.json; if an asset is ever replaced upstream the
  fetch fails fatally instead of shipping it — updating a pin is a
  deliberate, reviewed change (re-verify licence/source first).
- Host-side checks only (no SDK/APK here): see commit message.
