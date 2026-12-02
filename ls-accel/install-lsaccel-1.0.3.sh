#!/bin/bash
#
# LsAccel 1.0.3（Stage 3D 发布 IOAccelDisplayPipeCapabilities 修正版）安装脚本：安装 /Library/Extensions/LsAccel.kext 并重建 AuxKC
#
# 依据:
#   1. 2026-12-01 05:15:34-05:15:46 真卡实测日志：LsAccel 1.0.2 已成功创建 LsVkDisplayPipe (fbCount 0->1)
#      并被 GPUWrangler 与 LsGopFB (0x1000005b7) 配对，WindowServer(177) 在 7G100 上以 2.64-10.32 ms/帧
#      渲染出 2560x1440 桌面帧 (G13 surface-out #1..#6)，但 CoreDisplay 报错：
#      "Unable to find display pipe for IOFB service / regID: 0xf903 / 0x1000005b7"
#   2. 参考源码依据（NullMoth kexts/NVRM/accel/nvrm-accel.cpp:1624-1635）：
#      必须向 IORegistry 发布 IOAccelDisplayPipeCapabilities = {DisplayPipeSupported: true, TransactionsSupported: true}
#   3. 本机原生 AMD RX 6600 实时 ioreg 核对：AMDRadeonX6000_AMDNavi23GraphicsAccelerator 同样发布上述字典
#
# 风险等级：[低风险/可控] 零硬件寄存器写入；不插 7G100 时 LsGopFB 自动退让，AMD RX 6600 主屏不受影响。
# 回退开关：-lsaccelfboff（退回 headless=1） / -lsacceloff（完全禁用 LsAccel）
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-accel/install-lsaccel-1.0.3.sh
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
