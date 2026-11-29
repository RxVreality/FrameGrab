#!/bin/sh
# Installs FrameGrab on a Steam Frame, in your home folder. Run it from the unpacked folder, as your normal user.
# Capture cards also need the one-time USB permission step (allow-usb.sh), which needs your password once;
# this script offers to run it when it can ask you, and says how otherwise.
#   sh install.sh             install, and offer the USB step
#   sh install.sh --no-usb    install only (installers that can't ask questions use this)
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
APP=$HOME/.local/share/FrameGrab/app
LAUNCHER=$HOME/.local/share/applications/framegrab.desktop
STEAMVR=${FRAMEGRAB_STEAMVR:-/opt/steamvr}
ASK_USB=1
for a in "$@"; do
  [ "$a" = --no-usb ] && ASK_USB=0
done

die() {
  echo "$1" >&2
  exit 1
}

[ "$(id -u)" -ne 0 ] || die "Run this as your normal user, without sudo."
[ "$(uname -m)" = aarch64 ] || die "This is the Steam Frame build (ARM64), and this machine is $(uname -m)."
[ -d "$STEAMVR" ] || die "SteamVR wasn't found in $STEAMVR. Is this a Steam Frame?"

# Close a running copy before replacing it.
pkill -x framegrab 2>/dev/null || true
tries=0
while pgrep -x framegrab >/dev/null 2>&1 && [ "$tries" -lt 30 ]; do
  sleep 0.1
  tries=$((tries + 1))
done

mkdir -p "$APP" "$(dirname "$LAUNCHER")"
# New files go in beside the old ones and are renamed over them, so nothing is ever half written.
put() {
  cp "$HERE/$1" "$APP/$1.new"
  chmod "$2" "$APP/$1.new"
  mv -f "$APP/$1.new" "$APP/$1"
}
put framegrab 755
put open-framegrab.sh 755
put allow-usb.sh 755
put uninstall.sh 755
put framegrab.png 644
put LICENSE 644
put THIRD_PARTY_NOTICES.md 644
rm -rf "$APP/fonts" "$APP/input"
cp -R "$HERE/fonts" "$HERE/input" "$APP/"

# Both name the install folder in full: SteamVR and the dashboard start the program from somewhere else.
sed "s|@APP@|$APP|g" "$HERE/framegrab.vrmanifest.in" > "$APP/framegrab.vrmanifest"
sed "s|@APP@|$APP|g" "$HERE/framegrab.desktop.in" > "$LAUNCHER.new"
chmod 644 "$LAUNCHER.new"
mv -f "$LAUNCHER.new" "$LAUNCHER"

# Tell SteamVR about it, if SteamVR is running. Not fatal: the + menu entry works without it.
if "$APP/framegrab" --install >/dev/null 2>&1; then
  echo "SteamVR knows about FrameGrab."
else
  echo "SteamVR wasn't reachable, which is fine: FrameGrab is still in the dashboard's + menu."
fi

echo "FrameGrab is installed in $APP"
if "$APP/allow-usb.sh" --check >/dev/null 2>&1; then
  echo "USB capture cards are already allowed (SteamOS does this itself on the Frame)."
elif [ "$ASK_USB" = 1 ] && [ -t 0 ]; then
  echo
  "$APP/allow-usb.sh" || echo "The USB step didn't finish. Run it any time: sh $APP/allow-usb.sh"
else
  echo
  echo "One more step for capture cards (once, needs your password):"
  echo "  sh $APP/allow-usb.sh"
fi
echo
echo "To start: open the SteamVR dashboard, press +, and pick FrameGrab."
