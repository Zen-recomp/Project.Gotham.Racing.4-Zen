#!/bin/bash
# Updates PGR4: downloads the newest version of this project, builds what changed, puts the new app in place.
#   mac/update.sh      no questions; exit code 0 = the newest app is in place
# The launcher's Update button runs it. The old app stays until the new one is complete, so after a failure
# everything still works and the next run goes on where this one stopped. Saves, settings and the game's files are
# not touched. Everything is in main(), because the download replaces this file while it runs.
main() {
  set -euo pipefail
  local ROOT; ROOT="$(cd "$(dirname "$0")/.." && pwd)"
  export GIT_TERMINAL_PROMPT=0
  die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
  if [ "${1:-}" != --downloaded ]; then
    printf '\n== Getting the newest version\n'
    [ -e "$ROOT/.git" ] || die "this folder was downloaded as a ZIP and cannot update itself: run the install line of the README once"
    local running; running="$(ps -axo comm=)"
    case "$running" in *"PGR4.app/Contents/MacOS/pgr4"*) die "PGR4 is running: quit the game first" ;; esac
    local before; before="$(git -C "$ROOT" rev-parse --short HEAD)"
    git -C "$ROOT" pull --ff-only -q </dev/null || die "the new version could not be downloaded: check the internet connection. Files you changed in $ROOT also stop an update"
    echo "$before -> $(git -C "$ROOT" log -1 --format='%h %s')"
    exec bash "$ROOT/mac/update.sh" --downloaded
  fi
  bash "$ROOT/mac/setup.sh" </dev/null || die "the update was not finished; the app you have still works"
  printf '\n== Update finished\n'
}
main "$@"
exit
