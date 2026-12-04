#!/bin/bash
#
# LsGopFB 1.2.6 + LsAccel 1.1.10 联合安装脚本：
# 10-bit 像素深度（30-Bit Color / X2R10G10B10）端到端打通 + 消除 120Hz→60Hz 切模式泛红滤镜
#
# 依据:
#   1. Lisuan Linux 驱动源码 (lisuangpu-dkms-262.2.0.56):
#      - display/crtc/disp_plane.c:158-167 (DISP_FB_FMT_X2R10G10B10 -> PLNS_MMIO_10_EPL_FMT_ARGB2101010 + NORMAL 位序 R[29:20] G[19:10] B[9:0])
#      - display/crtc/disp_crtc.c:256-261 (output_444_bpc_mask & (1 << DISP_COLOR_DEPTH_10) -> bpc=10)
#   2. NullMoth 参考实现 (nvidia-macos-driver):
#      - kexts/NVRM/accel/nv_iop_pixel.h:16-78 & nvrm-accel.cpp:1560-1595 (Framebuffer 通报 30-bit 扫描标志，Accel 按源格式 BGRA / l10r / RGhA 匹配或转换)
#   3. 本项目实机诊断 (2026-12-04):
#      - LsGopFB 1.2.5 切到 60Hz 时成功把 DELL 硬件平面切到 X2R10G10B10，但 LsAccel 1.1.9 仍将 8-bit BGRA 裸拷进 10-bit 缓冲导致全屏泛红；
#      - LsGopFB 1.2.6 新增 LS_GOPFB_ABI_VERSION4 (scanout_30bit)；LsAccel 1.1.10 在 10-bit 扫描态下：
#        * l10r 源与 7G100 X2R10G10B10 位序逐位一致 -> 直走零拷贝硬件 DMA Blit！
#        * BGRA 8-bit 源 -> 按位复制扩宽为 X2R10G10B10（彻底消除泛红滤镜）；
#        * RGhA HDR 半浮点源 -> 转换至 X2R10G10B10。
#
# 风险等级：[低风险] 兼容 V1..V4 ABI，开机默认 8-bit，支持 `-lsno10bit` 一键关闭 10-bit。
# 回退：OpenCore boot-arg 加 `-lsno10bit` 或恢复自动备份的 AuxKC。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GOP_SRC="$ROOT/ls-gopfb/build/LsGopFB.kext"
ACC_SRC="$ROOT/ls-accel/build/LsAccel.kext"

GOP_DST="/Library/Extensions/LsGopFB.kext"
ACC_DST="/Library/Extensions/LsAccel.kext"

for p in "$GOP_SRC" "$ACC_SRC"; do
    if [ ! -e "$p" ]; then
        echo "找不到构建产物：$p" >&2
        exit 1
    fi
done
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

GOP_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$GOP_SRC/Contents/Info.plist")
ACC_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$ACC_SRC/Contents/Info.plist")
GOP_UUID=$(dwarfdump --uuid "$GOP_SRC/Contents/MacOS/LsGopFB" 2>/dev/null | awk '{print $2}')
ACC_UUID=$(dwarfdump --uuid "$ACC_SRC/Contents/MacOS/LsAccel" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

echo "=== [1/3] 安装 LsGopFB v${GOP_VER} (UUID=${GOP_UUID}) ==="
rm -rf "$GOP_DST"
cp -R "$GOP_SRC" "$GOP_DST"
chown -R root:wheel "$GOP_DST"
chmod -R 755 "$GOP_DST"

echo "=== [2/3] 安装 LsAccel v${ACC_VER} (UUID=${ACC_UUID}) ==="
rm -rf "$ACC_DST"
cp -R "$ACC_SRC" "$ACC_DST"
chown -R root:wheel "$ACC_DST"
chmod -R 755 "$ACC_DST"

echo "=== [3/3] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsGopFB-${GOP_VER}-LsAccel-${ACC_VER}-${STAMP}.kc"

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

if [ "$GOT_GOP" != "$GOP_VER" ] || [ "$GOT_ACC" != "$ACC_VER" ] || [ -z "$GOT_DRM" ]; then
    echo "!!! 校验失败：GOP=${GOT_GOP}(exp ${GOP_VER}) ACC=${GOT_ACC}(exp ${ACC_VER}) DRM=${GOT_DRM}；系统 AuxKC 未改动" >&2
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
echo "✅ AuxKC 已更新（LsGopFB ${GOP_VER} + LsAccel ${ACC_VER}）。"
echo "请关机 → 拔掉主机 AC 电源 30 秒 → 重新开机。"
echo "开机后核对："
echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  system_profiler SPDisplaysDataType"
