#!/usr/bin/env bash
set -euo pipefail
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IDF_ROOT="${IDF_PATH:-${HOME}/.platformio/packages/framework-espidf}"
JSON_DIR="${IDF_ROOT}/components/json/cJSON"
BUILD_DIR="$(mktemp -d)"
trap 'rm -rf "$BUILD_DIR"' EXIT
FLAGS=(-std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer)
# Modern macOS SDKs deprecate sprintf used by upstream cJSON. Keep the
# suppression confined to that vendor object; our parser retains -Werror.
"${CC:-cc}" "${FLAGS[@]}" -Wno-deprecated-declarations -I "$JSON_DIR" \
  -c "$JSON_DIR/cJSON.c" -o "$BUILD_DIR/cJSON.o"
"${CC:-cc}" "${FLAGS[@]}" -I "$ROOT_DIR/boards/s3_box" -I "$JSON_DIR" \
  "$ROOT_DIR/tests/test_companion_display_host.c" \
  "$ROOT_DIR/boards/s3_box/companion_display_protocol.c" "$BUILD_DIR/cJSON.o" \
  -lm -o "$BUILD_DIR/test_companion"
"$BUILD_DIR/test_companion"
