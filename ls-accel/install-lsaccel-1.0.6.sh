#!/bin/bash
#
# LsAccel 1.0.6（Stage 3D 补齐 NullMoth 全部 5 步桌面拉起件 + 只读遥测）安装脚本
#
# 依据:
#   1. 2026-12-01 05:56 真卡实测（LsAccel 1.0.5）：initFramebufferResource 成功 4 次，
#      GATES accel+0xc78=0x02 pipe 0 active(+0x298)=1 wsaaDefer(+0x282)=0，但 validateTransaction=0
#   2. NullMoth 生产级 macOS 15 桌面拉起全链（NVRM.cpp:1156-1168）：
#      - nvrm-accel.cpp:181-185（displayModeDidChange 重调 enableAccelerator）
#      - NVRM.cpp:1163 + nvrm-agdc-k5.h（AGDC K5 应答 0x921 kAGDCLinkConfig + 0x711 NVK5_CAP_PLANESCALER）
#      - NVRM.cpp:1158 + nvrm-accel.cpp:1213-1248（LsVkResource::addToAperture + getApertureMemoryDescriptor）
#   3. 只读限频遥测：newUserClient (nvrm-accel.cpp:731-739)、AGDC 未支持 cmd、LsVkSurface::submitSwapCopy/shapeSurface
#
# 风险等级：[低风险/可控] 零 MMIO 硬件写；不插 7G100 时 LsGopFB 不启动，不走该路径，AMD RX 6600 主屏不受影响。
# 回退开关：-lsaccelfboff / -lsacceloff
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-accel/install-lsaccel-1.0.6.sh
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
SRC="$DIR/build/LsAccel.kext"
DST="/Library/Extensions/LsAccel.kext"

if [ ! -d "$SRC" ]; then
    echo "找不到 $SRC —— 请先运行 bash $DIR/build.sh" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$SRC/Contents/Info.plist")
UUID=$(dwarfdump --uuid "$SRC/Contents/MacOS/LsAccel" 2>/dev/null | awk '{print $2}')
echo "Installing LsAccel.kext v${VER} (IOClass=LsVkAccel + LsVkAgdcControl K5, UUID=${UUID}) -> $DST"

rm -rf "$DST"
cp -R "$SRC" "$DST"
chown -R root:wheel "$DST"
chmod -R 755 "$DST"

echo "Rebuilding Auxiliary Kernel Collection (AuxKC via kmutil create -n aux)..."
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsAccel-${VER}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_VER=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
GOT_GOP=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')
if [ "$GOT_VER" != "$VER" ]; then
    echo "!!! 校验失败：新 AuxKC 中 com.lisuan.LsAccel 版本为 '${GOT_VER}'，期望 '${VER}'；系统文件未改动" >&2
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
echo "预期版本：LsAccel (${VER}) + LsGopFB (${GOT_GOP:-none}) + LsDRM (${GOT_DRM:-none})"
echo "预期 UUID：${UUID}"
echo "下一步：直接把显示器插到 Lisuan 7G100 冷启动验收亮屏！"
