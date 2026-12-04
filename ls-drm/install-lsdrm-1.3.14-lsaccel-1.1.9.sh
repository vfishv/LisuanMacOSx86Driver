#!/bin/bash
#
# LsDRM 1.3.14 + LsAccel 1.1.9 联合安装脚本：活动监视器逐进程 GPU 统计 + 默认 zerocopy=0
#   - LsDRM 1.3.14 (UUID=50D267E8-CD34-3B66-8A01-ACF28FF3AD58):
#     1. 继承 1.3.13（F1206601，已实机冷启验通）的逐进程 Ring0 GPU 时间统计与 LsDRMGetProcUsage 接口：
#        每 ls_vm 记录 BSD pid/proc_name，64 槽 Ring0 在途队列 + 单调游标 gpu_cursor_abs，支持多进程加权分摊、
#        长任务实时入账、空闲轮询 500us/50us/1ms 封顶、内核线程 blit 归属 WindowServer 及 VPU 提交记录。
#     2. 将开机默认 debug.lsdrm_zerocopy 由 1 调整为 0（保留热开关 sudo sysctl -w debug.lsdrm_zerocopy=1），
#        避免当前零拷贝路径下拖动窗口时原位置残留旧画面/错位碎片；0 新增硬件 MMIO 写入。
#   - LsAccel 1.1.9 (UUID=FD1FF2B7-18D6-32F4-ABE3-5F2781518480，已实机冷启验通):
#     1. 新增轻量 LsVkProcSubmitter : public IOAccelSubmitter2，在独立遥测 workloop 每 ~240 ms 同步
#        LsDRMGetProcUsage，原地 OSNumber::setValue() 更新 accumulatedGPUTime 与 lastSubmittedTime；
#        进程退出自动 terminate/release 回收；支持 boot-arg `-lsprocstatsoff` 与只读 debug.lsaccel_proc_submitters。
#
# 依据:
#   1. SafeEjectGPU.framework 反汇编 (apps_under_service 0x7ffa0a556172 / IOAccelSubmitter2 0x7ffa0a556859..0x7ffa0a556b2a)
#      与 Activity Monitor 反汇编 (-[SMGPUMonitor updateGPUStats] 0x100042aed..0x100043a73)。
#   2. KDK 15.7.9 IOAcceleratorFamily2 (0x18820/0x188b8/0x18924/0x1ef7c) 与 kernel.development (0xffffff8000bb0cd0/0xffffff8000bb0b30)。
#   3. 1.3.13 + 1.1.9 实机冷启验收通过（10 个活跃 LsVkProcSubmitter 节点，活动监视器 GPU 页逐进程统计正常，0 复位）。
#   4. 实机 A/B 二分（2026-12-04）：debug.lsdrm_zerocopy=0 时窗口拖动原位置残影/错位碎片 100% 消失。
#
# 风险等级：[低风险] 0 新增硬件寄存器写入；支持 boot-arg `-lsprocstatsoff` 与 `sysctl debug.lsdrm_zerocopy=1`。
# 回退：恢复自动备份的 /Library/KernelCollections/AuxiliaryKernelExtensions.kc.bak-* 并冷启动。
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
echo "开机后核对："
echo "  kmutil showloaded | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  sysctl debug.lsdrm_zerocopy debug.lsaccel_proc_submitters debug.lsaccel_gpu_util"
echo "  ioreg -r -c LsVkProcSubmitter -l | grep -E 'IOUserClientCreator|accumulatedGPUTime|lastSubmittedTime' | head -n 30"
