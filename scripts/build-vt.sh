#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

set -eu
cd "$(dirname "$0")/.."
O=build/guest-vt
mkdir -p "$O"
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O2 -Wall -fPIC -fblocks -dynamiclib \
  -install_name /usr/libexec/idroid-vt.dylib \
  -framework CoreFoundation -framework VideoToolbox -lobjc \
  guest/vt/idroid-vt.c -o "$O/idroid-vt.dylib"
codesign -f -s - "$O/idroid-vt.dylib"
