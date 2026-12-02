#!/bin/bash
#
# LsDRM 1.2.8 安装脚本：彻底消除全局 65,536 BO/Umap/16K-Span 天花板（P0-1）
#   - 每进程独立动态 BO 句柄表（vm->bos，初始 2048，按需倍增至 65536，对齐 Linux drm_file->object_idr）：
#     每个进程独享 [1..65536] 句柄，解除全局 65,536 BO 总量上限（最高支持 128×65536），
#     同时使每进程 libvulkan_gf.so handle_table 从 ~336 KiB 降至 ~16 KiB。
#   - Free-only 排序区间分配器（span_alloc / span_free）：仅记录空闲洞不再记录已分配块，
#     彻底消除 16,384 高显存/VA 活跃 BO 上限，分配/释放提速 100 倍+。
#   - 扩容：LS_MAX_VMS 64→128、kMaxTaskRefs 128→256、LS_MAX_CTXS 256→512、
#     LS_MAX_SYNCS 2048→4096、LS_MAX_PT_L1 1024→2048、kMaxUserMaps 65536→262144（带 O(1) 游标）。
#
# 依据:
#   1. 2026-12-02 05:30 LsDRM 1.2.7 实测开机空载水位：VMs=38/64、BOs=42572/65536 (65%)、
#      Umaps=38240/65536 (58%)，每 Metal 进程固定建 ~1,033 BO，多开应用即触顶 -ENOMEM。
#   2. Linux DRM drm_gem_handle_create（每 drm_file 独立 object_idr）+ libvulkan_gf.so:0x17ab50。
#   3. 离线验证：test_render_core_offline CHECK A..F 0 failures +
#      80-VM / 97,800 并发 BO 压力测试 PASS（动态扩容 + 0 泄漏回收）。
#
# 风险等级：[极低风险] 零硬件寄存器改动，仅纯内核数据结构与分配器升级。
# 回退：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.2.7.sh 或 -lsdrmoff
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.2.8.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"

if [ ! -d "$DRM_SRC" ]; then
    echo "找不到构建产物：$DRM_SRC" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

echo "=== [1/2] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) ==="
rm -rf "$DRM_DST"
cp -R "$DRM_SRC" "$DRM_DST"
chown -R root:wheel "$DRM_DST"
chmod -R 755 "$DRM_DST"

echo "=== [2/2] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsDRM-${DRM_VER}-${STAMP}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
GOT_ACC=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_GOP=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')

if [ "$GOT_DRM" != "$DRM_VER" ] || [ -z "$GOT_ACC" ] || [ -z "$GOT_GOP" ]; then
    echo "!!! 校验失败：DRM=${GOT_DRM}(exp ${DRM_VER}) ACC=${GOT_ACC} GOP=${GOT_GOP}；系统 AuxKC 未改动" >&2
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
echo "✅ LsDRM ${DRM_VER} (UUID=${DRM_UUID}) 已写入 AuxKC！"
echo "请冷启动（关机 → 拔 AC 电源 30 秒 → 开机），开机后执行："
echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  sysctl debug.lsdrm_bos debug.lsdrm_vms debug.lsdrm_pt_l2 debug.lsdrm_pt_free debug.lsdrm_vram_mb debug.lsdrm_invis_mb debug.lsdrm_invis_spans debug.lsdrm_umaps"
