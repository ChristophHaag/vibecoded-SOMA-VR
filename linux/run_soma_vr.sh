#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
SOMA_BIN="${SOMA_BIN:-./Soma_NoSteam.bin.x86_64}"

if [[ -z "${SOMA_DIR:-}" ]]; then
    for candidate in \
        "$HOME/.local/share/Steam/steamapps/common/SOMA" \
        "$HOME/.steam/steam/steamapps/common/SOMA"; do
        if [[ -d "$candidate" ]]; then
            SOMA_DIR="$candidate"
            break
        fi
    done
fi

if [[ -z "${SOMA_DIR:-}" || ! -d "$SOMA_DIR" ]]; then
    echo "Error: SOMA installation directory not found." >&2
    echo "Usage: SOMA_DIR=/path/to/SOMA $0 [game args...]" >&2
    exit 1
fi

if [[ -n "${XR_RUNTIME_JSON:-}" ]]; then
    export XR_RUNTIME_JSON
fi
export HPL3VR_LOG="${HPL3VR_LOG:-/tmp/hpl3vr_linux.log}"
DEFAULT_ASSETS_DIR="$(cd "$SCRIPT_DIR/../runtime" && pwd -P)"
export HPL3VR_ASSETS_DIR="${HPL3VR_ASSETS_DIR:-$DEFAULT_ASSETS_DIR}"

cd "$SOMA_DIR"
if [[ ! -x "$SOMA_BIN" ]]; then
    echo "Error: SOMA binary not found or not executable: $SOMA_DIR/$SOMA_BIN" >&2
    echo "Set SOMA_DIR and/or SOMA_BIN (e.g. SOMA_BIN=./Soma.bin.x86_64)." >&2
    exit 1
fi

LD_PRELOAD="$SCRIPT_DIR/libhpl3vr.so${LD_PRELOAD:+:$LD_PRELOAD}" exec "$SOMA_BIN" "$@"
