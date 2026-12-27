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

## DXVK 2.7.1
- **Project**: <https://github.com/doitsujin/dxvk> (tag `v2.7.1`, commit `c3dd74be6baec53786d4e064a572185b70347a17`)
- **License**: zlib/libpng License
- **Usage**: Optional, opt-in test Direct3D 11 & DXGI translation backend (`libhp_dxvk_271.so`, "2.7.1") with this project's Android WSI; the default backend stays DXVK 3.2.1 and the fallback 2.6.9. The pinned source tag is fetched and compiled natively (see `tools/fetch_deps.sh`, `gfx/dxvk/prepare_271.py`).

## DXVK 3.1.1
- **Project**: <https://github.com/doitsujin/dxvk> (tag `v3.1.1`, commit `b1a1c99ab52b687cf950d62c88bc2fa316b41663`)
- **License**: zlib/libpng License
- **Usage**: Optional, opt-in test Direct3D 11 & DXGI translation backend (`libhp_dxvk_311.so`, "3.1.1") with this project's Android WSI; the default backend stays DXVK 3.2.1 and the fallback 2.6.9. The pinned source tag is fetched and compiled natively (see `tools/fetch_deps.sh`, `gfx/dxvk/prepare_311.py`).

## DXVK 3.2.0
- **Project**: <https://github.com/doitsujin/dxvk> (tag `v3.2`, commit `1011dd97474a1c8c2608f3466429e4df45b36b7c`), including its `dxbc-spirv` subproject (<https://github.com/doitsujin/dxbc-spirv>)
- **License**: zlib/libpng License
- **Usage**: Optional, opt-in test Direct3D 11 & DXGI translation backend (`libhp_dxvk_320.so`, "3.2.0") with this project's Android WSI; the default backend stays DXVK 3.2.1 and the fallback 2.6.9. The pinned source tag is fetched and compiled natively (see `tools/fetch_deps.sh`, `gfx/dxvk/prepare_320.py`).

## DXVK 3.1.0
- **Project**: <https://github.com/doitsujin/dxvk> (tag `v3.1`, commit `70d7508c01201ed3d4bfb33da42ba834eafe3857`), including its `dxbc-spirv` subproject (<https://github.com/doitsujin/dxbc-spirv>)
- **License**: zlib/libpng License
- **Usage**: Optional, opt-in test Direct3D 11 & DXGI translation backend (`libhp_dxvk_310.so`, "3.1.0") with this project's Android WSI; the default backend stays DXVK 3.2.1 and the fallback 2.6.9. The pinned source tag is fetched and compiled natively (see `tools/fetch_deps.sh`, `gfx/dxvk/prepare_310.py`).

## DXVK 2.7.0
- **Project**: <https://github.com/doitsujin/dxvk> (tag `v2.7`, commit `54e9c1baa2b57d848ec35089b93844550c6a6277`)
- **License**: zlib/libpng License
- **Usage**: Optional, opt-in test Direct3D 11 & DXGI translation backend (`libhp_dxvk_270.so`, "2.7.0") with this project's Android WSI; the default backend stays DXVK 3.2.1 and the fallback 2.6.9. The pinned source tag is fetched and compiled natively (see `tools/fetch_deps.sh`, `gfx/dxvk/prepare_270.py`).

## DXVK 2.6.2
- **Project**: <https://github.com/doitsujin/dxvk> (tag `v2.6.2`, commit `9d6f54a1ade20d1d27dd421024717a636f3d8c68`)
- **License**: zlib/libpng License
- **Usage**: Optional, opt-in test Direct3D 11 & DXGI translation backend (`libhp_dxvk_262.so`, "2.6.2") with this project's Android WSI; the default backend stays DXVK 3.2.1 and the fallback 2.6.9. The pinned source tag is fetched and compiled natively (see `tools/fetch_deps.sh`, `gfx/dxvk/prepare_262.py`).

## DXVK 1.7.3
- **Project**: <https://github.com/doitsujin/dxvk> (tag `v1.7.3`, commit `b67639bdf044b8b4d946996efcad7b742090a5c9`)
- **License**: zlib/libpng License
- **Usage**: Optional, opt-in test Direct3D 11 & DXGI translation backend (`libhp_dxvk_173.so`, "1.7.3") with this project's Android WSI; the default backend stays DXVK 3.2.1 and the fallback 2.6.9. Upstream 1.7.3 has no native layer, so its native/WSI headers and a few interface-identical files are grafted from the pinned dxvk-native checkout (see the DXVK Native entry above). The pinned source tag is fetched and compiled natively (see `tools/fetch_deps.sh`, `gfx/dxvk/prepare_173.py`).

## DXVK 1.7.2
- **Project**: <https://github.com/doitsujin/dxvk> (tag `v1.7.2`, commit `7b9644f355428a07c42b94d6260ed8c3a09e6683`)
- **License**: zlib/libpng License
- **Usage**: Optional, opt-in test Direct3D 11 & DXGI translation backend (`libhp_dxvk_172.so`, "1.7.2") with this project's Android WSI; the default backend stays DXVK 3.2.1 and the fallback 2.6.9. Upstream 1.7.2 has no native layer, so its native/WSI headers and a few interface-identical files are grafted from the pinned dxvk-native checkout (see the DXVK Native entry above). The pinned source tag is fetched and compiled natively (see `tools/fetch_deps.sh`, `gfx/dxvk/prepare_172.py`).

## DXVK 1.5.5
- **Project**: <https://github.com/doitsujin/dxvk> (tag `v1.5.5`, commit `1e426cdb085f5f077753d80d13d8a97c9fbe3894`)
- **License**: zlib/libpng License
- **Usage**: Optional, opt-in test Direct3D 11 & DXGI translation backend (`libhp_dxvk_155.so`, "1.5.5") with this project's Android WSI; the default backend stays DXVK 3.2.1 and the fallback 2.6.9. Upstream 1.5.5 has no native layer (and no util_monitor), so its native/WSI headers and a few interface-identical files are grafted from the pinned dxvk-native checkout (see the DXVK Native entry above). The pinned source tag is fetched and compiled natively (see `tools/fetch_deps.sh`, `gfx/dxvk/prepare_155.py`).

## panDXVK v1.10.3-panVK.5
- **Project**: <https://github.com/isygold/panDXVK> (tag `v1.10.3-panVK.5`, commit `3b5becc02e39d4c0883be2a12c982dec39237c93`), based on DXVK v1.10.3 via dxvk-sarek
- **License**: zlib/libpng License
- **Usage**: Optional, opt-in test Direct3D 11 & DXGI translation backend (`libhp_dxvk_pan.so`, "1.10 Mali") with this project's Android WSI; the default backend stays DXVK 3.2.1 and the fallback 2.6.9. panDXVK adds a BC1-BC7 -> ASTC 4x4 CPU transcode for PanVK/Mali; its native layer is grafted from the pinned dxvk-native checkout (see the DXVK Native entry above). The pinned source tag is fetched and compiled natively -- no prebuilt binary is used (see `tools/fetch_deps.sh`, `gfx/dxvk/prepare_pan.py`).

## SDL3 (3.2.12)
- **Project**: <https://github.com/libsdl-org/SDL>
- **License**: zlib License
- **Usage**: Android Activity/window lifecycle, touch/mouse/gamepad input, and audio playback (`android/`).

## `libadrenotools`
- **Project**: <https://github.com/bylaws/libadrenotools>
- **License**: BSD-2-Clause License
- **Usage**: Custom Vulkan driver loading on Android (Auto-Turnip on Adreno 6xx and user-imported `.zip`/`.so` drivers).

## Mesa Turnip v26.0.0 R8 Gmem (Freedreno Vulkan Driver, bundled)
- **Project**: Mesa 3D (<https://gitlab.freedesktop.org/mesa/mesa>) Turnip, K11MCH1 AdrenoToolsDrivers packaging (<https://github.com/K11MCH1/AdrenoToolsDrivers>), release `v26.0.0-rc08`, asset `Turnip_v26.0.0_R8_Gmem.zip` (Mesa 26.0.0-devel, base commit `e9a83d530cce`, Vulkan 1.4.335 per the release notes)
- **License**: MIT License (Mesa). The packaging repository itself ships no license file; the driver is Mesa code, fetched at build time by `tools/fetch_deps.sh` from the pinned direct URL `https://github.com/K11MCH1/AdrenoToolsDrivers/releases/download/v26.0.0-rc08/Turnip_v26.0.0_R8_Gmem.zip` (never committed) and fatally validated before packaging: zip sha256 `b60bffe2844a271cd293011de307fe06d28549bd5b93d03749b7c9f39af4114b`, library `vulkan.ad07xx.so` sha256 `3806560e0eb7f78f40265d6d0eb2ec26c6db62bfc7d22e43003ced250bd2f5ba`, exact meta.json name/driverVersion/packageVersion/vendor/libraryName, ARM64 ELF, and refusal of any `adreno`/`qcom`/`qualcomm`-named entry.
- **Usage**: Bundled open-source Vulkan driver for Qualcomm Adreno GPUs (`libvulkan_turnip.so`): the Adreno Auto driver (6xx, and 7xx with stock Vulkan < 1.3) and the explicit "Turnip v26.0.0 R8 Gmem" option. Native-gated to Adreno (vendor `0x5143`); on Mali the selection falls back, logged, to the PanVK chain.

## Mesa Turnip v27.0.0-R3 (Freedreno Vulkan Driver, bundled, added 1.0.13)
- **Project**: Mesa 3D (<https://gitlab.freedesktop.org/mesa/mesa>) Turnip, StevenMXZ Adreno-Tools-Drivers packaging (<https://github.com/StevenMXZ/Adreno-Tools-Drivers>), release v40 (2026-11-23), asset `Turnip_v27.0.0-R3.zip` (built from upstream Mesa, Vulkan 1.4.368, one driver for Adreno 6xx/7xx/8xx per the release notes)
- **License**: MIT License (Mesa) for the driver; GPL-3.0 for the StevenMXZ build/patch set in that repository. Corresponding source: upstream Mesa at <https://gitlab.freedesktop.org/mesa/mesa> plus the patch set and build script at <https://github.com/StevenMXZ/Adreno-Tools-Drivers> (fetched at build time by `tools/fetch_deps.sh` from the pinned direct tag URL `https://github.com/StevenMXZ/Adreno-Tools-Drivers/releases/download/v40/Turnip_v27.0.0-R3.zip`, never committed, fatally validated: zip sha256 `3a3da776b614550fe8822363bfe7bacca8bc22a5e743d221c196333a54a07add`, library `libvulkan_freedreno.so` sha256 `4d09d8615018c431896d192fff3fdd770356626e4e2273451df8829e6f637864`, exact meta.json name `Turnip v27.0.0-R3` / driverVersion `Vulkan 1.4.368` / packageVersion `R2` / vendor `Mesa` / libraryName, ARM64 ELF, and refusal of any `adreno`/`qcom`/`qualcomm`-named entry).
- **Usage**: Bundled OPTIONAL explicit Vulkan driver for Qualcomm Adreno 6xx/7xx/8xx (`libvulkan_turnip27.so`). It is not the Auto default (Adreno Auto stays on v26.0.0 R8, Mali Auto stays on PanVK FristOneRR v4.0.1); load/probe failure falls back to bundled v26, then System. Native-gated to Adreno (vendor `0x5143`); on Mali the selection falls back, logged, to the PanVK chain.

## Mesa Turnip Gen8 V39 (Freedreno Vulkan Driver, bundled, added 1.0.15)
- **Project**: Mesa 3D (<https://gitlab.freedesktop.org/mesa/mesa>) Turnip, StevenMXZ Adreno-Tools-Drivers packaging (<https://github.com/StevenMXZ/Adreno-Tools-Drivers>), release v39 (2026-11-07, "V39 / v27-R2 build from upstream mesa"), asset `Turnip_Gen8_V39.zip` (unpatched build, Vulkan 1.4.367, Adreno 8xx/Gen8 only)
- **License**: MIT License (Mesa) for the driver; GPL-3.0 for the StevenMXZ build/patch set in that repository. Corresponding source: upstream Mesa at <https://gitlab.freedesktop.org/mesa/mesa> plus the patch set and build script at <https://github.com/StevenMXZ/Adreno-Tools-Drivers> (fetched at build time by `tools/fetch_deps.sh` from the pinned direct tag URL `https://github.com/StevenMXZ/Adreno-Tools-Drivers/releases/download/v39/Turnip_Gen8_V39.zip`, never committed, fatally validated by `tools/fetch_driver_pkg.py`: zip sha256 `572e415c11b636ea2a4c4968c60a9b24e459302549c8ea38e814dbd07e40654d` -- identical to the copy the owner supplied locally -- library `libvulkan_freedreno.so` sha256 `398b838b5d0b82b46ba2a209f8c2bd47bf3245c1059d5eed950b1db342b5cb39`, exact meta.json name `Turnip Gen8 V39` / author `StevenMXZ` / driverVersion `Vulkan 1.4.367` / packageVersion `34` / vendor `Mesa` / libraryName, ARM64 ELF, exact package file set, and refusal of any `adreno`/`qcom`/`qualcomm`-named entry).
- **Usage**: Bundled OPTIONAL explicit Vulkan driver for Qualcomm Adreno 8xx/Gen8 (`libvulkan_turnip_gen8.so`). It is not the Auto default (Adreno Auto stays on v26.0.0 R8, Mali Auto stays on PanVK FristOneRR v4.0.1); load/probe failure falls back to bundled v27 R3, then v26 R8, then System. Native-gated to Adreno (vendor `0x5143`); on Mali the selection falls back, logged, to the PanVK chain.

## Mesa PanVK (JimVulkan mali-panvk r11 build, bundled, added 1.0.15)
- **Project**: JimVulkan mali-panvk (<https://github.com/JimVulkan/mali-panvk>), release v1.7.0 ("mali-panvk r11", built from `f434375`), asset `mali-panvk-27.0.0-devel-r11.zip`: a port of Mesa 27.0.0-devel PanVK to the stock Arm kbase kernel driver for Mali Bifrost/Valhall GPUs (incl. Mali-G57, Vulkan 1.4 on Valhall per the release notes; meta.json driverVersion `Vulkan 1.3.370`, packageVersion `14`, minApi 31)
- **License**: MIT License (repository license; the package ships `NOTICE.txt` with the full third-party notices -- Mesa/libdrm MIT, zlib, xxHash BSD-2-Clause, SoftFloat BSD-3-Clause, BLAKE3 Apache-2.0, AOSP/LLVM Apache-2.0 -- hash-pinned and validated at fetch time). Fetched at build time by `tools/fetch_deps.sh` from the pinned direct tag URL `https://github.com/JimVulkan/mali-panvk/releases/download/v1.7.0/mali-panvk-27.0.0-devel-r11.zip`, never committed, fatally validated: zip sha256 `fb2ddaa2456988e458fc39ece5ede507729c22f138477f481e185d38596b8dc3` (the hash published in the release notes), library `libvulkan_panfrost.so` sha256 `7ec4ffa9cfd141f3e38f9b1999a9ed8e17d4acce4fa0cce88edb1567fe926482`, exact meta.json name/author/driverVersion/packageVersion/vendor/libraryName, `NOTICE.txt` sha256 `3306173e7ca952208a0845cb346233255478d0593a8383661972f3e74677b9a9`, ARM64 ELF, exact package file set.
- **Usage**: Bundled OPTIONAL explicit Vulkan driver for Mali GPUs (`libvulkan_panvk_jim.so`). It is never the Auto default (FristOneRR v4.0.1 stays default, faux123 rc17 fallback); load/probe failure falls back, logged, to FristOneRR > rc17 > System. Native-gated to Mali (vendor `0x13B5`); on a non-Mali GPU the selection falls back, logged, to Auto. Unproven in this game until an on-device test with image + log.

## ValkyrieVK 0.2.0 / malisx2 0.7.1 + Valhall fix (bundled, experimental, added 1.0.15)
- **Project**: ValkyrieVK (<https://github.com/HaziqDanish211/ValkryieVK>) release v0.2.0 (2026-12-15, experimental), asset `ValkyrieVK-MaliG57-Winlator.zip`: malisx2 0.7.1 (<https://github.com/bmdhacks/malisx2>, commit `11f03ca291aa19fe2c26e88abe80a50e3ba20859`) plus NeeKinG-bot's Valhall fix cherry-pick `65a6e6c6959aa2ad3aa2bbea59c636753eb85f91`, built by ValkyrieVK (see the package `PROVENANCE.json`, hash-pinned at fetch time). Upstream tested it on one Mali-G57 phone and one game only, and marks this profile unvalidated.
- **License**: MIT License (ValkyrieVK packaging, malisx2/ARMSX2, and Mesa vendor code; the package ships `LICENSE-Mesa.rst` + `LICENSE-malisx2.txt`, both hash-pinned). Fetched at build time by `tools/fetch_deps.sh` from the pinned direct tag URL `https://github.com/HaziqDanish211/ValkryieVK/releases/download/v0.2.0/ValkyrieVK-MaliG57-Winlator.zip`, never committed, fatally validated: zip sha256 `c0e0693ac8ea89549409d2c43213361dd4846b1e3083bb5b534d25d4fa8e4874`, library `libvulkan_malisx2.so` sha256 `728f8b43f8f4ae532f0259b44a093cef4fcbccc3ecaabb345adddedb99c27bd8` (also required to match `PROVENANCE.json` driverSha256), exact meta.json name/author/driverVersion/packageVersion/vendor/libraryName, license/provenance file hashes, ARM64 ELF, exact package file set.
- **Usage**: Bundled OPTIONAL explicit EXPERIMENTAL Vulkan driver for Mali-G57 (`libvulkan_malisx2_valkyrie.so`), labelled experimental in the menu. It is NEVER the default: malisx2 has no `VK_EXT_map_memory_placed` and may draw nothing in apps that do not supply guest-address memory. Load/probe failure falls back, logged, to FristOneRR > rc17 > System. Native-gated to Mali (vendor `0x13B5`); on a non-Mali GPU the selection falls back, logged, to Auto. Unproven in this game until an on-device test with image + log.

## Qualcomm proprietary Adreno drivers v886.6 / v891.17 (NOT bundled, import-only)
- **Project**: Qualcomm proprietary Vulkan driver, repacked for AdrenoTools by third parties from device firmware (v886.6 for Adreno 7xx, v891.17 for Adreno 8xx).
- **License**: Proprietary. No redistribution licence was found, so **no Qualcomm binary is bundled, fetched, or linked by this project** (the CI APK gate refuses an APK containing a Qualcomm Vulkan library).
- **Usage**: Import-only slots in the driver menu. A user who lawfully has such a package may import it through the existing custom-driver import; selecting the slot then activates the matching imported package (matched by name/source file). Without a matching import, or on a non-Adreno GPU, selection falls back, logged, to Auto. The user is responsible for their right to use any driver they import.

## Mesa PanVK (faux123 universal build, bundled default driver)
- **Project**: Mesa 3D (<https://gitlab.freedesktop.org/mesa/mesa>) PanVK driver, faux123 universal Android build `PanVK-faux123-universal-v2.0.0-rc17` (Mesa 26.3.0-devel per its `meta.json`; author faux123, vendor Mesa)
- **License**: MIT License (Mesa; the .adpkg itself ships no license file, so confirm before public redistribution)
- **Usage**: Bundled default Vulkan driver for Mali GPUs (`libvulkan_panfrost.so`, sha256 `4cca266d6dc5b6025128f28f15a2e34cc128f0234c997d354fa6bc32579c19a4`), stored as base64 asset parts (`assets/panvk_rc17.adpkg.zip.b64.part01..05`) and extracted on first use. Auto mode on Mali only, in the chain user-imported driver > bundled PanVK > System driver: it is the default when no imported driver exists and the fallback when an imported driver fails to load/probe; explicit system/Turnip/custom selections never use it.

## Mesa PanVK (FristOneRR v4.0.1 build, bundled optional test driver)
- **Project**: Mesa 3D PanVK driver, FristOneRR build `FristOneRR v4.0.1 (Mesa 27.0.0)` per its `meta.json` (author FristOneRR, vendor Mesa, minApi 28); source per its bundled `LICENSE-Mesa.txt`: <https://github.com/FristOneRR-Admin/FristOneRR-Panvk-Source>
- **License**: MIT License (Mesa + FristOneRR changes; the package ships `LICENSE-Mesa.txt`, which is extracted next to the library)
- **Usage**: Bundled OPTIONAL test Vulkan driver for Mali GPUs (`libvulkan_panfrost.so`, sha256 `a2ac19c6e57bcafb2b7b4c879ccf5cadebc9249249515d2c5fd111823423caf0`; package ZIP sha256 `d047e424f2a12662e35e74d8c6c680756b6dafe163107ab9485e303be743f4a5`), stored as base64 asset parts (`assets/panvk_frist401.adpkg.zip.b64.part01..07`) and extracted only when explicitly selected in the launcher. It never participates in the auto chain (user-imported > bundled faux123 rc17 > System) and is not the default; earlier FristOneRR builds did not work on the owner's phone, so this is a test option with no promise.

## Mesa PanVK (FristOneRR v3.7.0 build, bundled TEST driver, added 2026-12-27)
- **Project**: Mesa 3D PanVK driver, FristOneRR build `PanVK-FristOneRR-V.3.7.0` per its `meta.json` (author FristOneRR, vendor Mesa, minApi 28, Mesa 27), official release <https://github.com/FristOneRR/FristOneRR-Panvk-Driver/releases/tag/v3.7.0>; source per its bundled `LICENSE-Mesa.txt`: <https://github.com/FristOneRR-Admin/FristOneRR-Panvk-Source>
- **License**: MIT License (Mesa + FristOneRR changes; the package ships `LICENSE-Mesa.txt`, which is extracted next to the library)
- **Usage**: Bundled OPTIONAL TEST Vulkan driver for Mali GPUs (`libvulkan_panfrost.so`, sha256 `e6e92930cc70f3fae6d7157c5de71598f27b4b1fdfce89504f6c8b6aeda12801`; package ZIP sha256 `6e9129a3b9db5204c315df2ba5836fb88dea063686a0d11426de992e9e2409c5`, verified against the hash published in the release notes before embedding), stored as base64 asset parts (`assets/panvk_frist370.adpkg.zip.b64.part01..05`) and extracted only when explicitly selected in the launcher. It predates the Kraid shader compiler (introduced in FristOneRR v4.0.0) and exists to A/B the kfail470 Kraid panic class; it is never the Auto default (v4.0.1 stays default, faux123 rc17 fallback) and carries no performance promise.

## `stb_vorbis` / `stb`
- **Project**: <https://github.com/nothings/stb>
- **License**: MIT / Public Domain (Unlicense)
- **Usage**: Optional runtime utility headers.

## FFmpeg 7.1.1 (cutscene conversion decode, opt-in build)
- **Project**: FFmpeg (<https://ffmpeg.org>), release 7.1.1, official tarball `https://ffmpeg.org/releases/ffmpeg-7.1.1.tar.xz`, sha256 `733984395e0dbbe5c046abda2dc49a5544e7e0e1e2366bba849222ae9e3a03b1` (computed from the official tarball 2026-12-19, verified fatally at fetch time).
- **License**: GNU Lesser General Public License v2.1 or later (LGPL v2.1+). The build is minimal and LGPL-only: `--disable-everything` with only the ASF demuxer, VC-1/WMV3 and WMA (wmav1/wmav2/wmapro/wmalossless) decoders, VC-1 parser, file protocol, libswscale and libswresample re-enabled; no `--enable-gpl`, no `--enable-nonfree`, no libx264 (H.264/AAC encoding is Android MediaCodec). Corresponding source is the pinned tarball above, fetched by `tools/fetch_deps.sh` only when `HP_CUTSCENE_FFMPEG=1` and cross-compiled by `tools/build_ffmpeg_android.sh`; never committed, never a prebuilt binary.
- **Usage**: Static libraries linked into the optional `libhp_cutscene.so`, which converts cutscenes captured from the user's own game files (`user/videos_wmv/<hash16>.wmv`) to MP4 (`user/videos_mp4/<hash16>.mp4`) entirely on-device. Builds without the opt-in fetch ship without the library and the launcher reports the conversion engine as missing. No game files are downloaded, bundled or distributed.

## Game Trademarks & Copyright
All third-party engine and title trademarks belong to their respective owners. This is an independent, unofficial open-source compatibility project and is not affiliated with or endorsed by the original rights holders You must own a legal PC copy of the game (Steam DX11 non-RT branch) to supply the game files.
