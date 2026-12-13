#!/usr/bin/env bash
set -euo pipefail

# WSL cross-build script for ARM64 Linux targets.
#
# Typical usage:
#   ./build_wsl_cross_arm64.sh Release OFF
#   SYSROOT=/opt/h618-sysroot QT_CMAKE_DIR=/opt/h618-sysroot/usr/lib/aarch64-linux-gnu/cmake/Qt5 ./build_wsl_cross_arm64.sh Release ON
#
# Optional deploy after build:
#   DEPLOY_HOST=192.168.137.201 DEPLOY_USER=root DEPLOY_PATH=/opt/split-headless ./build_wsl_cross_arm64.sh Release OFF

BUILD_TYPE=${1:-Release}
BUILD_HEADLESS_APP=${2:-OFF}
ROOT_DIR=$(cd "$(dirname "$0")" && pwd)
BUILD_DIR="$ROOT_DIR/build-linux-arm64-cross"
JOBS=${JOBS:-}

TOOLCHAIN_PREFIX=${TOOLCHAIN_PREFIX:-aarch64-linux-gnu}
CC_BIN=${CC_BIN:-${TOOLCHAIN_PREFIX}-gcc}
CXX_BIN=${CXX_BIN:-${TOOLCHAIN_PREFIX}-g++}
STRIP_BIN=${STRIP_BIN:-${TOOLCHAIN_PREFIX}-strip}

SYSROOT=${SYSROOT:-}
QT_CMAKE_DIR=${QT_CMAKE_DIR:-}
DEPLOY_HOST=${DEPLOY_HOST:-}
DEPLOY_USER=${DEPLOY_USER:-root}
DEPLOY_PATH=${DEPLOY_PATH:-/opt/split-headless}

usage() {
  cat <<'EOF'
Usage:
  ./build_wsl_cross_arm64.sh [Release|Debug] [ON|OFF]

Arguments:
  arg1  Build type, default Release
  arg2  Build headless_app, ON or OFF, default OFF

Environment variables:
  TOOLCHAIN_PREFIX  Cross toolchain prefix, default aarch64-linux-gnu
  CC_BIN            Override C compiler executable
  CXX_BIN           Override C++ compiler executable
  STRIP_BIN         Override strip executable
  SYSROOT           ARM64 sysroot path, required for reliable headless_app cross-build
  QT_CMAKE_DIR      ARM64 Qt cmake package dir, required when BUILD_HEADLESS_APP=ON
  DEPLOY_HOST       Optional board IP/hostname for scp deploy
  DEPLOY_USER       Optional board ssh user, default root
  DEPLOY_PATH       Optional remote install dir, default /opt/split-headless

Examples:
  ./build_wsl_cross_arm64.sh Release OFF
  SYSROOT=/opt/h618-sysroot QT_CMAKE_DIR=/opt/h618-sysroot/usr/lib/aarch64-linux-gnu/cmake/Qt5 ./build_wsl_cross_arm64.sh Release ON
  DEPLOY_HOST=192.168.137.201 DEPLOY_USER=UPDATE_SERVER_USER DEPLOY_PATH=/home/UPDATE_SERVER_USER/split-headless ./build_wsl_cross_arm64.sh Release OFF
EOF
}

require_command() {
  local cmd=$1
  if ! command -v "$cmd" >/dev/null 2>&1; then
    echo "Missing required command: $cmd" >&2
    exit 3
  fi
}

case "$BUILD_TYPE" in
  Release|Debug) ;;
  -h|--help)
    usage
    exit 0
    ;;
  *)
    echo "Unsupported build type: $BUILD_TYPE" >&2
    usage >&2
    exit 2
    ;;
esac

case "$BUILD_HEADLESS_APP" in
  ON|OFF) ;;
  *)
    echo "BUILD_HEADLESS_APP must be ON or OFF" >&2
    usage >&2
    exit 2
    ;;
esac

require_command cmake
require_command "$CC_BIN"
require_command "$CXX_BIN"
require_command file

if [[ -z "$JOBS" ]]; then
  JOBS=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
fi

if [[ "$BUILD_HEADLESS_APP" == "ON" ]]; then
  if [[ -z "$SYSROOT" ]]; then
    echo "SYSROOT is required when BUILD_HEADLESS_APP=ON" >&2
    exit 4
  fi
  if [[ -z "$QT_CMAKE_DIR" ]]; then
    echo "QT_CMAKE_DIR is required when BUILD_HEADLESS_APP=ON" >&2
    exit 4
  fi
fi

if [[ -n "$SYSROOT" && ! -d "$SYSROOT" ]]; then
  echo "SYSROOT does not exist: $SYSROOT" >&2
  exit 4
fi

if [[ -n "$QT_CMAKE_DIR" && ! -d "$QT_CMAKE_DIR" ]]; then
  echo "QT_CMAKE_DIR does not exist: $QT_CMAKE_DIR" >&2
  exit 4
fi

mkdir -p "$BUILD_DIR"

CMAKE_ARGS=(
  -S "$ROOT_DIR"
  -B "$BUILD_DIR"
  -DCMAKE_BUILD_TYPE="$BUILD_TYPE"
  -DBUILD_HEADLESS_APP="$BUILD_HEADLESS_APP"
  -DCMAKE_SYSTEM_NAME=Linux
  -DCMAKE_SYSTEM_PROCESSOR=aarch64
  -DCMAKE_C_COMPILER="$CC_BIN"
  -DCMAKE_CXX_COMPILER="$CXX_BIN"
)

if [[ -n "$SYSROOT" ]]; then
  CMAKE_ARGS+=(
    -DCMAKE_SYSROOT="$SYSROOT"
    -DCMAKE_FIND_ROOT_PATH="$SYSROOT"
    -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER
    -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY
    -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY
    -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY
  )
fi

if [[ -n "$QT_CMAKE_DIR" ]]; then
  CMAKE_ARGS+=(
    -DCMAKE_PREFIX_PATH="$QT_CMAKE_DIR"
    -DQt5_DIR="$QT_CMAKE_DIR"
  )
fi

echo "==> Configuring ARM64 cross build"
cmake "${CMAKE_ARGS[@]}"

echo "==> Building"
echo "==> Using build parallelism: $JOBS"
cmake --build "$BUILD_DIR" --config "$BUILD_TYPE" -j"$JOBS"

BACKEND_BIN="$BUILD_DIR/bin/backend"
HEADLESS_BIN="$BUILD_DIR/bin/headless_app"

if [[ -x "$BACKEND_BIN" ]]; then
  echo
  echo "==> backend"
  file "$BACKEND_BIN"
  if command -v "$STRIP_BIN" >/dev/null 2>&1; then
    cp "$BACKEND_BIN" "$BACKEND_BIN.unstripped"
    "$STRIP_BIN" "$BACKEND_BIN" || true
  fi
fi

if [[ "$BUILD_HEADLESS_APP" == "ON" && -x "$HEADLESS_BIN" ]]; then
  echo
  echo "==> headless_app"
  file "$HEADLESS_BIN"
  if command -v "$STRIP_BIN" >/dev/null 2>&1; then
    cp "$HEADLESS_BIN" "$HEADLESS_BIN.unstripped"
    "$STRIP_BIN" "$HEADLESS_BIN" || true
  fi
fi

if [[ -n "$DEPLOY_HOST" ]]; then
  require_command ssh
  require_command scp
  echo
  echo "==> Deploying to ${DEPLOY_USER}@${DEPLOY_HOST}:${DEPLOY_PATH}"
  ssh "${DEPLOY_USER}@${DEPLOY_HOST}" "mkdir -p '${DEPLOY_PATH}' '${DEPLOY_PATH}/logs/headless'"
  scp "$BACKEND_BIN" "${DEPLOY_USER}@${DEPLOY_HOST}:${DEPLOY_PATH}/backend"
  if [[ "$BUILD_HEADLESS_APP" == "ON" && -x "$HEADLESS_BIN" ]]; then
    scp "$HEADLESS_BIN" "${DEPLOY_USER}@${DEPLOY_HOST}:${DEPLOY_PATH}/headless_app"
  fi
  scp "$ROOT_DIR/linux/split-headless.ini" "${DEPLOY_USER}@${DEPLOY_HOST}:${DEPLOY_PATH}/split-headless.ini"
  scp "$ROOT_DIR/linux/split-headless.env" "${DEPLOY_USER}@${DEPLOY_HOST}:${DEPLOY_PATH}/split-headless.env"
fi

echo
echo "Build output: $BUILD_DIR"
echo "Done."