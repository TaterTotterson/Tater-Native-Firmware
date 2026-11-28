#!/usr/bin/env bash
set -euo pipefail
python3 "$(dirname "$0")/../tests/test_native_wake_recording_host.py"
