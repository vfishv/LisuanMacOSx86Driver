#!/bin/bash
#
# LsDRM 1.1.5（Stage 3D：修复 GF_GET_CELLINDEX / GF_ALLOC_CELL_INDEX 返回 0xFFFFFFFF 消除 CF 0 号槽踩踏）安装脚本
#
# 依据:
#   1. 2026-12-01 07:20 实测屏摄：LsDRM 1.1.4 迁离 cl_base 后 07:20 时钟彻底清晰，但地球壁纸仍有 8x8 压缩方块与红边，
#      且登录后死机。
#   2. Linux KMD 与 libvulkan_gf.so 反汇编实证：
#      - lisuan_gem.c:885-888: 无 cf_node 时 GF_ALLOC_CELL_INDEX 必须返回 cell_index = 0xFFFFFFFF（而非 0）
#      - lisuan_drm.h:235-253: lisuan_drm_get_cellindex / lisuan_drm_alloc_cell_index / lisuan_drm_get_kmd_fmt 结构体定义
#      - libvulkan_gf.so 0x193c46-0x193c51 (pil::gf::resource_c::update_compression_length_index):
#        检测到 cell_index == 0xFFFFFFFF 时自动置 compress_fmt = 0，干净关闭硬件压缩，消除全部纹理共用 0 号压缩槽踩踏。
#
# 风险等级：[极低风险] 零硬件 MMIO 改动，仅修正 3 个 ioctl 的返回结构体字段。
# 回退开关：-lsdrmoff / lsdrm_ro=1 / lsdrm_nomhb=1
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.1.5.sh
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

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_VER=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
GOT_ACCEL=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_GOP=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')
if [ "$GOT_VER" != "$VER" ]; then
    echo "!!! 校验失败：新 AuxKC 中 com.lisuan.driver.LsDRM 版本为 '${GOT_VER}'，期望 '${VER}'；系统文件未改动" >&2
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
echo "预期版本：LsDRM (${VER}) + LsAccel (${GOT_ACCEL:-none}) + LsGopFB (${GOT_GOP:-none})"
echo "预期 UUID：${UUID}"
echo "下一步：关机拔 AC 30 秒，显示器插 Lisuan 7G100 冷启动验收！"
