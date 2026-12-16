#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Sign nested code first, then the GUI/outer bundle.
#
# Default entitlements: microphone only (assets/macos/MISRC.entitlements).
# The DriverKit user-client entitlement (assets/macos/CXADC.entitlements) is a
# restricted Apple entitlement: an ad-hoc or unprovisioned signature that
# claims it is killed at launch (SIGKILL, "Killed: 9") on any Mac with System
# Integrity Protection on. That is every normal user's Mac, so it is opt-in:
#   MISRC_CXADC_ENTITLEMENT=1  for a provisioned identity, or for a Mac set up
#                              for DriverKit development (SIP off).
# GitHub's macOS runners do not enforce this, so CI alone cannot catch it; the
# local Forgejo Macs did (2026-12-15, smoke test killed after signing).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
APP="${1:?Usage: sign-macos-app.sh path/to/MISRC.app}"
IDENTITY="${MISRC_CODESIGN_IDENTITY:--}"
if [[ "${MISRC_CXADC_ENTITLEMENT:-0}" == 1 ]]; then
  ENTITLEMENTS="$ROOT/assets/macos/CXADC.entitlements"
else
  ENTITLEMENTS="$ROOT/assets/macos/MISRC.entitlements"
fi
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
codesign --display --entitlements :- "$APP" 2>/dev/null | grep -q com.apple.security.device.audio-input
