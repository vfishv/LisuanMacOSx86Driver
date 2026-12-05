#!/bin/bash
#
# LsDRM 1.3.22 安装脚本（纯只读 CF/DCC 硬件探针版：零硬件行为改动，开机默认 cf_enable=0）：
#
#   本版在已验通的 LsDRM 1.3.21 基础上不改动任何硬件初始化、MHB/DMC 写序列、页表编码或 CF 分配逻辑，
#   仅新增只读诊断接口用于一次性定位 1.3.21 CF 逐出重载读回静态 pa_rm%4==3 CL 表的根因：
#     1. 在 32 MiB PT Arena（[128..160 MiB) BAR0 可见显存）预留 1 页 4 KiB 私有回传缓冲 `probe_vram_off`；
#     2. 新增 `ls_render_cf_probe_read`：先以哨兵 `0xA5A5A5A5` 填充私有页，再通过已验通的 Ring1 GCE
#        1:1 Bypass raw-blit（可选前置 `0xb7851004` GL2 flush）只读回读目标 512 B 显存；
#     3. 新增 4 槽被动内存环形记录 `cf_trace[4]`，记录最近 4 个压缩 BO 的 `pid/pa/sz/cell/dpa/va` 与 `L0/L1/L2[0]` PTE；
#     4. 新增 3 个诊断 sysctl：
#        - `debug.lsdrm_cf_probe`（RO string）：一次性打印全部 6 组 DMC `0x31801c..0x3b801c`、
#          已验证 MHB/MMU/CL/RB 寄存器、`cf_trace[4]` 与目标 512 B 原始十六进制显存内容；
#        - `debug.lsdrm_cf_probe_addr`（RW quad，默认 `-1` 自动取 `cf_vram_off=0x2E4800000`，可设为 `0` 等任意 256B 对齐偏移）；
#        - `debug.lsdrm_cf_probe_gl2`（RW int，默认 `0`=直接 GCE 读 DRAM，`1`=前置 `0xb7851004` GL2 flush 再读）。
#
# 依据:
#   1. Linux 官方驱动源码 (`~/Downloads/Lisuan/driver-analysis/patched-src/`):
#      - `gf_hw_misc.h:25,136-144` (`DMC0_BS0_MASK_REG_BASE_OFFSET 0x31801C` 与 `Reg_Bs_Mask_Reg_Base.cl_map`)
#      - `gf_trans.c:16-72,93-160` (`gf_calc_cl_dpa` 与 Ring1 GCE 1:1 bypass raw-blit)
#      - `lisuan_device.c:450-459,602-638` (`gap_size=373 MiB`, `cf_vram_off=0x2E4800000`)
#   2. 官方二进制反汇编 (`~/Downloads/Lisuan/driver-analysis/proprietary/{misc,cmds}.dis`):
#      - `misc.dis:0x0290` (`0x18034`/`0x1803c`/`0x101a8`/`0x101ac`)
#      - `misc.dis:0x1d70` (`0x31801c..0x3b801c` 6 组 DMC `cl_map`)
#      - `cmds.dis:0x06f0..0x07c8`, `0x1289..0x14da`, `0x09f9..0x0bf2` (Ring1 GCE 256B 对齐 raw-blit 与 `0xb7851004` GL2 flush)
#   3. 离线逐字节校验与全量回归门禁通过:
#      - `ls-drm/verify_hw_primitives`: 40 PASSED, 0 FAILED；
#      - `ls-drm/test_render_core_offline`: CHECK A~P 全部 PASS（0 failures），含 `CHECK P`（探针越界/对齐守卫、
#        Ring1 GCE `gl2=0/1` 哨兵与提交、`cf_trace` PTE 捕获）。
#
# 风险等级：[极低风险] 零硬件行为变更，开机默认 `debug.lsdrm_cf_enable=0`，不读取 `debug.lsdrm_cf_probe` 时与 1.3.21 等价。
# 回退：恢复 `/Library/KernelCollections/LsKexts-bak-*` 与 `AuxiliaryKernelExtensions.kc.bak-*` 并冷启动（拔 AC 30 秒）。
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

if [ "$DRM_VER" != "1.3.22" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.22，实际 ${DRM_VER}" >&2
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
echo "  1) 核对版本与 UUID（期望 LsDRM 1.3.22 [${DRM_UUID}]）："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  2) 基线实读（cf_enable=0，查看全部 6 组 DMC + MHB + 0x2E4800000 初始 512 B）："
echo "     sysctl debug.lsdrm_cf_probe"
echo "  3) 运行 test_cf_decode3 后立即对比 0x2E4800000（gl2=0 与 gl2=1）与 0x0 GOP FB："
echo "     sudo sysctl -w debug.lsdrm_cf_enable=1 && VK_ICD_FILENAMES=/Library/GPUBundles/nvmtl/lisuan_icd.json ./test_cf_decode3; sudo sysctl -w debug.lsdrm_cf_enable=0"
echo "     sysctl debug.lsdrm_cf_probe"
echo "     sudo sysctl -w debug.lsdrm_cf_probe_gl2=1 && sysctl debug.lsdrm_cf_probe && sudo sysctl -w debug.lsdrm_cf_probe_gl2=0"
