#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

set -eu
cd "$(dirname "$0")/.."
O=build/guest-gfx
mkdir -p "$O"
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O2 -Wall -fPIC -fblocks -dynamiclib \
  -install_name /usr/libexec/idroid-gfx.dylib \
  -framework CoreFoundation -lobjc \
  guest/gfx/idroid-gfx.c -o "$O/idroid-gfx.dylib"
codesign -f -s - "$O/idroid-gfx.dylib"
