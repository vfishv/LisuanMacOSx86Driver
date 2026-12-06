#!/bin/bash
#
# LsDRM 1.3.32（MSI Vector 1 杂项中断接入）+ libvulkan_lisuan.dylib（os_wait_from_cpu 挂死盲区修补）联合安装脚本
#
# 改动摘要（不动 LsGopFB / LsAccel / LsAudio / NVMTLDriver）：
#   1. LsDRM.kext 1.3.32（双向量 PCIe MSI：Vector 0 围栏快路径 + Vector 1 杂项中断）：
#      - 在 LsDRMDevice::start() 调用 IOPCIDevice::configureInterrupts(kIOInterruptTypePCIMessaged, 2, 2)，
#        按 BootKC IOPCIFamily 实证行为取 IOInterruptSpecifiers 末尾 2 个 MSI 槽分别绑定 Vector 0（Phb 围栏）
#        与 Vector 1（杂项中断）；支持 boot-arg `-lsnomiscirq` 强制退回 1.3.31 单向量模式；
#      - Vector 0 快路径直接写 `ls_gf_clear_fence_irq()`（0x22c044=0x10），省去每次围栏中断的 4 次 MMIO 读写；
#      - Vector 1 杂项中断默认开启 `Mhu_PageError (0x00800000)` + `MailBox (0x00000001)`：
#        * 端口移植并逐 MMIO 验证 `ls_gf_handle_mhb_irq()`（捕获 6 路 MHB PF / Cl_illegal + PHB L0 PF 并清 0x180b4）
#          与 `ls_gf_clear_mail_box_irq_flag()`（写 0x22e084=0xffffffff），经 WorkLoop 限频记日志；
#        * 严格保持 VPU VCMD 位（0x3c000000）永远屏蔽；
#        * DPE 位（0x40）默认屏蔽，支持 RW sysctl `debug.lsdrm_irq_dpe_en=0/1` 在线热启（W1C 清 BAR2 0xad2c）；
#        * Vector 1 配独立伪中断/速率风暴熔断器（触发时仅屏蔽杂项位，保持 Vector 0 围栏中断正常运行）；
#      - 新增 9 项对称注册 sysctl：`debug.lsdrm_msi_vecs`、`debug.lsdrm_irq_misc{,_spurious,_storm}`、
#        `debug.lsdrm_mhb_{pf,cl_ill}`、`debug.lsdrm_irq_{therm,dpe,dpe_en}`。
#   2. libvulkan_lisuan.dylib（ls-vk-bridge，纯用户态免重启即生效）：
#      - 加载 libvulkan_gf.so 后按符号定位 `_ZTVN3pil17device_icdlinux_cE` 槽 17（`os_wait_from_cpu` @ 0x1796c0），
#        替换为三阶段单调墙钟 + 内核升级实现（支持 `LS_NO_SYNC_WAIT_HOOK=1` 一键回退）：
#        * 0 阶段：无锁瞬时检查（0 syscall）；
#        * 1 阶段（<= 200 us）：真实 `CLOCK_MONOTONIC` 墙钟让出（消除原版 `clock()` CPU 时间挂死与短提交 ioctl 开销）；
#        * 2 阶段（>= 5 s 或 `UINT64_MAX`）：升级调用内核 `LS_GF_SYNC_WAIT`（走 MSI 硬件中断，5 s 自动触发 LsDRM 软复位
#          与 Guilty VM 隔离，收到 `EIO`/`ETIMEDOUT` 立即返回 `4`，彻底消除 ~11,000 wakes/s 死等盲区）。
#
# 依据:
#   1. Lisuan Linux 驱动源码与官方二进制反汇编（lisuangpu-dkms-262.2.0.56 / driver-analysis/proprietary）：
#      - `gf_irq.c:22-23,328-414,517,564-580`（MIN_VECS=MAX_VECS=2、Vec0 `gf_irq_handler_fence`、Vec1 `gf_irq_handler` 屏蔽 Phb 位）
#      - `gf_hw_misc.h:74-113`（`struct irq_Int_Reg1` 位定义）
#      - `misc.dis:0x0510..0x06cc`（`gf_msi_init`）、`0x07a0..0x07ba`（`gf_clear_mail_box_irq_flag`）、`0x15b0..0x17e3`（`gf_handle_mhb_irq`）
#      - `display/register/disp_reg.h:37`（`INTR_OFFSET=0xad20`）+ `display/intr/disp_intr.c:123-145`（`Register_Intr_Mmio_3` @ 0xad2c W1C）
#   2. macOS 15 BootKernelExtensions.kc（IOPCIFamily）反汇编：
#      - `IOPCIDevice::configureInterrupts` @ 0xffffff800289a316 → `IOPCIBridge::resolveMSIInterrupts` @ 0xffffff8002892f22
#      - `IOPCIMessagedInterruptController::allocateDeviceInterrupts` @ 0xffffff80028b15ce（MME=1、末尾追加 2 槽）
#   3. libvulkan_gf.so 反汇编：
#      - `pil::device_icdlinux_c::os_wait_from_cpu` @ 0x1796c0..0x17976b、vtable `_ZTVN3pil17device_icdlinux_cE` 槽 17 @ 0x6e1578
#      - `sync_object_icdlinux_c`（+0x30 `cpu_va` @ 0x17acd7、+0x50 `sync_handle` @ 0x17ace6）、`device_icdlinux_c` +0x78 `drm_fd` @ 0x17992b
#      - `map_ntstatus_to_result` / `CSWTCH.11` @ 0x44e280（0 -> 0、-1 -> 4）
#   4. 离线与实机验证门禁：
#      - `verify_hw_primitives` 55/55 PASS（含 `gf_handle_mhb_irq` 全部故障路径 34 MMIO ops 逐位一致）；
#      - `test_render_core_offline` CHECK A~T 0 failures；`LsDRM 1.3.32` Kernel+KC 符号 393/393 (MISSING=0)，sysctl 90/90 对称；
#      - `test_os_wait_hook` 8/8 PASS；实机 `test_stage1a_enum` & `stage1b_triangle` 命中 `vtable slot 17` 全通。
#
# 风险等级：[中低风险] 保持 VPU 0x3c000000 与 DPE 0x40 默认关闭，Vec0/Vec1 独立风暴熔断；用户态纯单槽虚表 hook。
# 回退：
#   - Vector 1 急停：boot-arg 加 `-lsnomiscirq` 退回 1-vector 模式（或 `-lsnoirq` 全关中断）；DPE 急停：`sudo sysctl -w debug.lsdrm_irq_dpe_en=0`；
#   - 用户态 hook 急停：环境变量 `LS_NO_SYNC_WAIT_HOOK=1`，或恢复自动备份的 `libvulkan_lisuan.dylib` / AuxKC。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"
VK_SRC="$ROOT/ls-vk-bridge/libvulkan_lisuan.dylib"
VK_DST="/Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib"

if [ ! -e "$DRM_SRC" ]; then
    echo "找不到构建产物：$DRM_SRC（请先运行 bash ls-drm/build.sh）" >&2
    exit 1
fi
if [ ! -e "$VK_SRC" ]; then
    echo "找不到构建产物：$VK_SRC（请先运行 make -C ls-vk-bridge libvulkan_lisuan.dylib）" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
VK_UUID=$(dwarfdump --uuid "$VK_SRC" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

if [ "$DRM_VER" != "1.3.32" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.32，实际 ${DRM_VER}" >&2
    exit 1
fi

BAK_DIR="/Library/KernelCollections/LsKexts-bak-${STAMP}"
mkdir -p "$BAK_DIR"
[ -d "$DRM_DST" ] && cp -Rp "$DRM_DST" "$BAK_DIR/LsDRM.kext"
[ -f "$VK_DST" ]  && cp -p  "$VK_DST"  "$BAK_DIR/libvulkan_lisuan.dylib"
echo "旧文件已备份：$BAK_DIR"

echo "=== [1/3] 原子安装 libvulkan_lisuan.dylib (UUID=${VK_UUID}) ==="
mkdir -p "$(dirname "$VK_DST")"
VK_TMP="${VK_DST}.new-${STAMP}"
cp -f "$VK_SRC" "$VK_TMP"
install_name_tool -id "$VK_DST" "$VK_TMP" 2>/dev/null || true
codesign -f -s - "$VK_TMP" 2>/dev/null || true
chown root:wheel "$VK_TMP"
chmod 755 "$VK_TMP"
mv -f "$VK_TMP" "$VK_DST"

echo "=== [2/3] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) ==="
rm -rf "$DRM_DST"
cp -R "$DRM_SRC" "$DRM_DST"
chown -R root:wheel "$DRM_DST"
chmod -R 755 "$DRM_DST"

echo "=== [3/3] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsDRM-${DRM_VER}-${STAMP}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
GOT_ACC=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_GOP=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')
GOT_AUD=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAudio" {print $2}')

if [ "$GOT_DRM" != "$DRM_VER" ] || [ -z "$GOT_ACC" ] || [ -z "$GOT_GOP" ]; then
    echo "!!! 校验失败：DRM=${GOT_DRM}(exp ${DRM_VER}) ACC=${GOT_ACC} GOP=${GOT_GOP} AUD=${GOT_AUD}；系统 AuxKC 未改动" >&2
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
echo "✅ 已安装完成："
echo "   LsDRM ${DRM_VER}               UUID=${DRM_UUID}"
echo "   libvulkan_lisuan.dylib       UUID=${VK_UUID}"
echo "   (LsGopFB=${GOT_GOP}, LsAccel=${GOT_ACC}, LsAudio=${GOT_AUD:-none} 保持不变)"
echo ""
echo "⚠️  请执行冷启动：关机 → 拔掉主机 AC 电源 30 秒 → 重新开机。"
echo ""
echo "开机后核对："
echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'"
echo "  sysctl debug.lsdrm_msi_vecs debug.lsdrm_irq_active debug.lsdrm_irq_wait debug.lsdrm_irq_phb debug.lsdrm_irq_storm debug.lsdrm_irq_misc debug.lsdrm_irq_misc_spurious debug.lsdrm_irq_misc_storm debug.lsdrm_mhb_pf debug.lsdrm_mhb_cl_ill debug.lsdrm_irq_therm debug.lsdrm_irq_dpe debug.lsdrm_irq_dpe_en debug.lsdrm_reset_count"
echo "  LS_VK_TRACE=1 ls-metal-plugin/stage2_metal_test --ws-preflight"
