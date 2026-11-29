#!/bin/sh
# Builds FrameGrab on ARM64 Linux and runs the offline tests. The finished program is in dist/.
#   sh build.sh          build and test
#   sh build.sh notest   build only
set -e
cd "$(dirname "$0")"
# The program's own source stays plain ASCII (use \u escapes): a Windows editor once turned its dots into mojibake.
if LC_ALL=C grep -rnP '[^\x00-\x7F]' src/; then
  echo "src/ has non-ASCII text (above). Use \u escapes." >&2
  exit 1
fi
sh deps.sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
[ "${1:-}" = notest ] && exit 0
dist/test_core
mkdir -p build/pictures
dist/test_pictures build/pictures
# On the GPU (a software one on the build machine). Under gdb where it's there, so a driver crash leaves a backtrace.
if command -v gdb >/dev/null 2>&1; then
  gdb -q -batch -return-child-result -ex run -ex bt --args dist/test_motion build/pictures
else
  dist/test_motion build/pictures
fi
