#!/bin/bash
#
# LsDRM 1.1.1（Stage 1B 修正版）安装脚本：安装 /Library/Extensions/LsDRM.kext 并通过 kmutil create -n aux 重建 AuxKC
#
# 依据:
#   1. 1.1.0 真卡实测（2026-11-30）：Stage 1A PASS；Vulkan 1.3 需 1,033 BO (256 MiB dom=0x3)，
#      页表碎片阻塞 24 MiB 分配，退出未回收 BO，次卡 pre-init MMIO 显示 fb_vf=0xffff / hw_head=0xfa28
#   2. 源码依据（lisuangpu-dkms-262.2.0.56）：
#      - lisuan_vm_cpu.c:201-211（sysmem=1, snoop=1, pa=(phys>>12) 无 <<2 的 L2 PTE 编码）
#      - lisuan_device.c:635-643（默认执行 gf_hw_mhb_init + gf_pci_mem_config_init）
#   3. 离线验证依据：test_render_core_offline Vulkan 1.3 全量 1,034 BO（72,352 PTE，仅占 24.63 MiB BAR0）
#      + Compute/Graphics 6 个 DMA 全部 SYSMEM L2 PTE 回溯 PASS，GOP [0..32 MiB) 0 字节改动
#
# 风险等级：[低风险/可控] 启动期 0 MMIO 写；零显示/CRTC/PLL 写；底部 32 MiB GOP 永久锁定。
# 回退开关：-lsdrmoff（禁用） / lsdrm_ro=1（退回只读探针） / lsdrm_nomhb=1（关闭 MHB/PCIe 初始化）
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.1.1.sh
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
echo "预期版本：com.lisuan.driver.LsDRM (${VER})"
echo "预期 UUID：${UUID}"
echo "下一步：请冷启动（关机 -> 拔 AC 30 秒 -> 开机），开机后直接告诉我「重启了」，我来自动跑验收！"
