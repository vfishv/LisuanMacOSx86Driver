#!/bin/bash
#
# 联合安装脚本：LsDRM 1.3.30（MSI 默认开启 + 10 ms 兜底 + 硬件时钟门控 A1）+ LsGopFB 1.2.10（DP Adaptive-Sync / FreeSync VRR）：
#
#   两项新硬件写入（硬件时钟门控 debug.lsdrm_cg、VRR 硬件开关 debug.lsgopfb_vrr）开机均默认关闭（=0），
#   单次冷启动后即可在桌面热切验证并即时回退，无需二次重启：
#     1. LsDRM 1.3.30：
#        - PCIe MSI Phb Fence 唤醒（1.3.29 实机已验证 32.1 万+ Phb 中断零空中断/零风暴，WS-5 +30%）转正默认开启
#          （debug.lsdrm_irq_wait=1），安全兜底超时由 2 ms 放宽至 10 ms；保留 -lsnoirq 启动急停与 =0 秒退轮询；
#        - 硬件时钟门控（A1：`0x10768 = 0x01561021`、`0x1076c = 0x00461021`）：新增 `debug.lsdrm_cg`（RW 0/1，
#          开机默认 0，支持 boot-arg `lscg=1` / `-lscgoff`）与只读读回 `debug.lsdrm_cg_regs`；热切时先 drain_idle(50ms)
#          再写寄存器，并接入 soft-reset 与 S3 唤醒恢复路径。
#     2. LsGopFB 1.2.10（基于实机 1.2.9 HPD 唤醒）：
#        - 只读探测 DPCD[0x0007] bit 6（`DP_MSA_TIMING_PAR_IGNORED`）与 EDID 刷新范围，暴露只读
#          `debug.lsgopfb_vrr_cap` / `_dpcd` / `_min_hz` / `_max_hz` / `_linsert`；
#        - 若显示器满足 DPCD+EDID 条件（且未带 `-lsvrroff`），发布 `kIOFBTimingRangeKey`（`kIORangeSupportsVRR`）与
#          `verticalBlankingExtension`，并实现 `kIOFBVariableRefreshRate ('vrr?')` 与 `debug.lsgopfb_vrr`（RW 0/1，默认 0）；
#        - 仅当用户在系统设置选「可变 (48–120 赫兹)」或执行 `sudo sysctl -w debug.lsgopfb_vrr=1` 时，才调用
#          `ls_ddm_set_freesync` 写 DPCD 0x107 bit 7 + `SR_2A/2B`（`Max_Linsert` 限幅 13-bit + `Dynfr_En=1`）+
#          `DPT_REG0`（`Adaptive_En=1`）；modeset / DPMS 唤醒自动保持；VRR 开启时 `vblFire()` 暂停固定 `vtotal` 锁相。
#
# 依据:
#   1. Lisuan 官方 Linux 驱动源码（`lisuangpu-dkms-262.2.0.56`）：
#      - 时钟门控：`lisuan_drv.c:84`（`enable_clock_gating = 1`）、`lisuan_device.c:643`、`lisuan_drv.c:1109`、`misc.dis:0x0000`
#      - Adaptive-Sync / FreeSync：`disp_dp_encoder.c:846-888`（`encoder_dp_set_free_sync`）、`disp_encoder.c:188-206`、
#        `disp_dp_connector.c:990-1012, 1037`、`display.c:748-753`、`SR_register.h:565-593`、`DP_register.h:510-544`
#   2. macOS 15 x86 参考实现：
#      - `nvidia-macos-driver/kexts/NVRMFB/fb/nvrm-fb.cpp:4519-4545, 4596-4601, 5367-5388, 5432, 5571`
#        （`kIOFBTimingRangeKey` / `kIORangeSupportsVRR` / `verticalBlankingExtension` / `kIOFBVariableRefreshRate`）
#   3. 离线全量门禁通过：
#      - `ls-drm/verify_hw_primitives`：48 PASSED, 0 FAILED（含 `gf_init_pwm_setting`、`gf_msi_init`、`ls_gf_interrupt_enable_mask`）；
#      - `ls-drm/test_render_core_offline`：CHECK A~T 全部 PASS（0 failures；`CHECK T` 验证时钟门控初始化与恢复读写）；
#      - `ls-drm/build.sh` 与 `ls-gopfb/build.sh`：`-Wall -Werror` 零告警，双 kext 全部未定义 KPI 符号已在实时 BootKC+SysKC 校验通过。
#
# 风险等级：[中低风险] 新硬件写入（时钟门控 & VRR）开机默认均关闭（=0），仅在桌面手动热切后写寄存器。
# 回退：热切关闭 `sudo sysctl -w debug.lsdrm_cg=0 debug.lsgopfb_vrr=0 debug.lsdrm_irq_wait=0`；
#       OpenCore boot-arg `-lscgoff` / `-lsvrroff` / `-lsnoirq`；
#       或恢复 `/Library/KernelCollections/LsKexts-bak-*` 与 `AuxiliaryKernelExtensions.kc.bak-*` 并冷启动（拔 AC 30 秒）。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
GOP_SRC="$ROOT/ls-gopfb/build/LsGopFB.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"
GOP_DST="/Library/Extensions/LsGopFB.kext"

if [ ! -e "$DRM_SRC" ]; then
    echo "找不到构建产物：$DRM_SRC（请先运行 bash ls-drm/build.sh）" >&2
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

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
GOP_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$GOP_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
GOP_UUID=$(dwarfdump --uuid "$GOP_SRC/Contents/MacOS/LsGopFB" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

if [ "$DRM_VER" != "1.3.30" ] || [ "$GOP_VER" != "1.2.10" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.30 & LsGopFB=1.2.10，实际 DRM=${DRM_VER} GOP=${GOP_VER}" >&2
    exit 1
fi

BAK_DIR="/Library/KernelCollections/LsKexts-bak-${STAMP}"
mkdir -p "$BAK_DIR"
[ -d "$DRM_DST" ] && cp -Rp "$DRM_DST" "$BAK_DIR/LsDRM.kext"
[ -d "$GOP_DST" ] && cp -Rp "$GOP_DST" "$BAK_DIR/LsGopFB.kext"
echo "旧 kext 已备份：$BAK_DIR"

echo "=== [1/3] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) ==="
rm -rf "$DRM_DST"
cp -R "$DRM_SRC" "$DRM_DST"
chown -R root:wheel "$DRM_DST"
chmod -R 755 "$DRM_DST"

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
TMPKC="/tmp/AuxKC-LsDRM-${DRM_VER}-LsGopFB-${GOP_VER}-${STAMP}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
GOT_GOP=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')
GOT_ACC=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')

if [ "$GOT_DRM" != "$DRM_VER" ] || [ "$GOT_GOP" != "$GOP_VER" ] || [ -z "$GOT_ACC" ]; then
    echo "!!! 校验失败：DRM=${GOT_DRM}(exp ${DRM_VER}) GOP=${GOT_GOP}(exp ${GOP_VER}) ACC=${GOT_ACC}；系统 AuxKC 未改动" >&2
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
echo "✅ 联合安装完成：LsDRM ${DRM_VER} (${DRM_UUID}) + LsGopFB ${GOP_VER} (${GOP_UUID})（LsAccel=${GOT_ACC} 保持不变）"
echo "⚠️  请执行冷启动：关机 → 拔掉 AC 电源等待 30 秒 → 重新开机。"
echo ""
echo "开机后验收步骤（一次重启测完两项）："
echo "  1) 核对版本、MSI 默认开启、VRR 探测能力与 CG 基线："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "     sysctl debug.lsdrm_irq_wait debug.lsdrm_irq_active debug.lsdrm_irq_phb debug.lsdrm_irq_storm debug.lsdrm_wait_irq debug.lsdrm_wait_irq_tmo debug.lsdrm_cg debug.lsdrm_cg_regs debug.lsgopfb_vrr debug.lsgopfb_vrr_cap debug.lsgopfb_vrr_dpcd debug.lsgopfb_vrr_min_hz debug.lsgopfb_vrr_max_hz debug.lsgopfb_vrr_linsert debug.lsdrm_reset_count"
echo "  2) 实测 A1 硬件时钟门控（前后对比空闲功耗/温度/风扇 + Metal 3 回归）："
echo "     \"$ROOT/ls-gpu-monitor/build/LisuanMonitor.app/Contents/MacOS/LisuanMonitor\" --once"
echo "     sudo sysctl -w debug.lsdrm_cg=1 && sysctl debug.lsdrm_cg_regs && sleep 5 && \"$ROOT/ls-gpu-monitor/build/LisuanMonitor.app/Contents/MacOS/LisuanMonitor\" --once"
echo "     \"$ROOT/ls-metal-plugin/stage2_metal_test\" --ws-preflight"
echo "  3) 实测 A3 Adaptive-Sync / FreeSync (VRR)："
echo "     在「系统设置 → 显示器」切「可变 (48–120 赫兹)」（或 sudo sysctl -w debug.lsgopfb_vrr=1）"
echo "     sysctl debug.lsgopfb_vrr debug.lsgopfb_vrr_linsert"
