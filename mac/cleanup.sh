#!/bin/bash
# Frees the space of the build. The app, the game's files, downloadable content, saves and settings are never touched.
#   mac/cleanup.sh         the translated code and the compiler's files; an update makes them again when it needs them
#   mac/cleanup.sh --all   also the built game (the app has its own copy) and the ReXGlue SDK
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; OUT="$ROOT/pgr4/out"
case "${1:-}" in ""|--all) ;; *) echo "usage: mac/cleanup.sh [--all]" >&2; exit 2 ;; esac
RUNNING="$(ps -axo args=)"
case "$RUNNING" in *"$ROOT/mac/setup.sh"*|*"$ROOT/mac/update.sh"*) echo "ERROR: a build is running" >&2; exit 1 ;; esac
size() { du -sk "$ROOT/pgr4/generated" "$ROOT/pgr4_update2" "$OUT" "$ROOT/tools" 2>/dev/null | awk '{ s += $1 } END { print int(s / 1024) }'; }
BEFORE="$(size || true)"
rm -rf "$ROOT/pgr4/generated" "$ROOT/pgr4_update2" "$OUT"/translated*.txt "$OUT/pgr4.profdata" "$OUT/tools" "$ROOT/tools/rexglue-mac.part" "$ROOT/tools/ffmpeg-mac.part"
for o in "$OUT"/*/; do
  [ -d "${o}Release" ] || [ -f "${o}tools.txt" ] || continue
  rm -rf "${o}gen" "${o}host" "${o}render" "${o}lto-cache" "${o}pch.pch" "${o}tools.txt"
  [ "${1:-}" != --all ] || rm -rf "${o}Release" "${o}built.txt"
done
[ "${1:-}" != --all ] || rm -rf "$ROOT/tools/rexglue-mac" "$ROOT/tools/ffmpeg-mac"
AFTER="$(size || true)"
echo "Freed $(( ${BEFORE:-0} - ${AFTER:-0} )) MB."
