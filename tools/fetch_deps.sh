#!/bin/sh
# Fetch the pinned third-party sources used by the build into third_party/ (never committed):
#   - dxvk-native (zlib, Direct3D 11 -> Vulkan) at tag native-1.9.2b
#   - DXVK 1.10.3 (zlib, doitsujin/dxvk tag v1.10.3) for the 1.10.3-async
#     backend; its native layer is grafted from dxvk-native by
#     gfx/dxvk/prepare_1103.py
#   - DXVK 3.2.1 (zlib, doitsujin/dxvk tag v3.2.1) for the optional
#     3.2.1 backend; prepared by gfx/dxvk/prepare_321.py
#   - DXVK 2.7.1 (zlib, doitsujin/dxvk tag v2.7.1) for the optional
#     2.7.1 test backend; prepared by gfx/dxvk/prepare_271.py
#   - DXVK 3.1.1 (zlib, doitsujin/dxvk tag v3.1.1) for the optional
#     3.1.1 test backend; prepared by gfx/dxvk/prepare_311.py
#   - DXVK 1.7.3 (zlib, doitsujin/dxvk tag v1.7.3) for the optional
#     1.7.3 test backend; prepared by gfx/dxvk/prepare_173.py, which
#     grafts its native layer from the dxvk-native checkout above
#   - DXVK 1.7.2 (zlib, doitsujin/dxvk tag v1.7.2) for the optional
#     1.7.2 test backend; prepared by gfx/dxvk/prepare_172.py, which
#     grafts its native layer from the dxvk-native checkout above
#   - DXVK 1.5.5 (zlib, doitsujin/dxvk tag v1.5.5) for the optional
#     1.5.5 test backend; prepared by gfx/dxvk/prepare_155.py, which
#     grafts its native layer from the dxvk-native checkout above
#   - DXVK 3.2.0 (zlib, doitsujin/dxvk tag v3.2) for the optional
#     3.2.0 test backend; prepared by gfx/dxvk/prepare_320.py
#   - DXVK 3.1.0 (zlib, doitsujin/dxvk tag v3.1) for the optional
#     3.1.0 test backend; prepared by gfx/dxvk/prepare_310.py
#   - DXVK 2.7.0 (zlib, doitsujin/dxvk tag v2.7) for the optional
#     2.7.0 test backend; prepared by gfx/dxvk/prepare_270.py
#   - DXVK 2.6.2 (zlib, doitsujin/dxvk tag v2.6.2) for the optional
#     2.6.2 test backend; prepared by gfx/dxvk/prepare_262.py
#   - panDXVK v1.10.3-panVK.5 (zlib, isygold/panDXVK) for the optional
#     "1.10 Mali" test backend; prepared by gfx/dxvk/prepare_pan.py,
#     which grafts its native layer from the dxvk-native checkout
#     above. Source only -- never a prebuilt binary/DLL release asset.
#   - SDL 3.2.12 (zlib, Android window/input/gamepad/audio)
#   - libadrenotools (BSD-2-Clause, custom Vulkan driver loader)
#   - Mesa Turnip v26.0.0-R8 GMEM (MIT, Adreno 6xx/7xx Vulkan driver)
#   - Mesa Turnip v27.0.0-R3 (MIT Mesa + GPL-3.0 StevenMXZ patch set,
#     Adreno 6xx/7xx/8xx unified Vulkan driver, explicit option only)
#   Qualcomm proprietary drivers (v886.6/v891.17) are NEVER fetched or
#   bundled: no redistribution licence; import-only slots in the app.
#   - stb (public domain): stb_vorbis.c, needed by runtime/src/vorbis.c
#     (upstream only worked because the author's local third_party had it;
#     fetch_deps never fetched it, so a fresh build failed at 4/7)
#   - DXVK header submodules (see below): Vulkan-Headers + SPIRV-Headers +
#     mingw-directx-headers, populated at the pinned versions.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
TP=$ROOT/third_party

DXVK_REPO=https://github.com/Joshua-Ashton/dxvk-native.git
DXVK_TAG=native-1.9.2b

# A tracked absolute symlink (author's dev machine) dangles on any other
# machine and makes mkdir -p fail with "File exists"; drop non-directories.
if [ ! -d "$TP" ]; then rm -f "$TP"; fi
mkdir -p "$TP/dl"
cd "$TP"
get() { [ -s "$2" ] || curl -fsSL -o "$2" "$1"; }

if [ ! -d dxvk-native/.git ]; then
  git clone -q --depth 1 --branch "$DXVK_TAG" "$DXVK_REPO" dxvk-native
  echo "dxvk-native $DXVK_TAG"
fi

# dxvk-gplall has no release tag: GPLALL-master-2.6.9 is a moving branch, so
# pin the exact commit CI builds today (HEAD of the branch on 2026-12-10,
# verified with git ls-remote). A future upstream push must no silently
# change what the next clean build compiles.
DXVK_GPLALL_SHA=e9a8af02fa6412a4cd30d7abb7cc8c99c3c228b4
if [ ! -d dxvk-gplall/.git ]; then
  git clone -q https://github.com/Digger1955/dxvk-gplall.git dxvk-gplall
  git -C dxvk-gplall checkout -q "$DXVK_GPLALL_SHA"
  echo "dxvk-gplall $DXVK_GPLALL_SHA (was branch GPLALL-master-2.6.9)"
fi

# DXVK 1.10.3 upstream (doitsujin/dxvk): pin the exact commit the v1.10.3
# tag points at (tag object 57740c6ac9c62f3f26c4b5237d7edf3c40797941).
# Full clone (not --depth 1) so the pinned commit can be checked out.
# v1.10.3 has NO git submodules (no .gitmodules at that commit;
# include/vulkan and include/spirv are plain files in the tree), so there
# is nothing to populate and no raw-access-chains header gate for it.
DXVK_1103_SHA=e4fd5e9e8d335e8a2c0814829207cbd421f7e40e
if [ ! -d dxvk-1103/.git ]; then
  git clone -q https://github.com/doitsujin/dxvk.git dxvk-1103
  git -C dxvk-1103 checkout -q "$DXVK_1103_SHA"
  echo "dxvk 1.10.3 $DXVK_1103_SHA (tag v1.10.3)"
fi

# DXVK 3.2.1 upstream (doitsujin/dxvk): pin the exact commit the
# v3.2.1 tag points at (annotated tag object
# d04838865fd525ab3509f57174e569422655496b, released 2026-12-08).
# The official release asset dxvk-3.2.1.tar.gz (sha256
# 18798917339c189a6b310f7f72a52fb85bbffc3b2c947b7934b5d271e522405c,
# verified against the GitHub release digest) contains Windows DLLs
# only, so -- like 1.10.3 -- the source tag is compiled natively.
# Full clone (not --depth 1) so the pinned commit can be checked out.
DXVK_321_SHA=83247ae03db742faee609d31619a86dcdbfe0a3e
if [ ! -d dxvk-321/.git ]; then
  git clone -q https://github.com/doitsujin/dxvk.git dxvk-321
  git -C dxvk-321 checkout -q "$DXVK_321_SHA"
  echo "dxvk 3.2.1 $DXVK_321_SHA (tag v3.2.1)"
fi
# 3.2.1 submodules the native build needs: Vulkan/SPIRV headers,
# mingw-directx-headers and the dxbc-spirv shader compiler (plus its
# own SPIRV-Headers). libdisplay-info is NOT needed: prepare_321.py
# stubs wsi_edid.cpp, same as 2.6.9.
if [ -d dxvk-321/.git ]; then
  git -C dxvk-321 submodule update --init --depth 1 include/vulkan include/spirv include/native/directx subprojects/dxbc-spirv
  git -C dxvk-321/subprojects/dxbc-spirv submodule update --init --depth 1
  echo "dxvk-321 headers + dxbc-spirv ready"
fi

# DXVK 2.7.1 upstream (doitsujin/dxvk): pin the exact commit the
# v2.7.1 tag points at (annotated tag object
# ab3631f80d9cd493676d4342bf614028c72e7484). Optional test backend
# only -- the default stays 3.2.1 and the fallback 2.6.9. Like
# 1.10.3/3.2.1 the pinned source tag is compiled natively.
# Full clone (not --depth 1) so the pinned commit can be checked out.
DXVK_271_SHA=c3dd74be6baec53786d4e064a572185b70347a17
if [ ! -d dxvk-271/.git ]; then
  git clone -q https://github.com/doitsujin/dxvk.git dxvk-271
  git -C dxvk-271 checkout -q "$DXVK_271_SHA"
  echo "dxvk 2.7.1 $DXVK_271_SHA (tag v2.7.1)"
fi
# 2.7.1 submodules the native build needs: Vulkan/SPIRV headers and
# mingw-directx-headers. No dxbc-spirv subproject yet at v2.7.1
# (in-tree src/dxbc) and libdisplay-info is NOT needed:
# prepare_271.py stubs wsi_edid.cpp, same as 2.6.9/3.2.1.
if [ -d dxvk-271/.git ]; then
  git -C dxvk-271 submodule update --init --depth 1 include/vulkan include/spirv include/native/directx
  echo "dxvk-271 headers ready"
fi

# DXVK 3.1.1 upstream (doitsujin/dxvk): pin the exact commit the
# v3.1.1 tag points at (annotated tag object
# 1e0f92318d6ec7b7286e050d9e24fd01a2d09c92, verified with
# git ls-remote). Optional test backend only -- the default stays
# 3.2.1 and the fallback 2.6.9. Like 3.2.1 the pinned source tag
# is compiled natively. Full clone (not --depth 1) so the pinned
# commit can be checked out.
DXVK_311_SHA=b1a1c99ab52b687cf950d62c88bc2fa316b41663
if [ ! -d dxvk-311/.git ]; then
  git clone -q https://github.com/doitsujin/dxvk.git dxvk-311
  git -C dxvk-311 checkout -q "$DXVK_311_SHA"
  echo "dxvk 3.1.1 $DXVK_311_SHA (tag v3.1.1)"
fi
# 3.1.1 submodules the native build needs, same set as 3.2.1:
# Vulkan/SPIRV headers, mingw-directx-headers and the dxbc-spirv
# subproject (with its own spirv_headers). libdisplay-info is NOT
# needed: prepare_311.py stubs wsi_edid.cpp, same as 3.2.1.
if [ -d dxvk-311/.git ]; then
  git -C dxvk-311 submodule update --init --depth 1 include/vulkan include/spirv include/native/directx subprojects/dxbc-spirv
  git -C dxvk-311/subprojects/dxbc-spirv submodule update --init --depth 1
  echo "dxvk-311 headers + dxbc-spirv ready"
fi

# DXVK 3.2.0 upstream (doitsujin/dxvk): pin the exact commit the
# v3.2 tag points at (annotated tag object
# fe14e89a64884b0006d1dff6d32ef05cf7b3e68e, verified with
# git ls-remote). Optional test backend only -- the default stays
# 3.2.1 and the fallback 2.6.9. Like 3.2.1 the pinned source tag
# is compiled natively. Full clone (not --depth 1) so the pinned
# commit can be checked out.
DXVK_320_SHA=1011dd97474a1c8c2608f3466429e4df45b36b7c
if [ ! -d dxvk-320/.git ]; then
  git clone -q https://github.com/doitsujin/dxvk.git dxvk-320
  git -C dxvk-320 checkout -q "$DXVK_320_SHA"
  echo "dxvk 3.2.0 $DXVK_320_SHA (tag v3.2)"
fi
# 3.2.0 submodules the native build needs, same set as 3.2.1:
# Vulkan/SPIRV headers, mingw-directx-headers and the dxbc-spirv
# subproject (with its own spirv_headers). libdisplay-info is NOT
# needed: prepare_320.py stubs wsi_edid.cpp, same as 3.2.1.
if [ -d dxvk-320/.git ]; then
  git -C dxvk-320 submodule update --init --depth 1 include/vulkan include/spirv include/native/directx subprojects/dxbc-spirv
  git -C dxvk-320/subprojects/dxbc-spirv submodule update --init --depth 1
  echo "dxvk-320 headers + dxbc-spirv ready"
fi

# DXVK 3.1.0 upstream (doitsujin/dxvk): pin the exact commit the
# v3.1 tag points at (annotated tag object
# a1596f766f236244686c0c0fffba4416f0e185b1, verified with
# git ls-remote). Optional test backend only -- the default stays
# 3.2.1 and the fallback 2.6.9. Like 3.1.1 the pinned source tag
# is compiled natively. Full clone (not --depth 1) so the pinned
# commit can be checked out.
DXVK_310_SHA=70d7508c01201ed3d4bfb33da42ba834eafe3857
if [ ! -d dxvk-310/.git ]; then
  git clone -q https://github.com/doitsujin/dxvk.git dxvk-310
  git -C dxvk-310 checkout -q "$DXVK_310_SHA"
  echo "dxvk 3.1.0 $DXVK_310_SHA (tag v3.1)"
fi
# 3.1.0 submodules the native build needs, same set as 3.1.1:
# Vulkan/SPIRV headers, mingw-directx-headers and the dxbc-spirv
# subproject (with its own spirv_headers). libdisplay-info is NOT
# needed: prepare_310.py stubs wsi_edid.cpp, same as 3.1.1.
if [ -d dxvk-310/.git ]; then
  git -C dxvk-310 submodule update --init --depth 1 include/vulkan include/spirv include/native/directx subprojects/dxbc-spirv
  git -C dxvk-310/subprojects/dxbc-spirv submodule update --init --depth 1
  echo "dxvk-310 headers + dxbc-spirv ready"
fi

# DXVK 2.7.0 upstream (doitsujin/dxvk): pin the exact commit the
# v2.7 tag points at (annotated tag object
# 0b621361c2b735c86b30940f62b3cf07ef18da1c, verified with
# git ls-remote). Optional test backend only -- the default stays
# 3.2.1 and the fallback 2.6.9. Like 2.7.1 the pinned source tag
# is compiled natively. Full clone (not --depth 1) so the pinned
# commit can be checked out.
DXVK_270_SHA=54e9c1baa2b57d848ec35089b93844550c6a6277
if [ ! -d dxvk-270/.git ]; then
  git clone -q https://github.com/doitsujin/dxvk.git dxvk-270
  git -C dxvk-270 checkout -q "$DXVK_270_SHA"
  echo "dxvk 2.7.0 $DXVK_270_SHA (tag v2.7)"
fi
# 2.7.0 submodules the native build needs, same set as 2.7.1:
# Vulkan/SPIRV headers and mingw-directx-headers. No dxbc-spirv
# subproject yet at v2.7 (in-tree src/dxbc) and libdisplay-info
# is NOT needed: prepare_270.py stubs wsi_edid.cpp, same as 2.7.1.
if [ -d dxvk-270/.git ]; then
  git -C dxvk-270 submodule update --init --depth 1 include/vulkan include/spirv include/native/directx
  echo "dxvk-270 headers ready"
fi

# DXVK 2.6.2 upstream (doitsujin/dxvk): pin the exact commit the
# v2.6.2 tag points at (annotated tag object
# e2373f9421f2c70583aea75c54219fbdcd67959c, verified with
# git ls-remote). Optional test backend only -- the default stays
# 3.2.1 and the fallback 2.6.9. Like 2.7.0 the pinned source tag
# is compiled natively. Full clone (not --depth 1) so the pinned
# commit can be checked out. 2.6.2 does not require
# VK_KHR_maintenance5 (optional, supports()-gated upstream).
DXVK_262_SHA=9d6f54a1ade20d1d27dd421024717a636f3d8c68
if [ ! -d dxvk-262/.git ]; then
  git clone -q https://github.com/doitsujin/dxvk.git dxvk-262
  git -C dxvk-262 checkout -q "$DXVK_262_SHA"
  echo "dxvk 2.6.2 $DXVK_262_SHA (tag v2.6.2)"
fi
# 2.6.2 submodules the native build needs, same set as 2.7.0:
# Vulkan/SPIRV headers and mingw-directx-headers. No dxbc-spirv
# subproject yet at v2.6.2 (in-tree src/dxbc) and libdisplay-info
# is NOT needed: prepare_262.py stubs wsi_edid.cpp, same as 2.7.0.
if [ -d dxvk-262/.git ]; then
  git -C dxvk-262 submodule update --init --depth 1 include/vulkan include/spirv include/native/directx
  echo "dxvk-262 headers ready"
fi

# DXVK 1.7.3 upstream (doitsujin/dxvk): pin the exact commit the
# v1.7.3 tag points at (annotated tag object
# 6a77110cdcd5e72f1c334e94f9dc6f8bb3952ef5, verified with
# git ls-remote). Optional test backend only -- the default stays
# 3.2.1 and the fallback 2.6.9. v1.7.3 has NO git submodules (no
# .gitmodules at that commit; include/vulkan and include/spirv are
# plain files in the tree) and no native layer: prepare_173.py grafts
# it from the dxvk-native checkout fetched above. Full clone (not
# --depth 1) so the pinned commit can be checked out.
DXVK_173_SHA=b67639bdf044b8b4d946996efcad7b742090a5c9
if [ ! -d dxvk-173/.git ]; then
  git clone -q https://github.com/doitsujin/dxvk.git dxvk-173
  git -C dxvk-173 checkout -q "$DXVK_173_SHA"
  echo "dxvk 1.7.3 $DXVK_173_SHA (tag v1.7.3)"
fi

# DXVK 1.7.2 upstream (doitsujin/dxvk): pin the exact commit the
# v1.7.2 tag points at (annotated tag object
# f60b66407e69b5f47461f250352697ccd9bdd0be, verified with
# git ls-remote). Optional test backend only -- the default stays
# 3.2.1 and the fallback 2.6.9. Like v1.7.3 it has NO git
# submodules (no .gitmodules at that commit; include/vulkan and
# include/spirv are plain files in the tree) and no native layer:
# prepare_172.py grafts it from the dxvk-native checkout fetched
# above. Full clone (not --depth 1) so the pinned commit can be
# checked out.
DXVK_172_SHA=7b9644f355428a07c42b94d6260ed8c3a09e6683
if [ ! -d dxvk-172/.git ]; then
  git clone -q https://github.com/doitsujin/dxvk.git dxvk-172
  git -C dxvk-172 checkout -q "$DXVK_172_SHA"
  echo "dxvk 1.7.2 $DXVK_172_SHA (tag v1.7.2)"
fi

# DXVK 1.5.5 upstream (doitsujin/dxvk): pin the exact commit the
# v1.5.5 tag points at (annotated tag object
# 8f827408b3615c3acfed1059945641036d351a9d, verified with
# git ls-remote). Optional test backend only -- the default stays
# 3.2.1 and the fallback 2.6.9. Like v1.7.3/v1.7.2 it has NO git
# submodules (no .gitmodules at that commit; include/vulkan and
# include/spirv are plain files in the tree) and no native layer
# (not even util_monitor): prepare_155.py grafts it from the
# dxvk-native checkout fetched above. Full clone (not --depth 1)
# so the pinned commit can be checked out.
DXVK_155_SHA=1e426cdb085f5f077753d80d13d8a97c9fbe3894
if [ ! -d dxvk-155/.git ]; then
  git clone -q https://github.com/doitsujin/dxvk.git dxvk-155
  git -C dxvk-155 checkout -q "$DXVK_155_SHA"
  echo "dxvk 1.5.5 $DXVK_155_SHA (tag v1.5.5)"
fi

# panDXVK (isygold/panDXVK): pin the exact commit the
# v1.10.3-panVK.5 tag points at (tag ref
# 3b5becc02e39d4c0883be2a12c982dec39237c93, verified with
# git ls-remote; lightweight tag, ref == commit). Optional test
# backend only ("1.10 Mali") -- the default stays 3.2.1 and the
# fallback 2.6.9. Based on DXVK v1.10.3 with a BC->ASTC CPU
# transcode for PanVK/Mali; benefit here is doubtful/unproven
# (see PANDXVK_REPORT.md). It has NO git submodules at that commit
# (include/vulkan and include/spirv are plain files) and no native
# layer: prepare_pan.py grafts it from the dxvk-native checkout
# fetched above. The pinned source is compiled natively; the
# upstream release DLLs are never downloaded. Full clone (not
# --depth 1) so the pinned commit can be checked out.
DXVK_PAN_SHA=3b5becc02e39d4c0883be2a12c982dec39237c93
if [ ! -d dxvk-pan/.git ]; then
  git clone -q https://github.com/isygold/panDXVK.git dxvk-pan
  git -C dxvk-pan checkout -q "$DXVK_PAN_SHA"
  echo "panDXVK $DXVK_PAN_SHA (tag v1.10.3-panVK.5)"
fi

# DXVK header submodules (run 6 failed at 4/7 without them): the DXVK clones
# above are shallow WITHOUT --recursive, so their include/vulkan
# (KhronosGroup/Vulkan-Headers), include/spirv (KhronosGroup/SPIRV-Headers)
# and include/native/directx (mingw-directx-headers) submodule dirs are
# EMPTY. The build then falls back to the NDK's old Vulkan headers, which
# lack VK_NV_raw_access_chains (needed by the 2.6.9 code:
# VkPhysicalDeviceRawAccessChainsFeaturesNV — in Vulkan-Headers since 1.3.280,
# Mar 2024), and <spirv/unified1/spirv.hpp> is missing entirely. Populate
# them at the pinned versions (libdisplay-info is NOT needed: the prepare
# scripts stub wsi_edid.cpp). dxvk-native has no submodules and needs none of
# this (its 1.9.2 code takes Vulkan from the NDK and its spirv_include.h does
# not use spirv.hpp). No DXVK 2.4.1 on this branch.
for d in dxvk-gplall; do
  if [ -d "$d/.git" ]; then
    git -C "$d" submodule update --init --depth 1 include/vulkan include/spirv include/native/directx
    echo "$d headers ready"
  fi
done
# Fail fast if the pinned headers still lack what the gplasync patch needs
# (a stale pin would otherwise fail cryptically at 4/7, 10 minutes later).
for d in dxvk-gplall; do
  grep -q "VkPhysicalDeviceRawAccessChainsFeaturesNV" "$d/include/vulkan/include/vulkan/vulkan_core.h" || { echo "error: $d Vulkan-Headers lack VK_NV_raw_access_chains"; exit 1; }
  [ -f "$d/include/spirv/include/spirv/unified1/spirv.hpp" ] || { echo "error: $d SPIRV-Headers missing spirv.hpp"; exit 1; }
done

[ -d SDL3-3.2.12 ] || {
  get https://github.com/libsdl-org/SDL/releases/download/release-3.2.12/SDL3-3.2.12.tar.gz dl/SDL3-3.2.12.tar.gz
  tar xzf dl/SDL3-3.2.12.tar.gz
}

# libadrenotools has no tag: pin the exact commit CI builds today (HEAD on
# 2026-12-10, verified with git ls-remote). Full clone (not --depth 1) so the
# pinned commit can be checked out, then submodules at the commit recorded
# by that checkout (lib/linkernsbypass). A future upstream push must no
# silently change what the next clean build compiles.
ADRENOTOOLS_SHA=8fae8ce254dfc1344527e05301e43f37dea2df80
if [ ! -f libadrenotools/CMakeLists.txt ]; then
  echo "fetch libadrenotools $ADRENOTOOLS_SHA"
  git clone -q https://github.com/bylaws/libadrenotools.git libadrenotools
  git -C libadrenotools checkout -q "$ADRENOTOOLS_SHA"
  git -C libadrenotools submodule update --init --recursive --depth 1
fi

# Bundled Turnip drivers are advertised options, so fetching them is
# FATAL on failure (the CI APK gate also refuses an APK missing either
# .so): a silent missing driver would read as "the option does
# nothing". Both packages are pinned exactly -- direct release-tag URL
# (never resolved through the GitHub API, so a moved/renamed/replaced
# asset cannot slip in), expected zip sha256 AND extracted-library
# sha256 compared fatally, and meta.json name / driverVersion /
# packageVersion / vendor / libraryName must match the pinned values
# exactly. A Turnip package must also never smuggle a proprietary
# Qualcomm library: any entry whose name contains "adreno", "qcom" or
# "qualcomm" (e.g. vulkan.adreno.so, libvulkan_qcom.so) is refused
# outright, as is any extra file beyond meta.json + the one pinned
# library. Hashes verified against the real assets 2026-12-18.
# Note the v27 meta.json really says packageVersion "R2" (asset name
# and meta name say R3) and the v26 library really is
# vulkan.ad07xx.so -- both pinned as-is, do not "fix" them.
TURNIP26_URL="https://github.com/K11MCH1/AdrenoToolsDrivers/releases/download/v26.0.0-rc08/Turnip_v26.0.0_R8_Gmem.zip"
TURNIP26_ZIP_SHA256=b60bffe2844a271cd293011de307fe06d28549bd5b93d03749b7c9f39af4114b
TURNIP26_LIB_SHA256=3806560e0eb7f78f40265d6d0eb2ec26c6db62bfc7d22e43003ced250bd2f5ba
TURNIP27_URL="https://github.com/StevenMXZ/Adreno-Tools-Drivers/releases/download/v40/Turnip_v27.0.0-R3.zip"
TURNIP27_ZIP_SHA256=3a3da776b614550fe8822363bfe7bacca8bc22a5e743d221c196333a54a07add
TURNIP27_LIB_SHA256=4d09d8615018c431896d192fff3fdd770356626e4e2273451df8829e6f637864
fetch_turnip() {
  # $1 = zip URL, $2 = output .so path, $3 = label,
  # $4 = expected zip sha256, $5 = expected library sha256,
  # $6 = expected meta.json name, $7 = expected meta.json
  # driverVersion, $8 = expected meta.json packageVersion,
  # $9 = expected meta.json libraryName
  TMPZIP=$(mktemp /tmp/turnip.XXXXXX.zip)
  echo "fetch $3"
  curl -fsSL -o "$TMPZIP" "$1" || { echo "error: could not fetch $3 from $1" >&2; rm -f "$TMPZIP"; exit 1; }
  python3 - "$TMPZIP" "$2" "$3" "$4" "$5" "$6" "$7" "$8" "$9" <<'PYEOF' || { rm -f "$TMPZIP"; exit 1; }
import hashlib, io, json, os, sys, zipfile
(zpath, out, label, zip_sha, lib_sha,
 meta_name, meta_driver, meta_package, meta_lib) = sys.argv[1:10]
raw = open(zpath, "rb").read()
got_zip_sha = hashlib.sha256(raw).hexdigest()
if got_zip_sha != zip_sha:
    sys.exit(f"error: {label} zip sha256 mismatch: expected {zip_sha}, "
             f"got {got_zip_sha}; refusing unpinned package")
z = zipfile.ZipFile(io.BytesIO(raw))
names = [n for n in z.namelist() if not n.endswith("/")]
for n in names:
    base = n.rsplit("/", 1)[-1].lower()
    if "adreno" in base or "qcom" in base or "qualcomm" in base:
        sys.exit(f"error: {label} package contains proprietary-looking "
                 f"Qualcomm library {n!r}; Turnip packages must never "
                 f"bundle one, refusing")
meta = [n for n in names if n.rsplit("/", 1)[-1] == "meta.json"]
sos = [n for n in names if n.rsplit("/", 1)[-1].endswith(".so")]
if len(meta) != 1 or len(sos) != 1 or len(names) != 2:
    sys.exit(f"error: {label} package must contain exactly meta.json + "
             f"one library, got {names}")
mj = json.loads(z.read(meta[0]))
expected = {"schemaVersion": 1, "name": meta_name,
            "driverVersion": meta_driver, "packageVersion": meta_package,
            "vendor": "Mesa", "libraryName": meta_lib}
for key, want in expected.items():
    if mj.get(key) != want:
        sys.exit(f"error: {label} meta.json {key}={mj.get(key)!r}, "
                 f"expected {want!r}; refusing")
lib = sos[0].rsplit("/", 1)[-1]
if lib != meta_lib:
    sys.exit(f"error: {label} library in package is {lib!r}, "
             f"expected {meta_lib!r}; refusing")
data = z.read(sos[0])
if len(data) < 20 or data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1 \
        or (data[18] | (data[19] << 8)) != 183:
    sys.exit(f"error: {label} {lib} is not an ARM64 ELF")
got_lib_sha = hashlib.sha256(data).hexdigest()
if got_lib_sha != lib_sha:
    sys.exit(f"error: {label} {lib} sha256 mismatch: expected "
             f"{lib_sha}, got {got_lib_sha}; refusing unpinned library")
# Every check passed; only now publish the output (atomically, so a
# failed fetch never leaves a partial/unverified .so behind).
tmp_out = f"{out}.tmp{os.getpid()}"
with open(tmp_out, "wb") as f:
    f.write(data)
os.replace(tmp_out, out)
print(f"{label}: verified meta name={meta_name!r} "
      f"driverVersion={meta_driver!r} packageVersion={meta_package!r} "
      f"lib={lib} bytes={len(data)} zip_sha256={got_zip_sha} "
      f"lib_sha256={got_lib_sha}")
PYEOF
  rm -f "$TMPZIP"
}
check_turnip_existing() {
  # $1 = existing .so path, $2 = label, $3 = expected library sha256.
  # A stale or tampered copy from an earlier fetch must not bypass the
  # pin just because the file already exists.
  python3 - "$1" "$2" "$3" <<'PYEOF' || exit 1
import hashlib, sys
path, label, lib_sha = sys.argv[1:4]
got = hashlib.sha256(open(path, "rb").read()).hexdigest()
if got != lib_sha:
    sys.exit(f"error: existing {label} at {path} sha256 mismatch: "
             f"expected {lib_sha}, got {got}; delete it and re-fetch")
print(f"{label}: existing library verified sha256={got}")
PYEOF
}

mkdir -p turnip
if [ -f turnip/libvulkan_turnip.so ]; then
  check_turnip_existing turnip/libvulkan_turnip.so \
    "Mesa Turnip v26.0.0-R8 GMEM (K11MCH1)" "$TURNIP26_LIB_SHA256"
else
  fetch_turnip "$TURNIP26_URL" turnip/libvulkan_turnip.so \
    "Mesa Turnip v26.0.0-R8 GMEM (K11MCH1)" \
    "$TURNIP26_ZIP_SHA256" "$TURNIP26_LIB_SHA256" \
    "Mesa Turnip driver v26.0.0 - R8 GMEM" "Vulkan 1.4.335" "1" \
    "vulkan.ad07xx.so"
fi

# Turnip v27.0.0-R3 is StevenMXZ release v40 (2026-11-23, Vulkan
# 1.4.368, one driver for Adreno 6xx/7xx/8xx), pinned by direct
# tag URL + hashes above; no GitHub API asset resolution.
mkdir -p turnip27
if [ -f turnip27/libvulkan_turnip27.so ]; then
  check_turnip_existing turnip27/libvulkan_turnip27.so \
    "Mesa Turnip v27.0.0-R3 (StevenMXZ v40)" "$TURNIP27_LIB_SHA256"
else
  fetch_turnip "$TURNIP27_URL" turnip27/libvulkan_turnip27.so \
    "Mesa Turnip v27.0.0-R3 (StevenMXZ v40)" \
    "$TURNIP27_ZIP_SHA256" "$TURNIP27_LIB_SHA256" \
    "Turnip v27.0.0-R3" "Vulkan 1.4.368" "R2" \
    "libvulkan_freedreno.so"
fi

# stb has no tag: pin the exact commit CI builds today (HEAD on 2026-12-10,
# verified with git ls-remote; tarball download + extraction verified
# 2026-12-10: the archive contains stb_vorbis.c at its top level). Same
# get()+tar pattern already used for SDL3 above; no git checkout needed
# because stb has no submodules.
STB_SHA=6b5799bae8a1fe3792691ef4b72ae26434c3e799
if [ ! -f stb/stb_vorbis.c ]; then
  echo "fetch stb $STB_SHA (stb_vorbis.c)"
  get "https://codeload.github.com/nothings/stb/tar.gz/$STB_SHA" "dl/stb-$STB_SHA.tar.gz"
  mkdir -p stb
  tar xzf "dl/stb-$STB_SHA.tar.gz" --strip-components=1 -C stb
fi

echo "third_party ready"
