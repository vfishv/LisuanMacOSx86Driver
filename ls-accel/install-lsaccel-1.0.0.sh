#!/bin/bash
#
# LsAccel 1.0.0（Stage 2 Headless Metal 3）安装脚本：安装 /Library/Extensions/LsAccel.kext 并通过 kmutil create -n aux 重建 AuxKC
#
# 依据:
#   1. Stage 1B 真机实测（2026-11-30）：LsDRM.kext 1.1.1 在真实 7G100 上通过 Vulkan 1.3 三角形回读 PASS
#      及 4 层全链路 Metal AIR -> SPIR-V -> G100 ISA 硬件 Compute+Graphics 提交 PASS
#   2. 源码与冲突排查依据：
#      - /Library/Extensions/LsGpu.kext/Contents/Info.plist:19-37 + nm 对比：LsGpu 占用 14 个 Ls* 类名（score=100），
#        故本版 14 个类全部改为 LsVk*（IOClass=LsVkAccel，IOProbeScore=200），comm -12 验证冲突数 = 0
#      - NullMoth NVRM/accel (NMXAccel) IOGraphicsAccelerator2 模式，发布 MetalPluginName=../../../Library/GPUBundles/NVMTLDriver
#   3. 安全闸门：Stage 2 模式下 0 MMIO 写、0 显示/CRTC 操作，WindowServer 被 NVMTLDevice 排除；
#      Stage 3 显示管线严格锁在运行时 sudo sysctl -w debug.lsaccelfb=1 + LsGopFB 之后
#
# 风险等级：[低风险/可控] 零硬件寄存器写；零显示器接管；不影响 AMD RX 6600 主屏。
# 回退开关：boot-args 加 -lsacceloff 或 lsaccel=0；或删除 /Library/Extensions/LsAccel.kext 并还原 AuxKC 备份。
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-accel/install-lsaccel-1.0.0.sh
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
if [ "$GOT_ACCEL" != "$VER" ]; then
    echo "!!! 校验失败：新 AuxKC 中 com.lisuan.LsAccel 版本为 '${GOT_ACCEL}'，期望 '${VER}'；系统文件未改动" >&2
    exit 2
fi
if [ -z "$GOT_DRM" ]; then
    echo "!!! 校验失败：新 AuxKC 中缺少 com.lisuan.driver.LsDRM；系统文件未改动" >&2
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
echo "预期版本：com.lisuan.LsAccel (${VER}) + com.lisuan.driver.LsDRM (${GOT_DRM})"
echo "预期 UUID：${UUID}"
echo "下一步：请冷启动（关机 -> 拔 AC 30 秒 -> 开机），开机后直接告诉我「重启了」，我来跑原生 Metal.framework 验收！"
