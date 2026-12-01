# FrameGrab

Plug an HDMI capture card into your Steam Frame and play a Switch 2 on a big screen in the headset. Same idea as
Meta's HDMI Link on a Quest. Other consoles, cameras or a PC should work the same way, but I've only tried a Switch 2.

<p align="center">
  <img src="docs/demo.gif" width="65%" alt="Mario Kart World on a Switch 2, through a capture card, on FrameGrab's curved screen in the Steam Frame">
  <img src="docs/settings.png" width="32%" alt="FrameGrab's settings panel: Picture, Sharpen, Picture from, Sound, Smooth motion">
</p>

*Left: recorded in my Frame with Smooth motion on, played back at 50 fps (a GIF can't go faster than that; in my headset
it normally runs at 120). Right: the settings, from the gear at the top right of the window, with the numbers from that
run.*

**Status: early, and only tested on my own setup.** I play my Switch 2 through it on my own Frame, with sound, smooth
motion and the settings panel working. Each build is also run automatically on GitHub's ARM machines. But I've only
tried one capture card, so I can't promise yours will work (see [Capture cards](#capture-cards)).

I'm not a programmer. FrameGrab is largely vibe-coded: an AI (Claude) did most of the coding while I tested each build
in the headset. It works for me and the code is all here, but nobody experienced has reviewed it.

## What I use

- A Steam Frame.
- A Warrky USB 3.0 HDMI capture card (MacroSilicon MS2130 chip, USB ID `345f:2130`).
- My Switch 2 in a cheap portable Switch 2 dock from Amazon, not Nintendo's own dock.
- To power the dock, a 45 W USB-C charger at home, or my EcoFlow 20,000 mAh power bank (it can put out 45 W) when
  I'm away from a wall socket.

It goes: Switch 2 into the dock, the dock's HDMI out into the capture card, and the card's USB cable into the Frame's
USB-C port. The dock needs proper USB-C power to send a picture at all; mine is happy on 45 W, and a small phone
charger may not be enough.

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
- **Refresh rate:** the installer asks SteamVR to run FrameGrab at 120 Hz with motion smoothing off, so a 60 fps
  console shows every frame exactly twice. That's what my Frame runs it at; now and then SteamVR drops it to 90 Hz
  for a while, where 60 fps can't divide evenly, and Smooth motion covers that too.

With my Warrky card, over the Frame's USB 2 port, the picture arrives as MJPEG at up to 1360x768 at 60 fps or
1920x1080 at 50, with sound.

- The Frame's USB-C port is USB 2.0, so 1080p arrives as MJPEG, which FrameGrab decodes with libjpeg-turbo.
  Cards that can only send raw video at 1080p should fall back to smaller sizes (I haven't tried one).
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

A console sends 60 (or 50, or 30) frames a second, and the Frame refreshes faster than that (120 times a second on
mine). Shown as they come, each frame is just repeated; at 50 or 30 fps (or at 90 Hz) the repeats are uneven, so
anything moving judders. **Smooth motion** (in the settings) draws a new picture for every refresh instead, between the
two frames around that moment, like a TV's motion smoothing or a VR runtime's frame generation: a 60 fps game becomes
120 different pictures a second at 120 Hz (90 at 90 Hz).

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

## Capture cards

| Card | Chip and USB ID | What I saw |
| --- | --- | --- |
| Warrky USB 3.0 HDMI capture card | MacroSilicon MS2130, `345f:2130` | Works for me: 1360x768 at 60 fps or 1920x1080 at 50, with sound |

That's the only card I've tried. FrameGrab speaks the standard USB Video Class (the way webcams talk), so in theory
any card that works on a PC without installing a driver should at least be found. The ones most likely to work well
can send MJPEG at 1080p, because the Frame's USB 2 port is too slow for raw 1080p video. Cards that only send raw video
should fall back to smaller sizes, and I expect cards that need their own Windows driver won't work at all.

**If you try a different card, I'd really like to hear how it went, working or not.** Open an issue with the
[capture card report](https://github.com/RxVreality/FrameGrab/issues/new?template=capture-card.yml) form. The most useful thing you can paste is what
this prints, run in Desktop Mode's Konsole with the card plugged in and a console on:

```sh
~/.local/share/FrameGrab/app/framegrab --probe
```

It lists every picture size the card offers, streams for five seconds and counts the frames. If a card doesn't work,
that output is what I need to add support for it. Reports about other docks, consoles, cables and power banks are
welcome too, and so are pull requests.

## Work in progress

- **3D depth from any HDMI picture** (experimental, only with Smooth motion off): work in progress, paused. It guesses
  how far away each part of a flat game picture is and shows each eye a slightly different view, like looking through
  a window. A test version runs on the Frame, but the picture still warps a little, so it isn't part of FrameGrab yet.

## Install

It runs natively on the Frame, no PC needed.

1. On the Frame, switch to Desktop Mode and open Konsole.
2. Download `FrameGrab-<version>-linux-arm64.tar.gz` from the [latest release](https://github.com/RxVreality/FrameGrab/releases/latest)
   into your Downloads folder.
3. With Steam still running, paste these into Konsole:

```sh
cd ~/Downloads
tar xzf FrameGrab-*-linux-arm64.tar.gz
sh FrameGrab/install.sh
```

4. Switch back to Gaming Mode and start **FrameGrab** from your Steam library.

The installer adds **FrameGrab** to your Steam library (through Steam's own debugging port, `steam-shortcut.py`), with its icon
and library pictures: a hand lifting a screen by its top edge (`packaging/art`, drawn by `make_art.py`). On a Steam
Frame nothing else is needed: SteamOS already lets you use USB devices. (Elsewhere, `allow-usb.sh` adds one udev rule
for USB video devices and asks SteamOS updates to keep it.)

Check a card without the window: `~/.local/share/FrameGrab/app/framegrab --probe --png /tmp/card.png`

To remove it (your settings stay unless you add `--purge`):

```sh
sh ~/.local/share/FrameGrab/app/uninstall.sh
```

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
