#!/bin/bash
set -e

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-build/linux-switch}"
IMAGE="devkitpro/devkita64:latest"

docker run --rm \
    -u "$(id -u):$(id -g)" \
    -v "$REPO_DIR:$REPO_DIR" \
    -w "$REPO_DIR" \
    -e HOME=/tmp \
    "$IMAGE" bash -lc "
        set -e
        export DEVKITPRO=/opt/devkitpro
        if [ ! -f $BUILD_DIR/build.ninja ]; then
            cmake -G Ninja -S . -B $BUILD_DIR \
                -DCMAKE_TOOLCHAIN_FILE=\$DEVKITPRO/cmake/Switch.cmake \
                -DCMAKE_BUILD_TYPE=Release \
                -DCMAKE_POLICY_VERSION_MINIMUM=3.5
        fi
        cmake --build $BUILD_DIR --target citra_switch_nro -j\$(nproc)
    "

echo
ls -la "$REPO_DIR/$BUILD_DIR/src/citra_switch/"*.nro
