#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Sign nested code first, then the GUI/outer bundle with driver/audio access.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
APP="${1:?Usage: sign-macos-app.sh path/to/MISRC.app}"
IDENTITY="${MISRC_CODESIGN_IDENTITY:--}"
ENTITLEMENTS="$ROOT/assets/macos/CXADC.entitlements"
test -f "$APP/Contents/MacOS/libcxadc-client.dylib"
while IFS= read -r -d '' library; do
  codesign --force --sign "$IDENTITY" --timestamp=none "$library"
done < <(find "$APP/Contents/Frameworks" -type f -name '*.dylib' -print0)
for exe in misrc_capture misrc_extract; do
  codesign --force --sign "$IDENTITY" --timestamp=none "$APP/Contents/MacOS/$exe"
done
codesign --force --sign "$IDENTITY" --timestamp=none "$APP/Contents/MacOS/libcxadc-client.dylib"
codesign --force --sign "$IDENTITY" --timestamp=none --entitlements "$ENTITLEMENTS" "$APP"
codesign --verify --deep --strict "$APP"
codesign --display --entitlements :- "$APP" 2>/dev/null | grep -q com.apple.developer.driverkit.userclient-access
