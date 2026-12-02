#!/bin/bash
#
# Stage 4C-2 Step 1 安装脚本：LsGopFB 1.0.3（官方 DDM 4 口只读 DP 探测 + AppleDisplay EDID HLDDCSense 握手修复）
#
# 依据:
#   1. Lisuan 官方显示引擎（Dual MIT/GPLv2）：disp_device.c:80-141（disp_device_sw_init 零 MMIO 写）、
#      display.c:199-360（display_detect_connector）、disp_dp_connector.c:1088-1166（dp_connector_detect 仅 HPD+AUX 读 DPCD/EDID）；
#      严禁调用 disp_device_hw_init()，不触碰活跃 DP_D / PLNS_D 的 CRTC/PLL/PHY。
#   2. NullMoth NVRMFB（kexts/NVRM/fb/nvrm-fb.cpp:1571-1586）：getAttributeForConnection 允许 val==NULL 并响应
#      kConnectionSupportsHLDDCSense，使 AppleDisplay 调用 getDDCBlock() 识别真实显示器 EDID。
#
# 风险等级：[极低风险] 仅只读 DP AUX 探针 + EDID 属性返回；回退开关 -lsddmoff / -lsedidoff / -lsflipoff。
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-gopfb/install-lsgopfb-1.0.3.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FB_SRC="$ROOT/ls-gopfb/build/LsGopFB.kext"

if [ ! -d "$FB_SRC" ]; then
    echo "找不到构建产物 $FB_SRC，请先运行 bash $ROOT/ls-gopfb/build.sh" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

FB_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$FB_SRC/Contents/Info.plist")
FB_UUID=$(dwarfdump --uuid "$FB_SRC/Contents/MacOS/LsGopFB" 2>/dev/null | awk '{print $2}')

echo "Installing LsGopFB v${FB_VER} (${FB_UUID})..."
rm -rf /Library/Extensions/LsGopFB.kext
cp -R "$FB_SRC" /Library/Extensions/LsGopFB.kext
chown -R root:wheel /Library/Extensions/LsGopFB.kext
chmod -R 755 /Library/Extensions/LsGopFB.kext

echo "Rebuilding Auxiliary Kernel Collection (AuxKC via kmutil create -n aux)..."
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsGopFB-${FB_VER}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_FB=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')
GOT_AC=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
if [ "$GOT_FB" != "$FB_VER" ] || [ -z "$GOT_AC" ] || [ -z "$GOT_DRM" ]; then
    echo "!!! 校验失败：FB=${GOT_FB}(exp ${FB_VER}) AC=${GOT_AC} DRM=${GOT_DRM}；系统文件未改动" >&2
    exit 2
fi

SZ=$(stat -f %z "$TMPKC")
if [ "$SZ" -lt 1000000 ]; then
    echo "!!! 校验失败：AuxKC 体积异常 (${SZ} B)；系统文件未改动" >&2
    exit 3
fi

STAMP=$(date +%Y%m%d-%H%M%S)
if [ -f "$TARGET" ]; then
    cp -p "$TARGET" "${TARGET}.bak-${STAMP}"
    echo "旧 AuxKC 已备份：${TARGET}.bak-${STAMP}"
fi

cp "$TMPKC" "$TARGET"
chown root:wheel "$TARGET"
chmod 744 "$TARGET"
rm -f "$TMPKC"

echo ""
echo "=== 安装完成 ==="
echo "预期版本：LsGopFB (${FB_VER}) + LsAccel (${GOT_AC}) + LsDRM (${GOT_DRM})"
echo "预期 UUID：LsGopFB=${FB_UUID}"
echo "下一步：关机拔 AC 30 秒，冷启验收真实 HKC EDID + 4 口 DP DDM 探测结果！"
