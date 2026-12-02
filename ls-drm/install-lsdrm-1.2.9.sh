#!/bin/bash
#
# LsDRM 1.2.9 + NVMTLDriver Stage 5B 零拷贝呈现与内核去自旋安装脚本（P1-3 阶段 B）
#   - 消除内核忙等自旋：LS_GF_SYNC_WAIT 与 LsDRMBlitSurface 改为 100 us 短自旋后 IOSleep(1) 休眠等待，
#     释放 100% 内核态 CPU 忙等开销。
#   - WindowServer 零拷贝扫描输出（VRAM -> BAR0 直 Blit，支持热开关 debug.lsdrm_zerocopy=0/1）：
#     1. NVMTLDriver 仅针对 WindowServer 活跃显示扫描面，在 7G100 高显存内片上 GDDR6 完成解瓦片
#        （vkCmdCopyImageToBuffer -> DEVICE_LOCAL 线性缓冲），跳过 IOSurfaceLock、PCIe 读回与 15-33 MB CPU memcpy；
#     2. 通过私有 ioctl LS_DRM_IOCTL_SURF_PUBLISH (0x3d) 校验证实连续 VRAM 物理地址并发布给 LsDRM；
#     3. LsDRMBlitSurface 命中后直接调用 ls_render_blit_vram_submit（片上 VRAM -> BAR0 GOP DMA Blit），
#        跳过主内存 IOSurface 页表钉住与 PCIe 搬运；未命中或 debug.lsdrm_zerocopy=0 时无缝回退原路径。
#
# 依据:
#   1. 2026-12-02 06:08 实测 WindowServer CPU 82-88%（用户态 ~67% + 内核态 ~15.5%），
#      lsdrm_submits=1678/s、hwblits=44/s；lsdrm.cpp:801 原 LsDRMBlitSurface 纯 IODelay(25) 忙等。
#   2. ls_render_core.c:1350-1478（既有 Blit VM L2 PTE 编码 fb_pcie=0/cpu_snoop=0 已在实机 BAR0 验通）。
#   3. 离线回归：test_render_core_offline CHECK A..F 0 failures；零硬件寄存器新增。
#
# 风险等级：[低风险] 支持运行时一键热关（sudo sysctl debug.lsdrm_zerocopy=0 下一帧立即回退原路径），
#          且仅作用于 WindowServer 活跃扫描面，不影响截图与普通应用。
# 回退：sudo sysctl debug.lsdrm_zerocopy=0（免重启热回退）或 sudo bash ls-drm/install-lsdrm-1.2.8.sh
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.2.9.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"
NV_SRC="$ROOT/ls-metal-plugin/build/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
NV_DST="/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"

if [ ! -d "$DRM_SRC" ] || [ ! -f "$NV_SRC" ]; then
    echo "找不到构建产物：$DRM_SRC 或 $NV_SRC" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
NV_UUID=$(dwarfdump --uuid "$NV_SRC" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

echo "=== [1/3] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) ==="
rm -rf "$DRM_DST"
cp -R "$DRM_SRC" "$DRM_DST"
chown -R root:wheel "$DRM_DST"
chmod -R 755 "$DRM_DST"

echo "=== [2/3] 更新 NVMTLDriver.bundle (UUID=${NV_UUID}) ==="
if [ -f "$NV_DST" ]; then
    cp -p "$NV_DST" "${NV_DST}.bak-${STAMP}"
fi
rm -f "$NV_DST"
cp "$NV_SRC" "$NV_DST"
chown root:wheel "$NV_DST"
chmod 755 "$NV_DST"
codesign -f -s - "$NV_DST" 2>/dev/null || true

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
echo "✅ LsDRM ${DRM_VER} (UUID=${DRM_UUID}) + NVMTLDriver (UUID=${NV_UUID}) 已就绪！"
echo "请冷启动（关机 → 拔 AC 电源 30 秒 → 开机），开机后执行："
echo "  sysctl debug.lsdrm_zerocopy debug.lsdrm_zc_blits debug.lsaccel_hwblits"
echo "  ps -p \$(pgrep -x WindowServer) -o pid,pcpu,utime,time,comm"
echo "如遇任何画面异常，免重启一键热回退：sudo sysctl debug.lsdrm_zerocopy=0"
