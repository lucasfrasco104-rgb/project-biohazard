#!/bin/sh
# Fetch the pinned third-party sources used by the build into third_party/ (never committed):
#   - dxvk-native (zlib, Direct3D 11 -> Vulkan) at tag native-1.9.2b
#   - dxvk-gplasync: doitsujin/dxvk v2.4.1 + Ph42oN gplasync patches (GitLab tag v2.4.1-1)
#   - SDL 3.2.12 (zlib, Android window/input/gamepad/audio)
#   - libadrenotools (BSD-2-Clause, custom Vulkan driver loader)
#   - Mesa Turnip v26.0.0-R8 GMEM (MIT, Adreno 6xx/7xx Vulkan driver)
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

if [ ! -d dxvk-gplasync/.git ]; then
  # Ph42oN/dxvk-gplasync (GitLab) is a PATCHES-ONLY repo (no src/): the real
  # 2.4.1 source is doitsujin/dxvk v2.4.1, patched with Ph42oN's gplasync
  # patches (see Ph42oN's build-gplasync.sh). Cloning Ph42oN alone as the
  # source broke the build ("Missing dxvk-gplasync source").
  git clone -q --depth 1 --branch v2.4.1 https://github.com/doitsujin/dxvk.git dxvk-gplasync
  git clone -q --depth 1 --branch v2.4.1-1 https://gitlab.com/Ph42oN/dxvk-gplasync.git dxvk-gplasync-patches
  (cd dxvk-gplasync && git apply ../dxvk-gplasync-patches/patches/dxvk-gplasync-2.4-1.patch && git apply ../dxvk-gplasync-patches/patches/global-dxvk.conf.patch)
  echo "dxvk-gplasync v2.4.1-1"
fi

# DXVK header submodules (run 6 failed at 4/7 without them): the DXVK clones
# above are shallow WITHOUT --recursive, so their include/vulkan
# (KhronosGroup/Vulkan-Headers), include/spirv (KhronosGroup/SPIRV-Headers)
# and include/native/directx (mingw-directx-headers) submodule dirs are
# EMPTY. The build then falls back to the NDK's old Vulkan headers, which
# lack VK_NV_raw_access_chains (needed by the gplasync patch:
# VkPhysicalDeviceRawAccessChainsFeaturesNV — in Vulkan-Headers since 1.3.280,
# Mar 2024), and <spirv/unified1/spirv.hpp> is missing entirely. Populate
# them at the pinned versions (libdisplay-info is NOT needed: the prepare
# scripts stub wsi_edid.cpp). dxvk-native has no submodules and needs none of
# this (its 1.9.2 code takes Vulkan from the NDK and its spirv_include.h does
# not use spirv.hpp).
for d in dxvk-gplasync dxvk-gplall; do
  if [ -d "$d/.git" ]; then
    git -C "$d" submodule update --init --depth 1 include/vulkan include/spirv include/native/directx
    echo "$d headers ready"
  fi
done
# Fail fast if the pinned headers still lack what the gplasync patch needs
# (a stale pin would otherwise fail cryptically at 4/7, 10 minutes later).
for d in dxvk-gplasync dxvk-gplall; do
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

if [ ! -f turnip/libvulkan_turnip.so ]; then
  echo "fetch Mesa Turnip v26.0.0-R8 GMEM"
  mkdir -p turnip
  TMPZIP=$(mktemp /tmp/turnip.XXXXXX.zip)
  if curl -fsSL -o "$TMPZIP" "https://github.com/K11MCH1/AdrenoToolsDrivers/releases/download/v26.0.0-rc08/Turnip_v26.0.0_R8_Gmem.zip"; then
    python3 -c 'import zipfile, sys; z=zipfile.ZipFile(sys.argv[1]); n=[x for x in z.namelist() if x.endswith(".so")][0]; open(sys.argv[2],"wb").write(z.read(n))' "$TMPZIP" turnip/libvulkan_turnip.so
  else
    echo "warning: could not fetch Turnip ZIP; building without bundled Turnip"
  fi
  rm -f "$TMPZIP"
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
