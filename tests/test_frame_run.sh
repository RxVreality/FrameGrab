#!/bin/sh
# Installs the packed Frame download into a throwaway home folder, the way a person would, and runs the installed
# program against a simulated SteamVR (tests/fake_steamvr.cpp). It shows the program starts on this CPU, finds what it
# needs, places and draws the screen, plays the test picture at full speed and answers the panel's buttons. It can't
# show how the real SteamVR or a real capture card behaves.
# Usage: tests/test_frame_run.sh <FrameGrab-*-linux-arm64.tar.gz> <folder for pictures and logs>
set -u

TAR=$(readlink -f "$1")
mkdir -p "$2"
OUT=$(readlink -f "$2")
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

fails=0
pass() { echo "ok    $1"; }
fail() { echo "FAIL  $1"; fails=$((fails + 1)); }
expect() { if eval "$2"; then pass "$1"; else fail "$1"; fi; }

export HOME="$WORK/home"
RUNTIME="$WORK/steamvr"
export FRAMEGRAB_STEAMVR="$RUNTIME"
export FAKE_STEAMVR_LOG="$OUT/steamvr.log"
export FAKE_STEAMVR_SHOTS="$OUT"
unset XDG_CONFIG_HOME XDG_DATA_HOME
rm -f "$FAKE_STEAMVR_LOG"
APP="$HOME/.local/share/FrameGrab/app"
DATA="$HOME/.local/share/FrameGrab"

mkdir -p "$RUNTIME/bin/linuxarm64" "$HOME/.config/openvr" "$WORK/unpack" "$WORK/config" "$WORK/logs"
cp "$ROOT/dist/fake_steamvr/vrclient.so" "$RUNTIME/bin/linuxarm64/"
cat > "$HOME/.config/openvr/openvrpaths.vrpath" <<EOF
{"config":["$WORK/config"],"external_drivers":null,"jsonid":"vrpathreg","log":["$WORK/logs"],"runtime":["$RUNTIME"],"version":1}
EOF
tar xzf "$TAR" -C "$WORK/unpack"

# On a Frame this uses the headset's own OpenVR loader, which reads the file above. Anywhere else there's only the SDK's
# copy, which ignores that file (it looks in /data/work) but listens to these.
if [ ! -e /opt/steamvr/bin/linuxarm64/libopenvr_api.so ]; then
  export LD_LIBRARY_PATH="$ROOT/dist"
  export VR_OVERRIDE="$RUNTIME" VR_CONFIG_PATH="$WORK/config" VR_LOG_PATH="$WORK/logs"
fi

echo "--- installing"
sh "$WORK/unpack/FrameGrab/install.sh" --no-usb </dev/null
expect "install.sh finishes without an error" "[ $? -eq 0 ]"
expect "the program is installed and can run" "[ -x '$APP/framegrab' ] && '$APP/framegrab' --version | grep -q FrameGrab"
expect "the fonts are installed" "[ -f '$APP/fonts/Barlow-Regular.ttf' ] && [ -f '$APP/fonts/Barlow-SemiBold.ttf' ]"
expect "the controller bindings are installed and named in the manifest" "[ -f '$APP/input/actions.json' ] && [ -f '$APP/input/bindings_frame_controller.json' ] && grep -q '$APP/input/actions.json' '$APP/framegrab.vrmanifest'"
expect "the + menu entry is installed" "grep -q 'Exec=$APP/open-framegrab.sh' '$HOME/.local/share/applications/framegrab.desktop'"
expect "no placeholder is left in the manifest" "! grep -q '@APP@' '$APP/framegrab.vrmanifest'"
expect "the manifest was added to SteamVR" "grep -q 'AddApplicationManifest $APP/framegrab.vrmanifest' '$FAKE_STEAMVR_LOG'"

echo "--- probe with no card"
"$APP/framegrab" --probe --seconds 1 > "$OUT/probe-none.txt" 2>&1
code=$?
cat "$OUT/probe-none.txt"
expect "the probe says there's no card (exit $code)" "[ $code -eq 3 ] && grep -q 'result: NO_DEVICE' '$OUT/probe-none.txt'"

echo "--- probe with the test picture"
"$APP/framegrab" --probe --device test --seconds 3 --png "$OUT/probe-test.png" > "$OUT/probe-test.txt" 2>&1
code=$?
cat "$OUT/probe-test.txt"
expect "the probe streams the test picture (exit $code)" "[ $code -eq 0 ] && grep -q 'result: OK' '$OUT/probe-test.txt'"
expect "and saves a picture" "[ -s '$OUT/probe-test.png' ]"

echo "--- the screen"
: > "$FAKE_STEAMVR_LOG"
FAKE_STEAMVR_SCENARIO=screen timeout 90 "$APP/framegrab" 2>"$OUT/stderr-screen.txt"
code=$?
cat "$FAKE_STEAMVR_LOG"
cp "$FAKE_STEAMVR_LOG" "$OUT/screen.log"
cp "$DATA/framegrab.log" "$OUT/framegrab-screen.log" 2>/dev/null
expect "the program ran and quit cleanly (exit $code)" "[ $code -eq 0 ]"
expect "every check inside the run passed" "grep -q 'RESULT PASS' '$FAKE_STEAMVR_LOG'"
expect "the settings were saved" "grep -q 'curved = no' '$DATA/settings.txt' && grep -q 'test_picture = yes' '$DATA/settings.txt'"
expect "with Sharpen pressed twice: off" "grep -q 'sharpen = off' '$DATA/settings.txt'"
expect "the GPU could sharpen" "grep -q 'sharpening ready' '$OUT/framegrab-screen.log'"
cp "$DATA/settings.txt" "$OUT/settings.txt" 2>/dev/null

echo "--- updating over the top"
sh "$WORK/unpack/FrameGrab/install.sh" --no-usb </dev/null >/dev/null
expect "installing again works" "[ $? -eq 0 ]"
expect "installing again keeps the settings" "grep -q 'curved = no' '$DATA/settings.txt'"

echo "--- removing"
: > "$FAKE_STEAMVR_LOG"
sh "$APP/uninstall.sh"
expect "uninstall.sh finishes without an error" "[ $? -eq 0 ]"
expect "the manifest was removed from SteamVR" "grep -q 'RemoveApplicationManifest $APP/framegrab.vrmanifest' '$FAKE_STEAMVR_LOG'"
expect "the program's gone" "[ ! -e '$APP' ]"
expect "the + menu entry's gone" "[ ! -e '$HOME/.local/share/applications/framegrab.desktop' ]"
expect "settings stay by default" "[ -f '$DATA/settings.txt' ]"
sh "$WORK/unpack/FrameGrab/install.sh" --no-usb </dev/null >/dev/null
sh "$APP/uninstall.sh" --purge >/dev/null
expect "--purge removes the settings too" "[ ! -e '$DATA' ]"

echo "--- pictures"
ls "$OUT"/*.png 2>/dev/null

if [ "$fails" -ne 0 ]; then
  echo "FAILED: $fails"
  exit 1
fi
echo "PASSED"
