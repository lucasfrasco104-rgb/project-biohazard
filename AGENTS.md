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

- **GPU driver**: the working custom driver is **PanVK faux123 universal** (Mesa, ICD-only).
  FristOneRR builds do **not** work on this phone. Vulkan wrappers (FristOneRR wrapper,
  wrapper-leegao) are abandoned and proven not to load/work in this APK — never reintroduce them,
  not even behind a toggle.
- **DXVK**: **2.6.9 is the play backend** on Mali. 2.4.1 is proven bad on this phone (recreates the
  surface ~2x/frame, backgrounding crash). 1.10.3-async gave no FPS gain. The launcher default
  (1.9.2) does not change without the owner's explicit say-so. DXVK 3.2.1 (6.0.2) is an opt-in
  experimental test backend only (own `dxvk321_cache`); it needs Vulkan 1.3 + maintenance5/6,
  load_store_op_none, depth_clip_enable, robustness2 and may not load on PanVK -- never make it
  the default/preset without the owner's explicit say-so and a passing phone test. Likewise the
  bundled PanVK FristOneRR v4.0.1 (6.0.2) is an explicit test option only; auto/Mali stays
  faux123 rc17 (earlier FristOneRR builds did not work on this phone).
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
