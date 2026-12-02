#!/bin/bash
#
# LsDRM 1.2.3 + libvulkan_lisuan.dylib（修复 WindowServer 泄漏占满 umaps[4096] 导致多进程 mmap_bo ENOMEM / vkCreateDevice SIGSEGV）安装脚本
#
# 依据:
#   1. 实测 LS_VK_DRM_TRACE=1 ./ls-metal-plugin/stage2_metal_test --compute-only 证据：
#      real GEM_CREATE (h=106861) -> 0，real GEM_MAP_VA -> 0，real mmap_bo FAILED (errno=12 / ENOMEM)，
#      导致 libvulkan_gf.so vkCreateDevice 内 memset(NULL, 0, 27840) SIGSEGV，geekbench_avx2 --compute-list 崩溃。
#   2. 根因一（ls-vk-bridge/drm_backend.c:117,845-884）：MAX_REAL_MAPS=2048 过小，双屏 WindowServer 活跃映射超 2048 后
#      b_mmap 丢跟踪，后续 b_munmap 漏发 LS_DRM_IOCTL_MUNMAP_BO，永久泄漏内核 sl.umaps[] 槽位。
#      修复：g_real_maps 改为动态扩容数组（初始 4096，按需倍增），消除丢跟踪。
#   3. 根因二（ls-drm/lsdrm.cpp:56,343-398）：全局 kMaxUserMaps=4096（为 LS_MAX_BOS=16384 的 1/4）且
#      LS_DRM_IOCTL_GEM_CLOSE 未兜底回收同 (task, boHandle) 残留 umaps。
#      修复：kMaxUserMaps 扩至 32768（按槽 IOMalloc 动态分配，减小静态 BSS），UserBoMap 记录 boHandle 并在
#      GEM_CLOSE 时同步释放残留 IOMemoryMap*（锁外 release），并补充 MMAP_BO 满载诊断日志。
#
# 风险等级：[极低风险] 纯主机侧 BO 映射表容量与泄漏修复，零硬件/寄存器/页表/显示改动。
# 回退开关：-lsdrmoff / lsdrm_ro=1 / lsdrm_nomhb=1
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.2.3.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DIR="$ROOT/ls-drm"
SRC="$DIR/build/LsDRM.kext"
DST="/Library/Extensions/LsDRM.kext"
VK_SRC="$ROOT/ls-vk-bridge/libvulkan_lisuan.dylib"
VK_DST="/Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib"

if [ ! -d "$SRC" ]; then
    echo "找不到 $SRC —— 请先运行 bash $DIR/build.sh" >&2
    exit 1
fi
if [ ! -f "$VK_SRC" ]; then
    echo "找不到 $VK_SRC —— 请先运行 make -C $ROOT/ls-vk-bridge libvulkan_lisuan.dylib" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$SRC/Contents/Info.plist")
UUID=$(dwarfdump --uuid "$SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
VK_UUID=$(dwarfdump --uuid "$VK_SRC" 2>/dev/null | awk '{print $2}')
echo "=== 1/2 安装用户态 libvulkan_lisuan.dylib (UUID=${VK_UUID}) ==="
cp "$VK_SRC" "$VK_DST"
chown root:wheel "$VK_DST"
chmod 755 "$VK_DST"
codesign -f -s - "$VK_DST" 2>/dev/null || true

echo "=== 2/2 安装内核态 LsDRM.kext v${VER} (UUID=${UUID}) -> $DST ==="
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
echo "预期内核版本：LsDRM (${VER}) + LsAccel (${GOT_ACCEL:-none}) + LsGopFB (${GOT_GOP:-none})"
echo "预期 LsDRM UUID：${UUID}"
echo "已部署用户态：${VK_DST} (UUID=${VK_UUID})"
echo "下一步：关机拔 AC 30 秒，冷启后验收 stage2_metal_test + Geekbench 7 (Metal & OpenCL)！"
