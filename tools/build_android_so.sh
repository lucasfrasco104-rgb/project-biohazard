#!/bin/sh
# Build libmain.so + libSDL3.so + libadrenotools hooks (+ bundled Mesa Turnip) for arm64-v8a.
# env: ANDROID_SDK (default /sdk), JOBS (default 14)
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SDK=${ANDROID_SDK:-/sdk}
NDK=${ANDROID_NDK:-$SDK/ndk/27.3.13750724}
[ -d "$NDK" ] || NDK=$(ls -d "$SDK"/ndk/27.* 2>/dev/null | head -n1)
CMAKE=${CMAKE:-$SDK/cmake/3.31.6/bin/cmake}
[ -x "$CMAKE" ] || CMAKE=$(command -v cmake)
NINJA=${NINJA:-$SDK/cmake/3.31.6/bin/ninja}
[ -x "$NINJA" ] || NINJA=$(command -v ninja)
BD=$ROOT/build/android-lazy
mkdir -p "$BD"
$CMAKE -S "$ROOT/android/native" -B "$BD" -G Ninja -DCMAKE_MAKE_PROGRAM="$NINJA" \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 \
  -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release -DW64_LAZY_JIT=ON > "$BD.cmake.log" 2>&1 || { tail -40 "$BD.cmake.log"; exit 1; }
if [ $# -gt 0 ]; then "$NINJA" -C "$BD" -j"${JOBS:-14}" "$@"; exit $?; fi
# DXVK 2.4.1 (hp_dxvk_241, patch 05) is a third switchable backend: build it and copy it like 192/269.
"$NINJA" -C "$BD" -j"${JOBS:-14}" main hp_dxvk_192 hp_dxvk_241 hp_dxvk_269
J="$ROOT/android/app/src/main/jniLibs/arm64-v8a"
mkdir -p "$J"
# Never ship a stale .so from a previous run: $J is fully generated (gitignored).
# If a backend is ever dropped or renamed, its old copy must not survive into the APK.
rm -f "$J"/libmain.so "$J"/libSDL3.so "$J"/libhp_dxvk_*.so \
  "$J"/libmain_hook.so "$J"/libfile_redirect_hook.so "$J"/libgsl_alloc_hook.so \
  "$J"/libhook_impl.so "$J"/libvulkan_turnip.so
S="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip"
# Fail fast if a .so the runtime loads is missing: a silent skip here once
# shipped an APK without libhp_dxvk_241.so, which the loader then hid behind
# a quiet fallback to 1.9.2 (patch 15 lesson). Every required .so must exist.
copy_so() { # $1 = built .so path, $2 = file name in $J
  [ -n "$1" ] && [ -f "$1" ] || { echo "ERROR: required native lib missing: $2 (not built under $BD)" >&2; exit 1; }
  "$S" --strip-unneeded -o "$J/$2" "$1"
}
copy_so "$BD/libmain.so" libmain.so
copy_so "$(find "$BD" -name libSDL3.so | head -n1)" libSDL3.so
for b in libhp_dxvk_192.so libhp_dxvk_241.so libhp_dxvk_269.so; do
  copy_so "$(find "$BD" -name "$b" | head -n1)" "$b"
done
if [ -d "$BD/adrenotools" ]; then
  "$NINJA" -C "$BD" -j"${JOBS:-14}" main_hook file_redirect_hook gsl_alloc_hook hook_impl
  for h in libmain_hook.so libfile_redirect_hook.so libgsl_alloc_hook.so libhook_impl.so; do
    copy_so "$(find "$BD/adrenotools" -name "$h" | head -n1)" "$h"
  done
fi
if [ -f "$ROOT/third_party/turnip/libvulkan_turnip.so" ]; then
  cp "$ROOT/third_party/turnip/libvulkan_turnip.so" "$J/libvulkan_turnip.so"
else
  echo "warning: bundled Turnip not found, APK ships without libvulkan_turnip.so (System driver fallback)"
fi
ls -lh "$J"
