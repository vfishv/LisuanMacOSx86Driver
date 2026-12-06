#!/bin/bash
#
# LsGopFB 1.2.11 安装脚本：
# 1. 开机预建空闲 Head 1（64 MiB 槽位，connected=0，零硬件 MMIO 写），让 WindowServer 与 AGDC 0x980
#    在开机阶段即完成双头注册并挂好 kIOFBConnectInterruptType 热插拔回调；
# 2. 单屏开机后在桌面热插第二台显示器到任意空闲 DP 口，hpdPollFire 动态绑定到已打开的空闲 Head 1、
#    探测 EDID + modeset 点亮 + 触发 fConnect.proc() 即插即亮，拔出后自动解绑回空闲态可换口重插；
# 3. 完整包含 1.2.10 的 DP Adaptive-Sync / FreeSync VRR（默认关闭 debug.lsgopfb_vrr=0）。
#
# 依据:
#   1. 2026-12-07 实机 ioreg 证据与 ls-accel 源码:
#      - 单屏开机后热插 DP_A，动态新造的 LsAmdGopFB(0x100000789) 无 display0/IOFramebufferUserClient/IOFBConfig；
#      - ls-accel/lsaccel.cpp:728-744 (LsVkAgdcControl AGDC 0x980 在开机阶段上报 maxFramebuffers=1，
#        WindowServer 仅 open() 开机时已注册的 IOFramebuffer 并为其注册 fConnect.proc)。
#   2. Lisuan Linux 驱动源码 (lisuangpu-dkms-262.2.0.56):
#      - display/encoder/disp_dp_encoder.c:845-888 & display/display.c:748-750 (VRR FreeSync 1.2.10)
#      - display/crtc/disp_plane.c & disp_crtc.c (per-port PLNS/SR 独立切换与安全解绑)
#
# 风险等级：[低风险] 空闲 Head 1 未接显示器时零 MMIO 写入，kConnectionEnable=0 无幽灵虚拟屏；不改 LsDRM/LsAccel/128 MiB 总分区。
# 回退：boot-arg `-lsnoreservehead`（或 `-lsdualoff`）退回原行为，或恢复自动备份的 AuxKC。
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
echo "  ioreg -r -c LsAmdGopFB -d 2 | grep -E 'LsAmdGopFB|IOFBDependentIndex|IOFramebufferUserClient|display0'"
echo "单屏开机后，直接将第二台显示器插入任意空闲 DP 口，确认 1-2 秒内自动亮屏。"
