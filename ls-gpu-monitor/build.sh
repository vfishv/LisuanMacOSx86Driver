#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

APP="build/LisuanMonitor.app"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
cp Info.plist "$APP/Contents/Info.plist"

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
