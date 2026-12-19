#!/usr/bin/env bash
# Run a network fetch (a git clone, a download) again when it fails. A
# refused or reset connection to github.com has failed whole CI jobs: on
# 2026-12-18 three jobs of one GitHub run, among them the Windows x64 job's
# FFmpeg source clone.
#
#   bash scripts/ci-retry.sh git clone --depth 1 --branch 5.5 \
#       https://github.com/raysan5/raylib.git .deps/raylib
#
# Five attempts, 15 s apart (CI_RETRY_ATTEMPTS, CI_RETRY_DELAY); when the
# last one fails, the command's own exit status. A git clone that fails
# removes the directory it made, so the next attempt starts clean.
set -u
attempts="${CI_RETRY_ATTEMPTS:-5}"
delay="${CI_RETRY_DELAY:-15}"
n=1
while :; do
  "$@" && exit 0
  rc=$?
  if [ "$n" -ge "$attempts" ]; then
    echo "ci-retry: failed $n times (exit $rc): $*" >&2
    exit "$rc"
  fi
  echo "ci-retry: attempt $n of $attempts failed (exit $rc), again in ${delay} s: $*" >&2
  sleep "$delay"
  n=$((n + 1))
done
