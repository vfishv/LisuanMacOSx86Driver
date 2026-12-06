#!/bin/bash
#
# LsGopFB 1.2.13 安装脚本（包含 1.2.12 VRR twin 模式 + 单屏开机热插拔副屏黑屏根因修复）：
# 1. 修复预留空闲 Head 1 热插拔唤醒时的几何/pitch 同步：
#    - applyPowerState(true) 按目标模式重新计算 alignPitch(hdisplay) 并同步 updateDoubleBufferGeometry /
#      applyVsyncOnFlip / updateTimingLocked / fModeSwitchedByDdm=true；
#    - setDisplayMode() 的 UEFI Mode 1 跳过分支仅限主头且宽高与 pitch 一致；
#    - onHotplugIn() 同步更新 fGopWidth/fGopHeight/fGopRowBytes。
# 2. 修复冷插 DP_A 有信号但全黑（含硬件光标不可见）根因：
#    - 遵循 NVRMFB (nvrm-fb.cpp:2577-2669) 在未连接态与热插拔重连后 15 秒窗口内忽略 macOS 下发的全黑 Gamma LUT，
#      拔出/插入时清空过期 fGammaCached，保持 PIPE Gam_En=0 直到收到合法非黑 LUT；
#    - applyGammaTable()/sampleGamma10() 支持任意 dataWidth (1..16 bit) 按 maxIn=(1<<w)-1 线性映射到 10-bit；
#    - ls_ddm_set_gamma(..., enable=0) 补写 PLNS+0x04 bit23|bit7 (Gam_Sw_Flip_En | Gam_Sw_Flip_Trig) 使关闭 LUT 真正锁存；
#    - 新增运行时可读写 sysctl `debug.lsgopfb_gamma`（默认 1，设为 0 立即旁路所有头 Gam_En 免重启验证）及计数
#      `debug.lsgopfb_gamma_calls` / `debug.lsgopfb_gamma_black_ignored`。
#
# 依据:
#   1. 2026-12-07 实机 MMIO 1:1 对照证据（LsGopFB 1.2.11，正常 DP_D vs 黑屏 DP_A）：
#      - CR_A/CR_D (0x5180/0x5780)、SR_A/SR_D (0x5010/0x5610)、PLNS_A/PLNS_D (0x9000/0xc000 + +0x100)、
#        DP_A/DP_D (0x9700/0xc700) 与 PLLCTL_A/PLLCTL_D (0x9d00/0xcd00) 全部正常锁频、翻页与输出；
#      - 全芯片唯一差异寄存器为 PIPE+0x20 (Reg_Pipe_Mmio_8.Gam_En)：正常 PIPE_D (0xc620)=0x0，黑屏 PIPE_A (0x9620)=0x1。
#   2. 参考实现 ~/Documents/GitHub/nvidia-macos-driver/kexts/NVRMFB/fb/nvrm-fb.cpp:
#      - nvrm-fb.cpp:2095-2096,2577-2585,2643-2669 (fBlackLutDeadline 15s 重连全黑 LUT 拦截 + width 1..16 通用映射)。
#   3. Lisuan Linux 驱动源码 (lisuangpu-dkms-262.2.0.56):
#      - display/crtc/disp_pipe.c:91,702-742 (SR_30.Gam_Vsync_On_Flip=1 且 gamma_enable=0 路径漏发 Gam_Sw_Flip_Trig)；
#      - display/register/PLNS_register.h:743,755 (Reg_Plns_Mmio_1 bit7=Gam_Sw_Flip_Trig, bit23=Gam_Sw_Flip_En)。
#
# 风险等级：[低风险] 仅改 LsGopFB 几何同步与 Gamma LUT 控制逻辑，不动 PLL/DP Link/LsDRM/LsAccel。
# 回退：运行时 `sudo sysctl -w debug.lsgopfb_gamma=0`、boot-arg `-lsnogamma` / `-lsnoreservehead`，或恢复自动备份的 AuxKC。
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
echo "请关机 → 拔掉主机 AC 电源 30 秒 → 重新开机。"
echo "开机后核对："
echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  sysctl debug.lsgopfb_gamma debug.lsgopfb_gamma_calls debug.lsgopfb_gamma_black_ignored"
echo "单屏开机后直接插入 HD270 DP："
echo "  - 期望：直接亮屏并正常显示桌面与硬件光标；"
echo "  - 若仍黑屏：可立即执行 sudo sysctl -w debug.lsgopfb_gamma=0 做免重启实时验证。"
