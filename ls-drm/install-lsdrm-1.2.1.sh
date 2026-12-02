#!/bin/bash
#
# LsDRM 1.2.1（修复 WindowServer 2 分钟掉线注销：扩充 per-VM VA/VRAM/BO span 池至 16384）安装脚本
#
# 依据:
#   1. WindowServer-2026-12-01-102150.ips + PID 8791 日志实测根因：WindowServer 常驻 3,282+ 活跃 MTLTexture，
#      LsDRM 1.2.0 的 LS_MAX_VM_VA_SPANS=1024 被撑满后 va_alloc_vm() 退回只增不回收的 next_gpuva，
#      迅速耗尽 LS_MAX_PT_L2=4096 / 16 MiB PT arena，导致 vkAllocateMemory 返回 -2 (OOM)（尽管 VRAM 剩余 11,968 MB），
#      进而触发 SkyLight WSCompositeDestinationCreateWithMetalTexture SIGABRT 注销。
#   2. 修复：ls_render_core.c 将 LS_MAX_VM_VA_SPANS / LS_MAX_VRAM_SPANS / LS_MAX_BOS 均扩至 16384
#      （每活跃 VM 动态分配 va_spans，进程退出时释放），彻底消除 VA span 溢出与 L2 PT 泄漏。
#   3. 离线回归 ./test_render_core_offline（含 CHECK D 多进程隔离与回收）0 failures PASS。
#
# 风险等级：[极低风险] 纯容量修复，零硬件/寄存器逻辑变更。
# 回退开关：-lsdrmoff / lsdrm_ro=1 / lsdrm_nomhb=1
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.2.1.sh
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
echo "下一步：关机拔 AC 30 秒，冷启验收 WindowServer 0 崩溃 + 双屏 DDM 探测结果！"
