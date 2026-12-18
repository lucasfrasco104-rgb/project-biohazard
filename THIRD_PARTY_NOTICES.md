# Third-Party Notices

This repository contains clean-room runtime, launcher, build tooling, and JIT glue code licensed under the MIT License (see `LICENSE`). It contains **no** copyrighted game binaries or game assets from *RE Engine (2019)* (all rights belong to their respective owners).

Building the Android APK fetches and links the following open-source third-party projects:

## Cranelift (`cranelift-codegen`, `cranelift-frontend`)
- **Project**: Bytecode Alliance / Wasmtime — <https://github.com/bytecodealliance/wasmtime>
- **License**: Apache License 2.0 with LLVM Exception
- **Usage**: On-device x86-64 → ARM64 / x86-64 code generation in the clean-room Lazy JIT (`jit/`).

## `iced-x86`
- **Project**: <https://github.com/icedland/iced>
- **License**: MIT License
- **Usage**: x86-64 instruction decoding in `jit/`.

## DXVK Native 1.9.2b
- **Project**: <https://github.com/Joshua-Ashton/dxvk-native> (upstream <https://github.com/doitsujin/dxvk>)
- **License**: zlib/libpng License
- **Usage**: Direct3D 11 & DXGI translation layer over Vulkan (with Android WSI in `gfx/dxvk/`).

## DXVK 1.10.3
- **Project**: <https://github.com/doitsujin/dxvk> (tag `v1.10.3`), with the native layer from DXVK Native above
- **License**: zlib/libpng License
- **Usage**: Optional switchable Direct3D 11 & DXGI translation backend (`libhp_dxvk_1103.so`, "1.10.3-async") with this project's async pipeline compilation.

## DXVK 3.2.1 + dxbc-spirv
- **Project**: <https://github.com/doitsujin/dxvk> (tag `v3.2.1`, commit `83247ae03db742faee609d31619a86dcdbfe0a3e`), including its `dxbc-spirv` subproject (<https://github.com/doitsujin/dxbc-spirv>)
- **License**: zlib/libpng License
- **Usage**: Optional, opt-in experimental Direct3D 11 & DXGI translation backend (`libhp_dxvk_321.so`, "3.2.1") with this project's Android WSI; the Mali play backend stays DXVK 2.6.9 and the launcher default is unchanged. The official release asset is Windows DLLs only, so the pinned source tag is fetched and compiled natively (see `tools/fetch_deps.sh`, `gfx/dxvk/prepare_321.py`).

## SDL3 (3.2.12)
- **Project**: <https://github.com/libsdl-org/SDL>
- **License**: zlib License
- **Usage**: Android Activity/window lifecycle, touch/mouse/gamepad input, and audio playback (`android/`).

## `libadrenotools`
- **Project**: <https://github.com/bylaws/libadrenotools>
- **License**: BSD-2-Clause License
- **Usage**: Custom Vulkan driver loading on Android (Auto-Turnip on Adreno 6xx and user-imported `.zip`/`.so` drivers).

## Mesa Turnip (Freedreno Vulkan Driver)
- **Project**: Mesa 3D (<https://gitlab.freedesktop.org/mesa/mesa>) / AdrenoToolsDrivers packaging
- **License**: MIT License
- **Usage**: Optional bundled open-source Vulkan driver for Qualcomm Adreno 6xx GPUs (`libvulkan_turnip.so`).

## Mesa PanVK (faux123 universal build, bundled default driver)
- **Project**: Mesa 3D (<https://gitlab.freedesktop.org/mesa/mesa>) PanVK driver, faux123 universal Android build `PanVK-faux123-universal-v2.0.0-rc17` (Mesa 26.3.0-devel per its `meta.json`; author faux123, vendor Mesa)
- **License**: MIT License (Mesa; the .adpkg itself ships no license file, so confirm before public redistribution)
- **Usage**: Bundled default Vulkan driver for Mali GPUs (`libvulkan_panfrost.so`, sha256 `4cca266d6dc5b6025128f28f15a2e34cc128f0234c997d354fa6bc32579c19a4`), stored as base64 asset parts (`assets/panvk_rc17.adpkg.zip.b64.part01..05`) and extracted on first use. Auto mode on Mali only, in the chain user-imported driver > bundled PanVK > System driver: it is the default when no imported driver exists and the fallback when an imported driver fails to load/probe; explicit system/Turnip/custom selections never use it.

## Mesa PanVK (FristOneRR v4.0.1 build, bundled optional test driver)
- **Project**: Mesa 3D PanVK driver, FristOneRR build `FristOneRR v4.0.1 (Mesa 27.0.0)` per its `meta.json` (author FristOneRR, vendor Mesa, minApi 28); source per its bundled `LICENSE-Mesa.txt`: <https://github.com/FristOneRR-Admin/FristOneRR-Panvk-Source>
- **License**: MIT License (Mesa + FristOneRR changes; the package ships `LICENSE-Mesa.txt`, which is extracted next to the library)
- **Usage**: Bundled OPTIONAL test Vulkan driver for Mali GPUs (`libvulkan_panfrost.so`, sha256 `a2ac19c6e57bcafb2b7b4c879ccf5cadebc9249249515d2c5fd111823423caf0`; package ZIP sha256 `d047e424f2a12662e35e74d8c6c680756b6dafe163107ab9485e303be743f4a5`), stored as base64 asset parts (`assets/panvk_frist401.adpkg.zip.b64.part01..07`) and extracted only when explicitly selected in the launcher. It never participates in the auto chain (user-imported > bundled faux123 rc17 > System) and is not the default; earlier FristOneRR builds did not work on the owner's phone, so this is a test option with no promise.

## `stb_vorbis` / `stb`
- **Project**: <https://github.com/nothings/stb>
- **License**: MIT / Public Domain (Unlicense)
- **Usage**: Optional runtime utility headers.

## Game Trademarks & Copyright
All third-party engine and title trademarks belong to their respective owners. This is an independent, unofficial open-source compatibility project and is not affiliated with or endorsed by the original rights holders You must own a legal PC copy of the game (Steam DX11 non-RT branch) to supply the game files.
