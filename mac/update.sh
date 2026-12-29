#!/bin/bash
# Updates PGR4: downloads the newest version of this project, builds what changed, puts the new app in place.
#   mac/update.sh [--folder <project folder>] [--app-folder <folder of PGR4.app>]
# No questions; exit code 0 = the newest app is in place. The launcher's Update button runs the copy inside the app.
# It works for every install: a folder from the install line, one from the ZIP, and a folder that is gone (the project
# is then downloaded again). The old app stays until the new one is complete, so after a failure everything still works
# and the next run goes on where this one stopped. Saves, settings and the game's files are not touched. Everything is
# in main(), because the download replaces this file while it runs.
main() {
  set -euo pipefail
  local REPO="${PGR4_REPO:-https://github.com/Zen-recomp/Project.Gotham.Racing.4-Zen.git}"
  local ROOT="" APPS="" DOWNLOADED=0
  die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
  while [ $# -gt 0 ]; do
    case "$1" in
      --folder) [ $# -ge 2 ] || die "--folder needs a folder"; ROOT="$2"; shift 2 ;;
      --app-folder) [ $# -ge 2 ] || die "--app-folder needs a folder"; APPS="$2"; shift 2 ;;
      --downloaded) DOWNLOADED=1; shift ;;
      *) die "unknown option $1" ;;
    esac
  done
  [ -n "$ROOT" ] || ROOT="$(cd "$(dirname "$0")/.." && pwd)"
  export GIT_TERMINAL_PROMPT=0
  if [ "$DOWNLOADED" = 0 ]; then
    printf '\n== Getting the newest version\n'
    xcrun --find git >/dev/null 2>&1 || die "Apple's Command Line Tools are missing: run  xcode-select --install"
    local running; running="$(ps -axo comm=)"
    case "$running" in *"PGR4.app/Contents/MacOS/pgr4"*) die "PGR4 is running: quit the game first" ;; esac
    local NET="the new version could not be downloaded: check the internet connection"
    if [ -e "$ROOT/.git" ]; then
      local before; before="$(git -C "$ROOT" rev-parse --short HEAD)"
      git -C "$ROOT" pull --ff-only -q </dev/null || die "$NET. Files you changed in $ROOT also stop an update"
      echo "$before -> $(git -C "$ROOT" log -1 --format='%h %s')"
    elif [ -f "$ROOT/mac/setup.sh" ] && [ -f "$ROOT/pgr4/pgr4_manifest.toml" ]; then
      # From the ZIP. It becomes a copy that updates itself; what was built stays, only changed files are written.
      local part="$ROOT/.update.part"
      rm -rf "$part"
      git clone -q --depth 1 --no-checkout "$REPO" "$part" </dev/null || { rm -rf "$part"; die "$NET"; }
      git --git-dir="$part/.git" --work-tree="$ROOT" reset -q || true
      git --git-dir="$part/.git" --work-tree="$ROOT" reset -q --hard || die "the new version could not be written to $ROOT"
      mv "$part/.git" "$ROOT/.git"
      rm -rf "$part"
      echo "Now at $(git -C "$ROOT" log -1 --format='%h %s')"
    elif [ ! -e "$ROOT" ]; then
      echo "Downloading the project to $ROOT"
      git clone -q --depth 1 "$REPO" "$ROOT" </dev/null || die "$NET"
    else
      die "$ROOT exists and is not this project: move it away first"
    fi
    if [ -n "$APPS" ]; then exec bash "$ROOT/mac/update.sh" --downloaded --app-folder "$APPS"; fi
    exec bash "$ROOT/mac/update.sh" --downloaded
  fi
  # The folder the app went into the last time, else the one it is in now.
  if [ -n "$APPS" ] && [ -w "$APPS" ] && [ ! -f "$ROOT/pgr4/out/app_folder.txt" ]; then
    bash "$ROOT/mac/setup.sh" --app-folder "$APPS" </dev/null || die "the update was not finished; the app you have still works"
  else
    bash "$ROOT/mac/setup.sh" </dev/null || die "the update was not finished; the app you have still works"
  fi
  printf '\n== Update finished\n'
}
main "$@"
exit
