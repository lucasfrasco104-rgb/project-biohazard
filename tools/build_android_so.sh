#!/bin/sh
# Build libmain.so + libSDL3.so + libadrenotools hooks (+ bundled Mesa Turnip) for arm64-v8a.
# env: ANDROID_SDK (default /sdk), JOBS (default nproc+2, capped 16)
# Build-time fix (2026-12-27): the old fixed -j14 oversubscribes
# the 4-vCPU GitHub runner compiling 14 DXVK C++ backends at once
# (memory thrash on cache misses, no benefit on ccache hits).
# nproc+2 keeps the pipe full without thrashing; an explicit
# JOBS env always wins, exactly as before.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SDK=${ANDROID_SDK:-/sdk}
NDK=${ANDROID_NDK:-$SDK/ndk/27.3.13750724}
[ -d "$NDK" ] || NDK=$(ls -d "$SDK"/ndk/27.* 2>/dev/null | head -n1)
CMAKE=${CMAKE:-$SDK/cmake/3.31.6/bin/cmake}
[ -x "$CMAKE" ] || CMAKE=$(command -v cmake)
NINJA=${NINJA:-$SDK/cmake/3.31.6/bin/ninja}
[ -x "$NINJA" ] || NINJA=$(command -v ninja)
if [ -z "$JOBS" ]; then
  JOBS=$(nproc 2>/dev/null || echo 4)
  JOBS=$((JOBS + 2))
  [ "$JOBS" -gt 16 ] && JOBS=16
fi
echo "native build jobs: $JOBS"
BD=$ROOT/build/android-lazy
mkdir -p "$BD"
# Optional ccache (content-addressed object cache for the 14 native
# backends): used only when the binary exists (CI image installs it;
# a local image without it builds exactly as before). Cache dir lives
# in work/ccache (gitignored) so CI can persist it between runs.
# ccache keys on preprocessed source + flags + compiler, so in
# normal operation a restored cache does not serve an object
# built from different source/flags. That is ccache's hashing
# model, not an absolute proof (it trusts the compiler to be
# deterministic for identical preprocessed input).
CCACHE_ARGS=""
if command -v ccache >/dev/null 2>&1; then
  export CCACHE_DIR="${CCACHE_DIR:-$ROOT/work/ccache}"
  export CCACHE_BASEDIR="$ROOT"
  # CI miss fix (2027-01-01): ccache's default compiler_check is
  # "mtime". The CI Docker image is rebuilt from scratch every run
  # (the NDK is downloaded again), so clang's mtime changes every
  # run and EVERY object missed (runs 119/121/122: 2348 cacheable
  # calls, 0 hits). "content" hashes the compiler binary instead,
  # so an identical clang re-installed in a new image still hits.
  # Same model as before: identical preprocessed source + flags +
  # compiler content -> same object.
  export CCACHE_COMPILERCHECK=content
  mkdir -p "$CCACHE_DIR"
  # 2G was hit: 29 cleanups in run 122 (cache 1.76/2.00 GB) threw
  # away entries the next run needed. 3G fits one full backend set.
  ccache --max-size=3G >/dev/null 2>&1 || true
  ccache --zero-stats >/dev/null 2>&1 || true
  CCACHE_ARGS="-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache"
  echo "ccache enabled: $CCACHE_DIR (compiler_check=$CCACHE_COMPILERCHECK)"
fi
# shellcheck disable=SC2086
$CMAKE -S "$ROOT/android/native" -B "$BD" -G Ninja -DCMAKE_MAKE_PROGRAM="$NINJA" $CCACHE_ARGS \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 \
  -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release -DW64_LAZY_JIT=ON > "$BD.cmake.log" 2>&1 || { tail -40 "$BD.cmake.log"; exit 1; }
if [ $# -gt 0 ]; then "$NINJA" -C "$BD" -j"$JOBS" "$@"; exit $?; fi
"$NINJA" -C "$BD" -j"$JOBS" main hp_dxvk_192 hp_dxvk_269 hp_dxvk_1103 hp_dxvk_321 hp_dxvk_271 hp_dxvk_311 hp_dxvk_173 hp_dxvk_172 hp_dxvk_155 hp_dxvk_pan hp_dxvk_320 hp_dxvk_310 hp_dxvk_270 hp_dxvk_262
J="$ROOT/android/app/src/main/jniLibs/arm64-v8a"
mkdir -p "$J"
S="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip"
"$S" --strip-unneeded -o "$J/libmain.so" "$BD/libmain.so"
"$S" --strip-unneeded -o "$J/libSDL3.so" "$(find "$BD" -name libSDL3.so | head -1)"
# Backend copies are FATAL if missing: the loader falls back silently, so a
# missing .so must fail here instead of shipping an APK without the backend.
for b in libhp_dxvk_192.so libhp_dxvk_269.so libhp_dxvk_1103.so libhp_dxvk_321.so libhp_dxvk_271.so libhp_dxvk_311.so libhp_dxvk_173.so libhp_dxvk_172.so libhp_dxvk_155.so libhp_dxvk_pan.so libhp_dxvk_320.so libhp_dxvk_310.so libhp_dxvk_270.so libhp_dxvk_262.so; do
  BSRC=$(find "$BD" -name "$b" | head -n1)
  if [ -z "$BSRC" ]; then
    echo "ERROR: backend $b was not built (not found under $BD)" >&2
    exit 1
  fi
  "$S" --strip-unneeded -o "$J/$b" "$BSRC"
done
if [ -d "$BD/adrenotools" ]; then
  "$NINJA" -C "$BD" -j"$JOBS" main_hook file_redirect_hook gsl_alloc_hook hook_impl
  for h in libmain_hook.so libfile_redirect_hook.so libgsl_alloc_hook.so libhook_impl.so; do
    SRC=$(find "$BD/adrenotools" -name "$h" | head -n1)
    [ -n "$SRC" ] && "$S" --strip-unneeded -o "$J/$h" "$SRC"
  done
fi
# Bundled Turnip drivers (Adreno-only options; v26 R8 is also the
# Adreno Auto driver, v27 R3 and Gen8 V39 explicit only) and bundled
# explicit Mali options (PanVK JimVulkan r11, experimental ValkyrieVK
# malisx2; neither is ever the Auto default). Copy when fetched; the
# CI APK gate refuses an APK missing any, so a fetch failure can
# never ship silently. No Qualcomm proprietary driver is ever copied
# here (import-only slots, no redistribution licence).
for t in "turnip/libvulkan_turnip.so" "turnip27/libvulkan_turnip27.so" "turnipgen8/libvulkan_turnip_gen8.so" "panvk_jim/libvulkan_panvk_jim.so" "malisx2_valkyrie/libvulkan_malisx2_valkyrie.so"; do
  if [ -f "$ROOT/third_party/$t" ]; then
    cp "$ROOT/third_party/$t" "$J/$(basename "$t")"
  else
    echo "warning: bundled driver $t not fetched (run tools/fetch_deps.sh); CI gate will refuse this APK" >&2
  fi
done
# Cutscene conversion engine: built only when the pinned FFmpeg was
# cross-compiled (tools/build_ffmpeg_android.sh). If FFmpeg is
# present the library is FATAL-if-missing (a silent absence would
# ship a launcher button that can never convert); if FFmpeg was
# never fetched, warn and ship without it -- the launcher then
# reports the engine as missing, honestly.
if [ -f "$ROOT/third_party/ffmpeg-android/lib/libavcodec.a" ]; then
  "$NINJA" -C "$BD" -j"$JOBS" hp_cutscene
  CSRC=$(find "$BD" -name libhp_cutscene.so | head -n1)
  if [ -z "$CSRC" ]; then
    echo "ERROR: libhp_cutscene.so was not built although FFmpeg is present" >&2
    exit 1
  fi
  "$S" --strip-unneeded -o "$J/libhp_cutscene.so" "$CSRC"
else
  echo "warning: FFmpeg not cross-compiled; APK ships without cutscene conversion engine (launcher reports it missing)" >&2
  rm -f "$J/libhp_cutscene.so"
fi
# The FristOneRR Vulkan wrapper was removed in 0.4.4 (its .so never loaded
# inside this APK). Drop any stale copy a pre-0.4.4 local build left in
# jniLibs so it can never be packaged again.
rm -f "$J/libvulkan_wrapper.so"
if command -v ccache >/dev/null 2>&1; then ccache --show-stats || true; fi
ls -lh "$J"
