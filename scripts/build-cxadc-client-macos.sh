#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build only the optional user-space client. Never install/activate a driver.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ARCH="${MACOS_ARCH:-$(uname -m)}"
OUTPUT="${1:-$ROOT/build-local/libcxadc-client.dylib}"
SOURCE="${CXADC_MACOS_SOURCE_DIR:-$ROOT/.deps/cxadc-macos}"
PIN=464cf587c8399df95368ec097032fbd4810e944e
URL=https://github.com/jlnbxn/cxadc-macos.git
case "$ARCH" in arm64|x86_64) ;; *) echo "Unsupported client architecture: $ARCH" >&2; exit 1 ;; esac
if [[ -z "${CXADC_MACOS_SOURCE_DIR:-}" ]]; then
  if [[ ! -d "$SOURCE/.git" ]]; then
    mkdir -p "$SOURCE"
    git -C "$SOURCE" init --quiet
    git -C "$SOURCE" remote add origin "$URL"
  fi
  if ! git -C "$SOURCE" cat-file -e "$PIN^{commit}" 2>/dev/null; then
    git -C "$SOURCE" fetch --depth 1 origin "$PIN"
  fi
  if [[ "$(git -C "$SOURCE" rev-parse HEAD 2>/dev/null || true)" != "$PIN" ]]; then
    # Never discard changes in a dependency checkout.
    test -z "$(git -C "$SOURCE" status --porcelain)"
    git -C "$SOURCE" checkout --detach "$PIN"
  fi
fi
# An explicit source checkout may be newer, but client/ABI sources must still
# match the pinned public revision. This prevents accidental unreviewed drift.
git -C "$SOURCE" diff --exit-code "$PIN" -- client common >/dev/null
cmp "$SOURCE/client/cxadc_client.h" "$ROOT/misrc_tools/misrc_gui/input/cxadc_client.h"
cmp "$SOURCE/client/clockgen_audio.h" "$ROOT/misrc_tools/misrc_gui/input/clockgen_audio.h"
mkdir -p "$(dirname "$OUTPUT")"
xcrun clang++ -std=c++20 -arch "$ARCH" -mmacosx-version-min=13.0 -dynamiclib \
  -Wall -Wextra -Werror "$SOURCE/client/cxadc_client.cpp" "$SOURCE/client/clockgen_audio.cpp" \
  -framework IOKit -framework CoreFoundation -framework CoreAudio \
  -install_name @rpath/libcxadc-client.dylib -o "$OUTPUT"
# Source and license accompany the binary dependency in packaged downloads.
git -C "$SOURCE" archive --format=tar.gz "$PIN" client common scripts/build-client.sh LICENSE \
  > "$(dirname "$OUTPUT")/cxadc-client-source.tar.gz"
git -C "$SOURCE" show "$PIN:LICENSE" > "$(dirname "$OUTPUT")/cxadc-client-LICENSE.txt"
printf 'repository=%s\ncommit=%s\nlicense=GPL-2.0-or-later\n' \
  "$URL" "$PIN" > "$(dirname "$OUTPUT")/cxadc-client-provenance.txt"
codesign --force --sign - --timestamp=none "$OUTPUT"
printf 'Built pinned CXADC client: %s (%s)\n' "$OUTPUT" "$ARCH"
