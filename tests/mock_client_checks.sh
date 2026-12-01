#!/bin/sh
# Compatibility wrapper for the Python-based mock-scheduler integration test.
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
exec python3 "$SCRIPT_DIR/mock_client_checks.py"
