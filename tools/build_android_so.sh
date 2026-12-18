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
"$NINJA" -C "$BD" -j"${JOBS:-14}" main hp_dxvk_192 hp_dxvk_269 hp_dxvk_1103 hp_dxvk_321
J="$ROOT/android/app/src/main/jniLibs/arm64-v8a"
mkdir -p "$J"
S="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip"
"$S" --strip-unneeded -o "$J/libmain.so" "$BD/libmain.so"
"$S" --strip-unneeded -o "$J/libSDL3.so" "$(find "$BD" -name libSDL3.so | head -1)"
# Backend copies are FATAL if missing: the loader falls back silently, so a
# missing .so must fail here instead of shipping an APK without the backend.
for b in libhp_dxvk_192.so libhp_dxvk_269.so libhp_dxvk_1103.so libhp_dxvk_321.so; do
  BSRC=$(find "$BD" -name "$b" | head -n1)
  if [ -z "$BSRC" ]; then
    echo "ERROR: backend $b was not built (not found under $BD)" >&2
    exit 1
  fi
  "$S" --strip-unneeded -o "$J/$b" "$BSRC"
done
if [ -d "$BD/adrenotools" ]; then
  "$NINJA" -C "$BD" -j"${JOBS:-14}" main_hook file_redirect_hook gsl_alloc_hook hook_impl
  for h in libmain_hook.so libfile_redirect_hook.so libgsl_alloc_hook.so libhook_impl.so; do
    SRC=$(find "$BD/adrenotools" -name "$h" | head -n1)
    [ -n "$SRC" ] && "$S" --strip-unneeded -o "$J/$h" "$SRC"
  done
fi
if [ -f "$ROOT/third_party/turnip/libvulkan_turnip.so" ]; then
  cp "$ROOT/third_party/turnip/libvulkan_turnip.so" "$J/libvulkan_turnip.so"
fi
# The FristOneRR Vulkan wrapper was removed in 0.4.4 (its .so never loaded
# inside this APK). Drop any stale copy a pre-0.4.4 local build left in
# jniLibs so it can never be packaged again.
rm -f "$J/libvulkan_wrapper.so"
ls -lh "$J"
