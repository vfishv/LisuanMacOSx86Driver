#!/bin/bash
#
# LsAccel 1.1.1（修复多屏 Head 1..3 AGDC K5 0x921/0x711 应答：nvk5_answer -> nvk5_answer_heads）安装脚本
#
# 依据:
#   1. 10:58 双屏实测日志：system_profiler 已同时识别 HD270 DP + DELL U2725QE 两台独立扩展显示器，
#      pipe 0 (0xb0000000) 与 pipe 1 (0xb1e00000) 均完成 initFramebufferResource，但 LsVkAgdcControl
#      调单头 nvk5_answer() 拒绝了 head 1 的 cmd=0x921/0x711，致副屏未激活呈现。
#   2. NullMoth NVRMAGDC/nvrm-agdc-k5.h:113-135 & nvrm-agdc.cpp:83-92：改用 nvk5_answer_heads() 为全部活跃头
#      应答 LINKCONFIG (port=1+idx) 与 PLANESCALER。
#
# 风险等级：[极低风险] 纯软件 AGDC 应答修复，零硬件/寄存器写。
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-accel/install-lsaccel-1.1.1.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
AC_SRC="$ROOT/ls-accel/build/LsAccel.kext"

if [ ! -d "$AC_SRC" ]; then
    echo "找不到 $AC_SRC，请先运行 bash $ROOT/ls-accel/build.sh" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

AC_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$AC_SRC/Contents/Info.plist")
AC_UUID=$(dwarfdump --uuid "$AC_SRC/Contents/MacOS/LsAccel" 2>/dev/null | awk '{print $2}')

echo "Installing LsAccel v${AC_VER} (${AC_UUID})..."
rm -rf /Library/Extensions/LsAccel.kext
cp -R "$AC_SRC" /Library/Extensions/LsAccel.kext
chown -R root:wheel /Library/Extensions/LsAccel.kext
chmod -R 755 /Library/Extensions/LsAccel.kext

KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsAccel-${AC_VER}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_AC=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')
if [ "$GOT_AC" != "$AC_VER" ]; then
    echo "!!! 校验失败：AC=${GOT_AC}(exp ${AC_VER})；系统文件未改动" >&2
    exit 2
fi

STAMP=$(date +%Y%m%d-%H%M%S)
[ -f "$TARGET" ] && cp -p "$TARGET" "${TARGET}.bak-${STAMP}"
cp "$TMPKC" "$TARGET"
chown root:wheel "$TARGET"
chmod 744 "$TARGET"
rm -f "$TMPKC"

echo ""
echo "=== LsAccel ${AC_VER} (${AC_UUID}) 安装完成 ==="
echo "下一步：关机拔 AC 30 秒，冷启验收双屏同时点亮扩展桌面！"
