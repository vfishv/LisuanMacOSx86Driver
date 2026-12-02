#!/bin/bash
#
# LsDRM 1.1.2（Stage 2.5 多提交稳定性修正版）安装脚本：安装 /Library/Extensions/LsDRM.kext 并通过 kmutil create -n aux 重建 AuxKC
#
# 依据:
#   1. 1.1.1 真卡实测（2026-11-30）：原生 Metal Compute 与 3D Graphics (--gfx-only) 均逐像素 PASS，
#      但同进程或跨进程连续到第 3~4 笔 LS_GF_CS 时 Ring0 停滞（submit #7 卡在 +0x48 B）
#   2. 源码/反汇编依据（lisuangpu-dkms-262.2.0.56）：
#      - lisuan_ring.h:76-89 / gf_job.c:343（barrier_rw_local 必须按 0x100 步长遍历全部 mhb_num=6 通道写读回刷新）
#      - gf_ringbuffer.c:318-333（init_gpu_state 初始 Ring0 包为 48 dwords = 192 B，0 填充 64 B 对齐）
#      - gf_irq.c:411 / misc.dis:0x18f0（gf_clear_fence_irq 写 mmio+0x22c044 = 0x10 清理 fence 中断锁存）
#   3. 离线验证依据：test_render_core_offline Vulkan 1.3 全量 1,034 BO / 72,352 PTE + 6/6 DMA PT walk PASS，
#      Ring0 doorbell == 1856 B (192 + 448 + 384 + 448 + 384)，GOP [0..32 MiB) 0 字节改动
#
# 风险等级：[低风险/可控] 启动期 0 MMIO 写；零显示/CRTC/PLL 写；底部 32 MiB GOP 永久锁定。
# 回退开关：-lsdrmoff（禁用） / lsdrm_ro=1（退回只读探针） / lsdrm_nomhb=1（关闭 MHB/PCIe 初始化）
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.1.2.sh
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
SRC="$DIR/build/LsDRM.kext"
DST="/Library/Extensions/LsDRM.kext"

if [ ! -d "$SRC" ]; then
    echo "找不到 $SRC —— 请先运行 bash $DIR/build.sh" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$SRC/Contents/Info.plist")
UUID=$(dwarfdump --uuid "$SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
echo "Installing LsDRM.kext v${VER} (UUID=${UUID}) -> $DST"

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
echo "预期版本：com.lisuan.driver.LsDRM (${VER}) + com.lisuan.LsAccel (${GOT_ACCEL:-none})"
echo "预期 UUID：${UUID}"
echo "下一步：请冷启动（关机 -> 拔 AC 30 秒 -> 开机），开机后直接告诉我「重启了」，我来跑连续 5 次完整 stage2_metal_test 验收！"
