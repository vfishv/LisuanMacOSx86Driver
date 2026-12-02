#!/bin/bash
set -euo pipefail
SRC=$(cd "$(dirname "$0")" && pwd)
OUT="$SRC/build"
K="$OUT/LsAccel.kext"
mkdir -p "$K/Contents/MacOS"

NMACCEL="${NV_MACOS_DIR:-$HOME/Documents/GitHub/nvidia-macos-driver}/kexts/NVRM/accel"
NMAGDC="${NV_MACOS_DIR:-$HOME/Documents/GitHub/nvidia-macos-driver}/kexts/NVRMAGDC"
SDK=$(xcrun --show-sdk-path)
KHDR="$SDK/System/Library/Frameworks/Kernel.framework/Headers"

xcrun clang++ -arch x86_64 -fapple-kext -mkernel -nostdinc -O2 -g0 \
  -mmacosx-version-min=15.0 -std=c++17 -fno-rtti -fno-exceptions -fno-builtin -fno-common \
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
  -I"$KHDR" -I"$KHDR/bsd" -I"$KHDR/mach" -I"$KHDR/libkern" \
  -I"$NMACCEL" -I"$NMACCEL/iofam" -I"$NMACCEL/re" -I"$NMAGDC" \
  -Wall -Werror -Wno-unused-parameter -Wno-inconsistent-missing-override \
  -c "$SRC/lsaccel.cpp" -o "$OUT/lsaccel.o"

rm -f "$K/Contents/MacOS/LsAccel"
xcrun clang++ -arch x86_64 -mmacosx-version-min=15.0 -fapple-kext -nostdlib \
  -Xlinker -kext -lkmodc++ -lkmod -lcc_kext \
  "$OUT/lsaccel.o" -o "$K/Contents/MacOS/LsAccel"

cp "$SRC/Info.plist" "$K/Contents/Info.plist"
plutil -lint "$K/Contents/Info.plist"
codesign -f -s - "$K" >/dev/null 2>&1 || true

echo "Built: $K ($(stat -f %z "$K/Contents/MacOS/LsAccel") B)"
echo "UUID:  $(otool -l "$K/Contents/MacOS/LsAccel" | awk '/uuid/{print $2; exit}')"
echo "SHA:   $(shasum -a 256 "$K/Contents/MacOS/LsAccel" | cut -c1-16)"
echo "kmod_info: $(nm "$K/Contents/MacOS/LsAccel" | grep -c '_kmod_info')  metaclasses: $(nm "$K/Contents/MacOS/LsAccel" | grep -c 'gMetaClass')  undef: $(nm -u "$K/Contents/MacOS/LsAccel" | wc -l | tr -d ' ')"
