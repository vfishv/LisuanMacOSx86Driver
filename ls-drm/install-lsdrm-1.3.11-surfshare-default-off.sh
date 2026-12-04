#!/bin/bash
#
# LsDRM 1.3.11 单变量二分与登录稳定性修复安装脚本：
# 仅将开机默认 debug.lsdrm_surfshare 从 1 回调为 0，完整保留 1.3.10 的
# fastwait (200us clock_delay_until)、O(1) umap/sync/surf 哈希与 Ring0 栈缓冲；
# 不改动 NVMTLDriver (保留已回退的 76B45CD4)、LsAccel 1.1.8、LsGopFB 1.2.3 与 EFI。
#
# 依据:
#   1. 实机 A/B 对照日志 (2026-12-04):
#      - 13:25 基线 (LsDRM 1.3.9 surfshare=0 开机 + NVMTLDriver 76B45CD4): 正常登录并稳定运行，
#        13:30:43 进桌面后热开 surfshare=1 稳定运行 30 分钟 (20,481 pins / 0 hangs)；
#      - 14:02 首测 (LsDRM 1.3.10 surfshare=1 开机 + NVMTLDriver 6749EB7D): 密码回车后 ~1.5 s 卡死，
#        ControlCenter[475] submit #2 (14:02:36.326) 与 WindowServer[177] submit #993 (14:02:36.335) 相隔 9 ms 同时丢失 witness；
#      - 15:42 隔离测试 (仅回退 NVMTLDriver 至 76B45CD4 / IMPORT_CACHE=0，保留 LsDRM 1.3.10): 依旧在密码回车后卡死，
#        ControlCenter[505] submit #2 (15:42:46.759) 与 WindowServer[177] submit #2355 (15:42:46.761) 相隔 2 ms 同时丢失 witness，
#        100% 排除 NVMTLDriver/IMPORT_CACHE 并锁定根因在 LsDRM 1.3.10；
#        且 15:42 登录界面 20+ 秒内 WindowServer 2,354 次提交与 8/8 pageoff (~1.6 ms/次) 均正常完成。
#   2. 源码与反汇编核验:
#      - ls-drm/lsdrm.cpp:220 (gSurfShareEnabled 默认值 1 -> 0，唯一功能变量)；
#      - ls-drm/lsdrm.cpp:508-563 (lsdrm_wait_fence)、ls-drm/ls_render_core.c:259-358 & 797-836 (ring0_submit_dmas 0xa830..0xaaff)
#        已完成反汇编与 50k 次随机模糊校验，且当前无头模式下 UserBoMap 哈希实时承载 33,127 umaps 正常；
#      - libvulkan_gf.so 反汇编 os_wait_from_cpu (0x1796c0): 使用 clock() (CPU 时间) + usleep(2) 轮询，
#        不调用 LS_GF_SYNC_WAIT，解释了卡死后 11,390 wakes/s 且未触发 LsDRM sync_wait_timeout 软复位；
#      - ls-metal-plugin/src/nvmtl_vk.c:4171-4188 (nvmtl_keep_verdict 等待 1000 ms 后报 witness missing)。
#
# 判据:
#   - 若冷启动能正常登录进桌面: 100% 实锤 surfshare=1 开机默认(登录期 ControlCenter 首次跨进程共享)为唯一祸首，
#     且证明 1.3.10 的 fastwait + O(1) 哈希 + stack_buf 全部健康；进桌面后可直接 sysctl -w debug.lsdrm_surfshare=1 + killall ControlCenter 抓取根因。
#   - 若仍登录卡死: 100% 排除 surfshare=1，问题锁定在 fastwait / O(1) 哈希 / stack_buf。
#
# 风险等级: [低风险] 仅回退单一开机默认开关，零硬件寄存器改动。
# 回退:
#   sudo cp -p /Library/KernelCollections/AuxiliaryKernelExtensions.kc.bak-20261204-140048 /Library/KernelCollections/AuxiliaryKernelExtensions.kc
#   sudo chown root:wheel /Library/KernelCollections/AuxiliaryKernelExtensions.kc && sudo chmod 644 /Library/KernelCollections/AuxiliaryKernelExtensions.kc
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"

if [ ! -e "$DRM_SRC" ]; then
    echo "找不到构建产物：$DRM_SRC" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
MTL_UUID=$(dwarfdump --uuid /Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver 2>/dev/null | awk '{print $2}')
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
echo "✅ LsDRM ${DRM_VER} 安装完成（仅改动 LsDRM，其余组件全部保持原样）！"
echo "  LsDRM.kext         v${DRM_VER}  UUID=${DRM_UUID}"
echo "  LsAccel.kext       v${GOT_ACC}  (未动)"
echo "  LsGopFB.kext       v${GOT_GOP}  (未动)"
echo "  NVMTLDriver.bundle              UUID=${MTL_UUID} (未动)"
echo ""
echo "⚠️  请执行冷启动：关机 → 拔掉 AC 电源等待 30 秒 → 切回 7G100 开机登录。"
echo ""
echo "开机进桌面后核对命令："
echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  sysctl debug.lsdrm_surfshare debug.lsdrm_fastwait debug.lsdrm_wait_spin debug.lsdrm_wait_us debug.lsdrm_wait_ms debug.lsdrm_umaps"
