#!/bin/bash
# Make PGR4.app.  usage: mac/launcher/build.sh [folder of the built game] [destination folder]
# Defaults: pgr4/out/mac_pgo/Release (made by mac/setup.sh) and ~/Applications. Needs only Apple's command line tools. Nothing of the disc goes in.
#
# Layout: the game looks for everything in the folder of its program, but only code may be there in a signed app.
#   Contents/MacOS      PGR4Launcher, pgr4 (the game), xiso (copies a disc image), dlc (copies downloadable
#                       content), the dylibs, and links to
#   Contents/Resources  shader_list.bin, vulkan/, the icon, licences
# codesign seals links as links, so data files behind relative links are fine. A real folder "vulkan" in MacOS is not:
# codesign takes the dot in vulkan/share/vulkan/icd.d for a nested bundle.
set -euo pipefail
export PATH="/usr/bin:/bin:/usr/sbin:/sbin:$PATH"  # Apple's own tools first
HERE="$(cd "$(dirname "$0")" && pwd)"; ROOT="$(cd "$HERE/../.." && pwd)"
ID=org.zenrecomp.pgr4; VERSION="${VERSION:-1.0.0}"; RELEASE="${RELEASE:-Beta 10}"  # the version must be a plain number
die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
warn() { printf 'WARNING: %s\n' "$*" >&2; }

[ "$(uname -sm)" = "Darwin arm64" ] || die "this needs an Apple-silicon Mac"
for t in swiftc clang++ python3 codesign sips iconutil otool; do command -v $t >/dev/null || die "$t is missing: run  xcode-select --install"; done
GAME="${1:-$ROOT/pgr4/out/mac_pgo/Release}"; DEST="${2:-$HOME/Applications}"
[ -f "$GAME/pgr4" ] || die "no built game in $GAME (build it with mac/setup.sh or mac/Makefile)"
case "$DEST" in *.app|*.app/) die "pass the folder the app goes into, not the app" ;; esac
mkdir -p "$DEST"
GAME="$(cd "$GAME" && pwd)"; DEST="$(cd "$DEST" && pwd)"; APP="$DEST/PGR4.app"

# An app that is already there: only our own is ever replaced, and not while the game runs. The launcher may be open,
# it is the one that starts an update.
check_old() {
  [ -e "$APP" ] || [ -L "$APP" ] || return 0
  local id; id="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$APP/Contents/Info.plist" 2>/dev/null || true)"
  [ ! -L "$APP" ] && [ "$id" = "$ID" ] || die "$APP exists and was not made by this script; move it away first"
  local running; running="$(ps -axo comm=)"
  case "$running" in *"$APP/Contents/MacOS/pgr4"*|*"$APP/Contents/MacOS/xiso"*|*"$APP/Contents/MacOS/dlc"*) die "PGR4 is open; quit it first" ;; esac
}
check_old

TMP="$(mktemp -d "$DEST/.pgr4-build.XXXXXX")"  # on the same disk as the destination, so the last step is a rename
trap 'rm -rf "$TMP"' EXIT
NEW="$TMP/PGR4.app"; BIN="$NEW/Contents/MacOS"; RES="$NEW/Contents/Resources"
mkdir -p "$BIN" "$RES/licences"

echo "Compiling the launcher"
swiftc -O -swift-version 5 -parse-as-library -target arm64-apple-macos14.0 "$HERE/PGR4Launcher.swift" -o "$BIN/PGR4Launcher"
for t in xiso dlc; do clang++ -std=c++20 -O2 -arch arm64 -mmacosx-version-min=14.0 "$HERE/$t.cpp" -o "$BIN/$t"; done

# The game: named files only, a used folder can also hold logs and saves.
cp "$GAME/pgr4" "$BIN/pgr4"
cp -L "$GAME"/*.dylib "$BIN/"
# Hashes and options of the game's shaders, no shader code: they are compiled early on the first launch. The files that a
# player's own runs make (vertex_layouts.txt, pgr4_pipelines.bin) stay in Application Support.
LIST="$GAME/shader_list.bin"; [ -f "$LIST" ] || LIST="$ROOT/mac/data/shader_list.bin"
if [ -f "$LIST" ]; then cp -L "$LIST" "$RES/shader_list.bin"; ln -s ../Resources/shader_list.bin "$BIN/shader_list.bin"; fi
cp "$ROOT/mac/update.sh" "$RES/update.sh"; cp "$ROOT/WHATS_NEW.md" "$RES/WHATS_NEW.md"  # for updates, also when the project folder is gone
[ -d "$GAME/vulkan" ] || die "no folder vulkan in $GAME"
cp -RL "$GAME/vulkan" "$RES/vulkan"; ln -s ../Resources/vulkan "$BIN/vulkan"
cp "$ROOT/LICENSE" "$RES/licences/Zen-Recomp-MIT.txt"; cp "$ROOT"/LICENSES/* "$RES/licences/"
SDK="${SDK:-$ROOT/tools/rexglue-mac/mac-arm64}"
if [ -d "$SDK/licenses" ]; then cp -RL "$SDK/licenses" "$RES/licences/ReXGlue"
else warn "no licence texts in $SDK/licenses: add them before giving the app to anyone"; fi

# Every library must come with the app or with macOS.
for f in "$BIN/pgr4" "$BIN"/*.dylib; do
  for lib in $(otool -L "$f" | awk '/^\t/ { print $1 }'); do
    case "$lib" in
      /usr/lib/*|/System/*) ;;
      @rpath/*|@loader_path/*|@executable_path/*) [ -f "$BIN/${lib##*/}" ] || die "${f##*/} needs ${lib##*/}, which is not in $GAME" ;;
      *) die "${f##*/} needs $lib from outside the app" ;;
    esac
  done
done

echo "Drawing the icon"
ICONS="$TMP/PGR4.iconset"; mkdir "$ICONS"
python3 -I "$HERE/icon.py" "$TMP/icon.png"
for s in 16 32 128 256 512; do
  sips -z $s $s "$TMP/icon.png" --out "$ICONS/icon_${s}x${s}.png" >/dev/null
  sips -z $((s * 2)) $((s * 2)) "$TMP/icon.png" --out "$ICONS/icon_${s}x${s}@2x.png" >/dev/null
done
iconutil -c icns "$ICONS" -o "$RES/AppIcon.icns"

cat >"$NEW/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key><string>en</string>
  <key>CFBundleDisplayName</key><string>PGR4</string>
  <key>CFBundleExecutable</key><string>PGR4Launcher</string>
  <key>CFBundleIconFile</key><string>AppIcon</string>
  <key>CFBundleIdentifier</key><string>$ID</string>
  <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
  <key>CFBundleName</key><string>PGR4</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>$VERSION</string>
  <key>CFBundleVersion</key><string>$VERSION</string>
  <key>LSApplicationCategoryType</key><string>public.app-category.racing-games</string>
  <key>LSMinimumSystemVersion</key><string>14.0</string>
  <key>GCSupportsGameMode</key><true/>
  <key>LSSupportsGameMode</key><true/>
  <key>NSHighResolutionCapable</key><true/>
  <key>NSPrincipalClass</key><string>NSApplication</string>
</dict>
</plist>
PLIST
# plutil, not text: the path may hold any character.
COMMIT=""; [ ! -e "$ROOT/.git" ] || COMMIT="$(git -C "$ROOT" rev-parse --short=7 HEAD 2>/dev/null || true)"
# A ZIP has no .git: GitHub and "git archive" write the version into this file.
if [ -z "$COMMIT" ] && grep -qE '^[0-9a-f]{40}$' "$ROOT/mac/commit.txt" 2>/dev/null; then COMMIT="$(cut -c1-7 "$ROOT/mac/commit.txt")"; fi
plutil -insert PGR4Release -string "$RELEASE" "$NEW/Contents/Info.plist"
plutil -insert PGR4Update -string "${WITH_UPDATE:-0}" "$NEW/Contents/Info.plist"  # translated from the game with title update 2
plutil -insert PGR4RepoRoot -string "$ROOT" "$NEW/Contents/Info.plist"
plutil -insert PGR4Commit -string "$COMMIT" "$NEW/Contents/Info.plist"
plutil -lint "$NEW/Contents/Info.plist" >/dev/null || die "Info.plist is not valid"

echo "Signing"
chmod -R u+w "$NEW"; chmod +x "$BIN/pgr4" "$BIN/xiso" "$BIN/dlc" "$BIN/PGR4Launcher"
xattr -cr "$NEW"
find "$RES/vulkan" -name '*.dylib' -exec codesign --force --sign - {} \;
for f in "$BIN"/*.dylib "$BIN/xiso" "$BIN/dlc" "$BIN/pgr4"; do codesign --force --sign - "$f"; done
codesign --force --sign - "$NEW"
codesign --verify --deep --strict "$NEW" || die "the signature is not valid"

check_old
trap '' TERM INT HUP  # from here to the end nothing is cut short
# Two renames on one disk; if the second one fails, the old app comes back.
if [ -e "$APP" ]; then
  mv "$APP" "$TMP/old.app"
  mv "$NEW" "$APP" || { mv "$TMP/old.app" "$APP"; die "the new app could not be put in place; the old one is still there"; }
  OLD="$HOME/.Trash/PGR4 $(date '+%Y-%m-%d %H.%M.%S').app"
  if [ ! -e "$OLD" ] && mv "$TMP/old.app" "$OLD" 2>/dev/null; then echo "The old app is in the Trash: ${OLD##*/}"; fi
else mv "$NEW" "$APP"; fi
mkdir -p "$ROOT/pgr4/out"; printf '%s\n' "$DEST" > "$ROOT/pgr4/out/app_folder.txt"  # where mac/update.sh puts the next one
LSREG=/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister
[ ! -x "$LSREG" ] || "$LSREG" -f "$APP" || true
echo "Built $APP ($(du -sh "$APP" | cut -f1))"
