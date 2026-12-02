#!/bin/bash
#
# LsDRM 1.3.4 安装脚本：VPU MMU 指示包（procid + L0 页表）+ 内核原生 GF_CS->VCMD 分发 + VPU BAR0 BO 分配
#   1. 移植并逐字节验证 ls_gf_hw_get_vcmd_fill_indicator_and_end_cmds（gf_hw_cmds.o:0x1920..0x1a34，
#      verify_hw_primitives 30/30 PASS），在每次 VCMD 提交前自动填入当前进程的 procid 与 L0 页表基址，
#      让 Hantro VC9000D/VC9000E 直接走现有 3 级 GPU 页表读写码流与 NV12 帧缓冲！
#   2. 内核原生支持 GF_CS (0x06) 的 dec_para / enc_para 分发（lisuan_context.c:119-123），用户态零改写。
#   3. LS_GF_GEM_CREATE 自动识别 VPU BO（preferredDomain bit6=0x40）分配至 CPU 可映射 BAR0 显存。
#
# 依据:
#   1. 反汇编 gf_hw_cmds.o:0x1920..0x1a34 (gf_hw_get_vcmd_fill_indicator_and_end_cmds)，30/30 逐字节校验一致。
#   2. Linux KMD hantro_vcmd.c:2148、vcx_vcmd_driver.c:2000、lisuan_context.c:119-123。
#   3. 本机 LsDRM 1.3.3 实测：VC9000D/E VCMD 执行成功 (dec_jobs=2)，仅缺 MMU L0 页表指示包导致输出全 0。
#
# 风险等级：[低风险] 仅在 VPU VCMD 路径生效，完全不影响显示与 Metal 3 渲染路径。
# 回退：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.3.3.sh 或 -lsdrmoff
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.3.4.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"

if [ ! -d "$DRM_SRC" ]; then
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
echo "✅ LsDRM ${DRM_VER} (UUID=${DRM_UUID}) 已写入 AuxKC！"
echo "请冷启动（关机 → 拔 AC 电源 30 秒 → 开机），开机后直接跑 ls-vpu/test_h264_decode 验证首帧像素 0 误差！"
