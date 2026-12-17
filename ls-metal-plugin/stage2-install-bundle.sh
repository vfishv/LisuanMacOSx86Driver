#!/bin/bash
#
# stage2-install-bundle.sh - Pure userspace deployment of Stage 2 Metal 3 stack
#                            into /Library/GPUBundles/ (NO REBOOT REQUIRED!).
#
# Installs:
#   /Library/GPUBundles/NVMTLDriver.bundle
#   /Library/GPUBundles/nvmtl-allow.txt
#   /Library/GPUBundles/nvmtl/libnvmtl_translate.dylib
#   /Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib
#   /Library/GPUBundles/nvmtl/lisuan_icd.json
#   /Library/GPUBundles/nvmtl/linux/{libvulkan_gf.so, libSC.so}
#   /Library/GPUBundles/nvmtl/{libgcc_s.1.1.dylib, libstdc++.6.dylib, libexpat.1.dylib} (sandbox-safe!)
#
# Risk: [零风险] 纯用户态文件部署，不修改内核或 AuxKC；卸载只需 rm -rf 上述路径。
# Usage: sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-metal-plugin/stage2-install-bundle.sh
set -euo pipefail

if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
USER_HOME=$(eval echo ~${SUDO_USER:-$USER})
LINUX_DIR="${LISUAN_DIR:-$USER_HOME/Downloads/Lisuan}/driver-analysis/lib/usr/lib/x86_64-linux-gnu"
DST="/Library/GPUBundles"
NV="$DST/nvmtl"

mkdir -p "$NV/linux"

echo "[1/5] Installing NVMTLDriver.bundle -> $DST/NVMTLDriver.bundle"
if [ ! -x "$ROOT/ls-metal-plugin/build/NVMTLDriver.bundle/Contents/MacOS/nvmtl-air-dis" ]; then
    xcrun clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -Wall -Wextra -Werror \
        -o "$ROOT/ls-metal-plugin/build/NVMTLDriver.bundle/Contents/MacOS/nvmtl-air-dis" \
        "$ROOT/ls-metal-plugin/src/air_dis.c"
fi
rm -rf "$DST/NVMTLDriver.bundle"
cp -R "$ROOT/ls-metal-plugin/build/NVMTLDriver.bundle" "$DST/NVMTLDriver.bundle"

AIR_RT="$DST/NVMTLDriver.bundle/Contents/MacOS/air-runtime"
if [ -f "/usr/local/opt/llvm/lib/libLLVM.dylib" ]; then
    echo "[1b/5] Staging sandbox-safe air-runtime (libLLVM + z3 + zstd) -> $AIR_RT"
    mkdir -p "$AIR_RT"
    cp -fL "/usr/local/opt/llvm/lib/libLLVM.dylib" "$AIR_RT/libLLVM.dylib"
    cp -fL "/usr/local/opt/z3/lib/libz3.5.4.dylib" "$AIR_RT/libz3.5.4.dylib"
    cp -fL "/usr/local/opt/zstd/lib/libzstd.1.dylib" "$AIR_RT/libzstd.1.dylib"
    chmod 755 "$AIR_RT/libLLVM.dylib" "$AIR_RT/libz3.5.4.dylib" "$AIR_RT/libzstd.1.dylib"
    install_name_tool -id "@loader_path/libz3.5.4.dylib" "$AIR_RT/libz3.5.4.dylib" 2>/dev/null || true
    install_name_tool -id "@loader_path/libzstd.1.dylib" "$AIR_RT/libzstd.1.dylib" 2>/dev/null || true
    install_name_tool -id "@loader_path/libLLVM.dylib" "$AIR_RT/libLLVM.dylib" 2>/dev/null || true
    install_name_tool -change "/usr/local/opt/z3/lib/libz3.5.4.dylib" "@loader_path/libz3.5.4.dylib" "$AIR_RT/libLLVM.dylib" 2>/dev/null || true
    install_name_tool -change "/usr/local/opt/zstd/lib/libzstd.1.dylib" "@loader_path/libzstd.1.dylib" "$AIR_RT/libLLVM.dylib" 2>/dev/null || true
    codesign -f -s - "$AIR_RT/libz3.5.4.dylib" "$AIR_RT/libzstd.1.dylib" "$AIR_RT/libLLVM.dylib" >/dev/null 2>&1 || true
fi

echo "[2/5] Installing libnvmtl_translate.dylib & libvulkan_lisuan.dylib -> $NV/"
cp -f "$ROOT/ls-vk-bridge/xlate-target/release/libnvmtl_translate.dylib" "$NV/libnvmtl_translate.dylib"
cp -f "$ROOT/ls-vk-bridge/libvulkan_lisuan.dylib" "$NV/libvulkan_lisuan.dylib"
install_name_tool -id "$NV/libnvmtl_translate.dylib" "$NV/libnvmtl_translate.dylib" 2>/dev/null || true
install_name_tool -id "$NV/libvulkan_lisuan.dylib" "$NV/libvulkan_lisuan.dylib" 2>/dev/null || true

cat > "$NV/lisuan_icd.json" <<'JSON'
{
  "file_format_version": "1.0.0",
  "ICD": {
    "library_path": "/Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib",
    "api_version": "1.3.246"
  }
}
JSON

echo "[3/5] Installing Lisuan Linux ICD & compiler -> $NV/linux/"
cp -f "$LINUX_DIR/libvulkan_gf.so" "$NV/linux/libvulkan_gf.so"
cp -f "$LINUX_DIR/libSC.so" "$NV/linux/libSC.so"

echo "[4/5] Staging sandbox-safe GNU runtime dylibs -> $NV/"
GCC_DIR="/usr/local/opt/gcc/lib/gcc/current"
if [ -f "$GCC_DIR/libgcc_s.1.1.dylib" ] && [ -f "$GCC_DIR/libstdc++.6.dylib" ]; then
    cp -fL "$GCC_DIR/libgcc_s.1.1.dylib" "$NV/libgcc_s.1.1.dylib"
    cp -fL "$GCC_DIR/libstdc++.6.dylib"  "$NV/libstdc++.6.dylib"
    chmod 755 "$NV/libgcc_s.1.1.dylib" "$NV/libstdc++.6.dylib"
    install_name_tool -id "@loader_path/libgcc_s.1.1.dylib" "$NV/libgcc_s.1.1.dylib" 2>/dev/null || true
    install_name_tool -id "@loader_path/libstdc++.6.dylib"  "$NV/libstdc++.6.dylib"  2>/dev/null || true
    # Rewrite any /usr/local reference inside libstdc++.6.dylib to @loader_path/libgcc_s.1.1.dylib
    OLD_GCC=$(otool -L "$NV/libstdc++.6.dylib" | awk '/libgcc_s/{print $1; exit}')
    if [ -n "${OLD_GCC:-}" ]; then
        install_name_tool -change "$OLD_GCC" "@loader_path/libgcc_s.1.1.dylib" "$NV/libstdc++.6.dylib" 2>/dev/null || true
    fi
fi
if [ -f "/usr/local/opt/expat/lib/libexpat.1.dylib" ]; then
    cp -fL "/usr/local/opt/expat/lib/libexpat.1.dylib" "$NV/libexpat.1.dylib"
    chmod 755 "$NV/libexpat.1.dylib"
    install_name_tool -id "@loader_path/libexpat.1.dylib" "$NV/libexpat.1.dylib" 2>/dev/null || true
fi

echo "[5/5] Writing $DST/nvmtl-allow.txt & fixing ownership + ad-hoc signatures"
if [ ! -f "$DST/nvmtl-allow.txt" ]; then
    printf "# Stage 2/3B strict allow-list (WindowServer only runs when debug.lsaccel_headless=0)\nstage2_metal_test\nWindowServer\n" > "$DST/nvmtl-allow.txt"
elif ! grep -qx "WindowServer" "$DST/nvmtl-allow.txt"; then
    printf "WindowServer\n" >> "$DST/nvmtl-allow.txt"
fi

# Stash clean _windowserver-only shader caches before recursive root:wheel chown (#503)
CACHE_TMP=$(mktemp -d "/tmp/ls-shader-cache.XXXXXX")
trap 'rm -rf "$CACHE_TMP"' EXIT
for c in aircache spvcache sccache; do
    if [ -d "$NV/$c" ]; then
        if [ -z "$(find "$NV/$c" \( ! -user _windowserver -o -perm -o+w -o -perm -g+w \) -print -quit 2>/dev/null)" ]; then
            mv "$NV/$c" "$CACHE_TMP/$c"
        else
            rm -rf "$NV/$c"
            echo "  note: rebuilt $NV/$c cleanly for _windowserver (was not _windowserver-only)"
        fi
    fi
done

chown -R root:wheel "$DST/NVMTLDriver.bundle" "$NV" "$DST/nvmtl-allow.txt"
chmod -R go-w "$DST/NVMTLDriver.bundle" "$NV"
chmod 644 "$DST/nvmtl-allow.txt" "$NV/lisuan_icd.json"
codesign -f -s - "$DST/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver" "$NV/"*.dylib >/dev/null 2>&1 || true

# Shared shader caches (#503): MUST run AFTER recursive chown/chmod above so WindowServer keeps write access
for c in aircache spvcache sccache; do
    if [ -d "$CACHE_TMP/$c" ]; then
        mv "$CACHE_TMP/$c" "$NV/$c"
    else
        mkdir -p "$NV/$c"
    fi
    chown -R _windowserver:wheel "$NV/$c"
    chmod 0755 "$NV/$c"
done

echo ""
echo "=== Stage 2 Userspace Bundle Deployed (NO REBOOT NEEDED) ==="
ls -lh "$DST/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver" "$NV/"*.dylib "$NV/linux/"*.so
