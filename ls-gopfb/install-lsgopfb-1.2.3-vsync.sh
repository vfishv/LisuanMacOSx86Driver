#!/bin/bash
#
# LsGopFB 1.2.3 + LsAccel 1.1.8 联合安装脚本：
# 硬件 VSync 边沿翻页 (Reg_Sr_2f) + Blit 前 Flip 锁存等待 + 硬件扫描行锁相 VBL
# （彻底消除快速拖动窗口时的横向画面撕裂 / 窗口垂直边缘锯齿）
#
#   - LsGopFB 1.2.3 (ls-gopfb/lsgopfb.cpp):
#     1. 启动接管/切模式/唤醒/翻页时将 SR_x + 0x1f (Reg_Sr_2f) bit 0 (Epl0_Vsync_On_Flip) 置 1，
#        使能硬件 VSync 上升沿原子翻页，并记录 UEFI 启动原始值至只读 sysctl debug.lsgopfb_sr2f_boot；
#     2. 新增平台函数 LsGopFBWaitFlip：若上一帧 PLNS_x + 0x04 bit 0 (Epl0_Sw_Flip_Trig) 仍为 1，
#        以 IODelay(50)+IOSleep(1) 等待硬件在 VSync 边沿自动清 0（上限 25 ms 防死锁），确保目标
#        双缓冲槽完全脱离扫描输出再允许写入；
#     3. fFrameNs 改由精确像素时钟 (htotal*vtotal*1e6/pclk_khz) 计算，vblFire() 读取 PLNS_x + 0xb0
#        (Reg_Plns_Mmio_2c.Rback_Vcounter) 动态锁相到下一次硬件 VBlank 起点，消除软定时器漂移；
#     4. 新增热开关 debug.lsgopfb_vsync_flip (默认 1，0 即时回退 1.2.2 行为) + boot-arg `-lsvsyncoff` +
#        观测计数器 debug.lsgopfb_sr2f_boot / debug.lsgopfb_flip_waits / debug.lsgopfb_flip_wait_timeouts / debug.lsgopfb_vbl_locks。
#   - LsAccel 1.1.8 (ls-accel/lsaccel.cpp):
#     1. 在 LsVkDisplayPipe::performTransaction() 启用双缓冲硬 Flip 时，提交 blitSurface 或 CPU WC
#        写入目标槽之前先调用 LsGopFBWaitFlip，确保绝不覆写正在扫描输出的显存槽（兼容旧版 LsGopFB）。
#
# 依据:
#   1. Lisuan Linux 驱动源码 (lisuangpu-dkms-262.2.0.56):
#      - display/register/disp_reg.h:13-20,520-523 (SR_A..D=0x5010/0x5210/0x5410/0x5610, PLNS_A..D=0x9000..0xc000, sr_write_field 为 8-bit MMIO)
#      - display/register/SR_register.h:73,91-92,648-657 (Register_Sr_2f_Start=0x1f; Epl0_Vsync_On_Flip: 0=立即翻页撕裂, 1=VSync上升沿翻页)
#      - display/crtc/disp_pipe.c:81-85 & disp_crtc.c:488-493 (标准非撕裂翻页必须置 Epl0_Vsync_On_Flip=1)
#      - display/crtc/disp_crtc.c:552-562 (PLNS_x+0x04 bit 0 Epl0_Sw_Flip_Trig 翻页完成后由硬件自动清 0)
#      - display/register/PLNS_register.h:1546-1559 & kms/gf_kms.c:1599-1617 (PLNS_x+0xb0 Reg_Plns_Mmio_2c: Rback_Vcounter [0..vdisplay-1]有效/[vdisplay..vtotal-1]VBlank)
#
# 风险等级：[低风险] 仅写官方 Linux 驱动标准 1 bit (Reg_Sr_2f.Epl0_Vsync_On_Flip)，不触碰 PLL / CRTC 时序 / DP 链路。
# 回退：sudo sysctl -w debug.lsgopfb_vsync_flip=0（即时恢复 1.2.2 行为）或 boot-arg `-lsvsyncoff` 或恢复自动备份的 AuxKC。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GOP_SRC="$ROOT/ls-gopfb/build/LsGopFB.kext"
ACC_SRC="$ROOT/ls-accel/build/LsAccel.kext"

GOP_DST="/Library/Extensions/LsGopFB.kext"
ACC_DST="/Library/Extensions/LsAccel.kext"

for p in "$GOP_SRC" "$ACC_SRC"; do
    if [ ! -e "$p" ]; then
        echo "找不到构建产物：$p" >&2
        exit 1
    fi
done
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

GOP_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$GOP_SRC/Contents/Info.plist")
ACC_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$ACC_SRC/Contents/Info.plist")
GOP_UUID=$(dwarfdump --uuid "$GOP_SRC/Contents/MacOS/LsGopFB" 2>/dev/null | awk '{print $2}')
ACC_UUID=$(dwarfdump --uuid "$ACC_SRC/Contents/MacOS/LsAccel" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

echo "=== [1/3] 安装 LsGopFB v${GOP_VER} (UUID=${GOP_UUID}) ==="
rm -rf "$GOP_DST"
cp -R "$GOP_SRC" "$GOP_DST"
chown -R root:wheel "$GOP_DST"
chmod -R 755 "$GOP_DST"

echo "=== [2/3] 安装 LsAccel v${ACC_VER} (UUID=${ACC_UUID}) ==="
rm -rf "$ACC_DST"
cp -R "$ACC_SRC" "$ACC_DST"
chown -R root:wheel "$ACC_DST"
chmod -R 755 "$ACC_DST"

echo "=== [3/3] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsGopFB-${GOP_VER}-LsAccel-${ACC_VER}-${STAMP}.kc"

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

if [ "$GOT_GOP" != "$GOP_VER" ] || [ "$GOT_ACC" != "$ACC_VER" ] || [ -z "$GOT_DRM" ]; then
    echo "!!! 校验失败：GOP=${GOT_GOP}(exp ${GOP_VER}) ACC=${GOT_ACC}(exp ${ACC_VER}) DRM=${GOT_DRM}；系统 AuxKC 未改动" >&2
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
echo "✅ 无撕裂 VSync 翻页二件套已安装完成（LsDRM ${GOT_DRM} 保留不变）！"
echo "  LsGopFB.kext  v${GOP_VER}  UUID=${GOP_UUID}"
echo "  LsAccel.kext  v${ACC_VER}  UUID=${ACC_UUID}"
echo "  LsDRM.kext    v${GOT_DRM}  (已保留)"
echo ""
echo "⚠️  请执行冷启动：关机 → 拔掉 AC 电源等待 30 秒 → 重新开机。"
echo ""
echo "开机后验证："
echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  sysctl debug.lsgopfb_sr2f_boot debug.lsgopfb_vsync_flip debug.lsgopfb_flip_waits debug.lsgopfb_flip_wait_timeouts debug.lsgopfb_vbl_locks"
echo "  sudo sysctl -w debug.lsdrm_surfshare=1"
echo "  # 快速左右拖动 Finder/终端 窗口检查左右边缘是否笔直无锯齿（可对比 debug.lsgopfb_vsync_flip=0/1）"
