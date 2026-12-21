#!/usr/bin/env bash
# Build the browser (simulator only) MISRC GUI and assemble build-web/site.
#
#   source ~/emsdk/emsdk_env.sh
#   web/build-deps-web.sh        # once
#   web/build-web.sh
#   python3 web/serve.py         # http://127.0.0.1:8080/
#
# Works the same from Linux, macOS and Windows (MSYS2 or WSL) shells.
set -euo pipefail
SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "$SCRIPT_DIR/.." && pwd)"
PREFIX="${WEB_DEPS_PREFIX:-$REPO_ROOT/.deps/install-web}"
BUILD="${WEB_BUILD_DIR:-$REPO_ROOT/build-web}"

command -v emcc >/dev/null 2>&1 || { echo "emcc not found: source <emsdk>/emsdk_env.sh" >&2; exit 1; }
[[ -f "$PREFIX/lib/pkgconfig/raylib.pc" ]] || { echo "run web/build-deps-web.sh first" >&2; exit 1; }

# Only the web prefix: no host library may leak into the wasm link.
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig"
export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig"

if [[ ! -f "$BUILD/build.ninja" ]]; then
  meson setup "$BUILD" "$REPO_ROOT/misrc_tools" \
    --cross-file "$SCRIPT_DIR/emscripten-cross.ini" \
    -Db_lto=false -Drtlsdr=disabled -Dmwadc=disabled \
    -Dmodern_monitor_codecs=disabled -Dbranch_padding=disabled
fi
ninja -C "$BUILD" misrc_gui.js

SITE="$BUILD/site"
rm -rf "$SITE"
mkdir -p "$SITE"
cp "$BUILD/misrc_gui.js" "$BUILD/misrc_gui.wasm" "$SITE/"
cp "$SCRIPT_DIR/index.html" "$SCRIPT_DIR/coi-serviceworker.js" "$SITE/"
echo "Site: $SITE"
du -h "$SITE"/* | sort -h
if command -v gzip >/dev/null 2>&1; then
  printf 'misrc_gui.wasm gzipped: '; gzip -9c "$SITE/misrc_gui.wasm" | wc -c
fi
