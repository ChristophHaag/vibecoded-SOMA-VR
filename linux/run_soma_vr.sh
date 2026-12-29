#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SOMA_DIR="${SOMA_DIR:-/mnt/ssd4tb/haagch/SteamLibrary/steamapps/common/SOMA}"
SOMA_BIN="${SOMA_BIN:-./Soma_NoSteam.bin.x86_64}"
export XR_RUNTIME_JSON="${XR_RUNTIME_JSON:-/home/chris/.local/share/Steam/steamapps/common/SteamVR/steamxr_linux64.json}"
export HPL3VR_LOG="${HPL3VR_LOG:-/tmp/hpl3vr_linux.log}"
DEFAULT_ASSETS_DIR="$(cd "$SCRIPT_DIR/../runtime" && pwd -P)"
export HPL3VR_ASSETS_DIR="${HPL3VR_ASSETS_DIR:-$DEFAULT_ASSETS_DIR}"

cd "$SOMA_DIR"
LD_PRELOAD="$SCRIPT_DIR/libhpl3vr.so${LD_PRELOAD:+:$LD_PRELOAD}" exec "$SOMA_BIN" "$@"
