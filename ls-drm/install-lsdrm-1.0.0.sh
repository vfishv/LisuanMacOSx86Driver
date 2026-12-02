#!/bin/bash
#
# LsDRM 1.0.0（Stage 1A 只读探针）安装脚本：安装 /Library/Extensions/LsDRM.kext 并重建 AuxKC
#
# 依据:
#   1. 字符设备与共存机制：nvidia-macos-driver/kexts/NMDRM/nmdrm.cpp:1-283 与 Info.plist:1-30
#      （独立 IOMatchCategory=LsDRM，与 IONDRVFramebuffer / LsGpu.kext 共存互不抢占）
#   2. 源码依据：lisuangpu-dkms-262.2.0.56/lisuan_device.c:374-459、703-757，
#      include/umd_kmd_share.h:347-385（adapter_info_s = 224 B），lisuan_drv.c:76（cluster_slice_mask=0xFFFFFF）
#   3. 反汇编依据：proprietary/misc.dis 0x22a0（gf_get_vf_info -> BAR2+0x22f348）、
#      0x2350（gf_get_gpc_mask -> BAR2+0x22ed00）、0x2370（gf_get_fb_cfg -> BAR2+0x22cc2c）、
#      0x22e0（gf_get_mhu_disable_mask -> BAR2+0x101a8）
#   4. 本机 ioreg 实测：GFX0@0 (4c54:5006) BAR0=0xB0000000 (256 MiB), BAR2=0x82000000 (8 MiB)
#
# 风险等级：[低风险] 仅只读映射 BAR2 读 3 个 strap 寄存器后即释放，0 写寄存器，不碰显示/CRTC/PLL/MMU/Ring
# 回退方案：
#   - 临时禁用：OpenCore boot-args 加 -lsdrmoff
#   - 彻底移除：sudo rm -rf /Library/Extensions/LsDRM.kext && sudo kmutil install --volume-root / --update-all
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.0.0.sh
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
SRC="$DIR/build/LsDRM.kext"
DST="/Library/Extensions/LsDRM.kext"

if [ ! -d "$SRC" ]; then
    echo "找不到 $SRC —— 请先运行 bash $DIR/build.sh" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$SRC/Contents/Info.plist")
UUID=$(dwarfdump --uuid "$SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
echo "Installing LsDRM.kext v${VER} (UUID=${UUID}) -> $DST"

rm -rf "$DST"
cp -R "$SRC" "$DST"
chown -R root:wheel "$DST"
chmod -R 755 "$DST"

echo "Rebuilding Auxiliary Kernel Collection (AuxKC via kmutil create -n aux)..."
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsDRM-${VER}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_VER=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
if [ "$GOT_VER" != "$VER" ]; then
    echo "!!! 校验失败：新 AuxKC 中 com.lisuan.driver.LsDRM 版本为 '${GOT_VER}'，期望 '${VER}'；系统文件未改动" >&2
    exit 2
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
echo "预期版本：com.lisuan.driver.LsDRM (${VER})"
echo "预期 UUID：${UUID}"
echo "下一步：请冷启动（关机 -> 拔 AC 30 秒 -> 开机），开机后执行核对："
echo "  kmutil showloaded | grep LsDRM"
echo "  ls -l /dev/dri/"
echo "  log show --last boot --predicate 'eventMessage CONTAINS \"LsDRM\"' --style compact"
echo "  VK_ICD_FILENAMES=$(cd "$DIR/.." && pwd)/ls-vk-bridge/lisuan_icd.json $(cd "$DIR/.." && pwd)/ls-vk-bridge/test_stage1a_enum"
