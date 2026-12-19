#!/usr/bin/env bash
# Stage the same portable app locally and in the architecture CI jobs.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
BUILD_DIR="${1:-build-local}"
APP="${2:-dist/MISRC.app}"
BUILD_VERSION="${BUILD_VERSION:-$(misrc_tools/git-version.sh)}"
MACOS_ARCH="${MACOS_ARCH:-$(uname -m)}"
export MACOS_ARCH
DEPS_PREFIX="${MISRC_DEPS_PREFIX:-$ROOT/.deps/install}"
BREW_PREFIX="${BREW_PREFIX:-$(brew --prefix)}"
APP_ROOT="$APP/Contents"
FW_DIR="$APP_ROOT/Frameworks"
mkdir -p "$APP_ROOT/MacOS" "$APP_ROOT/Resources" "$FW_DIR"
ICON_SRC="assets/Icons/MISRC_Icon.png"
test -f "$ICON_SRC"
ICONSET_DIR="dist/MISRC.iconset"
mkdir -p "$ICONSET_DIR"
sips -z 16 16 "$ICON_SRC" --out "$ICONSET_DIR/icon_16x16.png"
sips -z 32 32 "$ICON_SRC" --out "$ICONSET_DIR/icon_16x16@2x.png"
sips -z 32 32 "$ICON_SRC" --out "$ICONSET_DIR/icon_32x32.png"
sips -z 64 64 "$ICON_SRC" --out "$ICONSET_DIR/icon_32x32@2x.png"
sips -z 128 128 "$ICON_SRC" --out "$ICONSET_DIR/icon_128x128.png"
sips -z 256 256 "$ICON_SRC" --out "$ICONSET_DIR/icon_128x128@2x.png"
sips -z 256 256 "$ICON_SRC" --out "$ICONSET_DIR/icon_256x256.png"
sips -z 512 512 "$ICON_SRC" --out "$ICONSET_DIR/icon_256x256@2x.png"
sips -z 512 512 "$ICON_SRC" --out "$ICONSET_DIR/icon_512x512.png"
sips -z 1024 1024 "$ICON_SRC" --out "$ICONSET_DIR/icon_512x512@2x.png"
iconutil -c icns "$ICONSET_DIR" -o "$APP_ROOT/Resources/MISRC.icns"
rm -rf "$ICONSET_DIR"
cp "$BUILD_DIR/misrc_gui" "$APP_ROOT/MacOS/MISRC"
cp "$BUILD_DIR/misrc_capture" "$APP_ROOT/MacOS/misrc_capture"
cp "$BUILD_DIR/misrc_extract" "$APP_ROOT/MacOS/misrc_extract"
chmod +x "$APP_ROOT/MacOS/MISRC" "$APP_ROOT/MacOS/misrc_capture" "$APP_ROOT/MacOS/misrc_extract"
"$ROOT/scripts/build-cxadc-client-macos.sh" "$APP_ROOT/MacOS/libcxadc-client.dylib"
for resource in cxadc-client-source.tar.gz cxadc-client-LICENSE.txt cxadc-client-provenance.txt; do
  mv "$APP_ROOT/MacOS/$resource" "$APP_ROOT/Resources/$resource"
done

cat > "$APP_ROOT/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key>
  <string>MISRC</string>
  <key>CFBundleDisplayName</key>
  <string>MISRC</string>
  <key>CFBundleIdentifier</key>
  <string>dev.misrc.gui</string>
  <key>CFBundleVersion</key>
  <string>__BUILD_VERSION__</string>
  <key>CFBundleShortVersionString</key>
  <string>__BUILD_VERSION__</string>
  <key>CFBundlePackageType</key>
  <string>APPL</string>
  <key>CFBundleExecutable</key>
  <string>MISRC</string>
  <key>CFBundleIconFile</key>
  <string>MISRC</string>
  <key>NSMicrophoneUsageDescription</key>
  <string>Record analog audio and head-switch timing from the ClockGen audio input.</string>
  <key>LSMinimumSystemVersion</key>
  <string>10.15</string>
</dict>
</plist>
EOF
sed -i '' "s/__BUILD_VERSION__/${BUILD_VERSION}/g" "$APP_ROOT/Info.plist"


shopt -s nullglob
is_system_lib() {
  case "$1" in
    /System/*|/usr/lib/*) return 0 ;;
    *) return 1 ;;
  esac
}

resolve_dep_path() {
  local dep="$1"
  if [[ "$dep" == @rpath/* ]]; then
    local name="${dep#@rpath/}"
    local candidates=(
      "$DEPS_PREFIX/lib/$name"
      "$DEPS_PREFIX/lib64/$name"
      "$BREW_PREFIX/lib/$name"
      $BREW_PREFIX/opt/*/lib/"$name"
    )
    local candidate
    for candidate in "${candidates[@]}"; do
      if [[ -f "$candidate" ]]; then
        printf '%s\n' "$candidate"
        return 0
      fi
    done
    return 1
  fi
  printf '%s\n' "$dep"
}

collect_dep_tree() {
  local dep="$1"
  if is_system_lib "$dep"; then
    return 0
  fi
  local resolved
  resolved="$(resolve_dep_path "$dep")" || {
    echo "Unable to resolve dylib dependency: $dep" >&2
    return 1
  }
  local base
  base="$(basename "$resolved")"
  if [[ ! -f "$FW_DIR/$base" ]]; then
    cp "$resolved" "$FW_DIR/$base"
    chmod +w "$FW_DIR/$base"
    install_name_tool -id "@rpath/$base" "$FW_DIR/$base"
    while IFS= read -r subdep; do
      collect_dep_tree "$subdep"
    done < <(otool -L "$FW_DIR/$base" | tail -n +2 | awk '{print $1}')
  fi
}

patch_macho_refs() {
  local target="$1"
  chmod +w "$target" || true
  # Do not let a local build prefix take precedence over bundled Frameworks.
  while IFS= read -r rpath; do
    case "$rpath" in
      @*|/System/*|/usr/lib/*) ;;
      *) install_name_tool -delete_rpath "$rpath" "$target" ;;
    esac
  done < <(otool -l "$target" | awk '/cmd LC_RPATH/{getline; getline; print $2}')
  while IFS= read -r dep; do
    if is_system_lib "$dep"; then
      continue
    fi
    local base
    if [[ "$dep" == @rpath/* ]]; then
      base="$(basename "${dep#@rpath/}")"
    else
      base="$(basename "$dep")"
    fi
    if [[ -f "$FW_DIR/$base" ]]; then
      install_name_tool -change "$dep" "@rpath/$base" "$target" || true
    fi
  done < <(otool -L "$target" | tail -n +2 | awk '{print $1}')
}

for BIN in "$APP_ROOT/MacOS/MISRC" "$APP_ROOT/MacOS/misrc_capture" "$APP_ROOT/MacOS/misrc_extract"; do
  while IFS= read -r dep; do
    collect_dep_tree "$dep"
  done < <(otool -L "$BIN" | tail -n +2 | awk '{print $1}')
done

for BIN in "$APP_ROOT/MacOS/MISRC" "$APP_ROOT/MacOS/misrc_capture" "$APP_ROOT/MacOS/misrc_extract"; do
  install_name_tool -add_rpath "@executable_path/../Frameworks" "$BIN" 2>/dev/null || true
  patch_macho_refs "$BIN"
done
for DYLIB in "$FW_DIR"/*.dylib; do
  patch_macho_refs "$DYLIB"
done

# FFmpeg must work without the target machine having Homebrew. Homebrew's
# (Apple Silicon): the recursive Mach-O dependency bundler above must have
# captured every FFmpeg dylib into the app's Frameworks directory. The
# minimal static FFmpeg (Intel, scripts/build-monitor-ffmpeg-minimal.sh
# macos) is inside the executable. (Outputs are read whole, not piped into
# grep -q: under pipefail a writer cut off by grep's early exit fails.)
GUI_DYLIBS="$(otool -L "$APP_ROOT/MacOS/MISRC")"
if grep -q libavcodec <<< "$GUI_DYLIBS"; then
  find "$FW_DIR" -maxdepth 1 -name 'libavcodec*.dylib' | grep -q .
  find "$FW_DIR" -maxdepth 1 -name 'libavutil*.dylib' | grep -q .
  find "$FW_DIR" -maxdepth 1 -name 'libswscale*.dylib' | grep -q .
else
  GUI_SYMBOLS="$(nm -U "$APP_ROOT/MacOS/MISRC")"
  grep -q ' _avcodec_send_packet$' <<< "$GUI_SYMBOLS"
  grep -q ' _sws_scale$' <<< "$GUI_SYMBOLS"
fi
if otool -L "$APP_ROOT/MacOS/MISRC" | grep -E '/opt/homebrew|/usr/local/opt'; then
  echo "Found non-portable Homebrew dylib path in MISRC binary" >&2
  exit 1
fi
if otool -L "$APP_ROOT/MacOS/misrc_capture" | grep -E '/opt/homebrew|/usr/local/opt'; then
  echo "Found non-portable Homebrew dylib path in misrc_capture binary" >&2
  exit 1
fi

"$ROOT/scripts/sign-macos-app.sh" "$APP"
python3 "$ROOT/scripts/verify-macos-app.py" "$APP"

"$APP_ROOT/MacOS/MISRC" --smoke-test
set +e
"$APP_ROOT/MacOS/misrc_capture" -h > /tmp/macos_bundle_capture_help.txt 2>&1
RC_CAPTURE=$?
"$APP_ROOT/MacOS/misrc_extract" -h > /tmp/macos_bundle_extract_help.txt 2>&1
RC_EXTRACT=$?
set -e
test "$RC_CAPTURE" -eq 1
test "$RC_EXTRACT" -eq 1
grep -qi "Usage" /tmp/macos_bundle_capture_help.txt
grep -qi "Usage" /tmp/macos_bundle_extract_help.txt
