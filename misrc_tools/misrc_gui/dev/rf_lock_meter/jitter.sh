#!/bin/bash
# jitter.sh <capture> <rate_hz> <profile> <max_s> [skip_s]
#   H jitter (needs a meter built with rf_lock_debug.patch + -DRF_LOCK_DEBUG)
#   and the field-to-field shift, for each H-edge method in $EDGES.
#   EXE: the meter (default ./rf_lock_dbg.exe next to this script)
#   EDGES: RF_EDGE values of the debug build - old (origin/main 65fa2b2),
#          guarded (this branch), start, secam; default "old guarded".
HERE=$(cd "$(dirname "$0")" && pwd)
EXE=${EXE:-$HERE/rf_lock_dbg.exe}
summ() { awk '/^JITTER/{m[n]=$7; p[n]=$9; x[n]=$11; n++}
  /^field shift/{fs=$0; sub(/field shift: /,"",fs)} /^frames/{fr=$2} /^fields/{rej=$5}
  END{ asort(m); asort(p); asort(x);
  printf "jitter med %5.1f p95 %6.1f worst-field-p95 %7.1f ns | frames %s rej %s | %s\n",
         m[int(n/2)+1], p[int(n/2)+1], p[n], fr, rej, fs }'; }
echo "== $(basename "$1")"
for e in ${EDGES:-old guarded}; do
  printf "  %-8s " $e
  RF_FIELD_SHIFT=1 RF_EDGE=$e "$EXE" "$@" 2>&1 | summ
done
