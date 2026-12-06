#!/bin/bash
#
# Lisuan 7G100 原生 DP / HDMI 硬件音频联合安装脚本（LsAudio 1.0.0 + LsGopFB 1.2.15）
#
# 改动摘要（不动 LsDRM / LsAccel，不动板载 AppleHDAController / AppleALC）：
#   1. 新增独立原生音频驱动 LsAudio.kext 1.0.0（ls-audio/）：
#      - 基于 Apple 公开 IOAudioFamily.kext（IOAudioDevice + IOAudioEngine），零 Lilu、零 AppleALC、零 AppleHDA 二进制补丁；
#      - 严格匹配 Lisuan 7G100 PCI Function 1（4c54:5010，标准 Intel HDA 控制器 AZX_DRIVER_GENERIC，Codec 0x4c545020）；
#      - 动态枚举 AFG、数字 Converter、DP/HDMI Pin、Connection List 与 ELD（支持 CORB/RIRB 及 ICW/IRR/ICS 回退）；
#      - 为每个数字输出 Pin 发布独立 CoreAudio 引擎（优先取显示器 ELD 名称），支持 44.1/48/96/192 kHz × 16-bit & 24-bit-in-32 MSB 立体声 LPCM；
#      - 内建纯整数 IEEE-754 float32 -> S16LE / S24_in_32_MSB 裁剪器与三次方 Q16 音量/静音控制（-mno-sse -mno-sse2，零 FP 指令，离线误差 0 LSB）；
#      - 写入 7G100 8 槽 2ch ASP 映射（0x01010101）及 CEA-861 DP/HDMI Audio InfoFrame DIP（0x730/0x731/0x732）；
#      - 使用 MSI（回退 INTx）IOFilterInterruptEventSource 捕获硬件 BDL 环回中断时间戳，并配自解除备份轮询看门狗；
#      - 提供只读诊断 sysctl：debug.lsaudio_{gcap,statests,codec_id,pins,eld_mask,active,msi,lpib,irq_cnt,timer_cnt,starts}。
#   2. 增量升级 LsGopFB.kext 1.2.15（ls-gopfb/，基于 1.2.14）：
#      - 新增 ls_ddm_set_audio()：调用官方 DDM disp_codec_hw_init() + display_codec_dpms() 写入 ELD FIFO（7+port）、PinSense、
#        Enable_Dip_Pin、Hdaudio_En_Pin、Ratio_Auto_En、Link_Pos_Readmod=1、Enable_Converter_Channel=1；
#      - 同步写入 DP 编码器音频寄存器（Reg_Dpt_Reg0/0b/0c/0d）以覆盖 UEFI 直出端口，并预装 7G100 2ch 8-slot ASP 映射（HAU_REG65+port*10 = 0x01010101）；
#      - 在 start / spawnHeadForPort / setDisplayMode / setHdrEnabled / onHotplugIn / onHotplugOut / applyPowerState 同步更新端口音频状态；
#      - 支持 boot-arg -lsaudiooff 一键禁用双侧音频；新增只读 sysctl debug.lsgopfb_audio_mask；
#      - 顺带增强 debug.lsgopfb_hdr* sysctl 多屏聚合（支持 Head 1 如 DELL U2725QE 的 HDR 能力/状态观测与切换）。
#
# 依据:
#   1. Lisuan Linux 驱动源码（lisuangpu-dkms-262.2.0.56 / driver-analysis/patched-src）：
#      - kms/gf_kms_dm.c:87,218-245 (hau_asp_8ch=1 与 display_codec_dpms 调用流程)
#      - display/hdaudio/disp_codec.c:89-292,457-508,714-723 (update_eld_fifo / update_eld_status / disp_codec_hw_init / disp_codec_force_8ch_data 0x01010101)
#      - display/hdaudio/disp_codec.h:114-142 (Intel HDA Stream Format 位域定义)
#      - display/register/HAU_register.h:230-320 (HAU_REG0/2/3/65/67/106/109 寄存器定义)
#      - display/encoder/disp_dp_encoder.c:712-731,1016-1058,1771-1784 (dp_encoder_audio_enable 与 Sdp_Version=0x12)
#      - display/connector/disp_edid.c:4165-4259 (disp_edid_to_eld 生成标准 CEA-861D ELD v2)
#   2. 上游 Intel HDA 规范 & Linux ALSA：
#      - Intel High Definition Audio Specification Rev 1.0a (§3.3, §3.6, §3.7.1 24-bit MSB-aligned, §4.3, §7.3.3)
#      - Linux ALSA sound/pci/hda/hda_intel.c (4c54:5010 -> AZX_DRIVER_GENERIC) & patch_hdmi.c (0x4c545020, DP/HDMI Audio InfoFrame DIP)
#   3. macOS 15 SDK 公开契约 & 离线验证：
#      - Kernel.framework/Headers/IOKit/audio/{IOAudioDevice,IOAudioEngine,IOAudioStream,IOAudioLevelControl,IOAudioToggleControl,IOAudioTypes}.h
#      - nvidia-macos-driver/kexts/NMHDA/{nmhda_gain.h,nmhda_volume.cpp} (三次方 Q16 感知音量曲线与原生控件挂载)
#      - 离线单测 ls-audio/test_lsaudio_offline.c：21,007 样本 × 2 格式 0 LSB 误差、SD_FMT / DIP / ELD 全部通过；
#        实机 BootKC + SysKC 符号校验 MISSING=0，LsAudio 二进制 fp_insns=0，sysctl 注册/反注册严格对称。
#
# 风险等级：[中低风险] 仅接管 PCI 4c54:5010 与 GPU HAU 音频单元，不触碰板载 Realtek/AppleALC，也不改动 LsDRM/LsAccel 渲染路径。
# 回退：boot-arg 加 `-lsaudiooff` 可同时完全禁用 LsAudio 接管与 LsGopFB HAU 写入；或移除 /Library/Extensions/LsAudio.kext 并恢复自动备份的 AuxKC。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
AUD_SRC="$ROOT/ls-audio/build/LsAudio.kext"
GOP_SRC="$ROOT/ls-gopfb/build/LsGopFB.kext"
AUD_DST="/Library/Extensions/LsAudio.kext"
GOP_DST="/Library/Extensions/LsGopFB.kext"

if [ ! -e "$AUD_SRC" ]; then
    echo "找不到构建产物：$AUD_SRC（请先运行 bash ls-audio/build.sh）" >&2
    exit 1
fi
if [ ! -e "$GOP_SRC" ]; then
    echo "找不到构建产物：$GOP_SRC（请先运行 bash ls-gopfb/build.sh）" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

AUD_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$AUD_SRC/Contents/Info.plist")
AUD_UUID=$(otool -l "$AUD_SRC/Contents/MacOS/LsAudio" | awk '/uuid/{print $2; exit}')
GOP_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$GOP_SRC/Contents/Info.plist")
GOP_UUID=$(otool -l "$GOP_SRC/Contents/MacOS/LsGopFB" | awk '/uuid/{print $2; exit}')
STAMP=$(date +%Y%m%d-%H%M%S)

echo "=== [1/3] 安装 LsAudio v${AUD_VER} (UUID=${AUD_UUID}) ==="
rm -rf "$AUD_DST"
cp -R "$AUD_SRC" "$AUD_DST"
chown -R root:wheel "$AUD_DST"
chmod -R 755 "$AUD_DST"

echo "=== [2/3] 安装 LsGopFB v${GOP_VER} (UUID=${GOP_UUID}) ==="
rm -rf "$GOP_DST"
cp -R "$GOP_SRC" "$GOP_DST"
chown -R root:wheel "$GOP_DST"
chmod -R 755 "$GOP_DST"

echo "=== [3/3] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsAudio-${AUD_VER}-LsGopFB-${GOP_VER}-${STAMP}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_AUD=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAudio" {print $2}')
GOT_GOP=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')
GOT_ACC=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')

if [ "$GOT_AUD" != "$AUD_VER" ] || [ "$GOT_GOP" != "$GOP_VER" ] || [ -z "$GOT_ACC" ] || [ -z "$GOT_DRM" ]; then
    echo "!!! 校验失败：AUD=${GOT_AUD}(exp ${AUD_VER}) GOP=${GOT_GOP}(exp ${GOP_VER}) ACC=${GOT_ACC} DRM=${GOT_DRM}；系统 AuxKC 未改动" >&2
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
echo "✅ AuxKC 已更新："
echo "   LsAudio ${AUD_VER}  UUID=${AUD_UUID}"
echo "   LsGopFB ${GOP_VER}  UUID=${GOP_UUID}"
echo ""
echo "请执行冷启动：关机 → 拔掉主机 AC 电源 30 秒 → 重新开机。"
echo "开机后核对："
echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'"
echo "  sysctl debug.lsaudio_gcap debug.lsaudio_statests debug.lsaudio_codec_id debug.lsaudio_pins debug.lsaudio_eld_mask debug.lsaudio_msi debug.lsaudio_irq_cnt debug.lsaudio_timer_cnt debug.lsaudio_starts debug.lsgopfb_audio_mask debug.lsgopfb_hdr_cap debug.lsgopfb_hdr_active"
echo "  system_profiler SPAudioDataType"
echo "  log show --last 5m --predicate 'eventMessage CONTAINS \"LsAudio\" OR eventMessage CONTAINS \"HAU audio\"' --style compact | tail -n 40"
