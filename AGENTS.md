# Project: project-nemesis

Clean-room on-device static/lazy recompilation of **RE Engine (2019)** (PC Steam, DirectX 11 non-RT branch, AppID `883710`) for Android ARM64 (`ch.plum.re2recomp`).

- **CPU**: Rust `iced-x86` + Cranelift ARM64/x86-64 Lazy JIT (`jit/`, `libre2jit.a`) with automatic mega-function chunk splitting (`MAX_INSNS = 4096`) and persistent disk code cache (`re2jit-v1-<arch>-<sha16>.bin`).
- **Graphics**: Direct3D 11 + DXGI → DXVK-Native 1.9.2b (`gfx/dxvk/`, `gfx/hp_d3d11.cpp`) → Vulkan.
- **Audio**: WASAPI (`runtime/src/wasapi.c`) → SDL3 AAudio/OpenSLES low-latency float stream.
- **Input**: XInput 1.3/1.4 (`runtime/src/xinput.c`) + Win32 Raw Input / mouse / keyboard (`runtime/src/user32.c`), hardware gamepads + RE2 touch overlay (`PadView.java`).
- **Win64 Runtime**: Own portable Win64 runtime (`runtime/src/*.c`), RE Engine additions (`runtime/src/re2_compat.c`: ABI-exact `CONCRT140.dll` `_Concurrent_queue_base_v4`, `amd_ags_x64.dll`, `SETUPAPI`, `HID`, `DINPUT8`, `IMM32`, `WINHTTP`, `UCRT`), transparent SteamStub 3.1 OEP restore, read-only-safe `game_overlay` COW redirection, offline `ISteamRemoteStorage014` save persistence.

## Legal & Clean-Room Boundary
- **Zero copyrighted game files** in git or in the APK. Users supply their own legally owned PC copy of RE Engine (2019) (DX11 non-RT branch: `re2.exe` + `re_chunk_000.pak`).
- Never commit `build/`, `work/`, `out/`, `third_party/`, `ref/`, `gen/`, `jit/target/`, `.exe`, `.dll`, `.pak`, `.so`, `.apk`, `.keystore`, or private LAN IPs/hostnames.
- Always run `python3 tools/audit_clean_tree.py` before committing.

## Build
- Clean-room ARM64 APK (Docker): `./build.sh --lazy` → `out/ProjectNemesis-Android-Lazy-<ver>.apk`
- Linux x86-64 host build: `sh tools/build_host_lazy.sh` → `build/host-lazy/re2-lazy`
- Native Android `.so` only: `ANDROID_SDK=/sdk W64_LAZY_JIT=1 sh tools/build_android_so.sh`

## Android Localization
- Every launcher, importer, progress, and error string must be localized in all five locales: `values/strings.xml` (English default), `values-de/` (German), `values-pt-rBR/` (Brazilian Portuguese), `values-zh-rCN/` (Simplified Chinese) and `values-es/` (Spanish), with identical keys and format specifiers. The in-app language selector (Auto/Português/中文/English/Español/Deutsch, `AppLocale.java`) overrides the system locale.

## Mali-G57 / Android NDK rules (fixed, this fork)

Target device: Redmi Note 14, Helio G99, **Mali-G57 MC2**, Android 16, ABI `arm64-v8a` only.
These rules are fixed for every AI/agent working on this fork; do not relitigate them per task.

- **GPU driver**: since 6.0.4 (owner order after the proven 6.0.3 phone session) the Auto
  default on Mali is the **bundled PanVK FristOneRR v4.0.1** (Mesa 27.0.0), with **PanVK
  faux123 rc17** as automatic fallback and explicit option (chain: imported > FristOneRR >
  rc17 > System). Earlier FristOneRR builds did not work on this phone; v4.0.1 proved itself
  in the 6.0.3 session. Vulkan wrappers (FristOneRR wrapper, wrapper-leegao) stay abandoned —
  never reintroduce them, not even behind a toggle.
  Adreno options (1.0.13/code 85, explicit only, Auto defaults unchanged): bundled
  **Turnip v27.0.0-R3** (StevenMXZ v40, Mesa 27.0.0, 6xx/7xx/8xx, `libvulkan_turnip27.so`,
  fallback bundled v26 then System; both Turnips fetched only from pinned direct
  tag URLs with fatal zip+library sha256 and exact meta.json checks in
  `tools/fetch_deps.sh` -- never resolve assets via the GitHub API or loosen a
  pin without re-verifying the new asset) and bundled **Turnip v26.0.0 R8 Gmem** (K11MCH1,
  the Adreno Auto driver, mode `turnip`); **Qualcomm v886.6 / v891.17 are import-only
  slots** — proprietary firmware-extracted binaries with no redistribution licence, never
  bundled/fetched (CI gate refuses a Qualcomm Vulkan lib in the APK), activated only from
  a matching user import. All Adreno selections are native-gated on vendor `0x5143`; on
  Mali (`0x13B5`) they fall back, logged, to the FristOneRR chain. See
  `ADRENO_DRIVERS_REPORT.md`.
  1.0.15/code 87 adds three more explicit-only bundled options, same pinned
  direct-URL + fatal zip/library sha256 + exact meta.json validation in
  `tools/fetch_deps.sh` via `tools/fetch_driver_pkg.py` (synthetic tests in
  `tools/test_fetch_driver_pkg.py`), Auto defaults unchanged: **Turnip Gen8
  V39** (StevenMXZ v39, Adreno 8xx/Gen8, `libvulkan_turnip_gen8.so`, fallback
  v27 > v26 > System), **PanVK JimVulkan mali-panvk r11** (v1.7.0, Mesa
  27.0.0-devel kbase, Mali, `libvulkan_panvk_jim.so`, fallback FristOneRR >
  rc17 > System) and **ValkyrieVK 0.2.0 malisx2 0.7.1 + Valhall fix**
  (experimental Mali-G57, `libvulkan_malisx2_valkyrie.so`, NEVER the default;
  no `VK_EXT_map_memory_placed`, may draw nothing without guest-address
  memory). Mali selections are native-gated on vendor `0x13B5` (mirror of the
  Adreno gate, incl. Mali-named imports); wrong-vendor selections fall back,
  logged, to Auto. See `DRIVERS_1015_REPORT.md`.
- **DXVK**: since 6.0.4 **3.2.1 is the default + Mali preset backend** (own `dxvk321_cache`),
  paired with FristOneRR; **2.6.9 is the automatic fallback** (load failure or missing
  Vulkan 1.3 + maintenance5/6, load_store_op_none, depth_clip_enable, robustness2) and stays
  selectable. 2.7.1 upstream is an optional test backend (own `dxvk271_cache`,
  added 1.0.3/code 75, unproven on the phone; no kfail470 remap ported).
  3.1.1 upstream is an optional test backend (own `dxvk311_cache`, added
  1.0.4/code 76, unproven on the phone; kfail470 remap ported, same
  Mali+FristOneRR gate as 3.2.1; same Vulkan requirements set as 3.2.1).
  3.2.0 upstream (tag v3.2) is an optional test backend (own
  `dxvk320_cache`, added 1.0.9/code 81, unproven on the phone; exact
  "3.2.0"/"320" match before generic "3.2" everywhere so it never
  collides with the 3.2.1 default; kfail470 remap ported, same
  Mali+FristOneRR gate; same Vulkan requirements set as 3.2.1).
  3.1.0 upstream (tag v3.1) is an optional test backend (own
  `dxvk310_cache`, added 1.0.10/code 82, unproven on the phone; exact
  "3.1.0"/"310" match before generic "3.1" everywhere so it never
  collides with 3.1.1; kfail470 remap ported, same Mali+FristOneRR
  gate; same Vulkan requirements set as 3.2.1).
  2.7.0 upstream (tag v2.7) is an optional test backend (own
  `dxvk270_cache`, added 1.0.11/code 83, unproven on the phone;
  exact "2.7.0"/"270" match before generic "2.7" everywhere so it
  never collides with 2.7.1; WSI generation 0xA000; no kfail470
  remap -- no formatsAreBufferCopyCompatible, warning logged on
  Mali+FristOneRR, same as 2.7.1).
  2.6.2 upstream (tag v2.6.2) is an optional test backend (own
  `dxvk262_cache`, added 1.0.12/code 84, unproven on the phone;
  exact "2.6.2"/"262" match before generic '2' everywhere so it
  never collides with 2.6.9; WSI generation 0xB000; no
  maintenance5 requirement upstream; no kfail470 remap -- no
  formatsAreBufferCopyCompatible, warning logged on
  Mali+FristOneRR, same as 2.7.0).
  1.7.3 upstream is an optional test backend (own `dxvk173_cache`, added
  1.0.5/code 77, unproven on the phone; Vulkan 1.1, native layer grafted
  from dxvk-native by `prepare_173.py`, old presenter API kept; no
  kfail470 remap, no disableMsaa/samplerLodBias keys --
  `dxvk.useEarlyDiscard` exists and is emitted False on Mali).
  1.7.2 upstream is an optional test backend (own `dxvk172_cache`, added
  1.0.6/code 78, unproven on the phone; Vulkan 1.1, native layer grafted
  from dxvk-native by `prepare_172.py`, old presenter API kept; no
  kfail470 remap, no disableMsaa/samplerLodBias keys --
  `dxvk.useEarlyDiscard` exists and is emitted False on Mali; option set
  verified identical to 1.7.3, conf shared via `is_dxvk_17x`).
  1.5.5 upstream is an optional test backend (own `dxvk155_cache`, added
  1.0.7/code 79, unproven on the phone; Vulkan 1.1, no native layer and
  no util_monitor upstream, grafted from dxvk-native by
  `prepare_155.py` incl. `dxgi_output.h`, old presenter API kept; no
  kfail470 remap, no disableMsaa/samplerLodBias/tearFree keys --
  `dxvk.useEarlyDiscard` exists and is emitted False on Mali; conf
  shared with 1.7.x via `is_dxvk_legacy`, tearFree emission stays
  gated on `is_dxvk_17x` only).
  panDXVK v1.10.3-panVK.5 (isygold, based on DXVK v1.10.3) is an
  optional test backend "1.10 Mali" (own `dxvkpan_cache`, added
  1.0.8/code 80, unproven on the phone; BC->ASTC CPU transcode for
  PanVK/Mali, benefit doubtful -- see PANDXVK_REPORT.md; native layer
  grafted from dxvk-native by `prepare_pan.py`, project async via
  DXVK_ASYNC; no kfail470 remap, no useEarlyDiscard/samplerLodBias/
  enableAsync/hideNvidiaGpu keys -- dxgi.tearFree and dxgi.nvapiHack
  are the real keys; loader matches "1.10 Mali"/"pan" before the
  generic 1.10 branch so it never collides with 1.10.3-async).
  2.4.1 is proven bad on this phone (recreates the surface ~2x/frame,
  backgrounding crash). 1.10.3-async gave no FPS gain. Defaults do not change again without
  the owner's explicit say-so and a passing phone test.
- **Never patch `re7.exe`** (or any game binary): no proven FPS gain, can break the JIT.
  Never commit game files (see clean-room boundary above).
- **TSO** (x86 total-store-order emulation changes) stays **out** without explicit owner approval,
  isolated as its own experiment with soak testing — silent-corruption risk.
- **Frame generation stays off** (input lag; owner rejected it). Never pitch it as the low-FPS fix.
- **Config seeding**: `seed_re7_config()` in `android/native/android_main.c` writes
  `<userdir>/game_overlay/re7_config.ini` only when the `.cfg_re7_v2` signature changes;
  a matching signature preserves the user's config. Mali/low-RAM defaults (0.4.7): Interlaced,
  `ImageQualityRate=0.7`, AO/SSSS/Bloom/LensFlare off, VRAM default 2048 MB. Explicit launcher
  choices always win over defaults. Never invent INI keys without proof they exist in the game.
- **Localization**: every new launcher string in all five locales (English `values/`, German
  `values-de/`, pt-BR `values-pt-rBR/`, zh-CN `values-zh-rCN/`, Spanish `values-es/`).
- **Versioning**: bump `versionName`/`versionCode` (`android/app/build.gradle.kts`) on **every**
  build, unique each time, so builds are distinguishable on the phone.
- **Uploads**: announce every push/upload with the exact version and the direct Actions/artifact
  link. No silent holds; state failures and holds plainly with the root cause.
- **Before dispatching CI**: sweep the whole changed surface (declarations, headers, API level,
  link exports), not only the file CI last named. Run `python3 tools/audit_clean_tree.py`.
- **Build proof is CI** ("Build Lazy JIT APK (Clean-Room)" workflow): a local checkout is not
  proof the APK builds or contains the change. Verify the artifact/commit before announcing.
- **Honesty**: never promise FPS gains from config/menu tweaks; label fixes as proven, diagnostic,
  or authorized guess, with the evidence. One essential on-phone test at a time.
