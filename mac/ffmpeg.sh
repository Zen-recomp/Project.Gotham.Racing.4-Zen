#!/bin/bash
# Builds the part of FFmpeg that plays the disc's songs (WMA 2 in ASF files), as static libraries under the LGPL 2.1.
# usage: mac/ffmpeg.sh   (called by mac/setup.sh; FFMPEG_TAR=<file> uses a copy that is already downloaded)
# Result: tools/ffmpeg-mac/{include,lib}. Nothing is installed in the system.
set -euo pipefail
export PATH="/usr/bin:/bin:/usr/sbin:/sbin"  # Apple's own tools only
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
NAME=ffmpeg-7.1.3
SHA=f0bf043299db9e3caacb435a712fc541fbb07df613c4b893e8b77e67baf3adbe
OUT="$ROOT/tools/ffmpeg-mac"
WANT="$SHA $(shasum -a 256 "$0" | cut -d' ' -f1)"
if [ -f "$OUT/lib/libavcodec.a" ] && [ "$(cat "$OUT/built.txt" 2>/dev/null)" = "$WANT" ]; then echo "Already here."; exit 0; fi

TMP="$ROOT/tools/ffmpeg-mac.part"; rm -rf "$TMP"; mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT
TAR="${FFMPEG_TAR:-}"
if [ -z "$TAR" ]; then
  TAR="$TMP/$NAME.tar.xz"; GOT=0
  # The same file twice: with this project's release, and at its makers. The SHA-256 below decides.
  for url in "https://github.com/Zen-recomp/Project.Gotham.Racing.4-Zen/releases/download/v1.0.0-beta.3/$NAME.tar.xz" \
             "https://ffmpeg.org/releases/$NAME.tar.xz"; do
    echo "Downloading $url (11 MB)"
    if curl -fsSL --retry 3 --connect-timeout 30 -C - -o "$TAR" "$url"; then GOT=1; break; fi
  done
  [ "$GOT" = 1 ] || { echo "ERROR: the download failed: check the internet connection and start again" >&2; exit 1; }
fi
[ "$(shasum -a 256 "$TAR" | cut -d' ' -f1)" = "$SHA" ] || { echo "ERROR: the downloaded FFmpeg is not the expected file (SHA-256 differs)" >&2; exit 1; }
tar -xf "$TAR" -C "$TMP"
cd "$TMP/$NAME"
echo "Building the song decoder"
./configure --prefix=/ffmpeg --cc=clang --arch=arm64 --enable-pic --enable-static --disable-shared \
  --extra-cflags="-mmacosx-version-min=14.0" --extra-ldflags="-mmacosx-version-min=14.0" \
  --disable-everything --disable-autodetect --disable-programs --disable-doc --disable-debug --disable-network \
  --disable-avdevice --disable-avfilter --disable-swscale --disable-postproc \
  --enable-decoder=wmav2 --enable-demuxer=asf >configure.txt 2>&1 || { tail -20 configure.txt >&2; exit 1; }
make -j "$(sysctl -n hw.ncpu)" >make.txt 2>&1 || { grep -i 'error' make.txt | head -20 >&2; exit 1; }
make install DESTDIR="$TMP/stage" >install.txt 2>&1 || { tail -20 install.txt >&2; exit 1; }
rm -rf "$OUT"; mkdir -p "$OUT"
mv "$TMP/stage/ffmpeg/include" "$TMP/stage/ffmpeg/lib" "$OUT/"
printf '%s\n' "$WANT" >"$OUT/built.txt"
echo "SHA-256 checked, built."
