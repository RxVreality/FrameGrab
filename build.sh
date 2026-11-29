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
# On the GPU (a software one on the build machine). If it crashes, once more under gdb for a backtrace.
set +e
dist/test_motion build/pictures
code=$?
set -e
if [ "$code" -gt 128 ] && command -v gdb >/dev/null 2>&1; then
  echo "test_motion crashed (signal $((code - 128))); again under gdb for a backtrace:"
  gdb -q -batch -ex run -ex bt --args dist/test_motion build/pictures || true
fi
[ "$code" -eq 0 ] || exit "$code"
dist/test_sharpen build/pictures
