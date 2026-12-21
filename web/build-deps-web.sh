#!/usr/bin/env bash
# Build the dependencies of the browser (simulator only) MISRC GUI with
# Emscripten into .deps/install-web. Linux, macOS and Windows (MSYS2 or WSL)
# hosts all work the same way: the only host tools are emsdk, cmake, ninja,
# curl and tar.
#
#   source ~/emsdk/emsdk_env.sh
#   web/build-deps-web.sh
#
# What is built (all static, wasm32, -pthread so the archives can be linked
# into the threaded GUI):
#   raylib 5.5   PLATFORM=Web, OpenGL ES 3.0 (WebGL 2)
#   fftw 3.3.10  single precision, no SIMD (wasm SIMD left for later)
#   FLAC 1.5.0   library only (Player mode reads FLAC captures)
#   soxr 0.1.3   (audio resampler)
#   opus         third_party/opus (the GUI links it even with no network)
#   zstd 1.5.6   library only
#   hsdaoh stub  web/hsdaoh_stub: no USB in a browser, zero devices
# Not built: libusb, rtl-sdr, FFmpeg, OpenH264 (network Monitor video only).
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "$SCRIPT_DIR/.." && pwd)"
PREFIX="${WEB_DEPS_PREFIX:-$REPO_ROOT/.deps/install-web}"
SRC="${WEB_DEPS_SRC:-$REPO_ROOT/.deps/src-web}"
DL="${WEB_DEPS_DOWNLOADS:-$REPO_ROOT/.deps/downloads-web}"
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"

log()  { printf '[build-deps-web] %s\n' "$*"; }
fail() { printf '[build-deps-web] ERROR: %s\n' "$*" >&2; exit 1; }

command -v emcc >/dev/null 2>&1 || fail "emcc not found: source <emsdk>/emsdk_env.sh first"
for t in cmake ninja curl tar python3; do command -v "$t" >/dev/null 2>&1 || fail "missing tool: $t"; done

mkdir -p "$PREFIX/lib/pkgconfig" "$PREFIX/include" "$SRC" "$DL"

# Every object goes into a threaded wasm module: atomics + bulk memory.
export CFLAGS="-O3 -pthread"
export CXXFLAGS="-O3 -pthread"

# name|url|sha256
ARCHIVES=(
  "raylib-5.5.tar.gz|https://github.com/raysan5/raylib/archive/refs/tags/5.5.tar.gz|aea98ecf5bc5c5e0b789a76de0083a21a70457050ea4cc2aec7566935f5e258e"
  "fftw-3.3.10.tar.gz|https://www.fftw.org/fftw-3.3.10.tar.gz|56c932549852cddcfafdab3820b0200c7742675be92179e59e6215b340e26467"
  "flac-1.5.0.tar.xz|https://downloads.xiph.org/releases/flac/flac-1.5.0.tar.xz|f2c1c76592a82ffff8413ba3c4a1299b6c7ab06c734dee03fd88630485c2b920"
  "soxr-0.1.3-Source.tar.xz|https://downloads.sourceforge.net/project/soxr/soxr-0.1.3-Source.tar.xz|b111c15fdc8c029989330ff559184198c161100a59312f5dc19ddeb9b5a15889"
  "zstd-1.5.6.tar.gz|https://github.com/facebook/zstd/releases/download/v1.5.6/zstd-1.5.6.tar.gz|8c29e06cf42aacc1eafc4077ae2ec6c6fcb96a626157e0593d5e82a34fd403c1"
)

sha256() {
  if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | cut -d' ' -f1
  else shasum -a 256 "$1" | cut -d' ' -f1; fi
}

fetch() { # name url sha -> unpacked dir under $SRC
  local name="$1" url="$2" sha="$3" file="$DL/$1"
  if [[ ! -f "$file" ]]; then
    log "download $url"
    curl -fsSL --retry 3 -o "$file.part" "$url"
    mv "$file.part" "$file"
  fi
  [[ "$(sha256 "$file")" == "$sha" ]] || fail "checksum mismatch: $file"
  local stamp="$SRC/.unpacked-$name"
  if [[ ! -f "$stamp" ]]; then
    tar -xf "$file" -C "$SRC"
    touch "$stamp"
  fi
}

for a in "${ARCHIVES[@]}"; do IFS='|' read -r n u s <<<"$a"; fetch "$n" "$u" "$s"; done

cmake_build() { # srcdir builddir [cmake args...]
  local src="$1" bld="$2"; shift 2
  emcmake cmake -S "$src" -B "$bld" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    -DBUILD_SHARED_LIBS=OFF "$@" >/dev/null
  cmake --build "$bld" -j "$JOBS" >/dev/null
  cmake --install "$bld" >/dev/null
}

done_stamp() { [[ -f "$PREFIX/.done-$1" ]]; }
mark_done()  { touch "$PREFIX/.done-$1"; }

if ! done_stamp raylib; then
  log "raylib 5.5 (PLATFORM=Web, ES 3.0)"
  python3 "$SCRIPT_DIR/patches/raylib-web-resize.py" "$SRC/raylib-5.5"
  rm -rf "$SRC/build-raylib"
  cmake_build "$SRC/raylib-5.5" "$SRC/build-raylib" \
    -DPLATFORM=Web -DOPENGL_VERSION="ES 3.0" \
    -DBUILD_EXAMPLES=OFF -DCUSTOMIZE_BUILD=OFF
  mark_done raylib
fi

if ! done_stamp fftw; then
  log "fftw 3.3.10 (float)"
  cmake_build "$SRC/fftw-3.3.10" "$SRC/build-fftw" \
    -DENABLE_FLOAT=ON -DENABLE_THREADS=OFF -DBUILD_TESTS=OFF
  mark_done fftw
fi

if ! done_stamp flac; then
  log "FLAC 1.5.0"
  cmake_build "$SRC/flac-1.5.0" "$SRC/build-flac" \
    -DWITH_OGG=OFF -DBUILD_PROGRAMS=OFF -DBUILD_EXAMPLES=OFF -DBUILD_TESTING=OFF \
    -DBUILD_DOCS=OFF -DINSTALL_MANPAGES=OFF -DBUILD_CXXLIBS=OFF -DWITH_STACK_PROTECTOR=OFF \
    -DENABLE_MULTITHREADING=ON
  mark_done flac
fi

if ! done_stamp soxr; then
  log "soxr 0.1.3"
  python3 "$SCRIPT_DIR/patches/soxr-wasm-fnptr.py" "$SRC/soxr-0.1.3-Source"
  rm -rf "$SRC/build-soxr"
  cmake_build "$SRC/soxr-0.1.3-Source" "$SRC/build-soxr" \
    -DBUILD_TESTS=OFF -DBUILD_EXAMPLES=OFF -DWITH_OPENMP=OFF -DWITH_LSR_BINDINGS=OFF \
    -DWITH_CR32S=OFF -DWITH_CR64S=OFF -DWITH_VR32=OFF
  mark_done soxr
fi

if ! done_stamp opus; then
  log "opus (third_party/opus)"
  cmake_build "$REPO_ROOT/third_party/opus" "$SRC/build-opus" \
    -DOPUS_BUILD_PROGRAMS=OFF -DOPUS_BUILD_TESTING=OFF -DOPUS_DISABLE_INTRINSICS=ON
  mark_done opus
fi

if ! done_stamp zstd; then
  log "zstd 1.5.6"
  cmake_build "$SRC/zstd-1.5.6/build/cmake" "$SRC/build-zstd" \
    -DZSTD_BUILD_PROGRAMS=OFF -DZSTD_BUILD_TESTS=OFF -DZSTD_BUILD_SHARED=OFF \
    -DZSTD_BUILD_STATIC=ON -DZSTD_MULTITHREAD_SUPPORT=OFF -DZSTD_LEGACY_SUPPORT=OFF
  mark_done zstd
fi

if ! done_stamp hsdaoh; then
  log "hsdaoh stub"
  mkdir -p "$SRC/build-hsdaoh"
  emcc $CFLAGS -c "$SCRIPT_DIR/hsdaoh_stub/hsdaoh_stub.c" \
    -I"$REPO_ROOT/third_party/hsdaoh/include" -o "$SRC/build-hsdaoh/hsdaoh_stub.o"
  emar rcs "$PREFIX/lib/libhsdaoh.a" "$SRC/build-hsdaoh/hsdaoh_stub.o"
  cp "$REPO_ROOT/third_party/hsdaoh/include/"hsdaoh*.h "$PREFIX/include/"
  cat >"$PREFIX/lib/pkgconfig/hsdaoh.pc" <<EOF
prefix=$PREFIX
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: hsdaoh
Description: hsdaoh stub for the browser build (no USB devices)
Version: 0.0.0-web-stub
Libs: -L\${libdir} -lhsdaoh
Cflags: -I\${includedir}
EOF
  mark_done hsdaoh
fi

# Some CMake projects install their .pc into lib64 or share; gather them.
for d in "$PREFIX/lib64/pkgconfig" "$PREFIX/share/pkgconfig"; do
  [[ -d "$d" ]] && cp -n "$d"/*.pc "$PREFIX/lib/pkgconfig/" 2>/dev/null || true
done
log "done: $PREFIX"
ls "$PREFIX/lib/pkgconfig"
