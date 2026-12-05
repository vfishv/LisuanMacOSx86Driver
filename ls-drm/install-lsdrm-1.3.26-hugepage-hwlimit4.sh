#!/bin/bash
#
# LsDRM 1.3.26 安装脚本（64 KiB GPU 显存大页 MEM_TYPE_64KB 默认启用 + debug.lsdrm_hw_limit 默认 2 -> 4）：
#
#   本版在 1.3.25（80 MiB 底部 CF/CL 压缩池默认启用 + 6-MHB+MMIO 只读探针 + Ring1 GCE 独立拷贝环）基础上
#   完成 2 项经源码验证的性能升级（零探索项，均带热开关与启动急停）：
#     1. 7G100 硬件 64 KiB 显存大页（MEM_TYPE_64KB，默认开机启用 `debug.lsdrm_huge_page=1`）：
#        - 每进程 VA 硬隔离为 4K 池 `[0x10_0000_0000..0x20_0000_0000)` 与按需 64K 池 `[0x20_0000_0000..0x30_0000_0000)`
#          （溢出/显式 hint 游标起自 `0x30_0000_0000`），从根上杜绝 4K/64K 共用 L1 PDE 冲突；
#        - `LS_GF_GEM_CREATE` 仅对 `>= 64 KiB` 的本地 VRAM BO（含全部压缩 BO）做 64 KiB 对齐与向上取整，
#          `< 64 KiB` 小 BO 保持 4 KiB 分配不浪费 256 MiB BAR0；
#        - L1 PDE 写 `Page_size=1`（bit 5 = `0x20`），L2 6-bit 索引（64 项 × 4 B），VRAM L2 PTE 编码 `(pfn64 << 2) & 0x7FFFFFC`；
#        - `ls_render_walk_pt_owner`（WindowServer `SURF_PUBLISH` 零拷贝）与 `cf_trace` 同步识别 L1 bit 5 按 64 KiB 还原任意 4 KiB 偏移物理地址；
#        - 逐 BO 记住 `mapped_64k` 与 VA 池来源，支持 `sysctl debug.lsdrm_huge_page=0/1` 安全热切与 `-lsnohugepage` 启动锁关；
#        - 新增只读观测 sysctl：`debug.lsdrm_pt_l2_64k` / `debug.lsdrm_huge_bos` / `debug.lsdrm_huge_active`。
#     2. 调度并发上限 `debug.lsdrm_hw_limit` 开机默认由 `2` 调整为 `4`：
#        - 多进程与 WindowServer 争用期 `per_owner_cap = hw_limit / 2` 由 `1` 恢复为 `2`（对齐 Linux `lisuan_ring.c:110` 单队列 2 在途），
#          消除普通 3D 应用被单作业串行化限流，同时完整保留 WindowServer 高优直通与 `HighPrioGuard` 让路门禁。
#
# 依据:
#   1. Linux 官方驱动源码与反汇编 (`~/Downloads/Lisuan/driver-analysis/patched-src/`):
#      - `lisuan_drv.c:310`: `ls_dev->hwctl.enable_local_huge_page = 1`（Ubuntu 官方驱动默认开启）
#      - `lisuan_device.h:60-62`: `GPU_HUGE_PAGE_SHIFT = 16`、`GPU_HUGE_PAGE_SIZE = 65536`
#      - `lisuan_device.c:715`: `local_heap_alignment = 65536`（与 `lsdrm.cpp:2473` 已对齐）
#      - `lisuan_gem.c:225-234,625`: 本地 VRAM BO 64 KiB 对齐与 `large_page = 1`
#      - `lisuan_vm.c:575-579`: `MEM_TYPE_64KB` 三级页表拆分 `8/10/6/16`（L1 覆盖 4 MiB，L2 64 项）
#      - `lisuan_vm_cpu.c:61-62,108,195-219` & `lisuan_vm_gpu.c:150-151,233,310-335`: L1 PDE `Page_size` bit 5 = `0x20`、L2 VRAM `(pfn64 << 2) & 0x7FFFFFC`
#      - `lisuan_ring.c:110`: `hw_submission_limit = 2`（单队列 2 在途）
#   2. 离线全量回归门禁通过:
#      - `ls-drm/verify_hw_primitives`: 40 PASSED, 0 FAILED（含 `gf_hw_init_tlb_level1_pte` bit5=1 与 `gf_hw_misc.o` 逐 bit 一致）
#      - `ls-drm/test_render_core_offline`: CHECK A~Q 全部 PASS（0 failures）：
#        真实 `libvulkan_gf.so` 首启即映射 8 个 64 KiB 大页 BO（`PT_L2 64K=7`），`CHECK Q` 验证 5 MiB 跨双 L1 PDE（`0x00082921/0x00082961`）、
#        `walk_pt_owner` 非 64K 对齐偏移还原 PA、4 KiB BAR0 小 BO 零膨胀（`+4 KiB`）、`huge_page 1->0->1` 热切零泄漏与默认 `hw_limit=4`。
#
# 风险等级：[低风险] 与 Ubuntu 官方默认配置对齐；内置 `-lsnohugepage` / `-lscfoff` / `-lsdrmoff` / 实时 `sysctl` 多重逃生通道。
# 回退：在线热关 `sudo sysctl -w debug.lsdrm_huge_page=0 debug.lsdrm_hw_limit=2`；
#       或 OpenCore boot-arg 加 `-lsnohugepage` 锁定纯 4 KiB 页表；
#       或恢复 `/Library/KernelCollections/LsKexts-bak-*` 与 `AuxiliaryKernelExtensions.kc.bak-*` 并冷启动（拔 AC 30 秒）。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"

if [ ! -e "$DRM_SRC" ]; then
    echo "找不到构建产物：$DRM_SRC（请先运行 bash ls-drm/build.sh）" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

if [ "$DRM_VER" != "1.3.26" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.26，实际 ${DRM_VER}" >&2
    exit 1
fi

BAK_DIR="/Library/KernelCollections/LsKexts-bak-${STAMP}"
mkdir -p "$BAK_DIR"
[ -d "$DRM_DST" ] && cp -Rp "$DRM_DST" "$BAK_DIR/LsDRM.kext"
echo "旧 kext 已备份：$BAK_DIR"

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
echo "✅ LsDRM ${DRM_VER} (${DRM_UUID}) 已安装完成！（LsAccel=${GOT_ACC}, LsGopFB=${GOT_GOP} 保持不变）"
echo "⚠️  请执行冷启动：关机 → 拔掉 AC 电源等待 30 秒 → 重新开机。"
echo ""
echo "开机后验收步骤（开机默认即 huge_page=1 + hw_limit=4 + cf_enable=1）："
echo "  1) 核对版本与 UUID（期望 LsDRM 1.3.26 [${DRM_UUID}]）："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  2) 核对 64 KiB 大页、hw_limit=4、零拷贝扫描、CF 压缩与 BAR0 水位："
echo "     sysctl debug.lsdrm_huge_page debug.lsdrm_pt_l2_64k debug.lsdrm_pt_l2 debug.lsdrm_huge_bos debug.lsdrm_huge_active debug.lsdrm_hw_limit debug.lsdrm_zc_blits debug.lsdrm_cf_enable debug.lsdrm_cf_fails debug.lsdrm_vram_mb debug.lsdrm_reset_count"
echo "  3) 运行 Metal 3 合成回归测试："
echo "     \"$ROOT/ls-metal-plugin/stage2_metal_test\" --ws-preflight"
