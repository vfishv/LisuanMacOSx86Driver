#!/bin/bash
#
# Stage 4C-2 Step 2 联合安装脚本：单卡 7G100 真·双屏扩展桌面 + 4K 双缓冲硬 Flip
#   - LsDRM   1.2.2（BAR0 GOP 保留区扩至 128 MiB，12 GB 仅占 1%，支持 4K 双缓冲 + 双头独立显存）
#   - LsGopFB 1.1.0（双头 IOFramebuffer：Head 0=PLNS_A/DP_A + Head 1=PLNS_D/DP_D，各自独立 EDID 与双缓冲硬 Flip）
#   - LsAccel 1.1.0（2x DisplayPipe + 2-head AGDC，每条管线按 pipe+0x98 独立路由至对应 LsGopFB 头）
#
# 依据:
#   1. Stage 4C-2 Step 1 实测日志：插 2 台 DP 显示器时 UEFI 已同时点亮 DP_A(PLNS_A=0x9000, DELL U2725QE) 与
#      DP_D(PLNS_D=0xc000, HKC 27")，均扫 BAR0+0；仅需写 PLNS_D 的 Epl_Base_Adr + Epl0_Sw_Flip_Trig 切至独立显存即可双屏独立显示，零 CRTC/PLL/PHY 写入。
#   2. NullMoth NVRM（NVRM.cpp:108-134, nvrm-accel.cpp:394,638,658）：子 nub 挂第 2 个 IOFramebuffer（IOFBDependentIndex=1），
#      IOAccelDisplayPipe+0x98 存放所属 IOFramebuffer*，LsAccel populateAccelConfig maxfb=2。
#
# 风险等级：[低风险/可控] 零 CRTC/PLL/PHY 写入；单屏启动时自动退回单头 + 4K 双缓冲硬 Flip；
# 回退开关：-lsdualoff（强制单头）/ -lsflipoff（关硬 Flip）/ -lsddmoff（关 DDM 探测）。
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-gopfb/install-stage4c2-dual.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
FB_SRC="$ROOT/ls-gopfb/build/LsGopFB.kext"
AC_SRC="$ROOT/ls-accel/build/LsAccel.kext"

for k in "$DRM_SRC" "$FB_SRC" "$AC_SRC"; do
    if [ ! -d "$k" ]; then
        echo "找不到构建产物 $k" >&2
        exit 1
    fi
done
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
FB_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$FB_SRC/Contents/Info.plist")
FB_UUID=$(dwarfdump --uuid "$FB_SRC/Contents/MacOS/LsGopFB" 2>/dev/null | awk '{print $2}')
AC_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$AC_SRC/Contents/Info.plist")
AC_UUID=$(dwarfdump --uuid "$AC_SRC/Contents/MacOS/LsAccel" 2>/dev/null | awk '{print $2}')

echo "Installing LsDRM v${DRM_VER} (${DRM_UUID}) + LsGopFB v${FB_VER} (${FB_UUID}) + LsAccel v${AC_VER} (${AC_UUID})..."
rm -rf /Library/Extensions/LsDRM.kext /Library/Extensions/LsGopFB.kext /Library/Extensions/LsAccel.kext
cp -R "$DRM_SRC" /Library/Extensions/LsDRM.kext
cp -R "$FB_SRC"  /Library/Extensions/LsGopFB.kext
cp -R "$AC_SRC"  /Library/Extensions/LsAccel.kext
chown -R root:wheel /Library/Extensions/LsDRM.kext /Library/Extensions/LsGopFB.kext /Library/Extensions/LsAccel.kext
chmod -R 755 /Library/Extensions/LsDRM.kext /Library/Extensions/LsGopFB.kext /Library/Extensions/LsAccel.kext

echo "Rebuilding Auxiliary Kernel Collection (AuxKC via kmutil create -n aux)..."
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-Stage4C2-Dual.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
GOT_FB=$(echo "$INSPECT"  | awk '$1=="com.lisuan.LsGopFB" {print $2}')
GOT_AC=$(echo "$INSPECT"  | awk '$1=="com.lisuan.LsAccel" {print $2}')
if [ "$GOT_DRM" != "$DRM_VER" ] || [ "$GOT_FB" != "$FB_VER" ] || [ "$GOT_AC" != "$AC_VER" ]; then
    echo "!!! 校验失败：DRM=${GOT_DRM}(exp ${DRM_VER}) FB=${GOT_FB}(exp ${FB_VER}) AC=${GOT_AC}(exp ${AC_VER})；系统文件未改动" >&2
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
echo "=== Stage 4C-2 Step 2 安装完成 ==="
echo "预期版本：LsDRM (${DRM_VER}) + LsGopFB (${FB_VER}) + LsAccel (${AC_VER})"
echo "预期 UUID：LsDRM=${DRM_UUID} / LsGopFB=${FB_UUID} / LsAccel=${AC_UUID}"
echo "下一步：把 2 台 DP 显示器都插在 7G100 上 -> 关机拔 AC 30 秒 -> 冷启验收真·双屏扩展桌面！"
