#!/usr/bin/env bash
set -euo pipefail
python3 "$(dirname "$0")/../tests/test_native_wake_audio_host.py"
