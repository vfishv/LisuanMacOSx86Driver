#!/bin/bash
#
# LsDRM 1.1.0（Stage 1B 渲染核心）安装脚本：安装 /Library/Extensions/LsDRM.kext 并重建 AuxKC
#
# 依据:
#   1. 字符设备、WC 映射与共存机制：nvidia-macos-driver/kexts/NMDRM/nmdrm.cpp、NMGopFB/gopfb.cpp:219-222
#      （独立 IOMatchCategory=LsDRM，与 IONDRVFramebuffer / LsGpu.kext 共存；底部 32 MiB GOP 永久锁定）
#   2. Linux KMD 源码依据（lisuangpu-dkms-262.2.0.56）：
#      - lisuan_device.c:582-585, 635-643（bypass 窗口、可选 MHB/PCIe init）
#      - lisuan_vm.c:576-578, 843-855 与 lisuan_vm_cpu.c:52, 61, 202-210（3 级 40-bit 页表与 VRAM L2 pfn<<2）
#      - lisuan_gem.c:126, 432-540（GEM_MAP_VA 映射与幂等重映射）
#      - gf_ringbuffer.c:249 与 gf_job.c:212-345（Ring0 初始化、TLB 失效、WC 刷读、MMIO_TAIL 字节门铃）
#      - lisuan_sync.c:248-291（monitor fence 20 B DMA 写回）
#   3. 官方闭源 40 KB 差分验证依据：verify_hw_primitives 17/17 与官方 gf_hw_misc.o + gf_hw_cmds.o
#      100% 逐位一致（121 次 MMIO 读写 + 1,272 B 命令流）
#   4. 离线模型端到端复现依据：test_render_core_offline 真实 libvulkan_gf.so + libSC.so 零 mock 驱动
#      ls_render_core.c，Compute+Graphics 6 个 DMA 全部 L0->L1->L2 回溯命中且 GOP [0..32 MiB) 0 字节改动
#
# 风险等级：[低风险/可控]
#   - 开机阶段零 MMIO 写（惰性初始化：首次渲染 ioctl 才写 MMU/Ring0）；
#   - 零显示引擎 / CRTC / PLNS / PLL 写；底部 32 MiB GOP 显存永久保留。
# 回退方案：
#   - 临时禁用：OpenCore boot-args 加 -lsdrmoff
#   - 降级只读：OpenCore boot-args 加 lsdrm_ro=1（退回 Stage 1A 零写入模式）
#   - 启用 MHB/PCIe 补全初始化（若首次提交 RB0_HEAD 不动）：boot-args 加 lsdrm_mhb_init=1
#   - 彻底移除：sudo rm -rf /Library/Extensions/LsDRM.kext && sudo kmutil install --volume-root / --update-all --force
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.1.0.sh
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
SRC="$DIR/build/LsDRM.kext"
DST="/Library/Extensions/LsDRM.kext"

if [ ! -d "$SRC" ]; then
    echo "找不到 $SRC —— 请先运行 bash $DIR/build.sh" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$SRC/Contents/Info.plist")
UUID=$(dwarfdump --uuid "$SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
echo "Installing LsDRM.kext v${VER} (UUID=${UUID}) -> $DST"

rm -rf "$DST"
cp -R "$SRC" "$DST"
chown -R root:wheel "$DST"
chmod -R 755 "$DST"

echo "Rebuilding Auxiliary Kernel Collection (AuxKC via kmutil create -n aux)..."
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsDRM-${VER}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_VER=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
if [ "$GOT_VER" != "$VER" ]; then
    echo "!!! 校验失败：新 AuxKC 中 com.lisuan.driver.LsDRM 版本为 '${GOT_VER}'，期望 '${VER}'；系统文件未改动" >&2
    exit 2
fi

SZ=$(stat -f %z "$TMPKC")
if [ "$SZ" -lt 1000000 ]; then
    echo "!!! 校验失败：AuxKC 体积异常 (${SZ} B)；系统文件未改动" >&2
    exit 3
fi

STAMP=$(date +%Y%m%d-%H%M%S)
if [ -f "$TARGET" ]; then
    cp -p "$TARGET" "${TARGET}.bak-${STAMP}"
    echo "旧 AuxKC 已备份：${TARGET}.bak-${STAMP}"
fi

cp "$TMPKC" "$TARGET"
chown root:wheel "$TARGET"
chmod 744 "$TARGET"
rm -f "$TMPKC"

echo ""
echo "=== 安装完成 ==="
echo "预期版本：com.lisuan.driver.LsDRM (${VER})"
echo "预期 UUID：${UUID}"
echo ""
echo "下一步：请冷启动（关机 -> 拔 AC 30 秒 -> 开机），开机后按顺序核对："
echo "  1) 核对加载与 UUID："
echo "     kmutil showloaded | grep LsDRM"
echo "     ls -l /dev/dri/"
echo "  2) 核对启动日志（确认 boot_mmio_writes=0 与 strap 读数）："
echo "     log show --last boot --predicate 'eventMessage CONTAINS \"LsDRM\"' --style compact"
echo "  3) 先测 Stage 1A 枚举（依然零硬件写）："
echo "     VK_ICD_FILENAMES=$(cd "$DIR/.." && pwd)/ls-vk-bridge/lisuan_icd.json $(cd "$DIR/.." && pwd)/ls-vk-bridge/test_stage1a_enum"
echo "  4) 触发 Stage 1B 真卡 256x256 红色三角形离屏渲染 + 像素回读验收："
echo "     VK_ICD_FILENAMES=$(cd "$DIR/.." && pwd)/ls-vk-bridge/lisuan_icd.json $(cd "$DIR/.." && pwd)/ls-vk-bridge/stage1b_triangle"
echo "  5) 核对硬件执行日志（关注 pre-init MMIO 与 hw_head / hw_tail）："
echo "     log show --last 2m --predicate 'eventMessage CONTAINS \"LsDRM\"' --style compact"
