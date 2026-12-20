#!/bin/sh
# Cross-compile the pinned FFmpeg 7.1.1 (LGPL v2.1+) into minimal
# Android arm64 static libs for libhp_cutscene.so (cutscene
# conversion: ASF demux + VC-1/WMV3 + WMA decode only; H.264/AAC
# encode is Android MediaCodec, so no libx264 and no GPL parts).
#
# Prereqs (fail-loud, nothing is faked):
#   HP_CUTSCENE_FFMPEG=1 sh tools/fetch_deps.sh   # pinned source
#   Android NDK (ANDROID_NDK, or ANDROID_SDK/ndk/27.*)
# Output: third_party/ffmpeg-android/{include,lib} (never committed).
# Then tools/build_android_so.sh builds + packages libhp_cutscene.so.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC=$ROOT/third_party/ffmpeg-7.1.1
OUT=$ROOT/third_party/ffmpeg-android
SDK=${ANDROID_SDK:-/sdk}
NDK=${ANDROID_NDK:-$SDK/ndk/27.3.13750724}
[ -d "$NDK" ] || NDK=$(ls -d "$SDK"/ndk/27.* 2>/dev/null | head -n1)

if [ ! -f "$SRC/configure" ]; then
  echo "error: $SRC missing; run: HP_CUTSCENE_FFMPEG=1 sh tools/fetch_deps.sh" >&2
  exit 1
fi
if [ ! -d "$NDK" ]; then
  echo "error: Android NDK not found (set ANDROID_NDK or ANDROID_SDK)" >&2
  exit 1
fi
TOOLCHAIN=$NDK/toolchains/llvm/prebuilt/linux-x86_64
CC=$TOOLCHAIN/bin/aarch64-linux-android29-clang
[ -x "$CC" ] || { echo "error: $CC not found" >&2; exit 1; }

# Stamp-validated reuse: skip the FFmpeg cross-compile only when the
# installed libs were built by THIS script (hash covers every configure
# flag below) with THIS clang, from the pinned source dir. Any flag or
# toolchain change changes the stamp and forces a rebuild, so a cached
# third_party/ffmpeg-android can never serve stale libs. FORCE=1 also
# forces a rebuild.
FF_STAMP=$OUT/.hp-stamp
FF_WANT=$( { sha256sum "$0"; echo "$SRC"; "$CC" --version | head -n 1; } | sha256sum | cut -d' ' -f1 )
if [ -z "${FORCE:-}" ] && [ -f "$FF_STAMP" ] && [ "$(cat "$FF_STAMP")" = "$FF_WANT" ]; then
  ok=1
  for lib in libavformat.a libavcodec.a libswresample.a libswscale.a libavutil.a; do
    [ -f "$OUT/lib/$lib" ] || ok=0
  done
  if [ "$ok" = 1 ]; then
    echo "ffmpeg-android up to date (stamp match), skipping cross-compile"
    ls -lh "$OUT/lib"
    exit 0
  fi
fi

# Delete the old stamp BEFORE recompiling: a failed rebuild must
# not leave a valid stamp sitting on stale/mixed libs.
rm -f "$FF_STAMP"
BD=$ROOT/build/ffmpeg-android
mkdir -p "$BD"
cd "$BD"
# -fvisibility=hidden is required, not cosmetic: FFmpeg aarch64
# NEON asm (tx_float_neon.S) addresses the C tables ff_tx_tab_*
# with adrp/add, which lld rejects in a shared lib while those
# symbols are preemptible (CI 50551291697, 1.0.17/code 89).
# Hidden visibility binds them locally; the static libs still
# link into libhp_cutscene.so and export nothing extra.
# Minimal LGPL component set, proven to configure on the host with
# the same flags (2026-12-19, "License: LGPL version 2.1 or later").
# --disable-everything then re-enable exactly: asf demuxer,
# vc1/wmv3/wmav1/wmav2/wmapro/wmalossless decoders, vc1 parser,
# file protocol. No programs, no network, no avfilter/avdevice.
"$SRC/configure" \
  --prefix="$OUT" \
  --target-os=android \
  --arch=aarch64 \
  --cpu=armv8-a \
  --enable-cross-compile \
  --cc="$CC" \
  --cxx="$TOOLCHAIN/bin/aarch64-linux-android29-clang++" \
  --ar="$TOOLCHAIN/bin/llvm-ar" \
  --ranlib="$TOOLCHAIN/bin/llvm-ranlib" \
  --strip="$TOOLCHAIN/bin/llvm-strip" \
  --sysroot="$TOOLCHAIN/sysroot" \
  --extra-cflags="-O2 -fPIC -fvisibility=hidden -march=armv8-a" \
  --disable-everything \
  --disable-gpl \
  --disable-nonfree \
  --disable-programs \
  --disable-doc \
  --disable-avdevice \
  --disable-avfilter \
  --disable-postproc \
  --disable-network \
  --disable-autodetect \
  --enable-static \
  --disable-shared \
  --enable-pic \
  --enable-demuxer=asf \
  --enable-decoder=vc1,wmv3,wmav1,wmav2,wmapro,wmalossless \
  --enable-parser=vc1 \
  --enable-protocol=file \
  --enable-swscale \
  --enable-swresample \
  > configure.log 2>&1 || { tail -40 configure.log; exit 1; }
grep -q "License: LGPL" configure.log || {
  echo "error: FFmpeg configure did not report an LGPL license; refusing" >&2
  tail -20 configure.log
  exit 1
}
make -j"${JOBS:-4}" > make.log 2>&1 || { tail -40 make.log; exit 1; }
make install >> make.log 2>&1 || { tail -40 make.log; exit 1; }
for lib in libavformat.a libavcodec.a libswresample.a libswscale.a libavutil.a; do
  [ -f "$OUT/lib/$lib" ] || { echo "error: $OUT/lib/$lib missing after install" >&2; exit 1; }
done
mkdir -p "$OUT"
printf '%s\n' "$FF_WANT" > "$FF_STAMP"
echo "ffmpeg-android ready: $OUT (LGPL minimal, ASF/VC-1/WMA decode)"
ls -lh "$OUT/lib"
