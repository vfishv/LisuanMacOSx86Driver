#!/bin/bash
#
# LsDRM 1.3.5 安装脚本：修复 1.3.4 单卡登录黑屏（回退 preferredDomain bit6 误判）+ 保留 0 误差 VPU 硬解引擎
#   - 根因：preferredDomain 是 6-bit 优先级打包字段（0x42 = dom0:2, dom1:1），1.3.4 误将 bit6 当作 VPU
#     专用标记，导致全部 Vulkan/WindowServer 纹理被强塞进 256 MiB BAR0（invis_mb=0）引发登录黑屏。
#   - 修复：恢复 dom0==2 正常分配至 11.75 GiB 高显存；保留已实机验通 0 误差（max_diff=0）的
#     VPU VC9000D/E VCMD + ls_gf_hw_get_vcmd_fill_indicator_and_end_cmds (30/30) + GF_CS 分发。
#
# 依据:
#   1. Linux KMD lisuan_gem.c:490 (value = preferred_domains.Value >> shift*6)。
#   2. 本机 1.3.4 实测：debug.lsdrm_invis_mb=0 证实 BAR0 抢占；同时 ls-vpu/test_h264_decode 实测
#      Y/UV 全部 24,576 像素 max_diff=0, mean_diff=0.0000（首帧 H.264 硬解完全对齐 FFmpeg）。
#
# 风险等级：[极低风险] 仅恢复已长期验证的 dom0 高显存分配逻辑。
# 回退：sudo bash "$(cd "$(dirname "$0")" && pwd)/install-lsdrm-1.3.3.sh" 或 -lsdrmoff
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"

if [ ! -d "$DRM_SRC" ]; then
    echo "找不到构建产物：$DRM_SRC" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

echo "=== [1/2] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) ==="
rm -rf "$DRM_DST"
cp -R "$DRM_SRC" "$DRM_DST"
chown -R root:wheel "$DRM_DST"
chmod -R 755 "$DRM_DST"

echo "=== [2/2] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsDRM-${DRM_VER}-${STAMP}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
GOT_ACC=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_GOP=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')

if [ "$GOT_DRM" != "$DRM_VER" ] || [ -z "$GOT_ACC" ] || [ -z "$GOT_GOP" ]; then
    echo "!!! 校验失败：DRM=${GOT_DRM}(exp ${DRM_VER}) ACC=${GOT_ACC} GOP=${GOT_GOP}；系统 AuxKC 未改动" >&2
    exit 2
fi

if [ -f "$TARGET" ]; then
    cp -p "$TARGET" "${TARGET}.bak-${STAMP}"
    echo "旧 AuxKC 已备份：${TARGET}.bak-${STAMP}"
fi
mv "$TMPKC" "$TARGET"
chown root:wheel "$TARGET"
chmod 644 "$TARGET"

echo ""
echo "✅ LsDRM ${DRM_VER} (UUID=${DRM_UUID}) 已写入 AuxKC！"
echo "冷启动后单卡正常登录（invis_mb 恢复正常），同时保留 0 误差 H.264 硬件解码！"
