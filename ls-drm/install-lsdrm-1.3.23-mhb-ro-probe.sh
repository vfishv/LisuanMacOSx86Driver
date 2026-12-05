#!/bin/bash
#
# LsDRM 1.3.23 安装脚本（纯只读 6-MHB Cl_illegal + 通用 BAR2 MMIO 转储探针版；零硬件行为改动，默认 cf_enable=0）：
#
#   本版在 1.3.21/1.3.22 基础上不改动任何硬件写序列、MHB/DMC 配置、页表编码或 CF 分配逻辑，
#   仅补齐 1.3.22 只读探针的 4 个盲区以一次冷启动定位 CF 读写失配根因：
#     1. 开机写前快照（VBIOS 原始值）：在 `ensureRenderInitedLocked` 写任意寄存器前保存
#        `0x101a8`、`0x18034[0..5]`、`0x18140[0..5]`、`0x31801c[0..5]`，写入内核日志并在 `debug.lsdrm_cf_probe` 输出；
#     2. 6 路 MHB 状态与硬件 `Cl_illegal` / `Page fault` 陷阱：在 `debug.lsdrm_cf_probe` 中逐路读取
#        `MHB[0..5]`（`0x18000 + i*0x200`）的 `+0x34`（验证广播）、`+0xb4`（`Cl_illegal`/PF）、
#        `+0x74`（`Engine ID` + `Cl_Acc_Addr`）、`+0x154`（`illegal Vfid`）、`+0x60/+0x64/+0x140` 与 PHB `0x18cb4/c60/c64`；
#     3. 新增通用纯只读 BAR2 转储 sysctl：`debug.lsdrm_mmio_addr`（RW quad，默认 `0x18000`，严格 `< bar2Len - 256` 校验）
#        与 `debug.lsdrm_mmio_dump`（RD string，每次只读打印 256 B = 64 dword）；
#     4. `CF_TRACE` 容量扩至 8 槽，新增只读 ioctl 计数 `cf_get_cell_cnt` / `cf_alloc_cell_cnt` / `cf_kmdfmt_cnt`。
#
# 依据:
#   1. Linux 官方二进制反汇编 (`~/Downloads/Lisuan/driver-analysis/proprietary/misc.dis`):
#      - `misc.dis:0x15b0..0x17e3` (`gf_handle_mhb_irq`：6 路 MHB `0x18000+i*0x200` 的 `+0xb4` bit1=`Cl_illegal` / bit0=`PF`、
#        `+0x74` `Cl_Acc_Addr`、`+0x154` `Vfid`、`+0x60/+0x64` 与 PHB `0x18cb4/c60/c64`)
#      - `misc.dis:0x0290` (`gf_hw_mhb_init`：`0x18034` / `0x1803c` / `0x101a8` / `0x101ac`)
#      - `misc.dis:0x1d70` (`gf_map_cf_buffer`：`0x31801c..0x3b801c` step `0x20000` bit31)
#      - `misc.dis:0x2270,0x2320` (`gf_set_mhb_fb_vf` / `gf_get_vf_fb_size`：`0x18140`)
#   2. Linux 官方驱动源码 (`~/Downloads/Lisuan/driver-analysis/patched-src/`):
#      - `lisuan_gem.c:807-924` (`LS_GF_GET_CELLINDEX` / `LS_GF_ALLOC_CELL_INDEX` / `LS_GF_GET_KMDFMT`)
#   3. 离线全量回归门禁通过:
#      - `ls-drm/verify_hw_primitives`: 40 PASSED, 0 FAILED；
#      - `ls-drm/test_render_core_offline`: CHECK A~P 全部 PASS（0 failures）。
#
# 风险等级：[极低风险] 纯只读 MMIO 诊断，零硬件写行为改动，开机默认 `debug.lsdrm_cf_enable=0`。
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

if [ "$DRM_VER" != "1.3.23" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.23，实际 ${DRM_VER}" >&2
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
echo "开机后只读探针验收步骤："
echo "  1) 核对版本与 UUID（期望 LsDRM 1.3.23 [${DRM_UUID}]）："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  2) 读取开机写前 VBIOS 快照 + 6 路 MHB + Cl_illegal 状态（cf_enable=0 基线）："
echo "     sysctl -n debug.lsdrm_cf_probe | head -n 25"
echo "  3) 开启 cf_enable=1 触发一次 CF 渲染并立即检查 6 路 MHB Cl_illegal / Cl_Acc_Addr："
echo "     sudo sysctl -w debug.lsdrm_cf_enable=1 && VK_ICD_FILENAMES=/Library/GPUBundles/nvmtl/lisuan_icd.json ./test_cf_big_evict | head -n 12; sudo sysctl -w debug.lsdrm_cf_enable=0; sysctl -n debug.lsdrm_cf_probe | head -n 30"
