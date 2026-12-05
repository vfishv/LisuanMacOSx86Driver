#!/bin/bash
#
# LsDRM 1.3.24 安装脚本（纯单一修正版：对齐 Linux gf.ko 底部 CF/CL 表基址 0x10000000 / MMIO 0x18034=0x04000800，默认 cf_enable=0）：
#
#   本版在 1.3.23 基础上仅做一项 Linux 源码对齐修正（不混入探索参数，保留 1.3.23 全部只读探针）：
#     1. 将硬件 CF/CL 压缩表基址从高端 `0x2E4800000`（`cl_base=0x17240`，真机实测硬件回绕/落入
#        `0x01f08e400` 与 `invis_vram` 双向踩踏）迁回 Linux `gf.ko` 真实分配位置 —— `dom_invisual_vram`
#        底部 `0x10000000`（`256 MiB`，8 MiB 对齐，`cl_base = 0x00800`，`MMIO 0x18034 = 0x04000800`）；
#     2. 依据真机实测 6-MHB 全表线性跨度（`268.15 B/cell * 262,144 = 67.05 MiB`），在底部预留
#        `72 MiB`（`[0x10000000 .. 0x14800000)`），`invis_vram` BO 池从 `0x14800000`（328 MiB）起至
#        `0x2E8B00000`（`11,587 MiB`，顶部继续严格保留 `gap_size = 373 MiB`）；
#     3. 同步更新 `lsdrm.cpp` 上报给 UMD 的 `invisVram = 0x2D4300000`（`11,587 MiB`）；
#     4. 开机默认仍保持 `debug.lsdrm_cf_enable = 0`，进桌面后手动开启实测。
#
# 依据:
#   1. Linux 官方驱动源码 (`~/Downloads/Lisuan/driver-analysis/patched-src/`):
#      - `lisuan_gem.c:1710` (`lisuan_gem_alloc_oneshot` 硬编码传 `direction = 0` 给 `lisuan_gem_map_vmnode`，
#        经 `lisuan_gem.c:126` -> `lisuan_vm.c:102` -> `lisuan_vm.c:73` 走 `DRM_MM_INSERT_LOW`，
#        覆盖 `lisuan_vm.c:713` 的未读字段 `cf->buf->flag.direction = 1`)
#      - `lisuan_vm.c:703-759` (`lisuan_init_cf_pool`: 8 MiB 对齐、`cf_total_size = 64 MiB`、`262,144` cells)
#      - `lisuan_device.c:450-459,499,593,607,632-678` (`gap_size = 373 MiB` 顶部预留，`cf_pool_dom = dom_invisual_vram`
#        底部起始 `0x10000000`，`cl_base = (0x10000000 >> 17) = 0x00800`，`cl_size = 4`)
#   2. Linux 官方二进制反汇编 (`~/Downloads/Lisuan/driver-analysis/proprietary/misc.dis`):
#      - `misc.dis:0x0290` (`gf_hw_mhb_init`: `MMIO 0x18034 = (cl_size << 24) | cl_base = 0x04000800`)
#      - `misc.dis:0x1d70` (`gf_map_cf_buffer`: `0x31801c..0x3b801c |= 0x80000000`)
#   3. 7G100 真机实测 (`1.3.23` + `pinpoint_cl_base.py`):
#      - `MMIO 0x18034 = 0x04017240` 时，Ring1 `auto_clear` (`0xBB`) 与 3D DCC (`0x22`/`0xFF`) 均落于
#        `0x01f08d5b6` (`496.55 MiB`, 步长 `268.15 B/cell`，262,144 cells 线性跨度 `67.05 MiB`)；
#        未碰撞 cell（`C0/C1G/C3G/C6G`）已证实硬件 DCC 100% 位精确（`HASH_POST=0/0, GRAD_POST=0/0`）。
#   4. 离线全量回归门禁通过:
#      - `ls-drm/verify_hw_primitives`: 40 PASSED, 0 FAILED；
#      - `ls-drm/test_render_core_offline`: CHECK A~P 全部 PASS（0 failures），验证 `cf_off=0x10000000`、
#        `mmio18034=0x04000800` 及 `invis` BO 位于 `[0x14800000 .. 0x2E8B00000)`。
#
# 风险等级：[低风险] 仅修改 `0x18034` 的 `cl_base` 至 Linux `gf.ko` 实际值并后移 `invis_vram` 起点 72 MiB；
#           开机默认 `debug.lsdrm_cf_enable = 0`，零显示/CRTC/PLL/BAR0 改动。
# 回退：`-lsdrmoff` / `lsdrm_ro=1`，或恢复 `/Library/KernelCollections/LsKexts-bak-*` 与 `AuxiliaryKernelExtensions.kc.bak-*` 并冷启动（拔 AC 30 秒）。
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

if [ "$DRM_VER" != "1.3.24" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.24，实际 ${DRM_VER}" >&2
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
echo "开机后验收步骤："
echo "  1) 核对版本与 UUID（期望 LsDRM 1.3.24 [${DRM_UUID}]）："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  2) 检查 6 路 MHB 0x18034=04000800 & 零 trap 基线："
echo "     sysctl -n debug.lsdrm_cf_probe | head -n 22"
echo "  3) 开启 cf_enable=1 验收全档位 DCC 压缩（期望 TINY/C0/C1G/C3G/C6G 全部 0/0）与 test_cf_decode3："
echo "     sudo python3 ./sweep_cf_profile.py"
