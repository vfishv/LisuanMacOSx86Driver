#!/bin/bash
#
# Lisuan 7G100 联合升级安装脚本（LsAudio 1.0.1 + LsGopFB 1.2.16）
#
# 改动摘要（不动 LsDRM / LsAccel，不动板载 AppleHDAController / AppleALC）：
#   1. LsAudio.kext 1.0.1（动态热插拔按需发布音频设备，基于 1.0.0 增量）：
#      - 默认仅在检测到物理显示器接入（GET_PIN_SENSE PD=1 && ELDV=1）时动态发布对应 CoreAudio 输出设备，
#        未接显示器的空 DP 口不再在 macOS 声音设置里显示占位项（与 AMD/Apple AppleGFXHDAEngineOutputDP 行为一致）；
#      - 优先使用 ELD 显示器型号命名（如 `DELL U2725QE`、`HD270 DP`），仅在接入两台同名显示器时追加 `(DP X)` 区分；
#      - 覆写 `getGlobalUniqueID()` 返回按物理 DP 口稳定的唯一 ID（`LsAudio:4c54:5010:DP_A..D`），热插拔不冲突且保留音量/默认输出偏好；
#      - 持续热插拔轮询（开机/唤醒前 10 秒 1 Hz 快速衔接 LsGopFB 写入 ELD，稳态 2 s），显示器拔出或更换时严格镜像
#        `IOAudioDevice::deactivateAllAudioEngines()`（先 `stopAudioEngine()` 再异步 `terminate(0)`，杜绝 workLoop 死锁）；
#      - 新增只读 sysctl `debug.lsaudio_published`（当前已发布的端口位掩码）；支持 boot-arg `-lsaudioallpins` 强制暴露全部 4 口用于排障。
#   2. LsGopFB.kext 1.2.16（DP VESA Full Range 0-255 修复发白 + 恒等 Gamma LUT 10-bit 无损旁路，基于 1.2.15 增量）：
#      - 在 `ls_ddm_create()` 将全部 4 路 DP 默认 `range_type` 从 `DISP_RANGE_TYPE_CEA` 覆写为 `DISP_RANGE_TYPE_VESA`
#        （DP MSA MISC0[3] = 0，RGB Full Range 0..255 / 0..1023），与 `disp_pipe.c` 实际送出的 `RGB_FULL` 像素严格匹配，
#        消除 DELL U2725QE 等严格遵循 MSA MISC0 的显示器画面发白/黑位偏灰；
#      - `ls_ddm_set_mode_hdr()` 在 SDR 与 HDR 模式下均保持 VESA Full Range；新增 `ls_ddm_set_dp_range()` 实时热改写 MISC0[3]（零灭屏）；
#      - 新增 RW sysctl `debug.lsgopfb_dp_range`（0 = VESA Full Range 默认，1 = CEA Limited 现场 A/B 对比或回退）；
#      - 在 `applyGammaTable()` 识别 macOS 默认纯线性恒等 LUT（误差 <= 1/1023）并自动旁路 8-bit 索引 CRTC Gamma FIFO
#        （`Gam_En=0`，保留原生 10-bit 渐变；夜览/非线性校色 LUT 仍照常启用硬件 Gamma）。
#
# 依据:
#   1. macOS 15 IOAudioFamily / AppleGFXHDA 二进制反汇编与 SDK 头文件（SystemKernelExtensions.kc）：
#      - `IOAudioDevice::start()` @ 0x148cbca8（不要求初始 0 个以上引擎，支持启动后按需动态激活）
#      - `IOAudioDevice::activateAudioEngine(eng, true)` @ 0x148cd0ca（attach -> start -> audioEngines->setObject -> setIndex -> registerService(0)）
#      - `IOAudioDevice::deactivateAllAudioEngines()` @ 0x148cd1ec（stopAudioEngine() -> 异步 terminate(0)）
#      - `IOAudioEngine::setIndex()` @ 0x148cf0f4（调用 getGlobalUniqueID() 并 release 返回的 OSString）
#      - `AppleGFXHDADriver::deactivateAudioEngine()` @ 0x13d7fad2（实机 AMD RX 6600 同机验证仅发布已连接显示器）
#      - `Kernel.framework/Headers/IOKit/audio/{IOAudioDevice,IOAudioEngine}.h`
#   2. Intel HDA 规范 Rev 1.0a：GET_PIN_SENSE (0xF09) bit31=PD / bit30=ELDV，GET_ELDD (0xF2F) 读取 CEA-861D ELD 显示器名。
#   3. Lisuan Linux 驱动源码（lisuangpu-dkms-262.2.0.56 / driver-analysis/patched-src）：
#      - `display/encoder/disp_dp_encoder.c:95,310,2090`（dp_policy->range_type 默认 CEA -> MSA MISC0[3]=1）
#      - `display/crtc/disp_pipe.c:729-738,751-795`（OCSC 固定 RGB_FULL / pcsc->range=0；Gam_En=1 时 Gam_Interp=DISABLE 8-bit 索引）
#      - `display/register/DP_register.h:1143-1148`（Reg_Dpt_Reg21.Misc0 实时 MSA 字段）
#   4. DisplayPort 1.4/2.1 Spec Table 2-96：RGB444 下 MISC0[3]=0 为 VESA Full Range，MISC0[3]=1 为 CEA Limited Range。
#   5. 离线与本机 KPI 门禁验证：
#      - `ls-audio/test_lsaudio_offline.c` 21,007 样本 × 2 格式 0 LSB 误差全通；`fp_insns=0`；
#      - `kernel + BootKC + SysKC` 符号校验：LsAudio 502/502 (MISSING=0)，LsGopFB 414/414 (MISSING=0)；
#      - sysctl 注册/反注册严格对称：LsAudio 12/12，LsGopFB 31/31。
#
# 风险等级：[极低风险] LsAudio 仅改动态引擎发布/撤销机制，LsGopFB 仅改 DP MSA MISC0[3] 与恒等 LUT 旁路；不动 PLL/LT/PLNS/3D/板载音频。
# 回退：
#   - 音频全口回退：boot-arg 加 `-lsaudioallpins` 恢复暴露全部 4 口；加 `-lsaudiooff` 禁用 GPU 音频；
#   - 画面发白回退：运行时 `sudo sysctl -w debug.lsgopfb_dp_range=1` 0.1 秒切回旧 CEA；或恢复自动备份的 AuxKC。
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
echo "请将显示线接回 7G100（或先留 AMD 测 0 占位设备）并执行冷启动（关机 → 拔 AC 电源 30 秒 → 开机）。"
echo "开机后核对："
echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'"
echo "  sysctl debug.lsaudio_pins debug.lsaudio_eld_mask debug.lsaudio_published debug.lsaudio_msi debug.lsaudio_irq_cnt debug.lsgopfb_dp_range debug.lsgopfb_gamma"
echo "  system_profiler SPAudioDataType"
echo "DELL U2725QE 现场 0.1 秒肉眼 A/B 对比（零灭屏）："
echo "  sudo sysctl -w debug.lsgopfb_dp_range=1   # 切回旧 CEA 16-235（发白对比）"
echo "  sudo sysctl -w debug.lsgopfb_dp_range=0   # 切回 VESA 0-255 Full Range（深黑通透）"
