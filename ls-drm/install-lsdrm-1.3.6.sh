#!/bin/bash
#
# LsDRM 1.3.6 安装脚本：放宽 Blit 超时（200ms -> 2000ms）防误判软复位 + 软复位后恢复 VPU VCMD
#   - 根因：2026-12-02 14:21:37 Chrome 视频硬解 + 3D 并发高负载时，LsDRMBlitSurface 200 ms 超时
#     过短误触发 GPU soft-reset (ls_gf_reset_hw)，且复位后未重初始化 VPU VCMD 核与 APB 仲裁器。
#   - 修复：
#     1. lsdrm.cpp: LsDRMBlitSurface 等待超时由 200 ms 提高至 2000 ms；
#     2. ls_vpu_vcmd.c / lsdrm.cpp: 新增 ls_vpu_reinit_hw()，在 GPU soft-reset 完成后重建
#        VC9000D/VC9000E VCMD 复位与 APB 仲裁器 (0x70=0x001f011f)，保留已有 cmdbuf 槽位。
#
# 依据:
#   1. 2026-12-02 14:21:37 系统日志：LsDRMBlitSurface TIMEOUT target=10004470 cur=10004463 ->
#      GPU soft-reset #1 complete (reason=blit_timeout) -> 0.9s 后系统掉电。
#   2. Linux KMD video_codec/VC9000D/hantro_vcmd.c:5689-5725 (vcmd_reset_asic + APB arbiter 0x70)。
#   3. ls-drm/lsdrm.cpp:230-248, 1099-1115。
#
# 风险等级：[低风险] 仅放宽超时阈值 + 复位路径补齐 VPU 硬件重初始化。
# 回退：sudo bash "$(cd "$(dirname "$0")" && pwd)/install-lsdrm-1.3.5.sh" 或 debug.lsdrm_auto_reset=0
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
echo "冷启动后即可验收：Chrome 视频并发零误判 blit_timeout，且 GPU 软复位后 VPU 自动恢复！"
