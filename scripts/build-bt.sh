#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

set -eu
cd "$(dirname "$0")/.."
O=build/guest-bt
mkdir -p "$O"
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O2 -Wall -fblocks \
  -framework CoreFoundation -framework SystemConfiguration \
  guest/bt/idroid-bt.c -o "$O/idroid-bt"
codesign -f -s - --entitlements guest/bt/idroid-bt.entitlements "$O/idroid-bt"
