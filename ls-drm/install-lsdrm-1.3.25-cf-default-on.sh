#!/bin/bash
#
# LsDRM 1.3.25 安装脚本（硬件 DCC/CF 收官版：80 MiB 完整 22/21 安全预留 [0x10000000..0x15000000) + 开机默认 cf_enable=1）：
#
#   本版在 1.3.24（36 项全 0/0 零错 + 10.7 万次实时 4K 桌面零错误）基础上完成 2 项收口（零探索项，保留全部只读探针）：
#     1. 按 7G100 真机实测的 6-MHB 22/21 线性映射律 PA_linear(cf_off, cell) = (cf_off + cell*256) * 22/21，
#        将底部 CF 表预留区从 72 MiB（328 MiB）扩至 80 MiB（[0x10000000 .. 0x15000000) = 256..336 MiB），
#        数学级 100% 封闭全部 262,144 cells（[268.190 .. 335.238 MiB)），`invis_vram` 起点移至 `0x15000000`
#        （大小 `0x2D3B00000` = `11,579 MiB`，顶部继续保留 `373 MiB` `gap_size`）；
#     2. 将 `debug.lsdrm_cf_enable` 开机默认值设为 `1`（保留 `-lscfoff` boot-arg 启动锁关与 `sysctl` 实时 RW 0/1）。
#
# 依据:
#   1. 7G100 真机逐字节标定与映射公式 (`Lisuan-7G100-硬件CL表物理映射分析.md`):
#      - `1.3.24` (`cf_off=0x10000000`, `cl_base=0x00800`, `MMIO 0x18034=0x04000800`) 实测：
#        `cell=0` 位于 `0x010c30940`（理论 `256 MiB * 22/21 = 0x010c30c30`，误差 -752 B / 0.00026%），
#        `cell=262,144` 上界 `320 MiB * 22/21 = 0x014f3cf3c`（`335.238 MiB`），8 MiB 向上对齐 = `0x15000000`（336 MiB）。
#      - `1.3.24` 真机全通过基线：`sweep_cf_profile` 20/20、`test_cf_decode3` 7/7、`stage2_metal_test --ws-preflight`
#        9/9（WS-5 304.5 FPS）全部 `0/0` 零错；live 4K 桌面累计 `107,058` 次实时压缩分配 `fails=0`、`reset_count=0`。
#   2. Linux 官方驱动源码与反汇编 (`~/Downloads/Lisuan/driver-analysis/`):
#      - `lisuan_gem.c:1710` (`direction=0` `DRM_MM_INSERT_LOW`)、`lisuan_vm.c:703-759`、`lisuan_device.c:450-678`
#      - `misc.dis:0x0290` (`0x18034 = 0x04000800`)、`misc.dis:0x1d70` (`0x31801c..0x3b801c |= 0x80000000`)
#   3. 离线全量回归门禁通过:
#      - `ls-drm/verify_hw_primitives`: 40 PASSED, 0 FAILED；
#      - `ls-drm/test_render_core_offline`: CHECK A~P 全部 PASS（0 failures），验证开机默认 `cf_enabled=1`、
#        `mmio18034=0x04000800` 及 `invis` BO 位于 `[0x15000000 .. 0x2E8B00000)`。
#
# 风险等级：[低风险] 预留边界比 1.3.24 更安全；内置 `-lscfoff` / `-lsdrmoff` / 实时 `sysctl` 三重逃生通道。
# 回退：OpenCore boot-arg 加 `-lscfoff`（无需重装即可关闭 CF），或 `-lsdrmoff`，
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

if [ "$DRM_VER" != "1.3.25" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.25，实际 ${DRM_VER}" >&2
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
echo "开机后验收步骤（无需任何手动 sysctl，开机默认即 cf_enable=1）："
echo "  1) 核对版本与 UUID（期望 LsDRM 1.3.25 [${DRM_UUID}]）："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  2) 核对开机默认启用状态、6 路 MHB 04000800 零 trap 及实时压缩计数："
echo "     sysctl debug.lsdrm_cf_enable debug.lsdrm_cf_allocs debug.lsdrm_cf_active debug.lsdrm_cf_fails debug.lsdrm_reset_count && sysctl -n debug.lsdrm_cf_probe | head -n 16"
echo "  3) 直接验收 stage2_metal_test --ws-preflight："
echo "     \"$ROOT/ls-metal-plugin/stage2_metal_test\" --ws-preflight"
