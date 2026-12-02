#!/bin/bash
#
# LsDRM 1.3.0 安装脚本：整机 S3 睡眠唤醒 + GPU Hang 软复位（免拔电恢复）+ 默认开启零拷贝扫描输出
#   - 完整移植并通过逐 MMIO 差分验证的 ls_gf_reset_hw（misc.dis:0x1240..0x15ab，92 步 MMIO 100% 一致）；
#   - 接入 macOS IOService 电源树（PMinit / joinPMtree / registerPowerDriver / setPowerState）：
#     * 休眠（D0→D3）：排空 Ring0 在途围栏并静默 MMIO；
#     * 唤醒（D3→D0）：重开 PCI 内存/总线主控 → 等待 DMC 0x22cc28 == 0xdeadbeef（lisuan_drv.c:1087）→
#       自动重跑 MHB / CF / PCIe QoS / MMU Bypass & L0 页表 / Ring0 与初始 GPU 状态恢复。
#   - GPU Hang 软复位：支持手动触发（sudo sysctl -w debug.lsdrm_gpu_reset=1）与围栏/Blit 超时自动恢复
#     （debug.lsdrm_auto_reset=1），统计计数 debug.lsdrm_reset_count / debug.lsdrm_wake_count。
#   - 默认开启已验通的片上 VRAM→BAR0 零拷贝扫描输出（debug.lsdrm_zerocopy=1，支持热切 =0）。
#
# 依据:
#   1. Linux KMD lisuan_ring.c:209-264 (lisuan_sched_recover_gpu) & lisuan_drv.c:1068-1158 (lisuan_pm_resume)。
#   2. 反汇编 misc.dis:0x1240..0x15ab (gf_reset_hw)。
#   3. 离线验证：verify_hw_primitives 29/29 PASS（含 gf_reset_hw 92 MMIO ops 逐字节一致）+
#      test_render_core_offline CHECK A..F 0 failures。
#
# 风险等级：[低风险] 正常开机零额外硬件写入；仅在 S3 睡眠唤醒、手动触发 sysctl 或 GPU 超时时执行复位恢复。
# 回退：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.2.9.sh 或 -lsdrmoff
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.3.0.sh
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
echo "  1. 手动软复位验证：sudo sysctl -w debug.lsdrm_gpu_reset=1 && sysctl debug.lsdrm_reset_count"
echo "  2. 整机 S3 睡眠唤醒验证：pmset sleepnow → 唤醒后查 sysctl debug.lsdrm_wake_count"
