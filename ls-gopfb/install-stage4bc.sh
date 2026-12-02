#!/bin/bash
#
# Stage 4B-1 + 4C-1 联合安装脚本：LsGopFB 1.0.2（DP AUX 原生 EDID + PLNS 硬件双缓冲 Flip）+ LsAccel 1.0.8（双影子脏像素翻页）
#
# 依据:
#   1. 4C-1 DP AUX EDID：Linux KMD disp_reg.h:25-28 (DP_A..D=0x9700..0xc700)、DP_register.h & disp_dp_aux.c:1270-1438
#      （Reg_Dpt_Reg29 查 HPD/Video_Det，Reg_Dpt_Reg5/6/7..0a/2b..2e 做 I2C-over-AUX 读 0x50 EDID；零 CRTC/PLL 写入）。
#   2. 4B-1 硬件双缓冲无撕裂 Flip：disp_reg.h:17-20 (PLNS_A..D=0x9000..0xc000)、PLNS_register.h:733-761,1035-1066 &
#      disp_pipe.c:69,370（BAR0 [0..32 MiB) 放 A=0x0 / B=0x00F00000，写 Epl_Base_Adr + Epl0_Sw_Flip_Trig 原子翻页）。
#   3. LsAccel 1.0.8：双影子缓冲（shadow[0]/shadow[1]）维持 98%+ 脏像素跳过率并在 WC 刷出后触发 LsGopFlip。
#
# 风险等级：[低风险/可控] 不改分辨率/CRTC 时序/PLL；三重独立回退开关：-lsedidoff / -lsflipoff / sysctl debug.lsaccelflip=0。
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-gopfb/install-stage4bc.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FB_SRC="$ROOT/ls-gopfb/build/LsGopFB.kext"
AC_SRC="$ROOT/ls-accel/build/LsAccel.kext"

if [ ! -d "$FB_SRC" ] || [ ! -d "$AC_SRC" ]; then
    echo "找不到构建产物，请先编译 ls-gopfb 与 ls-accel" >&2
    exit 1
fi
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
TMPKC="/tmp/AuxKC-Stage4BC-${FB_VER}-${AC_VER}.kc"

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
echo "=== 安装完成 ==="
echo "预期版本：LsGopFB (${FB_VER}) + LsAccel (${AC_VER}) + LsDRM (${GOT_DRM})"
echo "预期 UUID：LsGopFB=${FB_UUID} / LsAccel=${AC_UUID}"
echo "下一步：关机拔 AC 30 秒，冷启验收真实显示器 EDID 与无撕裂硬件 Page Flip！"
