#!/bin/bash
#
# LsDRM 1.1.4（Stage 3D：隔离 64 MiB CF 压缩表至 12 GiB 显存顶端 + 解锁 11.68 GiB dom_invisual_vram）安装脚本
#
# 依据:
#   1. 2026-12-01 06:56 屏摄与实测日志：
#      - 锁屏地球云层与 06:56 时钟出现青/粉/黑横条纹：因 ls_render_core.c:539 传 cl_base=0, cl_size=3 写入 MMIO +0x18034，
#        使 7G100 硬件压缩表 (CF/CL) 落在显存 [0..32 MiB) 与 0xb0000000 实时 GOP 扫描输出迎头相撞。
#      - 登录后整屏爆彩噪点且 WindowServer 崩溃重启：06:56:51.969 日志实证
#        `vk: colour image: VRAM full and no system-memory type takes it (bits 0x5) -> -2`（仅开放 BAR0 220 MiB）。
#   2. Linux KMD 源码依据：
#      - lisuan_device.c:673-674: cl_base = (cf->mmgr.start_addr - mmu_bypass_start) >> 17, cl_size = ilog2(cf_total_size / 4 MiB)
#      - lisuan_vm.c:714,742-745: mhb_num=6 -> cf_total_size = 64 MiB (cl_size=4), 8 MiB align -> 0x2FC000000 (cl_base=0x17E00)
#      - lisuan_vm_cpu.c:202-210: dom_invisual_vram (dom=2) 仅 GPU 访问，L2 PTE 采用 (pfn << 2) & 0x7FFFFFC（支持 128 GiB）
#
# 风险等级：[低风险/可控] 零显示/CRTC/PLL 写；底部 32 MiB GOP 永久锁定；仅更新 CF 基址与高区不可见显存分配。
# 回退开关：-lsdrmoff（禁用） / lsdrm_ro=1（退回只读探针） / lsdrm_nomhb=1（关闭 MHB/PCIe 初始化）
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.1.4.sh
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
GOT_GOP=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')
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
echo "预期版本：LsDRM (${VER}) + LsAccel (${GOT_ACCEL:-none}) + LsGopFB (${GOT_GOP:-none})"
echo "预期 UUID：${UUID}"
echo "下一步：关机拔 AC 30 秒，显示器插 Lisuan 7G100 冷启动验收！"
