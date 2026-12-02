#!/bin/bash
#
# Stage 5 联合安装脚本：原生分辨率/刷新率切换 + HiDPI + DP 热插拔 + 休眠唤醒
#   - LsGopFB 1.2.0（每头 64 MiB 双缓冲 4K 槽位、多模式表 + V2 详细时序 HiDPI、DDM 按口模式切换、1 Hz HPD 热插拔、DPMS 休眠/唤醒）
#   - LsAccel 1.1.2（LsGopScanoutInfo ABI v3 + AGDC K5 实时按头查询当前分辨率/像素时钟）
#
# 依据:
#   1. Lisuan 官方 DDM & Linux KMD（Dual MIT/GPLv2）：gf_kms.c:735-800,1411-1459、gf_kms_dm.c:218-414、
#      disp_crtc.c:79-105,169-224,383-427、disp_dp_encoder.c:883,1696-1812、disp_dp_phy.c:2702-2724、
#      disp_pipe.c:61-101、disp_dhi.c:26-59、display.c:814-835,860-880。
#   2. NullMoth NVRMFB/NVRMAGDC：nvrm-fb.cpp:1594-1662（setPowerState/kConnectionPower/kIOFBConnectInterruptType）、
#      nvrm-agdc-k5.h:113-135（nvk5_answer_heads 实时多头时序）。
#
# 风险等级：[中等/可控] 首次对硬件写 PLL/PIPE/DP Link Training/DPMS 寄存器；开机初始画面不改时序，仅在主动切换/热插拔/息屏时生效。
# 四重回退开关：-lsmodesetoff / -lshpdoff / -lsdpmsoff / -lsdualoff。
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-gopfb/install-stage5.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FB_SRC="$ROOT/ls-gopfb/build/LsGopFB.kext"
AC_SRC="$ROOT/ls-accel/build/LsAccel.kext"

for k in "$FB_SRC" "$AC_SRC"; do
    if [ ! -d "$k" ]; then
        echo "找不到构建产物 $k" >&2
        exit 1
    fi
done
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

FB_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$FB_SRC/Contents/Info.plist")
FB_UUID=$(dwarfdump --uuid "$FB_SRC/Contents/MacOS/LsGopFB" 2>/dev/null | awk '{print $2}')
AC_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$AC_SRC/Contents/Info.plist")
AC_UUID=$(dwarfdump --uuid "$AC_SRC/Contents/MacOS/LsAccel" 2>/dev/null | awk '{print $2}')

echo "Installing LsGopFB v${FB_VER} (${FB_UUID}) + LsAccel v${AC_VER} (${AC_UUID})..."
rm -rf /Library/Extensions/LsGopFB.kext /Library/Extensions/LsAccel.kext
cp -R "$FB_SRC" /Library/Extensions/LsGopFB.kext
cp -R "$AC_SRC" /Library/Extensions/LsAccel.kext
chown -R root:wheel /Library/Extensions/LsGopFB.kext /Library/Extensions/LsAccel.kext
chmod -R 755 /Library/Extensions/LsGopFB.kext /Library/Extensions/LsAccel.kext

echo "Rebuilding Auxiliary Kernel Collection (AuxKC via kmutil create -n aux)..."
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-Stage5-${FB_VER}-${AC_VER}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_FB=$(echo "$INSPECT"  | awk '$1=="com.lisuan.LsGopFB" {print $2}')
GOT_AC=$(echo "$INSPECT"  | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
if [ "$GOT_FB" != "$FB_VER" ] || [ "$GOT_AC" != "$AC_VER" ] || [ -z "$GOT_DRM" ]; then
    echo "!!! 校验失败：FB=${GOT_FB}(exp ${FB_VER}) AC=${GOT_AC}(exp ${AC_VER}) DRM=${GOT_DRM}；系统文件未改动" >&2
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
echo "=== Stage 5 安装完成 ==="
echo "预期版本：LsGopFB (${FB_VER}) + LsAccel (${AC_VER}) + LsDRM (${GOT_DRM})"
echo "预期 UUID：LsGopFB=${FB_UUID} / LsAccel=${AC_UUID}"
echo "下一步：关机拔 AC 30 秒，冷启验收 4K 原生模式切换 + HiDPI + DP 热插拔 + 息屏唤醒！"
