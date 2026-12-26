#!/bin/bash
# Play. Extra settings are passed through. A controller works over USB or Bluetooth.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; cd "${PGR4_BIN:-$ROOT/pgr4/out/mac_pgo/Release}"
GPU=null; [ "${PGR4_LIVE:-1}" = 0 ] && GPU=vulkan  # null: the native Metal renderer draws instead
exec ./pgr4 --gpu.driver=$GPU --title.game_root="$ROOT/pgr4/assets" --gpu.xenos.readback_resolve=fast \
  --gpu.xenos.readback_memexport=true --hid.mnk_mode=true "$@"
