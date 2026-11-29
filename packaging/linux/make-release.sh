#!/bin/sh
# Packs dist/ into the Steam Frame download, and refuses if the program would need anything SteamOS doesn't have.
# Run build.sh first. Usage: packaging/linux/make-release.sh 0.1.0
set -eu

VERSION=$1
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/../.." && pwd)
DIST=$ROOT/dist
OUT=$ROOT/build/release-frame
STAGE=$OUT/FrameGrab
NAME=FrameGrab-$VERSION-linux-arm64.tar.gz

rm -rf "$OUT"
mkdir -p "$STAGE"
cp "$DIST/framegrab" "$DIST/framegrab.png" "$STAGE/"
cp -R "$DIST/fonts" "$STAGE/"
# The Steam library pictures (packaging/art/make_art.py draws them).
mkdir -p "$STAGE/art"
cp "$ROOT/packaging/art/capsule.png" "$ROOT/packaging/art/wide.png" "$ROOT/packaging/art/hero.png" \
  "$ROOT/packaging/art/logo.png" "$STAGE/art/"
cp "$ROOT/LICENSE" "$STAGE/"
# The notices, with the full licence texts of what's built in, taken from the sources that were built.
{
  cat "$ROOT/THIRD_PARTY_NOTICES.md"
  printf '\n\n## libjpeg-turbo licence\n\n'
  cat "$ROOT/build/deps/share/licenses/libjpeg-turbo-LICENSE.md"
  printf '\n\n## Barlow licence (SIL Open Font License 1.1)\n\n'
  cat "$ROOT/third_party/fonts/Barlow/OFL.txt"
  printf '\n\n## libusb licence (GNU LGPL 2.1)\n\n'
  cat "$ROOT/build/deps/share/licenses/libusb-COPYING"
  printf '\n\n## AMD FidelityFX FSR 1 licence (MIT)\n\n'
  cat "$ROOT/third_party/licenses/FidelityFX-FSR-LICENSE.txt"
} > "$STAGE/THIRD_PARTY_NOTICES.md"
cp "$HERE/install.sh" "$HERE/uninstall.sh" "$HERE/allow-usb.sh" "$HERE/open-framegrab.sh" "$HERE/steam-shortcut.py" \
  "$HERE/framegrab.desktop.in" "$STAGE/"
chmod 755 "$STAGE/install.sh" "$STAGE/uninstall.sh" "$STAGE/allow-usb.sh" "$STAGE/open-framegrab.sh" "$STAGE/steam-shortcut.py"
strip --strip-unneeded "$STAGE/framegrab"

# Only libraries known to be on the headset. libusb and libjpeg-turbo are inside the program.
f=$STAGE/framegrab
file "$f" | grep -q 'ARM aarch64' || { echo "$f isn't an ARM64 program" >&2; exit 1; }
needed=$(readelf -d "$f" | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p')
for lib in $needed; do
  case $lib in
    libc.so.6 | libm.so.6 | libdl.so.2 | libpthread.so.0 | ld-linux-aarch64.so.1) ;;
    libSDL2-2.0.so.0 | libcairo.so.2 | libfreetype.so.6 | libvulkan.so.1) ;;
    *)
      echo "framegrab needs $lib, which the Frame may not have" >&2
      exit 1
      ;;
  esac
done
echo "framegrab needs: $(echo $needed)"
echo "framegrab newest glibc: $(objdump -T "$f" | sed -n 's/.*(GLIBC_\([0-9.]*\)).*/\1/p' | sort -Vu | tail -1)"

tar --owner=0 --group=0 -C "$OUT" -czf "$OUT/$NAME" FrameGrab
(cd "$OUT" && sha256sum "$NAME" > "$NAME.sha256")
ls -l "$OUT"
