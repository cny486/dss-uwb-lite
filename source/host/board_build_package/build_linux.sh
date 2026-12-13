#!/usr/bin/env bash
set -euo pipefail

# Linux build script for board-side backend and optional headless target
# Usage: ./build_linux.sh [Release|Debug] [HEADLESS_ON|OFF]

BUILD_TYPE=${1:-Release}
BUILD_HEADLESS_APP=${2:-OFF}
BUILD_JOBS=${BUILD_JOBS:-1}
ROOT_DIR=$(cd "$(dirname "$0")" && pwd)
BUILD_DIR="$ROOT_DIR/build-linux"

mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"

cmake -DCMAKE_BUILD_TYPE=$BUILD_TYPE -DBUILD_HEADLESS_APP=$BUILD_HEADLESS_APP "$ROOT_DIR"
cmake --build . --config $BUILD_TYPE -j "$BUILD_JOBS"

echo
echo "Binary output: $BUILD_DIR/bin/backend"
if [ "$BUILD_HEADLESS_APP" = "ON" ]; then
	echo "Binary output: $BUILD_DIR/bin/headless_app"
fi
