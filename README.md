# FrameGrab

Plug an HDMI capture card into your Steam Frame and play a Switch 2 (or any console, camera or PC) on a big screen
in the headset, like Meta's HDMI Link on a Quest.

**Status: early.** The SteamVR-overlay version (0.1) has shown a console through a capture card on a real Frame, with
sound. This version (0.2) is one ordinary window instead; every build is tested on an ARM64 machine in a real X window
driven by a pretend mouse, but it hasn't been tried in the headset yet.

## How it works

SteamOS on the Frame has no driver for USB video devices
([ValveSoftware/SteamOS#2859](https://github.com/ValveSoftware/SteamOS/issues/2859)), so FrameGrab talks to the
capture card over USB itself, with its own small UVC driver (`src/capture_usb.cpp`). If the kernel driver is there
(Valve turns it on, or you built it yourself), FrameGrab uses that instead (`src/capture_v4l2.cpp`).

FrameGrab is one window (SDL2 and Vulkan) that shows the card's picture at 16:9. Start it from the Steam library and
the Frame puts it on its own virtual screen, like any game, so the Frame's own controls do the rest: theater mode,
moving it, distance and curvature.

- **Settings:** point a controller at the window and a gear appears top right. It opens a panel over the right half of
  the picture, so the game stays in view: Picture (smoothest / sharpest / sharpest at 30 fps), Picture from (your card
  or a test picture), Sound, Quit. Press beside the panel to close it.
- **Smooth 60 fps:** the installer asks SteamVR to run FrameGrab at 120 Hz with motion smoothing off, so a 60 fps
  console shows every frame exactly twice.

Tried on a Steam Frame with a Warrky USB 3.0 card (MS2130 chip, `345f:2130`): over the Frame's USB 2 port it sends
MJPEG at up to 1360x768 at 60 fps or 1920x1080 at 50, with sound.

- The Frame's USB-C port is USB 2.0, so 1080p arrives as MJPEG, which FrameGrab decodes with libjpeg-turbo.
  Cards that can only send raw video at 1080p (USB 3 cards such as most Elgato models) will fall back to smaller sizes.
- Sound: the Frame's kernel already has USB audio, so the card's sound is a normal input; FrameGrab plays it in the
  headset with a short buffer and stops when it closes.

## Install (on the Frame, in Desktop Mode's Konsole, with Steam running)

```sh
tar xzf FrameGrab-*-linux-arm64.tar.gz
sh FrameGrab/install.sh
```

It adds **FrameGrab** to your Steam library (through Steam's own debugging port, `steam-shortcut.py`). On a Steam
Frame nothing else is needed: SteamOS already lets you use USB devices. (Elsewhere, `allow-usb.sh` adds one udev rule
for USB video devices and asks SteamOS updates to keep it.)

Check a card without the window: `~/.local/share/FrameGrab/app/framegrab --probe --png /tmp/card.png`

## Building

On ARM64 Linux: `sh build.sh` (builds libusb and libjpeg-turbo first, then the program and its tests). GitHub's
`ubuntu-22.04-arm` machines do this on every push; see `.github/workflows/build.yml`.

MIT licensed. See THIRD_PARTY_NOTICES.md for what's inside.
