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
- **DXVK**: since 6.0.4 **3.2.1 is the default + Mali preset backend** (own `dxvk321_cache`),
  paired with FristOneRR; **2.6.9 is the automatic fallback** (load failure or missing
  Vulkan 1.3 + maintenance5/6, load_store_op_none, depth_clip_enable, robustness2) and stays
  selectable. 2.4.1 is proven bad on this phone (recreates the surface ~2x/frame,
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
