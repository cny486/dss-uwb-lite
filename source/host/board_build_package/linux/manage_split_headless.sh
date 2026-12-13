#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
PROJECT_ROOT=$(cd "$SCRIPT_DIR/.." && pwd)

BACKEND_SERVICE=${BACKEND_SERVICE:-split-backend.service}
HEADLESS_SERVICE=${HEADLESS_SERVICE:-split-headless.service}
INSTALL_DIR=${INSTALL_DIR:-/opt/split-headless}
SYSTEMD_DIR=${SYSTEMD_DIR:-/etc/systemd/system}
BUILD_TYPE=${BUILD_TYPE:-Release}
BUILD_HEADLESS_APP=${BUILD_HEADLESS_APP:-ON}

usage() {
  cat <<EOF
Usage:
  sudo bash $0 <command>

Commands:
  build       Build backend and headless_app
  deploy      Install binaries, config templates, and systemd units
  stop        Stop services; force-kill stuck processes
  start       Start services
  restart     Stop, start, and show status
  redeploy    Build, stop old services, deploy, start, and show status
  status      Show service status
  health      Run production health checks
  diag        Collect a diagnostics archive
  logs        Follow backend and headless logs
  os-info     Print OS and toolchain information

Environment overrides:
  INSTALL_DIR=/opt/split-headless
  SYSTEMD_DIR=/etc/systemd/system
  BUILD_TYPE=Release
EOF
}

require_root_for_service() {
  if [[ "${EUID:-$(id -u)}" -ne 0 ]]; then
    echo "This command manages systemd. Please run with sudo." >&2
    exit 1
  fi
}

build_all() {
  cd "$PROJECT_ROOT"
  ./build_linux.sh "$BUILD_TYPE" "$BUILD_HEADLESS_APP"
}

deploy_all() {
  require_root_for_service
  "$SCRIPT_DIR/deploy_h618.sh" "$INSTALL_DIR" "$SYSTEMD_DIR"
}

force_stop_one() {
  local service="$1"
  local process_name="$2"
  systemctl reset-failed "$service" >/dev/null 2>&1 || true
  systemctl stop "$service" >/dev/null 2>&1 &
  local stop_pid=$!
  local waited=0
  while kill -0 "$stop_pid" >/dev/null 2>&1; do
    if [[ "$waited" -ge 6 ]]; then
      echo "Service stop is still waiting; force-killing $service / $process_name ..."
      systemctl kill -s SIGKILL "$service" >/dev/null 2>&1 || true
      pkill -9 -x "$process_name" >/dev/null 2>&1 || true
      break
    fi
    sleep 1
    waited=$((waited + 1))
  done
  wait "$stop_pid" >/dev/null 2>&1 || true
}

force_stop_all() {
  require_root_for_service
  force_stop_one "$HEADLESS_SERVICE" "headless_app"
  force_stop_one "$BACKEND_SERVICE" "backend"
}

start_all() {
  require_root_for_service
  systemctl daemon-reload
  systemctl unmask "$BACKEND_SERVICE" "$HEADLESS_SERVICE" >/dev/null 2>&1 || true
  systemctl enable "$BACKEND_SERVICE"
  systemctl enable "$HEADLESS_SERVICE"
  systemctl start "$BACKEND_SERVICE"
  systemctl start "$HEADLESS_SERVICE"
}

restart_all() {
  require_root_for_service
  force_stop_all
  start_all
}

show_status() {
  require_root_for_service
  systemctl status "$BACKEND_SERVICE" "$HEADLESS_SERVICE" --no-pager -l
}

show_logs() {
  require_root_for_service
  journalctl -u "$BACKEND_SERVICE" -u "$HEADLESS_SERVICE" -f
}

run_health() {
  require_root_for_service
  "$INSTALL_DIR/healthcheck_split_headless.sh"
}

collect_diag() {
  require_root_for_service
  "$INSTALL_DIR/collect_split_diagnostics.sh"
}

show_os_info() {
  echo "== OS =="
  if command -v lsb_release >/dev/null 2>&1; then
    lsb_release -a || true
  elif [[ -f /etc/os-release ]]; then
    cat /etc/os-release
  else
    uname -a
  fi
  echo
  echo "== Kernel =="
  uname -a
  echo
  echo "== Toolchain =="
  command -v cmake >/dev/null 2>&1 && cmake --version | head -n 1 || echo "cmake: not found"
  command -v c++ >/dev/null 2>&1 && c++ --version | head -n 1 || echo "c++: not found"
  command -v systemctl >/dev/null 2>&1 && systemctl --version | head -n 1 || echo "systemctl: not found"
}

case "${1:-}" in
  build)
    build_all
    ;;
  deploy)
    deploy_all
    ;;
  stop)
    force_stop_all
    ;;
  start)
    start_all
    ;;
  restart)
    restart_all
    show_status
    ;;
  redeploy)
    build_all
    force_stop_all
    deploy_all
    start_all
    show_status
    ;;
  status)
    show_status
    ;;
  health)
    run_health
    ;;
  diag)
    collect_diag
    ;;
  logs)
    show_logs
    ;;
  os-info)
    show_os_info
    ;;
  -h|--help|help|"")
    usage
    ;;
  *)
    echo "Unknown command: $1" >&2
    usage
    exit 2
    ;;
esac
