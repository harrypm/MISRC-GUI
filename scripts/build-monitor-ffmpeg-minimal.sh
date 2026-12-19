#!/usr/bin/env bash
# Minimal static FFmpeg for MISRC Monitor Client (AV1, VP9, HEVC) and LD DTS.
# Unlike a distro FFmpeg --static closure this has no unrelated librsvg,
# JPEG-XL, Rust or multimedia codecs, preserving Windows one-EXE
# packaging and the Android libmisrc_gui.so dependency contract.
#
# macos (Intel x86_64 only): the same decoders, plus VideoToolbox (HEVC
# hardware encode for the Monitor server, HEVC / VP9 hardware decode) and
# libdav1d for AV1 software decode: FFmpeg's own AV1 decoder decodes only
# through a hardware accelerator, which Intel Macs do not have for AV1.
# Homebrew has no Intel bottles any more, so its ffmpeg formula built its
# whole dependency tree from source on every cold Intel job (73-94 min,
# 2026-12); this build takes minutes and the workflow caches it. Apple
# Silicon keeps Homebrew's ffmpeg.
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
MODE="${1:-}"
case "$MODE" in windows|android|macos) ;; *)
  echo "Usage: $0 windows|android|macos" >&2; exit 2 ;; esac
FFMPEG_TAG=n7.1.3
DAV1D_TAG=1.5.5
SRC="$ROOT/.deps/ffmpeg-minimal-src"
# The stamp names what the cached install holds; a change here rebuilds it.
VARIANT=dca
MODE_ARGS=()
if [[ "$MODE" == android ]]; then
  : "${ANDROID_NDK_HOME:?Missing Android NDK}"
  PREFIX="${DEPS_PREFIX:-$ROOT/.deps/install-android-arm64}"
  NDK="$(cd "$ANDROID_NDK_HOME" && pwd)"
  NDK_BIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
  TOOL_CC="$NDK_BIN/aarch64-linux-android30-clang"
  TOOL_CXX="$NDK_BIN/aarch64-linux-android30-clang++"
  TARGET_ARGS=(--target-os=android --arch=aarch64 --enable-cross-compile
      "--cc=$TOOL_CC" "--cxx=$TOOL_CXX" "--ar=$NDK_BIN/llvm-ar"
      "--ranlib=$NDK_BIN/llvm-ranlib" "--strip=$NDK_BIN/llvm-strip"
      "--nm=$NDK_BIN/llvm-nm" "--sysroot=$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot")
elif [[ "$MODE" == macos ]]; then
  if [[ "$(uname -s)" != Darwin || "$(uname -m)" != x86_64 ]]; then
    echo "macos mode builds on an Intel Mac (x86_64); Apple Silicon uses Homebrew's ffmpeg" >&2
    exit 2
  fi
  PREFIX="${DEPS_PREFIX:-$ROOT/.deps/ffmpeg-macos-x86_64}"
  TARGET_ARGS=(--target-os=darwin --arch=x86_64 --cc=clang --cxx=clang++)
  # pthreads is asked for by name because the VideoToolbox encoder needs it:
  # configure drops a component whose needs are not met without failing,
  # so the result is checked after configure.
  MODE_ARGS=(--enable-pthreads --enable-videotoolbox
      --enable-encoder=hevc_videotoolbox
      --enable-hwaccel=hevc_videotoolbox,vp9_videotoolbox
      --enable-libdav1d --enable-decoder=libdav1d
      --pkg-config-flags=--static)
  VARIANT="dca-vt-dav1d$DAV1D_TAG"
else
  : "${MINGW_PREFIX:?Run under MSYS2 UCRT64 or CLANGARM64}"
  PREFIX="${DEPS_PREFIX:-$ROOT/.deps/install}"
  TARGET_ARGS=(--target-os=mingw32)
  if [[ "${MSYSTEM:-}" == CLANGARM64 ]]; then
    TARGET_ARGS+=(--arch=aarch64 --cc=clang --cxx=clang++ --disable-asm)
  else
    TARGET_ARGS+=(--arch=x86_64 --cc=gcc --cxx=g++ --disable-x86asm)
  fi
fi
mkdir -p "$PREFIX" "$(dirname "$SRC")"
PREFIX="$(cd "$PREFIX" && pwd)"
STAMP="$PREFIX/.misrc-ffmpeg-minimal-$MODE-$FFMPEG_TAG-$VARIANT"
if [[ -f "$PREFIX/lib/pkgconfig/libavcodec.pc" ]] &&
   PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig" pkg-config --atleast-version=7.1 libavcodec &&
   [[ -f "$STAMP" ]]; then
  echo "[ffmpeg-minimal] cached $MODE static FFmpeg $FFMPEG_TAG ($VARIANT)"
  exit 0
fi
if [[ "$MODE" == macos ]]; then
  # libdav1d, static, into the same prefix (FFmpeg finds it by pkg-config).
  DAV1D_SRC="$ROOT/.deps/dav1d-src-$DAV1D_TAG"
  if [[ ! -f "$DAV1D_SRC/meson.build" ]]; then
    rm -rf "$DAV1D_SRC"
    bash "$ROOT/scripts/ci-retry.sh" git clone --depth 1 --branch "$DAV1D_TAG" \
      https://github.com/videolan/dav1d.git "$DAV1D_SRC"
  fi
  DAV1D_BUILD="$ROOT/.deps/dav1d-build-$MODE"
  rm -rf "$DAV1D_BUILD"
  meson setup "$DAV1D_BUILD" "$DAV1D_SRC" --prefix="$PREFIX" --libdir=lib \
    --buildtype=release --default-library=static \
    -Denable_tools=false -Denable_tests=false
  meson install -C "$DAV1D_BUILD"
  export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
fi
if [[ ! -f "$SRC/configure" ]]; then
  rm -rf "$SRC"
  bash "$ROOT/scripts/ci-retry.sh" git clone --depth 1 --branch "$FFMPEG_TAG" \
    https://github.com/FFmpeg/FFmpeg.git "$SRC"
fi
BUILD="$ROOT/.deps/ffmpeg-minimal-build-$MODE-${MSYSTEM:-ndk}"
rm -rf "$BUILD"
mkdir -p "$BUILD"
cd "$BUILD"
"$SRC/configure" \
  "--prefix=$PREFIX" --libdir="$PREFIX/lib" \
  --enable-static --disable-shared --enable-pic --enable-small \
  --disable-programs --disable-doc --disable-network --disable-autodetect \
  --disable-avdevice --disable-avfilter --disable-avformat --disable-swresample \
  --disable-postproc --disable-everything \
  --enable-avcodec --enable-avutil --enable-swscale \
  --enable-decoder=av1,dca,hevc,vp9 \
  --enable-parser=av1,hevc,vp9 \
  --disable-debug --disable-stripping \
  "${TARGET_ARGS[@]}" ${MODE_ARGS[@]+"${MODE_ARGS[@]}"}
if [[ "$MODE" == macos ]]; then
  for component in HEVC_VIDEOTOOLBOX_ENCODER LIBDAV1D_DECODER HEVC_VIDEOTOOLBOX_HWACCEL; do
    grep -q "^#define CONFIG_$component 1" config_components.h || {
      echo "[ffmpeg-minimal] configure left out $component" >&2; exit 1; }
  done
fi
make -j"${JOBS:-4}"
make install
touch "$STAMP"
if [[ "$MODE" == android ]]; then
  DEPS_PREFIX="$PREFIX" "$ROOT/android/android-pkg-config" --modversion libavcodec
else
  PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:${PKG_CONFIG_PATH:-}" pkg-config --modversion libavcodec
fi
echo "[ffmpeg-minimal] Installed lean static AV1/VP9/HEVC/DTS decoder libraries ($VARIANT): $PREFIX"
