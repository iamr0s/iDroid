#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
O=build/guest-bt
mkdir -p "$O"
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -Wall -fblocks \
  guest/bt/idroid-bt.c -o "$O/idroid-bt"
codesign -f -s - "$O/idroid-bt"
