#!/bin/bash
set -euo pipefail
SRC=$(cd "$(dirname "$0")" && pwd)
OUT="$SRC/build"
DDM_OUT="$OUT/ddm"
K="$OUT/LsGopFB.kext"
DISP="${LISUAN_DIR:-$HOME/Downloads/Lisuan}/driver-analysis/patched-src/display"
mkdir -p "$K/Contents/MacOS" "$DDM_OUT"

SDK=$(xcrun --show-sdk-path)
KHDR="$SDK/System/Library/Frameworks/Kernel.framework/Headers"

DDM_INCS=(
  -I"$DISP" -I"$DISP/common" -I"$DISP/connector" -I"$DISP/crtc"
  -I"$DISP/encoder" -I"$DISP/hdaudio" -I"$DISP/intr"
  -I"$DISP/register" -I"$DISP/vbt"
)

# 1. Compile Lisuan OS-agnostic C display engine (Dual MIT/GPLv2) -> liblsdisp.a
DDM_OBJS=()
while IFS= read -r f; do
  base=$(basename "$f" .c)
  obj="$DDM_OUT/$base.o"
  if [ ! -f "$obj" ] || [ "$f" -nt "$obj" ]; then
    xcrun clang -arch x86_64 -mkernel -nostdinc -O2 -g0 \
      -mmacosx-version-min=15.0 -std=gnu11 -fno-builtin -fno-common -mno-sse -mno-sse2 \
      -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
      -I"$KHDR" -I"$KHDR/bsd" -I"$KHDR/mach" -I"$KHDR/libkern" \
      "${DDM_INCS[@]}" -w -c "$f" -o "$obj"
  fi
  DDM_OBJS+=("$obj")
done < <(find "$DISP" -name "*.c" | sort)

rm -f "$OUT/liblsdisp.a"
xcrun libtool -static -o "$OUT/liblsdisp.a" "${DDM_OBJS[@]}"

# 2. Compile XNU DDM callback glue
xcrun clang -arch x86_64 -mkernel -nostdinc -O2 -g0 \
  -mmacosx-version-min=15.0 -std=gnu11 -fno-builtin -fno-common -mno-sse -mno-sse2 \
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
  -I"$KHDR" -I"$KHDR/bsd" -I"$KHDR/mach" -I"$KHDR/libkern" \
  -I"$SRC" "${DDM_INCS[@]}" \
  -Wall -Werror -Wno-unused-parameter \
  -c "$SRC/ls_ddm_glue.c" -o "$OUT/ls_ddm_glue.o"

# 3. Compile LsGopFB C++ IOFramebuffer
xcrun clang++ -arch x86_64 -fapple-kext -mkernel -nostdinc -O2 -g0 \
  -mmacosx-version-min=15.0 -std=c++17 -fno-rtti -fno-exceptions -fno-builtin -fno-common -mno-sse -mno-sse2 \
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
  -I"$KHDR" -I"$KHDR/bsd" -I"$KHDR/mach" -I"$KHDR/libkern" -I"$SRC" \
  -Wall -Werror -Wno-unused-parameter -Wno-inconsistent-missing-override \
  -c "$SRC/lsgopfb.cpp" -o "$OUT/lsgopfb.o"

# 4. Link LsGopFB.kext
rm -f "$K/Contents/MacOS/LsGopFB"
xcrun clang++ -arch x86_64 -mmacosx-version-min=15.0 -fapple-kext -nostdlib \
  -Xlinker -kext -lkmodc++ -lkmod -lcc_kext \
  "$OUT/lsgopfb.o" "$OUT/ls_ddm_glue.o" "$OUT/liblsdisp.a" \
  -o "$K/Contents/MacOS/LsGopFB"

cp "$SRC/Info.plist" "$K/Contents/Info.plist"
plutil -lint "$K/Contents/Info.plist"
codesign -f -s - "$K" >/dev/null 2>&1 || true

echo "Built: $K ($(stat -f %z "$K/Contents/MacOS/LsGopFB") B)"
echo "UUID:  $(otool -l "$K/Contents/MacOS/LsGopFB" | awk '/uuid/{print $2; exit}')"
echo "SHA:   $(shasum -a 256 "$K/Contents/MacOS/LsGopFB" | cut -c1-16)"
echo "kmod_info: $(nm "$K/Contents/MacOS/LsGopFB" | grep -c '_kmod_info')  metaclasses: $(nm "$K/Contents/MacOS/LsGopFB" | grep -c 'gMetaClass')  undef: $(nm -u "$K/Contents/MacOS/LsGopFB" | wc -l | tr -d ' ')"
