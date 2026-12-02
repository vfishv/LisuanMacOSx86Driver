#!/bin/bash
# Build LsDRM.kext (Stage 1B v1.1.0) against the active macOS SDK Kernel.framework.
# Build flags adapted from NullMoth nvidia-macos-driver (kexts/NMDRM/build.sh, PolyForm Noncommercial 1.0.0).
set -euo pipefail
cd "$(dirname "$0")"
OUT="${1:-build}"
SDK=$(xcrun --sdk macosx --show-sdk-path)
K="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
[ -d "$K" ] || { echo "STOP: no Kernel.framework headers in $SDK"; exit 1; }

rm -rf "$OUT/LsDRM.kext" "$OUT/lsdrm.o" "$OUT/ls_hw_primitives.o" "$OUT/ls_render_core.o" "$OUT/ls_vpu_vcmd.o"
mkdir -p "$OUT/LsDRM.kext/Contents/MacOS"

COMMON=(-arch x86_64 -mmacosx-version-min=15.0 -mkernel -nostdinc -isysroot "$SDK"
        -I"$K" -I"$K/bsd" -I"$K/mach" -I"$K/libkern"
        -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT
        -fno-builtin -fno-common -O2 -Wall -Werror -Wno-unused-parameter -g0)

xcrun clang   "${COMMON[@]}" -c ls_hw_primitives.c -o "$OUT/ls_hw_primitives.o"
xcrun clang   "${COMMON[@]}" -c ls_render_core.c   -o "$OUT/ls_render_core.o"
xcrun clang   "${COMMON[@]}" -c ls_vpu_vcmd.c      -o "$OUT/ls_vpu_vcmd.o"
xcrun clang++ "${COMMON[@]}" -fapple-kext -std=c++17 -fno-rtti -fno-exceptions \
        -Wno-deprecated-declarations -Wno-inconsistent-missing-override \
        -c lsdrm.cpp -o "$OUT/lsdrm.o"

xcrun clang++ -arch x86_64 -mmacosx-version-min=15.0 -fapple-kext -nostdlib -Xlinker -kext \
        -lkmodc++ -lkmod -lcc_kext \
        "$OUT/lsdrm.o" "$OUT/ls_render_core.o" "$OUT/ls_hw_primitives.o" "$OUT/ls_vpu_vcmd.o" \
        -o "$OUT/LsDRM.kext/Contents/MacOS/LsDRM"

cp Info.plist "$OUT/LsDRM.kext/Contents/Info.plist"
plutil -lint "$OUT/LsDRM.kext/Contents/Info.plist"
codesign -f -s - "$OUT/LsDRM.kext" 2>/dev/null || true

UUID=$(dwarfdump --uuid "$OUT/LsDRM.kext/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
SHA=$(shasum -a 256 "$OUT/LsDRM.kext/Contents/MacOS/LsDRM" | cut -c1-12)
SZ=$(stat -f %z "$OUT/LsDRM.kext/Contents/MacOS/LsDRM")
VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$OUT/LsDRM.kext/Contents/Info.plist")
echo "BUILT: $OUT/LsDRM.kext  v${VER}  size=${SZ} B  sha256=${SHA}  UUID=${UUID}"
