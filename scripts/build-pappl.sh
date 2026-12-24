#!/bin/sh
#
# Download, verify and build PAPPL as a static library (arm64).
#
#   scripts/build-pappl.sh <build-dir>
#
# PAPPL is pinned to a release and its SHA-256; nothing is installed system-wide.
#
set -eu

PAPPL_VERSION=1.4.12
PAPPL_SHA256=1684c4e06446e9f7d93a39729fa0ba56f07a4007560080fdad7d0e2076a3615f
PAPPL_URL="https://github.com/michaelrsweet/pappl/releases/download/v${PAPPL_VERSION}/pappl-${PAPPL_VERSION}.tar.gz"

BUILD="${1:?usage: build-pappl.sh build-dir}"
mkdir -p "$BUILD"
BUILD="$(cd "$BUILD" && pwd)"
SRC="$BUILD/pappl-$PAPPL_VERSION"
TARBALL="$BUILD/pappl-$PAPPL_VERSION.tar.gz"

if [ -f "$SRC/pappl/libpappl.a" ]; then
  exit 0
fi

if [ ! -f "$TARBALL" ]; then
  echo "Downloading PAPPL $PAPPL_VERSION..."
  curl -fsSL -o "$TARBALL.tmp" "$PAPPL_URL"
  mv "$TARBALL.tmp" "$TARBALL"
fi

SUM="$(shasum -a 256 "$TARBALL" | cut -d' ' -f1)"
if [ "$SUM" != "$PAPPL_SHA256" ]; then
  echo "PAPPL archive checksum mismatch: $SUM" >&2
  rm -f "$TARBALL"
  exit 1
fi

rm -rf "$SRC"
tar -xzf "$TARBALL" -C "$BUILD"

OPENSSL="$(brew --prefix openssl@3 2>/dev/null || echo /opt/homebrew/opt/openssl@3)"
if [ ! -f "$OPENSSL/lib/libssl.a" ]; then
  echo "OpenSSL 3 is required to build PAPPL: brew install openssl@3 pkgconf" >&2
  exit 1
fi

cd "$SRC"
PKG_CONFIG_PATH="$OPENSSL/lib/pkgconfig" ./configure \
  --disable-shared --disable-libjpeg --disable-libpng --disable-libusb --disable-libpam \
  >"$BUILD/pappl-configure.log" 2>&1 || { tail -20 "$BUILD/pappl-configure.log"; exit 1; }

# arm64 only, macOS 27 or later.
sed -i '' 's/-arch x86_64 -arch arm64/-arch arm64/g; s/-mmacosx-version-min=[0-9.]*/-mmacosx-version-min=27.0/g' Makedefs

make -C pappl libpappl.a >"$BUILD/pappl-build.log" 2>&1 || { tail -30 "$BUILD/pappl-build.log"; exit 1; }
echo "Built PAPPL $PAPPL_VERSION."
