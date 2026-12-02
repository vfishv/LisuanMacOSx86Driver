#!/bin/bash
#
# LsDRM 1.1.6（Stage 3D：GPUVA 空闲表回收复用 + 16 MiB PT 页表区扩容，根治登录后 WindowServer 崩溃循环）安装脚本
#
# 依据:
#   1. 2026-12-01 07:40:06–07:40:58 连续 6 份崩溃报告（/Library/Logs/DiagnosticReports/WindowServer-2026-12-01-0740*.ips）：
#      全部死于 EXC_BAD_ACCESS at 0x00000000000001a8（libvulkan_gf.so + 0x1c17b4），紧接 create_chip_image() 返回 NULL (-ENOMEM)。
#   2. ls_render_core.c:600-608 根因：d->next_gpuva 单调递增永不回收，且 LS_PT_ARENA_BYTES 仅 4 MiB（1,004 张 L2 页表 ≈ 3.92 GiB），
#      登录后 40-50 秒累计 GPUVA 耗尽页表区，且进程崩溃重启后不回收导致每次重启立即崩溃循环。
#   3. 改动：复用 span_alloc/span_free 为 GPUVA 建立 [64 GiB..128 GiB) 回收空闲表（LS_GF_GEM_FREE_VA 与 ls_render_gem_close 归还 VA），
#      同时将 LS_PT_ARENA_BYTES 扩至 16 MiB、LS_MAX_PT_L2 扩至 4096（支持 16 GiB 同时活跃 GPUVA）。
#
# 风险等级：[低风险/可控] 纯虚拟地址回收与页表池扩容，零硬件 MMIO/显示改动。
# 回退开关：-lsdrmoff / lsdrm_ro=1 / lsdrm_nomhb=1
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.1.6.sh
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
