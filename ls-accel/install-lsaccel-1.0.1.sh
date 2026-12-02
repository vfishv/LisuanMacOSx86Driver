#!/bin/bash
#
# LsAccel 1.0.1（Stage 3B 自动挂载 LsGopFB -> LsVkDisplayPipe）安装脚本：安装 /Library/Extensions/LsAccel.kext 并通过 kmutil create -n aux 重建 AuxKC
#
# 依据:
#   1. Stage 3A 真机实测（2026-12-01 01:33:11）：LsGopFB 1.0.0 成功领养 7G100 2560x1440 GOP (0xb0000000, WC, 60Hz VBL)，
#      GPUWrangler 将 LsVkAccel 与 LsGopFB 配对，CoreDisplay 报 "Unable to find display pipe for IOFB service"
#   2. 参考源码依据：NullMoth kexts/NVRM/accel/nvrm-accel.cpp（fDM->found_framebuffer + nm_hybrid.h 脏像素 WC 拷贝）
#   3. 改动：观察到 LsGopFB 且未传 -lsaccelfboff 时自动 armDisplayPipe() 并置 gLsAccelFb=1 / gLsAccelHeadless=0；
#      显示器插 AMD 时 LsGopFB 不启动，LsVkAccel 自动保持 Stage 2 Headless，零影响
#
# 风险等级：[低风险/可控] 0 CRTC/PLL 写入；仅写入 BAR0 [0..32 MiB) GOP 区域。
# 回退开关：显示器插回 AMD，或 boot-args 加 -lsaccelfboff / -lsacceloff / -lsgopfboff；或还原 AuxKC 备份。
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-accel/install-lsaccel-1.0.1.sh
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
echo "Installing LsAccel.kext v${VER} (IOClass=LsVkAccel, UUID=${UUID}) -> $DST"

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

GOT_ACCEL=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
GOT_FB=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')
if [ "$GOT_ACCEL" != "$VER" ]; then
    echo "!!! 校验失败：新 AuxKC 中 com.lisuan.LsAccel 版本为 '${GOT_ACCEL}'，期望 '${VER}'；系统文件未改动" >&2
    exit 2
fi
if [ -z "$GOT_DRM" ] || [ -z "$GOT_FB" ]; then
    echo "!!! 校验失败：新 AuxKC 中缺少 LsDRM(${GOT_DRM}) 或 LsGopFB(${GOT_FB})；系统文件未改动" >&2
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
echo "预期版本：LsAccel (${VER}) + LsGopFB (${GOT_FB}) + LsDRM (${GOT_DRM})"
echo "预期 UUID：${UUID}"
echo "下一步：先运行 stage2-install-bundle.sh 更新 NVMTLDriver，再把显示器插到 7G100 冷启动！"
