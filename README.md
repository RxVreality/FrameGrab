# FrameGrab

Plug an HDMI capture card into your Steam Frame and play a Switch 2 (or any console, camera or PC) on a big screen
in the headset, like Meta's HDMI Link on a Quest.

**Status: early.** It has shown a console through a capture card on a real Frame, with sound. Every build is also
tested on an ARM64 machine against a simulated SteamVR, including a simulated controller carrying the screen.

## How it works

SteamOS on the Frame has no driver for USB video devices
([ValveSoftware/SteamOS#2859](https://github.com/ValveSoftware/SteamOS/issues/2859)), so FrameGrab talks to the
capture card over USB itself, with its own small UVC driver (`src/capture_usb.cpp`). If the kernel driver is there
(Valve turns it on, or you built it yourself), FrameGrab uses that instead (`src/capture_v4l2.cpp`).

The picture goes to SteamVR as an overlay: a curved 16:9 screen that floats in front of you over whatever the Frame
is showing.

- **Move it like any SteamVR panel:** point a controller at the bar under the screen (it lights up and a pointer
  appears), hold the trigger or grip, and carry it. While holding, the stick pushes it away or pulls it closer
  (up/down) and makes it bigger or smaller (right/left). It always stays upright and turns to face you.
- **The rest is in the SteamVR dashboard** (FrameGrab's tab): Recenter, Curved/Flat, Lights (room view, dim, off),
  Picture (smoothest / sharpest / sharpest at 30 fps), the source (your card or a test picture), Smooth motion
  (off, on, on with low delay; see below), Hide and Quit.

Tried on a Steam Frame with a Warrky USB 3.0 card (MS2130 chip, `345f:2130`): over the Frame's USB 2 port it sends
MJPEG at up to 1360x768 at 60 fps or 1920x1080 at 50, with sound.

- The Frame's USB-C port is USB 2.0, so 1080p arrives as MJPEG, which FrameGrab decodes with libjpeg-turbo.
  Cards that can only send raw video at 1080p (USB 3 cards such as most Elgato models) will fall back to smaller sizes.
- Sound: the Frame's kernel already has USB audio, so the card's sound is a normal input; FrameGrab plays it in the
  headset with a short buffer and stops when it closes.

## Smooth motion

A console sends 60 (or 50, or 30) frames a second; the Frame shows 72 to 144 a second (90 out of the box). Without
help, 60 into 90 shows some frames twice and some once, so anything moving judders. **Smooth motion** (the dashboard
button) draws a new picture for every refresh instead, between the two frames around that moment, like a TV's motion
smoothing or a VR runtime's frame generation. With the Frame at 120 Hz, a 60 fps game becomes 120 pictures a second.

All of it runs on the Frame: its CPU unpacks each frame as before, and its GPU (Vulkan compute shaders in
`src/shaders/`) finds how each 16x16 block moved, coarse to fine, then draws each in-between picture from the two frames.
A still score or map stays still; at a scene change it switches instead of blending. A game at 30 fps on a 60 Hz signal
sends every frame twice; the repeats are spotted, so the in-betweens span the real gap.

- **On**: needs the next frame before it can draw towards it, so the picture runs about one frame (17 ms) more behind
  the console than with smooth motion off.
- **On, low delay**: guesses a little past the newest frame instead of waiting for the next. No extra frame of delay,
  but edges of things that change direction can wobble.
- The panel shows what it's doing: frames from the card, pictures in the headset, how far behind, and how much of the
  GPU it takes. On the Frame's Adreno 750 a 1080p frame costs about 2 to 3.5 ms of GPU to search and 0.6 to 0.9 ms per
  picture drawn, about a fifth of the GPU at 60 in and 90 out; a 1360x768 card takes about half that.
- Checked offline against the truth (`tests/test_motion.cpp`): in-between pictures of a sliding camera, a flying object
  and a racing road are 8 to 17 dB closer to what a game at twice the rate would show than repeating frames is. The
  simulated SteamVR run checks the test picture's bar moves the same distance in every picture at 90 Hz.

## Install (on the Frame, in Desktop Mode's Konsole)

```sh
tar xzf FrameGrab-*-linux-arm64.tar.gz
sh FrameGrab/install.sh
```

On a Steam Frame that's all: SteamOS already lets you use USB devices, so no password is needed. (Elsewhere,
`allow-usb.sh` adds one udev rule for USB video devices and asks SteamOS updates to keep it.) Then open the SteamVR
dashboard, press **+**, and pick **FrameGrab**.

Check a card without SteamVR: `~/.local/share/FrameGrab/app/framegrab --probe --png /tmp/card.png`

## Building

On ARM64 Linux: `sh build.sh` (builds libusb and libjpeg-turbo first, then the program and its tests). GitHub's
`ubuntu-22.04-arm` machines do this on every push; see `.github/workflows/build.yml`.

MIT licensed. See THIRD_PARTY_NOTICES.md for what's inside.
