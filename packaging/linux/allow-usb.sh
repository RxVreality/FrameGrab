#!/bin/sh
# The one step FrameGrab can't do by itself: let the person wearing the Frame use USB video devices (capture cards,
# webcams) without being root. SteamOS on the Frame has no driver for them, so FrameGrab talks to them over USB
# itself, and SteamOS only lets root do that until this rule is in place.
#
# What it changes, all in /etc (which SteamOS keeps when it updates):
#   /etc/udev/rules.d/70-framegrab.rules            USB video devices belong to whoever is logged in at the headset,
#                                                    and the kernel's 16 MB limit for USB transfers goes up to 256 MB
#   /etc/atomic-update.conf.d/framegrab.conf        asks SteamOS updates to keep that rule
# It touches nothing else, and nothing in the read-only system.
#   sh allow-usb.sh           do it (asks for your password)
#   sh allow-usb.sh --check   say whether it's done, change nothing
#   sh allow-usb.sh --remove  undo it
#   sh allow-usb.sh --force   install the rule even where SteamOS already allows USB (for the 256 MB limit)
set -eu

RULE=/etc/udev/rules.d/70-framegrab.rules
KEEP=/etc/atomic-update.conf.d/framegrab.conf

# SteamOS on the Frame already hands every USB device to the person at the headset: Steam's own udev rules say
# SUBSYSTEMS=="usb", TAG+="uaccess" (seen on SteamOS 0.5.11, 2026-11-29). Then there's nothing to do here.
steamos_allows() {
  grep -qsE '^SUBSYSTEMS=="usb", TAG\+="uaccess"' /usr/lib/udev/rules.d/*.rules
}

if [ "${1:-}" = --check ]; then
  [ -f "$RULE" ] && exit 0
  steamos_allows && exit 0
  exit 1
fi

if [ "${1:-}" != --remove ] && [ "${1:-}" != --force ] && steamos_allows; then
  echo "Nothing to do: SteamOS already lets you use USB capture cards. (Add --force to install the rule anyway.)"
  exit 0
fi

if [ "$(id -u)" -ne 0 ]; then
  if ! command -v sudo >/dev/null 2>&1; then
    echo "sudo isn't available here." >&2
    exit 1
  fi
  echo "FrameGrab needs your Frame's password once, to let you use USB capture cards."
  if sudo sh "$0" "$@"; then
    exit 0
  fi
  echo
  echo "That didn't work. If you've never set a password on this Frame, set one by typing:  passwd"
  echo "then run this again:  sh $0"
  exit 1
fi

if [ "${1:-}" = --remove ]; then
  rm -f "$RULE" "$KEEP"
  udevadm control --reload-rules 2>/dev/null || true
  echo "Removed. USB capture cards are back to root only."
  exit 0
fi

mkdir -p "$(dirname "$RULE")" "$(dirname "$KEEP")"
cat > "$RULE.new" <<'EOF'
# FrameGrab: USB video devices (interface class 0x0E: capture cards, webcams) belong to the person at the headset,
# so FrameGrab can read them without a kernel driver. Must sort before 73-seat-late.rules, which applies "uaccess".
SUBSYSTEM=="usb", ENV{DEVTYPE}=="usb_device", ENV{ID_USB_INTERFACES}=="*:0e01*", TAG+="uaccess"
# The kernel's limit on memory for USB transfers (16 MB) is too small for some cards' video; raise it to 256 MB.
# 0 means no limit, so that is left alone.
SUBSYSTEM=="usb", ACTION=="add", ENV{DEVTYPE}=="usb_device", ENV{ID_USB_INTERFACES}=="*:0e01*", RUN+="/bin/sh -c 'f=/sys/module/usbcore/parameters/usbfs_memory_mb; v=$$(cat $$f); [ $$v -ne 0 ] && [ $$v -lt 256 ] && echo 256 > $$f || true'"
EOF
mv -f "$RULE.new" "$RULE"
chmod 644 "$RULE"
echo "$RULE" > "$KEEP"
chmod 644 "$KEEP"
udevadm control --reload-rules
# Apply it to a card that's already plugged in, too.
udevadm trigger --subsystem-match=usb --action=change || true
echo "Done. USB capture cards can be used by FrameGrab now, and this survives SteamOS updates."
