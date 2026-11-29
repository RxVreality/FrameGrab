#!/bin/sh
# Builds FrameGrab on ARM64 Linux and runs the offline tests. The finished program is in dist/.
#   sh build.sh          build and test
#   sh build.sh notest   build only
set -e
cd "$(dirname "$0")"
sh deps.sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
[ "${1:-}" = notest ] && exit 0
dist/test_core
mkdir -p build/pictures
dist/test_pictures build/pictures
