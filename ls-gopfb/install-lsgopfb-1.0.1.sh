#!/bin/bash
#
# LsGopFB 1.0.1（发布 PCI 显示卡型号 "Lisuan 7G100" 与 12 GB 显存展示属性）安装脚本
#
# 依据:
#   1. NullMoth kexts/NVRM/NVRM.cpp:780,1725,1931-1932（向父 IOPCIDevice 写入 "model"、"VRAM,totalsize"、"VRAM,totalMB"）。
#   2. 本机 AMD Radeon RX 6600 ioreg 实测（父 IOPCIDevice 挂 "model"=<"AMD Radeon RX 6600">、"VRAM,totalMB"=8176）。
#   3. 仅在父 IOPCIDevice 尚未设置对应属性时写入（不覆盖 OpenCore DeviceProperties），零硬件寄存器写。
#
# 风险等级：[零风险/可控] 零 CRTC/PLL/MMIO 写，仅追加 3 项只读展示 IORegistry 属性。
# 回退开关：boot-args 加 -lsgopfboff 或 lsgopfb=0；或还原 AuxKC 备份。
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-gopfb/install-lsgopfb-1.0.1.sh
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
SRC="$DIR/build/LsGopFB.kext"
DST="/Library/Extensions/LsGopFB.kext"

if [ ! -d "$SRC" ]; then
    echo "找不到 $SRC —— 请先运行 bash $DIR/build.sh" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$SRC/Contents/Info.plist")
UUID=$(dwarfdump --uuid "$SRC/Contents/MacOS/LsGopFB" 2>/dev/null | awk '{print $2}')
echo "Installing LsGopFB.kext v${VER} (UUID=${UUID}) -> $DST"

rm -rf "$DST"
cp -R "$SRC" "$DST"
chown -R root:wheel "$DST"
chmod -R 755 "$DST"

echo "Rebuilding Auxiliary Kernel Collection (AuxKC via kmutil create -n aux)..."
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsGopFB-${VER}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_FB=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')
GOT_ACCEL=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
if [ "$GOT_FB" != "$VER" ]; then
    echo "!!! 校验失败：新 AuxKC 中 com.lisuan.LsGopFB 版本为 '${GOT_FB}'，期望 '${VER}'；系统文件未改动" >&2
    exit 2
fi
if [ -z "$GOT_ACCEL" ] || [ -z "$GOT_DRM" ]; then
    echo "!!! 校验失败：新 AuxKC 中缺少 LsAccel(${GOT_ACCEL}) 或 LsDRM(${GOT_DRM})；系统文件未改动" >&2
    exit 3
fi

SZ=$(stat -f %z "$TMPKC")
if [ "$SZ" -lt 1000000 ]; then
    echo "!!! 校验失败：AuxKC 体积异常 (${SZ} B)；系统文件未改动" >&2
    exit 4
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
echo "预期版本：LsGopFB (${VER}) + LsAccel (${GOT_ACCEL}) + LsDRM (${GOT_DRM})"
echo "预期 UUID：${UUID}"
echo "下一步：关机拔 AC 30 秒，冷启后用 system_profiler SPDisplaysDataType 核验 Lisuan 7G100 / 12 GB！"
