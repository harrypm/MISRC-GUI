#!/usr/bin/env bash
# Static single-precision FFTW for the macOS Intel slice.
#
# Homebrew's fftw depends on libomp, and libomp has no Intel macOS bottle.
# On the GitHub macos-15-intel runner `brew install fftw` therefore built
# libomp from source, and with it, as libomp's build tool, a newer cmake
# than the image's: 25 min of the job on 2026-12-18. MISRC uses only the
# plain single-precision API (no threads, OpenMP or MPI), so this builds
# just that, static, with the SIMD codelets Homebrew enables on Intel
# (FFTW picks them by CPU at run time). The workflow caches the prefix on
# this script's hash. Apple Silicon keeps Homebrew's fftw (it has a bottle,
# and so does libomp there).
#
# The version is the one Homebrew ships, so its fftw3.h, which the
# Homebrew include directory may put first on a Mac that has it, matches.
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
FFTW_VERSION=3.3.11
FFTW_SHA256=5630c24cdeb33b131612f7eb4b1a9934234754f9f388ff8617458d0be6f239a1
PREFIX="${DEPS_PREFIX:-$ROOT/.deps/fftw-macos-x86_64}"
STAMP="$PREFIX/.misrc-fftw-static-$FFTW_VERSION-single"
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"

if [[ "$(uname -s)" != Darwin || "$(uname -m)" != x86_64 ]]; then
  echo "build-fftw-static.sh builds for an Intel Mac (x86_64); Apple Silicon uses Homebrew's fftw" >&2
  exit 2
fi
if [[ -f "$STAMP" && -f "$PREFIX/lib/pkgconfig/fftw3f.pc" ]]; then
  echo "[fftw-static] cached FFTW $FFTW_VERSION (single precision, static) in $PREFIX"
  exit 0
fi

TARBALL="$ROOT/.deps/fftw-$FFTW_VERSION.tar.gz"
SRC="$ROOT/.deps/fftw-$FFTW_VERSION"
mkdir -p "$ROOT/.deps"
curl -fsSL --retry 5 --retry-delay 5 --retry-all-errors -o "$TARBALL" "https://fftw.org/fftw-$FFTW_VERSION.tar.gz"
SUM="$(shasum -a 256 "$TARBALL")"
if [[ "${SUM%% *}" != "$FFTW_SHA256" ]]; then
  echo "fftw-$FFTW_VERSION.tar.gz: sha256 ${SUM%% *}, expected $FFTW_SHA256" >&2
  exit 1
fi
rm -rf "$SRC" "$PREFIX"
tar -xzf "$TARBALL" -C "$ROOT/.deps"
cd "$SRC"
./configure --prefix="$PREFIX" --enable-single --enable-static --disable-shared \
  --disable-fortran --disable-dependency-tracking \
  --enable-sse2 --enable-avx --enable-avx2
make -j"$JOBS"
make install
test -f "$PREFIX/lib/libfftw3f.a"
test -f "$PREFIX/lib/pkgconfig/fftw3f.pc"
touch "$STAMP"
echo "[fftw-static] built FFTW $FFTW_VERSION (single precision, static) in $PREFIX"
