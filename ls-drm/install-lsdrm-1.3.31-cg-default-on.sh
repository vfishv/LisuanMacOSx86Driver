#!/bin/bash
#
# LsDRM 1.3.31 安装脚本（A1 硬件时钟门控 debug.lsdrm_cg 转正默认开启）：
#
#   本版在已实机验证的 LsDRM 1.3.30（MSI 默认开启 + 10 ms 兜底 + 硬件时钟门控 A1）基础上，
#   将 `debug.lsdrm_cg` 默认值由 `0` 改为 `1`（对齐 Linux 原厂默认 `enable_clock_gating = 1`），
#   保留 `sudo sysctl -w debug.lsdrm_cg=0`、boot-arg `lscg=0` 与 `-lscgoff` 完整回退通道。
#
# 依据:
#   1. Lisuan 官方 Linux 驱动：`lisuan_drv.c:84`（`enable_clock_gating = 1`）、`misc.dis:0x0000`
#   2. LsDRM 1.3.30 实机对比验证（UUID BF987F31-4176-3154-B85F-7A6D8DEFA95B）：
#      - 空闲整卡功耗 91 W -> 64 W（-27 W）、核心功耗 65 W -> 38 W、均温 46 C -> 41 C、风扇 1954 -> 1398 RPM；
#      - `0x10768=0x01561021` / `0x1076c=0x00461021` 读回精确一致；
#      - `--ws-preflight` 9/9 PASS（WS-5 273.1 FPS），`debug.lsdrm_reset_count = 0`。
#   3. 离线门禁：`verify_hw_primitives` 48/48 PASS、`test_render_core_offline` CHECK A~T 0 failures、`build.sh` `-Wall -Werror` 零告警。
#
# 风险等级：[极低风险] 已实机验证，仅切换默认值 `0 -> 1`。
# 回退：`sudo sysctl -w debug.lsdrm_cg=0`、boot-arg `lscg=0` / `-lscgoff`，或恢复自动备份的 AuxKC。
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

if [ "$DRM_VER" != "1.3.31" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.31，实际 ${DRM_VER}" >&2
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
echo "✅ LsDRM ${DRM_VER} (${DRM_UUID}) 已安装完成！（LsGopFB=${GOT_GOP}, LsAccel=${GOT_ACC} 保持不变）"
echo "⚠️  请执行冷启动：关机 → 拔掉 AC 电源等待 30 秒 → 重新开机。"
echo ""
echo "开机后核对："
echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  sysctl debug.lsdrm_cg debug.lsdrm_cg_regs debug.lsdrm_irq_wait debug.lsdrm_irq_active debug.lsdrm_reset_count"
