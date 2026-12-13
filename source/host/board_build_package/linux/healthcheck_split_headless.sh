#!/usr/bin/env bash
set -euo pipefail

INSTALL_DIR=${INSTALL_DIR:-/opt/split-headless}
BACKEND_SERVICE=${BACKEND_SERVICE:-split-backend.service}
HEADLESS_SERVICE=${HEADLESS_SERVICE:-split-headless.service}

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

warn() {
  echo "WARN: $*" >&2
}

require_cmd() {
  command -v "$1" >/dev/null 2>&1 || fail "$1 not found"
}

require_cmd systemctl

systemctl is-active --quiet "$BACKEND_SERVICE" || fail "$BACKEND_SERVICE is not active"
systemctl is-active --quiet "$HEADLESS_SERVICE" || fail "$HEADLESS_SERVICE is not active"

if [[ -x "$INSTALL_DIR/backend" ]]; then
  "$INSTALL_DIR/backend" --check-config --env-file "$INSTALL_DIR/split-headless.env" --log-dir "$INSTALL_DIR/logs/backend" >/tmp/split-backend-check.out ||
    fail "backend config check failed"
  cat /tmp/split-backend-check.out
else
  warn "$INSTALL_DIR/backend not executable"
fi

if [[ -x "$INSTALL_DIR/headless_app" ]]; then
  "$INSTALL_DIR/headless_app" --config "$INSTALL_DIR/split-headless.ini" --check-config >/tmp/split-headless-check.out 2>&1 ||
    fail "headless config check failed"
  cat /tmp/split-headless-check.out
else
  warn "$INSTALL_DIR/headless_app not executable"
fi

if command -v ss >/dev/null 2>&1; then
  ss -ltnp | grep -E ':(54320|54321|54322)\b' || warn "backend listen ports not visible in ss output"
fi

echo "OK: split headless stack is healthy"
