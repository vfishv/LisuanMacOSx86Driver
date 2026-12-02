#!/bin/bash
#
# LsDRM 1.2.7 安装脚本：根治注销/久跑 OOM + 实时资源池 sysctl 水位观测
#   - 实时空 L2 页表页回收（ls_pt_l2.live_ptes）：unmap/gem_close 使某张 4KB L2 表
#     有效 PTE 归 0 时立即清 L1 PDE 并回收至 pt_free_pages 栈，彻底消除久跑/大量纹理建毁
#     导致的 8192 L2 / 32 MiB PT 池只增不减问题。
#   - 同进程多连接 task_t 引用计数（LsDRMSlot.taskRefs）：同一进程打开多条 IOAccelLsDRMClient /
#     /dev/dri 连接时，仅在最后一条连接关闭（refs == 0）时才释放该进程的 BO/VM/PT/umaps，
#     避免探针连接关闭误杀同进程活跃连接。
#   - 只读 sysctl debug.lsdrm_{bos,vms,pt_l2,pt_free,vram_mb,invis_mb,invis_spans,umaps,ring_busy,submits}
#     + debug.lsdrm_sensors（MCU 邮箱硬件传感器：6 路核心温度/峰值、风扇 RPM、整卡/核心/显存功耗、
#     核心/SoC 电压、7 路模块频率、固件版本、VRAM 占用与内核池水位）+ -ENOMEM 单行全池快照诊断日志。
#
# 依据:
#   1. 2026-12-02 04:53:50 WindowServer-2026-12-02-045350.000.ips（注销重登后
#      vkAllocateMemory(image) -> -2 触发 MetalBacking::AbortWithTextureInfo SIGABRT）。
#   2. ls_render_core.c:466-536（原 pt_map_bo_range unmap 仅清 PTE 不回收 L2 页表）与
#      lsdrm.cpp:623-630（原 IOAccelLsDRMClient::clientClose 无 task_t 引用计数）。
#   3. Linux KMD 源码 gf_debugfs.c:638-751 + gf_hw_misc.h:44-72,180-185 + 反汇编 misc.dis:0x7c0..0xed0
#      （MCU 邮箱 0x22e000/0x22e004/0x22e080 只读查询：0x80042 clk / 0x80082 voltage&power /
#      0x80002+0x80402 therm[6] / 0x80102 fan RPM，固件版本 0x70030）。
#   4. 离线回归：verify_hw_primitives 28/28 PASS（与 gf_hw_misc.o 逐字节/逐 MMIO 一致）+
#      test_render_core_offline CHECK A..F 0 failures。
#
# 风险等级：[低风险] 传感器查询仅在用户读取 debug.lsdrm_sensors 时通过独立 gMailboxLock 触发
#          标准 MCU 邮箱只读命令（与 Linux debugfs hw_infos 100% 一致，lsdrm_ro=1 时不写邮箱）。
# 回退：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.2.6-singlegpu.sh 或 -lsdrmoff
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.2.7.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"

if [ ! -d "$DRM_SRC" ]; then
    echo "找不到构建产物：$DRM_SRC" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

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
echo "=== LsDRM ${DRM_VER} 安装完成（冷启动重启后生效）==="
echo "  LsDRM.kext   : v${DRM_VER}  UUID=${DRM_UUID}"
echo "  LsAccel.kext : v${GOT_ACC}"
echo "  LsGopFB.kext : v${GOT_GOP}"
echo ""
echo "开机后核对："
echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  sysctl debug.lsdrm_bos debug.lsdrm_vms debug.lsdrm_pt_l2 debug.lsdrm_pt_free debug.lsdrm_vram_mb debug.lsdrm_invis_mb debug.lsdrm_invis_spans debug.lsdrm_umaps"
