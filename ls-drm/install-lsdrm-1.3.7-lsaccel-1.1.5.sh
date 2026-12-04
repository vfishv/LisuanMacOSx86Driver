#!/bin/bash
#
# LsDRM 1.3.7 + LsAccel 1.1.5 联合安装脚本：为 macOS 活动监视器与第三方监控提供 7G100 实时 GPU 遥测
#   - LsDRM 1.3.7:
#     1. ls_drm_blit_abi.h: 新增 LsDRMTelemetry (ABI v1) 与 LsDRMGetTelemetry 平台函数名；
#     2. lsdrm.cpp: LsDRMDevice::callPlatformFunction 实现 LsDRMGetTelemetry，快速读取 Ring0 忙状态、
#        累计 submits、VRAM 已用/总量与 VPU VC9000D/E 任务计数；MCU 温度与风扇 RPM 按 2 秒节流 +
#        IOLockTryLock 缓存（绝不阻塞 25 Hz 采样与图形路径）。
#   - LsAccel 1.1.5:
#     1. lsaccel.cpp: 新增独立 IOWorkLoop + 40 ms (25 Hz) IOTimerEventSource，采用 25 点滑动窗口计算
#        GPU 核心利用率（0-100%），每 1 s 计算 VPU 编解码占比，每 ~240 ms 通过 read-copy-modify-write
#        合并写入 IOAccelerator::PerformanceStatistics：
#        - "Device Utilization %" / "GPU Core Utilization %"
#        - "GPU Memory Utilization %" / "vramUsedBytes" / "vramFreeBytes"
#        - "GPU Video Engine Utilization %" / "GPU Video Decode Utilization %"
#        - "Temperature(C)" / "Fan Speed(RPM)"
#     2. 新增只读 sysctl debug.lsaccel_gpu_util 与开机关闭开关 boot-arg `-lsutiloff`。
#
# 依据:
#   1. nvidia-macos-driver/docs/GPU-UTILIZATION.md & kexts/NVRM/accel/nvrm-accel.cpp:1003-1131
#      (独立 workloop + read-copy-modify-write 防止 IOGraphicsAccelerator2 整表覆写 PerformanceStatistics)。
#   2. /System/Applications/Utilities/Activity Monitor.app/Contents/MacOS/Activity Monitor 反汇编：
#      - 0x10002b992 (shouldShowGPUTab): 检查 NSUserDefaults "ShowGPUTab" 或 isMultiGPUSystem；
#      - 0x100043bfe (isMultiGPUSystem): numExternalGPUs > 0 || numSlottedGPUs >= 2；
#      - 0x100042aed (SMGPUMonitor::updateGPUStats): 经 SafeEjectGPU getPercentUtilization 读取
#        IOAccelerator::PerformanceStatistics["Device Utilization %"]。
#   3. ls-drm/lsdrm.cpp:1478-1565 (lsdrm_sysctl_sensors 中 ls_render_is_busy / ls_render_get_diag /
#      ls_gf_get_hw_therm / ls_gf_get_hw_therm_fan_speed 的锁序 gMailboxLock -> gLock 与异常值过滤)。
#
# 风险等级：[低风险] 全只读遥测采样，运行在独立 workloop；支持 boot-arg `-lsutiloff` 一键关闭。
# 回退：恢复自动备份的 /Library/KernelCollections/AuxiliaryKernelExtensions.kc.bak-* 或加 boot-arg `-lsutiloff`。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
ACC_SRC="$ROOT/ls-accel/build/LsAccel.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"
ACC_DST="/Library/Extensions/LsAccel.kext"

if [ ! -d "$DRM_SRC" ]; then
    echo "找不到构建产物：$DRM_SRC" >&2
    exit 1
fi
if [ ! -d "$ACC_SRC" ]; then
    echo "找不到构建产物：$ACC_SRC" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
ACC_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$ACC_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
ACC_UUID=$(dwarfdump --uuid "$ACC_SRC/Contents/MacOS/LsAccel" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

echo "=== [1/3] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) ==="
rm -rf "$DRM_DST"
cp -R "$DRM_SRC" "$DRM_DST"
chown -R root:wheel "$DRM_DST"
chmod -R 755 "$DRM_DST"

echo "=== [2/3] 安装 LsAccel v${ACC_VER} (UUID=${ACC_UUID}) ==="
rm -rf "$ACC_DST"
cp -R "$ACC_SRC" "$ACC_DST"
chown -R root:wheel "$ACC_DST"
chmod -R 755 "$ACC_DST"

echo "=== [3/3] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsDRM-${DRM_VER}-LsAccel-${ACC_VER}-${STAMP}.kc"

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

if [ "$GOT_DRM" != "$DRM_VER" ] || [ "$GOT_ACC" != "$ACC_VER" ] || [ -z "$GOT_GOP" ]; then
    echo "!!! 校验失败：DRM=${GOT_DRM}(exp ${DRM_VER}) ACC=${GOT_ACC}(exp ${ACC_VER}) GOP=${GOT_GOP}；系统 AuxKC 未改动" >&2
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
echo "✅ LsDRM ${DRM_VER} (UUID=${DRM_UUID}) + LsAccel ${ACC_VER} (UUID=${ACC_UUID}) 已写入 AuxKC！"
echo "请关机 → 拔掉 AC 电源等待 30 秒 → 冷启动开机。"
echo ""
echo "开机后若需在活动监视器顶部直接显示独立 GPU 标签页（单显卡默认隐藏），可执行："
echo "  defaults write com.apple.ActivityMonitor ShowGPUTab -bool true"
echo "然后打开活动监视器（或按 ⌘4 查看 GPU 历史记录）。"
