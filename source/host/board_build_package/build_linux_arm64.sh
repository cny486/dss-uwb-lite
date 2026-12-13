#!/usr/bin/env bash
set -euo pipefail

# ARM64 Linux build script.
#
# Native usage on ARM64 board:
#   ./build_linux_arm64.sh [Release|Debug] [ON|OFF]
#
# Cross-compile usage on x86 host (backend only is the safest default):
#   CROSS_COMPILE=aarch64-linux-gnu- ./build_linux_arm64.sh Release OFF
#
# Notes:
# - BUILD_HEADLESS_APP=ON requires ARM64 Qt development environment.
# - Native ARM64 build is preferred for H618 deployment.

BUILD_TYPE=${1:-Release}
BUILD_HEADLESS_APP=${2:-OFF}
ROOT_DIR=$(cd "$(dirname "$0")" && pwd)
BUILD_DIR="$ROOT_DIR/build-linux-arm64"
HOST_ARCH=$(uname -m)
TARGET_ARCH="aarch64"
CROSS_PREFIX=${CROSS_COMPILE:-}
JOBS=${JOBS:-}

case "$BUILD_TYPE" in
  Release|Debug) ;;
  *)
    echo "Unsupported build type: $BUILD_TYPE" >&2
    echo "Usage: $0 [Release|Debug] [ON|OFF]" >&2
    exit 2
    ;;
esac

case "$BUILD_HEADLESS_APP" in
  ON|OFF) ;;
  *)
    echo "BUILD_HEADLESS_APP must be ON or OFF" >&2
    echo "Usage: $0 [Release|Debug] [ON|OFF]" >&2
    exit 2
    ;;
esac

mkdir -p "$BUILD_DIR"

if [[ -z "$JOBS" ]]; then
  if [[ "$HOST_ARCH" == "aarch64" || "$HOST_ARCH" == "arm64" ]]; then
    JOBS=2
  else
    JOBS=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
  fi
fi

CMAKE_ARGS=(
  -DCMAKE_BUILD_TYPE="$BUILD_TYPE"
  -DBUILD_HEADLESS_APP="$BUILD_HEADLESS_APP"
)

if [[ "$HOST_ARCH" == "aarch64" || "$HOST_ARCH" == "arm64" ]]; then
  echo "Detected native ARM64 host: $HOST_ARCH"
else
  if [[ -z "$CROSS_PREFIX" ]]; then
    if command -v aarch64-linux-gnu-gcc >/dev/null 2>&1 && command -v aarch64-linux-gnu-g++ >/dev/null 2>&1; then
      CROSS_PREFIX="aarch64-linux-gnu-"
    else
      echo "Current host is $HOST_ARCH, not ARM64." >&2
      echo "Run this script on the ARM64 board, or install an aarch64 cross toolchain and set CROSS_COMPILE=aarch64-linux-gnu-." >&2
      exit 3
    fi
  fi

  if [[ "$BUILD_HEADLESS_APP" == "ON" ]]; then
    echo "Cross-compiling headless_app requires ARM64 Qt libraries/sysroot." >&2
    echo "If you do not already have an ARM64 Qt toolchain configured, use BUILD_HEADLESS_APP=OFF or build natively on the board." >&2
  fi

  echo "Using cross toolchain prefix: $CROSS_PREFIX"
  CMAKE_ARGS+=(
    -DCMAKE_SYSTEM_NAME=Linux
    -DCMAKE_SYSTEM_PROCESSOR="$TARGET_ARCH"
    -DCMAKE_C_COMPILER="${CROSS_PREFIX}gcc"
    -DCMAKE_CXX_COMPILER="${CROSS_PREFIX}g++"
  )
fi

echo "Using build parallelism: $JOBS"

cmake -S "$ROOT_DIR" -B "$BUILD_DIR" "${CMAKE_ARGS[@]}"
cmake --build "$BUILD_DIR" --config "$BUILD_TYPE" -j"$JOBS"

echo
if [[ -x "$BUILD_DIR/bin/backend" ]]; then
  echo "Binary output: $BUILD_DIR/bin/backend"
  if command -v file >/dev/null 2>&1; then
    file "$BUILD_DIR/bin/backend"
  fi
fi

if [[ "$BUILD_HEADLESS_APP" == "ON" && -x "$BUILD_DIR/bin/headless_app" ]]; then
  echo "Binary output: $BUILD_DIR/bin/headless_app"
  if command -v file >/dev/null 2>&1; then
    file "$BUILD_DIR/bin/headless_app"
  fi
fi