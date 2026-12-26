#!/bin/bash
# Double-click this file (the first time, allow it in System Settings > Privacy & Security). It builds the Zen Installer app from the
# source in this folder and opens it. The installer then builds the game from your own copy.
set -euo pipefail
cd "$(dirname "$0")"
if [ "$(uname -m)" != arm64 ]; then
  echo "This needs a Mac with Apple silicon (M1 or newer)."; exit 1
fi
if ! xcode-select -p >/dev/null 2>&1 || ! xcrun --find swiftc >/dev/null 2>&1; then
  if [ -x /Library/Developer/CommandLineTools/usr/bin/swiftc ]; then
    echo "Apple's Command Line Tools are installed but not selected. Run this in Terminal, then try again:"
    echo "  sudo xcode-select --switch /Library/Developer/CommandLineTools"
    exit 1
  fi
  echo "Apple's Command Line Tools are needed. A window asks to install them:"
  echo "click Install, wait until it finishes, then double-click Install.command again."
  xcode-select --install >/dev/null 2>&1 || true
  exit 1
fi
xattr -dr com.apple.quarantine . 2>/dev/null || true
bash tools/installer/build.sh
open -n "Zen Installer.app"
echo "Zen Installer is open. You can close this Terminal window."
