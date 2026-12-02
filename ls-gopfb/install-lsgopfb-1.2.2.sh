#!/bin/bash
#
# LsGopFB 1.2.2 硬件 10-bit CRTC Gamma LUT 安装脚本
#   - LsGopFB 1.2.2：将 IOFramebuffer::setGammaTable() 从空桩接入 Lisuan 7G100 CRTC
#     256×30-bit (10bpc) 硬件 Gamma LUT（支持 1/3 通道、8/16-bit 宽表线性重采样、
#     每头缓存并在切分辨率/DPMS 唤醒后自动恢复），支持 ColorSync 色彩校准与夜间模式（Night Shift）。
#   - 新增启动开关 -lsnogamma（一键旁路硬件 LUT，免重装回退）。
#
# 依据:
#   1. Linux DDM 源码 display/display.h:957-976 (DISP_GAMMA_RAMP_RGB_LUT_LENGTH=256,
#      disp_gamma_ramp_rgb_t, disp_gamma_info_t)
#   2. Linux DDM 源码 display/display.c:670-686 (display_set_gamma -> disp_pipe_set_lut)
#   3. Linux DDM 源码 display/crtc/disp_pipe.c:702-742 (disp_pipe_set_lut: 0xCFF0/0xCFF4 FIFO 写入 +
#      Gam_En=1, Gam_Width=30B + Gam_Sw_Flip_Trig=1 原子生效，无黑屏、不触碰 PLL/DP)
#   4. Linux DDM 源码 display/common/disp_hw_common.c:16-45 (disp_prepare_gamma_fifo 10-bit 打包)
#
# 风险等级：[中低风险] 仅写 CRTC LUT FIFO 与 Gam_Sw_Flip_Trig，不触碰 PLL/DP/显存；
#           保留 -lsnogamma 旁路开关与 1.2.1 一键回退。
# 回退：boot-arg 加 -lsnogamma，或 sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-gopfb/install-lsgopfb-1.2.1.sh
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-gopfb/install-lsgopfb-1.2.2.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FB_SRC="$ROOT/ls-gopfb/build/LsGopFB.kext"
FB_DST="/Library/Extensions/LsGopFB.kext"

if [ ! -d "$FB_SRC" ]; then
    echo "找不到构建产物 $FB_SRC" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

FB_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$FB_SRC/Contents/Info.plist")
FB_CLS=$(/usr/libexec/PlistBuddy -c "Print :IOKitPersonalities:LsGopFB-7G100:IOClass" "$FB_SRC/Contents/Info.plist")
FB_UUID=$(dwarfdump --uuid "$FB_SRC/Contents/MacOS/LsGopFB" 2>/dev/null | awk '{print $2}')

if [ "$FB_CLS" != "LsAmdGopFB" ]; then
    echo "!!! 校验失败：IOClass='${FB_CLS}' (期望 LsAmdGopFB)" >&2
    exit 2
fi

echo "=== [1/2] 安装 LsGopFB v${FB_VER} (IOClass=${FB_CLS}, UUID=${FB_UUID}) ==="
rm -rf "$FB_DST"
cp -R "$FB_SRC" "$FB_DST"
chown -R root:wheel "$FB_DST"
chmod -R 755 "$FB_DST"

echo "=== [2/2] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
STAMP=$(date +%Y%m%d-%H%M%S)
TMPKC="/tmp/AuxKC-LsGopFB-${FB_VER}-${STAMP}.kc"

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
if [ "$GOT_FB" != "$FB_VER" ] || [ -z "$GOT_AC" ] || [ -z "$GOT_DRM" ]; then
    echo "!!! 校验失败：FB=${GOT_FB}(exp ${FB_VER}) AC=${GOT_AC} DRM=${GOT_DRM}；系统文件未改动" >&2
    exit 3
fi

SZ=$(stat -f %z "$TMPKC")
if [ "$SZ" -lt 1000000 ]; then
    echo "!!! 校验失败：AuxKC 体积异常 (${SZ} B)；系统文件未改动" >&2
    exit 4
fi

if [ -f "$TARGET" ]; then
    cp -p "$TARGET" "${TARGET}.bak-${STAMP}"
    echo "旧 AuxKC 已备份：${TARGET}.bak-${STAMP}"
fi

mv "$TMPKC" "$TARGET"
chown root:wheel "$TARGET"
chmod 644 "$TARGET"

echo ""
echo "=== LsGopFB ${FB_VER} 安装完成（冷启动后生效）==="
echo "  LsGopFB.kext : v${FB_VER}  IOClass=${FB_CLS}  UUID=${FB_UUID}"
echo "  LsAccel.kext : v${GOT_AC}"
echo "  LsDRM.kext   : v${GOT_DRM}"
echo ""
echo "下一步："
echo "  1. 关机 -> 拔 AC 电源 30 秒 -> 冷启动开机"
echo "  2. 开机后核对：kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  3. 打开“系统设置 -> 显示器 -> 夜间模式（Night Shift）”或切换颜色描述文件验证硬件 LUT 实时生效"
