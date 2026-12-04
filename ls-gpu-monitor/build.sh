#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

APP="build/LisuanMonitor.app"
ICNS="build/LisuanMonitor.icns"

mkdir -p build

# ---- 图标：gen_icon.m 更新或 icns 缺失时重新生成 ----
if [ ! -f "$ICNS" ] || [ gen_icon.m -nt "$ICNS" ]; then
    clang -O2 -fobjc-arc gen_icon.m -framework Cocoa -framework CoreText -o build/gen_icon
    ./build/gen_icon 1024 build/icon_1024.png

    ICONSET="build/LisuanMonitor.iconset"
    rm -rf "$ICONSET"
    mkdir -p "$ICONSET"
    for s in 16 32 128 256 512; do
        sips -z "$s" "$s" build/icon_1024.png --out "$ICONSET/icon_${s}x${s}.png" >/dev/null
        d=$((s * 2))
        sips -z "$d" "$d" build/icon_1024.png --out "$ICONSET/icon_${s}x${s}@2x.png" >/dev/null
    done
    iconutil -c icns "$ICONSET" -o "$ICNS"
    echo "ICON: $ICNS"
fi

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
cp Info.plist "$APP/Contents/Info.plist"
cp "$ICNS" "$APP/Contents/Resources/LisuanMonitor.icns"

clang -O2 -Wall -Wextra -fobjc-arc \
    -I../ls-drm \
    LisuanMonitor.m \
    -framework Cocoa \
    -framework IOKit \
    -framework Metal \
    -framework QuartzCore \
    -o "$APP/Contents/MacOS/LisuanMonitor"

codesign --force --sign - "$APP"
echo "BUILT: $(pwd)/$APP"
