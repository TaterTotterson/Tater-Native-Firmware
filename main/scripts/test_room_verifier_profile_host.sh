#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CJSON_DIR="${IDF_PATH:?Set IDF_PATH to the ESP-IDF framework}/components/json/cJSON"
BUILD_DIR="$(mktemp -d)"
trap 'rm -rf "${BUILD_DIR}"' EXIT

cc -std=c11 -I "${CJSON_DIR}" -c "${CJSON_DIR}/cJSON.c" -o "${BUILD_DIR}/cJSON.o"
c++ -std=c++17 -Wall -Wextra -Werror -I "${ROOT_DIR}" -I "${CJSON_DIR}" \
    "${ROOT_DIR}/room_verifier/profile.cc" "${ROOT_DIR}/room_verifier/decoder.cc" \
    "${ROOT_DIR}/tests/test_room_verifier_profile_host.cc" "${BUILD_DIR}/cJSON.o" \
    -o "${BUILD_DIR}/test_room_verifier_profile_host"

"${BUILD_DIR}/test_room_verifier_profile_host" "${ROOT_DIR}/room_verifier/hey_tater_verifier_profile.json"
