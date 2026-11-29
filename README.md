# FrameGrab

Plug an HDMI capture card into your Steam Frame and play a Switch 2 (or any console, camera or PC) on a big screen
in the headset, like Meta's HDMI Link on a Quest.

**Status: early, not tried on a headset yet.** Everything below is built and tested on an ARM64 machine with a
simulated SteamVR. Nothing here has run on a real Frame with a real capture card yet.

## How it works

SteamOS on the Frame has no driver for USB video devices
([ValveSoftware/SteamOS#2859](https://github.com/ValveSoftware/SteamOS/issues/2859)), so FrameGrab talks to the
capture card over USB itself, with its own small UVC driver (`src/capture_usb.cpp`). If the kernel driver is there
(Valve turns it on, or you built it yourself), FrameGrab uses that instead (`src/capture_v4l2.cpp`).

The picture goes to SteamVR as an overlay: a curved screen that floats in front of you over whatever the Frame is
showing, with its controls in the SteamVR dashboard (size, distance, height, curve, lights).

- The Frame's USB-C port is USB 2.0, so 1080p arrives as MJPEG, which FrameGrab decodes with libjpeg-turbo.
  Cards that can only send raw video at 1080p (USB 3 cards such as most Elgato models) will fall back to smaller sizes.
- Sound: the Frame's kernel already has USB audio, so the card's sound shows up as a normal input. Playing it
  through the headset isn't built yet.

## Install (on the Frame, in Desktop Mode's Konsole)

```sh
tar xzf FrameGrab-*-linux-arm64.tar.gz
sh FrameGrab/install.sh
```

The install asks for your Frame's password once, for the USB permission step (`allow-usb.sh`). It adds one rule to
`/etc/udev/rules.d` and asks SteamOS updates to keep it. Then open the SteamVR dashboard, press **+**, and pick
**FrameGrab**.

Check a card without SteamVR: `~/.local/share/FrameGrab/app/framegrab --probe --png /tmp/card.png`

## Building

On ARM64 Linux: `sh build.sh` (builds libusb and libjpeg-turbo first, then the program and its tests). GitHub's
`ubuntu-22.04-arm` machines do this on every push; see `.github/workflows/build.yml`.

MIT licensed. See THIRD_PARTY_NOTICES.md for what's inside.
