#!/bin/bash
#
# Lisuan LX 7G100 macOS 15 / 26 (x86_64) Release Installer
#
# Usage:
#   sudo bash ./install.sh [--lisuan-tar /path/to/LisuanTechDriver-*.tar.gz] [--userspace-only] [--no-app]
#
# Notes:
#   - Official closed-source Linux userspace libraries (libvulkan_gf.so, libSC.so, gf_drv_video.so)
#     are NOT included in this release archive per LICENSE. Download the official Ubuntu driver from:
#       https://www.lisuantech.com/driving-center/download?type1=4&type2=7&type3=2
#     and pass --lisuan-tar <file> (or copy them manually into /Library/GPUBundles/nvmtl/linux/).
#   - Required OpenCore boot-args (SIP disabled):
#       amfi=0x80 amfi_get_out_of_my_way=0x1
#   - After kext / AuxKC installation, perform a COLD BOOT (power off -> unplug AC 30s -> power on).
set -euo pipefail

if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "ERROR: Please run as root: sudo bash $0 $*" >&2
    exit 1
fi

if [ "$(uname -m)" != "x86_64" ]; then
    echo "ERROR: This driver package targets x86_64 macOS 15 / 26 only (detected $(uname -m))." >&2
    exit 1
fi

PKG_DIR="$(cd "$(dirname "$0")" && pwd)"
LISUAN_TAR=""
USERSPACE_ONLY=0
INSTALL_APP=1

while [ $# -gt 0 ]; do
    case "$1" in
        --lisuan-tar)
            [ $# -ge 2 ] || { echo "ERROR: --lisuan-tar requires a file path" >&2; exit 2; }
            LISUAN_TAR="$2"
            shift 2
            ;;
        --userspace-only)
            USERSPACE_ONLY=1
            shift
            ;;
        --no-app)
            INSTALL_APP=0
            shift
            ;;
        -h|--help)
            sed -n '2,16p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "ERROR: Unknown option: $1" >&2
            exit 2
            ;;
    esac
done

STAMP=$(date +%Y%m%d-%H%M%S)
DST_GPU="/Library/GPUBundles"
DST_NV="$DST_GPU/nvmtl"
DST_LINUX="$DST_NV/linux"

echo "=== Lisuan LX 7G100 macOS 15 / 26 Driver Installer ==="
echo "  Package : $PKG_DIR"
echo "  Mode    : $([ "$USERSPACE_ONLY" = 1 ] && echo "userspace-only" || echo "full (kexts + AuxKC + userspace)")"
echo ""

# ------------------------------------------------------------------------------
# 1. Userspace GPU bundle (/Library/GPUBundles)
# ------------------------------------------------------------------------------
echo "[1/4] Installing userspace Metal / Vulkan / VideoToolbox bundle -> $DST_GPU"
mkdir -p "$DST_NV" "$DST_LINUX"

# Backup existing NVMTLDriver if present
if [ -f "$DST_GPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver" ]; then
    cp -p "$DST_GPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver" \
          "$DST_GPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver.bak-${STAMP}" || true
fi

# Preserve any existing staged air-runtime when replacing NVMTLDriver.bundle
SAVED_AIR=""
if [ -d "$DST_GPU/NVMTLDriver.bundle/Contents/MacOS/air-runtime" ]; then
    SAVED_AIR="/tmp/ls-saved-air-runtime-${STAMP}"
    rm -rf "$SAVED_AIR"
    mv "$DST_GPU/NVMTLDriver.bundle/Contents/MacOS/air-runtime" "$SAVED_AIR"
fi

rm -rf "$DST_GPU/NVMTLDriver.bundle"
cp -R "$PKG_DIR/gpubundles/NVMTLDriver.bundle" "$DST_GPU/NVMTLDriver.bundle"

if [ -n "$SAVED_AIR" ] && [ -d "$SAVED_AIR" ]; then
    mv "$SAVED_AIR" "$DST_GPU/NVMTLDriver.bundle/Contents/MacOS/air-runtime"
fi

for lib in libnvmtl_translate.dylib libvulkan_lisuan.dylib liblsvt_h264.dylib; do
    rm -f "$DST_NV/$lib"
    cp "$PKG_DIR/gpubundles/nvmtl/$lib" "$DST_NV/$lib"
    install_name_tool -id "$DST_NV/$lib" "$DST_NV/$lib" 2>/dev/null || true
done

cp -f "$PKG_DIR/gpubundles/nvmtl/lisuan_icd.json" "$DST_NV/lisuan_icd.json"

if [ ! -f "$DST_GPU/nvmtl-allow.txt" ]; then
    cp "$PKG_DIR/gpubundles/nvmtl-allow.txt" "$DST_GPU/nvmtl-allow.txt"
else
    echo "  (keeping existing $DST_GPU/nvmtl-allow.txt)"
fi

# ------------------------------------------------------------------------------
# 2. Stage sandbox-safe Homebrew runtime dylibs (LLVM air-runtime + GCC + expat)
# ------------------------------------------------------------------------------
echo "[2/4] Checking sandbox-safe Homebrew runtime dylibs (/usr/local/opt)"
MISSING_BREW=()

AIR_RT="$DST_GPU/NVMTLDriver.bundle/Contents/MacOS/air-runtime"
LLVM_LIB="/usr/local/opt/llvm/lib/libLLVM.dylib"
ZSTD_LIB="/usr/local/opt/zstd/lib/libzstd.1.dylib"

if [ -f "$LLVM_LIB" ]; then
    mkdir -p "$AIR_RT"
    cp -fL "$LLVM_LIB" "$AIR_RT/libLLVM.dylib"
    chmod 755 "$AIR_RT/libLLVM.dylib"
    install_name_tool -id "@loader_path/libLLVM.dylib" "$AIR_RT/libLLVM.dylib" 2>/dev/null || true

    # Dynamically stage libz3 referenced by libLLVM.dylib (version-agnostic)
    Z3_REF=$(otool -L "$AIR_RT/libLLVM.dylib" | awk '/libz3/{print $1; exit}')
    if [ -n "${Z3_REF:-}" ]; then
        Z3_BASE=$(basename "$Z3_REF")
        Z3_SRC=""
        for cand in "$Z3_REF" "/usr/local/opt/z3/lib/$Z3_BASE" "/usr/local/lib/$Z3_BASE"; do
            if [ -f "$cand" ]; then Z3_SRC="$cand"; break; fi
        done
        if [ -n "$Z3_SRC" ]; then
            cp -fL "$Z3_SRC" "$AIR_RT/$Z3_BASE"
            chmod 755 "$AIR_RT/$Z3_BASE"
            install_name_tool -id "@loader_path/$Z3_BASE" "$AIR_RT/$Z3_BASE" 2>/dev/null || true
            install_name_tool -change "$Z3_REF" "@loader_path/$Z3_BASE" "$AIR_RT/libLLVM.dylib" 2>/dev/null || true
            codesign -f -s - "$AIR_RT/$Z3_BASE" >/dev/null 2>&1 || true
        else
            MISSING_BREW+=("z3")
        fi
    fi

    ZSTD_REF=$(otool -L "$AIR_RT/libLLVM.dylib" | awk '/libzstd/{print $1; exit}')
    if [ -n "${ZSTD_REF:-}" ]; then
        ZSTD_BASE=$(basename "$ZSTD_REF")
        ZSTD_SRC=""
        for cand in "$ZSTD_REF" "$ZSTD_LIB" "/usr/local/lib/$ZSTD_BASE"; do
            if [ -f "$cand" ]; then ZSTD_SRC="$cand"; break; fi
        done
        if [ -n "$ZSTD_SRC" ]; then
            cp -fL "$ZSTD_SRC" "$AIR_RT/$ZSTD_BASE"
            chmod 755 "$AIR_RT/$ZSTD_BASE"
            install_name_tool -id "@loader_path/$ZSTD_BASE" "$AIR_RT/$ZSTD_BASE" 2>/dev/null || true
            install_name_tool -change "$ZSTD_REF" "@loader_path/$ZSTD_BASE" "$AIR_RT/libLLVM.dylib" 2>/dev/null || true
            codesign -f -s - "$AIR_RT/$ZSTD_BASE" >/dev/null 2>&1 || true
        else
            MISSING_BREW+=("zstd")
        fi
    fi

    codesign -f -s - "$AIR_RT/libLLVM.dylib" >/dev/null 2>&1 || true
    echo "  staged air-runtime -> $AIR_RT"
elif [ ! -f "$AIR_RT/libLLVM.dylib" ]; then
    MISSING_BREW+=("llvm" "z3" "zstd")
fi

GCC_DIR="/usr/local/opt/gcc/lib/gcc/current"
if [ -f "$GCC_DIR/libgcc_s.1.1.dylib" ] && [ -f "$GCC_DIR/libstdc++.6.dylib" ]; then
    cp -fL "$GCC_DIR/libgcc_s.1.1.dylib" "$DST_NV/libgcc_s.1.1.dylib"
    cp -fL "$GCC_DIR/libstdc++.6.dylib"  "$DST_NV/libstdc++.6.dylib"
    chmod 755 "$DST_NV/libgcc_s.1.1.dylib" "$DST_NV/libstdc++.6.dylib"
    install_name_tool -id "@loader_path/libgcc_s.1.1.dylib" "$DST_NV/libgcc_s.1.1.dylib" 2>/dev/null || true
    install_name_tool -id "@loader_path/libstdc++.6.dylib"  "$DST_NV/libstdc++.6.dylib"  2>/dev/null || true
    OLD_GCC=$(otool -L "$DST_NV/libstdc++.6.dylib" | awk '/libgcc_s/{print $1; exit}')
    if [ -n "${OLD_GCC:-}" ]; then
        install_name_tool -change "$OLD_GCC" "@loader_path/libgcc_s.1.1.dylib" "$DST_NV/libstdc++.6.dylib" 2>/dev/null || true
    fi
    echo "  staged GNU C++ runtime -> $DST_NV"
elif [ ! -f "$DST_NV/libstdc++.6.dylib" ]; then
    MISSING_BREW+=("gcc")
fi

if [ -f "/usr/local/opt/expat/lib/libexpat.1.dylib" ]; then
    cp -fL "/usr/local/opt/expat/lib/libexpat.1.dylib" "$DST_NV/libexpat.1.dylib"
    chmod 755 "$DST_NV/libexpat.1.dylib"
    install_name_tool -id "@loader_path/libexpat.1.dylib" "$DST_NV/libexpat.1.dylib" 2>/dev/null || true
    echo "  staged libexpat -> $DST_NV"
elif [ ! -f "$DST_NV/libexpat.1.dylib" ]; then
    MISSING_BREW+=("expat")
fi

# Optional extraction of proprietary Lisuan Linux userspace .so from user's official tarball
if [ -n "$LISUAN_TAR" ]; then
    echo "  extracting official Lisuan Linux .so from $LISUAN_TAR ..."
    [ -f "$LISUAN_TAR" ] || { echo "ERROR: File not found: $LISUAN_TAR" >&2; exit 2; }
    ZSTD_BIN=$(command -v zstd || echo "/usr/local/bin/zstd")
    [ -x "$ZSTD_BIN" ] || { echo "ERROR: zstd is required to unpack .deb (brew install zstd)" >&2; exit 2; }
    TMP_EXT=$(mktemp -d "/tmp/ls-so-extract.XXXXXX")
    trap 'rm -rf "$TMP_EXT"' EXIT
    tar -xzf "$LISUAN_TAR" -C "$TMP_EXT"
    LIB_DEB=$(find "$TMP_EXT" -name "lisuangpu-lib-*.deb" | head -n 1)
    [ -n "$LIB_DEB" ] || { echo "ERROR: lisuangpu-lib-*.deb not found inside $LISUAN_TAR" >&2; exit 2; }
    DATA_MEM=$(/usr/bin/ar t "$LIB_DEB" | grep '^data\.tar' | head -n 1)
    mkdir -p "$TMP_EXT/root"
    case "$DATA_MEM" in
        *.zst) /usr/bin/ar p "$LIB_DEB" "$DATA_MEM" | "$ZSTD_BIN" -dc | tar -xf - -C "$TMP_EXT/root" ;;
        *.xz)  /usr/bin/ar p "$LIB_DEB" "$DATA_MEM" | tar -xJf - -C "$TMP_EXT/root" ;;
        *.gz)  /usr/bin/ar p "$LIB_DEB" "$DATA_MEM" | tar -xzf - -C "$TMP_EXT/root" ;;
        *)     /usr/bin/ar p "$LIB_DEB" "$DATA_MEM" | tar -xf - -C "$TMP_EXT/root" ;;
    esac
    for so in libvulkan_gf.so libSC.so gf_drv_video.so; do
        FOUND=$(find "$TMP_EXT/root" -name "$so" -type f | head -n 1)
        if [ -n "$FOUND" ]; then
            cp -f "$FOUND" "$DST_LINUX/$so"
            echo "  installed $DST_LINUX/$so"
        fi
    done
fi

# Stash clean _windowserver-only shader caches before recursive root:wheel chown (#503)
CACHE_TMP=$(mktemp -d "/tmp/ls-shader-cache.XXXXXX")
for c in aircache spvcache sccache; do
    if [ -d "$DST_NV/$c" ]; then
        if [ -z "$(find "$DST_NV/$c" \( ! -user _windowserver -o -perm -o+w -o -perm -g+w \) -print -quit 2>/dev/null)" ]; then
            mv "$DST_NV/$c" "$CACHE_TMP/$c"
        else
            rm -rf "$DST_NV/$c"
            echo "  note: rebuilt $DST_NV/$c cleanly for _windowserver (was not _windowserver-only)"
        fi
    fi
done

chown -R root:wheel "$DST_GPU/NVMTLDriver.bundle" "$DST_NV" "$DST_GPU/nvmtl-allow.txt"
chmod -R go-w "$DST_GPU/NVMTLDriver.bundle" "$DST_NV"
chmod 755 "$DST_GPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver" \
          "$DST_GPU/NVMTLDriver.bundle/Contents/MacOS/nvmtl-air-dis" \
          "$DST_NV/"*.dylib 2>/dev/null || true
chmod 644 "$DST_GPU/nvmtl-allow.txt" "$DST_NV/lisuan_icd.json"
codesign -f -s - "$DST_GPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver" \
                 "$DST_GPU/NVMTLDriver.bundle/Contents/MacOS/nvmtl-air-dis" \
                 "$DST_NV/"*.dylib >/dev/null 2>&1 || true

# Shared shader caches (#503): MUST run AFTER recursive chown/chmod above so WindowServer keeps write access
for c in aircache spvcache sccache; do
    if [ -d "$CACHE_TMP/$c" ]; then
        mv "$CACHE_TMP/$c" "$DST_NV/$c"
    else
        mkdir -p "$DST_NV/$c"
    fi
    chown -R _windowserver:wheel "$DST_NV/$c"
    chmod 0755 "$DST_NV/$c"
done
rm -rf "$CACHE_TMP"

# ------------------------------------------------------------------------------
# 3. LisuanMonitor.app
# ------------------------------------------------------------------------------
if [ "$INSTALL_APP" = 1 ] && [ -d "$PKG_DIR/apps/LisuanMonitor.app" ]; then
    echo "[3/4] Installing LisuanMonitor.app -> /Applications/LisuanMonitor.app"
    rm -rf "/Applications/LisuanMonitor.app"
    cp -R "$PKG_DIR/apps/LisuanMonitor.app" "/Applications/LisuanMonitor.app"
    chown -R root:admin "/Applications/LisuanMonitor.app"
    chmod -R go-w "/Applications/LisuanMonitor.app"
    codesign -f -s - "/Applications/LisuanMonitor.app" >/dev/null 2>&1 || true
else
    echo "[3/4] Skipping LisuanMonitor.app"
fi

# ------------------------------------------------------------------------------
# 4. Kernel extensions & AuxKC rebuild
# ------------------------------------------------------------------------------
if [ "$USERSPACE_ONLY" = 0 ]; then
    echo "[4/4] Installing kexts -> /Library/Extensions and rebuilding AuxKC"
    for k in LsDRM.kext LsGopFB.kext LsAudio.kext LsAccel.kext; do
        SRC_K="$PKG_DIR/kexts/$k"
        DST_K="/Library/Extensions/$k"
        [ -d "$SRC_K" ] || { echo "ERROR: Missing $SRC_K" >&2; exit 2; }
        rm -rf "$DST_K"
        cp -R "$SRC_K" "$DST_K"
        chown -R root:wheel "$DST_K"
        chmod -R 755 "$DST_K"
    done

    EXP_DRM=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$PKG_DIR/kexts/LsDRM.kext/Contents/Info.plist")
    EXP_GOP=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$PKG_DIR/kexts/LsGopFB.kext/Contents/Info.plist")
    EXP_AUD=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$PKG_DIR/kexts/LsAudio.kext/Contents/Info.plist")
    EXP_ACC=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$PKG_DIR/kexts/LsAccel.kext/Contents/Info.plist")

    KERNEL=/System/Library/Kernels/kernel
    BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
    SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
    TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
    TMPKC="/tmp/AuxKC-Lisuan-${EXP_DRM}-${STAMP}.kc"

    rm -f "$TMPKC"
    ELIDE_ARGS=()
    if [ "$(/usr/bin/uname -r | /usr/bin/awk -F. '{print $1}')" -ge 25 ]; then
        ELIDE_ARGS+=(--elide-identifier com.apple.driver.AppleCentauriManager --elide-identifier com.apple.driver.AppleSunrise)
    fi
    kmutil create -n aux --no-variant-extension -z --force \
        ${ELIDE_ARGS[@]+"${ELIDE_ARGS[@]}"} \
        -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
        -r /Library/Extensions -A "$TMPKC"

    INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
        | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
    echo "$INSPECT"

    GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
    GOT_GOP=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')
    GOT_AUD=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAudio" {print $2}')
    GOT_ACC=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')

    if [ "$GOT_DRM" != "$EXP_DRM" ] || [ "$GOT_GOP" != "$EXP_GOP" ] || [ "$GOT_AUD" != "$EXP_AUD" ] || [ "$GOT_ACC" != "$EXP_ACC" ]; then
        echo "ERROR: AuxKC inspection mismatch: DRM=$GOT_DRM(exp $EXP_DRM) GOP=$GOT_GOP(exp $EXP_GOP) AUD=$GOT_AUD(exp $EXP_AUD) ACC=$GOT_ACC(exp $EXP_ACC)" >&2
        echo "System AuxKC was NOT modified." >&2
        exit 2
    fi

    if [ -f "$TARGET" ]; then
        cp -p "$TARGET" "${TARGET}.bak-${STAMP}"
        echo "  backed up previous AuxKC -> ${TARGET}.bak-${STAMP}"
    fi
    mv "$TMPKC" "$TARGET"
    chown root:wheel "$TARGET"
    chmod 644 "$TARGET"
else
    echo "[4/4] Skipping kexts & AuxKC (--userspace-only)"
fi

echo ""
echo "======================================================================"
echo "  Installation complete!"
echo "======================================================================"

if [ ${#MISSING_BREW[@]} -gt 0 ]; then
    echo "WARNING: Missing Homebrew runtime libraries (${MISSING_BREW[*]})."
    echo "  Run as your normal user, then re-run 'sudo bash ./install.sh --userspace-only':"
    echo "    brew install llvm z3 zstd gcc expat"
    echo ""
fi

MISSING_SO=()
for so in libvulkan_gf.so libSC.so gf_drv_video.so; do
    [ -f "$DST_LINUX/$so" ] || MISSING_SO+=("$so")
done
if [ ${#MISSING_SO[@]} -gt 0 ]; then
    echo "ACTION REQUIRED: Missing official Lisuan Linux libraries in $DST_LINUX/:"
    echo "  ${MISSING_SO[*]}"
    echo "  Download the official Ubuntu driver from:"
    echo "    https://www.lisuantech.com/driving-center/download?type1=4&type2=7&type3=2"
    echo "  Then run:"
    echo "    sudo bash ./install.sh --userspace-only --lisuan-tar ~/Downloads/LisuanTechDriver-*.tar.gz"
    echo ""
fi

echo "Verify OpenCore boot-args include:  amfi=0x80 amfi_get_out_of_my_way=0x1"
if [ "$USERSPACE_ONLY" = 0 ]; then
    echo "NEXT STEP: Perform a COLD BOOT (Shut down -> unplug AC power 30s -> power on)."
    echo "After boot, verify loaded kexts with:"
    echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'"
fi
