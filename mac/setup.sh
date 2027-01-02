#!/bin/bash
# Builds PGR4.app on an Apple-silicon Mac from your own copy of the game. Needs only Apple's Command Line Tools.
#
#   mac/setup.sh [--app-folder <folder>] [--update <file or folder>] [<disc image (ISO) or folder with default.xex>]
#
# Steps: check the Mac, get the ReXGlue SDK, copy the files out of the disc image, translate the game's code, compile,
# make the app. Finished steps are skipped, so it can be stopped and started again at any time. Without a game it
# uses the one of the last time. Lines starting with "== " are the steps (tools/installer reads them).
#   --update the game's title update 2, as the console keeps it or unpacked: the Premium Challenge Pack needs it. Not
#            needed to play, and it can come later. The script also looks for it beside the game. Its two files are kept
#            in the folder of the settings and put beside default.xex.
#   JOBS=n   compilers at the same time (default: one for every 2 GB of memory)
# The game's files and everything made from them stay on this Mac; none of it belongs in a repository.
set -euo pipefail
# Apple's own tools first: a compiler, make or python of Homebrew or conda is not the one this build knows.
export PATH="/usr/bin:/bin:/usr/sbin:/sbin:$PATH"
unset CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH LIBRARY_PATH SDKROOT MACOSX_DEPLOYMENT_TARGET OPT MAKEFLAGS CDPATH
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK_NAME=rexglue-sdk-0.12.0-mac-arm64.zip
SDK_URL="https://github.com/rexglue/rexglue-sdk/releases/download/v0.12.0/$SDK_NAME"
SDK_SHA=d1d85855060bad682fdb0a8d28c9987b29e2fcc4ba2d8a0ef7c24359de5c90eb
XEX_SHA=f9a411d8f1a1a3c38bd4a5ab509b40a9bf9c07338187c66c073f0493b89f423e  # also in PGR4Launcher.swift, ZenInstaller.swift
XEXP_SHA=7e7c672b542dc20d20bed72e27603335701a6eb9f243d2a8a2468bb966ee9401  # title update 2, also in PGR4Launcher.swift, ZenInstaller.swift
DATA_SHA=f4bc47545df5fe8d0301bd4593d3b7b6e3871520f98e5f7249921973781a4b74  # its data, Pgr4TitleUpdate.bin
SDK_DIR="$ROOT/tools/rexglue-mac"; SDK="$SDK_DIR/mac-arm64"
OUT="$ROOT/pgr4/out"; O="$OUT/mac_pgo"; GEN="$ROOT/pgr4/generated"; PROFILE="$ROOT/pgo/pgr4.profdata"
SUPPORT="${PGR4_SUPPORT:-$HOME/Library/Application Support/pgr4}"; COPY="$SUPPORT/game"; PART="$SUPPORT/game.setup-part"; STORED="$SUPPORT/update"
SETTINGS="${PGR4_SETTINGS:-$SUPPORT/settings.ini}"

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
say() { printf '\n== %s\n' "$*"; }
sum() { shasum -a 256 "$1" | cut -d' ' -f1; }
is_game() { [ -f "$1/default.xex" ] && [ "$(sum "$1/default.xex")" = "$XEX_SHA" ]; }
is_update() { [ -f "$1/default.xexp" ] && [ -f "$1/Pgr4TitleUpdate.bin" ] && [ "$(sum "$1/default.xexp")" = "$XEXP_SHA" ] && [ "$(sum "$1/Pgr4TitleUpdate.bin")" = "$DATA_SHA" ]; }
# One number for the names and contents of files and folders.
files_sum() { find "$@" -type f ! -name .DS_Store -print0 | LC_ALL=C sort -z | xargs -0 shasum -a 256 | shasum -a 256 | cut -d' ' -f1; }
same() { [ -f "$1" ] && [ "$(cat "$1")" = "$2" ]; }

GAME=""; DEST=""; UPDATE=""
while [ $# -gt 0 ]; do
  case "$1" in
    --app-folder) [ $# -ge 2 ] || die "--app-folder needs a folder"; DEST="$2"; shift 2 ;;
    --update) [ $# -ge 2 ] || die "--update needs a file or a folder"; UPDATE="$2"; shift 2 ;;
    -h|--help) sed -n '2,14p' "$0"; exit 0 ;;
    -*) die "unknown option $1" ;;
    *) [ -z "$GAME" ] || die "only one game, please: put the path in quotes if it has spaces"; GAME="$1"; shift ;;
  esac
done
if [ -z "$DEST" ] && [ -f "$OUT/app_folder.txt" ]; then DEST="$(cat "$OUT/app_folder.txt")"; fi
[ -n "$DEST" ] || DEST="$HOME/Applications"
mkdir -p "$DEST" 2>/dev/null && [ -w "$DEST" ] || die "cannot write to $DEST: choose another folder"

# One build at a time.
mkdir -p "$OUT"; OTHER="$(cat "$OUT/setup.pid" 2>/dev/null || true)"
if [ -n "$OTHER" ] && ps -ww -p "$OTHER" -o args= 2>/dev/null | grep -q 'mac/setup\.sh'; then die "a build is already running"; fi
echo $$ > "$OUT/setup.pid"

# ---------------------------------------------------------------------------------------------------------------------
say "Checking this Mac"
[ "$(uname -s)" = Darwin ] && [ "$(uname -m)" = arm64 ] || die "this needs a Mac with Apple silicon (M1 or newer)"
case "$ROOT" in *[[:space:]\'\"\$\#:\;%=\\]*) die "the folder $ROOT has a space or a special character in its path: move the project, for example to your home folder" ;; esac
CLT=/Library/Developer/CommandLineTools
if ! xcode-select -p >/dev/null 2>&1 || ! xcrun --find clang++ >/dev/null 2>&1; then
  if [ -x "$CLT/usr/bin/clang++" ]; then die "Apple's Command Line Tools are installed but not selected: run  sudo xcode-select --switch $CLT"; fi
  die "Apple's Command Line Tools are missing: run  xcode-select --install"
fi
CLANG="$(clang --version | sed -n 's/.*clang version \([0-9]*\).*/\1/p' | head -1 || true)"
[ -n "$CLANG" ] || die "Apple's compiler does not start. If Xcode is installed, open it once and accept its licence, or run  sudo xcode-select --switch $CLT"
[ "$CLANG" -ge 17 ] || die "Apple's Command Line Tools are outdated (clang $CLANG, 17 or newer is needed; in use: $(xcode-select -p)). Update them in System Settings > General > Software Update. They need macOS 15.2 or newer"
for t in swiftc make python3 git; do
  xcrun --find "$t" >/dev/null 2>&1 || die "$t is missing in $(xcode-select -p): run  sudo xcode-select --switch $CLT , or install the tools with  xcode-select --install"
done
RUNNING="$(ps -axo comm=)"
case "$RUNNING" in *"PGR4.app/Contents/MacOS/pgr4"*) die "PGR4 is running: quit the game first" ;; esac
RAM=$(( $(sysctl -n hw.memsize) / 1073741824 )); CORES="$(sysctl -n hw.ncpu)"
if [ -z "${JOBS:-}" ]; then
  JOBS=$(( RAM / 2 )); [ "$JOBS" -le "$CORES" ] || JOBS="$CORES"; [ "$JOBS" -ge 1 ] || JOBS=1
fi

# Which game: the one given, else the one of the last time, else the launcher's.
FROM_ISO=0
if [ -n "$GAME" ]; then
  [ -e "$GAME" ] || die "not found: $GAME"
  GAME="$(cd "$(dirname "$GAME")" && pwd)/$(basename "$GAME")"
  if [ -f "$GAME" ]; then
    if [ "$(basename "$GAME")" = default.xex ]; then GAME="$(dirname "$GAME")"
    elif is_game "$COPY"; then echo "The game's files are already copied: $COPY"; GAME="$COPY"
    else FROM_ISO=1; fi
  fi
else
  LAST=""
  [ ! -f "$SETTINGS" ] || LAST="$(sed -n 's/^[[:space:]]*game_root[[:space:]]*=[[:space:]]*//p' "$SETTINGS" | tr -d '\r' | tail -1)"
  for g in "$ROOT/pgr4/assets" "$LAST" "$COPY"; do
    if [ -n "$g" ] && is_game "$g"; then GAME="$(cd "$g" && pwd -P)"; break; fi
  done
  [ -n "$GAME" ] || die "the game was not found. Give your disc image or game folder:  mac/setup.sh /path/to/game.iso   (if it is on another disk, connect the disk)"
fi

[ -z "$UPDATE" ] || [ -e "$UPDATE" ] || die "not found: $UPDATE"

# A copy that was cut short does not stay behind.
if [ "$FROM_ISO" = 1 ]; then
  rm -rf "$PART"
  trap 'rm -rf "$PART"' EXIT; trap 'exit 143' TERM INT HUP
fi

# Free space, in MB. The disc's files are 6200 MB, SDK, generated code, compiler files and app stay below 2500 MB.
free_mb() { df -Pk "$1" | awk 'NR == 2 { print int($4 / 1024) }'; }
NEED=300
[ -x "$O/Release/pgr4" ] || [ -x "$OUT/mac_update2/Release/pgr4" ] || NEED=2500
if [ "$FROM_ISO" = 1 ]; then
  NEED_COPY=6800; mkdir -p "$SUPPORT"
  DISK_A="$(df -Pk "$ROOT" | awk 'NR == 2 { print $1 }')"; DISK_B="$(df -Pk "$SUPPORT" | awk 'NR == 2 { print $1 }')"
  if [ "$DISK_A" = "$DISK_B" ]; then NEED=$(( NEED + NEED_COPY ))
  else [ "$(free_mb "$SUPPORT")" -ge "$NEED_COPY" ] || die "not enough free space for the game's files: $NEED_COPY MB needed, $(free_mb "$SUPPORT") MB free"; fi
fi
FREE="$(free_mb "$ROOT")"
[ "$FREE" -ge "$NEED" ] || die "not enough free space: $NEED MB needed, $FREE MB free"
echo "OK: clang $CLANG, $RAM GB memory, $JOBS compilers at the same time, $FREE MB free ($NEED MB needed)"

# ---------------------------------------------------------------------------------------------------------------------
say "Getting the ReXGlue SDK"
if [ -x "$SDK/bin/rexglue" ] && { [ ! -f "$SDK_DIR/zip.sha256" ] || same "$SDK_DIR/zip.sha256" "$SDK_SHA"; }; then
  echo "Already here."
else
  TMP="$ROOT/tools/rexglue-mac.part"; rm -rf "$TMP"; mkdir -p "$TMP"
  ZIP="${SDK_ZIP:-}"
  if [ -z "$ZIP" ]; then
    ZIP="$TMP/$SDK_NAME"; echo "Downloading $SDK_URL (34 MB)"
    curl -fsSL --retry 3 -o "$ZIP" "$SDK_URL" || die "the download failed: check the internet connection and start again"
  fi
  [ "$(sum "$ZIP")" = "$SDK_SHA" ] || die "the downloaded SDK is not the expected file (SHA-256 differs)"
  unzip -q -o "$ZIP" -d "$TMP/new"
  [ -x "$TMP/new/mac-arm64/bin/rexglue" ] || die "the SDK archive has no mac-arm64/bin/rexglue"
  printf '%s\n' "$SDK_SHA" > "$TMP/new/zip.sha256"
  rm -rf "$SDK_DIR"; mv "$TMP/new" "$SDK_DIR"; rm -rf "$TMP"
  echo "SHA-256 checked, unpacked."
fi

# ---------------------------------------------------------------------------------------------------------------------
say "Getting the song decoder"
# FFmpeg's configure cannot use a temporary folder with a space in its path, and RecompLauncher gives us one.
mkdir -p "$OUT/tools"
TMPDIR="$OUT/tools" bash "$ROOT/mac/ffmpeg.sh" || die "the song decoder was not built: the lines above say why"
FFMPEG_SUM="$(cat "$ROOT/tools/ffmpeg-mac/built.txt")"

# ---------------------------------------------------------------------------------------------------------------------
say "Reading your game"
WRONG="this is a different version of the game: the files of the disc with media ID 5A381A4E are needed (default.xex SHA-256 $XEX_SHA)"
# The launcher's small programs: helper <name> makes $OUT/tools/<name>.
helper() {
  mkdir -p "$OUT/tools"
  if [ ! -x "$OUT/tools/$1" ] || [ "$ROOT/mac/launcher/$1.cpp" -nt "$OUT/tools/$1" ]; then
    clang++ -std=c++20 -O2 -mmacosx-version-min=14.0 "$ROOT/mac/launcher/$1.cpp" -o "$OUT/tools/$1"
  fi
}
# The title update: with it the game is translated from both, without it from the disc alone. First, because it is
# quick: a wrong file shows before gigabytes are copied.
WITH_UPDATE=1
if ! is_update "$STORED"; then
  helper dlc
  FILES="default.xexp=$XEXP_SHA,Pgr4TitleUpdate.bin=$DATA_SHA"
  if [ -n "$UPDATE" ]; then
    FOUND="$("$OUT/tools/dlc" update "$STORED" "$FILES" "$UPDATE")" ||
      die "the title update cannot be used: ${FOUND#error?}. Title update 2 for media ID 5A381A4E is the right one"
  else
    set -- "$SUPPORT"
    [ "$FROM_ISO" = 1 ] || set -- "$@" "$GAME"
    BESIDE="$(dirname "$GAME")"
    case "$BESIDE" in /|/Volumes|/Users|"$HOME") ;; *) set -- "$@" "$BESIDE" ;; esac
    mkdir -p "$SUPPORT"
    FOUND="$("$OUT/tools/dlc" update "$STORED" "$FILES" "$@")" || WITH_UPDATE=0
  fi
fi
if [ "$WITH_UPDATE" = 1 ]; then echo "Title update 2 is used."
else echo "No title update 2: the Premium Challenge Pack needs it. It can be added later with --update."; fi
if [ "$FROM_ISO" = 1 ]; then
  helper xiso
  copy() {  # copy <all or one file's name>: into $PART
    rm -rf "$PART"
    set -- "$GAME" "$PART" ${1:+"$1"}
    "$OUT/tools/xiso" "$@" | awk '
      $1 == "error" { sub(/^error /, ""); print "Disc image: " $0; next }
      $1 == "total" { total = $2; next }
      $1 == "copied" && total > 0 { p = int($2 * 20 / total) * 5; if (p != last) { last = p; print "Copying the game: " p "%"; fflush() } }'
  }
  # The program first: a wrong version is refused before gigabytes are copied.
  copy default.xex || { rm -rf "$PART"; die "the disc image cannot be used: $GAME"; }
  is_game "$PART" || { rm -rf "$PART"; die "$WRONG"; }
  if [ -e "$COPY" ]; then rmdir "$COPY" 2>/dev/null || die "$COPY holds something else: move it away and start again"; fi
  copy "" || { rm -rf "$PART"; die "the game's files were not copied"; }
  is_game "$PART" || { rm -rf "$PART"; die "$WRONG"; }
  mv "$PART" "$COPY"; GAME="$COPY"
fi
[ -f "$GAME/default.xex" ] || die "no default.xex in $GAME: choose the disc image, or the folder with the disc's files"
is_game "$GAME" || die "$WRONG"
if [ "$WITH_UPDATE" = 0 ]; then
  [ ! -e "$GAME/default.xexp" ] || die "$GAME/default.xexp is not title update 2 or its other file is missing: give the whole update with --update, or move default.xexp away, and start again"
elif ! is_update "$GAME"; then
  [ ! -e "$GAME/default.xexp" ] || [ "$(sum "$GAME/default.xexp")" = "$XEXP_SHA" ] || die "$GAME/default.xexp is not title update 2: move it away and start again"
  [ -w "$GAME" ] || die "cannot write to $GAME: copy the two files of $STORED into it yourself and start again"
fi
ASSETS="$ROOT/pgr4/assets"
if [ -L "$ASSETS" ] || [ ! -e "$ASSETS" ]; then ln -sfn "$GAME" "$ASSETS"
else is_game "$ASSETS" || die "$ASSETS is a folder of its own: move it away and start again"; fi
echo "Version checked: $GAME"

# ---------------------------------------------------------------------------------------------------------------------
# The sources are written for the disc's program. In the updated one its functions are in other places: a copy of the
# sources gets the places of pgr4/update2.map. It lies beside pgr4, because the sources name ../../render.
D="$ROOT/pgr4"; PART_OF=""
if [ "$WITH_UPDATE" = 1 ]; then
  PART_OF=update2; D="$ROOT/pgr4_update2"; O="$OUT/mac_update2"; GEN="$D/generated"; PROFILE="$ROOT/pgo/pgr4_update2.proftext"
  python3 -I "$ROOT/tools/update2_sources.py" "$ROOT/pgr4" "$D" || die "the sources for the game with the update could not be made"
  # The translator gets the program and the update from a folder of their own. The game's folder gets the update only
  # when everything is built: an app without it cannot start from there.
  [ ! -L "$D/assets" ] || rm -f "$D/assets"
  mkdir -p "$D/assets"; cp -f "$GAME/default.xex" "$STORED/default.xexp" "$D/assets/"
  rm -rf "$OUT/mac_pgo" "$ROOT/pgr4/generated"
else rm -rf "$OUT/mac_update2" "$ROOT/pgr4_update2"; fi
TRANSLATED="$OUT/translated${PART_OF:+_$PART_OF}.txt"

CODE_SUM="$PART_OF$(files_sum "$D/src" "$D"/*.toml "$ROOT/tools/patch_codegen_opt.py" "$ROOT/tools/patch_reservations.py") $SDK_SHA"
DATA="$ROOT/mac/Makefile"; [ ! -f "$PROFILE" ] || DATA="$PROFILE"
GAME_SUM="$CODE_SUM $FFMPEG_SUM $(files_sum "$ROOT/render" "$ROOT/mac/Makefile" "$DATA")"
mkdir -p "$O"
if same "$O/built.txt" "$GAME_SUM" && [ -x "$O/Release/pgr4" ]; then
  say "Translating the game's code"; echo "Nothing changed."
  say "Compiling the game"; echo "Nothing changed."
else
  if [ ! -d "$O/gen" ] && [ "$(free_mb "$ROOT")" -lt 2500 ]; then die "not enough free space: 2500 MB needed to compile, $(free_mb "$ROOT") MB free"; fi
  say "Translating the game's code"
  if same "$TRANSLATED" "$CODE_SUM" && [ -f "$GEN/contents.json" ]; then echo "Nothing changed."
  else
    rm -f "$TRANSLATED"
    make -f "$ROOT/mac/Makefile" SDK="$SDK" D="$D" codegen
    printf '%s\n' "$CODE_SUM" > "$TRANSLATED"
  fi

  say "Compiling the game"
  USE=""  # The recording of the hot code (see README). A compiler that cannot read it builds without.
  if [ -f "$PROFILE" ]; then
    case "$PROFILE" in *.proftext)  # as text: the compiler's own tool makes the file it reads
      rm -f "$OUT/pgr4.profdata"; xcrun llvm-profdata merge -o "$OUT/pgr4.profdata" "$PROFILE" >/dev/null 2>&1 || true; PROFILE="$OUT/pgr4.profdata" ;;
    esac
    printf 'int main() { return 0; }\n' > "$OUT/probe.cpp"
    if clang++ -O2 -w "-fprofile-instr-use=$PROFILE" -c "$OUT/probe.cpp" -o "$OUT/probe.o" >/dev/null 2>&1; then USE="$PROFILE"
    else echo "This compiler cannot read $(basename "$PROFILE"): building without it."; fi
    rm -f "$OUT/probe.cpp" "$OUT/probe.o"
  else echo "No $(basename "$PROFILE"): building without it."; fi
  # make sees changed sources, but not a changed compiler, option, profile, SDK or precompiled header.
  TOOLS_SUM="$SDK_SHA $FFMPEG_SUM $(clang --version | head -1) $(files_sum "$ROOT/mac/Makefile" "$DATA") ${USE:+pgo} $(find "$GEN" -name '*.h' -print0 | LC_ALL=C sort -z | xargs -0 cat | shasum -a 256 | cut -d' ' -f1)"
  if ! same "$O/tools.txt" "$TOOLS_SUM"; then
    rm -rf "$O/gen" "$O/host" "$O/render" "$O/lto-cache" "$O/pch.pch"
    printf '%s\n' "$TOOLS_SUM" > "$O/tools.txt"
  fi
  build() { make -f "$ROOT/mac/Makefile" SDK="$SDK" D="$D" OUT="$(basename "$O")" PGO="$USE" "$@"; }
  TOTAL="$(build -n | grep -c '^clang[+][+] .* -c ' || true)"
  echo "$TOTAL files to compile"
  build -j "$JOBS" 2>&1 | awk -v total="$TOTAL" '
    /^clang\+\+ .* -c / || /^[A-Za-z0-9_.]+$/ {
      n++; name = $NF; sub(/.*\//, "", name); printf "[%d/%d] %s\n", n, total, name; fflush(); next }
    /^clang\+\+ .*c\+\+-header/ { print "Preparing the headers"; fflush(); next }
    /^clang\+\+ / { print "Linking"; fflush(); next }
    { print; fflush() }' || die "the compiler stopped: the lines above say why"
  [ -x "$O/Release/pgr4" ] || die "the game was not built"
  printf '%s\n' "$GAME_SUM" > "$O/built.txt"
fi

# ---------------------------------------------------------------------------------------------------------------------
say "Making the app"
if [ "$WITH_UPDATE" = 1 ] && ! is_update "$GAME"; then
  cp "$STORED/Pgr4TitleUpdate.bin" "$STORED/default.xexp" "$GAME/" 2>/dev/null || die "cannot write to $GAME: copy the two files of $STORED into it yourself and start again"
fi
COMMIT=""; [ ! -e "$ROOT/.git" ] || COMMIT="$(git -C "$ROOT" rev-parse HEAD 2>/dev/null || true)"
APP_SUM="$(files_sum "$O/Release/pgr4" "$ROOT/mac/launcher" "$ROOT/mac/data" "$ROOT/LICENSES" "$ROOT/LICENSE" "$ROOT/WHATS_NEW.md" "$ROOT/mac/update.sh" "$ROOT/mac/commit.txt") $COMMIT $DEST"
if same "$OUT/app.txt" "$APP_SUM" && [ -x "$DEST/PGR4.app/Contents/MacOS/pgr4" ]; then echo "Nothing changed."
else
  SDK="$SDK" WITH_UPDATE="$WITH_UPDATE" bash "$ROOT/mac/launcher/build.sh" "$O/Release" "$DEST"
  printf '%s\n' "$APP_SUM" > "$OUT/app.txt"
fi

# The launcher finds the game by itself, unless the player already chose one that is still there.
CHOSEN="$(sed -n 's/^[[:space:]]*game_root[[:space:]]*=[[:space:]]*//p' "$SETTINGS" 2>/dev/null | tr -d '\r' | tail -1 || true)"
if [ -z "$CHOSEN" ] || ! is_game "$CHOSEN"; then
  mkdir -p "$(dirname "$SETTINGS")"
  { sed '/^[[:space:]]*game_root[[:space:]]*=/d' "$SETTINGS" 2>/dev/null || true; printf 'game_root=%s\n' "$GAME"; } > "$SETTINGS.setup"
  mv "$SETTINGS.setup" "$SETTINGS"
else
  echo "The launcher keeps the game folder that is already set."
  if [ "$WITH_UPDATE" = 1 ] && ! is_update "$CHOSEN" && [ ! -e "$CHOSEN/default.xexp" ]; then
    cp "$STORED/Pgr4TitleUpdate.bin" "$STORED/default.xexp" "$CHOSEN/" 2>/dev/null || echo "NOTE: title update 2 could not be added to $CHOSEN"
  fi
fi
say "Done"
echo "PGR4 is in $DEST"
