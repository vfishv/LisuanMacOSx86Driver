#!/bin/bash
#
# 联合安装脚本：LsDRM 1.3.31（A1 时钟门控默认开启）+ LsGopFB 1.2.12（VRR 独立孪生模式：保留全部固定 120/60/50 Hz 选项，并完整保留 1.2.11 预留副头热插拔）：
#
#   1. LsDRM 1.3.31：
#      - 将已实机验证的 A1 硬件时钟门控（`0x10768=0x01561021`、`0x1076c=0x00461021`，空载功耗 91 W -> 64 W [-27 W]，
#        均温 46 C -> 41 C，风扇 1954 -> 1398 RPM）默认开启（`debug.lsdrm_cg=1`），保留 `lscg=0` / `-lscgoff` 与在线 `=0` 回退；
#      - 沿用 1.3.30 默认开启的 PCIe MSI Phb Fence 唤醒（`debug.lsdrm_irq_wait=1`，10 ms 兜底）。
#   2. LsGopFB 1.2.12（完整保留 1.2.11 预留空闲副头热插拔 + 1.2.9 熄屏 HPD 唤醒）：
#      - 在 `LsDdmMode` 新增 `is_vrr` 标记，`LS_DDM_MAX_MODES` 扩至 96；
#      - 所有基础 EDID 模式（120/60/50/30/25/24 Hz）保持 `is_vrr=0`、`verticalBlankingExtension=0`，100% 保留固定刷新率选项；
#      - 当面板支持 VRR 时，为每个分辨率最高 VRR 刷新率追加 1 条独立 `IODisplayModeID` 的 VRR 孪生模式（`is_vrr=1`），
#        令系统设置刷新率下拉菜单同时列出「可变 (48–120 赫兹)」+「120 赫兹」+「60 赫兹」+「50 赫兹」+「30/25/24 赫兹」；
#      - 「可变 (48–120 赫兹)」↔ 固定「120 赫兹」同底层时序切换走免 modeset 无闪屏快路径，直接热切 `ls_ddm_set_freesync(1 <-> 0)`。
#
# 依据:
#   1. Lisuan 官方 Linux 驱动：`lisuan_drv.c:84`（`enable_clock_gating = 1`）、`misc.dis:0x0000`、`disp_dp_encoder.c:846-888`；
#   2. macOS 15 `MonitorPanel.framework`（`MPDisplay.modesMatchingResolutionOfMode:`）实机诊断：
#      所有 `verticalBlankingExtension > 0` 的 `IODisplayModeID` 都会被标记为 `isVRR=1` 并从固定刷新率选项移除，
#      故需将固定模式（`vbe=0`）与 VRR 模式（`vbe>0`）拆分为独立 `IODisplayModeID`；
#   3. 离线门禁：`verify_hw_primitives` 48/48 PASS、`test_render_core_offline` CHECK A~T 0 failures、`ls-drm/build.sh` 与 `ls-gopfb/build.sh` `-Wall -Werror` 零告警。
#
# 风险等级：[低风险] A1 时钟门控与 4K 48–120 Hz VRR 硬件通路均已在实机验证零异常，本次仅转正默认与修复模式列表拆分。
# 回退：热切 `sudo sysctl -w debug.lsdrm_cg=0 debug.lsgopfb_vrr=0`、boot-arg `-lscgoff` / `-lsvrroff` / `-lsnoirq`，或恢复备份 AuxKC。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
GOP_SRC="$ROOT/ls-gopfb/build/LsGopFB.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"
GOP_DST="/Library/Extensions/LsGopFB.kext"

if [ ! -e "$DRM_SRC" ]; then
    echo "找不到构建产物：$DRM_SRC（请先运行 bash ls-drm/build.sh）" >&2
    exit 1
fi
if [ ! -e "$GOP_SRC" ]; then
    echo "找不到构建产物：$GOP_SRC（请先运行 bash ls-gopfb/build.sh）" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
GOP_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$GOP_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
GOP_UUID=$(dwarfdump --uuid "$GOP_SRC/Contents/MacOS/LsGopFB" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

if [ "$DRM_VER" != "1.3.31" ] || [ "$GOP_VER" != "1.2.12" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.31 & LsGopFB=1.2.12，实际 DRM=${DRM_VER} GOP=${GOP_VER}" >&2
    exit 1
fi

BAK_DIR="/Library/KernelCollections/LsKexts-bak-${STAMP}"
mkdir -p "$BAK_DIR"
[ -d "$DRM_DST" ] && cp -Rp "$DRM_DST" "$BAK_DIR/LsDRM.kext"
[ -d "$GOP_DST" ] && cp -Rp "$GOP_DST" "$BAK_DIR/LsGopFB.kext"
echo "旧 kext 已备份：$BAK_DIR"

echo "=== [1/3] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) ==="
rm -rf "$DRM_DST"
cp -R "$DRM_SRC" "$DRM_DST"
chown -R root:wheel "$DRM_DST"
chmod -R 755 "$DRM_DST"

echo "=== [2/3] 安装 LsGopFB v${GOP_VER} (UUID=${GOP_UUID}) ==="
rm -rf "$GOP_DST"
cp -R "$GOP_SRC" "$GOP_DST"
chown -R root:wheel "$GOP_DST"
chmod -R 755 "$GOP_DST"

echo "=== [3/3] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsDRM-${DRM_VER}-LsGopFB-${GOP_VER}-${STAMP}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
GOT_GOP=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')
GOT_ACC=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')

if [ "$GOT_DRM" != "$DRM_VER" ] || [ "$GOT_GOP" != "$GOP_VER" ] || [ -z "$GOT_ACC" ]; then
    echo "!!! 校验失败：DRM=${GOT_DRM}(exp ${DRM_VER}) GOP=${GOT_GOP}(exp ${GOP_VER}) ACC=${GOT_ACC}；系统 AuxKC 未改动" >&2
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
echo "✅ 联合安装完成：LsDRM ${DRM_VER} (${DRM_UUID}) + LsGopFB ${GOP_VER} (${GOP_UUID})（LsAccel=${GOT_ACC} 保持不变）"
echo "⚠️  请执行冷启动：关机 → 拔掉 AC 电源等待 30 秒 → 重新开机。"
echo ""
echo "开机后验收："
echo "  1) 核对版本与时钟门控默认开启："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "     sysctl debug.lsdrm_cg debug.lsdrm_cg_regs debug.lsdrm_irq_wait debug.lsdrm_irq_active debug.lsdrm_reset_count debug.lsgopfb_vrr debug.lsgopfb_vrr_cap debug.lsgopfb_vrr_linsert"
echo "  2) 打开「系统设置 → 显示器」检查刷新率列表同时包含「可变 (48–120 赫兹)」「120 赫兹」「60 赫兹」「50 赫兹」，并互切验证无闪屏。"
