#!/bin/sh
# Builds the two libraries FrameGrab carries inside itself, into build/deps, so the program needs nothing from SteamOS
# beyond what every Frame has. Run by build.sh; does nothing when they're already built.
#   libusb         talks to the capture card without a kernel driver (LGPL-2.1: see THIRD_PARTY_NOTICES.md)
#   libjpeg-turbo  decodes MJPEG, the format cards have to use over the Frame's USB 2 port
set -eu
cd "$(dirname "$0")"
ROOT=$(pwd)
PREFIX=$ROOT/build/deps
SRC=$ROOT/build/deps-src
mkdir -p "$PREFIX" "$SRC"

LIBUSB_VER=1.0.27
LIBUSB_SHA=ffaa41d741a8a3bee244ac8e54a72ea05bf2879663c098c82fc5757853441575
JPEG_VER=3.1.0
JPEG_SHA=9564c72b1dfd1d6fe6274c5f95a8d989b59854575d4bbee44ade7bc17aa9bc93

fetch() {  # url file sha256
  if [ ! -f "$SRC/$2" ]; then
    curl -fsSL --retry 3 -o "$SRC/$2.part" "$1"
    mv "$SRC/$2.part" "$SRC/$2"
  fi
  got=$(sha256sum "$SRC/$2" | cut -d' ' -f1)
  if [ "$got" != "$3" ]; then
    echo "$2: sha256 is $got, expected $3" >&2
    exit 1
  fi
}

if [ ! -f "$PREFIX/lib/libusb-1.0.a" ]; then
  fetch "https://github.com/libusb/libusb/releases/download/v$LIBUSB_VER/libusb-$LIBUSB_VER.tar.bz2" libusb.tar.bz2 "$LIBUSB_SHA"
  rm -rf "$SRC/libusb" && mkdir -p "$SRC/libusb"
  tar xjf "$SRC/libusb.tar.bz2" -C "$SRC/libusb" --strip-components=1
  # No udev: SteamOS has it, but this way the program depends on one library fewer. Hotplug still works (netlink).
  (cd "$SRC/libusb" && CFLAGS="-O2 -fPIC" ./configure --prefix="$PREFIX" --disable-shared --enable-static --disable-udev \
    --disable-examples-build --disable-tests-build >/dev/null && make -j"$(nproc)" >/dev/null && make install >/dev/null)
  mkdir -p "$PREFIX/share/licenses" && cp "$SRC/libusb/COPYING" "$PREFIX/share/licenses/libusb-COPYING"
fi

if [ ! -f "$PREFIX/lib/libturbojpeg.a" ]; then
  fetch "https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/$JPEG_VER/libjpeg-turbo-$JPEG_VER.tar.gz" jpeg.tar.gz "$JPEG_SHA"
  rm -rf "$SRC/jpeg" && mkdir -p "$SRC/jpeg"
  tar xzf "$SRC/jpeg.tar.gz" -C "$SRC/jpeg" --strip-components=1
  cmake -S "$SRC/jpeg" -B "$SRC/jpeg/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    -DCMAKE_INSTALL_LIBDIR=lib -DENABLE_SHARED=OFF -DENABLE_STATIC=ON -DWITH_TURBOJPEG=ON -DWITH_JAVA=OFF \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON >/dev/null
  cmake --build "$SRC/jpeg/build" >/dev/null
  cmake --install "$SRC/jpeg/build" >/dev/null
  mkdir -p "$PREFIX/share/licenses" && cp "$SRC/jpeg/LICENSE.md" "$PREFIX/share/licenses/libjpeg-turbo-LICENSE.md"
fi
echo "deps: libusb $LIBUSB_VER, libjpeg-turbo $JPEG_VER in $PREFIX"
