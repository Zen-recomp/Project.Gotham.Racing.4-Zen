#!/bin/bash
# Zen Recomp one-line installer. Paste in Terminal:
#
#   curl -fsSL https://raw.githubusercontent.com/Zen-recomp/Project.Gotham.Racing.4-Zen/main/quick-install.sh | bash
#
# With your disc image, so the installer starts with it already picked:
#
#   curl -fsSL https://raw.githubusercontent.com/Zen-recomp/Project.Gotham.Racing.4-Zen/main/quick-install.sh | bash -s -- ~/Downloads/pgr4.iso
# The game's title update 2, for the Premium Challenge Pack, can follow as a second file.
#
# What it does: checks the Mac, asks for Apple's Command Line Tools if they are missing, downloads this project to
# ~/Project.Gotham.Racing.4-Zen (or updates it), builds the Zen Installer app there and opens it. The Zen Installer
# then builds the game from your own copy. Run it again at any time to update.
# ZEN_DIR=/other/folder puts the project somewhere else (a path without spaces).
#
# Everything is inside main(), which runs on the last line: piped into bash, nothing runs until the whole
# script has been downloaded.

main() {
  set -euo pipefail
  export PATH="/usr/bin:/bin:/usr/sbin:/sbin:$PATH"  # Apple's own tools first
  local REPO="https://github.com/Zen-recomp/Project.Gotham.Racing.4-Zen.git"
  local DIR="${ZEN_DIR:-$HOME/Project.Gotham.Racing.4-Zen}"
  local GAME="${1:-}" UPDATE="${2:-}" CLT=/Library/Developer/CommandLineTools
  say() { printf '\n\033[1m==> %s\033[0m\n' "$*"; }
  die() { printf '\n\033[31mError:\033[0m %s\n' "$*" >&2; exit 1; }

  say "Checking this Mac"
  [ "$(uname -s)" = Darwin ] || die "this needs macOS."
  [ "$(uname -m)" = arm64 ] || die "this needs a Mac with Apple silicon (M1 or newer)."
  local version major minor
  version="$(sw_vers -productVersion)"; major="${version%%.*}"; minor="${version#*.}"; minor="${minor%%.*}"
  if [ "$major" -lt 15 ] || { [ "$major" -eq 15 ] && [ "$minor" -lt 2 ]; }; then
    die "this needs macOS 15.2 or newer (this Mac has $version)."
  fi
  case "$DIR" in *[[:space:]]*) die "the project folder cannot have a space in its path: set ZEN_DIR=/other/folder." ;; esac
  if [ -n "$GAME" ]; then
    GAME="${GAME/#\~/$HOME}"
    [ -e "$GAME" ] || die "game not found: $GAME"
    GAME="$(cd "$(dirname "$GAME")" && pwd)/$(basename "$GAME")"
  fi
  if [ -n "$UPDATE" ]; then
    UPDATE="${UPDATE/#\~/$HOME}"
    [ -e "$UPDATE" ] || die "title update not found: $UPDATE"
    UPDATE="$(cd "$(dirname "$UPDATE")" && pwd)/$(basename "$UPDATE")"
  fi
  echo "OK: macOS $version, $(sysctl -n machdep.cpu.brand_string)"

  # Apple's Command Line Tools: compilers, make, git, python3.
  # (/usr/bin/swiftc is only a stub when they are missing: ask xcode-select and xcrun instead)
  have_clt() { xcode-select -p >/dev/null 2>&1 && xcrun --find swiftc >/dev/null 2>&1; }
  if ! have_clt; then
    if [ -x "$CLT/usr/bin/swiftc" ]; then
      die "Apple's Command Line Tools are installed but not selected. Run  sudo xcode-select --switch $CLT  and then this line again."
    fi
    say "Installing Apple's Command Line Tools"
    echo "A window asks to install them: click Install and agree. This script waits until they are in."
    xcode-select --install >/dev/null 2>&1 || true
    local waited=0
    # The compilers and the macOS SDK arrive one after the other.
    until have_clt && xcrun --find git >/dev/null 2>&1 && clang --version >/dev/null 2>&1 &&
          echo 'import SwiftUI' | swiftc -typecheck - >/dev/null 2>&1; do
      sleep 10; waited=$((waited + 10))
      [ "$waited" -lt 3600 ] || die "the Command Line Tools did not finish installing. Install them, then run this again."
    done
    echo "Command Line Tools installed."
  fi
  local clang; clang="$(clang --version 2>/dev/null | sed -n 's/.*clang version \([0-9]*\).*/\1/p' | head -1 || true)"
  [ "${clang:-0}" -ge 17 ] || die "Apple's Command Line Tools are outdated (clang ${clang:-unknown}, 17 or newer is needed). Update them in System Settings > General > Software Update, then run this again."

  say "Getting Zen Recomp"
  if [ -e "$DIR/.git" ]; then
    echo "Updating $DIR"
    GIT_TERMINAL_PROMPT=0 git -C "$DIR" pull --ff-only -q < /dev/null || echo "(could not update: keeping the copy you have)"
  elif [ -e "$DIR/mac/setup.sh" ]; then
    echo "Using the copy in $DIR"
  else
    [ ! -e "$DIR" ] || die "$DIR already exists and is not Zen Recomp: move it, or set ZEN_DIR=/other/folder."
    GIT_TERMINAL_PROMPT=0 git clone --depth 1 -q "$REPO" "$DIR" < /dev/null || die "the download failed: check the internet connection, then run this again."
    echo "Downloaded to $DIR"
  fi

  say "Building the Zen Installer"
  bash "$DIR/tools/installer/build.sh" < /dev/null

  say "Opening the Zen Installer"
  if [ -n "$GAME" ]; then
    open -n "$DIR/Zen Installer.app" --args --game "$GAME" ${UPDATE:+--update "$UPDATE"}
  else
    open -n "$DIR/Zen Installer.app"
  fi
  echo "Pick your game in the Zen Installer (if it is not picked already) and click Build PGR4."
  echo "Keep $DIR where it is: updates are built there. You can close this Terminal window."
}

main "$@"
