#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)

exec "$SCRIPT_DIR/headless_app" \
  --config "$SCRIPT_DIR/split-headless.ini" \
  --cloud-agent \
  "$@"
