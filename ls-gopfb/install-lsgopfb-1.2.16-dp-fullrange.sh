#!/bin/bash
#
# LsGopFB 1.2.16（DP VESA Full Range 0–255 修复发白 + 恒等 Gamma LUT 10-bit 无损旁路）安装脚本
#
# 改动摘要（基于 1.2.15 增量，不动 LsDRM / LsAccel / LsAudio）：
#   1. DDM 桥接（ls_ddm_glue.h / ls_ddm_glue.c）：
#      - 在 ls_ddm_create() 将全部 4 路 DP 编码器默认 range_type 从 DDM 原始 DISP_RANGE_TYPE_CEA 覆写为
#        DISP_RANGE_TYPE_VESA（RGB Full Range 0..255 / 0..1023，DP MSA MISC0[3] = 0），与 disp_pipe.c 实际送出的
#        RGB_FULL 像素保持一致，消除 DELL U2725QE 等严格遵循 MSA MISC0 的显示器画面发白/黑位偏灰；
#      - ls_ddm_set_mode_hdr() 在 SDR 与 HDR 模式下均保持 VESA Full Range（不再在 SDR 切回 CEA）；
#      - 新增 ls_ddm_set_dp_range() 直接热改写 Reg_Dpt_Reg21.Misc0[3]（零灭屏、零链路重训）。
#   2. IOFramebuffer（lsgopfb.cpp）：
#      - 新增 RW sysctl debug.lsgopfb_dp_range（0 = VESA Full Range 0-255 默认，1 = CEA Limited 16-235 对比/回退）；
#      - 在 applyGammaTable() 识别 macOS 默认纯线性恒等 LUT（误差 <= 1/1023）并自动旁路 8-bit 索引 CRTC Gamma FIFO
#        （Gam_En=0，避免 disp_pipe.c:734 Gam_Interp=DISABLE 截断 10-bit 渐变；夜览/非线性校色 LUT 仍照常启用硬件 Gamma）。
#
# 依据:
#   1. Lisuan Linux 驱动源码（lisuangpu-dkms-262.2.0.56 / driver-analysis/patched-src）：
#      - display/encoder/disp_dp_encoder.c:95,310,2090 (dp_policy->range_type 默认 DISP_RANGE_TYPE_CEA -> MSA MISC0[3]=1)
#      - display/crtc/disp_pipe.c:751-795 (pipe OCSC 输入/输出固定 RGB_FULL、pcsc->range=0 Full Range)
#      - display/crtc/disp_pipe.c:729-738 (Gam_En=1 时 Gam_Interp=DISABLE 256 项 8-bit 索引)
#      - display/register/DP_register.h:1143-1148 (Reg_Dpt_Reg21.Misc0 8-bit 实时 MSA 字段)
#   2. DisplayPort 1.4/2.1 Spec Table 2-96：RGB444 下 MISC0[3]=0 为 VESA Full Range，MISC0[3]=1 为 CEA Limited Range。
#   3. 实机 AMD Radeon RX 6600 同屏 A/B 对比：AMD 输出 30-Bit RGB VESA Full Range + 线性恒等 LUT（CGGetDisplayTransferByTable）。
#
# 风险等级：[极低风险] 仅修改 DP MSA MISC0 1 bit 动态范围标志与恒等 LUT 旁路，不触碰 PLL / LT / PLNS / 音频 / 3D。
# 回退：运行时 `sudo sysctl -w debug.lsgopfb_dp_range=1` 立即切回旧 CEA 标志；或恢复自动备份的 AuxKC。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GOP_SRC="$ROOT/ls-gopfb/build/LsGopFB.kext"
GOP_DST="/Library/Extensions/LsGopFB.kext"

if [ ! -e "$GOP_SRC" ]; then
    echo "找不到构建产物：$GOP_SRC（请先运行 bash ls-gopfb/build.sh）" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

GOP_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$GOP_SRC/Contents/Info.plist")
GOP_UUID=$(otool -l "$GOP_SRC/Contents/MacOS/LsGopFB" | awk '/uuid/{print $2; exit}')
STAMP=$(date +%Y%m%d-%H%M%S)

echo "=== [1/2] 安装 LsGopFB v${GOP_VER} (UUID=${GOP_UUID}) ==="
rm -rf "$GOP_DST"
cp -R "$GOP_SRC" "$GOP_DST"
chown -R root:wheel "$GOP_DST"
chmod -R 755 "$GOP_DST"

echo "=== [2/2] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsGopFB-${GOP_VER}-${STAMP}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_GOP=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')
GOT_ACC=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
GOT_AUD=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAudio" {print $2}')

if [ "$GOT_GOP" != "$GOP_VER" ] || [ -z "$GOT_ACC" ] || [ -z "$GOT_DRM" ]; then
    echo "!!! 校验失败：GOP=${GOT_GOP}(exp ${GOP_VER}) ACC=${GOT_ACC} DRM=${GOT_DRM} AUD=${GOT_AUD}；系统 AuxKC 未改动" >&2
    exit 2
fi
if [ -d "/Library/Extensions/LsAudio.kext" ] && [ -z "$GOT_AUD" ]; then
    echo "!!! 校验失败：检测到 LsAudio.kext 但未进入新 AuxKC；系统 AuxKC 未改动" >&2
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
echo "✅ AuxKC 已更新（LsGopFB ${GOP_VER} UUID=${GOP_UUID}，LsAudio=${GOT_AUD:-none}）。"
echo "切回 7G100 冷启动（关机 → 拔 AC 30 秒 → 开机）后核对："
echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'"
echo "  sysctl debug.lsgopfb_dp_range debug.lsgopfb_gamma"
echo "现场 0.1 秒肉眼 A/B 对比（零灭屏）："
echo "  sudo sysctl -w debug.lsgopfb_dp_range=1   # 切回旧 CEA 16-235（发白对比）"
echo "  sudo sysctl -w debug.lsgopfb_dp_range=0   # 切回 VESA 0-255 Full Range（深黑通透）"
