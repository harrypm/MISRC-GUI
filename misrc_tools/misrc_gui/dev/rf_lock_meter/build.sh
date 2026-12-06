#!/bin/bash
# build.sh <misrc_tools dir> <out.exe>
#   Builds the rf_lock meter against a misrc_tools source tree with the RF
#   Preview test's exact compile flags (read from an existing meson build).
#   BUILD_DIR: a configured build directory (default: <repo>/build-ucrt)
#   EXTRA: extra compiler flags, e.g. EXTRA=-DRF_LOCK_DEBUG after applying
#          rf_lock_debug.patch for the jitter / pulse instrumentation.
#   SOXR_LIB: static soxr (default: MSYS2 UCRT64's).
# Run from an MSYS2 UCRT64 login shell (Windows) or any shell with cc/ninja.
set -e
SRC=$(cd "$1" && pwd); OUT=$2
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../../.." && pwd)
B=${BUILD_DIR:-$ROOT/build-ucrt}
cd "$B"
CF=$(ninja -t commands gui_rf_preview_test.exe | grep -F 'gui_rf_preview.c.obj' | grep -F '"-c"' | head -1 \
     | sed -E 's/ -MD -MQ [^ ]+ -MF "[^"]+"//; s/ -o [^ ]+\.obj / /; s/"-c" [^ ]+$//; s/^"cc"//')
[ -n "$CF" ] || { echo "no compile flags (build gui_rf_preview_test in $B first)"; exit 1; }
CF="$CF $EXTRA"
O=$(mktemp -d)
for f in signal/gui_rf_preview.c signal/gui_ld_rf_demod.c signal/gui_rf_resampler.c; do
  eval "cc $CF -w -I$SRC -I$SRC/misrc_gui -c $SRC/misrc_gui/$f -o $O/$(basename $f).o"
done
eval "cc $CF -w -I$SRC -c $HERE/rf_lock.c -o $O/rf_lock.o"
cc -o "$OUT" $O/*.o -flto=auto -static -static-libgcc -lgomp -pthread -lm ${SOXR_LIB:-C:/msys64/ucrt64/lib/libsoxr.a}
rm -rf "$O"
echo "built $OUT"
