#!/usr/bin/env bash
set -euo pipefail
python3 "$(dirname "$0")/../tests/test_atom_echo_remote_model_host.py"
