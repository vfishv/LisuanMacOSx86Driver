#!/bin/bash
#
# LsDRM 1.3.2 安装脚本：Hantro VC9000D (解码) + VC9000E (编码) VCMD 内核引擎（VPU Phase 1 Stage 1B）
#   - 新增 ls_vpu_vcmd.{h,c}：
#     * 从 BAR0 可见显存分配 5 MiB 解码 VCMD 池 + 4.25 MiB 编码 VCMD 池（复用现有 mmu_bypass_start）；
#     * 启动时在 vdec1 (BAR2+0x58000)、venc0 (BAR2+0x60000)、cutree (BAR2+0x62000) 使能 AXIFE 并执行
#       初始化 RREG 命令包，将真实硬件能力寄存器写入 status_pool[0] / reg_pool[0]；
#     * 实现全部 7 个解码 VCMD ioctl (0x25..0x2b) + 9 个编码 VCMD ioctl (0x40..0x48)，
#       并在 GET_CMDBUF_PARAMETER 内通过 createMappingInTask 直接映射至用户态（替代 Linux vm_mmap，退出零泄漏）；
#     * 暴露只读 sysctl：debug.lsdrm_vpu_{dec_asic,enc_asic,dec_jobs,enc_jobs}。
#
# 依据:
#   1. Linux KMD video_codec/VC9000D/{subsys_cfg.h:57-66, hantro_axife.c:67-70, hantro_vcmd.c:2185-2295,2706-2752,4118-4390}
#   2. Linux KMD video_codec/VC9000E/{vcx_vcmd_cfg.h:91-118, vcx_vcmd_driver.c:2412-2462,2885-2934}
#   3. 本机 LsDRM 1.3.1 实测：vdec1=0x43421506, venc0=0x43421506, cutree=0x43421506；
#      Stage 1A 实测：gf_drv_video.so 在 macOS 上通过 elfhost 零未定义符号返回 VA_STATUS_SUCCESS。
#
# 风险等级：[低风险] VPU 初始化超时有 200ms 保护，失败自动降级不影响显示与 Metal 渲染。
# 回退：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.3.1.sh 或 -lsdrmoff
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.3.2.sh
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
echo "请冷启动（关机 → 拔 AC 电源 30 秒 → 开机），开机后验收："
echo "  1. 查 VC9000D/E 真实 ASIC HWID：sysctl debug.lsdrm_vpu_dec_asic debug.lsdrm_vpu_enc_asic"
echo "  2. 真机跑 gf_drv_video.so 亮出全部 H.264/HEVC/AV1/VP9 Profile！"
