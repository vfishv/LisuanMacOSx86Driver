#!/bin/bash
#
# Reproducible macOS 15 / 26 x86_64 CI & Release Build Script for Lisuan LX 7G100 Driver Stack.
# Works on both Apple Silicon (macos-15 / macos-26 cross-compiling to x86_64) and Intel macOS runners.
#
# Builds & packages (strictly x86_64, excluding official closed-source .so per LICENSE):
#   - kexts/LsDRM.kext
#   - kexts/LsGopFB.kext
#   - kexts/LsAudio.kext
#   - kexts/LsAccel.kext
#   - gpubundles/NVMTLDriver.bundle (NVMTLDriver + nvmtl-air-dis + Info.plist)
#   - gpubundles/nvmtl/libnvmtl_translate.dylib
#   - gpubundles/nvmtl/libvulkan_lisuan.dylib
#   - gpubundles/nvmtl/liblsvt_h264.dylib
#   - gpubundles/nvmtl/lisuan_icd.json
#   - gpubundles/nvmtl-allow.txt
#   - apps/LisuanMonitor.app
#   - install.sh / uninstall.sh / BUILD_MANIFEST.txt / LICENSE / README.md / how2Build.md
#
# Optional environment overrides:
#   RELEASE_VERSION       Release tag/version string (default: v<LsDRM_ver>-<short_sha>)
#   TARGET_OS_LABEL       Target OS label for archive naming (e.g. macOS15 or macOS26; default: auto from host)
#   DIST_DIR              Output directory for archive & manifest (default: <repo>/dist)
#   NV_MACOS_DIR          Pre-existing checkout of nullmoth/nvidia-macos-driver (default: clones v3.2)
#   NV_MACOS_TAG          Tag/ref to clone from nullmoth/nvidia-macos-driver (default: v3.2)
#   LISUAN_DISP_DIR       Pre-existing display/ C source dir from lisuangpu-dkms
#   LISUAN_DRIVER_TARBALL Pre-downloaded LisuanTechDriver-v262-*.tar.gz
#   LISUAN_DRIVER_URL     Override download URL for official LisuanTechDriver archive
#   LISUAN_DRIVER_SHA256  Expected SHA-256 of downloaded LisuanTechDriver archive
#   PREBUILT_XLATE_DYLIB  Optional prebuilt x86_64 libnvmtl_translate.dylib (for fast local checks)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DIST_DIR="${DIST_DIR:-$ROOT/dist}"
NV_MACOS_TAG="${NV_MACOS_TAG:-v3.2}"
LISUAN_DRIVER_URL="${LISUAN_DRIVER_URL:-https://lisuantech.oss-cn-shanghai.aliyuncs.com/Public/Uploads/uploadfile/files/20261118/LisuanTechDriver-v262-5896.tar.gz}"
LISUAN_DRIVER_SHA256="${LISUAN_DRIVER_SHA256:-d6c6102df94e0e1a455864ea262f7129a8ef32fcc1bcf1b768d4c690c0e27869}"

SHORT_SHA=$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo "nogit")
FULL_SHA=$(git -C "$ROOT" rev-parse HEAD 2>/dev/null || echo "nogit")
DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$ROOT/ls-drm/Info.plist")
GOP_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$ROOT/ls-gopfb/Info.plist")
AUD_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$ROOT/ls-audio/Info.plist")
ACC_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$ROOT/ls-accel/Info.plist")
MON_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleShortVersionString" "$ROOT/ls-gpu-monitor/Info.plist")

HOST_MAJOR=$(sw_vers -productVersion | awk -F. '{print $1}')
if [ -z "${TARGET_OS_LABEL:-}" ]; then
    if [ "${HOST_MAJOR:-15}" -ge 26 ] 2>/dev/null; then
        TARGET_OS_LABEL="macOS26"
    else
        TARGET_OS_LABEL="macOS15"
    fi
fi
case "$TARGET_OS_LABEL" in
    macOS26) TARGET_OS_NAME="macOS 26 Tahoe" ;;
    macOS15) TARGET_OS_NAME="macOS 15 Sequoia" ;;
    *)       TARGET_OS_NAME="$TARGET_OS_LABEL" ;;
esac

RELEASE_VERSION="${RELEASE_VERSION:-v${DRM_VER}-${SHORT_SHA}}"
ARCHIVE_BASE="Lisuan7G100-${TARGET_OS_LABEL}-x86_64-${RELEASE_VERSION}"

WORK_TMP=$(mktemp -d "${TMPDIR:-/tmp}/ls-ci-build.XXXXXX")
trap 'rm -rf "$WORK_TMP"' EXIT

echo "======================================================================"
echo "  Lisuan LX 7G100 ${TARGET_OS_NAME} x86_64 Release Build"
echo "  Release   : $RELEASE_VERSION (${TARGET_OS_LABEL})"
echo "  Commit    : $FULL_SHA"
echo "  Host      : $(uname -s) $(uname -m) / $(sw_vers -productVersion)"
echo "  SDK       : $(xcrun --sdk macosx --show-sdk-path)"
echo "  Versions  : LsDRM=$DRM_VER  LsGopFB=$GOP_VER  LsAudio=$AUD_VER  LsAccel=$ACC_VER  LisuanMonitor=$MON_VER"
echo "======================================================================"

# ------------------------------------------------------------------------------
# Locate Vulkan headers & zstd
# ------------------------------------------------------------------------------
VK_INC=""
if command -v brew >/dev/null 2>&1; then
    BREW_VK=$(brew --prefix vulkan-headers 2>/dev/null || true)
    if [ -n "$BREW_VK" ] && [ -f "$BREW_VK/include/vulkan/vulkan.h" ]; then
        VK_INC="$BREW_VK/include"
    fi
fi
if [ -z "$VK_INC" ]; then
    for cand in /opt/homebrew/include /usr/local/include; do
        if [ -f "$cand/vulkan/vulkan.h" ]; then VK_INC="$cand"; break; fi
    done
fi
[ -n "$VK_INC" ] || { echo "ERROR: vulkan/vulkan.h not found. Install vulkan-headers (brew install vulkan-headers)." >&2; exit 1; }
echo "  VK_INC    : $VK_INC"

ZSTD_BIN=$(command -v zstd || true)
if [ -z "$ZSTD_BIN" ]; then
    for cand in /opt/homebrew/bin/zstd /usr/local/bin/zstd; do
        if [ -x "$cand" ]; then ZSTD_BIN="$cand"; break; fi
    done
fi

# ------------------------------------------------------------------------------
# 0a. Prepare NullMoth nvidia-macos-driver dependency (for LsAccel headers + translator)
# ------------------------------------------------------------------------------
if [ -z "${NV_MACOS_DIR:-}" ]; then
    NV_MACOS_DIR="$WORK_TMP/nvidia-macos-driver"
    echo "[Deps 1/2] Cloning nullmoth/nvidia-macos-driver (${NV_MACOS_TAG}) ..."
    git clone --depth 1 --branch "$NV_MACOS_TAG" \
        https://github.com/nullmoth/nvidia-macos-driver.git "$NV_MACOS_DIR"
else
    echo "[Deps 1/2] Using existing NV_MACOS_DIR=$NV_MACOS_DIR"
fi
if [ -d "$ROOT/patches" ]; then
    for p in "$ROOT/patches"/*.patch; do
        [ -f "$p" ] || continue
        if git -C "$NV_MACOS_DIR" apply --check "$p" 2>/dev/null; then
            git -C "$NV_MACOS_DIR" apply "$p"
            echo "[Deps 1/2] Applied patch: $(basename "$p")"
        elif git -C "$NV_MACOS_DIR" apply --check --reverse "$p" 2>/dev/null; then
            echo "[Deps 1/2] Patch already applied: $(basename "$p")"
        else
            echo "ERROR: Failed to apply patch $(basename "$p") to $NV_MACOS_DIR" >&2
            exit 1
        fi
    done
fi
export NV_MACOS_DIR

# ------------------------------------------------------------------------------
# 0b. Prepare Lisuan DKMS display/ source (only for compiling LsGopFB.kext; never packaged)
# ------------------------------------------------------------------------------
LISUAN_MOCK_DIR="$WORK_TMP/lisuan-build-deps"
DISP_DST="$LISUAN_MOCK_DIR/driver-analysis/patched-src/display"
mkdir -p "$(dirname "$DISP_DST")"

if [ -n "${LISUAN_DISP_DIR:-}" ] && [ -d "$LISUAN_DISP_DIR" ]; then
    echo "[Deps 2/2] Using existing LISUAN_DISP_DIR=$LISUAN_DISP_DIR"
    cp -R "$LISUAN_DISP_DIR" "$DISP_DST"
else
    TAR_PATH="${LISUAN_DRIVER_TARBALL:-}"
    if [ -z "$TAR_PATH" ] || [ ! -f "$TAR_PATH" ]; then
        TAR_PATH="$WORK_TMP/LisuanTechDriver.tar.gz"
        echo "[Deps 2/2] Downloading official Lisuan DKMS archive for display/ headers ..."
        curl -fsSL --retry 5 --retry-delay 5 --connect-timeout 30 \
            -e "https://www.lisuantech.com/" \
            "$LISUAN_DRIVER_URL" -o "$TAR_PATH"
        GOT_SHA=$(shasum -a 256 "$TAR_PATH" | awk '{print $1}')
        if [ -n "$LISUAN_DRIVER_SHA256" ] && [ "$GOT_SHA" != "$LISUAN_DRIVER_SHA256" ]; then
            echo "ERROR: SHA-256 mismatch for LisuanTechDriver archive!" >&2
            echo "  expected: $LISUAN_DRIVER_SHA256" >&2
            echo "  actual  : $GOT_SHA" >&2
            exit 1
        fi
        echo "  verified SHA-256: $GOT_SHA"
    else
        echo "[Deps 2/2] Extracting display/ from local LISUAN_DRIVER_TARBALL=$TAR_PATH"
    fi
    [ -n "$ZSTD_BIN" ] || { echo "ERROR: zstd is required to unpack lisuangpu-dkms .deb (brew install zstd)." >&2; exit 1; }
    mkdir -p "$WORK_TMP/dkms-unpack"
    tar -xzf "$TAR_PATH" -C "$WORK_TMP/dkms-unpack"
    DKMS_DEB=$(find "$WORK_TMP/dkms-unpack" -name "lisuangpu-dkms-*.deb" | head -n 1)
    [ -n "$DKMS_DEB" ] || { echo "ERROR: lisuangpu-dkms-*.deb not found in archive" >&2; exit 1; }
    mkdir -p "$WORK_TMP/dkms-root"
    /usr/bin/ar -p "$DKMS_DEB" data.tar.zst | "$ZSTD_BIN" -dc | tar -xf - -C "$WORK_TMP/dkms-root"
    EXTRACTED_DISP=$(find "$WORK_TMP/dkms-root/usr/src" -maxdepth 2 -type d -name "display" | head -n 1)
    [ -n "$EXTRACTED_DISP" ] || { echo "ERROR: display/ directory not found in $DKMS_DEB" >&2; exit 1; }
    mv "$EXTRACTED_DISP" "$DISP_DST"
fi
export LISUAN_DIR="$LISUAN_MOCK_DIR"

# ------------------------------------------------------------------------------
# 1. Build 4 Kernel Extensions (strictly x86_64)
# ------------------------------------------------------------------------------
echo "[Build 1/9] LsDRM.kext (v${DRM_VER}) ..."
(cd "$ROOT/ls-drm" && ./build.sh)

echo "[Build 2/9] LsGopFB.kext (v${GOP_VER}) ..."
rm -rf "$ROOT/ls-gopfb/build"
(cd "$ROOT/ls-gopfb" && ./build.sh)

echo "[Build 3/9] LsAudio.kext (v${AUD_VER}) ..."
rm -rf "$ROOT/ls-audio/build"
(cd "$ROOT/ls-audio" && ./build.sh)

echo "[Build 4/9] LsAccel.kext (v${ACC_VER}) ..."
rm -rf "$ROOT/ls-accel/build"
(cd "$ROOT/ls-accel" && ./build.sh)

# ------------------------------------------------------------------------------
# 2. Build libvulkan_lisuan.dylib (x86_64)
# ------------------------------------------------------------------------------
echo "[Build 5/9] libvulkan_lisuan.dylib ..."
(
    cd "$ROOT/ls-vk-bridge"
    rm -f libvulkan_lisuan.dylib
    make libvulkan_lisuan.dylib \
        CFLAGS="-arch x86_64 -mmacosx-version-min=15.0 -O2 -Wall -Wextra -Wno-unused-parameter -I${VK_INC}"
    xcrun install_name_tool -id /Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib libvulkan_lisuan.dylib
    codesign -f -s - libvulkan_lisuan.dylib
)

# ------------------------------------------------------------------------------
# 3. Build NVMTLDriver.bundle (NVMTLDriver + nvmtl-air-dis + Info.plist, x86_64)
# ------------------------------------------------------------------------------
echo "[Build 6/9] NVMTLDriver.bundle (-O2, x86_64) ..."
NVMTL_BUNDLE="$ROOT/ls-metal-plugin/build/NVMTLDriver.bundle"
rm -rf "$NVMTL_BUNDLE"
mkdir -p "$NVMTL_BUNDLE/Contents/MacOS"
cp "$ROOT/ls-metal-plugin/Info.plist" "$NVMTL_BUNDLE/Contents/Info.plist"
plutil -lint "$NVMTL_BUNDLE/Contents/Info.plist"

(
    cd "$ROOT/ls-metal-plugin"
    xcrun clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -g0 -bundle -fobjc-arc \
        -Isrc -Isrc/dlss -I"$VK_INC" \
        -Wno-protocol -Wno-deprecated-declarations -Wno-unused-function \
        -o "$NVMTL_BUNDLE/Contents/MacOS/NVMTLDriver" \
        src/NVMTLDevice.m src/nvmtl_dlss.c src/dlss/elfhost.c src/dlss/lnxlibc.c \
        -framework Foundation -framework Metal -framework IOSurface \
        -framework MetalFX -framework IOKit -liconv
    xcrun clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -g0 -Wall -Wextra -Werror \
        -o "$NVMTL_BUNDLE/Contents/MacOS/nvmtl-air-dis" \
        src/air_dis.c
    codesign -f -s - "$NVMTL_BUNDLE/Contents/MacOS/nvmtl-air-dis"
    codesign -f -s - "$NVMTL_BUNDLE/Contents/MacOS/NVMTLDriver"
)

# ------------------------------------------------------------------------------
# 4. Build libnvmtl_translate.dylib (NullMoth Rust AIR->SPIR-V translator, x86_64)
# ------------------------------------------------------------------------------
XLATE_OUT="$WORK_TMP/libnvmtl_translate.dylib"
if [ -n "${PREBUILT_XLATE_DYLIB:-}" ] && [ -f "$PREBUILT_XLATE_DYLIB" ]; then
    echo "[Build 7/9] Using PREBUILT_XLATE_DYLIB=$PREBUILT_XLATE_DYLIB"
    cp "$PREBUILT_XLATE_DYLIB" "$XLATE_OUT"
else
    echo "[Build 7/9] libnvmtl_translate.dylib (Rust x86_64-apple-darwin) ..."
    export PATH="$HOME/.cargo/bin:$PATH"
    command -v cargo >/dev/null 2>&1 || { echo "ERROR: cargo not found" >&2; exit 1; }
    XLATE_TARGET_DIR="${CARGO_TARGET_DIR:-$WORK_TMP/xlate-target}"
    XLATE_MANIFEST="$NV_MACOS_DIR/translator/wrapper/Cargo.toml"
    RUST_REMAPPING="--remap-path-prefix=${NV_MACOS_DIR}=/src --remap-path-prefix=${HOME}/.cargo=/cargo --remap-path-prefix=${HOME}=/build"

    if command -v rustup >/dev/null 2>&1; then
        rustup target add x86_64-apple-darwin >/dev/null 2>&1 || true
        MACOSX_DEPLOYMENT_TARGET=15.0 \
        RUSTFLAGS="$RUST_REMAPPING" \
        cargo build --release --target x86_64-apple-darwin \
            --manifest-path "$XLATE_MANIFEST" \
            --target-dir "$XLATE_TARGET_DIR"
        cp "$XLATE_TARGET_DIR/x86_64-apple-darwin/release/libnvmtl_translate.dylib" "$XLATE_OUT"
    elif [ "$(uname -m)" = "x86_64" ]; then
        MACOSX_DEPLOYMENT_TARGET=15.0 \
        RUSTFLAGS="$RUST_REMAPPING" \
        cargo build --release \
            --manifest-path "$XLATE_MANIFEST" \
            --target-dir "$XLATE_TARGET_DIR"
        cp "$XLATE_TARGET_DIR/release/libnvmtl_translate.dylib" "$XLATE_OUT"
    else
        echo "ERROR: Cross-compiling Rust on $(uname -m) requires rustup with x86_64-apple-darwin target." >&2
        exit 1
    fi
fi
xcrun strip -S "$XLATE_OUT"
xcrun install_name_tool -id /Library/GPUBundles/nvmtl/libnvmtl_translate.dylib "$XLATE_OUT"
codesign -f -s - "$XLATE_OUT"

# ------------------------------------------------------------------------------
# 5. Build liblsvt_h264.dylib (VideoToolbox VC9000D decode + VC9000E encode, x86_64)
# ------------------------------------------------------------------------------
echo "[Build 8/9] liblsvt_h264.dylib (x86_64) ..."
(
    cd "$ROOT/ls-vpu"
    rm -f liblsvt_h264.dylib
    make liblsvt_h264.dylib CC="xcrun clang -arch x86_64 -mmacosx-version-min=15.0"
    xcrun install_name_tool -id /Library/GPUBundles/nvmtl/liblsvt_h264.dylib liblsvt_h264.dylib
    codesign -f -s - liblsvt_h264.dylib
)

# ------------------------------------------------------------------------------
# 6. Build LisuanMonitor.app (x86_64)
# ------------------------------------------------------------------------------
echo "[Build 9/9] LisuanMonitor.app (v${MON_VER}, x86_64) ..."
MON_APP="$ROOT/ls-gpu-monitor/build/LisuanMonitor.app"
rm -rf "$MON_APP"
mkdir -p "$MON_APP/Contents/MacOS" "$MON_APP/Contents/Resources"
cp "$ROOT/ls-gpu-monitor/Info.plist" "$MON_APP/Contents/Info.plist"
plutil -lint "$MON_APP/Contents/Info.plist"

if [ -f "$ROOT/ls-gpu-monitor/gen_icon.m" ]; then
    (
        cd "$ROOT/ls-gpu-monitor"
        xcrun clang -O2 -fobjc-arc gen_icon.m -framework Cocoa -framework CoreText -o "$WORK_TMP/gen_icon"
        "$WORK_TMP/gen_icon" 1024 "$WORK_TMP/icon_1024.png"
        ICONSET="$WORK_TMP/LisuanMonitor.iconset"
        rm -rf "$ICONSET" && mkdir -p "$ICONSET"
        for s in 16 32 128 256 512; do
            sips -z "$s" "$s" "$WORK_TMP/icon_1024.png" --out "$ICONSET/icon_${s}x${s}.png" >/dev/null
            d=$((s * 2))
            sips -z "$d" "$d" "$WORK_TMP/icon_1024.png" --out "$ICONSET/icon_${s}x${s}@2x.png" >/dev/null
        done
        iconutil -c icns "$ICONSET" -o "$MON_APP/Contents/Resources/LisuanMonitor.icns"
    )
fi

xcrun clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -g0 -Wall -Wextra -fobjc-arc \
    -I"$ROOT/ls-drm" \
    "$ROOT/ls-gpu-monitor/LisuanMonitor.m" \
    -framework Cocoa -framework IOKit -framework Metal -framework QuartzCore \
    -o "$MON_APP/Contents/MacOS/LisuanMonitor"
codesign -f -s - "$MON_APP"

# ------------------------------------------------------------------------------
# 7. Stage release layout
# ------------------------------------------------------------------------------
echo ""
echo "=== Staging Release Package: ${ARCHIVE_BASE} ==="
STAGE="$WORK_TMP/$ARCHIVE_BASE"
mkdir -p "$STAGE/kexts" "$STAGE/gpubundles/nvmtl" "$STAGE/apps"

cp -R "$ROOT/ls-drm/build/LsDRM.kext"            "$STAGE/kexts/"
cp -R "$ROOT/ls-gopfb/build/LsGopFB.kext"        "$STAGE/kexts/"
cp -R "$ROOT/ls-audio/build/LsAudio.kext"        "$STAGE/kexts/"
cp -R "$ROOT/ls-accel/build/LsAccel.kext"        "$STAGE/kexts/"
cp -R "$NVMTL_BUNDLE"                             "$STAGE/gpubundles/NVMTLDriver.bundle"
cp    "$XLATE_OUT"                                "$STAGE/gpubundles/nvmtl/libnvmtl_translate.dylib"
cp    "$ROOT/ls-vk-bridge/libvulkan_lisuan.dylib" "$STAGE/gpubundles/nvmtl/libvulkan_lisuan.dylib"
cp    "$ROOT/ls-vpu/liblsvt_h264.dylib"           "$STAGE/gpubundles/nvmtl/liblsvt_h264.dylib"
cp    "$ROOT/ls-metal-plugin/nvmtl-allow.txt"     "$STAGE/gpubundles/nvmtl-allow.txt"
cp -R "$MON_APP"                                  "$STAGE/apps/LisuanMonitor.app"

cat > "$STAGE/gpubundles/nvmtl/lisuan_icd.json" <<'JSON'
{
  "file_format_version": "1.0.0",
  "ICD": {
    "library_path": "/Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib",
    "api_version": "1.3.246"
  }
}
JSON

cp "$ROOT/tools/release-install.sh"   "$STAGE/install.sh"
cp "$ROOT/tools/release-uninstall.sh" "$STAGE/uninstall.sh"
chmod 755 "$STAGE/install.sh" "$STAGE/uninstall.sh"

for doc in LICENSE README.md README_EN.md how2Build.md; do
    [ -f "$ROOT/$doc" ] && cp "$ROOT/$doc" "$STAGE/$doc"
done

# ------------------------------------------------------------------------------
# 8. Strict Verification Gate
# ------------------------------------------------------------------------------
echo "=== Running Artifact Verification Gate ==="
FAIL=0

check_arch_x86_64() {
    local bin="$1"
    local archs
    archs=$(xcrun lipo -archs "$bin" 2>/dev/null || echo "UNKNOWN")
    if [ "$archs" != "x86_64" ]; then
        echo "  FAIL [arch]: $bin -> $archs (expected x86_64)" >&2
        FAIL=1
    fi
}

check_no_brew_link() {
    local bin="$1"
    if xcrun otool -L "$bin" | grep -qE '/usr/local/|/opt/homebrew/'; then
        echo "  FAIL [dylib-link]: $bin links non-system path:" >&2
        xcrun otool -L "$bin" | grep -E '/usr/local/|/opt/homebrew/' >&2
        FAIL=1
    fi
}

KEXT_BINS=(
    "$STAGE/kexts/LsDRM.kext/Contents/MacOS/LsDRM"
    "$STAGE/kexts/LsGopFB.kext/Contents/MacOS/LsGopFB"
    "$STAGE/kexts/LsAudio.kext/Contents/MacOS/LsAudio"
    "$STAGE/kexts/LsAccel.kext/Contents/MacOS/LsAccel"
)
USER_BINS=(
    "$STAGE/gpubundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
    "$STAGE/gpubundles/NVMTLDriver.bundle/Contents/MacOS/nvmtl-air-dis"
    "$STAGE/gpubundles/nvmtl/libnvmtl_translate.dylib"
    "$STAGE/gpubundles/nvmtl/libvulkan_lisuan.dylib"
    "$STAGE/gpubundles/nvmtl/liblsvt_h264.dylib"
    "$STAGE/apps/LisuanMonitor.app/Contents/MacOS/LisuanMonitor"
)

for b in "${KEXT_BINS[@]}"; do
    check_arch_x86_64 "$b"
    if [ "$(xcrun nm "$b" | grep -c '_kmod_info')" -lt 1 ]; then
        echo "  FAIL [kmod_info]: $b missing _kmod_info" >&2
        FAIL=1
    fi
done

for b in "${USER_BINS[@]}"; do
    check_arch_x86_64 "$b"
    check_no_brew_link "$b"
done

for sym in _vk_icdNegotiateLoaderICDInterfaceVersion _vk_icdGetInstanceProcAddr; do
    if ! xcrun nm -gU "$STAGE/gpubundles/nvmtl/libvulkan_lisuan.dylib" | grep -q "$sym"; then
        echo "  FAIL [symbol]: libvulkan_lisuan.dylib missing $sym" >&2
        FAIL=1
    fi
done

for sym in _LsVTH264_Register _LsVTHEVC_Register _LsVTAV1_Register _LsVTEncH264_Register _LsVTEncHEVC_Register; do
    if ! xcrun nm -gU "$STAGE/gpubundles/nvmtl/liblsvt_h264.dylib" | grep -q "$sym"; then
        echo "  FAIL [symbol]: liblsvt_h264.dylib missing $sym" >&2
        FAIL=1
    fi
done

if [ "$(xcrun nm -gU "$STAGE/gpubundles/nvmtl/libnvmtl_translate.dylib" | wc -l | tr -d ' ')" -lt 5 ]; then
    echo "  FAIL [symbol]: libnvmtl_translate.dylib exports too few symbols" >&2
    FAIL=1
fi

SO_LEAKS=$(find "$STAGE" -name "*.so" || true)
if [ -n "$SO_LEAKS" ]; then
    echo "  FAIL [license]: Proprietary .so found in staging dir: $SO_LEAKS" >&2
    FAIL=1
fi

if [ "$FAIL" != 0 ]; then
    echo "!!! Verification Gate FAILED" >&2
    exit 1
fi
echo "  ALL CHECKS PASSED (10 Mach-O x86_64 binaries, symbols OK, 0 Homebrew links, 0 proprietary .so)"

# ------------------------------------------------------------------------------
# 9. Generate BUILD_MANIFEST.txt, tarball, SHA256SUMS.txt, and RELEASE_NOTES.md
# ------------------------------------------------------------------------------
MANIFEST="$STAGE/BUILD_MANIFEST.txt"
{
    echo "Lisuan LX 7G100 ${TARGET_OS_NAME} (x86_64) Driver Stack — Build Manifest"
    echo "================================================================"
    echo "Target OS       : ${TARGET_OS_NAME} (${TARGET_OS_LABEL})"
    echo "Release Version : ${RELEASE_VERSION}"
    echo "Git Commit      : ${FULL_SHA}"
    echo "Build Date (UTC): $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "Build Host      : $(uname -s) $(uname -m) macOS $(sw_vers -productVersion)"
    echo "Xcode / Clang   : $(xcrun clang --version | head -n 1)"
    echo "macOS SDK       : $(basename "$(xcrun --sdk macosx --show-sdk-path)")"
    echo "NullMoth Ref    : ${NV_MACOS_TAG} ($(git -C "$NV_MACOS_DIR" rev-parse --short HEAD 2>/dev/null || echo 'unknown'))"
    echo ""
    echo "Component Versions:"
    echo "  LsDRM.kext         : ${DRM_VER}"
    echo "  LsGopFB.kext       : ${GOP_VER}"
    echo "  LsAudio.kext       : ${AUD_VER}"
    echo "  LsAccel.kext       : ${ACC_VER}"
    echo "  LisuanMonitor.app  : ${MON_VER}"
    echo ""
    echo "Mach-O Binaries (arch / size / UUID / sha256):"
    for b in "${KEXT_BINS[@]}" "${USER_BINS[@]}"; do
        rel="${b#"$STAGE/"}"
        sz=$(stat -f %z "$b")
        uuid=$(dwarfdump --uuid "$b" 2>/dev/null | awk '{print $2}' | head -n 1)
        sha=$(shasum -a 256 "$b" | awk '{print $1}')
        printf "  %-60s %9s B  UUID=%-36s  sha256=%s\n" "$rel" "$sz" "${uuid:-N/A}" "${sha:0:16}"
    done
    echo ""
    echo "Notice: Official closed-source Linux userspace libraries (libvulkan_gf.so,"
    echo "libSC.so, gf_drv_video.so) are intentionally NOT included per LICENSE."
} > "$MANIFEST"

mkdir -p "$DIST_DIR"
TARBALL="$DIST_DIR/${ARCHIVE_BASE}.tar.gz"
MANIFEST_OUT="$DIST_DIR/BUILD_MANIFEST-${TARGET_OS_LABEL}.txt"
SUMS_OUT="$DIST_DIR/SHA256SUMS-${TARGET_OS_LABEL}.txt"
rm -f "$TARBALL" "$MANIFEST_OUT" "$SUMS_OUT" "$DIST_DIR/SHA256SUMS.txt" "$DIST_DIR/BUILD_MANIFEST.txt" "$DIST_DIR/RELEASE_NOTES.md"

COPYFILE_DISABLE=1 tar -C "$WORK_TMP" -czf "$TARBALL" "$ARCHIVE_BASE"
cp "$MANIFEST" "$MANIFEST_OUT"
cp "$MANIFEST" "$DIST_DIR/BUILD_MANIFEST.txt"
(cd "$DIST_DIR" && shasum -a 256 "${ARCHIVE_BASE}.tar.gz" > "$SUMS_OUT")
cp "$SUMS_OUT" "$DIST_DIR/SHA256SUMS.txt"

cat > "$DIST_DIR/RELEASE_NOTES.md" <<EOF
## Lisuan LX 7G100 ${TARGET_OS_NAME} (x86_64) Driver — \`${RELEASE_VERSION}\`

> **基于稳定基线提交** \`${SHORT_SHA}\`（2026-12-07 稳定代码，全组件经真机冷启动验证）自动交叉编译打包。

### 包含组件（全部为 \`x86_64\`）

| 组件 | 版本 | 说明 |
|---|---|---|
| \`LsDRM.kext\` | **\`${DRM_VER}\`** | 12 GiB VRAM MMU/PT、**64 KiB GPU 显存大页（默认开启）**、**硬件 DCC/CF 80 MiB 压缩池（默认开启）**、独立硬件拷贝环 **Ring1（\`RB_INDEX_GCE\`）**、**2D Tiled 跨进程 \`IOSurface\` 共享显存默认开启（\`SURF_OPEN_V2\`，\`debug.lsdrm_surfshare=1\`，\`row % 32\` 全 7 组 \`dst_sub256\` 硅片验通，\`-lssurfshareoff\` 急停）+ Ring1 GCE 硬件 2D 宏块/子块解块 \`pageoff\`**、**\`SURF_PUBLISH\` VA 区间精准失效 PT 缓存（实机命中率 \`99.88%\`）**、**双向量 PCIe MSI（Vector 0 围栏快路径 + Vector 1 MHB 故障/热告警/可选显示中断，\`-lsnomiscirq\` 急停）**、**A1 硬件时钟门控（默认开启）**、**MCU Boost Lock（1836 → 1998 MHz）**、**Guilty VM 故障隔离**、Ring0 \`mmio_head\` 防套圈 + 64 KiB \`kcmd\` + 非强抢 LRU \`procid\` + \`hw_limit=4\`、真实 DRM \`syncobj\`、开机默认 \`zerocopy=1\`、逐进程 GPU 时间统计、GPU 软复位、MCU 传感器、VC9000D/E VPU VCMD |
| \`LsGopFB.kext\` | **\`${GOP_VER}\`** | 纯单卡双屏原生显示（含 \`LsAmdGopFB\` WSAA 子类）、4K@120Hz + 2K@60Hz 混刷双屏、DP VRR（48–120Hz 孪生模式）、DP HDR10 静态元数据（BT.2020/BT.2100 10-bpc VSC+DRM SDP）、**DP VESA Full Range（0–255 / 0–1023 根治发白，\`debug.lsgopfb_dp_range\` 零灭屏热切）+ 恒等 Gamma 10-bit 旁路**、原生硬件光标、GPU 侧 HAU/ELD DP 音频桥接、单屏热插副屏、DPMS、硬件 VSync Flip 与 Gamma LUT |
| \`LsAudio.kext\` | **\`${AUD_VER}\`** | 独立原生 \`IOAudioFamily\` DP / HDMI 硬件音频驱动（PCI \`4c54:5010\`、Codec \`0x4c545020\`、零 Lilu / 零 \`AppleALC\`、**按需热插拔动态发布仅显示已接显示器 + 稳定端口 UID**、44.1/48/96/192 kHz × 16/24-bit 立体声 LPCM、纯整数无 SSE 裁剪器 + 原生音量/静音滑块、MSI 硬件中断、\`-lsaudiooff\` / \`-lsaudioallpins\` 参数） |
| \`LsAccel.kext\` | **\`${ACC_VER}\`** | 全应用沙箱直连 \`IOAccelerator\` 代理、200/s 内核日志限速、活动监视器整卡遥测 + **逐进程 \`IOAccelSubmitter2\`（\`% GPU\` / \`GPU 时间\`，支持 \`-lsprocstatsoff\`）**、\`IOSurface::getLockSeed()\` ABI v2 零拷贝一致性传递、10-bit \`l10r\` 零拷贝 DMA Blit / \`BGRA\`/\`RGhA\` 转换、跨进程共享显存钉住与硬件 DMA Blit 呈现管线 |
| \`NVMTLDriver.bundle\` | \`-O2\` | Metal 3 / OpenCL 驱动插件（**四波高 Draw-Call 优化：分级精简 \`VkDescriptorSetLayout\` + SPIR-V 紧凑 Binding \`0..33\` + 分 Set 增量绑定 + 零时钟 trace + 零 ARC / \`last_p == p\` / \`UBO_ONLY\` 尾区跳过 + Wave 4 \`buf_addr\` 影子 / \`TEX16\` 16 槽裁剪 / 1024 槽页 / 连续顶点批绑 / O(1) \`supportsFamily:\`（WebGL Aquarium 10,000 条鱼 \`10 → 40 FPS\`，30,000 条鱼 \`25–26 FPS\`，10k-draw 编码 \`19.4×\` / \`132.2 FPS\`）** + 解锁 \`ahead\` 异步提交 + 7G100 默认 BAR0 GDDR6 + 16 槽双缓冲乒乓零拷贝 + Compute PSO SHA-256 缓存 + 16 槽异步上传池 + 融合 \`SurfaceOut\` + 跨进程单平面 \`IOSurface\` 同步顺序加固 + **阶段 1+2A 2D Tiled 跨进程共享显存门控（\`row % 32\` 32B 步长放宽 + 沙箱 \`ls_nvk_surfshare_caps\`/\`pipe()\` 回退令 Chrome/Electron/Safari 全通 + Linear 严保 256B）与弱缓存** + PCIe \`maxTransferRate\` 带宽回退 + **只读共享着色器缓存回退与白名单零排除 \`*\`**，含 \`nvmtl-air-dis\`） |
| \`libnvmtl_translate.dylib\` | NullMoth \`${NV_MACOS_TAG}\` | Apple Metal AIR → Vulkan 1.3 SPIR-V 翻译器（含单元素 \`array<sampler, 1>\` 兼容补丁、\`MTLAttributeFormatHalf3\` 计算 \`[[stage_in]]\` 补丁（登录页 3D Memoji 表情动画）与 v3.2 稳定性改进） |
| \`libvulkan_lisuan.dylib\` | IOKit-first | Vulkan 1.3 桥接与 ELF 宿主加载器（真实 \`drmSyncobjWait\` / 时间线同步、\`libSC.so\` \`MVT::i8\` 移位 DAGCombiner 死循环修复、**\`libvulkan_gf.so\` \`os_wait_from_cpu\` 挂死盲区单调墙钟 + \`LS_GF_SYNC_WAIT\` 升级修补**、**v4 布局导入、\`SURF_OPEN_V2\` 适配与沙箱安全 \`ls_nvk_surfshare_caps\` 探针**，退出 0 泄漏） |
| \`liblsvt_h264.dylib\` | VC9000D + VC9000E | VideoToolbox 硬件解码（H.264 / HEVC / AV1 8/10-bit）+ 硬件编码（H.264 / HEVC） |
| \`LisuanMonitor.app\` | **\`${MON_VER}\`** | 原生菜单栏 + 仪表盘 + \`--once\` CLI 硬件监控应用（金色 7G 图标 + MCU Boost 开关） |

> ⚠️ **合规说明**：依据 [LICENSE](https://github.com/vfishv/LisuanMacOSx86Driver/blob/main/LICENSE)，本 Release **不包含** 砺算官方闭源 Linux 用户态库（\`libvulkan_gf.so\`、\`libSC.so\`、\`gf_drv_video.so\`）。请从 [砺算科技驱动下载中心（Linux / Ubuntu）](https://www.lisuantech.com/driving-center/download?type1=4&type2=7&type3=2) 自行下载官方 Ubuntu 驱动压缩包。

---

### 安装方法

1. **前置要求**：
   - ${TARGET_OS_NAME}（\`x86_64\`），已关闭 SIP 并安装匹配当前系统 Build 的 KDK（\`/Library/Developer/KDKs/\`）；
   - OpenCore \`boot-args\` 必须包含：\`amfi=0x80 amfi_get_out_of_my_way=0x1\`；
   - 安装 Homebrew 运行时依赖：\`brew install llvm z3 zstd gcc expat\`。
2. **解压并运行安装脚本**（传入从官网下载的 Ubuntu 驱动压缩包以自动提取 3 个 \`.so\`）：
   \`\`\`bash
   tar -xzf ${ARCHIVE_BASE}.tar.gz
   cd ${ARCHIVE_BASE}
   sudo bash ./install.sh --lisuan-tar ~/Downloads/LisuanTechDriver-*.tar.gz
   \`\`\`
3. **冷启动（必做）**：关机 → **拔掉主机 AC 电源 30 秒** → 重新开机。
4. **开机核对**：
   \`\`\`bash
   kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'
   \`\`\`

---

### 构建清单（\`BUILD_MANIFEST.txt\`）

\`\`\`text
$(cat "$MANIFEST")
\`\`\`
EOF

echo ""
echo "✅ Release archive ready:"
ls -lh "$TARBALL" "$DIST_DIR/SHA256SUMS.txt"
cat "$DIST_DIR/SHA256SUMS.txt"
