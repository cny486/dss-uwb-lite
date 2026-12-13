#!/usr/bin/env bash
set -euo pipefail

INSTALL_DIR=${INSTALL_DIR:-/opt/split-headless}
OUT_DIR=${OUT_DIR:-/tmp}
STAMP=$(date -u +%Y%m%dT%H%M%SZ)
WORK_DIR="$OUT_DIR/split-headless-diagnostics-$STAMP"
ARCHIVE="$WORK_DIR.tar.gz"

mkdir -p "$WORK_DIR"

run_capture() {
  local name="$1"
  shift
  {
    echo "$ $*"
    "$@" 2>&1 || true
  } > "$WORK_DIR/$name.txt"
}

copy_if_exists() {
  local src="$1"
  local dst="$2"
  if [[ -e "$src" ]]; then
    cp -a "$src" "$WORK_DIR/$dst" 2>/dev/null || true
  fi
}

run_capture os uname -a
run_capture disk df -h
run_capture memory free -m
run_capture processes ps aux

if command -v systemctl >/dev/null 2>&1; then
  run_capture services systemctl status split-backend.service split-headless.service --no-pager -l
fi
if command -v journalctl >/dev/null 2>&1; then
  run_capture journal_backend journalctl -u split-backend.service -n 500 --no-pager
  run_capture journal_headless journalctl -u split-headless.service -n 500 --no-pager
fi
if command -v ss >/dev/null 2>&1; then
  run_capture sockets ss -tanp
fi

if [[ -x "$INSTALL_DIR/backend" ]]; then
  run_capture backend_config "$INSTALL_DIR/backend" --check-config --print-config --env-file "$INSTALL_DIR/split-headless.env" --log-dir "$INSTALL_DIR/logs/backend"
fi
if [[ -x "$INSTALL_DIR/headless_app" ]]; then
  run_capture headless_config "$INSTALL_DIR/headless_app" --config "$INSTALL_DIR/split-headless.ini" --check-config
fi

copy_if_exists "$INSTALL_DIR/split-headless.ini" split-headless.ini
copy_if_exists "$INSTALL_DIR/split-headless.env" split-headless.env
if [[ -d "$INSTALL_DIR/logs" ]]; then
  mkdir -p "$WORK_DIR/logs"
  find "$INSTALL_DIR/logs" -type f -maxdepth 3 -print0 2>/dev/null |
    xargs -0 -I{} sh -c 'tail -n 500 "$1" > "$2/logs/$(basename "$1").tail" 2>/dev/null || true' sh {} "$WORK_DIR"
fi

tar -C "$OUT_DIR" -czf "$ARCHIVE" "$(basename "$WORK_DIR")"
echo "$ARCHIVE"
