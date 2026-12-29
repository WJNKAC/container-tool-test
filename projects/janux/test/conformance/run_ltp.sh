#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"

JANUX_BIN="${JANUX_BIN:-$REPO_ROOT/build/janux}"
if [ ! -x "$JANUX_BIN" ]; then
    echo "ERROR: janux binary not found at '$JANUX_BIN' (run 'make janux' first)" >&2
    exit 1
fi

ARGS=(
    --repo-root "$REPO_ROOT"
    --janux-bin "$JANUX_BIN"
    --manifest "$SCRIPT_DIR/ltp.manifest"
    --ovl-shim-src "$SCRIPT_DIR/ovl_shim.c"
)

if [ -n "${CASE:-}" ]; then
    ARGS+=(--case "$CASE")
fi
if [ -n "${MODE:-}" ]; then
    ARGS+=(--mode "$MODE")
fi
if [ -n "${LTP_SRC:-}" ]; then
    ARGS+=(--ltp-src "$LTP_SRC")
fi
if [ -n "${CC:-}" ]; then
    ARGS+=(--cc "$CC")
fi
if [ -n "${LTP_CASE_TIMEOUT:-}" ]; then
    ARGS+=(--timeout "$LTP_CASE_TIMEOUT")
fi

exec python3 "$SCRIPT_DIR/ltp_diff.py" "${ARGS[@]}" "$@"
