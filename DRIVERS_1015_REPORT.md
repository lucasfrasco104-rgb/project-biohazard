# Drivers added in 1.0.15/code 87 (local, not uploaded)

Three explicit-only bundled driver options. Nothing was removed and no
default changed: Mali Auto stays DXVK 3.2.1 + PanVK FristOneRR v4.0.1
(fallback 2.6.9 / faux123 rc17), Adreno Auto stays Turnip v26.0.0 R8.
All three packages are fetched in CI from pinned direct release-tag
URLs and fatally validated by `tools/fetch_driver_pkg.py` (zip sha256 +
library sha256 + exact meta.json + exact file set + ARM64 ELF +
refusal of any `adreno`/`qcom`/`qualcomm`-named entry); no driver
binary is committed. The CI APK gate refuses an APK missing any of
the five bundled driver libraries. None of the three is proven in
this game: functional means green CI plus an on-device test with
game image + log, which has not happened yet.

## 1. PanVK JimVulkan mali-panvk r11 — bundled, Mali option

- Source: https://github.com/JimVulkan/mali-panvk release v1.7.0,
  asset `mali-panvk-27.0.0-devel-r11.zip` (Mesa 27.0.0-devel
  `f434375`, kbase port, Mali Bifrost/Valhall incl. G57, Vulkan 1.4
  on Valhall per release notes; meta.json driverVersion
  `Vulkan 1.3.370`, packageVersion `14`, minApi 31, author
  JimVulkan, vendor Mesa).
- Licence: MIT (repo licence; package `NOTICE.txt` carries the full
  notices: Mesa/libdrm MIT, zlib, xxHash BSD-2, SoftFloat BSD-3,
  BLAKE3 Apache-2.0, AOSP/LLVM Apache-2.0). `NOTICE.txt` sha256 is
  pinned in the fetch.
- Hashes: zip `fb2ddaa2456988e458fc39ece5ede507729c22f138477f481e185d38596b8dc3`
  (matches the hash published in the release notes and the GitHub
  asset digest), library `libvulkan_panfrost.so` (18,916,896 bytes,
  ARM64) sha256
  `7ec4ffa9cfd141f3e38f9b1999a9ed8e17d4acce4fa0cce88edb1567fe926482`.
- Mode `panvk-jim-r11`, packaged as `libvulkan_panvk_jim.so`.
  Native-gated to Mali (vendor `0x13B5`); on a non-Mali GPU it is
  never loaded and falls back, logged, to Auto. Load/probe failure
  (or missing DXVK 3.2.1 requirements while a fallback remains)
  falls through, logged, to FristOneRR > rc17 > System. The log
  summary names the effective driver, so a fallback cannot mask a
  failure of this driver.

## 2. ValkyrieVK 0.2.0 / malisx2 — bundled, EXPERIMENTAL Mali option

- Source: https://github.com/HaziqDanish211/ValkryieVK release
  v0.2.0 (2026-12-15), asset `ValkyrieVK-MaliG57-Winlator.zip`
  (same library in every 0.2.0 profile; this profile's meta targets
  generic adrenotools-style loaders and is marked unvalidated by
  ValkyrieVK). Driver: malisx2 0.7.1 (bmdhacks, `11f03ca`) +
  NeeKinG-bot Valhall fix cherry-pick `65a6e6c`, built by
  ValkyrieVK; meta.json name `ValkyrieVK-MaliG57-Winlator`,
  driverVersion `44.1.0 (malisx2 0.7.1+valhall-65a6e6c, ValkyrieVK
  build)`, packageVersion `0.2.0`, vendor `malisx2`, minApi 29.
- Licence: MIT (ValkyrieVK packaging + malisx2/ARMSX2 + Mesa vendor
  code; package ships `LICENSE-Mesa.rst`, `LICENSE-malisx2.txt` and
  `PROVENANCE.json`, all hash-pinned; PROVENANCE `driverSha256`
  must equal the pinned library hash). Embedding is licence-clean,
  so it is bundled — but only as an explicit experimental option.
- Hashes: zip `c0e0693ac8ea89549409d2c43213361dd4846b1e3083bb5b534d25d4fa8e4874`,
  library `libvulkan_malisx2.so` (12,134,856 bytes, ARM64) sha256
  `728f8b43f8f4ae532f0259b44a093cef4fcbccc3ecaabb345adddedb99c27bd8`.
- Mode `malisx2-valkyrie`, packaged as
  `libvulkan_malisx2_valkyrie.so`, labelled EXPERIMENTAL in the menu
  in all five locales. NEVER the default. Known risk, also logged
  at load time: malisx2 has no `VK_EXT_map_memory_placed` and may
  draw nothing in apps that do not supply guest-address memory;
  upstream tested it on one Mali-G57 phone and one game only.
  Native-gated to Mali (`0x13B5`) with the same logged FristOneRR
  fallback as the JimVulkan option.

## 3. Turnip Gen8 V39 — bundled, Adreno 8xx/Gen8 option

- Source: StevenMXZ Adreno-Tools-Drivers release v39 (2026-11-07,
  "V39 / v27-R2 build from upstream mesa"), asset
  `Turnip_Gen8_V39.zip` (unpatched build; not the `_Patched`
  asset). The file the owner supplied locally
  (`Turnip_Gen8_V39_0_4r99.zip`, 2,668,050 bytes) is byte-identical
  to that upstream asset (same size and zip sha256), which is how
  provenance was verified; CI fetches the pinned upstream URL, the
  supplied file itself is not committed. meta.json: name
  `Turnip Gen8 V39`, description `Turnip A8xx Android/Bionic`,
  author StevenMXZ, packageVersion `34`, vendor Mesa,
  driverVersion `Vulkan 1.4.367`, minApi 28, library
  `libvulkan_freedreno.so`.
- Licence: MIT (Mesa driver) + GPL-3.0 (StevenMXZ build/patch set),
  same as the bundled Turnip v27 R3; corresponding source is
  upstream Mesa plus the StevenMXZ repository (see
  THIRD_PARTY_NOTICES.md).
- Hashes: zip `572e415c11b636ea2a4c4968c60a9b24e459302549c8ea38e814dbd07e40654d`,
  library (8,370,816 bytes, ARM64) sha256
  `398b838b5d0b82b46ba2a209f8c2bd47bf3245c1059d5eed950b1db342b5cb39`.
- Mode `turnipgen8`, packaged as `libvulkan_turnip_gen8.so`.
  Native-gated to Adreno (vendor `0x5143`); on Mali it is never
  loaded and falls back, logged, to the FristOneRR chain.
  Load/probe failure falls back to bundled Turnip v27 R3 > v26 R8 >
  System. Adreno Auto is unchanged (v26 R8).

## Vendor gating (both directions)

Adreno selections (turnipgen8/turnip27/turnip/qualcomm886/
qualcomm891/Adreno-named imports) only activate on vendor `0x5143`;
Mali selections (panvk-jim-r11/malisx2-valkyrie/Mali-named imports)
only activate on vendor `0x13B5`. A positively wrong-vendor
selection is never loaded: native logs the selection, GPU and vendor
and falls back to Auto (Mali: FristOneRR > rc17 > System; Adreno:
Turnip/System Auto). Unknown vendor (detection failed) keeps the
previous try-and-probe behaviour. Every outcome names the effective
driver in the summary log line (`RE2_VK_EFFECTIVE_NAME` + summary),
including `fallback=yes/no`, so a fallback cannot mask a failure.

## Untouched invariants

Default DXVK 3.2.1 + FristOneRR v4.0.1, fallback 2.6.9/faux123 rc17;
all existing DXVK backends and drivers (FristOneRR, faux123, Turnip
v27/v26, Qualcomm import-only slots) kept; the five black-screen
flags stay OFF; `re2jit-v8` cache unchanged; `samplerLodBias=0.00`,
`useEarlyDiscard=False`, VRAM 1800 and GPL-off handling unchanged;
no ResizeBuffers/resolution/swapchain/present/WSI or `re7.exe`
change. The kfail470 remap gate still keys on the effective driver
name containing `FristOneRR`, so neither new Mali driver triggers
it (a fallback to FristOneRR does, as before).

## Verification done locally (no CI, no device yet)

- `python3 tools/test_fetch_driver_pkg.py`: 12/12 synthetic good/bad
  package tests pass (good, bad zip/lib hash, bad meta name/vendor,
  extra file, smuggled `vulkan.adreno.so`, missing/tampered notice,
  x86 ELF, provenance good/bad).
- The three real packages were validated with the exact pinned
  arguments used in `tools/fetch_deps.sh` (JimVulkan and ValkyrieVK
  downloaded from the pinned URLs; Gen8 from the owner-supplied
  file): all verified.
- `python3 tools/audit_clean_tree.py`: see commit message.
- Still required before calling any of this functional: second-agent
  review, the owner's explicit upload order, green CI (fetch +
  APK gate), and an on-device test per driver with game image + log
  naming the effective driver.
