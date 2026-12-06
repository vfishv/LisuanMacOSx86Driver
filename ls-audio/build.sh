#!/bin/bash
set -euo pipefail
SRC=$(cd "$(dirname "$0")" && pwd)
OUT="$SRC/build"
K="$OUT/LsAudio.kext"
mkdir -p "$K/Contents/MacOS"

SDK=$(xcrun --show-sdk-path)
KHDR="$SDK/System/Library/Frameworks/Kernel.framework/Headers"

# 1. Host-side offline DSP / HDA / ELD unit test (must pass 100%)
xcrun clang -O2 -Wall -Wextra -Werror "$SRC/test_lsaudio_offline.c" -lm -o "$OUT/test_lsaudio_offline"
"$OUT/test_lsaudio_offline"

# 2. Compile LsAudio kernel C++ (strictly -mno-sse -mno-sse2 -Wall -Werror)
xcrun clang++ -arch x86_64 -fapple-kext -mkernel -nostdinc -O2 -g0 \
  -mmacosx-version-min=15.0 -std=c++17 -fno-rtti -fno-exceptions -fno-builtin -fno-common \
  -mno-sse -mno-sse2 \
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
  -I"$KHDR" -I"$KHDR/bsd" -I"$KHDR/mach" -I"$KHDR/libkern" -I"$SRC" \
  -Wall -Werror -Wno-unused-parameter -Wno-inconsistent-missing-override -Wno-deprecated-declarations -Wno-#warnings \
  -c "$SRC/lsaudio.cpp" -o "$OUT/lsaudio.o"

# 3. Link LsAudio.kext
rm -f "$K/Contents/MacOS/LsAudio"
xcrun clang++ -arch x86_64 -mmacosx-version-min=15.0 -fapple-kext -nostdlib \
  -Xlinker -kext -lkmodc++ -lkmod -lcc_kext \
  "$OUT/lsaudio.o" \
  -o "$K/Contents/MacOS/LsAudio"

cp "$SRC/Info.plist" "$K/Contents/Info.plist"
plutil -lint "$K/Contents/Info.plist"
codesign -f -s - "$K" >/dev/null 2>&1 || true

# 4. Verify ZERO SSE/AVX/x87 floating-point instructions in kernel binary
FP_INSNS=$( (otool -tV "$K/Contents/MacOS/LsAudio" | grep -E '\b(xmm|ymm|mm[0-7]|fld|fst|fadd|fmul|fdiv|cvts|movss|movsd|movaps|movups)\b' || true) | wc -l | tr -d ' ')
if [ "$FP_INSNS" != "0" ]; then
  echo "FATAL: found $FP_INSNS SSE/x87 instructions in LsAudio kernel binary!"
  exit 1
fi

echo "Built: $K ($(stat -f %z "$K/Contents/MacOS/LsAudio") B)"
echo "UUID:  $(otool -l "$K/Contents/MacOS/LsAudio" | awk '/uuid/{print $2; exit}')"
echo "SHA:   $(shasum -a 256 "$K/Contents/MacOS/LsAudio" | cut -c1-16)"
echo "kmod_info: $(nm "$K/Contents/MacOS/LsAudio" | grep -c '_kmod_info')  metaclasses: $(nm "$K/Contents/MacOS/LsAudio" | grep -c 'gMetaClass')  undef: $(nm -u "$K/Contents/MacOS/LsAudio" | wc -l | tr -d ' ')  fp_insns: $FP_INSNS"
