#!/bin/bash
#
# LsGopFB 1.2.9 安装脚本：
# 1. 新增熄屏状态（Display Sleep）下拔插显示器自动亮屏（通过 IODisplayWrangler::activityTickle 走标准唤醒路径）
# 2. 加入 3 秒 DPMS 进入防抖窗口，防止显示器刚休眠时 HPD 瞬断导致“刚熄又亮”
# 3. 提供运行时开关 debug.lsgopfb_hpd_wake（默认 1）、计数 debug.lsgopfb_hpd_wakes 与启动熔断 -lshpdwakeoff
#
# 依据:
#   1. macOS Kernel SDK & IORegistry 实测:
#      - MacOSX.sdk IOKit/IOService.h:1760-1770 (IOService::activityTickle(kIOPMSuperclassPolicy1, state))
#      - 本机 ioreg -rc IODisplayWrangler 实测 MaxPowerState=4 负责管理 Display Sleep 唤醒
#   2. 本项目热插拔与电源状态实现:
#      - ls-gopfb/lsgopfb.cpp:667-735 (onHotplugIn / hpdPollFire 1 Hz 轮询在熄屏期间持续运行，此前未唤醒 IODisplayWrangler)
#
# 风险等级：[低风险] 仅在熄屏超过 3 秒后的真实 HPD 上升沿调用标准 IODisplayWrangler::activityTickle，不改主扫描面/硬件光标/LsDRM/LsAccel。
# 回退：桌面热切 `sudo sysctl -w debug.lsgopfb_hpd_wake=0`、boot-arg `-lshpdwakeoff`，或恢复自动备份的 AuxKC。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GOP_SRC="$ROOT/ls-gopfb/build/LsGopFB.kext"
GOP_DST="/Library/Extensions/LsGopFB.kext"

if [ ! -e "$GOP_SRC" ]; then
    echo "找不到构建产物：$GOP_SRC（请先运行 cd ls-gopfb && ./build.sh）" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

GOP_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$GOP_SRC/Contents/Info.plist")
GOP_UUID=$(dwarfdump --uuid "$GOP_SRC/Contents/MacOS/LsGopFB" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

echo "=== [1/2] 安装 LsGopFB v${GOP_VER} (UUID=${GOP_UUID}) ==="
rm -rf "$GOP_DST"
cp -R "$GOP_SRC" "$GOP_DST"
chown -R root:wheel "$GOP_DST"
chmod -R 755 "$GOP_DST"

echo "=== [2/2] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsGopFB-${GOP_VER}-${STAMP}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_GOP=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')
GOT_ACC=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')

if [ "$GOT_GOP" != "$GOP_VER" ] || [ -z "$GOT_ACC" ] || [ -z "$GOT_DRM" ]; then
    echo "!!! 校验失败：GOP=${GOT_GOP}(exp ${GOP_VER}) ACC=${GOT_ACC} DRM=${GOT_DRM}；系统 AuxKC 未改动" >&2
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
echo "✅ AuxKC 已更新（LsGopFB ${GOP_VER} UUID=${GOP_UUID}）。"
echo "请关机 → 拔掉主机 AC 电源 30 秒 → 重新开机。"
echo "开机后核对："
echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  sysctl debug.lsgopfb_hpd_wake debug.lsgopfb_hpd_wakes debug.lsgopfb_hwcursor debug.lsgopfb_hwcursor_moves"
