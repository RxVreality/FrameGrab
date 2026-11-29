#!/bin/sh
# Installs the packed Frame download into a throwaway home folder, the way a person would, puts it in a pretend Steam
# library (tests/fake_steam.py), then runs the installed FrameGrab in a real X window (Xvfb, with Mesa's software
# Vulkan) and drives it with a pretend mouse (xdotool). First as a person starts it, with no card: the message stays up
# and there's no test picture to switch to, even with an old settings file that asked for one. Then started with
# --test-picture (this machine has no card; nobody else ever sees that picture): the gear, the settings panel, Picture,
# closing the panel, Sharpen, Quit. Screenshots of the whole screen go to the output folder. It can't show what
# gamescope on the Frame does with the window, or a real capture card.
# Usage: tests/test_frame_run.sh <FrameGrab-*-linux-arm64.tar.gz> <folder for pictures and logs>
set -u

TAR=$(readlink -f "$1")
mkdir -p "$2"
OUT=$(readlink -f "$2")
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
WORK=$(mktemp -d)
PIDS=""
cleanup() {
  for p in $PIDS; do kill "$p" 2>/dev/null; done
  rm -rf "$WORK"
}
trap cleanup EXIT

fails=0
pass() { echo "ok    $1"; }
fail() { echo "FAIL  $1"; fails=$((fails + 1)); }
expect() { if eval "$2"; then pass "$1"; else fail "$1"; fi; }

export HOME="$WORK/home"
unset XDG_CONFIG_HOME XDG_DATA_HOME
mkdir -p "$HOME" "$WORK/unpack"
APP="$HOME/.local/share/FrameGrab/app"
DATA="$HOME/.local/share/FrameGrab"
LOG="$DATA/framegrab.log"
tar xzf "$TAR" -C "$WORK/unpack"

echo "--- installing, with a pretend Steam"
export STEAM_CEF_PORT=18080
python3 "$ROOT/tests/fake_steam.py" "$STEAM_CEF_PORT" "$OUT/steam.log" &
PIDS="$PIDS $!"
sleep 1
sh "$WORK/unpack/FrameGrab/install.sh" > "$OUT/install.txt" 2>&1
code=$?
cat "$OUT/install.txt"
expect "install.sh finishes without an error (exit $code)" "[ $code -eq 0 ]"
expect "the program is installed and can run" "'$APP/framegrab' --version | grep -q FrameGrab"
expect "the fonts are installed" "[ -f '$APP/fonts/Barlow-Regular.ttf' ] && [ -f '$APP/fonts/Barlow-SemiBold.ttf' ]"
expect "the + menu entry is installed" "grep -q 'Exec=$APP/open-framegrab.sh' '$HOME/.local/share/applications/framegrab.desktop'"
expect "it asked Steam to add the library shortcut, running open-framegrab.sh" "grep -q 'AddShortcut' '$OUT/steam.log' && grep -q '$APP/open-framegrab.sh' '$OUT/steam.log'"
expect "and to give it a 1080p window" "grep -q 'SetAppResolutionOverride(3123456789, \"1920x1080\")' '$OUT/steam.log'"
expect "and to give it its icon and its four library pictures" "grep -q 'SetShortcutIcon(3123456789, \"$APP/framegrab.png\")' '$OUT/steam.log' && [ \$(grep -c 'SetCustomArtworkForApp(3123456789, ' '$OUT/steam.log') -eq 4 ]"
expect "and says it's in the library" "grep -q 'in your Steam library' '$OUT/install.txt'"

echo "--- probe with no card"
"$APP/framegrab" --probe --seconds 1 > "$OUT/probe-none.txt" 2>&1
code=$?
expect "the probe says there's no card (exit $code)" "[ $code -eq 3 ] && grep -q 'result: NO_DEVICE' '$OUT/probe-none.txt'"

echo "--- the window"
Xvfb :77 -screen 0 1920x1080x24 -nolisten tcp >/dev/null 2>&1 &
PIDS="$PIDS $!"
export DISPLAY=:77 SDL_VIDEODRIVER=x11
sleep 2
shot() { import -window root "$OUT/$1.png" 2>/dev/null; }
px() { convert "$OUT/$1.png" -format "%[fx:int(255*p{$2,$3}.r+0.5)],%[fx:int(255*p{$2,$3}.g+0.5)],%[fx:int(255*p{$2,$3}.b+0.5)]" info: 2>/dev/null; }
near() {  # near "r,g,b" r g b tolerance
  echo "$1" | awk -F, -v r="$2" -v g="$3" -v b="$4" -v t="$5" '{ d=($1-r)^2+($2-g)^2+($3-b)^2; exit !(d <= t*t*3) }'
}
click() {
  xdotool mousemove "$1" "$2"
  sleep 0.6
  xdotool click 1
  sleep 0.8
}
# How strong the edges are where the test picture's bars and ramp meet the background (nothing moves there).
edges() { convert "$OUT/$1.png" -crop 1400x130+260+590 +repage -colorspace gray -edge 1 -format "%[fx:mean]" info: 2>/dev/null; }
# Rows in the panel (src/panel.cpp), centred in the right half. Six rows in a 1080-high window are 98 px tall and
# 112 apart from 336 down: Picture, Sharpen, Picture from, Sound, Smooth motion, Quit.
ROWX=1440
PICTURE_Y=385
SHARPEN_Y=497
SOURCE_Y=610
SMOOTH_Y=834
QUIT_Y=947
# Starts FrameGrab the way the library shortcut does, with any extra words given, and waits for its window.
start() {
  rm -f "$LOG"
  "$APP/open-framegrab.sh" "$@" 2>>"$OUT/stderr-window.txt" &
  APPPID=$!
  PIDS="$PIDS $APPPID"
  for i in $(seq 1 100); do
    grep -q 'window: ' "$LOG" 2>/dev/null && grep -q 'GPU: ' "$LOG" 2>/dev/null && break
    sleep 0.2
  done
}
# Waits for FrameGrab to close by itself and gives back its exit code.
ended() {
  for i in $(seq 1 50); do
    kill -0 "$APPPID" 2>/dev/null || break
    sleep 0.1
  done
  wait "$APPPID"
}

echo "--- as a person starts it, with no card and settings saved while an old version showed its test picture"
mkdir -p "$DATA"
printf 'sharpen = off\ntest_picture = yes\n' > "$DATA/settings.txt"
start
expect "the window opens on the GPU" "grep -q 'window: 1920x1080' '$LOG'"
expect "and the GPU can sharpen" "grep -q 'sharpening ready' '$LOG'"
# The window's own icon is what the Frame's SteamVR dashboard shows for it (gamescope reads _NET_WM_ICON).
# SDL can make more than one X window with the name, so any of them carrying the icon counts.
icon_ok=no
for w in $(xdotool search --name '^FrameGrab$' 2>/dev/null); do
  xprop -id "$w" 32c _NET_WM_ICON 2>/dev/null | grep -q '= 256, 256, ' && icon_ok=yes
  echo "window $w: $(xprop -id "$w" 32c _NET_WM_ICON 2>&1 | head -1 | cut -c1-60)"
done
expect "the window carries FrameGrab's icon, 256x256" "grep -q 'window icon: 256x256' '$LOG' && [ $icon_ok = yes ]"
sleep 2
shot 00-start-old-settings
c=$(px 00-start-old-settings 100 1000)
expect "test_picture = yes from an old version doesn't bring a test picture back ($c)" "near '$c' 11 12 17 8 && ! grep -q 'opening Test picture' '$LOG'"
click 1836 84
click $ROWX $SOURCE_Y
sleep 3
shot 00b-picture-from-no-card
c=$(px 00b-picture-from-no-card 100 1000)
expect "with no card, Picture from has no test picture to switch to ($c)" "grep -q 'button: source' '$LOG' && ! grep -q 'opening Test picture' '$LOG' && near '$c' 11 12 17 8 && kill -0 $APPPID"
click $ROWX $QUIT_Y
ended
code=$?
expect "Quit closes it (exit $code)" "[ $code -eq 0 ]"
expect "and the old test_picture line is gone from the settings" "! grep -q 'test_picture' '$DATA/settings.txt' && grep -q 'sharpen = off' '$DATA/settings.txt'"
cp "$LOG" "$OUT/framegrab-no-card.log"

echo "--- started with --test-picture, so there's a picture to press buttons over"
# Sharpening starts Off here: the build machine's GPU is software (lavapipe) and sharpens a 1080p frame in about 75 ms,
# so the frame-rate checks run without it. It's turned on further down and checked on the picture.
printf 'sharpen = off\n' > "$DATA/settings.txt"
start --test-picture
sleep 2
shot 01-start
c=$(px 01-start 100 1000)
expect "with no card the window shows the plug-in message ($c)" "near '$c' 11 12 17 8"

click 1836 84
shot 02-settings
c=$(px 02-settings 1500 1000)
expect "the gear opens the settings over the right half ($c)" "grep -q 'button: gear' '$LOG' && near '$c' 18 20 26 10"

click $ROWX $SOURCE_Y
sleep 3
shot 03-test-picture-with-settings
c=$(px 03-test-picture-with-settings 343 320)
expect "Picture from switches to the test picture, seen beside the panel ($c)" "grep -q 'opening Test picture' '$LOG' && near '$c' 191 191 191 8"

click $ROWX $PICTURE_Y
sleep 2
expect "Picture switches to 30 frames a second" "grep -q 'opening Test picture (test), 1920x1080 30 fps' '$LOG'"
shot 04-picture-30

# Smooth motion stays switched on from here. On a real GPU the checks below of the still bars and closing cleanly run
# with it working; a software GPU (this build machine) could never keep up, so there it must say so and carry on
# showing frames as they come. tests/test_motion.cpp checks its pictures on any GPU, the Frame's GPU its timing.
click $ROWX $SMOOTH_Y
sleep 4
expect "Smooth motion starts, or says this GPU can't run it" "grep -q 'smooth motion: started (on)' '$LOG' && grep -qE 'smooth motion: ready for 1920x1080|smooth motion: can.t run: it needs a real GPU' '$LOG'"
shot 04b-smooth

click 400 500
sleep 4  # long enough for the gear to fade too
shot 05-test-picture
c=$(px 05-test-picture 1373 450)
g=$(px 05-test-picture 343 320)
expect "a press beside the panel closes it, and the whole picture shows (red $c, grey $g)" "near '$c' 191 0 0 10 && near '$g' 191 191 191 8"

# Sharpen: Off -> Light -> Medium, then the same picture again with the panel closed.
click 1836 84
click $ROWX $SHARPEN_Y
click $ROWX $SHARPEN_Y
click 400 500
sleep 4
shot 06-sharpen-medium
e0=$(edges 05-test-picture)
e1=$(edges 06-sharpen-medium)
g=$(px 06-sharpen-medium 343 320)
expect "Sharpen at Medium gives the picture's edges more contrast than Off ($e0 -> $e1)" "grep -q 'sharpen: Medium' '$LOG' && awk -v a='${e0:-0}' -v b='${e1:-0}' 'BEGIN { exit !(a > 0 && b > a * 1.03) }'"
expect "and leaves flat colour as it was (grey $g)" "near '$g' 191 191 191 8"

click 1836 84
click $ROWX $QUIT_Y
ended
code=$?
expect "Quit closes it cleanly (exit $code)" "[ $code -eq 0 ]"
n=$(sed -n 's/.*closing after \([0-9]*\) presents.*/\1/p' "$LOG" | tail -1)
expect "it drew the picture as it came (${n:-0} presents)" "[ ${n:-0} -gt 150 ]"
expect "the settings were saved, and the test picture wasn't" "! grep -q 'test_picture' '$DATA/settings.txt' && grep -q 'smooth = on' '$DATA/settings.txt' && grep -q 'sharpen = medium' '$DATA/settings.txt'"
expect "smooth motion gave up only for want of a real GPU" "! grep 'smooth motion: can.t run' '$LOG' | grep -qv 'real GPU'"
cp "$LOG" "$OUT/framegrab.log"

echo "--- a second copy while one runs"
"$APP/framegrab" >/dev/null 2>&1 &
FIRST=$!
PIDS="$PIDS $FIRST"
sleep 3
"$APP/framegrab" > "$OUT/second.txt" 2>&1
code=$?
expect "a second copy leaves at once (exit $code)" "[ $code -eq 0 ] && grep -q 'already running' '$OUT/second.txt'"
kill "$FIRST" 2>/dev/null
wait "$FIRST" 2>/dev/null

echo "--- updating over the top, then removing"
sh "$WORK/unpack/FrameGrab/install.sh" >/dev/null 2>&1
expect "installing again works and keeps the settings" "[ $? -eq 0 ] && grep -q 'sharpen = medium' '$DATA/settings.txt'"
sh "$APP/uninstall.sh" > "$OUT/uninstall.txt" 2>&1
expect "uninstall.sh finishes without an error" "[ $? -eq 0 ]"
expect "it took the shortcut out of the library" "grep -q 'RemoveShortcut' '$OUT/steam.log'"
expect "the program's gone" "[ ! -e '$APP' ]"
expect "the + menu entry's gone" "[ ! -e '$HOME/.local/share/applications/framegrab.desktop' ]"
expect "settings stay by default" "[ -f '$DATA/settings.txt' ]"

echo "--- pictures"
ls "$OUT"/*.png 2>/dev/null

if [ "$fails" -ne 0 ]; then
  echo "FAILED: $fails"
  exit 1
fi
echo "PASSED"
