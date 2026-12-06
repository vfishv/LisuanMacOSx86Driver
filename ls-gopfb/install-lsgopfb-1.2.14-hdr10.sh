#!/bin/bash
#
# LsGopFB 1.2.14（DP HDR10 静态元数据输出：VSC BT.2020 10-bpc + DRM InfoFrame SDP + kIOFBHDRMetaDataAttribute）安装脚本
#
# 改动摘要（基于 1.2.13 增量，不动 LsDRM / LsAccel）：
#   1. DDM 桥接（ls_ddm_glue.h / ls_ddm_glue.c）：
#      - 解析并导出 EDID CTA-861 Ext 0x06（ST 2084 / PQ）能力与峰值亮度（50 * 2^(code/32)）；
#      - 新增 ls_ddm_set_mode_hdr()：HDR10 模式下强制 10 bpc（X2R10G10B10）、DISP_COLORIMETRY_RGB_BT2020、
#        VESA Full Range（0..1023，避免 DDM 默认 CEA Limited Range 导致暗部死黑/亮部裁切）、MSA MISC1[6]=1
#        及每帧 DP VSC SDP + DRM InfoFrame SDP（0x87 v1.3, EOTF=2 ST2084, Static Metadata Type 1）；
#        退出 HDR 时下发 EOTF=0 SDR DRM InfoFrame 干净退回 SDR；
#      - 新增 ls_ddm_update_hdr_sdp()：HDR 激活期间收到 kIOFBHDRMetaDataAttribute 时，使用双缓冲 SDP FIFO 槽
#        实时刷新 DRM InfoFrame（Reg_Dpt_Reg10..Reg18 + Reg_Dpt_Reg0d），零灭屏/零重训/零闪烁。
#   2. IOFramebuffer（lsgopfb.cpp）：
#      - publishTimingCaps() 在 EDID 含 ST 2084 且未设 -lshdroff 时于 kIOFBTimingRangeKey 宣告
#        BT.2020 / BT.2100 + kIORangeDynamicRangeHDR10；
#      - getAttributeForConnection() 补齐 kConnectionColorDepthsSupported 10 bpc（0x04）；
#      - rebuildModeList() + getTimingInfoForDisplayMode() 填充 V2 pixelEncoding/bpc/colorimetry/dynamicRange
#        并在 HDR 能力就绪时追加 HDR10 孪生模式（与 1.2.12 VRR 孪生模式保持一致）；
#      - HDR10 激活时自动旁路 CRTC Gamma LUT（避免 SDR Gamma 曲线破坏 PQ 信号），退出时恢复缓存 Gamma；
#      - 处理 kIOFBHDRMetaDataAttribute ('hdrm', IOFBHDRMetaDataV1) 并通知 LsAccel scanout_30bit=1；
#      - 新增 sysctl：debug.lsgopfb_hdr（RW，0=SDR 默认 / 1=强制 Head 0 DP HDR10 SDP），以及只读诊断
#        debug.lsgopfb_hdr_{cap,eotf,edid_nits,active,max_nits,cll,fall,meta_cnt}。
#
# 依据:
#   1. Lisuan Linux 驱动源码（lisuangpu-dkms-262.2.0.56 / driver-analysis/patched-src）：
#      - display/connector/disp_edid.c:3967-4014,4906-4907 (CTA-861 Ext 0x06 HDR Static Metadata 解析)
#      - display/display.c:339-341 (enc->policy.flag.bits.hdr_metadata 由 EOTF ST 2084 位驱动)
#      - display/crtc/disp_crtc.c:398-409 (display_crtc_set_mode 传递 colorimetry / bpc / hdr_mode / hdr_metadata)
#      - display/encoder/disp_dp_encoder.c:89-95,185-213,251-312,393-436,608-625,685-710,774-843,883-891,2090
#        (MSA MISC1[6] msa_ref_vsc、VSC SDP BT.2020 10 bpc、DRM InfoFrame SDP 0x87 v1.3、range_type 默认 CEA)
#      - display/connector/disp_dp_aux.h:1263-1285 (dp_sdp 结构与 SDP FIFO 更新先清后写规则)
#      - display/encoder/disp_hdmi_encoder.c:547-582,620-652 (hdmi_drm_infoframe_construct / pack)
#      - display/display.h:567-611 (DISP_EOTF_SMPTE_ST2084=2、disp_hdr_static_metadata_t)
#   2. macOS 15 契约与参考实现：
#      - IOGraphicsTypes.h:290,303-323,514-517,563-603,935-952,1162-1169
#      - nvidia-macos-driver/kexts/NVRMFB/fb/nvrm-fb.cpp:2372-2386,3630,3714,4538-4545,5330-5359
#      - nvidia-macos-driver/kexts/NVRMFB/fb/nvrm-fb-safety.h:191-221 (EDID 亮度码解码 50 * 2^(code/32))
#
# 风险等级：[低风险] 开机默认保持 SDR（零 HDR 寄存器写入）；仅在切换 HDR 模式或手动置 debug.lsgopfb_hdr=1 时输出 DP HDR10 SDP。
# 回退：运行时 `sudo sysctl -w debug.lsgopfb_hdr=0`；boot-arg `-lshdroff` 完全禁用 HDR10；或恢复自动备份的 AuxKC。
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
echo "请关机 → 拔掉主机 AC 电源 30 秒 → 重新开机（并在 DELL U2725QE OSD → Display → Smart HDR 开启 DisplayHDR/Desktop）。"
echo "开机后核对："
echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  sysctl debug.lsgopfb_hdr debug.lsgopfb_hdr_cap debug.lsgopfb_hdr_eotf debug.lsgopfb_hdr_edid_nits debug.lsgopfb_hdr_active debug.lsgopfb_hdr_meta_cnt"
echo "手动 DP HDR10 SDP 验证（显示器 OSD 应切入 HDR10 / BT.2020 10-bit）："
echo "  sudo sysctl -w debug.lsgopfb_hdr=1"
echo "  sudo sysctl -w debug.lsgopfb_hdr=0   # 干净退回 SDR"
