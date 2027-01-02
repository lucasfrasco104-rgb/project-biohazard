#!/bin/sh
# One-shot Dual-Mode Android APK build for RE Engine (2019) (arm64-v8a):
#   tools/build.sh --lazy                                  -> out/project-biohazard-v<ver>-b<code>-<hash>.apk
#   tools/build.sh --aot <game dir | ZIP | re7.exe> [opts] -> out/ProjectBiohazard-Android-AOT-<ver>.apk
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

# Cache-restored checkouts (third_party/) are owned by the
# runner user while this build runs as root in Docker: mark
# every directory safe for git BEFORE phase 1 (fetch_deps.sh
# does the same), or the first submodule update on a restored
# checkout dies with "detected dubious ownership". The phase-3
# repeats below stay as harmless no-ops. Idempotent.
if ! git config --global --get-all safe.directory 2>/dev/null | grep -qxF '*'; then
  git config --global --add safe.directory '*' 2>/dev/null || true
fi

MODE="lazy"
GAME=""
EXTRA_AOT_ARGS=""
while [ $# -gt 0 ]; do
  case "$1" in
    --lazy)
      MODE="lazy"; shift ;;
    --aot)
      MODE="aot"; GAME=${2:?--aot requires a path to your RE2 folder, ZIP, or re7.exe}; shift 2 ;;
    --caps|--tso|--limit|--jobs|--pause|--flags|--tso-rmw|--gpr32)
      EXTRA_AOT_ARGS="$EXTRA_AOT_ARGS $1 ${2:?$1 requires a value}"; shift 2 ;;
    *)
      if [ -z "$GAME" ]; then
        MODE="aot"; GAME="$1"; shift
      else
        echo "unknown argument: $1" >&2; exit 2
      fi ;;
  esac
done

# Signing-key policy (fixed release key; see AUTO_UPDATE_REPORT.md):
# an APK signed with a throwaway key can never update over the
# previous install, so a missing keystore is fatal here, BEFORE
# the long compile -- never silently generate an ephemeral key.
# CI must provide RE2_KEYSTORE (+ password/alias env) from secrets.
# A local build may opt into the old ephemeral key explicitly with
# RE2_ALLOW_EPHEMERAL_KEYSTORE=1 (test APKs only; they will not
# install over a fixed-key install).
# Via the root ./build.sh (Docker), RE2_KEYSTORE is a path
# INSIDE the container, where only the repo is mounted at /w:
# keep the local keystore inside the repo (gitignored, e.g.
# work/release.keystore) and pass RE2_KEYSTORE=/w/work/release.keystore.
# A host path outside the repo is invisible inside /w.
if [ -z "${RE2_KEYSTORE:-}" ]; then
  if [ "${CI:-}" = "true" ] || [ "${GITHUB_ACTIONS:-}" = "true" ]; then
    echo "ERROR: CI build without RE2_KEYSTORE; refusing to sign with an ephemeral key." >&2
    echo "Set the RE7_KEYSTORE_BASE64 / RE7_KEYSTORE_PASSWORD / RE7_KEY_ALIAS / RE7_KEY_PASSWORD secrets (see AUTO_UPDATE_REPORT.md)." >&2
    exit 1
  fi
  if [ "${RE2_ALLOW_EPHEMERAL_KEYSTORE:-}" != "1" ]; then
    echo "ERROR: RE2_KEYSTORE is not set; refusing to sign with an ephemeral key." >&2
    echo "Point RE2_KEYSTORE (+ RE2_KEYSTORE_PASSWORD / RE2_KEY_ALIAS / RE2_KEY_PASSWORD) at the fixed release keystore," >&2
    echo "or set RE2_ALLOW_EPHEMERAL_KEYSTORE=1 for a throwaway local test APK (it will not install over a fixed-key install)." >&2
    exit 1
  fi
  echo "WARNING: RE2_ALLOW_EPHEMERAL_KEYSTORE=1 -- signing with a throwaway local key; this APK will not install over a fixed-key install."
else
  [ -f "$RE2_KEYSTORE" ] || { echo "ERROR: RE2_KEYSTORE file not found: $RE2_KEYSTORE (via ./build.sh Docker the repo is /w: keep the keystore inside the repo and pass e.g. RE2_KEYSTORE=/w/work/release.keystore)" >&2; exit 1; }
  [ -n "${RE2_KEYSTORE_PASSWORD:-}" ] || { echo "ERROR: RE2_KEYSTORE_PASSWORD is empty" >&2; exit 1; }
  [ -n "${RE2_KEY_ALIAS:-}" ] || { echo "ERROR: RE2_KEY_ALIAS is empty" >&2; exit 1; }
  [ -n "${RE2_KEY_PASSWORD:-}" ] || { echo "ERROR: RE2_KEY_PASSWORD is empty" >&2; exit 1; }
fi

SDK=${ANDROID_SDK:-/sdk}
NDK=${ANDROID_NDK:-$SDK/ndk/27.3.13750724}
[ -d "$NDK" ] || NDK=$(ls -d "$SDK"/ndk/27.* 2>/dev/null | head -n1)
[ -d "$NDK" ] || { echo "ANDROID_SDK ($SDK) has no NDK 27.x"; exit 1; }
export ANDROID_NDK="$NDK"
BT="$SDK/build-tools/35.0.0"
NM="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-nm"
READELF="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf"
JOBS=${JOBS:-$(nproc)}

AOT_ASSETS="$ROOT/android/app/src/main/assets/aot"
STAGE="$ROOT/work/aot-stage"
cleanup() { rm -rf "$AOT_ASSETS" "$STAGE"; }
trap cleanup EXIT
rm -rf "$AOT_ASSETS" "$STAGE"

echo "== 1/7 third-party sources"
# Cutscene conversion engine (minimal LGPL FFmpeg) ships by default;
# HP_CUTSCENE_FFMPEG=0 opts out (button then warns, converts nothing).
export HP_CUTSCENE_FFMPEG=${HP_CUTSCENE_FFMPEG:-1}
sh tools/fetch_deps.sh
if [ "$HP_CUTSCENE_FFMPEG" = "1" ]; then
  sh tools/build_ffmpeg_android.sh
fi

echo "== 2/7 build clean-room Cranelift ARM64 JIT (libre2jit.a)"
export CARGO_HOME="${CARGO_HOME:-$ROOT/work/cargo}"
# Gradle user home INSIDE the repo (work/gradle, gitignored) so CI can
# cache it between runs: wrapper dist + Maven/Google dependencies are
# downloaded once, not on every build (a Maven Central HTTP 429 killed
# run 50577285210 after ~30 min of compiling). Local builds keep the
# same benefit; delete work/gradle to force a clean re-download.
export GRADLE_USER_HOME="${GRADLE_USER_HOME:-$ROOT/work/gradle}"
export CC_aarch64_linux_android="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
export AR_aarch64_linux_android="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-ar"
export CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER="$CC_aarch64_linux_android"
# libre2jit.a reuse is stamp-validated, not existence-only: the stamp
# hashes the JIT sources + Cargo manifests + rustc/clang versions, so a
# restored/cached .a built from different sources or toolchain is never
# silently linked. (Existence-only reuse could serve a stale JIT after
# a source edit that did not delete jit/target.)
JIT_A=jit/target/aarch64-linux-android/release/libre2jit.a
JIT_STAMP=$JIT_A.stamp
JIT_WANT=$( { find jit/src -type f | sort | xargs sha256sum; sha256sum jit/Cargo.toml jit/Cargo.lock; rustc --version; "$CC_aarch64_linux_android" --version | head -n 1; } | sha256sum | cut -d' ' -f1 )
if [ ! -f "$JIT_A" ] || [ ! -f "$JIT_STAMP" ] || [ "$(cat "$JIT_STAMP")" != "$JIT_WANT" ] || [ -n "$FORCE" ]; then
  # Delete the old stamp BEFORE recompiling: a failed rebuild
  # must not leave a valid stamp sitting on a stale/mixed .a.
  rm -f "$JIT_STAMP"
  (cd jit && cargo build --release --target aarch64-linux-android --lib)
  mkdir -p "$(dirname "$JIT_A")"
  printf '%s\n' "$JIT_WANT" > "$JIT_STAMP"
else
  echo "libre2jit.a up to date (stamp match), skipping cargo build"
fi

if [ "$MODE" = "aot" ]; then
  echo "== 2b/7 precompile re7.exe -> aarch64-linux-android AOT bundle ($JOBS threads)"
  mkdir -p "$AOT_ASSETS" "$STAGE"
  EXE_PATH=$(python3 - "$GAME" "$STAGE" <<'PYEOF'
import os, shutil, sys, zipfile
src, stage = sys.argv[1], sys.argv[2]
if os.path.isdir(src):
    for root, _, files in os.walk(src):
        if os.path.relpath(root, src).count(os.sep) > 2:
            continue
        for f in files:
            if f.lower() == "re7.exe":
                print(os.path.join(root, f))
                sys.exit(0)
    sys.exit(f"re7.exe not found in {src}")
elif os.path.isfile(src) and zipfile.is_zipfile(src):
    with zipfile.ZipFile(src) as z:
        for m in z.infolist():
            if os.path.basename(m.filename.replace("\\", "/")).lower() == "re7.exe":
                out = os.path.join(stage, "re7.exe")
                with z.open(m) as i, open(out, "wb") as o:
                    shutil.copyfileobj(i, o)
                print(out)
                sys.exit(0)
    sys.exit(f"re7.exe not found inside ZIP {src}")
elif os.path.isfile(src):
    print(src)
else:
    sys.exit(f"{src}: expected a game folder, ZIP archive, or re7.exe")
PYEOF
  )
  (cd jit && cargo build --release --bin aot_compile)
  # shellcheck disable=SC2086
  ./jit/target/release/aot_compile "$EXE_PATH" "$AOT_ASSETS" --jobs "$JOBS" $EXTRA_AOT_ARGS
  ls -lh "$AOT_ASSETS"
fi

echo "== 3/7 prepare DXVK Native 1.9.2, DXVK 2.6.9 (GPLALL), DXVK 1.10.3-async, DXVK 3.2.1, DXVK 2.7.1, DXVK 3.1.1, DXVK 1.7.3, DXVK 1.7.2, DXVK 1.5.5 & panDXVK 1.10 Mali + compile built-in Vulkan shaders"
SRC=build/dxvk-src
if [ ! -f "$SRC/PREPARE_SHA256" ] || [ "$(cat "$SRC/PREPARE_SHA256")" != "$(sha256sum gfx/dxvk/prepare.py | cut -d' ' -f1)" ]; then
  git config --global --add safe.directory '*' 2>/dev/null || true
  python3 gfx/dxvk/prepare.py third_party/dxvk-native "$SRC"
  python3 gfx/dxvk/shaders.py "$SRC"
fi
SRC269=build/dxvk-269
if [ ! -f "$SRC269/PREPARE_269_SHA256" ] || [ "$(cat "$SRC269/PREPARE_269_SHA256")" != "$(sha256sum gfx/dxvk/prepare_269.py | cut -d' ' -f1)" ]; then
  git config --global --add safe.directory '*' 2>/dev/null || true
  python3 gfx/dxvk/prepare_269.py third_party/dxvk-gplall "$SRC269"
fi
SRC1103=build/dxvk-1103
if [ ! -f "$SRC1103/PREPARE_1103_SHA256" ] || [ "$(cat "$SRC1103/PREPARE_1103_SHA256")" != "$(sha256sum gfx/dxvk/prepare_1103.py | cut -d' ' -f1)" ]; then
  git config --global --add safe.directory '*' 2>/dev/null || true
  python3 gfx/dxvk/prepare_1103.py third_party/dxvk-1103 "$SRC1103" third_party/dxvk-native
  python3 gfx/dxvk/shaders.py "$SRC1103"
fi

SRC321=build/dxvk-321
if [ ! -f "$SRC321/PREPARE_321_SHA256" ] || [ "$(cat "$SRC321/PREPARE_321_SHA256")" != "$(sha256sum gfx/dxvk/prepare_321.py | cut -d' ' -f1)" ]; then
  git config --global --add safe.directory '*' 2>/dev/null || true
  python3 gfx/dxvk/prepare_321.py third_party/dxvk-321 "$SRC321"
fi
SRC271=build/dxvk-271
if [ ! -f "$SRC271/PREPARE_271_SHA256" ] || [ "$(cat "$SRC271/PREPARE_271_SHA256")" != "$(sha256sum gfx/dxvk/prepare_271.py | cut -d' ' -f1)" ]; then
  git config --global --add safe.directory '*' 2>/dev/null || true
  python3 gfx/dxvk/prepare_271.py third_party/dxvk-271 "$SRC271"
fi
SRC311=build/dxvk-311
if [ ! -f "$SRC311/PREPARE_311_SHA256" ] || [ "$(cat "$SRC311/PREPARE_311_SHA256")" != "$(sha256sum gfx/dxvk/prepare_311.py | cut -d' ' -f1)" ]; then
  git config --global --add safe.directory '*' 2>/dev/null || true
  python3 gfx/dxvk/prepare_311.py third_party/dxvk-311 "$SRC311"
fi
SRC320=build/dxvk-320
if [ ! -f "$SRC320/PREPARE_320_SHA256" ] || [ "$(cat "$SRC320/PREPARE_320_SHA256")" != "$(sha256sum gfx/dxvk/prepare_320.py | cut -d' ' -f1)" ]; then
  git config --global --add safe.directory '*' 2>/dev/null || true
  python3 gfx/dxvk/prepare_320.py third_party/dxvk-320 "$SRC320"
fi
SRC310=build/dxvk-310
if [ ! -f "$SRC310/PREPARE_310_SHA256" ] || [ "$(cat "$SRC310/PREPARE_310_SHA256")" != "$(sha256sum gfx/dxvk/prepare_310.py | cut -d' ' -f1)" ]; then
  git config --global --add safe.directory '*' 2>/dev/null || true
  python3 gfx/dxvk/prepare_310.py third_party/dxvk-310 "$SRC310"
fi
SRC270=build/dxvk-270
if [ ! -f "$SRC270/PREPARE_270_SHA256" ] || [ "$(cat "$SRC270/PREPARE_270_SHA256")" != "$(sha256sum gfx/dxvk/prepare_270.py | cut -d' ' -f1)" ]; then
  git config --global --add safe.directory '*' 2>/dev/null || true
  python3 gfx/dxvk/prepare_270.py third_party/dxvk-270 "$SRC270"
fi
SRC262=build/dxvk-262
if [ ! -f "$SRC262/PREPARE_262_SHA256" ] || [ "$(cat "$SRC262/PREPARE_262_SHA256")" != "$(sha256sum gfx/dxvk/prepare_262.py | cut -d' ' -f1)" ]; then
  git config --global --add safe.directory '*' 2>/dev/null || true
  python3 gfx/dxvk/prepare_262.py third_party/dxvk-262 "$SRC262"
fi
SRC173=build/dxvk-173
if [ ! -f "$SRC173/PREPARE_173_SHA256" ] || [ "$(cat "$SRC173/PREPARE_173_SHA256")" != "$(sha256sum gfx/dxvk/prepare_173.py | cut -d' ' -f1)" ]; then
  git config --global --add safe.directory '*' 2>/dev/null || true
  python3 gfx/dxvk/prepare_173.py third_party/dxvk-173 "$SRC173" third_party/dxvk-native
  python3 gfx/dxvk/shaders.py "$SRC173"
fi
SRC172=build/dxvk-172
if [ ! -f "$SRC172/PREPARE_172_SHA256" ] || [ "$(cat "$SRC172/PREPARE_172_SHA256")" != "$(sha256sum gfx/dxvk/prepare_172.py | cut -d' ' -f1)" ]; then
  git config --global --add safe.directory '*' 2>/dev/null || true
  python3 gfx/dxvk/prepare_172.py third_party/dxvk-172 "$SRC172" third_party/dxvk-native
  python3 gfx/dxvk/shaders.py "$SRC172"
fi
SRC155=build/dxvk-155
if [ ! -f "$SRC155/PREPARE_155_SHA256" ] || [ "$(cat "$SRC155/PREPARE_155_SHA256")" != "$(sha256sum gfx/dxvk/prepare_155.py | cut -d' ' -f1)" ]; then
  git config --global --add safe.directory '*' 2>/dev/null || true
  python3 gfx/dxvk/prepare_155.py third_party/dxvk-155 "$SRC155" third_party/dxvk-native
  python3 gfx/dxvk/shaders.py "$SRC155"
fi
SRCPAN=build/dxvk-pan
if [ ! -f "$SRCPAN/PREPARE_PAN_SHA256" ] || [ "$(cat "$SRCPAN/PREPARE_PAN_SHA256")" != "$(sha256sum gfx/dxvk/prepare_pan.py | cut -d' ' -f1)" ]; then
  git config --global --add safe.directory '*' 2>/dev/null || true
  python3 gfx/dxvk/prepare_pan.py third_party/dxvk-pan "$SRCPAN" third_party/dxvk-native
  python3 gfx/dxvk/shaders.py "$SRCPAN"
fi

echo "== 4/7 compile native Android libraries (arm64-v8a, 16-KiB aligned)"
W64_LAZY_JIT=1 sh tools/build_android_so.sh

echo "== 5/7 verify clean-room ELF invariants (0 lifted symbols, 16-KiB PT_LOAD)"
LIFTED=$("$NM" -D android/app/src/main/jniLibs/arm64-v8a/libmain.so 2>/dev/null | grep -cE " sub_14[0-9a-f]{6}" || true)
[ "$LIFTED" = "0" ] || { echo "ERROR: lifted symbols found in libmain.so ($LIFTED)"; exit 1; }
"$READELF" -lW android/app/src/main/jniLibs/arm64-v8a/libmain.so | grep LOAD
echo "Clean-room ELF check PASS (0 lifted symbols)"

echo "== 6/7 generate procedural launcher icons"
if [ ! -f android/app/src/main/res/mipmap-xxxhdpi/ic_launcher.png ] || [ ! -f docs/icon_512.png ] || [ -n "$FORCE" ]; then
  python3 tools/make_icon.py android/app/src/main/res
fi

echo "== 7/7 build, 16-KiB zipalign & v2+v3 sign APK (no v4 .idsig)"
# Only reachable with RE2_ALLOW_EPHEMERAL_KEYSTORE=1 (gate at top);
# CI and normal local builds always sign with the fixed key.
# Distinct path on purpose: the throwaway key must never reuse
# or overwrite a fixed work/release.keystore sitting in the repo.
if [ -z "${RE2_KEYSTORE:-}" ]; then
  KS="$ROOT/work/ephemeral.keystore"
  mkdir -p "$ROOT/work"
  if [ ! -f "$KS" ]; then
    keytool -genkeypair -v -keystore "$KS" -storepass android -keypass android \
      -alias re7recomp -keyalg RSA -keysize 2048 -validity 10000 \
      -dname "CN=RE2RecompAndroid, O=LocalBuild" >/dev/null 2>&1
  fi
  export RE2_KEYSTORE="$KS" RE2_KEYSTORE_PASSWORD=android RE2_KEY_ALIAS=re7recomp RE2_KEY_PASSWORD=android
fi
export RE2_LAZY_JIT=1
echo "sdk.dir=$SDK" > android/local.properties
(cd android && sh ./gradlew -q --no-daemon --build-cache assembleRelease)
VER=$(grep -o 'versionName = "[^"]*"' android/app/build.gradle.kts | cut -d'"' -f2)
CODE=$(grep -o 'versionCode = [0-9]*' android/app/build.gradle.kts | grep -o '[0-9]*')
HASH=$(printf '%s' "${GITHUB_SHA:-}" | cut -c1-7)
[ -n "$HASH" ] || HASH=$(git rev-parse --short=7 HEAD 2>/dev/null || echo local)
mkdir -p out
RAW="android/app/build/outputs/apk/release/app-release.apk"
ALIGNED="$ROOT/work/re2-aligned.apk"
# AOT/test variant package (applicationIdSuffix ".aot", built --lazy
# from exp/aot-compilar-tudo) must ALSO get the -aot- asset name:
# AppUpdater only offers project-biohazard-aot-v... to the .aot app
# and never to the main app, so naming it project-biohazard-v...
# would make it invisible to both updaters.
if [ "$MODE" = "aot" ] || grep -q 'applicationIdSuffix = ".aot"' android/app/build.gradle.kts; then
  OUT="out/project-biohazard-aot-v$VER-b$CODE-$HASH.apk"
else
  OUT="out/project-biohazard-v$VER-b$CODE-$HASH.apk"
fi
echo "APK_BASENAME=$(basename "$OUT" .apk)" >> "${GITHUB_ENV:-/dev/null}"
"$BT/zipalign" -f -P 16 4 "$RAW" "$ALIGNED"
"$BT/apksigner" sign --ks "$RE2_KEYSTORE" --ks-pass "env:RE2_KEYSTORE_PASSWORD" \
  --ks-key-alias "$RE2_KEY_ALIAS" --key-pass "env:RE2_KEY_PASSWORD" \
  --v2-signing-enabled true --v3-signing-enabled true --v4-signing-enabled false \
  --out "$OUT" "$ALIGNED"
rm -f "$OUT.idsig" "$ALIGNED"
"$BT/zipalign" -c -P 16 4 "$OUT"
"$BT/apksigner" verify --verbose "$OUT" | grep -E "Verifies|Verified using"
# Public certificate fingerprint for the log, so the owner can
# confirm every release carries the same fixed signing key.
echo "Signing certificate fingerprint:"
"$BT/apksigner" verify --print-certs "$OUT" | grep -E "certificate SHA-256 digest"
(cd out && sha256sum "$(basename "$OUT")" > SHA256SUMS.txt)
ls -lh "$OUT"
cat out/SHA256SUMS.txt
echo "done."
