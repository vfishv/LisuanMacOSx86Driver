#!/bin/bash
#
# LsDRM 1.3.37 安装脚本（VPU 脱离全局 gLock 独立双锁 + 200 us 亚毫秒自适应等待 + hw_pid_vpu_pins 防驱逐）
#
# 改动摘要（仅更新 LsDRM.kext；LsGopFB / LsAccel / LsAudio / NVMTLDriver / liblsvt_h264 保持不变）：
#   1. ls-drm/lsdrm.cpp：新增独立细粒度锁 gVpuDecLock（VC9000D @ 0x58000）与 gVpuEncLock（VC9000E @ 0x60000/0x62000），
#      全部 VPU VCMD ioctl（0x25..0x2b / 0x40..0x48）及 LS_GF_CS VPU 转发均脱离全局 3D/显示大锁 gLock 执行；
#      全栈严格遵守单向无环锁序 gMailboxLock -> gVpuDecLock -> gVpuEncLock -> gLock -> gFenceWaitLock，
#      覆盖 lsdrm_dispatch_vpu_ioctl、lsdrm_cleanup_task、lsdrm_do_soft_reset、setPowerState（S3 休眠/唤醒 + 补齐唤醒
#      ls_vpu_reinit_hw）、LsDRMDevice::stop（干净释放 sl.vpu）及 lsdrm_sysctl_cg；
#   2. ls-drm/ls_render_core.{h,c}：新增 hw_pid_vpu_pins[14] 与 ls_render_vpu_pin_vm_mmu / ls_render_vpu_unpin_procid，
#      VPU 执行前在 gLock 下 pin 住硬件 proc_id，防止 Ring0/Ring1 在 >13 进程场景下 LRU 驱逐在飞 VPU 页表；
#   3. ls-drm/ls_vpu_vcmd.{h,c}：拆分 dec_fence_seq / enc_fence_seq 消除 DEC/ENC 共享字段竞争；ls_vpu_ioctl_ex
#      改为接收 gLock 下预取的 MMU 参数（执行期零回调 sl.rdev）；vcmd_exec_sync 改用三段自适应等待
#      （0..200 us 快速轮询 -> 0.2..40 ms clock_delay_until(200 us) 非自旋亚毫秒睡眠 -> >40 ms IOSleep(1)，
#      基于单调时钟精确保持 2000 ms 超时，彻底消除 IOSleep(1) 1.5-3.4 ms 抖动悬崖）；
#   4. 零新增硬件寄存器写入、保持 LS_GF_IRQ_MASK_VPU (0x3c000000) 屏蔽与 VCMD_REG_EXT_INT_GATE=0xffffffff 不变、
#      零新增 KPI 外部符号（393/393）、sysctl 99/99 严格对称（新增 RW debug.lsdrm_vpu_fastwait 及 RO 诊断计数
#      lsdrm_vpu_wait_spin / lsdrm_vpu_wait_us / lsdrm_vpu_wait_ms / lsdrm_vpu_parallel）。
#
# 依据:
#   1. Linux KMD 源码对照（lisuangpu-dkms-262.2.0.56）：
#      - gf_job.c:523-586：VDEC / VENC / GFX 独立调度运行，与 3D 渲染无全局大锁互斥；
#      - lisuan_procid.c:103-112：跨引擎 active_sync fence pin 机制防止活跃硬件 proc_id 被其他引擎 LRU 驱逐；
#      - VC9000D/hantro_vcmd.c:4118-4285 & VC9000E/vcx_vcmd_driver.c:2412-2462：VC9000D（BAR2+0x58000，5 MiB 池）与
#        VC9000E（BAR2+0x60000/0x62000，4.25 MiB 池）寄存器与显存池完全物理隔离。
#   2. 本项目已验证依据：
#      - ls-drm/lsdrm.cpp:792-930（LsDRM 1.3.10-1.3.36 实测验证）：clock_delay_until(200 us)（官方 com.apple.kpi.mach）
#        消除 XNU IOSleep(1) 2.6-3.4 ms 抖动悬崖且 0% CPU 自旋。
#   3. 离线验证门禁（全部通过）：
#      - verify_hw_primitives：66/66 PASS；
#      - test_render_core_offline：CHECK A-W 0 failures（新增 CHECK W 验证 20 进程 LRU 驱逐下 dec/enc procid pin 保活与释放）；
#      - ls_vpu_vcmd 独立离线单测：Stage 1/2/3、fastwait=0/1 切换、零锁外 get_vm_mmu 回调、dec/enc 独立 fence_seq 与精确 2000 ms 超时全过；
#      - LsDRM 1.3.37 外部 KPI 符号 393（对比已安装 1.3.36 NEW_EXT_SYMS=0）、sysctl 99/99 严格对称、-Wall -Werror 0 warning。
#
# 风险等级：[低风险] 零新增硬件寄存器写入、零 MSI 中断位解屏蔽、全栈锁序无环、proc_id 有 pin 保护。
# 回退：
#   - 在线秒级切回旧等待路径：/usr/bin/sudo /usr/sbin/sysctl -w debug.lsdrm_vpu_fastwait=0
#   - 文件回退：从 /Library/KernelCollections/LsKexts-bak-<STAMP> 还原 LsDRM.kext（1.3.36）与 AuxKC 备份后冷启。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"

if [ ! -e "$DRM_SRC" ]; then
    echo "找不到构建产物：$DRM_SRC（请先运行 /bin/bash $ROOT/ls-drm/build.sh）" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：/usr/bin/sudo /bin/bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(/usr/bin/dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | /usr/bin/awk '{print $2}')
STAMP=$(/bin/date +%Y%m%d-%H%M%S)

if [ "$DRM_VER" != "1.3.37" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.37，实际 ${DRM_VER}" >&2
    exit 1
fi

BAK_DIR="/Library/KernelCollections/LsKexts-bak-${STAMP}"
/bin/mkdir -p "$BAK_DIR"
[ -d "$DRM_DST" ] && /bin/cp -Rp "$DRM_DST" "$BAK_DIR/LsDRM.kext"
echo "旧文件已备份：$BAK_DIR"

echo "=== [1/2] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) ==="
/bin/rm -rf "$DRM_DST"
/bin/cp -R "$DRM_SRC" "$DRM_DST"
/usr/sbin/chown -R root:wheel "$DRM_DST"
/bin/chmod -R 755 "$DRM_DST"

echo "=== [2/2] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsDRM-${DRM_VER}-${STAMP}.kc"

/bin/rm -f "$TMPKC"
/usr/bin/kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

INSPECT=$(/usr/bin/kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | /usr/bin/awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_DRM=$(echo "$INSPECT" | /usr/bin/awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
GOT_ACC=$(echo "$INSPECT" | /usr/bin/awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_GOP=$(echo "$INSPECT" | /usr/bin/awk '$1=="com.lisuan.LsGopFB" {print $2}')
GOT_AUD=$(echo "$INSPECT" | /usr/bin/awk '$1=="com.lisuan.LsAudio" {print $2}')

if [ "$GOT_DRM" != "$DRM_VER" ] || [ -z "$GOT_ACC" ] || [ -z "$GOT_GOP" ]; then
    echo "!!! 校验失败：DRM=${GOT_DRM}(exp ${DRM_VER}) ACC=${GOT_ACC} GOP=${GOT_GOP} AUD=${GOT_AUD}；系统 AuxKC 未改动" >&2
    exit 2
fi
if [ -d "/Library/Extensions/LsAudio.kext" ] && [ -z "$GOT_AUD" ]; then
    echo "!!! 校验失败：检测到 LsAudio.kext 但未进入新 AuxKC；系统 AuxKC 未改动" >&2
    exit 2
fi

if [ -f "$TARGET" ]; then
    /bin/cp -p "$TARGET" "${TARGET}.bak-${STAMP}"
    echo "旧 AuxKC 已备份：${TARGET}.bak-${STAMP}"
fi
/bin/mv "$TMPKC" "$TARGET"
/usr/sbin/chown root:wheel "$TARGET"
/bin/chmod 644 "$TARGET"

echo ""
echo "✅ 已安装完成：LsDRM ${DRM_VER} (UUID=${DRM_UUID})"
echo "   (LsGopFB=${GOT_GOP}, LsAccel=${GOT_ACC}, LsAudio=${GOT_AUD:-none})"
echo ""
echo "⚠️  请执行冷启动：关机 → 拔掉主机 AC 电源 30 秒 → 重新开机。"
echo ""
echo "开机后核对与验收（完整绝对路径）："
echo "  /usr/bin/kmutil showloaded --list-only | /usr/bin/grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'"
echo "  /usr/sbin/sysctl debug.lsdrm_vpu_fastwait debug.lsdrm_vpu_dec_jobs debug.lsdrm_vpu_enc_jobs debug.lsdrm_vpu_wait_spin debug.lsdrm_vpu_wait_us debug.lsdrm_vpu_wait_ms debug.lsdrm_vpu_parallel debug.lsdrm_reset_count debug.lsdrm_mhb_pf debug.lsdrm_mhb_cl_ill"
echo "  # 4K10 硬解 / 硬编 A/B 实测："
echo "  /usr/bin/sudo /usr/sbin/sysctl -w debug.lsdrm_vpu_fastwait=1"
echo "  /usr/bin/sudo /usr/sbin/sysctl -w debug.lsdrm_vpu_fastwait=0"
