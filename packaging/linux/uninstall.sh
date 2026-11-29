#!/bin/sh
# Removes FrameGrab from your home folder and your Steam library. Your settings stay unless you add --purge.
# The USB permission rule, if you added one, stays too (it's harmless); remove it with:  sh allow-usb.sh --remove
set -eu

DATA=$HOME/.local/share/FrameGrab
APP=$DATA/app
PURGE=0
for a in "$@"; do
  [ "$a" = --purge ] && PURGE=1
done

pkill -x framegrab 2>/dev/null || true
if [ -f "$APP/steam-shortcut.py" ]; then
  env -u LD_LIBRARY_PATH python3 -I "$APP/steam-shortcut.py" remove FrameGrab >/dev/null 2>&1 &&
    echo "Taken out of the Steam library." || echo "Steam wasn't reachable: remove FrameGrab from the library by hand."
fi
rm -f "$HOME/.local/share/applications/framegrab.desktop"
rm -rf "$APP"
[ "$PURGE" = 1 ] && rm -rf "$DATA"
echo "FrameGrab is removed."
