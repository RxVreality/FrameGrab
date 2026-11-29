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
(Valve turns it on, or you built it with [shadowcast-on-frame](https://github.com/SaberMage/shadowcast-on-frame)),
FrameGrab uses that instead (`src/capture_v4l2.cpp`).

FrameGrab is one window (SDL2 and Vulkan) that shows the card's picture at 16:9. Start it from the Steam library and
the Frame puts it on its own virtual screen, like any game, so the Frame's own controls do the rest: theater mode,
moving it, distance and curvature.

- **Settings:** point a controller at the window and a gear appears top right. It opens a panel over the right half of
  the picture, so the game stays in view: Picture (smoothest / sharpest / sharpest at 30 fps), Picture from (which card,
  if you have more than one), Sharpen (off, light, medium, strong), Sound, Smooth motion (see below), Quit. Press beside
  the panel to close it.
- **Smooth 60 fps:** the installer asks SteamVR to run FrameGrab at 120 Hz with motion smoothing off, so a 60 fps
  console shows every frame exactly twice.

Tried on a Steam Frame with a Warrky USB 3.0 card (MS2130 chip, `345f:2130`): over the Frame's USB 2 port it sends
MJPEG at up to 1360x768 at 60 fps or 1920x1080 at 50, with sound.

- The Frame's USB-C port is USB 2.0, so 1080p arrives as MJPEG, which FrameGrab decodes with libjpeg-turbo.
  Cards that can only send raw video at 1080p (USB 3 cards such as most Elgato models) will fall back to smaller sizes.
- Sound: the Frame's kernel already has USB audio, so the card's sound is a normal input; FrameGrab plays it in the
  headset with a short buffer and stops when it closes.
- Sharpen (Off, Light, Medium, Strong; Medium to start): a small GPU pass on every frame that makes edges crisper
  without bright or dark halos. It's AMD's RCAS, the sharpener from FSR 1 that the Steam Deck also uses
  (`src/shaders/sharpen.glsl`). `tests/test_sharpen.cpp` checks it against a CPU copy and times it on whatever GPU
  it runs on, a Frame's included.
  On the Frame's Adreno 750 it takes about 1.2 ms of GPU time per 1080p frame and matches the CPU copy to within
  one step in 255 (measured 2026-11-29).
- Why not upscale to 4K: the Frame shows about 20-25 pixels per degree, and a 1080p picture on the default
  62-degree screen already has about 31. A 4K picture would mostly be thrown away by the headset, for four times
  the memory and GPU work. Even the Warrky's 1360x768 doesn't gain from it: simulated on a 78-degree screen, 768p
  sharpened keeps 68% of the fine detail of a perfect picture, 768p upscaled to 1080p and sharpened 67%, and the
  card's 1080p mode sharpened 96%. The card's own resolution is what counts.

## Smooth motion

A console sends 60 (or 50, or 30) frames a second, and the Frame shows FrameGrab at 120. Shown as they come, each frame
is just repeated; at 50 or 30 fps the repeats are uneven, so anything moving judders. **Smooth motion** (in the
settings) draws a new picture for every refresh instead, between the two frames around that moment, like a TV's motion
smoothing or a VR runtime's frame generation: a 60 fps game becomes 120 different pictures a second.

All of it runs on the Frame: its CPU unpacks each frame as before, and its GPU (Vulkan compute shaders in
`src/shaders/`) finds how each 16x16 block moved, coarse to fine, then draws each in-between picture from the two frames.
A still score or map stays still; at a scene change it switches instead of blending. A game at 30 fps on a 60 Hz signal
sends every frame twice; the repeats are spotted, so the in-betweens span the real gap. While it's on, the window
presents once a refresh, every picture shown (FIFO), rather than the newest picture winning.

- **On**: needs the next frame before it can draw towards it, so the picture runs about one frame (17 ms) more behind
  the console than with smooth motion off.
- **On, low delay**: guesses a little past the newest frame instead of waiting for the next. No extra frame of delay,
  but edges of things that change direction can wobble.
- The settings panel shows what it's doing: frames in, pictures out, how far behind the card, and how much of the GPU
  it takes. On the Frame's Adreno 750 a 1080p frame costs about 2 to 3.5 ms of GPU to search and 0.6 to 0.9 ms per
  picture drawn; a 1360x768 card takes about half that.
- Checked offline against the truth (`tests/test_motion.cpp`, on whatever GPU the machine has): in-between pictures of
  a sliding camera, a flying object and a racing road are 8 to 17 dB closer to what a game at twice the rate would show
  than repeating frames is. The timing (`src/pacing.cpp`) is checked in `tests/test_core.cpp`.

## Work in progress

- **3D depth from any HDMI picture** (experimental, only with Smooth motion off): work in progress, paused. It guesses
  how far away each part of a flat game picture is and shows each eye a slightly different view, like looking through
  a window. A test version runs on the Frame, but the picture still warps a little, so it isn't part of FrameGrab yet.

## Install (on the Frame, in Desktop Mode's Konsole, with Steam running)

```sh
tar xzf FrameGrab-*-linux-arm64.tar.gz
sh FrameGrab/install.sh
```

It adds **FrameGrab** to your Steam library (through Steam's own debugging port, `steam-shortcut.py`), with its icon
and library pictures: a hand lifting a screen by its top edge (`packaging/art`, drawn by `make_art.py`). On a Steam
Frame nothing else is needed: SteamOS already lets you use USB devices. (Elsewhere, `allow-usb.sh` adds one udev rule
for USB video devices and asks SteamOS updates to keep it.)

Check a card without the window: `~/.local/share/FrameGrab/app/framegrab --probe --png /tmp/card.png`

## Building

On ARM64 Linux with `glslangValidator` (package `glslang-tools`): `sh build.sh` (builds libusb and libjpeg-turbo
first, then the shaders, the program and its tests). GitHub's
`ubuntu-22.04-arm` machines do this on every push; see `.github/workflows/build.yml`.

## Thanks

- **SaberMage**, for [shadowcast-on-frame](https://github.com/SaberMage/shadowcast-on-frame): the first project we
  found that got a capture card (a Genki ShadowCast) working on a Steam Frame. It builds Linux's own UVC driver for
  the Frame's kernel and showed this could be done, which is where FrameGrab started.
- **Clause56**, for [SteamFrame-ThermalCam](https://github.com/Clause56/SteamFrame-ThermalCam), which reads a USB
  camera on the Frame with no kernel driver at all, the same road FrameGrab's own USB code takes.

Neither project's code is in FrameGrab; it was written from the USB Video Class spec.

MIT licensed. See THIRD_PARTY_NOTICES.md for what's inside.
