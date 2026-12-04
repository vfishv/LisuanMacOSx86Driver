#!/bin/bash
#
# LsGopFB 1.2.4 安装脚本：
# 1. 解锁 4K@120Hz (DELL U2725QE HBR3+DSC) 与混刷双屏 (4K@120Hz + 2K@60Hz)
# 2. 修复切分辨率闪烁 / 竞态（modeset 期间暂停并发 Flip & VBL + 双缓冲清零）
# 3. 升级 IOTimerEventSource 硬件锁相 VBL + 精确像素时钟刷新率 + 亚毫秒 waitFlipReady
#
# 依据:
#   1. Lisuan Linux 驱动源码 (lisuangpu-dkms-262.2.0.56):
#      - display/encoder/disp_encoder.c:34 (caps->max_encoder_clock = 600 MHz, 1c4p supports up to 2400 MHz pixel clock)
#      - display/encoder/disp_encoder.c:126-128 & display/encoder/disp_dp_encoder.c:1696-1770 (dp_encoder_dpms_prepare 自动配置 HBR3 + DSC + FEC)
#      - display/crtc/disp_pll.c:198-228 (1T4P / DSC slice 自动分频，支持高像素时钟)
#      - kms/gf_kms.c:2233 (connector_mode_valid 无 600 MHz 软上限)
#   2. 本项目实机诊断 (2026-12-04):
#      - DELL U2725QE 在 1.2.3 下仅返回 31 个模式（触及 LS_DDM_MAX_MODES=32 截断且 4K@120Hz 被 600000 kHz 软过滤丢弃）
#      - setDisplayMode 调用 ls_ddm_set_mode 期间未暂停 fFlipReady / fVblPaused 且仅清零单缓冲槽，导致与 LsAccel 并发写 PLNS 竞态闪烁
#
# 风险等级：[低风险] 仅放开模式上限至硬件 1c4p 能力并加 modeset 期间 Flip/VBL 静音保护；开机仍保持 UEFI GOP 模式 1 安全启动。
# 回退：boot-arg `-lsmodesetoff` 或恢复自动备份的 AuxKC。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GOP_SRC="$ROOT/ls-gopfb/build/LsGopFB.kext"
GOP_DST="/Library/Extensions/LsGopFB.kext"

if [ ! -e "$GOP_SRC" ]; then
    echo "找不到构建产物：$GOP_SRC（请先运行 cd ls-gopfb && ./build.sh）" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

GOP_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$GOP_SRC/Contents/Info.plist")
GOP_UUID=$(dwarfdump --uuid "$GOP_SRC/Contents/MacOS/LsGopFB" 2>/dev/null | awk '{print $2}')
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

if [ "$GOT_GOP" != "$GOP_VER" ] || [ -z "$GOT_ACC" ] || [ -z "$GOT_DRM" ]; then
    echo "!!! 校验失败：GOP=${GOT_GOP}(exp ${GOP_VER}) ACC=${GOT_ACC} DRM=${GOT_DRM}；系统 AuxKC 未改动" >&2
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
echo "✅ AuxKC 已更新（LsGopFB ${GOP_VER} UUID=${GOP_UUID}）。"
echo "请关机 → 拔掉主机 AC 电源 30 秒 → 重新开机。"
echo "开机后核对："
echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  system_profiler SPDisplaysDataType"
echo "  sysctl debug.lsgopfb_vsync_flip debug.lsgopfb_flip_waits debug.lsgopfb_flip_wait_timeouts debug.lsgopfb_vbl_locks debug.lsgopfb_vbl_err_us"
