#!/bin/sh
# Installs FrameGrab on a Steam Frame, in your home folder, and puts it in your Steam library. Run it from the
# unpacked folder, as your normal user. Start FrameGrab from the library: the Frame then shows it on its own virtual
# screen, with theater mode, distance and curvature.
#   sh install.sh              install and add it to the Steam library
#   sh install.sh --no-steam   install only (no library entry)
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
APP=$HOME/.local/share/FrameGrab/app
LAUNCHER=$HOME/.local/share/applications/framegrab.desktop
NAME=FrameGrab
STEAM=1
for a in "$@"; do
  [ "$a" = --no-steam ] && STEAM=0
done

die() {
  echo "$1" >&2
  exit 1
}

[ "$(id -u)" -ne 0 ] || die "Run this as your normal user, without sudo."
[ "$(uname -m)" = aarch64 ] || die "This is the Steam Frame build (ARM64), and this machine is $(uname -m)."

# Close a running copy before replacing it.
pkill -x framegrab 2>/dev/null || true
tries=0
while pgrep -x framegrab >/dev/null 2>&1 && [ "$tries" -lt 30 ]; do
  sleep 0.1
  tries=$((tries + 1))
done

# FrameGrab 0.1 was a SteamVR overlay with an app manifest. Take that out of SteamVR with the old program, which knows
# how, before it's replaced.
if [ -f "$APP/framegrab.vrmanifest" ]; then
  "$APP/framegrab" --uninstall >/dev/null 2>&1 && echo "Took the old SteamVR overlay version out of SteamVR." || true
  rm -f "$APP/framegrab.vrmanifest"
fi
rm -rf "$APP/input"

mkdir -p "$APP" "$(dirname "$LAUNCHER")"
# New files go in beside the old ones and are renamed over them, so nothing is ever half written.
put() {
  cp "$HERE/$1" "$APP/$1.new"
  chmod "$2" "$APP/$1.new"
  mv -f "$APP/$1.new" "$APP/$1"
}
put framegrab 755
put open-framegrab.sh 755
put steam-shortcut.py 755
put allow-usb.sh 755
put uninstall.sh 755
put framegrab.png 644
put LICENSE 644
put THIRD_PARTY_NOTICES.md 644
rm -rf "$APP/fonts" "$APP/art"
cp -R "$HERE/fonts" "$HERE/art" "$APP/"

sed "s|@APP@|$APP|g" "$HERE/framegrab.desktop.in" > "$LAUNCHER.new"
chmod 644 "$LAUNCHER.new"
mv -f "$LAUNCHER.new" "$LAUNCHER"
echo "FrameGrab is installed in $APP"

if [ "$STEAM" = 1 ]; then
  if APPID=$(env -u LD_LIBRARY_PATH python3 -I "$APP/steam-shortcut.py" add "$NAME" "$APP/open-framegrab.sh" "$APP" 2>/dev/null); then
    echo "It's in your Steam library as \"$NAME\"."
    # The window gamescope gives it: 1080p, not its default 720p.
    env -u LD_LIBRARY_PATH python3 -I "$APP/steam-shortcut.py" resolution "$APPID" 1920x1080 >/dev/null 2>&1 || true
    # Its icon and library pictures (a hand lifting a screen by its top edge), so it isn't a blank tile.
    env -u LD_LIBRARY_PATH python3 -I "$APP/steam-shortcut.py" art "$APPID" "$APP/framegrab.png" "$APP/art" \
      >/dev/null 2>&1 || echo "Steam didn't take FrameGrab's library pictures (it still works without them)."
    # 120 Hz for this one app, so a 60 fps console shows every frame exactly twice (no judder), and SteamVR's motion
    # smoothing off (it would invent frames in a video).
    VRCMD=/opt/steamvr/bin/linuxarm64/vrcmd
    if [ -x "$VRCMD" ] && pgrep -x vrserver >/dev/null 2>&1; then
      env -u LD_LIBRARY_PATH timeout 20 "$VRCMD" --set-settings-int "steam.app.$APPID.preferredRefreshRate" 120 >/dev/null 2>&1 &&
        env -u LD_LIBRARY_PATH timeout 20 "$VRCMD" --set-settings-int "steam.app.$APPID.motionSmoothingOverride" 0 >/dev/null 2>&1 &&
        echo "SteamVR runs it at 120 Hz with motion smoothing off." ||
        echo "SteamVR's per-app settings weren't set (pick 120 Hz for FrameGrab in SteamVR's settings if 60 fps judders)."
    fi
  else
    echo "Steam wasn't reachable, so FrameGrab isn't in the library yet. Run this again with Steam running."
  fi
fi

if ! "$APP/allow-usb.sh" --check >/dev/null 2>&1; then
  echo
  echo "One more step for capture cards (once, needs your password):"
  echo "  sh $APP/allow-usb.sh"
fi
echo
echo "To start: Steam library, FrameGrab. Point a controller at the window and press the gear for settings."
