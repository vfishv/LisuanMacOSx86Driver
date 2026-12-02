#!/bin/bash
#
# LsDRM 1.3.1 安装脚本：软复位无感自愈（唤醒全部 pending sync_fence）+ VPU Phase 0 只读 HWID 探针
#   - 修复 08:14 实测暴露的软复位后 WindowServer 干等旧 fence 触发 40s watchdog 问题：
#     * ls_sync 记录 last_signaled_val，ls_render_recover_gpu 复位完成后统一推进所有 pending sync；
#     * LS_GF_SYNC_WAIT 监听 gResetCount 变化立即放行，避免二次级联超时。
#   - 新增 VPU Phase 0 只读探针（零硬件写入）：启动时读取 BAR2 + 0x50000/0x58000 (VC9000D 双解码核)
#     与 0x60000/0x62000 (VC9000E 编码/CU-Tree 核) VCMD/ASIC HWID，暴露只读 sysctl debug.lsdrm_vpu_*。
#
# 依据:
#   1. 2026-12-02 08:14 实机日志（LsDRMBlitSurface TIMEOUT -> GPU soft-reset #3）与 WindowServer watchdog 抓栈。
#   2. Linux KMD video_codec/VC9000D/subsys_cfg.h:57-66、hantro_vcmd.c:4904；
#      video_codec/VC9000E/vcx_vcmd_cfg.h:91,106、vcx_vcmd_driver.c:2650。
#   3. 离线验证：verify_hw_primitives 29/29 PASS + test_render_core_offline CHECK A..F 0 failures。
#
# 风险等级：[极低风险] VPU 探针为纯只读 MMIO；软复位仅增加用户态 sync 围栏内存推进。
# 回退：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.3.0.sh 或 -lsdrmoff
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.3.1.sh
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
echo "请冷启动（关机 → 拔 AC 电源 30 秒 → 开机），开机后可验收："
echo "  1. VPU Phase 0 HWID 探针：sysctl debug.lsdrm_vpu_vdec0 debug.lsdrm_vpu_vdec1 debug.lsdrm_vpu_venc0 debug.lsdrm_vpu_cutree"
echo "  2. 无感软复位验证：sudo sysctl -w debug.lsdrm_gpu_reset=1 && sysctl debug.lsdrm_reset_count"
echo "  3. 整机 S3 睡眠唤醒验证：pmset sleepnow → 唤醒后查 sysctl debug.lsdrm_wake_count"
