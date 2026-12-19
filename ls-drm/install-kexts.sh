#!/bin/bash
#
# Unified Lisuan 7G100 kernel extension (kext) installer & AuxKC rebuilder.
# 统一内核扩展安装与 Auxiliary Kernel Collection (AuxKC) 重建脚本。
#
# Usage / 用法:
#   sudo bash ls-drm/install-kexts.sh                  # Install all 4 kexts (LsDRM LsAccel LsGopFB LsAudio)
#   sudo bash ls-drm/install-kexts.sh LsDRM LsGopFB    # Install only selected kexts (others kept in /Library/Extensions)
#
# Notes / 说明:
#   - Dynamically reads CFBundleVersion and Mach-O UUID from each built kext (no hardcoded versions).
#   - Backs up replaced kexts to /Library/KernelCollections/LsKexts-bak-<STAMP> and the previous AuxKC
#     before atomically swapping /Library/KernelCollections/AuxiliaryKernelExtensions.kc.
#   - Always perform a COLD BOOT (power off -> unplug AC 30s -> power on) after updating AuxKC.
set -euo pipefail

if [ "${1:-}" = "-h" ] || [ "${1:-}" = "--help" ]; then
    sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'
    exit 0
fi

if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：/usr/bin/sudo /bin/bash $0 $*" >&2
    exit 1
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

if [ "$#" -eq 0 ]; then
    TARGETS=(LsDRM LsAccel LsGopFB LsAudio)
else
    TARGETS=("$@")
fi

# Resolve source path, destination path, and bundle ID for each kext.
kext_src() {
    case "$1" in
        LsDRM)   echo "$ROOT/ls-drm/build/LsDRM.kext" ;;
        LsAccel) echo "$ROOT/ls-accel/build/LsAccel.kext" ;;
        LsGopFB) echo "$ROOT/ls-gopfb/build/LsGopFB.kext" ;;
        LsAudio) echo "$ROOT/ls-audio/build/LsAudio.kext" ;;
        *) echo "未知 kext：$1（可选：LsDRM LsAccel LsGopFB LsAudio）" >&2; return 1 ;;
    esac
}

kext_bid() {
    case "$1" in
        LsDRM)   echo "com.lisuan.driver.LsDRM" ;;
        LsAccel) echo "com.lisuan.LsAccel" ;;
        LsGopFB) echo "com.lisuan.LsGopFB" ;;
        LsAudio) echo "com.lisuan.LsAudio" ;;
    esac
}

SRCS=()
DSTS=()
BIDS=()
VERS=()
UUIDS=()

for name in "${TARGETS[@]}"; do
    src=$(kext_src "$name")
    if [ ! -d "$src" ] || [ ! -f "$src/Contents/Info.plist" ] || [ ! -f "$src/Contents/MacOS/$name" ]; then
        echo "找不到完整构建产物：$src（请先运行对应模块的 build.sh）" >&2
        exit 1
    fi
    ver=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$src/Contents/Info.plist")
    uuid=$(/usr/bin/dwarfdump --uuid "$src/Contents/MacOS/$name" 2>/dev/null | /usr/bin/awk '{print $2}')
    SRCS+=("$src")
    DSTS+=("/Library/Extensions/${name}.kext")
    BIDS+=("$(kext_bid "$name")")
    VERS+=("$ver")
    UUIDS+=("$uuid")
done

STAMP=$(/bin/date +%Y%m%d-%H%M%S)
BAK_DIR="/Library/KernelCollections/LsKexts-bak-${STAMP}"
/bin/mkdir -p "$BAK_DIR"
for idx in "${!TARGETS[@]}"; do
    dst="${DSTS[$idx]}"
    if [ -d "$dst" ]; then
        /bin/cp -Rp "$dst" "$BAK_DIR/${TARGETS[$idx]}.kext"
    fi
done
echo "旧版 kext 已备份：$BAK_DIR"

echo "=== [1/2] 安装 ${#TARGETS[@]} 份 kext 到 /Library/Extensions ==="
for idx in "${!TARGETS[@]}"; do
    echo "  ${TARGETS[$idx]} v${VERS[$idx]} (UUID=${UUIDS[$idx]})"
    /bin/rm -rf "${DSTS[$idx]}"
    /bin/cp -R "${SRCS[$idx]}" "${DSTS[$idx]}"
    /usr/sbin/chown -R root:wheel "${DSTS[$idx]}"
    /bin/chmod -R 755 "${DSTS[$idx]}"
done

echo "=== [2/2] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET_KC=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsKexts-${STAMP}.kc"

/bin/rm -f "$TMPKC"
ELIDE_ARGS=()
if [ "$(/usr/bin/uname -r | /usr/bin/awk -F. '{print $1}')" -ge 25 ]; then
    ELIDE_ARGS+=(--elide-identifier com.apple.driver.AppleCentauriManager --elide-identifier com.apple.driver.AppleSunrise)
fi
OS_BUILD=$(/usr/bin/sw_vers -buildVersion 2>/dev/null || true)
KDK_ARGS=()
if [ -n "$OS_BUILD" ] && ! /bin/ls -d "/Library/Developer/KDKs/"*"_${OS_BUILD}.kdk" >/dev/null 2>&1; then
    echo "  提示：未安装匹配 ${OS_BUILD} 的 KDK，AuxKC 直接链接当前系统 kernel + BootKC + SysKC（附加 --allow-missing-kdk）"
    KDK_ARGS+=(--allow-missing-kdk)
fi
/usr/bin/kmutil create -n aux --no-variant-extension -z --force \
    ${KDK_ARGS[@]+"${KDK_ARGS[@]}"} \
    ${ELIDE_ARGS[@]+"${ELIDE_ARGS[@]}"} \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

INSPECT=$(/usr/bin/kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | /usr/bin/awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

for idx in "${!TARGETS[@]}"; do
    got=$(echo "$INSPECT" | /usr/bin/awk -v bid="${BIDS[$idx]}" '$1==bid {print $2}')
    if [ "$got" != "${VERS[$idx]}" ]; then
        echo "!!! 校验失败：${TARGETS[$idx]} (${BIDS[$idx]}) 期望 ${VERS[$idx]}，实际 '${got}'；系统 AuxKC 未改动" >&2
        /bin/rm -f "$TMPKC"
        exit 2
    fi
done

if [ -f "$TARGET_KC" ]; then
    /bin/cp -p "$TARGET_KC" "${TARGET_KC}.bak-${STAMP}"
    echo "旧 AuxKC 已备份：${TARGET_KC}.bak-${STAMP}"
fi
/bin/mv "$TMPKC" "$TARGET_KC"
/usr/sbin/chown root:wheel "$TARGET_KC"
/bin/chmod 644 "$TARGET_KC"

echo ""
echo "✅ 内核扩展与 AuxKC 已更新完成："
for idx in "${!TARGETS[@]}"; do
    echo "   ${TARGETS[$idx]} ${VERS[$idx]} (UUID=${UUIDS[$idx]})"
done
echo ""
echo "⚠️  请执行冷启动：关机 → 拔掉主机 AC 电源 30 秒 → 重新开机。"
echo ""
echo "开机后核对命令："
echo "  /usr/bin/kmutil showloaded --list-only | /usr/bin/grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'"
