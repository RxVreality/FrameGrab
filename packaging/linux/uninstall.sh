#!/bin/sh
# Removes FrameGrab from your home folder. Your settings stay unless you add --purge.
# The USB permission rule stays too (it's harmless); remove it with:  sh allow-usb.sh --remove
set -eu

DATA=$HOME/.local/share/FrameGrab
APP=$DATA/app
PURGE=0
for a in "$@"; do
  [ "$a" = --purge ] && PURGE=1
done

pkill -x framegrab 2>/dev/null || true
[ -x "$APP/framegrab" ] && "$APP/framegrab" --uninstall >/dev/null 2>&1 || true
rm -f "$HOME/.local/share/applications/framegrab.desktop"
rm -rf "$APP"
[ "$PURGE" = 1 ] && rm -rf "$DATA"
echo "FrameGrab is removed."
