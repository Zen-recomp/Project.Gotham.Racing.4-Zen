#!/bin/bash
# RecompLauncher's setup step: builds PGR4.app in this folder from the player's own copy, with mac/setup.sh.
#   recomplauncher-setup.sh [--game=<disc image or folder with default.xex>] [--update=<title update 2>]
# Prints "progress <0-1> <text>" lines. Everything it keeps is in this folder and in recompdata.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd -P)"
DATA="${RECOMPLAUNCHER_DATA:-$ROOT/recompdata}"
GAME=""; UPDATE=""
for a in "$@"; do case "$a" in --game=*) GAME="${a#--game=}" ;; --update=*) UPDATE="${a#--update=}" ;; esac; done
progress() { echo "progress $1 $2"; }

VERSION="$(shasum -a 256 "$ROOT/WHATS_NEW.md" "$ROOT/mac/launcher/build.sh" "$ROOT/mac/launcher/PGR4Launcher.swift" | shasum -a 256 | cut -d' ' -f1)"
BUILT="$DATA/built.txt"
mkdir -p "$DATA/logs" || { echo "Cannot write to $DATA"; exit 1; }
if [ -x "$ROOT/PGR4.app/Contents/MacOS/pgr4" ] && [ "$(cat "$BUILT" 2>/dev/null)" = "$VERSION" ] && { [ -z "$UPDATE" ] || [ -f "$DATA/update/default.xexp" ]; }; then
  if [ -z "$GAME" ] || [ -f "$DATA/game/default.xex" ] || grep -qxF "game_root=$GAME" "$DATA/settings.ini" 2>/dev/null; then
    progress 1 "Already built"; exit 0
  fi
fi
rm -f "$BUILT"

# The compilers need a path without spaces, the library folder usually has one: build through a link.
# The same link every time, so that a build that was stopped goes on.
WORK="/private/tmp/pgr4-zen-$(id -u)-$(printf '%s' "$ROOT" | shasum | cut -c1-12)"
mkdir -m 700 "$WORK" 2>/dev/null || { [ -d "$WORK" ] && [ ! -L "$WORK" ] && [ -O "$WORK" ]; } || { echo "Cannot use $WORK"; exit 1; }
ln -sfn "$ROOT" "$WORK/src" || exit 1
trap 'rm -f "$WORK/src"; rmdir "$WORK" 2>/dev/null' EXIT

LOG="$DATA/logs/setup.log"
progress 0.01 "Checking this Mac"
PGR4_SUPPORT="$DATA" PGR4_SETTINGS="$DATA/settings.ini" \
  bash "$WORK/src/mac/setup.sh" --app-folder "$WORK/src" ${UPDATE:+--update "$UPDATE"} ${GAME:+"$GAME"} 2>&1 </dev/null | tee "$LOG" | while IFS= read -r line; do
  case "$line" in
    "== Getting the ReXGlue SDK"*)     progress 0.02 "Downloading the ReXGlue SDK" ;;
    "== Getting the song decoder"*)    progress 0.03 "Building the song decoder" ;;
    "== Reading your game"*)           progress 0.04 "Reading your game" ;;
    "Copying the game: "*)             n="${line#Copying the game: }"; n="${n%\%}"
                                       progress "$(awk -v n="$n" 'BEGIN { printf "%.2f", 0.04 + 0.16 * n / 100 }')" "$line" ;;
    "== Translating the game's code"*) progress 0.20 "Translating the game's code" ;;
    "== Compiling the game"*)          progress 0.25 "Compiling the game (the long step)" ;;
    "== Making the app"*)              progress 0.95 "Making the app" ;;
    \[*/*\]*) n="${line#[}"; n="${n%%]*}"
      progress "$(awk -v d="${n%/*}" -v t="${n#*/}" 'BEGIN { printf "%.2f", 0.25 + 0.68 * (t > 0 ? d / t : 0) }')" "Compiling the game (${n%/*} of ${n#*/})" ;;
  esac
done
rc=${PIPESTATUS[0]}
if [ "$rc" -ne 0 ]; then
  why="$(grep '^ERROR: ' "$LOG" | tail -1)"; why="${why#ERROR: }"
  case "$why" in
    *"different version of the game"*) echo "wrong-input game This is a different version of the game. The files of the disc with media ID 5A381A4E are needed." ;;
    "the title update cannot be used"*)
      echo "wrong-input update This file cannot be used. Pick the game's title update 2 for media ID 5A381A4E, the file as an Xbox 360 stores it." ;;
    *"default.xexp is not title update 2"*) echo "wrong-input game That folder holds another title update, or only a part of it. Take default.xexp out of it, or pick title update 2 too." ;;
    "the disc image cannot be used"*|"no default.xex"*) echo "wrong-input game This is not a disc image or folder of Project Gotham Racing 4." ;;
    "the game was not found"*) echo "wrong-input game Pick your copy of the game (.iso, or the folder with default.xex)." ;;
    "") tail -8 "$LOG"; echo "The build stopped (code $rc)." ;;
    *) grep -v '^$' "$LOG" | tail -6; echo "$why" ;;
  esac
  exit "$rc"
fi
progress 0.98 "Cleaning up build files"
bash "$WORK/src/mac/cleanup.sh" --all >> "$LOG" 2>&1 || true
echo "$VERSION" > "$BUILT"
progress 1 "Ready"
