#!/bin/bash
#
# LsGopFB 1.2.8 安装脚本：
# 1. 补全 getAttribute(kIOHardwareCursorAttribute) ('crsr') 响应，使 WindowServer 识别并启用 7G100 硬件光标
# 2. 默认开启 debug.lsgopfb_hwcursor = 1（保留 -lshwcursoroff 启动熔断与 sysctl 热关回退）
#
# 依据:
#   1. macOS IOFramebuffer 参考实现与 SDK:
#      - nvidia-macos-driver kexts/NVRMFB/fb/nvrm-fb.cpp:5334-5338 (getAttribute 必须响应 kIOHardwareCursorAttribute='crsr')
#      - MacOSX.sdk IOKit/graphics/IOGraphicsTypes.h:259 (kIOHardwareCursorAttribute = 'crsr')
#   2. Lisuan Linux 驱动源码 (lisuangpu-dkms-262.2.0.56):
#      - display/crtc/disp_plane.c:250-255, 277-278, 423-446 (DISP_CURSOR_PLANE 寄存器与启用/禁用序列)
#      - display/crtc/disp_crtc.c:500-505 & display/crtc/disp_pipe.c:71, 383-384 (Cs_Vsync_On_Flip & Cs_Sw_Flip_En/Trig)
#      - kms/gf_kms.c:1094-1114 (A8R8G8B8 + DISP_CS_TYPE_COLOR_ALPHA=4 + flip_immediate=true)
#   3. 1.2.7 实测结论 (2026-12-06):
#      - 缺少 kIOHardwareCursorAttribute 响应且开机默认 0，导致 WindowServer 启动探测缓存为软件光标后不再调用 setCursorImage/setCursorState
#
# 风险等级：[低风险] 仅补全硬件光标能力上报与默认开启；不碰主扫描面/LsDRM/LsAccel。
# 回退：桌面热切 `sudo sysctl -w debug.lsgopfb_hwcursor=0`、boot-arg `-lshwcursoroff`，或恢复自动备份的 AuxKC。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GOP_SRC="$ROOT/ls-gopfb/build/LsGopFB.kext"
GOP_DST="/Library/Extensions/LsGopFB.kext"

if [ ! -e "$GOP_SRC" ]; then
    echo "找不到构建产物：$GOP_SRC（请先运行 cd ls-gopfb && ./build.sh）" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

GOP_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$GOP_SRC/Contents/Info.plist")
GOP_UUID=$(dwarfdump --uuid "$GOP_SRC/Contents/MacOS/LsGopFB" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

echo "=== [1/2] 安装 LsGopFB v${GOP_VER} (UUID=${GOP_UUID}) ==="
rm -rf "$GOP_DST"
cp -R "$GOP_SRC" "$GOP_DST"
chown -R root:wheel "$GOP_DST"
chmod -R 755 "$GOP_DST"

echo "=== [2/2] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsGopFB-${GOP_VER}-${STAMP}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_GOP=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')
GOT_ACC=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')

if [ "$GOT_GOP" != "$GOP_VER" ] || [ -z "$GOT_ACC" ] || [ -z "$GOT_DRM" ]; then
    echo "!!! 校验失败：GOP=${GOT_GOP}(exp ${GOP_VER}) ACC=${GOT_ACC} DRM=${GOT_DRM}；系统 AuxKC 未改动" >&2
    exit 2
fi

if [ -f "$TARGET" ]; then
    cp -p "$TARGET" "${TARGET}.bak-${STAMP}"
    echo "旧 AuxKC 已备份：${TARGET}.bak-${STAMP}"
fi
mv "$TMPKC" "$TARGET"
chown root:wheel "$TARGET"
chmod 644 "$TARGET"

echo ""
echo "✅ AuxKC 已更新（LsGopFB ${GOP_VER} UUID=${GOP_UUID}）。"
echo "请关机 → 拔掉主机 AC 电源 30 秒 → 重新开机。"
echo "开机后核对："
echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  sysctl debug.lsgopfb_hwcursor debug.lsgopfb_hwcursor_imgs debug.lsgopfb_hwcursor_moves debug.lsgopfb_hwcursor_fallbacks"
