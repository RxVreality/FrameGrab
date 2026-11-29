# Third-party notices

FrameGrab itself is MIT licensed (see LICENSE). It contains or uses these, each under its own licence. The download's
copy of this file has the full licence texts appended.

| What | Used for | Licence | Where from |
| --- | --- | --- | --- |
| OpenVR SDK 1.23.7 (headers, and the ARM64 loader for building) | talking to SteamVR | BSD 3-Clause | https://github.com/ValveSoftware/openvr |
| libjpeg-turbo 3.1.0 | decoding MJPEG from capture cards | IJG, BSD 3-Clause, zlib | https://libjpeg-turbo.org |
| libusb 1.0.27 | reading capture cards over USB | GNU LGPL 2.1 or later | https://libusb.info |
| Barlow (Regular, SemiBold) | the font on the panel and messages | SIL Open Font License 1.1 | https://github.com/jpt/barlow |
| RCAS sharpening from AMD FidelityFX FSR 1 (rewritten in `src/shaders/sharpen.glsl`) | the Sharpen setting | MIT | https://github.com/GPUOpen-Effects/FidelityFX-FSR |

libusb is built into the program. As the LGPL asks, you can rebuild FrameGrab with your own changed libusb: the full
source, and `deps.sh`, which fetches and builds libusb, are in this repository.

cairo, FreeType, Vulkan and the C library are not included: the program uses the copies SteamOS already has.
