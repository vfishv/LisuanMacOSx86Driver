#!/bin/bash
#
# LsDRM 1.3.29 安装脚本（PCIe MSI Phb Fence 硬件中断基础层：默认只计数 + 在线热切换 + 风暴急停）：
#
#   本版在 1.3.28（MCU Boost Lock + 肇事 VM 封禁隔离 + 64 KiB 大页 + hw_limit=4 + CF/CL 压缩池 +
#   Ring1 GCE 独立拷贝环）基础上引入 PCIe MSI 硬件 Fence 中断（单版双阶段验证，零探索项）：
#     1. 精准 PCIe MSI 绑定与 7G100 内部 MSI Latch 同步（`ls_gf_msi_sync_mmio`）：
#        - 在 `LsDRMDevice::start()` 中查找 `IOPCIDevice` 的单向量 MSI（`kIOInterruptTypePCIMessaged`）
#          与 PCI MSI Capability（`kIOPCIMSICapability`），挂接 `IOWorkLoop` + `IOFilterInterruptEventSource`；
#        - 保持启动期零 BAR2 MMIO 写（`boot_mmio_writes=0`），延迟到首次渲染初始化 `ensureRenderInitedLocked`
#          （以及 GPU soft-reset / S3 唤醒恢复后）读取 PCI Config Space MSI Address/Data，并调用
#          `ls_gf_msi_sync_mmio` 核对/锁存 BAR2 `0x22c000..0x22c00c`（与 Linux 无限死循环不同，
#          最多重试 20 次 ~200 ms，锁存失败绝不写 `0x22c00c` 并自动退回轮询）；
#     2. 仅开放 Phb（bit 4 = 0x10）Fence 中断掩码（零 DPE / VPU / MailBox 中断）：
#        - 新增 `ls_gf_interrupt_enable_mask(mmio, LS_GF_IRQ_BIT_PHB, 0)`，向 `0x22c028` 仅写 `0x10`、
#          `0x22c02c` 写 `0`，彻底杜绝未接管显示/VPU/邮箱中断源引发风暴；
#        - MSI 激活时跳过 `ring0_push_bytes` / `ring1_push_bytes` 提交前的 `ls_gf_clear_fence_irq`，
#          改为由硬件 ISR 独占清除 `0x22c044`（对齐 `gf_irq.c:411`），避免吞掉前序作业的完成中断；
#     3. 默认「只计数不接管等待」（`debug.lsdrm_irq_wait=0`）+ 在线热切唤醒（`=1`）+ 风暴急停：
#        - 默认 `debug.lsdrm_irq_wait=0`：主中断 Filter 仅清硬件状态并递增 `debug.lsdrm_irq_count` /
#          `debug.lsdrm_irq_phb`，返回 `false`（零 WorkLoop 调度开销），所有 fence 等待沿用既有 3 阶段自适应等待；
#        - 确认计数随提交稳定递增且 `debug.lsdrm_irq_storm=0` 后，执行 `sudo sysctl -w debug.lsdrm_irq_wait=1`
#          即可在线热切至 MSI 硬件唤醒（保留 ≤200 us 短自旋 + 持 `gFenceWaitLock` 重查 `*fv >= target` 消除丢唤醒 +
#          2 ms 安全兜底超时，随时 `=0` 立即唤醒等待线程退回纯轮询）；
#        - 内置双重风暴保险丝：连续 ≥500 次空中断（`s1==0 && s2==0`）或单 100 ms 窗口 >50,000 次中断时，
#          Filter 立即写 `ls_gf_interrupt_disable` 硬关硬件中断、置 `debug.lsdrm_irq_storm=1/2` 并退回轮询；
#        - OpenCore 启动急停参数：`-lsnoirq`（彻底跳过 MSI 注册与硬件使能，`irq_wait=1` 返回 `EPERM`）；
#        - 新增 sysctl：`debug.lsdrm_irq_wait`（RW 0/1，默认 0）、`debug.lsdrm_irq_active`（RO 0/1）、
#          `debug.lsdrm_irq_count`（RO）、`debug.lsdrm_irq_phb`（RO）、`debug.lsdrm_irq_spurious`（RO）、
#          `debug.lsdrm_irq_storm`（RO）、`debug.lsdrm_wait_irq`（RO）、`debug.lsdrm_wait_irq_wakes`（RO）、
#          `debug.lsdrm_wait_irq_tmo`（RO）。
#
# 依据:
#   1. Lisuan 官方 Linux 驱动源码（`lisuangpu-dkms-262.2.0.56`）：
#      - `gf_hw_misc.h:74-113`（`struct irq_Int_Reg1`：`Phb` 位于 bit 4 = `0x10`，`Dpe` 位于 bit 6 = `0x40`）
#      - `lisuan_device.c:680-702`（`lisuan_query_pci_msi_info` PCI MSI Capability 偏移与位域读取）
#      - `lisuan_drv.c:451-466, 1111-1129`（初始化及 S3 唤醒 `gf_irq_reset` → `gf_msi_init` → `gf_irq_postinstall` 顺序）
#      - `gf_os_interface.c:445-454`（`gf_pci_msi_set_enable` 翻转 PCI MSI Enable 位）
#      - `gf_irq.c:318-455`（单向量 ISR 读/清流程与 `gf_clear_fence_irq` 仅在 ISR 调用）
#   2. `gf_hw_misc.o`（`misc.dis`）反汇编逐字节验证：
#      - `gf_interrupt_disable` @ `0x03b0`、`gf_interrupt_enable` @ `0x0440`
#      - `gf_msi_init` @ `0x0510..0x06cc`（`0x22c004`/`0x22c008`/`0x22c000`/`0x22c00c` 锁存与控制字节）
#      - `gf_get_hw_irq` @ `0x17f0`、`gf_clear_hw_irq` @ `0x1870`、`gf_clear_fence_irq` @ `0x18f0`
#   3. macOS 参考实现：
#      - `nvidia-macos-driver/kexts/NVRM/NVRM.cpp:2045-2106`（`IOPCIDevice::getInterruptType` `kIOInterruptTypePCIMessaged` + `IOFilterInterruptEventSource`）
#      - 8 个新增 KPI 符号全部在实时 `/System/Library/KernelCollections/BootKernelExtensions.kc` 校验存在。
#   4. 离线全量回归门禁通过：
#      - `ls-drm/verify_hw_primitives`：48 PASSED, 0 FAILED（含 `ls_gf_msi_sync_mmio` 64-bit/32-bit 与
#        `gf_hw_misc.o::gf_msi_init` 逐次 MMIO 一致、20 次上限超时不写 `0x22c00c`、`ls_gf_interrupt_enable_mask(0x10, 0)` 11 次 MMIO 一致）；
#      - `ls-drm/test_render_core_offline`：CHECK A~S 全部 PASS（0 failures；`CHECK S` 实测 `irq_active=1` 时 Ring0/Ring1 提交零写 `0x22c044`）；
#      - `ls-drm/build.sh`：`-Wall -Werror` 零告警。
#
# 风险等级：[中低风险] 开机默认 `debug.lsdrm_irq_wait=0`（只计数不改等待路径）+ 仅开 Phb 单 bit (`0x10`) + 双重风暴自动关闭保险丝。
# 回退：在线秒退回轮询 `sudo sysctl -w debug.lsdrm_irq_wait=0`；
#       OpenCore boot-arg `-lsnoirq` 彻底关闭 MSI 注册与硬件中断；
#       或恢复 `/Library/KernelCollections/LsKexts-bak-*` 与 `AuxiliaryKernelExtensions.kc.bak-*` 并冷启动（拔 AC 30 秒）。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"

if [ ! -e "$DRM_SRC" ]; then
    echo "找不到构建产物：$DRM_SRC（请先运行 bash ls-drm/build.sh）" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

if [ "$DRM_VER" != "1.3.29" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.29，实际 ${DRM_VER}" >&2
    exit 1
fi

BAK_DIR="/Library/KernelCollections/LsKexts-bak-${STAMP}"
mkdir -p "$BAK_DIR"
[ -d "$DRM_DST" ] && cp -Rp "$DRM_DST" "$BAK_DIR/LsDRM.kext"
echo "旧 kext 已备份：$BAK_DIR"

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
echo "✅ LsDRM ${DRM_VER} (${DRM_UUID}) 已安装完成！（LsAccel=${GOT_ACC}, LsGopFB=${GOT_GOP} 保持不变）"
echo "⚠️  请执行冷启动：关机 → 拔掉 AC 电源等待 30 秒 → 重新开机。"
echo ""
echo "开机后两阶段验收（无需二次重启）："
echo "  [阶段 A — 默认只计数模式 debug.lsdrm_irq_wait=0]"
echo "  1) 核对版本与 UUID（期望 LsDRM 1.3.29 [${DRM_UUID}]）："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  2) 核对 MSI 武装日志与只读计数器（期望 irq_active=1, irq_storm=0, irq_phb 随提交稳定递增）："
echo "     log show --last 5m --predicate 'eventMessage CONTAINS \"LsDRM: MSI\"' --style compact"
echo "     sysctl debug.lsdrm_irq_wait debug.lsdrm_irq_active debug.lsdrm_irq_count debug.lsdrm_irq_phb debug.lsdrm_irq_spurious debug.lsdrm_irq_storm debug.lsdrm_submits debug.lsdrm_reset_count"
echo ""
echo "  [阶段 B — 计数健康后在线热切启用 MSI 硬件唤醒]"
echo "  3) 热切启用并跑 Metal 3 合成回归："
echo "     sudo sysctl -w debug.lsdrm_irq_wait=1"
echo "     \"$ROOT/ls-metal-plugin/stage2_metal_test\" --ws-preflight"
echo "  4) 检查 MSI 唤醒命中（期望 wait_irq > 0, wait_irq_wakes > 0, wait_irq_tmo≈0, reset_count=0）："
echo "     sysctl debug.lsdrm_irq_wait debug.lsdrm_irq_count debug.lsdrm_irq_phb debug.lsdrm_wait_spin debug.lsdrm_wait_irq debug.lsdrm_wait_irq_wakes debug.lsdrm_wait_irq_tmo debug.lsdrm_wait_us debug.lsdrm_wait_ms debug.lsdrm_reset_count"
