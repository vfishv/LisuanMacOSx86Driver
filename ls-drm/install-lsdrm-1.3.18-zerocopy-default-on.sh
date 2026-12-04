#!/bin/bash
#
# LsDRM 1.3.18 安装脚本：
# 将开机默认 debug.lsdrm_zerocopy 切换为 1（保留 1.3.17 双缓冲乒乓/VRAM恢复/seed校验一致性机制），
# 并新增 boot-arg `-lszerocopyoff` 急停开关（0 新增硬件 MMIO 写入，已装 LsAccel 1.1.11 / NVMTLDriver 13C1764F 无需改动）
#
#   - LsDRM 1.3.18 (ls-drm/lsdrm.cpp, ls-drm/Info.plist):
#     1. `gZeroCopyEnabled` 开机默认由 `0` 改为 `1`，开机即启用片上 GDDR6 VRAM → BAR0 零拷贝扫描输出；
#     2. 新增 OpenCore boot-arg `-lszerocopyoff`（开机强制锁定 `gZeroCopyEnabled = 0`），同时完整保留
#        运行时热开关 `sudo sysctl -w debug.lsdrm_zerocopy=0/1`。
#
# 依据:
#   1. `LsDRM 1.3.17` (`058F7194`) + `LsAccel 1.1.11` (`E9EFF2AE`) + `NVMTLDriver` (`13C1764F`) 实机热开验收 (2026-12-04 22:36):
#      - 热开 `debug.lsdrm_zerocopy=1` 后 1.5 s 采样：`zc_blits=2444 (+39.1/s)` 与 `lsaccel_hwblits (+38.5/s)` 100% 命中，
#        `zc_seed_drops=0`、`zc_unpublishes=0`、`syncobj_timeouts=0`、`reset_count=0`；
#      - 实机视觉确认窗口拖动原位置残影/错位碎片已消除（仅余偶发轻微闪烁待后续跟踪）。
#   2. 离线全量回归测试通过:
#      - `ls-drm/verify_hw_primitives`: 30 PASSED, 0 FAILED；
#      - `ls-drm/test_render_core_offline`: CHECK A~L 全部 PASS（0 failures）。
#
# 风险等级：[低风险] 仅变更单一默认值；支持运行时 `sudo sysctl -w debug.lsdrm_zerocopy=0` 与
#           boot-arg `-lszerocopyoff` 双重急停回退。
# 回退：热开关 `sudo sysctl -w debug.lsdrm_zerocopy=0`、boot-arg `-lszerocopyoff`，或恢复自动备份的 AuxKC 并冷启动。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"

if [ ! -e "$DRM_SRC" ]; then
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

if [ "$DRM_VER" != "1.3.18" ]; then
    echo "!!! 版本不匹配：期望 1.3.18，实际 ${DRM_VER}" >&2
    exit 1
fi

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
echo "✅ LsDRM ${DRM_VER} (UUID=${DRM_UUID}) 已安装完成！（开机默认 debug.lsdrm_zerocopy=1，支持 -lszerocopyoff）"
echo "⚠️  请执行冷启动：关机 → 拔掉 AC 电源等待 30 秒 → 重新开机。"
echo ""
echo "开机后核对："
echo "  1) 核对版本与 UUID（应见 LsDRM 1.3.18 + LsAccel 1.1.11 + LsGopFB 1.2.6）："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  2) 核对开机即生效的零拷贝与一致性计数（期望 zerocopy=1, zc_blits > 0, reset_count=0）："
echo "     sysctl debug.lsdrm_zerocopy debug.lsdrm_zc_blits debug.lsdrm_zc_seed_drops debug.lsdrm_zc_unpublishes debug.lsdrm_syncobj_timeouts debug.lsdrm_reset_count"
echo "  3) 运行时如遇任何异常可秒级关闭："
echo "     sudo sysctl -w debug.lsdrm_zerocopy=0"
