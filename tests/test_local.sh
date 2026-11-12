#!/usr/bin/env bash
# Local smoke test: one no-loss direct transfer and one lossy proxied transfer.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT_DIR"

BASE_PORT="${BASE_PORT:-29100}"
DIRECT_PORT=$((BASE_PORT + 1))
GARBLED_PORT=$((BASE_PORT + 2))
LOSSY_RECEIVER_PORT=$((BASE_PORT + 3))
TMP_DIR="$(mktemp -d)"
RECEIVER_PID=""
GARBLER_PID=""

cleanup() {
    if [[ -n "$GARBLER_PID" ]]; then kill -INT "$GARBLER_PID" 2>/dev/null || true; fi
    if [[ -n "$RECEIVER_PID" ]]; then kill "$RECEIVER_PID" 2>/dev/null || true; fi
    wait "$GARBLER_PID" 2>/dev/null || true
    wait "$RECEIVER_PID" 2>/dev/null || true
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT

mkdir -p "$TMP_DIR/out-direct" "$TMP_DIR/out-lossy"
python3 - "$TMP_DIR/input.bin" <<'PY'
import sys
from pathlib import Path
# Deterministic data whose length is not a multiple of 512 bytes.
Path(sys.argv[1]).write_bytes(bytes((i * 73 + 19) & 0xff for i in range(750_123)))
PY

# Test 1: direct sender-to-receiver path, no garbler.
./receiver 127.0.0.1 "$DIRECT_PORT" "$TMP_DIR/out-direct" \
    >"$TMP_DIR/receiver-direct.log" 2>&1 &
RECEIVER_PID=$!
sleep 0.2
./sender 127.0.0.1 "$DIRECT_PORT" "$TMP_DIR/input.bin" direct.bin 512 200 \
    >"$TMP_DIR/sender-direct.log" 2>&1
wait "$RECEIVER_PID"
RECEIVER_PID=""
cmp "$TMP_DIR/input.bin" "$TMP_DIR/out-direct/direct.bin"
echo "PASS: direct UDP transfer"

# Test 2: a 2% random-loss proxy between sender and receiver.
./receiver 127.0.0.1 "$LOSSY_RECEIVER_PORT" "$TMP_DIR/out-lossy" \
    >"$TMP_DIR/receiver-lossy.log" 2>&1 &
RECEIVER_PID=$!
sleep 0.2
./garbler "$GARBLED_PORT" 127.0.0.1 "$LOSSY_RECEIVER_PORT" 2.0 12345 \
    >"$TMP_DIR/garbler.log" 2>&1 &
GARBLER_PID=$!
sleep 0.2
./sender 127.0.0.1 "$GARBLED_PORT" "$TMP_DIR/input.bin" lossy.bin 512 200 \
    >"$TMP_DIR/sender-lossy.log" 2>&1
kill -INT "$GARBLER_PID" 2>/dev/null || true
wait "$GARBLER_PID" || true
GARBLER_PID=""
wait "$RECEIVER_PID"
RECEIVER_PID=""
cmp "$TMP_DIR/input.bin" "$TMP_DIR/out-lossy/lossy.bin"
echo "PASS: transfer with configured 2% packet loss"

echo "All BLAST smoke tests passed."
