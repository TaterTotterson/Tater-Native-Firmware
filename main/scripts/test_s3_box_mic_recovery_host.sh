#!/usr/bin/env bash
set -euo pipefail
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$(mktemp -d)"
trap 'rm -rf "$BUILD_DIR"' EXIT
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -fno-omit-frame-pointer -I "$ROOT_DIR/boards/s3_box" \
  "$ROOT_DIR/tests/test_s3_box_mic_recovery_host.c" -o "$BUILD_DIR/test_mic"
"$BUILD_DIR/test_mic"
python3 "$ROOT_DIR/tests/test_s3_box_mic_driver_host.py"
