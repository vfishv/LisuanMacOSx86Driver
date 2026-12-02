#!/bin/bash
#
# LsGopFB 1.0.0（Stage 3A 零 CRTC 写入 EFI GOP 帧缓冲领养）安装脚本：安装 /Library/Extensions/LsGopFB.kext 并通过 kmutil create -n aux 重建 AuxKC
#
# 依据:
#   1. Stage 2.5 真机实测（2026-11-30）：LsDRM 1.1.2 + LsAccel 1.0.0 + NVMTLDriver 连续 5/5 完整 Metal Compute+Graphics+Blit PASS，
#      100 帧 Ring0 64KB 回绕 4855 FPS PASS，4K 3840x2160 渲染回读 4ms PASS
#   2. 参考源码与冲突审计依据：
#      - NullMoth kexts/NMGopFB/gopfb.cpp:202-329（getConsoleInfo + WC 映射 + 60Hz thread_call VBL，0 CRTC/PLL 写入）
#      - 与 /Library/Extensions/LsGpu.kext 对比 comm -12 OSMetaClass 冲突数 = 0，IOProbeScore=60000 > LsBootFB(35000)
#      - 当显示器接在 AMD 上时，getConsoleInfo 基址不在 7G100 BAR0 [0..32 MiB) 内，LsGopFB::start() 自动退让，零影响
#   3. 安全闸门：零硬件寄存器/CRTC/PLL 写入；Stage 3B WindowServer 硬件合成仍锁在运行时 sudo sysctl -w debug.lsaccelfb=1 之后
#
# 风险等级：[低风险/可控] 零 CRTC/PLL 写；GOP 仅使用 BAR0 [0..32 MiB) 保护区（与 LsDRM [32..256 MiB) 严格隔离）。
# 回退开关：boot-args 加 -lsgopfboff 或 lsgopfb=0；或删除 /Library/Extensions/LsGopFB.kext 并还原 AuxKC 备份。
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-gopfb/install-lsgopfb-1.0.0.sh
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
echo "下一步：请冷启动（关机 -> 拔 AC 30 秒 -> 开机），开机后直接告诉我「重启了」！"
