#!/bin/bash
#
# LsAccel 1.0.7（Stage 3D：按 KDK 15.7.9 反汇编修复 IOAccelResource2::prepare() 0xe00002be）安装脚本
#
# 依据:
#   1. 2026-12-01 06:19 实测日志（LsAccel 1.0.6）：
#      - LsVkDisplayPipe::validateTransaction -> OK 首次触发，但在进入 performTransaction() 前被
#        IOGraphicsAccelerator2::freeToPrepareMapping: failed to wire down video map. needed 14745600, used 14745600, size 0 bytes
#        与 IOAccelResource2::prepare(): failed to wire down system mapping, size=14745600（0xe00002be）拦下。
#   2. KDK_15.7.9_24G830.kdk/System/Library/Extensions/IOAcceleratorFamily2.kext 反汇编实证：
#      - 0x3a84e (IOGraphicsAccelerator2::initializeConfigStructure) 清零 this+0xca8 (= cfg+0x20)；
#        0x3c1d9-0x3c1e0 (IOGraphicsAccelerator2::start) 将 this+0xca8 拷贝至 this+0x358 (fVideoMemorySize)，
#        即 freeToPrepareMapping (0x3fa82) 打印的 size；IOAcceleratorFamily2 根本不读 IOPCIDevice 的 VRAM,totalsize。
#      - 0x273e9 (IOAccelResource2::prepare) -> 0x52c76/0x58322 (IOAccelMemoryMap::prepare) ->
#        0x5619c/0x28eb (IOAccelMemory::prepare) -> 0x5621a (IOAccelVidMemory::wire) 调用 LsVkVidMemory::allocPhysical()；
#        非 scanout 的 WindowServer 2560x1440 IOSurface 因 allocPhysical() 恒返 false 触发 0xe00002be。
#      - 0x24f06 (IOAccelResource2::zero_vidmem) 仅走虚函数，不解引用 fPhys=0；performTransaction() 直接读
#        IOSurface::getMemoryDescriptor() 系统内存（NVMTLDriver G13 surface-out 已写好桌面帧）。
#
# 风险等级：[低风险/可控] 零 MMIO 硬件写；不插 7G100 时 LsGopFB 不启动，不走该路径，AMD RX 6600 主屏不受影响。
# 回退开关：-lsaccelfboff / -lsacceloff
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-accel/install-lsaccel-1.0.7.sh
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
echo "Installing LsAccel.kext v${VER} (UUID=${UUID}) -> $DST"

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
